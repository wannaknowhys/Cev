/*
 * Internal platform definitions, ABI static assertions, synchronization
 * primitives, and runtime state structures shared across runtime/os/ modules.
 */
#ifndef CEV_OS_INTERNAL_H
#define CEV_OS_INTERNAL_H

/*
 * Hosted runtime orthogonal selection axes (DESIGN.md section 11.4):
 * Axis 1 - Platform backend (--runtime=auto|posix|win32|none):
 *   threads, park/wake, page allocator, OS signals, timer base.
 * - CEV_RT_BACKEND_AUTO (default): selects Win32 on Windows, POSIX on Unix.
 * - CEV_RT_BACKEND_POSIX: explicit POSIX platform backend.
 * - CEV_RT_BACKEND_WIN32: explicit Win32 platform backend.
 *
 * Axis 2 - Async IO completion engine (--io=auto|io_uring|iocp|offload):
 * - CEV_IO_ENGINE_AUTO (default): binary-redistribution mode. Linux uses
 *   raw-syscall io_uring (zero liburing.so) with offload fallback probed at
 *   startup in cev_rt_init(); Windows uses native IOCP with offload fallback.
 * - CEV_IO_ENGINE_IO_URING: strict Linux io_uring with no fallback.
 * - CEV_IO_ENGINE_IOCP: strict Windows IOCP engine.
 * - CEV_IO_ENGINE_OFFLOAD: portable blocking offload pool fallback.
 */
#define CEV_RT_BACKEND_AUTO  0
#define CEV_RT_BACKEND_POSIX 1
#define CEV_RT_BACKEND_WIN32 2

#ifndef CEV_RT_BACKEND
#define CEV_RT_BACKEND CEV_RT_BACKEND_AUTO
#endif

#define CEV_IO_ENGINE_AUTO     0
#define CEV_IO_ENGINE_IO_URING 1
#define CEV_IO_ENGINE_IOCP     2
#define CEV_IO_ENGINE_OFFLOAD  3

#ifndef CEV_IO_ENGINE
#define CEV_IO_ENGINE CEV_IO_ENGINE_AUTO
#endif

#if defined(_WIN32)
#if CEV_RT_BACKEND == CEV_RT_BACKEND_POSIX
#error "CEV_RT_BACKEND_POSIX is not supported on Windows"
#endif
#if CEV_IO_ENGINE == CEV_IO_ENGINE_IO_URING
#error "CEV_IO_ENGINE_IO_URING is only supported on Linux"
#endif
#else
#if CEV_RT_BACKEND == CEV_RT_BACKEND_WIN32
#error "CEV_RT_BACKEND_WIN32 is only supported on Windows"
#endif
#if CEV_IO_ENGINE == CEV_IO_ENGINE_IOCP
#error "CEV_IO_ENGINE_IOCP is only supported on Windows"
#endif
#if CEV_IO_ENGINE == CEV_IO_ENGINE_IO_URING && !defined(__linux__)
#error "CEV_IO_ENGINE_IO_URING is only supported on Linux"
#endif
#endif

#if defined(_WIN32)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/mman.h>
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif
#include <poll.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h>
#endif
#if defined(__linux__)
#include <sched.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#endif
#endif

/*
 * Linux raw-syscall io_uring UAPI definitions (zero liburing, zero linux-headers).
 * Unified syscall numbers (425/426) and ABI layout are stable since Linux 5.6+.
 */
#if defined(__linux__)
#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup 425
#endif
#ifndef __NR_io_uring_enter
#define __NR_io_uring_enter 426
#endif
#define CEV_IORING_OFF_SQ_RING      0ULL
#define CEV_IORING_OFF_CQ_RING      0x8000000ULL
#define CEV_IORING_OFF_SQES         0x10000000ULL
#define CEV_IORING_FEAT_SINGLE_MMAP (1u << 0)
#define CEV_IORING_ENTER_GETEVENTS  (1u << 0)
#define CEV_IORING_OP_POLL_ADD      6u
#define CEV_IORING_OP_READ          22u
#define CEV_IORING_OP_WRITE         23u

