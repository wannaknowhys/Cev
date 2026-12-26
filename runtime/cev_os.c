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
#include <sys/stat.h>
#include <sys/mman.h>
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif
#include <poll.h>
#include <unistd.h>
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

static void *cev_aligned_alloc(size_t alignment, size_t size) {
    if (alignment < 16u) {
        alignment = 16u;
    }
    if ((alignment & (alignment - 1u)) != 0u) {
        size_t p = 16u;
        while (p < alignment && p <= (SIZE_MAX >> 1)) {
            p <<= 1;
        }
        alignment = p;
    }
    if (size == 0u) {
        size = 1u;
    }
    size_t hdr_span = (sizeof(CevRtAllocHdr) + alignment - 1u) & ~(alignment - 1u);
    if (size > SIZE_MAX - hdr_span) {
        return NULL;
    }
    size_t total = hdr_span + size;
    void *base = cev_mi_alloc((uint64_t)total, (uint64_t)alignment);
    if (base == NULL) {
        return NULL;
    }
    uint8_t *user = (uint8_t *)base + hdr_span;
    CevRtAllocHdr *hdr = ((CevRtAllocHdr *)user) - 1;
    hdr->total_len = (uint64_t)total;
    hdr->align = (uint64_t)alignment;
    hdr->base = base;
    hdr->_pad = 0u;
    return (void *)user;
}

static void cev_aligned_free(void *ptr) {
    if (ptr == NULL) {
        return;
    }
    CevRtAllocHdr *hdr = ((CevRtAllocHdr *)ptr) - 1;
    void *base = hdr->base;
    uint64_t total_len = hdr->total_len;
    uint64_t align = hdr->align;
    cev_mi_free(base, total_len, align);
}

static void *cev_heap_alloc(size_t size) {
    return cev_aligned_alloc(16u, size);
}

static void *cev_heap_calloc(size_t count, size_t size) {
    if (count != 0u && size > (SIZE_MAX / count)) {
        return NULL;
    }
    size_t total = count * size;
    void *p = cev_aligned_alloc(16u, total);
    if (p != NULL && total > 0u) {
        memset(p, 0, total);
    }
    return p;
}

static void cev_heap_free(void *ptr) {
    cev_aligned_free(ptr);
}

/*
 * ===========================================================================
 * Hosted OS Aligned Page Allocator & Allocator TLS/Lock Hooks
 * ===========================================================================
 */
static int cev_is_pow2_u64(uint64_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static int cev_align_up_u64(uint64_t v, uint64_t align, uint64_t *out) {
    uint64_t mask = align - 1u;
    if (v > UINT64_MAX - mask) {
        return 0;
    }
    *out = (v + mask) & ~mask;
    return 1;
}

static uint64_t cev_os_page_granularity(void) {
#if defined(_WIN32)
    return 4096u;
#else
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0 || !cev_is_pow2_u64((uint64_t)ps)) {
        return 4096u;
    }
    return (uint64_t)ps;
#endif
}

void *cev_os_page_alloc_aligned(uint64_t len, uint64_t align) {
    if (len == 0u || !cev_is_pow2_u64(align)) {
        return NULL;
    }
    uint64_t page_sz = cev_os_page_granularity();
    uint64_t alloc_len = 0u;
    if (!cev_align_up_u64(len, page_sz, &alloc_len)) {
        return NULL;
    }
#if defined(_WIN32)
    /* VirtualAlloc natively guarantees 64 KiB alignment. */
    if (align <= 65536u) {
        return VirtualAlloc(NULL, (SIZE_T)alloc_len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (alloc_len > UINT64_MAX - align) {
        return NULL;
    }
    uint64_t total = alloc_len + align;
    void *raw = VirtualAlloc(NULL, (SIZE_T)total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (raw == NULL) {
        return NULL;
    }
    uintptr_t base = (uintptr_t)raw + sizeof(void *);
    uintptr_t aligned = (base + (uintptr_t)(align - 1u)) & ~(uintptr_t)(align - 1u);
    ((void **)aligned)[-1] = raw;
    return (void *)aligned;
#else
    if (align <= page_sz) {
        void *p = mmap(NULL, (size_t)alloc_len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return (p == MAP_FAILED) ? NULL : p;
    }
    if (alloc_len > UINT64_MAX - align) {
        return NULL;
    }
    uint64_t total = alloc_len + align;
    void *raw = mmap(NULL, (size_t)total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return NULL;
    }
    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t aligned = (raw_addr + (uintptr_t)(align - 1u)) & ~(uintptr_t)(align - 1u);
    size_t lead = (size_t)(aligned - raw_addr);
    size_t trail = (size_t)((raw_addr + (uintptr_t)total) - (aligned + (uintptr_t)alloc_len));
    if (lead > 0u) {
        (void)munmap(raw, lead);
    }
    if (trail > 0u) {
        (void)munmap((void *)(aligned + (uintptr_t)alloc_len), trail);
    }
    return (void *)aligned;
#endif
}

int32_t cev_os_page_resize_aligned(void *ptr, uint64_t old_len, uint64_t align, uint64_t new_len) {
    if (ptr == NULL || old_len == 0u || !cev_is_pow2_u64(align)) {
        return (old_len == 0u && new_len == 0u) ? 1 : 0;
    }
    if (new_len == 0u) {
        return 0;
    }
    uint64_t page_sz = cev_os_page_granularity();
    uint64_t old_pages = 0u;
    uint64_t new_pages = 0u;
    if (!cev_align_up_u64(old_len, page_sz, &old_pages) ||
        !cev_align_up_u64(new_len, page_sz, &new_pages)) {
        return 0;
    }
    /* Strictly in-place: succeed iff the OS page span is unchanged so free() unmaps identically. */
    return (old_pages == new_pages) ? 1 : 0;
}

void cev_os_page_free_aligned(void *ptr, uint64_t len, uint64_t align) {
    if (ptr == NULL || len == 0u || !cev_is_pow2_u64(align)) {
        return;
    }
#if defined(_WIN32)
    if (align <= 65536u) {
        (void)VirtualFree(ptr, 0u, MEM_RELEASE);
    } else {
        void *raw = ((void **)ptr)[-1];
        (void)VirtualFree(raw, 0u, MEM_RELEASE);
    }
#else
    uint64_t page_sz = cev_os_page_granularity();
    uint64_t alloc_len = 0u;
    if (!cev_align_up_u64(len, page_sz, &alloc_len)) {
        return;
    }
    (void)munmap(ptr, (size_t)alloc_len);
#endif
}

#if defined(_WIN32)
static _Atomic uint32_t g_tls_alloc_slot = FLS_OUT_OF_INDEXES;
static SRWLOCK g_alloc_global_lock = SRWLOCK_INIT;

static VOID WINAPI cev_alloc_fls_dtor(PVOID heap) {
    if (heap != NULL) {
        cev_mi_thread_abandon_heap(heap);
    }
}

static DWORD cev_tls_alloc_key(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_alloc_slot, memory_order_acquire);
    if (key != FLS_OUT_OF_INDEXES) {
        return key;
    }
    DWORD created = FlsAlloc(cev_alloc_fls_dtor);
    if (created == FLS_OUT_OF_INDEXES) {
        cev_rt_trap("FlsAlloc failed for allocator FLS");
    }
    uint32_t expected = FLS_OUT_OF_INDEXES;
    if (atomic_compare_exchange_strong_explicit(
            &g_tls_alloc_slot, &expected, (uint32_t)created,
            memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }
    FlsFree(created);
    return (DWORD)expected;
}

void *cev_os_alloc_tls_get(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_alloc_slot, memory_order_acquire);
    if (key == FLS_OUT_OF_INDEXES) {
        return NULL;
    }
    return FlsGetValue(key);
}

void cev_os_alloc_tls_set(void *heap) {
    if (!FlsSetValue(cev_tls_alloc_key(), heap)) {
        cev_rt_trap("FlsSetValue failed for allocator FLS");
    }
}

void cev_os_alloc_global_lock(void) {
    AcquireSRWLockExclusive(&g_alloc_global_lock);
}

void cev_os_alloc_global_unlock(void) {
    ReleaseSRWLockExclusive(&g_alloc_global_lock);
}
#else
static _Thread_local void *g_tls_alloc_heap = NULL;
static pthread_mutex_t g_alloc_global_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_alloc_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_alloc_pthread_key;
static int g_alloc_key_ready = 0;

static void cev_alloc_pthread_dtor(void *heap) {
    g_tls_alloc_heap = NULL;
    if (heap != NULL) {
        cev_mi_thread_abandon_heap(heap);
    }
}

static void cev_alloc_key_init(void) {
    if (pthread_key_create(&g_alloc_pthread_key, cev_alloc_pthread_dtor) == 0) {
        g_alloc_key_ready = 1;
    }
}

void *cev_os_alloc_tls_get(void) {
    return g_tls_alloc_heap;
}

void cev_os_alloc_tls_set(void *heap) {
    g_tls_alloc_heap = heap;
    pthread_once(&g_alloc_key_once, cev_alloc_key_init);
    if (g_alloc_key_ready) {
        (void)pthread_setspecific(g_alloc_pthread_key, heap);
    }
}

void cev_os_alloc_global_lock(void) {
    pthread_mutex_lock(&g_alloc_global_lock);
}

void cev_os_alloc_global_unlock(void) {
    pthread_mutex_unlock(&g_alloc_global_lock);
}
#endif

static int cev_is_pow2(uint32_t v) {
    return v >= 2u && (v & (v - 1u)) == 0u;
}

static uint64_t cev_os_now_ticks(void) {
#if defined(_WIN32)
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t cev_os_monotonic_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER c;
    LARGE_INTEGER f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    uint64_t q = (uint64_t)c.QuadPart;
    uint64_t freq = (uint64_t)f.QuadPart;
    if (freq == 0u) return 0u;
    uint64_t sec = q / freq;
    uint64_t rem = q % freq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

int64_t cev_os_unix_ns(void) {
#if defined(_WIN32)
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t ticks_100ns = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    /* 1601-01-01 to 1970-01-01 in 100ns intervals. */
    const uint64_t win_to_unix_100ns = 116444736000000000ULL;
    return (int64_t)(ticks_100ns - win_to_unix_100ns) * 100LL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

static uint64_t cev_os_us_to_ticks(uint32_t us) {
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = (uint64_t)f.QuadPart;
    uint64_t ticks = (freq / 1000000ULL) * (uint64_t)us +
                     ((freq % 1000000ULL) * (uint64_t)us) / 1000000ULL;
    return ticks > 0u ? ticks : 1u;
#else
    uint64_t ticks = (uint64_t)us * 1000ULL;
    return ticks > 0u ? ticks : 1u;
#endif
}

static uint64_t cev_os_ms_to_ticks(uint64_t ms) {
    if (ms == 0u) return 0u;
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = (uint64_t)f.QuadPart;
    if (freq == 0u) return 1u;
    uint64_t sec = ms / 1000ULL;
    uint64_t rem = ms % 1000ULL;
    if (sec > UINT64_MAX / freq) {
        return UINT64_MAX;
    }
    uint64_t sec_ticks = sec * freq;
    uint64_t rem_ticks = (rem > UINT64_MAX / freq) ? UINT64_MAX : ((rem * freq) / 1000ULL);
    if (rem_ticks > UINT64_MAX - sec_ticks) {
        return UINT64_MAX;
    }
    uint64_t ticks = sec_ticks + rem_ticks;
    return ticks > 0u ? ticks : 1u;
#else
    if (ms > UINT64_MAX / 1000000ULL) {
        return UINT64_MAX;
    }
    return ms * 1000000ULL;
#endif
}

static uint32_t cev_os_ticks_to_ms_ceil(uint64_t ticks) {
    if (ticks == 0u) return 0u;
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = (uint64_t)f.QuadPart;
    uint64_t ms = (ticks / freq) * 1000ULL +
                  ((ticks % freq) * 1000ULL + freq - 1ULL) / freq;
#else
    uint64_t ms = (ticks + 999999ULL) / 1000000ULL;
#endif
    if (ms == 0u) return 1u;
    if (ms > 60000ULL) return 60000u;
    return (uint32_t)ms;
}

int32_t cev_os_check_timeslice(CevWorker *w) {
    w->slice_budget = CEV_SLICE_BUDGET_DEFAULT;
    uint64_t now = cev_os_now_ticks();
    if (now >= w->deadline_ticks) {
        w->deadline_ticks = now + w->rt->slice_ticks;
        return 1;
    }
    return 0;
}

static int cev_ring_init(CevRing *ring, uint32_t cap, size_t elem_size) {
    size_t slots_bytes = (size_t)cap * elem_size;
    size_t seqs_bytes = (size_t)cap * sizeof(uint64_t);

    memset(ring, 0, sizeof(*ring));
    ring->slots = cev_aligned_alloc(64u, slots_bytes);
    if (ring->slots == NULL) {
        return CEV_RT_ERR_NOMEM;
    }
    ring->seqs = (uint64_t *)cev_aligned_alloc(64u, seqs_bytes);
    if (ring->seqs == NULL) {
        cev_aligned_free(ring->slots);
        ring->slots = NULL;
        return CEV_RT_ERR_NOMEM;
    }

    memset(ring->slots, 0, slots_bytes);
    for (uint32_t i = 0; i < cap; ++i) {
        ring->seqs[i] = (uint64_t)i;
    }
    ring->mask = (uint64_t)(cap - 1u);
    ring->elem_size = (uint64_t)elem_size;
    return CEV_RT_OK;
}

static void cev_ring_destroy(CevRing *ring) {
    cev_aligned_free(ring->slots);
    cev_aligned_free(ring->seqs);
    memset(ring, 0, sizeof(*ring));
}

static int cev_ring_has_readable(const CevRing *ring) {
    uint64_t deq = atomic_load_explicit(
        (const _Atomic uint64_t *)&ring->dequeue_pos, memory_order_acquire);
    uint64_t idx = deq & ring->mask;
    uint64_t seq = atomic_load_explicit(
        (const _Atomic uint64_t *)&ring->seqs[idx], memory_order_acquire);
    return ((int64_t)(seq - (deq + 1u))) >= 0;
}

/* Slow-path slab refill invoked from cev_rt.c when a worker freelist is empty. */
void *cev_os_slab_refill(CevWorker *w, int32_t cls) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL ||
        cls < 0 || (uint32_t)cls >= CEV_SLAB_CLASSES) {
        cev_rt_trap("invalid slab refill request");
    }

    CevOsState *os = (CevOsState *)w->rt->os_state;
    size_t item_size = k_slab_sizes[cls];
    size_t count = CEV_SLAB_CHUNK_BYTES / item_size;
    uint8_t *block = (uint8_t *)cev_aligned_alloc(64u, CEV_SLAB_CHUNK_BYTES);
    CevSlabChunk *chunk = (CevSlabChunk *)cev_heap_alloc(sizeof(CevSlabChunk));
    if (block == NULL || chunk == NULL) {
        cev_aligned_free(block);
        cev_heap_free(chunk);
        cev_rt_trap("out of memory refilling slab class");
    }

    /* Link slots [1..count-1] onto the worker's intrusive freelist; return slot 0. */
    void *tail = w->freelists[cls];
    for (size_t i = count; i > 1u; --i) {
        CevFrameHdr *node = (CevFrameHdr *)(block + (i - 1u) * item_size);
        node->next_ready = tail;
        tail = node;
    }
    w->freelists[cls] = tail;

    chunk->memory = block;
    cev_mutex_lock(&os->aux_lock);
    chunk->next = os->chunks_head;
    os->chunks_head = chunk;
#if CEV_RT_STATS
    os->slab_chunks_allocated += 1u;
#endif
    cev_mutex_unlock(&os->aux_lock);

    return block;
}

void *cev_os_oversize_alloc(CevWorker *w, int64_t bytes) {
    (void)w;
    if (bytes < 64) {
        bytes = 64;
    }
    void *ptr = cev_aligned_alloc(64u, (size_t)bytes);
    if (ptr == NULL) {
        cev_rt_trap("out of memory allocating oversize frame");
    }
    return ptr;
}

void cev_os_oversize_free(CevWorker *w, void *frame) {
    (void)w;
    cev_aligned_free(frame);
}

static uint32_t cev_os_logical_cpu_count(void) {
#if defined(_WIN32)
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n == 0u) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        n = si.dwNumberOfProcessors;
    }
    return (n > 0u) ? (uint32_t)n : 1u;
#else
#if defined(__linux__) && defined(__NR_sched_getaffinity)
    unsigned long mask[16];
    memset(mask, 0, sizeof(mask));
    long rc = syscall(__NR_sched_getaffinity, (long)0, (long)sizeof(mask), mask);
    if (rc > 0) {
        uint32_t count = 0u;
        const uint8_t *bytes = (const uint8_t *)mask;
        for (long i = 0; i < rc; ++i) {
            uint8_t b = bytes[i];
            while (b != 0u) {
                count += (uint32_t)(b & 1u);
                b >>= 1u;
            }
        }
        if (count > 0u) {
            return count;
        }
    }
#endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1u;
#endif
}

static void cev_blk_maybe_spawn_overflow_locked(CevRt *rt, CevOsState *os);

void cev_os_wake_one(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    /* Lock/unlock fence ensures a parking worker cannot miss this wakeup. */
    cev_mutex_lock(&os->park_lock);
    cev_mutex_unlock(&os->park_lock);
    cev_cond_signal(&os->park_cv);
}

void cev_os_wake_all(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_mutex_lock(&os->park_lock);
    cev_mutex_unlock(&os->park_lock);
    cev_cond_broadcast(&os->park_cv);

    /* Wake any dedicated offload threads parked in cev_os_ded_wait (blk_lock -> mbox_lock order). */
    cev_mutex_lock(&os->blk_lock);
    for (CevBlkSlot *s = os->blk_slots_head; s != NULL; s = s->next) {
        cev_mutex_lock(&s->mbox_lock);
        cev_cond_broadcast(&s->mbox_cv);
        cev_mutex_unlock(&s->mbox_lock);
    }
    cev_mutex_unlock(&os->blk_lock);
}

static CevBlkSlot *cev_os_ded_slot_for_worker(CevWorker *w) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL || w->is_dedicated == 0u) {
        cev_rt_trap("invalid dedicated worker mailbox context");
    }
    if (w->worker_id < w->rt->num_workers || w->worker_id >= UINT32_MAX - 2u) {
        cev_rt_trap("dedicated worker id out of range");
    }
    return (CevBlkSlot *)w;
}

