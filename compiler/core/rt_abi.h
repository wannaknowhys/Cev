#ifndef CEV_CORE_RT_ABI_H
#define CEV_CORE_RT_ABI_H

/*
 * Named Runtime ABI LLVM IR type definitions and GEP field indices shared
 * across codegen_ll.c. Cross-verified against runtime/cev_rt.h and
 * runtime/cev_rt.c by tests/check_rt_abi.py in CI.
 */

#define CEV_ABI_STR_(x) #x
#define CEV_ABI_STR(x) CEV_ABI_STR_(x)

/* %CevSqe = type { i16, i16, i16, i16, i64, i64, i64, [4 x i64] } */
#define CEV_SQE_IDX_OPCODE    0
#define CEV_SQE_IDX_FLAGS     1
#define CEV_SQE_IDX_SLOT      2
#define CEV_SQE_IDX_KIND      3
#define CEV_SQE_IDX_TARGET    4
#define CEV_SQE_IDX_USER_DATA 5
#define CEV_SQE_IDX_AUX       6
#define CEV_SQE_IDX_ARGS      7

/* %CevCqe = type { i64, i32, i16, i16, [2 x i64] } */
#define CEV_CQE_IDX_USER_DATA 0
#define CEV_CQE_IDX_TAG       1
#define CEV_CQE_IDX_FLAGS     2
#define CEV_CQE_IDX_SLOT      3
#define CEV_CQE_IDX_PAYLOAD   4

/* %CevFrameHdr = type { ptr, ptr, ptr, i32, i8, i8, i16, %CevCqe } */
#define CEV_FRAME_HDR_IDX_STEP_FN     0
#define CEV_FRAME_HDR_IDX_PARENT      1
#define CEV_FRAME_HDR_IDX_NEXT_READY  2
#define CEV_FRAME_HDR_IDX_IP          3
#define CEV_FRAME_HDR_IDX_SIZE_CLASS  4
#define CEV_FRAME_HDR_IDX_FLAGS       5
#define CEV_FRAME_HDR_IDX_PARENT_SLOT 6
#define CEV_FRAME_HDR_IDX_INBOX       7

/* %CevAsyncFnDesc = type { ptr, i64 } */
#define CEV_ASYNC_FN_DESC_IDX_STEP_FN    0
#define CEV_ASYNC_FN_DESC_IDX_FRAME_SIZE 1

/* %CevWorker = type { ptr, i32, i32, [6 x ptr], i32, i32, i64, i64, i64, i64, i64, i64, i64, %CevSqe, %CevCqe, i64, i64, i64, i64 } */
#define CEV_WORKER_IDX_RT               0
#define CEV_WORKER_IDX_WORKER_ID        1
#define CEV_WORKER_IDX_CQ_BUDGET_REM    2
#define CEV_WORKER_IDX_FREELISTS        3
#define CEV_WORKER_IDX_SLICE_BUDGET     4
#define CEV_WORKER_IDX_IS_DEDICATED     5
#define CEV_WORKER_IDX_DEADLINE_TICKS   6
#define CEV_WORKER_IDX_FRAMES_ALLOCATED 7
#define CEV_WORKER_IDX_FRAMES_FREED     8
#define CEV_WORKER_IDX_STEPS_EXECUTED   9
#define CEV_WORKER_IDX_SQES_PUSHED      10
#define CEV_WORKER_IDX_CQES_PUSHED      11
#define CEV_WORKER_IDX_PREEMPTIONS      12
#define CEV_WORKER_IDX_SCRATCH_SQE      13
#define CEV_WORKER_IDX_SCRATCH_CQE      14
#define CEV_WORKER_IDX_FAST_CALLS       15
#define CEV_WORKER_IDX_FAST_RETURNS     16
#define CEV_WORKER_IDX_FAST_YIELDS      17
#define CEV_WORKER_IDX_PAD_TAIL         18