typedef struct CevIoSqringOffsets {
    uint32_t head;
    uint32_t tail;
    uint32_t ring_mask;
    uint32_t ring_entries;
    uint32_t flags;
    uint32_t dropped;
    uint32_t array;
    uint32_t resv1;
    uint64_t user_addr;
} CevIoSqringOffsets;

typedef struct CevIoCqringOffsets {
    uint32_t head;
    uint32_t tail;
    uint32_t ring_mask;
    uint32_t ring_entries;
    uint32_t overflow;
    uint32_t cqes;
    uint32_t flags;
    uint32_t resv1;
    uint64_t user_addr;
} CevIoCqringOffsets;

typedef struct CevIoUringParams {
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t flags;
    uint32_t sq_thread_cpu;
    uint32_t sq_thread_idle;
    uint32_t features;
    uint32_t wq_fd;
    uint32_t resv[3];
    CevIoSqringOffsets sq_off;
    CevIoCqringOffsets cq_off;
} CevIoUringParams;

typedef struct CevIoUringSqe {
    uint8_t opcode;
    uint8_t flags;
    uint16_t ioprio;
    int32_t fd;
    uint64_t off;
    uint64_t addr;
    uint32_t len;
    uint32_t op_flags;
    uint64_t user_data;
    uint16_t buf_index;
    uint16_t personality;
    int32_t splice_fd_in;
    uint64_t pad[2];
} CevIoUringSqe;

typedef struct CevIoUringCqe {
    uint64_t user_data;
    int32_t res;
    uint32_t flags;
} CevIoUringCqe;

_Static_assert(sizeof(CevIoUringParams) == 120, "CevIoUringParams must be 120 bytes");
_Static_assert(sizeof(CevIoUringSqe) == 64, "CevIoUringSqe must be 64 bytes");
_Static_assert(sizeof(CevIoUringCqe) == 16, "CevIoUringCqe must be 16 bytes");
#endif

#include "cev_rt.h"

#include <limits.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Verify ABI struct sizes and offsets match compiler/core/rt_abi.h byte-for-byte. */
_Static_assert(sizeof(void *) == 8, "cev_rt baseline requires 64-bit pointers");
_Static_assert(sizeof(CevSqe) == 64, "CevSqe must be 64 bytes");
_Static_assert(offsetof(CevSqe, target) == 8, "CevSqe.target offset");
_Static_assert(offsetof(CevSqe, user_data) == 16, "CevSqe.user_data offset");
_Static_assert(offsetof(CevSqe, aux) == 24, "CevSqe.aux offset");
_Static_assert(offsetof(CevSqe, args) == 32, "CevSqe.args offset");

_Static_assert(sizeof(CevCqe) == 32, "CevCqe must be 32 bytes");
_Static_assert(offsetof(CevCqe, tag) == 8, "CevCqe.tag offset");
_Static_assert(offsetof(CevCqe, flags) == 12, "CevCqe.flags offset");
_Static_assert(offsetof(CevCqe, slot) == 14, "CevCqe.slot offset");
_Static_assert(offsetof(CevCqe, payload) == 16, "CevCqe.payload offset");