void cev_os_ded_arm(CevWorker *w, void *frame) {
    if (frame == NULL) {
        cev_rt_trap("invalid dedicated arm frame");
    }
    CevBlkSlot *slot = cev_os_ded_slot_for_worker(w);
    CevFrameHdr *hdr = (CevFrameHdr *)frame;
    cev_mutex_lock(&slot->mbox_lock);
    slot->mbox_has_cqe = 0;
    memset(&slot->mbox_cqe, 0, sizeof(slot->mbox_cqe));
    hdr->flags |= (uint8_t)CEV_FRM_F_DEDICATED;
    atomic_store_explicit(&slot->waiting_frame, frame, memory_order_release);
    cev_mutex_unlock(&slot->mbox_lock);
}

static void cev_os_ded_deposit_inline(CevWorker *w, void *frame, const CevCqe *cqe) {
    if (frame == NULL || cqe == NULL) {
        cev_rt_trap("invalid dedicated inline deposit");
    }
    CevBlkSlot *slot = cev_os_ded_slot_for_worker(w);
    CevFrameHdr *hdr = (CevFrameHdr *)frame;
    cev_mutex_lock(&slot->mbox_lock);
    slot->mbox_cqe = *cqe;
    slot->mbox_has_cqe = 1;
    hdr->flags |= (uint8_t)CEV_FRM_F_DEDICATED;
    atomic_store_explicit(&slot->waiting_frame, frame, memory_order_release);
    cev_mutex_unlock(&slot->mbox_lock);
}

void cev_os_ded_deliver(CevRt *rt, void *parent, const CevCqe *cqe) {
    if (rt == NULL || rt->os_state == NULL || parent == NULL || cqe == NULL) {
        return;
    }
    CevOsState *os = (CevOsState *)rt->os_state;
    /* Lock order: blk_lock -> mbox_lock (prevents slot reclamation while delivering). */
    cev_mutex_lock(&os->blk_lock);
    for (CevBlkSlot *slot = os->blk_slots_head; slot != NULL; slot = slot->next) {
        if (atomic_load_explicit(&slot->waiting_frame, memory_order_acquire) != parent) {
            continue;
        }
        cev_mutex_lock(&slot->mbox_lock);
        if (atomic_load_explicit(&slot->waiting_frame, memory_order_relaxed) == parent) {
            slot->mbox_cqe = *cqe;
            slot->mbox_has_cqe = 1;
            cev_cond_signal(&slot->mbox_cv);
            cev_mutex_unlock(&slot->mbox_lock);
            cev_mutex_unlock(&os->blk_lock);
            return;
        }
        cev_mutex_unlock(&slot->mbox_lock);
    }
    cev_mutex_unlock(&os->blk_lock);
}

void *cev_os_ded_wait(CevWorker *w) {
    CevBlkSlot *slot = cev_os_ded_slot_for_worker(w);
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;

    /* Fast path: CQE already deposited inline or before entering wait. */
    cev_mutex_lock(&slot->mbox_lock);
    if (slot->mbox_has_cqe != 0 ||
        atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) != 0) {
        CevFrameHdr *f = (CevFrameHdr *)atomic_load_explicit(&slot->waiting_frame, memory_order_relaxed);
        if (slot->mbox_has_cqe != 0 && f != NULL) {
            memcpy(&f->inbox, &slot->mbox_cqe, sizeof(CevCqe));
            f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
            atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_release);
            slot->mbox_has_cqe = 0;
            cev_mutex_unlock(&slot->mbox_lock);
            return f;
        }
        if (f != NULL) {
            f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
        }
        atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_release);
        slot->mbox_has_cqe = 0;
        cev_mutex_unlock(&slot->mbox_lock);
        return NULL;
    }
    cev_mutex_unlock(&slot->mbox_lock);

    /* Slow path: register as waiting under blk_lock and break starvation if all threads are waiting. */
    cev_mutex_lock(&os->blk_lock);
    os->blk_waiting += 1u;
    cev_blk_maybe_spawn_overflow_locked(rt, os);
    cev_mutex_unlock(&os->blk_lock);

    cev_mutex_lock(&slot->mbox_lock);
    while (slot->mbox_has_cqe == 0 &&
           atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) == 0) {
        cev_cond_wait(&slot->mbox_cv, &slot->mbox_lock);
    }
    CevFrameHdr *f = (CevFrameHdr *)atomic_load_explicit(&slot->waiting_frame, memory_order_relaxed);
    void *ret = NULL;
    if (slot->mbox_has_cqe != 0 && f != NULL) {
        memcpy(&f->inbox, &slot->mbox_cqe, sizeof(CevCqe));
        f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
        ret = f;
    } else if (f != NULL) {
        f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
    }
    atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_release);
    slot->mbox_has_cqe = 0;
    cev_mutex_unlock(&slot->mbox_lock);

    cev_mutex_lock(&os->blk_lock);
    if (os->blk_waiting > 0u) {
        os->blk_waiting -= 1u;
    }
    cev_mutex_unlock(&os->blk_lock);
    return ret;
}

void cev_os_overflow_push(CevRt *rt, void *frame) {
    CevOsState *os = (CevOsState *)rt->os_state;
    CevFrameHdr *f = (CevFrameHdr *)frame;
    f->next_ready = NULL;

    cev_mutex_lock(&os->aux_lock);
    if (os->ov_tail != NULL) {
        os->ov_tail->next_ready = f;
        os->ov_tail = f;
    } else {
        os->ov_head = f;
        os->ov_tail = f;
    }
#if CEV_RT_STATS
    os->overflow_pushes += 1u;
#endif
    atomic_fetch_add_explicit((_Atomic int32_t *)&rt->overflow_count, 1, memory_order_release);
    cev_mutex_unlock(&os->aux_lock);

    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit((_Atomic int32_t *)&rt->parked_workers, memory_order_seq_cst) > 0) {
        cev_os_wake_one(rt);
    }
}

void *cev_os_overflow_pop(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    CevFrameHdr *f = NULL;

    cev_mutex_lock(&os->aux_lock);
    if (os->ov_head != NULL) {
        f = os->ov_head;
        os->ov_head = (CevFrameHdr *)f->next_ready;
        if (os->ov_head == NULL) {
            os->ov_tail = NULL;
        }
        f->next_ready = NULL;
        atomic_fetch_sub_explicit((_Atomic int32_t *)&rt->overflow_count, 1, memory_order_acq_rel);
    }
    cev_mutex_unlock(&os->aux_lock);

    return f;
}

void cev_os_worker_park(CevWorker *w) {
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;

    cev_mutex_lock(&os->park_lock);
    atomic_fetch_add_explicit((_Atomic int32_t *)&rt->parked_workers, 1, memory_order_seq_cst);

    if (atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) == 0 &&
        atomic_load_explicit((_Atomic int64_t *)&rt->active_tasks, memory_order_seq_cst) > 0 &&
        atomic_load_explicit((_Atomic int32_t *)&rt->overflow_count, memory_order_acquire) == 0 &&
        !cev_ring_has_readable(&rt->cq) &&
        !cev_ring_has_readable(&rt->sq)) {
        cev_cond_wait(&os->park_cv, &os->park_lock);
    }

    atomic_fetch_sub_explicit((_Atomic int32_t *)&rt->parked_workers, 1, memory_order_seq_cst);
    cev_mutex_unlock(&os->park_lock);

    w->slice_budget = CEV_SLICE_BUDGET_DEFAULT;
    w->deadline_ticks = cev_os_now_ticks() + rt->slice_ticks;
}

#if defined(_WIN32)
static _Atomic uint32_t g_tls_worker_slot = TLS_OUT_OF_INDEXES;

static DWORD cev_tls_worker_key(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_worker_slot, memory_order_acquire);
    if (key != TLS_OUT_OF_INDEXES) {
        return key;
    }
    DWORD created = TlsAlloc();
    if (created == TLS_OUT_OF_INDEXES) {
        cev_rt_trap("TlsAlloc failed for worker TLS");
    }
    uint32_t expected = TLS_OUT_OF_INDEXES;
    if (atomic_compare_exchange_strong_explicit(
            &g_tls_worker_slot, &expected, (uint32_t)created,
            memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }
    TlsFree(created);
    return (DWORD)expected;
}

static void cev_tls_set_worker(CevWorker *w) {
    TlsSetValue(cev_tls_worker_key(), w);
}

static CevWorker *cev_tls_get_worker(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_worker_slot, memory_order_acquire);
    if (key == TLS_OUT_OF_INDEXES) return NULL;
    return (CevWorker *)TlsGetValue(key);
}
#else
static _Thread_local CevWorker *g_tls_worker = NULL;

static void cev_tls_set_worker(CevWorker *w) {
    g_tls_worker = w;
}

static CevWorker *cev_tls_get_worker(void) {
    return g_tls_worker;
}
#endif

CevWorker *cev_os_current_worker(void) {
    CevWorker *w = cev_tls_get_worker();
    if (w == NULL) {
        cev_rt_trap("cannot 'spawn' outside Cev runtime worker thread");
    }
    return w;
}

#if defined(_WIN32)
static DWORD WINAPI cev_thread_proc(LPVOID arg) {
    CevWorker *w = (CevWorker *)arg;
    cev_tls_set_worker(w);
    cev_rt_worker_enter(w);
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    return 0u;
}
#else
static void *cev_thread_proc(void *arg) {
    CevWorker *w = (CevWorker *)arg;
    cev_tls_set_worker(w);
    cev_rt_worker_enter(w);
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    return NULL;
}
#endif

#if defined(_WIN32)
typedef DWORD (WINAPI *CevThreadStartFn)(LPVOID);
#else
typedef void *(*CevThreadStartFn)(void *);
#endif

static int cev_thread_spawn(CevThread *out_t,
                            CevThreadStartFn fn,
                            void *arg,
                            uint32_t stack_bytes) {
#if defined(_WIN32)
    /*
     * Reserve stack_bytes of virtual address space and commit pages lazily on
     * demand via native kernel32 CreateThread (zero CRT dependency).
     */
    HANDLE h = CreateThread(
        NULL, (SIZE_T)stack_bytes, fn, arg, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (h == NULL) {
        return 0;
    }
    *out_t = h;
    return 1;
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        return 0;
    }
    size_t ssz = (size_t)stack_bytes;
#if defined(PTHREAD_STACK_MIN)
    if (ssz < (size_t)PTHREAD_STACK_MIN) {
        ssz = (size_t)PTHREAD_STACK_MIN;
    }
#endif
    int rc = pthread_attr_setstacksize(&attr, ssz);
    if (rc == 0) {
        rc = pthread_create(out_t, &attr, fn, arg);
    }
    pthread_attr_destroy(&attr);
    return rc == 0 ? 1 : 0;
#endif
}

static void cev_thread_join(CevThread t) {
#if defined(_WIN32)
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
#else
    pthread_join(t, NULL);
#endif
}

/*
 * ===========================================================================
 * Async IO Channel (CevIoReq) + Hosted std/fs Open/Close & Error Mapping
 * ===========================================================================
 */
static int cev_validate_utf8_no_nul(const uint8_t *p, uint64_t len) {
    if (p == NULL || len == 0u) {
        return 0;
    }
    uint64_t i = 0u;
    while (i < len) {
        uint8_t c = p[i];
        if (c == 0u) {
            return 0; /* Embedded NUL rejected */
        }
        if (c < 0x80u) {
            i += 1u;
        } else if ((c & 0xE0u) == 0xC0u) {
            if (i + 1u >= len) return 0;
            uint8_t c1 = p[i + 1u];
            if ((c1 & 0xC0u) != 0x80u) return 0;
            uint32_t cp = ((uint32_t)(c & 0x1Fu) << 6u) | (uint32_t)(c1 & 0x3Fu);
            if (cp < 0x80u) return 0; /* Overlong */
            i += 2u;
        } else if ((c & 0xF0u) == 0xE0u) {
            if (i + 2u >= len) return 0;
            uint8_t c1 = p[i + 1u];
            uint8_t c2 = p[i + 2u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u) return 0;
            uint32_t cp = ((uint32_t)(c & 0x0Fu) << 12u) |
                          ((uint32_t)(c1 & 0x3Fu) << 6u) |
                          (uint32_t)(c2 & 0x3Fu);
            if (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu)) return 0; /* Overlong / surrogate */
            i += 3u;
        } else if ((c & 0xF8u) == 0xF0u) {
            if (i + 3u >= len) return 0;
            uint8_t c1 = p[i + 1u];
            uint8_t c2 = p[i + 2u];
            uint8_t c3 = p[i + 3u];
            if ((c1 & 0xC0u) != 0x80u || (c2 & 0xC0u) != 0x80u || (c3 & 0xC0u) != 0x80u) return 0;
            uint32_t cp = ((uint32_t)(c & 0x07u) << 18u) |
                          ((uint32_t)(c1 & 0x3Fu) << 12u) |
                          ((uint32_t)(c2 & 0x3Fu) << 6u) |
                          (uint32_t)(c3 & 0x3Fu);
            if (cp < 0x10000u || cp > 0x10FFFFu) return 0;
            i += 4u;
        } else {
            return 0;
        }
    }
    return 1;
}