/* %CevRtConfig = type { i32 x 11 } */
#define CEV_RT_CFG_IDX_NUM_WORKERS              0
#define CEV_RT_CFG_IDX_SQ_CAPACITY              1
#define CEV_RT_CFG_IDX_CQ_CAPACITY              2
#define CEV_RT_CFG_IDX_TIMESLICE_US             3
#define CEV_RT_CFG_IDX_MAX_BLOCKING_THREADS     4
#define CEV_RT_CFG_IDX_WORKER_STACK_SIZE        5
#define CEV_RT_CFG_IDX_BLOCKING_STACK_SIZE      6
#define CEV_RT_CFG_IDX_INSTALL_SIGNAL_HANDLERS  7
#define CEV_RT_CFG_IDX_EMERGENCY_GRACE_MS       8
#define CEV_RT_CFG_IDX_MAX_BLOCKING_HARD_CAP    9
#define CEV_RT_CFG_IDX_BLOCKING_IDLE_TIMEOUT_MS 10

/* %CevUserReentrantHdr = type { ptr, ptr, ptr, ptr, i16, i16, i32, i64 } */
#define CEV_UREENT_HDR_IDX_MBOX_HEAD   0
#define CEV_UREENT_HDR_IDX_LOCAL_QUEUE 1
#define CEV_UREENT_HDR_IDX_CUR_CALLER  2
#define CEV_UREENT_HDR_IDX_CUR_SRET    3
#define CEV_UREENT_HDR_IDX_CUR_SLOT    4
#define CEV_UREENT_HDR_IDX_RE_FLAGS    5
#define CEV_UREENT_HDR_IDX_RESERVED0   6
#define CEV_UREENT_HDR_IDX_RESERVED1   7

/* %CevUserMboxNode = type { ptr, ptr, ptr, i32, i8, i8, i16, ptr } */
#define CEV_UMBOX_IDX_MBOX_NEXT     0
#define CEV_UMBOX_IDX_CALLER_FRAME  1
#define CEV_UMBOX_IDX_FREELIST_NEXT 2
#define CEV_UMBOX_IDX_RESERVED0     3
#define CEV_UMBOX_IDX_SIZE_CLASS    4
#define CEV_UMBOX_IDX_FLAGS         5
#define CEV_UMBOX_IDX_CALLER_SLOT   6
#define CEV_UMBOX_IDX_SRET_PTR      7

#define CEV_RT_LLVM_TYPES_IR \
    "%CevSqe = type { i16, i16, i16, i16, i64, i64, i64, [4 x i64] }\n" \
    "%CevCqe = type { i64, i32, i16, i16, [2 x i64] }\n" \
    "%CevFrameHdr = type { ptr, ptr, ptr, i32, i8, i8, i16, %CevCqe }\n" \
    "%CevUserReentrantHdr = type { ptr, ptr, ptr, ptr, i16, i16, i32, i64 }\n" \
    "%CevUserMboxNode = type { ptr, ptr, ptr, i32, i8, i8, i16, ptr }\n" \
    "%CevAsyncFnDesc = type { ptr, i64 }\n" \
    "%CevRing = type { ptr, ptr, i64, i64, i64, [3 x i64], i64, [7 x i64] }\n" \
    "%CevWorker = type { ptr, i32, i32, [6 x ptr], i32, i32, i64, i64, i64, i64, i64, i64, i64, %CevSqe, %CevCqe, i64, i64, i64, i64 }\n" \
    "%CevRt = type { %CevRing, %CevRing, i64, i32, i32, i32, i32, ptr, ptr, i64, i64, i64, %CevCqe, [4 x i64] }\n" \
    "%CevRtConfig = type { i32, i32, i32, i32, i32, i32, i32, i32, i32, i32, i32 }\n" \
    "%CevPkgFiniNode = type { ptr, ptr, i64 }\n"

#endif /* CEV_CORE_RT_ABI_H */
