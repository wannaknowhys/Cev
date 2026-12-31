> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 覆盖原节号：`§7`、`§10`、`§12–§13`

# Cev 语言、类型系统与错误处理规格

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
> - **跨包错误边界**：不做 Zig 式全编译单元聚合总 `Err`（`anyerror` 会破坏 §18 Q24 动态加载包 ABI、独立编译，且装不下带载荷错误）；同域或薄封装包直接透传上游 `E`（`expr!` 零包装），跨域包对外声明自己的带载荷 `enum` 并在出错冷路径按值重打包（零堆分配、跨 DLL 布局确定）。
>
> **包局部静态 `handler` 与动态搜索终结拍板（2026-12-28 终局 A 定稿，取代早期 Phase 1 动态调用链搜索 / 隐式远程 Retry）**：
> - **为何放弃动态调用链搜索与隐式远程 Retry**：跨调用栈隐式自动重调任意函数存在本质不可能三角（callee 触发会误拦上层探测性 `switch`；caller 触发跨 `await.all`/`await.any`/`spawn` 面临断链、并发竞态与 SQE 备份难题；且非幂等函数重调会重复副作用）。Cev 坚持零隐藏控制流原则：**重试/补救与 caller 策略注入归显式策略对象/包装器/`reentrant` 服务**（如用 `EvictingAllocator` 包装 `mem.Allocator` 传给依赖树，跨 `spawn`/`await.all`/`await.any` 永不断链、零竞态且严格幂等）。
> - **顶层声明语法（`handler` 为顶层声明上下文关键字，严格本包私有，禁止 `pub handler`）**：
>   1. **静态错误转换 `E_in -> E_out`**：`handler (e: E_in) E_out { ... }` — `E_in`、`E_out` 均为合法错误枚举（无 `Ok` 变体）且 `E_in != E_out`；参数 `e` 为 `const E_in`；函数体强制 `sync`（禁 `await`/`spawn`/`@yield`）且不可使用 `!`，须穷尽返回 `E_out`。
>   2. **静态硬出口 `trap`**：`handler (E_in) trap;`（无体简写）或 `handler (e: E_in) trap { ... }`（可选 `sync` 诊断体，禁正常 `return`、禁 `!`，末尾自动发射无条件 `@llvm.trap()`，全部四档构建模式均生效）。
> - **`expr!` 静态分派规则**（设 `expr: T ! E_in`，外层函数返回 `R`）：
>   1. 若 `R == U ! E_out` 且 `E_in == E_out`：直接透传（零变化）；
>   2. 若 `R == U ! E_out` 且本包声明了 `handler (e: E_in) E_out`：出错时调用该 `handler` 得到 `E_out` → 按序展开本函数活跃 `errdefer`/`defer` → 返回 `E_out`；
>   3. 若本包声明了 `handler (E_in) trap`（无论外层函数是否返回 `! E`，如 `fn main() i32`）：出错时执行可选诊断体并全四档无条件 trap；
>   4. 其余情况编译报错（局部 `switch` 与 `.@unwrap()` 永远优先于 `!`）。
> - **四条静态护栏**：① **禁止同包对同一 `E_in` 既声明转换又声明 `trap`**（防漏写某 `E_in -> OtherErr` 时静默滑入 `trap`；不同 `E_in` 互不干扰，如 `IoError -> AppErr` 与 `AppErr -> trap` 可共存）；② **禁止重复 `(E_in, E_out)` 或重复 `(E_in, trap)`**；③ **严格单跳**（只匹配直接 `E_in -> E_out`，禁止隐式多跳传递 `A -> B -> C`）；④ **严格本包私有**（`import` 绝不跨包传播 handler；标准库自身不对 OOM 声明 `trap`，将策略决定权留给消费包）；⑤ **完全支持 `--freestanding` 与 `sync fn`**（零运行期开销、零 `CevFrameHdr` 字段、零栈展开）。

