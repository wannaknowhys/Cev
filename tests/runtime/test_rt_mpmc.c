#include "cev_rt.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern uint64_t test_get_fact_fn(void);
extern uint64_t test_get_await_dual_fn(void);
extern uint64_t test_get_stress_fn(void);
extern uint64_t test_get_fast_fib_fn(void);
extern uint64_t test_get_yield_loop_fn(void);
extern uint64_t test_get_offload_mix_fn(void);
extern uint64_t test_get_reentrant_driver_fn(void);

void test_blk_thunk_cb(CevWorker *w_ded, void *args_ptr, CevCqe *out_cqe) {
    (void)args_ptr;
    out_cqe->tag = 0u;
    out_cqe->payload[0] = (w_ded != NULL && w_ded->is_dedicated != 0u) ? 42u : 0u;
    out_cqe->payload[1] = 0u;
}

static int fail_msg(const char *msg) {
    fprintf(stderr, "[FAIL] %s\n", msg);
    return 1;
}

static CevSqe make_call_sqe(uint64_t fn_addr, uint16_t flags, uint16_t slot,
                            uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    CevSqe s;
    memset(&s, 0, sizeof(s));
    s.opcode = (uint16_t)CEV_OP_CALL_FN;
    s.flags = flags;
    s.slot = slot;
    s.target = fn_addr;
    s.aux = 128u;
    s.args[0] = a0;
    s.args[1] = a1;
    s.args[2] = a2;
    s.args[3] = a3;
    return s;
}

static int case_single_worker_fact(void) {
    const uint64_t ns[5] = {0u, 1u, 5u, 10u, 12u};
    const uint64_t want[5] = {1u, 1u, 120u, 3628800u, 479001600u};
    const uint64_t fact_fn = test_get_fact_fn();

    for (size_t i = 0; i < 5u; ++i) {
        CevRt rt;
        CevRtConfig cfg = {1u, 64u, 128u, 0u, 0u, 0u, 0u};
        if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
            return fail_msg("single_worker_fact: init failed");
        }
        CevSqe root = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_ROOT, 0u, ns[i], 0u, 0u, 0u);
        CevSqe sp1 = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_DETACHED, 0u, 6u, 0u, 0u, 0u);
        CevSqe sp2 = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_DETACHED, 0u, 8u, 0u, 0u, 0u);
        if (cev_rt_submit(&rt, &root) != CEV_RT_OK ||
            cev_rt_submit(&rt, &sp1) != CEV_RT_OK ||
            cev_rt_submit(&rt, &sp2) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("single_worker_fact: submit failed");
        }
        CevCqe cqe;
        memset(&cqe, 0, sizeof(cqe));
        if (cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("single_worker_fact: run failed");
        }
        CevRtStats st;
        cev_rt_get_stats(&rt, &st);
        cev_rt_destroy(&rt);

        if (cqe.tag != 0u || cqe.payload[0] != want[i]) {
            fprintf(stderr, "[FAIL] single_worker_fact n=%llu got tag=%u p0=%llu want=%llu\n",
                    (unsigned long long)ns[i], cqe.tag,
                    (unsigned long long)cqe.payload[0], (unsigned long long)want[i]);
            return 1;
        }
        if (st.frames_allocated != st.frames_freed || st.frames_allocated == 0u) {
            fprintf(stderr, "[FAIL] single_worker_fact leak alloc=%llu free=%llu\n",
                    (unsigned long long)st.frames_allocated, (unsigned long long)st.frames_freed);
            return 1;
        }
        if (st.blocking_threads_spawned != 0u) {
            return fail_msg("single_worker_fact: expected 0 lazy blocking threads");
        }
    }

    printf("[PASS] single_worker_fact\n");
    return 0;
}

