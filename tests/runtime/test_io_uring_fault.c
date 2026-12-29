/*
 * Linux io_uring_enter syscall fault-injection regression test (P0-04).
 *
 * Compiled with -DCEV_TEST_FAULT_INJECT -DCEV_RT_DEBUG_CHECKS=1 against
 * runtime/cev_os.c, runtime/cev_alloc.c, and runtime/cev_rt.c.
 *
 * Verifies:
 *   1. Submit-side transient -EAGAIN / -EBUSY retries succeed cleanly.
 *   2. Submit-side non-retryable -ENOMEM rolls back sq_tail, delivers an error
 *      CQE (tag == ENOMEM), decrements active_tasks, and leaves the ring healthy
 *      for subsequent real operations.
 *   3. Poller-side non-retryable -EBADF on GETEVENTS triggers fail-fast trap.
 */

#if !defined(__linux__)
int main(void) {
    return 77;
}
#else

#define _GNU_SOURCE
#include "cev_rt.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef __NR_io_uring_enter
#define __NR_io_uring_enter 426
#endif

#define CEV_TEST_IORING_ENTER_GETEVENTS 1u

typedef int (*CevIoUringEnterHookFn)(int ring_fd,
                                     uint32_t to_submit,
                                     uint32_t min_complete,
                                     uint32_t flags);

extern void cev_test_set_io_uring_enter_hook(CevIoUringEnterHookFn fn);

#define TEST_PRESERVE_NONE __attribute__((preserve_none))
#define TEST_MUSTTAIL(call_expr)                                          \
    do {                                                                  \
        _Pragma("clang diagnostic push")                                  \
        _Pragma("clang diagnostic ignored \"-Wpedantic\"")                \
        __attribute__((musttail)) return call_expr;                       \
        _Pragma("clang diagnostic pop")                                   \
    } while (0)

extern TEST_PRESERVE_NONE void cev_worker_next(CevWorker *w, CevFrameHdr *unused);
extern TEST_PRESERVE_NONE void cev_frame_complete(CevWorker *w,
                                                  CevFrameHdr *frame,
                                                  uint32_t tag,
                                                  uint64_t p0,
                                                  uint64_t p1);

typedef struct IoOpArgs {
    uint64_t op;
    uint64_t fd;
    uint64_t buf_ptr;
    uint64_t len;
} IoOpArgs;

static TEST_PRESERVE_NONE void io_op_root_step(CevWorker *w, CevFrameHdr *frame) {
    if (frame->ip == 0u) {
        IoOpArgs args;
        memcpy(&args, (uint8_t *)frame + 64u, sizeof(args));
        frame->ip = 1u;
        cev_os_io_submit(w, frame, (uint32_t)args.op, (int64_t)args.fd,
                         (void *)(uintptr_t)args.buf_ptr, args.len, 0u);
        TEST_MUSTTAIL(cev_worker_next(w, NULL));
    }
    uint32_t tag = frame->inbox.tag;
    uint64_t p0 = frame->inbox.payload[0];
    cev_frame_complete(w, frame, tag, p0, 0u);
    TEST_MUSTTAIL(cev_worker_next(w, NULL));
}

static int real_uring_enter(int ring_fd, uint32_t to_submit, uint32_t min_complete, uint32_t flags) {
    long r;
    do {
        r = syscall(__NR_io_uring_enter, ring_fd, to_submit, min_complete, flags, NULL, (size_t)0);
    } while (r < 0 && errno == EINTR);
    return (r < 0) ? -errno : (int)r;
}

static _Atomic int g_retry_step = 0;

static int hook_submit_retry_eagain_ebusy(int ring_fd,
                                          uint32_t to_submit,
                                          uint32_t min_complete,
                                          uint32_t flags) {
    if ((flags & CEV_TEST_IORING_ENTER_GETEVENTS) == 0u && to_submit > 0u) {
        int step = atomic_fetch_add_explicit(&g_retry_step, 1, memory_order_acq_rel);
        if (step == 0) {
            return -EAGAIN;
        }
        if (step == 1) {
            return -EBUSY;
        }
    }
    return real_uring_enter(ring_fd, to_submit, min_complete, flags);
}

static _Atomic int g_enomem_armed = 0;