- **Result 不可嵌套**（2026-08-20 初定，2026-10-15 用户重申继续有效）：
  `Result<Result<T, E1>, E2>` 是编译错误，`foo()!!` 非法。
  （其他 08-20 细节如"谁解 union 谁 free err"、"不鼓励传递 result union"
  仍待定，须再确认与两阶段错误模型 / tagged union 提案的兼容性。）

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
    - **Maranget 模式矩阵、嵌套/多匹配/常量/区间扩展（2026-12-29 Step 2 落地）**：
      - **支持模式**：支持任意层嵌套的 `enum` / `T ! E` / `?T` / 元组 `(p0, p1, ...)` / `bool` / `()` 模式（如 `case .Ok(.Bytes(0)):`、`case .Ok(.Bytes(n.&)):`、`case (true, .Some(.Bytes(n)), 0..10):`）；支持带载荷 or-pattern（如 `case .Circle(r), .Square(r):` 与 `.&` 指针模式，要求各备选绑定的变量名集合、类型与值/指针模式完全一致，同一模式内严禁重名绑定如 `case (x, x):`）；支持编译期已知整数/布尔 `const`（含 `global const`、`pkg.CONST` 与编译期局部 `const`）作为 `case` 值与区间端点；支持整数/字符区间模式（半开 `lo..hi`、闭区间 `lo..=hi`、开放区间 `..hi` / `..=hi` / `lo..`），拒绝空区间、浮点区间与枚举变体区间。
      - **明确红线**：**禁止运行期变量作为 `case` 常量**（须编译期可知），**不做 `guard`（`if cond`）条件守卫**，**永不放宽穷尽性要求**（语句形 `switch` 同样严格要求穷尽；整数区间恰好覆盖全值域时视为穷尽并禁止写冗余 `else:`，与 `enum`/`bool` 完全一致）。
      - **重叠与诊断**：采 **first-match 顺序语义 + 模式级冗余报错**（部分重叠如 `case 25:` 后 `case 20..=30:` 合法，完全被先前模式覆盖的单模式报错）；`sema_pattern.c` 实现 Maranget usefulness 矩阵与 $O(\text{模式数})$ 整数区间端点切分，漏分支时直接给出具体反例见证（如 `.Ok(.Closed)`、`(false, null)`、`missing '100'`）；`else (e):` 仅在 `.Ok` 已全覆盖时合法；所有嵌套与 or-pattern 的 `.&` 指针绑定全量接入 Route A 逃逸检查。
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
  - **`@size`、`@align` 与 `@tag` 语义界定（2026-12-27 补齐类型级查询）**：类型级前缀内建 **`@size(T) usize`** 与 **`@align(T) usize`** 均为编译期常量表达式（可用于 `global const` 与数组长度 `[N] T`），其中 `@size(void)` / `@size(()) == 0`、`@align(void)` / `@align(()) == 1`；表达式后缀 **`expr.@size`** 与 **`expr.@align`** 始终是编译期静态 `sizeof(typeof(expr))` / `alignof(typeof(expr))` 且**绝不对 `expr` 做运行期求值**（零副作用，返回 `usize`，对 `void`/`()` 表达式分别返回 `0` 与 `1`；运行期字节长度一律用 `.len`）；`x.@tag` 统一语义为“读取 `enum` 的底层 tag 整数值”（纯枚举即枚举值本身，tagged union 即当前激活变体的判别式）。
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
  - **内存填充/拷贝内建与 `std/mem` 原语（2026-12-26 拍板并落地，2026-12-29 补齐 `@memset` 与 `set`/`zero` inline，不引入语言级 `restrict` 关键字）**：
    - 编译器提供对称的底层前缀内建 `@memcpy(dst, src, len)`、`@memmove(dst, src, len)` 与 `@memset(dst, val, len)`（`dst` 须为可变 `.* u8` / `.* anyopaque`，`src` 为 `.* u8` / `.* const u8` / `.* anyopaque` / `.* const anyopaque`，`val: u8`，`len: usize`，返回 `void`，`fn`/`sync fn`/`@comptime`/`--freestanding` 均可用；原 `.* void` 形态已于 2026-12-30 引入 `anyopaque` 后迁出）。四档均在调用 LLVM intrinsic 前先跳过 `len == 0`（`@memcpy`/`@memmove` 同时跳过 `dst == src`，保护空切片哨兵指针并放行自拷贝，保持剩余路径 `noalias` 成立）；`@memcpy` 在 `Debug`/`ReleaseSafe` 下额外执行 $O(1)$ 重叠检查（`|dst - src| < len` 时 trap `"memcpy alias"`，恰好相邻 `|dst - src| == len` 合法），随后降级至 `@llvm.memcpy`（`ReleaseFast`/`ReleaseSmall` 直降 `@llvm.memcpy` 视为契约 UB）；`@memmove` 降级至 `@llvm.memmove`；`@memset` 降级至普通版 `@llvm.memset.p0.i64`（非 `.inline` 变体）。
    - `std/mem` 提供全 `pub inline fn` 字节切片封装：`set(buf: [] u8, val: u8)`（调 `@memset`）、`zero(buf: [] u8)`（转发 `set(buf, 0)`；**非安全擦除保证**，缓冲区后续不可读时普通 `@memset` 允许被优化器消除）、`copy(dst: [] u8, src: [] const u8) usize`（调 `@memcpy`，禁重叠）与 `copy_overlapping(dst: [] u8, src: [] const u8) usize`（调 `@memmove`，永远重叠安全），拷贝原语均截断至 `min(dst.len, src.len)` 并返回实际拷贝字节数。（**Breaking change**：取代旧版返回 `void`、逐字节正向涂抹的 `mem.copy`，需左移/右移重叠的场景改用 `mem.copy_overlapping`。）
  - **最外层有限协变**：仅允许最外层 `[] T` → `[] const T` 隐式转换，**严禁递归协变**（如 `[] [] T` → `[] [] const T`、`.* [] T` → `.* [] const T` 一律报错）。
  - **`str` 语义钉死（2026-12-28 放行单向 `str -> [] const u8`）**：`str` 是 **UTF-8 约定、非编译器强制不变量**（字面量仍在 `.rodata` 末尾补 `\0`）；`str` 支持 `s[i]`（只读 `u8`）与 `s[lo..hi]`（按物理字节切出 `str`，不承诺 `\0`）。**允许单向零成本隐式转换 `str` → `[] const u8`**（UTF-8 只读视图安全放宽为通用只读字节切片，同 `.* T` → `.* const T`），**严禁反向隐式转换**（`[] const u8` → `str` 必须显式 `bytes.@cast(str)`，亦严禁 `str` → `[] u8`）；同时保留显式 `s.@cast([] const u8)` 与 `std/str.as_bytes(s)`，OS/FFI/解析边界显式校验 UTF-8。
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
| `--emit-ll` / `--keep-ll` | 仅输出文本 LLVM IR（禁止显式 `--io`）；或构建同时保留中间 `.ll` 文件 |
| `--dump-tokens` / `--dump-ast` / `--dump-mir` | 输出前端词法 / AST / CFG-MIR 调试视图（禁止显式 `--io`） |
| `-O` / `--optimize Debug\|ReleaseSafe\|ReleaseFast\|ReleaseSmall` | 四档优化与运行期安全检查模式（默认 `Debug`；`Debug` 下用户 IR `-O0`、runtime `-O2`） |
| `--target <triple>` | 目标三元组（驱动平台后缀筛选、LLVM IR `target triple`、交叉校验与 `-c` 交叉目标文件编译；`*-none-*` 自动解析为 `--runtime=none`） |
| `--runtime=auto\|win32\|posix\|none` | OS 平台底座选择（`--freestanding` 等价 `--runtime=none`，`hosted` 为 `auto` 兼容别名） |
| `--io=auto\|io_uring\|iocp\|offload` | 异步 IO 完成引擎选择（与 `--target` 交叉校验，仅 hosted 链接模式可用） |
| `--cc <path>` | 显式指定编译 LLVM IR 与 runtime 的 C 编译器（默认探测 `clang`，兜底 `zig cc`） |
| `--c-src <file.c>` | 附加直链 C 源文件（可多次指定，动态数组无固定上限） |
| `--sanitize=<list>` | 启用 Clang sanitizer（逗号分隔子集：`address,undefined,thread,memory,leak`） |
| `--link-libc` / `-lc` | 显式链接宿主 libc（Windows 默认零 CRT；Linux hosted 暂默认链 libc） |
| `--no-lld` / `--no-compiler-rt` | 在 Linux 下关闭自动探测到的 `ld.lld` 或 Clang `compiler-rt` 链接默认策略 |
| `--rt-stats` / `--no-rt-stats` | 开关 `CEV_RT_STATS` 运行时热路径统计（`Debug`/`ReleaseSafe` 默认开，`ReleaseFast`/`ReleaseSmall` 默认关，ABI 100% 兼容） |
| `--runtime-dir <dir>` / `--std-dir <dir>` | 显式指定运行时或标准库根路径（配合 `--print-runtime-dir` / `--print-std-dir` 诊断解析结果） |
| `--cache-dir <dir>` / `--no-cache` | 指定或关闭内容寻址对象缓存目录（缓存 runtime 与 `--c-src` 编译产物） |
| `--version` / `-V` / `-h` / `--help` | 打印版本与 RT ABI / LLVM 最低版本信息，或打印用法说明 |

### 13.5 一等匿名元组、`()`/`void` 统一与类型级布局查询（2026-12-27 拍板定稿）

- **`anyopaque` 不完整不透明类型与统一 ZST（`void`/`()` + 空/全 ZST `struct`）（2026-12-30 升级至 ZST 档 2，取代原 v1 档 1 `.* void` 红线）**：
  - **`anyopaque`（Zig 风格不完整类型）**：彻底接管 C `void*`、`std/mem.Allocator.ctx`（`?.* anyopaque`）与 `@memcpy`/`@memmove`/`@memset` 的不透明指针职责，从而完全消除 `void` 的双义性。`anyopaque` 仅允许以指针形式出现（`.* anyopaque`、`.* const anyopaque`、`?.* [const] anyopaque`），禁止按值出现在局部变量、`global`、函数参数/返回值、`struct` 字段、`tuple` 元素、`[N] T`、`[] T`、`enum` 载荷、`Result`、`?anyopaque`，禁止 `@size(anyopaque)` / `@align(anyopaque)`、解引用 `p.*`、索引 `p[i]` 与切片 `p[lo..hi]`；仅允许传递、判空、指针比较与显式 `.@cast`；反射 `std/reflect.TypeNode` 对应新增 `.AnyOpaque`（变体总数 16）。
  - **统一 ZST 规则（`size == 0`）**：`()` 与 `void` 为同一个 0 字节 unit 类型（`@size(()) == @size(void) == 0`，`@align(void) == 1`）；空 `struct Empty {}`（`size = 0, align = 1`）、带显式对齐的空结构体 `struct Empty align(N) {}`（`size = 0, align = N`）、仅含 `padding(0)` 或递归全 ZST 字段的 `struct`、全 ZST `tuple` 与 `[N] ZST` 全部纳入同一 ZST 体系。放行 `void`（含 `const void`）与任意 ZST 作为 `struct` 字段、`[N] T`、`[] T`、`enum` 载荷、`global var/const`、`.* [const] ZST` 解引用与 `.&` 取址（原 2026-12-27 v1 档 1 临时禁令已正式解除）。
  - **ZST 取址与零访存语义（明确不保证地址唯一性）**：独立 ZST 局部与 `global` 不占栈/Frame/静态段空间，取址返回非空对齐哨兵 `inttoptr (i64 @align(T) to ptr)`（满足 `p != null`、`ptrtoint(p) % @align(T) == 0`，完美兼容 `?.* T` niche；**语言明确不保证不同 ZST 实例拥有不同地址**）；非 ZST 宿主聚合体内的 ZST 字段取址返回宿主对象内的真实字节偏移地址（并继续受穿透保证对齐检查约束）。一切 ZST 读写/拷贝/置零均为零访存 no-op；`[N] ZST` 与 `[] ZST` 的下标/切片在 `Debug`/`ReleaseSafe` 下仍完整执行越界检查，步长为 0。全 ZST 载荷的 `enum`（含 `Empty ! E`）不分配伪 1 字节载荷，仅保留 tag 与按最大载荷对齐的尺寸圆整。
