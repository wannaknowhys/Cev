# Cev TODO（放行边界与后续演进待办）

> 与根目录 [`DESIGN.md`](DESIGN.md)、[`DONE.md`](DONE.md) 并列维护，记录已明确“暂时放行”的工程边界及后续排期任务；已完成并验证的条目按规范原文归档至 `DONE.md`。
> 基线提交：`01931c4`（异步并发四步落地：`spawn` + 无锁 MPSC mailbox + `await.all`/`await.any` + `@sleep_ms`，全部测试通过）。

---

## 1. 近期明确“放行”与边界待收口项

- [ ] **`@mode_require(offload)` 静态调用图根集合扩展**（`compiler/core/sema.c` Pass 3）
  - 现状：目前仅以 `main` 为起点，沿非 `@offload` 的直接调用边做 BFS 拦截；间接函数指针与回调误入由 `Debug` / `ReleaseSafe` 运行时入口检查兜底。
  - 待办：将 `spawn` 脱离异步根任务、无 `main` 的库编译模式（library package）、以及通过 `extern sync fn` C 回调反向桥接进入的异步入口统一纳入静态 BFS 根集合；按需评估未来是否扩展其它 mode（如 `async` / `sync`）。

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

---

## 2. 后续核心演进路线

- [ ] **最小原子操作内建与多线程内存模型边界**
  - 为多线程 MPMC 调度下的跨任务共享状态提供最小原子原语（如 `@atomic_load` / `@atomic_store` / `@atomic_fetch_add` / `@atomic_cas`），消除无原子自旋在 `-O2` 及弱内存序架构（如 ARM64）上的数据竞争隐患。

- [ ] **`spawn` / `await.any` 静态局部指针逃逸检查**（`compiler/core/sema.c`、`DESIGN.md` §8–§9）
  - 在逃逸边界（callee 可能活过 caller 的 `spawn` 与 `await.any` 实参位）编译期禁止传入指向当前 frame 局部变量的指针（`local.&`、局部数组 `.ptr`）与借用形参指针；仅允许纯值、包级 `global`/`.rodata` 指针与未来的 owned 句柄。
  - 普通调用、`await` 与 `await.all` 维持零拷贝借用（由 owner 链 + 无取消语义保证安全）。

- [ ] **`move` 语义（延后至首个非 POD owned 资源落地时一并实施）**（`DESIGN.md` §8–§9）
  - 待引入堆分配器 / 堆 buffer、`stream` 或 OS fd 等线性资源句柄后，统一在 `spawn` / `await.any` 与所有权转移边界落地 `move` 语义及 use-after-move 静态检查（避免在纯 POD 阶段空转）。

- [ ] **包级 `global` 单例、`on_exit` 钩子与强制 OS 信号紧急退出**（`DESIGN.md` §5 / §6.1 / §10）
  - 包级 `global struct` 进程级单例与初始化（替代借用 `main` 局部数组做跨 `spawn` 状态汇聚）。
  - 统一平台终止处理器与 `on_exit` 钩子：主动退出路径为 `main` 返回 → drain 全部 `active_tasks` 与 SQE/CQE → 执行 `on_exit` → 退出。
  - 强制 OS 信号处理器（`SIGINT`/`SIGTERM`/`CTRL_C_EVENT`）：接管后置 `shutdown = 1` 并唤醒 worker，尽快紧急清理后直接退出，**不等待** SQE/CQE 排空。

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
  - 原生 Windows IOCP / Linux `io_uring` 异步 I/O 事件唤醒直通。