_Static_assert(sizeof(CevFrameHdr) == 64, "CevFrameHdr must be 64 bytes");
_Static_assert(offsetof(CevFrameHdr, step_fn) == 0, "CevFrameHdr.step_fn offset");
_Static_assert(offsetof(CevFrameHdr, parent) == 8, "CevFrameHdr.parent offset");
_Static_assert(offsetof(CevFrameHdr, next_ready) == 16, "CevFrameHdr.next_ready offset");
_Static_assert(offsetof(CevFrameHdr, ip) == 24, "CevFrameHdr.ip offset");
_Static_assert(offsetof(CevFrameHdr, size_class) == 28, "CevFrameHdr.size_class offset");
_Static_assert(offsetof(CevFrameHdr, flags) == 29, "CevFrameHdr.flags offset");
_Static_assert(offsetof(CevFrameHdr, parent_slot) == 30, "CevFrameHdr.parent_slot offset");
_Static_assert(offsetof(CevFrameHdr, inbox) == 32, "CevFrameHdr.inbox offset");
_Static_assert(sizeof(CevMboxNode) == 64, "CevMboxNode must be 64 bytes");
_Static_assert(offsetof(CevMboxNode, freelist_next) == 16, "CevMboxNode.freelist_next offset");
_Static_assert(offsetof(CevMboxNode, size_class) == 28, "CevMboxNode.size_class offset");
_Static_assert(offsetof(CevMboxNode, cqe) == 32, "CevMboxNode.cqe offset");
_Static_assert(sizeof(CevReentrantHdr) == 32, "CevReentrantHdr must be 32 bytes");
_Static_assert(offsetof(CevReentrantHdr, mbox_head) == 0, "CevReentrantHdr.mbox_head offset");
_Static_assert(offsetof(CevReentrantHdr, local_queue) == 8, "CevReentrantHdr.local_queue offset");

_Static_assert(sizeof(CevRing) == 128, "CevRing must be 128 bytes");
_Static_assert(offsetof(CevRing, slots) == 0, "CevRing.slots offset");
_Static_assert(offsetof(CevRing, seqs) == 8, "CevRing.seqs offset");
_Static_assert(offsetof(CevRing, mask) == 16, "CevRing.mask offset");
_Static_assert(offsetof(CevRing, elem_size) == 24, "CevRing.elem_size offset");
_Static_assert(offsetof(CevRing, enqueue_pos) == 32, "CevRing.enqueue_pos offset");
_Static_assert(offsetof(CevRing, dequeue_pos) == 64, "CevRing.dequeue_pos offset");

_Static_assert(sizeof(CevWorker) == 256, "CevWorker must be 256 bytes");
_Static_assert(offsetof(CevWorker, rt) == 0, "CevWorker.rt offset");
_Static_assert(offsetof(CevWorker, worker_id) == 8, "CevWorker.worker_id offset");
_Static_assert(offsetof(CevWorker, cq_budget_rem) == 12, "CevWorker.cq_budget_rem offset");
_Static_assert(offsetof(CevWorker, freelists) == 16, "CevWorker.freelists offset");
_Static_assert(offsetof(CevWorker, slice_budget) == 64, "CevWorker.slice_budget offset");
_Static_assert(offsetof(CevWorker, is_dedicated) == 68, "CevWorker.is_dedicated offset");
_Static_assert(offsetof(CevWorker, deadline_ticks) == 72, "CevWorker.deadline_ticks offset");
_Static_assert(offsetof(CevWorker, frames_allocated) == 80, "CevWorker.frames_allocated offset");
_Static_assert(offsetof(CevWorker, frames_freed) == 88, "CevWorker.frames_freed offset");
_Static_assert(offsetof(CevWorker, steps_executed) == 96, "CevWorker.steps_executed offset");
_Static_assert(offsetof(CevWorker, sqes_pushed) == 104, "CevWorker.sqes_pushed offset");
_Static_assert(offsetof(CevWorker, cqes_pushed) == 112, "CevWorker.cqes_pushed offset");
_Static_assert(offsetof(CevWorker, preemptions) == 120, "CevWorker.preemptions offset");
_Static_assert(offsetof(CevWorker, scratch_sqe) == 128, "CevWorker.scratch_sqe offset");
_Static_assert(offsetof(CevWorker, scratch_cqe) == 192, "CevWorker.scratch_cqe offset");
_Static_assert(offsetof(CevWorker, fast_calls) == 224, "CevWorker.fast_calls offset");
_Static_assert(offsetof(CevWorker, fast_returns) == 232, "CevWorker.fast_returns offset");
_Static_assert(offsetof(CevWorker, fast_yields) == 240, "CevWorker.fast_yields offset");