- **匿名元组类型与字面量（不限长度，`[...]` 与 `(...)` 严格分家）**：
  - **类型语法**：`()` 等价 `void`；`(T)`（无尾逗号）仍为括号分组类型（兼容 `([] u8) ! IoError`）；`(T,)` 为 1 元元组；`(T0, T1)` / `(T0, T1,)` 为 N 元元组（结构等价，按声明序走 C `struct` 对齐与填充规则，绝不重排字段；外层 `const` 穿透至各元素）。
  - **字面量与上下文定型**：`()`、`(e0,)`、`(e0, e1, ...)` 按严格从左到右求值，支持目标元组类型向下传播至未标注字面量（无上下文默认 `i32`/`f64`）。**严禁 `(1, 2)` 隐式构造 `[2] i32` 数组**（`[...]` 造数组、`(...)` 造元组）。
  - **下标与嵌套解构**：支持 `.0`、`.1` 等索引访问（左值元组支持 `t.0 = v` 与 `t.0.&`），并支持嵌套连写 `t.0.1`（parser 拆分 `.` 后的纯十进制无指数浮点 token）；支持任意元组表达式的**递归嵌套解构绑定** `const/var (...) = expr;`（含 `const () = expr;`、`const (x,) = expr;`、`const ((a, b), _) = expr;`、逐位可选类型标注，以及 `_` 显式忽略含 `T ! E` 元素）。
  - **逐元素 `==` / `!=`**：支持递归按位短路判等（ZST `void`/`()` 恒等）；若任意元素类型本身不支持 `==`（如带载荷 `enum`、`struct`、切片等），编译报错。
  - **类型边界**：`?(A, B)` 禁止（v1 无字段借位 niche）；`(A, B) ! E` 放行（`<= 16B` 走内联 `CevCqe`，`> 16B` 走 `sret`）；`extern sync/await fn` 禁止按值传/返元组（同 `struct`）；Route A 逃逸检查穿透元组字面量与 `t.0.&`；`await.all(...)` 统一返回元组 `(T0, T1, ...)`（全 `void` 返回 `(void, void, ...)` 绝不折叠，见 §5）。

### 13.6 纯前端展开自适应 `inline fn`（2026-12-28 拍板定稿）

- **定位与核心边界**：
  - `inline fn` 是**纯前端展开原语**（而非传递 LLVM `alwaysinline` 的后端建议）：编译器在 CFG-MIR 降级期（`mir_lower.c`，早于 `frame_plan` 与 `codegen_ll`）将调用点原地展开，**绝不为 `inline fn` 发射独立的 LLVM IR 函数符号**，也不会为异步 `inline fn` 分配额外的堆 Frame（其内部挂起点直接融入调用方状态机）。
  - 为未来 Step 3C 实例优先 `inline fn` 泛化与可变元组包展开奠定前端语义基石。
- **语法与声明约束**：
  - 声明形式为 `inline fn name(params) RetType { ... }` 或 `pub inline fn name(params) RetType { ... }`，必须携带函数体（禁止无体 `;` 声明）。
  - **禁止与执行模式修饰符混用**：禁止 `inline sync fn`、`sync inline fn`、`inline extern fn`、`inline reentrant fn`、`inline await fn`（`inline fn` 根据自身函数体与调用方上下文自动适配）。
  - **禁止用于特殊生命周期入口**：禁止 `inline fn main`、`init`、`fini`、`on_exit`，并禁止在 `inline fn` 体内使用 `@mode_require(offload)`。
- **纯前端卫生展开语义**：
  - **定义点卫生解析**：Sema 在 `inline fn` 定义所在包作用域内完成名字与类型检查（捕获定义包自身的 `import`、私有辅助函数、`global` 与包局部错误 `handler`），不向调用方泄漏或被调用方局部遮蔽。
  - **严格实参单次求值**：展开前按严格从左到右顺序对全部实参求值一次并绑定至独立形参局部槽，绝不重复求值副作用实参。
  - **控制流与清理隔离**：函数体内的 `return` 与 `expr!` 错误传播仅退出当前内联调用（展开本内联帧内的 `defer`/`errdefer` 后写入结果槽并跳转至内联出口块），绝不穿透或误触发外层调用方的 `return`/`errdefer`/具名标签。
- **自适应 `sync`/`async` 与静态护栏**：
  - **自适应可用性**：Pass 3a 在调用图上做传递闭包分析（`inline_is_async`）——若 `inline fn` 体内及传递调用的内联子链中**不含非 `spawn` 异步操作**（无 `@yield`/`@offload`/`await.all`/`await.any`/`reentrant` 调用/异步 `fn` / `extern await fn`），则视为纯同步内联函数，可无缝从 `sync fn`、普通 `fn`、`reentrant fn`、错误 `handler`、`on_exit` 及 `--freestanding` 调用；若含传递异步操作，则允许在普通 `fn` / `reentrant fn` 中调用（挂起点融合至调用方 Frame），但在 `sync fn`、错误 `handler`、`on_exit` 或 `--freestanding` 中调用编译报错。
  - **`spawn` 纯度穿透**：若 `inline fn` 内部使用 `spawn`，允许从普通 `sync fn` / `fn` 调用，但 `sync_spawn_purity_pass` 沿内联边向上传递，禁止 `extern sync fn` 导出回调、`on_exit` 与错误 `handler` 传递调用。
  - **严格禁令**：① 禁止 `inline -> inline` 直接或互递归循环（编译报错）；② 禁止取 `inline fn` 作为函数指针值（无独立符号地址）；③ *（2026-12-29 修订放开）* 早期版本曾禁止对 `inline fn` 直接使用 `spawn`、`await.all`、`await.any` 或 `@offload`，现改为**允许直接使用**——Sema 为每个在并发/卸载位置被直接调用的具象 `inline fn`（含已完成特化的多态 `inline fn` 与跨包 `pub inline fn`）按需合成并缓存唯一内部异步 thunk（`is_inline_thunk`），在 MIR 降级期将原 `inline fn` 原地展开进该 thunk 的单个 Frame（零额外封装 Frame），同时保持 Route A 逃逸检查、`spawn` 禁止返回 `Result`、`sync` `spawn` 纯度与 `@mode_require(offload)` 静态校验全量生效（注：原禁令①禁 `inline -> inline` 递归与②禁函数指针不变）。

