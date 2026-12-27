# Cev 语言设计总览（Design Index）

> 一句话定位：一个比 C 更现代、但仍然贴近机器的异步系统语言。
> 程序员写接近同步 C 的控制流，编译器/runtime 把它变成可迁移的 continuation/frame，
> 由 SQ/CQ（或类似 completion queue）驱动执行。

本文是 Cev 语言设计规范的总览与导航枢纽；各专题规格按子系统拆分为 `docs/design/` 下的独立章节，并完整保留既有 `§0–§19` 节号以兼容源码与测试注释中的引用。

## 章节导航与 `§` 节号映射

| 文档 | 覆盖章节 | 核心主题 |
| :--- | :--- | :--- |
| 本文（[`DESIGN.md`](DESIGN.md)） | `§0`, `§1`, `§15–§17` | 语言命名与致谢、总体定位、安全模型声明、设计哲学与架构总图 |
| [执行模型、Frame 与并发](docs/design/execution-and-concurrency.md) | `§2–§5`, `§8–§9`, `§14` | SQ/CQ/Frame、`await`/`await.all`/`await.any`/`spawn`、Pipe、`reentrant fn`、Ownership/无取消、Route A 逃逸检查、内存模型 |
| [语言、类型系统与错误处理](docs/design/language-and-types.md) | `§7`, `§10`, `§12–§13` | 非 OOP、两阶段错误与扁平 `T ! E`、Static/Dynamic 边界、`?T` 必然 niche、三禁、表面语法、原子/切片/`defer`/`errdefer`、CLI 标志 |
| [Runtime ABI、FFI、内存与 I/O](docs/design/runtime-abi-and-io.md) | `§11`（`§11.1–§11.6`） | 同步/异步 FFI、文本 LLVM IR 路线、Runtime & QE ABI、三档 C FFI 与阻塞池、CFG-MIR、`--runtime`/`--io` 正交双轴、`CevIoReq`、`std/mem`、`std/time`/`std/cpu` |
| [包模型与模块边界](docs/design/packages-and-modules.md) | `§6`（`§6.1`） | Module/Actor 边界、`cev.pkg`、向下递归包发现、`import` 语义、`global` 单例、`init()`/`fini()` 生命周期 |
| [调试与可观测性设计](docs/design/debugging.md) | 独立专题 | L1–L4 调试分层、虚拟栈与逻辑 dump、调试器/DAP 集成、Sanitizer 对接（规划稿） |
| [待澄清问题（Open Questions）](docs/design/open-questions.md) | `§18` | 尚未终拍的开放问题（Q1–Q30）；另见决策备忘目录 [`docs/decisions/`](docs/decisions/) |
| [设计修订记录（Changelog）](docs/design/changelog.md) | `§19` | 按时间线记录的历次设计拍板与演进脉络 |

> 工程进度跟踪见根目录 [`TODO.md`](TODO.md)（活跃待办）与 [`DONE.md`](DONE.md)（已完成里程碑归档）。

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
