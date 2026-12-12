# Q24 研究备忘：import 创建的包对象与 OS 级动态加载的配合

> 状态：研究备忘（2026-10-17），供拍板用，非定稿。
> 对应 DESIGN.md §18 Q24、§6.1（包模型）、§9（owner）。

## 前置 scope 问题（先答这个，后面才有意义）

Cev 包**是否真的需要**经 OS 动态库机制在运行时加载/卸载？
若答案是"Cev 包全静态链接，动态加载只走 FFI 的 `extern`"，
则 Q24 整体降级为 FFI 章节的一个注脚，下面的讨论大部分用不上。
若答案是"包可以是一个 .dll/.so，按需加载"，则继续往下。

---

## 事实层：OS loader 的三条硬约束

### 1. 包 init 永不能跑在 DllMain 里（Windows）

DllMain 在 loader lock 下执行，MSDN "Dynamic-Link Library Best Practices"
明令禁止在其中：调 LoadLibrary(Ex)、与其它线程同步、CoInitializeEx、
CreateProcess、ExitThread 等（Raymond Chen: "Your DllMain function runs
inside the loader lock… you must be extra careful not to violate a lock
hierarchy"）。

Cev 的 import 语义是 `await foo.init()`——可异步、可阻塞 importer。
这在 DllMain 里是**双重非法**：不能阻塞等待，也不能调任何可能触发
加载的 API。

**推论**：包 init 必须延迟到 DllMain 返回之后。两条实现路：
- **lazy**：第一次 `import` 执行时，在 Cev 代码上下文里显式
  LoadLibrary/dlopen，返回成功后再跑 `await foo.init()`；
- **显式驱动**：进程启动后由 runtime 统一触发各包 init（仍在普通线程上下文）。

连带回答 Q24-① 的一半：若包的 native 依赖走**静态 import table**绑定，
加载顺序归 OS loader（Windows 按 import 表 DFS，ELF 按 DT_NEEDED 顺序），
Cev 的"init 顺序 = import 执行顺序（DFS）"管不着这条边；
只有**运行时显式加载**的边，顺序才归 Cev。设计必须写死 import 的 native
包是静态绑定还是运行时加载——混用则 init 顺序出现两套主人。

### 2. 单实例语义：Windows 和 ELF 是两个世界（Q24-②）

- **Windows**：每个 DLL 拥有自己的一份静态数据拷贝。A.dll 和 B.dll 各自
  静态链接了包 P → 进程里有**两份** P 的 global struct。§6.1 的
  "link-time 包单实例"在 DLL 边界上天然破裂，无干净解法；
  正统解法是 P 自己独立成一个 DLL，大家都动态链接它。
- **ELF（Linux）**：default-visibility 的数据符号会被 interpose——
  先加载的定义获胜，所有 .so 共享同一份，**意外地接近单实例**；
  但 hidden visibility 或静态链入 archive 的符号仍然各有一份。

**推论**：跨动态库时想保住"包单实例"，最不进泥潭的路是
**包粒度 = 动态库粒度**（一个 Cev 包 = 一个 DLL/.so），让 OS 语义替你
保证单实例。反例（多包一库 / 一包静态链入多库）在 Windows 上是死路：
两份代码段、两份 global struct，runtime 想"按包 ID 去重"都不知道
复用哪一份的函数指针。

### 3. 卸载：frame 的代码住在要被 unmap 的镜像里（Q24-③）

Q24 原文只问了"owner 死而 frame 不死，归宿？"——还有更狠的一层：
spawn frame 的**代码段本身在 DLL 里**。dlclose/FreeLibrary 之后，
即使 frame 转了 self-owner（§9 的候选方向），resume 时跳进已 unmap
的代码段 = 直接崩溃。转 self-owner 只解决了"谁负责清理"，没解决
"代码住哪"。

**候选方向（加码版）**：

- **方向一（最干净）：只 load，不 unload。** Cev 层永远不调
  FreeLibrary/dlclose；Windows 下漏一个引用计数是可接受的（进程级单例）；
  POSIX 下 dlopen 时加 `RTLD_NODELETE` 即等价语义（dlclose 变 no-op，
  见 dlopen(3)）。包对象与进程同寿 → Q24-③ 直接消失：
  owner 永不非正常消亡。
- **方向二：卸载 = 先 join 再 unmap。** 包卸载必须等待其拥有的 frame
  全部完成——在 completion 模型里这天然是一个 join 点：
  `unload` 的语义是对称的 `await foo.fini()`，fini 完成（所有被拥有的
  frame 落定）之前不得 unmap。语义自洽，代价诚实：frame 跑不完就卸不掉，
  但总比崩溃诚实。注意这与 §9"无取消语义"咬合：不能杀，只能等。
- 方向一 × 方向二可叠加：默认不卸载；显式 unload 走方向二的 join 语义。

POSIX 补充：dlopen 的 constructor 在 dlopen 返回前运行（比 DllMain 宽松，
但仍不建议做复杂事，尤其别依赖其它库 constructor 的顺序）；dlclose 的
destructor 同理。这再次指向同一结论：**包 init 必须是 Cev 侧的显式调用**，
不能映射到 constructor/DllMain。

---

## 压缩成三条待拍板

1. **init 时机**：包 init 永不在 DllMain/constructor 里跑；import 触发加载时
   先 LoadLibrary/dlopen（Cev 代码上下文），成功后再 `await foo.init()`。
   静态 import table 绑定 vs 运行时显式加载，二选一写死（混用则 init 顺序
   两套主人）。
2. **单实例**：包粒度 = 动态库粒度（一个包一个 DLL/.so），用 OS 语义保证
   跨库单实例；Windows 上这是唯一不进泥潭的路。
3. **卸载**：默认不卸载（RTLD_NODELETE / 永不 FreeLibrary）；若支持显式卸载，
   语义为 `await foo.fini()` 先 join 所有被拥有的 frame 再 unmap——unload 是
   completion，不是同步调用。

## 诚实限定

- 以上 OS 语义为公开文档事实（MSDN DllMain 最佳实践、dlopen(3)、ELF 符号
  interposition）；设计推论部分标了"推论"，不是 OS 的原话。
- 第 0 条 scope 问题（Cev 包是否真的需要动态加载）未答——若全静态链接，
  本备忘大部分作废，只剩"FFI 的 extern 走 LoadLibrary 时 init 约束"一条注脚。
- 线程模型（包 init 跑在哪个线程、loader lock 与 Cev scheduler 的交互）
  尚未展开，留给 §10/§6 联动时再定。
