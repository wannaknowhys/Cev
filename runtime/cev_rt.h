#ifndef CEV_RT_H
#define CEV_RT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Runtime ABI version checked by cevc driver before compiling/linking. */
#define CEV_RT_ABI_VERSION 3u

/* Size-class pool covers 64, 128, 256, 512, 1024, and 2048 byte frames. */
#define CEV_SLAB_CLASSES 6u
#define CEV_SLAB_OVERSIZE 0xFFu
#define CEV_CQ_BUDGET_DEFAULT 32u
#define CEV_SLICE_BUDGET_DEFAULT 64
#define CEV_DEFAULT_TIMESLICE_US 200u
#define CEV_DEFAULT_MAX_BLOCKING_THREADS 16u
#define CEV_DEFAULT_BLOCKING_IDLE_TIMEOUT_MS 5000u
#define CEV_BLOCKING_UNBOUNDED UINT32_MAX
#define CEV_DEFAULT_WORKER_STACK_BYTES (4u * 1024u * 1024u)
#define CEV_DEFAULT_BLOCKING_STACK_BYTES (4u * 1024u * 1024u)
#define CEV_EMERGENCY_GRACE_DEFAULT_MS 500u
#define CEV_EMERGENCY_GRACE_IMMEDIATE UINT32_MAX

/* Runtime API error codes. */
enum CevRtErr {
    CEV_RT_OK = 0,
    CEV_RT_ERR_INVALID = 1,
    CEV_RT_ERR_NOMEM = 2,
    CEV_RT_ERR_THREAD = 3,
    CEV_RT_ERR_STATE = 4
};

/* Baseline SQE opcodes. */
enum CevSqeOp {
    CEV_OP_NOP = 0,
    /* Allocate a frame for step_fn (target), size >= aux (min 128), copy args[0..3] to frame + 64. */
    CEV_OP_CALL_FN = 1,
    /* Internal scheduler opcode: resume an existing heap frame (not accepted by cev_rt_submit). */
    CEV_OP_RESUME_FRM = 2
};

/* SQE flags: bits 0..1 encode soft placement hints (reserved for multi-queue schedulers). */
enum CevSqeFlags {
    CEV_SQE_PLACE_MASK = 0x0003u,
    CEV_SQE_PLACE_AUTO = 0x0000u,
    CEV_SQE_PLACE_LOCAL = 0x0001u,
    CEV_SQE_PLACE_SPREAD = 0x0002u,

    CEV_SQE_F_DETACHED = 0x0010u,
    CEV_SQE_F_ROOT = 0x0020u
};

/* CQE completion flags. */
enum CevCqeFlags {
    CEV_CQE_F_NONE = 0x0000u,
    CEV_CQE_F_DETACHED = 0x0010u,
    CEV_CQE_F_ROOT = 0x0020u,
    CEV_CQE_F_MORE = 0x0040u
};

/* CevFrameHdr flags (uint8_t). */
enum CevFrameFlags {
    CEV_FRM_F_ROOT = 0x01u,
    CEV_FRM_F_DETACHED = 0x02u,
    CEV_FRM_F_REENTRANT = 0x04u,
    CEV_FRM_F_ANY = 0x08u,
    CEV_FRM_F_COUNTED = 0x10u,
    CEV_FRM_F_DEDICATED = 0x20u,
    CEV_FRM_F_USER_REENTRANT = 0x40u
};

/* 64-byte Submission Queue Entry (one cache line). */
typedef struct CevSqe {
    uint16_t opcode;     /* offset 0: CevSqeOp or reentrant frame fn_id */
    uint16_t flags;      /* offset 2: CevSqeFlags (placement hints + lifecycle flags) */
    uint16_t slot;       /* offset 4: caller wait slot index, echoed into CevCqe.slot */
    uint16_t kind;       /* offset 6: QE domain / priority hint */
    uint64_t target;     /* offset 8: step_fn pointer, existing frame pointer, or handle */
    uint64_t user_data;  /* offset 16: waiting parent frame pointer (0 for root/spawn) */
    uint64_t aux;        /* offset 24: frame byte size for CEV_OP_CALL_FN, sret ptr, or offset */
    uint64_t args[4];    /* offset 32: 32-byte inline argument area */
} CevSqe;