static void cev_os_io_exec_sync(const CevIoReq *req, CevCqe *out_cqe) {
    memset(out_cqe, 0, sizeof(*out_cqe));
#if defined(_WIN32)
    HANDLE h = (HANDLE)(uintptr_t)req->handle;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = (DWORD)(req->offset & 0xFFFFFFFFULL);
    ov.OffsetHigh = (DWORD)(req->offset >> 32u);
    DWORD done = 0u;
    BOOL ok = FALSE;
    if (req->op == (uint32_t)CEV_IO_OP_READ_AT) {
        ok = ReadFile(h, req->buf, (DWORD)req->len, &done, &ov);
        if (!ok && GetLastError() == ERROR_HANDLE_EOF) {
            out_cqe->tag = 0u;
            out_cqe->payload[0] = 0u;
            return;
        }
    } else if (req->op == (uint32_t)CEV_IO_OP_WRITE_AT) {
        ok = WriteFile(h, req->buf, (DWORD)req->len, &done, &ov);
    } else {
        DWORD e = ERROR_INVALID_PARAMETER;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    if (!ok) {
        DWORD e = GetLastError();
        if (e == 0u) e = ERROR_GEN_FAILURE;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    out_cqe->tag = 0u;
    out_cqe->payload[0] = (uint64_t)done;
#else
    int fd = (int)req->handle;
    ssize_t n = -1;
    if (req->op == (uint32_t)CEV_IO_OP_READ_AT) {
        do {
            n = pread(fd, req->buf, (size_t)req->len, (off_t)req->offset);
        } while (n < 0 && errno == EINTR);
    } else if (req->op == (uint32_t)CEV_IO_OP_WRITE_AT) {
        do {
            n = pwrite(fd, req->buf, (size_t)req->len, (off_t)req->offset);
        } while (n < 0 && errno == EINTR);
    } else {
        int32_t e = EINVAL;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    if (n < 0) {
        int32_t e = (errno > 0) ? errno : EIO;
        out_cqe->tag = (uint32_t)e;
        out_cqe->payload[0] = (uint64_t)(-(int64_t)e);
        return;
    }
    out_cqe->tag = 0u;
    out_cqe->payload[0] = (uint64_t)n;
#endif
}

int32_t cev_os_fs_open(const uint8_t *path_ptr,
                       uint64_t path_len,
                       uint32_t access,
                       uint32_t disposition,
                       uint32_t perm,
                       uint32_t flags,
                       int64_t *out_handle) {
    if (out_handle == NULL || !cev_validate_utf8_no_nul(path_ptr, path_len)) {
        return -1;
    }
    if (access > 2u || disposition > 4u) {
        return -1;
    }
    /* ReadOnly + CreateAlways or TruncateExisting is invalid/truncating across platforms. */
    if (access == 0u && (disposition == 1u || disposition == 4u)) {
        return -1;
    }
    *out_handle = -1;
#if defined(_WIN32)
    (void)perm;
    if (path_len > (uint64_t)INT_MAX) {
        return -1;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (LPCCH)path_ptr, (int)path_len, NULL, 0);
    if (wlen <= 0) {
        return -1;
    }
    wchar_t stack_buf[512];
    wchar_t *wpath = stack_buf;
    if ((size_t)wlen + 1u > sizeof(stack_buf) / sizeof(stack_buf[0])) {
        wpath = (wchar_t *)cev_heap_alloc(((size_t)wlen + 1u) * sizeof(wchar_t));
        if (wpath == NULL) {
            return (int32_t)ERROR_OUTOFMEMORY;
        }
    }
    int conv = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   (LPCCH)path_ptr, (int)path_len, wpath, wlen);
    if (conv <= 0) {
        if (wpath != stack_buf) cev_heap_free(wpath);
        return -1;
    }
    wpath[wlen] = L'\0';

    DWORD win_access = 0u;
    if (access == 0u) {
        win_access = GENERIC_READ;
    } else if (access == 1u) {
        win_access = GENERIC_WRITE;
    } else {
        win_access = GENERIC_READ | GENERIC_WRITE;
    }

    DWORD disp = OPEN_EXISTING;
    if (disposition == 0u) {
        disp = OPEN_EXISTING;
    } else if (disposition == 1u) {
        disp = CREATE_ALWAYS;
    } else if (disposition == 2u) {
        disp = OPEN_ALWAYS;
    } else if (disposition == 3u) {
        disp = CREATE_NEW;
    } else {
        disp = TRUNCATE_EXISTING;
    }

    int use_iocp = 0;
    HANDLE iocp_port = NULL;
    CevWorker *cur_w = cev_tls_get_worker();
    if (cur_w != NULL && cur_w->rt != NULL && cur_w->rt->os_state != NULL) {
        CevOsState *os = (CevOsState *)cur_w->rt->os_state;
        if (os->io_engine_active == (uint32_t)CEV_IO_ACTIVE_IOCP && os->iocp_handle != NULL) {
            use_iocp = 1;
            iocp_port = os->iocp_handle;
        }
    }

    DWORD attr = FILE_ATTRIBUTE_NORMAL;
    if (use_iocp) {
        attr |= FILE_FLAG_OVERLAPPED;
    }
    if ((flags & 1u) != 0u) {
        attr |= FILE_FLAG_NO_BUFFERING;
    }
    if ((flags & 2u) != 0u) {
        attr |= FILE_FLAG_WRITE_THROUGH;
    }

    DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE h = CreateFileW(wpath, win_access, share, NULL, disp, attr, NULL);
    if (wpath != stack_buf) {
        cev_heap_free(wpath);
    }
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    if (use_iocp) {
        if (CreateIoCompletionPort(h, iocp_port, (ULONG_PTR)1u, 0u) == NULL) {
            DWORD e = GetLastError();
            CloseHandle(h);
            return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
        }
    }
    *out_handle = (int64_t)(uintptr_t)h;
    return 0;
#else
    char stack_buf[1024];
    char *cpath = stack_buf;
    if (path_len + 1u > sizeof(stack_buf)) {
        cpath = (char *)cev_heap_alloc((size_t)path_len + 1u);
        if (cpath == NULL) {
            return ENOMEM;
        }
    }
    memcpy(cpath, path_ptr, (size_t)path_len);
    cpath[path_len] = '\0';

    int oflags = O_CLOEXEC;
    if (access == 0u) {
        oflags |= O_RDONLY;
    } else if (access == 1u) {
        oflags |= O_WRONLY;
    } else {
        oflags |= O_RDWR;
    }

    if (disposition == 1u) {
        oflags |= O_CREAT | O_TRUNC;
    } else if (disposition == 2u) {
        oflags |= O_CREAT;
    } else if (disposition == 3u) {
        oflags |= O_CREAT | O_EXCL;
    } else if (disposition == 4u) {
        oflags |= O_TRUNC;
    }

    if ((flags & 1u) != 0u) {
#if defined(O_DIRECT)
        oflags |= O_DIRECT;
#endif
    }
    if ((flags & 2u) != 0u) {
#if defined(O_DSYNC)
        oflags |= O_DSYNC;
#else
        oflags |= O_SYNC;
#endif
    }

    mode_t mode_bits = (perm == 0u) ? (mode_t)0666 : (mode_t)(perm & 07777u);
    int fd = -1;
    do {
        fd = open(cpath, oflags, mode_bits);
    } while (fd < 0 && errno == EINTR);
    int saved_err = errno;
    if (cpath != stack_buf) {
        cev_heap_free(cpath);
    }
    if (fd < 0) {
        return (saved_err > 0) ? (int32_t)saved_err : (int32_t)EIO;
    }
#if !defined(O_DIRECT) && defined(F_NOCACHE)
    if ((flags & 1u) != 0u) {
        if (fcntl(fd, F_NOCACHE, 1) != 0) {
            int fe = errno;
            close(fd);
            return (fe > 0) ? (int32_t)fe : (int32_t)EINVAL;
        }
    }
#endif
    *out_handle = (int64_t)fd;
    return 0;
#endif
}

int32_t cev_os_fs_close(int64_t handle) {
    if (handle < 0) {
        return -1;
    }
#if defined(_WIN32)
    if (!CloseHandle((HANDLE)(uintptr_t)handle)) {
        DWORD e = GetLastError();
        return (e != 0u) ? (int32_t)e : (int32_t)ERROR_GEN_FAILURE;
    }
    return 0;
#else
    if (close((int)handle) != 0) {
        int e = errno;
        return (e > 0) ? (int32_t)e : (int32_t)EIO;
    }
    return 0;
#endif
}

/* Map platform OS error code to IoError variant kind: 1=NotFound, 2=Permission, 3=Busy, 4=Invalid, 5=Other, 6=AlreadyExists. */
int32_t cev_os_io_err_kind(int32_t os_err) {
#if defined(_WIN32)
    switch ((DWORD)os_err) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_BAD_PATHNAME:
        return 1;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return 2;
    case ERROR_BUSY:
    case ERROR_DEVICE_IN_USE:
        return 3;
    case ERROR_INVALID_PARAMETER:
    case ERROR_INVALID_HANDLE:
    case ERROR_INVALID_NAME:
    case ERROR_NEGATIVE_SEEK:
        return 4;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS:
        return 6;
    default:
        return 5;
    }
#else
    switch (os_err) {
    case ENOENT:
    case ENOTDIR:
        return 1;
    case EACCES:
    case EPERM:
    case EROFS:
        return 2;
    case EBUSY:
#ifdef ETXTBSY
    case ETXTBSY:
#endif
        return 3;
    case EINVAL:
    case EBADF:
    case EISDIR:
    case ENAMETOOLONG:
    case EFAULT:
        return 4;
    case EEXIST:
        return 6;
    default:
        return 5;
    }
#endif
}

void cev_os_io_stats_snapshot(uint32_t *out_engine,
                              uint64_t *out_offload_ops,
                              uint64_t *out_uring_ops,
                              uint64_t *out_iocp_ops) {
    CevWorker *w = cev_os_current_worker();
    CevRtStats st;
    cev_rt_get_stats(w->rt, &st);
    if (out_engine != NULL) *out_engine = st.io_engine_active;
    if (out_offload_ops != NULL) *out_offload_ops = st.io_offload_ops;
    if (out_uring_ops != NULL) *out_uring_ops = st.io_uring_ops;
    if (out_iocp_ops != NULL) *out_iocp_ops = st.io_iocp_ops;
}

static void cev_blk_unlink_slot_locked(CevOsState *os, CevBlkSlot *slot) {
    if (slot->prev != NULL) {
        slot->prev->next = slot->next;
    } else if (os->blk_slots_head == slot) {
        os->blk_slots_head = slot->next;
    }
    if (slot->next != NULL) {
        slot->next->prev = slot->prev;
    } else if (os->blk_slots_tail == slot) {
        os->blk_slots_tail = slot->prev;
    }
    slot->prev = NULL;
    slot->next = NULL;
#if CEV_RT_STATS
    CevWorker *bw = &slot->worker;
    os->blk_retired_frames_allocated += CEV_STAT_READ_LOCAL(bw->frames_allocated);
    os->blk_retired_frames_freed += CEV_STAT_READ_LOCAL(bw->frames_freed);
    os->blk_retired_steps_executed += CEV_STAT_READ_LOCAL(bw->steps_executed);
    os->blk_retired_sqes_pushed += CEV_STAT_READ_LOCAL(bw->sqes_pushed);
    os->blk_retired_cqes_pushed += CEV_STAT_READ_LOCAL(bw->cqes_pushed);
    os->blk_retired_fast_calls += CEV_STAT_READ_LOCAL(bw->fast_calls);
    os->blk_retired_fast_returns += CEV_STAT_READ_LOCAL(bw->fast_returns);
    os->blk_retired_fast_yields += CEV_STAT_READ_LOCAL(bw->fast_yields);
#endif
}

static void cev_blk_worker_loop(CevBlkSlot *slot) {
    CevWorker *w_ded = &slot->worker;
    CevRt *rt = w_ded->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_tls_set_worker(w_ded);

    int self_reclaimed = 0;
    for (;;) {
        cev_mutex_lock(&os->blk_lock);
        uint64_t idle_start = 0u;
        uint64_t timeout_ticks = cev_os_ms_to_ticks(os->blk_idle_timeout_ms);
        while (os->blk_head == NULL && os->blk_shutdown == 0) {
            if (os->blk_live > os->blk_soft_cap && os->blk_idle_timeout_ms > 0u) {
                uint64_t now = cev_os_now_ticks();
                if (idle_start == 0u) {
                    idle_start = now;
                }
                uint64_t elapsed = (now >= idle_start) ? (now - idle_start) : 0u;
                if (elapsed >= timeout_ticks) {
                    self_reclaimed = 1;
                    break;
                }
                uint64_t rem_ticks = timeout_ticks - elapsed;
                uint64_t rem_ms = rem_ticks / 1000000ULL;
                if (rem_ms == 0u) {
                    rem_ms = 1u;
                }
                uint32_t wait_ms = (rem_ms > 0x7fffffffULL) ? 0x7fffffffu : (uint32_t)rem_ms;
                os->blk_idle += 1u;
                cev_cond_timedwait_ms(&os->blk_cv, &os->blk_lock, wait_ms);
                os->blk_idle -= 1u;
            } else {
                idle_start = 0u;
                os->blk_idle += 1u;
                cev_cond_wait(&os->blk_cv, &os->blk_lock);
                os->blk_idle -= 1u;
            }
        }
        if (self_reclaimed != 0) {
            /* Reclaim temporary overflow thread above soft_cap cleanly. */
            cev_blk_unlink_slot_locked(os, slot);
#if defined(_WIN32)
            HANDLE h = slot->thread;
            slot->thread = NULL;
#endif
            cev_mutex_unlock(&os->blk_lock);
#if defined(_WIN32)
            if (h != NULL) {
                CloseHandle(h);
            }
#else
            pthread_detach(pthread_self());
#endif
            cev_cond_destroy(&slot->mbox_cv);
            cev_mutex_destroy(&slot->mbox_lock);
            cev_tls_set_worker(NULL);
            cev_aligned_free(slot);
            cev_mi_thread_abandon_current();
            cev_mutex_lock(&os->blk_lock);
            if (os->blk_live > 0u) {
                os->blk_live -= 1u;
            }
            if (os->blk_live == 0u) {
                cev_cond_broadcast(&os->blk_done_cv);
            }
            cev_mutex_unlock(&os->blk_lock);
            return;
        }
        if (os->blk_shutdown != 0) {
            cev_mutex_unlock(&os->blk_lock);
            break;
        }
        CevBlkJob *job = os->blk_head;
        os->blk_head = job->next;
        if (os->blk_head == NULL) {
            os->blk_tail = NULL;
        }
        if (os->blk_queued > 0u) {
            os->blk_queued -= 1u;
        }
#if CEV_RT_STATS
        os->offload_jobs_executed += 1u;
#endif
        cev_mutex_unlock(&os->blk_lock);

        if (job->kind == CEV_BLK_SQE) {
            cev_rt_dedicated_run_sqe(w_ded, &job->sqe);
        } else if (job->kind == CEV_BLK_IO) {
            CevCqe cqe;
            cev_os_io_exec_sync(&job->io_req, &cqe);
#if CEV_RT_STATS
            cev_mutex_lock(&os->aux_lock);
            os->io_offload_ops += 1u;
            cev_mutex_unlock(&os->aux_lock);
#endif
            cev_rt_dedicated_complete_thunk(
                w_ded, job->caller_frame, (int32_t)cqe.tag, cqe.payload[0], cqe.payload[1]);
        } else {
            CevCqe cqe;
            memset(&cqe, 0, sizeof(cqe));
            job->thunk(w_ded, job->args_ptr, &cqe);
            cev_rt_dedicated_complete_thunk(
                w_ded, job->caller_frame, (int32_t)cqe.tag, cqe.payload[0], cqe.payload[1]);
        }
        cev_heap_free(job);
    }
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    cev_mutex_lock(&os->blk_lock);
    if (os->blk_live > 0u) {
        os->blk_live -= 1u;
    }
    if (os->blk_live == 0u) {
        cev_cond_broadcast(&os->blk_done_cv);
    }
    cev_mutex_unlock(&os->blk_lock);
}

#if defined(_WIN32)
static DWORD WINAPI cev_blk_thread_proc(LPVOID arg) {
    cev_blk_worker_loop((CevBlkSlot *)arg);
    return 0u;
}
#else
static void *cev_blk_thread_proc(void *arg) {
    cev_blk_worker_loop((CevBlkSlot *)arg);
    return NULL;
}
#endif

/* Caller MUST hold os->blk_lock. Returns 1 on success, 0 on OOM/thread failure. */
static int cev_blk_spawn_thread_locked(CevRt *rt, CevOsState *os) {
    CevBlkSlot *slot = (CevBlkSlot *)cev_aligned_alloc(64u, sizeof(CevBlkSlot));
    if (slot == NULL) {
        return 0;
    }
    memset(slot, 0, sizeof(*slot));
    slot->worker.rt = rt;
    uint32_t wid = os->blk_next_worker_id;
    if (wid < rt->num_workers || wid >= UINT32_MAX - 2u) {
        wid = rt->num_workers;
    }
    os->blk_next_worker_id = (wid + 1u < UINT32_MAX - 2u) ? (wid + 1u) : rt->num_workers;
    slot->worker.worker_id = wid;
    slot->worker.cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
    slot->worker.slice_budget = 0x7fffffff;
    slot->worker.is_dedicated = 1u;

    cev_mutex_init(&slot->mbox_lock);
    cev_cond_init(&slot->mbox_cv);
    atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_relaxed);
    slot->mbox_has_cqe = 0;

    /* Link before spawn so the new thread is visible immediately under blk_lock. */
    slot->prev = os->blk_slots_tail;
    slot->next = NULL;
    if (os->blk_slots_tail != NULL) {
        os->blk_slots_tail->next = slot;
    } else {
        os->blk_slots_head = slot;
    }
    os->blk_slots_tail = slot;
    os->blk_live += 1u;
    os->blk_total_spawned += 1u;

    if (cev_thread_spawn(&slot->thread, cev_blk_thread_proc, slot, os->blocking_stack_size)) {
        return 1;
    }

    /* Roll back on thread creation failure. */
    if (slot->prev != NULL) {
        slot->prev->next = NULL;
    } else {
        os->blk_slots_head = NULL;
    }
    os->blk_slots_tail = slot->prev;
    os->blk_live -= 1u;
    os->blk_total_spawned -= 1u;
    cev_cond_destroy(&slot->mbox_cv);
    cev_mutex_destroy(&slot->mbox_lock);
    cev_aligned_free(slot);
    return 0;
}

