# Runtime 并发、关闭与分配器加固计划

记录本轮运行时高优先级加固项（已拍板设计 + 待定线程池设计），便于在深入讨论阻塞池/worker 策略期间保留上下文与验收口径。

---

## 一、已完成项

### [x] 1. 嵌入式紧急退出唤醒（P1-05）
- **现状问题**：`cev_rt_request_emergency_shutdown(CevRt *rt, int exit_code)`（`runtime/cev_os.c`）仅原子置位 `emergency_exit_code` 与 `rt->shutdown = 1`，不唤醒休眠中的 worker / dedicated waiter / timer 线程；嵌入式模式（`install_signal_handlers = 0`）无 watcher，只调公开 API 会挂起。
- **方案**：
  - 拆分内部纯原子函数 `cev_rt_request_emergency_shutdown_signal_safe(CevRt *rt, int exit_code)`，供 POSIX 信号处理器在 async-signal-safe 上下文调用。
  - 公开 API `cev_rt_request_emergency_shutdown(CevRt *rt, int exit_code)` 先调用内部纯原子置位，再调用 `cev_os_wake_all(rt)`（覆盖 core workers 的 `park_cv` 与 dedicated `mbox_cv`；timer 线程与 io_uring poller 不在此列，它们由 teardown 阶段的 `timer_shutdown` / `uring_shutdown` 收尾，不阻塞紧急退出）；在 `cev_rt.h` 注释明确该函数线程安全、非 async-signal-safe。
- **回归验收**：`tests/run_runtime_tests.py` 新增 embedded 模式用例，worker 处于 park 状态时宿主线程仅调用公开 API `cev_rt_request_emergency_shutdown`，验证 Windows / POSIX 均在短时间内干净退出且退出码正确。

### [x] 2. `CEV_OP_RESUME_FRM` 移出公开 `cev_rt_submit`（P1-06）
- **现状问题**：`cev_rt_submit()` 与 `cev_rt_host_try_push_sq()` 对 `CEV_OP_CALL_FN` 和 `CEV_OP_RESUME_FRM` 一律递增 `rt->active_tasks`，但 `cev_materialize_sqe()` 对 `RESUME_FRM` 直接返回现有 frame、不建立 `CEV_FRM_F_COUNTED` 配对关系，宿主提交 `RESUME_FRM` 会破坏任务计数导致排空挂死。
- **方案**：
  - `cev_rt_submit()` 仅接受 `CEV_OP_CALL_FN`，其余 opcode（含 `CEV_OP_RESUME_FRM`）直接返回 `CEV_RT_ERR_INVALID`；移除 `cev_rt_submit()` overflow 路径中的 `RESUME_FRM` 分支。
  - `CEV_OP_RESUME_FRM` 保留为 runtime 内部调度 opcode（外部事件完成走 CQE 路径）。
- **回归验收**：新增负向单测验证 `cev_rt_submit(..., CEV_OP_RESUME_FRM)` 返回 `CEV_RT_ERR_INVALID` 且不污染 `active_tasks`。

### [x] 3. Windows 外部线程分配器 TLS 切换至 FLS（P1-07）
- **现状问题**：POSIX 侧通过 `pthread_key_create` 析构回调在任意线程退出时自动调用 `cev_mi_thread_abandon_heap`，而 Windows 侧使用 `TlsAlloc()` 无线程退出回调，非 Cev 托管的外部 C 线程分配后退出会泄漏线程本地 heap；且未检查 `TlsSetValue` 返回值。
- **方案**：
  - Windows 侧分配器槽位由 `TlsAlloc/TlsGetValue/TlsSetValue/TlsFree` 替换为 `FlsAlloc(cev_alloc_fls_dtor)/FlsGetValue/FlsSetValue/FlsFree`。
  - `cev_alloc_fls_dtor(PVOID heap)` 在 `heap != NULL` 时调用 `cev_mi_thread_abandon_heap(heap)`（析构不清空槽位：线程退出后槽位失效，无重入路径；Cev 自管线程走 `cev_mi_thread_abandon_current()` 先清零槽位，析构拿到 NULL 跳过）。
  - 核对 `cev_mi_thread_abandon_current()` 先清零槽位再 abandon，确保 Cev 自管线程显式清理与 FLS 回调之间幂等、无 double-abandon。
  - `FlsSetValue` 失败时直接 `cev_rt_trap("FlsSetValue failed for allocator FLS")`。
- **回归验收**：`tests/run_runtime_tests.py` 新增跨平台压测：循环创建 2000 条外部 OS 线程，各执行 `cev_heap_alloc` / `cev_heap_free` 后直接退出（不手动 abandon），验证无崩溃、无 double-abandon、无堆泄漏。

---

## 二、待拍板项（设计讨论中）

### 4. 默认 Worker 数与阻塞线程池弹性策略（P1-01 及配置体系演进）
- **核心问题**：
  1. 当前默认异步 worker 固定为 `4`（`CEV_DEFAULT_WORKERS`）、默认阻塞池上限固定为 `16`（`CEV_DEFAULT_MAX_BLOCKING_THREADS`），无法按宿主机核数自适应，也无法满足 CPU 密集型 C 任务跑满全核的需求。
  2. 在专门线程内调用 `await.all` / `await.any`，子任务回到核心异步 worker 后再发起 `@offload` / `extern await fn` / `--io=offload` 时，若所有专门线程均停在 `cev_os_ded_wait()` 等待子任务，会撞上固定硬上限形成循环等待死锁。
- **已定方向（待下一阶段实现）**：
  - **异步 Core Workers**：`num_workers == 0` 按进程可用逻辑核数 `C`（含容器亲和掩码，夹紧 `>= 1`）自动设置。
  - **阻塞池双上限拆分（`soft_cap` / `hard_cap`）**：
    - `0` = 自动挡：`soft_cap = max(C, 4)`（常规并发排队门槛），`hard_cap = max(4 * C, 64)`（全员 `ded_wait` 饥饿环时的防死锁弹性上限）。
    - `hard_cap == soft_cap`：不预留弹性槽位，全员 `ded_wait` 形成死锁环时直接 `cev_rt_trap` 快速失败而非静默挂死。
    - 两者皆为 `UINT32_MAX`：完全不设人为上限（仅受 OS 线程/内存限制）。
  - **动态槽位与临时线程回收**：拆掉启动期定长 `blk_slots[max_blocking]` 数组，改为按需分配的动态槽位链表；超出常驻水位的临时线程在 `blk_cv` 上 `timedwait` 空闲超时（如 5s–10s）后自动 `cev_mi_thread_abandon_current()` 并退出回收。
  - **配置入口演进**：`CevRtConfig` 作为底层唯一真相源，未来通过 `cev.pkg` 字段在 hosted trampoline 中填入。
