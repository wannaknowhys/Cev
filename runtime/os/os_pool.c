/* Lazy dedicated blocking offload thread pool and async timer min-heap worker. */

static void cev_blk_unlink_slot_locked(CevOsState *os, CevBlkSlot *slot) {
    if (slot->prev != NULL) {
        slot->prev->next = slot->next;
    } else if (os->blk_slots_head == slot) {
        os->blk_slots_head = slot->next;
    }
    if (slot->next != NULL) {
        slot->next->prev = slot->prev;
    } else if (os->blk_slots_tail == slot) {
        os->blk_slots_tail = slot->prev;
    }
    slot->prev = NULL;
    slot->next = NULL;
#if CEV_RT_STATS
    CevWorker *bw = &slot->worker;
    os->blk_retired_frames_allocated += CEV_STAT_READ_LOCAL(bw->frames_allocated);
    os->blk_retired_frames_freed += CEV_STAT_READ_LOCAL(bw->frames_freed);
    os->blk_retired_steps_executed += CEV_STAT_READ_LOCAL(bw->steps_executed);
    os->blk_retired_sqes_pushed += CEV_STAT_READ_LOCAL(bw->sqes_pushed);
    os->blk_retired_cqes_pushed += CEV_STAT_READ_LOCAL(bw->cqes_pushed);
    os->blk_retired_fast_calls += CEV_STAT_READ_LOCAL(bw->fast_calls);
    os->blk_retired_fast_returns += CEV_STAT_READ_LOCAL(bw->fast_returns);
    os->blk_retired_fast_yields += CEV_STAT_READ_LOCAL(bw->fast_yields);
#endif
}

static void cev_blk_worker_loop(CevBlkSlot *slot) {
    CevWorker *w_ded = &slot->worker;
    CevRt *rt = w_ded->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_tls_set_worker(w_ded);

    int self_reclaimed = 0;
    for (;;) {
        cev_mutex_lock(&os->blk_lock);
        uint64_t idle_start = 0u;
        uint64_t timeout_ticks = cev_os_ms_to_ticks(os->blk_idle_timeout_ms);
        while (os->blk_head == NULL && os->blk_shutdown == 0) {
            if (os->blk_live > os->blk_soft_cap && os->blk_idle_timeout_ms > 0u) {
                uint64_t now = cev_os_now_ticks();
                if (idle_start == 0u) {
                    idle_start = now;
                }
                uint64_t elapsed = (now >= idle_start) ? (now - idle_start) : 0u;
                if (elapsed >= timeout_ticks) {
                    self_reclaimed = 1;
                    break;
                }
                uint64_t rem_ticks = timeout_ticks - elapsed;
                uint64_t rem_ms = rem_ticks / 1000000ULL;
                if (rem_ms == 0u) {
                    rem_ms = 1u;
                }
                uint32_t wait_ms = (rem_ms > 0x7fffffffULL) ? 0x7fffffffu : (uint32_t)rem_ms;
                os->blk_idle += 1u;
                cev_cond_timedwait_ms(&os->blk_cv, &os->blk_lock, wait_ms);
                os->blk_idle -= 1u;
            } else {
                idle_start = 0u;
                os->blk_idle += 1u;
                cev_cond_wait(&os->blk_cv, &os->blk_lock);
                os->blk_idle -= 1u;
            }
        }
        if (self_reclaimed != 0) {
            /* Reclaim temporary overflow thread above soft_cap cleanly. */
            cev_blk_unlink_slot_locked(os, slot);
#if defined(_WIN32)
            HANDLE h = slot->thread;
            slot->thread = NULL;
#endif
            cev_mutex_unlock(&os->blk_lock);
#if defined(_WIN32)
            if (h != NULL) {
                CloseHandle(h);
            }
#else
            pthread_detach(pthread_self());
#endif
            cev_cond_destroy(&slot->mbox_cv);
            cev_mutex_destroy(&slot->mbox_lock);
            cev_tls_set_worker(NULL);
            cev_aligned_free(slot);
            cev_mi_thread_abandon_current();
            cev_mutex_lock(&os->blk_lock);
            if (os->blk_live > 0u) {
                os->blk_live -= 1u;
            }
            if (os->blk_live == 0u) {
                cev_cond_broadcast(&os->blk_done_cv);
            }
            cev_mutex_unlock(&os->blk_lock);
            return;
        }
        if (os->blk_shutdown != 0) {
            cev_mutex_unlock(&os->blk_lock);
            break;
        }
        CevBlkJob *job = os->blk_head;
        os->blk_head = job->next;
        if (os->blk_head == NULL) {
            os->blk_tail = NULL;
        }
        if (os->blk_queued > 0u) {
            os->blk_queued -= 1u;
        }
#if CEV_RT_STATS
        os->offload_jobs_executed += 1u;
#endif
        cev_mutex_unlock(&os->blk_lock);

        if (job->kind == CEV_BLK_SQE) {
            cev_rt_dedicated_run_sqe(w_ded, &job->sqe);
        } else if (job->kind == CEV_BLK_IO) {
            CevCqe cqe;
            cev_os_io_exec_sync(&job->io_req, &cqe);
#if CEV_RT_STATS
            cev_mutex_lock(&os->aux_lock);
            os->io_offload_ops += 1u;
            cev_mutex_unlock(&os->aux_lock);
#endif
            cev_rt_dedicated_complete_thunk(
                w_ded, job->caller_frame, (int32_t)cqe.tag, cqe.payload[0], cqe.payload[1]);
        } else {
            CevCqe cqe;
            memset(&cqe, 0, sizeof(cqe));
            job->thunk(w_ded, job->args_ptr, &cqe);
            cev_rt_dedicated_complete_thunk(
                w_ded, job->caller_frame, (int32_t)cqe.tag, cqe.payload[0], cqe.payload[1]);
        }
        cev_heap_free(job);
    }
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    cev_mutex_lock(&os->blk_lock);
    if (os->blk_live > 0u) {
        os->blk_live -= 1u;
    }
    if (os->blk_live == 0u) {
        cev_cond_broadcast(&os->blk_done_cv);
    }
    cev_mutex_unlock(&os->blk_lock);
}