static int hook_submit_enomem_once(int ring_fd,
                                   uint32_t to_submit,
                                   uint32_t min_complete,
                                   uint32_t flags) {
    if ((flags & CEV_TEST_IORING_ENTER_GETEVENTS) == 0u && to_submit > 0u) {
        int expected = 1;
        if (atomic_compare_exchange_strong_explicit(&g_enomem_armed, &expected, 0,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            return -ENOMEM;
        }
    }
    return real_uring_enter(ring_fd, to_submit, min_complete, flags);
}

static _Atomic int g_poller_fail_armed = 0;

static int hook_poller_getevents_ebadf(int ring_fd,
                                       uint32_t to_submit,
                                       uint32_t min_complete,
                                       uint32_t flags) {
    if ((flags & CEV_TEST_IORING_ENTER_GETEVENTS) != 0u) {
        if (atomic_load_explicit(&g_poller_fail_armed, memory_order_acquire) != 0) {
            return -EBADF;
        }
    }
    return real_uring_enter(ring_fd, to_submit, min_complete, flags);
}

static int run_single_io_op(CevRt *rt, uint32_t op, int fd, void *buf, uint64_t len, CevCqe *out_cqe) {
    CevSqe sqe;
    memset(&sqe, 0, sizeof(sqe));
    sqe.opcode = (uint16_t)CEV_OP_CALL_FN;
    sqe.flags = (uint16_t)CEV_SQE_F_ROOT;
    sqe.target = (uint64_t)(uintptr_t)io_op_root_step;
    sqe.aux = 128u;
    sqe.args[0] = (uint64_t)op;
    sqe.args[1] = (uint64_t)(int64_t)fd;
    sqe.args[2] = (uint64_t)(uintptr_t)buf;
    sqe.args[3] = len;

    if (cev_rt_submit(rt, &sqe) != CEV_RT_OK) {
        return -1;
    }
    memset(out_cqe, 0, sizeof(*out_cqe));
    if (cev_rt_run(rt, out_cqe) != CEV_RT_OK) {
        return -1;
    }
    return 0;
}

static int init_uring_rt_or_skip(CevRt *rt) {
    CevRtConfig cfg = {2u, 64u, 128u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u};
    if (cev_rt_init(rt, &cfg) != CEV_RT_OK) {
        return -1;
    }
    CevRtStats st;
    cev_rt_get_stats(rt, &st);
    if (st.io_engine_active != (uint32_t)CEV_IO_ACTIVE_IO_URING) {
        cev_rt_destroy(rt);
        return 77;
    }
    return 0;
}

static int create_temp_fd(char *path_buf, size_t cap) {
    snprintf(path_buf, cap, "/tmp/cev_uring_fault_%ld.tmp", (long)getpid());
    int fd = open(path_buf, O_CREAT | O_RDWR | O_TRUNC, 0600);
    return fd;
}

static int case_io_uring_submit_retry_eagain_ebusy(void) {
    CevRt rt;
    int irc = init_uring_rt_or_skip(&rt);
    if (irc != 0) {
        return irc;
    }

    char path[128];
    int fd = create_temp_fd(path, sizeof(path));
    if (fd < 0) {
        cev_rt_destroy(&rt);
        return 1;
    }

    /* Warmup op so poller thread and wake eventfd are armed before injecting faults. */
    char wbuf[16] = "hello_uring_ok!";
    CevCqe cqe;
    if (run_single_io_op(&rt, (uint32_t)CEV_IO_OP_WRITE_AT, fd, wbuf, 15u, &cqe) != 0 ||
        cqe.tag != 0u || cqe.payload[0] != 15u) {
        fprintf(stderr, "[FAIL] uring_retry: warmup write failed tag=%u p0=%llu\n",
                cqe.tag, (unsigned long long)cqe.payload[0]);
        close(fd);
        unlink(path);
        cev_rt_destroy(&rt);
        return 1;
    }

    atomic_store_explicit(&g_retry_step, 0, memory_order_release);
    cev_test_set_io_uring_enter_hook(hook_submit_retry_eagain_ebusy);

    char rbuf[16];
    memset(rbuf, 0, sizeof(rbuf));
    int rrc = run_single_io_op(&rt, (uint32_t)CEV_IO_OP_READ_AT, fd, rbuf, 15u, &cqe);
    cev_test_set_io_uring_enter_hook(NULL);

    int retries = atomic_load_explicit(&g_retry_step, memory_order_acquire);
    int64_t active = rt.active_tasks;
    close(fd);
    unlink(path);
    cev_rt_destroy(&rt);

    if (rrc != 0 || cqe.tag != 0u || cqe.payload[0] != 15u ||
        memcmp(rbuf, "hello_uring_ok!", 15u) != 0 || retries < 3 || active != 0) {
        fprintf(stderr, "[FAIL] uring_retry: rrc=%d tag=%u p0=%llu retries=%d active=%lld buf='%.15s'\n",
                rrc, cqe.tag, (unsigned long long)cqe.payload[0], retries, (long long)active, rbuf);
        return 1;
    }
    printf("[PASS] io_uring_submit_retry_eagain_ebusy (enter_calls=%d active=0)\n", retries);
    return 0;
}

static int case_io_uring_submit_enomem_rollback_and_recover(void) {
    CevRt rt;
    int irc = init_uring_rt_or_skip(&rt);
    if (irc != 0) {
        return irc;
    }

    char path[128];
    int fd = create_temp_fd(path, sizeof(path));
    if (fd < 0) {
        cev_rt_destroy(&rt);
        return 1;
    }

    /* Warmup write so poller and wake eventfd are armed. */
    char wbuf[16] = "rollback_clean!";
    CevCqe cqe;
    if (run_single_io_op(&rt, (uint32_t)CEV_IO_OP_WRITE_AT, fd, wbuf, 15u, &cqe) != 0 ||
        cqe.tag != 0u || cqe.payload[0] != 15u) {
        close(fd);
        unlink(path);
        cev_rt_destroy(&rt);
        return 1;
    }

    /* Inject non-retryable -ENOMEM on next submit enter -> must roll back sq_tail & emit error CQE. */
    atomic_store_explicit(&g_enomem_armed, 1, memory_order_release);
    cev_test_set_io_uring_enter_hook(hook_submit_enomem_once);

    char rbuf[16];
    memset(rbuf, 0, sizeof(rbuf));
    int frc = run_single_io_op(&rt, (uint32_t)CEV_IO_OP_READ_AT, fd, rbuf, 15u, &cqe);
    cev_test_set_io_uring_enter_hook(NULL);

    if (frc != 0 || cqe.tag != (uint32_t)ENOMEM || rt.active_tasks != 0) {
        fprintf(stderr, "[FAIL] uring_enomem: expected tag=%d active=0, got frc=%d tag=%u active=%lld\n",
                ENOMEM, frc, cqe.tag, (long long)rt.active_tasks);
        close(fd);
        unlink(path);
        cev_rt_destroy(&rt);
        return 1;
    }

    /* Follow-up real read on the SAME CevRt must succeed cleanly (sq_tail rollback kept ring intact). */
    memset(rbuf, 0, sizeof(rbuf));
    int rrc = run_single_io_op(&rt, (uint32_t)CEV_IO_OP_READ_AT, fd, rbuf, 15u, &cqe);
    int64_t active = rt.active_tasks;
    close(fd);
    unlink(path);
    cev_rt_destroy(&rt);

    if (rrc != 0 || cqe.tag != 0u || cqe.payload[0] != 15u ||
        memcmp(rbuf, "rollback_clean!", 15u) != 0 || active != 0) {
        fprintf(stderr, "[FAIL] uring_enomem_recover: rrc=%d tag=%u p0=%llu active=%lld buf='%.15s'\n",
                rrc, cqe.tag, (unsigned long long)cqe.payload[0], (long long)active, rbuf);
        return 1;
    }
    printf("[PASS] io_uring_submit_enomem_rollback_and_recover (err_tag=%d recover=ok active=0)\n", ENOMEM);
    return 0;
}

static int trap_case_poller_getevents_ebadf(void) {
    CevRt rt;
    int irc = init_uring_rt_or_skip(&rt);
    if (irc != 0) {
        return irc;
    }

    char path[128];
    int fd = create_temp_fd(path, sizeof(path));
    if (fd < 0) {
        cev_rt_destroy(&rt);
        return 2;
    }

    /* Arm hook before poller enters its next GETEVENTS wait. */
    atomic_store_explicit(&g_poller_fail_armed, 1, memory_order_release);
    cev_test_set_io_uring_enter_hook(hook_poller_getevents_ebadf);

    char wbuf[8] = "trap_ok";
    CevCqe cqe;
    (void)run_single_io_op(&rt, (uint32_t)CEV_IO_OP_WRITE_AT, fd, wbuf, 7u, &cqe);

    /* Keep process alive briefly if poller is still about to enter GETEVENTS. */
    {
        struct timespec ts = {0, 200000000L};
        nanosleep(&ts, NULL);
    }
    cev_test_set_io_uring_enter_hook(NULL);
    close(fd);
    unlink(path);
    cev_rt_destroy(&rt);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
        printf("io_uring_submit_retry_eagain_ebusy\n");
        printf("io_uring_submit_enomem_rollback_and_recover\n");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--list-traps") == 0) {
        printf("trap_io_uring_poller_getevents_ebadf\tio_uring_enter(GETEVENTS) failed unrecoverably\n");
        return 0;
    }
    if (argc == 3 && strcmp(argv[1], "--case") == 0) {
        if (strcmp(argv[2], "io_uring_submit_retry_eagain_ebusy") == 0) {
            return case_io_uring_submit_retry_eagain_ebusy();
        }
        if (strcmp(argv[2], "io_uring_submit_enomem_rollback_and_recover") == 0) {
            return case_io_uring_submit_enomem_rollback_and_recover();
        }
        fprintf(stderr, "unknown io_uring fault case: %s\n", argv[2]);
        return 2;
    }
    if (argc == 3 && strcmp(argv[1], "--trap-case") == 0) {
        if (strcmp(argv[2], "trap_io_uring_poller_getevents_ebadf") == 0) {
            return trap_case_poller_getevents_ebadf();
        }
        fprintf(stderr, "unknown io_uring trap case: %s\n", argv[2]);
        return 2;
    }
    fprintf(stderr, "Usage: %s [--list | --case <name> | --list-traps | --trap-case <name>]\n", argv[0]);
    return 2;
}
#endif
