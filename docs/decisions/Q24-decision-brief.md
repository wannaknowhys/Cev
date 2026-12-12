# Cev Q24 决策简报（四项待拍板）

> 来源：DESIGN.md §18 Q24（剩余四项）+ docs/decisions/Q24-memo.md（2026-10-17 研究备忘）。
> 用途：下一次 Cev 会话一页过完，先答第 0 问，后面三问大多自动收敛。
> 本简报只摆候选与代价，不替你拍板。

## 第 0 问（scope）：包是否真需要 OS 动态加载？

- **选 A 全静态**：Cev 包全静态链接，动态加载只走 FFI `extern`。
  Q24 整体降级为 FFI 注脚（只剩一条：`extern` 走 LoadLibrary 时 init 约束）。
  最简，符合你“最简 = 存在都有不可或缺的必要性”的哲学；代价是放弃运行时插件式加载。
- **选 B 包可动态加载**：包 = .dll/.so，按需加载。则继续答下面三问。

## 若选 B，三问的候选默认（备忘已论证，待你确认）

1. **卸载发起者 + 卸载语义**：默认不卸载（永不 FreeLibrary / dlopen 加 `RTLD_NODELETE`）；
   显式卸载走 `await foo.fini()` 先 join 所有被拥有的 frame 再 unmap。
   理由：frame 代码住在 DLL 里，先 unmap 后 resume = 跳进已 unmap 代码段；且与 §9“无取消语义”咬合——不能杀，只能等。
2. **跨 DLL init 顺序**：写死一种，不混用。静态 import table 绑定时顺序归 OS loader（Windows 按 import 表 DFS、ELF 按 DT_NEEDED）；
   运行时显式 LoadLibrary/dlopen 时顺序归 Cev（init 顺序 = import 执行顺序）。
   硬约束：包 init 永不在 DllMain/constructor 里跑（loader lock），必须在 Cev 代码上下文里先加载、成功后再 `await foo.init()`，
   且 `cevrt_check_compat` 必须是包 init 导出的第一行（已定）。
3. **多 DLL 静态链接单实例**：包粒度 = 动态库粒度（一个包一个 DLL/.so），用 OS 语义保单实例。
   Windows 上同一包静态链入两个 DLL = 两份 global struct，无干净解法；ELF 的 interposition 只对 default-visibility 符号成立。
   注：RT 已定“代码单例 + 状态实例”，所以这里只剩包代码多份的问题，RT 只有一份。

## 已定、不必重议（DESIGN.md §18 Q24）

- 包卸载是异步的：frame 未消失不能完成卸载，completion 在 frame 清零时到达。
- Runtime 分层目标 Zig 档（实例作用域，invariant：每块状态能回答“哪个 instance 拥有我”）。
- 版本检查方向：DLL 声明构建版本区间 `[min, max]`，RT 裁决兼容；版本是事实、兼容是判断；版本查询函数为不朽 API。
- “炸”语义：炸得早、响、干净（init 返回含双方版本号的明确错误，host 拒载）；ABI break ⇒ MAJOR bump，无例外。
- 三种部署形态中否决“RT 静态链入每个包 DLL”；① RT 独立 DLL + exe 内 slim shim 与 ② RT 静态链入 exe 仍并存待选。

## 建议的拍板顺序

先答第 0 问。若选 A，下面三问与部署形态①/②之争一并关闭，DESIGN.md 里 Q24 可标为“降级为 FFI 注脚”。
若选 B，按 1→2→3 顺序确认候选默认是否成立，最后再选部署形态①还是②。
