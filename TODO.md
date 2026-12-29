# Cev TODO（放行边界与后续演进待办）

> 与根目录 [`DESIGN.md`](DESIGN.md)（专题分章见 [`docs/design/`](docs/design/)）、[`DONE.md`](DONE.md) 并列维护，记录已明确“暂时放行”的工程边界及后续排期任务；已完成并验证的条目按规范原文归档至 `DONE.md`。
> 基线：GitHub Actions 9-job CI（Linux LLVM 19–22 含 LLVM 22 `--require-io-uring`、Windows Clang+MSVC 差分、macOS arm64 Homebrew LLVM、Alpine musl 静态构建、Linux ASan+UBSan 全范围、Linux TSan runtime+e2e）全套测试 `-Werror` 零警告通过（`reentrant fn`、`?T` niche、包级 `init()`/`fini()`、元组与多态 `inline fn`、`comptime fn` 与静态反射 `TypeNode`/`Node`、`std/mem`、`std/vec`、`std/str`、`std/buf`、`std/fmt`、`std/json`、`std/path`、`std/io`、`std/pipe`、`std/stdio`、`std/os`、`std/fs` `io_uring`/IOCP、`std/log`、`std/time`、`std/cpu`、hosted/embedded 信号隔离、`@offload` 挂起亲和性、`--sanitize` IR 插桩与 Debug/ReleaseSafe 运行时状态断言）。

---

## 1. 近期明确“放行”与边界待收口项

- [ ] **Linux 零 libc `_start` 垫片与 `--link-libc` 对齐**（`runtime/cev_os.c`、`compiler/cli/driver.c`）
  - 现状：POSIX worker park 已通过无轮询阻塞 `pthread_cond_wait` 实现真阻塞唤醒（Linux `io_uring` poller 另有专用 `eventfd` 关闭唤醒），且 `runtime/cev_os.c` 已全面切至 `cev_mi_alloc` 去除 `malloc`/`HeapAlloc` 依赖；Linux hosted 目标当前仍依赖宿主 libc 提供 `pthread`/syscall 封装，`--link-libc` 仅在 Windows 侧生效。
  - 待办：后续按需评估 Linux 零 libc `_start` 垫片与 raw `clone`/`futex` 线程层。

- [ ] **`@mode_require(offload)` 静态调用图 C 回调边界扩展**（`compiler/core/sema.c` Pass 3）
  - 现状：已覆盖 `main`、全部 `spawn`/`await.all`/`await.any` 目标及无 `main` 库函数入口；间接函数指针由 `Debug`/`ReleaseSafe` 运行时入口检查兜底。
  - 待办：待 `rt.block_on(...)` 落地后，将经 `extern sync fn` C 回调反向桥接进入异步世界的入口一并纳入静态 BFS 根集合；按需评估未来是否扩展其它 mode。

- [ ] **Worker 纯计算超长循环的“尊重放行”边界**（`DESIGN.md` §13.1）
  - 现状：`cev_fast_call_sqe` / `cev_fast_ret_cqe` 仅在调用/返回与 `@yield()` 边界检查时间片；函数内部无调用、无 `@yield()` 的纯算术死循环或超长循环不插编译器轮询桩。
  - 说明：按系统级语言零隐藏税原则刻意放行；长耗时 CPU 任务由调用方显式 `@offload(...)` 或函数首行 `@mode_require(offload);` 约束。仅在未来真实基准/调度需求明确时再评估可选安全模式抢占桩。

- [ ] **运行时配置三层模型：`cev.pkg` 默认配置 + 可选前导启动钩子（与 `on_exit` 对偶）**（`cev.pkg`、`compiler/core/codegen_ll.c`、`runtime/cev_rt.h`）
  - 现状：`CevRtConfig` 已包含 `num_workers`、`sq_capacity`、`cq_capacity`、`timeslice_us`、`max_blocking_threads`（`soft_cap`）、`max_blocking_hard_cap`（`hard_cap`）与 `blocking_idle_timeout_ms`，零值统一按可用逻辑核数自动估算；生产运行时坚持零隐式 `getenv`；嵌入/库模式下 C 宿主自持 `main` 调 `cev_rt_init(&rt, &cfg)` 已打通（大宿主进程需由调用方显式限流，已在 `runtime/cev_rt.h` 注释警示）。
  - 待办：① **层 1（包清单静态默认）**：在 `cev.pkg` 中支持分别声明作为库被嵌入时的默认 `CevRtConfig` 与 `main` 独立入口时的默认 `CevRtConfig`；② **层 2（可选纯同步前导启动钩子）**：评估与 `sync fn on_exit(code: i32) i32` 严格对偶的前导钩子（如 `sync fn on_configure(cfg: .* RtConfig)`，在 `cev_os_set_process_args` 之后、`cev_rt_init` 之前调用，同级纯 `sync`/禁 `spawn` 静态护栏），让独立程序自行解析 CLI/环境变量修改 `CevRtConfig` 而无需 runtime 引入隐式 `getenv`；③ **测试矩阵升级**：前导启动钩子落地后，将当前位于 `tests/runtime/test_rt_mpmc.c` 的并发参数配置扫描矩阵扩展/迁移至使用该可选前导钩子，直接驱动 `.cev` e2e 并发用例扫多组 `num_workers`/`timeslice_us`/`sq_capacity`。