/* Caller MUST hold os->blk_lock. Breaks nested ded_wait starvation rings or traps on hard_cap. */
static void cev_blk_maybe_spawn_overflow_locked(CevRt *rt, CevOsState *os) {
    if (os->blk_shutdown != 0 || os->blk_queued == 0u || os->blk_idle > 0u) {
        return;
    }
    uint32_t running = (os->blk_live > os->blk_idle + os->blk_waiting)
                           ? (os->blk_live - os->blk_idle - os->blk_waiting)
                           : 0u;
    if (running > 0u || os->blk_waiting == 0u) {
        return;
    }
    if (os->blk_live < os->blk_hard_cap) {
        if (cev_blk_spawn_thread_locked(rt, os)) {
            return;
        }
        cev_mutex_unlock(&os->blk_lock);
        cev_rt_trap("failed to spawn overflow blocking thread to break deadlock");
    }
    cev_mutex_unlock(&os->blk_lock);
    cev_rt_trap("blocking pool deadlock: all dedicated threads waiting while blocking queue is non-empty");
}

static void cev_blk_enqueue_job(CevRt *rt, CevBlkJob *job) {
    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_fetch_add_explicit((_Atomic int64_t *)&rt->active_tasks, 1, memory_order_seq_cst);

    cev_mutex_lock(&os->blk_lock);
    job->next = NULL;
    if (os->blk_tail != NULL) {
        os->blk_tail->next = job;
        os->blk_tail = job;
    } else {
        os->blk_head = job;
        os->blk_tail = job;
    }
    os->blk_queued += 1u;

    if (os->blk_queued <= os->blk_idle) {
        cev_cond_signal(&os->blk_cv);
        cev_mutex_unlock(&os->blk_lock);
        return;
    }
    if (os->blk_idle > 0u) {
        cev_cond_signal(&os->blk_cv);
    }

    if (os->blk_live < os->blk_soft_cap) {
        int was_zero = (os->blk_live == 0u);
        if (!cev_blk_spawn_thread_locked(rt, os) && was_zero) {
            cev_mutex_unlock(&os->blk_lock);
            cev_rt_trap("failed to spawn dedicated blocking pool thread");
        }
        cev_mutex_unlock(&os->blk_lock);
        return;
    }

    cev_blk_maybe_spawn_overflow_locked(rt, os);
    cev_mutex_unlock(&os->blk_lock);
}

static void cev_timer_heap_push(CevOsState *os, uint64_t deadline, void *frame) {
    if (os->timer_count == os->timer_cap) {
        size_t new_cap = (os->timer_cap == 0u) ? 64u : (os->timer_cap * 2u);
        CevTimerEntry *nh = (CevTimerEntry *)cev_heap_alloc(new_cap * sizeof(CevTimerEntry));
        if (nh == NULL) {
            cev_rt_trap("out of memory growing timer heap");
        }
        if (os->timer_count > 0u) {
            memcpy(nh, os->timer_heap, os->timer_count * sizeof(CevTimerEntry));
        }
        cev_heap_free(os->timer_heap);
        os->timer_heap = nh;
        os->timer_cap = new_cap;
    }
    size_t idx = os->timer_count++;
    os->timer_heap[idx].deadline_ticks = deadline;
    os->timer_heap[idx].frame = frame;
    while (idx > 0u) {
        size_t parent = (idx - 1u) / 2u;
        if (os->timer_heap[parent].deadline_ticks <= os->timer_heap[idx].deadline_ticks) {
            break;
        }
        CevTimerEntry tmp = os->timer_heap[parent];
        os->timer_heap[parent] = os->timer_heap[idx];
        os->timer_heap[idx] = tmp;
        idx = parent;
    }
}

static void *cev_timer_heap_pop(CevOsState *os) {
    void *frame = os->timer_heap[0].frame;
    os->timer_count -= 1u;
    if (os->timer_count > 0u) {
        os->timer_heap[0] = os->timer_heap[os->timer_count];
        size_t idx = 0u;
        for (;;) {
            size_t left = idx * 2u + 1u;
            size_t right = left + 1u;
            size_t smallest = idx;
            if (left < os->timer_count &&
                os->timer_heap[left].deadline_ticks < os->timer_heap[smallest].deadline_ticks) {
                smallest = left;
            }
            if (right < os->timer_count &&
                os->timer_heap[right].deadline_ticks < os->timer_heap[smallest].deadline_ticks) {
                smallest = right;
            }
            if (smallest == idx) {
                break;
            }
            CevTimerEntry tmp = os->timer_heap[idx];
            os->timer_heap[idx] = os->timer_heap[smallest];
            os->timer_heap[smallest] = tmp;
            idx = smallest;
        }
    }
    return frame;
}

static void cev_timer_worker_loop(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    for (;;) {
        cev_mutex_lock(&os->timer_lock);
        while (os->timer_count == 0u && os->timer_shutdown == 0) {
            cev_cond_wait(&os->timer_cv, &os->timer_lock);
        }
        if (os->timer_shutdown != 0) {
            cev_mutex_unlock(&os->timer_lock);
            break;
        }
        uint64_t now = cev_os_now_ticks();
        if (os->timer_heap[0].deadline_ticks <= now) {
            void *frame = cev_timer_heap_pop(os);
            CevWorker *tw = os->timer_worker;
            cev_mutex_unlock(&os->timer_lock);
            cev_rt_timer_fire(tw, frame);
            continue;
        }
        uint32_t wait_ms = cev_os_ticks_to_ms_ceil(os->timer_heap[0].deadline_ticks - now);
        cev_cond_timedwait_ms(&os->timer_cv, &os->timer_lock, wait_ms);
        cev_mutex_unlock(&os->timer_lock);
    }
}

#if defined(_WIN32)
static DWORD WINAPI cev_timer_thread_proc(LPVOID arg) {
    cev_timer_worker_loop((CevRt *)arg);
    return 0u;
}
#else
static void *cev_timer_thread_proc(void *arg) {
    cev_timer_worker_loop((CevRt *)arg);
    return NULL;
}
#endif

void cev_os_timer_arm(CevWorker *w, void *frame, uint64_t ms) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL || frame == NULL) {
        cev_rt_trap("invalid timer arm context");
    }
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    if (w->is_dedicated != 0u) {
        cev_os_ded_arm(w, frame);
    }
    uint64_t now = cev_os_now_ticks();
    uint64_t delta = cev_os_ms_to_ticks(ms);
    uint64_t deadline = (delta > UINT64_MAX - now) ? UINT64_MAX : (now + delta);

    cev_mutex_lock(&os->timer_lock);
    if (os->timer_started == 0) {
        CevWorker *tw = (CevWorker *)cev_aligned_alloc(64u, sizeof(CevWorker));
        if (tw == NULL) {
            cev_mutex_unlock(&os->timer_lock);
            cev_rt_trap("out of memory allocating timer worker");
        }
        memset(tw, 0, sizeof(*tw));
        tw->rt = rt;
        tw->worker_id = UINT32_MAX - 1u;
        tw->is_dedicated = 1u;
        os->timer_worker = tw;
        if (!cev_thread_spawn(&os->timer_thread, cev_timer_thread_proc, rt, os->worker_stack_size)) {
            cev_aligned_free(tw);
            os->timer_worker = NULL;
            cev_mutex_unlock(&os->timer_lock);
            cev_rt_trap("failed to spawn async timer thread");
        }
        os->timer_started = 1;
    }
    int was_empty = (os->timer_count == 0u);
    uint64_t prev_earliest = was_empty ? 0u : os->timer_heap[0].deadline_ticks;
    cev_timer_heap_push(os, deadline, frame);
    if (was_empty || deadline < prev_earliest) {
        cev_cond_signal(&os->timer_cv);
    }
    cev_mutex_unlock(&os->timer_lock);
}

void cev_os_offload_sqe(CevWorker *w) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL) {
        cev_rt_trap("invalid offload SQE context");
    }
    CevBlkJob *job = (CevBlkJob *)cev_heap_calloc(1u, sizeof(CevBlkJob));
    if (job == NULL) {
        cev_rt_trap("out of memory allocating offload SQE job");
    }
    job->kind = CEV_BLK_SQE;
    job->sqe = w->scratch_sqe;
    CEV_STAT_INC_LOCAL(w->sqes_pushed);
    cev_blk_enqueue_job(w->rt, job);
}

#if defined(__linux__)
static int cev_io_uring_enter_raw(int ring_fd,
                                  uint32_t to_submit,
                                  uint32_t min_complete,
                                  uint32_t flags) {
    long r;
    do {
        r = syscall(__NR_io_uring_enter, ring_fd, to_submit, min_complete, flags, NULL, (size_t)0);
    } while (r < 0 && errno == EINTR);
    return (r < 0) ? -errno : (int)r;
}

static void cev_io_uring_destroy(CevOsState *os) {
    if (os->uring_poller_started != 0) {
        atomic_store_explicit((_Atomic int32_t *)&os->uring_shutdown, 1, memory_order_seq_cst);
        if (os->uring_wake_efd >= 0) {
            uint64_t one = 1u;
            ssize_t r = write(os->uring_wake_efd, &one, sizeof(one));
            (void)r;
        }
        cev_thread_join(os->uring_poller_thread);
        os->uring_poller_started = 0;
    }
    cev_aligned_free(os->uring_poller_worker);
    os->uring_poller_worker = NULL;
    if (os->uring_sqes != NULL) {
        munmap(os->uring_sqes, os->uring_sqes_sz);
        os->uring_sqes = NULL;
    }
    if (!os->uring_single_mmap && os->uring_cq_ring != NULL) {
        munmap(os->uring_cq_ring, os->uring_cq_ring_sz);
        os->uring_cq_ring = NULL;
    }
    if (os->uring_sq_ring != NULL) {
        munmap(os->uring_sq_ring, os->uring_sq_ring_sz);
        os->uring_sq_ring = NULL;
    }
    if (os->uring_wake_efd >= 0) {
        close(os->uring_wake_efd);
        os->uring_wake_efd = -1;
    }
    if (os->uring_fd >= 0) {
        close(os->uring_fd);
        os->uring_fd = -1;
    }
    cev_mutex_destroy(&os->uring_sq_lock);
}