### 13.7 只读静态反射 `TypeNode` 与 MIR 同步 `@comptime`（2026-12-28 拍板定稿）

- **两条核心护栏**：
  1. **「类型不进运行时，类型的描述进运行时」**：类型本身（未来 `comptime T`）仅存于编译期前端，绝不进入运行时 MIR/LLVM IR 或存入运行时变量/结构；类型的描述（`.* const reflect.TypeNode`）是普通 `.rodata` 只读数据，编译期 `@comptime` 与运行时代码共用同一份 `sync fn` 遍历（未反射类型零 `.rodata` 开销，DCE 友好）。
  2. **引擎解耦预留类型合成**：`ComptimeVal` 求值引擎与表达层解耦，不预设 `comptime` 仅限函数体内产运行时值，为未来 Step 3C 参数化容器（`Vec(T)`/`Map(K, V)`）及按第二场景拍板的类型合成（结构化物化 vs 声明级 `@emit`）留出零返工接缝。
- **全覆盖只读 `TypeNode`（`std/reflect`，纯 `sync` 且 100% 支持 `--freestanding`）**：
  - 入口原语 **`@type_node(T)`**（类型前缀）与 **`expr.@type_node`**（表达式后缀，绝不对 `expr` 求值，与 `@size(T)`/`expr.@size`、`@align(T)`/`expr.@align` 完全对称），均返回规范去重后的 `.* const reflect.TypeNode`（出现 `@type_node`/`.@type_node` 时编译器自动加载 `std/reflect` 并按路径去重；与编译期类型本身 `expr.@type` 彻底分家）。
  - **16 变体全覆盖当前全部实体类型构造子**：`Void`（`()` 同构）、`AnyOpaque`（不完整不透明类型）、`Bool`、`Int`（`IntType { bits, signed, is_size }`）、`Float: u16`、`Str`、`Pointer`（`PointerType { pointee, pointee_const }`；可空性归 `Optional`，不双重表达）、`Slice`（`SliceType { elem, elem_const }`）、`Array`（`ArrayType { elem, len, elem_const }`）、`Struct`（`StructType { name, fields, size, align, packed }`）、`Enum`（`EnumType { name, tag, variants, size, align }`，含符号精确的 `tag_value` 与 `?.* const TypeNode` 载荷）、`Result`（`ResultType { ok, err, size, align }`）、`Fn`（`FnType { kind: FnKind, params, ret }`）、`Reentrant`（`ReentrantType { qe_type, reply_type }`）、`Optional: .* const TypeNode`、`Tuple`（`TupleType { elems, size, align }`）。
  - **规范图身份、透明 `typedef` 与字段规则**：同一规范类型全程序共享唯一 `.rodata` 地址（递归 `struct`/`enum` 成图自指，且 `@comptime` 返回的 `.* const TypeNode` 与运行期 `@type_node(T)` 指针严格相等）；`typedef` 保持透明（反射底层规范类型，字段级语义名由 `TypeField.name` 承载）；当前语言无字段级私有修饰符，`StructType.fields` 如实全量列出全部字段（备忘：未来若引入字段可见性，其动机应为 API 契约稳定信号而非安全边界）。
- **显式分期 `@comptime(expr)` 与 `std/mem.comptime_alloc`**：
  - **同一份 `sync fn` 双执行**：`@comptime(expr)` 强制在编译期经布局精确的 CFG-MIR 同步解释器求值并物化进 `.rodata`（可用于表达式、`global const`/`global var` 初始化及 `--freestanding`）；普通调用走运行时执行，两路使用完全相同的 `std/buf`/`std/fmt`/`std/path`/`std/str`/`std/reflect` 代码并保证结果逐字节一致；仅在 `@comptime` 中使用的私有辅助函数在运行期 IR 中 100% DCE 剪除且不触发未使用告警。
  - **`std/mem.comptime_alloc`**：标准 `mem.Allocator` 常量句柄，仅允许在 `@comptime(...)` 内引用（运行期直接引用编译报错，vtable 桩在全部四档亦无条件 trap），内部接入编译期内存池；仅结果可达的只读数据块物化进 `.rodata`，中间临时分配与已释放缓冲全部丢弃。
  - **纯度、安全与预算硬红线**：① 禁止引用外层运行期局部、读写可变 `global var`、调用 `extern` 函数、异步函数/`spawn`/`await`/`reentrant`、`@print`/`@println` 等非确定性操作；② 整数溢出、除零、数组/切片越界、空可选解包、错误 `.@unwrap()`、`@memcpy` 重叠与非法枚举 cast 在 `@comptime` 下**不分 `-O` 档位一律编译报错**；③ 固定硬预算上限（单次求值最多 `1,000,000` MIR 步、最大调用深度 `128`、最大编译期内存 `16 MiB`），超限报带源码位置的编译错误；④ **物化护栏**：严禁结果暴露指向只读 `.rodata` 的可变指针 `.* T` 或非空可变切片 `[] T`，严禁暴露悬垂/栈局部指针、函数指针或 `reentrant` 句柄（应返回 `str`、`[] const T`、`.* const T` 或纯值类型）。
- **后续演进定调与架构边界（*[规划中，待 Step 3C 分期实施]*，2026-12-28 拍板）**：
  1. **`comptime` 定位为编译期函数/块入口，不做 C++ 模板语法**：`comptime` 仅作为编译期执行入口（`@comptime(...)`、`comptime (inst) { ... }`、`comptime fn`），拒绝在类型声明与函数签名上堆砌 C++ `<T>` 式模板参数语法；算法/反射/异构参数包继续以实变量优先的 `inline fn` 为核心。
  2. **两类类型合成的分工（零字符串宏）**：
     - **固定字段容器**（`Vec(T)`、`Map(K, V)`、`RingBuf(T, cap)`）：走 **`comptime fn` + `@emit struct` / `@emit enum`**（已落地，见 §13.9；只在编译期运行，按 `(定义处 comptime fn ID, 规范实参)` 缓存为唯一静态名义类型，纯数据布局、零成员方法，严格遵守「类型不进运行时」）；
     - **动态字段类型**（`SoA(T)`、`Partial(T)`、`.proto`）：未来按需提供瘦身的结构化类型物化内建（如 `@struct_type(fields)` / `@enum_type(variants)`，直接校验结构化字段名与类型，与只读 `TypeNode` 解耦，绝不开放 `@emit` 字符串拼接造标识符）。
  3. **多维矩阵回归原生数组模型**：静态维矩阵直接使用原生多维数组 `[M][N] T`（现有 `TypeNode` 已可直接反射维度并喂给 `mat_chain`），动态维矩阵归属 `§13` 三禁注记中规划的原生多维动态数组描述符（如 `Matrix[][4]`），不用 const-generic 模板结构体强包一维拍平数组。
  4. **展开边界——严格局部显式绑定，禁止隐式全局/顶层声明注入**：语言内 `comptime` 与 `@emit` 仅作用于局部表达式、局部语句块或显式命名的类型绑定（如 `typedef VecU32 = Vec(u32);`），**绝不向包顶层命名空间隐式注入新符号**，以保证顶层符号表在 Parser 阶段 100% 静态可扫、包内多文件无序合并线性无环、代码可 grep 且不破坏跨包/未来动态库导出表面。针对 `.proto` / SQL / OpenAPI 等批量外部协议生成：
     - **优先路线：构建期代码生成**（依托 `§6.1` 自研构建器 / `go generate` 思路，编译前生成真实可读、可 `git diff`、IDE 原生跳转的 `.cev` 源码）；
     - **可行性证明 / 特殊需求路线：显式命名空间绑定**（若后续确有在编译期内直接消费 `.proto` 等 schema 的需求，将整份生成物绑定至单个显式命名空间标识如 `const pb = ...`，经 `pb.User` 访问，依然恪守局部显式绑定、不污染包顶层）。
  5. **循环体系收口（补现代 `for`，不补 `do-while` 与 C 三段 `for`）**：运行期与 `@comptime` 现代区间/切片 `for` 循环已落地（见 §13.8）；后续 Step 3C-3 将把同一 `for` 语法无缝复用于编译期 `TypeNode.fields` / 异构元组包 `args...` 静态展开。明确不引入 `do-while`（作用域割裂、破坏块语句边界免分号规则且被 `while (true)` 完整覆盖）及 C 式三段 `for (;;)`。

