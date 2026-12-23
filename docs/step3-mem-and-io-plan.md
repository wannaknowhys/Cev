# Step 3 实施规划：`std/mem` 显式内存分配器 → `CevIoReq` 通道与 `std/fs` 第一刀

> 创建日期：2026-12-23  
> 对应规格：`DESIGN.md` §11.5（`std/mem` 显式内存分配器）、§11.4（`CevIoReq` 通道与 `std/fs` 第一刀）  
> 实施顺序：**先补齐 `std/mem` 内存分配器底座（Phase A），再落地 `CevIoReq` 通道与 `std/fs` 第一刀（Phase B）**，使 `std/fs` 的 `direct: true` 对齐缓冲测试、后续 `std/net` 与标准容器从第一天起即建立在统一 `Allocator` 契约之上。

---

## 一、关键设计对齐结论

### 1. 底层异步挂起原语的定位（非反射，而是 Async Frame Intrinsic）

- 获取当前 frame 并将其挂起等待外部 CQE 的能力，本质上不是类型反射（Reflection），而是**语言级异步帧/续体原语（Async Frame / Continuation Intrinsic）**，对应 Zig 的 `@frame()` + `suspend`/`resume` 或 Rust 的 `Poll`/`Waker`。
- **为何不另设“提交但不睡觉”的 `@__io_spawn`**：
  - Cev 的并发心智模型是“一个并发任务 = 一个轻量 frame”。要发起不阻塞当前流程的并发 IO，语言层已有一等原语 `spawn`、`await.all(...)`、`await.any(...)`，无需在用户代码里退化回手动管理回调/状态机。
  - 真正需要“交出 `cur_frame` 并挂起等一条 `CevCqe` 回到 `frame->inbox`”的，是**叶子异步原语的实现层**（`std/fs`、`std/net`、`std/time` 或未来的底层异步驱动封装）。
- **分阶段演进**：
  - **第一刀（Step 3a）**：新增编译器底层内建 `@__io_submit(op, handle, buf_ptr, buf_len, offset)`（仅 `std/*` 包或内部测试使用），在 `mir_lower` / `codegen_ll` 直接降级为挂起点并调用 `cev_os_io_submit(w, frame, &req)`，CQE 返回后将 `(tag, payload)` 还原给调用方。
  - **后续演进**：待 `std/fs`、`std/net` 跑通并验证完 CQE/frame 生命周期边界后，再评估是否开放更通用的语言级低层原语（例如 `@suspend_cqe` / `std/sys` 专用通道）供第三方异步驱动（GPU/RDMA/自定义硬件）接入，避免过早把 `CevFrameHdr*` 裸指针固化为稳定公共 ABI。

### 2. `open` / `close` 走 offload 与 `File` 内嵌原子 `state`（全平台统一）

- **`File` 原子状态字是全平台统一方案（非 Win32 only）**：
  - Linux `io_uring`、POSIX `offload` 与 Windows `IOCP` 均存在“协程 A 在 `read_at`、协程 B 同时调 `close`”的并发竞态，且 `DESIGN.md §11.4` 要求全平台统一返回 `.Busy(0)`。
  - `File` 内部持有 `handle: i64`（关闭后置 `-1`）与原子 `state: u32`（低 31 位为 `inflight` 在飞计数，最高位 `0x8000_0000` 为 `CLOSING` 位）：
    - `read_at` / `write_at` 入口循环 CAS：若 `state & CLOSING != 0` 或 `handle == -1` 返回 `.Invalid(0)`；否则原子加 1，结束时（`defer`）原子减 1。
    - `close` 入口一次 CAS：仅当 `state == 0` 时原子置为 `CLOSING`，否则若 `state & CLOSING != 0` 返回 `.Invalid(0)`（防 double-close），若 `inflight > 0` 返回 `.Busy(0)`。
