# Cev 审计修复与设计收敛实施计划

基于 2026-12-23 设计偏差审计与评审结论，分 3 个阶段逐步实施。

---

## 零、已完成项（无需重做）

- [x] **#6**：hosted `--target` 透传给 `cev_driver_compile_ll` 全链路，拒绝跨 OS 链接。
- [x] **#15（切片部分）**：全局常量非空切片初始化（`G_ARR[..]` / `G_ARR[lo..hi]`）。
- [x] **#26（主体）**：`--runtime=auto` + `none` 目标自动降级 freestanding，拆分 `CEV_TARGET_OS_UNKNOWN` 拒绝未知 OS（如 `freebsd`）。
- [x] **第六节（Result 扁平化）**：`T ! E` 扁平化进 `CevCqe.tag + payload[2]`，去掉 `.Err`，引入 `else (e):`。

---

## 一、Commit 1：高危崩溃 / UB / 紧急退出 / 边界护栏

目标：清零实测 segfault、高危 UB、hosted 紧急退出卡死以及 runtime 宽度/复用边界漏洞。

- [x] **#1 `defer/errdefer` 嵌套 `return` 与嵌套 `defer`**
  - `compiler/core/sema.c`：`STMT_RETURN` 遍历 `s->targets`，若任一外层 `in_defer == true` 立即报错，禁止 `defer { if (...) { return ...; } }` 绕过并引发 `mir_lower` 互递归 segfault。
  - `compiler/core/sema.c`：`STMT_DEFER` 内若已在 `in_defer` 作用域中，显式报错拒绝嵌套 `defer` / `errdefer`（不再静默丢弃）。
  - 回归测试：`tests/e2e/fail/` 新增嵌套 `return` 与嵌套 `defer` 失败用例。
- [x] **#2 间接 `extern fn` 指针禁入 `spawn` / `await.all` / `await.any`**
  - `compiler/core/sema.c`：三处检查统一从 `ct->as.fn.decl != NULL && ct->as.fn.decl->is_extern` 改为 `ct->as.fn.is_extern`，彻底封堵经变量/函数指针传入 `extern` 被当 `preserve_nonecc` step 函数调用的 UB。
  - 回归测试：`tests/e2e/fail/` 新增间接 `extern` 指针进 `spawn`/`await.any` 失败用例。
- [x] **#3 跨包 `main` / `on_exit` 与 freestanding 拦截**
  - `compiler/core/sema.c`：
    - 禁止被导入包（`pkg_id != 0`）将 `main` / `on_exit` 导出为 `pub`，禁止跨包 `pkg.main` / `pkg.on_exit` 引用或调用。
    - 禁止任何包声明 `extern` 的 `main` / `on_exit`（防止与 hosted trampoline `@main` 符号冲突）。
    - `freestanding` 模式下禁止定义 `on_exit`。
  - 回归测试：新增跨包 `pub main` / `on_exit` / freestanding `on_exit` 失败用例。
- [x] **#5 空 root 包目录（仅 `cev.pkg`）segfault**
  - `compiler/cli/pkg_loader.c` / `compiler/cli/main.c`：当 root 包选中 0 个 `.cev` 源文件时返回明确诊断错误，不再访问 `root_pkg.files[0]`。
  - 回归测试：`tests/e2e/manifest.json` 新增空目录包 CLI 失败用例。
- [x] **#7（Interim）`@mode_require(offload)` 静态禁止换线程挂起点**
  - `compiler/core/sema.c`：在 `@mode_require(offload)` 函数体内，禁止 `await`、`await.all`、`await.any`、`@sleep_ms` 以及调用普通 async fn / `extern await fn`（放行 `sync fn`、`extern sync fn` 及同类 `@mode_require(offload)` 函数），将“挂起后恢复到非 dedicated 线程导致 TLS/errno 串线”的隐性违约转为编译期报错。
  - 回归测试：新增 `@mode_require(offload)` 内 `@sleep_ms` / 调用普通 async fn 失败用例。
- [x] **#8 hosted 首次信号紧急退出直接 `_exit(128 + sig)`**
  - `compiler/core/codegen_ll.c` / `runtime/cev_os.c`：hosted 可执行文件入口检测到 `cev_rt_run` 因紧急信号退出时，跳过 `cev_rt_destroy`（不 `join` 阻塞中的 dedicated 线程），直接调用 OS 进程级快速终止（POSIX `_exit(128 + sig)` / Win32 `TerminateProcess(GetCurrentProcess(), 128 + sig)` 或 `ExitProcess`）。
  - 库模式保持安全 `join`（并在 DESIGN 明确边界）。
- [x] **#14 `expr.@size` 禁止求值操作数**
  - `compiler/core/mir_lower.c`：移除 `EXPR_POSTFIX_SIZE` 中的 `(void)lower_expr(b, e->as.unary.target);`，确保 `f().@size` 为纯编译期常量，不触发副作用或挂起点。
  - 回归测试：新增副作用表达式 `.@size` 校验（确认不被求值）。
