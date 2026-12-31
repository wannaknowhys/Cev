> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 覆盖原节号：`§11`（`§11.1–§11.6`）

# Cev Runtime ABI、FFI、内存与 I/O 规格

---

## 11. FFI：同步 / 异步两条 ABI

- **同步**：C-style call / return：`foo(args) → result`
- **异步**：submit / complete：

```
SQE { operation, args, userdata/frame }
        ↓
CQE { result, userdata/frame }
```

目标是成为一种**语言中立、runtime 中立的稳定 ABI**，
而不是绑定 V8、Promise 或某一个 executor。

### 后端路线（2026-10-17 用户拍板）

- **前端输出文本 LLVM IR**（`.ll`）：codegen 的 bug 直接可读，工具链无关。
  frame 的 suspend/resume 是前端做的状态机变换，IR 层只看到普通函数调用 +
  结构体 + 帧指针——LLVM IR 没有一等 continuation，Cev 也不需要。
- **driver 为可插拔窄接口**：`ir2exe(ir, triple) -> exe`，默认实现 shell out
  调 `zig cc`（v0 甚至直接生成 C 走 `zig cc -target ...` 一把梭），
  备用实现 `llc + lld`。v1 起：`.ll` → `llc` 产出 `.o` → `zig cc` 只做链接
  （`zig cc` 直接吃 `.ll` 的能力待实测）。
- **"zig 还是 LLVM"是伪二分**：`zig cc` 的代码生成本就是 LLVM backend，
  IR 输出格式与 driver 选型正交。依赖 zig **工具** ≠ 依赖 zig **语言**
  （跟依赖 clang 一回事）；换 driver 是几百行的事，不算绑死。
- **zig 真正的价值**是 cross 工具链（`-target` 一把梭、自带 musl/mingw/
  macOS SDK 头、lld 集成），省的是 sysroot 与 libc 的脏活。
- 限定：Q2 若纳入 freestanding/bare-metal，zig 的 hosted 假设
  （libc、默认 linker script）反而碍事，彼时切 raw LLVM + 自写 linker script——
  窄接口现在就把这条路留好了。
- **早期 C 转译后端已退役（2026-12-22 拍板）：文本 LLVM IR 为唯一编译器后端**。v0 阶段的 C 转译后端仅用于早期语法闭环验证；由于运行时核心（现为 `runtime/cev_rt.c`，原手写 `runtime/cev_rt.ll`）原生依赖 Clang/LLVM 的 `preserve_none` / `musttail` 语义，C 后端既无法提供无 LLVM 退路，也不再跟进异步并发与原子原语，故正式移除（`codegen_c.{h,c}`、`--backend` / `--emit-c` / `--keep-c` 及 driver C 路径），不再维护双后端。工具链硬下限为 **LLVM/Clang 19+**（`preserve_nonecc` 自 LLVM 19.1 首次发布，配合 opaque `ptr` 与 `musttail`）；所有生成的 LLVM IR 函数（以及 `cev_rt.c` 产出的 IR，由 `check_rt_abi.py` 守卫）须将静态 `alloca` 统一置顶于 `entry:` 块（避免非 `entry` 动态栈分配在调度循环或 `preserve_nonecc` 跨界调用中触发后端缺陷，包括 LLVM 19 x86-64 base pointer `%rbx` 未保存问题）。

- **匿名成员提升（2026-10-15 用户拍板，方案 b）**：外部（FFI 镜像的）C 类型
  做 C11 式匿名成员提升，方便写 binding；提升隔离在 FFI 边界，
  永不进入 Cev 定义的类型。

### 11.1 最小 Runtime 与 QE ABI 基线（2026-12-20 拍板）

- **双层切分与一次性跨界**：`runtime/cev_os.c`（Pure ISO C11 `ccc`，负责跨平台 OS 线程启动、休眠唤醒、大块对齐内存与慢路径溢出队列）+ `runtime/cev_rt.c`（2026-12-26 由手写 `runtime/cev_rt.ll` 迁移而来的平台无关 Clang C11 freestanding 核心，直接 `#include "cev_rt.h"`，通过 `__attribute__((preserve_none))` + `__attribute__((musttail))` + `__atomic_*` 原语生成等价 `preserve_nonecc` 核心，ABI 仍为 `CEV_RT_ABI_VERSION == 2`）。每个 OS Worker 线程在启动入口通过桥接函数一次性从 `ccc` 跨入 `preserve_nonecc @cev_worker_next`（避免 Win64 下每次跨界保存/恢复 17 个 callee-saved 寄存器的固定开销），内部调度循环与所有 Frame 步进函数统一签名 `preserve_nonecc void (ptr %w, ptr %frame)` 并通过 `musttail` 闭环尾跳（零栈增长、零 callee-saved 寄存器保存税）。
- **64B `CevSqe` / 32B `CevCqe` / 64B `CevFrameHdr` 定长布局**：
  - `CevSqe`（64B，1 cache line）：`opcode: u16`、`flags: u16`（含位置偏好位 `AUTO / LOCAL / SPREAD` 与 `DETACHED / ROOT`）、`slot: u16`、`kind: u16`、`target: u64`、`user_data: u64`、`aux: u64`、`args: [4 x u64]`（32B 内联参数区）。
  - `CevCqe`（32B，1/2 cache line）：`user_data: u64`、`tag: u32`（`0` = Ok，非 `0` = error number）、`flags: u16`、`slot: u16`、`payload: [2 x u64]`（16B 内联载荷，原生装下 64 位标量/指针、`str` `{ptr, len}` 双字切片或双字错误上下文）。
  - `CevFrameHdr`（64B，1 cache line）：`step_fn: ptr`（偏移 0）、`parent: ptr`、`next_ready: ptr`（空闲时复用为 slab freelist 链，饱和时复用为侵入式溢出就绪链）、`ip: u32`、`size_class: u8`、`flags: u8`、`parent_slot: u16`、以及偏移 32 处内嵌的 32B `CevCqe inbox`（可直接承接 Cev CQE 或 `<= 32B` 原始硬件 CQE）；用户局部变量从偏移 64 起步。
