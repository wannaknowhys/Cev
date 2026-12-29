/*
 * runtime/cev_rt.c -- Platform-independent Cev runtime core (preserve_none + musttail).
 *
 * Compiled directly by Clang (>= 19) or `zig cc` alongside runtime/cev_os.c and
 * runtime/cev_alloc.c. Shares struct definitions directly with runtime/cev_rt.h,
 * eliminating manual LLVM IR ABI duplication and enabling full ASan/UBSan/debuginfo
 * instrumentation on the core scheduler.
 */

#if !defined(__clang__)
#error "runtime/cev_rt.c requires Clang >= 19 (or zig cc) for preserve_none and musttail"
#endif

#include "cev_rt.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifndef CEV_RT_STATS
#define CEV_RT_STATS 1
#endif

#ifndef CEV_RT_DEBUG_CHECKS
#define CEV_RT_DEBUG_CHECKS 0
#endif

/* Internal debug-only sentinel bit (bit 7 of CevFrameHdr.flags, outside public flags 0x01..0x40). */
#define CEV_FRM_F_FREED 0x80u

#define CEV_PRESERVE_NONE __attribute__((preserve_none))
#define CEV_ALWAYS_INLINE static inline __attribute__((always_inline))

#if CEV_RT_DEBUG_CHECKS
CEV_ALWAYS_INLINE void cev_dbg_check_live_frame(const CevFrameHdr *f, const char *msg) {
    if (__builtin_expect(f == NULL ||
                             (f->flags & (uint8_t)CEV_FRM_F_FREED) != 0u ||
                             f->step_fn == NULL,
                         0)) {
        cev_rt_trap(msg);
    }
}
#else
CEV_ALWAYS_INLINE void cev_dbg_check_live_frame(const CevFrameHdr *f, const char *msg) {
    (void)f;
    (void)msg;
}
#endif

/*
 * Clang's -Wpedantic flags `return void_expr;` even when required by musttail.
 * Confine the suppression strictly to the musttail return statement.
 */
#define CEV_MUSTTAIL(call_expr)                                          \
    do {                                                                 \
        _Pragma("clang diagnostic push")                                 \
        _Pragma("clang diagnostic ignored \"-Wpedantic\"")               \
        __attribute__((musttail)) return call_expr;                      \
        _Pragma("clang diagnostic pop")                                  \
    } while (0)

typedef CEV_PRESERVE_NONE void (*CevStepFn)(CevWorker *w, CevFrameHdr *frame);

CEV_ALWAYS_INLINE CevStepFn cev_step_fn_from_ptr(void *p) {
    CevStepFn fn;
    __builtin_memcpy(&fn, &p, sizeof(fn));
    return fn;
}

CEV_ALWAYS_INLINE void *cev_step_fn_to_ptr(CevStepFn fn) {
    void *p;
    __builtin_memcpy(&p, &fn, sizeof(p));
    return p;
}

/*
 * Structured concurrency reentrant frame layouts (must match codegen_ll.c).
 *
 * CevAwaitAllFrame (128B):
 *   [0..63]    CevFrameHdr     (flags = REENTRANT | COUNTED = 20)
 *   [64..95]   CevReentrantHdr (mbox_head = SENTINEL(1), local_queue = NULL)
 *   [96..103]  remaining
 *   [104..111] results_ptr (nullable; array of 32-byte CevAwaitAllResultSlot in caller frame)
 */
typedef struct CevAwaitAllResultSlot {
    uint32_t tag;
    uint32_t pad0;
    uint64_t p0;
    uint64_t p1;
    uint64_t pad1;
} CevAwaitAllResultSlot;

typedef struct CevAwaitAllFrame {
    CevFrameHdr hdr;
    CevReentrantHdr re;
    uint64_t remaining;
    CevAwaitAllResultSlot *results_ptr;
    uint64_t pad[2];
} CevAwaitAllFrame;

/*
 * CevAwaitAnyFrame (144B + N * sret_stride):
 *   [0..63]    CevFrameHdr     (flags = REENTRANT | ANY | COUNTED = 28)
 *   [64..95]   CevReentrantHdr (mbox_head = SENTINEL(1), local_queue = NULL)
 *   [96..103]  remaining
 *   [104..111] won
 *   [112..119] caller_sret (nullable; >16B destination in caller frame)
 *   [120..127] sret_size
 *   [128..135] sret_stride
 *   [136..143] pad
 *   [144..]    per-child private sret staging slots (slot * sret_stride)
 */
typedef struct CevAwaitAnyFrame {
    CevFrameHdr hdr;
    CevReentrantHdr re;
    uint64_t remaining;
    uint64_t won;
    void *caller_sret;
    uint64_t sret_size;
    uint64_t sret_stride;
    uint64_t pad;
} CevAwaitAnyFrame;

_Static_assert(sizeof(CevAwaitAllResultSlot) == 32u, "CevAwaitAllResultSlot must be 32 bytes");
_Static_assert(offsetof(CevAwaitAllResultSlot, tag) == 0u, "CevAwaitAllResultSlot.tag offset");
_Static_assert(offsetof(CevAwaitAllResultSlot, p0) == 8u, "CevAwaitAllResultSlot.p0 offset");
_Static_assert(offsetof(CevAwaitAllResultSlot, p1) == 16u, "CevAwaitAllResultSlot.p1 offset");
_Static_assert(sizeof(CevAwaitAllFrame) == 128u, "CevAwaitAllFrame must be 128 bytes");
_Static_assert(offsetof(CevAwaitAllFrame, re) == 64u, "CevAwaitAllFrame.re offset");
_Static_assert(offsetof(CevAwaitAllFrame, remaining) == 96u, "CevAwaitAllFrame.remaining offset");
_Static_assert(offsetof(CevAwaitAllFrame, results_ptr) == 104u, "CevAwaitAllFrame.results_ptr offset");
_Static_assert(sizeof(CevAwaitAnyFrame) == 144u, "CevAwaitAnyFrame header must be 144 bytes");
_Static_assert(offsetof(CevAwaitAnyFrame, re) == 64u, "CevAwaitAnyFrame.re offset");
_Static_assert(offsetof(CevAwaitAnyFrame, remaining) == 96u, "CevAwaitAnyFrame.remaining offset");
_Static_assert(offsetof(CevAwaitAnyFrame, won) == 104u, "CevAwaitAnyFrame.won offset");
_Static_assert(offsetof(CevAwaitAnyFrame, caller_sret) == 112u, "CevAwaitAnyFrame.caller_sret offset");
_Static_assert(offsetof(CevAwaitAnyFrame, sret_size) == 120u, "CevAwaitAnyFrame.sret_size offset");
_Static_assert(offsetof(CevAwaitAnyFrame, sret_stride) == 128u, "CevAwaitAnyFrame.sret_stride offset");