static int cev_io_uring_init(CevOsState *os) {
    os->uring_fd = -1;
    os->uring_wake_efd = -1;
    cev_mutex_init(&os->uring_sq_lock);

    CevIoUringParams params;
    memset(&params, 0, sizeof(params));
    long fd = syscall(__NR_io_uring_setup, 256u, &params);
    if (fd < 0) {
        cev_mutex_destroy(&os->uring_sq_lock);
        return 0;
    }
    os->uring_fd = (int)fd;

    os->uring_wake_efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (os->uring_wake_efd < 0) {
        cev_io_uring_destroy(os);
        return 0;
    }

    size_t sq_sz = (size_t)params.sq_off.array + (size_t)params.sq_entries * sizeof(uint32_t);
    size_t cq_sz = (size_t)params.cq_off.cqes + (size_t)params.cq_entries * sizeof(CevIoUringCqe);
    os->uring_single_mmap = ((params.features & CEV_IORING_FEAT_SINGLE_MMAP) != 0u) ? 1 : 0;
    if (os->uring_single_mmap && cq_sz > sq_sz) {
        sq_sz = cq_sz;
    }

    void *sq_ptr = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                        os->uring_fd, (off_t)CEV_IORING_OFF_SQ_RING);
    if (sq_ptr == MAP_FAILED) {
        cev_io_uring_destroy(os);
        return 0;
    }
    os->uring_sq_ring = sq_ptr;
    os->uring_sq_ring_sz = sq_sz;

    void *cq_ptr = sq_ptr;
    if (!os->uring_single_mmap) {
        cq_ptr = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                      os->uring_fd, (off_t)CEV_IORING_OFF_CQ_RING);
        if (cq_ptr == MAP_FAILED) {
            cev_io_uring_destroy(os);
            return 0;
        }
        os->uring_cq_ring = cq_ptr;
        os->uring_cq_ring_sz = cq_sz;
    } else {
        os->uring_cq_ring = sq_ptr;
        os->uring_cq_ring_sz = sq_sz;
    }

    size_t sqes_sz = (size_t)params.sq_entries * sizeof(CevIoUringSqe);
    void *sqes_ptr = mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE,
                          os->uring_fd, (off_t)CEV_IORING_OFF_SQES);
    if (sqes_ptr == MAP_FAILED) {
        cev_io_uring_destroy(os);
        return 0;
    }
    os->uring_sqes = (CevIoUringSqe *)sqes_ptr;
    os->uring_sqes_sz = sqes_sz;

    uint8_t *sq_b = (uint8_t *)sq_ptr;
    uint8_t *cq_b = (uint8_t *)cq_ptr;
    os->uring_sq_head = (uint32_t *)(sq_b + params.sq_off.head);
    os->uring_sq_tail = (uint32_t *)(sq_b + params.sq_off.tail);
    os->uring_sq_mask = (uint32_t *)(sq_b + params.sq_off.ring_mask);
    os->uring_sq_entries = (uint32_t *)(sq_b + params.sq_off.ring_entries);
    os->uring_sq_array = (uint32_t *)(sq_b + params.sq_off.array);

    os->uring_cq_head = (uint32_t *)(cq_b + params.cq_off.head);
    os->uring_cq_tail = (uint32_t *)(cq_b + params.cq_off.tail);
    os->uring_cq_mask = (uint32_t *)(cq_b + params.cq_off.ring_mask);
    os->uring_cqes = (CevIoUringCqe *)(cq_b + params.cq_off.cqes);
    return 1;
}

/* Caller MUST hold os->uring_sq_lock. Returns 0 if accepted by the kernel, or
 * negative -errno if the SQE could not be submitted (sq_tail rolled back). */
static int cev_io_uring_push_sqe_locked(CevOsState *os, const CevIoUringSqe *sqe) {
    uint32_t entries = *os->uring_sq_entries;
    uint32_t mask = *os->uring_sq_mask;
    uint32_t tail = atomic_load_explicit((_Atomic uint32_t *)os->uring_sq_tail, memory_order_relaxed);
    for (;;) {
        uint32_t head = atomic_load_explicit((_Atomic uint32_t *)os->uring_sq_head, memory_order_acquire);
        uint32_t pending = tail - head;
        if (pending < entries) {
            break;
        }
        int r = cev_io_uring_enter_raw(os->uring_fd, pending, 0u, 0u);
        if (r < 0 && r != -EINTR && r != -EAGAIN && r != -EBUSY) {
            return r;
        }
        sched_yield();
    }
    uint32_t idx = tail & mask;
    os->uring_sqes[idx] = *sqe;
    os->uring_sq_array[idx] = idx;
    uint32_t new_tail = tail + 1u;
    atomic_store_explicit((_Atomic uint32_t *)os->uring_sq_tail, new_tail, memory_order_release);

    for (;;) {
        uint32_t head = atomic_load_explicit((_Atomic uint32_t *)os->uring_sq_head, memory_order_acquire);
        uint32_t pending = new_tail - head;
        if (pending == 0u) {
            return 0;
        }
        int r = cev_io_uring_enter_raw(os->uring_fd, pending, 0u, 0u);
        if (r >= 0) {
            uint32_t head2 = atomic_load_explicit((_Atomic uint32_t *)os->uring_sq_head, memory_order_acquire);
            if ((uint32_t)(new_tail - head2) == 0u) {
                return 0;
            }
            if (r == 0) {
                sched_yield();
            }
            continue;
        }
        if (r == -EINTR || r == -EAGAIN || r == -EBUSY) {
            if (r != -EINTR) {
                sched_yield();
            }
            continue;
        }
        /* Non-retryable error: if our SQE was not yet consumed, roll back sq_tail. */
        uint32_t head2 = atomic_load_explicit((_Atomic uint32_t *)os->uring_sq_head, memory_order_acquire);
        if ((uint32_t)(new_tail - head2) > 0u) {
            atomic_store_explicit((_Atomic uint32_t *)os->uring_sq_tail, tail, memory_order_release);
            return r;
        }
        return 0;
    }
}

static void *cev_io_uring_poller_proc(void *arg) {
    CevWorker *w_poller = (CevWorker *)arg;
    CevRt *rt = w_poller->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_tls_set_worker(w_poller);

    uint32_t cq_mask = *os->uring_cq_mask;
    for (;;) {
        uint32_t head = atomic_load_explicit((_Atomic uint32_t *)os->uring_cq_head, memory_order_relaxed);
        uint32_t tail = atomic_load_explicit((_Atomic uint32_t *)os->uring_cq_tail, memory_order_acquire);
        int stop = 0;

        while (head != tail) {
            CevIoUringCqe cqe = os->uring_cqes[head & cq_mask];
            head += 1u;
            if (cqe.user_data == 0u) {
                uint64_t val = 0u;
                ssize_t r = read(os->uring_wake_efd, &val, sizeof(val));
                (void)r;
                if (atomic_load_explicit((_Atomic int32_t *)&os->uring_shutdown, memory_order_acquire) != 0) {
                    stop = 1;
                }
            } else {
                void *frame = (void *)(uintptr_t)cqe.user_data;
                int32_t res = cqe.res;
                int32_t tag = (res >= 0) ? 0 : -res;
                uint64_t p0 = (uint64_t)(int64_t)res;
#if CEV_RT_STATS
                cev_mutex_lock(&os->aux_lock);
                os->io_uring_ops += 1u;
                cev_mutex_unlock(&os->aux_lock);
#endif
                cev_rt_dedicated_complete_thunk(w_poller, frame, tag, p0, 0u);
            }
        }
        atomic_store_explicit((_Atomic uint32_t *)os->uring_cq_head, head, memory_order_release);

        if (stop || atomic_load_explicit((_Atomic int32_t *)&os->uring_shutdown, memory_order_acquire) != 0) {
            break;
        }
        int er = cev_io_uring_enter_raw(os->uring_fd, 0u, 1u, CEV_IORING_ENTER_GETEVENTS);
        if (er < 0 && er != -EINTR && er != -EAGAIN && er != -EBUSY) {
            if (atomic_load_explicit((_Atomic int32_t *)&os->uring_shutdown, memory_order_acquire) != 0) {
                break;
            }
            cev_rt_trap("io_uring_enter(GETEVENTS) failed unrecoverably");
        }
    }

    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    return NULL;
}

static void cev_io_uring_submit(CevRt *rt,
                                void *frame,
                                uint32_t op,
                                int64_t handle,
                                void *buf,
                                uint64_t len,
                                uint64_t offset) {
    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_fetch_add_explicit((_Atomic int64_t *)&rt->active_tasks, 1, memory_order_seq_cst);

    cev_mutex_lock(&os->uring_sq_lock);
    if (os->uring_poller_started == 0) {
        CevWorker *wp = (CevWorker *)cev_aligned_alloc(64u, sizeof(CevWorker));
        if (wp == NULL) {
            cev_mutex_unlock(&os->uring_sq_lock);
            cev_rt_trap("out of memory allocating io_uring poller worker");
        }
        memset(wp, 0, sizeof(CevWorker));
        wp->rt = rt;
        wp->worker_id = UINT32_MAX - 2u;
        wp->cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
        wp->slice_budget = 0x7fffffff;
        wp->is_dedicated = 1u;

        /* Arm shutdown wake eventfd before spawning poller. */
        CevIoUringSqe wake_sqe;
        memset(&wake_sqe, 0, sizeof(wake_sqe));
        wake_sqe.opcode = CEV_IORING_OP_POLL_ADD;
        wake_sqe.fd = os->uring_wake_efd;
        wake_sqe.op_flags = (uint32_t)POLLIN;
        wake_sqe.user_data = 0u;
        if (cev_io_uring_push_sqe_locked(os, &wake_sqe) < 0) {
            cev_aligned_free(wp);
            cev_mutex_unlock(&os->uring_sq_lock);
            cev_rt_trap("failed to arm io_uring shutdown wake eventfd");
        }

        if (!cev_thread_spawn(&os->uring_poller_thread, cev_io_uring_poller_proc, wp, os->worker_stack_size)) {
            cev_aligned_free(wp);
            cev_mutex_unlock(&os->uring_sq_lock);
            cev_rt_trap("failed to spawn io_uring poller thread");
        }
        os->uring_poller_worker = wp;
        os->uring_poller_started = 1;
    }

    CevIoUringSqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    if (op == (uint32_t)CEV_IO_OP_READ_AT) {
        sqe.opcode = CEV_IORING_OP_READ;
    } else if (op == (uint32_t)CEV_IO_OP_WRITE_AT) {
        sqe.opcode = CEV_IORING_OP_WRITE;
    } else {
        cev_mutex_unlock(&os->uring_sq_lock);
        cev_rt_dedicated_complete_thunk(os->uring_poller_worker, frame, EINVAL, (uint64_t)(-(int64_t)EINVAL), 0u);
        return;
    }
    sqe.fd = (int32_t)handle;
    sqe.off = offset;
    sqe.addr = (uint64_t)(uintptr_t)buf;
    sqe.len = (uint32_t)((len > 0x7ffff000ULL) ? 0x7ffff000ULL : len);
    sqe.user_data = (uint64_t)(uintptr_t)frame;
    int submit_rc = cev_io_uring_push_sqe_locked(os, &sqe);
    CevWorker *wp = os->uring_poller_worker;
    cev_mutex_unlock(&os->uring_sq_lock);
    if (submit_rc < 0) {
        int32_t err = -submit_rc;
        cev_rt_dedicated_complete_thunk(wp, frame, err, (uint64_t)(-(int64_t)err), 0u);
    }
}
#endif

#if defined(_WIN32)
typedef struct CevIocpOp {
    OVERLAPPED ov;
    void *frame;
    uint32_t op;
    uint32_t _pad;
} CevIocpOp;

static int cev_iocp_init(CevOsState *os) {
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, (ULONG_PTR)0u, 1u);
    if (port == NULL) {
        return 0;
    }
    os->iocp_handle = port;
    cev_mutex_init(&os->iocp_lock);
    os->iocp_poller_worker = NULL;
    os->iocp_poller_started = 0;
    return 1;
}

static void cev_iocp_destroy(CevOsState *os) {
    cev_mutex_lock(&os->iocp_lock);
    int started = os->iocp_poller_started;
    os->iocp_poller_started = 0;
    cev_mutex_unlock(&os->iocp_lock);

    if (started != 0 && os->iocp_handle != NULL) {
        (void)PostQueuedCompletionStatus(os->iocp_handle, 0u, (ULONG_PTR)0u, NULL);
        cev_thread_join(os->iocp_poller_thread);
    }
    if (os->iocp_poller_worker != NULL) {
        cev_aligned_free(os->iocp_poller_worker);
        os->iocp_poller_worker = NULL;
    }
    if (os->iocp_handle != NULL) {
        CloseHandle(os->iocp_handle);
        os->iocp_handle = NULL;
    }
    cev_mutex_destroy(&os->iocp_lock);
}

static DWORD WINAPI cev_iocp_poller_proc(LPVOID arg) {
    CevWorker *w_poller = (CevWorker *)arg;
    CevRt *rt = w_poller->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_tls_set_worker(w_poller);

    for (;;) {
        DWORD bytes = 0u;
        ULONG_PTR key = 0u;
        LPOVERLAPPED ov = NULL;
        BOOL ok = GetQueuedCompletionStatus(os->iocp_handle, &bytes, &key, &ov, INFINITE);
        DWORD io_err = ok ? 0u : GetLastError();
        if (ov == NULL) {
            if (key == (ULONG_PTR)0u) {
                break;
            }
            continue;
        }
        CevIocpOp *iop = (CevIocpOp *)ov;
        void *frame = iop->frame;
        uint32_t op = iop->op;
        cev_heap_free(iop);

        int32_t tag = 0;
        uint64_t p0 = 0u;
        if (ok) {
            tag = 0;
            p0 = (uint64_t)bytes;
        } else {
            DWORD e = io_err;
            if (e == ERROR_HANDLE_EOF && op == (uint32_t)CEV_IO_OP_READ_AT) {
                tag = 0;
                p0 = 0u;
            } else {
                if (e == 0u) e = ERROR_GEN_FAILURE;
                tag = (int32_t)e;
                p0 = (uint64_t)(-(int64_t)e);
            }
        }
#if CEV_RT_STATS
        cev_mutex_lock(&os->aux_lock);
        os->io_iocp_ops += 1u;
        cev_mutex_unlock(&os->aux_lock);
#endif
        cev_rt_dedicated_complete_thunk(w_poller, frame, tag, p0, 0u);
    }

    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    return 0u;
}