- **`open` / `close` 走 `extern await fn`（blocking offload 池）也是全平台通用第一刀**：
  - Windows IOCP 本身没有异步 `CreateFileW` / `CloseHandle`；POSIX 的 `open()` / `close()` 在 NFS 或慢盘上同样可能长时间阻塞线程，放入 blocking 线程池可保证绝不卡死核心异步 Worker。
  - 唯一的平台差异在 C 辅助层内部：Windows 下若当前 `CevRt` 激活了 IOCP 引擎，`open` 自动附加 `FILE_FLAG_OVERLAPPED` 并调用 `CreateIoCompletionPort` 绑定到 `rt` 的完成端口；Linux `io_uring` 无需绑定 fd（未来如需把 `openat`/`close` 也塞入 `io_uring` SQE，属纯内部优化，不改变 `std/fs` API）。

### 3. `buf.len` 边界策略（绝不静默丢弃）

- **`buf.len == 0`**：先校验句柄有效（已关闭返回 `.Invalid(0)`），有效句柄直接返回 `.Ok(0)`，不发底层内核 op（规避不同文件系统在 `O_DIRECT` + 0 字节下的差异）。
- **`buf.len > 0x7ffff000`（单次内核上限 2 GiB - 4 KiB）**：
  - 遵循 Rust `FileExt::read_at`/`write_at` 与 Zig `File.pread`/`pwrite` 行业惯例：底层单次原语 `read_at` / `write_at` 将本次提交给内核的长度 clamp 到 `0x7ffff000`，并**把本次实际读/写字节数通过 `.Ok(n)` 返回给调用方**（属于正常短读/短写，绝不静默丢弃或谎报完成）。
  - 同时在 `std/fs` 第一刀直接提供循环封装 **`read_exact_at`** 与 **`write_all_at`**，帮助需要整块读满/写完的调用方自动循环推进偏移与切片，直到写完或遇到 EOF/错误。

### 4. `std/fs` 第一刀公开 API 汇总

- 类型：`pub enum IoError { NotFound: i32, Permission: i32, Busy: i32, Invalid: i32, Other: i32 }`、`pub enum OpenMode { ReadOnly, WriteCreateTrunc, ReadWriteCreate }`、`pub struct OpenOptions { mode: OpenMode, direct: bool, write_through: bool }`、`pub struct File`（内部字段私有，外部不透明）。
- 函数：
  - `pub fn open(path: str, opts: OpenOptions) File ! IoError`
  - `pub fn open_mode(path: str, mode: OpenMode) File ! IoError`
  - `pub fn read_at(f: .* File, buf: [] u8, offset: u64) usize ! IoError`
  - `pub fn write_at(f: .* File, buf: [] const u8, offset: u64) usize ! IoError`
  - `pub fn read_exact_at(f: .* File, buf: [] u8, offset: u64) void ! IoError`
  - `pub fn write_all_at(f: .* File, buf: [] const u8, offset: u64) void ! IoError`
  - `pub fn close(f: .* File) void ! IoError`

---

## 二、Phase A：`std/mem` 显式内存分配器（先做）

采用清晰的三层架构，将“平台相关拿大块”与“平台无关切内存”彻底解耦：
1. **底座层（平台相关 · 拿对齐大块）**：仅负责向 OS 申请/归还对齐页块（Win32 `VirtualAlloc`/`VirtualFree` 天然 64 KiB 对齐；POSIX `mmap`/`munmap` 通过过分配 + 裁边保证任意 2 的幂大对齐；`--freestanding` 零 OS 依赖）。
2. **切分层（100% 平台无关 · 切内存）**：不碰任何 OS API，只消费底座大块或上游 `Allocator`：
   - `FixedBufferAllocator`（纯 Cev，从 `[] u8` 切，freestanding 直接可用）；
   - `ArenaAllocator`（纯 Cev，从任意上游 `Allocator` 拿块再 bump 切）；
   - `MiAllocator`（纯 C11 自写 `runtime/cev_alloc.c`，约 500–700 行、零 CRT 依赖，借鉴 Microsoft mimalloc 三骨干但不搬运上游耦合源码）。
3. **接口层（`std/mem` `Allocator` 胖句柄）**：`{ ctx, vtable{alloc, resize, free} }`，向上统一服务 `std/fs` 与标准容器。

目录：`std/mem/`（`cev.pkg`、`allocator.cev`、`fixed_buffer.cev`、`arena.cev`，Phase A2 增补 `page_*.cev` 与 `runtime/cev_alloc.c`）。

