# Cev DONE（已完成待办归档）

> 与根目录 [`DESIGN.md`](DESIGN.md)（专题分章见 [`docs/design/`](docs/design/)）、[`TODO.md`](TODO.md) 并列维护，按原文归档已验证完成的条目与完成日期。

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

## 2026-12-22 — `global` 静态存储、6 个原子内建与 Route A 逃逸检查

- [x] **最小单文件 `global var` / `global const` 静态存储**（`lexer`/`ast`/`parser`/`sema`/`mir`/`codegen_ll`）
  - 支持 `global var name: Type;`（零初始化）、`global var name [: Type] = const_expr;`、`global const name [: Type] = const_expr;`，编译期严格限制初始化器为常量表达式；明确可见性正交边界（默认包内、未来 `pub` 跨包、`extern` 纯 C ABI/FFI）。
- [x] **最小原子操作内建与多线程内存模型边界**
  - 为多线程 MPMC 调度下的跨任务共享状态提供 6 个最小原子原语（`@atomic_load` / `@atomic_store` / `@atomic_fetch_add` / `@atomic_fetch_sub` / `@atomic_swap` / `@atomic_cas`，固定 `acquire`/`release`/`acq_rel` 内存序，支持整数/`bool`/指针，`fn`/`sync fn`/`--freestanding` 通用），消除无原子自旋在 `-O2` 及弱内存序架构上的数据竞争隐患。
- [x] **`spawn` / `await.any` 静态局部指针逃逸检查（Route A）**（`compiler/core/sema.c`）
  - 在 `spawn` 与 `await.any` 实参位编译期禁止传入源自当前函数局部变量的指针（含直接取址、局部数组 `.ptr`、结构体/数组/enum 聚合包装及局部指针变量单调传播）；不限制不透明函数形参指针；`await.all` 维持零拷贝借用。
  - 已将 `20_spawn_stress_1000.cev` 与 `23_await_any_race_stress.cev` 升级为 `global var` + `@atomic_*`，新增 `25_global_atomics_and_escape.cev` 及 9 个负向 sema 测试（`47`–`55`），全套 145/145 测试（syntax 30 + sema 55 + e2e 49 + runtime 11）与 `-Wall -Wextra -Wpedantic -Werror` 零警告通过。

## 2026-12-22 — `@mode_require` 静态 BFS 扩展、`on_exit` / 紧急信号退出与 `--runtime=<backend>`

- [x] **`@mode_require(offload)` 静态调用图根集合扩展**（`compiler/core/sema.c`）
  - 静态 BFS 根集合从 `main` 扩展至全部 `spawn` / `await.all` / `await.any` 目标（`spawn` 不继承 `@offload` 线程上下文）及无 `main` 的库函数入口；新增 `56`–`57` 负向 sema 测试。
- [x] **单文件 `sync fn on_exit(code: i32) i32` 与两阶段强制 OS 信号紧急退出**
  - 正常路径：`main` 返回 → 排空全部 `active_tasks` → 单线程静止期同步执行 `on_exit`（完整 happens-before 可见性）→ 返回最终退出码。
  - 紧急信号路径（POSIX `SIGTERM`/`SIGINT`、Windows `CTRL_C_EVENT`/`CTRL_BREAK_EVENT`）：首次信号跳过排空与 `on_exit` 立即收拢（含阻塞 offload 与 timer 线程立即退出，0–1ms 收拢）并返回标准退出码（`143`/`130`）；二次信号直接硬退（`_exit`）。
  - 禁止 hosted 模式下显式调用或取用 `main` / `on_exit` 函数值（`61`–`63` 负向 sema 测试）；补齐 `--freestanding` 拒绝 `on_exit` 护栏检查。
- [x] **面向二进制分发的 `--runtime=auto|posix|io_uring|win32|none` 选择器与 POSIX/musl 实跑验证**
  - CLI 支持 `--runtime=<backend>`（兼容旧别名 `hosted`、`--freestanding` 等价 `none`）；POSIX 条件变量升级为 `CLOCK_MONOTONIC`；明确 `sa_flags=0`（无 `SA_RESTART`）意图；E2E runner 支持常见 `clang` 路径自动探测与 POSIX `SIGTERM`/`SIGINT` 双信号验证；Alpine Linux (x86_64 musl, Clang 23) 与 Windows (x86_64 MSVC/Clang) 双平台全量零警告通过。

## 2026-12-22 — Step 1（双轴护栏 / §11.4 / Niche 原则）与 Step 2A/2B（`T ! E` 与 Package v1）