_Static_assert(sizeof(CevUserReentrantHdr) == 48u, "CevUserReentrantHdr must be 48 bytes");
_Static_assert(offsetof(CevUserReentrantHdr, mbox_head) == 0u, "CevUserReentrantHdr.mbox_head offset");
_Static_assert(offsetof(CevUserReentrantHdr, local_queue) == 8u, "CevUserReentrantHdr.local_queue offset");
_Static_assert(offsetof(CevUserReentrantHdr, cur_caller) == 16u, "CevUserReentrantHdr.cur_caller offset");
_Static_assert(offsetof(CevUserReentrantHdr, cur_sret) == 24u, "CevUserReentrantHdr.cur_sret offset");
_Static_assert(offsetof(CevUserReentrantHdr, cur_slot) == 32u, "CevUserReentrantHdr.cur_slot offset");
_Static_assert(offsetof(CevUserReentrantHdr, re_flags) == 34u, "CevUserReentrantHdr.re_flags offset");
_Static_assert(sizeof(CevUserMboxNode) == 40u, "CevUserMboxNode header must be 40 bytes");
_Static_assert(offsetof(CevUserMboxNode, freelist_next) == offsetof(CevFrameHdr, next_ready), "CevUserMboxNode.freelist_next must match CevFrameHdr.next_ready");
_Static_assert(offsetof(CevUserMboxNode, size_class) == offsetof(CevFrameHdr, size_class), "CevUserMboxNode.size_class must match CevFrameHdr.size_class");

/* Forward declarations for mutually recursive preserve_none functions. */
CEV_PRESERVE_NONE void cev_worker_next(CevWorker *w, CevFrameHdr *unused);
CEV_PRESERVE_NONE void cev_reentrant_enter(CevWorker *w, CevFrameHdr *frame);
CEV_PRESERVE_NONE void cev_reentrant_yield(CevWorker *w, CevFrameHdr *frame);
CEV_PRESERVE_NONE void cev_await_all_step(CevWorker *w, CevFrameHdr *frame);
CEV_PRESERVE_NONE void cev_await_any_step(CevWorker *w, CevFrameHdr *frame);

/*
 * Single-writer monotonic stat increment: compiles to plain load+add+store
 * (no lock prefix) when enabled, and folds to 0 instructions when CEV_RT_STATS == 0.
 */
CEV_ALWAYS_INLINE void cev_stat_inc(uint64_t *p) {
#if CEV_RT_STATS
    uint64_t v = __atomic_load_n(p, __ATOMIC_RELAXED);
    __atomic_store_n(p, v + 1u, __ATOMIC_RELAXED);
#else
    (void)p;
#endif
}

/* ---------------------------------------------------------------------------
 * 1-cycle amortized timeslice check
 * --------------------------------------------------------------------------- */

static CEV_PRESERVE_NONE bool cev_check_slice_expired(CevWorker *w) {
    if (w->is_dedicated != 0u) {
        return false;
    }
    int32_t sb = w->slice_budget - 1;
    w->slice_budget = sb;
    if (sb <= 0) {
        return cev_os_check_timeslice(w) != 0;
    }
    return false;
}

/* ---------------------------------------------------------------------------
 * Lock-free Vyukov bounded MPMC inline ring operations
 * --------------------------------------------------------------------------- */