static int case_multi_worker_fact_and_spawns(void) {
    const uint64_t fact_fn = test_get_fact_fn();
    CevRt rt;
    CevRtConfig cfg = {4u, 64u, 128u, 0u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("multi_worker_fact: init failed");
    }

    CevSqe root = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 12u, 0u, 0u, 0u);
    if (cev_rt_submit(&rt, &root) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("multi_worker_fact: root submit failed");
    }
    for (int i = 0; i < 32; ++i) {
        CevSqe sp = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_DETACHED, 0u, 7u, 0u, 0u, 0u);
        if (cev_rt_submit(&rt, &sp) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("multi_worker_fact: spawn submit failed");
        }
    }

    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    if (cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("multi_worker_fact: run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (cqe.tag != 0u || cqe.payload[0] != 479001600u) {
        fprintf(stderr, "[FAIL] multi_worker_fact tag=%u p0=%llu\n",
                cqe.tag, (unsigned long long)cqe.payload[0]);
        return 1;
    }
    if (st.frames_allocated != st.frames_freed || st.frames_allocated != 236u) {
        /* 12 frames for f(12) + 32 * 7 frames for f(7) = 236 frames. */
        fprintf(stderr, "[FAIL] multi_worker_fact counts alloc=%llu free=%llu (want 236/236)\n",
                (unsigned long long)st.frames_allocated, (unsigned long long)st.frames_freed);
        return 1;
    }

    printf("[PASS] multi_worker_fact_and_spawns (frames=%llu steps=%llu)\n",
           (unsigned long long)st.frames_allocated, (unsigned long long)st.steps_executed);
    return 0;
}

static int case_cqe32_dual_u64_and_error_tag(void) {
    const uint64_t fn = test_get_await_dual_fn();
    const uint64_t in0 = 0x0123456789ABCDEFULL;
    const uint64_t in1 = 0xFEDCBA9876543210ULL;
    const uint64_t want0 = in0 ^ 0x1122334455667788ULL;
    const uint64_t want1 = in1 ^ 0x99AABBCCDDEEFF00ULL;

    /* Happy path: tag = 0 + full 128-bit payload. */
    {
        CevRt rt;
        CevRtConfig cfg = {4u, 32u, 64u, 0u, 0u, 0u, 0u};
        if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
            return fail_msg("cqe32 ok: init failed");
        }
        CevSqe sqe = make_call_sqe(fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 0u, in0, in1, 0u);
        CevCqe cqe;
        memset(&cqe, 0, sizeof(cqe));
        if (cev_rt_submit(&rt, &sqe) != CEV_RT_OK || cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("cqe32 ok: run failed");
        }
        CevRtStats st;
        cev_rt_get_stats(&rt, &st);
        cev_rt_destroy(&rt);

        if (cqe.tag != 0u || cqe.payload[0] != want0 || cqe.payload[1] != want1 ||
            st.frames_allocated != st.frames_freed) {
            fprintf(stderr, "[FAIL] cqe32 ok tag=%u p0=0x%llx p1=0x%llx alloc=%llu free=%llu\n",
                    cqe.tag, (unsigned long long)cqe.payload[0],
                    (unsigned long long)cqe.payload[1],
                    (unsigned long long)st.frames_allocated,
                    (unsigned long long)st.frames_freed);
            return 1;
        }
    }

    /* Error path: nonzero tag (404) + dual-u64 error context payload. */
    {
        CevRt rt;
        CevRtConfig cfg = {4u, 32u, 64u, 0u, 0u, 0u, 0u};
        if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
            return fail_msg("cqe32 err: init failed");
        }
        CevSqe sqe = make_call_sqe(fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 404u, in0, in1, 0u);
        CevCqe cqe;
        memset(&cqe, 0, sizeof(cqe));
        if (cev_rt_submit(&rt, &sqe) != CEV_RT_OK || cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("cqe32 err: run failed");
        }
        CevRtStats st;
        cev_rt_get_stats(&rt, &st);
        cev_rt_destroy(&rt);

        if (cqe.tag != 404u ||
            cqe.payload[0] != 0xDEAD0001ULL ||
            cqe.payload[1] != 0xBEEF0002ULL ||
            st.frames_allocated != st.frames_freed) {
            fprintf(stderr, "[FAIL] cqe32 err tag=%u p0=0x%llx p1=0x%llx alloc=%llu free=%llu\n",
                    cqe.tag, (unsigned long long)cqe.payload[0],
                    (unsigned long long)cqe.payload[1],
                    (unsigned long long)st.frames_allocated,
                    (unsigned long long)st.frames_freed);
            return 1;
        }
    }

    printf("[PASS] cqe32_dual_u64_and_error_tag\n");
    return 0;
}