- [x] **正交双轴规范、CLI 护栏与 `?T` Niche 原则归档**
  - `DESIGN.md §11.4` 钉死 `--runtime=` / `--io=` 正交双轴、`CevIoReq` 四不变量、Buffer 冻结与不可取消契约、`std/fs` 第一刀规格（`ptr + len`、UTF-8 `str` 路径、`.* File` 置 `-1` 无效哨兵与单所有权契约），并收窄 `TODO.md` 第一刀范围；
  - `DESIGN.md §13` 钉死 `?T` 必然零开销 Niche、canonical 全 1 null、global 零初始化与 enum ABI 原则（暂只记原则、不改现有 `null` 实现）；
  - `CevRtStats` 预留 I/O 引擎统计字段（`io_engine_active` / `io_ops_*`，待 Step 3 通道落地时接线）；CLI 护栏拦截所有不链接 hosted runtime 的模式（`--runtime=none` / `--freestanding` / `-c` / `--emit-ll` / `--dump-*`）显式传入 `--io=`，并补齐负向测试。
- [x] **Step 2A：`T ! E` 错误联合 v1 与后缀 `!` 传播**
  - 支持 `T ! E` 类型、`.Ok(v)` / `.Ok` / `.Err(e)`、穷尽 `switch`、后缀 `expr!` 传播（含 `defer` LIFO 展开与 `await f()!` 结合）、禁止嵌套与 Option A 载荷分级（`<= 16B` CQE 快路径 / `> 16B` `sret` 回退）；新增语法、10 个负向 sema 测试（`64`–`73`）与端到端测试 `28_error_union_result`。
- [x] **Step 2B：Package v1 五件套**
  - 落地 `cev.pkg` 最小清单解析、文件级 `const alias = import "spec";` 与跨包限定引用、`pub` 跨包可见性控制（同包多文件私有共享）、`p<id>_<pkg>__<name>` 跨包符号修饰（`pkg_id == 0` 与 `extern fn` 不修饰且 IR 去重）、单平台后缀文件筛选（`*_win32.cev`/`*_linux.cev`/`*_posix.cev`/`*_macos.cev`/`*_darwin.cev`）与 CLI 目录/单文件加载；Windows（`33/33` syntax、`80/80` sema、`11/11` runtime、`63/63` e2e）与 Alpine Linux（`33/33` syntax、`80/80` sema、`11/11` runtime、`64/64` e2e）双平台零警告通过。

## 2026-12-22 — 目标驱动双轴校验、前缀 `-x` / `errdefer` / 窄版未使用检查与 Slice `[]T` v1

- [x] **Commit A：§13.3 规格定稿、目标驱动 `--runtime`/`--io` 交叉校验与多文件包精确诊断**
  - 统一按 `--target`（未指定时回退宿主）校验 `--runtime` / `--io` 合法性，消除按宿主宏误判交叉编译的问题；多文件包诊断精确归属到具体源文件路径；`DESIGN.md §11.4` 同步升级为 `[] u8` / `[] const u8` 切片签名。
- [x] **Commit B1：前缀一元 `-x`、块级 LIFO `errdefer` 与窄版未使用值检查**
  - 放行前缀 `-x`（脱糖 `@neg` / 无类型整数字面量折叠）；落地块级 LIFO `errdefer`（按引用捕获、原生支持 `await`、覆盖显式 `.Err` / `expr!` 传播 / 动态 `return res;` tag 分支）；落地窄版未使用值检查（禁止裸丢弃 `T ! E`、要求 `_ = expr;`、未使用局部 `const`/`var` 报错、`_` 前缀豁免）。
- [x] **Commit B2：切片 `[] T` / `[] const T` v1、`str` 下标/切片/互转与 Zig 模型越界检查**
  - 落地 16B `{ ptr, len }` 切片（`.ptr`/`.len`、下标、切片构造 `x[lo..hi]`、`p[lo..hi]`、空切片 `[]` 对齐非空哨兵 `inttoptr(align_of(T))`、非 `inbounds` 子切片 GEP、仅最外层协变、禁止右值数组切片与 `extern fn` 按值传切片、Route A 局部切片逃逸追踪）；
  - 落地 `str` 字节下标 `s[i]`、切片 `s[lo..hi]` 与零成本 `.@cast([] const u8)` / `bytes.@cast(str)`；
  - 落地 Zig 模型统一越界检查（`Debug`/`ReleaseSafe` 对数组、切片与 `str` 检查负索引与越界并 trap，`ReleaseFast`/`ReleaseSmall` 省略，常量负索引编译期报错）；Windows（`77/77` e2e）与 Alpine Linux（`78/78` e2e）双平台零警告通过。

