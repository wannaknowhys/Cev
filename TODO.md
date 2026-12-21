# Cev TODO（放行边界与后续演进待办）

> 与根目录 [`DESIGN.md`](DESIGN.md) 并列维护，记录已明确“暂时放行”的工程边界及后续排期任务；已完成并验证的条目按规范原文归档至 `DONE.md`（启用时创建）。
> 基线提交：`7f6e14a`（双档 C FFI + 实例级懒启动阻塞线程池 + `@offload` / `@mode_require(offload);` + Zig 四档优化模式，98/98 测试通过）。

---

## 1. 近期明确“放行”与边界待收口项

- [ ] **`@mode_require(offload)` 静态调用图根集合扩展**（`compiler/core/sema.c` Pass 3）
  - 现状：目前仅以 `main` 为起点，沿非 `@offload` 的直接调用边做 BFS 拦截；间接函数指针与回调误入由 `Debug` / `ReleaseSafe` 运行时入口检查兜底。
  - 待办：后续引入无 `main` 的库编译模式（library package）、`spawn` 脱离异步根任务、或通过 `extern sync fn` C 回调反向桥接进入异步任务时，将这些异步入口统一纳入静态 BFS 根集合；并按需评估未来是否扩展其它 mode（如 `async` / `sync`）。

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

---

## 2. 后续核心演进路线

- [ ] **同步世界反向进入异步世界的双原语与结构化并发**（`DESIGN.md` §11.2 / §13.2）
  - `spawn foo(...)`：`DETACHED` SQE 脱离投递到异步调度池。
  - `rt.block_on(...)`：阻塞等待桥（带核心异步 Worker TLS 自锁检测 panic）。
  - 结构化并发原语：`await all(start ...)` / `await any(start ...)`。

- [ ] **控制流与块清理收尾**（`DESIGN.md` §18 Q25）
  - 具名 `switch` 的 `continue :label val`（Milestone 4 延后项）。
  - 跨挂起点具名块清理链完善。

- [ ] **两阶段错误处理与后缀 `!` 解包**（`DESIGN.md` §10 / §18 Q8）
  - 带载荷错误 `enum` 返回值约定、调用点强制抢救与值化降级。

- [ ] **Runtime 两级队列与原生 OS 异步 I/O 环**（`DESIGN.md` §13 / §18 Q2）
  - 每核 Local SQ/CQ + Global 溢出两级队列及偏好 Hint。
  - 原生 Windows IOCP / Linux `io_uring` 异步 I/O 事件唤醒直通。