#if defined(_WIN32)
static DWORD WINAPI cev_blk_thread_proc(LPVOID arg) {
    cev_blk_worker_loop((CevBlkSlot *)arg);
    return 0u;
}
#else
static void *cev_blk_thread_proc(void *arg) {
    cev_blk_worker_loop((CevBlkSlot *)arg);
    return NULL;
}
#endif

/* Caller MUST hold os->blk_lock. Returns 1 on success, 0 on OOM/thread failure. */
static int cev_blk_spawn_thread_locked(CevRt *rt, CevOsState *os) {
    CevBlkSlot *slot = (CevBlkSlot *)cev_aligned_alloc(64u, sizeof(CevBlkSlot));
    if (slot == NULL) {
        return 0;
    }
    memset(slot, 0, sizeof(*slot));
    slot->worker.rt = rt;
    uint32_t wid = os->blk_next_worker_id;
    if (wid < rt->num_workers || wid >= UINT32_MAX - 2u) {
        wid = rt->num_workers;
    }
    os->blk_next_worker_id = (wid + 1u < UINT32_MAX - 2u) ? (wid + 1u) : rt->num_workers;
    slot->worker.worker_id = wid;
    slot->worker.cq_budget_rem = CEV_CQ_BUDGET_DEFAULT;
    slot->worker.slice_budget = 0x7fffffff;
    slot->worker.is_dedicated = 1u;

    cev_mutex_init(&slot->mbox_lock);
    cev_cond_init(&slot->mbox_cv);
    atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_relaxed);
    slot->mbox_has_cqe = 0;

    /* Link before spawn so the new thread is visible immediately under blk_lock. */
    slot->prev = os->blk_slots_tail;
    slot->next = NULL;
    if (os->blk_slots_tail != NULL) {
        os->blk_slots_tail->next = slot;
    } else {
        os->blk_slots_head = slot;
    }
    os->blk_slots_tail = slot;
    os->blk_live += 1u;
    os->blk_total_spawned += 1u;

    if (cev_thread_spawn(&slot->thread, cev_blk_thread_proc, slot, os->blocking_stack_size)) {
        return 1;
    }

    /* Roll back on thread creation failure. */
    if (slot->prev != NULL) {
        slot->prev->next = NULL;
    } else {
        os->blk_slots_head = NULL;
    }
    os->blk_slots_tail = slot->prev;
    os->blk_live -= 1u;
    os->blk_total_spawned -= 1u;
    cev_cond_destroy(&slot->mbox_cv);
    cev_mutex_destroy(&slot->mbox_lock);
    cev_aligned_free(slot);
    return 0;
}