- **实例级 `CevRt` 与无锁 MPMC 环**：遵守 Q24 零全局可变状态，首版单 `CevRt` 实例配一对基于平行 `u64 seqs[cap]` 序号数组的 Vyukov 无锁有界 MPMC 内联环（消除 64B/32B 多线程半写撕裂，默认 `CQ = 2 * SQ`）+ 每 Worker 本地 size-class（`64B..2048B`）侵入式 Frame freelist + `cq_budget = 32` 防饿死轮转 + 环满时零丢事件溢出队列兜底。
- **内核/硬件直通与两级队列演进准则**：硬件环直通分两类——带 64 位 `user_data` 的队列（`io_uring`、RDMA）直接挂 `Frame*`，仅回传 `u16 cid` 的 PCIe DMA 队列（如 NVMe）通过队列侧定长 `pending[cid]` 表还原 `Frame*`（免疫 DMA 指针伪造），配合 `await all(start ...)` 挂起边界做门铃批处理；未来多核两级队列的位置偏好按 `Caller SQE flags > 目标资源/实例亲和 > Runtime 默认局域优先` 叠落，且 `Local SQ` 与 `Global SQ` 为非对称上下级（`Local -> Global` 满时批量上溢保单生产者零 CAS，`Global -> Local` 空时批量拉取回填；CQ 借信用或 `FrameHdr.next_ready` 侵入式备用链保证永不阻塞死锁）。
- **默认后端切换与持续 Bootstrap 架构（2026-12-20 拍板）**：`cevc`（Pure C11 前端，核心为无全局状态 `cev_core`）默认后端切换为**文本 LLVM IR + `runtime/`**，作为长期持续更新的 bootstrap 编译器；未来自举的 Cev 前端直接复用同一套主体前端代码，编译在 Cev `runtime` 之上即天然具备高并发处理能力。
- **每线程预留 `scratch_sqe`/`scratch_cqe` 快路径与 1-cycle 摊销时钟抢占（2026-12-20 拍板）**：`%CevWorker` 扩展为 256B（4 条 cache line），内嵌 `slice_budget: i32`（默认 64 步）、`deadline_ticks: u64`、64B `scratch_sqe`（偏移 128）与 32B `scratch_cqe`（偏移 192）。Track 2 Frame 函数统一通过 `@cev_fast_call_sqe`、`@cev_fast_ret_cqe`、`@cev_fast_yield`（均为 `(ptr %w, ptr %frame) -> void` 签名）闭环 `musttail` 尾跳：未超时时零原子指令、零 MPMC 环开销，直接在当前核本地 freelist 分配/回收并经 `scratch_sqe`/`scratch_cqe`（返回同步写 `parent->inbox`）直跳；当 `slice_budget` 归零且高精度单调时钟超过 `deadline_ticks`（默认 `200µs`）时，自动将驻留 QE / Frame 刷入 MPMC `SQ`/`CQ` 环并切回 `@cev_worker_next`。
- **现阶段工程取舍与边界（2026-12-23 拍板）**：
  - **hosted 信号桥接与库模式实例隔离（#30）**：OS 信号处理器无法接收用户指针参数，仅当 `CevRtConfig.install_signal_handlers = 1`（编译器生成的 hosted `main` 显式传入）时，运行时才注册全局信号处理器并通过原子全局指针桥接紧急退出；默认 `0`（库/嵌入模式）完全不触碰全局信号处理器与 `g_active_rt`，多个 `CevRt` 实例可并发运行且彼此隔离（由宿主自行协调信号）。
  - **Slab 内存底座（#32）**：2026-12-23 初版曾暂走标准对齐分配器（Windows `HeapAlloc`、POSIX `posix_memalign`）；自 Step 3b.0 起 `runtime/cev_os.c` 已全面切至自研零 CRT 的 `cev_mi_alloc`（底层走 `VirtualAlloc` / `mmap`），彻底移除 `HeapAlloc`/`posix_memalign` 依赖；待后续引入 guard page 硬需求时再扩展页保护属性。
  - **Frame 完成与回收顺序（#34）**：`cev_frame_complete` / `@cev_fast_ret_cqe` 严格保证 callee **先将返回载荷拷出至 `parent->inbox`（或 `sret`）再自回收当前 frame**；任何指向 callee 局部数据的借用/切片须在 frame 回收前消费完毕。