_Static_assert(sizeof(CevRt) == 384, "CevRt must be 384 bytes");
_Static_assert(offsetof(CevRt, sq) == 0, "CevRt.sq offset");
_Static_assert(offsetof(CevRt, cq) == 128, "CevRt.cq offset");
_Static_assert(offsetof(CevRt, active_tasks) == 256, "CevRt.active_tasks offset");
_Static_assert(offsetof(CevRt, parked_workers) == 264, "CevRt.parked_workers offset");
_Static_assert(offsetof(CevRt, shutdown) == 268, "CevRt.shutdown offset");
_Static_assert(offsetof(CevRt, overflow_count) == 272, "CevRt.overflow_count offset");
_Static_assert(offsetof(CevRt, num_workers) == 276, "CevRt.num_workers offset");
_Static_assert(sizeof(CevRtConfig) == 44, "CevRtConfig size must match codegen_ll.c");
_Static_assert(offsetof(CevRt, workers) == 280, "CevRt.workers offset");
_Static_assert(offsetof(CevRt, os_state) == 288, "CevRt.os_state offset");
_Static_assert(offsetof(CevRt, root_done) == 296, "CevRt.root_done offset");
_Static_assert(offsetof(CevRt, slice_ticks) == 304, "CevRt.slice_ticks offset");
_Static_assert(offsetof(CevRt, root_cqe) == 320, "CevRt.root_cqe offset");

/*
 * Runtime statistics toggle.
 * Public ABI structs (CevWorker, CevRt, CevRtConfig, CevRtStats) and the
 * exported cev_rt_get_stats() symbol remain byte-for-byte identical regardless
 * of CEV_RT_STATS so executables and shared libraries built with different
 * stats settings remain ABI-compatible on Windows and POSIX.
 */
#ifndef CEV_RT_STATS
#define CEV_RT_STATS 1
#endif

#if CEV_RT_STATS
/* Single-writer relaxed increment: zero lock prefix on x86-64/ARM64, race-free under C11/TSan. */
#define CEV_STAT_INC_LOCAL(field)                                                      \
    do {                                                                               \
        uint64_t _cev_v = atomic_load_explicit((_Atomic uint64_t *)&(field),           \
                                               memory_order_relaxed);                  \
        atomic_store_explicit((_Atomic uint64_t *)&(field), _cev_v + 1u,               \
                              memory_order_relaxed);                                   \
    } while (0)
#define CEV_STAT_READ_LOCAL(field)                                                     \
    atomic_load_explicit((_Atomic uint64_t *)&(field), memory_order_relaxed)
#else
#define CEV_STAT_INC_LOCAL(field) ((void)0)
#define CEV_STAT_READ_LOCAL(field) ((uint64_t)0u)
#endif

#define CEV_SLAB_CHUNK_BYTES 65536u
#define CEV_DEFAULT_WORKERS 4u
#define CEV_DEFAULT_SQ_CAP 1024u

static const size_t k_slab_sizes[CEV_SLAB_CLASSES] = {
    64u, 128u, 256u, 512u, 1024u, 2048u
};

typedef struct CevSlabChunk {
    struct CevSlabChunk *next;
    void *memory;
} CevSlabChunk;

#if defined(_WIN32)
typedef SRWLOCK CevMutex;
typedef CONDITION_VARIABLE CevCond;
typedef HANDLE CevThread;

static void cev_mutex_init(CevMutex *m) { InitializeSRWLock(m); }
static void cev_mutex_destroy(CevMutex *m) { (void)m; }
static void cev_mutex_lock(CevMutex *m) { AcquireSRWLockExclusive(m); }
static void cev_mutex_unlock(CevMutex *m) { ReleaseSRWLockExclusive(m); }