/* 32-byte Completion Queue Entry (half cache line). */
typedef struct CevCqe {
    uint64_t user_data;  /* offset 0: echoed from CevSqe.user_data (waiting frame pointer) */
    uint32_t tag;        /* offset 8: 0 = Ok, nonzero = error number / error variant tag */
    uint16_t flags;      /* offset 12: CevCqeFlags */
    uint16_t slot;       /* offset 14: echoed from CevSqe.slot */
    uint64_t payload[2]; /* offset 16: 16-byte inline payload (scalar, str {ptr,len}, or error ctx) */
} CevCqe;

/* 64-byte Frame Header placed at offset 0 of every heap-allocated Cev frame. */
typedef struct CevFrameHdr {
    void *step_fn;       /* offset 0: preserve_nonecc void (*)(CevWorker *, CevFrameHdr *) */
    void *parent;        /* offset 8: owning parent frame pointer, NULL for root/spawn */
    void *next_ready;    /* offset 16: intrusive link for freelist or overflow ready queue */
    uint32_t ip;         /* offset 24: resume state machine IP */
    uint8_t size_class;  /* offset 28: 0..5 for slab pool, 0xFF for oversize aligned alloc */
    uint8_t flags;       /* offset 29: CevFrameFlags */
    uint16_t parent_slot;/* offset 30: echoed into CevCqe.slot on completion */
    CevCqe inbox;        /* offset 32: 32-byte completion receiver (CevCqe or <=32B hw CQE) */
} CevFrameHdr;

/* 64-byte intrusive MPSC mailbox node (fits size-class 0 slab; matches CevFrameHdr freelist/size_class/inbox). */
typedef struct CevMboxNode {
    void *mbox_next;     /* offset 0: atomic MPSC link (1 = SENTINEL) */
    uint64_t reserved0;  /* offset 8 */
    void *freelist_next; /* offset 16: matches CevFrameHdr.next_ready */
    uint32_t reserved1;  /* offset 24 */
    uint8_t size_class;  /* offset 28: matches CevFrameHdr.size_class */
    uint8_t flags;       /* offset 29 */
    uint16_t reserved2;  /* offset 30 */
    CevCqe cqe;          /* offset 32: delivered 32-byte CQE */
} CevMboxNode;

/* 32-byte MPSC mailbox header placed at offset 64 of every any-frame (CEV_FRM_F_REENTRANT). */
typedef struct CevReentrantHdr {
    void *mbox_head;     /* offset 0 (frame +64): atomic MPSC stack head (NULL=IDLE, 1=SENTINEL, ptr=ACTIVE) */
    void *local_queue;   /* offset 8 (frame +72): consumer-private FIFO drain list */
    uint64_t reserved[2];/* offset 16..32 (frame +80..96) */
} CevReentrantHdr;

/* 48-byte user reentrant frame header placed at offset 64 (CEV_FRM_F_USER_REENTRANT). */
typedef struct CevUserReentrantHdr {
    void *mbox_head;     /* offset 0  (frame +64): NULL=IDLE, 1=SENTINEL(BUSY), 2=CLOSED, ptr=Treiber stack */
    void *local_queue;   /* offset 8  (frame +72): consumer-private FIFO drain list (batch-reversed) */
    void *cur_caller;    /* offset 16 (frame +80): active caller CevFrameHdr* (NULL for spawn/none) */
    void *cur_sret;      /* offset 24 (frame +88): active >16B reply buffer (or init sret before first recv) */
    uint16_t cur_slot;   /* offset 32 (frame +96): echoed into CevCqe.slot on reply */
    uint16_t re_flags;   /* offset 34 (frame +98): bit 0 = init_done, bit 1 = has_req */
    uint32_t reserved0;  /* offset 36 (frame +100) */
    uint64_t reserved1;  /* offset 40 (frame +104..112) */
} CevUserReentrantHdr;