### 11.2 C FFI 三档显式执行模型与阻塞专门线程池（2026-12-21 初定，2026-12-23 升级为三档显式语法）

为消除裸 `extern fn` 语义模糊，FFI 强制要求显式标明执行档位（**禁止裸 `extern fn`，禁止 `extern await fn` 带函数体，禁止非 `extern` 的 `await fn`**）：

| 档位 | 语法形态 | 执行位置与机制 | 允许调用上下文 | 典型场景 |
|---|---|---|---|---|
| **1. 原地直调** | `extern sync fn f(...) T;`（或带 `{ ... }` 导出给 C 的回调） | 当前线程 OS 栈直接 `call ccc`（零线程切换、零入环） | `fn`、`sync fn`、`on_exit`、`--freestanding` | `memcpy`、`qsort` 回调、纯计算/非阻塞 C 接口 |
| **2. 池化阻塞** | `extern await fn f(...) T;`（仅声明，支持函数指针类型） | 在异步核上经 `CevRt` 阻塞专门线程池卸载并挂起 Frame；若当前已在 `is_dedicated == 1` 线程则直接原地 `call ccc` | `fn`（支持裸调、`await f()`、`await.all`/`await.any`/`spawn`）；`sync fn` 禁调 | 单次可能阻塞的 C/OS 库调用（不依赖跨挂起点线程亲和） |
| **3. 整块亲和卸载** | `@offload(foo(...))` + 函数首行 `@mode_require(offload);` | 将整棵调用子树发配到单个 `is_dedicated == 1` 专门线程连续执行；`@mode_require(offload)` 内部禁止 `std/time.sleep_ms` / `@__sleep_ms` 或其他切回异步核的挂起操作，保证 `errno`/TLS 连续性 | `fn`（`Debug`/`ReleaseSafe` 对间接调用附加运行期 `is_dedicated` 检查） | 跨多次阻塞 C 调用需共享同一 OS 线程 TLS/`errno` 或避免反复乒乓 |
- **实例级共享专门线程池（零双份编译，2026-12-21 拍板）**：所有核心 async Worker 共享 `CevRt` 实例名下同一个**按需懒启动**专门线程池（不按每条 async 线程私有拆分；未使用时 0 额外线程，`CevRtConfig.max_blocking_threads` 控制上限，严守 Q24 实例隔离）。每条专门线程挂载一个 `is_dedicated = 1` 且关闭时间片抢占的 `256B %CevWorker`——因此普通 Cev `fn` 无需双份编译即可在专门线程内经本地 `scratch_sqe/cqe` + `musttail` 连续执行；专门线程内再调任何阻塞 `extern await fn` 时检测到 `w->is_dedicated == 1` 直接原地 `call ccc`（将 N 次阻塞 C 调用合并为进出共 1 次跨线程），根任务返回时经 `COUNTED` 慢完成路径将 `CevCqe` 推回异步 `rt->cq`。
- **调用点提升 `@offload(...)` 与函数首行契约 `@mode_require(offload);`（2026-12-21 拍板，2026-12-23 补齐跨挂起单槽信箱亲和）**：`sync` 专指“留在当前线程原地跑、绝不切线程”；整块任务发配专门线程采用调用点前置内建 **`@offload(foo(a, b))`**（若当前已在 `is_dedicated == 1` 专门线程内则直接原地继续执行，防池满自锁）。**跨挂起线程亲和边界**：① `@offload` 的**直接调用子树**在发生挂起（`std/time`、`std/fs`、`extern await fn`、`await.all`、`await.any`、嵌套 `@offload`）后，经该专门线程私有单槽信箱（`CEV_FRM_F_DEDICATED`）恢复，**保证回到同一 OS 线程**且完成后归还阻塞池（不劫持为全局 worker）；② **`errno` 不保证跨挂起保留**（挂起等待期间运行时 `cond_wait`/系统调用可能改写 `errno`）；③ `@offload` 内经 `spawn` / `await.all` / `await.any` 派生的子任务在核心异步 worker 上并发执行，**不继承专门线程亲和**；④ 若上述子任务再发起新的 `@offload`，受阻塞池 `max_blocking_threads` 容量约束（而直接嵌套 `@offload`、`extern await fn` 与 `--io=offload` 均在当前专门线程原地执行，即使 `max_blocking_threads == 1` 亦绝不自锁）。对要求必须在专门线程连续执行的普通 `fn`（如跨多次 C 调用依赖同一 OS 线程 `errno`/TLS，或防大批量阻塞 C 调用误在异步核逐次乒乓），支持在**函数体首行**写参数化契约 **`@mode_require(offload);`**：编译期静态拦截 `sync` 上下文调用及从异步入口未经 `@offload` 直达的静态调用链；运行期对函数指针间接调用做 `w->is_dedicated` 检查（**安全模式策略**而非语言不变量：`Debug` 与 `ReleaseSafe` 触发 trap，`ReleaseFast` 与 `ReleaseSmall` 剥离为 0 指令；编译期静态检查在全部四档永远生效）。
- **外部声明 vs 导出 `ccc` 回调定义（2026-12-21 拍板）**：统一以是否携带函数体 `{ ... }` 区分——无函数体（`;`）为外部 C 函数声明，带函数体（`{ ... }`）为由 Cev 实现、按原生 `ccc` ABI 导出（可传给 `qsort` 等 C 接口）的回调函数定义。
- **同步上下文反向呼叫异步世界的两大原语（2026-12-21 拍板，2026-12-23 落地 ①）**：① **脱离原语 `spawn foo(...)`**（普通 `sync fn` 内通过 worker TLS `cev_os_current_worker()` 获取当前 `CevWorker` 并向 `CevRt` 投递 `DETACHED` SQE 后立即返回；脱离 Cev 运行时线程调用直接 trap；编译器在 sema 阶段对 `sync fn` 调用图做静态 `uses_spawn` 传播，编译期禁止导出回调 `extern sync fn ... { ... }` 与 `on_exit` 直接或间接可达 `spawn`，`--freestanding` 同样编译期禁止）；② **阻塞等待原语 `rt.block_on(...)`**（待后续落地：在非核心 Worker OS 线程栈上休眠等 CQE，严禁在核心异步 Worker 上调用以防自锁）。