static void cev_cond_init(CevCond *c) { InitializeConditionVariable(c); }
static void cev_cond_destroy(CevCond *c) { (void)c; }
static void cev_cond_signal(CevCond *c) { WakeConditionVariable(c); }
static void cev_cond_broadcast(CevCond *c) { WakeAllConditionVariable(c); }
static void cev_cond_wait(CevCond *c, CevMutex *m) {
    SleepConditionVariableSRW(c, m, INFINITE, 0);
}
static void cev_cond_timedwait_ms(CevCond *c, CevMutex *m, uint32_t ms) {
    SleepConditionVariableSRW(c, m, (DWORD)ms, 0);
}
#else
typedef pthread_mutex_t CevMutex;
typedef pthread_cond_t CevCond;
typedef pthread_t CevThread;

static void cev_mutex_init(CevMutex *m) { pthread_mutex_init(m, NULL); }
static void cev_mutex_destroy(CevMutex *m) { pthread_mutex_destroy(m); }
static void cev_mutex_lock(CevMutex *m) { pthread_mutex_lock(m); }
static void cev_mutex_unlock(CevMutex *m) { pthread_mutex_unlock(m); }

static void cev_cond_init(CevCond *c) {
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
    pthread_condattr_t attr;
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(c, &attr);
    pthread_condattr_destroy(&attr);
#else
    pthread_cond_init(c, NULL);
#endif
}
static void cev_cond_destroy(CevCond *c) { pthread_cond_destroy(c); }
static void cev_cond_signal(CevCond *c) { pthread_cond_signal(c); }
static void cev_cond_broadcast(CevCond *c) { pthread_cond_broadcast(c); }
static void cev_cond_wait(CevCond *c, CevMutex *m) { pthread_cond_wait(c, m); }
static void cev_cond_timedwait_ms(CevCond *c, CevMutex *m, uint32_t ms) {
    struct timespec ts;
#if defined(__APPLE__)
    /* macOS lacks pthread_condattr_setclock(CLOCK_MONOTONIC); use relative wait
     * so timer wakeups are immune to wall-clock/NTP jumps. */
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    pthread_cond_timedwait_relative_np(c, m, &ts);
#else
#if defined(CLOCK_MONOTONIC)
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    ts.tv_sec += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(c, m, &ts);
#endif
}
#endif

typedef enum CevBlkJobKind {
    CEV_BLK_SQE = 0,
    CEV_BLK_THUNK = 1,
    CEV_BLK_IO = 2
} CevBlkJobKind;

typedef struct CevBlkJob {
    struct CevBlkJob *next;
    CevBlkJobKind kind;
    CevSqe sqe;
    void *caller_frame;
    CevOffloadThunkFn thunk;
    void *args_ptr;
    CevIoReq io_req;
} CevBlkJob;

typedef struct CevBlkSlot {
    CevWorker worker;            /* MUST be first: 64-byte aligned for O(1) CevWorker* -> CevBlkSlot* */
    struct CevBlkSlot *prev;
    struct CevBlkSlot *next;
    CevThread thread;
    CevMutex mbox_lock;
    CevCond mbox_cv;
    _Atomic(void *) waiting_frame;
    CevCqe mbox_cqe;
    int mbox_has_cqe;
} CevBlkSlot;

typedef struct CevTimerEntry {
    uint64_t deadline_ticks;
    void *frame;
} CevTimerEntry;

