# Cev 语言设计笔记

- 版本：v0.2（草稿，随讨论持续更新）
- 来源：2026-10-07 前后多轮设计讨论整理并结构化重写
- 状态：语言名已定为 Cev（见 §0），语义多处待澄清（见 §18）

> 一句话定位：一个比 C 更现代、但仍然贴近机器的异步系统语言。
> 程序员写接近同步 C 的控制流，编译器/runtime 把它变成可迁移的 continuation/frame，
> 由 SQ/CQ（或类似 completion queue）驱动执行。

---

## 0. 语言命名：Cev（原暂定名「Jav」）

- **2026-12-12 拍板**：语言正式定名为 **`Cev`**（读音 /sɛv/，取 **C** + **Ev**ent / **C**ompletion **Ev**ent），源码扩展名定为 **`.cev`**，取代原暂定名「Jav」（见 §18 Q1）。
- **为何淘汰「Jav」**（历史评估存档）：虽然短且好打，但与 Java 仅差一字母易被混淆且 SEO 被淹没；在中文互联网语境下 `JAV` 联想过于强势；三字母命名空间也基本被占满。
- 注：本地工作区文件夹暂仍保留 `Jav` 未改名，日后按需统一调整。

---

### 致谢与设计灵感（Acknowledgments）

Cev 的多项核心设计直接受以下开源项目启发，特此致谢：
- **Zig**（MIT License）：三类整数二元算术运算符（默认检查溢出 `+`/`-`/`*`、显式环绕 `+%`/`-%`/`*%`、显式饱和 `+|`/`-|`/`*|`）、四档构建模式（`Debug` / `ReleaseSafe` / `ReleaseFast` / `ReleaseSmall`）、无 GC 显式 `Allocator` 胖句柄接口（`ctx` + `vtable{alloc, resize, free}`）以及 Windows 零 CRT 原生路线。
- **Microsoft mimalloc**（MIT License）：线程局部页（Thread-Local Page）+ Size-Class 分片、`free` / `local_free` / 原子无锁 `thread_free` 三链表模型，以及固定边界段对齐页头（Segment Alignment）O(1) 反查架构（Cev 运行时自研精简 C11 内核仅借鉴其核心算法思想，若未来引入上游源码须完整保留原 MIT 许可与版权声明）。

---

## 1. 总体定位

Cev 不是"给 C 加 async/await"，而是：

> 以 completion / event 为底层抽象、以顺序式控制流为表层语法、
> 以 module/frame owner 链为资源归属边界的现代系统语言。

### 安全模型声明

Cev 不证明内存安全；它让寿命责任有明确归属，并拦住最常见的明显错误。

| 责任主体 | 范围与内容 |
|---|---|
| **编译器静态检查** | 强类型与显式转型、`const` 穿透、`enum`/`switch` 穷尽性、`Result` (`T ! E`) must-use、`sync fn` 禁调异步、`@mode_require(offload)` 静态调用链、Route A 明显局部逃逸拦截（`return` / `spawn` / `await.any` 及保守调用污点传播）、`await.any` 禁传形参指针/切片 |
| **运行期检查（`Debug` / `ReleaseSafe`）** | 普通整数算术溢出与除零 trap、数组/切片下标越界 trap、`@mode_require(offload)` 间接调用线程亲和检查、`@memcpy` / `std/mem.copy` 区间重叠 trap（`ReleaseFast` / `ReleaseSmall` 关闭） |
| **程序员负责** | 跨函数借用寿命、`spawn` detached 任务的共享指针寿命、异步 I/O 在飞 buffer 冻结至 CQE、`Allocator` `ctx` 寿命、共享可变结构的并发同步与寿命 |

### 明确不想走的路

- **Rust**：ownership / borrow checker / lifetime 成为语言中心
- **Go**：GC + goroutine/channel 的高层运行时模型
- **Rust/传统 async**：Future → poll → waker → executor 的层层间接
- **C++**：对象、模板、RAII、复杂类型系统不断叠加
- **FP**：map/filter/reduce、value-centric semantics、函数组合成为核心抽象
- **JS**：Promise / event-loop / GC / V8 式动态运行时
- **闭包**（2026-11-18 用户拍板：绝对不搞）：不引入捕获外层局部变量的运行期闭包；参数抽象、回调、延迟执行三个能力不打包进一个“闭包”抽象。唯一例外是 §5.1 的 stream 可重入 frame——它是长期存活、可反复 resume 的 frame，不是闭包。

### 审美坐标

> C 的控制流 + io_uring/RDMA 的 completion 模型 + 编译器管理 continuation + 少量现代语言设施。

---

## 2. 核心执行模型：SQ → CQ → resume

这是整个设计最核心的东西。一个异步操作**不是**：

```
call() → Future → poll() → waker → executor
```

而是：

```
Frame
  │
  ├── SQE ──→ OS / device / another actor
  │
  └── sleep
              │
              ↓
             CQE
              │
              ↓
        resume Frame
```

即 **Submit → Completion → Resume**。例如 `x = await file.read(...)` 底层接近：

```
submit READ + userdata/frame
        ↓
      suspend
        ↓
       CQE
        ↓
    resume frame
        ↓
x = completion.result
```

所以这里的 `await` 不是 JS 那种 Promise 语法糖，而是：

> 让当前 continuation/frame 暂停，并等待一个 completion，然后从这里继续执行。

关键连接件是 **event/completion queue**，而不是 callback——OS ↔ userspace 用 SQ/CQ 对话。

---

## 3. Frame：真正的异步执行实体

核心主张：**call stack 应该保持为"程序的执行历史"，但不能被绑定到 OS thread**。

异步函数挂起后，逻辑不消失，程序员也不用手写 continuation。
编译器/runtime 把必要的栈状态变成一个 Frame：

```
Frame
├── locals（局部变量）
├── instruction/resume point（恢复点）
├── pending operations（未完成的 SQE）
├── ownership/lifetime information
├── actor-local context
└── failure/cleanup state
```

于是：

```
thread A → frame X suspend → thread B → resume frame X
```

这是一种 **stackful-looking、compiler-managed、thread-independent continuation**。
程序员看到的永远是：

```
a = await foo();
b = await bar(a);
return baz(b);
```

而不是 callback / .then() 链，也不需要显式暴露 continuation。

### 堆 frame：对"栈"的彻底颠覆（2026-10-07 用户拍板）

- 每个 worker thread 的栈是**纯粹临时的"大 register file"**——只放 transient 的
  scratch 数据，不承载任何语义上的调用栈。
- 每次 `await` 在**堆上新建一个 frame，这个 frame 就是栈帧本身**：
  调用栈不再是一段连续内存，而是一条堆上的 frame 链。
- frame suspend 时，live 状态本来就在堆 frame 里，thread 栈上无残留；
  因此 frame 可以在任意 worker 之间迁移（§3 原有的 thread-independent 在此落地）。

---

## 4. await 是控制流原语，不是 Future 操作

对传统 async/await 的核心不满：`async fn → Future → poll → Waker → Executor`
最后都成了程序员必须理解的语义负担。

在这里 `x = await foo()` 就是一个直接的控制流操作：

> 提交/等待一个异步 completion，然后恢复当前 frame。

它更接近 **suspend + resume-point**，而不是 Future combinator。
正因如此，它可以自然统一 async、iterator、stream、event、coroutine——
本质上都是"控制流在某点 suspend，之后从该点 resume"。

---

## 5. 并发：`await` / `await.all` / `await.any` / `spawn`

并发控制被抽象成控制流层面的原语（**直接操作多个正在运行的 computation/frame**，而不是把 Future 当普通 value 传递）：

```cev
const x = await.any(foo(), bar());        // 首个完成胜出
const (a, b) = await.all(foo(), bar());   // 并发等待全部完成（异构解构）
const arr = await.all(f1(), f2());        // 同构分支返回定长数组 [2]T
spawn bg_task();                          // fire-and-forget 独立任务
```

> *[历史演进注]* 早期草案曾使用 `start foo()` 关键字；2026-11-18 收紧为结构化并发（禁止独立 `start`），2026-12-22 正式砍掉 `start` 关键字并定型为上述点号控制流原语。

**2026-12-22 拍板修订（砍掉 `start`、点号语法 `await.all`/`await.any`、路线 A 解构与退出语义）**：
- **砍掉 `start` 关键字**：既然 `start` 禁止独立使用，在 `await.all(...)` / `await.any(...)` 参数位重复写 `start` 属于纯语法噪音。并发控制流收敛为 4 个原语、2 个关键字（`await` / `spawn`）：
  - `await f(x)`（或默认串行调用 `f(x)`）：单调用挂起等待；**单次异步调用裸写默认挂起，`await` 为可选的显式挂起点标注，二者生成代码完全一致**；
  - `await.all(f(x), g(y))`：并发启动并等待全部完成；
  - `await.any(f(x), g(y))`：并发启动并等待首个完成（输家由自持有可重入 `any-frame` 静默吸收）；
  - `spawn f(x);`：fire-and-forget 独立任务（无返回值、不阻塞调用方；目标须为异步 `fn` 或 `extern await fn`，且**禁止返回 `T ! E`**；在普通 `fn` 与普通 `sync fn` 中均可调用——`sync fn` 通过 worker TLS `cev_os_current_worker()` 投递 SQE，若脱离 Cev 运行时线程调用则 trap；`on_exit` 与 `--freestanding` 中编译期禁止）。
- **`await.all` 异构返回值走路线 A（暂不引入一等匿名 tuple 类型）**：
  - 同构分支返回固定长度数组 `[N]T`；
  - 异构分支只提供解构绑定语法 `const (a, b) = await.all(f(), g());`（与未来若引入一等 tuple 100% 向前兼容）。
- **分阶段实现**：先做无错误版 v0（基于统一的 §5.2 可重入 frame mailbox），§10 错误处理以 tagged union（`CevCqe.tag != 0`）后续接入，不返工调度器与 mailbox。
- **包生命周期与进程退出语义（2026-12-22 拍板统筹，2026-12-26 细化 `init`/`fini` 机制与信号边界）**：
  - **两层职责分工**：包自身的资源清理与异步刷盘（如日志缓冲刷盘、关闭连接）归包级 `fini()`；进程级 `on_exit` 则是全进程进入**完全静止终态**后的观测与最终退出码收口点（与 §10 hosted 平台终止处理器合一），二者职责不重叠。
  - **包级 `init()` / `fini()` 规格（2026-12-26 拍板并落地）**：
    - **函数签名与护栏**：固定无参无返回值——允许普通异步 `fn init()` / `fn fini()` 与同步 `sync fn init()` / `sync fn fini()`（v1 不做可失败 `void ! E`；`init()` 内 IO 失败的 v1 语义为 trap（包作者可自行在 `init()` 内捕获并降级，如日志打不开文件改写 stderr；可恢复/可降级的正式错误通道待 `void ! E` 演进），trap 时已压入 `fini_stack` 的底层包不跑 `fini()`、进程直接终止——启动期通常无数据待刷，属已接受取舍）；每个包（跨包内多文件）至多各定义 1 个 `init` 和 1 个 `fini`（含根可执行包自身）；禁止 `pub`、禁止由用户代码显式调用或作为函数值取用（与 `main`/`on_exit` 一致）、`--freestanding` 下编译期禁止；`sema_callgraph` 将 `import` 闭包内所有包的 `init`/`fini` 标为根可达，禁止 DCE 误剪。
    - **隐式默认 no-op `init()`**：若某包只定义了 `fini()` 未定义 `init()`，编译期发出 warning，概念上视同存在默认 no-op `init()`，在 `ensure_init` 执行时仍照常注册其 `fini` 节点。
    - **每包幂等 `ensure_init` + 运行时侵入式 LIFO `fini_stack`**：编译器为每个包合成幂等异步入口 `__cev_pkg_<id>_ensure_init`——检查本包初始化状态（已初始化直接 no-op）→ 按源码 `import` 顺序依次 `await` 直接依赖包的 `ensure_init` → 执行本包 `init()` → 将本包静态 `CevPkgFiniNode`（零堆分配、侵入式链表节点）压入运行时 `CevOsState.fini_head`（LIFO 栈）→ 标记已初始化。当前顶层 `import` 下与 DFS 拓扑序完全等价；同时天然前向兼容未来**函数体内条件/延迟 `import`**（未执行到的包不入栈、不跑 `fini`）与**分包单独编译**（无需全程序静态初始化表）。
    - **常驻后台服务与用户级可重入 Frame 衔接**：因退出前须等待前台 `active_tasks == 0` 排空才启动 `fini()`，`pkg.init()` 定位为一次性初始化并在返回前收敛，**不可**直接 `spawn` 依赖 `pkg.fini()` 才停止的永驻前台循环（否则互等死锁）。包级常驻服务（如 `std/log` 刷盘、连接池、事件泵）与未来 Pipe 组件统一由 §5.3 的 **`reentrant fn`** 承载：其仅在 `BUSY`（处理请求或出站 `await` 期间）占 `active_tasks`，停靠 `receive` 变 `IDLE` 时归还 `active_tasks`，从而天然不卡 Phase 1 排空，并在逆拓扑 `pkg.fini()` 中优雅收尾。
  - **正常退出管线**：
    1. 顶层 `global` 静态加载 / 零初始化；
    2. **Phase 1（`cev_rt_run`）**：由入口调起根包 `__cev_pkg_0_ensure_init`（按实际 `import` 序幂等执行各包 `init()` 并压入运行时 LIFO `fini_stack`，根包自身 `init()` 在依赖包之后、`main()` 之前）→ 执行 `main()`（其 `defer` 在返回前跑完）并得到初始 `exit_code` → 等待全部前台 `active_tasks`（detached `spawn` / `await.any` 输家）与 SQE/CQE 排空归零；
    3. **Phase 2（LIFO `fini_stack` 逐包执行与排空）**：若运行时 `fini_stack` 非空，按运行时 `init` 完成的**精确 LIFO 逆序**逐包弹出并执行 `fini()`（`sync fn fini()` 同样在有效 worker 上下文中执行），**每个包 `fini()` 及其内部新 `spawn` 的清理任务完全排空（`active_tasks == 0`）后**再进入下一个更底层依赖包的 `fini()`，保证上层清理任务不与下层包销毁竞态；
    4. **进程级退出钩子 `sync fn on_exit(code: i32) i32`**（唯一固定签名，不开重载；不改退出码直接 `return code;`）：仅允许定义于含 `main` 的 hosted 可执行包，不可被 `import`，`--freestanding` 下编译期禁止；且 hosted 模式下 `main` 与 `on_exit` 均**禁止由用户代码显式调用或作为函数值取用**（仅由运行时调度器触发）。*[当前实现状态]* 多包 `init`/`fini` 逆拓扑序管线、单文件 `on_exit` 与紧急信号退出均已落地。`sync fn` 契约禁止 `@yield()` 与调用非 `sync` 函数，且 `sema` 通过 `uses_spawn` 静态传播专门禁止 `on_exit` 直接或间接调用 `spawn`（普通 `sync fn` 允许经 worker TLS `spawn`，见上文）；它在全部包 `fini()` 完成后于单线程静止期同步调用，对 `main` 与所有已排空任务具有完整 happens-before 保证。**资源边界**：此时各包异步状态已 `fini`，`on_exit` 不应依赖已卸载包的异步资源（异步刷盘归各包 `fini()`）；但静态代码与 `global` 内存并未解除映射，读取静止态 `global`、调用 `@print`/`@println`、`extern sync fn`（C FFI）或不依赖已销毁异步状态的纯 `sync fn` 辅助函数均合法；
    5. Runtime 销毁（slab、worker 线程与阻塞 offload 线程池回收）→ OS 退出（返回 `on_exit` 的最终退出码）。
  - **强制信号紧急退出（`SIGINT` / `SIGTERM` / `CTRL_C_EVENT`）**（三正交维度：编译期 `hosted`/`freestanding` × `CevRtConfig.install_signal_handlers` 所有权开关 × `CevRtConfig.emergency_grace_ms` 策略时长，不做 profile 枚举、不引入环境变量；2026-12-26 再次确认维持此边界）：
    - **首次信号（#8 hosted 与库模式分治 + 500ms grace）**：信号处理器内仅执行异步信号安全操作（原子置 `emergency_shutdown = 1`、记录退出码、唤醒休眠 worker 及 hosted watcher；绝不在信号上下文运行 Cev 代码或获取业务锁）；**跳过排空、跳过包 `fini()`、且不执行普通 `on_exit`**（因 Cev 无任务取消，非静止态强跑 `fini()` 会与活跃任务或阻塞 C 调用发生 UAF/数据竞争；若服务端程序需要收到 `SIGTERM` 后优雅刷盘，应通过未来显式 `std/signal` 订阅信号事件由 `main` 主动收尾并返回，再自然进入正常静止期 `fini()` 管线）。在 **hosted 可执行文件模式**（`install_signal_handlers = 1`）下：非忙循环场景主入口在 0–1ms 内跳过 worker/dedicated `join` 直接执行 OS 硬退（POSIX `_exit(128 + sig)` / Windows `TerminateProcess`）；若任意核心 worker（含 `worker 0` 主线程）或外部 C 调用陷入纯 CPU 忙循环/长阻塞，hosted 专用 watcher 在 `emergency_grace_ms`（零值默认 **500ms**；显式传入 `CEV_EMERGENCY_GRACE_IMMEDIATE = UINT32_MAX` 时跳过等待立即硬退）到期后直接执行 OS 硬退，保证首次 `SIGTERM`/`SIGINT` 必在 grace 内终止。正常无信号退出时 watcher 线程随管道关闭确定性 `join` 回收，零残留线程。在 **库/嵌入模式**（`install_signal_handlers = 0`，零值安全默认）下，运行时不装全局信号处理器、不建 watcher、不调 `_exit`/`TerminateProcess`，退出时始终安全 `join` 全部 worker 避免宿主进程 UAF。
    - **二次信号立即强退（采用第二次信号的退出码）**：grace 期间若再次收到强制信号（如先 `SIGTERM` 后 `SIGINT`），信号处理器立即硬退出（POSIX `_exit(128 + sig2)` / Windows `TerminateProcess`），不再等待 grace 到期，并以**第二次信号的退出码**作为进程最终退出码（反映用户最后意图，例如二次 `SIGINT` 返回 `130`）。
- **重申无取消语义（§9）**：全语言不提供 task cancellation 原语（`await.any` 输家与超时后台任务均不被取消，而是自然跑完由自持有 `any-frame` 静默吸收）；唯一能主动“停下来”的机制只有 `stop` 一个 `stream`（向 source 注入 EOF completion）。
- **异步定时器（`std/time` + 内部原语 `@__sleep_ms`）**：对外由 `std/time` 提供普通异步函数 `sleep_ms(ms: u64)` 与 `sleep(d: Duration)`（可直接参与 `await.any` / `await.all` / `spawn`），底层封装编译器内部原语 `@__sleep_ms(ms: u64)`（由 `CevRt` 懒启动实例级定时器最小堆线程驱动，经 CQE 唤醒调用者 frame；禁用于 `sync fn` 与 `@mode_require(offload)`）。所有双下划线前缀内建（`@__sleep_ms`、`@__io_submit`、`@__read_cycle_counter` 等）均属 `std` 内部实现细节，不保证对外稳定。

### any-frame（2026-10-07 用户拍板，2026-10-08 细化 any/all 语义）

`await any` / `await all` 在底层创建一个 **any-frame**：

- 每个子任务 `return` 时**唤醒 any-frame**，any-frame 把这次完成记录下来；
- 满足条件后，any-frame 自行退出。
- **`await.any` 语义（2026-12-22 修订：统一为“首个完成胜出”）**：
  第一个完成的子任务即刻使 any-frame 以该结果完成（无论普通值 `T` 还是 `T ! E` 均原样交付，
  不暗中吞掉错误、也不由编译器隐式发明 `AggregateError` 类型；例如 `await.any(io(), time.sleep_ms(100))`
  遇到 IO 错误可立即返回而不必白等超时）；胜出后的“输家”继续 detach 跑完，其迟到 completion（含错误）
  静默丢弃。若未来业务需要“首个 `.Ok` 胜出”策略，可通过显式 `await.any_ok`（返回 `T ! E` 或定长
  `T ! [N] E`）或语言层可重入 collector frame 实现，不在 `await.any` 里混装隐式聚合语义。
- **输家 frame 的 owner = any-frame**（2026-10-17 用户拍板）：any-frame 为
  自持有可重入 frame（类似 stream），可多次 resume；**return（向 await 点
  交付结果）与析构解耦**——await 提前返回后 any-frame 继续存活，直到最后
  一个子 frame 完成才析构。await 提前返回且有输家存活时，any-frame 在脱离
  caller 链的瞬间转自持有（detach = ownership 转 self 的实例）。
  析构条件形式化：结果已交付 ∧ 所有子 frame 完成。
- **`await.all` 语义（路线 A + 扁平 `T ! E`）**：`await.all` **永远等待全部子任务返回**且整体不隐式失败——同构分支返回定长数组 `[N]T`（若元素为 `T ! E`，则结果 `[N](T ! E)` 同样受 must-use 约束，禁止裸语句静默丢弃），异构分支采用解构绑定 `const (a, b) = await.all(f(), g());`（路线 A，不引入一等匿名 tuple）。各分支的错误值原样写入对应槽位，拆包与处理由 caller 显式完成（`await.all` 分支实参维持零拷贝借用；未来 Phase 1 动态 handler 搜索接入后对错误穿透不截流）。

### 5.1 Stream：可重入 frame（2026-10-07 用户拍板；2026-11-18 起由 §5.2 Pipe 模型取代，见下）

> 2026-11-18 修订：本节的旧 stream 模型（长期存活的可重入 frame、只有
> `stop()` 能停）**不再作为首选模型**，由 §5.2 的 Pipe 模型取代。旧模型
> 的史料保留在此，仅作对照；`stop()` 的语义、stream 的创建与归属
> （Q15/Q16）改按 §5.2 重新定义：长期 stream = source 永不 EOF 的 pipe，
> `stop()` = 给 source 注入 EOF（completion，不是取消），pipe 随即按
> EOF 传播自然结束。旧模型里“只有 stream 能 `stop()`”这句话自本条起
> 失效，见 Q15 更新。

stream 由**可重入 frame** 构成——它们不 run-to-completion，而是长期存活、
反复接收 CQE 与 SQE：

- **SQE 相当于 tagged union**：携带命令（command）+ 参数，是发给 stream frame 的"消息"；
- CQE 是 stream frame 等待的外部 completion；
- 只有 stream 能 `stop()`——这是全语言唯一的"停下来"机制（§9）。

直观理解：stream ≈ 常驻的 actor，其 mailbox 里跑的是 SQE（tagged union 命令）。
这与 §6 的 module/mailbox 模型是同一枚硬币的两面。

