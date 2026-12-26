# Cev TODO（放行边界与后续演进待办）

> 与根目录 [`DESIGN.md`](DESIGN.md)、[`DONE.md`](DONE.md) 并列维护，记录已明确“暂时放行”的工程边界及后续排期任务；已完成并验证的条目按规范原文归档至 `DONE.md`。
> 基线：Windows + Alpine Linux (musl) + Debian 12 (glibc, Clang 19/22) + GitHub Actions（Linux LLVM 19–22 + Windows + macOS arm64）全套测试 `-Werror` 零警告通过（`36/36` syntax、`126/126` sema、`13/13` runtime、`133/133` e2e、`246/246` IR alloca-entry lint；`std/mem`、`std/fs` `io_uring`/IOCP、hosted/embedded 信号隔离、`@offload` 挂起亲和性）。

---

## 1. 近期明确“放行”与边界待收口项

- [x] **Phase A：显式内存分配器 `std/mem`（已完成，`DESIGN.md` §11.5，详案见 `docs/step3-mem-and-io-plan.md`）**
  - 三层架构：平台相关对齐页底座（Win32 `VirtualAlloc` / POSIX `mmap` 裁边对齐）+ 平台无关切分层（纯 Cev `FixedBufferAllocator` / `ArenaAllocator` + 纯 C11 自写零 CRT 精简 mimalloc 三骨干 `runtime/cev_alloc.c`）+ `Allocator` 胖句柄接口（`ctx` + `vtable{alloc, resize, free}`），为 Direct I/O 4096B 对齐缓冲及后续标准容器提供底座。

- [x] **Phase B（Step 3）：`CevIoReq` 通道（`offload` / `io_uring` / `IOCP`）+ `std/fs` 第一刀（紧随 Phase A，`DESIGN.md` §11.4）**
  - Step 3a / 3a.1（已完成，Win + Alpine 双平台验证通过）：`@__io_submit` + `CevIoReq` + `offload` + `std/fs`（正交 `OpenAccess`/`OpenDisposition`/`perm` + `open_mode` 便捷封装、`IoError` 含 `AlreadyExists`/`UnexpectedEof`/`WriteZero`/`Misaligned` 失败后诊断、全平台 `File` 原子 `state` 防 `close` 竞态）。
  - Step 3b.0 / 3b（已完成，Win + Alpine 双平台验证通过）：`runtime/cev_os.c` 全量切至 `cev_mi_alloc`；Linux raw-syscall `io_uring`（零 `liburing` / 零 `linux-headers`，`--io=auto` 优先探测并支持回退，`--io=io_uring` 严格模式）+ `eventfd`/self-pipe 替换 POSIX 20ms park 轮询。
  - Step 3c（已完成，Win + Alpine 双平台验证通过）：Windows 原生 IOCP 引擎（零 CRT，纯 `kernel32.dll`，`--io=auto` 优先 IOCP 并支持回退，`--io=iocp` 严格模式，按需懒启动单 poller 线程）。

- [ ] **Linux 零 libc `_start` 垫片与 `--link-libc` 对齐**（`runtime/cev_os.c`、`compiler/cli/driver.c`）
  - 现状：POSIX worker park 已通过 `eventfd`/self-pipe 实现零轮询真阻塞唤醒，且 `runtime/cev_os.c` 已全面切至 `cev_mi_alloc` 去除 `malloc`/`HeapAlloc` 依赖；Linux hosted 目标当前仍依赖宿主 libc 提供 `pthread`/syscall 封装，`--link-libc` 仅在 Windows 侧生效。
  - 待办：后续按需评估 Linux 零 libc `_start` 垫片与 raw `clone`/`futex` 线程层。