/* Caller MUST hold os->blk_lock. Breaks nested ded_wait starvation rings or traps on hard_cap. */
static void cev_blk_maybe_spawn_overflow_locked(CevRt *rt, CevOsState *os) {
    if (os->blk_shutdown != 0 || os->blk_queued == 0u || os->blk_idle > 0u) {
        return;
    }
    uint32_t running = (os->blk_live > os->blk_idle + os->blk_waiting)
                           ? (os->blk_live - os->blk_idle - os->blk_waiting)
                           : 0u;
    if (running > 0u || os->blk_waiting == 0u) {
        return;
    }
    if (os->blk_live < os->blk_hard_cap) {
        if (cev_blk_spawn_thread_locked(rt, os)) {
            return;
        }
        cev_mutex_unlock(&os->blk_lock);
        cev_rt_trap("failed to spawn overflow blocking thread to break deadlock");
    }
    cev_mutex_unlock(&os->blk_lock);
    cev_rt_trap("blocking pool deadlock: all dedicated threads waiting while blocking queue is non-empty");
}

static void cev_blk_enqueue_job(CevRt *rt, CevBlkJob *job) {
    CevOsState *os = (CevOsState *)rt->os_state;
    atomic_fetch_add_explicit((_Atomic int64_t *)&rt->active_tasks, 1, memory_order_seq_cst);

    cev_mutex_lock(&os->blk_lock);
    job->next = NULL;
    if (os->blk_tail != NULL) {
        os->blk_tail->next = job;
        os->blk_tail = job;
    } else {
        os->blk_head = job;
        os->blk_tail = job;
    }
    os->blk_queued += 1u;

    if (os->blk_queued <= os->blk_idle) {
        cev_cond_signal(&os->blk_cv);
        cev_mutex_unlock(&os->blk_lock);
        return;
    }
    if (os->blk_idle > 0u) {
        cev_cond_signal(&os->blk_cv);
    }

    if (os->blk_live < os->blk_soft_cap) {
        int was_zero = (os->blk_live == 0u);
        if (!cev_blk_spawn_thread_locked(rt, os) && was_zero) {
            cev_mutex_unlock(&os->blk_lock);
            cev_rt_trap("failed to spawn dedicated blocking pool thread");
        }
        cev_mutex_unlock(&os->blk_lock);
        return;
    }

    cev_blk_maybe_spawn_overflow_locked(rt, os);
    cev_mutex_unlock(&os->blk_lock);
}

static void cev_timer_heap_push(CevOsState *os, uint64_t deadline, void *frame) {
    if (os->timer_count == os->timer_cap) {
        size_t new_cap = (os->timer_cap == 0u) ? 64u : (os->timer_cap * 2u);
        CevTimerEntry *nh = (CevTimerEntry *)cev_heap_alloc(new_cap * sizeof(CevTimerEntry));
        if (nh == NULL) {
            cev_rt_trap("out of memory growing timer heap");
        }
        if (os->timer_count > 0u) {
            memcpy(nh, os->timer_heap, os->timer_count * sizeof(CevTimerEntry));
        }
        cev_heap_free(os->timer_heap);
        os->timer_heap = nh;
        os->timer_cap = new_cap;
    }
    size_t idx = os->timer_count++;
    os->timer_heap[idx].deadline_ticks = deadline;
    os->timer_heap[idx].frame = frame;
    while (idx > 0u) {
        size_t parent = (idx - 1u) / 2u;
        if (os->timer_heap[parent].deadline_ticks <= os->timer_heap[idx].deadline_ticks) {
            break;
        }
        CevTimerEntry tmp = os->timer_heap[parent];
        os->timer_heap[parent] = os->timer_heap[idx];
        os->timer_heap[idx] = tmp;
        idx = parent;
    }
}