## 2026-12-23 — 扁平化 `T ! E` + `CevCqe` 直通、`--target` 链接修复与三路审计收口

- [x] **平台后缀回归加固、工具链探测与路线图同步**
  - 拒绝同包 `_macos` / `_darwin` 冲突，补齐 `--target` 平台后缀回归与 `_posix` 回退用例；加固 `run_e2e_tests.py` 的 `CC` 筛选（拒绝 `gcc`）与 `llvm-nm` 动态版本扫描；同步 `TODO.md` 与 `DESIGN.md §11.4/§11.5`。
- [x] **去 `.Err` 单层扁平 `T ! E` 与 32B `CevCqe` 1:1 直通**
  - 移除外层 `.Err` 包装，展平为单层 `u32` tag（`0 = .Ok`，`1 + k` = `E` 变体），支持 `switch` 扁平匹配与 `else (e):` 重新打包；`<= 16B` 载荷全程走内联 `CevCqe.tag + payload[2]` 零 `sret`，`IoError` 升级为带 `i32` 载荷枚举。
- [x] **`--target` 链接路径生效与交叉编译护栏修复**
  - 修复 `cev_driver_compile_ll` 透传 `--target`；`*-none-*` 目标在 `--emit-ll` 自动解析为 freestanding 并在 hosted 链接模式显式拒绝；拦截跨 OS 链接与不支持的 target triple。
- [x] **审计收口 Commit 1：高危崩溃/UB 修复与 hosted 紧急 `_exit`**
  - 禁止 `defer`/`errdefer` 内嵌套 `return`/`defer`（消除 segfault）；拒绝空包目录入口（消除 segfault）；修复间接 `extern` 函数指针误入异步调度；禁止跨包访问/导入 `pub main` / `on_exit`；`@mode_require(offload)` 禁止 `@sleep_ms` 等挂起；hosted 紧急退出跳过 `join` 直走 `_exit(128+sig)` / `TerminateProcess`（库模式保持安全 `join`）；`expr.@size` 彻底禁止运行期求值。
- [x] **审计收口 Commit 2：`extern await fn`、`sync` 内 `spawn`、子目录递归与语义护栏**
  - 落地三档显式 FFI 语法（`extern sync fn` / `extern await fn` / `@offload`，禁止裸 `extern fn`）、`await ext()`/`await @sleep_ms(...)` 且单 `await` 不单独置 `has_async_op`、`await.all`/`await.any`/`spawn` 自动生成 `extern await fn` offload thunk；
  - 放开普通 `sync fn` 内 `spawn`（经 worker TLS `cev_os_current_worker()`，脱离运行时线程直接 trap）；
  - 落地包内子目录 `.cev` 递归与子包 `cev.pkg` 边界停穿、单文件平台后缀校验、`cev.pkg` 未知/重复键报错、未知平台后缀跳过、`--freestanding` 拒绝平台后缀、hosted 无 `main` 包级诊断；
  - 落地私有函数 `define internal`、禁跨包访问/构造私有结构体、禁跨包重复/冲突 `extern`、Route A 穿透 `block break`、`spawn`/`await.all` 拦截 `T ! E` 裸丢弃、左到右求值快照补齐、C ABI 递归指针检查、`else-if` 穷尽返回与 `null` 函数指针（含 `==`/`!=`）；Windows（`36/36` syntax、`113/113` sema、`98/98` e2e）与 Alpine Linux（`36/36` syntax、`113/113` sema、`99/99` e2e）双平台 `-Werror` 零警告通过。
- [x] **审计收口 Commit 3：文档清洗、工程取舍归档与 `CEV_SQE_F_HAS_SRET` 清理**
  - 移除未使用的 `CEV_SQE_F_HAS_SRET`；清洗 `DESIGN.md` 历史矛盾，补齐 `defer` 独立规格、CLI 标志总表、三档 FFI 表格及 #8/#27/#30/#32/#34 工程取舍；同步归档 `DONE.md` 并去重清理 `TODO.md`。

- [x] **CLI 额外 C 源文件 `--c-src` 固定上限（16 个）**（完成日期：2026-12-26，`compiler/cli/main.c` + `driver.c` 改为动态数组并接入 `rt-v1` 内容寻址对象缓存；验证用例 `driver_dynamic_c_src_over_16`）