static int case_saturation_overflow_stress(void) {
    const uint64_t fn = test_get_stress_fn();
    const uint64_t num_tasks = 400u;
    const uint64_t hops = 3u;
    const uint64_t delta = 3u;
    const uint64_t expected_frames = num_tasks * (hops + 1u);
    const uint64_t expected_acc = expected_frames * delta;

    _Atomic uint64_t acc = 0u;
    CevRt rt;
    CevRtConfig cfg = {4u, 16u, 32u, 0u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("stress: init failed");
    }

    for (uint64_t i = 0; i < num_tasks; ++i) {
        CevSqe sqe = make_call_sqe(
            fn,
            (uint16_t)CEV_SQE_F_DETACHED,
            0u,
            (uint64_t)(uintptr_t)&acc,
            hops,
            delta,
            0u);
        if (cev_rt_submit(&rt, &sqe) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("stress: submit failed");
        }
    }

    if (cev_rt_run(&rt, NULL) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("stress: run failed");
    }

    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    uint64_t got_acc = atomic_load(&acc);
    if (got_acc != expected_acc) {
        fprintf(stderr, "[FAIL] stress acc=%llu want=%llu\n",
                (unsigned long long)got_acc, (unsigned long long)expected_acc);
        return 1;
    }
    if (st.frames_allocated != expected_frames || st.frames_freed != expected_frames) {
        fprintf(stderr, "[FAIL] stress frames alloc=%llu free=%llu want=%llu\n",
                (unsigned long long)st.frames_allocated,
                (unsigned long long)st.frames_freed,
                (unsigned long long)expected_frames);
        return 1;
    }
    if (st.overflow_pushes == 0u) {
        return fail_msg("stress: expected overflow_pushes > 0 on tiny 16/32 rings");
    }

    printf("[PASS] saturation_overflow_stress (frames=%llu overflow=%llu steps=%llu)\n",
           (unsigned long long)st.frames_allocated,
           (unsigned long long)st.overflow_pushes,
           (unsigned long long)st.steps_executed);
    return 0;
}

static int case_multi_instance_isolation(void) {
    const uint64_t fact_fn = test_get_fact_fn();
    CevRt rt1, rt2;
    CevRtConfig cfg1 = {2u, 32u, 64u, 0u, 0u, 0u, 0u};
    CevRtConfig cfg2 = {3u, 32u, 64u, 0u, 0u, 0u, 0u};

    if (cev_rt_init(&rt1, &cfg1) != CEV_RT_OK || cev_rt_init(&rt2, &cfg2) != CEV_RT_OK) {
        cev_rt_destroy(&rt1);
        cev_rt_destroy(&rt2);
        return fail_msg("multi_instance: init failed");
    }

    CevSqe s1 = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 8u, 0u, 0u, 0u);
    CevSqe s2 = make_call_sqe(fact_fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 9u, 0u, 0u, 0u);
    if (cev_rt_submit(&rt1, &s1) != CEV_RT_OK || cev_rt_submit(&rt2, &s2) != CEV_RT_OK) {
        cev_rt_destroy(&rt1);
        cev_rt_destroy(&rt2);
        return fail_msg("multi_instance: submit failed");
    }

    CevCqe c1, c2;
    memset(&c1, 0, sizeof(c1));
    memset(&c2, 0, sizeof(c2));
    if (cev_rt_run(&rt1, &c1) != CEV_RT_OK || cev_rt_run(&rt2, &c2) != CEV_RT_OK) {
        cev_rt_destroy(&rt1);
        cev_rt_destroy(&rt2);
        return fail_msg("multi_instance: run failed");
    }

    CevRtStats st1, st2;
    cev_rt_get_stats(&rt1, &st1);
    cev_rt_get_stats(&rt2, &st2);
    cev_rt_destroy(&rt1);
    cev_rt_destroy(&rt2);

    if (c1.tag != 0u || c1.payload[0] != 40320u ||
        c2.tag != 0u || c2.payload[0] != 362880u ||
        st1.frames_allocated != 8u || st1.frames_freed != 8u ||
        st2.frames_allocated != 9u || st2.frames_freed != 9u) {
        fprintf(stderr, "[FAIL] multi_instance c1=%llu c2=%llu st1=%llu/%llu st2=%llu/%llu\n",
                (unsigned long long)c1.payload[0], (unsigned long long)c2.payload[0],
                (unsigned long long)st1.frames_allocated, (unsigned long long)st1.frames_freed,
                (unsigned long long)st2.frames_allocated, (unsigned long long)st2.frames_freed);
        return 1;
    }

    printf("[PASS] multi_instance_isolation\n");
    return 0;
}

