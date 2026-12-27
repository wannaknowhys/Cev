> 返回总览：[`DESIGN.md`](../../DESIGN.md) ｜ 专题设计稿（未实现）

# Cev 调试与可观测性设计

状态：设计稿，未实现。本文记录的是方向与取舍，不是已落地的功能；标注「待定 / 开放」处尚无结论。
日期：2026-12-22
读者：不了解此前讨论上下文的贡献者。本文自解释，所需背景在 §1 给出。

---

## 1. 背景：为什么 Cev 的调试不能照搬 C

Cev 是 completion-oriented 语言：普通 `fn` 默认异步，编译为堆上的 frame 状态机
（`@cev_fn_<name>_step(ptr %w, ptr %frame)`，按 `frame->ip` 分发）；函数提交 SQE 后挂起，
收到 CQE 后在任意 worker 线程上 resume；`spawn` 是 detached 的，无调用方等待；
`sync fn` 是显式同步契约，不拆分，走寄存器调用。

这带来三个与 C 不同的调试前提：

1. **没有调用栈。** 挂起时 OS 栈帧已消失（musttail 跳走），因果链存在于堆上的 frame 图：
   `CevFrameHdr`（64 字节，`runtime/cev_rt.h`）含 `step_fn`、`parent`、`next_ready`、
   `ip`、`size_class`、`flags`、`parent_slot`、`inbox`。`parent` 链 + 每层 `ip`
   就是虚拟栈的全部原料。
2. **小 dump 几乎无信息。** Windows minidump / Linux 小 core 只存线程栈、寄存器、模块表，
   不存堆。C 程序的因果链在栈上，所以够用；Cev 的因果链在堆上的 frame 图里，
   原生小 dump 看不见。完整 core dump 能看见，但体积大且需要工具自己解析 frame 图。
3. **当前零调试设施。** 编译器不产 DWARF/PDB 调试信息，不对接任何 sanitizer；
   崩溃时只有原生栈与符号名。

结论先行：**原生工具链负责代码级断点与 sanitizer 对接；语言级可观测性
（虚拟栈、逻辑 dump、frame 检查）必须自建，但 frame 模型使这件事比栈式语言更容易，
因为 frame 本来就是结构化堆对象。**

## 2. 总体分层

| 层 | 内容 | 归谁 |
|---|---|---|
| L1 原生断点 | 代码断点、数据断点、条件断点（进程级停住） | gdb / lldb / WinDbg 现成可用，step 函数是普通机器码 |
| L2 虚拟栈与逻辑 dump | frame 图遍历、ip→源码行、slot→变量、等待状态 | 自建：编译器产映射表 + 平台无关读取工具 |
| L3 调试器/IDE 集成 | 在 gdb/lldb/WinDbg/VS Code 里呈现虚拟线程 | 薄封装：各调试器扩展 + DAP adapter |
| L4 Sanitizer | ASan / TSan 对接，UBSan 大半语言内建 | LLVM pass 对接为主，frame 内部越界靠语言层检查 |

顺序：L2 先行（核心资产），L3 按需，L4 在 std 真实 IO 落地后。
理由：L3 的每份扩展只是「从目标进程内存读 frame 图，调用 L2 的格式化逻辑显示」的胶水，
L2 不存在时写扩展等于把核心逻辑复制三份。

## 3. L2：虚拟栈与逻辑 dump

### 3.1 编译器产出：调试映射表

编译器在 Debug / ReleaseSafe 构建时额外产出一份映射表（私有格式优先，见 §3.4），至少含：

- 每个 Track 2 函数：`step_fn` 地址/符号 → 函数名、源码文件；
  每个 `ip` 状态 → 源码行（挂起点与 resume 点分别标注）；
- 每个 frame slot：偏移 → 变量名、类型、作用域起止 ip 区间
  （slot 复用/池压缩后同一偏移在不同 ip 区间是不同变量，映射必须带区间）；
- Track 1 / `sync fn` 函数：普通行表即可，它们有真实栈帧。