static CEV_PRESERVE_NONE bool cev_ring_try_push(CevRing *ring, const void *elem, uint64_t elem_bytes) {
    uint8_t *slots = (uint8_t *)ring->slots;
    uint64_t *seqs = ring->seqs;
    uint64_t mask = ring->mask;
    uint64_t pos = __atomic_load_n(&ring->enqueue_pos, __ATOMIC_RELAXED);

    for (;;) {
        uint64_t idx = pos & mask;
        uint64_t *seq_p = &seqs[idx];
        uint64_t seq = __atomic_load_n(seq_p, __ATOMIC_ACQUIRE);
        int64_t diff = (int64_t)(seq - pos);
        if (diff == 0) {
            uint64_t pos_inc = pos + 1u;
            if (__atomic_compare_exchange_n(&ring->enqueue_pos, &pos, pos_inc,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                __builtin_memcpy(slots + idx * elem_bytes, elem, (size_t)elem_bytes);
                __atomic_store_n(seq_p, pos_inc, __ATOMIC_RELEASE);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = __atomic_load_n(&ring->enqueue_pos, __ATOMIC_RELAXED);
        }
    }
}

static CEV_PRESERVE_NONE bool cev_ring_try_pop(CevRing *ring, void *out_elem, uint64_t elem_bytes) {
    uint8_t *slots = (uint8_t *)ring->slots;
    uint64_t *seqs = ring->seqs;
    uint64_t mask = ring->mask;
    uint64_t pos = __atomic_load_n(&ring->dequeue_pos, __ATOMIC_RELAXED);

    for (;;) {
        uint64_t idx = pos & mask;
        uint64_t *seq_p = &seqs[idx];
        uint64_t seq = __atomic_load_n(seq_p, __ATOMIC_ACQUIRE);
        uint64_t expected = pos + 1u;
        int64_t diff = (int64_t)(seq - expected);
        if (diff == 0) {
            if (__atomic_compare_exchange_n(&ring->dequeue_pos, &pos, expected,
                                            true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                __builtin_memcpy(out_elem, slots + idx * elem_bytes, (size_t)elem_bytes);
                __atomic_store_n(seq_p, pos + mask + 1u, __ATOMIC_RELEASE);
                return true;
            }
        } else if (diff < 0) {
            return false;
        } else {
            pos = __atomic_load_n(&ring->dequeue_pos, __ATOMIC_RELAXED);
        }
    }
}

/* ---------------------------------------------------------------------------
 * Per-worker size-class frame allocator (64, 128, 256, 512, 1024, 2048 bytes)
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void *cev_frame_alloc(CevWorker *w, uint64_t bytes) {
    cev_stat_inc(&w->frames_allocated);

    int32_t cls = -1;
    if (bytes <= 64u) {
        cls = 0;
    } else if (bytes <= 128u) {
        cls = 1;
    } else if (bytes <= 256u) {
        cls = 2;
    } else if (bytes <= 512u) {
        cls = 3;
    } else if (bytes <= 1024u) {
        cls = 4;
    } else if (bytes <= 2048u) {
        cls = 5;
    }

    CevFrameHdr *frame;
    uint8_t sc_val;
    if (cls >= 0) {
        CevFrameHdr *head = (CevFrameHdr *)w->freelists[cls];
        if (head != NULL) {
            w->freelists[cls] = head->next_ready;
            frame = head;
        } else {
            frame = (CevFrameHdr *)cev_os_slab_refill(w, cls);
        }
        sc_val = (uint8_t)cls;
    } else {
        frame = (CevFrameHdr *)cev_os_oversize_alloc(w, (int64_t)bytes);
        sc_val = (uint8_t)CEV_SLAB_OVERSIZE;
    }

    frame->next_ready = NULL;
    frame->ip = 0u;
    frame->size_class = sc_val;
    frame->flags = 0u;
    frame->parent_slot = 0u;
    return frame;
}

CEV_PRESERVE_NONE void cev_frame_free(CevWorker *w, CevFrameHdr *frame) {
#if CEV_RT_DEBUG_CHECKS
    if (__builtin_expect(frame == NULL, 0)) {
        cev_rt_trap("null frame free");
    }
    if (__builtin_expect((frame->flags & (uint8_t)CEV_FRM_F_FREED) != 0u, 0)) {
        cev_rt_trap("double free of Cev frame");
    }
#endif
    cev_stat_inc(&w->frames_freed);

    uint8_t sc = frame->size_class;
#if CEV_RT_DEBUG_CHECKS
    if (__builtin_expect(sc >= (uint8_t)CEV_SLAB_CLASSES && sc != (uint8_t)CEV_SLAB_OVERSIZE, 0)) {
        cev_rt_trap("corrupt Cev frame size_class on free");
    }
    frame->flags = (uint8_t)(frame->flags | (uint8_t)CEV_FRM_F_FREED);
    frame->step_fn = NULL;
#endif
    if (sc < (uint8_t)CEV_SLAB_CLASSES) {
        frame->next_ready = w->freelists[sc];
        w->freelists[sc] = frame;
    } else {
        cev_os_oversize_free(w, frame);
    }
}

/* ---------------------------------------------------------------------------
 * SQE materialization & submission
 * --------------------------------------------------------------------------- */

static CEV_PRESERVE_NONE CevFrameHdr *cev_materialize_sqe(CevWorker *w,
                                                          const CevSqe *sqe,
                                                          bool is_counted) {
    if (sqe->opcode == (uint16_t)CEV_OP_RESUME_FRM) {
        return (CevFrameHdr *)(uintptr_t)sqe->target;
    }

    /* Clamp frame size >= 128 so 32-byte inline args always fit at offset 64..96. */
    uint64_t alloc_bytes = sqe->aux < 128u ? 128u : sqe->aux;
    CevFrameHdr *frame = (CevFrameHdr *)cev_frame_alloc(w, alloc_bytes);

    frame->step_fn = (void *)(uintptr_t)sqe->target;
    frame->parent = (void *)(uintptr_t)sqe->user_data;

    uint8_t fflags = 0u;
    if ((sqe->flags & (uint16_t)CEV_SQE_F_ROOT) != 0u) {
        fflags |= (uint8_t)CEV_FRM_F_ROOT;
    }
    if ((sqe->flags & (uint16_t)CEV_SQE_F_DETACHED) != 0u) {
        fflags |= (uint8_t)CEV_FRM_F_DETACHED;
    }
    if (is_counted) {
        fflags |= (uint8_t)CEV_FRM_F_COUNTED;
    }
    frame->flags = fflags;
    frame->parent_slot = sqe->slot;

    __builtin_memcpy((uint8_t *)frame + 64u, sqe->args, 32u);
    return frame;
}

CEV_PRESERVE_NONE void cev_sq_schedule_frame(CevWorker *w, CevFrameHdr *frame) {
    CevRt *rt = w->rt;
    cev_stat_inc(&w->sqes_pushed);

    CevSqe sqe;
    sqe.opcode = (uint16_t)CEV_OP_RESUME_FRM;
    sqe.flags = 0u;
    sqe.slot = 0u;
    sqe.kind = 0u;
    sqe.target = (uint64_t)(uintptr_t)frame;
    sqe.user_data = 0u;
    sqe.aux = 0u;

    if (cev_ring_try_push(&rt->sq, &sqe, sizeof(CevSqe))) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&rt->parked_workers, __ATOMIC_SEQ_CST) > 0) {
            cev_os_wake_one(rt);
        }
    } else {
        cev_os_overflow_push(rt, frame);
    }
}

CEV_PRESERVE_NONE void cev_spawn_frame(CevWorker *w, CevFrameHdr *child_frame) {
    CevRt *rt = w->rt;
    child_frame->flags = (uint8_t)(child_frame->flags | (uint8_t)CEV_FRM_F_COUNTED);
    (void)__atomic_fetch_add(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    cev_sq_schedule_frame(w, child_frame);
}

CEV_PRESERVE_NONE void cev_sq_submit_new(CevWorker *w, const CevSqe *sqe) {
    CevRt *rt = w->rt;
    (void)__atomic_fetch_add(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    cev_stat_inc(&w->sqes_pushed);

    if (cev_ring_try_push(&rt->sq, sqe, sizeof(CevSqe))) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&rt->parked_workers, __ATOMIC_SEQ_CST) > 0) {
            cev_os_wake_one(rt);
        }
    } else {
        CevFrameHdr *frame = cev_materialize_sqe(w, sqe, true);
        cev_os_overflow_push(rt, frame);
    }
}

