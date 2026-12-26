/* Windows native IOCP async IO backend. */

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