待定：映射表是内嵌二进制的只读段、独立文件（类似 .pdb / .dSYM 分发），还是两者可选。
倾向：独立文件 + 二进制内嵌构建 ID 校验配对，避免 Release 二进制体积膨胀；
但单文件分发场景内嵌更省事。开放。

### 3.2 运行时：逻辑 dump

runtime 提供遍历全部活跃 frame 的能力，触发点（待定，可多选）：

- 崩溃/紧急退出时自动输出（注意：信号上下文只能做异步信号安全操作，
  遍历 frame 图不安全；现实做法是紧急退出路径在收拢 worker 后由正常线程输出，
  或只写原始 frame 图快照、事后离线解析。开放，需与紧急退出设计对齐）；
- 用户代码显式调用（如 `@debug_dump()` 内建，仅 Debug 构建有效）；
- 外部工具 attach 读取（调试器扩展走这条）。

每个 frame 输出：函数名、当前 ip 对应源码行、parent 链（虚拟栈）、
等待状态（等 CQE / 等邮箱 / 就绪 / 运行中）、所在 worker（如适用）。
`spawn` 的 frame 无 parent，靠 §4 的 debug 字段补来源。

先例：Erlang 的 `erlang:process_info` / crash dump 就是这条路——
进程是结构化对象，dump 是逻辑的而非内存镜像的。

### 3.3 虚拟栈呈现

虚拟栈 = 沿 `parent` 链向上，每层用 ip 查映射表得源码行，用 slot 映射解码变量。
与原生 backtrace 的等价物，但有两点不同，呈现时必须明说：

- 挂起中的 frame 不在任何线程上执行，「当前行」是 resume 点而非执行点；
- `await.all` 的子 frame 是并列的多个虚拟栈，不是单链；
  `await.any` 输家在 drain 期间仍是活跃 frame。

### 3.4 为什么不先做 DWARF

DWARF 是给 gdb 的通用格式。Cev 变量不在栈槽而在 frame 结构体字段，
DWARF 位置表达式能描述「frame 指针 + 偏移」，但 gdb 呈现别扭，
且虚拟栈（parent 链）不是 DWARF 的模型，gdb 不会自己走。
因此：私有映射表 + 自有工具先行；将来同一份数据可转 DWARF 行表
（至少让 gdb 能显示源码行），变量与虚拟栈仍靠扩展。
PDB（Windows）同理，优先级更低。开放：是否值得为行表单独产 DWARF。

## 4. Debug 构建的 frame 附加信息

Release 布局不变（64 字节 header 是已成型 ABI，不往里塞 debug 字段）。
Debug 构建在 frame 尾部或独立侧表附加（待定二选一；侧表不改变 frame 大小与 slab 分档，
但多一层间接与同步问题；尾随简单但改变分档。开放）：

- 创建点源码位置（文件:行）；
- 来源：spawn 点 / await 点 / root，及来源 frame 的序号；
- 单调递增 frame 序号（区分 slab 地址复用后的新旧 frame）；
- 等待原因明细（等待的 SQE 类型、邮箱目标等，随 std 演进）。

这些字段只在 Debug 构建存在；ReleaseSafe 是否保留序号一项，待定
（序号对事后分析价值高、成本低）。

## 5. L1/L3：断点与调试器集成

### 5.1 原生断点能做什么、不能做什么

能：代码断点停在 step 函数任意地址、数据断点抓内存踩踏、条件断点（条件表达式
只能读原生内存，读 frame slot 需扩展辅助）。
不能：语言级单步（跨 await 后执行跳到另一 worker、另一 frame，原生调试器不知跟谁）；
只停单个 frame（原生调试器停的是整个进程）。

语言级单步的语义本身待定：step over 一个 await 是停在 resume 点，
还是跟进子 frame？多 worker 并发时其他 frame 是否继续跑？
这与调度器是否支持「单 frame 暂停」有关，开放，不在本稿结论内。

### 5.2 三个调试器扩展的覆盖面