/* 40-byte header for slab-allocated user reentrant mailbox node; inline QE follows at align_up(40, alignof(Q)). */
typedef struct CevUserMboxNode {
    void *mbox_next;     /* offset 0:  atomic MPSC link (1 = SENTINEL) */
    void *caller_frame;  /* offset 8:  suspended caller CevFrameHdr* (NULL for spawn) */
    void *freelist_next; /* offset 16: matches CevFrameHdr.next_ready */
    uint32_t reserved0;  /* offset 24: matches CevFrameHdr.ip */
    uint8_t size_class;  /* offset 28: matches CevFrameHdr.size_class */
    uint8_t flags;       /* offset 29: 0 = request-reply / spawn SQE, 1 = reserved */
    uint16_t caller_slot;/* offset 30: echoed into CevCqe.slot on reply */
    void *sret_ptr;      /* offset 32: >16B reply destination in caller/any-frame (NULL if <=16B / spawn) */
} CevUserMboxNode;

/* 128-byte Vyukov bounded MPMC inline ring descriptor (separate cache lines for prod/cons). */
typedef struct CevRing {
    void *slots;         /* offset 0: contiguous array of inline elements */
    uint64_t *seqs;      /* offset 8: parallel sequence numbers preventing torn reads/writes */
    uint64_t mask;       /* offset 16: capacity - 1 (capacity must be a power of 2 >= 2) */
    uint64_t elem_size;  /* offset 24: element byte size (64 for SQ, 32 for CQ) */
    uint64_t enqueue_pos;/* offset 32: atomic producer cursor */
    uint64_t pad0[3];    /* offset 40..64 */
    uint64_t dequeue_pos;/* offset 64: atomic consumer cursor */
    uint64_t pad1[7];    /* offset 72..128 */
} CevRing;

struct CevRt;

/* 256-byte per-worker context passed as first arg (r12) inside preserve_nonecc. */
typedef struct CevWorker {
    /* Cache line 0 [0..64] */
    struct CevRt *rt;                  /* offset 0: owning runtime instance */
    uint32_t worker_id;                /* offset 8: 0..num_workers-1 */
    uint32_t cq_budget_rem;            /* offset 12: remaining CQ dispatches before forced SQ check */
    void *freelists[CEV_SLAB_CLASSES]; /* offset 16..64: intrusive local slab freelists */
    /* Cache line 1 [64..128] */
    int32_t slice_budget;              /* offset 64: 1-cycle step countdown before clock check */
    uint32_t is_dedicated;             /* offset 68: 0 = core async worker, 1 = dedicated blocking-pool thread */
    uint64_t deadline_ticks;           /* offset 72: monotonic clock deadline for preemption */
    uint64_t frames_allocated;         /* offset 80 */
    uint64_t frames_freed;             /* offset 88 */
    uint64_t steps_executed;           /* offset 96 */
    uint64_t sqes_pushed;              /* offset 104 */
    uint64_t cqes_pushed;              /* offset 112 */
    uint64_t preemptions;              /* offset 120 */
    /* Cache line 2 [128..192] */
    CevSqe scratch_sqe;                /* offset 128..192: per-worker fast-path SQE slot */
    /* Cache line 3 [192..256] */
    CevCqe scratch_cqe;                /* offset 192..224: per-worker fast-path CQE slot */
    uint64_t fast_calls;               /* offset 224 */
    uint64_t fast_returns;             /* offset 232 */
    uint64_t fast_yields;              /* offset 240 */
    uint64_t pad_tail;                 /* offset 248..256 */
} CevWorker;

/* 384-byte instance-scoped runtime state (zero global mutable state). */
typedef struct CevRt {
    CevRing sq;                /* offset 0..128 */
    CevRing cq;                /* offset 128..256 */
    int64_t active_tasks;      /* offset 256: atomic count of live counted tasks/frames */
    int32_t parked_workers;    /* offset 264: atomic count of workers parked or parking */
    int32_t shutdown;          /* offset 268: atomic nonzero when tearing down or aborting run */
    int32_t overflow_count;    /* offset 272: atomic count of frames in OS overflow ready queue */
    uint32_t num_workers;      /* offset 276: total worker count (including caller thread as 0) */
    CevWorker *workers;        /* offset 280: array of num_workers CevWorker structs */
    void *os_state;            /* offset 288: opaque platform synchronization & slab chunk list */
    uint64_t root_done;        /* offset 296: atomic 1 once root_cqe has been published */
    uint64_t slice_ticks;      /* offset 304: monotonic clock ticks per worker timeslice */
    int64_t reentrant_tasks;   /* offset 312: atomic count of live user reentrant frames */
    CevCqe root_cqe;           /* offset 320..352: captured root task completion */
    uint64_t pad_tail[4];      /* offset 352..384 */
} CevRt;