- **归属提议**（2026-10-17 用户提议"创建者持有，析构时才 resume"，待拍板）：
  stream 由创建者持有；创建者的**完成**被 gate 在 stream 析构上（持有 ≠
  创建后立刻挂起——期间 creator 照常执行，stream 作为可重入 frame 在别的
  worker 上跑）；stream 死亡作为 completion 恢复 creator 做收尾。
  推论：长寿 stream 必须建在长寿 frame 里（main / 包 init / 自持有 spawn frame）；
  逃生口：ownership 可显式转移（给包对象持有或转自持有，与 spawn 二选一同构），
  否则 helper 里建 stream 的合理需求无处安放。

### 5.2 Pipe：source / drain / filter（2026-11-18 用户拍板，取代 §5.1 旧 stream 模型）

**Pipe 没有 loop，纯粹事件触发。** Pipe 本身不驱动、不轮询、不跑循环；
它只是**接线 + 持有 + 等完成**：把组件的端口连起来，持有组件的所有权，
等所有组件完成（EOF / Err 传播到头），再以 completion 返回。事件的
触发方永远是组件自己：push 由 source 触发，pull 由 drain 触发。
Pipe 的 frame 是等组件完成的 any-frame（见 §5），不是循环 frame。

**组件只有三种，按端口分，不按 frame 分：**

- **source**：只有输出口，产数据。
- **drain**：只有输入口，吃数据。
- **filter**：既有输入口又有输出口，中间变数据。

**每个组件就是一个 frame（2026-11-18 用户拍板，对齐模型）：**
source/drain/filter 各自就是一个 heap frame（见 §3），不是普通
函数、不是普通 struct。Pipe 组装时按顺序把上下游地址记录到 frame
里面：`src.downstream = filter`、`filter.upstream = src`、
`filter.downstream = drain`、`drain.upstream = filter`，依此类推。
组装完 SQE/CQE 自然知道怎么流动：source 有数据就调
`downstream.on_data`，drain 要数据就调 `upstream.next()`，地址就
是存在 frame 里的上下游指针（按 §9 默认传指针，caller 存活期 ⊇
pipe 执行期）。Pipe 本身不是处理数据的 frame，它是**接线记录 +
持有 + 等完成**：持有组件 frame 的所有权，等所有组件完成再以
completion 返回（见 §5.2 开头与 Q27）。组件实例是单 pipe 的：
一个 frame 实例一次只能 wired 进一条 pipe（地址只有一个上下游），
想在另一条 pipe 里用同样逻辑就再建一个实例；“可复用”指同一 frame
可先后处理多个 chunk，不是同时进两条 pipe。

**Frame 一次只能处理一个 chunk（2026-11-18 用户拍板）：**
frame 可复用、但不能同时处理多个 chunk。处理完一个 chunk、本次
进入返回后，才能处理下一个 chunk；处理中（含本次进入内 `await`
挂起期间）frame 一直是 busy，下一个 QE 进 mailbox 排队，不并发跑。
Frame 自己有个**小锁，由编译器前端搞定**（用户不写、不碰）：
小锁 = mailbox 入队锁 + busy 标志，不是阻塞线程的互斥锁、不是用户
共享业务结构的锁（那是另一把锁，见 §5.2 共享结构）。入队时短暂持
锁（只做 queue 操作），本次进入执行时不持线程锁（worker 线程可去跑
别的 frame），挂起时 busy 仍置位（frame 忙、但线程不堵）。前端须
生成：进入时置 busy、返回时清 busy 并 dispatch 下一条排队 QE；并发
调同一 frame 的 `on_data`/`next()` 时一律进 mailbox 排队，不得并行
跑。throughput 每 frame 即一 chunk 串行，latency 含 `await`；要并行
就多建组件 frame 分片，不得在同一 frame 内并发处理。

**Push / pull / push+pull 是端口的属性，不是组件的属性。**
一个组件可以一头 push、一头 pull。`push+pull` = 同时实现 push 端口
与 pull 端口（双向口，如一条 TCP 连接）。

**`start` 的参数注明类型，编译器检查（2026-11-18 用户拍板）：**
`start pipe(...)`（实际写法为 `await all(start pipe1, start pipe2)`，
见 §5）须在参数中注明每个端口是 `push` / `pull` / `push+pull`，
编译器检查所连组件是否支持该端口要求的所有函数（接口表见下，
函数名待最终拍板，见 Q26）。类型不匹配直接编译错，不留运行时才发现的口子。

**接口表（2026-11-18 用户拍板：名字就是 `on_data` 和 `next`）：**

严格地说两者语义上**都是 async**：`on_data` 是 async（可 `await`，
如需发送则挂起等发送完成）；`next()` 是 async（挂起等下一个结果）。
区别不在 sync/async，而在**谁先发起**：push 由 source 发起、调下游
的 `on_data`；pull 由 drain 发起、调上游的 `next()`。背压的控制方
也不一样：pull 的背压由 drain 自己控制（想拉才调 `next()`，不想拉
就不调）；push 的背压见下“背压双机制”。

- **Push 下游（filter / drain 作为 push 的接收方）须支持：**
  - `on_data(data: T)`：上游有数据时调用；async；返回的 CQE 即背压
    控制命令（见下），不是仅表示“收到了”。若已关闭，返回 `Err(CLOSED)`。
  - `on_eof()`：上游干净结束时调用；下游须 flush 并结束。
  - `on_error(e: E)`：上游失败时调用；下游按 §10 走自己的 switch，
    改业务对象、该重试重试、该退出退出。
- **Pull 上游（source / filter 作为 pull 的提供方）须支持：**
  - `next()`：下游需要数据时调用；async，挂起等下一个结果；
    返回 `Item(T) | Eof | Err(E)` 三种之一。`Eof` = 干净结束，
    `Err(E)` = 失败（含 `CLOSE` 变体，见下）。
  - 无 `close()`：drain 停止调用 `next()` 即表示不再需要；上游靠
    共享业务结构（见下）或下一个事件得知，不靠显式取消。
- **Push+pull 组件须同时实现上面两组。**

**背压双机制（2026-11-18 用户提出，两者都要，见 Q26）：**

- **带内：`on_data` 的返回值 CQE 即背压控制命令。** 如
  `Success + pause` = “这份数据好了，但是停，别再推了”；
  `Success + continue` = “好了，继续推”；`Err(CLOSED)` = “别再推了，
  已关”。Source 必须 `await on_data` 的完成才推下一份，所以带内
  背压是**无竞态**的：pause 在下一份推之前就已生效，不存在“下一份
  已在路上、pause 消息还在路上”的交叉。
- **带外：控制命令有独立入口。** Drain 可在任何时候（不只在 `on_data`
  里）调 source 的 `pause()` / `resume()` / `close()`，每个都是发给
  source 的可重入 frame 的一个独立 SQE（消息），进 mailbox 排队、
  按序 dispatch。`pause()` = 停产、保状态、可恢复；`resume()` = 恢复，
  未 pause 时为 no-op（幂等）；`close()` = 停产、完成、释资源、不可
  恢复，幂等且 sticky（关了就是关了，再推即 `Err(CLOSED)`）。
  带外控制用于无数据流动时的控制（如业务决定停、用户按了停、下游
  已关），带内控制用于有数据流动时的逐项流控。两者不是二选一：
  只用带内，drain 没法在没数据时停 source；只用带外，逐项背压有竞态。
- **方向规则：** 控制只往上游走（下游控上游），数据只往下游走
  （上游推下游）或按需往上游要（下游拉上游）。上游不直接控下游，
  只通过 `next()` 返回 `Eof`/`Err` 或调 `on_eof`/`on_error` 告诉下游。

**可重入 frame 的形态：QE 模型（2026-11-18 用户拍板，方案 A；handler
概念撤回）：**

可重入 frame 在语法上**不是普通函数**。普通函数是一进一出：
调、跑完、返回、frame 死。可重入 frame 是一进多出：**入口点是
初始化**（`init`，跑一次、建状态），之后 frame 只有**一个入口函数**，
每次被调进来的参数就是一个 **QE**，函数体内 `switch` QE 分发，
没有按 tag 分到不同 handler 的那一层（此前写进本节的 handler 分发是
assistant 的脑补，用户未想象过，2026-11-18 撤回）。Frame 的局部变量
即**跨次进入持久的状态**（类比 Win32 的 `GWLP_USERDATA` 指向的
结构体），不是某一次调用的局部变量。`on_data` / `next` 等不是独立
handler 函数，是 stream 域里某些 function number 的名字（见下）。

- **QE 分子类型、子类型不 switch（2026-11-18 用户拍板，取代
  “最大公约数统一起”；同日纠正：子类型不是 switch 的）：**
  不把所有 SQE/CQE 压进一个统一样式。io_uring / NVMe / RDMA 各自
  尊重现有的（原有布局、原有操作号、原有语义不动），Cev 自己的叫
  **Cev**（frame 间消息，即 stream 域，fn 如 `on_data` / `on_eof` /
  `next` / `pause` / `resume` / `close` 等）。**子类型不是 switch
  的：具体代码显式指定用哪种子类型，不同类型的 QE 不能投递到
  一个地方、认不出来。** 每种子类型有自己的投递点 / 等待点：
  Cev QE 进 frame 的 mailbox、走 frame 唯一入口（入口内只 switch
  Cev 的 fn）；io_uring CQE 只在写明 `loop wait io_uring_cqe` 的
  那个 await 点等，NVMe / RDMA 同理各有自己的等待点。类型在代码
  里，不在数据里——await 点写明等什么子类型，编译器就按那个子
  类型检查，前端不靠运行时 tag 分子类型，用户不手写 cast。
  将来有新的 SQ/CQ 类型就加一个新子类型与新的显式等待点，不改
  Cev 核心、不改已有子类型。硬件 CQE 本来不带 fn 时，fn 由 userdata
  指回的 pending 操作恢复，恢复发生在该子类型的等待点，不经过
  统一入口。
- **边界显式声明、frame 内直接 call 式（2026-11-18 用户拍板）：**
  和边界打交道的地方显式声明用哪种子类型，如“以 io_uring SQE call，
  loop wait io_uring CQE”——提交时写明是 io_uring SQE，等完成时
  写明是等 io_uring CQE，转换（io_uring CQE 结果 → Cev QE 发下游）
  写在边界处，不藏在 runtime 的隐式翻译层里。边界写在 frame 内：
  frame 的入口处理 Cev QE 的某一个 fn 分支时，直接 `call` 对应子
  类型的 SQE/WQE，再在写明的等待点 `await` 它的 CQE/WC，恢复后
  继续往下走（发 Cev QE 下游或返回 Cev CQE 上游）。`loop wait`
  是等 CQ 的等待循环（挂起等完成、有完成才 dispatch），不是轮询、
  不是忙等，与 §5.2“全事件触发、没有轮询/阻塞等”一致。
  关键区分：Cev QE 是**可随时到达的消息**（进 mailbox、走唯一入口、
  入口内 switch fn）；硬件 CQE/WC 是**某一次 outbound call 的
  返回**（只与发它的那个 await 点对应，恢复即回到那个点，不进
  统一入口、不 switch 子类型）。两者不要混投到一个地方。
- **顺序化（每 frame 一次只处理一个 QE）：** 同一 frame 的 QE 按
  mailbox 顺序一个接一个处理，一个处理完（或到下一个 `await` 挂起）
  前，下一个不跑。进入内可 `await`（如处理 on_data 时 `await` 发送）；
  `await` 期间到的 QE 进 mailbox 排队，等本次进入恢复并返回后再
  dispatch。这保证同一 frame 的状态变更无数据竞争；不同 frame
  （两条 pipe）可并发，共享业务结构的规则见 Q28。
- **Stream 域的 function number 约定（待定编号，见 Q29）：**
  stream 里规定某些 fn 就是 `on_data` / `on_eof` / `on_error` /
  `next` / `pause` / `resume` / `close` 等。编号是库/标准层的约定，
  不是语言硬编码；语言只定 QE 的形状和分发机制。
- **直通 io_uring / NVMe / RDMA（2026-11-18 用户拍板的设计目标，
  按分子类型 + 显式等待点重述）：** 同一套 frame 代码无需翻译层即可
  直通，方式是边界处显式换子类型与等待点：要走 io_uring 就在 frame
  内 `call io_uring_sqe`（fn = io_uring opcode，userdata = frame +
  操作）提交到 io_uring SQ，在写明的等待点等 io_uring CQE；要走
  NVMe 就 `call nvme_sqe` 提交到 NVMe SQ，在 NVMe 的等待点等；
  要走 RDMA 就 `call rdma_wqe` 提交到 QP 的 SQ，在 RDMA 的等待点
  等 WC（CQE）。回来的完成按 userdata 交回**发它的那个等待点**，
  不是统一入口。换队列只换边界声明的提交目标与等待点，不换 frame
  代码。RDMA 的 SQ/RQ/CQ/EQ 在实现上都是 circular queue（ring，
  单生产者单消费者），但 verbs API 不暴露一个叫 ring 的对象，这点
  与 io_uring 显式的 SQ ring / CQ ring 不同，见 Q29 注。
- **Init 可否 `await` 待定：** init 跑一次、建状态；若 init 需 `await`
  （如 connect），frame 在 init 完成前是否就绪、期间到的 QE 是排队
  还是拒绝，见 Q29。

**SQE / CQE 映射（层别提醒）：** SQ/CQ 层永远是 submit 再 complete，
都是 pull 的样子；流层的 push/pull 指**谁先发起逻辑传输**，别跟 SQ/CQ
层混了。Push 在 SQ/CQ 层实现为：source 提交数据 SQE（或直接调用下游
`on_data`，由 `on_data` 内部提交发送 SQE），CQE 到达即 `on_data` 完成。
Pull 在 SQ/CQ 层实现为：drain 调用 `next()`，`next()` 内部提交请求 SQE，
挂起等 CQE（Item / Eof / Err）。

**Pull 的 `next()` 收到 `ERR:CLOSE` 怎么办（2026-11-18 用户拍板）：**
`CLOSE` 是值，不是隐式终止。drain 的 `next()` 返回 `Err(CLOSE)` 后，
drain 走**自己的 switch**：改业务对象就改业务对象（标记关闭、清状态、
记重试次数等），该退出就退出（`return`，pipe 随之结束），该重试就重试
（重建 source、重置状态、重新开始）。Pipe 不替 drain 决定，CLOSE 不
自动杀另一条 pipe。

**收发两条 pipe 共享同一个业务结构（2026-11-18 用户拍板）：**
如 TCP 收发是两条 pipe，但业务代码最终操纵同一个结构（如 `Session` /
`ConnState`）。一边断了，另一边**不是被杀**，而是在**下一个事件**上
看见共享结构的变化（标志位 / 状态机已变），再自行转换到对应流程：
重试或退出。协调靠共享结构 + 下一个事件的检查，不靠取消、不靠隐式
kill。共享结构由创建两条 pipe 的 caller 持有（owner = caller），两条
pipe 按 §9 默认传指针借用——此处的寿命契约前提是 caller 用 `await.all`
等两条 pipe 全部结束后再退出（若改用 `await.any` 或 `spawn` 发生 detach，
该前提不再成立，悬垂风险由调用方自负）。

**共享结构用户自己创建、自己加锁（2026-11-18 用户拍板）：**
共享的数据结构由用户自己创建、自己加锁，runtime 不替用户顺序化、
不替用户仲裁、不跟踪绑定关系。网络绑到 client session、GUI 绑到
窗口对象，即业务结构以 session/window 为寿命锚点：session/window
活着结构就活着，死了结构就死了；pipe 借用它，caller 持有它。
多路 inbound/outbound 聚合到同一个 session/window 也完全不管：
runtime 不登记、不计数、不限制几路绑一个结构，聚合是用户的结构
选择，不是 runtime 的概念。锁大概率是**乐观锁**（见下）：读版本 +
做事（含 `await`）+ 提交时 CAS 版本，版本变了就重试；悲观互斥锁
只许用在同步临界区（区内无 `await`）。**锁不能跨 `await`**
（见 Q30）：互斥锁的 guard 寿命不得跨过 `await` 点，前端应检查；
乐观锁天然不跨 `await`（不持锁、只在提交时 CAS），故为 async 代码
的首选。寿命仍走 owner 链：锁只管变更互斥，不管寿命；session/window
若提前死，协议层须在销毁前将借用它的 pipe 以 `Err(CLOSED)` 收尾其 pending 的
`next()` / `on_data`（此为待定型的设计契约目标，并非当前编译器强制保证，见 Q28/Q30）。

**全事件触发、没有轮询/阻塞等（2026-11-18 用户拍板，设计理念）：**
死循环接 SQE/CQE，类比 Win32 死循环接 MSG，只不过消息是 tagged union
（SQE = 命令、CQE = 完成，各自带 tag + 载荷，见 §5.2 可重入 frame）。
Runtime 的循环是**等 CQ**（如 io_uring_enter 等待、epoll 等待），不是
轮询、不是忙等、不是阻塞线程等事件：没 completion 就挂起 worker、
有 completion 才 dispatch。用户代码、pipe、组件一律不写轮询循环；
所有等待都是挂起 frame 等 completion。`booking`（用户原词，理解为
轮询/忙等/阻塞等）在 Cev 里不存在。

**示例（示意语法，2026-11-18 用户给出的 TCP 例子，Q12 语法未定）：**

```
fn serve() {
    src = TcpSource::listen(8080);          // source, 产 Conn
    drain = TcpDrain::connect("10.0.0.1:80"); // drain, 吃 Msg
    // pipe1: src -> listener（listener 为用户写的函数，吃 Conn）
    // pipe2: sender -> drain（sender 为用户写的函数，产 Msg）
    results = await all(
        start pipe(src, listener, push),
        start pipe(sender, drain, push),
    );
    // 两条 pipe 都结束（EOF/Err 传播到头），await all 才返回数组
}
```

**与旧 stream 的关系：** 长期 stream = source 永不 EOF 的 pipe；
`stop()` = 给 source 注入 EOF（completion，不是取消），pipe 随即按
EOF 传播自然结束。旧 §5.1 里“只有 stream 能 `stop()`”的提法作废。

### 5.3 用户级可重入 Frame（`reentrant fn`，2026-12-27 拍板定稿）

`reentrant fn` 是 Cev 用于包级常驻服务（如 `std/log`）、GUI/连接管理帧以及未来 §5.2 Pipe/Stream 组件的**唯一底层可重入 frame 原语**（不引入独立 `service` 或 `actor` 关键字）。

- **表面语法与类型**：
  - 声明：`reentrant fn Name(init_params...) [! InitErr] (QeType) [ReplyType] { ... }`（`QeType` 可为任意合法 Cev 类型，包含空 `()`、裸切片 `[] const u8` 或 `enum`；`ReplyType` 省略时为 `void`）。
  - 句柄类型：`reentrant(QeType) ReplyType`（`reentrant() ReplyType`、`reentrant(QeType)`），物理表示为 **8 字节非空帧指针**，天然支持 `?reentrant(QeType) ReplyType` 零开销 niche（`null` 表示未启动/已停机）与 `typedef` 别名，禁止进入 C ABI。
  - 创建与调用：调用 `Name(init_args...)` 运行初始化段（可任意 `await`，失败时经 `errdefer` 清理并返回 `! InitErr`）；首次抵达唯一 `receive` 时向创建者交付非空句柄。句柄调用 `h(arg)` 与普通异步调用完全同构（裸写默认挂起等待 `reply` CQE 唤醒，支持可选 `await`、上下文 `.Variant` 简写、`await.all`、`await.any` 以及非 `Result` 返回的 `spawn h(arg)`）。
- **消息循环与单入口控制流**：
  - 每个 `reentrant fn` 体内**恰好包含 1 个 `receive` 表达式**（不作隐式死循环，由程序员显式写 `while` + `break` 走清理段），且禁止在 `defer`/`errdefer` 内出现 `receive` 或 `reply`。
  - **按值内联信箱节点（ABI v3）**：`h(arg)` 将 `QeType` 按值内联拷贝进 worker 本地 slab 分配的 `CevUserMboxNode`（40B 头 + 内联载荷；`sizeof(Q) <= 24` 且 `alignof(Q) <= 8` 时仍落 64B size-class 0 slab），`receive` 拷出后立即归还节点；参数语义与普通 `fn` 100% 统一，借用指针/切片逃逸由现有 `sema_escape` 污点规则自动覆盖（含 `await.any` 与 `spawn`）。
  - **入站 SQE / 出站 CQE 双路隔离**：用户可重入帧使用独立标志 `CEV_FRM_F_USER_REENTRANT (0x40)`，不与 `any-frame` 的 `CEV_FRM_F_REENTRANT (0x04)` 混用。外部入站调用进入帧头 `+64` 处的无锁 MPSC `mbox_head` Treiber 栈（消费者经单次 `atomic_exchange` 批量反转至 FIFO `local_queue`）；帧内出站 `await`（`io_uring`/`IOCP`/timer/`@offload`/子 `fn`/链式调用另一可重入帧）的 CQE 直达 `frame->inbox` 恢复原挂起点，绝不排在入站 mailbox 之后。
  - **自适应批处理查询**：提供 `reentrant fn` 专用只读内建 `@mbox_empty() bool`（检查 `local_queue == NULL && mbox_head == SENTINEL`），支持低负载即时落盘、高负载自动攒批，无需定时器或 `on_idle` 关键字。
  - **MIR CFG 5 状态格 $O(|V|+|E|)$ 全量静态校验**：在 MIR CFG 上按格 `BOT < {INIT, NO_REQ, HAS_REQ} < READY < CONFLICT` 验证——首次 `receive` 前禁 `reply`、消息期内禁 `return`、每条 `receive` 到下一次 `receive`/函数结束的路径必须且仅执行一次 `reply`、禁止遗漏或双发 `reply`。初始化段失败清理使用 `errdefer`，正常退场在 `while` 后的清理段显式关闭资源后再执行最终 `reply`。
- **统一生命周期、两阶段关闭契约与四档泄漏守卫**：
  - 运行时在 `CevRt` 维护 `active_tasks` 与 `reentrant_tasks`：`reentrant fn` 仅在 **`BUSY`**（初始化中、处理 QE 或 `reply` 后执行收尾/出站 `await`）时占 `active_tasks +1`，排空 mailbox 停靠 `receive` 转入 **`IDLE`** 时即归还 `-1`；存活全期占 `reentrant_tasks +1`，终止释放时 `-1`。因此常驻包级服务帧（无论在 `init()` 启动还是在 `main()` 懒启动）空闲时均不阻塞 Phase 1 排空，且逆拓扑 `fini()` 仍可正常调用并有序收尾。
  - **两阶段关闭契约**：v1 句柄可复制（与裸指针同级）；“先通知并排空所有发送者，再发退出 QE”属于程序员契约（待未来 `move` 线性所有权收紧）。运行期提供三道 fail-closed 兜底：① 自调用 `caller == target` 立即 trap；② 退出时将 `mbox_head` 原子切至 `CLOSED(2)`，发现残余未排空节点或向 `CLOSED` 发送一律 trap；③ 正常关机（Phase 2 `fini()` 全完且无紧急信号）后若 `reentrant_tasks != 0`，**全部四档构建模式一律 trap**（防止泄漏）。
  - *注：v1 聚焦单线性控制流 + 单入口 `receive`；`CevUserMboxNode.flags` 预留位供未来同帧多路 CQE 回流 `receive` 扩展。*