## 2026-12-23 — 显式内存分配器 `std/mem` 与 Step 3 异步 I/O 通道（2026-12-27 从 `TODO.md` 原文归档）

- [x] **Phase A：显式内存分配器 `std/mem`（已完成，`DESIGN.md` §11.5，详案见 `docs/step3-mem-and-io-plan.md`）**
  - 三层架构：平台相关对齐页底座（Win32 `VirtualAlloc` / POSIX `mmap` 裁边对齐）+ 平台无关切分层（纯 Cev `FixedBufferAllocator` / `ArenaAllocator` + 纯 C11 自写零 CRT 精简 mimalloc 三骨干 `runtime/cev_alloc.c`）+ `Allocator` 胖句柄接口（`ctx` + `vtable{alloc, resize, free}`），为 Direct I/O 4096B 对齐缓冲及后续标准容器提供底座。

- [x] **Phase B（Step 3）：`CevIoReq` 通道（`offload` / `io_uring` / `IOCP`）+ `std/fs` 第一刀（紧随 Phase A，`DESIGN.md` §11.4）**
  - Step 3a / 3a.1（已完成，Win + Alpine 双平台验证通过）：`@__io_submit` + `CevIoReq` + `offload` + `std/fs`（正交 `OpenAccess`/`OpenDisposition`/`perm` + `open_mode` 便捷封装、`IoError` 含 `AlreadyExists`/`UnexpectedEof`/`WriteZero`/`Misaligned` 失败后诊断、全平台 `File` 原子 `state` 防 `close` 竞态）。
  - Step 3b.0 / 3b（已完成，Win + Alpine 双平台验证通过）：`runtime/cev_os.c` 全量切至 `cev_mi_alloc`；Linux raw-syscall `io_uring`（零 `liburing` / 零 `linux-headers`，`--io=auto` 优先探测并支持回退，`--io=io_uring` 严格模式，`eventfd` 负责 poller 关闭唤醒）+ 无轮询阻塞 `pthread_cond_wait` 替换 POSIX 20ms park 轮询。
  - Step 3c（已完成，Win + Alpine 双平台验证通过）：Windows 原生 IOCP 引擎（零 CRT，纯 `kernel32.dll`，`--io=auto` 优先 IOCP 并支持回退，`--io=iocp` 严格模式，按需懒启动单 poller 线程）。

## 2026-12-26–2026-12-27 — 包级生命周期与用户级可重入帧（2026-12-27 从 `TODO.md` 原文归档）

- [x] **包级 `global` 变量与 `init`/`fini` 逆拓扑序生命周期**（`DESIGN.md` §5 / §6.1 / §10）
  - 已落地：包级 `global` 与按拓扑序/逆拓扑序执行的 `init()` / `fini()`（Phase 1 `active_tasks == 0` 排空 → Phase 2 LIFO `fini()`）；`global struct` 语法糖暂不引入，由编译器在包级汇总全局状态。

- [x] **用户级可重入帧 `reentrant fn` 与 `std/io` / `std/stdio` / `std/log`**（`DESIGN.md` §5.3）
  - 已落地：`reentrant fn` / `receive` / `reply` / `@mbox_empty()`、ABI v3 值拷贝内联邮箱节点、MIR 五态格 `reply` 校验、全 4 档关机泄漏 trap；基于其落地的零状态 `std/io`、进程标准流 `std/stdio`（`stdin`/`stdout`/`stderr`）与常驻热切日志服务 `std/log`。

## 2026-12-28 — 包局部静态错误 `handler`（从 `TODO.md` 原文归档并终结 Phase 1 动态搜索）

- [x] **两阶段错误处理 Phase 1：动态 handler 搜索 / fixer（延后至 `std` 真实 IO 稳定后）**（`DESIGN.md` §10 / §18 Q8）
  - 扁平 `T ! E` + `CevCqe` 直通、`expr!`、`errdefer` 与 must-use 已全部落地归档；待 `std` 真实 IO 跑通后，再评估增量挂入动态 handler 搜索（并配合静态空 handler 链零开销消除）。
  - *结案日期与结果（2026-12-28）*：经拍板采纳终局 A 正式取代动态调用链搜索与隐式远程 Retry——落地包局部静态错误 `handler`（`handler (e: E_in) E_out { ... }` 静态单跳转换与 `handler (E_in) trap;` / `handler (e: E_in) trap { ... }` 四档硬出口，严格本包私有、强制 `sync` 且 infallible、0 运行时开销且支持 `--freestanding`），重试/补救与 caller 策略配置归显式策略对象（如 `Allocator` 包装器 / `reentrant` 服务）。