### 13.8 现代区间/切片 `for` 循环（2026-12-28 拍板落地）

- **语法形态与标签控制流**：
  - 支持四种绑定形态：`for (x in seq) { ... }`、`for (i, x in seq) { ... }`、`for (x.& in seq) { ... }`、`for (i, x.& in seq) { ... }`（`i` 固定为 `usize` 索引；`i` 或 `x` 均可用 `_` 显式忽略，但禁止 `_.&`）。
  - 支持具名标签 `label: for (...) { ... }` 以及 `break` / `continue` / `break :label` / `continue :label`；每轮迭代内的 `defer` 在本轮正常结束、`continue` 与 `break` 前均正确执行（`continue` 跳转至迭代步进块，不会跳过游标递增）。
  - 纯前端与 CFG-MIR 降级（零独立后端指令），天然全通 `fn`（含迭代体内 `await`/`@yield`）、`sync fn`、`inline fn`、`@comptime` 解释器与 `--freestanding`。
- **支持的可迭代对象与范围语义**：
  - **整数区间**：`lo..hi`（半开 `[lo, hi)`）与 `lo..=hi`（闭区间 `[lo, hi]`），要求两端均为整数类型且兼容（至少一端未标注时向另一端收敛，均未标注默认 `i32`）；`lo >= hi`（半开）或 `lo > hi`（闭区间）执行 0 次。闭区间 `..=` 经前置检查 + `cur == end` 出口判定降级，触及 `T::MAX`（如 `u8` 255、`i8` 127）绝不回绕或死循环。整数区间仅允许单值绑定 `for (x in lo..hi)`（禁止 `i, x` 与 `x.&`）。
  - **定长数组 `[N] T`、切片 `[] T` / `[] const T` 与字符串 `str`**：迭代表达式在循环开始前严格求值一次，元素按 `0 .. len` 顺序遍历（`str` 逐字节 `u8`）。
- **按址迭代 `x.&` 可变性与安全规则**：
  - **只读放行、自动推导**：对可变数组 `[N] T`（非 `const`）或可变切片 `[] T` 使用 `for (x.& in seq)` 时，`x` 推导为可变指针 `.* T`（允许原地修改 `x.* = ...`）；对只读切片 `[] const T`、只读数组 `const [N] T` 或 `str` 使用 `for (x.& in seq)` 时，放行并将 `x` 推导为只读指针 `.* const T` / `.* const u8`（企图通过 `x.*` 写入编译报错）。
  - **安全禁令**：禁止对临时右值数组（如 `for (x.& in [1, 2, 3])`）取元素地址；对局部数组执行 `for (x.& in local_arr)` 自动标记数组根地址已取并接入 Route A 逃逸污点追踪（阻止返回或逃逸指向局部数组元素的指针）。
- **明确排除项**：不引入 `do-while` 与 C 式三段 `for (init; cond; step)`；编译期 `TypeNode` 反射切片与异构元组/`args...` 静态展开已于 Step 3C-3 落地（见 §13.10）。

### 13.9 `comptime fn`、`@emit struct`/`@emit enum` 固定字段类型合成与 `@compile_error`（2026-12-28 拍板落地）

- **核心定位与「类型不进运行时」硬红线**：
  - 新增 `comptime` 关键字与内置编译期类型名 `type`（`[pub] comptime fn Name(T: type, cap: usize) type { ... }`），同时支持返回标量编译期常量（整数/`bool`/`str`，如 `comptime fn next_pow2(n: usize) usize`）。
  - **`type` 严格编译期隔离**：`type` 仅允许出现在 `comptime fn` 顶层形参/返回类型及体内局部变量标注中（复合类型内部如 `.* type`/`[] type`/`?type`/`(type, i32)`、`struct` 字段、`enum` 载荷、`global` 与一切运行期函数签名/局部均在 Sema 报错拦截）。
  - **`comptime fn` 永不落盘为运行期符号**：禁止与 `sync`/`inline`/`extern`/`reentrant`/`handler` 混用，禁止无体声明，禁止命名为 `main`/`init`/`fini`/`on_exit`，禁止取函数指针或将返回的 `type` 作为运行期值使用；标量返回调用（如 `next_pow2(17)`）在前端直接折叠为常量（支持 `[N] T`、`global const`、运行期表达式与 `@comptime(...)`），绝不发射 LLVM IR 函数符号，全量支持 `--freestanding`。
- **`@emit struct` / `@emit enum` 纯数据布局（零 OOP / 零成员方法）**：
  - 仅允许出现在 `comptime fn` 体内，复刻顶层 `struct`/`enum` 的纯数据字段与变体语法（含可选 `: TagType` 与载荷变体），**绝不支持在类型体内附带成员方法或 `self`**（不做 class/OOP；行为由包级自由函数与 Step 3C-3 多态 `inline fn` 承担）。
  - **定义点包卫生**：求值期自动切换至 `comptime fn` 定义所在包/文件作用域（如 `containers.Vec(T)` 内部引用 `mem.Allocator` 无需调用方导入 `std/mem`），合成类型继承 `is_pub = fn.is_pub`。
  - **跨包名义身份与递归容器**：以 `(定义处 comptime fn ID, 规范实参列表)` 为全局缓存键（其中类型参数区分 `const` 修饰，如 `Box(u8)` 与 `Box(const u8)` 严格区分，`typedef` 透明归一），故不同包调用 `vec.Vec(u32)` 天然获得同一个名义类型且可直接跨包传参；顶层 `return @emit struct`/`@emit enum` 采用 3 态缓存（`EVALUATING → SHELL_READY → DONE`）先注册壳体再解析字段，原生支持递归指针容器（如 `Node(T)` 含 `next: ?.* Node(T)`）与内部辅助结构（如 `Map(K, V)` 的局部 `const Slot = @emit struct { ... }`），同时按值自递归由 `cev_type_layout` 捕循环大小报错、未产出壳体的互调环立即报循环求值错。
  - **命名与反射**：合成类型保留人类可读规范名（如 `Vec(u32)`、`RingBuf(u8, 64)`，供诊断与 `@type_node(...)` 反射使用）与安全 ASCII LLVM 符号名（`__cev_ct_<id>_<fn>`），与 `std/reflect.TypeNode` 规范指针身份 100% 统一。
