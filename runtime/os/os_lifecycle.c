/* Runtime lifecycle: init, submit, run, package fini stack, stats, and destroy. */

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
            if (atomic_load_explicit((_Atomic int64_t *)&rt->reentrant_tasks, memory_order_seq_cst) != 0) {
                cev_rt_trap("leaked reentrant frame(s) after shutdown");
            }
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
    if (cev_rt_emergency_exit_code(rt) == 0 &&
        atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) == 0 &&
        atomic_load_explicit((_Atomic int64_t *)&rt->reentrant_tasks, memory_order_seq_cst) != 0) {
        cev_rt_trap("leaked reentrant frame(s) after shutdown");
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