- [x] **嵌套枚举/Result 模式匹配（如 `case .Ok(.Bytes(n)):`）**（2026-12-29 登记，对应 `pattern-tuple` Step 2）
  - 现状：`switch` 当前仅支持单层变体解构；遇到 `T ! E` 嵌套带载荷枚举时，被迫手写双层 `switch` 并重复 `else` 分支。
  - 已积累真实调用方痛点（≥3 处）：`std/pipe/pipe.cev`（多处 `Reply ! io.IoError` 分发）、`examples/duplex_actor.cev`（`rx_port`、`duplex_drain`）、`std/fs`（内部结果分发）；后续评估 `pattern-tuple` Step 2 时一并立项。
  - *完成日期（2026-12-29）*：已落地 `compiler/core/sema_pattern.{h,c}` Maranget 模式矩阵与全链路 `parser`/`sema`/`sema_escape`/`mir_lower` 支持，一次补齐嵌套枚举/`Result`/`?T`/元组/`bool`/`()` 模式、带载荷一致绑定 or-pattern、编译期 `const` `case`、整数/字符区间（`..`/`..=`/开放区间）全值域穷尽与具体反例见证诊断（禁运行期变量 `case`、禁 `guard`、不放宽穷尽性）。

## 2026-12-30 — P2 诊断与测试文档卫生收口（2026-12-30 从 `TODO.md` 原文归档）

- [x] **编译器全分支 `return` 后死代码 / unreachable 诊断警告（P2，不阻断主线）**（完成日期：2026-12-30）
  - 已落地：sema 层在函数体与语句块遍历中检测 `return` / `break` / `continue` / 全分支终结 `if` / 穷尽 `switch` 后的不可达语句，发出单条 `warning: unreachable statement`（`comptime` 折叠分支、`poly inline` 实例化体与带标签块出口自动豁免）；已纳入 `run_e2e_tests.py` 回归检查。

- [x] **测试文档卫生（P2，不阻断主线）**（完成日期：2026-12-30）
  - 已落地：补齐 `14`/`15`/`19`/`23`/`27` 五个 e2e 用例的 `Language guarantee` / `Compiler implementation note` 双段头注释；`run_e2e_tests.py` 已新增 `--only=<lang|compiler|pkg>` 与 `--filter=<substr>` 过滤参数。

## 2026-12-30 — `anyopaque` 与 ZST 档 2 完备体系（2026-12-30 从 `TODO.md` 原文归档）

- [x] **ZST 档 2：空 `struct` 改为 `size = 0, align = 1` 并全量打通零大小聚合/数组/切片语义**（`compiler/core/type_layout.c`、`codegen_ll*.c`、`comptime.c`、`std/vec`、`DESIGN.md` §13.5 / §13.12）（完成日期：2026-12-30）
  - 现状：v1 档 1 已放行 `void`/`()` 与全 `void` 元组（`size = 0, align = 1`）；空 `struct Empty {}` 当前处于过渡状态，维持 `size = 1, align = 1`（`struct Empty align(64) {}` 过渡期为 `size = 64, align = 64`）。
  - 待办：将空 `struct` 统一改为 `size = 0, align = 1`（`struct Empty align(N) {}` 随之变为 `size = 0, align = N`，与 Clang C 扩展 / Rust / Zig 一致；注意文档须如实说明：不做字段级 `align` 语法，但零大小高对齐空结构体嵌进普通 `struct` 时可通过类型组合达成只升不降的字段级对齐），并系统补齐 `cev_type_is_zst` 递归判断、零字节 `struct`/`[N] ZST`/`[] ZST`/`.* ZST` 的对齐哨兵取址与 codegen/comptime 跳过逻辑。
  - *落地实录（2026-12-30）*：分三阶段完整收口——Stage 1 引入 Zig 风格不完整类型 `anyopaque`（含 `TypeNode.AnyOpaque`）并将 `std/mem`、`@memcpy`/`@memmove`/`@memset` 及 C FFI `void*` 全仓迁离 `.* void`；Stage 2 统一 `void`（含 `const void`）与空/全 ZST `struct`、`[N] ZST`、`[] ZST`、`enum` 全 ZST 载荷、`global` ZST 及对齐非空哨兵取址/零访存语义；Stage 3 打通 `std/vec.Vec(ZST)` 零堆分配（`cap = usize::MAX`）与 `std/json` 全形态 ZST 编解码。
