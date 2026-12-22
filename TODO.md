# Cev TODO（放行边界与后续演进待办）

> 与根目录 [`DESIGN.md`](DESIGN.md)、[`DONE.md`](DONE.md) 并列维护，记录已明确“暂时放行”的工程边界及后续排期任务；已完成并验证的条目按规范原文归档至 `DONE.md`。
> 基线：Windows + Alpine Linux (musl) 双平台全套测试零警告通过（正交双轴 `--runtime=auto|posix|win32|none` + `--io=auto|io_uring|iocp|offload`、`on_exit` + 两阶段信号紧急退出、`main`/`on_exit` 禁止显式调用、`CLOCK_MONOTONIC` 条件变量）。

---

## 1. 近期明确“放行”与边界待收口项

- [ ] **Package v1 + `T ! E` 错误处理 v1 + `std` 首批标准包（下一阶段主线）**
  - Package v1：`cev.pkg`（极简 `key = "value"` 先含 `name`）、单平台后缀文件筛选（`*_linux.cev` / `*_win32.cev` / `*_posix.cev`）、`pub` 可见性、顶层 `const name = import "...";`、跨包符号 mangling、`init()`/`fini()` 接入 `on_exit` 退出管线。
  - 两阶段错误处理 v1：`T ! E` 错误联合语法、后缀 `expr!` 解包传播、不可嵌套检查（`(T ! E1) ! E2` / `expr!!`），静态空 handler 链零开销值化消除。
  - `std` 首批包：`std/core`、`std/time`（迁出 `@sleep_ms`）、`std/fs`（`read_at`/`write_at`）、`std/net`（`TcpListener`/`TcpStream`）。

- [ ] **原生异步 IO 引擎（`--io=auto|io_uring|iocp|offload`）与 `CevIoReq` 通道**（`DESIGN.md` §11.3 / `runtime/cev_os.c`）
  - 现状：`--io=auto` 当前运行 `offload` 兜底；`--io=io_uring` 与 `--io=iocp` 在 CLI 层友好报错。
  - 待办：在 `rt` 落地通用 `CevIoReq` 提交通道、Linux raw-syscall `io_uring`（含 `cev_rt_init()` 启动探测与 `ENOSYS`/`EPERM`/`EACCES` 自动降级 `offload`）与 Windows IOCP 引擎。

- [ ] **POSIX worker park 20ms 轮询替换与 Linux 零 libc `_start` 垫片**（`runtime/cev_os.c`、`compiler/cli/driver.c`）
  - 现状：POSIX worker park 因信号处理器不可调用 `pthread_cond_signal`，暂用 20ms `CLOCK_MONOTONIC` timedwait 轮询紧急退出（Windows 侧为真等待）；Linux hosted 目标当前默认链接宿主 libc，`--link-libc` 仅在 Windows 侧生效。
  - 待办：POSIX 侧改用 self-pipe / `eventfd`（或 `io_uring`）实现零空转真阻塞唤醒；后续按需补齐 Linux 零 libc `_start` 垫片与 `--link-libc` 对齐。

- [ ] **`@mode_require(offload)` 静态调用图 C 回调边界扩展**（`compiler/core/sema.c` Pass 3）
  - 现状：已覆盖 `main`、全部 `spawn`/`await.all`/`await.any` 目标及无 `main` 库函数入口；间接函数指针由 `Debug`/`ReleaseSafe` 运行时入口检查兜底。
  - 待办：待 `rt.block_on(...)` 落地后，将经 `extern sync fn` C 回调反向桥接进入异步世界的入口一并纳入静态 BFS 根集合；按需评估未来是否扩展其它 mode。

- [ ] **CLI 额外 C 源文件 `--c-src` 固定上限（16 个）**（`compiler/cli/main.c:228-232`）
  - 现状：当前 CLI 临时放行最多 16 个 `--c-src <file.c>` 直链输入。
  - 待办：后续接入自研 Project Builder（`DESIGN.md` §6 / §18 Q23）时取消固定数组上限，并纳入内容 hash 增量构建管线。

- [ ] **Worker 纯计算超长循环的“尊重放行”边界**（`DESIGN.md` §13.1）
  - 现状：`cev_fast_call_sqe` / `cev_fast_ret_cqe` 仅在调用/返回与 `@yield()` 边界检查时间片；函数内部无调用、无 `@yield()` 的纯算术死循环或超长循环不插编译器轮询桩。
  - 说明：按系统级语言零隐藏税原则刻意放行；长耗时 CPU 任务由调用方显式 `@offload(...)` 或函数首行 `@mode_require(offload);` 约束。仅在未来真实基准/调度需求明确时再评估可选安全模式抢占桩。

