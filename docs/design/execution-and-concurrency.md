> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 覆盖原节号：`§2–§5`、`§8–§9`、`§14`

# Cev 执行模型、Frame 与并发规格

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
const (a, b) = await.all(foo(), bar());   // 并发等待全部完成（解构元组）
const pair = await.all(f1(), f2());       // 统一返回匿名元组 (T1, T2)
spawn bg_task();                          // fire-and-forget 独立任务
```

> *[历史演进注]* 早期草案曾使用 `start foo()` 关键字；2026-11-18 收紧为结构化并发（禁止独立 `start`），2026-12-22 正式砍掉 `start` 关键字并定型为上述点号控制流原语。

**2026-12-22 拍板修订（砍掉 `start`、点号语法 `await.all`/`await.any`、路线 A 解构与退出语义）**：
- **砍掉 `start` 关键字**：既然 `start` 禁止独立使用，在 `await.all(...)` / `await.any(...)` 参数位重复写 `start` 属于纯语法噪音。并发控制流收敛为 4 个原语、2 个关键字（`await` / `spawn`）：
  - `await f(x)`（或默认串行调用 `f(x)`）：单调用挂起等待；**单次异步调用裸写默认挂起，`await` 为可选的显式挂起点标注，二者生成代码完全一致**；
  - `await.all(f(x), g(y))`：并发启动并等待全部完成；
  - `await.any(f(x), g(y))`：并发启动并等待首个完成（输家由自持有可重入 `any-frame` 静默吸收）；
  - `spawn f(x);`：fire-and-forget 独立任务（无返回值、不阻塞调用方；目标须为异步 `fn` 或 `extern await fn`，且**禁止返回 `T ! E`**；在普通 `fn` 与普通 `sync fn` 中均可调用——`sync fn` 通过 worker TLS `cev_os_current_worker()` 投递 SQE，若脱离 Cev 运行时线程调用则 trap；`on_exit` 与 `--freestanding` 中编译期禁止）。
- **`await.all` 统一返回一等匿名元组（2026-12-27 拍板取代原路线 A 的同构 `[N]T` 分裂）**：
  - `await.all(e0, e1, ...)` 无论各分支是否同构，**统一返回匿名元组 `(T0, T1, ...)`**（全 `void` 分支返回 0 字节元组 `(void, void, ...)`，绝不特例折叠成 `()`，保证 `const (a, b) = await.all(...)` 与未来泛型代码在全 `void` 或分支碰巧同型时行为 100% 一致）；
  - 可直接解构（`const (a, b) = await.all(...)`）或经 `.0`/`.1` 访问；
  - **职责划界**：`await.all` 专管编译期固定分支的结构化并发汇合；运行时动态数量 `N` 的同构并发任务收集明确归属未来的动态任务组（`TaskGroup`），不再由 `await.all` 假装覆盖。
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
- **Route A 静态逃逸检查（2026-12-22 落地，2026-12-23 补齐 G2/G1-hybrid，2026-12-28 升级为壳/内容 2-bit 过程间摘要）**：
  - **局部指针/切片逃逸拦截**：在 `return`、`spawn` 与 `await.any` 处，编译期拦截源自当前函数局部变量的指针或切片（含 `local.&`、局部字段/元素 `.&`、局部数组 `.ptr`、结构体/数组/enum/元组字面量包装、局部数组切片 `arr[..]`/子切片、经局部变量单调传递的别名，以及经函数调用返回指针/切片/含指针聚合时的污点传播）。
  - **壳地址 vs 内容污点分离（2-bit 过程间摘要）**：对直接调用的已知函数计算 2-bit 形参返回流摘要——区分 **`DIRECT`（返回形参指针本身、壳子字段取址如 `b.*.len.&`、或壳内嵌数组切片 `ib.*.arr[..]`）** 与 **`DEREF`（解引用形参后从壳子字段读出的指针/切片，如 `buf.as_str(b.&)` 返回 `b.*.data[0..b.*.len]` 或 `vec.get(v.&, i)` 返回 `v.*.data[i].&`）**。调用方传入 `b.&` 时，仅当摘要含 `DIRECT` 才传染 `b` 的栈壳地址污点；若仅含 `DEREF` 则仅继承 `b` 自身存储的数据来源污点（堆支撑 `Buf`/`Vec` 放行，栈数组支撑 `Buf { data: local_arr[..] }` 依然精准拦截）。间接函数指针与无体 `extern` 保守退回 `DIRECT`。
  - **`await.any` 形参借用收紧**：因 `await.any` 输家 detach 极易导致隐蔽悬垂，编译期额外禁止将源自函数形参的指针或切片直接传入 `await.any` 分支实参（请改传值或堆所有权句柄；待未来 `move`/逃逸标注落地后再按标注放行）。`spawn` 暂保留允许传入形参指针（如 `std/fs` 将共享 `.* File` 传入并发 `spawn` 读写），该路径的借用寿命由调用方显式保证。
  - **已知有意边界（调用者自负）**：Cev 不建设通用借用检查器；经 `global`/out 参数写入局部地址、经不透明 FFI 传递、以及裸指针手造自引用结构体（字段指针指回壳子自身）等路径属已知边界，由程序员负责；普通调用、`await` 与 `await.all` 维持零拷贝局部借用。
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