### 11.3 CFG-MIR 中间层、Track 2 稀疏预算与显式大栈（2026-12-21 拍板）

- **Sema → 极简 CFG-MIR → `frame_plan` / `codegen_ll`**：在语义分析与后端之间引入非 SSA、基于 place/basic-block 的极简 CFG-MIR（`compiler/core/mir.h`、`mir_lower.c`、`mir_dump.c`，CLI 支持 `cevc --dump-mir`）。所有 `defer` 展开、短路求值、具名 `break`/`continue`、复杂左值求值顺序与挂起点（`MIR_TERM_YIELD` / `MIR_TERM_CALL_SUSPEND`）均在 `mir_lower.c` 一次性降级为显式控制流图；`frame_plan` 与 `codegen_ll` 共同消费同一份 `MirFn`，彻底消除 AST 镜像遍历。
- **CFG 支配树自然循环与边级 spill/reload**：`frame_plan` 直接在 `MirFn` CFG 上运行标准数据流活跃性分析、Cooper-Harvey-Kennedy 迭代支配树与自然循环识别，生成精确的 `edge_spills` / `edge_reloads`（覆盖 preheader 外提、loop-exit 下沉与具名 `break :outer` 跨层跳出边），`codegen_ll` 通过按需生成的 `edge_<from>_<to>` trampoline 块落盘，影子槽标量读写按 `min(align, 8)` 自然对齐。
- **Track 2 栈/堆稀疏预算表与 Runtime 显式大栈**：`frame_plan` 引入 4 档稀疏目标预算配置表（`DESKTOP` 默认：`shadow_max=32B`、`alloca_only_max_slot=32 KiB`、`step_budget=64 KiB`、`recommended_worker_stack=4 MiB`；另有 `SERVER` / `EMBEDDED` / `TINY_MCU` 档位，未填字段按档位回退），不跨挂起点的中大型局部对象优先留在 Worker 临时栈，超预算才降级至 `%Frame` 固定字段。`CevRtConfig` 同步新增 `worker_stack_size` 与 `blocking_stack_size`（默认均 4 MiB；Windows 走 `STACK_SIZE_PARAM_IS_A_RESERVATION` 虚址保留按需提交，POSIX 走 `pthread_attr_setstacksize`），Runtime 统计通过 `CEV_RT_STATS` 条件编译与 CLI `--rt-stats`/`--no-rt-stats` 控制（`Debug`/`ReleaseSafe` 默认开启、`ReleaseFast`/`ReleaseSmall` 默认关闭，关闭时剥离 `cev_os.c` 与 `cev_rt.c` 热路径全部计数指令；开启时采用单写者 relaxed 原子无 `lock` 读写，支持运行期近似快照与静止期精确聚合），且 `CevWorker`/`CevRt`/`CevRtStats` 布局与 `cev_rt_get_stats` 导出符号在开关两态下保持 100% 二进制 ABI 兼容（支持 Windows EXE/DLL 与 Linux 可执行文件/`.so` 混接）。
- **Windows 零 CRT 原生路线与分阶段 C 工具链策略（2026-12-21 拍板）**：① **纯 Cev 程序（无 C FFI）**：参考 Zig 路线，Windows 侧直接调用官方稳定 ABI 的 `kernel32.dll`（`CreateThread` / `SRWLOCK` / `CONDITION_VARIABLE` / `VirtualAlloc` / `HeapAlloc` / `WriteFile` / `QueryPerformanceCounter` / `ExitProcess`，避免非公开 `ntdll` syscall 触发 EDR 误报与版本风险），配合极简入口桩与最小 `compiler-rt` 子集实现零 CRT、零 `vcruntime140.dll` / `ucrtbase.dll` 依赖，彻底消除静态 MSVC CRT 带来的 100 KB+ 体积底噪。② **带 C FFI / `--c-src` 场景分两阶段**：v0/v1 阶段暂不在仓库内自维护全套 C 工具链，driver 默认探测 `clang`（`zig cc` 兜底，仅接受能编译文本 LLVM IR 的后端，`Debug` 档下用户 Cev IR 按 `-O0` 编译而 `runtime/` 按 `-O2` 编译以兼顾调试体验与调度性能；Windows 侧链接 libc 时走动态 `ucrtbase.dll` + 静态 `libvcruntime.lib` 的 Hybrid CRT，避免 `vcruntime140.dll` 分发依赖并保证跨 EXE/DLL 堆一致）；待语言成型构建独立发行版时，再采用 **Zig 精简过的 `mingw-w64` 头文件/CRT（ZPL 2.1 / Public Domain / MIT） + 标准 `.def`（或预生成 `.lib`） + LLVM 上游 `compiler-rt` & `libunwind`（Apache-2.0 WITH LLVM-exception）** 打包零 GPL 传染的自包含交叉编译底盘（不搬运 Zig 的 `.zig` 版 `compiler_rt` 与私有压缩 `.def` 格式），不做 `ucrt` 运行期 fallback `msvcrt`，32 位 Windows 历史包袱亦不纳入 64-bit 主线基线。
- **去 CRT 解耦、`freestanding` 模式与 `rt-core` / `rt-machine` 依赖倒置（2026-12-21 拍板）**：① **CRT 与 C FFI 解耦**：不因出现 `--c-src` 或 `extern` 声明自动隐式塞入 CRT（兼容 Windows 无 CRT C 程序与 freestanding C）；是否链接 libc 由显式开关 `--link-libc` 声明，未声明时若存在未解析 libc 符号则在链接期直接报错（fail-fast；*[当前实现状态]* `--link-libc` 目前仅在 Windows 侧生效，Linux hosted 目标当前默认链接宿主 libc，零 libc `_start` 垫片延后见 `TODO.md`）。② **依赖倒置两层架构**：将运行时正式拆为平台无关的 **`rt-core`**（`cev_rt.c` + `cev_rt.h` 契约，本身即 freestanding，向下仅依赖 10 个 `cev_os_*` 钩子）与可替换的 **`rt-machine`**（平台适配层）：Hosted 内置三套后端——**`rt-machine-win32`**（纯 `kernel32.dll`，未来接 IOCP / I/O Rings）、**`rt-machine-linux`**（Linux 一等公民原生实现：`io_uring` + `futex` + `mmap`，不受 POSIX 最低公分母拖累）、**`rt-machine-posix`**（macOS / BSD 等通用 POSIX 兜底：`pthread` + `mmap` + `kqueue`/`poll`）；**`--freestanding`** 下允许用户直接用 Cev `sync fn`（或 C）自写 `rt-machine` 钩子将异步调度跑在裸机/MCU/内核态（单核 MCU 可用静态池 + `wfi` 零堆零锁运行），或以 **`--runtime=none`** 彻底剥离调度器仅用 `sync fn` 编写 BIOS/UEFI/引导程序。③ **最小底座分配器与用户态分配器分层**：`rt-machine` 最小底座仅提供基于 OS 页（`VirtualAlloc`/`mmap`）的极简 slab/oversize 分配，不硬绑 `mimalloc`；用户态通用堆（如 `Arena`、`FixedBuffer`、`SmpAllocator` 或可选 `mimalloc`）留给 `std` 按需插拔。
### 11.4 正交双轴（`--runtime=` / `--io=`）、通用 IO 通道与 `std/fs` 第一刀规格（2026-12-22 拍板）