- [ ] **间接异步函数指针调用固定分配 2048B Frame**（`compiler/core/codegen_ll.c:1498-1500`）
  - 现状：经函数指针间接调用异步函数时，编译期未知具体 `%Frame_<callee>` 大小，当前统一按 Worker 池最大档 `2048B`（size-class 5）填入 `sqe.aux`。
  - 待办：后续评估函数指针帧尺寸元数据协议及 `> 2048B` 大帧溢出回退路径。

- [ ] **C FFI 聚合类型按值跨界拦截放行**（`compiler/core/sema.c` `check_c_abi_type`、`DESIGN.md` §11）
  - 现状：`extern` 边界当前拒绝按值传/返 `str`、数组、带载荷 `enum` 与 `struct`（要求显式传指针 `.* T` 与 `.ptr`/`.len`），且暂不支持 C 可变参数 `...`。
  - 待办：若后续需直连按值传小结构体的 C 库，需在 `codegen_ll` 补齐目标平台 C ABI 前端分类降级（Win64 `<= 8B` 整数寄存器 / `> 8B` 隐式指针 vs SysV x86_64 eightbyte 拆分）；同步评估 `extern union` 裸联合体、C11 匿名成员 FFI 边界提升以及可变参数 `...`。

- [ ] **临时定时器内建 `@sleep_ms(ms: u64)` 迁入 `std`**（`DESIGN.md` §5）
  - 现状：`@sleep_ms` 暂挂在编译器内建，由 `CevRt` 实例级懒启动最小堆定时线程驱动。
  - 待办：待模块系统与标准库落地后，迁移至 `std`（如 `std.time.sleep_ms`）并从编译器内建移除。

- [ ] **测试文档卫生（P2，不阻断主线）**
  - 将 `Language guarantee` / `Compiler implementation note` 双段头注释推广至剩余 e2e 文件（`14`/`15`/`19`/`23`/`27`）；按需为 `run_e2e_tests.py` 增加 `--only=lang|compiler` 过滤参数。

---

## 2. 后续核心演进路线

- [ ] **首个真实异步 IO 与 `std` 最小原型**（下一阶段主线）
  - 结合 Windows IOCP / Linux `io_uring` + POSIX fallback 验证真实文件/网络异步 I/O 在双轨 ABI 与 SQ/CQ 调度下的端到端吞吐与边界。

- [ ] **包模型、包级 `global` 单例与 `init`/`fini` 逆拓扑序生命周期**（`DESIGN.md` §5 / §6.1 / §10）
  - 单文件 `global var`/`global const` 与 `on_exit` 已落地；多包阶段补齐 `import`、`pub` 可见性、`global struct` 进程级单例以及按拓扑序/逆拓扑序执行的 `await pkg.init()` / `await pkg.fini()`（汇合条件：`fini` 完成 ∧ `active_tasks == 0`）。

- [ ] **`move` 语义（延后至首个非 POD owned 资源落地时一并实施）**（`DESIGN.md` §8–§9）
  - 待引入堆分配器 / 堆 buffer、`stream` 或 OS fd 等线性资源句柄后，统一在 `spawn` / `await.any` 与所有权转移边界落地 `move` 语义及 use-after-move 静态检查（避免在纯 POD 阶段空转）。

- [ ] **同步世界反向阻塞桥 `rt.block_on(...)`**（`DESIGN.md` §11.2）
  - 在非核心 Worker OS 线程上投递 SQE 并阻塞等 CQE（带核心异步 Worker TLS 自锁检测 panic）。

- [ ] **Pipe / Stream 与 `stream.stop()`（唯一停止机制）**（`DESIGN.md` §5.2 / §9）
  - 坚持全语言**无 task cancellation** 原则；落地基于可重入 frame 的 source / filter / drain 管道与 `stop()`（向 source 注入 EOF completion）。

- [ ] **控制流与块清理收尾**（`DESIGN.md` §18 Q25）
  - 具名 `switch` 的 `continue :label val`（Milestone 4 延后项）。
  - 跨挂起点具名块清理链完善。

- [ ] **两阶段错误处理与后缀 `!` 解包**（`DESIGN.md` §10 / §18 Q8）
  - 基于 tagged union（`CevCqe.tag != 0`）的错误 completion 约定、调用点强制抢救与值化降级。

- [ ] **Runtime 两级队列与原生 OS 异步 I/O 环**（`DESIGN.md` §11.1 / §18 Q2）
  - 每核 Local SQ/CQ + Global 溢出两级队列及偏好 Hint。