---

## 6. Module / Actor：资源与生命周期边界

"对象"被往后推，**module** 被放到中心。Module 不只是 namespace，
它拥有 state、scheduling、mailbox、actor-local storage、concurrency boundary、
ownership boundary、lifecycle：

```
Module
├── state
├── functions（entry points）
├── scheduler
├── mailbox / queue
├── actor-local storage
└── owned async work
```

推论：

- **function 是 module 的 entry point**，而不是到处漂浮的 object method。
- 接口解析不是 `object → vtable → virtual function`，
  而是 **module ID + function ID**——静态、直接、容易 ABI 化。

一句话：**module 同时是 namespace + actor + scheduling boundary + ownership boundary**。
这是整个语言结构里最有特色的一点。

### 6.1 包模型：main / import / 包表（2026-10-12 用户拍板）

> 2026-10-12 用户拍板：**module 改名"包"**。§6 的 module 即包——资源与
> 生命周期边界的工程单位，同时是构建与分发单位。以下统一用"包"。

**有 main 的包 = Cargo 式双视图**：有 main 的包可构建为 executable，
无 main 的包为 library；同一个有 main 的包可被 import 当 library 用
（binary+lib 双视图）。**main 本人不可被 import**——caller 还得组装 argv、
main 要的是整个进程上下文（argv/env/信号处置），"过于狂野"。

生态对照（为什么是这个形状）：Cargo 显式二分（binary 不可被依赖）；
Go 一刀切（`package main` 不可 import，"is a program, not an importable package"）；
npm/Python 不分（入口靠元数据声明：`bin` 字段 / `if __name__ == "__main__"`）；
Zig 语言不分、只有 `build-exe`/`build-lib`。Cev 取"Go 的一刀切 + Cargo 的混装退路"：
有 main ⇒ executable（Go 模型），包可被 import 为 library（Cargo 混装），
唯独 main 本人不在 import 面内。npm/Python 的"入口靠元数据声明"撞显式性偏好，不学。

**包带 global struct**，import 时初始化；**link-time 包单实例**，
重复 import 为 no-op 非错误；global init 可异步但阻塞 importer；
**循环 import 编译期禁止**——阻塞-init 语义下循环 = 死锁（A.init 等 B、
B.init 等 A）或部分初始化可见（撕开 share-nothing）；escape hatch 是把
循环边拆成接口包（07-09 的 interface = module id + fn id 的 map 正好用上）。

**actor array 整体视为 package 实例粒度的单例**：global struct 一份、
多 head 共享；"link time"放宽理解为"main 跑之前"，单例语义不变。
（待定：多 head 并发写这份 struct 的规则，如 init 后只读——见 Q20。）

**包级静态单例存储与 `global`（2026-12-22 落地基础存储，2026-12-26 拍板不新造 `global struct` 语法）**：
- **不引入独立 `global struct` 表面语法**：以现有包级 `global var` / `global const` 作为 link-time 包单实例静态存储（每个包一份，重复 `import` 为幂等 no-op，循环 `import` 编译期禁止）；`sema` 在 `CevPkgInfo` 上按包汇总全部 `globals[]`、`init_fn` 与 `fini_fn` 元信息，LLVM IR 仍保持按包修饰的独立全局符号（便于未来分包单独编译时私有全局 `internal` 不泄漏布局、`pub` 全局直接 `external` 导出，同时避免不同原子变量被硬塞入同一结构体导致 cache line 伪共享）。
- **`import` 语义二重性**：编译期将 `const alias = import "...";` 绑定为目标包全部 `pub` 符号的**纯静态命名空间**（零运行期反射或虚表开销）；运行期对应一次幂等阻塞的 `ensure_init` 调用。
- **可见性正交边界**：默认（无修饰）= 包内可见；`pub` = 跨包 Cev 可见；`extern` = **纯 C ABI / FFI 专用**，绝不复用为 Cev 包间可见性关键字。
- **顶层静态存储 `global`**：语法为 `global var name: Type;`（零初始化）、`global var name [: Type] = const_expr;`、`global const name [: Type] = const_expr;`。仅允许**编译期常量表达式或零初始化**（禁止在初始化器里调用运行期函数或读可变状态）；**位置约束**：`global var` 必须出现在所有 `fn`（含 `sync fn` / `extern sync fn` / `extern await fn`）声明之前（允许 `struct`/`enum`/`typedef` 在前），确保全局可变状态集中于文件头部可一眼审计；`global const` 允许出现在顶层任意位置（危险分级：只读常量表位于 `.rodata` 且可取地址，无全局可变状态审计负担，便于就近贴合使用它的函数）。（并发共享所需的最小原子原语见 §13.2；`spawn` / `await.any` 局部指针逃逸拦截见 §9。）

**import vs include 是两码事，C 式文本 include 永不引入语言。**
import 是唯一的跨包复用机制（带运行时语义：link-time 单实例、触发 global init、
拿 actor 句柄、跨 actor 边界）；包内多文件天然同属一包，无需关键字
（Go/Rust/Zig 式）；代码片段复用走受控元编程；FFI 声明走 `extern`。
include 在包=actor 模型下是"偷渡进别人的失败域"——C 头文件地狱的根源。

**包表枚举反射 API**（锚定场景：2026-10-12 用户提出的 git-like CLI——
一动作一包、链接时自动组合、运行时枚举动作 + help 聚合）：
- 入口在 runtime；包表数据链接时烘焙；枚举范围 = 本链接单元内所有包；简单实现。
- 元数据（`name`/`help`/`entry` 三件套，放 global struct 还是包级 const，未定——见 Q19）
  即注册：`help` 命令遍历包表聚合；零注册胶水；漏注册在语言层面不可能
  （Go 的 `init()`+blank import 式静默缺失在此模型下不存在）。
- **"链接时自动组合"归构建系统**：DCE 会扔掉无引用包 → help 静默缺命令
  （最坏的失败模式），所以构建系统必须用 glob 强制把命令包加进链接集合；
  倾向方案：构建系统机器生成自动 import 清单文件（可 gitignore），main import 它，
  复用已有 import/init 语义，DCE 看到引用边；须写进构建规范
  （如包清单声明 `auto_link = ["cmd/*"]`，或约定 `cmd/` 目录语义）。
  反射枚举域 = import 闭包 + glob 强加 = DCE 画出的边界。
- bonus：Cargo 双视图下，子命令包可独立编译成独立二进制（git 原生多二进制发行），
  设计天然对上。

**`.jav` 扩展名评估存档**（2026-12-12 更新：已正式定名 Cev，源码扩展名定为 `.cev`，Q1 关闭）：旧名下 `.jav` 撞车但撞的是僵尸——
扩展名数据库注册为"Java Language Source Code"（Oracle 名下，流行度 Low）；
javac 只认 `.java`；无实际工具冲突。改名后扩展名随之改为 `.cev`。

**包-文件映射与向下递归包发现**（Q17 关闭，2026-10-12 用户拍板；2026-12-22 v1 细化；2026-12-27 Step B1 拍板）：
- **有 `cev.pkg` 文件的目录 = 包**。`cev.pkg` 采用极简 `key = "value"` 格式：
  - `name = "..."`（必填，包名，不含 `/`、`\`、空白或 `..`）；
  - `author = "..."`（可选，作者/命名空间标识，本地包可缺省，禁止占用保留值 `"std"`）；
  - `version = "..."`（可选，版本元数据，当前 Step B1 记录但不做隐式版本选择）；
  - 未知字段一律 fail-closed 报错。
- **跨平台包实现槽**：采用单平台后缀文件（如 `sys_linux.cev` / `sys_win32.cev` / `sys_posix.cev` / `sys_hosted.cev`），由编译器按目标平台择一编入同包 LLVM module。
- **四类 `import` 语法与严格命名空间边界**（当前允许顶层 `const alias = import "...";`）：
  1. `./...`、`../...`：显式相对路径（基于当前文件所在目录 `from_dir`，永不降格）；
  2. `std/...`：内置标准库命名空间（固定从 `std_root` 查找，`author = "std"` 永久保留）；
  3. 裸包名 `import "name"`（无 `/`）：仅按 `(author = "", name = "name")` 在本地无作者命名空间精确匹配，**绝不模糊回退匹配带 `author` 的包**（防止引入第三方依赖后意外撞崩本地裸名）；**裸名明确仅限本地/项目内命名空间，不承诺全局唯一**；
  4. 限定名 `import "author/name"`（单 `/`）：按 `(author, name)` 精确匹配；源码侧只写逻辑身份 `author/name`，不将托管商 URL/source 写死进源码（未来市场拉取来源与校验归属 manifest 依赖段 / lockfile）。
- **输入定根、向下递归发现与单进程单实例原则**：
  - 搜索根固定为本次编译的输入根 `root_dir`（输入目录即该目录，输入单文件即其所在目录），**绝不向上逐级查找父目录**（区别于 Cargo / `go.mod`）；包内使用裸名或 `author/name` 时同样以 `root_dir` 为查找根（支持同级子包互导与嵌套子包/`vendor` 树发现）；
  - 向下递归扫描跳过 `.` 开头隐藏目录、用 canonical 路径防 symlink/junction 成环（深度上限 64）、静默跳过未导入的损坏 `cev.pkg`；
  - **单进程单实例原则 + 闭包内重名 eager 报错**：同一进程内每个逻辑包 `(author?, name)` 至多允许唯一实例（与包级 `global` / `init()` / `fini()` 单例模型一致）；发现阶段不惩罚未被 import 的重名草稿包，但只要 `import` 闭包命中 ≥ 2 个同 `(author?, name)` 目录（包括不同 `version` 的多份目录），一律立即报错并列出冲突路径，**绝不隐式猜测或自动取最高版本**；
  - **未来扩展接缝（Step B2 后置）**：当前可执行/目标文件构建下，未命中的裸名/`author/name` 直接报错；未来“输出为库”模式立项时，可在同一未命中分支接入未解外部依赖降格为 DLL/SO + 降格清单 + 包 meta 双副本对账，源码语法与本地发现表零返工。
包内可分子文件夹组织代码，无 `cev.pkg` 的子文件夹只是代码组织，**不算子包**；
想独立成包就给子目录加自己的 `cev.pkg` 文件。比 Go 的"目录即包"更干净——
靠显式标记而非约定，声明与位置不可能撒谎。

**import 即函数调用 + 链接指引**（2026-10-12 用户拍板）：`import "foo"` =
① 链接指引（静态可枚举，链接器据此定包集合、烘焙包表）；② 幂等阻塞的 init
函数调用（语义即 `await foo.init()`：第一次真跑、后面 no-op；init 可异步，
importer 挂起等 completion）。**init 顺序 = import 执行顺序（DFS）**：
包自身的 imports 先跑完，再跑自身 init 体——依赖天然先于被依赖者，
拓扑序自然涌现，不需要额外 tie-break 规则。main 不可 import 不受影响
（import 调的是 init，不是 main）。函数体内的 import 语义同样自洽
（lazy init），v1 可先只允许顶层。

**import 通配符**（2026-10-12 用户要求支持）：`import "cmd/*"` 构建时展开为
cmd 下**直接子目录**中有 metadata 文件的包集合（单层 `*` 先行，`**` 以后再说）。
展开结果按**路径字节序（code-unit order，与 locale 无关）排序**——Bazel 的
`glob()` 官方文档即此规定；`readdir` 原生顺序是文件系统相关的（ext4 为 hash 序），
不排序必踩坑。**通配 import 只做链接 + 初始化，不把名字引进作用域**
（展开集合构建时才确定，裸名可见撞显式性偏好）；调度走运行时包表 / 常量数组。

**通配 import 返回值 = 受限静态反射**（2026-10-12 用户提出并修正）：
`mods = import "cmd/*"` 求值为**编译器常量数组**，成员 struct
`{模块名指针, FuncMeta 指针数组}`——注意是函数 **metadata** 指针，
不是函数指针（用户亲口修正）。FuncMeta 可解析函数名 + 完整签名
（参数类型列表 + 返回类型）；metadata 具体格式以后设计（Q22）。
这是教科书式的受限静态反射：反射点只有一个（import 通配），结果是
link-time 常量（编译器展开通配时即知包集合，数组物化进 rodata，
零运行时开销）。它和"链接时烘焙包表"是**同一份数据的两个视图**
（编译期视图 = 常量数组，运行期视图 = runtime 包表 API），
DCE 故事因此更硬：数组元素引用各包元数据，引用边显式存在，
跨包误删在构造上不可能。普通 import 语义统一为返回包描述符：
`ns = import "foo"` 即显式别名（顶替 Go 的 `import ns "foo"`）——
import 三重身份齐了：链接指引 + 幂等 init 调用 + 包描述符求值。
调用模式：框架约定 entry 签名，编译器用 metadata 做**编译期校验**
（签名不匹配直接报错），调用直接生成、零间接开销。
三处自动衔接：① FuncMeta 取 library 视图，天然不含 main；
② 签名描述复用 TypeDescriptor 机制（§8/动态世界四层）；
③ may-suspend 标记可进 metadata，与 Q3 的 effect 分析联动。

**DCE 闭环**（Q18 收敛，2026-10-12）：① 构建系统算出完整包集合
（import 闭包 + 通配展开）；② 拓扑排序（无循环已保证）；③ 链接器烘焙包表，
烘焙的包自动成为 DCE roots；④ DCE 只在包内删符号；⑤ 启动按序跑 global init。
**构建系统必须把"目录 listing 本身"当作构建输入**（增删子目录触发重算，
否则增量构建漏新命令——Bazel 用户交过这学费）。通配 import 取代之前倾向的
"构建系统机器生成 import 清单"方案：一行源码通配顶替一整套机器生成文件，
更干净。**命令重名不管**（用户拍板）：特定工程的约束，
与语言、包管理器、链接器无关。

**Project builder**（2026-10-12 用户提出，assistant 认可）：不用 make 系工具，
自研；用 Cev 自身编写（Zig 式自举，吃自己狗粮）；**模板驱动**
（metadata + 目录约定，95% 项目零构建代码）；留 pre/post 插入点跑 Cev 代码
做编排（hook 声明放 metadata 或约定目录，builder 编译后调用，
传只读项目信息 + 受限操作上下文）。Guardrail：① 编译器保持独立可用
（单包构建不经过 builder），打破自举循环依赖；② hook API 小而稳定，
只做编排不做构建逻辑（CMake/Gradle DSL 是反面教材）。标准管线：
发现包 → 解析 import（含通配展开→排序）→ 包集合 + 静态查循环 →
编译（增量：内容 hash + listing 输入）→ 链接 + 烘焙包表 → 产出。

---

## 7. 不做传统 OOP

```
object                        module
├── hidden state               ├── explicit state
├── vtable                     ├── explicit entry points
├── virtual dispatch           ├── explicit scheduling
├── implicit lifetime          └── explicit communication
└── method call
```

左边不是想要的基础模型，右边才是。

---

## 8. Ownership：明确，但不成为语言本身

与 Rust 思路差异最大的地方。不是认为 ownership 不重要——恰恰相反，
异步系统里这些问题必须是明确的：

- 谁拥有 frame？谁负责 resume？
- 谁负责失败？谁负责 cleanup？
- 谁拥有 buffer？什么时候可以释放？

但不希望程序员每天写 `'a` / `&mut` / `Arc<>` / `Pin<>` / `Send` / `Sync`……

方向：**ownership/lifetime 是 runtime/compiler 的结构性纪律，
而不是把整个语言变成 lifetime theorem prover**（编译器仅执行 Route A 明显逃逸检查，不提供借用证明；跨界借用寿命由程序员按契约负责）。

> ownership explicit ≠ ownership ceremony-heavy

> 设计注脚（2026-10-15，2026-12-23 校准）：Cev 刻意不引入 `'a` 生命周期证明系统。completion 模型里每个 frame 有唯一 owner 负责回收，使寿命归属清晰可追踪，但 owner 链本身并不证明指针形参、切片或 `Allocator` `ctx` 的借用安全（例如 `await.any` 输家 detach 或 `spawn` 共享借用）。编译器只执行 §9 Route A 的局部/形参明显逃逸检查，其余借用寿命由程序员按契约负责。

---

## 9. 每个 frame 有明确责任者（owner）

一个异步 frame 有明确的 owner，负责：memory、resume、ALS、failure、cleanup。
异步任务不是"谁都可以碰的一坨 Future"，它有明确生命周期：

```
create frame → running → suspended → resumed → completed / failed → cleanup
```

failure、资源回收从此有了真正的语义归属。

### 无取消语义（2026-10-07 用户拍板）

**frame 不能被取消。** 没有 cancellation 原语——这是 deliberate 的设计决定，
不是缺失的功能。能"停"下来的只有 stream（§5.1），通过 `stream.stop()`。

### Owner 身份（2026-10-17 用户拍板）

- **普通 frame 的 owner = caller**，一直上溯到 main；main 为根，自持有
  （self-owner）。await 即 caller 挂起等 callee，callee 完成后 caller 恢复
  并负责回收 callee frame——C 调用栈纪律在堆 frame 链上的重演。
- **spawn 的 frame 二选一**：① package-level object 持有引用
  （owner = 该包对象）；② 自由 frame，自持有（self-owner）——
  "意义的来源，生命周期的起止点"。
- **调用传参语义**（2026-10-17 细化，取代 blanket 复制规则）：普通呼叫链
  **默认传指针**（零拷贝）；callee 可能活过 caller 时（spawn / start /
  detach）参数必须 **move**（所有权转移进新 frame）。
  上述“caller 存活期 ⊇ callee 执行期”的纪律**仅适用于普通调用、`await` 与 `await.all`**（无取消语义保证 caller 在 callee 完成前不销毁自身 frame）。`spawn` 与 `await.any`（输家分支 detach）是 **detach 边界**：跨界借用属契约禁止而非编译器全量证明，违反即悬垂（例如经中间函数形参将调用方局部指针透传给 `await.any` 的输家分支，会因输家活过调用方 frame 而读到已回收内存）。
  目标语义（待 `move` 落地）：`spawn`/`start` 参数按 move 转移所有权（当前版本尚未实现 `move`，仍为按值拷贝，详见 §18）。
- **Route A 静态逃逸检查（2026-12-22 落地，2026-12-23 补齐 G2/G1-hybrid）**：
  - **局部指针/切片逃逸拦截**：在 `return`、`spawn` 与 `await.any` 处，编译期拦截源自当前函数局部变量的指针或切片（含 `local.&`、局部字段/元素 `.&`、局部数组 `.ptr`、结构体/数组/enum 字面量包装、局部数组切片 `arr[..]`/子切片、经局部变量单调传递的别名，以及经函数调用返回指针/切片/含指针聚合时的保守污点传播，如 `id(a[..])`、`fixed_buffer_allocator(fba.&)`）。
  - **`await.any` 形参借用收紧**：因 `await.any` 输家 detach 极易导致隐蔽悬垂，编译期额外禁止将源自函数形参的指针或切片直接传入 `await.any` 分支实参（请改传值或堆所有权句柄；待未来 `move`/逃逸标注落地后再按标注放行）。`spawn` 暂保留允许传入形参指针（如 `std/fs` 将共享 `.* File` 传入并发 `spawn` 读写），该路径的借用寿命由调用方显式保证。
  - **已知有意边界（调用者自负）**：Cev 不建设通用借用检查器；经 `global`/out 参数写入局部地址、经不透明 FFI 传递等路径属已知边界，由程序员负责；普通调用、`await` 与 `await.all` 维持零拷贝局部借用。
- **owner 不能先于 owned 消亡**（一般原则，2026-10-17）：消亡请求是异步的，
  completion 在 owned frame 清零时到达。实例：**包卸载是异步的**——包里的
  function frame 未消失不能完成卸载（正如栈没空时 unload library 会跑飞）；
  unload 请求发起后，包对象等其所有 function frame（含其拥有的 spawn frame、
  自持有的包代码 frame、未析构的 any-frame）消失，最后一帧消失即卸载完成
  （CQE）。病理注记：A 的 frame await 等 B、B 的完成又 gate 在 A 卸载上
  即死锁，属病理，文档记一笔即可。
- 术语澄清："栈变量"指 **frame 局部变量**（逻辑栈 = frame 链，见 §3），
  不是 thread 栈变量。

> ⚠️ 待澄清：owner 非正常消亡时（如包卸载）名下 frame 的归宿——见 §18 Q24；
> detach 瞬间的 ownership 转移规则（倾向：detach = 转 self-owner）待拍板。

---

## 10. 错误也是 completion

不喜欢 exception 那种"从控制流里 magically 冒出来"的模型。
倾向：

```
CQE
├── success
└── error
```

> 错误不是突然冒出来的魔法，而是 completion 的一种结果。

这和 SQ/CQ 模型是统一的。注意：**没有 cancelled 分支**——frame 不可取消（§9）；
`stream.stop()` 是独立机制，不是 CQE 的一种（其语义见 §18 Q15）。

### 错误处理两阶段（长期规划；v1 先落地扁平 `T ! E` 值形态）

> *[当前实现边界]* 下述 Phase 1（动态 handler 搜索 / fixer / 处置元数据 / `main` 错误递交平台终止处理器）为远期扩展规划，待 `std` 真实 IO 稳定后再增量挂入触发点；**当前 v1 唯一生效实现为文末「v1 表面语法与底层 `CevCqe` 直通」所述的单层扁平 `T ! E` + `CevCqe` 方案**（`spawn` 禁止返回 `T ! E`，`main` 返回 `void` 或 `i32`）。

**先抢救（代数效应式，未来 Phase 1），抢救失败退化为值（错误码式，v1 已落地）**——全程无隐式 terminate：

1. **抢救阶段**：子任务以错误完成时，按 callee 所在包 → caller 函数 →
   caller 所在包 → 沿调用链上溯做 handler 搜索。认领的 handler 按其结局执行：
   resume（重试/恢复）、re-raise（转换后继续上溯搜索）、显式 `swallow`。
   包级 handler"悄悄吞"被语法禁止（结局必须三选一显式写出，待最终确认）。
2. **退化阶段**：搜索到头无人认领，错误退化为**有类型的错误值**，在最近的
   await 边界物化：
   - 普通 `await`：await 表达式的值变为 `Err(E)`，caller 用 `if err`/match
     显式处理（Q8 语法）；
   - `await all`：该子任务的数组槽位记为 `Err(E)`（整体不失败；err 元素携带
     处置元数据：被哪个 handler 认领过 / 完全无人认领）；
   - `await.any`：首个完成的分支原样交付给 await 点（`CevCqe.tag` 与 `payload[2]` 原样透传，若为错误变体直接作为 `T ! E` 返回，其余输家分支的迟到 completion 静默丢弃）；
   - `spawn` 任务根：无 await 边界，错误值被丢弃（fire-and-forget 的定义）；
   - `main`：await 边界即程序边界 → 错误值递交给**平台终止处理器**
     （hosted 库：打印错误报告 + 进程退出码，类比 Rust `main -> Result`；
     freestanding：平台自定义，如 halt / reboot / 触发 fault）。