/* Configuration for cev_rt_init (0 selects defaults).
 * Note for embedded/library hosts (install_signal_handlers == 0): num_workers == 0
 * auto-sizes to available logical CPUs (and blocking soft_cap defaults to max(C, 4)).
 * Set explicit caps if sharing a high-core host process with other worker pools. */
typedef struct CevRtConfig {
    uint32_t num_workers;              /* 0 -> auto (available logical CPUs, min 1) */
    uint32_t sq_capacity;              /* 0 -> 1024 (must be power of 2 >= 2) */
    uint32_t cq_capacity;              /* 0 -> 2 * sq_capacity (must be power of 2 >= 2) */
    uint32_t timeslice_us;             /* 0 -> CEV_DEFAULT_TIMESLICE_US (200 us) */
    uint32_t max_blocking_threads;     /* soft_cap: 0 -> max(C, 4); UINT32_MAX -> unbounded */
    uint32_t worker_stack_size;        /* 0 -> CEV_DEFAULT_WORKER_STACK_BYTES (4 MiB) */
    uint32_t blocking_stack_size;      /* 0 -> CEV_DEFAULT_BLOCKING_STACK_BYTES (4 MiB) */
    uint32_t install_signal_handlers;  /* 0 -> embedded/library (default, no global hooks); 1 -> hosted owns-main */
    uint32_t emergency_grace_ms;       /* 0 -> 500ms default; CEV_EMERGENCY_GRACE_IMMEDIATE -> immediate hard exit */
    uint32_t max_blocking_hard_cap;    /* hard_cap: 0 -> max(4*C, max(soft_cap, 64)); == soft_cap -> no reserve (trap); UINT32_MAX -> unbounded */
    uint32_t blocking_idle_timeout_ms; /* 0 -> 5000ms (reclaim temp threads above soft_cap) */
} CevRtConfig;

/* Active IO engine reported in CevRtStats.io_engine_active. */
typedef enum CevIoActiveEngine {
    CEV_IO_ACTIVE_NONE = 0,
    CEV_IO_ACTIVE_OFFLOAD = 1,
    CEV_IO_ACTIVE_IO_URING = 2,
    CEV_IO_ACTIVE_IOCP = 3
} CevIoActiveEngine;

/* Aggregated runtime statistics snapshot. */
typedef struct CevRtStats {
    uint64_t frames_allocated;
    uint64_t frames_freed;
    uint64_t steps_executed;
    uint64_t sqes_pushed;
    uint64_t cqes_pushed;
    uint64_t slab_chunks_allocated;
    uint64_t overflow_pushes;
    uint64_t preemptions;
    uint64_t fast_calls;
    uint64_t fast_returns;
    uint64_t fast_yields;
    uint64_t blocking_threads_spawned;
    uint64_t offload_jobs_executed;
    uint32_t io_engine_active;
    uint32_t _io_pad;
    uint64_t io_uring_ops;
    uint64_t io_iocp_ops;
    uint64_t io_offload_ops;
} CevRtStats;

/* Thunk executed on a dedicated blocking-pool OS thread (ccc). */
typedef void (*CevOffloadThunkFn)(CevWorker *w_ded, void *args_ptr, CevCqe *out_cqe);

/*
 * Intrusive LIFO node for package-level fini() hooks registered at runtime
 * when each package finishes initialization (static storage, zero heap alloc).
 */
typedef struct CevPkgFiniNode {
    struct CevPkgFiniNode *next;
    void *step_fn;       /* preserve_nonecc void (*)(CevWorker*, CevFrameHdr*) */
    uint64_t frame_size; /* sizeof(%Frame_<pkg_fini>) >= sizeof(CevFrameHdr) */
} CevPkgFiniNode;

/* Host C ABI lifecycle API (ccc). */
int cev_rt_init(CevRt *rt, const CevRtConfig *cfg);
int cev_rt_submit(CevRt *rt, const CevSqe *sqe);
int cev_rt_run(CevRt *rt, CevCqe *out_root_cqe);
/*
 * Register a package fini() node onto the runtime's intrusive LIFO stack (ccc).
 * Safe to call from any worker or dedicated thread during package ensure_init.
 */