- **正交双轴与单二进制分发契约**：将“OS 平台底座”与“异步 IO 完成引擎”彻底解耦为两条正交轴：
  - **轴一 `--runtime=auto|win32|posix|none`**（`-DCEV_RT_BACKEND=...`，`--freestanding` 等价 `none`，兼容旧别名 `hosted`→`auto`）：仅负责平台底座（线程、park/wake、页分配、OS 信号、定时器底座）。
  - **轴二 `--io=auto|io_uring|iocp|offload`**（`-DCEV_IO_ENGINE=...`，未来可扩展 `epoll`/`kqueue`）：负责异步 IO 完成引擎。`--io=auto`（默认）面向单二进制分发——Linux 同时编入零 `liburing.so` 依赖的 raw-syscall `io_uring` 与 `offload` 兜底，在 `cev_rt_init()` 启动期一次性探测（`ENOSYS`/`EPERM`/`EACCES` 无缝降级且通过 `CevRtStats` 引擎计数可观测）；Windows 走 `iocp`；显式指定不可用引擎直接报错、绝不静默降级；**目标平台与 `--runtime`/`--io` 统一按 `--target`（未指定时回退宿主）交叉校验**：`--runtime=auto` 永远跟随目标平台，显式 `--runtime=win32|posix` 或 `--io=iocp|io_uring` 与目标平台不匹配时直接报错并提示正确 `--target` 组合（不再按宿主机宏判断）；`--runtime=none` / `--freestanding` 或任何不链接 hosted runtime 的模式（`-c`/`--emit-obj`、`--emit-ll`、`--dump-*`）下显式传入 `--io=...` 直接 CLI 报错。
  - *[当前实现状态]* 通用 IO 提交通道（`@__io_submit` + `CevIoReq`）与 `std/fs` 第一刀已全线落地：Linux 内置零 `liburing` 依赖的 raw-syscall `io_uring`（`cev_rt_init()` 启动探测，`ENOSYS`/`EPERM`/`EACCES` 自动回退 `offload`，关闭时由 `eventfd` 唤醒 poller；CI LLVM 22 格启用 `--require-io-uring` 强制验证），Windows 内置纯 `kernel32.dll` 原生 `IOCP`（带 `offload` 回退），`CevRtStats.io_engine_active` 与 `io_*_ops` 精确引擎计数已纳入 E2E 断言（`50_io_engine_exact`）；POSIX worker park 已采用无轮询阻塞 `pthread_cond_wait`（无 20ms 轮询，`sa_flags=0` 有意不设 `SA_RESTART`）。