推论：**没有任何错误会隐式炸掉进程**。语言不提供 abort/exit 原语——
终止是**库（平台）**的事，不在语言里：hosted 下"退出"有 OS 可接，
freestanding 下根本没有"退出"的概念（无进程可退、无 OS 可接退出码），
语义只能由平台库定义。语言只保证两件事：错误模型本身不依赖任何退出概念（第二阶段结束于“值物化”），以及未来 `main` 的错误值可递交给平台终止处理器。

### 触发点定义：事件 vs 值（2026-10-12 规划，Phase 1 触发器）

10-08 的 phase 1（handler 搜索）一直缺触发器定义，此处补完。
**错误是 tagged union 值，但"触碰"它是事件**：

| 点位 | 语义 |
|---|---|
| 构造 unhappy union | **事件**：发起 handler 搜索 |
| `!` 解包遇 unhappy | **事件**：发起 handler 搜索（断言失败）|
| FFI / 系统边界入境（C-style → tagged union）| **事件**：= 构造（含错误 CQE 的转换）|
| `switch` / 模式匹配 | 值观察点，不触发 |
| `return` / 值传递 | 值流动，不触发 |
| `await`（async fn 返回 unhappy） | 值交付点，不触发 |
| FFI 出境（tagged union → C-style）| 显式转换，不触发 |

- **"退化"发生在构造点的搜索失败那一刻，不是返回时**：`r = Err(e)` 构造即触发；
  搜索失败后 `r` 即为纯值（有类型错误码）；`return r` 只是值传递。
  推论：**触发成本只发生在错误源头一次**——N 层原样返回 unhappy 都是零成本值传递，
  因为一次 handler 搜索本身走完全调用链（callee 包 → caller 函数 → caller 包 → 上溯），
  逐层重复触发是冗余的。
- **`!` = 带 handler 搜索的 `?`**：`x = f()!` 中 f 返回 unhappy，
  则从当前函数链发起搜索；找到 handler 按结局处置（resume 给出干净值则继续）；
  搜不到则本函数提前返回该 unhappy 值（纯值传递，不触发新搜索；
  caller 若也用 `!`，则由 caller 的 `!` 发起自己的搜索）。
  需要类型转换的转发（E → E'）视为新构造。
- **fixer 收敛形态**（08-20 分支"双轨 + unwind + abort"正式收敛，史料消化开放问题 Q6 关闭）：
  保留"错误是特殊控制流触发器"哲学与"在 failure site 拦截 + in-place 修复 +
  重试原操作"机制——构造时触发正是为了 frame 尚在、可 resume 重试；
  若错误只是纯值流到 `!` 才处理，"不展开栈原地修"无从谈起。
  **unwind 与 abort 之死**：handler 处置只有 resume / re-raise / 显式 swallow，
  无栈展开；搜索失败则值化，无 die。防无限循环沿用 08-22 规则
  （一个 fixer 只处理一次 failure attempt，search cursor 从外侧继续）。
- 编译器优化联动：静态可证明 handler 链为空的触发点，可消除为纯值构造
  （与 Q3 的 may-suspend effect 分析是同一套分析，一鱼两吃）。

> **v1 表面语法与底层 `CevCqe` 直通拍板（2026-12-22 扁平化重构）**：
> - **去 `.Err` 概念、单层扁平 tagged union**：错误联合类型采用 **`T ! E`**（不可嵌套：`(T ! E1) ! E2` 与 `expr!!` 为编译错误），其中 **`E` 必须为具名 `enum` 且不能声明 `Ok` 变体**。编译器将 `T ! E` 展平为单层 `u32` tag 的 tagged union：**`tag == 0` 恒为 `.Ok(T)`**（`T == void` 时 `.Ok` 无载荷），**`tag == 1 + k` 直接对应 `E` 的第 `k` 个变体及其载荷**——无外层 `.Err(...)` 包装、无双重 tag、无套娃 `switch`。
> - **构造与匹配**：成功写 `.Ok(v)` / `.Ok`；失败直接写错误变体（如 `.NotFound(-2)`、`.Busy`）或由类型为 `E` 的值隐式提升为 `T ! E`（如 `return err;`）；观察时在 `switch (r)` 中直接扁平匹配 `case .Ok(v):` / `case .NotFound(raw):`，亦支持 **`else (e):`**（仅当 `switch` 目标为 `T ! E` 且 `.Ok` 已被显式 `case` 覆盖时合法，将剩余错误变体重新打包为 `const E` 绑定给 `e`）；后缀 **`expr!`** 检查 `tag != 0` 并直接透传 `(tag, payload)`，与错误构造点共同构成 §10 唯一显式事件点。
> - **与 32B `CevCqe` 1:1 直通 ABI**：`CevCqe`（`user_data: u64`, `tag: u32`, `flags: u16`, `slot: u16`, `payload[2]: 2×u64`）的 `tag` 槽位直接承载 `T ! E` 的 `u32` tag（`0 = Ok`，非零 = 错误变体），完整的 16 字节 `payload[2]` 归 `Ok(T)` 与各错误变体载荷共享：只要 `max(sizeof(T), max_err_variant_payload) <= 16B`（含 `([] u8) ! E`、`str ! E`、`File ! IoError`、`usize ! IoError`），async 返回与 `await` / `await.all` / `await.any` / `@offload` **全程走内联 CQE，零 `sret`**；仅当载荷本身 `> 16B` 时自动回退 `sret`（同时仍写入 `CevCqe.tag`）。
> - **跨包错误边界**：不做 Zig 式全编译单元聚合总 `Err`（`anyerror` 会破坏 §18 Q24 动态加载包 ABI、独立编译，且装不下带载荷错误）；同域或薄封装包直接透传上游 `E`（`expr!` 零包装），跨域包对外声明自己的带载荷 `enum` 并在出错冷路径按值重打包（零堆分配、跨 DLL 布局确定）。v1 先落地 Phase 2 值形态、不可嵌套检查与静态空 handler 链零开销值化消除（§10 优化联动），Phase 1 动态 handler 搜索在 `std` 真实 IO 跑通后增量挂入已钉死的触发点。

- **Result 不可嵌套**（2026-08-20 初定，2026-10-15 用户重申继续有效）：
  `Result<Result<T, E1>, E2>` 是编译错误，`foo()!!` 非法。
  （其他 08-20 细节如"谁解 union 谁 free err"、"不鼓励传递 result union"
  仍待定，须再确认与两阶段错误模型 / tagged union 提案的兼容性。）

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
    - 统一使用显式传递的 `Allocator` 胖句柄（`ctx: .* void` + `vtable: .* const AllocatorVTable`），零隐藏全局分配，天然兼容 `--runtime=none` / `--freestanding`。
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

---

## 12. Static world 与 Dynamic world 共存

静态类型保持 layout-known / direct / zero-cost：

```
struct / int / float / pointer / array   ← 非常接近 C
```

进入 dynamic world 后才有：Tagged Value、TypeDescriptor、Handle、runtime check。

```
native boundary → explicit conversion → dynamic value
```

核心原则：**动态性存在，但只在需要它的边界付费**——
不为了动态性把整个语言 boxing。

> ⚠️ 待澄清：dynamic world 有没有 GC、谁做回收——见 §18 Q10。

---

## 13. Static type 是"机器结构描述"，不是数学证明系统

```
想要：  type → layout → ABI → machine
不要：  type → generic → trait → constraint → higher-order abstraction → type gymnastics
```

类型是描述机器结构的，不是让程序员花大量时间"证明类型"的另一种编程语言。

> ⚠️ 待澄清：泛型要到什么程度、有没有 comptime/宏——见 §18 Q7。

### `?T` 必然 Niche 与 Canonical Null 规格（2026-12-26 终定并实施）

- **`?T` 必然零开销 Niche（`sizeof(?T) == sizeof(T)`）与收口类型集**：拒绝“同一 `?T` 暗中在 niche 与 `{ tag, payload }` 间切换”的不透明布局；跨包与 FFI ABI 布局必须 100% 确定。当前 `?T` 仅支持三类具有确定性内在空位的类型：**指针 `?.* T`、函数指针 `?fn(...)`（含 `sync`/`extern`）、枚举 `?Enum`（纯枚举与带载荷 tagged union）**。
  - **明确排除 `?bool`**：避免把匿名三态糖混进类型系统；需要三态时显式定义具名 3 变体 `enum`（同样 1 字节且穷尽 `switch`）。
  - **禁止资源失败伪装成 `?T`**：文件/套接字打开、内存分配等有失败原因的操作一律返回 `T ! E`（如 `File ! IoError`、`[] u8 ! AllocError`）；`?T` 仅表达无错误语义的合法缺失。
  - 对满位宽或无内在 niche 类型（如裸整数、`bool`、`struct`、切片、`str`），写 `?T` 直接编译报错并指路显式 tagged union；不做 Rust 式 struct 字段借位 niche；禁止嵌套 `??T`（与 `T ! E` 不可嵌套同理）。
- **默认非空指针/函数指针 + Canonical 单值 Null**：
  1. **指针 `.* T` 与函数指针 `fn(...)` 默认非空**；可空必须显式写作 `?.* T` / `?fn(...)`，其 `null` 位模式**在 hosted 与 freestanding 下统一固定为 `0`**（不分裂包生态、保持 `.bss` 零初始化与 C FFI 同构；裸机若需访问硬件 `0x0` 地址如中断向量表，后续走显式整数地址 volatile 原语，不污染 `.* T` 非空语义）。
  2. **枚举 `?Enum`（含带载荷 tagged union）取底层 tag 全 1（`~0`，无符号即最大值、有符号即 `-1`）**作为唯一 canonical `null`（若 `enum` 显式将某变体赋值为全 1，则 `?Enum` 编译报错，不静默换位；带载荷 tagged union 的 `null` 态 payload 字节未定义且本身禁止默认 `==`）。
  3. 拒绝“一切非法值都算 null”的多重表示：canonical 之外的非法位模式（如 FFI/内存破坏写入的未用枚举 tag）不是 `null` 也不是合法值，在观察点（`switch`、`.?`、`== null`/`!= null`、`.@ok_or`）按四档构建模式处理——`Debug` / `ReleaseSafe` trap，`ReleaseFast` / `ReleaseSmall` 为调用方契约；单纯搬运不观察。
- **构造、观察、解包与 `T ! E` 桥接**：
  - **构造与判空**：`T -> ?T` 隐式提升（如 `var p: ?.* i32 = x.&;`、`var c: ?Color = Color.Red;`）；空值统一写 `null`；支持 `opt == null` 与 `opt != null`。
  - **穷尽 `switch` 解包**：`switch (opt)` 支持 `case null:` 与 `case .Some(v):`（或 `case .Some(_):`），列全两者即穷尽（禁止冗余 `else:`）。
  - **后缀强制解包 `opt.?`（四档检查）**：取出非空值 `T`；为空时 `Debug` / `ReleaseSafe` trap（`"unwrap null optional"`），`ReleaseFast` / `ReleaseSmall` 为调用方契约。支持链式后缀（如 `node.next.?.*`）。
  - **后缀桥接 `opt.@ok_or(err)`（`?T` → `T ! E`）**：非空产 `.Ok(v)`，为 `null` 产错误值 `err`（支持从上下文 `T ! E` 推断 `.ErrVariant` 简写），可直接衔接 `T ! E` 的后缀 `!` 传播（如 `users.get(id).@ok_or(.NotFound)!`）。
  - **`T ! E` 全档位强制解包 `res.@unwrap()`**：取出 `.Ok(v)`，若为错误变体则在**全部四档（含 `ReleaseFast` / `ReleaseSmall`）无条件 trap**（不设绕过档——OOM/IO 失败是运行期外部事件，绝不转为静默 UB）。
  - **非 `extern` Cev 函数返回 `?.* T` 告警**：编译器对非 `extern` 函数返回 `?.* T` 产出 `warning`（`extern` C 函数不告警），在标准库实践中检验是否存在真正必须返回 `?.* T` 的场景，防止“拿空指针扛失败”回潮。
- **数值 `.@cast` 检查与折叠规则**：
  - **断言式强转 `int.@cast(.* T)` / `int.@cast(Enum)`**：编译期常量非法（`0` 转非空指针、未声明枚举值）直接报错；运行期值在 `Debug` / `ReleaseSafe` 检错 trap，在 `ReleaseFast` / `ReleaseSmall` 为调用方契约。
  - **可失败转换 `int.@cast(?.* T)` / `int.@cast(?Enum)`**：`int -> ?.* T` 全值域合法（`0` 变 `null`，零开销）；`int -> ?Enum` 保留所有已声明变体值，将**一切未定义整数值统一折叠为 canonical `null`（全 1）**，使纯 Cev 转换永不产生脏位模式。
- **`global` 零初始化与 `enum` ABI 规则**：
  - `global var` 缺省零初始化仅对哨兵为 `0` 的 `?T`（`?.* T`、`?fn(...)`）合法并等于 `null`；对哨兵非 `0` 的 `?Enum`，无初始值的 `global var` 编译报错，强制显式写 `= null` 或具体初始值。
  - `enum` 取全 1 作 null 后，新增变体不改布局也不漂移 `null`；但变体集增删在语义层记为包 ABI 变更（源码级重编译靠穷尽 `switch` 兜底，二进制分发需升包版本）。
  - LLVM 侧不盲目对裸 `.* T` 贴 `nonnull`；仅当解包确认为非空且与目标规则一致时才利用非空信息。

### 三禁：源码层零隐式机制（2026-10-15 用户拍板）

源码语言层面彻底禁止三种隐式机制，**无逃生口**：

1. **零隐式数值转换**：任何数值类型之间的转换必须显式 cast。
2. **数组不退化**：数组不隐式退化为指针；调 C 函数时显式传 `.ptr` + `.len`。
3. **禁 C11 匿名成员提升**：Cev 定义的类型里，匿名 struct/union 成员不提升，
   访问写全路径（比 Zig 更进一步——Zig 的 translate-c 给生成名如 `unnamed_0`
   也不提升）。

> 注：这里的"退化"≠ C 的 array decay。Cev 数组模型里的"退化"指 descriptor 的
> 表示简化（一维时 descriptor 只剩一个 `usize` length），是表示层的事；
> "只缺最高维长度"（如 `Matrix[][4]`，extent={rows,4}）是 dynamic descriptor，
> 正经公民，不算"缺失"；三禁里的"不退化"指类型系统不做隐式 array→pointer 转换。

管辖范围是源码语言层面，FFI 侧不需要禁令豁免：FFI 声明里把 C 类型写死
（`c_int`、`c_size_t`），调用处显式 cast；C 的 vararg 类型提升是编译器按 C ABI
规则生成的 lowering，不属于语言层隐式转换，与禁令不冲突。

"显式标记的低安全模式"回退方案已明确拒绝——本语言内禁止就是禁止，不留口子。

### 13.1 表面语法基线：运算符、内建与 Hello World（2026-12-12 拍板）

- **最小 Hello World（v0 基线，对齐 Q11）**：
  ```cev
  fn main() {
      @println("Hello, Cev!");
  }
  ```
  `@print`（不自动换行）与 `@println`（自动末尾换行）**两个都保留**，同为值列表风格、共享底层实现（不依赖格式模板，精确排版走 `format`）。
- **内建命名空间 `@`（唯一写法，严禁前/后缀双写）**：`@xxx`（小写命名）统一表示编译器内建操作，与普通用户函数彻底隔离；每个内建只规定一种固定形态——逻辑/数学一元固定前置（`@not(x)`、`@neg(x)`、`@bnot(x)`），输出内建前置（`@print(...)`、`@println(...)`），值变换与元信息查询固定后缀（`x.@cast(i32)`、`x.@size`）。
- **一元运算符全后缀（无优先级）**：
  - 所有值访问与变换一元操作一律右置、从左到右按序应用（如 `p.*[4]`、`x.&`、`x.@cast(i32)`），串内无空格，串与外部由空格、括号、逗号、分号等分隔；彻底消除一元优先级表。
  - 与类型表达式方向同构（声明模仿使用，如 `.*[4]i32`，“切在哪里，右边剩下的就是类型”；暂试省略类型链中间的 `:`，只保留声明处分隔名字与类型的 `:`，如 `var p: .* const .* const i32;`，若后续遇文法冲突再调）。
  - 逻辑非、按位非不作符号前缀，统一走前置内建函数：`@not(x)`、`@bnot(x)`；由此把后缀 `!` 完整让渡给两阶段错误解包（`f()!`），零符号冲突（2026-12-22 放行前缀一元 `-x` 脱糖 `@neg(x)`，见 §13.3）。
  - **词法负字面量**：`-1`、`-3.14` 等由词法层直接识别为带符号数字字面量，无需写成 `@neg(1)`。
- **二元运算符（借鉴 Zig + 受控显式括号）**：
  - 整数算术分三类：普通（`+ - *`，对齐 Zig——有符号和无符号一视同仁，Debug/ReleaseSafe 下溢出中止、ReleaseFast 下 UB；v0 用纯 C11 `static inline` helper 检查溢出并中止）、回绕（`+% -% *%`，确定性截断回绕）、饱和（`+| -| *|`，钳位到类型上下界）。
  - 优先级与强制括号规则：
    1. **同运算符左结合免括号**：`a + b + c`、`a && b && c`、`a | b | c`。
    2. **仅保留 4 档大众直觉白名单**：`(* /)` > `(+ -)` > 比较（`== != < <= > >=`） > 逻辑（`&&` / `||`）；**`&&` 与 `||` 混用必须加括号**。
    3. **其余混用一律强制括号**：所有位运算（`& | ^ << >>`）与任何其他类混用、三类算术（`+`/`+%`/`+|`）之间混用、以及后续若引入自定义中缀，一律编译报错并要求显式括号。
- **`const` 与绑定可变性规则（2026-12-12 拍板）**：
  - **外层绑定与内层 `const` 分工（方案 A）**：用 `const x = ...` / `var x = ...` 区分绑定本身是否可变；类型链内部任意位置可插入 `const`，修饰紧跟其后的那一层级（如 `const p: .* i32` 为只读指针指向可变 `i32`，`var p: .* const i32` 为可变指针指向只读 `i32`）。
  - **内联穿透，指针截断**：经过内联容器（`[N]` 索引、`struct` 字段）时 `const` 向内穿透；经过指针解引用（`.*`）时 `const` 在此截断（浅层/物理 `const`，除非内层显式写了 `const`）。
  - **单向加 `const` 权限收窄**：允许隐式安全加 `const`（零比特变化、只收紧写权限，不属于 §13 三禁中的隐式数值转换），但须遵守多级指针健全性——`.* i32` → `.* const i32` 与 `.* .* i32` → `.* const .* const i32` 允许，`.* .* i32` → `.* .* const i32` 禁止；去 `const` 一律需显式强转。
- **函数声明、字面量定型与编译器架构（2026-12-12 拍板）**：
  - **Go/Zig 风格函数签名**：返回类型紧跟参数列表 `)` 之后、不用 `->`，如 `fn add(a: i32, b: i32) i32 { return a + b; }`；返回 `void` 时省略返回类型（如 `fn main() { ... }`）。v0 同时允许 `fn main()`（自动退出码 `0`）与 `fn main() i32`（返回值即退出码）。
  - **未标注字面量定型**：数值字面量先按无类型常量参与目标上下文推断并做范围校验（如 `var a: u8 = 10` 合法，越界编译报错），无上下文时默认落成 `i32` / `f64`；一旦定型，严格执行零隐式数值转换。
  - **编译器架构拆分**：`cevc`（Pure C11）拆分为可复用静态库 `cev_core`（`compiler/include/cev_core.h` + `compiler/core/`：零文件 I/O、零全局可变状态、宿主持有源码零拷贝借用、Unit Arena 持有输出、支持可选 `CevAllocator`、输出结构化 `CevDiag` 以兼容可读化报错与未来 LSP）与薄 CLI 壳（`compiler/cli/`）。
- **字符串表示与 `.len`（2026-12-12 拍板）**：`.len` 一律为物理字节长度（UTF-8 byte length，O(1)，不含末尾 `\0`）；字符串字面量在 `.rodata` 末尾隐式补 1 字节 `\0`（方便零拷贝同步 C FFI）；非字面量普通运行时切片不承诺带 `\0`。
- **结构体、数组字面量与 `typedef`（2026-12-12 拍板）**：
  - 结构体定义与字面量：`struct Vec2 { x: i32, y: i32, }` 与 `Vec2{ x: 1, y: 2 }`（显式具名初始化、字段不可缺省、严禁匿名成员提升；字段沿用内联 `const` 穿透 / 指针 `.*` 截断规则）。
  - 数组字面量与 `.len`：`[1, 2, 3]`（目标上下文推断元素类型并查范围，无上下文默认 `i32`/`f64`）；定长数组与字符串均支持 `.len`（返回 `usize`）。
  - 类型别名：`typedef ArrPtr = .* [4]i32;`（禁止循环 `typedef`）。
- **`null`、`char` 字面量、多进制整数、复合赋值与 `.ptr`（2026-12-12 拍板）**：
  - **`null` 可选空值字面量**：无类型空值关键字，仅匹配可选类型 `?T`（`?.* T`、`?fn(...)`、`?Enum`，如 `var p: ?.* Node = null;`、`var cb: ?sync fn(i32) i32 = null;`、`var c: ?Color = null;`、`p == null` / `p != null` / `null.@cast(?.* T)`）；非空指针 `.* T` 与非空函数指针 `fn(...)` 不接受 `null`，严禁赋值给整数或与整数比较。
  - **字符字面量 `'a'` 与前端转义解码**：前端在 `cev_core` 内将 `'...'` 与 `"..."` 中的转义序列（`\n`、`\t`、`\r`、`\0`、`\\`、`\"`、`\'`、`\xHH`；不支持 C 八进制转义）解码为精确字节值/字节数组；`'a'` 作为无类型字节/整数常量可按目标整数类型范围检查定型，无上下文时默认 `u8`。字符串字面量可包含 `\0`，`.len` 严格为解码后字节数，且 `.rodata` 末尾仍隐式补 `\0`。
  - **多进制整数字面量**：支持十进制、`0x` 十六进制、`0b` 二进制、`0o` 八进制（均支持 `_` 分隔符）。
  - **复合赋值语句**：支持全部 16 个二元算术/位运算复合赋值（`+=`、`-=`、`*=`、`/=`、`%=`、`+%=`、`-%=`、`*%=`、`+|=`、`-|=`, `*|=`, `&=`、`|=`, `^=`、`<<=`、`>>=`）；仅作语句（非表达式，禁止链式赋值），右侧表达式整体结合，`lhs` 仅求值一次，且严格遵守 `const` 不可变与零隐式数值转换规则。
  - **`.ptr` 属性**：定长数组 `a: [N]T` 的 `a.ptr` 产生 `.* T`（可变左值且元素非 `const`）或 `.* const T`（`const` 绑定或只读元素）；字符串 `s: str` 的 `s.ptr` 产生 `.* const u8`。数组永不隐式退化为指针。
