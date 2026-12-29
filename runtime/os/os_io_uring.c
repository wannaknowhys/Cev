/* Linux raw-syscall io_uring async IO backend (zero liburing dependency). */

#if defined(__linux__)
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define CEV_TSAN_ENABLED 1
#endif
#endif
#if !defined(CEV_TSAN_ENABLED) && defined(__SANITIZE_THREAD__)
#define CEV_TSAN_ENABLED 1
#endif

#ifdef CEV_TEST_FAULT_INJECT
typedef int (*CevIoUringEnterHookFn)(int ring_fd,
                                     uint32_t to_submit,
                                     uint32_t min_complete,
                                     uint32_t flags);
static _Atomic(uintptr_t) g_cev_test_uring_enter_hook = 0u;

void cev_test_set_io_uring_enter_hook(CevIoUringEnterHookFn fn) {
    atomic_store_explicit(&g_cev_test_uring_enter_hook, (uintptr_t)fn, memory_order_release);
}
#endif

static int cev_io_uring_enter_raw(int ring_fd,
                                  uint32_t to_submit,
                                  uint32_t min_complete,
                                  uint32_t flags) {
#ifdef CEV_TEST_FAULT_INJECT
    uintptr_t hp = atomic_load_explicit(&g_cev_test_uring_enter_hook, memory_order_acquire);
    if (hp != 0u) {
        CevIoUringEnterHookFn hook;
        memcpy(&hook, &hp, sizeof(hook));
        return hook(ring_fd, to_submit, min_complete, flags);
    }
#endif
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

#ifdef CEV_TSAN_ENABLED
        if (head != tail) {
            /* TSan cannot observe happens-before across the Linux kernel io_uring
             * mmap ring (sq_tail -> kernel -> cq_tail). Pair with the seq_cst
             * active_tasks fetch_add executed in cev_io_uring_submit before SQE publish. */
            (void)atomic_load_explicit((_Atomic int64_t *)&rt->active_tasks, memory_order_acquire);
        }
#endif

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

static void cev_io_uring_submit(CevWorker *w,
                                void *frame,
                                uint32_t op,
                                int64_t handle,
                                void *buf,
                                uint64_t len,
                                uint64_t offset) {
    CevRt *rt = w->rt;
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
        cev_rt_dedicated_complete_thunk(w, frame, EINVAL, (uint64_t)(-(int64_t)EINVAL), 0u);
        return;
    }
    sqe.fd = (int32_t)handle;
    sqe.off = offset;
    sqe.addr = (uint64_t)(uintptr_t)buf;
    sqe.len = (uint32_t)((len > 0x7ffff000ULL) ? 0x7ffff000ULL : len);
    sqe.user_data = (uint64_t)(uintptr_t)frame;
    int submit_rc = cev_io_uring_push_sqe_locked(os, &sqe);
    cev_mutex_unlock(&os->uring_sq_lock);
    if (submit_rc < 0) {
        int32_t err = -submit_rc;
        cev_rt_dedicated_complete_thunk(w, frame, err, (uint64_t)(-(int64_t)err), 0u);
    }
}
#endif