- [ ] **C FFI 聚合类型按值跨界拦截放行**（`compiler/core/sema.c` `check_c_abi_type`、`DESIGN.md` §11）
  - 现状：`extern` 边界当前拒绝按值传/返 `str`、数组、带载荷 `enum` 与 `struct`（要求显式传指针 `.* T` 与 `.ptr`/`.len`）；bodyless `extern sync fn` 已支持 C 可变参数调用 `...`（Step 3D-1）。
  - 待办：若后续需直连按值传小结构体的 C 库，需在 `codegen_ll` 补齐目标平台 C ABI 前端分类降级（Win64 `<= 8B` 整数寄存器 / `> 8B` 隐式指针 vs SysV x86_64 eightbyte 拆分）；同步评估 `extern union` 裸联合体与 C11 匿名成员 FFI 边界提升。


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

- [ ] **`move` 语义（与线性资源边界联动）**（`DESIGN.md` §8–§9）
  - 已有 `std/mem` 分配器与 `std/fs.File`（当前按单所有权契约约定、未引入借用检查器）；待扩展 `stream` / socket 等更多线性资源句柄时，统一在 `spawn` / `await.any` 与所有权转移边界落地 `move` 语义及 use-after-move 静态检查。

- [ ] **同步世界反向阻塞桥 `rt.block_on(...)`**（`DESIGN.md` §11.2）
  - 在非核心 Worker OS 线程上投递 SQE 并阻塞等 CQE（带核心异步 Worker TLS 自锁检测 panic）。

- [ ] **Pipe / Stream 后续演进：膨胀型 MITM 流式编解码模板与 `stream.stop()`**（`DESIGN.md` §5.2 / §9 / §13.10）
  - 现状：统一两阶段 Push/Pull 管线 `std/pipe`（`pipe.Node`）与四个单节点编译期模板壳子（`source` / `tap` / `transform` / `drain` + `noop_flush`）及全双工范式示例 `examples/duplex_actor.cev` 已落地；其中 `transform` 刻意限定为无残余缓冲的 1:1/收缩型变换。
  - 待办：① 待 `std/base64` / 压缩等出现 2–3 个真实单向膨胀/跨块分帧/带 EOF 尾块编解码需求后，按需评估新增零分配帧内持久化双缓冲 MITM 模板（如 `pipe.codec`，采用 `(src, dst, is_eof) -> (consumed, produced) ! io.IoError` 契约，不污染轻量 `pipe.transform`）；② 坚持无 task cancellation 原则，按需补齐向 source 注入 EOF completion 的 `stream.stop()`。

- [ ] **控制流与块清理收尾**（`DESIGN.md` §18 Q25）
  - 具名 `switch` 的 `continue :label val`（Milestone 4 延后项）。
  - 跨挂起点具名块清理链完善。

- [ ] **Runtime 两级队列与原生 OS 异步 I/O 环**（`DESIGN.md` §11.1 / §18 Q2）
  - 每核 Local SQ/CQ + Global 溢出两级队列及偏好 Hint。

---

## 3. 按需评估（暂缓语法糖）

> 开发 `std` 与示例时遇到重复语法摩擦不顺手加糖，先在此登记具体调用方痛点，累计 ≥2–3 个真实刚需场景后再统一评估立项。

- [ ] **同型可变参数切片糖 `args: ...T`**（2026-12-29 Step 3D 拍板暂缓）
  - 现状：普通 `fn` / `sync fn` 统一使用显式切片 `[] const T`，多态 `inline fn` 已有异构元组包 `args...`；当前全仓零刚需，暂不引入 `args: ...T` 与 `xs...` 展开糖。

- [ ] **嵌套枚举/Result 模式匹配（如 `case .Ok(.Bytes(n)):`）**（2026-12-29 登记，对应 `pattern-tuple` Step 2）
  - 现状：`switch` 当前仅支持单层变体解构；遇到 `T ! E` 嵌套带载荷枚举时，被迫手写双层 `switch` 并重复 `else` 分支。
  - 已积累真实调用方痛点（≥3 处）：`std/pipe/pipe.cev`（多处 `Reply ! io.IoError` 分发）、`examples/duplex_actor.cev`（`rx_port`、`duplex_drain`）、`std/fs`（内部结果分发）；后续评估 `pattern-tuple` Step 2 时一并立项。