- **`enum`（统一纯枚举与单类型载荷 tagged union）与现代无贯穿 `switch`（2026-12-20 拍板）**：
  - **统一 `enum` 定义**：纯标签枚举与带载荷 tagged union 统一使用 `enum`（将 `union` 预留给未来 C FFI 裸内存重叠 `extern union`）。支持可选底层 tag 整数类型与显式枚举值（如 `enum Color : u8 { Red = 1, Green = 2, Blue = 4 }`，省略 `: IntType` 时默认 `u32` 从 `0` 递增，编译期校验范围与重复值）；每个变体携带 **0 个或 1 个显式类型**（如 `enum Shape { Circle: f64, Rect: RectData, Empty }`，多字段载荷复用具名 `struct`，不做匿名内联多字段）；载荷按值内联存放（零隐式堆分配，禁止无指针直接值自递归）。
  - **构造、`.@tag` 与判等边界**：表达式构造写全名（`Color.Red`、`Shape.Circle(3.5)`、`Shape.Empty`）；禁止枚举隐式转整数，提供后缀内建 `x.@tag` 显式读取底层 tag 整数值；纯无载荷 `enum` 直接支持 `==` / `!=`，带载荷 tagged union 不提供默认 `==`（避免 union 残留脏字节与对齐 padding 的 `memcmp` 陷阱，判变体用 `.@tag`、拆内容用 `switch`）。
  - **现代无贯穿 `switch`（`case Pattern: Body` + `else: Body`）**：采用贴合 C/Go/Swift 习惯的 `case ...:` 与 `else:`（不引入 FP 风格 `=>` 箭头），但**每个分支自动结束、严禁隐式 fallthrough、不劫持外层循环无标签 `break;`**；同时作为语句与值表达式（分支体与 `if` 一致：单表达式或 `{ ... }` 块，多语句产值配合具名块 `blk: { ... break :blk v; }`，必定退出的块按 `noreturn` 与其它分支类型合并；`{ ... }` 块分支末尾逗号可省，单表达式分支间以逗号分隔）。
  - **模式简写、双入口解构与穷尽性检查**：
    - `switch` 模式内同时支持简写 `.Circle(r)` 与全写 `Shape.Circle(r)`，支持 `.Circle(_)` 丢弃载荷与逗号合并多模式（如 `case .Red, .Green:`、`case 'a', 'e', 'i', 'o', 'u':`）。
    - **双入口指针/值解构（严守 `const` 穿透，零隐式引用）**：`switch (s)` 下 `.Circle(r)` 默认绑定只读值 `r`（禁止对 `r` 赋值），单分支写 `.Circle(r.&)` 则要求 `s` 为左值并将 `r` 绑定为指针 `.* T`（若 `s` 不可变则为 `.* const T`）；对枚举指针 `switch (ptr)` / `switch (s.&)` 时，所有带载荷分支 `.Circle(r)` 的 `r` 统一绑定为指针 `.* T`（或 `.* const T`），原地修改统一写 `r.* = ...`。
    - **穷尽检查与整数/字符 `switch`**：对 `enum` 未列全变体时强制要求 `else:`，**已穷尽全部变体时禁止写冗余 `else:`**（编译报错，防止后续新增变体被静默吞掉）；同时支持整数与字符 `switch`（强制 `else:`，检查重复常量）。具名 `switch` 的 `continue :label val` 留待后续统一完善块控制流时落地。
- **默认异步 `fn` 与显式硬契约 `sync fn`（2026-12-20 拍板，收口史料 A2 分叉）**：
  - **默认异步与显式 `sync`**：普通 `fn` 默认异步，函数指针类型同样默认异步（`fn(...)`）；强制连续执行的同步函数与同步函数指针显式标记为 `sync fn ...` 与 `sync fn(...)`。
  - **防“踏空”静态调用传染规则**：`sync fn` 是硬语义契约（承诺强制连续执行、绝不挂起、绝不被 Runtime 时间片切走，用于悲观锁临界区、内核中断/回调与极致热循环），**编译期严禁调用任何未标 `sync` 的普通 `fn` 或默认异步函数指针**（`sync` 要求向所有 callee 静态强制传染）；反之普通 `fn` 可自由调用普通 `fn` 与 `sync fn`。
  - **FFI 边界归属（2026-12-23 定型为三档显式语法，详见 §11.2）**：禁止裸 `extern fn`；原地非阻塞直调写 `extern sync fn`（带 `{ ... }` 函数体则为导出给 C 的 `ccc` 回调定义），池化阻塞调用写 `extern await fn`（仅异步 `fn` 可调，支持 `await`/`await.all`/`await.any`/`spawn`），整块线程亲和卸载写 `@offload(...)` + `@mode_require(offload);`。原生异步 FFI 另走 §11 submit/complete SQ/CQ 协议。
  - **严格从左到右串行求值**：函数实参、二元操作数与复合字面量元素统一按从左到右确定性串行求值（`foo(bar(1), baz(2))` 等价于 `t0 = bar(1); t1 = baz(2); foo(t0, t1)`，保证副作用/错误触发顺序确定且单槽 `scratch_sqe`/`scratch_cqe` 绝不嵌套冲槽），现阶段不引入数组展开传参语法糖。
  - **双轨物理 ABI 与有界短函数下沉门槛**：显式 `sync fn` 无条件走“纯 CPU 寄存器 + OS 线程临时栈 `preserve_nonecc` 直接 `call/ret`”；未标 `sync` 的普通 `fn` 若经调用图逆向不动点分析满足“无异步/`@yield()` ∧ 无循环/递归 ∧ 静态传递指令成本 `cost(f) <= K`（如 `K = 256`）”，自动下沉至同一套纯寄存器 `preserve_nonecc` 快路径（封死无循环指数倍增 DAG 时间爆炸）；其余普通 `fn` 走“Slab Frame + 每线程复用 `w->scratch_sqe`/`w->scratch_cqe` + `musttail` 直跳 + 超时刷入真实 SQ/CQ”。
  - **Track 2 Heap Frame 影子提升与时序紧凑化（2026-12-21 落地）**：由 `sema` 为左值根变量打标 `CEV_LOCAL_ADDR_TAKEN`（沿 `.field` / `[i]` 追根、遇 `.*` 截断；`switch (s)` 下 `.Variant(r.&)` 标 `s` 而非 `r`），并由 `compiler/core/frame_plan.c` 对每个 Track 2 函数构建与 `codegen_ll.c` 严格同构的段图（`G_full` / `G_epoch`，含 `defer` 展开与 Path C2 菱形分支），完成三类槽划分（`CEV_SLOT_ALLOCA_ONLY` / `CEV_SLOT_FRAME_ONLY` / `CEV_SLOT_SHADOW`）、切点精确 spill/reload 集计算（将 `spill_bits` 与 `loop_pre_spill_bits` 视为隐式 `use` 封死条件部分写 `undef` 覆写 `%Frame`）、循环不变量 preheader spill 外提与纯冷只透传变量 loop-exit reload 下沉，以及 `[W x i64]` First-Fit 字节偏移池复用（固定占 `%Frame_<name>` 第 `2` 字段，`sret`/`ret_slot`/`out_args_slot`/`blk_args_slot` 与 `>32B` 大聚合及跨切点一次性临时槽归 `FRAME_ONLY`，局部根左值跨切点赋值/下标仅暂存字节偏移而非 `alloca` 指针）。
  - **纯计算循环尊重放行与 1-cycle `@yield()`**：无 Frame 调用的纯算术 `while` 循环默认连续跑完（保 LLVM 寄存器化与 SIMD 向量化），同时提供前置内建 `@yield()`（仅允许在非 `sync` 函数中调用，编译为 1-cycle `slice_budget` 倒计数 + 真超时才入环让出）。
  - **四档构建优化与检查模式（借鉴 Zig，2026-12-21 拍板，2026-12-23 明确边界，2026-12-26 补充 Windows 零 CRT 内存原语保底）**：通过显式 `-O Debug | ReleaseSafe | ReleaseFast | ReleaseSmall`（兼容小写 `debug | release-safe | release-fast | release-small`，故意不设含糊的 `--release`）正交解耦优化器力度与运行期检查——① **`Debug`（默认）**：`-O0`，开启运行期检查；② **`ReleaseSafe`**：`-O2`，保留全部轻量 O(1) 运行期检查；③ **`ReleaseFast`**：`-O3`，关闭运行期检查（普通整数 `+ - *` 与 `@neg` 生成 `nsw`/`nuw` 释放向量化，`@mode_require` 与 `@memcpy` 重叠检查分支剥离为 0 指令；编译期静态检查仍 100% 生效）；④ **`ReleaseSmall`**：`-Os`，语义同 `ReleaseFast` 并以代码体积为优化目标（Windows 零 CRT 原语 `runtime/cev_win_nostdlib.c` 保底 `-O2` 且 `memcpy` 带 C11 `restrict`，避免 `-Os` 将 `memcpy`/`memmove`/`memset` 退化为逐字节标量循环）。
  - **`Debug` / `ReleaseSafe` 运行期检查清单**：普通整数算术（`+ - * / %`、`@neg`）溢出与除零 trap、数组/切片下标越界 trap、`@mode_require(offload)` 间接调用线程亲和检查、`@memcpy` / `std/mem.copy` 区间重叠 trap（`"memcpy alias"`）。
  - **明确不查清单**：`ReleaseSafe` **不查**悬垂借用、use-after-free、double-free 或数据竞争（寿命与并发安全属于程序员契约责任，见 §1 安全模型声明）。
- **表面一致性与推荐排版风格（2026-12-22 拍板）**：
  - **多空格推荐排版**：类型前缀/修饰符之间推荐保留空格（如 `.* i32`、`.* const i32`、`[4] i32`、`[2] .* i32`），视觉层级更清晰；词法层兼容无空格紧贴写法，未来 `cev fmt` 以多空格风格作为规范输出。
  - **`@size` 与 `@tag` 语义界定**：`expr.@size` 始终是**编译期静态 `sizeof(typeof(expr))` 且绝不对 `expr` 做运行期求值**（零副作用，返回 `usize`，与 C `sizeof(expr)` 一致；运行期字节长度一律用 `.len`）；`x.@tag` 统一语义为“读取 `enum` 的底层 tag 整数值”（纯枚举即枚举值本身，tagged union 即当前激活变体的判别式）。
  - **一元内建 vs 二元操作符分工**：`@not(x)` / `@neg(x)` / `@bnot(x)` 走前置内建而 `&&` / `||` 保留中缀符号，是因为中缀二元运算已有 4 档优先级白名单 + 强制括号约束无歧义，而消除一切前缀一元符号可彻底消灭前/后缀一元优先级表，并将 `!` 完整让渡给两阶段错误解包（`f()!`）。

### 13.2 原子原语与底层硬件扩展边界（2026-12-22 拍板）

- **6 个最小原子内建（已落地，`fn` / `sync fn` / `--freestanding` 均可用）**：
  - `@atomic_load(ptr: .* const T) T`（`acquire`）
  - `@atomic_store(ptr: .* T, val: T) void`（`release`）
  - `@atomic_fetch_add(ptr: .* T, val: T) T`（`acq_rel`，仅整数）
  - `@atomic_fetch_sub(ptr: .* T, val: T) T`（`acq_rel`，仅整数）
  - `@atomic_swap(ptr: .* T, val: T) T`（`acq_rel`）
  - `@atomic_cas(ptr: .* T, expected: T, desired: T) bool`（强 CAS，`acq_rel` / `acquire`）
  - **严格无锁立场**：上述 6 项在主流 64 位目标架构（x86-64 / ARM64 / RISC-V 64 / LoongArch64 / WebAssembly64）均有原生硬件无锁指令覆盖；Cev 拒绝像 C/C++ 一样为超宽类型悄悄退化为全局互斥锁表（隐性锁会破坏无锁契约、引入死锁与运行库依赖），不支持原生无锁的宽度或类型必须在编译期明确报错。
- **原子类型扩展护栏**：
  - **当前白名单**：8/16/32/64 位有/无符号整数（含 `isize`/`usize`）、`bool`、指针 `.* U`（`fetch_add`/`fetch_sub` 仅整数）。
  - **平滑可扩展**：C 式无 payload `enum`（按底层整数宽度降级）与 `f32`/`f64`（按等宽 `i32`/`i64` bitcast 降级 `load`/`store`/`swap`/`cas`）。
  - **禁止仅按字节尺寸放行 `struct`**：未来若允许 1/2/4/8 字节小 `struct` 参与原子操作，必须同时满足两项编译期硬前置条件——① `align == size`（避免 ARM64/RISC-V 对齐硬件异常与 x86 split-lock 锁总线惩罚，依赖 §18 `packed`/`align` 布局控制定型）；② 无未初始化 padding 字节或保证零填充（避免 `cmpxchg` 因脏 padding 字节发生假失败）。
  - **超宽与 32 位目标边界**：不跨平台承诺 128 位原子（ARM64 需 LSE2/CASP、x86-64 需 `cmpxchg16b`、RISC-V 64 无标准指令）或 32 位目标上的 64 位无锁原子。
- **内存序覆写与内存屏障（未来扩展约束，语法待定）**：
  - 现有 6 个默认内建（`acquire` / `release` / `acq_rel`）作为零心智负担的标准入口；未来若引入显式内存序覆写或独立 fence 原语，必须对现有调用保持 100% 向后兼容。
  - 显式 CAS 失败内存序必须遵循 LLVM / C++11 约束：不得为 `release` 或 `acq_rel`，且强度不得高于成功内存序。
- **内嵌汇编（`asm`）架构边界（未来扩展约束，语法待定）**：
  - **双轨执行与调用约定约束**：内嵌汇编块不可挂起（无 cut point），严禁篡改栈指针/帧指针或跨函数跳转；必须要求显式声明输入、输出与 clobber（含 `"memory"` clobber），绝不引入 MSVC 式无约束裸汇编，以保证与 Track 1 `preserve_nonecc` 寄存器分配及 LLVM 优化器安全协作。
  - **与 MIR / Track 2 帧布局的配合**：若汇编操作数涉及当前函数局部变量地址，必须经由 MIR `MIR_INST_ADDR_OF` 触发 `MIR_LOCAL_FLAG_ADDR_TAKEN`，确保该局部固定在稳定帧槽中而非裸寄存器。
  - **跨平台配套**：内嵌汇编天生绑定目标 ISA，工程落地时需与目标架构条件编译能力配套。

### 13.3 切片 `[]T` v1、前缀 `-x`、`errdefer` 与窄版未使用检查（2026-12-22 拍板）

- **切片 `[] T` / `[] const T`**：
  - **布局与属性**：固定 16 字节胖指针 `{ ptr: .* T, len: usize }`（LLVM IR `{ ptr, i64 }`，与 `str` 同构），提供只读 `.ptr` 与 `.len`；可放入 `struct`、`enum` 载荷、`global var/const`；**禁止出现在 `extern sync fn` / `extern await fn` C FFI 签名中**（C 边界继续显式传 `ptr + len`）。
  - **构造与可寻址性**：支持 `arr[lo..hi]` / `arr[lo..]` / `arr[..hi]` / `arr[..]`（数组永不隐式退化）、切片再切片 `s[lo..hi]`、指针显式构造 `p[lo..hi]`（必须提供上界 `hi`）；**禁止对右值临时数组切片**（如 `[1, 2, 3][..]` 或 `make_arr()[..]` 直接编译期报错）。
  - **空切片字面量 `[]`**：仅在期望类型为 `[] T` / `[] const T` 时合法（无上下文直接报 sema 错）；`len = 0`，`ptr` 为对齐非空哨兵 `inttoptr(align_of(T))`（误解引用立即 segfault，符合应炸尽炸；代码生成上再切片禁发 `inbounds` GEP、零长拷贝不调 `memcpy`，防止优化器借哨兵指针生成 poison）。
  - **内存拷贝内建与 `std/mem` 双原语（2026-12-26 拍板并落地，不引入语言级 `restrict` 关键字）**：
    - 编译器提供对称的底层前缀内建 `@memcpy(dst, src, len)` 与 `@memmove(dst, src, len)`（`dst` 须为可变 `.* u8` / `.* void`，`src` 为 `.* u8` / `.* const u8` / `.* void`，`len: usize`，返回 `void`，`fn`/`sync fn`/`--freestanding` 均可用）。四档均在调用 LLVM intrinsic 前先跳过 `len == 0 || dst == src`（保护空切片哨兵指针并放行自拷贝，保持剩余路径 `noalias` 成立）；`@memcpy` 在 `Debug`/`ReleaseSafe` 下额外执行 $O(1)$ 重叠检查（`|dst - src| < len` 时 trap `"memcpy alias"`，恰好相邻 `|dst - src| == len` 合法），随后降级至 `@llvm.memcpy`（`ReleaseFast`/`ReleaseSmall` 直降 `@llvm.memcpy` 视为契约 UB）；`@memmove` 降级至 `@llvm.memmove`。
    - `std/mem` 提供对称切片封装 `copy(dst: [] u8, src: [] const u8) usize`（调 `@memcpy`，禁重叠）与 `copy_overlapping(dst: [] u8, src: [] const u8) usize`（调 `@memmove`，永远重叠安全），两者均截断至 `min(dst.len, src.len)` 并返回实际拷贝字节数。（**Breaking change**：取代旧版返回 `void`、逐字节正向涂抹的 `mem.copy`，需左移/右移重叠的场景改用 `mem.copy_overlapping`。）
  - **最外层有限协变**：仅允许最外层 `[] T` → `[] const T` 隐式转换，**严禁递归协变**（如 `[] [] T` → `[] [] const T`、`.* [] T` → `.* [] const T` 一律报错）。
  - **`str` 语义钉死**：`str` 是 **UTF-8 约定、非编译器强制不变量**（字面量仍在 `.rodata` 末尾补 `\0`）；`str` 支持 `s[i]`（只读 `u8`）与 `s[lo..hi]`（按物理字节切出 `str`，不承诺 `\0`），支持零成本显式互转 `s.@cast([] const u8)` 与 `bytes.@cast(str)`，OS/FFI/解析边界显式校验 UTF-8。
  - **Zig 模型越界检查**：`Debug` / `ReleaseSafe` 下，**定长数组 `[N] T` 与切片 `[] T`/`str` 的下标及切片边界均做运行时检查**（负数有符号下标同步拦截 trap，常量负数直接编译期报错），越界走 `cev_rt_trap`（freestanding 下 `@llvm.trap()`）；`ReleaseFast` / `ReleaseSmall` 两档省略运行时检查（slab frame 内数组越界写进相邻槽位 ASan 无法替代，故检查归属语言语义层）。
- **前缀一元 `-x`**：
  - 仅放行前缀 `-`（保留 `@not` 避开 `!foo()!` 与后缀 `!` 撞车，保留 `@bnot`）；后缀结合力高于前缀，`-foo()!` 解析为 `-(foo()!)`；允许 `-x` 与 `- x`，紧邻无类型整数字面量（如 `-128`）仍做常量折叠，其余脱糖为 `@neg(x)`。
- **`errdefer`**：
  - 纯编译期语法糖（无运行时栈展开），仅允许在返回 `T ! E` 的函数内使用；与 `defer` 共用**块级 LIFO 清理栈**——正常离开块时注销不跑，仅在函数以错误变体返回（显式 `return .Busy;` / `return err;`、后缀 `expr!` 传播失败、或动态 `return res;` 运行时 `tag != 0`）时沿活跃块链逆序执行。
  - **按引用捕获**：`defer` 与 `errdefer` 均捕获变量本身而非注册时刻的快照，清理执行时看到最新值（循环内注册同理）。
  - **原生支持 `await`**：经 CFG-MIR `lower_stmt` 直接降级，清理体内可调用 `async fn`（如 `std/fs` 的 `close`）；禁止 `return` / `break` / `continue` / `!` 传播出清理体；v1 暂不引入 `|err|` 捕获语法。
- **窄版未使用值检查**：
  - 仅检查两类错误：① **`T ! E` 裸语句丢弃报错**，显式忽略必须写 `_ = expr;`（裸丢弃属于隐式忽略，`_ =` 才是显式选择）；② **未使用的局部 `const`/`var` 绑定报错**（`_` 开头名称豁免）。
  - 函数参数、`import` 别名与普通非 `Result` 表达式语句丢弃暂不限制（当前无 warning 通道，避免误伤接口占位参数）。

### 13.4 `defer` 独立规格与 `cevc` CLI 标志总表（2026-12-23 归档）

- **`defer` 清理语句规格**：
  - **块级 LIFO**：`defer { ... }`（或单语句 `defer stmt;`）在所属词法块退出时按注册逆序执行（正常落出块、`return`、`break`、`continue` 及 `expr!` 错误传播均会沿退出路径逐层展开活跃块清理栈）；与 `errdefer` 共用同一套块级 LIFO 清理栈。
  - **按引用捕获与异步支持**：`defer` 体内直接按引用访问外层局部变量（看到清理执行时刻的最新值），并原生支持调用异步 `fn` / `await`（经 CFG-MIR `mir_lower.c` 展开为显式控制流边）。
  - **静态控制流护栏**：`defer` / `errdefer` 体内禁止出现 `return`、`break`、`continue`、嵌套 `defer` / `errdefer` 或后缀 `!` 传播（编译期显式报错，绝不静默丢弃或崩溃）。
- **`cevc` CLI 标志总表**：

| 标志 | 说明 |
|---|---|
| `<entry.cev \| pkg_dir>` | 输入单文件或含 `cev.pkg` 的包目录（包内递归发现子目录 `.cev`，遇子包 `cev.pkg` 停止穿透；单文件入口同样校验平台后缀） |
| `-o <path>` | 输出文件路径（可执行文件、目标文件或 `.ll`） |
| `-c` / `--emit-obj` | 仅编译至目标文件 `.o` / `.obj`（不链接 hosted runtime；禁止显式 `--io`） |
| `--emit-ll` | 仅输出文本 LLVM IR（禁止显式 `--io`） |
| `--dump-ast` / `--dump-mir` | 输出前端 AST / CFG-MIR 调试视图（禁止显式 `--io`） |
| `-O Debug\|ReleaseSafe\|ReleaseFast\|ReleaseSmall` | 四档优化与运行期安全检查模式（默认 `Debug`；`Debug` 下用户 IR `-O0`、runtime `-O2`） |
| `--target <triple>` | 目标三元组（驱动平台后缀筛选、LLVM IR `target triple`、交叉校验与 `-c` 交叉目标文件编译；`*-none-*` 自动解析为 `--runtime=none`） |
| `--runtime=auto\|win32\|posix\|none` | OS 平台底座选择（`--freestanding` 等价 `--runtime=none`，`hosted` 为 `auto` 兼容别名） |
| `--io=auto\|io_uring\|iocp\|offload` | 异步 IO 完成引擎选择（与 `--target` 交叉校验，仅 hosted 链接模式可用） |
| `--cc <path>` | 显式指定编译 LLVM IR 与 runtime 的 C 编译器（默认探测 `clang`，兜底 `zig cc`） |
| `--c-src <file.c>` | 附加直链 C 源文件（当前临时上限 16 个） |
| `--link-libc` | 显式链接宿主 libc（Windows 默认零 CRT；Linux hosted 暂默认链 libc） |
| `--rt-stats` / `--no-rt-stats` | 开关 `CEV_RT_STATS` 运行时热路径统计（`Debug`/`ReleaseSafe` 默认开，`ReleaseFast`/`ReleaseSmall` 默认关，ABI 100% 兼容） |
| `--std <dir>` | 指定标准库根路径（用于 `import "std/..."` 解析） |

