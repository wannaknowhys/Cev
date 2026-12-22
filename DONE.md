# Cev DONE（已完成待办归档）

> 与根目录 [`DESIGN.md`](DESIGN.md)、[`TODO.md`](TODO.md) 并列维护，按原文归档已验证完成的条目与完成日期。

---

## 2026-12-21

- [x] **Track 2 Frame `alloca` 影子、切点精确 Spill/Reload 与槽位时序紧凑化**
  - 参考：外部方案稿 `cev-track2-frame-plan.md`（三步渐进：Step 1 逃逸隔离 + 全量 shadow spill/reload → Step 2 3-bitset 段图活跃性收紧搬运并踢出短命槽 → Step 3 `[M x i8]` First-Fit 字节偏移池复用）。
  - 实施时必须一并补齐的 6 项实查修正：
    1. 修复 `STMT_ASSIGN`（`codegen_ll.c:2234-2253`）与 `EXPR_POSTFIX_INDEX`（`codegen_ll.c:1607-1623`）跨切点缓存 `alloca` 派生指针的隐患；
    2. 将 Path C2 的 `blk_args_slot`（及 `uses_sret == true` 时的 `res_slot`）强制归入 `SLOT_FRAME_ONLY`；
    3. Step 2 的 `reload_set(resume_k)` 必须包含“到下次 spill 前存在非必达条件写入（`may_mod \ must_def`）且跨下一切点存活”的变量，防止 `else` 分支后把栈上 `undef` 写回 `%Frame`；
    4. `LOCAL_ADDR_TAKEN` 需沿 `.field` / `[i]` 向下追根标到根局部变量（遇 `.*` 解引用立即停止）；`switch (s)` 配合 `case .Circle(r.&):` 时打标在 `s` 的根变量而非 `r` 上；
    5. 含切点的复合字面量及被含切点 `defer` 包围的 `rslot`/`res_slot` 不可误归 `SLOT_ALLOCA_ONLY`；跨切点一次性的 `arg_slots`/`callee_slot`/`lslot` 直接走 Frame 临时槽（不配 `alloca` 影子）；段图活跃性须纳入 `defer` 块读写；
    6. 保持 `size > 32B` 大聚合槽留 `%Frame`，兼顾 `-O Debug`（`-O0`）下 Worker 栈帧体积控制。

## 2026-12-22

- [x] **异步并发四步落地（`spawn` / 可重入 Mailbox / `await.all` & `await.any` / `@sleep_ms`）**
  - 落地内容：
    1. 砍掉 `start` 关键字，确立 `await` / `await.all` / `await.any` / `spawn` 四原语与路线 A 异构解构（`const/var (a, b) = await.all(...)`）；
    2. Runtime 落地无锁 MPSC 可重入 frame mailbox 与 1000x 并发 `spawn` 零丢事件压测；
    3. 落地自持有可重入 `any-frame`、`await.all` 递归 fib 并发压测与 `await.any` 竞态压测；
    4. 落地临时异步定时器内建 `@sleep_ms(ms: u64)`（实例级懒启动最小堆定时线程）与超时竞态 E2E 测试。