/* ---------------------------------------------------------------------------
 * Reentrant frame lock-free MPSC mailbox & single-owner serialized dispatch
 *
 * CevReentrantHdr at frame + 64:
 *   mbox_head (atomic ptr):
 *     NULL (0)      = IDLE (unowned, empty)
 *     SENTINEL (1)  = ACTIVE (owned/scheduled, MPSC stack empty)
 *     ptr           = ACTIVE (owned/scheduled, Treiber stack of CevMboxNode)
 *   local_queue (ptr): consumer-private FIFO drain list (reversed stack)
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void cev_reentrant_post(CevWorker *w, CevFrameHdr *target, const CevCqe *cqe_src) {
    CevMboxNode *node = (CevMboxNode *)cev_frame_alloc(w, 64u);
    node->cqe = *cqe_src;

    CevReentrantHdr *rh = (CevReentrantHdr *)((uint8_t *)target + 64u);
    void *sentinel = (void *)(uintptr_t)1u;
    void *old = __atomic_load_n(&rh->mbox_head, __ATOMIC_RELAXED);

    for (;;) {
        bool was_idle = (old == NULL);
        node->mbox_next = was_idle ? sentinel : old;
        if (__atomic_compare_exchange_n(&rh->mbox_head, &old, (void *)node,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (was_idle) {
                cev_sq_schedule_frame(w, target);
            }
            return;
        }
    }
}

static CEV_PRESERVE_NONE bool cev_reentrant_pop(CevWorker *w, CevFrameHdr *frame) {
    CevReentrantHdr *rh = (CevReentrantHdr *)((uint8_t *)frame + 64u);
    void *sentinel = (void *)(uintptr_t)1u;
    CevMboxNode *node = (CevMboxNode *)rh->local_queue;

    if (node == NULL) {
        for (;;) {
            void *stack = __atomic_exchange_n(&rh->mbox_head, sentinel, __ATOMIC_ACQ_REL);
            if (stack == sentinel || stack == NULL) {
                void *expected = sentinel;
                if (__atomic_compare_exchange_n(&rh->mbox_head, &expected, NULL,
                                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    return false;
                }
                continue;
            }
            /* Reverse MPSC Treiber stack into FIFO local_queue. */
            CevMboxNode *cur = (CevMboxNode *)stack;
            CevMboxNode *prev = NULL;
            for (;;) {
                void *nxt = cur->mbox_next;
                cur->mbox_next = prev;
                if (nxt == sentinel || nxt == NULL) {
                    node = cur;
                    break;
                }
                prev = cur;
                cur = (CevMboxNode *)nxt;
            }
            break;
        }
    }

    rh->local_queue = node->mbox_next;
    frame->inbox = node->cqe;
    cev_frame_free(w, (CevFrameHdr *)node);
    return true;
}

CEV_PRESERVE_NONE void cev_reentrant_enter(CevWorker *w, CevFrameHdr *frame) {
    cev_dbg_check_live_frame(frame, "attempt to resume freed or null-step frame");
    if (cev_reentrant_pop(w, frame)) {
        cev_stat_inc(&w->steps_executed);
        CevStepFn fn = cev_step_fn_from_ptr(frame->step_fn);
        CEV_MUSTTAIL(fn(w, frame));
    }
    CEV_MUSTTAIL(cev_worker_next(w, NULL));
}

CEV_PRESERVE_NONE void cev_reentrant_yield(CevWorker *w, CevFrameHdr *frame) {
    if (!cev_check_slice_expired(w)) {
        CEV_MUSTTAIL(cev_reentrant_enter(w, frame));
    }
    cev_stat_inc(&w->preemptions);
    cev_sq_schedule_frame(w, frame);
    CEV_MUSTTAIL(cev_worker_next(w, NULL));
}

CEV_PRESERVE_NONE void cev_deliver_cqe(CevWorker *w,
                                       CevFrameHdr *parent,
                                       uint32_t tag,
                                       uint16_t slot,
                                       uint64_t p0,
                                       uint64_t p1) {
    if (parent == NULL) {
        return;
    }
    cev_dbg_check_live_frame(parent, "late or duplicate CQE delivered to freed frame");

    CevRt *rt = w->rt;
    CevCqe cqe;
    cqe.user_data = (uint64_t)(uintptr_t)parent;
    cqe.tag = tag;
    cqe.flags = (uint16_t)CEV_CQE_F_NONE;
    cqe.slot = slot;
    cqe.payload[0] = p0;
    cqe.payload[1] = p1;

    uint8_t pfl = parent->flags;
    if ((pfl & (uint8_t)CEV_FRM_F_REENTRANT) != 0u) {
        cev_reentrant_post(w, parent, &cqe);
        return;
    }
    if ((pfl & (uint8_t)CEV_FRM_F_DEDICATED) != 0u) {
        cev_os_ded_deliver(rt, parent, &cqe);
        return;
    }

    if (cev_ring_try_push(&rt->cq, &cqe, sizeof(CevCqe))) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&rt->parked_workers, __ATOMIC_SEQ_CST) > 0) {
            cev_os_wake_one(rt);
        }
    } else {
        parent->inbox = cqe;
        cev_os_overflow_push(rt, parent);
    }
}

/* ---------------------------------------------------------------------------
 * Callee self-free completion delivery (zero loss on CQ saturation)
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void cev_frame_complete(CevWorker *w,
                                          CevFrameHdr *frame,
                                          uint32_t tag,
                                          uint64_t p0,
                                          uint64_t p1) {
    CevRt *rt = w->rt;
#if CEV_RT_DEBUG_CHECKS
    if (__builtin_expect(frame == NULL || (frame->flags & (uint8_t)CEV_FRM_F_FREED) != 0u, 0)) {
        cev_rt_trap("duplicate completion of already-freed frame");
    }
#endif

    /* Read header metadata BEFORE freeing the frame. */
    CevFrameHdr *parent = (CevFrameHdr *)frame->parent;
    uint8_t flags = frame->flags;
    uint16_t slot = frame->parent_slot;
#if CEV_RT_DEBUG_CHECKS
    if (parent != NULL && (flags & (uint8_t)(CEV_FRM_F_ROOT | CEV_FRM_F_DETACHED)) == 0u) {
        cev_dbg_check_live_frame(parent, "completion delivered to freed parent frame");
    }
#endif

    cev_frame_free(w, frame);
    cev_stat_inc(&w->cqes_pushed);

    CevCqe cqe;
    cqe.user_data = (uint64_t)(uintptr_t)parent;
    cqe.tag = tag;
    cqe.flags = (uint16_t)CEV_CQE_F_NONE;
    cqe.slot = slot;
    cqe.payload[0] = p0;
    cqe.payload[1] = p1;

    if ((flags & (uint8_t)CEV_FRM_F_ROOT) != 0u) {
        cqe.flags = (uint16_t)CEV_CQE_F_ROOT;
        rt->root_cqe = cqe;
        __atomic_store_n(&rt->root_done, 1u, __ATOMIC_RELEASE);
        (void)cev_ring_try_push(&rt->cq, &cqe, sizeof(CevCqe));
    } else if ((flags & (uint8_t)CEV_FRM_F_DETACHED) != 0u) {
        cqe.flags = (uint16_t)CEV_CQE_F_DETACHED;
        (void)cev_ring_try_push(&rt->cq, &cqe, sizeof(CevCqe));
    } else if (parent != NULL) {
        uint8_t pfl = parent->flags;
        if ((pfl & (uint8_t)CEV_FRM_F_REENTRANT) != 0u) {
            cev_reentrant_post(w, parent, &cqe);
        } else if ((pfl & (uint8_t)CEV_FRM_F_DEDICATED) != 0u) {
            cev_os_ded_deliver(rt, parent, &cqe);
        } else if (cev_ring_try_push(&rt->cq, &cqe, sizeof(CevCqe))) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&rt->parked_workers, __ATOMIC_SEQ_CST) > 0) {
                cev_os_wake_one(rt);
            }
        } else {
            /* Deliver directly into parent->inbox and enqueue parent intrusively (zero malloc). */
            parent->inbox = cqe;
            cev_os_overflow_push(rt, parent);
        }
    }

    if ((flags & (uint8_t)CEV_FRM_F_COUNTED) != 0u) {
        int64_t prev = __atomic_fetch_sub(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
        if (prev == 1) {
            cev_os_wake_all(rt);
        }
    }
}