static void cev_iocp_submit(CevWorker *w,
                            void *frame,
                            uint32_t op,
                            int64_t handle,
                            void *buf,
                            uint64_t len,
                            uint64_t offset) {
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_fetch_add_explicit((_Atomic int64_t *)&rt->active_tasks, 1, memory_order_seq_cst);

    cev_mutex_lock(&os->iocp_lock);
    if (os->iocp_poller_started == 0) {
        CevWorker *wp = (CevWorker *)cev_aligned_alloc(64u, sizeof(CevWorker));
        if (wp == NULL) {
            cev_mutex_unlock(&os->iocp_lock);
            cev_rt_trap("out of memory allocating iocp poller worker");
        }
        memset(wp, 0, sizeof(CevWorker));
        wp->rt = rt;
        wp->worker_id = UINT32_MAX - 2u;
        wp->cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
        wp->slice_budget = 0x7fffffff;
        wp->is_dedicated = 1u;

        if (!cev_thread_spawn(&os->iocp_poller_thread, cev_iocp_poller_proc, wp, os->worker_stack_size)) {
            cev_aligned_free(wp);
            cev_mutex_unlock(&os->iocp_lock);
            cev_rt_trap("failed to spawn iocp poller thread");
        }
        os->iocp_poller_worker = wp;
        os->iocp_poller_started = 1;
    }
    cev_mutex_unlock(&os->iocp_lock);

    CevIocpOp *iop = (CevIocpOp *)cev_heap_alloc(sizeof(CevIocpOp));
    if (iop == NULL) {
        cev_rt_trap("out of memory allocating iocp overlapped op");
    }
    memset(iop, 0, sizeof(*iop));
    iop->ov.Offset = (DWORD)(offset & 0xFFFFFFFFULL);
    iop->ov.OffsetHigh = (DWORD)(offset >> 32);
    iop->frame = frame;
    iop->op = op;

    HANDLE h = (HANDLE)(uintptr_t)handle;
    DWORD nbytes = (len > 0x7ffff000ULL) ? 0x7ffff000u : (DWORD)len;
    BOOL ok = FALSE;
    if (op == (uint32_t)CEV_IO_OP_READ_AT) {
        ok = ReadFile(h, buf, nbytes, NULL, &iop->ov);
    } else if (op == (uint32_t)CEV_IO_OP_WRITE_AT) {
        ok = WriteFile(h, buf, nbytes, NULL, &iop->ov);
    } else {
        cev_heap_free(iop);
        DWORD e = ERROR_INVALID_PARAMETER;
        cev_rt_dedicated_complete_thunk(w, frame, (int32_t)e, (uint64_t)(-(int64_t)e), 0u);
        return;
    }

    if (!ok) {
        DWORD e = GetLastError();
        if (e != ERROR_IO_PENDING) {
            cev_heap_free(iop);
            int32_t tag = 0;
            uint64_t p0 = 0u;
            if (e == ERROR_HANDLE_EOF && op == (uint32_t)CEV_IO_OP_READ_AT) {
                tag = 0;
                p0 = 0u;
            } else {
                if (e == 0u) e = ERROR_GEN_FAILURE;
                tag = (int32_t)e;
                p0 = (uint64_t)(-(int64_t)e);
            }
#if CEV_RT_STATS
            cev_mutex_lock(&os->aux_lock);
            os->io_iocp_ops += 1u;
            cev_mutex_unlock(&os->aux_lock);
#endif
            cev_rt_dedicated_complete_thunk(w, frame, tag, p0, 0u);
            return;
        }
    }
    /* Both ok == TRUE and ERROR_IO_PENDING deliver completion packets to os->iocp_handle. */
}
#endif

void cev_os_io_submit(CevWorker *w,
                      void *frame,
                      uint32_t op,
                      int64_t handle,
                      void *buf,
                      uint64_t len,
                      uint64_t offset) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL || frame == NULL) {
        cev_rt_trap("invalid io_submit context");
    }
    CevOsState *os = (CevOsState *)w->rt->os_state;
#if defined(_WIN32)
    if (os->io_engine_active == (uint32_t)CEV_IO_ACTIVE_IOCP) {
        if (w->is_dedicated != 0u) {
            cev_os_ded_arm(w, frame);
        }
        cev_iocp_submit(w, frame, op, handle, buf, len, offset);
        return;
    }
#elif defined(__linux__)
    if (os->io_engine_active == (uint32_t)CEV_IO_ACTIVE_IO_URING) {
        if (w->is_dedicated != 0u) {
            cev_os_ded_arm(w, frame);
        }
        cev_io_uring_submit(w->rt, frame, op, handle, buf, len, offset);
        return;
    }
#endif
    if (w->is_dedicated != 0u) {
        /* Execute offload-engine IO inline on the current dedicated thread to prevent pool self-deadlock. */
        CevIoReq req;
        req.op = op;
        req.flags = 0u;
        req.handle = handle;
        req.buf = buf;
        req.len = len;
        req.offset = offset;
        CevCqe cqe;
        cev_os_io_exec_sync(&req, &cqe);
        cqe.user_data = (uint64_t)(uintptr_t)frame;
#if CEV_RT_STATS
        cev_mutex_lock(&os->aux_lock);
        os->io_offload_ops += 1u;
        cev_mutex_unlock(&os->aux_lock);
#endif
        cev_os_ded_deposit_inline(w, frame, &cqe);
        return;
    }
    CevBlkJob *job = (CevBlkJob *)cev_heap_alloc(sizeof(CevBlkJob));
    if (job == NULL) {
        cev_rt_trap("out of memory allocating io_submit job");
    }
    memset(job, 0, sizeof(*job));
    job->kind = CEV_BLK_IO;
    job->caller_frame = frame;
    job->io_req.op = op;
    job->io_req.flags = 0u;
    job->io_req.handle = handle;
    job->io_req.buf = buf;
    job->io_req.len = len;
    job->io_req.offset = offset;
    cev_blk_enqueue_job(w->rt, job);
}

void cev_os_offload_thunk(CevWorker *w,
                          void *caller_frame,
                          CevOffloadThunkFn thunk,
                          void *args_ptr) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL || thunk == NULL) {
        cev_rt_trap("invalid offload thunk context");
    }
    if (w->is_dedicated != 0u) {
        /* Already on a dedicated thread: execute thunk inline to preserve OS thread affinity and avoid pool deadlock. */
        CevCqe cqe;
        memset(&cqe, 0, sizeof(cqe));
        thunk(w, args_ptr, &cqe);
        cqe.user_data = (uint64_t)(uintptr_t)caller_frame;
        if (caller_frame != NULL) {
            cev_os_ded_deposit_inline(w, caller_frame, &cqe);
        }
        return;
    }
    CevBlkJob *job = (CevBlkJob *)cev_heap_calloc(1u, sizeof(CevBlkJob));
    if (job == NULL) {
        cev_rt_trap("out of memory allocating offload thunk job");
    }
    job->kind = CEV_BLK_THUNK;
    job->caller_frame = caller_frame;
    job->thunk = thunk;
    job->args_ptr = args_ptr;
    CEV_STAT_INC_LOCAL(w->sqes_pushed);
    cev_blk_enqueue_job(w->rt, job);
}

int cev_rt_init(CevRt *rt, const CevRtConfig *cfg) {
    if (rt == NULL) {
        return CEV_RT_ERR_INVALID;
    }

    uint32_t cpu_cnt = cev_os_logical_cpu_count();
    uint32_t num_workers = (cfg != NULL && cfg->num_workers != 0u)
                               ? cfg->num_workers
                               : cpu_cnt;
    uint32_t sq_cap = (cfg != NULL && cfg->sq_capacity != 0u)
                          ? cfg->sq_capacity
                          : CEV_DEFAULT_SQ_CAP;
    uint32_t cq_cap = (cfg != NULL && cfg->cq_capacity != 0u)
                          ? cfg->cq_capacity
                          : (sq_cap * 2u);

    if (!cev_is_pow2(sq_cap) || !cev_is_pow2(cq_cap)) {
        return CEV_RT_ERR_INVALID;
    }

    memset(rt, 0, sizeof(*rt));

    CevOsState *os = (CevOsState *)cev_heap_calloc(1u, sizeof(CevOsState));
    if (os == NULL) {
        return CEV_RT_ERR_NOMEM;
    }
    cev_mutex_init(&os->park_lock);
    cev_cond_init(&os->park_cv);
    cev_mutex_init(&os->aux_lock);

    os->threads = (CevThread *)cev_heap_calloc((size_t)num_workers, sizeof(CevThread));
    if (os->threads == NULL) {
        cev_mutex_destroy(&os->aux_lock);
        cev_cond_destroy(&os->park_cv);
        cev_mutex_destroy(&os->park_lock);
        cev_heap_free(os);
        return CEV_RT_ERR_NOMEM;
    }

    CevWorker *workers = (CevWorker *)cev_aligned_alloc(64u, (size_t)num_workers * sizeof(CevWorker));
    if (workers == NULL) {
        cev_heap_free(os->threads);
        cev_mutex_destroy(&os->aux_lock);
        cev_cond_destroy(&os->park_cv);
        cev_mutex_destroy(&os->park_lock);
        cev_heap_free(os);
        return CEV_RT_ERR_NOMEM;
    }
    memset(workers, 0, (size_t)num_workers * sizeof(CevWorker));

    int err = cev_ring_init(&rt->sq, sq_cap, sizeof(CevSqe));
    if (err != CEV_RT_OK) {
        cev_aligned_free(workers);
        cev_heap_free(os->threads);
        cev_mutex_destroy(&os->aux_lock);
        cev_cond_destroy(&os->park_cv);
        cev_mutex_destroy(&os->park_lock);
        cev_heap_free(os);
        return err;
    }

    err = cev_ring_init(&rt->cq, cq_cap, sizeof(CevCqe));
    if (err != CEV_RT_OK) {
        cev_ring_destroy(&rt->sq);
        cev_aligned_free(workers);
        cev_heap_free(os->threads);
        cev_mutex_destroy(&os->aux_lock);
        cev_cond_destroy(&os->park_cv);
        cev_mutex_destroy(&os->park_lock);
        cev_heap_free(os);
        return err;
    }

    uint32_t soft_cap = (cfg != NULL && cfg->max_blocking_threads != 0u)
                            ? cfg->max_blocking_threads
                            : ((cpu_cnt > 4u) ? cpu_cnt : 4u);
    uint32_t hard_cap;
    if (cfg != NULL && cfg->max_blocking_hard_cap != 0u) {
        hard_cap = cfg->max_blocking_hard_cap;
        if (hard_cap < soft_cap) {
            soft_cap = hard_cap;
        }
    } else if (soft_cap == UINT32_MAX) {
        hard_cap = UINT32_MAX;
    } else {
        uint64_t auto_hard = (uint64_t)cpu_cnt * 4ULL;
        if (auto_hard < 64ULL) {
            auto_hard = 64ULL;
        }
        if (auto_hard < (uint64_t)soft_cap) {
            auto_hard = (uint64_t)soft_cap;
        }
        hard_cap = (auto_hard > (uint64_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)auto_hard;
    }
    uint32_t idle_timeout_ms = (cfg != NULL && cfg->blocking_idle_timeout_ms != 0u)
                                   ? cfg->blocking_idle_timeout_ms
                                   : CEV_DEFAULT_BLOCKING_IDLE_TIMEOUT_MS;

    cev_mutex_init(&os->blk_lock);
    cev_cond_init(&os->blk_cv);
    cev_cond_init(&os->blk_done_cv);
    os->blk_soft_cap = soft_cap;
    os->blk_hard_cap = hard_cap;
    os->blk_idle_timeout_ms = idle_timeout_ms;
    os->blk_next_worker_id = num_workers;
    os->install_signal_handlers = (cfg != NULL && cfg->install_signal_handlers != 0u) ? 1u : 0u;
    if (cfg != NULL && cfg->emergency_grace_ms == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        os->emergency_grace_ms = CEV_EMERGENCY_GRACE_IMMEDIATE;
    } else if (cfg != NULL && cfg->emergency_grace_ms != 0u) {
        os->emergency_grace_ms = cfg->emergency_grace_ms;
    } else {
        os->emergency_grace_ms = CEV_EMERGENCY_GRACE_DEFAULT_MS;
    }
#if !defined(_WIN32)
    os->sig_pipe[0] = -1;
    os->sig_pipe[1] = -1;
    os->sig_watcher_started = 0;
#endif
    os->io_engine_active = (uint32_t)CEV_IO_ACTIVE_OFFLOAD;
#if defined(_WIN32)
    os->iocp_handle = NULL;
#if CEV_IO_ENGINE == CEV_IO_ENGINE_IOCP
    if (cev_iocp_init(os)) {
        os->io_engine_active = (uint32_t)CEV_IO_ACTIVE_IOCP;
    } else {
        cev_rt_trap("CreateIoCompletionPort failed under explicit --io=iocp");
    }
#elif CEV_IO_ENGINE == CEV_IO_ENGINE_AUTO
    if (cev_iocp_init(os)) {
        os->io_engine_active = (uint32_t)CEV_IO_ACTIVE_IOCP;
    }
#endif
#endif
#if defined(__linux__)
    os->uring_fd = -1;
    os->uring_wake_efd = -1;
#if CEV_IO_ENGINE == CEV_IO_ENGINE_IO_URING
    if (cev_io_uring_init(os)) {
        os->io_engine_active = (uint32_t)CEV_IO_ACTIVE_IO_URING;
    } else {
        cev_rt_trap("io_uring_setup failed under explicit --io=io_uring");
    }
#elif CEV_IO_ENGINE == CEV_IO_ENGINE_AUTO
    if (cev_io_uring_init(os)) {
        os->io_engine_active = (uint32_t)CEV_IO_ACTIVE_IO_URING;
    }
#endif
#endif
    cev_mutex_init(&os->timer_lock);
    cev_cond_init(&os->timer_cv);

    uint32_t w_stack = (cfg != NULL && cfg->worker_stack_size != 0u)
                           ? cfg->worker_stack_size
                           : CEV_DEFAULT_WORKER_STACK_BYTES;
    uint32_t b_stack = (cfg != NULL && cfg->blocking_stack_size != 0u)
                           ? cfg->blocking_stack_size
                           : CEV_DEFAULT_BLOCKING_STACK_BYTES;
    if (w_stack < 65536u) w_stack = 65536u;
    if (b_stack < 65536u) b_stack = 65536u;
    os->worker_stack_size = w_stack;
    os->blocking_stack_size = b_stack;

    uint32_t ts_us = (cfg != NULL && cfg->timeslice_us != 0u)
                         ? cfg->timeslice_us
                         : CEV_DEFAULT_TIMESLICE_US;
    uint64_t slice_ticks = cev_os_us_to_ticks(ts_us);
    uint64_t now = cev_os_now_ticks();

    for (uint32_t i = 0; i < num_workers; ++i) {
        workers[i].rt = rt;
        workers[i].worker_id = i;
        workers[i].cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
        workers[i].slice_budget = CEV_SLICE_BUDGET_DEFAULT;
        workers[i].deadline_ticks = now + slice_ticks;
    }

    rt->num_workers = num_workers;
    rt->workers = workers;
    rt->os_state = os;
    rt->slice_ticks = slice_ticks;
    return CEV_RT_OK;
}

int cev_rt_submit(CevRt *rt, const CevSqe *sqe) {
    if (rt == NULL || rt->os_state == NULL || sqe == NULL) {
        return CEV_RT_ERR_INVALID;
    }
    if (sqe->opcode != CEV_OP_CALL_FN) {
        return CEV_RT_ERR_INVALID;
    }

#if CEV_RT_STATS
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_mutex_lock(&os->aux_lock);
    os->host_sqes_pushed += 1u;
    cev_mutex_unlock(&os->aux_lock);
#endif

    /* Fast path: lock-free push straight into the SQ MPMC ring. */
    if (cev_rt_host_try_push_sq(rt, sqe) != 0) {
        return CEV_RT_OK;
    }

    /* Ring saturated: materialize using oversize aligned alloc so we never race worker freelists. */
    size_t alloc_size = sqe->aux < 128u ? 128u : (size_t)sqe->aux;
    CevFrameHdr *f = (CevFrameHdr *)cev_aligned_alloc(64u, alloc_size);
    if (f == NULL) {
        return CEV_RT_ERR_NOMEM;
    }
    memset(f, 0, sizeof(*f));
    f->step_fn = (void *)(uintptr_t)sqe->target;
    f->parent = (void *)(uintptr_t)sqe->user_data;
    f->size_class = (uint8_t)CEV_SLAB_OVERSIZE;
    f->flags = (uint8_t)CEV_FRM_F_COUNTED;
    if ((sqe->flags & CEV_SQE_F_ROOT) != 0u) {
        f->flags |= (uint8_t)CEV_FRM_F_ROOT;
    }
    if ((sqe->flags & CEV_SQE_F_DETACHED) != 0u) {
        f->flags |= (uint8_t)CEV_FRM_F_DETACHED;
    }
    f->parent_slot = sqe->slot;
    memcpy((uint8_t *)f + sizeof(*f), sqe->args, sizeof(sqe->args));

#if CEV_RT_STATS
    cev_mutex_lock(&os->aux_lock);
    os->host_frames_allocated += 1u;
    cev_mutex_unlock(&os->aux_lock);
#endif

    atomic_fetch_add_explicit((_Atomic int64_t *)&rt->active_tasks, 1, memory_order_seq_cst);
    cev_os_overflow_push(rt, f);
    return CEV_RT_OK;
}

/*
 * Process-level two-stage emergency signal handling (DESIGN.md section 19.3).
 * Stage 1 (first SIGINT/SIGTERM or Windows console ctrl): atomically records
 * emergency_exit_code and sets rt->shutdown = 1 so workers unwind promptly,
 * skipping drain, package fini, and on_exit.
 * Stage 2 (second signal during teardown): immediate hard exit without waiting.
 */
static _Atomic(CevRt *) g_active_rt = NULL;
static _Atomic int32_t g_emergency_stage = 0;
static _Atomic uint32_t g_emergency_grace_ms = CEV_EMERGENCY_GRACE_DEFAULT_MS;

static void cev_rt_request_emergency_shutdown_signal_safe(CevRt *rt, int exit_code) {
    if (rt == NULL || rt->os_state == NULL) {
        return;
    }
    int32_t code = (exit_code != 0) ? (int32_t)exit_code : 130;
    CevOsState *os = (CevOsState *)rt->os_state;
    int32_t expected = 0;
    atomic_compare_exchange_strong_explicit(
        (_Atomic int32_t *)&os->emergency_exit_code, &expected, code,
        memory_order_seq_cst, memory_order_relaxed);
    atomic_store_explicit((_Atomic int32_t *)&rt->shutdown, 1, memory_order_seq_cst);
}

void cev_rt_request_emergency_shutdown(CevRt *rt, int exit_code) {
    if (rt == NULL || rt->os_state == NULL) {
        return;
    }
    cev_rt_request_emergency_shutdown_signal_safe(rt, exit_code);
    cev_os_wake_all(rt);
}

int cev_rt_emergency_exit_code(const CevRt *rt) {
    if (rt == NULL || rt->os_state == NULL) {
        return 0;
    }
    const CevOsState *os = (const CevOsState *)rt->os_state;
    return (int)atomic_load_explicit(
        (const _Atomic int32_t *)&os->emergency_exit_code, memory_order_acquire);
}

void cev_rt_emergency_exit_now(int code) {
#if defined(_WIN32)
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    ExitProcess((UINT)code);
#else
    _exit(code);
#endif
}

#if defined(_WIN32)
static BOOL WINAPI cev_console_ctrl_handler(DWORD ctrl_type) {
    int code = 0;
    if (ctrl_type == CTRL_C_EVENT) {
        code = 130;
    } else if (ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        code = 143;
    } else {
        return FALSE;
    }
    int32_t prev = atomic_fetch_add_explicit(&g_emergency_stage, 1, memory_order_seq_cst);
    if (prev >= 1) {
        /* Second signal during grace: immediate hard exit with second signal's code. */
        TerminateProcess(GetCurrentProcess(), (UINT)code);
        return TRUE;
    }
    uint32_t grace = atomic_load_explicit(&g_emergency_grace_ms, memory_order_acquire);
    if (grace == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        TerminateProcess(GetCurrentProcess(), (UINT)code);
        return TRUE;
    }
    CevRt *rt = atomic_load_explicit(&g_active_rt, memory_order_acquire);
    if (rt != NULL) {
        cev_rt_request_emergency_shutdown(rt, code);
    }
    /* Console control handler runs on an OS-spawned thread; hard-exit after grace if workers hang. */
    Sleep(grace);
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    return TRUE;
}

static void cev_signal_handlers_install(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_store_explicit(&g_emergency_stage, 0, memory_order_seq_cst);
    atomic_store_explicit(&g_emergency_grace_ms, os->emergency_grace_ms, memory_order_release);
    atomic_store_explicit(&g_active_rt, rt, memory_order_release);
    SetConsoleCtrlHandler(cev_console_ctrl_handler, TRUE);
}

static void cev_signal_handlers_uninstall(CevRt *rt) {
    CevRt *expected = rt;
    if (atomic_compare_exchange_strong_explicit(
            &g_active_rt, &expected, NULL, memory_order_acq_rel, memory_order_relaxed)) {
        SetConsoleCtrlHandler(cev_console_ctrl_handler, FALSE);
    }
}
#else
static struct sigaction g_prev_sigint;
static struct sigaction g_prev_sigterm;
static int g_sigint_installed = 0;
static int g_sigterm_installed = 0;
static _Atomic int g_sig_wake_fd = -1;

static void *cev_posix_sig_watcher_proc(void *arg) {
    CevRt *rt = (CevRt *)arg;
    CevOsState *os = (CevOsState *)rt->os_state;
    uint8_t sig_byte = 0u;
    for (;;) {
        ssize_t r = read(os->sig_pipe[0], &sig_byte, 1u);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0 || sig_byte == 0u) {
            /* Clean normal-exit shutdown signal from cev_signal_handlers_uninstall. */
            return NULL;
        }
        break;
    }
    int exit_code = (int)sig_byte;
    if (os->emergency_grace_ms == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        _exit(exit_code);
    }
    /* Wake all parked workers outside the async-signal handler context. */
    cev_os_wake_all(rt);
    uint64_t start_ns = cev_os_now_ticks();
    uint64_t grace_ns = (uint64_t)os->emergency_grace_ms * 1000000ull;
    for (;;) {
        uint64_t now_ns = cev_os_now_ticks();
        uint64_t elapsed = (now_ns >= start_ns) ? (now_ns - start_ns) : 0ull;
        if (elapsed >= grace_ns) {
            _exit(exit_code);
        }
        uint64_t rem_ms = (grace_ns - elapsed + 999999ull) / 1000000ull;
        if (rem_ms > 1000ull) {
            rem_ms = 1000ull;
        }
        struct pollfd pfd;
        pfd.fd = os->sig_pipe[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)rem_ms);
        if (pr > 0) {
            uint8_t next_b = 0u;
            ssize_t r2 = read(os->sig_pipe[0], &next_b, 1u);
            if (r2 <= 0 || next_b == 0u) {
                return NULL;
            }
            _exit((int)next_b);
        }
    }
}