### Phase A1：接口层 + 基础无锁/无 OS 分配器（freestanding 兼容）

1. **核心类型与错误**（`std/mem/allocator.cev`）：
   - `pub enum AllocError { OutOfMemory, InvalidAlign }`
   - `pub struct AllocatorVTable`：
     - `alloc: sync fn(.* void, usize, usize) ([] u8) ! AllocError`（注：若 `sync fn` 指针返回 `([] u8) ! AllocError` 在当前 sema/codegen 存在 ABI 限制，先补齐或以 `.* u8` + 顶层 `Allocator` 包装函数返回 `([] u8) ! AllocError`——动工前实测确认并优先保持 `Allocator` 公开方法签名为 `([] u8) ! AllocError`）
     - `resize: sync fn(.* void, [] u8, usize, usize) bool`
     - `free: sync fn(.* void, [] u8, usize)`
   - `pub struct Allocator { ctx: .* void, vtable: .* const AllocatorVTable }`
   - 便捷方法：`alloc(a: Allocator, len: usize, align: usize) ([] u8) ! AllocError`、`alloc_bytes(a: Allocator, len: usize) ([] u8) ! AllocError`、`resize(...)`、`free(...)`、`zero(buf: [] u8)`、`copy(dst: [] u8, src: [] const u8)`。
   - 对齐算术：`is_power_of_two(n: usize) bool`、`align_forward(addr: usize, align: usize) usize`、`align_backward(addr: usize, align: usize) usize`。
2. **`FixedBufferAllocator`**（`std/mem/fixed_buffer.cev`）：
   - 基于调用方传入的 `[] u8`（栈数组或静态数组）做对齐 bump 分配，支持尾部块原地 `resize` / `free` 与整体 `reset()`；零 OS 依赖，兼容 `--freestanding`。
3. **`ArenaAllocator`**（`std/mem/arena.cev`）：
   - 挂接任意上游 `child: Allocator`，按块链式 bump 分配，支持 `reset()`（保留首块复用或全部归还）与 `deinit()` 一次性释放全部块。
4. **冻结契约与验收测试（Phase A1）**：
   - **冻结契约**：`Allocator` 默认不承诺并发安全（`FixedBufferAllocator` / `ArenaAllocator` 可随单 async frame 安全跨 worker 迁移，但禁止无同步并发调用；`PageAllocator` / `MiAllocator` 并发安全）；`resize` 严格仅做原地伸缩；`align_forward` 溢出 trap、`align_forward_checked` 返回 `usize ! AllocError`。
   - **功能与 Freestanding 测试**：`tests/e2e/lang/38_std_mem_allocators.cev`（对齐/OOM/`resize`/`free`/`reset`/`deinit` 零泄漏）、`tests/e2e/compiler/39_std_mem_freestanding.cev`（`--freestanding` 零 `@cev_rt_`/`@cev_os_` 符号）。
   - **可复用 Property Fuzz Harness**：`tests/e2e/lang/40_std_mem_property_fuzz.cev`（确定性 PRNG 随机 `alloc`/`resize`/`free`/`reset` 序列 + 影子存活表校验 5 条不变量：对齐、区间互不重叠、字节模式完整性、OOM/非法对齐不破坏状态、`deinit` 零泄漏；Phase A2 直接复用同一 harness 测 `PageAllocator` 与 `MiAllocator`）。

### Phase A2：`PageAllocator` + 精简 mimalloc 三骨干默认分配器

1. **`PageAllocator`**（`std/mem/page_win32.cev`、`std/mem/page_posix.cev` + `runtime/` 极简 OS 页桥接）：
   - Windows 走 `VirtualAlloc(MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)` / `VirtualFree(MEM_RELEASE)`；
   - POSIX 走 `mmap(PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS)` / `munmap`；
   - 支持超大对齐（如 64 KiB 段对齐 / 4 KiB Direct I/O 对齐），通过过分配 + 裁剪或记录段基址实现跨平台精确对齐页分配。
