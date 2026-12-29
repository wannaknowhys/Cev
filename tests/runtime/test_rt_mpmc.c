#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cev_rt.h"

#include <stdatomic.h>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#endif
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
extern uint64_t test_get_offload_sleep_loop_fn(void);

uint64_t test_current_tid(void) {
#if defined(_WIN32)
    return (uint64_t)GetCurrentThreadId();
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

static double test_now_ms(void) {
#if defined(_WIN32)
    LARGE_INTEGER freq, cnt;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&cnt);
    return (double)cnt.QuadPart * 1000.0 / (double)freq.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#endif
}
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
        CevRtConfig cfg = {1u, 64u, 128u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
    CevRtConfig cfg = {4u, 64u, 128u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
        CevRtConfig cfg = {4u, 32u, 64u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
        CevRtConfig cfg = {4u, 32u, 64u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
    CevRtConfig cfg = {4u, 16u, 32u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
    CevRtConfig cfg1 = {2u, 32u, 64u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    CevRtConfig cfg2 = {3u, 32u, 64u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};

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
    CevRtConfig cfg = {1u, 64u, 128u, 100000u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
    CevRtConfig cfg = {4u, 64u, 128u, 1u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
    CevRtConfig cfg = {4u, 64u, 128u, 20u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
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
    CevRtConfig cfg = {4u, 64u, 128u, 0u, 2u, 2u * 1024u * 1024u, 2u * 1024u * 1024u, 0u, 0u, 0u, 0u};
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

typedef struct DualEmbArg {
    uint64_t fact_n;
    uint64_t expect_val;
    int ok;
} DualEmbArg;

#if defined(_WIN32)
static DWORD WINAPI dual_embedded_thread_proc(LPVOID raw) {
#else
static void *dual_embedded_thread_proc(void *raw) {
#endif
    DualEmbArg *a = (DualEmbArg *)raw;
    a->ok = 0;
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 2u;
    cfg.sq_capacity = 32u;
    cfg.cq_capacity = 64u;
    /* install_signal_handlers == 0: embedded/library mode */
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
#if defined(_WIN32)
        return 1;
#else
        return NULL;
#endif
    }
    CevSqe sqe = make_call_sqe(test_get_fact_fn(), (uint16_t)CEV_SQE_F_ROOT, 0u, a->fact_n, 0u, 0u, 0u);
    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    if (cev_rt_submit(&rt, &sqe) == CEV_RT_OK && cev_rt_run(&rt, &cqe) == CEV_RT_OK &&
        cqe.tag == 0u && cqe.payload[0] == a->expect_val) {
        a->ok = 1;
    }
    cev_rt_destroy(&rt);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

#if !defined(_WIN32)
static void host_sentinel_sigterm_handler(int sig) {
    (void)sig;
}
#endif

static int case_embedded_concurrent_and_signal_isolation(void) {
#if !defined(_WIN32)
    struct sigaction host_sa, prev_sa, after_sa;
    memset(&host_sa, 0, sizeof(host_sa));
    host_sa.sa_handler = host_sentinel_sigterm_handler;
    sigemptyset(&host_sa.sa_mask);
    if (sigaction(SIGTERM, &host_sa, &prev_sa) != 0) {
        return fail_msg("embedded_concurrent: sigaction install failed");
    }
#endif

    DualEmbArg a1 = {10u, 3628800u, 0};
    DualEmbArg a2 = {11u, 39916800u, 0};

#if defined(_WIN32)
    HANDLE t1 = CreateThread(NULL, 0, dual_embedded_thread_proc, &a1, 0, NULL);
    HANDLE t2 = CreateThread(NULL, 0, dual_embedded_thread_proc, &a2, 0, NULL);
    if (t1 == NULL || t2 == NULL) {
        if (t1) CloseHandle(t1);
        if (t2) CloseHandle(t2);
        return fail_msg("embedded_concurrent: CreateThread failed");
    }
    WaitForSingleObject(t1, INFINITE);
    WaitForSingleObject(t2, INFINITE);
    CloseHandle(t1);
    CloseHandle(t2);
#else
    pthread_t t1, t2;
    if (pthread_create(&t1, NULL, dual_embedded_thread_proc, &a1) != 0 ||
        pthread_create(&t2, NULL, dual_embedded_thread_proc, &a2) != 0) {
        sigaction(SIGTERM, &prev_sa, NULL);
        return fail_msg("embedded_concurrent: pthread_create failed");
    }
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    memset(&after_sa, 0, sizeof(after_sa));
    int got_after = (sigaction(SIGTERM, NULL, &after_sa) == 0);
    sigaction(SIGTERM, &prev_sa, NULL);
    if (!got_after || after_sa.sa_handler != host_sentinel_sigterm_handler) {
        return fail_msg("embedded_concurrent: host SIGTERM handler was overwritten");
    }
#endif

    if (!a1.ok || !a2.ok) {
        return fail_msg("embedded_concurrent: concurrent embedded instances failed");
    }

    /* Also exercise hosted install_signal_handlers=1 normal exit (watcher clean join). */
    CevRt hrt;
    CevRtConfig hcfg;
    memset(&hcfg, 0, sizeof(hcfg));
    hcfg.num_workers = 2u;
    hcfg.sq_capacity = 32u;
    hcfg.cq_capacity = 64u;
    hcfg.install_signal_handlers = 1u;
    if (cev_rt_init(&hrt, &hcfg) != CEV_RT_OK) {
        return fail_msg("embedded_concurrent: hosted init failed");
    }
    CevSqe hsqe = make_call_sqe(test_get_fact_fn(), (uint16_t)CEV_SQE_F_ROOT, 0u, 7u, 0u, 0u, 0u);
    CevCqe hcqe;
    memset(&hcqe, 0, sizeof(hcqe));
    if (cev_rt_submit(&hrt, &hsqe) != CEV_RT_OK || cev_rt_run(&hrt, &hcqe) != CEV_RT_OK ||
        cev_rt_emergency_exit_code(&hrt) != 0 || hcqe.payload[0] != 5040u) {
        cev_rt_destroy(&hrt);
        return fail_msg("embedded_concurrent: hosted normal exit failed");
    }
    cev_rt_destroy(&hrt);

    printf("[PASS] embedded_concurrent_and_signal_isolation (dual_ok=1 host_handler_intact=1 hosted_watcher_clean=1)\n");
    return 0;
}


typedef struct DedShutdownArg {
    CevRt *rt;
} DedShutdownArg;

#if defined(_WIN32)
static DWORD WINAPI ded_shutdown_thread_proc(LPVOID p) {
    DedShutdownArg *a = (DedShutdownArg *)p;
    Sleep(25u);
    /* Public API alone must wake parked workers and dedicated waiters. */
    cev_rt_request_emergency_shutdown(a->rt, 143);
    return 0u;
}
#else
static void *ded_shutdown_thread_proc(void *p) {
    DedShutdownArg *a = (DedShutdownArg *)p;
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 25000000L;
    nanosleep(&ts, NULL);
    /* Public API alone must wake parked workers and dedicated waiters. */
    cev_rt_request_emergency_shutdown(a->rt, 143);
    return NULL;
}
#endif

static int case_offload_suspend_affinity_and_1000_stress(void) {
    /* Subtest A: max_blocking=1, 1000 consecutive @offload + 1ms timer suspensions. */
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 2u;
    cfg.sq_capacity = 64u;
    cfg.cq_capacity = 128u;
    cfg.max_blocking_threads = 1u;
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("offload_affinity_stress: init failed");
    }

    double t0 = test_now_ms();
    CevSqe sqe = make_call_sqe(
        test_get_offload_sleep_loop_fn(), (uint16_t)CEV_SQE_F_ROOT, 0u, 1000u, 1u, 0u, 0u);
    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    if (cev_rt_submit(&rt, &sqe) != CEV_RT_OK || cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("offload_affinity_stress: run failed");
    }
    double elapsed_ms = test_now_ms() - t0;

    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (cqe.payload[0] == 0u || cqe.payload[1] != 0u) {
        fprintf(stderr, "offload_affinity_stress: tid=%llu mismatches=%llu\n",
                (unsigned long long)cqe.payload[0], (unsigned long long)cqe.payload[1]);
        return 1;
    }
    if (st.offload_jobs_executed != 1000u) {
        fprintf(stderr, "offload_affinity_stress: expected 1000 offload jobs, got %llu\n",
                (unsigned long long)st.offload_jobs_executed);
        return 1;
    }

    /* Subtest B: emergency shutdown wakes dedicated thread parked in cev_os_ded_wait. */
    CevRt rt2;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 2u;
    cfg.sq_capacity = 32u;
    cfg.cq_capacity = 64u;
    cfg.max_blocking_threads = 1u;
    if (cev_rt_init(&rt2, &cfg) != CEV_RT_OK) {
        return fail_msg("offload_affinity_stress: init2 failed");
    }
    CevSqe sqe2 = make_call_sqe(
        test_get_offload_sleep_loop_fn(), (uint16_t)CEV_SQE_F_ROOT, 0u, 1u, 60000u, 0u, 0u);
    if (cev_rt_submit(&rt2, &sqe2) != CEV_RT_OK) {
        cev_rt_destroy(&rt2);
        return fail_msg("offload_affinity_stress: submit2 failed");
    }

    DedShutdownArg sarg;
    sarg.rt = &rt2;
    double ts0 = test_now_ms();
#if defined(_WIN32)
    HANDLE sh = CreateThread(NULL, 0, ded_shutdown_thread_proc, &sarg, 0, NULL);
    if (sh == NULL) {
        cev_rt_destroy(&rt2);
        return fail_msg("offload_affinity_stress: CreateThread failed");
    }
    CevCqe cqe2;
    (void)cev_rt_run(&rt2, &cqe2);
    WaitForSingleObject(sh, INFINITE);
    CloseHandle(sh);
#else
    pthread_t st_thr;
    if (pthread_create(&st_thr, NULL, ded_shutdown_thread_proc, &sarg) != 0) {
        cev_rt_destroy(&rt2);
        return fail_msg("offload_affinity_stress: pthread_create failed");
    }
    CevCqe cqe2;
    (void)cev_rt_run(&rt2, &cqe2);
    pthread_join(st_thr, NULL);
#endif
    int em_code = cev_rt_emergency_exit_code(&rt2);
    cev_rt_destroy(&rt2);
    double sd_ms = test_now_ms() - ts0;
    if (em_code != 143 || sd_ms > 2000.0) {
        fprintf(stderr, "offload_affinity_stress: emergency wake failed code=%d sd_ms=%.1f\n",
                em_code, sd_ms);
        return 1;
    }

    printf("[PASS] offload_suspend_affinity_and_1000_stress (1000x_max_blk1=%.1fms mismatches=0 sd_wake=%.1fms)\n",
           elapsed_ms, sd_ms);
    return 0;
}

static int case_submit_rejects_resume_frm(void) {
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 1u;
    cfg.sq_capacity = 16u;
    cfg.cq_capacity = 16u;
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("submit_rejects_resume_frm: init failed");
    }

    CevSqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = (uint16_t)CEV_OP_RESUME_FRM;
    sqe.target = 0x1000u;
    int rc = cev_rt_submit(&rt, &sqe);
    int64_t active = rt.active_tasks;
    cev_rt_destroy(&rt);

    if (rc != CEV_RT_ERR_INVALID || active != 0) {
        fprintf(stderr, "submit_rejects_resume_frm: expected ERR_INVALID and active=0, got rc=%d active=%lld\n",
                rc, (long long)active);
        return 1;
    }
    printf("[PASS] submit_rejects_resume_frm (rc=%d active=%lld)\n", rc, (long long)active);
    return 0;
}

#if defined(_WIN32)
static DWORD WINAPI ext_alloc_thread_proc(LPVOID arg) {
    (void)arg;
    void *a = cev_mi_alloc(64u, 8u);
    void *b = cev_mi_alloc(256u, 8u);
    if (a == NULL || b == NULL) {
        return 1u;
    }
    ((uint8_t *)a)[0] = 0x5Au;
    ((uint8_t *)b)[255] = 0xA5u;
    cev_mi_free(a, 64u, 8u);
    cev_mi_free(b, 256u, 8u);
    /* Intentionally exit without cev_mi_thread_abandon_current(): FLS dtor must clean up. */
    return 0u;
}
#else
static void *ext_alloc_thread_proc(void *arg) {
    (void)arg;
    void *a = cev_mi_alloc(64u, 8u);
    void *b = cev_mi_alloc(256u, 8u);
    if (a == NULL || b == NULL) {
        return (void *)(uintptr_t)1u;
    }
    ((uint8_t *)a)[0] = 0x5Au;
    ((uint8_t *)b)[255] = 0xA5u;
    cev_mi_free(a, 64u, 8u);
    cev_mi_free(b, 256u, 8u);
    /* Intentionally exit without cev_mi_thread_abandon_current(): pthread_key dtor must clean up. */
    return NULL;
}
#endif

static int case_external_threads_alloc_abandon_stability(void) {
    const int total_threads = 2000;
    const int batch = 4;
    double t0 = test_now_ms();
    for (int base = 0; base < total_threads; base += batch) {
#if defined(_WIN32)
        HANDLE hs[4];
        for (int i = 0; i < batch; ++i) {
            hs[i] = CreateThread(NULL, 64u * 1024u, ext_alloc_thread_proc, NULL, 0, NULL);
            if (hs[i] == NULL) {
                for (int j = 0; j < i; ++j) {
                    WaitForSingleObject(hs[j], INFINITE);
                    CloseHandle(hs[j]);
                }
                return fail_msg("external_threads_alloc_abandon: CreateThread failed");
            }
        }
        WaitForMultipleObjects((DWORD)batch, hs, TRUE, INFINITE);
        for (int i = 0; i < batch; ++i) {
            DWORD code = 1u;
            GetExitCodeThread(hs[i], &code);
            CloseHandle(hs[i]);
            if (code != 0u) {
                return fail_msg("external_threads_alloc_abandon: thread alloc failed");
            }
        }
#else
        pthread_t ths[4];
        for (int i = 0; i < batch; ++i) {
            if (pthread_create(&ths[i], NULL, ext_alloc_thread_proc, NULL) != 0) {
                for (int j = 0; j < i; ++j) {
                    pthread_join(ths[j], NULL);
                }
                return fail_msg("external_threads_alloc_abandon: pthread_create failed");
            }
        }
        for (int i = 0; i < batch; ++i) {
            void *ret = NULL;
            pthread_join(ths[i], &ret);
            if (ret != NULL) {
                return fail_msg("external_threads_alloc_abandon: thread alloc failed");
            }
        }
#endif
    }
    double ms = test_now_ms() - t0;
    printf("[PASS] external_threads_alloc_abandon_stability (threads=%d elapsed=%.1fms)\n",
           total_threads, ms);
    return 0;
}

typedef struct NestedBlkCtx {
    CevRt *rt;
    CevFrameHdr *wait_hdr;
    _Atomic int armed;
    _Atomic int child_ran;
    _Atomic int parent_resumed;
} NestedBlkCtx;

static void nested_child_thunk(CevWorker *w_ded, void *args, CevCqe *out_cqe) {
    (void)w_ded;
    NestedBlkCtx *ctx = (NestedBlkCtx *)args;
    atomic_store_explicit(&ctx->child_ran, 1, memory_order_release);
    out_cqe->tag = 0u;
    out_cqe->payload[0] = 4242u;
    out_cqe->payload[1] = 0u;
}

#if defined(_WIN32)
static DWORD WINAPI nested_helper_thread_proc(LPVOID arg) {
    NestedBlkCtx *ctx = (NestedBlkCtx *)arg;
    while (atomic_load_explicit(&ctx->armed, memory_order_acquire) == 0) {
        Sleep(1u);
    }
    /* Submit child blocking job from non-dedicated core worker while the sole soft_cap=1 thread waits. */
    cev_os_offload_thunk(&ctx->rt->workers[0], ctx->wait_hdr, nested_child_thunk, ctx);
    return 0u;
}
#else
static void *nested_helper_thread_proc(void *arg) {
    NestedBlkCtx *ctx = (NestedBlkCtx *)arg;
    while (atomic_load_explicit(&ctx->armed, memory_order_acquire) == 0) {
        struct timespec ts = {0, 1000000L};
        nanosleep(&ts, NULL);
    }
    cev_os_offload_thunk(&ctx->rt->workers[0], ctx->wait_hdr, nested_child_thunk, ctx);
    return NULL;
}
#endif

static void nested_parent_thunk(CevWorker *w_ded, void *args, CevCqe *out_cqe) {
    NestedBlkCtx *ctx = (NestedBlkCtx *)args;
    CevFrameHdr wait_hdr;
    memset(&wait_hdr, 0, sizeof(wait_hdr));
    wait_hdr.step_fn = (void *)(uintptr_t)nested_parent_thunk;
    ctx->wait_hdr = &wait_hdr;
    cev_os_ded_arm(w_ded, &wait_hdr);
    atomic_store_explicit(&ctx->armed, 1, memory_order_release);
    void *resumed = cev_os_ded_wait(w_ded);
    if (resumed == &wait_hdr && wait_hdr.inbox.payload[0] == 4242u) {
        atomic_store_explicit(&ctx->parent_resumed, 1, memory_order_release);
    }
    out_cqe->tag = 0u;
    out_cqe->payload[0] = 777u;
}

static int case_auto_cpu_workers_and_nested_blk_overflow(void) {
    /* Subtest A: num_workers=0 auto-detects >= 1, and UINT32_MAX caps initialize without OOM. */
    CevRt rt_auto;
    CevRtConfig cfg_auto;
    memset(&cfg_auto, 0, sizeof(cfg_auto));
    cfg_auto.num_workers = 0u;
    cfg_auto.max_blocking_threads = CEV_BLOCKING_UNBOUNDED;
    cfg_auto.max_blocking_hard_cap = CEV_BLOCKING_UNBOUNDED;
    if (cev_rt_init(&rt_auto, &cfg_auto) != CEV_RT_OK) {
        return fail_msg("auto_cpu_and_nested_blk: auto/unbounded init failed");
    }
    uint32_t detected_workers = rt_auto.num_workers;
    cev_rt_destroy(&rt_auto);
    if (detected_workers == 0u) {
        return fail_msg("auto_cpu_and_nested_blk: detected_workers == 0");
    }

    /* Subtest B: soft_cap=1, hard_cap=4, idle_timeout=40ms breaks nested ded_wait deadlock and reclaims. */
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 2u;
    cfg.sq_capacity = 32u;
    cfg.cq_capacity = 64u;
    cfg.max_blocking_threads = 1u;
    cfg.max_blocking_hard_cap = 4u;
    cfg.blocking_idle_timeout_ms = 40u;
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("auto_cpu_and_nested_blk: init failed");
    }

    NestedBlkCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rt = &rt;
    atomic_store_explicit(&ctx.armed, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.child_ran, 0, memory_order_relaxed);
    atomic_store_explicit(&ctx.parent_resumed, 0, memory_order_relaxed);

#if defined(_WIN32)
    HANDLE h_help = CreateThread(NULL, 0, nested_helper_thread_proc, &ctx, 0, NULL);
    if (h_help == NULL) {
        cev_rt_destroy(&rt);
        return fail_msg("auto_cpu_and_nested_blk: CreateThread failed");
    }
#else
    pthread_t th_help;
    if (pthread_create(&th_help, NULL, nested_helper_thread_proc, &ctx) != 0) {
        cev_rt_destroy(&rt);
        return fail_msg("auto_cpu_and_nested_blk: pthread_create failed");
    }
#endif

    cev_os_offload_thunk(&rt.workers[0], NULL, nested_parent_thunk, &ctx);
    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    int rc = cev_rt_run(&rt, &cqe);

#if defined(_WIN32)
    WaitForSingleObject(h_help, INFINITE);
    CloseHandle(h_help);
    Sleep(100u);
#else
    pthread_join(th_help, NULL);
    {
        struct timespec ts = {0, 100000000L};
        nanosleep(&ts, NULL);
    }
#endif

    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (rc != CEV_RT_OK ||
        atomic_load_explicit(&ctx.child_ran, memory_order_acquire) != 1 ||
        atomic_load_explicit(&ctx.parent_resumed, memory_order_acquire) != 1 ||
        st.blocking_threads_spawned < 2u) {
        fprintf(stderr,
                "auto_cpu_and_nested_blk: rc=%d child=%d resumed=%d spawned=%llu\n",
                rc,
                atomic_load_explicit(&ctx.child_ran, memory_order_acquire),
                atomic_load_explicit(&ctx.parent_resumed, memory_order_acquire),
                (unsigned long long)st.blocking_threads_spawned);
        return 1;
    }

    printf("[PASS] auto_cpu_workers_and_nested_blk_overflow (auto_workers=%u spawned=%llu jobs=%llu)\n",
           detected_workers,
           (unsigned long long)st.blocking_threads_spawned,
           (unsigned long long)st.offload_jobs_executed);
    return 0;
}

extern __attribute__((preserve_none)) void cev_fast_ret_cqe(CevWorker *w, CevFrameHdr *frame);

#define TEST_MUSTTAIL(call_expr)                                         \
    do {                                                                 \
        _Pragma("clang diagnostic push")                                 \
        _Pragma("clang diagnostic ignored \"-Wpedantic\"")               \
        __attribute__((musttail)) return call_expr;                      \
        _Pragma("clang diagnostic pop")                                  \
    } while (0)

static _Atomic int g_fini_log[8];
static _Atomic int g_fini_len;

static void fini_log_push(int tag) {
    int idx = atomic_fetch_add_explicit(&g_fini_len, 1, memory_order_seq_cst);
    if (idx >= 0 && idx < 8) {
        atomic_store_explicit(&g_fini_log[idx], tag, memory_order_seq_cst);
    }
}

static void fini_spawned_cleanup_thunk(CevWorker *w_ded, void *args, CevCqe *out_cqe) {
    (void)w_ded;
    (void)args;
#if defined(_WIN32)
    Sleep(15u);
#else
    struct timespec ts = {0, 15000000L};
    nanosleep(&ts, NULL);
#endif
    fini_log_push(20);
    out_cqe->tag = 0u;
    out_cqe->payload[0] = 0u;
    out_cqe->payload[1] = 0u;
}

__attribute__((preserve_none))
static void fini_step_1(CevWorker *w, CevFrameHdr *frame) {
    fini_log_push(1);
    w->scratch_cqe.tag = 0u;
    w->scratch_cqe.payload[0] = 0u;
    w->scratch_cqe.payload[1] = 0u;
    TEST_MUSTTAIL(cev_fast_ret_cqe(w, frame));
}

__attribute__((preserve_none))
static void fini_step_2_with_spawn(CevWorker *w, CevFrameHdr *frame) {
    fini_log_push(2);
    cev_os_offload_thunk(w, NULL, fini_spawned_cleanup_thunk, NULL);
    w->scratch_cqe.tag = 0u;
    w->scratch_cqe.payload[0] = 0u;
    w->scratch_cqe.payload[1] = 0u;
    TEST_MUSTTAIL(cev_fast_ret_cqe(w, frame));
}

__attribute__((preserve_none))
static void fini_step_3(CevWorker *w, CevFrameHdr *frame) {
    fini_log_push(3);
    w->scratch_cqe.tag = 0u;
    w->scratch_cqe.payload[0] = 0u;
    w->scratch_cqe.payload[1] = 0u;
    TEST_MUSTTAIL(cev_fast_ret_cqe(w, frame));
}

__attribute__((preserve_none))
static void fini_step_emerg_abort(CevWorker *w, CevFrameHdr *frame) {
    fini_log_push(99);
    cev_rt_request_emergency_shutdown(w->rt, 143);
    w->scratch_cqe.tag = 0u;
    w->scratch_cqe.payload[0] = 0u;
    w->scratch_cqe.payload[1] = 0u;
    TEST_MUSTTAIL(cev_fast_ret_cqe(w, frame));
}

static int case_pkg_fini_lifo_drain_and_emergency_skip(void) {
    CevRt rt;
    CevRtConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.num_workers = 2u;
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("pkg_fini_lifo: cev_rt_init failed");
    }

    /* Subtest A: LIFO order [3, 2, 20(spawned by 2), 1] with strict per-pkg drain. */
    atomic_store_explicit(&g_fini_len, 0, memory_order_seq_cst);
    CevPkgFiniNode n1 = { NULL, (void *)(uintptr_t)fini_step_1, sizeof(CevFrameHdr) };
    CevPkgFiniNode n2 = { NULL, (void *)(uintptr_t)fini_step_2_with_spawn, sizeof(CevFrameHdr) };
    CevPkgFiniNode n3 = { NULL, (void *)(uintptr_t)fini_step_3, sizeof(CevFrameHdr) };
    cev_rt_register_fini(&rt.workers[0], &n1);
    cev_rt_register_fini(&rt.workers[0], &n2);
    cev_rt_register_fini(&rt.workers[0], &n3);

    int rc = cev_rt_run_fini_stack(&rt);
    int len = atomic_load_explicit(&g_fini_len, memory_order_seq_cst);
    int a0 = atomic_load_explicit(&g_fini_log[0], memory_order_seq_cst);
    int a1 = atomic_load_explicit(&g_fini_log[1], memory_order_seq_cst);
    int a2 = atomic_load_explicit(&g_fini_log[2], memory_order_seq_cst);
    int a3 = atomic_load_explicit(&g_fini_log[3], memory_order_seq_cst);
    if (rc != CEV_RT_OK || len != 4 || a0 != 3 || a1 != 2 || a2 != 20 || a3 != 1) {
        fprintf(stderr, "pkg_fini_lifo: rc=%d len=%d log=[%d,%d,%d,%d]\n",
                rc, len, a0, a1, a2, a3);
        cev_rt_destroy(&rt);
        return 1;
    }

    /* Subtest B: emergency shutdown during fini skips all remaining lower-level hooks. */
    atomic_store_explicit(&g_fini_len, 0, memory_order_seq_cst);
    CevPkgFiniNode na = { NULL, (void *)(uintptr_t)fini_step_1, sizeof(CevFrameHdr) };
    CevPkgFiniNode nb = { NULL, (void *)(uintptr_t)fini_step_emerg_abort, sizeof(CevFrameHdr) };
    cev_rt_register_fini(&rt.workers[0], &na);
    cev_rt_register_fini(&rt.workers[0], &nb);
    rc = cev_rt_run_fini_stack(&rt);
    len = atomic_load_explicit(&g_fini_len, memory_order_seq_cst);
    int b0 = atomic_load_explicit(&g_fini_log[0], memory_order_seq_cst);
    int emerg = cev_rt_emergency_exit_code(&rt);
    cev_rt_destroy(&rt);
    if (rc != CEV_RT_OK || len != 1 || b0 != 99 || emerg != 143) {
        fprintf(stderr, "pkg_fini_emerg: rc=%d len=%d b0=%d emerg=%d\n", rc, len, b0, emerg);
        return 1;
    }

    printf("[PASS] pkg_fini_lifo_drain_and_emergency_skip (order=[3,2,20,1], emerg_skip=ok)\n");
    return 0;
}

typedef struct AllocRemoteCtx {
    void **ptrs;
    size_t count;
    uint64_t block_size;
} AllocRemoteCtx;

#if defined(_WIN32)
static DWORD WINAPI alloc_remote_free_proc(LPVOID arg) {
    AllocRemoteCtx *ctx = (AllocRemoteCtx *)arg;
    for (size_t i = 0u; i < ctx->count; ++i) {
        cev_mi_free(ctx->ptrs[i], ctx->block_size, 8u);
    }
    return 0u;
}

static DWORD WINAPI alloc_orphan_producer_proc(LPVOID arg) {
    AllocRemoteCtx *ctx = (AllocRemoteCtx *)arg;
    for (size_t i = 0u; i < ctx->count; ++i) {
        ctx->ptrs[i] = cev_mi_alloc(ctx->block_size, 8u);
        if (ctx->ptrs[i] == NULL) {
            return 1u;
        }
        ((uint8_t *)ctx->ptrs[i])[0] = (uint8_t)(i & 0xFFu);
    }
    return 0u;
}
#else
static void *alloc_remote_free_proc(void *arg) {
    AllocRemoteCtx *ctx = (AllocRemoteCtx *)arg;
    for (size_t i = 0u; i < ctx->count; ++i) {
        cev_mi_free(ctx->ptrs[i], ctx->block_size, 8u);
    }
    return NULL;
}

static void *alloc_orphan_producer_proc(void *arg) {
    AllocRemoteCtx *ctx = (AllocRemoteCtx *)arg;
    for (size_t i = 0u; i < ctx->count; ++i) {
        ctx->ptrs[i] = cev_mi_alloc(ctx->block_size, 8u);
        if (ctx->ptrs[i] == NULL) {
            return (void *)(uintptr_t)1u;
        }
        ((uint8_t *)ctx->ptrs[i])[0] = (uint8_t)(i & 0xFFu);
    }
    return NULL;
}
#endif

static int case_alloc_bounded_slowpath_and_orphan_reclaim(void) {
    /*
     * Subtest A: With 512 long-lived full pages in a single bin, 64 further slow-path
     * allocations must scan at most O(1) full pages per slow allocation (budget = 8),
     * not O(P^2).
     */
    const size_t base_pages = 512u;
    const size_t extra_pages = 64u;
    const size_t blocks_per_256_page = 255u;
    const size_t base_count = base_pages * blocks_per_256_page;
    const size_t extra_count = extra_pages * blocks_per_256_page;
    const size_t total_a = base_count + extra_count;

    void **ptrs_a = (void **)malloc(total_a * sizeof(void *));
    if (ptrs_a == NULL) {
        return fail_msg("alloc_bounded: malloc ptrs_a failed");
    }

    for (size_t i = 0u; i < base_count; ++i) {
        ptrs_a[i] = cev_mi_alloc(256u, 8u);
        if (ptrs_a[i] == NULL) {
            for (size_t j = 0u; j < i; ++j) cev_mi_free(ptrs_a[j], 256u, 8u);
            free(ptrs_a);
            return fail_msg("alloc_bounded: base alloc failed");
        }
    }

    CevAllocStats st0;
    CevAllocStats st1;
    cev_mi_get_stats(&st0);
    for (size_t i = base_count; i < total_a; ++i) {
        ptrs_a[i] = cev_mi_alloc(256u, 8u);
        if (ptrs_a[i] == NULL) {
            for (size_t j = 0u; j < i; ++j) cev_mi_free(ptrs_a[j], 256u, 8u);
            free(ptrs_a);
            return fail_msg("alloc_bounded: extra alloc failed");
        }
    }
    cev_mi_get_stats(&st1);

    uint64_t d_slow = st1.slow_allocs - st0.slow_allocs;
    uint64_t d_full = st1.full_pages_scanned - st0.full_pages_scanned;
    for (size_t i = 0u; i < total_a; ++i) {
        cev_mi_free(ptrs_a[i], 256u, 8u);
    }
    free(ptrs_a);

    if (d_slow < 50u || d_full > d_slow * 8u) {
        fprintf(stderr, "alloc_bounded subtest A failed: d_slow=%llu d_full=%llu\n",
                (unsigned long long)d_slow, (unsigned long long)d_full);
        return 1;
    }

    /*
     * Subtest B: Remote frees on full pages are discovered and revived via bounded rotation.
     */
    const size_t b_count = 32u * 63u; /* ~32 pages of 1024B blocks */
    void **ptrs_b = (void **)malloc(b_count * sizeof(void *));
    if (ptrs_b == NULL) {
        return fail_msg("alloc_bounded: malloc ptrs_b failed");
    }
    for (size_t i = 0u; i < b_count; ++i) {
        ptrs_b[i] = cev_mi_alloc(1024u, 8u);
        if (ptrs_b[i] == NULL) {
            for (size_t j = 0u; j < i; ++j) cev_mi_free(ptrs_b[j], 1024u, 8u);
            free(ptrs_b);
            return fail_msg("alloc_bounded: subtest B alloc failed");
        }
    }

    AllocRemoteCtx rctx = { ptrs_b, b_count / 2u, 1024u };
#if defined(_WIN32)
    HANDLE rt_h = CreateThread(NULL, 64u * 1024u, alloc_remote_free_proc, &rctx, 0, NULL);
    if (rt_h == NULL) {
        for (size_t i = 0u; i < b_count; ++i) cev_mi_free(ptrs_b[i], 1024u, 8u);
        free(ptrs_b);
        return fail_msg("alloc_bounded: CreateThread remote free failed");
    }
    WaitForSingleObject(rt_h, INFINITE);
    CloseHandle(rt_h);
#else
    pthread_t rth;
    if (pthread_create(&rth, NULL, alloc_remote_free_proc, &rctx) != 0) {
        for (size_t i = 0u; i < b_count; ++i) cev_mi_free(ptrs_b[i], 1024u, 8u);
        free(ptrs_b);
        return fail_msg("alloc_bounded: pthread_create remote free failed");
    }
    pthread_join(rth, NULL);
#endif

    for (size_t i = 0u; i < b_count / 2u; ++i) {
        ptrs_b[i] = cev_mi_alloc(1024u, 8u);
        if (ptrs_b[i] == NULL) {
            for (size_t j = 0u; j < i; ++j) cev_mi_free(ptrs_b[j], 1024u, 8u);
            for (size_t j = b_count / 2u; j < b_count; ++j) cev_mi_free(ptrs_b[j], 1024u, 8u);
            free(ptrs_b);
            return fail_msg("alloc_bounded: subtest B realloc failed");
        }
    }
    for (size_t i = 0u; i < b_count; ++i) {
        cev_mi_free(ptrs_b[i], 1024u, 8u);
    }
    free(ptrs_b);

    /*
     * Subtest C: Orphan-bin abandoned pages remotely freed are reclaimed incrementally
     * without allocating in that bin again and without unbounded global sweep.
     */
    const size_t c_count = 24u * 31u; /* ~24 pages of 2048B blocks */
    void **ptrs_c = (void **)calloc(c_count, sizeof(void *));
    if (ptrs_c == NULL) {
        return fail_msg("alloc_bounded: calloc ptrs_c failed");
    }
    AllocRemoteCtx octx = { ptrs_c, c_count, 2048u };
#if defined(_WIN32)
    HANDLE oh = CreateThread(NULL, 64u * 1024u, alloc_orphan_producer_proc, &octx, 0, NULL);
    if (oh == NULL) {
        free(ptrs_c);
        return fail_msg("alloc_bounded: CreateThread orphan producer failed");
    }
    WaitForSingleObject(oh, INFINITE);
    DWORD ocode = 1u;
    GetExitCodeThread(oh, &ocode);
    CloseHandle(oh);
    if (ocode != 0u) {
        free(ptrs_c);
        return fail_msg("alloc_bounded: orphan producer failed");
    }
#else
    pthread_t oth;
    if (pthread_create(&oth, NULL, alloc_orphan_producer_proc, &octx) != 0) {
        free(ptrs_c);
        return fail_msg("alloc_bounded: pthread_create orphan producer failed");
    }
    void *oret = NULL;
    pthread_join(oth, &oret);
    if (oret != NULL) {
        free(ptrs_c);
        return fail_msg("alloc_bounded: orphan producer failed");
    }
#endif

    CevAllocStats sc0;
    cev_mi_get_stats(&sc0);
    if (sc0.abandoned_pages_live < 20u) {
        fprintf(stderr, "alloc_bounded subtest C expected >=20 abandoned pages, got %u\n",
                sc0.abandoned_pages_live);
        for (size_t i = 0u; i < c_count; ++i) cev_mi_free(ptrs_c[i], 2048u, 8u);
        free(ptrs_c);
        return 1;
    }

    /* Remotely free all abandoned 2048B blocks from main thread. */
    for (size_t i = 0u; i < c_count; ++i) {
        cev_mi_free(ptrs_c[i], 2048u, 8u);
    }
    free(ptrs_c);

    /* Allocate only in a different bin (4096B) to drive incremental bounded sweeps. */
    const size_t d_count = 16u * 15u; /* ~16 slow allocs in 4096B bin */
    void **ptrs_d = (void **)malloc(d_count * sizeof(void *));
    if (ptrs_d == NULL) {
        return fail_msg("alloc_bounded: malloc ptrs_d failed");
    }
    for (size_t i = 0u; i < d_count; ++i) {
        ptrs_d[i] = cev_mi_alloc(4096u, 8u);
        if (ptrs_d[i] == NULL) {
            for (size_t j = 0u; j < i; ++j) cev_mi_free(ptrs_d[j], 4096u, 8u);
            free(ptrs_d);
            return fail_msg("alloc_bounded: subtest C 4096B alloc failed");
        }
    }
    for (size_t i = 0u; i < d_count; ++i) {
        cev_mi_free(ptrs_d[i], 4096u, 8u);
    }
    free(ptrs_d);

    CevAllocStats sc1;
    cev_mi_get_stats(&sc1);
    uint64_t d_reclaimed = sc1.abandoned_pages_reclaimed - sc0.abandoned_pages_reclaimed;
    uint64_t d_swept = sc1.sweep_pages_scanned - sc0.sweep_pages_scanned;
    cev_mi_thread_abandon_current();

    if (sc1.abandoned_pages_live != 0u || d_reclaimed < 20u || d_swept > 64u) {
        fprintf(stderr,
                "alloc_bounded subtest C failed: live=%u reclaimed=%llu swept=%llu\n",
                sc1.abandoned_pages_live,
                (unsigned long long)d_reclaimed,
                (unsigned long long)d_swept);
        return 1;
    }

    printf("[PASS] alloc_bounded_slowpath_and_orphan_reclaim "
           "(d_slow=%llu d_full=%llu reclaimed=%llu swept=%llu live=%u)\n",
           (unsigned long long)d_slow,
           (unsigned long long)d_full,
           (unsigned long long)d_reclaimed,
           (unsigned long long)d_swept,
           sc1.abandoned_pages_live);
    return 0;
}

/* User reentrant frame runtime primitives implemented in runtime/cev_rt.c (preserve_none). */
#if defined(__clang__)
#define TEST_PRESERVE_NONE __attribute__((preserve_none))
#define TEST_MUSTTAIL(call_expr)                           \
    do {                                                   \
        _Pragma("clang diagnostic push")                   \
        _Pragma("clang diagnostic ignored \"-Wpedantic\"") \
        __attribute__((musttail)) return call_expr;        \
        _Pragma("clang diagnostic pop")                    \
    } while (0)

extern TEST_PRESERVE_NONE void *cev_frame_alloc(CevWorker *w, uint64_t bytes);
extern TEST_PRESERVE_NONE void cev_frame_free(CevWorker *w, CevFrameHdr *frame);
extern TEST_PRESERVE_NONE void cev_worker_next(CevWorker *w, CevFrameHdr *unused);
extern TEST_PRESERVE_NONE void cev_frame_complete(CevWorker *w, CevFrameHdr *frame, uint32_t tag, uint64_t p0, uint64_t p1);
extern TEST_PRESERVE_NONE void cev_sq_submit_new(CevWorker *w, const CevSqe *sqe);
extern TEST_PRESERVE_NONE void cev_reentrant_launch(CevWorker *w, CevFrameHdr *frame);
extern TEST_PRESERVE_NONE void cev_reentrant_init_ready(CevWorker *w, CevFrameHdr *frame, uint32_t tag, uint64_t p0, uint64_t p1);
extern TEST_PRESERVE_NONE void cev_reentrant_init_fail(CevWorker *w, CevFrameHdr *frame, uint32_t tag, uint64_t p0, uint64_t p1);
extern TEST_PRESERVE_NONE void cev_reentrant_send(CevWorker *w, CevFrameHdr *caller, CevFrameHdr *target, CevUserMboxNode *node, uint64_t caller_slot, void *sret_ptr);
extern TEST_PRESERVE_NONE CevUserMboxNode *cev_reentrant_recv(CevWorker *w, CevFrameHdr *frame);
extern TEST_PRESERVE_NONE void cev_reentrant_reply(CevWorker *w, CevFrameHdr *frame, uint32_t tag, uint64_t p0, uint64_t p1);
extern TEST_PRESERVE_NONE void cev_reentrant_exit(CevWorker *w, CevFrameHdr *frame);
extern TEST_PRESERVE_NONE int32_t cev_reentrant_mbox_empty(CevFrameHdr *frame);

typedef struct TestUserActorFrame {
    CevFrameHdr hdr;
    CevUserReentrantHdr uh;
    uint64_t fail_init;
    uint64_t acc;
    uint64_t cur_cmd;
    uint64_t cur_val;
    uint64_t empty_seen;
} TestUserActorFrame;

static CevFrameHdr *g_test_user_actor = NULL;
static CevPkgFiniNode g_test_user_actor_fini;
static uint64_t g_test_user_final_acc = 0u;
static uint64_t g_test_user_final_emp = 0u;

static TEST_PRESERVE_NONE void test_user_actor_step(CevWorker *w, CevFrameHdr *base) {
    TestUserActorFrame *f = (TestUserActorFrame *)base;
    if (f->hdr.ip == 0u) {
        if (f->fail_init != 0u) {
            cev_reentrant_init_fail(w, base, 7u, 99u, 0u);
            TEST_MUSTTAIL(cev_worker_next(w, NULL));
        }
        f->acc = 0u;
        f->empty_seen = 0u;
        cev_reentrant_init_ready(w, base, 0u, (uint64_t)(uintptr_t)base, 0u);
        f->hdr.ip = 1u;
    }

    if (f->hdr.ip == 2u) {
        /* Resumed from outbound timer CQE (proves outbound CQE bypasses inbound mailbox!). */
        f->acc += f->cur_val;
        cev_reentrant_reply(w, base, 0u, f->acc, f->empty_seen);
        f->hdr.ip = 1u;
    }

    for (;;) {
        f->hdr.ip = 1u;
        CevUserMboxNode *node = cev_reentrant_recv(w, base);
        if (node == NULL) {
            TEST_MUSTTAIL(cev_worker_next(w, NULL));
        }
        uint64_t cmd = 0u;
        uint64_t val = 0u;
        memcpy(&cmd, (uint8_t *)node + 40u, sizeof(uint64_t));
        memcpy(&val, (uint8_t *)node + 48u, sizeof(uint64_t));
        cev_frame_free(w, (CevFrameHdr *)node);

        if (cmd == 1u) {
            /* Add immediately and reply. */
            f->acc += val;
            if (cev_reentrant_mbox_empty(base) != 0) {
                f->empty_seen += 1u;
            }
            cev_reentrant_reply(w, base, 0u, f->acc, f->empty_seen);
        } else if (cmd == 2u) {
            /* Outbound async timer inside reentrant step! */
            f->cur_cmd = cmd;
            f->cur_val = val;
            f->hdr.ip = 2u;
            cev_os_timer_arm(w, base, 2u);
            TEST_MUSTTAIL(cev_worker_next(w, NULL));
        } else if (cmd == 9u) {
            /* Quit: reply final accumulator and exit cleanly. */
            uint64_t final_acc = f->acc;
            uint64_t final_emp = f->empty_seen;
            cev_reentrant_reply(w, base, 0u, final_acc, final_emp);
            TEST_MUSTTAIL(cev_reentrant_exit(w, base));
        }
    }
}

typedef struct TestUserSenderFrame {
    CevFrameHdr hdr;
    uint64_t cmd;
    uint64_t val;
    uint64_t count;
    uint64_t idx;
} TestUserSenderFrame;

static TEST_PRESERVE_NONE void test_user_sender_step(CevWorker *w, CevFrameHdr *base) {
    TestUserSenderFrame *f = (TestUserSenderFrame *)base;
    if (f->hdr.ip == 0u) {
        f->idx = 0u;
    } else {
        f->idx += 1u;
    }
    if (f->idx < f->count) {
        CevUserMboxNode *node = (CevUserMboxNode *)cev_frame_alloc(w, 64u);
        memcpy((uint8_t *)node + 40u, &f->cmd, sizeof(uint64_t));
        memcpy((uint8_t *)node + 48u, &f->val, sizeof(uint64_t));
        f->hdr.ip = 1u;
        cev_reentrant_send(w, base, g_test_user_actor, node, 0u, NULL);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    cev_frame_complete(w, base, 0u, f->idx, 0u);
    TEST_MUSTTAIL(cev_worker_next(w, NULL));
}

static TEST_PRESERVE_NONE void test_user_actor_fini_step(CevWorker *w, CevFrameHdr *base) {
    if (base->ip == 0u) {
        /* Send one last add from fini() while service frame is still alive, then quit. */
        CevUserMboxNode *node = (CevUserMboxNode *)cev_frame_alloc(w, 64u);
        uint64_t cmd = 1u;
        uint64_t val = 1000u;
        memcpy((uint8_t *)node + 40u, &cmd, sizeof(uint64_t));
        memcpy((uint8_t *)node + 48u, &val, sizeof(uint64_t));
        base->ip = 1u;
        cev_reentrant_send(w, base, g_test_user_actor, node, 0u, NULL);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    if (base->ip == 1u) {
        CevUserMboxNode *node = (CevUserMboxNode *)cev_frame_alloc(w, 64u);
        uint64_t cmd = 9u;
        uint64_t val = 0u;
        memcpy((uint8_t *)node + 40u, &cmd, sizeof(uint64_t));
        memcpy((uint8_t *)node + 48u, &val, sizeof(uint64_t));
        base->ip = 2u;
        cev_reentrant_send(w, base, g_test_user_actor, node, 0u, NULL);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    g_test_user_actor = NULL;
    g_test_user_final_acc = base->inbox.payload[0];
    g_test_user_final_emp = base->inbox.payload[1];
    cev_frame_complete(w, base, 0u, base->inbox.payload[0], base->inbox.payload[1]);
    TEST_MUSTTAIL(cev_worker_next(w, NULL));
}

static TEST_PRESERVE_NONE void test_user_actor_driver_step(CevWorker *w, CevFrameHdr *base) {
    if (base->ip == 0u) {
        /* Subtest 1: failing init returns error cleanly and decrements reentrant_tasks. */
        TestUserActorFrame *bad = (TestUserActorFrame *)cev_frame_alloc(w, sizeof(TestUserActorFrame));
        bad->hdr.step_fn = (void *)(uintptr_t)test_user_actor_step;
        bad->hdr.parent = base;
        bad->hdr.parent_slot = 0u;
        bad->hdr.flags = 0u;
        bad->uh.cur_sret = NULL;
        bad->fail_init = 1u;
        base->ip = 1u;
        cev_reentrant_launch(w, &bad->hdr);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    if (base->ip == 1u) {
        if (base->inbox.tag != 7u || base->inbox.payload[0] != 99u) {
            cev_frame_complete(w, base, 1u, 1u, 0u);
            TEST_MUSTTAIL(cev_worker_next(w, NULL));
        }
        /* Subtest 2: launch persistent service actor and register fini() hook. */
        TestUserActorFrame *good = (TestUserActorFrame *)cev_frame_alloc(w, sizeof(TestUserActorFrame));
        good->hdr.step_fn = (void *)(uintptr_t)test_user_actor_step;
        good->hdr.parent = base;
        good->hdr.parent_slot = 0u;
        good->hdr.flags = 0u;
        good->uh.cur_sret = NULL;
        good->fail_init = 0u;
        base->ip = 2u;
        cev_reentrant_launch(w, &good->hdr);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    if (base->ip == 2u) {
        if (base->inbox.tag != 0u || base->inbox.payload[0] == 0u) {
            cev_frame_complete(w, base, 1u, 2u, 0u);
            TEST_MUSTTAIL(cev_worker_next(w, NULL));
        }
        g_test_user_actor = (CevFrameHdr *)(uintptr_t)base->inbox.payload[0];
        g_test_user_actor_fini.next = NULL;
        g_test_user_actor_fini.step_fn = (void *)(uintptr_t)test_user_actor_fini_step;
        g_test_user_actor_fini.frame_size = 128u;
        cev_rt_register_fini(w, &g_test_user_actor_fini);

        /* Spawn 4 concurrent senders (each sends 32 adds of 1 => +128) + 1 timer sender (+50)
         * + 10 fire-and-forget spawn sends (caller == NULL, +10 each => +100). */
        for (int i = 0; i < 4; ++i) {
            CevSqe sqe;
            memset(&sqe, 0, sizeof(sqe));
            sqe.opcode = (uint16_t)CEV_OP_CALL_FN;
            sqe.flags = (uint16_t)CEV_SQE_F_DETACHED;
            sqe.target = (uint64_t)(uintptr_t)test_user_sender_step;
            sqe.aux = sizeof(TestUserSenderFrame);
            sqe.args[0] = 1u;  /* cmd = add */
            sqe.args[1] = 1u;  /* val = 1 */
            sqe.args[2] = 32u; /* count = 32 */
            cev_sq_submit_new(w, &sqe);
        }
        {
            CevSqe sqe;
            memset(&sqe, 0, sizeof(sqe));
            sqe.opcode = (uint16_t)CEV_OP_CALL_FN;
            sqe.flags = (uint16_t)CEV_SQE_F_DETACHED;
            sqe.target = (uint64_t)(uintptr_t)test_user_sender_step;
            sqe.aux = sizeof(TestUserSenderFrame);
            sqe.args[0] = 2u;  /* cmd = timer add */
            sqe.args[1] = 50u; /* val = 50 */
            sqe.args[2] = 2u;  /* count = 2 => +100 */
            cev_sq_submit_new(w, &sqe);
        }
        for (int i = 0; i < 10; ++i) {
            CevUserMboxNode *node = (CevUserMboxNode *)cev_frame_alloc(w, 64u);
            uint64_t cmd = 1u;
            uint64_t val = 10u;
            memcpy((uint8_t *)node + 40u, &cmd, sizeof(uint64_t));
            memcpy((uint8_t *)node + 48u, &val, sizeof(uint64_t));
            cev_reentrant_send(w, NULL, g_test_user_actor, node, 0u, NULL);
        }
        /* Exit main while service actor remains alive (IDLE drops active_tasks to 0!). */
        cev_frame_complete(w, base, 0u, 1234u, 0u);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    cev_frame_complete(w, base, 1u, 999u, 0u);
    TEST_MUSTTAIL(cev_worker_next(w, NULL));
}

static int case_user_reentrant_frame_lifecycle_and_concurrency(void) {
    CevRt rt;
    CevRtConfig cfg = {4u, 256u, 512u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return fail_msg("user_reentrant: init failed");
    }
    g_test_user_actor = NULL;
    g_test_user_final_acc = 0u;
    g_test_user_final_emp = 0u;
    CevSqe root = make_call_sqe((uint64_t)(uintptr_t)test_user_actor_driver_step,
                                (uint16_t)CEV_SQE_F_ROOT, 0u, 0u, 0u, 0u, 0u);
    if (cev_rt_submit(&rt, &root) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("user_reentrant: submit failed");
    }
    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    if (cev_rt_run(&rt, &cqe) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("user_reentrant: phase 1 run failed");
    }
    if (cqe.tag != 0u || cqe.payload[0] != 1234u) {
        fprintf(stderr, "[FAIL] user_reentrant: phase 1 bad cqe tag=%u p0=%llu\n",
                cqe.tag, (unsigned long long)cqe.payload[0]);
        cev_rt_destroy(&rt);
        return 1;
    }
    /* Service actor MUST still be alive (reentrant_tasks == 1) while active_tasks == 0! */
    if (rt.reentrant_tasks != 1 || rt.active_tasks != 0) {
        fprintf(stderr, "[FAIL] user_reentrant: expected reentrant_tasks=1 active_tasks=0 before fini, got %lld / %lld\n",
                (long long)rt.reentrant_tasks, (long long)rt.active_tasks);
        cev_rt_destroy(&rt);
        return 1;
    }
    /* Phase 2: fini() adds +1000 and quits service actor. Total expected = 128 + 100 + 100 + 1000 = 1328. */
    if (cev_rt_run_fini_stack(&rt) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return fail_msg("user_reentrant: phase 2 fini failed");
    }
    if (rt.reentrant_tasks != 0 || rt.active_tasks != 0) {
        fprintf(stderr, "[FAIL] user_reentrant: expected 0/0 after fini, got %lld / %lld\n",
                (long long)rt.reentrant_tasks, (long long)rt.active_tasks);
        cev_rt_destroy(&rt);
        return 1;
    }
    CevRtStats st;
    cev_rt_get_stats(&rt, &st);
    cev_rt_destroy(&rt);

    if (g_test_user_final_acc != 1328u || g_test_user_final_emp == 0u) {
        fprintf(stderr, "[FAIL] user_reentrant: bad final acc=%llu empty_seen=%llu (want 1328, >0)\n",
                (unsigned long long)g_test_user_final_acc,
                (unsigned long long)g_test_user_final_emp);
        return 1;
    }
    if (st.frames_allocated != st.frames_freed) {
        fprintf(stderr, "[FAIL] user_reentrant: slab leak alloc=%llu free=%llu\n",
                (unsigned long long)st.frames_allocated,
                (unsigned long long)st.frames_freed);
        return 1;
    }
    printf("[PASS] user_reentrant_frame_lifecycle_and_concurrency (acc=%llu empty_seen=%llu frames=%llu)\n",
           (unsigned long long)g_test_user_final_acc,
           (unsigned long long)g_test_user_final_emp,
           (unsigned long long)st.frames_allocated);
    return 0;
}

static int case_concurrency_config_matrix_invariance(void) {
    /* Sweep (num_workers, sq_capacity, cq_capacity, timeslice_us) across extreme and default shapes. */
    const struct {
        uint32_t workers;
        uint32_t sq;
        uint32_t cq;
        uint32_t ts_us;
        const char *label;
    } matrix[] = {
        {1u, 16u, 32u, 1u, "1w_sq16_ts1us"},
        {2u, 32u, 64u, 1u, "2w_sq32_ts1us"},
        {4u, 64u, 128u, 200u, "4w_sq64_ts200us"},
        {0u, 256u, 512u, 50u, "auto_sq256_ts50us"},
    };

    for (size_t i = 0u; i < sizeof(matrix) / sizeof(matrix[0]); ++i) {
        CevRt rt;
        CevRtConfig cfg = {
            matrix[i].workers,
            matrix[i].sq,
            matrix[i].cq,
            matrix[i].ts_us,
            0u, 0u, 0u, 0u, 0u, 0u, 0u
        };
        if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
            fprintf(stderr, "[FAIL] config_matrix(%s): init failed\n", matrix[i].label);
            return 1;
        }
        g_test_user_actor = NULL;
        g_test_user_final_acc = 0u;
        g_test_user_final_emp = 0u;

        CevSqe root = make_call_sqe((uint64_t)(uintptr_t)test_user_actor_driver_step,
                                    (uint16_t)CEV_SQE_F_ROOT, 0u, 0u, 0u, 0u, 0u);
        if (cev_rt_submit(&rt, &root) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            fprintf(stderr, "[FAIL] config_matrix(%s): submit failed\n", matrix[i].label);
            return 1;
        }
        CevCqe cqe;
        memset(&cqe, 0, sizeof(cqe));
        if (cev_rt_run(&rt, &cqe) != CEV_RT_OK || cqe.tag != 0u || cqe.payload[0] != 1234u) {
            cev_rt_destroy(&rt);
            fprintf(stderr, "[FAIL] config_matrix(%s): run mismatch tag=%u p0=%llu\n",
                    matrix[i].label, cqe.tag, (unsigned long long)cqe.payload[0]);
            return 1;
        }
        if (cev_rt_run_fini_stack(&rt) != CEV_RT_OK) {
            cev_rt_destroy(&rt);
            fprintf(stderr, "[FAIL] config_matrix(%s): fini failed\n", matrix[i].label);
            return 1;
        }
        CevRtStats st;
        cev_rt_get_stats(&rt, &st);
        int64_t rem_active = rt.active_tasks;
        int64_t rem_reent = rt.reentrant_tasks;
        cev_rt_destroy(&rt);

        if (g_test_user_final_acc != 1328u || rem_active != 0 || rem_reent != 0 ||
            st.frames_allocated != st.frames_freed) {
            fprintf(stderr,
                    "[FAIL] config_matrix(%s): acc=%llu active=%lld reent=%lld alloc=%llu free=%llu\n",
                    matrix[i].label,
                    (unsigned long long)g_test_user_final_acc,
                    (long long)rem_active,
                    (long long)rem_reent,
                    (unsigned long long)st.frames_allocated,
                    (unsigned long long)st.frames_freed);
            return 1;
        }
    }
    printf("[PASS] concurrency_config_matrix_invariance (4 configs x acc=1328 leaks=0)\n");
    return 0;
}

extern TEST_PRESERVE_NONE void cev_deliver_cqe(CevWorker *w,
                                               CevFrameHdr *parent,
                                               uint32_t tag,
                                               uint16_t slot,
                                               uint64_t p0,
                                               uint64_t p1);
extern TEST_PRESERVE_NONE void *cev_await_all_alloc(CevWorker *w,
                                                    CevFrameHdr *parent,
                                                    uint64_t count,
                                                    void *results_ptr);
extern TEST_PRESERVE_NONE void cev_await_all_step(CevWorker *w, CevFrameHdr *frame);

static TEST_PRESERVE_NONE void trap_dummy_step(CevWorker *w, CevFrameHdr *frame) {
    (void)w;
    (void)frame;
}

static TEST_PRESERVE_NONE void trap_double_free_step(CevWorker *w, CevFrameHdr *frame) {
    (void)frame;
    CevFrameHdr *victim = (CevFrameHdr *)cev_frame_alloc(w, 64u);
    victim->step_fn = (void *)(uintptr_t)trap_dummy_step;
    cev_frame_free(w, victim);
    cev_frame_free(w, victim); /* Must trap under CEV_RT_DEBUG_CHECKS=1 */
    TEST_MUSTTAIL(cev_worker_next(w, NULL));
}

static TEST_PRESERVE_NONE void trap_late_cqe_step(CevWorker *w, CevFrameHdr *frame) {
    (void)frame;
    CevFrameHdr *victim = (CevFrameHdr *)cev_frame_alloc(w, 64u);
    victim->step_fn = (void *)(uintptr_t)trap_dummy_step;
    cev_frame_free(w, victim);
    /* Inject a late CQE targeting the already-freed frame (B-section ABA probe). */
    cev_deliver_cqe(w, victim, 0u, 0u, 42u, 0u);
    TEST_MUSTTAIL(cev_worker_next(w, NULL));
}

static TEST_PRESERVE_NONE void trap_dup_await_all_cqe_step(CevWorker *w, CevFrameHdr *frame) {
    CevFrameHdr *af = (CevFrameHdr *)cev_await_all_alloc(w, frame, 0u, NULL);
    /* Inject a duplicate CQE when remaining == 0 (post-completion duplicate settlement). */
    TEST_MUSTTAIL(cev_await_all_step(w, af));
}

static int run_trap_step_root(void *step_fn_ptr) {
    CevRt rt;
    CevRtConfig cfg = {1u, 64u, 128u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    if (cev_rt_init(&rt, &cfg) != CEV_RT_OK) {
        return 2;
    }
    CevSqe root = make_call_sqe((uint64_t)(uintptr_t)step_fn_ptr,
                                (uint16_t)CEV_SQE_F_ROOT, 0u, 0u, 0u, 0u, 0u);
    if (cev_rt_submit(&rt, &root) != CEV_RT_OK) {
        cev_rt_destroy(&rt);
        return 2;
    }
    CevCqe cqe;
    memset(&cqe, 0, sizeof(cqe));
    (void)cev_rt_run(&rt, &cqe);
    cev_rt_destroy(&rt);
    /* Reaching here means the expected trap did NOT fire. */
    return 0;
}

static int trap_case_double_free_frame(void) {
    return run_trap_step_root((void *)(uintptr_t)trap_double_free_step);
}

static int trap_case_late_cqe_to_freed_frame(void) {
    return run_trap_step_root((void *)(uintptr_t)trap_late_cqe_step);
}

static int trap_case_duplicate_cqe_to_completed_await_all(void) {
    return run_trap_step_root((void *)(uintptr_t)trap_dup_await_all_cqe_step);
}
#endif

typedef struct {
    const char *name;
    int (*fn)(void);
} RtTestCase;

typedef struct {
    const char *name;
    const char *expect_stderr;
    int (*fn)(void);
} RtTrapCase;

static const RtTrapCase k_rt_trap_cases[] = {
#if defined(__clang__)
    {"trap_double_free_frame", "double free of Cev frame", trap_case_double_free_frame},
    {"trap_late_cqe_to_freed_frame", "late or duplicate CQE delivered to freed frame", trap_case_late_cqe_to_freed_frame},
    {"trap_duplicate_cqe_to_completed_await_all", "duplicate CQE delivered to completed await combinator frame", trap_case_duplicate_cqe_to_completed_await_all},
#endif
};

static const RtTestCase k_rt_cases[] = {
    {"single_worker_fact", case_single_worker_fact},
    {"multi_worker_fact_and_spawns", case_multi_worker_fact_and_spawns},
    {"cqe32_dual_u64_and_error_tag", case_cqe32_dual_u64_and_error_tag},
    {"saturation_overflow_stress", case_saturation_overflow_stress},
    {"multi_instance_isolation", case_multi_instance_isolation},
    {"fast_path_scratch_fib", case_fast_path_scratch_fib},
    {"timeslice_preemption_fast_fib", case_timeslice_preemption_fast_fib},
    {"fast_yield_cooperative_loop", case_fast_yield_cooperative_loop},
    {"lazy_blocking_pool_sqe_and_thunk", case_lazy_blocking_pool_sqe_and_thunk},
    {"reentrant_mailbox_fanin_all", case_reentrant_mailbox_fanin_all},
    {"reentrant_any_early_return_and_loser_drain", case_reentrant_any_early_return_and_loser_drain},
    {"embedded_concurrent_and_signal_isolation", case_embedded_concurrent_and_signal_isolation},
    {"offload_suspend_affinity_and_1000_stress", case_offload_suspend_affinity_and_1000_stress},
    {"submit_rejects_resume_frm", case_submit_rejects_resume_frm},
    {"external_threads_alloc_abandon_stability", case_external_threads_alloc_abandon_stability},
    {"auto_cpu_workers_and_nested_blk_overflow", case_auto_cpu_workers_and_nested_blk_overflow},
    {"pkg_fini_lifo_drain_and_emergency_skip", case_pkg_fini_lifo_drain_and_emergency_skip},
    {"alloc_bounded_slowpath_and_orphan_reclaim", case_alloc_bounded_slowpath_and_orphan_reclaim},
#if defined(__clang__)
    {"user_reentrant_frame_lifecycle_and_concurrency", case_user_reentrant_frame_lifecycle_and_concurrency},
    {"concurrency_config_matrix_invariance", case_concurrency_config_matrix_invariance},
#endif
};

int main(int argc, char **argv) {
    const size_t ncases = sizeof(k_rt_cases) / sizeof(k_rt_cases[0]);
    const size_t ntraps = sizeof(k_rt_trap_cases) / sizeof(k_rt_trap_cases[0]);

    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
        for (size_t i = 0; i < ncases; ++i) {
            printf("%s\n", k_rt_cases[i].name);
        }
        return 0;
    }

    if (argc == 2 && strcmp(argv[1], "--list-traps") == 0) {
        for (size_t i = 0; i < ntraps; ++i) {
            printf("%s\t%s\n", k_rt_trap_cases[i].name, k_rt_trap_cases[i].expect_stderr);
        }
        return 0;
    }

    if (argc == 3 && strcmp(argv[1], "--case") == 0) {
        for (size_t i = 0; i < ncases; ++i) {
            if (strcmp(argv[2], k_rt_cases[i].name) == 0) {
                return k_rt_cases[i].fn() == 0 ? 0 : 1;
            }
        }
        fprintf(stderr, "unknown runtime test case: %s\n", argv[2]);
        return 2;
    }

    if (argc == 3 && strcmp(argv[1], "--trap-case") == 0) {
        for (size_t i = 0; i < ntraps; ++i) {
            if (strcmp(argv[2], k_rt_trap_cases[i].name) == 0) {
                return k_rt_trap_cases[i].fn();
            }
        }
        fprintf(stderr, "unknown runtime trap case: %s\n", argv[2]);
        return 2;
    }

    if (argc != 1) {
        fprintf(stderr, "Usage: %s [--list | --case <name> | --list-traps | --trap-case <name>]\n", argv[0]);
        return 2;
    }

    int fails = 0;
    for (size_t i = 0; i < ncases; ++i) {
        fails += k_rt_cases[i].fn();
    }

    if (fails != 0) {
        fprintf(stderr, "\nSummary: %d runtime test case(s) failed\n", fails);
        return 1;
    }
    printf("\nSummary: %zu/%zu runtime tests passed\n", ncases, ncases);
    return 0;
}