static int case_fast_path_scratch_fib(void) {
    const uint64_t fib_fn = test_get_fast_fib_fn();
    CevRt rt;
    CevRtConfig cfg = {1u, 64u, 128u, 100000u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("fast_fib: init failed");
    }

    CevSqe root = make_call_sqe(fib_fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 18u, 0u, 0u, 0u);
    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    if (cev_rt_submit(&rt, &root) != CEV_RT_OK || cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("fast_fib: run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (cqe.tag != 0u || cqe.payload[0] != 2584u) {
        fprintf(stderr, "[FAIL] fast_fib tag=%u p0=%llu want=2584\n",
                cqe.tag, (unsigned long long)cqe.payload[0]);
        return 1;
    }
    if (st.frames_allocated != 8361u || st.frames_freed != 8361u) {
        fprintf(stderr, "[FAIL] fast_fib frames=%llu/%llu want=8361/8361\n",
                (unsigned long long)st.frames_allocated, (unsigned long long)st.frames_freed);
        return 1;
    }
    if (st.fast_calls <= 8000u || st.fast_returns <= 8000u) {
        fprintf(stderr, "[FAIL] fast_fib fast_calls=%llu fast_returns=%llu (expected >8000)\n",
                (unsigned long long)st.fast_calls, (unsigned long long)st.fast_returns);
        return 1;
    }

    printf("[PASS] fast_path_scratch_fib (fib18=2584 frames=%llu fast_calls=%llu fast_rets=%llu preempt=%llu)\n",
           (unsigned long long)st.frames_allocated,
           (unsigned long long)st.fast_calls,
           (unsigned long long)st.fast_returns,
           (unsigned long long)st.preemptions);
    return 0;
}

static int case_timeslice_preemption_fast_fib(void) {
    const uint64_t fib_fn = test_get_fast_fib_fn();
    CevRt rt;
    CevRtConfig cfg = {4u, 64u, 128u, 1u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("preempt_fib: init failed");
    }

    CevSqe root = make_call_sqe(fib_fn, (uint16_t)CEV_SQE_F_ROOT, 0u, 20u, 0u, 0u, 0u);
    if (cev_rt_submit(&rt, &root) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("preempt_fib: root submit failed");
    }
    for (int i = 0; i < 8; ++i) {
        CevSqe sp = make_call_sqe(fib_fn, (uint16_t)CEV_SQE_F_DETACHED, 0u, 15u, 0u, 0u, 0u);
        if (cev_rt_submit(&rt, &sp) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("preempt_fib: spawn submit failed");
        }
    }

    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    if (cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("preempt_fib: run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (cqe.tag != 0u || cqe.payload[0] != 6765u) {
        fprintf(stderr, "[FAIL] preempt_fib tag=%u p0=%llu want=6765\n",
                cqe.tag, (unsigned long long)cqe.payload[0]);
        return 1;
    }
    if (st.frames_allocated != st.frames_freed || st.frames_allocated != 37675u) {
        fprintf(stderr, "[FAIL] preempt_fib frames=%llu/%llu want=37675/37675\n",
                (unsigned long long)st.frames_allocated, (unsigned long long)st.frames_freed);
        return 1;
    }
    if (st.preemptions == 0u) {
        return fail_msg("preempt_fib: expected preemptions > 0 at 1us timeslice");
    }

    printf("[PASS] timeslice_preemption_fast_fib (fib20=6765 frames=%llu fast_calls=%llu preempt=%llu)\n",
           (unsigned long long)st.frames_allocated,
           (unsigned long long)st.fast_calls,
           (unsigned long long)st.preemptions);
    return 0;
}

static int case_fast_yield_cooperative_loop(void) {
    const uint64_t yield_fn = test_get_yield_loop_fn();
    const uint64_t num_tasks = 8u;
    const uint64_t iters = 20000u;
    const uint64_t expected_acc = num_tasks * iters;

    _Atomic uint64_t acc = 0u;
    CevRt rt;
    CevRtConfig cfg = {4u, 64u, 128u, 20u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("fast_yield: init failed");
    }

    for (uint64_t i = 0; i < num_tasks; ++i) {
        CevSqe sp = make_call_sqe(
            yield_fn, (uint16_t)CEV_SQE_F_DETACHED, 0u,
            (uint64_t)(uintptr_t)&acc, iters, 0u, 0u);
        if (cev_rt_submit(&rt, &sp) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("fast_yield: submit failed");
        }
    }

    if (cev_rt_run(&rt, NULL) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("fast_yield: run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    uint64_t got_acc = atomic_load(&acc);
    if (got_acc != expected_acc) {
        fprintf(stderr, "[FAIL] fast_yield acc=%llu want=%llu\n",
                (unsigned long long)got_acc, (unsigned long long)expected_acc);
        return 1;
    }
    if (st.frames_allocated != num_tasks || st.frames_freed != num_tasks) {
        fprintf(stderr, "[FAIL] fast_yield frames=%llu/%llu want=%llu\n",
                (unsigned long long)st.frames_allocated,
                (unsigned long long)st.frames_freed,
                (unsigned long long)num_tasks);
        return 1;
    }
    if (st.fast_yields == 0u || st.preemptions == 0u) {
        fprintf(stderr, "[FAIL] fast_yield fast_yields=%llu preempt=%llu (both expected >0)\n",
                (unsigned long long)st.fast_yields, (unsigned long long)st.preemptions);
        return 1;
    }

    printf("[PASS] fast_yield_cooperative_loop (acc=%llu fast_yields=%llu preempt=%llu)\n",
           (unsigned long long)got_acc,
           (unsigned long long)st.fast_yields,
           (unsigned long long)st.preemptions);
    return 0;
}

static int case_lazy_blocking_pool_sqe_and_thunk(void) {
    const uint64_t fn = test_get_offload_mix_fn();
    const uint64_t num_tasks = 16u;
    const uint64_t expected_acc = num_tasks * (720u + 42u);

    _Atomic uint64_t acc = 0u;
    CevRt rt;
    CevRtConfig cfg = {4u, 64u, 128u, 0u, 2u, 2u * 1024u * 1024u, 2u * 1024u * 1024u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("lazy_blocking_pool: init failed");
    }

    for (uint64_t i = 0; i < num_tasks; ++i) {
        CevSqe sp = make_call_sqe(
            fn, (uint16_t)CEV_SQE_F_DETACHED, 0u,
            (uint64_t)(uintptr_t)&acc, 0u, 0u, 0u);
        if (cev_rt_submit(&rt, &sp) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            return fail_msg("lazy_blocking_pool: submit failed");
        }
    }

    if (cev_rt_run(&rt, NULL) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("lazy_blocking_pool: run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    uint64_t got_acc = atomic_load(&acc);
    if (got_acc != expected_acc) {
        fprintf(stderr, "[FAIL] lazy_blocking_pool acc=%llu want=%llu\n",
                (unsigned long long)got_acc, (unsigned long long)expected_acc);
        return 1;
    }
    if (st.blocking_threads_spawned < 1u || st.blocking_threads_spawned > 2u) {
        fprintf(stderr, "[FAIL] lazy_blocking_pool threads=%llu (want 1..2)\n",
                (unsigned long long)st.blocking_threads_spawned);
        return 1;
    }
    if (st.offload_jobs_executed != num_tasks * 2u) {
        fprintf(stderr, "[FAIL] lazy_blocking_pool jobs=%llu want=%llu\n",
                (unsigned long long)st.offload_jobs_executed,
                (unsigned long long)(num_tasks * 2u));
        return 1;
    }
    if (st.frames_allocated != st.frames_freed) {
        fprintf(stderr, "[FAIL] lazy_blocking_pool leak alloc=%llu free=%llu\n",
                (unsigned long long)st.frames_allocated,
                (unsigned long long)st.frames_freed);
        return 1;
    }

    printf("[PASS] lazy_blocking_pool_sqe_and_thunk (threads=%llu jobs=%llu acc=%llu)\n",
           (unsigned long long)st.blocking_threads_spawned,
           (unsigned long long)st.offload_jobs_executed,
           (unsigned long long)got_acc);
    return 0;
}


static int case_reentrant_mailbox_fanin_all(void) {
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 4u;
    cfg.sq_capacity = 256u;
    cfg.cq_capacity = 256u;
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("reentrant_mailbox_fanin_all init failed");
    }

    _Atomic uint64_t races = 0u;
    _Atomic uint64_t losers = 0u;
    const uint64_t n = 128u;
    CevSqe sqe = make_call_sqe(test_get_reentrant_driver_fn(), CEV_SQE_F_ROOT, 0u,
                               n, 0u, (uint64_t)(uintptr_t)&races, (uint64_t)(uintptr_t)&losers);
    if (cev_rt_submit(&rt, &sqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("reentrant_mailbox_fanin_all submit failed");
    }

    CevCqe res;
    memset(&res, 0, sizeof(res));
    if (cev_rt_run(&rt, &res) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("reentrant_mailbox_fanin_all run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    const uint64_t want_sum = n * (n + 1u) / 2u;
    if (res.payload[0] != want_sum || res.payload[1] != n) {
        fprintf(stderr, "[FAIL] reentrant_mailbox_fanin_all sum=%llu cnt=%llu want=%llu/%llu\n",
                (unsigned long long)res.payload[0], (unsigned long long)res.payload[1],
                (unsigned long long)want_sum, (unsigned long long)n);
        return 1;
    }
    if (atomic_load(&races) != 0u) {
        fprintf(stderr, "[FAIL] reentrant_mailbox_fanin_all races=%llu\n",
                (unsigned long long)atomic_load(&races));
        return 1;
    }
    if (st.frames_allocated != st.frames_freed) {
        fprintf(stderr, "[FAIL] reentrant_mailbox_fanin_all leak alloc=%llu free=%llu\n",
                (unsigned long long)st.frames_allocated, (unsigned long long)st.frames_freed);
        return 1;
    }
    printf("[PASS] reentrant_mailbox_fanin_all (n=%llu sum=%llu races=0 alloc=%llu)\n",
           (unsigned long long)n, (unsigned long long)res.payload[0],
           (unsigned long long)st.frames_allocated);
    return 0;
}

static int case_reentrant_any_early_return_and_loser_drain(void) {
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 4u;
    cfg.sq_capacity = 256u;
    cfg.cq_capacity = 256u;
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("reentrant_any_loser_drain init failed");
    }

    _Atomic uint64_t races = 0u;
    _Atomic uint64_t losers = 0u;
    const uint64_t n = 64u;
    CevSqe sqe = make_call_sqe(test_get_reentrant_driver_fn(), CEV_SQE_F_ROOT, 0u,
                               n, 1u, (uint64_t)(uintptr_t)&races, (uint64_t)(uintptr_t)&losers);
    if (cev_rt_submit(&rt, &sqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("reentrant_any_loser_drain submit failed");
    }

    CevCqe res;
    memset(&res, 0, sizeof(res));
    if (cev_rt_run(&rt, &res) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("reentrant_any_loser_drain run failed");
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (res.payload[0] < 1u || res.payload[0] > n) {
        fprintf(stderr, "[FAIL] reentrant_any_loser_drain winner=%llu out of range 1..%llu\n",
                (unsigned long long)res.payload[0], (unsigned long long)n);
        return 1;
    }
    if (atomic_load(&losers) != n - 1u) {
        fprintf(stderr, "[FAIL] reentrant_any_loser_drain losers=%llu want=%llu\n",
                (unsigned long long)atomic_load(&losers), (unsigned long long)(n - 1u));
        return 1;
    }
    if (atomic_load(&races) != 0u) {
        fprintf(stderr, "[FAIL] reentrant_any_loser_drain races=%llu\n",
                (unsigned long long)atomic_load(&races));
        return 1;
    }
    if (st.frames_allocated != st.frames_freed) {
        fprintf(stderr, "[FAIL] reentrant_any_loser_drain leak alloc=%llu free=%llu\n",
                (unsigned long long)st.frames_allocated, (unsigned long long)st.frames_freed);
        return 1;
    }
    printf("[PASS] reentrant_any_early_return_and_loser_drain (winner=%llu losers=%llu races=0 alloc=%llu)\n",
           (unsigned long long)res.payload[0], (unsigned long long)atomic_load(&losers),
           (unsigned long long)st.frames_allocated);
    return 0;
}

int main(void) {
    int fails = 0;
    fails += case_single_worker_fact();
    fails += case_multi_worker_fact_and_spawns();
    fails += case_cqe32_dual_u64_and_error_tag();
    fails += case_saturation_overflow_stress();
    fails += case_multi_instance_isolation();
    fails += case_fast_path_scratch_fib();
    fails += case_timeslice_preemption_fast_fib();
    fails += case_fast_yield_cooperative_loop();
    fails += case_lazy_blocking_pool_sqe_and_thunk();
    fails += case_reentrant_mailbox_fanin_all();
    fails += case_reentrant_any_early_return_and_loser_drain();

    if (fails != 0) {
        fprintf(stderr, "\nSummary: %d runtime test case(s) failed\n", fails);
        return 1;
    }
    printf("\nSummary: 11/11 runtime tests passed\n");
    return 0;
}