void cev_rt_register_fini(CevWorker *w, CevPkgFiniNode *node);
/*
 * Pop and execute all registered package fini() hooks in exact LIFO order (ccc).
 * Each hook runs in its own cev_rt_run() phase so cleanup tasks spawned by a
 * higher-level package drain (active_tasks == 0) before any lower-level
 * dependency's fini() begins. Aborts immediately on emergency shutdown.
 */
int cev_rt_run_fini_stack(CevRt *rt);
/*
 * Returns 0 if cev_rt_run() exited normally, or a non-zero emergency exit code
 * (128 + signal on POSIX; 130/143 on Windows console signals) if interrupted.
 */
int cev_rt_emergency_exit_code(const CevRt *rt);
/*
 * Immediately terminate the hosted process with the given emergency exit code
 * without joining worker/dedicated threads or destroying runtime memory.
 */
void cev_rt_emergency_exit_now(int code);
/*
 * Return the current thread's active CevWorker* (for sync fn -> spawn).
 * Traps if called outside any Cev runtime worker or dedicated thread.
 */
CevWorker *cev_os_current_worker(void);
/*
 * Request an immediate emergency shutdown of rt with the given non-zero exit
 * code and wake all parked workers and dedicated waiters.
 * Thread-safe for normal host threads (not async-signal-safe).
 */
void cev_rt_request_emergency_shutdown(CevRt *rt, int exit_code);
/*
 * Aggregate per-worker and host runtime statistics into out_stats.
 * Safe to call both while workers are running (lock-free relaxed atomic
 * snapshot; cross-field totals are approximate) and after cev_rt_run() returns
 * (exact totals). When compiled with CEV_RT_STATS=0 (default for ReleaseFast /
 * ReleaseSmall or --no-rt-stats), this symbol and all public struct layouts
 * remain ABI-identical and out_stats is zero-filled.
 */
void cev_rt_get_stats(const CevRt *rt, CevRtStats *out_stats);
void cev_rt_destroy(CevRt *rt);

/* Bridge entrypoints implemented in runtime/cev_rt.c (ccc). */
void cev_rt_worker_enter(CevWorker *w);
int32_t cev_rt_host_try_push_sq(CevRt *rt, const CevSqe *sqe);
void cev_rt_dedicated_run_sqe(CevWorker *w_ded, const CevSqe *sqe);
void cev_rt_dedicated_complete_thunk(CevWorker *w_ded,
                                     void *caller_frame,
                                     int32_t tag,
                                     uint64_t p0,
                                     uint64_t p1);
void cev_rt_timer_fire(CevWorker *w_timer, void *frame);

/*
 * ===========================================================================
 * rt-machine Contract (Dependency Inversion Boundary)
 * ===========================================================================
 * Platform-agnostic rt-core (runtime/cev_rt.c) depends ONLY on these
 * cev_os_* hooks provided by a target rt-machine backend (e.g. runtime/cev_os.c
 * for hosted OS targets, or a user-supplied bare-metal rt-machine).
 * Pure --freestanding / --runtime=none programs emit zero references to any
 * rt-core or rt-machine symbols.
 */

/* Required rt-machine hooks called by rt-core (runtime/cev_rt.c) (ccc). */
void *cev_os_slab_refill(CevWorker *w, int32_t cls);
void *cev_os_oversize_alloc(CevWorker *w, int64_t bytes);
void cev_os_oversize_free(CevWorker *w, void *frame);
void cev_os_overflow_push(CevRt *rt, void *frame);
void *cev_os_overflow_pop(CevRt *rt);
void cev_os_wake_one(CevRt *rt);
void cev_os_wake_all(CevRt *rt);
void cev_os_worker_park(CevWorker *w);
int32_t cev_os_check_timeslice(CevWorker *w);

/* Optional rt-machine offload hooks (required only when @offload is used) (ccc). */
void cev_os_offload_sqe(CevWorker *w);
void cev_os_timer_arm(CevWorker *w, void *frame, uint64_t ms);
void cev_os_ded_arm(CevWorker *w, void *frame);
void cev_os_ded_deliver(CevRt *rt, void *parent, const CevCqe *cqe);
void *cev_os_ded_wait(CevWorker *w);

