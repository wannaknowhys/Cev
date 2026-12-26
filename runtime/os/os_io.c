/* Unified async IO submission dispatch and blocking thunk offload entry points. */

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
