# Q13 决策备忘：`await any` 输家的归宿与"能不能停"

> 状态：草稿，待用户拍板。拍板后结论写回 DESIGN.md §5/§9/§18 Q13。

## 已定（DESIGN.md 现状，2026-10-08）

- 输家 detach 继续跑完；迟到 completion（含错误）静默丢弃，不转播、不进 handler 搜索（§5 any-frame；Q13 半解决）。
- 全语言唯一的"停"机制是 `stream.stop()`；frame 不可取消（§9，无取消语义）。
- 每个 frame 有明确 owner（§9）；module 是 ownership boundary，结构里自带 `owned async work`（§6）。
- 错误两阶段：any-frame 是 handler 搜索截止点（§10）。

## 未定（Q13 剩余部分）

输家**有没有办法停**？（比如包一层 stream 再 stop）——这是"无取消"最直接的代价。

## 跨语言对照：别人怎么处理"竞速输家"

| 生态 | 输家命运 | 停止机制 |
|---|---|---|
| Rust `select!` / `tokio::select!` | 未完成的分支 future 被 drop | Drop 即取消（隐式，靠析构函数；由此产生"cancellation safety"一整套讨论） |
| C++ P2300 / stdexec `when_any` | 其余子操作收到 stop 请求 | 协作式：stop token，子任务在可中断点响应 |
| Java 结构化并发 `ShutdownOnSuccess` | 首个成功即 shutdown scope | 中断输家线程 |
| Go | goroutine 继续跑，杀不掉 | 显式协作：`context.Context` 轮询 `ctx.Done()` |
| Python `asyncio.wait(FIRST_COMPLETED)` | pending 任务继续跑 | 必须显式 `task.cancel()` |
| Erlang / Elixir | loser 进程继续跑 | 显式 `Task.shutdown` / kill |

**观察**：放任派（Go / Python / Erlang）都有显式的协作退出通道；隐式取消派（Rust / Java / P2300）都付了代价（Drop 语义复杂度、中断点、stop token 的 plumbing）。

**Cev 的组合是独一份的**：无取消语义 **+** 每次 `await` 都在堆上新建 frame。
这意味着 runaway loser 的代价不是抽象的"泄漏"，而是**可量化的无界堆 frame 分配**——
一个在循环里 `await` 的输家会一直分配 frame，直到 module teardown。
这是"无取消"最直接、最诚实的代价，建议在文档里明写，而不是藏着。

## 与已定规则的三处张力

1. **Owner 张力（联动 Q4）**：any-frame 条件满足后自行退出。
   若输家根 frame 的 owner 是 any-frame，输家立刻成孤儿——违反"每个 frame 有明确责任者"（§9）。
   最顺的解：输家 **reparent 到 module 的 `owned async work`**（§6 的 module 结构里本来就有这一项）。
   module 作为 ownership boundary 是孤儿的最终责任者，module teardown 时统一回收。
   这同时给 Q4 的"owner 消亡时名下 frame 归宿"提供了一个实例答案。

2. **协作状态的生命周期**：如果引入显式的"我是不是输家"查询
   （如 `race.is_wanted()` 轮询），该状态**不能**活在 any-frame 自己的堆 frame 里
   （any-frame 已退出释放），必须放在独立于 any-frame 生命周期的 child slot 记录中
   ——同样可以归属 module 的 owned async work。

3. **stream 包装的类型错位**：stream 是可重入 frame（不 run-to-completion），
   task 是 run-to-completion 的。把竞速子任务"包一层 stream"不是零成本的形态转换；
   且 stop 语义本身未定（Q15）、stream 归属未定（Q16）。这是 B 选项的前置依赖。

## 选项

- **A. 纯 detach + 显式协作查询（默认行为）**
  维持已定语义；新增一个显式原语让子任务可查询自己是不是输家
  （如 `race.is_wanted()`），由程序员在显式点轮询并提前 `return`
  （其 completion 同样静默丢弃）。
  编译器**不**自动插入检查——隐藏的每 await 一次检查不符合本语言哲学
  （每处成本必须可见）；同步长计算停不下来是文档化的代价。

- **B. stream 包装 + stop（显式 opt-in）**
  子任务若声明为 stream，胜出后可对其余输家 stream 调 `stop()`。
  这是"用语言已有的唯一停机制"，哲学上最自洽；
  代价是先定 Q15（stop 语义）/ Q16（stream 归属），且 stream 常驻 frame 有包装开销。

- **C. 不做，现状即答案**
  "能不能停"的答案就是"不能，除非子任务自己是 stream"。
  runaway loser 的堆 frame 增长是 module 预算 / 运维层面的事（联动 Q10 内存回收）。

## 推荐：A + B 组合，答案按类型区分

"输家能不能停"取决于子任务的**类型**：

- 普通 task 输家：**不能停**，纯 detach（A），代价文档化；
- 声明为 stream 的子任务：**可以被 stop**（B）。

简洁、可解释、无魔法，且与"stream.stop() 是唯一停机制"的拍板完全自洽。
附带把张力 1 的解写进 §9：detach 的输家 reparent 到 module 的 owned async work，
owner 规则不变（责任者从 any-frame 转为 module）。

## 待拍板（请用户三选一 / 逐条确认）

1. 接受"A+B 按类型区分"吗？还是坚持"一律不能停"（纯 C）？
2. 协作查询原语要不要（A 的显式轮询）？若要，名字/形态怎么定？
3. reparent 到 module owned async work 是否作为 §9 owner 规则的补充写进去？