/* ---------------------------------------------------------------------------
 * Per-worker scratch_sqe / scratch_cqe fast-path musttail hops
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void cev_fast_call_sqe(CevWorker *w, CevFrameHdr *unused) {
    (void)unused;
    if (!cev_check_slice_expired(w)) {
        cev_stat_inc(&w->fast_calls);
        cev_stat_inc(&w->steps_executed);
        CevFrameHdr *callee = cev_materialize_sqe(w, &w->scratch_sqe, false);
        cev_dbg_check_live_frame(callee, "attempt to resume freed or null-step frame");
        CevStepFn fn = cev_step_fn_from_ptr(callee->step_fn);
        CEV_MUSTTAIL(fn(w, callee));
    }

    cev_stat_inc(&w->preemptions);
    CevSqe sqe_copy = w->scratch_sqe;
    cev_sq_submit_new(w, &sqe_copy);
    CEV_MUSTTAIL(cev_worker_next(w, NULL));
}

CEV_PRESERVE_NONE void cev_fast_ret_cqe(CevWorker *w, CevFrameHdr *frame) {
    CevCqe *cqe_p = &w->scratch_cqe;
    uint32_t tag = cqe_p->tag;
    uint64_t p0 = cqe_p->payload[0];
    uint64_t p1 = cqe_p->payload[1];

    CevFrameHdr *parent = (CevFrameHdr *)frame->parent;
    uint8_t flags = frame->flags;
    uint16_t slot = frame->parent_slot;

    /* Only uncounted child frames (flags & (ROOT|DETACHED|COUNTED) == 0) take the zero-atomic return. */
    const uint8_t slow_mask = (uint8_t)(CEV_FRM_F_ROOT | CEV_FRM_F_DETACHED | CEV_FRM_F_COUNTED);
    if ((flags & slow_mask) == 0u &&
        parent != NULL &&
        (parent->flags & (uint8_t)CEV_FRM_F_REENTRANT) == 0u) {
        if (!cev_check_slice_expired(w)) {
            cev_frame_free(w, frame);

            cqe_p->user_data = (uint64_t)(uintptr_t)parent;
            cqe_p->flags = (uint16_t)CEV_CQE_F_NONE;
            cqe_p->slot = slot;
            parent->inbox = *cqe_p;

            cev_stat_inc(&w->fast_returns);
            cev_stat_inc(&w->steps_executed);

            cev_dbg_check_live_frame(parent, "attempt to resume freed or null-step frame");
            CevStepFn pfn = cev_step_fn_from_ptr(parent->step_fn);
            CEV_MUSTTAIL(pfn(w, parent));
        }
        cev_stat_inc(&w->preemptions);
    }

    cev_frame_complete(w, frame, tag, p0, p1);
    if (w->is_dedicated != 0u) {
        return;
    }
    CEV_MUSTTAIL(cev_worker_next(w, NULL));
}

CEV_PRESERVE_NONE void cev_fast_yield(CevWorker *w, CevFrameHdr *frame) {
    cev_dbg_check_live_frame(frame, "attempt to resume freed or null-step frame");
    if (!cev_check_slice_expired(w)) {
        cev_stat_inc(&w->fast_yields);
        CevStepFn fn = cev_step_fn_from_ptr(frame->step_fn);
        CEV_MUSTTAIL(fn(w, frame));
    }

    cev_stat_inc(&w->preemptions);
    cev_sq_schedule_frame(w, frame);
    CEV_MUSTTAIL(cev_worker_next(w, NULL));
}

/* ---------------------------------------------------------------------------
 * Main preserve_none worker dispatch loop (musttail ring)
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void cev_worker_next(CevWorker *w, CevFrameHdr *unused) {
    (void)unused;
    if (w->is_dedicated != 0u) {
        CevFrameHdr *ded_frame = (CevFrameHdr *)cev_os_ded_wait(w);
        if (ded_frame == NULL) {
            return;
        }
        cev_stat_inc(&w->steps_executed);
        CevStepFn fn_ded = cev_step_fn_from_ptr(ded_frame->step_fn);
        CEV_MUSTTAIL(fn_ded(w, ded_frame));
    }

    CevRt *rt = w->rt;
    if (__atomic_load_n(&rt->shutdown, __ATOMIC_SEQ_CST) != 0) {
        return;
    }

    CevSqe sqe_buf;
    CevCqe cqe_buf;
    CevFrameHdr *ov_frame = NULL;

    if (w->cq_budget_rem == 0u) {
        w->cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
        if (__atomic_load_n(&rt->overflow_count, __ATOMIC_RELAXED) > 0) {
            ov_frame = (CevFrameHdr *)cev_os_overflow_pop(rt);
            if (ov_frame != NULL) {
                goto dispatch_ov;
            }
        }
        if (cev_ring_try_pop(&rt->sq, &sqe_buf, sizeof(CevSqe))) {
            goto dispatch_sq;
        }
    }

    while (w->cq_budget_rem != 0u) {
        if (!cev_ring_try_pop(&rt->cq, &cqe_buf, sizeof(CevCqe))) {
            if (__atomic_load_n(&rt->overflow_count, __ATOMIC_RELAXED) <= 0) {
                w->cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
            }
            break;
        }
        w->cq_budget_rem -= 1u;
        if ((cqe_buf.flags & (uint16_t)(CEV_CQE_F_DETACHED | CEV_CQE_F_ROOT)) != 0u) {
            continue;
        }
        if (cqe_buf.user_data == 0u) {
            continue;
        }
        CevFrameHdr *parent = (CevFrameHdr *)(uintptr_t)cqe_buf.user_data;
        cev_dbg_check_live_frame(parent, "attempt to resume freed or null-step frame");
        if ((parent->flags & (uint8_t)CEV_FRM_F_REENTRANT) != 0u) {
            cev_reentrant_post(w, parent, &cqe_buf);
            continue;
        }
        parent->inbox = cqe_buf;
        cev_stat_inc(&w->steps_executed);
        CevStepFn fn_cq = cev_step_fn_from_ptr(parent->step_fn);
        CEV_MUSTTAIL(fn_cq(w, parent));
    }

    if (__atomic_load_n(&rt->overflow_count, __ATOMIC_RELAXED) > 0) {
        int32_t rem = (int32_t)w->cq_budget_rem - 1;
        bool hit = (rem <= 0);
        w->cq_budget_rem = hit ? 8u : (uint32_t)rem;
        if (hit) {
            ov_frame = (CevFrameHdr *)cev_os_overflow_pop(rt);
            if (ov_frame != NULL) {
                goto dispatch_ov;
            }
        }
    }

    if (cev_ring_try_pop(&rt->sq, &sqe_buf, sizeof(CevSqe))) {
        goto dispatch_sq;
    }

    if (__atomic_load_n(&rt->overflow_count, __ATOMIC_ACQUIRE) > 0) {
        ov_frame = (CevFrameHdr *)cev_os_overflow_pop(rt);
        if (ov_frame != NULL) {
            goto dispatch_ov;
        }
    }

    if (__atomic_load_n(&rt->active_tasks, __ATOMIC_SEQ_CST) <= 0) {
        return;
    }
    cev_os_worker_park(w);
    CEV_MUSTTAIL(cev_worker_next(w, NULL));

dispatch_sq: {
    CevFrameHdr *frame_sq = cev_materialize_sqe(w, &sqe_buf, true);
    cev_dbg_check_live_frame(frame_sq, "attempt to resume freed or null-step frame");
    if ((frame_sq->flags & (uint8_t)CEV_FRM_F_REENTRANT) != 0u) {
        CEV_MUSTTAIL(cev_reentrant_enter(w, frame_sq));
    }
    cev_stat_inc(&w->steps_executed);
    CevStepFn fn_sq = cev_step_fn_from_ptr(frame_sq->step_fn);
    CEV_MUSTTAIL(fn_sq(w, frame_sq));
}

dispatch_ov:
    cev_dbg_check_live_frame(ov_frame, "attempt to resume freed or null-step frame");
    if ((ov_frame->flags & (uint8_t)CEV_FRM_F_REENTRANT) != 0u) {
        CEV_MUSTTAIL(cev_reentrant_enter(w, ov_frame));
    }
    cev_stat_inc(&w->steps_executed);
    {
        CevStepFn fn_ov = cev_step_fn_from_ptr(ov_frame->step_fn);
        CEV_MUSTTAIL(fn_ov(w, ov_frame));
    }
}

/* ---------------------------------------------------------------------------
 * C ABI (ccc) entry bridges invoked once per worker thread / host submit
 * --------------------------------------------------------------------------- */