- **双构造形式、`[N] T` 编译期长度与 `@compile_error`**：
  - 同时支持 `typedef` 命名构造（`typedef U32Vec = Vec(u32); U32Vec{ ... }`、`MyEither.Left(42)`）与直接内联构造（`Vec(u32){ ... }`、`vec.Vec(u32){ ... }`、`Either(i32, str).Left(42)`、`Either(i32, str).None`）。
  - 数组长度 `[N] T` 放开至任意编译期 `usize` 常量表达式（整数字面量、`@size`/`@align`、按需 3 态防环解析的 `global const`、`comptime` 局部/形参、`comptime fn` 标量调用及溢出检查的整数算术/位运算表达式，结果须 `> 0`）。
  - 新增 **`@compile_error(msg)`**：在 `comptime fn` 内接受编译期 `str`（在普通代码内接受字符串字面量），命中时立即以清晰报错中断当前编译与求值链，避免模板式级联长报错；求值器保留硬预算（1M 步 / 128 层深度）与全档位整数溢出/除零拦截。

### 13.10 实变量优先多态 `inline fn`、编译期展开、`.@type`/`.@field` 与 `std/vec`（2026-12-29 拍板落地）

- **多态 `inline fn` 与单态化 `reentrant fn`（严格仅限 `inline fn` / `reentrant fn`）**：
  - 普通 `fn` / `sync fn` / `extern fn` / `comptime fn` 继续强制要求完整静态类型签名；仅 `inline fn` 与 `reentrant fn` 支持调用点单态化（`reentrant fn` 仍强制显式写明 `(QeType) ReplyType` 及可选 `! InitErr`，不做返回类型推导，且 `args...` 仍严格仅限 `inline fn`）：
    1. **无类型实变量形参**：`inline fn push(v, item)` / `reentrant fn tap(comptime observe_fn, state) ...` 按调用点实参类型自动定型；纯未定型字面量（如 `42`、`null`、`.None`）通过 AST 替换前传至展开体，使 `vec.push(v.&, 42)!` 无摩擦收敛至 `Elem` 类型。
    2. **显式 `comptime` 形参（含可调用函数符号）**：支持 `comptime T: type`、`comptime buf_size: usize` 等类型/标量，并支持无类型 `comptime cb` 接收可调用函数符号（接受 `inline fn` 含多态模板、`sync fn`、普通异步 `fn`、`extern sync/await fn` 以及外层透传的 `comptime` 函数符号；拒绝 `comptime fn`、`reentrant fn` 与 `main`/`init`/`fini`/`on_exit`；严禁作为运行期值泄露），在展开体内以 `cb(...)` 零间接静态直调（`inline fn` 回调直接融进宿主 Frame，零额外堆 Frame）。
    3. **异构可变元组包 `args...`**：仅允许作为 `inline fn` 的最后一个形参（禁止 `comptime args...`），将调用点剩余实参打包为具体匿名元组 `(T0, T1, ...)`（0 实参打包为 `void`/`()`），供编译期 `for` 展开消费；同型切片糖 `...[] const T` 延至 3D。
  - **可选返回类型推导**：多态 `inline fn` 可省略返回类型（由各活跃 `return` 分支统一推导，无值返回推为 `void`），也可显式标注（含引用 `comptime` 形参的类型，如 `Vec(T) ! mem.AllocError`）。
  - **缓存、递归与零符号保证**：调用点按 `(模板, 实参类型列表, comptime 实参列表)` 缓存并在定义包作用域卫生特化为具体 `inline fn` 或具体 `reentrant fn`（相同实参类型递归特化立即报循环错，最大特化深度 128）；`inline fn` 特化体绝不发射独立 LLVM IR 符号，`reentrant fn` 特化体自动接入 Route A 逃逸与 5 状态格 `receive`/`reply` 精确静态校验。
- **对称编译期类型提取 `.@type` 与字段访问 `.@field(name)`**：
  - **`expr.@type`**（不求值，严格编译期 `type`）：与运行期只读描述 `@type_node(T)`/`expr.@type_node` 彻底分家，仅允许绑定至 `const T: type = expr.@type;` 或 `const T = expr.@type;`（禁止 `var`、禁止用作运行期值、禁止加括号 `.@type()`），用于实变量优先泛型从容器壳体反推元素类型（如 `const Elem: type = v.*.ptr.?.*.@type;`）。
  - **`expr.@field(name)`**：接受编译期已知 `str`（支持链式 `user.@field("addr").@field("city")`），**严格要求显式解引用**（指针必须写 `p.*.@field(f.name)`，直接对指针使用报编译错）；字段缺失报编译错；Sema 原地改写为普通 `EXPR_POSTFIX_FIELD`，左值可变性、赋值、`.&` 取址与 Route A 逃逸检查完全同构于 `val.foo`，零运行期开销。
- **编译期 `if`/`switch` 死分支剪除与 `for` 静态展开（零 DOM 反射）**：
  - **`if (ct_cond)`**：条件为编译期 `bool` 时在类型检查前剪除死分支（死分支中的 `@compile_error` 或类型不匹配操作不触发）。
  - **`switch (x.@type_node.*)` / `switch (@type_node(T).*)` / 标量编译期 `switch`**：按编译期目标类型剪除未命中分支；当命中分支仅使用可折叠反射元信息（`st.name`/`.size`/`.align`/`.fields.len`/`for (f in st.fields)`、`f.name`/`.offset`/`.field_type`、`i.bits`/`.signed`/`.is_size`、`en.variants`、`tup.elems`、`ft.params` 等）时完全零 DOM 展开（不发射运行期 `switch` 与 `@cev_tn_` 全局引用）；当分支将 `StructType`/`EnumType`/`TupleType`/`FnType` 用作运行期 DOM 值或动态下标时自动回退运行期 DOM `switch`；整数 `switch` 仍严格保持必须存在 `else:` 的穷尽契约。
  - **编译期 `for` 静态展开**：同一 `for (a in seq)` / `for (i, a in seq)` / `for (a.& in seq)` 语法无缝扩展至异构元组（含 `args...` 与 0 元 `()`）及编译期反射切片（`st.fields`/`en.variants`/`tup.elems`/`ft.params`），静态展开每一轮并支持 `break`/`continue` 重写；反射切片展开禁止 `x.&`。
- **真实参数化标准库 `std/vec`**：
  - 纯 `comptime fn` + 多态 `inline fn` 实现（零 OOP/零 `self`、100% 支持 `--freestanding` 与 `@comptime`）：提供 `VecError { Empty }`、`Vec(T)`（2026-12-30 已升级原生支持 `@size(T) == 0` 零堆分配 ZST，返回 `cap = usize::MAX` 与对齐非空哨兵指针；拒绝不完整类型 `anyopaque`）、`new`、`with_capacity`、`deinit`、`clear`、`len`、`is_empty`、`capacity`、`reserve`、`push`、`pop -> T ! VecError`、`get`、`get_ptr -> ?.* T`、`as_slice`、`as_const_slice`。
  - **`std/pipe` 编译期单节点模板壳子**：基于 `comptime` 函数符号与 `reentrant fn` 单态化提供四个单节点模板——`source(read_fn, state, comptime buf_size)`（`buf_size == 0` 零 scratch 纯 Pull）、`tap(observe_fn, state)`、`transform(xform_fn, state, comptime buf_size)`（限定 1:1/收缩型无残余变换，四档均校验回调返回长度 `n <= dst.len`，越界 fail-closed 返回 `.Invalid(0)`）、`drain(write_fn, flush_fn, state)` + `noop_flush`，内部按编译期 `switch (st.@type_node.*)` 三态分派 `state`（`Void` 省略形参、`Pointer` 直传、其余值由帧内持有传 `st.&`）；复杂/零拷贝/四象限节点（`slice_source`、`buffered_filter`、`limit_filter`、`tee_drain`、`fs.file_node`）保留显式 `reentrant fn`；全双工双向流推荐采用单一 `reentrant` Owner Actor + 两条反向 `std/pipe` 范式（见 `examples/duplex_actor.cev`），不设泛用 `DuplexPipe` 框架样板。*[未来规划]* 膨胀型、跨块分帧或带 EOF 尾块的单向流式编解码（如 base64、gzip/zstd）待出现多个真实调用方后，再按需增设独立的零分配帧内双缓冲 MITM 模板（`pipe.codec`，回调契约 `(src, dst, is_eof) -> (consumed, produced) ! io.IoError`），不把额外缓冲与状态机复杂性塞进轻量的 `pipe.transform`。

