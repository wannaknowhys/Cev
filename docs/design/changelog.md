> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 覆盖原节号：`§19`

# Cev 设计修订记录（Changelog）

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
      多 dll 静态链接单实例语义、动态加载 scope 第 0 问（见 [`../decisions/Q24-memo.md`](../decisions/Q24-memo.md)）。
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
- 2026-12-27（续2）：文档体系整理——将单体 `DESIGN.md` 拆分为根目录总览导航枢纽 + `docs/design/` 专题分章（保留 `§0–§19` 节号映射以兼容既有源码与测试引用），将 `docs/debugging-design.md` 归位至 `docs/design/debugging.md`，新增面向公开仓库的根目录 `AGENTS.md`，删除 3 份已全部完结的早期实施计划，并将 `TODO.md` 中 4 项已完成条目原文归档至 `DONE.md`。
- 2026-12-27（续3）：拍板并全链路落地 `§13.5` 与 `§5` 修订（Chain A Step 1）：确立 `()` 直接等价于 `void`（0 字节 unit，档 1 放行值/局部/参数/返回/元组元素，明文钉死 `u.&` 与 `.* void` 解引用红线）、一等匿名元组（`()`/`(T,)`/`(T0, T1, ...)`、`.0` 与 `t.0.1`、递归嵌套解构、逐元素 `==`/`!=`、`[...]`/`(...)` 严格分家、Route A 逃逸与 C ABI/niche 边界）、`await.all` 统一返回元组（全 `void` 返回 `(void, void, ...)` 不折叠，同步迁移既有 13 处测试/示例，动态同构 `N` 收集归未来动态任务组），以及类型级 `@size(T)`/`@align(T)` 与 `expr.@align`；顺带修复 IEEE 754 浮点 `!=` 发射 `fcmp une` 与 Windows `cevc` 默认栈 8 MiB 对齐。
- 2026-12-28：拍板并落地 `§10` 包局部静态错误 `handler`（终局 A，正式取代早期 Phase 1 动态调用链搜索与隐式远程 Retry）：新增顶层上下文关键字声明 `handler (e: E_in) E_out { ... }`（静态错误转换）与 `handler (E_in) trap;` / `handler (e: E_in) trap { ... }`（全四档硬出口），严格单跳、严格本包私有（禁 `pub handler`）、同包对同一 `E_in` 禁转换与 `trap` 共存、体强制 `sync` 且 infallible、0 运行时开销且全支持 `--freestanding`；同时将 Q8 历史尾巴与 `package-handler` 专项整体封顶。
- 2026-12-28（续）：落地 Step 2A 前置编译器两件套——① 放行单向零成本隐式转换 `str` → `[] const u8`（严禁反向 `[] const u8` → `str` 与 `str` → `[] u8`），并同步精简 `std/log` 15 处显式转换；② 升级 `sema_escape.c` Route A 为壳/内容分离的 2-bit 过程间摘要（`DIRECT` vs `DEREF`），放行堆支撑 `buf.as_str(b.&)` 与 `vec.get(v.&, i)` 等指针接收者视图返回，同时精准拦截栈支撑 `Buf`、壳字段取址 `b.*.len.&` 与内嵌数组切片逃逸。
- 2026-12-28（续2）：落地 Chain A Step 2A 纯 `sync` 零 OS 依赖标准库地基（全量支持 `--freestanding`）——`std/mem.TrapAllocator`（仅 OOM 全四档 `.@unwrap()` trap、透传 `InvalidAlign`）、`std/str`（词法检索/行迭代/严格整数浮点解析/RFC 3629 UTF-8 校验）、`std/buf`（`Buf` 显式分配器动态字节缓冲，`new`/`with_capacity`/`deinit`/`push`/`as_slice`/`as_str`）、`std/fmt`（类型化 `append_*` 无模板格式化地基，含浮点定点/科学计数/特殊值），以及 `std/path`（POSIX/Windows 双套纯词法路径规范化、`join` 遇绝对第二参替换、`relative`、`SEP`/`LIST_SEP` 宿主常量与包内 `handler (mem.AllocError) PathError` 收敛）。
- 2026-12-28（续3）：落地 Chain A Step 2B（`std/stdio` UTF-8 闭环 + `std/os` + `std/pipe` + `std/path` 返回 `Buf` 统一）——① 除 `std/fmt.append_*` 构建器外，全标准库返回变长字符串统一改为传 `alloc: mem.Allocator` 返回 `buf.Buf ! Err`（同步精简 `std/path` 去掉 `out` 入参）；② `std/stdio` 在 Windows 交互 TTY 透明走 `WriteConsoleW`/`ReadConsoleW`（不改全局代码页、不污染父终端、兼容 `-nostdlib`，并覆盖 `@println`），新增 `*_is_tty()` 与 `stdin_node()`/`stdout_node()`/`stderr_node()`；③ 新增 `std/os`（`args`/`free_args` Windows 走 `GetCommandLineW` 纯 C11 解析零 `shell32.dll`、POSIX 走 `@main(argc, argv)`；`cwd`/`set_cwd`/`pid`/`exit` 立即退出/`abort`；环境变量 `env`/`free_env`/`env_get`/`set_env`/`unset_env` 由包级 `reentrant` 服务帧串行化）；④ 新增 `std/pipe`（唯一句柄 `pipe.Node = reentrant(Cmd) Reply ! io.IoError`，两阶段 `build`/`run`/`close`，单接力棒支持纯 Push、纯 Pull 及运行中 `.Pause`/`.Resume` 原地 Push↔Pull 切换与定向防死锁 `.Quit` 双向传播，结束后收齐全部子帧 CQE 回到 caller）。
- 2026-12-28（续4）：落地 Chain A Step 2C（`std/fs` 扩展 + `fs.file_node` + `io.IoError.OutOfMemory`）——① `std/io.IoError` 新增正式变体 `.OutOfMemory`（同步清除 `std/pipe` 中的 `.Other(12)` 魔数，并映射 OS `ENOMEM`/`ERROR_OUTOFMEMORY`）；② `std/fs` 补齐 `FileKind`/`Stat`、`stat`/`lstat`、fail-closed `exists -> bool ! IoError`、`truncate`、`read_file(alloc, path) -> buf.Buf ! IoError`、`write_file`、`mkdir`/`mkdir_all`、`remove_file`/`remove_dir`/`remove_dir_all`（`lstat` 不跟随符号链接）、`rename`、`read_dir`/`free_dir`，以及 DIO 优先 `copy_file`（4096B 对齐 64 KiB 页分配缓冲 + 尾块零填充对齐写后 `truncate` 精确截断，仅在底层文件系统拒绝 Direct I/O 时回退普通缓冲）；③ 新增四象限 `fs.file_node(f: .* File, chunk_size: usize) pipe.Node`，打通真实文件与 `std/pipe` 的双向 Push/Pull 流式管线。
- 2026-12-28（续5）：拍板并落地 Chain A Step 3A（`§13.6` 纯前端展开自适应 `inline fn` + Step 2A 短叶子迁移）——新增 `inline` 关键字（禁与 `sync`/`extern`/`reentrant`/`await` 混用、禁无体声明与特殊入口、禁取函数指针、禁 `inline->inline` 递归循环、禁直接 `spawn`/`await.all`/`await.any`/`@offload`）；在 CFG-MIR 降级层（`mir_lower.c`）原地卫生展开（严格左到右单次实参求值、`return`/`defer`/`errdefer`/`!`/具名标签隔离、异步挂起点直接融合至调用方 Frame、零独立 LLVM IR 符号发射）；Pass 3a/3b 实现传递 `inline_is_async` 自适应分流（纯同步内联函数全支持 `sync fn`/`handler`/`on_exit`/`--freestanding`，`spawn` 纯度沿内联边穿透校验）；并将 `std/str`、`std/buf`、`std/fmt`、`std/path` 的短叶子与平台转发封装迁移为 `pub inline fn` 验证零符号与 freestanding 零回退。
- 2026-12-28（续6）：拍板并落地 Chain A Step 3B（`§13.7` 只读静态反射 `std/reflect.TypeNode` + 布局精确 CFG-MIR 同步 `@comptime` 解释器与 `std/mem.comptime_alloc`）——确立「类型不进运行时，类型的描述进运行时」护栏与 3B/3C `ComptimeVal` 解耦架构；新增 `std/reflect`（15 变体 `TypeNode` 全覆盖含 `Tuple` 与独立 `Reentrant`，透明 `typedef`，字段全量列出，`@type(T)`/`@type_of(x)` 自动加载并按规范类型去重成 `.rodata` 图，支持递归 `struct` 与跨 `@comptime`/运行期指针身份一致）；新增 `compiler/core/comptime.{h,c}` 布局精确字节+重定位 MIR 同步解释器（支持全套 `std/buf`/`std/fmt`/`std/path`/`std/str`/`std/reflect` 双执行逐字节一致、固定 1M 步 / 128 深度 / 16 MiB 预算、全档位安全检查、纯度与只读物化护栏、仅 comptime 私有函数零运行期代码 DCE、全支持 `--freestanding`）；顺带将 Sema Pass 1b 拆为两阶段（先全包解析显式全局类型，再按依赖逆包序校验全局初始化器）以支持跨包 `global const` 常量初始化。
- 2026-12-28（续7）：确定 Step 3C 整体架构定调（`comptime` 为编译期函数/块入口而非 C++ `<T>` 模板、固定字段容器走 `comptime fn` + `@emit struct`、多维矩阵回归原生 `[M][N] T` 与动态数组描述符、严格局部显式绑定禁隐式顶层注入）并落地 Chain A Step 3C-1（`§13.8` 现代区间/切片 `for` 循环）——新增 `for`、`in` 与 `..=` 词法/语法，支持 `for (x in seq)`、`for (i, x in seq)`、`for (x.& in seq)`、`for (i, x.& in seq)`、`_` 忽略、`label: for`、`break`/`continue` 及迭代内 `defer`；覆盖 `[N] T`、`[] T`/`[] const T`、`str` 与整数区间 `lo..hi` / `lo..=hi`（`..=` 经 `cur == end` 出口检查防 `T::MAX` 溢出回绕）；`x.&` 放行只读序列并自动推导 `.* const T`/`.* const u8`，禁止对临时右值数组或整数区间使用 `x.&`，并接入 Route A 逃逸污点追踪；纯前端 + CFG-MIR 降级，全通 `fn`（含 `await`）、`sync fn`、`inline fn`、`@comptime` 与 `--freestanding`。
- 2026-12-28（续8）：拍板并落地 Chain A Step 3C-2（`§13.9` `comptime fn` + `@emit struct` / `@emit enum` 固定字段类型合成 + `[N] T` 编译期长度 + `@compile_error`）——新增 `comptime` 关键字与严格限编译期语境的内置类型 `type`（复合类型与一切运行期位置一律拦截，守死「类型不进运行时」）；支持 `[pub] comptime fn Name(T: type, cap: usize) type` 及标量返回 `comptime fn`，体内支持定义点包卫生求值、`const`/`var`/`if`/`switch`/`while`/`for` 区间/溢出检查算术、`@size`/`@align`、辅助 `@emit struct`（如 `Map` 内部 `Slot`）与 `@emit struct`/`@emit enum` 纯数据布局（零成员方法/零 OOP）；以 `(定义处 comptime fn ID, 规范实参列表)` 为 3 态去重缓存键（跨包天然同一名义类型、壳体预注册原生支持递归指针容器 `Node(T)`、按值自递归与无壳互调环精准报错、零运行期 LLVM IR 函数符号）；同时支持 `typedef` 命名构造与直接内联构造 `Vec(u32){ ... }` / `Either(i32, str).Left(42)`、放开 `[N] T` 编译期 `usize` 常量与按需 3 态防环 `global const` 解析，并新增立即中断编译的 `@compile_error("msg")`（全支持 `--freestanding` 与 `std/reflect` 规范身份）。
- 2026-12-28（续9）：全仓统一静态反射入口命名（对称「类型前缀、表达式后缀」并彻底分开运行期描述与编译期类型）——将 `@type(T)` 迁为 `@type_node(T)`、将 `@type_of(expr)` 迁为后缀 `expr.@type_node`，与 `@size(T)`/`expr.@size`、`@align(T)`/`expr.@align` 对称，为 Step 3C-3 编译期类型提取后缀 `expr.@type` 扫清命名边界。
- 2026-12-29：拍板并落地 Chain A Step 3C-3（`§13.10` 实变量优先多态 `inline fn` + `comptime` 形参 + `args...` 异构元组包 + `.@type`/`.@field` + 编译期 `if`/`switch`/`for` 死分支剪除与静态展开 + `std/vec`）——严格限定多态形参/返回推导/元组包仅限 `inline fn`（零独立 LLVM IR 符号、保持 `sync`/`async` 自适应与 `--freestanding` 兼容）；落地严格编译期 `expr.@type` 与强制显式解引用的 `expr.@field(name)`（原地改写为 `EXPR_POSTFIX_FIELD`，左值可变性/Route A 逃逸与普通字段同构）；实现编译期 `if`/`switch (x.@type_node.*)` 死分支剪除与反射切片/异构元组 `for` 静态展开（验证零 `@cev_tn_`、零运行期 `switch` 的递归结构体序列化器，并保留运行期 DOM 反射兼容）；新增 100% `--freestanding` 与 `@comptime` 兼容的 `std/vec` 包（`Vec(T)`、`VecError { Empty }`、`pop -> T ! VecError`、`get_ptr -> ?.* T`）。
- 2026-12-29（续）：落地 Step 3C-3b（`comptime` 可调用函数符号 + `reentrant fn` 单态化 + `std/pipe` 编译期模板壳子 + `std/pipe`/`std/stdio`/`std/fs` 现代化清理 + 纯 Cev 全双工范式示例 `examples/duplex_actor.cev`）——① `comptime` 形参新增可调用函数符号支持（`CTV_FN`，接受 `inline fn`/`sync fn`/`fn`/`extern` 与透传，零间接调用且禁运行期值泄漏），并放开 `reentrant fn` 调用点单态化（复用 3C-3 特化缓存，保留普通 `fn`/`sync fn`/`extern fn` 全静态类型与 `args...` 仅限 `inline fn`）；② `std/pipe` 新增 `source(read_fn, state, comptime buf_size)`（`buf_size == 0` 零 scratch 纯 Pull）、`tap(observe_fn, state)`、`transform(xform_fn, state, comptime buf_size)`、`drain(write_fn, flush_fn, state)` + `noop_flush`，支持 `Void`/指针/值三态编译期状态分派，将 `buf_drain`、`null_drain`、`std/stdio` 全部 `*_node()` 及 `examples/pipe_wc.cev` 迁至模板，保留 `slice_source`（零拷贝任意 `chunk_size`）、`fs.file_node`、`buffered_filter`/`limit_filter`/`tee_drain` 为显式 `reentrant fn`；③ 清除 `std/pipe`/`std/stdio`/`std/fs` 全部 11 分支手抄 `IoError` `switch`（改用 `else (err):` 与 `inline fn` + `!`），同步迁短转发为 `inline fn`、合适 `while` 为 `for`；④ 新增纯 Cev 零 C 依赖全双工范式示例 `examples/duplex_actor.cev`（双 `reentrant` Owner Actor + 两条反向 `std/pipe` + 事件驱动 `.Kick`）并接入 CI。
- 2026-12-29（续2）：落地 Chain A Step 3C-4（`§13.11` 零宏编译期正交补齐——`comptime fn` `TypeNode` 反射 + 编译期 `[N] T` 数组与依赖形参签名 + 元组 `.len` / `tup[ct_idx]`）——① 将 `resolve_reflect_types` 前移至 Pass 0a 后，放行 `comptime fn` 参数/局部/返回使用 `.* const reflect.TypeNode` 及体内全 15 变体 `switch (tn.*)`、`for` 遍历 `st.fields`/`en.variants`/`tt.elems`/`ft.params` 与类型身份判等；② `comptime fn` 与 `comptime` 形参新增定长数组 `[N] T`（含嵌套 `[M][N] T`、65,536 元素上限、局部动态编译期长数组零初始化、多维下标读写/复合赋值、按值深拷贝隔离、依赖前序形参的返回/参数数组类型如 `[n][n] usize` 与 `.rodata` 物化，严禁 `[N] type`）；③ 新增元组 `.len`（`()` 为 `0`）与编译期下标 `tup[ct_idx]`（原地改写为 `EXPR_POSTFIX_TUPLE_INDEX` 保留左值与 Route A），并放开纯地方表达式定长数组 `.len` 折叠；④ 通过递归结构体时间戳抽取（`collect_stamps -> [3] Stamp`）、原生 `[M][N] f64` 矩阵链 $O(k^3)$ 编译期 DP 最优括号化（双方向代价验证 + 维度不匹配 `@compile_error`）及 `--freestanding` LUT 基准验收，均实现零 `@cev_tn_` 与零编译期/模板符号；暂缓 `comptime (inst)`、`@emit` AST 片段准引用与 `[..] T`。
- 2026-12-29（续3）：落地 Chain A Step 3D-1（编译期 `str` 字节下标/切片 + FFI `extern sync fn` C 可变参数调用）——① 砍掉同型变参切片糖 `...T` 并在 `TODO.md` 新增「按需评估（暂缓语法糖）」区、`AGENTS.md` 同步语法糖克制规范；② `sema_comptime.c` 与 `sema.c` 补齐 `CTV_STR` 逐字节下标 `s[i] -> u8` 与切片 `s[lo..hi] -> str`（越界与 `lo > hi` 编译报错，展开体中原地折叠为 `.rodata` 字面量）；③ 放行 bodyless `extern sync fn` 尾部 `...`（须至少 1 个固定形参、禁 `extern await fn`/函数体/函数指针、按 C11 默认实参提升 `bool`/`i8`/`i16`→`i32`、`u8`/`u16`→`u32`、`f32`→`f64`、LLVM IR 发射变参 `declare`/`call (..., ...)`）。
- 2026-12-29（续4）：落地 Chain A Step 3D-2（`std/reflect.Node` + 纯 Cev `std/fmt.format` + 零 DOM / 动态双轨 `std/json`）——① 补齐两处极小前端打磨：`sema.c` 追踪最外层多态调用方包 ID 使 `.@field` 放行调用方本包私有 `struct`（同时保持第三方包私有 `struct` 拦截），`sema_comptime.c` 放行 `comptime fn` 内 `_ = expr;` 显式丢弃；② `std/reflect` 新增统一动态值树 `Node`（`Null`/`Bool`/`Int`/`Uint`/`Float`/`Str`/`Bytes`/`Array`/`Object([] NodeField)`）及 `node_get` / `node_get_mut` / `deinit_node`；③ `std/fmt` 新增 `append_hex_u64_padded` / `append_f64_fixed` 与纯 Cev `comptime fn` 编译期校验变参格式化 `format` / `append_format`（`{}`/`{:x}`/`{:X}`/`{:0Wx}`/`{:0WX}`/`{:.Nf}`/`{{`/`}}`，零 `@cev_tn_`、零运行期解析）；④ 新增 `std/json`（`write`/`write_pretty`/`stringify`/`stringify_pretty`、`parse`/`parse_strict`/`parse_node`、`ParseOptions` + `STRICT`/`LENIENT`、`JsonError` 字节偏移载荷、`NaN`/`Inf` 报 `.NonFiniteFloat`、严格 RFC 8259 数字/UTF-8/`\uXXXX` 代理对校验），全通零 `@cev_tn_` 静态编解码、动态 `Node` 往返、`@comptime` 解析进 `.rodata` 与 `--freestanding`。
- 2026-12-29（续5）：落地 `poly-inline-diagnostics` 与 `pattern-tuple` Step 2（Maranget 模式矩阵）——① 多态 `inline fn` 诊断补齐实例调用栈 `extra_notes`（超 6 层自动折叠中间帧）与 `STY_ERROR` 毒值类型抑制级联 `undeclared identifier` 假错；② 新增 `compiler/core/sema_pattern.{h,c}` 实现 Maranget usefulness 矩阵与整数区间端点切分，在 `parser`/`sema`/`sema_escape`/`mir_lower` 全链路落地嵌套 `enum`/`T ! E`/`?T`/元组/`bool`/`()` 模式、带载荷一致绑定 or-pattern、编译期 `const` `case`、整数/字符区间（`..`/`..=`/开放区间）全值域穷尽与具体反例见证诊断；明文红线：禁运行期变量 `case`、禁 `guard`、不放宽穷尽性。
- 2026-12-29（续6）：修订 `§13.6` 放开 `inline fn` 直接用于 `spawn` / `await.all` / `await.any` / `@offload`（保留禁函数指针与禁 `inline -> inline` 递归）——Sema 新增 `get_or_create_inline_thunk` 按需为具象 `inline fn`（含多态特化与跨包 `pub inline fn`）合成并缓存内部单 Frame 异步 thunk，使 `inline` 不再泄漏为调用侧并发壁垒；`sema_callgraph` 排除 `is_inline_thunk` 充当无 `main` 库的非 `@offload` 根与未使用私函数告警，Route A 逃逸、`spawn` 禁 `Result` 与 `@mode_require(offload)` 校验继续全量生效。
- 2026-12-29（续7）：完成全标准库（`std/mem`/`cpu`/`time`/`str`/`path`/`fmt`/`io`/`vec`/`json`/`os`/`fs`/`log`）、`examples/` 与 `tests/bench/bench_runtime.cev` 现代化重构（短热路径与薄转发全面 `inline fn`、计数 `while` 改 `for`、`if` 链改 `switch`），并新增 `@memset(dst, val, len)` 内建（含 `len == 0` guard 降级至 `@llvm.memset.p0.i64` 与 `@comptime` `vm_set_bytes` 支持）及 `std/mem.set` / `std/mem.zero` 全 `pub inline fn` 封装（明确 `zero` 不提供安全擦除保证）。
- 2026-12-29（续8）：发布 `v0.1.0-alpha.6`（`fa369b6`，新增 `linux-tsan` CI job 与 3 层 `CevRtConfig` 路线登记，配套 `eb9e787` 补齐 `io_uring` SQ→CQ TSan happens-before 桥接与 runner `-q`、`bd7ae7c` 修复测试竞态）；新增 `Nightly Fuzz & Weekly Soak` 工作流（`7a3df77`，每日 ASan+UBSan 变异 fuzz + 每周并发 soak，并隔离 emergency-exit TSan 线程泄漏）；并用 Maranget 嵌套/元组/or 模式扁平化 `std/` 与 `examples/` 嵌套 `switch`（`11ab929`）。
- 2026-12-29（续9）：消除 `sema.c` 中 8 处内建 `coerce_expr` 失败后的重复二次诊断（`673ab1d`，对齐全仓其余 81 处调用与 `coerce_expr` 契约注释、补齐 `@__io_submit` arg 3 `got` 文案并更新/新增 `sema/fail` 329–331 回归），同步清理 3 段不可达的死 `@comptime` 分支（`672c860`）。
- 2026-12-30：批量收敛 22 处 `std/` 与 `examples/` 薄壳 `sync fn` 为 `inline fn` 并去除冗余 `sync` 标注（`85869a8`）；为 `tests/run_e2e_tests.py` 新增 `--only` 与 `--filter` 过滤参数（`b26bae7`）；在 sema 层落地终结控制流后 `warning: unreachable statement` 警告（`be1130c`，豁免 `comptime` 剪枝、`poly inline` 实例化体与带标签块出口）；补齐 e2e `14`/`15`/`19`/`23`/`27` 双段头注释（`5e92ab6`）。
- 2026-12-30（续）：根治首晚 nightly ASan+UBSan fuzz 捕获的空指针崩溃 `crash_rc43_C_span_533`（`mir_lower.c:686`）并完成投机探针状态回滚三连修与重构——`7cb6d5a` 阻止投机探针（`cev_sema_ct_try_eval_expr` 等）在回滚诊断后向 `ct_cache`/`global_ct_state` 写入 FAILED 墓碑（回归 332）；`9671fd0` 同步保护 `poly_specs` 失败缓存（回归 333）；`6e7e73d` 补齐 `try_eval` 与 `.len` 投机回滚对 `poly_noted_diag_end` 水位线的恢复以防丢失 `note: in instantiation of`（回归 334）；`09abf8b` 抽离 `SemaDiagCheckpoint` 将三处投机探针的诊断伴随状态与深度收口至单一 helper。
- 2026-12-30（续2）：彻查并确认间接异步调用 2048B frame 兜底分支已完全不可达——全仓 frame 分配点、`%CevAsyncFnDesc` 描述符生成与 runtime `CEV_SLAB_OVERSIZE` 路径均已闭环；移除 `codegen_ll_inst.c`（`spawn`）与 `codegen_ll_async.c`（`await.all`/`await.any`）中 6 处死 `2048` 兜底分支并令 `fsz` 改为无默认初始值的编译期必赋值形状；扩展 `tests/e2e/lang/43_indirect_async_large_frame.cev` 补齐间接 `await.any`、2048B slab/oversize 边界两侧（1936B vs 2096B）及 `>32B` 参数拼接（`total = fsz + abytes`）回归并在 ASan 下全绿。