2. **精简 mimalloc 三骨干分配器（`MiAllocator` / `GeneralPurposeAllocator`）**（完整保留 MIT License 归属声明）：
   - 架构目标：~500–800 行，无全局 `malloc` 劫持、无 guard page / NUMA / C++ 包袱：
     1. **64 KiB 段对齐页头（Segment Alignment）**：以 64 KiB 对齐边界向 `PageAllocator` 申请段，通过 `addr & ~(65536 - 1)` O(1) 定位页头，零全局哈希表；
     2. **线程局部页（Thread-Local Page）+ Size Class 分片**（8B..8KiB 离散档位，超 8KiB 直接透传 `PageAllocator`）：本线程 alloc / free 零锁；
     3. **三链表模型（`free` / `local_free` / 原子无锁 `thread_free` LIFO）**：跨线程 `free` 仅用 `@atomic_cas` 挂入页的 `thread_free`，由所属线程在 `free` 耗尽时一次性 `@atomic_swap` 回收；
   - 与 `Allocator` 接口无缝对接，作为托管程序的默认通用堆分配器；同时直接支持 `std/fs` `direct: true` 的 4096B 对齐缓冲分配与释放。
3. **对照参照与高规格验收测试（Phase A2）**：
   - **对照上游 mimalloc（仅本地临时参考与 oracle，不入库源码）**：浅克隆 `microsoft/mimalloc` 边对照边实现 `runtime/cev_alloc.c`（重点校验 `thread_free` 无锁 LIFO/ABA、页退役时机、size-class 边界、大块/超大对齐透传、`Debug` 填充与 double-free 检测）。
   - **复用 A1 Property Harness + Sanitizers + 多线程压测**：
     - 复用 `std/mem` property fuzz harness 验证 `PageAllocator` 与 `MiAllocator`；
     - 在 Linux 下对 `runtime/cev_alloc.c` 启用 Clang **ASan / UBSan / TSan** 跑随机序列影子模型与 `test-stress` 风格多线程跨线程分配/转移/释放压测；
     - **与上游 mimalloc 做三项对照**：① 正确性 oracle（同随机序列零崩/零踩内存）；② 病理吞吐下限检测（防 20x 级退化）；③ RSS 占用量化（完整性能 benchmark 留待 Phase B `std/fs` 真实 IO 负载）。

---

## 三、Phase B：Step 3 `CevIoReq` 通道与 `std/fs` 第一刀（分 3 小步提交）

### Step 3a：`CevIoReq` 通道 + `offload` 引擎 + `@__io_submit` + `std/fs` 第一刀

1. **Runtime 通用 IO 通道（`runtime/cev_rt.h`, `runtime/cev_os.c`, `runtime/cev_rt.ll`）**：
   - 定义 `CevIoOp`（`CEV_IO_OP_READ_AT = 1`, `CEV_IO_OP_WRITE_AT = 2`）与 `CevIoReq`（`op`, `handle`, `buf`, `len`, `offset`）。
   - 新增 rt-machine 钩子 `cev_os_io_submit(CevWorker *w, void *frame, const CevIoReq *req)`：
     - 提交前递增 `rt->active_tasks`（满足不变量 ③：drain 计数包含在飞 IO）；
     - `offload` 引擎下复用 blocking 线程池执行 `pread` / `pwrite`（POSIX）或 `ReadFile` / `WriteFile` with `OVERLAPPED.Offset`（Windows），完成后通过 `cev_rt_dedicated_complete_thunk`（或专用 `cev_rt_io_complete`）向 `frame->inbox` 投递 CQE（`tag = 0` + `payload[0] = bytes`，或 `tag = os_err`）并递减 `active_tasks`（满足不变量 ①②）。
   - 接线 `CevRtStats.io_engine_active` 与 `io_offload_ops`。
2. **编译器挂起原语（`compiler/core/sema.c`, `mir_lower.c`, `codegen_ll.c`）**：
   - 新增 `@__io_submit(op: u32, handle: i64, buf_ptr: .* const void, buf_len: usize, offset: u64)` 挂起内建（返回内部结果结构或通过 `CevCqe` 解出 `(is_err, bytes_or_errno)`），复用现有挂起点状态机生成逻辑。