void cev_rt_worker_enter(CevWorker *w) {
    cev_worker_next(w, NULL);
}

int32_t cev_rt_host_try_push_sq(CevRt *rt, const CevSqe *sqe) {
    (void)__atomic_fetch_add(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    if (cev_ring_try_push(&rt->sq, sqe, sizeof(CevSqe))) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&rt->parked_workers, __ATOMIC_SEQ_CST) > 0) {
            cev_os_wake_one(rt);
        }
        return 1;
    }
    (void)__atomic_fetch_sub(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    return 0;
}

/* ---------------------------------------------------------------------------
 * Dedicated blocking-pool C ABI (ccc) bridges
 * --------------------------------------------------------------------------- */

void cev_rt_dedicated_run_sqe(CevWorker *w, const CevSqe *sqe) {
    CevFrameHdr *frame = cev_materialize_sqe(w, sqe, true);
    cev_stat_inc(&w->steps_executed);
    CevStepFn fn = cev_step_fn_from_ptr(frame->step_fn);
    fn(w, frame);
}

void cev_rt_dedicated_complete_thunk(CevWorker *w,
                                     void *caller_frame,
                                     int32_t tag,
                                     uint64_t p0,
                                     uint64_t p1) {
    CevFrameHdr *parent = (CevFrameHdr *)caller_frame;
    CevRt *rt = w->rt;
    cev_stat_inc(&w->cqes_pushed);

    if (parent != NULL) {
        cev_dbg_check_live_frame(parent, "late or duplicate CQE delivered to freed frame");
        CevCqe cqe;
        cqe.user_data = (uint64_t)(uintptr_t)parent;
        cqe.tag = (uint32_t)tag;
        cqe.flags = (uint16_t)CEV_CQE_F_NONE;
        cqe.slot = 0u;
        cqe.payload[0] = p0;
        cqe.payload[1] = p1;

        if ((parent->flags & (uint8_t)CEV_FRM_F_DEDICATED) != 0u) {
            cev_os_ded_deliver(rt, parent, &cqe);
        } else if (cev_ring_try_push(&rt->cq, &cqe, sizeof(CevCqe))) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&rt->parked_workers, __ATOMIC_SEQ_CST) > 0) {
                cev_os_wake_one(rt);
            }
        } else {
            parent->inbox = cqe;
            cev_os_overflow_push(rt, parent);
        }
    }

    int64_t prev = __atomic_fetch_sub(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    if (prev == 1) {
        cev_os_wake_all(rt);
    }
}