- [x] **#36 & #37 Runtime 宽度与复用护栏**
  - `await.all` / `await.any` 分支数上限校验（`<= 65535`，防止 `u16` slot 回绕）。
  - `@sleep_ms` deadline 计算溢出饱和（防止 `now_ns + ms * 1e6` 回绕立即触发）。
  - `cev_rt_run` 入口复位上次紧急退出状态与 `out_root_cqe`，避免多轮调用串状态。

---

## 二、Commit 2：`extern await fn` + `sync` 内 `spawn` + 子文件夹递归 + 语义/包护栏

目标：落地拍板后的三档 FFI 语法、放开 `sync` 内 `spawn`、完善包递归与语义一致性。

- [x] **`extern await fn` 三档显式 FFI 语法与语义**
  - 语法：`extern sync fn`（原地直调）、`extern await fn`（池化阻塞）、禁止裸 `extern fn`（显式报错）；禁止 `extern await fn` 带函数体；禁止非 `extern` 的 `await fn`。
  - 函数指针类型支持 `extern await fn(...) T`。
  - 调用点放开 `await ext()` 与 `await @sleep_ms(...)`，与裸调用等价；**单 `await` 不再单独置 `has_async_op`**（保持与裸调用染色一致，不误伤 Track 1 优化）。
  - `await.all` / `await.any` / `spawn` 支持 `extern await fn`（含直接符号与间接函数指针的自动 offload thunk 包装）。
  - 迁移现有测试与示例中裸 `extern fn` 为 `extern await fn`。
- [x] **`sync` 内允许 `spawn`（#11）**
  - 放开普通 `sync fn` 内 `spawn`（`on_exit` 与 `freestanding` 继续编译期禁止）。
  - 运行时通过 worker TLS 获取 `CevRt`/`CevWorker` 提交 SQE；若在非 Cev runtime 线程调用（TLS 为空），直接 trap 报错。
  - Route A 局部指针逃逸拦截照常生效。
- [x] **包模型与 CLI 护栏**
  - **#21**：实现包内子文件夹 `.cev` 递归发现；遇含 `cev.pkg` 的子目录停止穿透；按相对路径确定性排序；平台后缀筛选与重复符号诊断统一生效。
  - **#22**：单文件入口同样执行平台后缀校验（或明确与目标平台一致）。
  - **#24**：`cev.pkg` 未知键/重复键报错（不再静默吞）。
  - **#25**：未知平台后缀（如 `_freebsd`）拒绝而非无条件选中。
  - **#26（残余）**：`--freestanding` 下拒绝加载平台专属后缀文件（仅无后缀）。
  - **#28**：无 `main` 的 library 包在 hosted 链接模式给出包级诊断，不落到链接器 `undefined main`。
- [x] **语义一致性与可见性修复**
  - **#4**：私有函数发射 `define internal`；禁止跨包访问私有类型字段/构造；禁止两包定义同名 `extern` 导致重复符号。
  - **#9（有效部分）**：Route A 穿透 `block { break :blk x.&; }` 表达式。
  - **#10（有效部分）**：拦截 `spawn` 与 `await.all` 裸丢弃 `T ! E`。
  - **#13**：补齐左到右求值快照（赋值左值下标、数组/结构体字面量元素、`@println` 实参、切片 `base/lo`）。
  - **#16**：`check_c_abi_type` 递归检查指针指向切片（`.*[]T`、`.*str`）及含切片字段的结构体。
  - **#18**：修复 `else-if` 穷尽 `return` 误报、`null` 匹配函数指针。

---

## 三、Commit 3：文档清洗与设计对齐（DESIGN.md / DONE.md / TODO.md）

目标：彻底消除第五节中的历史遗留矛盾，把本次全部拍板与工程取舍写清。

- [x] 清理 `DESIGN.md` 内部历史矛盾：
  - 删除 `start` 旧模型残留与 §10 handler 搜索现在时表述，与扁平化 `T ! E` + `CevCqe` 现状一致。
  - 统一 `await.all` 路线 A 语义、前缀 `-x`、双轨 ABI、Option A 载荷预算、Q8/Q12 状态标记。
  - 补齐 `defer` 独立规格小节、CLI 标志总表、`extern sync fn` / `extern await fn` / `@offload` 三档表格。
- [x] 明文写清工程取舍：
  - **#8**：hosted 紧急退出 `_exit(128+sig)` vs 库模式安全 `join`。
  - **#27**：driver 默认 `clang`、`zig cc` 兜底；Debug 下用户代码 `-O0`、runtime `-O2`。
  - **#30**：hosted 单实例信号桥接的原子全局指针与库模式多实例隔离边界（并清理/校验多实例冲突）。
  - **#32**：现阶段 slab 走标准对齐分配器，未来 guard page / direct IO 再切 OS 页原语。
  - **#34**：callee 在 `cev_frame_complete` 先拷出 payload 再自回收 frame，slice 逃逸判据以 frame 回收前用完为准。
  - **#38**：移除未使用的 `HAS_SRET` 枚举（或确认无引用后清理）。
- [x] 同步 `DONE.md`（归档本次审计收口提交）及 `TODO.md`（去重并清理已完成条目）。