---

## 14. 并发模型：事件 + 资源，而不是线程 + 锁

基本单位不是 thread / mutex / condition variable，而是：

> frame / module / actor / SQ / CQ / mailbox / event

CPU thread 只是**执行资源**，不是程序语义本身：

- Thread ≠ Task
- Thread ≠ Stack ownership
- Thread ≠ Actor

一个 frame 可以在不同 worker 上迁移。

### 14.1 内存模型与并发可见性保证（2026-12-22 拍板）

- **跨任务共享状态**：同一 frame 可在不同 OS worker 线程间迁移；多个并发任务对同一可变存储（`global var` 或共享堆对象）进行无同步普通读写属于数据竞争（未定义行为）。跨任务并发共享读写必须使用 §13.2 的 `@atomic_*` 原语，遵循 LLVM / C++11 内存模型的 `acquire` / `release` / `acq_rel` happens-before 语义。
- **运行时结构化同步的隐式 happens-before**：
  1. **`spawn` 提交边**：调用者在 `spawn f(args)` 之前完成的全部内存写入，严格 happens-before 被派生子任务 `f` 的入口执行（由无锁 SQ / mailbox 的 release-acquire 交接保证）。
  2. **Completion 到达边（`await` / `await.all` / `await.any`）**：子任务完成前的全部内存写入，严格 happens-before 对应 completion 到达后调用者恢复执行的读取（对 `await.any`，仅对胜出分支建立该 happens-before；落败分支在后台独立运行至结束，不得假定其已写完）。
  3. **`@offload` 切换边**：进入 `@offload` 前的写入 happens-before 阻塞线程池中的执行体；执行体结束前的写入 happens-before 切回原协程恢复后的代码。
  4. **单帧串行迁移保证**：单个 frame 在任意时刻最多只在一个 worker 上运行，其跨挂起点的帧状态在每次暂停与恢复之间由调度器自动建立 happens-before；单任务内普通局部变量无需原子修饰。

---

## 15. 设计哲学：Controller DOF ≥ Controlled Object DOF

如果被控对象具有 parallelism、ordering、backpressure、cancellation、
affinity、resource ownership 等维度，那么 runtime 的控制接口也应该能表达
这些维度——不能让一个贫乏的 scheduler abstraction 强行控制复杂异步系统。

这就是反感 `Everything = Future / Promise / Task` 的原因：
它把一个多维系统压缩成了单一抽象。

> ⚠️ 待澄清：调度器具体暴露哪些控制旋钮、用户能否自定义调度策略——见 §18 Q6。

---

## 16. 架构总图

```
Language
                       │
              sequential C-like code
                       │
              ┌────────┴────────┐
              │                 │
           call()             await
              │                 │
          sync FFI          suspend frame
                                │
                         ┌──────┴──────┐
                         │             │
                        SQE           frame
                         │             │
                    OS/device       sleeping
                         │             │
                         └──────┬──────┘
                                │
                               CQE
                                │
                                ▼
                         resume frame
                                │
                                ▼
                         sequential code


             ┌──────────────────────────┐
             │          Module          │
             │                          │
             │ state                    │
             │ functions                │
             │ actor-local storage      │
             │ mailbox                  │
             │ scheduling               │
             │ ownership/lifecycle      │
             └────────────┬─────────────┘
                          │
                   module/function ID
                          │
                     direct dispatch
```

---

## 17. 最准确的定义（转述）

> 它不是"一个更好的 async/await 语言"，而是一个
> **以 completion-oriented execution 为机器模型、
> 以 frame/continuation 为控制流模型、
> 以 module/actor 为资源边界、
> 以 C-like static representation 为数据模型**的系统语言。

贯穿始终的核心张力：

> **让程序员写简单的顺序代码，但底层不要为了这个简单
> 而牺牲机器级的可解释性和控制力。**

---

## 18. 待澄清的问题（Open Questions）

回答后我会把结论写回对应章节，并在这里标记已解决。

- [x] **Q1 名字**（2026-12-12 拍板）：正式定名 **Cev**（扩展名 `.cev`），取代原暂定名「Jav」，评估见 §0。
- [ ] **Q2 目标平台**：首要目标是 Linux（io_uring）吗？Windows IOCP / macOS kqueue
      进不进首版？裸机 / 嵌入式在不在 scope 里？
- [x] **Q3 `await` / `await.all` / `await.any` 语义**（2026-12-22 最终定型，砍掉 `start` 关键字）：
      `await.any` = 首个完成胜出（原样返回 `T ! E`，输家由自持有 `any-frame` 静默吸收，详见 Q13）；`await.all` = 并发等待全部完成，同构返回 `[N]T`、异构走路线 A 解构 `const (a, b) = await.all(...)`（详见 §5）。
- [x] **Q4 取消与 owner**（2026-10-07 已定一半）：**无取消语义**；唯一能停的是
      `stream.stop()`。owner 身份已定（2026-10-17）：普通 frame owner = caller，
      上溯至 main（根，自持有）；spawn frame 二选一（包对象持有 / 自持有）。
      剩余：owner 非正常消亡（包卸载）时名下 frame 的归宿——见 Q24；
      detach 瞬间的 ownership 转移规则待拍板（倾向 detach = 转 self-owner）。
- [x] **Q5 Frame 内存**（2026-10-07 已定）：每次 `await` 在**堆上新建 frame**，
      frame 即栈帧；worker thread 栈只是临时"大 register file"（scratch）。
      剩余：分配器策略（per-module arena？全局堆？frame 池化？）对性能的影响评估。
- [ ] **Q6 调度器**：每个 module 自带 scheduler，还是全局 work-stealing 线程池？
      用户能否自定义调度策略（比如 affinity）？§15 要求的"控制旋钮"
      具体是哪些？（2026-12-20 基线补充见 §11.1：首版单 `CevRt` 实例一对原子 MPMC SQ/CQ 环；未来两级队列位置偏好按 `Caller SQE flags > 目标资源/实例亲和 > Runtime 默认局域优先` 叠落，且 `Local SQ -> Global SQ` 单向批量上溢、`Global SQ -> Local SQ` 空时回填。）
- [ ] **Q7 类型系统**：泛型要到什么程度？有 comptime / 宏吗？
      `struct` 布局是否完全 C 兼容（packed / align 可控）？
- [x] **Q8 错误语法（v1 扁平 `T ! E` + `CevCqe` 已落地，Phase 1 动态 handler 搜索延后至 v2）**：`T ! E` 单层扁平 tagged union（`tag == 0` = `.Ok`，`tag == 1+k` = `E` 变体，零 `.Err` 包装）、`switch` + `else (e):`、后缀 `expr!`、`errdefer` 与 must-use（含 `spawn`/`await.all`）已全部落地（详见 §10 与 §13.3）。以下保留早期 Phase 1 讨论记录备查：`x = await foo()` 失败时具体怎么写？
      `if err` 分支？Result 式返回值？取消和错误在语法层面是否可见区分？
      （2026-10-08 已定 handler 搜索语义：错误即 CQE 中的 tagged union 值；
      搜索顺序：callee 所在包 → caller 函数 → caller 所在包 → 沿调用链上溯；
      **spawn 任务根与 `await any` 的 any-frame 为截止点，不再上溯**；
      `await all` 的 any-frame 对错误穿透（执行中即沿链做 handler 搜索），
      最终以数组返回。`await any` 下子任务错误被 any-frame 静默收集
      （不触发 handler 搜索）；仅全失败时的聚合错误物化为
      any-frame 的 completion 值，handler 搜索从 await 点调用方链重启。
      待定：包级 handler 结局必须显式（resume/重试、re-raise、显式 `swallow`
      标记三选一，"悄悄吞"语法禁止）。
      （2026-10-08 已定 spawn 语义：spawn 按定义就是 fire-and-forget，
      不返回可 await 的 handle；spawn 起来又想等属滥用，一律用 `await all`。
      推论：spawn 的任务函数必须是**错误封闭**的——所有错误路径在任务内部
      显式收敛（handler 结局显式化规则在此强制执行）。
      （2026-10-08 用户修正：取消"spawned root 扔给 main / main 不接则 terminate"
      规则。新规则——**抢救失败退化为值**：handler 搜索到头无人认领，错误退化为
      有类型的错误值，在最近 await 边界物化（普通 await→`Err` 值；
      `await all`→数组槽位记 `Err`；`spawn` 根→丢弃；
      `main`→进程干净退出，类比 Rust `main -> Result`，待确认）。
      全程无隐式 terminate。待定：跨包错误表示（tag 全集/统一表示）；
      err 值的处置元数据格式；诊断钩子（debug 构建记录被丢弃的 spawn 错误？）。
      已决（2026-10-08）：语言不提供 abort/exit 原语（平台库的事）；
      不对普通值做 must-use 强制，但 `T ! E` 禁止裸语句静默丢弃、显式丢弃须写 `_ = expr;`（裸丢弃是不显式，`_ =` 才是显式选择，详见 §13.3；
       accidental 漏检留给 linter）。
- [ ] **Q9 Module 间通信**：只有 mailbox 吗？是否允许共享内存？
      如果允许，同步原语是什么（还是坚持"事件+资源"，不用 mutex）？
- [ ] **Q10 内存回收**：有没有 GC（哪怕只在 dynamic world）？
      frame / buffer 的释放是确定性的（owner 负责）还是需要某种回收机制？
- [x] **Q11 MVP 范围**（2026-10-17 用户拍板，三档路线）：
      **v0**（hello world）：同步子集 + builtin `print` + C 转译后端 +
      `zig cc` 驱动（单包、单文件、Linux x86_64）。验证：程序入口（`_start`→
      `main`，argv 形状）、字符串字面量的 static 表示（rodata 布局）、
      同步调用的 frame（走 thread 栈，与 C 一致，Q14 最小实例）、
      构建闭环（单包→编译→链接→可执行文件）、退出（平台终止处理器最小实例，
      hosted Linux 下即 exit syscall）。**零新概念**：无 await、无堆 frame、
      无 FFI、无包系统。**v1**：前端改发**文本 LLVM IR**（`.ll`，可读可调试）；
      同步 FFI（`extern`，§11 前半）。**v2**：`await` + 堆 frame +
      io_uring 后端；异步 FFI（submit/complete ABI，§11 后半）。
      v0 故意一个新概念都不引入：起步的意义是让工具链先转起来，
      不是把设计一次性兑现。（2026-12-12 `/grill-me` 细化：v0 同时允许
      `fn main()` 与 `fn main() i32`；驱动层支持 `--cc` / `CC` / `clang`/`cc`/`zig cc`。）（2026-12-20 更新：`cevc` 默认后端正式切向文本 LLVM IR + `runtime/`，作为持续更新的 Pure C11 bootstrap。）
- [x] **Q12 语法与自举（v1 表面语法基线与 Pure C11 `cevc` bootstrap 已定型，详见 §11.2 / §13.1 / §13.3 / §13.4）**：已定（2026-11-18、2026-12-12、2026-12-20、2026-12-23）：C/Zig 风格大括号 + 分号；Go/Zig 风格函数签名（`fn add(a: i32, b: i32) i32`，无返回值省略）；表达式/语句界已定；一元全后缀 + `@not`/`@neg`/`@bnot` + 词法负字面量；二元借鉴 Zig 三类算术（普通整数有符号/无符号统一 Debug/ReleaseSafe 下溢出中止、ReleaseFast 下 UB）+ 4 档白名单/其余强制括号；未标注字面量上下文推断定型（无上下文默认 `i32`/`f64`）；v0 `@print` 与 `@println` 两者皆留（值列表风格）；`@` 内建唯一写法，严禁前/后缀双写；`const`/`var` 外层绑定分工 + 类型链任意层插入 `const`（内联穿透、指针截断、单向加 `const` 收窄）+ 暂试省略类型链中间 `:`；字符串 `.len` 为物理字节长度且字面量 `.rodata` 末尾补 `\0`（普通切片不承诺）；`struct` / 数组字面量 `[...]` / `typedef` / 具名 `break`/`continue` 与具名块（含未用标签报错）已定；`null` 空指针字面量、`'a'` 字符字面量与前端转义解码（`\n \t \r \0 \\ \" \' \xHH`）、`0b`/`0o` 多进制整数字面量、16 个复合赋值语句（`lhs` 单次求值）与 `.ptr` 属性（仅显式获取，数组不隐式退化）已定；统一 `enum`（纯枚举 + 单类型载荷内联 tagged union、可选 `: IntType` 与显式值、`x.@tag`、纯枚举支持 `==` 而带载荷无默认 `==`）与现代无贯穿 `switch`（`case Pattern: Body` + `else: Body`、不劫持 `break`、`.Variant` 简写、`switch (s.&)` 与 `.Variant(r.&)` 双入口解构、穷尽检查与禁冗余 `else`、整数/字符 `switch`）已定；默认异步 `fn` + 显式 `sync fn`（严禁调非 `sync` 防“踏空”）+ `sync fn(...)` 函数指针已定；`extern await fn` 走 `CevRt` 实例级共享懒启动专门线程池 + `extern sync fn` 显式非阻塞原地 `call ccc`（禁止裸 `extern fn`）（带 `{ ... }` 函数体则为导出给 C 的原生 `ccc` 回调定义）+ 调用点 `@offload(foo(...))` 整块提升与函数首行 `@mode_require(offload);` 契约已定；编译器拆为 `cev_core` 静态库 + `cevc` CLI 壳（Pure C11 持续 bootstrap + Cev 复用主体代码自举并发前端已定）。待定：`await` 语法细节（四档构建模式 `Debug` / `ReleaseSafe` / `ReleaseFast` / `ReleaseSmall` 已定）。
- [ ] **Q13 await any 的"输家"归宿**：无取消语义下，`await any` 先返回后，
      没被选中的子任务怎么办？继续跑完（detach）？有没有办法让它们停
      （比如包一层 stream 再 stop）？——这是"无取消"最直接的代价。
      （2026-10-08 已定：输家继续 detach 跑完；其迟到 completion（含错误）
      静默丢弃，不转播、不进 handler 搜索。剩余：有无办法让输家停，
      如包 stream 再 stop。）
- [x] **Q14 同步 call 的 frame**（2026-12-20 拍板）：采用双轨物理 ABI——① 显式 `sync fn` 无条件走纯寄存器 + OS 线程临时栈 `preserve_nonecc` 直接 `call/ret`（严禁调非 `sync` 防“踏空”）；② 未标 `sync` 的普通 `fn` 经逆向不动点分析满足“无异步/`@yield()` ∧ 无循环/递归 ∧ 静态传递指令成本 `cost(f) <= K`（如 `K = 256`）”时自动下沉纯寄存器快路径，其余走“Slab Frame + 每线程复用 `w->scratch_sqe`/`w->scratch_cqe` + `musttail` 直跳 + 超时刷入真实 SQ/CQ”；③ 表达式严格从左到右串行求值（无数组展开语法糖）；④ 纯计算 `while` 循环默认尊重放行，提供 1-cycle 摊销时间片检查的 `@yield()` 内建供显式协作让出。
- [ ] **Q15 stream.stop() 语义**（2026-11-18 起按 §5.2 Pipe 模型重定义，
      旧定义作废）：`stop()` = 给 source 注入 EOF（completion，不是取消），
      pipe 随即按 EOF 传播自然结束。待定：注入 EOF 是同步生效还是发一个
      EOF 命令进队列？正在 pending 的 SQE / 未到达的 CQE 怎么办？注入后
      已在跑的 `on_data` / 已挂起的 `next()` 如何收尾？资源谁回收？
- [ ] **Q16 stream 的创建与归属**（2026-11-18 起按 §5.2 Pipe 模型重定义）：
      pipe / 组件谁创建、owner 是谁？组件能否跨 module 传递？长期 pipe
      （source 永不 EOF）必须建在长寿 frame 里吗？ownership 可否显式转移
      （给包对象持有或转自持有）？
- [x] **Q17 包-文件映射**：已拍板（2026-10-12）：有 metadata 文件的目录 = 包；
      无 metadata 的子文件夹只是代码组织，不算子包。
- [ ] **Q18 DCE 与构建 glob 配合**：闭环已定（2026-10-12）：构建系统算包集合
      （import 闭包 + 通配展开）→ 链接器烘焙包表（= DCE roots）→ DCE 只在包内；
      目录 listing 本身是构建输入；通配 import 取代"机器生成 import 清单"方案。
      剩余：写进构建规范的具体形式（包清单声明 vs 目录约定）。
- [ ] **Q19 命令元数据三件套位置**：`name`/`help`/`entry` 放 global struct
      还是包级 const？（2026-10-12 git-like CLI 场景，未定。）
- [ ] **Q20 actor array 多 head 并发写规则**：global struct 一份、多 head 共享
      已定；并发写规则未定（如 init 后只读？写时谁仲裁？）。
      （2026-10-12 包模型讨论，未定。）
- [ ] **Q21 metadata 文件格式**：文件名叫什么、什么格式（TOML？）、
      必填/选填字段（包名缺省目录名、main 标记、command 描述符、hook 声明…）。
- [ ] **Q22 FuncMeta / 包 metadata 完整格式**：函数 metadata（名、签名、
      may-suspend 标记…）、TypeMeta/ConstMeta 扩展位、与 TypeDescriptor 的对接。
- [ ] **Q23 project builder 细节**：hook 阶段划分（v1 先 pre/post？）、
      hook 上下文 API 形状、增量构建的输入指纹（内容 hash + listing）。
- [ ] **Q24 import 创建的包对象与 OS 级动态加载（LoadLibrary/dlopen）的配合**
      （2026-10-17 用户要求研究，部分已定）：**包卸载是异步的**已定（§9）——
      包里的 function frame 未消失不能完成卸载（栈没空时 unload library 会跑飞）；
      unload 请求发起后 completion 在 frame 清零时到达。
      **Runtime 分层目标**（2026-10-17 夜用户拍板）：争取 Zig 档——实例作用域的
      重 runtime，以 V8 `Isolate` / Lua `lua_State*` 为参照。轴不是"有没有 runtime"
      （连 C 都有 CRT：Windows 下 OS 调的是 `mainCRTStartup` 不是 `main`，
      Linux 下是 `_start` → `__libc_start_main`），而是"runtime 的全局状态能不能
      有 N 份"。设计 invariant：**CevRT 的每一块状态必须能回答"哪个 instance
      拥有我"**——答不上来、答"进程"的，即向 Go 档（进程单例、动态加载先天残废）
      滑落。**代码单例 + 状态实例**：RT 代码单例（版本/ABI 在此层），RT 状态可
      N 实例；版本检查管代码层，实例作用域管状态层，正交。
      **版本检查方向**（2026-10-17 夜定）：DLL 只声明自己的构建版本（事实，取区间
      `[min, max]` 不只下限）；RT 在 DLL init 时被调用
      `cevrt_check_compat(dll_version)`，由 RT 裁决兼容/不兼容（判断）。原则：
      **版本是事实，兼容是判断；事实由过去声明，判断由现在做出**——让 DLL 预判
      未来的 RT 版本是构造上就不 calibrated。版本查询函数是"不朽 API"，
      ABI 永不 breaking（鸡生蛋的起点）。
      **"炸"语义**：炸得早、炸得响、炸得干净——init 返回明确错误（含双方版本号），
      host 拒载该包；host 继续还是退出是 host 的政策。不炸成 UB/神秘崩溃。
      **版本纪律**：ABI break ⇒ MAJOR bump，无例外（"不许猜"在版本层面）；
      检查信的是版本号承诺，纪律崩了检查就是摆设。
      **三种部署形态**：① RT 独立 DLL + exe 内 slim shim（薄 launcher 模式，
      java.exe→jvm.dll、mscoree→CLR 为先例，主流收敛形态）：shim 极薄、ABI 永不变；
      shim 找 RT DLL 的查找策略必须显式定义（防 DLL 劫持）；包 DLL 直接链 RT DLL
      的 import lib（比"exe 导出符号"更顺，Windows 上后者是反习惯用法）。
      ② RT 静态链入 exe（exe 导出符号给包 DLL）：文件最少；RT 升级 = 换 exe。
      ③ 否决：RT 静态链入每个包 DLL（N 份 RT，版本地狱）。
      **init 协议**（规则非建议）：`check_compat` 必须是包 init 导出的第一行；
      init 不在 DllMain 里做（loader lock 红线），走显式 init 导出。
      剩余已收敛（2026-11-19 用户确认候选默认）：① 卸载默认不卸载
      （永不 FreeLibrary / `RTLD_NODELETE`），显式卸载走 `await foo.fini()`
      先 join 所有被拥有的 frame 再 unmap；② init 顺序写死一种——静态
      import table 绑定归 OS loader，显式 LoadLibrary/dlopen 归 Cev，
      init 永不在 DllMain/constructor 里跑；③ 包粒度 = 动态库粒度，
      用 OS 语义保包代码单实例（注：RT 代码单例已定，这里只剩包代码
      多份问题）。③ 子问题已定（2026-11-19）：一个动态库可以同时
      ship 多个包，加两条约束——每个包在进程里只有一个 shipping 模块
      （防同一包被静态链进两个 DLL 变两份 global）；同 DLL 的包
      同生共死（显式卸载须 join 全部同 DLL 包的 frame 后再 unmap）。
      ④ scope 第 0 问已拍板（2026-11-19）：包可动态加载（选 B）；
      rt.dll/rt.so 必须最先加载且单进程强制单实例（与"RT 代码单例"一致）。
      候选方向：包不可卸载（只 load 不 unload）可彻底规避③。