/* ---------------------------------------------------------------------------
 * Structured concurrency combinators: await.all / await.any (reentrant frames)
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void *cev_await_all_alloc(CevWorker *w,
                                            CevFrameHdr *parent,
                                            uint64_t count,
                                            void *results_ptr) {
    CevAwaitAllFrame *af = (CevAwaitAllFrame *)cev_frame_alloc(w, sizeof(CevAwaitAllFrame));
    af->hdr.step_fn = cev_step_fn_to_ptr(cev_await_all_step);
    af->hdr.parent = parent;
    af->hdr.ip = 0u;
    af->hdr.flags = (uint8_t)(CEV_FRM_F_REENTRANT | CEV_FRM_F_COUNTED);
    af->hdr.parent_slot = 0u;

    af->re.mbox_head = (void *)(uintptr_t)1u;
    af->re.local_queue = NULL;
    af->remaining = count;
    af->results_ptr = (CevAwaitAllResultSlot *)results_ptr;

    (void)__atomic_fetch_add(&w->rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    if (w->is_dedicated != 0u && parent != NULL) {
        cev_os_ded_arm(w, parent);
    }
    return af;
}

CEV_PRESERVE_NONE void cev_await_all_step(CevWorker *w, CevFrameHdr *frame) {
    CevAwaitAllFrame *af = (CevAwaitAllFrame *)frame;
#if CEV_RT_DEBUG_CHECKS
    if (__builtin_expect(af->remaining == 0u, 0)) {
        cev_rt_trap("duplicate CQE delivered to completed await combinator frame");
    }
#endif
    if (af->results_ptr != NULL) {
        uint64_t slot = (uint64_t)af->hdr.inbox.slot;
        CevAwaitAllResultSlot *dst = &af->results_ptr[slot];
        dst->tag = af->hdr.inbox.tag;
        dst->p0 = af->hdr.inbox.payload[0];
        dst->p1 = af->hdr.inbox.payload[1];
    }

    uint64_t rem = af->remaining - 1u;
    af->remaining = rem;
    if (rem == 0u) {
        cev_frame_complete(w, frame, 0u, 0u, 0u);
        CEV_MUSTTAIL(cev_worker_next(w, NULL));
    }
    CEV_MUSTTAIL(cev_reentrant_yield(w, frame));
}

CEV_PRESERVE_NONE void *cev_await_any_alloc(CevWorker *w,
                                            CevFrameHdr *parent,
                                            uint64_t count,
                                            void *caller_sret,
                                            uint64_t sret_size,
                                            uint64_t sret_stride) {
    uint64_t total = sizeof(CevAwaitAnyFrame) + count * sret_stride;
    CevAwaitAnyFrame *af = (CevAwaitAnyFrame *)cev_frame_alloc(w, total);
    af->hdr.step_fn = cev_step_fn_to_ptr(cev_await_any_step);
    af->hdr.parent = parent;
    af->hdr.ip = 0u;
    af->hdr.flags = (uint8_t)(CEV_FRM_F_REENTRANT | CEV_FRM_F_ANY | CEV_FRM_F_COUNTED);
    af->hdr.parent_slot = 0u;

    af->re.mbox_head = (void *)(uintptr_t)1u;
    af->re.local_queue = NULL;
    af->remaining = count;
    af->won = 0u;
    af->caller_sret = caller_sret;
    af->sret_size = sret_size;
    af->sret_stride = sret_stride;

    (void)__atomic_fetch_add(&w->rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    if (w->is_dedicated != 0u && parent != NULL) {
        cev_os_ded_arm(w, parent);
    }
    return af;
}

CEV_PRESERVE_NONE void cev_await_any_step(CevWorker *w, CevFrameHdr *frame) {
    CevAwaitAnyFrame *af = (CevAwaitAnyFrame *)frame;
#if CEV_RT_DEBUG_CHECKS
    if (__builtin_expect(af->remaining == 0u, 0)) {
        cev_rt_trap("duplicate CQE delivered to completed await combinator frame");
    }
#endif
    if (af->won == 0u) {
        af->won = 1u;
        if (af->caller_sret != NULL) {
            uint64_t slot = (uint64_t)af->hdr.inbox.slot;
            const uint8_t *src = (const uint8_t *)frame + sizeof(CevAwaitAnyFrame) + slot * af->sret_stride;
            __builtin_memcpy(af->caller_sret, src, (size_t)af->sret_size);
            af->caller_sret = NULL;
        }
        uint32_t tag = af->hdr.inbox.tag;
        uint64_t p0 = af->hdr.inbox.payload[0];
        uint64_t p1 = af->hdr.inbox.payload[1];
        CevFrameHdr *parent = (CevFrameHdr *)af->hdr.parent;
        uint16_t pslot = af->hdr.parent_slot;
        af->hdr.parent = NULL;
        cev_deliver_cqe(w, parent, tag, pslot, p0, p1);
    }

    uint64_t rem = af->remaining - 1u;
    af->remaining = rem;
    if (rem == 0u) {
        cev_frame_complete(w, frame, 0u, 0u, 0u);
        CEV_MUSTTAIL(cev_worker_next(w, NULL));
    }
    CEV_MUSTTAIL(cev_reentrant_yield(w, frame));
}

/* ---------------------------------------------------------------------------
 * User-level reentrant frames (CEV_FRM_F_USER_REENTRANT, DESIGN.md §5.3)
 *
 * Outbound CQEs (io_uring / IOCP / timer / @offload / child calls) bypass the
 * inbound mailbox and resume frame->ip directly via frame->inbox because
 * CEV_FRM_F_USER_REENTRANT is kept disjoint from any-frame CEV_FRM_F_REENTRANT.
 *
 * CevUserReentrantHdr at frame + 64 (48 bytes; user locals start at +112):
 *   mbox_head:
 *     NULL (0)      = IDLE (not counted in active_tasks)
 *     SENTINEL (1)  = BUSY (counted in active_tasks, stack empty)
 *     CLOSED (2)    = TERMINATED (rejects sends)
 *     ptr           = BUSY with MPSC Treiber stack of CevUserMboxNode
 * --------------------------------------------------------------------------- */