static void *cev_timer_heap_pop(CevOsState *os) {
    void *frame = os->timer_heap[0].frame;
    os->timer_count -= 1u;
    if (os->timer_count > 0u) {
        os->timer_heap[0] = os->timer_heap[os->timer_count];
        size_t idx = 0u;
        for (;;) {
            size_t left = idx * 2u + 1u;
            size_t right = left + 1u;
            size_t smallest = idx;
            if (left < os->timer_count &&
                os->timer_heap[left].deadline_ticks < os->timer_heap[smallest].deadline_ticks) {
                smallest = left;
            }
            if (right < os->timer_count &&
                os->timer_heap[right].deadline_ticks < os->timer_heap[smallest].deadline_ticks) {
                smallest = right;
            }
            if (smallest == idx) {
                break;
            }
            CevTimerEntry tmp = os->timer_heap[idx];
            os->timer_heap[idx] = os->timer_heap[smallest];
            os->timer_heap[smallest] = tmp;
            idx = smallest;
        }
    }
    return frame;
}

static void cev_timer_worker_loop(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    for (;;) {
        cev_mutex_lock(&os->timer_lock);
        while (os->timer_count == 0u && os->timer_shutdown == 0) {
            cev_cond_wait(&os->timer_cv, &os->timer_lock);
        }
        if (os->timer_shutdown != 0) {
            cev_mutex_unlock(&os->timer_lock);
            break;
        }
        uint64_t now = cev_os_now_ticks();
        if (os->timer_heap[0].deadline_ticks <= now) {
            void *frame = cev_timer_heap_pop(os);
            CevWorker *tw = os->timer_worker;
            cev_mutex_unlock(&os->timer_lock);
            cev_rt_timer_fire(tw, frame);
            continue;
        }
        uint32_t wait_ms = cev_os_ticks_to_ms_ceil(os->timer_heap[0].deadline_ticks - now);
        cev_cond_timedwait_ms(&os->timer_cv, &os->timer_lock, wait_ms);
        cev_mutex_unlock(&os->timer_lock);
    }
}

#if defined(_WIN32)
static DWORD WINAPI cev_timer_thread_proc(LPVOID arg) {
    cev_timer_worker_loop((CevRt *)arg);
    return 0u;
}
#else
static void *cev_timer_thread_proc(void *arg) {
    cev_timer_worker_loop((CevRt *)arg);
    return NULL;
}
#endif

void cev_os_timer_arm(CevWorker *w, void *frame, uint64_t ms) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL || frame == NULL) {
        cev_rt_trap("invalid timer arm context");
    }
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;
    if (w->is_dedicated != 0u) {
        cev_os_ded_arm(w, frame);
    }
    uint64_t now = cev_os_now_ticks();
    uint64_t delta = cev_os_ms_to_ticks(ms);
    uint64_t deadline = (delta > UINT64_MAX - now) ? UINT64_MAX : (now + delta);

    cev_mutex_lock(&os->timer_lock);
    if (os->timer_started == 0) {
        CevWorker *tw = (CevWorker *)cev_aligned_alloc(64u, sizeof(CevWorker));
        if (tw == NULL) {
            cev_mutex_unlock(&os->timer_lock);
            cev_rt_trap("out of memory allocating timer worker");
        }
        memset(tw, 0, sizeof(*tw));
        tw->rt = rt;
        tw->worker_id = UINT32_MAX - 1u;
        tw->is_dedicated = 1u;
        os->timer_worker = tw;
        if (!cev_thread_spawn(&os->timer_thread, cev_timer_thread_proc, rt, os->worker_stack_size)) {
            cev_aligned_free(tw);
            os->timer_worker = NULL;
            cev_mutex_unlock(&os->timer_lock);
            cev_rt_trap("failed to spawn async timer thread");
        }
        os->timer_started = 1;
    }
    int was_empty = (os->timer_count == 0u);
    uint64_t prev_earliest = was_empty ? 0u : os->timer_heap[0].deadline_ticks;
    cev_timer_heap_push(os, deadline, frame);
    if (was_empty || deadline < prev_earliest) {
        cev_cond_signal(&os->timer_cv);
    }
    cev_mutex_unlock(&os->timer_lock);
}

void cev_os_offload_sqe(CevWorker *w) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL) {
        cev_rt_trap("invalid offload SQE context");
    }
    CevBlkJob *job = (CevBlkJob *)cev_heap_calloc(1u, sizeof(CevBlkJob));
    if (job == NULL) {
        cev_rt_trap("out of memory allocating offload SQE job");
    }
    job->kind = CEV_BLK_SQE;
    job->sqe = w->scratch_sqe;
    CEV_STAT_INC_LOCAL(w->sqes_pushed);
    cev_blk_enqueue_job(w->rt, job);
}