- [ ] **Q25 具名 break/continue 与 await/frame 边界（前端设计）**
      （2026-11-18 原则已拍板，细则待定）：原则——词法上能写出来的
      `break`/`continue` 都算合理用法，前端想办法让它成立；frame 边界是
      实现细节，不是语义边界；`break` 不是跳，是完成目标（给目标发一个
      completion，见 §10/§2 的 completion 模型）。待定：前端 5 处改造的
      落地形式——LabelDef/LabelEnv 是否进 frame header、切段时 LabelEnv
      如何带过 `await`、清理链的 detach 顺序与 `break` 带值的 move 规则、
      出口 live 集取交集的 liveness 分析是否全局化、`continue` 的
      loop-carried state 放哪。另：跨 function 传 label 的 A/B 两种写法
      （A：`break_cap<T>` 当参数传；B：`start worker() with break :outer`）
      用户倾向**否决**（疑为“永远不会支持的语法”，因其本质是把出口
      continuation + 清理链打包成值传过去，换名闭包），待最终确认；
      在 Pipe 模型下跨 frame 信号应走 completion/`await all` 返回值，
      不走 label，见 §5.2。
      **前端变换分层（2026-11-18 用户拍板“可以”）：** ① 源码层保持
      结构化（`if`/`while`/`for`/`break:outer`/`await` 都留着，靠结构
      做检查：break 合法性、清理顺序、guard 跨 `await`、live 集交集）。
      ② 中层切成段图，切点是 await + label/goto + 循环头，彻底切碎；
      每段是直线代码、中间不挂起，带 live-in/live-out、清理链、后继段
      （带值）；`break`/`continue`/`goto`/`await`/`return` 在此层全是
      段转移，`break` 是带清理链、带值的完成目标，不是机器跳转。
      ③ 底层落成 IP-in-frame：每段一个号（= IP），frame 里存 `ip: u32`，
      LLVM 里入口一个 `switch (ip)` 分发到各段，段尾要么 `ret`（完成）、
      要么存下一个 IP 再挂起、要么直接 `br` 到下一段。状态机 = 去函数化
      的 CPS（continuation 不用闭包，用（frame，IP）对表示）；不另搞
      全 CPS（代码爆炸、LLVM 看不懂），不把源码写成 goto 面条（丢结构，
      检查没法做）。可重入 frame 同一套机器：入口是普通函数，第一参数
      是 QE，先 switch Cev 的 fn，fn 的分支内再按 await 切段；IP 分两层，
      外层是这次处理哪个 QE（QE 间无 IP，处理完回 mailbox 等下一个），
      内层是这次处理挂在哪个 await 上。本质复杂度见 §19 续7：此变换是
      本质复杂（挂起 × 控制流 × 清理 × liveness 的组合），但 Cev 比 C++
      coroutine 简单（无析构、无异常、无闭包、无取消），且可增量做
      （先只做 await，再加 break/continue，再加 goto，再加可重入 frame）。
- [ ] **Q26 Pipe 接口与 start 写法**（2026-11-18 名字已拍板：
      就是 `on_data` 和 `next`；语义与背压待定）：① 已定：`on_data`
      与 `next` 语义上都是 async（见 §5.2）；`on_data`/`next` 的
      剩余名字（`on_eof`/`on_error`/`pause`/`resume`/`close` 等）
      待最终拍板。② `on_data` 调用方是 `await`（串行、背压靠挂起）
      还是 `start` 在 `await all` 里（并发）？默认是哪种？③ `start`
      必须在 `await any/all` 里是否适用于所有 `start`，还是仅 pipe
      的 `start`？④ 背压双机制的细节：带内 CQE 的命令集是否只有
      `Success+pause` / `Success+continue` / `Err(CLOSED)`，还是另有
      `Flush` 等？`pause()` 后已在途的 push 如何处理？`resume()` 未
      pause 时是否 no-op？`close()` 后已在途的 `on_data` / 已挂起的
      `next()` 如何收尾？⑤ Push 遇满的默认策略：block（挂起）为默认？
      drop / 报错为显式选项？buffer 归谁、大小多少、满了谁负责？
      ⑥ Filter 一头 push、一头 pull 时的适配 buffer 归谁、大小与满策略？
- [ ] **Q27 Pipe 的驱动与持有**（2026-11-18 已定 pipe 无 loop、纯事件
      触发；同日追加：每个组件就是一个 frame、frame 一次只处理一个 chunk、
      小锁由前端搞定）：已定：组件即 frame，pipe 组装按顺序把上下游地址
      记进 frame，SQE/CQE 按地址流动；pipe 本身是接线记录 + 持有 + 等完成，
      不是处理数据的 frame；frame 可复用但一次只处理一个 chunk，busy 时
      下一 chunk 进 mailbox 排队；小锁 = mailbox 入队锁 + busy 标志，由
      前端生成，用户不写。待定：pipe 的 frame 是否就是等组件完成的
      any-frame？组件的 owner = pipe 还是 caller？组件实例化时传的参数
      （buffer、背压策略、重试次数等）放哪？Pipe 结束的条件形式化：
      是否所有组件都完成（EOF/Err 传播到头）才算 pipe 完成？中途一个
      组件 Err 时，pipe 是立刻以 Err 完成，还是等其余组件也收尾？
      组件实例能否跨 pipe 复用（还是必须每 pipe 新建实例）？
- [ ] **Q28 两条 pipe 共享业务结构的并发规则**（2026-11-18 原则已拍板，
      机制待定；同日追加：用户自己创建、自己加锁）：原则——收发两条 pipe
      操纵同一个业务结构，一边断了，另一边在下一个事件上看见共享结构变化，
      自行转换到重试/退出流程；协调靠共享结构 + 下一个事件的检查，不靠
      取消、不靠隐式 kill；共享结构由创建两条 pipe 的 caller 持有，两条
      pipe 按 §9 默认传指针借用。已定：共享结构用户自己创建、自己加锁，
      runtime 不顺序化、不仲裁、不跟踪绑定关系；网络绑 client session、
      GUI 绑窗口对象；多路 inbound/outbound 聚合到同一结构也不管。
      待定：① 事件是否还按包/any-frame 顺序化，还是完全并发、只靠用户锁？
      （用户倾向后者，见 Q30。）② 挂起在 `next()` 里的 pipe 如何被另一边的
      close 唤醒——是否以 `Err(CLOSED)` 完成其 pending 的 `next()`？
      ③ `await` 点上业务结构必须处于一致状态的规则怎么写？④ 与 Q9
      （module 间能否共享内存）与 Q20（多 head 并发写）的关系？
      ⑤ 挂起的 `next()` 被 close 唤醒时，唤醒方是谁——关的那一方、
      runtime，还是共享结构自己的 `close()` 方法？
- [ ] **Q30 用户加锁的规则（乐观锁为主）**（2026-11-18 用户倾向，
      细则待定）：① 乐观锁的 API 形态：读版本 + 做事 + 提交时 CAS，
      版本变了重试还是返回 Err？重试次数有界吗？重试时已做的副作用
      （如已提交的 SQE、已改的局部状态）如何处理？② 悲观互斥锁的
      适用范围：只许同步临界区（区内无 `await`）？前端如何检查 guard
      寿命不跨 `await`——liveness 分析还是类型上 guard 不可跨 `await`？
      ③ 异步互斥锁（挂起等锁、不是阻塞线程）要不要提供？何时用乐观、
      何时用悲观、何时用 channel/message，文档怎么写？④ 锁只管变更
      互斥、不管寿命：session/window 提前死时，借用它的 pipe 如何以
      `Err(CLOSED)` 收尾、不得留悬垂指针？
- [ ] **Q29 可重入 frame 的语法形态（QE 模型，方案 A）**（2026-11-18
      用户拍板 A、handler 概念撤回；语法与编号待定）：① 可重入 frame
      是 `init` + **唯一入口函数**（参数即一个 QE，体内 `switch` 分发），
      没有按 tag 分到不同 handler 的一层；`on_data` / `next` 等是
      stream 域里某些 function number 的名字。② `init` 可否 `await`？
      init 完成前 frame 是否就绪、期间到的 QE 排队还是拒绝？
      ③ 顺序化的范围：每 frame 一次只处理一个 QE，还是每包/每
      any-frame 一个？④ 进入内 `await` 挂起时，frame 状态（局部变量）
      如何保存、mailbox 如何排队？⑤ 普通函数与可重入 frame 在类型
      系统里是否区分（两种函数类型，还是同一种函数加标记）？
      ⑥ QE 的具体形状（2026-12-20 已定最小 Runtime 基线：64B `CevSqe` / 32B `CevCqe` / 64B `CevFrameHdr` 与硬件 `pending[cid]` 侧表策略，见 §11.1）：子类型**不是 switch 的**——具体代码显式指定
      子类型，不同类型的 QE 不能投递到一个地方；每种子类型有自己的
      投递点 / 等待点（Cev QE 进 mailbox、走唯一入口；io_uring CQE
      只在写明的等待点等，NVMe / RDMA 同理）。Cev 子类型的公共头
      字段（kind、fn、userdata、res/status、flags）与尺寸、payload
      按 fn 定型的检查方式；硬件 CQE 不带 fn 时由 userdata 在该子
      类型的等待点恢复 fn 的规则。⑦ Stream 域的 fn 编号表（on_data /
      on_eof / on_error / next / pause / resume / close 各是几号）。
      ⑧ 直通细节（frame 内直接 call 式）：同一 frame 代码提交到
      io_uring SQ / NVMe SQ / RDMA QP 时，边界声明的写法（`call
      io_uring_sqe` / `loop wait io_uring_cqe` 的语法）、提交目标
      如何指定、CQ 等待由谁负责、回来的完成如何交回发它的那个等待
      点（不进统一入口）。⑨ RDMA 注：SQ/RQ/CQ/EQ 在实现上都是
      circular queue（ring，单生产者单消费者），verbs API 不暴露
      叫 ring 的对象，与 io_uring 显式的 SQ ring / CQ ring 不同；
      Cev 的 RDMA 子类型按 verbs 的 QP/SQ/RQ/CQ/WQE/WC 来，不另造
      一个 ring 抽象。

---

## 19. 修订记录

- 2026-10-07：v0.1 初稿。由早期设计讨论整理转写，补了名字评估（§0）、
  待澄清问题清单（§18）、修订记录。名字未定，Q1–Q12 待回答。
- 2026-10-07：v0.2。用户拍板四件事：①每次 `await` 在堆上新建 frame 即栈帧，
  worker 栈只是临时"大 register file"；②`await any/all` 建 any-frame，
  子任务 return 唤醒并记录，满足条件自行退出；③无取消语义，仅 `stream.stop()`
  可停；④stream = 可重入 frame，收发 CQE/SQE，SQE 为 tagged union 传命令+参数。
  Q3/Q4/Q5 大半解决，新增 Q13–Q16。
- 2026-10-08：错误模型（handler 搜索）补充决策：错误即 CQE tagged union 值，
  搜索顺序 callee 包 → caller 函数 → caller 包 → 上溯，spawn 任务根与 any-frame
  为截止点（Q8 部分解决、Q13 半解决）；包级 handler 结局显式化与 spawn 无人
  await 时错误 sink 待定；spawn 按定义为 fire-and-forget（不返回可 await 的
  handle，想等用 await all），spawn 任务须错误封闭；spawned root 未处理错误
  扔给 main，main 可定全局兜底策略、不接则 terminate（类比 uncaught exception/SEH）。
- 2026-10-08：`await any` 语义细化：首个成功胜出、子任务错误静默收集不转播、
  全失败以聚合错误（AggregateError 式）完成；输家 detach 后迟到 completion
  静默丢弃。`await all` 语义拍板：错误穿透（执行中即 handler 搜索、可多次触发
  上游 handler、waiter 挂起中可重入），永远等全部子任务返回数组，整体永不失败，
  拆包是 caller 的事；err 数组元素应带处置元数据（防重复处置）。
- 2026-10-08：用户修正错误兜底规则——取消"spawned root 扔给 main / 不接则
  terminate"，改为**两阶段模型**（§10）：先代数效应式抢救（handler 搜索），
  抢救失败退化为有类型的错误值在最近 await 边界物化（await→`Err` 值；
  all→数组槽位；spawn 根→丢弃；main→递交给平台终止处理器）。
  全程无隐式 terminate；语言不提供 abort/exit（平台库的事，freestanding
  无"退出"概念）；不做 must-use 强制（语言只管显式性不管正确性）。
- 2026-10-12：包模型拍板合入（新增 §6.1、Q17–Q20）：module 改名包；有 main 的包
  = Cargo 式双视图（main 本人不可被 import）；包带 global struct、link-time 单实例、
  重复 import 为 no-op、global init 可异步但阻塞 importer、循环 import 编译期禁止；
  actor array 整体为 package 实例粒度单例（多 head 共享一份 global struct）；
  C 式文本 include 永不引入，import 为唯一跨包复用机制，包内多文件同属一包无需关键字；
  包表枚举反射 API（入口 runtime、链接时烘焙、枚举链接单元内所有包）锚定 git-like CLI
  场景；"链接时自动组合"归构建系统（glob 强加 + 自动 import 清单，防 DCE 静默丢命令）；
  `.jav` 扩展名评估存档（撞僵尸条目，无实际冲突，随改名走）。待定：包-文件映射（Q17）、
  DCE/glob 构建规范（Q18）、命令元数据三件套位置（Q19）、多 head 并发写规则（Q20）。
- 2026-10-12（夜）：包模型第二批拍板合入 §6.1：包-文件映射（有 metadata 文件的
  目录 = 包，Q17 关闭）；import 即函数调用 + 链接指引，init 顺序 = import 执行
  顺序（DFS，拓扑序自然涌现）；import 通配符（单层 `*`、路径字节序排序、
  只链接+初始化不引名字）；通配 import 返回编译器常量数组（受限静态反射，
  FuncMeta 指针非函数指针，同一份烘焙数据的编译期视图）；DCE 闭环
  （烘焙=roots、listing 为构建输入，Q18 收敛）；命令重名不管；自研 project
  builder（Jav 自举、模板驱动、pre/post 钩子）。新增 Q21–Q23。
- 2026-10-12（夜）：错误模型 fixer 对撞关闭（史料消化开放问题 Q6）：
  §10 补完 phase 1 触发器定义——错误是 tagged union 值，"触碰"是事件：
  构造 unhappy / `!` 遇 unhappy / FFI 入境转换触发 handler 搜索；
  switch·模式匹配·return·传递·await·FFI 出境不触发；
  "退化"发生在构造点搜索失败那一刻；`!` = 带 handler 搜索的 `?`；
  unwind/abort 死；fixer 收敛为"构造点拦截 + in-place 修复 + 值化兜底"。
- 2026-10-15：三禁拍板合入（§13 新增"三禁"小节、§11 补 FFI 匿名提升政策、
  §10 补 Result 嵌套禁令重申）：源码层彻底禁止三种隐式机制——零隐式数值转换、
  数组不退化、禁 C11 匿名成员提升，无逃生口（"显式标记的低安全模式"回退方案
  已明确拒绝）；管辖范围限源码语言层，FFI 侧声明写死 C 类型、调用处显式 cast，
  C vararg 提升属 ABI lowering 不与禁令冲突；外部 C 类型做 C11 式匿名成员提升
  （方案 b），隔离在 FFI 边界永不进入 Jav 类型；Result 嵌套禁令（08-20）重申有效。
- 2026-10-17：owner 身份拍板合入 §9（Q4 前半关闭）：普通 frame owner = caller
  上溯至 main（根自持有）；spawn frame 二选一（包对象持有 / 自持有，"意义的来源，
  生命周期的起止点"）；调用传参 move = 复制到 callee frame；"栈变量"澄清为
  frame 局部变量。新增 Q24：import 创建的包对象与 OS 级动态加载
  （LoadLibrary/dlopen）配合待研究。剩余：owner 非正常消亡归宿、detach 瞬间
  ownership 转移规则（倾向 detach = 转 self-owner）。
- 2026-10-17（夜）：owner 规则第二批细化合入 §5/§9/Q24：① 传参规则细化取代
  blanket 复制——普通呼叫链默认传指针（零拷贝，安全由 owner 链 + 无取消语义
  保证），spawn/start/detach 参数必须 move；② 一般原则"owner 不能先于 owned
  消亡"——消亡请求异步、completion 在 owned 清零时到达，包卸载是其实例
  （Q24 前半关闭）；③ 输家 frame owner = any-frame，any-frame 自持有可重入、
  return 与析构解耦（析构条件 = 结果已交付 ∧ 所有子 frame 完成）；
  ④ stream 归属提议（待拍板）：创建者持有、创建者完成被 gate 在 stream 析构上、
  死亡以 completion 恢复 creator，逃生口为显式转移 ownership。
- 2026-10-17（夜）：Q24 第二批拍板合入（runtime 分层与版本检查设计）：
      runtime 分层目标定为 Zig 档（实例作用域的重 runtime，V8 Isolate / Lua state
      为参照；invariant：每块 JavRT 状态须回答"哪个 instance 拥有我"）；
      代码单例 + 状态实例（版本检查管代码层，与实例作用域正交）；
      版本检查方向反转（DLL 声明构建版本区间 `[min, max]`，RT 在 init 时调
      `javrt_check_compat` 裁决；版本查询为不朽 API）；
      "炸"语义定为早/响/干净（init 返回明确错误，host 拒载该包）；
      版本纪律（ABI break ⇒ MAJOR bump，无例外）；
      三种部署形态（RT 独立 DLL + slim shim / RT 静态链入 exe /
      否决 RT 进每个包 DLL）；init 协议（check_compat 为包 init 导出第一行，
      不在 DllMain 里做）。剩余：卸载发起者、跨 dll init 顺序、
      多 dll 静态链接单实例语义、动态加载 scope 第 0 问（见 `docs/decisions/Q24-memo.md`）。
- 2026-11-18：Zig 具名 break 对照与 Jav 落点合入（§1、§5、§5.2、Q25–Q28）：
  ① 具名 break 五条已拍板（用户确认前 5 没问题）：非局域退出必须具名
  （跨一层以上必须写标签，无标签 `break` 只许跳最内层）；直接抄 Zig
  具名块 `blk: { ... break :blk v; }`，不抄 IIFE；表达式/语句界写死
  （`if`/`switch`/`while`/`for`/块是表达式，声明/赋值/`defer` 是语句），
  `break`/`continue`/`return`/`unreachable` 统一为 `noreturn`（底类型，
  可与任意类型合并）；未用标签编译错（liveness：死的显式意图比隐式更坏）；
  具名 switch 可作状态机（`continue :state new_val`，0.14 式）。
  ② 闭包绝对不搞（§1 已记）：不引入捕获外层局部变量的运行期闭包，
  参数抽象/回调/延迟执行三个能力不打包进一个“闭包”抽象；唯一例外是
  stream/pipe 的可重入 frame（不是闭包）。
  ③ 跨 await break 原则已拍板：词法上能写出来的 `break`/`continue`
  都算合理用法，前端想办法让它成立；frame 边界是实现细节，不是语义
  边界；`break` 不是跳，是完成目标（给目标发 completion）。细则待定，
  见 Q25；跨 function 传 label 的 A/B 写法用户倾向否决（待最终确认），
  跨 frame 信号在 Pipe 模型下走 completion/`await all` 返回值，不走 label。
  ④ Pipe 模型已拍板（§5.2，取代 §5.1 旧 stream 模型）：组件只有
  source/drain/filter 三种，按端口分；push/pull/push+pull 是端口属性；
  pipe 无 loop、纯事件触发（push 由 source 触发，pull 由 drain 触发），
  pipe 只是接线+持有+等完成；`start` 必须写在 `await any/all` 里面
  （结构化并发，旧独立语句写法作废，见 §5/Q3）；`start` 参数注明端口
  类型，编译器检查组件是否支持要求的所有函数；pull 的 `next()` 收到
  `ERR:CLOSE` 是值，走 drain 自己的 switch，改业务对象、该退出退出、
  该重试重试，不自动杀另一条 pipe；收发两条 pipe 共享同一个业务结构，
  一边断了另一边在下一个事件上看见、自行转换到重试/退出流程，协调靠
  共享结构 + 下一个事件检查，不靠取消。待定见 Q26–Q28：接口函数名、
  `on_data` 是否 async 与背压策略、filter 适配 buffer、pipe 结束条件
  形式化、共享结构的并发写规则与挂起 `next()` 如何被 close 唤醒。
- 2026-11-18（续）：Pipe 接口与可重入 frame 形态合入（§5.2、Q26/Q28/Q29）：
  ① 接口名拍板：就是 `on_data` 和 `next`，两者语义上都是 async；
  pull 的背压由 drain 自己控制（想拉才调 `next()`），push 的背压见②。
  ② 背压双机制都要：带内——`on_data` 的返回值 CQE 即背压控制命令，
  如 `Success+pause`（好了但是停）、`Success+continue`、`Err(CLOSED)`，
  source 须 `await on_data` 完成才推下一份，故无竞态；带外——控制命令
  有独立入口，drain 可在任何时候调 source 的 `pause()`/`resume()`/
  `close()`，每个都是发给 source 可重入 frame 的独立 SQE，进 mailbox
  排队 dispatch；`pause` 停产保状态可恢复、`resume` 未 pause 时 no-op
  幂等、`close` 停产完成释资源不可恢复且 sticky。方向规则：控制只往
  上游走，数据只往下游走/按需往上游要。③ 可重入 frame 形态采纳 Win32
  MSG 模型为心智模型：语法上不是普通函数，入口点是初始化，之后 runtime
  跑 dispatch loop（用户不写，类比 `GetMessage` 循环），每来一个 SQE/CQE
  按 tag dispatch 到对应 handler；frame 局部变量即跨 handler 持久的状态
  （类比 `GWLP_USERDATA`）；同一 frame 的 handler 顺序化，一个跑完或到
  下一个 `await` 前下一个不跑，`await` 期间到的消息进 mailbox 排队。
  待定见 Q26/Q29：`on_eof`/`on_error`/`pause`/`resume`/`close` 等剩余
  名字、带内命令集、init 可否 `await`、handler 顺序化范围、普通函数与
  可重入 frame 在类型系统里是否区分。
- 2026-11-18（续2）：全事件触发与用户加锁合入（§5.2、Q28/Q30）：
  ① 命令先这样（`pause`/`resume`/`close` 与带内 `Success+pause` 等
  不变）。② 死循环接 SQE/CQE 只是 Win32 死循环接 MSG 的类比：这边
  死循环接的是 tagged union 的 SQE/CQE，设计理念是**全事件触发、
  没有轮询/阻塞等**——runtime 的循环是等 CQ（io_uring/epoll 等待），
  不是轮询、不是忙等、不是阻塞线程等事件；用户代码、pipe、组件一律
  不写轮询循环，所有等待都是挂起 frame 等 completion。③ 共享结构
  用户自己创建、自己加锁，runtime 不顺序化、不仲裁、不跟踪绑定关系；
  网络绑 client session、GUI 绑窗口对象；多路 inbound/outbound 聚合
  到同一结构也不管。锁大概率是乐观锁（读版本 + 做事 + 提交时 CAS，
  版本变了重试），悲观互斥锁只许同步临界区；**锁不能跨 `await`**，
  前端应检查 guard 寿命；寿命仍走 owner 链，锁不管寿命，session/window
  提前死时借用它的 pipe 须以 `Err(CLOSED)` 收尾。待定见 Q28/Q30：
  事件是否还顺序化、乐观锁 API 与重试语义、异步互斥锁要不要提供、
  session 提前死的唤醒方是谁。