/* Async IO opcodes and request descriptor (DESIGN.md section 11.4). */
typedef enum CevIoOp {
    CEV_IO_OP_READ_AT = 1,
    CEV_IO_OP_WRITE_AT = 2
} CevIoOp;

typedef struct CevIoReq {
    uint32_t op;
    uint32_t flags;
    int64_t handle;
    void *buf;
    uint64_t len;
    uint64_t offset;
} CevIoReq;

void cev_os_io_submit(CevWorker *w,
                      void *frame,
                      uint32_t op,
                      int64_t handle,
                      void *buf,
                      uint64_t len,
                      uint64_t offset);
int32_t cev_os_fs_open(const uint8_t *path_ptr,
                       uint64_t path_len,
                       uint32_t access,
                       uint32_t disposition,
                       uint32_t perm,
                       uint32_t flags,
                       int64_t *out_handle);
int32_t cev_os_fs_close(int64_t handle);
int32_t cev_os_fs_size(int64_t handle, uint64_t *out_size);
int32_t cev_os_stdio_write(uint32_t stream_id, const uint8_t *buf, uint64_t len, uint64_t *out_written);
int32_t cev_os_stdio_read(uint8_t *buf, uint64_t len, uint64_t *out_read);
void cev_os_stderr_write_sync(const uint8_t *buf, uint64_t len);
int32_t cev_os_io_err_kind(int32_t os_err);
void cev_os_io_stats_snapshot(uint32_t *out_engine,
                              uint64_t *out_offload_ops,
                              uint64_t *out_uring_ops,
                              uint64_t *out_iocp_ops);
void cev_os_offload_thunk(CevWorker *w,
                          void *caller_frame,
                          CevOffloadThunkFn thunk,
                          void *args_ptr);

/*
 * Hosted-only compiled-program helpers (ccc).
 * Not emitted or referenced under --freestanding / --runtime=none
 * (where safety traps lower directly to @llvm.trap()).
 */
void cev_rt_print_str(const char *ptr, uint64_t len);
void cev_rt_print_i64(int64_t v);
void cev_rt_print_u64(uint64_t v);
void cev_rt_print_f64(double v);
void cev_rt_print_bool(int32_t v);
void cev_rt_print_ptr(const void *p);
void cev_rt_print_byte(int32_t ch);
void cev_rt_trap(const char *msg);

/*
 * Hosted aligned page allocator and allocator OS hooks (runtime/cev_os.c).
 * Used by std/mem PageAllocator and runtime/cev_alloc.c (MiAllocator).
 */
uint64_t cev_os_monotonic_ns(void);
int64_t cev_os_unix_ns(void);
void *cev_os_page_alloc_aligned(uint64_t len, uint64_t align);
int32_t cev_os_page_resize_aligned(void *ptr, uint64_t old_len, uint64_t align, uint64_t new_len);
void cev_os_page_free_aligned(void *ptr, uint64_t len, uint64_t align);
void *cev_os_alloc_tls_get(void);
void cev_os_alloc_tls_set(void *heap);
void cev_os_alloc_global_lock(void);
void cev_os_alloc_global_unlock(void);

/*
 * Platform-independent general-purpose allocator (runtime/cev_alloc.c).
 * Inspired by Microsoft mimalloc (MIT). Concurrency-safe (thread-safe).
 */
typedef struct CevAllocStats {
    uint64_t slow_allocs;
    uint64_t full_pages_scanned;
    uint64_t adopt_pages_scanned;
    uint64_t sweep_pages_scanned;
    uint64_t abandoned_pages_reclaimed;
    uint32_t abandoned_pages_live;
    uint32_t _pad;
} CevAllocStats;

void *cev_mi_alloc(uint64_t len, uint64_t align);
int32_t cev_mi_resize(void *ptr, uint64_t old_len, uint64_t align, uint64_t new_len);
void cev_mi_free(void *ptr, uint64_t len, uint64_t align);
void cev_mi_thread_abandon_heap(void *heap_ptr);
void cev_mi_thread_abandon_current(void);
void cev_mi_get_stats(CevAllocStats *out_stats);

#ifdef __cplusplus
}
#endif

#endif /* CEV_RT_H */