### 13.11 零宏编译期正交补齐：`comptime fn` 反射遍历、编译期数组 `[N] T` 与元组 `.len` / `tup[ct_idx]`（2026-12-29 拍板落地）

- **设计立场**：不新增任何关键字、宏语法或 AST 准引用机制（`comptime (inst)` 与 `@emit` AST 片段暂缓、不写死排除，不引入 `[..] T` 编译期收集器），仅通过正交打通既有 `comptime fn`、`TypeNode`、`[N] T` 与元组下标能力，覆盖递归结构体抽取（两遍 `count` + `fill`）与原生 `[M][N] f64` 矩阵链 $O(k^3)$ 编译期 DP 等复杂元编程场景。
- **`comptime fn` 接入 `std/reflect.TypeNode` 反射遍历**：
  - `comptime fn` 形参、局部变量与返回值放行 `.* const reflect.TypeNode`（仍严守「类型不进运行时」——`TypeNode` 为只读类型描述，非 `type` 本身）；
  - 体内支持 `switch (tn.*)` 全 15 变体分发（`Struct`/`Enum`/`Tuple`/`Fn`/`Array`/`Slice`/`Pointer`/`Int`/`Float`/`Result`/`Reentrant`/`Optional`/`Void`/`Bool`/`Str`）、`for (f in st.fields)` / `for (i, f in st.fields)`（含 `en.variants`/`tt.elems`/`ft.params`）、`st.name`/`arr.len`/`arr.elem`/`tn == @type_node(T)`，以及 `v.payload == null` / `.@unwrap()`；若 `comptime fn` 仅在前端求值期消费 `TypeNode`，绝不发射 `@cev_tn_` 运行期全局描述。
- **编译期定长数组 `[N] T` 与依赖形参签名**：
  - `comptime fn` 及多态 `inline fn` / `reentrant fn` 的 `comptime` 形参支持定长数组 `[N] T`（含任意嵌套 `[M][N] T`），元素类型支持整数、`bool`、`str`、`.* const reflect.TypeNode` 与嵌套 `[M] T`（继续严禁 `[N] type`）；元素总数设硬上限（65,536）防编译期 OOM；
  - `comptime fn` 体内支持数组字面量 `[...]`、局部动态编译期长数组 `var dp: [k][k] usize;`（标量/嵌套数组默认零初始化；非空 `.* const TypeNode` 数组须显式初始化）、多维下标读写与复合赋值（`dp[i][j] = v;` / `+=`，越界立即编译报错）、`for (x in arr)` / `for (i, x in arr)`、`arr.len` 与按值深拷贝语义（赋值/传参/缓存读写隔离）；
  - **`comptime fn` 依赖形参签名**：支持返回类型与后续形参类型引用前面形参作为数组长度（如 `comptime fn solve_mat_chain(n: usize, tn: .* const reflect.TypeNode) [n][n] usize` 与 `comptime fn sum_arr(n: usize, a: [n] u32) u32`），在调用点前序实参绑定后按需解析；
  - **`.rodata` 物化**：`comptime fn` 返回的 `[N] T` 与 `.* const reflect.TypeNode` 支持直接物化为 `global const` 与运行期常量（含 `CT_RELOC_CSTR` / `CT_RELOC_TYPE_NODE` 重定位，全通 `--freestanding`），亦可在局部 `const` 绑定后继续参与编译期下标折叠（如 `split[lo][hi]`）。
- **元组 `.len`、编译期下标 `tup[ct_idx]` 与定长数组 `.len` 折叠**：
  - 所有元组支持 `.len`（编译期 `usize` 常量；空元组 `()` 为 `0`）；
  - 元组支持方括号编译期下标 `tup[ct_idx]`（要求 `ct_idx` 为编译期非负整数常量且 `< tup.len`；拒绝运行期变量下标、越界下标与对 `()` 取下标），在 Sema 原地改写为 `EXPR_POSTFIX_TUPLE_INDEX`，完整保留左值可变性、`.&` 取址与 Route A 逃逸检查，零运行期开销；
  - 纯地方表达式上的定长数组 `.len`（如 `a.len`、`a[0].len`）与元组 `.len`（如 `args.len`）在前端编译期求值器中折叠为 `usize` 常量，使 `inline fn mat_mul(a, b)` 可直接写出 `const M: usize = a.len; const K: usize = a[0].len; var out: [M][N] f64;`（带副作用的表达式如 `make_arr().len` 不跳过求值）。
- **编译期字符串下标/切片与 FFI C 可变参数（2026-12-29 Step 3D-1 补齐）**：
  - `comptime fn` 与编译期求值上下文支持 `str` 逐字节下标 `s[i] -> u8` 与切片 `s[lo..hi]` / `s[lo..]` / `s[..hi]` / `s[..] -> str`（越界、负下标与 `lo > hi` 均在编译期报错）；在多态 `inline fn` 中对编译期 `str` 切片原地折叠为 `.rodata` 字面量。
  - **FFI C 可变参数调用**：仅放行无函数体的 `extern sync fn` 声明尾部 `...`（须至少 1 个固定形参；禁 `extern await fn`、禁带函数体定义 `va_list`、禁取函数指针；阻塞 C 变参调用在 `@offload` 内调 `extern sync fn`）。变参实参须通过 `check_c_abi_type`（禁未定型 `null`），并自动按 C11 默认实参提升（`bool`/`i8`/`i16`→`i32`、`u8`/`u16`→`u32`、`f32`→`f64`），LLVM IR 发射 `declare ... (..., ...)` 与 `call ... (..., ...)`。