- 2026-11-18（续3）：组件即 frame 对齐合入（§5.2、Q27/Q29）：
  每个组件（source/drain/filter）就是一个 frame；pipe 组装时按顺序
  把上下游地址记录到 frame 里面（`downstream`/`upstream` 指针，
  按 §9 默认传指针），SQE/CQE 按地址流动；pipe 本身是接线记录 +
  持有 + 等完成，不是处理数据的 frame；组件实例单 pipe（一次只能
  wired 进一条 pipe，想复用逻辑就再建实例）。Frame 一次只能处理
  一个 chunk：可复用、但不能同时处理多个 chunk，处理中（含本次进入
  内 `await` 挂起期间）一直 busy，下一 chunk 进 mailbox 排队；
  frame 自己有个小锁，由编译器前端搞定（小锁 = mailbox 入队锁 +
  busy 标志，不是阻塞线程的互斥锁、不是用户共享业务结构的锁；
  入队短暂持锁，进入执行不持线程锁，挂起时 busy 仍置位）。
  待定见 Q27：pipe 的 frame 是否就是 any-frame、组件 owner、pipe
  结束条件形式化、组件实例能否跨 pipe 复用。
- 2026-11-18（续4）：QE 模型合入（§5.2、Q29；handler 概念撤回）：
  用户拍板方案 A：可重入 frame 只有一个入口函数，参数即一个 QE，
  体内 `switch` 分发；此前 §5.2 里“runtime 按 tag 分发到不同
  handler（on_data/on_eof/…）”是 assistant 脑补，用户未想象过，
  已撤回。QE 严格说不是普通的 tagged union：解开先看 SQE 还是 CQE，
  再看 function number；公共头是各家队列模型的最大公约数（userdata、
  function number、res/status 等），payload 按 fn 定型、前端按 fn
  检查；stream 里规定某些 fn 就是 on_data 之类。设计目标是无缝直通
  io_uring 乃至内核 NVMe/RDMA：同一 frame 代码填 QE 提交到对应队列，
  回来的 CQE 由 runtime 按 userdata 交回同一入口、按 fn switch，
  换队列只换提交目标、不换 frame 代码。待定见 Q29：QE 具体形状与
  尺寸、stream fn 编号表、域的划分、硬件 CQE 不带 fn 时的恢复规则、
  直通的提交目标与 CQ 等待分工。
- 2026-11-18（续5）：QE 分子类型合入（§5.2、Q29）：
  用户拍板：QE 分子类型，io_uring / NVMe / RDMA 各自尊重现有的，
  Jav 自己的叫 Jav（frame 间消息，stream 域）；边界处显式声明子
  类型，如“以 io_uring SQE call，loop wait io_uring CQE”，转换写
  在边界处，不藏在 runtime 隐式翻译层里；将来有新的 SQ/CQ 类型就
  加一个新子类型，不改 Jav 核心。RDMA 注：SQ/RQ/CQ/EQ 在实现上
  都是 circular queue（ring，单生产者单消费者），verbs API 不暴露
  叫 ring 的对象，与 io_uring 显式的 SQ ring / CQ ring 不同。
- 2026-11-18（续6）：子类型不 switch 与 frame 内直接 call 合入
  （§5.2、Q29）：用户纠正：QE 子类型**不是 switch 的**，具体代码
  显式指定用哪种子类型，不同类型的 QE 不能投递到一个地方、认不
  出来。每种子类型有自己的投递点 / 等待点：Jav QE 进 mailbox、
  走唯一入口（入口内只 switch Jav 的 fn）；io_uring CQE 只在写明
  `loop wait io_uring_cqe` 的 await 点等，NVMe / RDMA 同理。类型
  在代码里，不在数据里。边界用 frame 内直接 call 式：frame 的入口
  处理 Jav QE 的 fn 分支时，直接 `call` 对应子类型的 SQE/WQE，
  再在写明的等待点 `await` 它的 CQE/WC。关键区分：Jav QE 是可随时
  到达的消息（进 mailbox、走唯一入口、入口内 switch fn）；硬件
  CQE/WC 是某一次 outbound call 的返回（只与发它的那个 await 点
  对应，恢复即回到那个点，不进统一入口、不 switch 子类型）。
- 2026-11-18（续7）：前端变换分层合入（Q25）：用户拍板“可以”：
  源码层结构化 → 中层段图（await + label/goto + 循环头切碎，每段
  直线、带 live 集、清理链、后继段，break/continue/goto/await/return
  全是段转移）→ 底层 IP-in-frame（段号 = IP，frame 存 `ip: u32`，
  LLVM 入口 `switch (ip)` 分发）。状态机 = 去函数化的 CPS，
  continuation =（frame，IP）对；不搞全 CPS，不写 goto 面条。
  本质复杂度：此变换是本质复杂——挂起 × 控制流 × 清理 × liveness
  的组合情况数，靠脑子里一次想透是不现实的，想不透彻是正常的，
  不是你一个人的问题。LLVM/C++ coroutine 有 bug 不是因为状态机
  本身不可做，是因为 C++ 把析构（RAII）+ 异常 + coroutine 叠在一起，
  析构顺序 × 挂起点 × 异常传播的组合才是 bug 温床；Jav 没有析构、
  没有异常（错误是 completion 值）、没有闭包、没有取消，砍掉了
  C++ 最难的那几维，剩下的 live 集 + 清理链 + 段转移是机械的、可
  增量做的（先只做 await，再加 break/continue，再加 goto，再加
  可重入 frame），且段图可先以文本形式输出、检查、模拟，不必先
  落到 LLVM IR 再调。
- 2026-11-19：Q24 scope 第 0 问拍板合入（§18 Q24）：包可动态加载
  （选 B，非全静态）；rt.dll/rt.so 必须最先加载且单进程强制单实例，
  与"RT 代码单例 + 状态实例"一致（代码层单例、状态层可 N 实例）。
  版本管理沿用 2026-10-17 夜已定方向（DLL 声明构建版本区间
  `[min, max]`、RT 在 init 调 `javrt_check_compat` 裁决、版本查询
  为不朽 API、ABI break ⇒ MAJOR bump）。同日确认 Q24 三条候选默认：
  ① 默认不卸载，显式卸载走 `await foo.fini()` join 帧后再 unmap；
  ② init 顺序写死一种（静态 import table 归 OS loader，显式加载归
  Jav，init 不在 DllMain 里跑）；③ 包粒度 = 动态库粒度，OS 语义保
  包代码单实例。③ 子问题同日定：一个动态库可同时 ship 多个包，
  加两条约束——每包只有一个 shipping 模块；同 DLL 的包同生共死。
  剩余：部署形态①/②。
- 2026-12-12：语言正式定名 **Cev**（/sɛv/，C + Event / Completion Event，扩展名 `.cev`，取代原暂定名「Jav」，Q1 关闭）；仓库按 Monorepo 结构整理（新增 `docs/decisions/` 等目录），初始化 Git 仓库。
- 2026-12-12（续）：补充 §13.1 表面语法基线并更新 Q12：拍板一元全后缀链（与类型声明同构）+ `@not`/`@neg`/`@bnot` + 词法负字面量、二元借鉴 Zig 三类算术与 4 档白名单/其余强制括号规则、`@print`/`@println` 两者皆留、`@` 内建唯一写法（严禁前/后缀双写）。
- 2026-12-12（续2）：细化 §13.1 与 Q12 的 `const` 与绑定可变性规则：采纳 `const`/`var` 管外层绑定、类型链内部插入 `const` 修饰后一层、内联穿透/指针截断、单向安全加 `const` 权限收窄，并暂试省略类型链中间 `:`。
- 2026-12-12（续3）：拍板 Go/Zig 风格函数签名（`fn add(...) i32`，无 `->`）与编译器 CLI `cevc`，启动 Pure C11 `cevc` v0 Milestone 1（Lexer + Parser + 最小 AST + `--dump-ast`）。
- 2026-12-12（续4）：经 `/grill-me` 细化 §13.1 与 Q11/Q12 并启动 Milestone 2：拍板未标注字面量上下文推断定型（默认 `i32`/`f64`）、普通整数 `+ - *` 无论有/无符号在 Debug/ReleaseSafe 下均检查溢出中止、v0 `main` 支持 `void`/`i32`、以及 `cevc` 拆分为零 I/O/零全局状态 `cev_core` 静态库（`compiler/include/cev_core.h`）+ 薄 CLI 壳（含结构化 `CevDiag` 与源码波浪线渲染）。
- 2026-12-12（续5）：拍板字符串规则（`.len` 为物理字节长度、字面量 `.rodata` 末尾隐式补 `\0`、普通切片不承诺）与 `struct` / 数组字面量 / `typedef` 语法，启动 Milestone 3 补齐 v0 同步子集（含具名 `break`/`continue`、具名块、未用标签检查）。
- 2026-12-12（续6）：拍板 Milestone 3.5（pre-v1 打磨）五项细节并同步至 §13.1 与 Q12：`null` 无类型空指针字面量（仅匹配指针）、`'a'` 字符字面量（默认 `u8`）与 `cev_core` 前端转义解码（`\n \t \r \0 \\ \" \' \xHH`）、`0b`/`0o` 多进制整数字面量、全部 16 个复合赋值语句（右结合整体求值、`lhs` 单次求值）、以及数组与字符串的显式 `.ptr` 属性（数组永不隐式退化）。
- 2026-12-20：拍板 Milestone 4 的 `enum` / tagged union 与现代无贯穿 `switch` 设计并同步至 §13.1 与 Q12：一统采用 `enum` 表达纯枚举与单类型载荷内联 tagged union（可选 `: IntType` 与 `=` 显式值、`x.@tag`、纯枚举支持 `==` 而带载荷不提供默认 `==`，不绑定 08-20 的 `malloc` 临时区方案）；`switch` 采用无 FP 箭头的 `case Pattern: Body` + `else: Body`（自动结束无 fallthrough、不劫持外层循环 `break`、既作语句也作表达式、支持 `.Variant` 简写、`switch (s.&)` 与 `.Variant(r.&)` 双入口指针解构、穷尽检查且满覆盖禁冗余 `else`、并支持整数/字符 `switch`；具名 `switch` 的 `continue :label val` 延后至块控制流完善阶段）。
- 2026-12-20（续）：拍板并落地 §11.1 最小 Runtime 与 QE ABI 基线（`runtime/cev_rt.h` + `runtime/cev_os.c` + `runtime/cev_rt.ll`），同步交叉引用至 §18 Q6 与 Q29⑥：采用“薄 C11 `ccc` OS 适配层 + 平台无关手写文本 LLVM IR `preserve_nonecc` 核心”双层切分（每线程启动一次性跨界、`musttail` 闭环尾跳）、64B `CevSqe` / 32B `CevCqe`（`tag: u32` + `2 x u64 payload`）/ 64B `CevFrameHdr` 定长布局、单 `CevRt` 实例 Vyukov 无锁 MPMC 内联环（平行 `u64 seqs[]`）、Worker 本地 `64B..2048B` size-class freelist、`cq_budget = 32` 防饿死与零丢事件溢出兜底，并确立硬件环直通与非对称两级队列演进准则。
- 2026-12-20（续2）：同步 §11.1、§13.1 与 §18 Q11/Q12/Q14 新决策（收口史料 A2 分叉）：`cevc` 默认后端正式切换为文本 LLVM IR + `runtime/`（持续演进的 Pure C11 bootstrap，未来 Cev 前端复用同一套主体代码原生并发）；拍板普通 `fn` 与函数指针 `fn(...)` 默认异步、显式 `sync fn` / `sync fn(...)` 为强制连续执行硬契约且编译期严禁调用非 `sync` 函数（防“踏空”向下传染）；普通 `extern` C FFI 默认归属同步世界。Q14 正在评估每线程复用 `scratch_sqe`/`scratch_cqe` 快路径与显式 `sync fn` 纯寄存器/临时栈的分工。
- 2026-12-20（续3）：正式关闭 §18 Q14 并升级 `runtime/` 快路径与时间片抢占：定案严格从左到右串行求值、双轨物理 ABI（显式 `sync fn` 纯寄存器/临时栈 vs 普通 `fn` `Slab Frame + w->scratch_sqe/cqe + musttail` + 超时刷环）、有界短函数自动下沉门槛（无异步/`@yield()` ∧ 无循环/递归 ∧ 静态传递指令成本 `cost(f) <= K`），以及纯计算循环尊重放行 + 1-cycle `@yield()` 协作让出；`%CevWorker` 扩展为 256B（含 `slice_budget`、`deadline_ticks`、`scratch_sqe`、`scratch_cqe`），新增 `@cev_fast_call_sqe`、`@cev_fast_ret_cqe`、`@cev_fast_yield` 与打印/trap 运行时辅助函数。
- 2026-12-21：拍板同步 C FFI 双档模型并同步至 §11.2、§13.1 与 §18 Q12：以“`extern fn` 默认走 `CevRt` 按需懒启动的阻塞小线程池（`CevRtConfig` 提供线程上限，`sync fn` 禁调）+ `extern sync fn` 显式非阻塞原地 `call ccc` 直调”修订取代 2026-12-20 初定的“普通 `extern` 默认归属同步世界”（防阻塞 C 库意外冻死 Worker 核，并与默认异步 `fn` / 显式 `sync fn` 规则彻底对齐）；`C → Cev` 反向回调边界正在讨论待定。
- 2026-12-21（续）：细化 §11.2 反向回调与跨界原语：拍板以是否带函数体 `{ ... }` 区分外部 C 函数声明与导出给 C 的原生 `ccc` 回调函数定义，拍板同步上下文进入异步世界的两大原语为 `spawn foo(...)`（SQE 投递脱离）与 `rt.block_on(...)`（非核心 Worker OS 线程阻塞等 CQE）；正在评估将“原地不切线程 `sync`”与“整块发配专门 OS 线程同步跑”拆分的边界与 `await all/any` 防死锁方案。
- 2026-12-21（续2）：拍板 `@offload(foo(a, b))` 调用点专门线程提升、函数首行参数化模式契约 `@mode_require(offload);` 与 `CevRt` 实例级共享专门线程池（每线程配 `is_dedicated = 1` 的 `%CevWorker` 实现零双份编译与多次阻塞 C 调用单线程合并），同步至 §11.2 与 §18 Q12；正在对齐构建档位（`Debug` / `ReleaseSafe` / `ReleaseFast`）。
- 2026-12-21（续3）：拍板借鉴 Zig 的四档构建模式（`Debug` / `ReleaseSafe` / `ReleaseFast` / `ReleaseSmall`，显式 `-O` 切换、不设含糊 `--release`）并启动 C FFI 双档模型、`CevRt` 实例级共享懒启动专门线程池、`@offload` / `@mode_require(offload)` 与四档构建模式的完整落地。
- 2026-12-21（续4）：落地 Track 2 Heap Frame 三步优化（`cev-track2-frame-plan.md` + 6 项代码实查修正）：`ast.h`/`sema.c` 新增 `CEV_LOCAL_ADDR_TAKEN` 追根打标，新增 `compiler/core/frame_plan.{h,c}` 实现段图（`G_full`/`G_epoch`）3-bitset 活跃性、精确 spill/reload 与 `[W x i64]` First-Fit 字节偏移池复用，`codegen_ll.c` 接入三类槽、`entry:` `alloca` 影子与无悬垂偏移式局部左值赋值/下标降级（全部 103/103 测试通过，LLVM `-O2` 将标量/结构体影子槽全部提升为寄存器）。
- 2026-12-21（续5）：补齐 Track 2 循环不变量 preheader spill 外提与纯冷透传变量 loop-exit reload 下沉（`frame_plan.{h,c}` + `codegen_ll.c`），将 `cold_loop` 单轮 `@yield()` 搬运从 5 spill + 5 reload 降至 2 spill + 3 reload（104/104 测试通过，含 0 迭代、条件写接循环与嵌套循环覆盖）。
- 2026-12-21（续6）：落地极简 CFG-MIR 中间层（`mir.{h,c}`、`mir_dump.c`、`--dump-mir`），重写 `frame_plan`（CFG 支配树自然循环 + 边级 `edge_spills`/`edge_reloads` + 4 档稀疏预算表）与 `codegen_ll`（纯 MIR 驱动 + `min(align, 8)` 对齐修复 + 净删 751 行 AST 镜像代码），并为 `CevRtConfig`/`cev_os.c` 补齐跨平台显式大栈（默认 4 MiB 懒提交）及 `cev_rt_get_stats` 静止期调用契约，同步至 §11.3。
- 2026-12-22：完成异步并发四步落地（`spawn` 脱离任务、无锁 MPSC 可重入 frame mailbox、`await.all`/`await.any` + 路线 A 解构、`@sleep_ms` 临时异步定时器与 1000x 并发/递归 fib/超时竞态压测）；同步修订 §5 记录强制 OS 信号紧急退出（不等 SQE/CQE 排空）、重申全语言无 cancellation 仅允许 `stop` 一个 `stream`，并标注 `@sleep_ms` 未来迁入 `std`。
- 2026-12-22（续）：落地顶层静态存储 `global var/const`（仅常量或零初始化）、6 个最小原子内建（`@atomic_load/store/fetch_add/fetch_sub/swap/cas`）与 Route A 静态局部指针逃逸检查（145/145 测试全绿）；整理 `DESIGN.md` 结构，将可见性与 `global` 留于 §6.1、Route A 逃逸检查归位至 §9、并新增 §13.2 汇总原子原语及未来类型/内存序/内嵌汇编扩展护栏（不写入未定型语法）。
- 2026-12-22（续2）：补齐并发与表面规范明文——§14.1 明确定义内存模型与 `spawn`/completion/`@offload`/单帧迁移 happens-before 保证，§9 明文标注 Route A 不透明形参透传的已知边界与 `move` 延后节点，§13.1 补齐多空格推荐排版风格及 `@size`/`@tag`/一元内建说明，强制 `global var` 必须位于所有 `fn` 声明之前而 `global const` 允许顶层任意位置（`parser.c` + 负向/正向测试），并同步在 e2e `13`/`16`/`17` 文件头区分语言保证与编译器实现阈值。
- 2026-12-22（续3）：正式退役早期 C 转译后端（删除 `compiler/core/codegen_c.{h,c}`、移除 `cev_unit_emit_c`、`cev_driver_compile_c` 与 CLI `--backend`/`--emit-c`/`--keep-c`，切换 `run_sema_tests.py` 至 `--emit-ll`），在 §11 明文确立文本 LLVM IR 为唯一编译器后端。
- 2026-12-22（续4）：扩展 `@mode_require(offload)` 静态 BFS 根集合覆盖全部 `spawn`/`await.all`/`await.any` 目标与无 `main` 库入口（147/147 测试全绿）；在 §5 统筹定稿包级 `init`/`fini`、进程级唯一签名 `sync fn on_exit(code: i32) i32`、排空汇合条件（`fini` 完成 ∧ `active_tasks == 0`）、`on_exit` 资源边界与强制信号紧急退出（含二次信号立即 `_exit` 强退）。
- 2026-12-22（续5）：新增 §11.5 显式内存分配器草案（无 GC 立场；Zig 风格显式 `Allocator` 接口/组合层 + 剥离外部包袱后的精简 mimalloc 三骨干默认通用分配器，并明文遵守 MIT 许可归属）。
- 2026-12-22（续6）：拍板并写入 §13.3（Slice `[]T` v1、空切片 `[]` 对齐非空哨兵、`str` UTF-8 约定、Zig 模型数组/切片统一越界检查、前缀 `-x`、块级按引用捕获且支持 `await` 的 `errdefer`、以及窄版未使用检查 `T ! E` 须 `_ =` + 未使用局部绑定报错），同步更新 §9 Route A「不是 Rust、合理尽力」边界与 §11.4 目标驱动 `--runtime`/`--io` 校验及 `std/fs` 切片签名。
- 2026-12-23：完成三路全量设计审计与 3 个专项收口提交——① 修复高危崩溃与运行期护栏（`defer` 嵌套 `return`/`defer`、空包入口、`@offload` 挂起亲和、hosted 紧急退出直走 `_exit(128+sig)` vs 库模式安全 `join`、`expr.@size` 零求值与 `--target` 完整透传）；② 落地三档显式 FFI 语法（`extern sync fn` / `extern await fn` / `@offload`，禁止裸 `extern fn`）、普通 `sync fn` 内经 worker TLS `spawn`、包内子目录 `.cev` 递归与子包边界停穿、单文件平台后缀校验、私有函数 `define internal` 与跨包私结构体/重复 `extern` 护栏、Route A 穿透 `block break`、`spawn`/`await.all` 拦截 `T ! E` 裸丢弃、左到右求值快照补齐、C ABI 递归指针检查、`else-if` 穷尽返回与 `null` 函数指针；③ 清洗 `DESIGN.md`（清理 `start`/§10 过时残留、补齐 `defer` 独立规格与 CLI 标志总表、明文归档 #8/#27/#30/#32/#34 工程取舍、移除未用 `CEV_SQE_F_HAS_SRET`）并同步 `DONE.md` / `TODO.md`。
- 2026-12-26：将手写 1,483 行 LLVM IR 运行时核心 `runtime/cev_rt.ll` 整体迁移为 Clang C11 freestanding 实现 `runtime/cev_rt.c`（直接 `#include "cev_rt.h"`，使用 `__attribute__((preserve_none))`、`__attribute__((musttail))`、`__atomic_*` 与 `__builtin_memcpy`，消除与 `cev_rt.h` 的手写结构体布局重复；保留 `CEV_RT_ABI_VERSION == 2` 与全部 23 个导出符号及调用约定；移除 `driver.c` 对 `.ll` 文本替换的 `write_rt_ll_nostats` 改为 `-DCEV_RT_STATS=0/1` 编译期宏；在 `tests/check_rt_abi.py` 增加 `cev_rt.c` 产出 IR 不变量守卫，跨 LLVM 19–23、Linux glibc/musl、Windows 与 macOS arm64 验证 `musttail`/原子内存序/零 `@memcpy`/零统计折叠等价）。
- 2026-12-27：拍板并写入 §5.3 用户级可重入 Frame（`reentrant fn` / `receive` / `reply` / `@mbox_empty()`）完整规格：以单一原语统一包级常驻服务、Pipe 组件与事件帧（不增 `service` 关键字），确立 `CEV_FRM_F_USER_REENTRANT (0x40)` 入站 SQE / 出站 CQE 双路隔离、slab 按值内联 `CevUserMboxNode`（ABI v3，支持 `await.any` 与非 `Result` `spawn`）、`IDLE`/`BUSY` 对 `active_tasks` + `reentrant_tasks` 统一停机与四档泄漏 trap，以及 MIR CFG 5 状态格 $O(|V|+|E|)$ `receive`/`reply` 全量精确静态校验。
- 2026-12-27（续）：拍板并落地 §6.1 Step B1 源码向下递归包发现规格：`cev.pkg` 新增可选 `author`（禁止 `"std"`）与 `version` 字段；确立输入定根绝不向上搜索、裸名 `import "name"` 仅限本地无作者命名空间并与限定名 `import "author/name"` 严格隔离、单进程单实例原则下 `import` 闭包命中同 `(author?, name)` 多目录（含不同 `version`）一律 eager 报错列路径绝不猜版本，并为未来库输出模式 DLL/SO 降格及市场 lockfile 预留零返工接缝。