- **通用 IO 提交通道（`CevIoReq` 内部 ABI）与四条不变量**：
  - 职责切分：环管理、CQE 收割、worker 唤醒、`active_tasks` drain 计数、紧急退出安全收尾与 `eventfd` 唤醒归 `rt`；具体 op 语义翻译（`read_at`/`write_at`、错误码映射、短读/EOF 呈现、`File` 句柄封装）归 `std`；裸 `io_uring_sqe`/NVMe/RDMA 直通保留在 `std/sys` 专用通道。
  - 通道最小字段：`op`（第一刀 `READ_AT`/`WRITE_AT`）、不透明 OS `handle`、`buf ptr + len`、显式 `offset`、`user_data`（frame 指针）、结果（`bytes` 或 OS 错误码）。
  - 四条语言级不变量：① **恰好一次 completion**（提交成功必有且仅有一个 CQE）；② **completion 是 happens-before 边**（提交前写对内核可见、CQE 到达后调用方才能碰 buffer，与 §14.1 内存模型并列）；③ **drain 计数包含在飞 IO**（含 detached `spawn` 发起的 IO，不归零则不进 `on_exit`）；④ **紧急退出跳过 drain 且不取消内核 op**（进程随即退出由 OS 回收）。
- **Buffer 冻结契约与不可取消保证（第一刀正式升格）**：
  - 调用方分配的 buffer 自提交起到 CQE 到达前处于**冻结态**（不得读写、释放或重复提交）；已提交 op **不可取消**。调用方若用 `await.any` + `std/time.sleep_ms` 做有界等待，输掉的 IO op 仍会自然完成、其 buffer 仍冻结至对应 CQE，竞速不释放 buffer。第一刀 IO 提交点以契约明文约定：`await` / `await.all` 形态下 caller frame 活到 op 完成，而在 `await.any` 竞速或 `spawn` 场景下，frame **不保护** detached 的在飞 op——调用方须自行确保 buffer 活到对应 CQE 到达（`spawn` 与 `await.any` 入口另有 §9 Route A 静态检查）。
- **`std/fs` 第一刀表面与 Package v1 范围**：
  - 第一刀先落单个标准包 `std/fs`（`IoError` 放包内，不提前猜 `std/core`；包级 `init`/`fini` 延后至首个需要包级状态的包如 `std/net`），Package v1 实现五件套：`cev.pkg` 解析、顶层 `const name = import "...";`、`pub` 可见性、跨包 mangling、按 `--target`（未指定时回退宿主）驱动的单平台后缀文件筛选（`*_linux.cev`/`*_win32.cev`/`*_macos.cev`/`*_darwin.cev`/`*_posix.cev`/`*_hosted.cev`；具体平台文件按同前缀覆盖 `_posix` 兜底，`_posix`/`_win32` 覆盖 `_hosted` 兜底，无 OS 目标如 `--target *-none-*` 或 `--freestanding` 仅加载无后缀文件）。
  - `std/fs` 核心 async 原语（随 Slice `[]T` v1 落地，缓冲区采用 `[] u8` / `[] const u8` 切片；路径统一为 UTF-8 `str`，含内嵌 `\0` 或非法 UTF-8 返回 `.Invalid(0)`，Win32 侧转 UTF-16 调 `CreateFileW`，POSIX 侧补 NUL 调 `open`/`openat`）：`open(path: str, opts: OpenOptions) File ! IoError`（采用正交 `OpenAccess { ReadOnly, WriteOnly, ReadWrite }` + `OpenDisposition { OpenExisting, CreateAlways, OpenOrCreate, CreateNew, TruncateExisting }` + `perm: u32`（POSIX 新建权限，0 表示默认 `0666` 受 umask 约束，Windows 忽略）+ `direct: bool` + `write_through: bool` 组成 `OpenOptions`，并辅以 `open_mode(path: str, mode: OpenMode)` 快捷函数，其中 `OpenMode { ReadOnly, WriteCreateTrunc, ReadWriteCreate }` 不放 `AppendCreate` 避免与显式 `offset` 打架；`direct: true` 对应 Linux `O_DIRECT` / Windows `FILE_FLAG_NO_BUFFERING` / macOS `F_NOCACHE`，`write_through: true` 对应 Linux `O_DSYNC` / Windows `FILE_FLAG_WRITE_THROUGH`；`direct: true` 下不做隐式 bounce/staging 拷贝，也不对不支持 `O_DIRECT` 的文件系统静默降级回 buffered——当内核返回 `EINVAL` / `ERROR_INVALID_PARAMETER` 且 `(buf_addr, offset, len)` 中任一项未按 512B 对齐时诊断为 `.Misaligned(code)`，其余情况映为 `.Invalid(code)`，由调用方显式决定是否回退；跨平台对齐内存分配与对齐算术归 `std/mem`）、`read_at` / `write_at` / `read_exact_at` / `write_all_at` / `close`（显式 `offset`，无共享文件游标；短读/短写/EOF=`.Ok(0)` 在 `read_at`/`write_at` 为正常 completion，`read_exact_at`/`write_all_at` 遇截断或零写分别返回 `.UnexpectedEof` / `.WriteZero`）。`File` 为不透明值包装（内嵌 OS `handle` 与原子 `state` 字：低 31 位为在飞 IO 计数、bit 31 为 `CLOSING` 位，全平台统一保证并发 `close` 返回 `.Busy(0)`、double-close 与 close 后读写确定性返回 `.Invalid(0)`；`move` 语义落地前按单所有权契约约定禁止按值复制活动句柄，不引入全局带锁句柄表）。
  - `IoError` 为带原始 OS 错误码（`i32`）或无载荷的枚举：`pub enum IoError { NotFound: i32, Permission: i32, Busy: i32, Invalid: i32, AlreadyExists: i32, Misaligned: i32, UnexpectedEof, WriteZero, Other: i32 }`（与扁平 `T ! E` + `CevCqe.tag` 直通，零双层解包，载荷仅 4B）；**有在飞 op 时 `close` 返回 `.Busy(0)`**，不隐式等待也不隐式取消。