三份扩展 API 互不兼容，须各写一份，但每份应只是 L2 的薄封装：

- **gdb**（Python API）：Linux 桌面/服务器、嵌入式裸机
  （OpenOCD / J-Link 均暴露 gdb server，是嵌入式标准接口）、FreeBSD；
- **lldb**（SB API，Python）：macOS/iOS 唯一选择（Xcode 底层）、Android Studio 底层；
- **WinDbg/CDB**（JavaScript 或 C++ 扩展）：Windows 原生、内核调试、minidump 验尸。

三份覆盖桌面/服务器/移动/嵌入式主流。边角不覆盖：WASM（浏览器 DevTools）、
GPU（cuda-gdb）、Lauterbach TRACE32（汽车/芯片厂，封闭昂贵）、游戏主机（NDA）。

优先级（建议）：gdb 先行（Linux + 嵌入式），WinDbg 次之（Windows 是当前主力开发平台），
lldb 等苹果平台真有用户再做。

### 5.3 IDE：走 DAP，不写 per-IDE 插件

IDE 集成走 Debug Adapter Protocol（VS Code 的调试协议，Neovim 等亦支持）：
写一个 DAP adapter 包装后端调试器，编辑器一次覆盖。
虚拟 frame 在 DAP 里呈现为虚拟线程，变量视图走 L2 映射表。
先例：Rust 的 CodeLLDB、Go 的 Delve 均为此路线。

## 6. L4：Sanitizer 对接

原则：对接 LLVM，不独立实现。Cev emit 文本 LLVM IR，
ASan/TSan 是 LLVM pass，IR 加属性 + 链接对应 runtime 即可。

- **ASan**：能抓堆/栈/全局越界与 use-after-free。但 slab 分配器绕过 malloc，
  frame 内部 slot 越界写到相邻 slot，ASan 看不见——这部分靠语言层
  bounds check 与 checked 语义兜底。待定：Debug 构建是否给 slab 加红区
  （每 frame 两侧 guard 填充 + 释放时校验），成本与收益开放评估。
- **TSan**：理解 pthread 同步；手写 MPMC 队列的原子操作有 happens-before 建模，
  大体可用，误报需标注（annotate）。frame 跨线程迁移是 TSan 眼中的
  「数据在线程间传递」，同步边必须真实存在于原子操作上，否则误报或漏报。
- **UBSan**：checked arithmetic、bounds 等已大半语言内建，剩余项按需对接。
- **MSan**：要求全程序插桩含 libc，成本过高，明确放弃，用初始化纪律代替。

## 7. 与既有设计的关系

- **紧急退出**：逻辑 dump 的触发与信号安全约束须与两段紧急退出设计对齐（§3.2）。
- **on_exit**：静止态是逻辑 dump 的天然时点（全部 frame 已 drain，
  此时 dump 看到的是终态统计而非活跃图；活跃图 dump 应在 drain 前）。待定。
- **freestanding**：无 runtime 时只有 sync 子集，调试退化为原生断点 + 行表，
  嵌入式 gdb server 场景即此。映射表在 freestanding 下是否产出，开放。
- **frame header ABI**：本稿不要求改 header；debug 信息走尾随/侧表（§4）。

## 8. 开放问题清单

1. 映射表分发形态：内嵌 / 独立文件 / 可选（§3.1）。
2. 逻辑 dump 触发点与信号安全方案（§3.2）。
3. debug 附加信息放 frame 尾部还是侧表；ReleaseSafe 是否保留 frame 序号（§4）。
4. 语言级单步语义与单 frame 暂停是否支持（§5.1）。
5. 是否为行表单独产 DWARF（§3.4）。
6. Debug slab 红区是否值得（§6）。
7. freestanding 下映射表产出与否（§7）。

以上均未拍板。实现顺序建议：映射表 + 逻辑 dump 读取工具（L2）
→ gdb 扩展 → DAP adapter → ASan/TSan 对接 → WinDbg 扩展。