- [ ] **`@mode_require(offload)` 静态调用图 C 回调边界扩展**（`compiler/core/sema.c` Pass 3）
  - 现状：已覆盖 `main`、全部 `spawn`/`await.all`/`await.any` 目标及无 `main` 库函数入口；间接函数指针由 `Debug`/`ReleaseSafe` 运行时入口检查兜底。
  - 待办：待 `rt.block_on(...)` 落地后，将经 `extern sync fn` C 回调反向桥接进入异步世界的入口一并纳入静态 BFS 根集合；按需评估未来是否扩展其它 mode。

- [ ] **CLI 额外 C 源文件 `--c-src` 固定上限（16 个）**（`compiler/cli/main.c:228-232`）
  - 现状：当前 CLI 临时放行最多 16 个 `--c-src <file.c>` 直链输入。
  - 待办：后续接入自研 Project Builder（`DESIGN.md` §6 / §18 Q23）时取消固定数组上限，并纳入内容 hash 增量构建管线。

- [ ] **Worker 纯计算超长循环的“尊重放行”边界**（`DESIGN.md` §13.1）
  - 现状：`cev_fast_call_sqe` / `cev_fast_ret_cqe` 仅在调用/返回与 `@yield()` 边界检查时间片；函数内部无调用、无 `@yield()` 的纯算术死循环或超长循环不插编译器轮询桩。
  - 说明：按系统级语言零隐藏税原则刻意放行；长耗时 CPU 任务由调用方显式 `@offload(...)` 或函数首行 `@mode_require(offload);` 约束。仅在未来真实基准/调度需求明确时再评估可选安全模式抢占桩。

- [ ] **包级 `CevRtConfig` 默认配置（库模式 vs `main` 可执行入口）**（`cev.pkg`、`compiler/core/codegen_ll.c`）
  - 现状：`CevRtConfig` 已包含 `num_workers`、`max_blocking_threads`（`soft_cap`）、`max_blocking_hard_cap`（`hard_cap`）与 `blocking_idle_timeout_ms`，零值统一按可用逻辑核数自动估算；库嵌入大宿主进程时需由调用方显式限流（已在 `runtime/cev_rt.h` 注释警示）。
  - 待办：后续在包清单中支持分别声明作为库被嵌入时的默认 `CevRtConfig` 与 `main` 独立入口时的默认 `CevRtConfig`。

- [ ] **C FFI 聚合类型按值跨界拦截放行**（`compiler/core/sema.c` `check_c_abi_type`、`DESIGN.md` §11）
  - 现状：`extern` 边界当前拒绝按值传/返 `str`、数组、带载荷 `enum` 与 `struct`（要求显式传指针 `.* T` 与 `.ptr`/`.len`），且暂不支持 C 可变参数 `...`。
  - 待办：若后续需直连按值传小结构体的 C 库，需在 `codegen_ll` 补齐目标平台 C ABI 前端分类降级（Win64 `<= 8B` 整数寄存器 / `> 8B` 隐式指针 vs SysV x86_64 eightbyte 拆分）；同步评估 `extern union` 裸联合体、C11 匿名成员 FFI 边界提升以及可变参数 `...`。


- [ ] **编译器全分支 `return` 后死代码 / unreachable 诊断警告（P2，不阻断主线）**
  - 现状：sema 已支持穷尽 `switch` 各分支均 `return` 时无需尾随 `return`，但若手写多余尾随 `return` 目前静默忽略。
  - 待办：后续在 MIR/sema 补齐 unreachable statement 警告。

- [ ] **测试文档卫生（P2，不阻断主线）**
  - 将 `Language guarantee` / `Compiler implementation note` 双段头注释推广至剩余 e2e 文件（`14`/`15`/`19`/`23`/`27`）；按需为 `run_e2e_tests.py` 增加 `--only=lang|compiler` 过滤参数。