static void cev_posix_signal_handler(int sig) {
    int code = 128 + sig;
    int32_t prev = atomic_fetch_add_explicit(&g_emergency_stage, 1, memory_order_seq_cst);
    if (prev >= 1) {
        /* Second signal during grace: immediate hard exit with second signal's code. */
        _exit(code);
    }
    uint32_t grace = atomic_load_explicit(&g_emergency_grace_ms, memory_order_acquire);
    if (grace == CEV_EMERGENCY_GRACE_IMMEDIATE) {
        _exit(code);
    }
    CevRt *rt = atomic_load_explicit(&g_active_rt, memory_order_acquire);
    if (rt != NULL) {
        cev_rt_request_emergency_shutdown_signal_safe(rt, code);
    }
    int wfd = atomic_load_explicit(&g_sig_wake_fd, memory_order_acquire);
    if (wfd >= 0) {
        uint8_t b = (uint8_t)(code & 0xFF);
        ssize_t r = write(wfd, &b, 1u);
        (void)r;
    }
}

static void cev_signal_handlers_install(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    os->sig_pipe[0] = -1;
    os->sig_pipe[1] = -1;
    os->sig_watcher_started = 0;
    if (pipe(os->sig_pipe) == 0) {
        (void)fcntl(os->sig_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(os->sig_pipe[1], F_SETFD, FD_CLOEXEC);
        (void)fcntl(os->sig_pipe[1], F_SETFL, O_NONBLOCK);
        if (cev_thread_spawn(&os->sig_watcher_thread, cev_posix_sig_watcher_proc, rt, 256u * 1024u)) {
            os->sig_watcher_started = 1;
        } else {
            close(os->sig_pipe[0]);
            close(os->sig_pipe[1]);
            os->sig_pipe[0] = -1;
            os->sig_pipe[1] = -1;
        }
    }
    atomic_store_explicit(&g_emergency_stage, 0, memory_order_seq_cst);
    atomic_store_explicit(&g_emergency_grace_ms, os->emergency_grace_ms, memory_order_release);
    atomic_store_explicit(&g_sig_wake_fd, os->sig_pipe[1], memory_order_release);
    atomic_store_explicit(&g_active_rt, rt, memory_order_release);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = cev_posix_signal_handler;
    sigemptyset(&sa.sa_mask);
    /* Intentionally omit SA_RESTART so SIGINT/SIGTERM interrupt blocking syscalls (EINTR) for prompt emergency unwind. */
    sa.sa_flags = 0;
    g_sigint_installed = (sigaction(SIGINT, &sa, &g_prev_sigint) == 0);
    g_sigterm_installed = (sigaction(SIGTERM, &sa, &g_prev_sigterm) == 0);
}

static void cev_signal_handlers_uninstall(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    CevRt *expected = rt;
    if (atomic_compare_exchange_strong_explicit(
            &g_active_rt, &expected, NULL, memory_order_acq_rel, memory_order_relaxed)) {
        if (g_sigint_installed) {
            sigaction(SIGINT, &g_prev_sigint, NULL);
            g_sigint_installed = 0;
        }
        if (g_sigterm_installed) {
            sigaction(SIGTERM, &g_prev_sigterm, NULL);
            g_sigterm_installed = 0;
        }
        atomic_store_explicit(&g_sig_wake_fd, -1, memory_order_release);
    }
    if (os->sig_watcher_started) {
        if (os->sig_pipe[1] >= 0) {
            uint8_t stop = 0u;
            ssize_t r = write(os->sig_pipe[1], &stop, 1u);
            (void)r;
        }
        cev_thread_join(os->sig_watcher_thread);
        os->sig_watcher_started = 0;
    }
    if (os->sig_pipe[0] >= 0) {
        close(os->sig_pipe[0]);
        os->sig_pipe[0] = -1;
    }
    if (os->sig_pipe[1] >= 0) {
        close(os->sig_pipe[1]);
        os->sig_pipe[1] = -1;
    }
}
#endif

int cev_rt_run(CevRt *rt, CevCqe *out_root_cqe) {
    if (rt == NULL || rt->os_state == NULL) {
        return CEV_RT_ERR_INVALID;
    }

    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_store_explicit((_Atomic int32_t *)&os->emergency_exit_code, 0, memory_order_seq_cst);
    atomic_store_explicit((_Atomic int32_t *)&rt->shutdown, 0, memory_order_seq_cst);
    atomic_store_explicit((_Atomic uint64_t *)&rt->root_done, 0u, memory_order_seq_cst);
    memset(&rt->root_cqe, 0, sizeof(rt->root_cqe));

    if (atomic_load_explicit((_Atomic int64_t *)&rt->active_tasks, memory_order_seq_cst) <= 0) {
        return CEV_RT_OK;
    }

    if (os->install_signal_handlers != 0u) {
        cev_signal_handlers_install(rt);
    }

    uint64_t now = cev_os_now_ticks();
    for (uint32_t i = 0u; i < rt->num_workers; ++i) {
        rt->workers[i].slice_budget = CEV_SLICE_BUDGET_DEFAULT;
        rt->workers[i].deadline_ticks = now + rt->slice_ticks;
    }

    uint32_t spawned = 0u;
    for (uint32_t i = 1u; i < rt->num_workers; ++i) {
        if (!cev_thread_spawn(&os->threads[i], cev_thread_proc, &rt->workers[i], os->worker_stack_size)) {
            atomic_store_explicit((_Atomic int32_t *)&rt->shutdown, 1, memory_order_seq_cst);
            cev_os_wake_all(rt);
            for (uint32_t j = 0u; j < spawned; ++j) {
                cev_thread_join(os->threads[j + 1u]);
            }
            if (os->install_signal_handlers != 0u) {
                cev_signal_handlers_uninstall(rt);
            }
            return CEV_RT_ERR_THREAD;
        }
        spawned += 1u;
    }

    /* Run worker 0 directly on the calling thread; crosses ccc -> preserve_nonecc once. */
    cev_tls_set_worker(&rt->workers[0]);
    cev_rt_worker_enter(&rt->workers[0]);
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);

    cev_os_wake_all(rt);
    if (os->install_signal_handlers != 0u && cev_rt_emergency_exit_code(rt) != 0) {
        /* Hosted owns-main emergency exit: skip joining worker threads so busy-looping
         * core workers cannot block OS hard exit in hosted main. */
        return CEV_RT_OK;
    }
    for (uint32_t i = 1u; i < rt->num_workers; ++i) {
        cev_thread_join(os->threads[i]);
    }
    if (os->install_signal_handlers != 0u) {
        cev_signal_handlers_uninstall(rt);
    }

    if (out_root_cqe != NULL &&
        atomic_load_explicit((_Atomic uint64_t *)&rt->root_done, memory_order_acquire) != 0u) {
        *out_root_cqe = rt->root_cqe;
    }
    return CEV_RT_OK;
}

void cev_rt_register_fini(CevWorker *w, CevPkgFiniNode *node) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL ||
        node == NULL || node->step_fn == NULL) {
        return;
    }
    CevOsState *os = (CevOsState *)w->rt->os_state;
    cev_mutex_lock(&os->aux_lock);
    node->next = os->fini_head;
    os->fini_head = node;
    cev_mutex_unlock(&os->aux_lock);
}

int cev_rt_run_fini_stack(CevRt *rt) {
    if (rt == NULL || rt->os_state == NULL) {
        return CEV_RT_ERR_INVALID;
    }
    CevOsState *os = (CevOsState *)rt->os_state;
    for (;;) {
        if (cev_rt_emergency_exit_code(rt) != 0) {
            return CEV_RT_OK;
        }
        cev_mutex_lock(&os->aux_lock);
        CevPkgFiniNode *node = os->fini_head;
        if (node != NULL) {
            os->fini_head = node->next;
            node->next = NULL;
        }
        cev_mutex_unlock(&os->aux_lock);
        if (node == NULL) {
            return CEV_RT_OK;
        }
        if (node->step_fn == NULL) {
            continue;
        }
        CevSqe sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.opcode = CEV_OP_CALL_FN;
        sqe.flags = CEV_SQE_F_ROOT;
        sqe.target = (uint64_t)(uintptr_t)node->step_fn;
        sqe.aux = (node->frame_size >= (uint64_t)sizeof(CevFrameHdr))
                      ? node->frame_size
                      : (uint64_t)sizeof(CevFrameHdr);
        int rc = cev_rt_submit(rt, &sqe);
        if (rc != CEV_RT_OK) {
            return rc;
        }
        CevCqe cqe;
        memset(&cqe, 0, sizeof(cqe));
        rc = cev_rt_run(rt, &cqe);
        if (rc != CEV_RT_OK) {
            return rc;
        }
    }
}