3. **`std/fs` 第一刀（`std/fs/cev.pkg`, `fs.cev`, `fs_win32.cev`, `fs_posix.cev`）**：
   - 完整实现 `open`、`open_mode`、`read_at`、`write_at`、`read_exact_at`、`write_all_at`、`close`；
   - UTF-8 路径校验（含内嵌 `\0` 与非法 UTF-8 拒为 `.Invalid(0)`），Win32 转 UTF-16 调 `CreateFileW`，POSIX 补 NUL 调 `open`；
   - `direct: true`（`O_DIRECT` / `FILE_FLAG_NO_BUFFERING` / `F_NOCACHE`）与 `write_through: true`（`O_DSYNC` / `FILE_FLAG_WRITE_THROUGH`）不静默降级；
   - OS 错误码精确映射到 `IoError` 5 kind + 原始 `i32` 载荷。
4. **验收测试（Step 3a，Win + Alpine 双平台）**：
   - 读写往返、显式 offset 乱序并发 `read_at`/`write_at`、`read_exact_at`/`write_all_at`、`buf.len == 0` 行为、double-close / close 后读写返回 `.Invalid`、在飞 IO 期间 `close` 返回 `.Busy(0)`、使用 `std/mem` 4096B 对齐缓冲测试 `direct: true`、非法 UTF-8 / 不存在文件错误码映射、`CevRtStats.io_engine_active == OFFLOAD` 且 `io_offload_ops > 0`、`spawn` 在飞 IO 的 drain 汇合与紧急信号退出。

### Step 3b：Linux raw-syscall `io_uring` 引擎 + POSIX `eventfd` 去轮询

1. **零 `liburing.so` 依赖 raw-syscall `io_uring`**（`runtime/cev_os.c`）：
   - 仅用 `<linux/io_uring.h>` + `syscall(__NR_io_uring_setup / _enter / _register)` + `mmap` 映射 SQ/CQ 环；
   - `cev_rt_init()` 启动期探测：`--io=auto` 下遇 `ENOSYS`/`EPERM`/`EACCES` 自动降级至 `offload` 并记录 `io_engine_active = OFFLOAD`；`--io=io_uring` 显式指定时失败直接报错退出；
   - 专用 IO 收割线程（或与 `eventfd` 集成唤醒），收割 CQE 后投递回 `CevRt` CQ 并唤醒核心 Worker，累加 `io_uring_ops`。
2. **消除 POSIX worker park 20ms 轮询**：
   - Linux 侧以 `eventfd` + `poll`/`io_uring`（通用 POSIX 用 self-pipe）替代 20ms `CLOCK_MONOTONIC` timedwait，信号处理器向 pipe/eventfd 写 1 字节即可 async-signal-safe 立即唤醒。
3. **CLI 放开 `--io=io_uring`**（`compiler/cli/driver.c`），在 Alpine Linux 实测 `--io=auto`、`--io=io_uring`、`--io=offload` 三模式全套 `std/fs` 与紧急信号用例。

### Step 3c：Windows IOCP 引擎

1. **Windows IOCP 完成引擎**（`runtime/cev_os.c`）：
   - `cev_rt_init()` 创建完成端口 `CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0)` 并按需启动专用 IOCP 收割线程（`GetQueuedCompletionStatus`）；
   - `std/fs` Win32 `open` 检测到 `io_engine_active == IOCP` 时自动附加 `FILE_FLAG_OVERLAPPED` 并绑定句柄至该完成端口；
   - `cev_os_io_submit` 分配单次 `OVERLAPPED` 请求包发起异步 `ReadFile`/`WriteFile`（正确处理同步立即完成 `ERROR_IO_PENDING` vs `TRUE` 两种路径，确保恰好一次 completion），累加 `io_iocp_ops`；
   - 正常退出在 `active_tasks == 0` 后由 `PostQueuedCompletionStatus` 通知收割线程优雅退出；紧急退出 hosted 走 `_exit(128+sig)` 不取消内核 op。
2. **CLI 放开 `--io=iocp`**（`compiler/cli/driver.c`），在 Windows 实测 `--io=auto`、`--io=iocp`、`--io=offload` 三模式全套 `std/fs` 与紧急信号用例。