- [ ] **Apple Silicon 128B cache line 伪共享评估与微基准（P2，纯性能项，不影响正确性）**（`runtime/cev_rt.h`、`runtime/cev_os.c`、`runtime/cev_rt.c`）
  - 现状：`CevRing` 当前按 64B 缓存行隔离 `enqueue_pos`（0..64）与 `dequeue_pos`（64..128），在 128B cache line 的 Apple Silicon 上两者落入同一缓存行；`ring->slots` / `ring->seqs`（SoA `uint64_t[]`，相邻 16 槽共用一条 128B 线）与 `CevWorker` 数组当前按 64B 对齐。
  - 三条候选路线对比（留待真机 Apple Silicon 实测取舍）：① 保持紧凑 **SoA**（低竞争/批量扫省内存、L1 密度高，配合未来每核 Local 队列后 Global 环竞争大幅下降）；② **AoS 128B 每槽**（`seq` 塞入 128B padding，单次操作 2→1 cache miss 且消灭相邻槽伪共享，SQE 64B 膨胀 ~1.8× 较划算，但 CQE 32B 塞 88B pad 膨胀 ~3.2×）；③ **Index striding / swizzling**（零内存膨胀打散逻辑相邻槽位到不同 128B 线，牺牲顺序批扫局部性）。
  - 待办：后续在真机 Apple Silicon 上用独立 MPMC 乒乓微基准量化三条路线收益（不进 CI 必过门禁）；若调整 `CevRing` 布局需同步更新 `compiler/core/rt_abi.h` 偏移（`cev_rt.c` 直接 `#include "cev_rt.h"` 自动继承布局）并 bump `CEV_RT_ABI_VERSION`。

---

## 2. 后续核心演进路线

- [ ] **包级 `global struct` 单例与 `init`/`fini` 逆拓扑序生命周期**（`DESIGN.md` §5 / §6.1 / §10）
  - Package v1（`cev.pkg`、`import`、`pub`、子目录递归、单平台后缀）与单文件 `on_exit` 已落地归档；后续补齐 `global struct` 进程级单例以及按拓扑序/逆拓扑序执行的 `await pkg.init()` / `await pkg.fini()`（汇合条件：`fini` 完成 ∧ `active_tasks == 0`）。

- [ ] **`move` 语义（延后至首个非 POD owned 资源落地时一并实施）**（`DESIGN.md` §8–§9）
  - 待引入堆分配器 / 堆 buffer、`stream` 或 OS fd 等线性资源句柄后，统一在 `spawn` / `await.any` 与所有权转移边界落地 `move` 语义及 use-after-move 静态检查（避免在纯 POD 阶段空转）。

- [ ] **同步世界反向阻塞桥 `rt.block_on(...)`**（`DESIGN.md` §11.2）
  - 在非核心 Worker OS 线程上投递 SQE 并阻塞等 CQE（带核心异步 Worker TLS 自锁检测 panic）。

- [ ] **Pipe / Stream 与 `stream.stop()`（唯一停止机制）**（`DESIGN.md` §5.2 / §9）
  - 坚持全语言**无 task cancellation** 原则；落地基于可重入 frame 的 source / filter / drain 管道与 `stop()`（向 source 注入 EOF completion）。

- [ ] **控制流与块清理收尾**（`DESIGN.md` §18 Q25）
  - 具名 `switch` 的 `continue :label val`（Milestone 4 延后项）。
  - 跨挂起点具名块清理链完善。

- [ ] **两阶段错误处理 Phase 1：动态 handler 搜索 / fixer（延后至 `std` 真实 IO 稳定后）**（`DESIGN.md` §10 / §18 Q8）
  - 扁平 `T ! E` + `CevCqe` 直通、`expr!`、`errdefer` 与 must-use 已全部落地归档；待 `std` 真实 IO 跑通后，再评估增量挂入动态 handler 搜索（并配合静态空 handler 链零开销消除）。

- [ ] **Runtime 两级队列与原生 OS 异步 I/O 环**（`DESIGN.md` §11.1 / §18 Q2）
  - 每核 Local SQ/CQ + Global 溢出两级队列及偏好 Hint。
