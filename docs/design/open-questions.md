> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 覆盖原节号：`§18` ｜ 决策备忘：[`docs/decisions/`](../decisions/)

# Cev 待澄清问题（Open Questions）

---

## 18. 待澄清的问题（Open Questions）

回答后我会把结论写回对应章节，并在这里标记已解决。

- [x] **Q1 名字**（2026-12-12 拍板）：正式定名 **Cev**（扩展名 `.cev`），取代原暂定名「Jav」，评估见 §0。
- [x] **Q2 目标平台**（现状已定型，2026-12-31 文档同步）：Linux io_uring + Windows IOCP 双原生完成路径，macOS arm64 / Alpine musl 进 CI；kqueue/readiness 适配与裸机嵌入式未做，属后续平台扩展。原问：首要目标是 Linux（io_uring）吗？Windows IOCP / macOS kqueue
      进不进首版？裸机 / 嵌入式在不在 scope 里？
- [x] **Q3 `await` / `await.all` / `await.any` 语义**（2026-12-22 最终定型，砍掉 `start` 关键字；2026-12-27 修订 `await.all` 返回形态）：
      `await.any` = 首个完成胜出（原样返回 `T ! E`，输家由自持有 `any-frame` 静默吸收，详见 Q13）；`await.all` = 并发等待全部完成。2026-12-22 早期版曾按同构返回 `[N]T`、异构走路线 A 解构分裂；**2026-12-27 拍板废止同构/异构分裂**，`await.all(...)` 统一返回一等匿名元组 `(T0, T1, ...)`（全 `void` 返回 `(void, void, ...)` 不折叠，动态数量同构并发收集归后续动态任务组，详见 §5 与 §13.5）。
- [x] **Q4 取消与 owner**（2026-10-07 已定一半）：**无取消语义**；唯一能停的是
      `stream.stop()`。owner 身份已定（2026-10-17）：普通 frame owner = caller，
      上溯至 main（根，自持有）；spawn frame 二选一（包对象持有 / 自持有）。
      剩余：owner 非正常消亡（包卸载）时名下 frame 的归宿——见 Q24；
      detach 瞬间的 ownership 转移规则待拍板（倾向 detach = 转 self-owner）。
- [x] **Q5 Frame 内存**（2026-10-07 已定）：每次 `await` 在**堆上新建 frame**，
      frame 即栈帧；worker thread 栈只是临时"大 register file"（scratch）。
      剩余：分配器策略（per-module arena？全局堆？frame 池化？）对性能的影响评估。
- [x] **Q6 调度器**（v1 基线定型、余项后置，2026-12-31 文档同步）：单 `CevRt` 实例全局 MPMC SQ/CQ + worker 池，auto 逻辑核数 + 两级 blocking pool 已落地；两级队列、亲和性/绑核、§15 控制旋钮仍未定案，后续按实测推进。原问：每个 module 自带 scheduler，还是全局 work-stealing 线程池？
      用户能否自定义调度策略（比如 affinity）？§15 要求的"控制旋钮"
      具体是哪些？（2026-12-20 基线补充见 §11.1：首版单 `CevRt` 实例一对原子 MPMC SQ/CQ 环；未来两级队列位置偏好按 `Caller SQE flags > 目标资源/实例亲和 > Runtime 默认局域优先` 叠落，且 `Local SQ -> Global SQ` 单向批量上溢、`Global SQ -> Local SQ` 空时回填。）
- [x] **Q7 类型系统**（2026-12-28 定调泛型/元编程；2026-12-30 `struct` 显式布局控制定案并落地，本项闭环）：不做宏、不做 C++ `<T>` 模板语法，走 `§13.6` 纯前端展开 `inline fn` + `§13.7–§13.11` 只读 `TypeNode` / MIR `@comptime` / 局部显式绑定与 `comptime fn` 类型合成，拒绝隐式顶层声明注入；`struct` 默认兼容 C 布局，显式布局控制落为二选一 `packed` + `padding(N)` + 类型级 `align(N)`（`1..=4096`，只升不降，可正交组合，穿透保证对齐安全边界，详见 `§13.12`）。
- [x] **Q8 错误语法（2026-12-22 扁平 `T ! E` + `CevCqe` 落地；2026-12-28 拍板包局部静态 `handler` 终局 A 并正式废止 Phase 1 动态搜索）**：`T ! E` 单层扁平 tagged union（`tag == 0` = `.Ok`，`tag == 1+k` = `E` 变体，零 `.Err` 包装）、`switch` + `else (e):`、后缀 `expr!`、`errdefer`、must-use（含 `spawn`/`await.all`）以及**包局部静态 `handler`（`E_in -> E_out` 静态转换 + `trap` 硬出口，严格本包私有、单跳、纯 `sync`、零动态链）**已全部定案收口；`main()` 保持仅允许 OS 返回 `void` / `i32`；补救/重试与 caller 策略注入改归显式策略对象（如 `Allocator` 包装器 / `reentrant` 服务），不再引入隐式动态 handler 搜索链（详见 §10 与 §13.3）。以下保留早期 Phase 1 历史讨论记录备查：`x = await foo()` 失败时具体怎么写？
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
- [x] **Q9 Module 间通信**（现状已定型，2026-12-31 文档同步）：mailbox/reentrant 为主通道，指针/切片借用共享内存允许，靠 Route A 逃逸检查 + 所有权契约（noncopyable-linear 落地后加强），不用 mutex 做默认同步。原问：只有 mailbox 吗？是否允许共享内存？
      如果允许，同步原语是什么（还是坚持"事件+资源"，不用 mutex）？
- [x] **Q10 内存回收**（现状已定型，2026-12-31 文档同步）：无 GC，确定性 owner + arena 粗回收 + 显式 deinit；线性资源由 must_consume 设计收口（见 TODO move 条目）。原问：有没有 GC（哪怕只在 dynamic world）？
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
- [x] **Q26 Pipe 接口与 start 写法**（现状已定型，2026-12-31 文档同步）：`std/pipe` 统一 `pipe.Node = reentrant(Cmd) Reply ! io.IoError` Push/Pull 双向背压协议已落地，source/tap/transform/drain 模板 + duplex_actor 范式；膨胀型 codec 模板与 `stream.stop()` 在 TODO 登记。原问：（2026-11-18 名字已拍板：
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
- [x] **Q27 Pipe 的驱动与持有**（现状已定型，2026-12-31 文档同步）：组件即 reentrant frame、pipe 为接线+持有+等完成，`pipe.build` 级联退出已落地；io 单向句柄（SourceHandle/DrainHandle）与 pipe.Node 的协调、raw handle 边界另行推进；组件 ownership 显式转移见 Q16 与 TODO move 条目。原问：（2026-11-18 已定 pipe 无 loop、纯事件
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
- [x] **Q29 可重入 frame 的语法形态（QE 模型，方案 A）**（软件 QE 已落地，2026-12-27 reentrant fn + std 服务层；硬件直通 QE 子项 ⑥–⑨——io_uring SQE/CQE 直通、NVMe、RDMA QP——仍开放，2026-12-31 文档同步）：（2026-11-18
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