- **动态值树 `std/reflect.Node`、纯 Cev `std/fmt.format` 与零 DOM `std/json`（2026-12-29 Step 3D-2 落地）**：
  - **跨包反射字段访问护栏**：在多态 `inline fn` 特化期间追踪最外层调用方包 ID（`poly_caller_pkg_id`），`.@field(name)` 放行调用方本包私有 `struct`（使 `main` 的私有配置结构体可直接传入 `std/json`），同时仍严格拦截对第三方包私有 `struct` 的字段越权访问。
  - **`std/reflect.Node`**：以统一动态值树（`Null`/`Bool`/`Int(i64)`/`Uint(u64)`/`Float(f64)`/`Str`/`Bytes`/`Array([] Node)`/`Object([] NodeField)`）落实 `§12` Dynamic world 边界，不另造 `json.Value`；`Object` 采用保序切片（零 `std/map` 依赖、确定性输出、支持 `--freestanding` 与 `@comptime`），配套 `node_get` / `node_get_mut` / `deinit_node`。
  - **`std/fmt.format` / `fmt.append_format`**：纯 Cev `comptime fn` + 多态 `inline fn`（零 `@fmt` 内建、零运行期格式串解析），编译期校验 `{}` 数量与实参个数一致、校验 `{}`/`{:x}`/`{:X}`/`{:0Wx}`/`{:0WX}`/`{:.Nf}` 与实参 `TypeNode` 匹配及 `{{`/`}}` 转义，二进制二分展开为直线 `buf.push` + 非泛型 `append_*` 调用（零 `@cev_tn_`）。
  - **`std/json`**：复用 `std/fmt` / `std/str` / `std/buf` / `std/reflect`，提供 `write` / `write_pretty` / `stringify` / `stringify_pretty`、`parse` / `parse_strict` / `parse_node` 与 `ParseOptions`（`STRICT` / `LENIENT`）。静态类型走编译期零 DOM 直编直解（零 `@cev_tn_`），`reflect.Node` 走同一入口动态分发；反序列化字符串/数组统一拷贝至传入 `Allocator`（自包含所有权，配 `ArenaAllocator` 一键释放）；严格校验 RFC 8259 数字文法、UTF-8、`\uXXXX` 代理对（禁孤立代理项）、`max_depth`，`NaN`/`Inf` 明确报 `.NonFiniteFloat`；全通 `@comptime`（编译期解析 JSON 进 `.rodata`）与 `--freestanding`。

### 13.12 `struct` 显式布局控制：`packed`、`padding(N)` 与类型级 `align(N)`（2026-12-30 拍板落地）

- **二选一原则与上下文关键字语法（名字后置，对称于 `enum Name : Tag`）**：
  - 默认无修饰 `struct` 保持标准 C 布局（按声明顺序不重排、自然对齐插入 padding、整体对齐取字段最大值、大小向上取整至对齐倍数）；`packed` 将全部字段按有效对齐 1 紧排，padding 由 `padding(N)` 显式手写补齐；不做字段级 `align(N)` 语法（尤其是可降对齐）；提供类型级 `align(N)`（只升不降），与 `packed` 正交可组合。
  - `packed`、`align`、`padding` 均为**上下文关键字**（不占用全局标识符，兼容 `std/reflect.StructType.align` 与 `std/mem` 参数名）。
  - 顶层声明形式为 `[pub] struct Name [packed | align(N)]* { ... }`（修饰符位于名字与 `{` 之间，`packed` 与 `align(N)` 顺序任意、禁止重复；`struct align {}` 与 `struct packed {}` 合法且无特殊 warning，`struct align(64) {}` 与 `struct packed Foo {}` 报语法错并提示名字后置语序）；`@emit struct [packed | align(N)]* { ... }` 同步支持全部修饰符与 `padding(N)`，且 `align(N)` 与 `padding(N)` 均接受任意编译期 `usize` 常量表达式（支持 `CachePadded(T, line)` 等编译期布局模板）。
- **语义细则与诚实零填充契约**：
  - **`padding(N)`**：伪字段，占 `N` 字节，仅允许在 `packed` struct 内使用（默认 C 布局内写 `padding(N)` 编译报错）；允许出现在开头、中间、末尾及纯 padding 结构体；允许 `padding(0)`（占 0 字节，利好 `@emit struct packed` 编译期余量计算）；不进构造字面量，也不进反射 `StructType.fields`（由字段 `offset` 跳变推导）。
  - **零填充边界**：结构体字面量构造与 `global` 默认初始化保证全部 padding 字节（含显式 `padding(N)` 与 `align(N)` 尾部 padding）为零；未初始化局部 `var x: S;` 逐字段赋值不作零填充承诺。
  - **`align(N)`**：`N` 须为 2 的幂且满足 **`1 <= N <= 4096`**（超限编译报错，兼顾 4K 硬件页/DMA/128B cache line 与 Windows PE/COFF 8192B 全局符号对齐上限）；小于结构体自然/packed 对齐时编译报错（绝不静默忽略）；整体大小向上取整至 `N` 的倍数，保证数组步长下每元素满足对齐契约；对齐是类型对外契约、不穿透进内部字段。
  - **空 `struct` ZST 与零大小对齐楔子（2026-12-30 档 2 正式落地，取代过渡期 `size = 1`）**：空 `struct Empty {}` 现为 `size = 0, align = 1`，`struct Empty align(N) {}` 为 `size = 0, align = N`（与 Clang C 扩展 / Rust / Zig 一致）。明文边界：语言不做字段级 `align(N)` 语法，但零大小高对齐空结构体 `struct Align64 align(64) {}` 嵌进普通 `struct` 或 `tuple` 时，会按其对齐抬高容器对齐与后续字段偏移（只升不降的字段级对齐楔子，不破坏二选一安全边界）；嵌进 `packed` struct 时有效对齐仍被压为 1，取址由穿透对齐规则拦截。
- **穿透保证对齐安全边界（精确数学判定）**：
  - `packed` 未对齐字段完全允许正常读取、赋值与复合赋值（自动生成非对齐 load/store）。
  - 沿左值投影链从左到右维护实际保证对齐 `guaranteed_align`（起点为根变量/解引用目标类型对齐 `@align(RootType)`；字段投影 `.f` 按偏移 `off` 更新为 `off == 0 ? cur : min(cur, lowbit(off))`；数组下标 `[i]` 按元素步长更新；遇指针解引用 `.*` 重置为 `@align(PointeeType)`）。
  - 在全部 5 类指针/切片形成入口（`expr.&`、定长数组 `.ptr`、定长数组切片 `[lo..hi]`、`for (x.& in arr)`、`switch` 按址解构 `.Variant(r.&)` 含嵌套模式；`.@field(name)` 改写后走同一检查）校验 `guaranteed_align >= required_align`，不足则编译报错并提示先拷贝至局部变量。
- **唯一布局真源、LLVM IR 精确表达与 Track 2 帧路线 A 对齐兑现**：
  - `type_layout.c` 为全编译器唯一布局/偏移真源（同步收敛 `comptime.c` / `sema.c` / `sema_comptime.c` 并修复 `enum` 超 8B 对齐载荷偏移）；LLVM IR 对 `packed`、`align(N)` 或递归含定制布局成员的 `struct`/`tuple`/`enum`/`%Frame_` 发射 `<{ ... }>` + 显式 `[pad x i8]`；
  - Track 2 异步帧（路线 A，零 Runtime ABI 变动）：`frame_plan.c` 禁止 `align > 8` 局部进入 8B shadow pool；`align <= 64` 固定槽在 `%Frame_` 内静态插字节对齐；`align > 64`（最高 4096）固定槽按 64B 起步预留 `[size + align - 64 x i8]` 并在统一入口 `cev_llcg_slot_ptr` 动态对齐（跨挂起地址不变）；内部字节搬运区（`args_ll` / `CevUserMboxNode` / `await.any` staging）统一 `align 1` 搬入接收方对齐局部槽。
- **反射与 `std/json` 同步**：`std/reflect.StructType` 新增 `packed: bool`（同步接入 `sema_comptime.c` / `sema.c` 零 DOM 常量折叠与 `comptime.c`），`std/json` 在 `parse_into` 中通过编译期剪枝 `if (st.packed)` 经临时变量中转，无缝支持 `packed` struct 的 JSON 编解码。