### 11.5 显式内存分配器（`std/mem` Allocator 草案：Zig 接口层 + 精简 mimalloc 骨干）（2026-12-22 草案）

- **总体立场（无 GC、显式传递、双层正交）**：Cev 不引入垃圾回收（与 slab frame、completion buffer 所有权、确定性 drain、freestanding 零 CRT 冲突），而采用**显式分配器模型**。设计上将「接口与组合层」和「默认通用后端」解耦，分别借鉴 Zig 与 mimalloc（两者均为 MIT License，衍生或参考实现须完整保留相应许可证与归属声明）：
  - **接口与组合层（借鉴 Zig `Allocator`）**：
    - 统一使用显式传递的 `Allocator` 胖句柄（`ctx: ?.* anyopaque` + `vtable: .* const AllocatorVTable`），零隐藏全局分配，天然兼容 `--runtime=none` / `--freestanding`。
    - VTable 核心原语显式携带长度与对齐：`alloc(ctx, len, align) [] u8 ! AllocError`、`resize(ctx, buf, align, new_len) bool`（**严格仅做原地伸缩，绝不搬迁数据、绝不使旧指针失效**；返回 `false` 时由调用方自行 `alloc + copy + free`）、`free(ctx, buf, align) void`。因 `free` 显式传入 `len` 与 `align`，底层可省去传统 `malloc` 为反推块大小付出的额外查表与 padding 开销，并原生支持 `std/fs` Direct I/O 所需的扇区/页对齐缓冲分配。
    - **并发、零长与生命周期契约（2026-12-23 冻结）**：
      1. **并发与 `sync fn` 约束**：所有 vtable 原语均为 `sync fn`（绝不挂起；托管 OS 分配器可调用阻塞型 OS 原语）。`Allocator` 接口**默认不承诺并发安全（not concurrency-safe）**：`FixedBufferAllocator` / `ArenaAllocator` 不依赖 OS TLS，可随单个 async frame 按 §14.1 happens-before 边安全跨 worker 迁移，但禁止无同步并发调用；`PageAllocator` / `MiAllocator` 为**并发安全（thread-safe）**，可从任意 worker、`@offload` 线程或 C 回调线程安全并发调用。
      2. **零长分配（`len == 0`）**：`alloc(a, 0, align)` 仍校验 `align` 为 2 的幂，并返回**对齐的非空悬垂切片**（`ptr == align`、`len == 0`，不可解引用）；`free(a, buf, align)` 在 `buf.len == 0` 时为 no-op（仍校验 `align`）；`resize(a, buf, align, new_len)` 在 `buf.len == 0` 时返回 `new_len == 0`。
      3. **非零分配（`len > 0`）与失败不变性**：返回指针满足 `(ptr & (align - 1)) == 0`，内存内容**未清零**（需清零请显式调 `zero()`）；返回 `.OutOfMemory` 或 `.InvalidAlign` 时分配器状态保持不变。`ArenaAllocator` 在几何翻倍或 `min_chunk_size` 触发上游 OOM 时回退至精确 `needed` 尺寸再尝试，避免假 OOM。
      4. **`resize` 契约**：严格仅做原地伸缩。返回 `true` 后调用方活动切片更新为 `buf.ptr[0..new_len]`，后续 `resize`/`free` 必须传入 `new_len`（若 `new_len == 0` 则块缩为空，释放所得零长切片为 no-op，再释放旧 `buf` 为 UB）；bump 类分配器（`FBA`/`Arena`）缩小非末块时可返回 `true` 但不回收空间。返回 `false` 时原块及其内容保持不变。
      5. **`free` 与 UB 边界**：`buf` 必须是同一分配器返回的活动切片（或经成功 `resize` 更新后的切片），且 `align` 必须与 `alloc` 时严格一致。传入非法 `align`、外来指针、不匹配 `len`/`align` 或重复释放（double-free）均属**契约 UB**：非法 `align` 在 `Debug`/`ReleaseSafe` 下 trap；`FixedBufferAllocator` 在 `Debug`/`ReleaseSafe` 下提供轻量防御（拦截外来指针、越过 `end_index` 的释放以及借助 `last_freed_ptr` 拦截紧邻二次释放），但该防御**无法区分同址再分配（ABA：`alloc p -> free p -> alloc q -> free p`）**，不作为完整安全网承诺。`FBA` 释放末块仅将 `end_index` 回退至对齐后 `offset`，不回收前导对齐 padding。
      6. **`ctx` 寿命与对齐算术**：`Allocator` 借用 `ctx`，`ctx` 寿命须覆盖所有使用；按值复制有状态分配器（`FBA`/`Arena`）并重复 `deinit` 属 UB。`align_forward(addr, align)` 遵循 Cev 默认整数语义（`Debug`/`ReleaseSafe` 溢出 trap），可失败路径提供 `align_forward_checked(addr, align) usize ! AllocError`（非法对齐返回 `.InvalidAlign`，上溢返回 `.OutOfMemory`）。
    - 首批零外部依赖基础分配器：`FixedBufferAllocator`（纯栈/静态字节缓冲，freestanding 可用）、`ArenaAllocator`（线性 bump + 整体 reset/释放，适合请求级/批处理/临时文本处理）、`PageAllocator`（直调 OS 页原语 `VirtualAlloc` / `mmap`）。
  - **默认通用分配器骨干（借鉴 mimalloc 核心架构，剥离外部包袱）**：
    - 仅提取 mimalloc 的三条核心骨干，剥离其 C/C++ `malloc`/`realloc`/`posix_memalign` 兼容层、全局符号劫持、secure guard pages、huge OS pages、NUMA 及重型统计等外部包袱，目标以精简内核（约 500–800 行）支撑常规托管应用：
      1. **线程/Worker 局部页（Page）+ Size Class 分片**：本线程分配与本线程释放全走本地空闲链表，热路径零锁；
      2. **三链表模型（`free` / `local_free` / 原子无锁 `thread_free` LIFO）**：跨线程释放不加互斥锁，仅以原子 CAS 挂回所属页的 `thread_free`，由所属线程在缺槽时批量回收；
      3. **段对齐页头（Segment Alignment）**：向 OS 申请固定边界对齐的大段（如 64 KiB / 2 MiB），`free(ptr)` 通过位掩码 O(1) 定位段/页头，无需全局哈希表。
    - 与 `runtime/` 现有 worker-local slab 保持同一心智模型，后续可进一步探索按 Cev worker 槽位分片。