void cev_rt_get_stats(const CevRt *rt, CevRtStats *out_stats) {
    if (rt == NULL || rt->os_state == NULL || out_stats == NULL) {
        return;
    }
    memset(out_stats, 0, sizeof(*out_stats));

#if CEV_RT_STATS
    CevOsState *os = (CevOsState *)rt->os_state;

    for (uint32_t i = 0u; i < rt->num_workers; ++i) {
        CevWorker *w = &rt->workers[i];
        out_stats->frames_allocated += CEV_STAT_READ_LOCAL(w->frames_allocated);
        out_stats->frames_freed += CEV_STAT_READ_LOCAL(w->frames_freed);
        out_stats->steps_executed += CEV_STAT_READ_LOCAL(w->steps_executed);
        out_stats->sqes_pushed += CEV_STAT_READ_LOCAL(w->sqes_pushed);
        out_stats->cqes_pushed += CEV_STAT_READ_LOCAL(w->cqes_pushed);
        out_stats->preemptions += CEV_STAT_READ_LOCAL(w->preemptions);
        out_stats->fast_calls += CEV_STAT_READ_LOCAL(w->fast_calls);
        out_stats->fast_returns += CEV_STAT_READ_LOCAL(w->fast_returns);
        out_stats->fast_yields += CEV_STAT_READ_LOCAL(w->fast_yields);
    }

    cev_mutex_lock(&os->blk_lock);
    out_stats->blocking_threads_spawned = os->blk_total_spawned;
    out_stats->offload_jobs_executed = os->offload_jobs_executed;
    out_stats->frames_allocated += os->blk_retired_frames_allocated;
    out_stats->frames_freed += os->blk_retired_frames_freed;
    out_stats->steps_executed += os->blk_retired_steps_executed;
    out_stats->sqes_pushed += os->blk_retired_sqes_pushed;
    out_stats->cqes_pushed += os->blk_retired_cqes_pushed;
    out_stats->fast_calls += os->blk_retired_fast_calls;
    out_stats->fast_returns += os->blk_retired_fast_returns;
    out_stats->fast_yields += os->blk_retired_fast_yields;
    for (CevBlkSlot *s = os->blk_slots_head; s != NULL; s = s->next) {
        CevWorker *bw = &s->worker;
        out_stats->frames_allocated += CEV_STAT_READ_LOCAL(bw->frames_allocated);
        out_stats->frames_freed += CEV_STAT_READ_LOCAL(bw->frames_freed);
        out_stats->steps_executed += CEV_STAT_READ_LOCAL(bw->steps_executed);
        out_stats->sqes_pushed += CEV_STAT_READ_LOCAL(bw->sqes_pushed);
        out_stats->cqes_pushed += CEV_STAT_READ_LOCAL(bw->cqes_pushed);
        out_stats->fast_calls += CEV_STAT_READ_LOCAL(bw->fast_calls);
        out_stats->fast_returns += CEV_STAT_READ_LOCAL(bw->fast_returns);
        out_stats->fast_yields += CEV_STAT_READ_LOCAL(bw->fast_yields);
    }
    cev_mutex_unlock(&os->blk_lock);

    cev_mutex_lock(&os->aux_lock);
    out_stats->frames_allocated += os->host_frames_allocated;
    out_stats->sqes_pushed += os->host_sqes_pushed;
    out_stats->slab_chunks_allocated = os->slab_chunks_allocated;
    out_stats->overflow_pushes = os->overflow_pushes;
    out_stats->io_engine_active = os->io_engine_active;
    out_stats->io_uring_ops = os->io_uring_ops;
    out_stats->io_iocp_ops = os->io_iocp_ops;
    out_stats->io_offload_ops = os->io_offload_ops;
    cev_mutex_unlock(&os->aux_lock);
#endif
}

void cev_rt_destroy(CevRt *rt) {
    if (rt == NULL || rt->os_state == NULL) {
        return;
    }
    CevOsState *os = (CevOsState *)rt->os_state;

#if defined(_WIN32)
    if (os->iocp_handle != NULL || os->iocp_poller_started != 0) {
        cev_iocp_destroy(os);
    }
#endif
#if defined(__linux__)
    if (os->uring_fd >= 0 || os->uring_poller_started != 0) {
        cev_io_uring_destroy(os);
    }
#endif

    /* Shut down and join the lazily spawned async timer thread first. */
    cev_mutex_lock(&os->timer_lock);
    os->timer_shutdown = 1;
    int timer_was_started = os->timer_started;
    cev_cond_broadcast(&os->timer_cv);
    cev_mutex_unlock(&os->timer_lock);
    if (timer_was_started != 0) {
        cev_thread_join(os->timer_thread);
    }
    cev_aligned_free(os->timer_worker);
    cev_heap_free(os->timer_heap);
    cev_cond_destroy(&os->timer_cv);
    cev_mutex_destroy(&os->timer_lock);

    /* Shut down and join any lazily spawned dedicated blocking threads first. */
    cev_mutex_lock(&os->blk_lock);
    os->blk_shutdown = 1;
    cev_cond_broadcast(&os->blk_cv);
    for (CevBlkSlot *s = os->blk_slots_head; s != NULL; s = s->next) {
        cev_mutex_lock(&s->mbox_lock);
        cev_cond_broadcast(&s->mbox_cv);
        cev_mutex_unlock(&s->mbox_lock);
    }
    CevBlkSlot *join_list = os->blk_slots_head;
    os->blk_slots_head = NULL;
    os->blk_slots_tail = NULL;
    cev_mutex_unlock(&os->blk_lock);

    for (CevBlkSlot *s = join_list; s != NULL; ) {
        CevBlkSlot *next = s->next;
        cev_thread_join(s->thread);
        cev_cond_destroy(&s->mbox_cv);
        cev_mutex_destroy(&s->mbox_lock);
        cev_aligned_free(s);
        s = next;
    }

    /* Wait for any self-detached temporary threads that were already mid-exit. */
    cev_mutex_lock(&os->blk_lock);
    while (os->blk_live > 0u) {
        cev_cond_wait(&os->blk_done_cv, &os->blk_lock);
    }
    cev_mutex_unlock(&os->blk_lock);

    CevBlkJob *jb = os->blk_head;
    while (jb != NULL) {
        CevBlkJob *next = jb->next;
        cev_heap_free(jb);
        jb = next;
    }
    cev_cond_destroy(&os->blk_done_cv);
    cev_cond_destroy(&os->blk_cv);
    cev_mutex_destroy(&os->blk_lock);

    /* Free any unconsumed frames left in the overflow queue. */
    CevFrameHdr *ov = os->ov_head;
    while (ov != NULL) {
        CevFrameHdr *next = (CevFrameHdr *)ov->next_ready;
        if (ov->size_class == (uint8_t)CEV_SLAB_OVERSIZE) {
            cev_aligned_free(ov);
        }
        ov = next;
    }

    /* Release all slab backing chunks owned by this runtime instance. */
    CevSlabChunk *chunk = os->chunks_head;
    while (chunk != NULL) {
        CevSlabChunk *next = chunk->next;
        cev_aligned_free(chunk->memory);
        cev_heap_free(chunk);
        chunk = next;
    }

    cev_ring_destroy(&rt->cq);
    cev_ring_destroy(&rt->sq);
    cev_aligned_free(rt->workers);
    cev_heap_free(os->threads);
    cev_mutex_destroy(&os->aux_lock);
    cev_cond_destroy(&os->park_cv);
    cev_mutex_destroy(&os->park_lock);
    cev_heap_free(os);
    memset(rt, 0, sizeof(*rt));
}

/* Runtime print and trap helpers invoked from compiled Cev LLVM IR (ccc). */
#if defined(_WIN32)

static void cev_win_write_std(DWORD std_handle_id, const char *ptr, size_t len) {
    if (ptr == NULL || len == 0u) {
        return;
    }
    HANDLE h = GetStdHandle(std_handle_id);
    if (h == NULL || h == INVALID_HANDLE_VALUE) {
        return;
    }
    size_t off = 0u;
    while (off < len) {
        size_t rem = len - off;
        DWORD chunk = rem > 0x40000000u ? 0x40000000u : (DWORD)rem;
        DWORD written = 0u;
        if (!WriteFile(h, ptr + off, chunk, &written, NULL) || written == 0u) {
            break;
        }
        off += (size_t)written;
    }
}

static size_t cev_cstr_len(const char *s) {
    size_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

void cev_rt_print_str(const char *ptr, uint64_t len) {
    if (ptr != NULL && len > 0u) {
        cev_win_write_std(STD_OUTPUT_HANDLE, ptr, (size_t)len);
    }
}

void cev_rt_print_u64(uint64_t v) {
    char buf[24];
    size_t i = sizeof(buf);
    if (v == 0u) {
        buf[--i] = '0';
    } else {
        while (v != 0u) {
            buf[--i] = (char)('0' + (v % 10u));
            v /= 10u;
        }
    }
    cev_win_write_std(STD_OUTPUT_HANDLE, buf + i, sizeof(buf) - i);
}

void cev_rt_print_i64(int64_t v) {
    if (v < 0) {
        char minus = '-';
        cev_win_write_std(STD_OUTPUT_HANDLE, &minus, 1u);
        uint64_t mag = (uint64_t)(-(v + 1)) + 1u;
        cev_rt_print_u64(mag);
    } else {
        cev_rt_print_u64((uint64_t)v);
    }
}

void cev_rt_print_f64(double v) {
    /* Zero-CRT %g-style formatter (6 significant digits, strips trailing zeros). */
    uint64_t bits = 0u;
    memcpy(&bits, &v, sizeof(bits));
    uint64_t sign = bits >> 63u;
    uint64_t exp_bits = (bits >> 52u) & 0x7FFu;
    uint64_t frac_bits = bits & 0x000FFFFFFFFFFFFFu;

    if (exp_bits == 0x7FFu) {
        if (frac_bits != 0u) {
            cev_win_write_std(STD_OUTPUT_HANDLE, "nan", 3u);
        } else if (sign != 0u) {
            cev_win_write_std(STD_OUTPUT_HANDLE, "-inf", 4u);
        } else {
            cev_win_write_std(STD_OUTPUT_HANDLE, "inf", 3u);
        }
        return;
    }

    char out[64];
    size_t pos = 0u;
    if (sign != 0u) {
        out[pos++] = '-';
        v = -v;
    }
    if (v == 0.0) {
        out[pos++] = '0';
        cev_win_write_std(STD_OUTPUT_HANDLE, out, pos);
        return;
    }

    int exp10 = 0;
    double norm = v;
    while (norm >= 10.0) {
        norm *= 0.1;
        exp10++;
    }
    while (norm < 1.0) {
        norm *= 10.0;
        exp10--;
    }

    /* Extract 6 rounded significant decimal digits. */
    uint64_t scaled = (uint64_t)(norm * 100000.0 + 0.5);
    if (scaled >= 1000000u) {
        scaled /= 10u;
        exp10++;
    }
    char digits[6];
    for (int k = 5; k >= 0; --k) {
        digits[k] = (char)('0' + (scaled % 10u));
        scaled /= 10u;
    }
    int sig = 6;
    while (sig > 1 && digits[sig - 1] == '0') {
        sig--;
    }

    if (exp10 >= -4 && exp10 < 6) {
        if (exp10 < 0) {
            out[pos++] = '0';
            out[pos++] = '.';
            for (int z = -1; z > exp10; --z) {
                out[pos++] = '0';
            }
            for (int k = 0; k < sig; ++k) {
                out[pos++] = digits[k];
            }
        } else {
            int int_digits = exp10 + 1;
            for (int k = 0; k < int_digits; ++k) {
                out[pos++] = (k < sig) ? digits[k] : '0';
            }
            if (sig > int_digits) {
                out[pos++] = '.';
                for (int k = int_digits; k < sig; ++k) {
                    out[pos++] = digits[k];
                }
            }
        }
    } else {
        out[pos++] = digits[0];
        if (sig > 1) {
            out[pos++] = '.';
            for (int k = 1; k < sig; ++k) {
                out[pos++] = digits[k];
            }
        }
        out[pos++] = 'e';
        if (exp10 < 0) {
            out[pos++] = '-';
            exp10 = -exp10;
        } else {
            out[pos++] = '+';
        }
        if (exp10 >= 100) {
            out[pos++] = (char)('0' + (exp10 / 100));
            exp10 %= 100;
        }
        out[pos++] = (char)('0' + (exp10 / 10));
        out[pos++] = (char)('0' + (exp10 % 10));
    }

    cev_win_write_std(STD_OUTPUT_HANDLE, out, pos);
}

void cev_rt_print_bool(int32_t v) {
    if (v != 0) {
        cev_win_write_std(STD_OUTPUT_HANDLE, "true", 4u);
    } else {
        cev_win_write_std(STD_OUTPUT_HANDLE, "false", 5u);
    }
}

void cev_rt_print_ptr(const void *p) {
    static const char k_hex[] = "0123456789ABCDEF";
    uintptr_t val = (uintptr_t)p;
    char buf[18];
    buf[0] = '0';
    buf[1] = 'x';
    for (int i = 0; i < 16; ++i) {
        unsigned shift = (unsigned)((15 - i) * 4);
        buf[2 + i] = k_hex[(val >> shift) & 0xFu];
    }
    cev_win_write_std(STD_OUTPUT_HANDLE, buf, sizeof(buf));
}

void cev_rt_print_byte(int32_t ch) {
    char c = (char)ch;
    cev_win_write_std(STD_OUTPUT_HANDLE, &c, 1u);
}

void cev_rt_trap(const char *msg) {
    const char *text = msg != NULL ? msg : "trap";
    cev_win_write_std(STD_ERROR_HANDLE, "cev runtime error: ", 19u);
    cev_win_write_std(STD_ERROR_HANDLE, text, cev_cstr_len(text));
    cev_win_write_std(STD_ERROR_HANDLE, "\n", 1u);
    TerminateProcess(GetCurrentProcess(), 3u);
    for (;;) {
    }
}

#else

static void cev_posix_write_fd(int fd, const char *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

void cev_rt_print_str(const char *ptr, uint64_t len) {
    if (ptr != NULL && len > 0u) {
        cev_posix_write_fd(STDOUT_FILENO, ptr, (size_t)len);
    }
}

void cev_rt_print_i64(int64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%lld", (long long)v);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_u64(uint64_t v) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)v);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_f64(double v) {
    char buf[64];
    int n = snprintf(buf, sizeof(buf), "%g", v);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_bool(int32_t v) {
    if (v != 0) {
        cev_posix_write_fd(STDOUT_FILENO, "true", 4u);
    } else {
        cev_posix_write_fd(STDOUT_FILENO, "false", 5u);
    }
}

void cev_rt_print_ptr(const void *p) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%p", p);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1u;
        cev_posix_write_fd(STDOUT_FILENO, buf, len);
    }
}

void cev_rt_print_byte(int32_t ch) {
    char c = (char)ch;
    cev_posix_write_fd(STDOUT_FILENO, &c, 1u);
}

void cev_rt_trap(const char *msg) {
    const char *text = msg != NULL ? msg : "trap";
    cev_posix_write_fd(STDERR_FILENO, "cev runtime error: ", 19u);
    cev_posix_write_fd(STDERR_FILENO, text, strlen(text));
    cev_posix_write_fd(STDERR_FILENO, "\n", 1u);
    abort();
}

#endif
