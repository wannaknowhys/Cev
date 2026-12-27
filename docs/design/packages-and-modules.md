> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 覆盖原节号：`§6`（`§6.1`）

# Cev 包模型与模块边界规格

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