- **排期定位**：Slice `[]T` v1 已落地；`std/fs` 第一刀（§11.4）使用切片签名且不强依赖堆分配器，与 `std/mem` Allocator 解耦，可按需先后推进；随后 Allocator 与泛型共同解锁 `Vec` / `Map` 等标准容器，引用计数 + 弱引用（服务于 mailbox / 自持有异步结构）留待其后在 `std` 层补齐。

---

### 11.6 时间、硬件计数器与日期库切分（`std/time` / `std/cpu` / 预留 `std/date`）（2026-12-24 拍板）

- **`std/time`（可移植 OS 时钟 + 异步定时，零时区 / 零日历）**：
  - `Duration`（非负纳秒间隔 + 单位换算与饱和加减）；
  - `Instant`（单调时钟，`now()` / `elapsed()` / `duration_since()` / `monotonic_ns()`，由 `CLOCK_MONOTONIC` / `QueryPerformanceCounter` 支撑，防 NTP 跳变，与墙钟类型严格隔离）；
  - `Timestamp`（UTC Unix 纪元纳秒时间戳，`unix_now()` / `unix_secs()` / `unix_ms()` / `unix_us()` / `unix_ns()`，由 `CLOCK_REALTIME` / `GetSystemTimePreciseAsFileTime` 支撑，不引入任何日历或时区表）；
  - `sleep_ms(ms: u64)` 与 `sleep(d: Duration)`（封装 `@__sleep_ms`，可与 `await.any` / `await.all` / `spawn` 直接组合）。
- **`std/cpu`（底层硬件原语，托管与 `--freestanding` 均可用）**：
  - `ticks() u64`：封装内部内建 `@__read_cycle_counter()`，在 codegen 层直接内联发射 LLVM `@llvm.readcyclecounter()`（x86-64 `rdtsc`、AArch64 `cntvct_el0` 等），零跨 TU 调用开销；明确归属 `std/cpu` 而非 `std/time`（返回值仅为未校准的原始硬件单调 tick（非纳秒、非真实核心周期、无序列化屏障，且在 AArch64 如 Apple Silicon 24 MHz `CNTVCT_EL0` 下连续读取可能同值，因此公开接口命名为 `ticks()` 而非 `cycles()`）；待未来语言补齐内联汇编后可在 `std/cpu` 内部扩展序列化版本而不改变对外包边界）。不向用户语言表面暴露通用 `@llvm.*` 透传。
- **预留 `std/date`（暂未实现）**：未来按需提供纯 UTC 公历编解码（`Timestamp <-> (year, month, day, hour, min, sec)` 与 RFC 3339），零时区数据库。
- **永久不进 `std`**：IANA 时区数据库（TZDB）、夏令时规则与本地化日期格式一律留给第三方包，避免标准库发布周期与各国时区政策变更耦合。