CEV_PRESERVE_NONE void cev_reentrant_launch(CevWorker *w, CevFrameHdr *frame) {
    CevRt *rt = w->rt;
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
    frame->flags = (uint8_t)(frame->flags | (uint8_t)CEV_FRM_F_USER_REENTRANT | (uint8_t)CEV_FRM_F_COUNTED);
    uh->mbox_head = (void *)(uintptr_t)1u;
    uh->local_queue = NULL;
    uh->cur_caller = NULL;
    /* Preserve uh->cur_sret written by caller before launch (for >16B init Result). */
    uh->cur_slot = 0u;
    uh->re_flags = 0u;
    uh->reserved0 = 0u;
    uh->reserved1 = 0u;

    CevFrameHdr *parent = (CevFrameHdr *)frame->parent;
    if (parent != NULL && w->is_dedicated != 0u &&
        (parent->flags & (uint8_t)CEV_FRM_F_REENTRANT) == 0u) {
        cev_os_ded_arm(w, parent);
    }

    (void)__atomic_fetch_add(&rt->reentrant_tasks, 1, __ATOMIC_SEQ_CST);
    (void)__atomic_fetch_add(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    cev_sq_schedule_frame(w, frame);
}

CEV_PRESERVE_NONE void cev_reentrant_init_ready(CevWorker *w,
                                                CevFrameHdr *frame,
                                                uint32_t tag,
                                                uint64_t p0,
                                                uint64_t p1) {
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
    CevFrameHdr *creator = (CevFrameHdr *)frame->parent;
    uint16_t slot = frame->parent_slot;
    frame->parent = NULL;
    frame->parent_slot = 0u;
    uh->cur_sret = NULL;
    uh->re_flags = (uint16_t)(uh->re_flags | 1u);
    if (creator != NULL) {
        cev_deliver_cqe(w, creator, tag, slot, p0, p1);
    }
}

CEV_PRESERVE_NONE void cev_reentrant_init_fail(CevWorker *w,
                                               CevFrameHdr *frame,
                                               uint32_t tag,
                                               uint64_t p0,
                                               uint64_t p1) {
    CevRt *rt = w->rt;
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
    __atomic_store_n(&uh->mbox_head, (void *)(uintptr_t)2u, __ATOMIC_RELEASE);

    CevFrameHdr *creator = (CevFrameHdr *)frame->parent;
    uint16_t slot = frame->parent_slot;
    frame->parent = NULL;
    cev_frame_free(w, frame);
    if (creator != NULL) {
        cev_deliver_cqe(w, creator, tag, slot, p0, p1);
    }
    (void)__atomic_fetch_sub(&rt->reentrant_tasks, 1, __ATOMIC_SEQ_CST);
    int64_t prev = __atomic_fetch_sub(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    if (prev == 1) {
        cev_os_wake_all(rt);
    }
}

CEV_PRESERVE_NONE void cev_reentrant_send(CevWorker *w,
                                          CevFrameHdr *caller,
                                          CevFrameHdr *target,
                                          CevUserMboxNode *node,
                                          uint64_t caller_slot,
                                          void *sret_ptr) {
    if (caller != NULL && caller == target) {
        cev_frame_free(w, (CevFrameHdr *)node);
        cev_rt_trap("reentrant frame cannot call itself");
    }
    node->caller_frame = caller;
    node->caller_slot = (uint16_t)caller_slot;
    node->flags = 0u;
    node->sret_ptr = sret_ptr;

    if (caller != NULL && w->is_dedicated != 0u &&
        (caller->flags & (uint8_t)CEV_FRM_F_REENTRANT) == 0u) {
        cev_os_ded_arm(w, caller);
    }

    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)target + 64u);
    void *sentinel = (void *)(uintptr_t)1u;
    void *closed = (void *)(uintptr_t)2u;
    void *old = __atomic_load_n(&uh->mbox_head, __ATOMIC_RELAXED);

    for (;;) {
        if (old == closed) {
            cev_frame_free(w, (CevFrameHdr *)node);
            cev_rt_trap("send to closed reentrant frame");
        }
        bool was_idle = (old == NULL);
        node->mbox_next = was_idle ? sentinel : old;
        if (__atomic_compare_exchange_n(&uh->mbox_head, &old, (void *)node,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            if (was_idle) {
                (void)__atomic_fetch_add(&w->rt->active_tasks, 1, __ATOMIC_SEQ_CST);
                cev_sq_schedule_frame(w, target);
            }
            return;
        }
    }
}

CEV_PRESERVE_NONE CevUserMboxNode *cev_reentrant_recv(CevWorker *w, CevFrameHdr *frame) {
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
    void *sentinel = (void *)(uintptr_t)1u;
    CevUserMboxNode *node = (CevUserMboxNode *)uh->local_queue;

    if (node == NULL) {
        for (;;) {
            void *stack = __atomic_exchange_n(&uh->mbox_head, sentinel, __ATOMIC_ACQ_REL);
            if (stack == sentinel || stack == NULL) {
                void *expected = sentinel;
                if (__atomic_compare_exchange_n(&uh->mbox_head, &expected, NULL,
                                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    int64_t prev = __atomic_fetch_sub(&w->rt->active_tasks, 1, __ATOMIC_SEQ_CST);
                    if (prev == 1) {
                        cev_os_wake_all(w->rt);
                    }
                    return NULL;
                }
                continue;
            }
            /* Batch-reverse MPSC Treiber stack into FIFO local_queue (amortized O(1)/msg). */
            CevUserMboxNode *cur = (CevUserMboxNode *)stack;
            CevUserMboxNode *prev = NULL;
            for (;;) {
                void *nxt = cur->mbox_next;
                cur->mbox_next = prev;
                if (nxt == sentinel || nxt == NULL) {
                    node = cur;
                    break;
                }
                prev = cur;
                cur = (CevUserMboxNode *)nxt;
            }
            break;
        }
    }

    uh->local_queue = node->mbox_next;
    uh->cur_caller = node->caller_frame;
    uh->cur_sret = node->sret_ptr;
    uh->cur_slot = node->caller_slot;
    uh->re_flags = (uint16_t)(uh->re_flags | 2u);
    return node;
}

CEV_PRESERVE_NONE void cev_reentrant_reply(CevWorker *w,
                                           CevFrameHdr *frame,
                                           uint32_t tag,
                                           uint64_t p0,
                                           uint64_t p1) {
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
#if CEV_RT_DEBUG_CHECKS
    if (__builtin_expect((uh->re_flags & 2u) == 0u, 0)) {
        cev_rt_trap("reentrant reply without active request");
    }
#endif
    CevFrameHdr *caller = (CevFrameHdr *)uh->cur_caller;
    uint16_t slot = uh->cur_slot;
    uh->cur_caller = NULL;
    uh->cur_sret = NULL;
    uh->cur_slot = 0u;
    uh->re_flags = (uint16_t)(uh->re_flags & (uint16_t)~2u);
    if (caller != NULL) {
        cev_deliver_cqe(w, caller, tag, slot, p0, p1);
    }
}

CEV_PRESERVE_NONE void cev_reentrant_exit(CevWorker *w, CevFrameHdr *frame) {
    CevRt *rt = w->rt;
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
    void *sentinel = (void *)(uintptr_t)1u;
    void *closed = (void *)(uintptr_t)2u;

    void *prev = __atomic_exchange_n(&uh->mbox_head, closed, __ATOMIC_ACQ_REL);
    if (uh->local_queue != NULL || (prev != sentinel && prev != NULL && prev != closed)) {
        cev_rt_trap("reentrant frame exited with pending unconsumed requests in mailbox");
    }

    cev_frame_free(w, frame);
    (void)__atomic_fetch_sub(&rt->reentrant_tasks, 1, __ATOMIC_SEQ_CST);
    int64_t prev_active = __atomic_fetch_sub(&rt->active_tasks, 1, __ATOMIC_SEQ_CST);
    if (prev_active == 1) {
        cev_os_wake_all(rt);
    }
    CEV_MUSTTAIL(cev_worker_next(w, NULL));
}

CEV_PRESERVE_NONE int32_t cev_reentrant_mbox_empty(CevFrameHdr *frame) {
    CevUserReentrantHdr *uh = (CevUserReentrantHdr *)((uint8_t *)frame + 64u);
    if (uh->local_queue != NULL) {
        return 0;
    }
    void *sentinel = (void *)(uintptr_t)1u;
    void *head = __atomic_load_n(&uh->mbox_head, __ATOMIC_ACQUIRE);
    return (head == sentinel) ? 1 : 0;
}

/* ---------------------------------------------------------------------------
 * Minimal async timer (@__sleep_ms) backed by rt-machine CQE delivery
 * --------------------------------------------------------------------------- */

void cev_rt_timer_fire(CevWorker *w_timer, void *frame) {
    cev_deliver_cqe(w_timer, (CevFrameHdr *)frame, 0u, 0u, 0u, 0u);
}