typedef struct CevOsState {
    CevMutex park_lock;
    CevCond park_cv;
    CevMutex aux_lock;

    CevSlabChunk *chunks_head;
    uint64_t slab_chunks_allocated;

    CevFrameHdr *ov_head;
    CevFrameHdr *ov_tail;
    uint64_t overflow_pushes;

    uint64_t host_frames_allocated;
    uint64_t host_sqes_pushed;

    CevThread *threads;
    uint32_t worker_stack_size;
    uint32_t blocking_stack_size;

    /* Instance-scoped lazy dedicated blocking thread pool. */
    CevMutex blk_lock;
    CevCond blk_cv;
    CevCond blk_done_cv;
    CevBlkJob *blk_head;
    CevBlkJob *blk_tail;
    CevBlkSlot *blk_slots_head;
    CevBlkSlot *blk_slots_tail;
    uint32_t blk_soft_cap;
    uint32_t blk_hard_cap;
    uint32_t blk_idle_timeout_ms;
    uint32_t blk_next_worker_id;
    uint32_t blk_live;
    uint32_t blk_idle;
    uint32_t blk_waiting;
    uint32_t blk_queued;
    uint64_t blk_total_spawned;
    int blk_shutdown;
    uint64_t offload_jobs_executed;
#if CEV_RT_STATS
    uint64_t blk_retired_frames_allocated;
    uint64_t blk_retired_frames_freed;
    uint64_t blk_retired_steps_executed;
    uint64_t blk_retired_sqes_pushed;
    uint64_t blk_retired_cqes_pushed;
    uint64_t blk_retired_fast_calls;
    uint64_t blk_retired_fast_returns;
    uint64_t blk_retired_fast_yields;
#endif

    /* Instance-scoped lazy async timer min-heap thread. */
    CevMutex timer_lock;
    CevCond timer_cv;
    CevTimerEntry *timer_heap;
    size_t timer_count;
    size_t timer_cap;
    CevThread timer_thread;
    CevWorker *timer_worker;
    int timer_started;
    int timer_shutdown;

    /* Non-zero emergency signal exit code (0 = normal shutdown). */
    int32_t emergency_exit_code;

    /* Intrusive LIFO stack of initialized packages' fini() hooks (aux_lock). */
    CevPkgFiniNode *fini_head;

    /* Orthogonal process-ownership & emergency grace configuration. */
    uint32_t install_signal_handlers;
    uint32_t emergency_grace_ms;
#if !defined(_WIN32)
    int sig_pipe[2];
    CevThread sig_watcher_thread;
    int sig_watcher_started;
#endif

    /* IO engine observability (DESIGN.md section 11.4). */
    uint32_t io_engine_active;
    uint64_t io_uring_ops;
    uint64_t io_iocp_ops;
    uint64_t io_offload_ops;

#if defined(_WIN32)
    /* Windows native IOCP state (lazily spawns poller thread on first IO). */
    HANDLE iocp_handle;
    CevMutex iocp_lock;
    CevThread iocp_poller_thread;
    CevWorker *iocp_poller_worker;
    int iocp_poller_started;
#endif

#if defined(__linux__)
    /* Linux raw-syscall io_uring state (lazily spawns poller thread on first IO). */
    int uring_fd;
    int uring_wake_efd;
    void *uring_sq_ring;
    size_t uring_sq_ring_sz;
    void *uring_cq_ring;
    size_t uring_cq_ring_sz;
    int uring_single_mmap;
    CevIoUringSqe *uring_sqes;
    size_t uring_sqes_sz;
    uint32_t *uring_sq_head;
    uint32_t *uring_sq_tail;
    uint32_t *uring_sq_mask;
    uint32_t *uring_sq_entries;
    uint32_t *uring_sq_array;
    uint32_t *uring_cq_head;
    uint32_t *uring_cq_tail;
    uint32_t *uring_cq_mask;
    CevIoUringCqe *uring_cqes;
    CevMutex uring_sq_lock;
    CevThread uring_poller_thread;
    CevWorker *uring_poller_worker;
    int uring_poller_started;
    int32_t uring_shutdown;
#endif
} CevOsState;

/*
 * Runtime internal allocations route through Cev's own zero-CRT MiAllocator
 * (runtime/cev_alloc.c -> VirtualAlloc/mmap), eliminating libc malloc/free
 * and Win32 HeapAlloc/HeapFree dependencies from runtime/cev_os.c.
 */
typedef struct CevRtAllocHdr {
    uint64_t total_len;
    uint64_t align;
    void *base;
    uint64_t _pad;
} CevRtAllocHdr;

#endif /* CEV_OS_INTERNAL_H */
