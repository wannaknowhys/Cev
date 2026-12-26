/* Clocks, timeslice checks, MPMC ring, slab/overflow queues, worker TLS/threads. */

static int cev_is_pow2(uint32_t v) {
    return v >= 2u && (v & (v - 1u)) == 0u;
}

static uint64_t cev_os_now_ticks(void) {
#if defined(_WIN32)
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (uint64_t)c.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

uint64_t cev_os_monotonic_ns(void) {
#if defined(_WIN32)
    LARGE_INTEGER c;
    LARGE_INTEGER f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    uint64_t q = (uint64_t)c.QuadPart;
    uint64_t freq = (uint64_t)f.QuadPart;
    if (freq == 0u) return 0u;
    uint64_t sec = q / freq;
    uint64_t rem = q % freq;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / freq;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

int64_t cev_os_unix_ns(void) {
#if defined(_WIN32)
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    uint64_t ticks_100ns = ((uint64_t)ft.dwHighDateTime << 32) | (uint64_t)ft.dwLowDateTime;
    /* 1601-01-01 to 1970-01-01 in 100ns intervals. */
    const uint64_t win_to_unix_100ns = 116444736000000000ULL;
    return (int64_t)(ticks_100ns - win_to_unix_100ns) * 100LL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

static uint64_t cev_os_us_to_ticks(uint32_t us) {
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = (uint64_t)f.QuadPart;
    uint64_t ticks = (freq / 1000000ULL) * (uint64_t)us +
                     ((freq % 1000000ULL) * (uint64_t)us) / 1000000ULL;
    return ticks > 0u ? ticks : 1u;
#else
    uint64_t ticks = (uint64_t)us * 1000ULL;
    return ticks > 0u ? ticks : 1u;
#endif
}

static uint64_t cev_os_ms_to_ticks(uint64_t ms) {
    if (ms == 0u) return 0u;
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = (uint64_t)f.QuadPart;
    if (freq == 0u) return 1u;
    uint64_t sec = ms / 1000ULL;
    uint64_t rem = ms % 1000ULL;
    if (sec > UINT64_MAX / freq) {
        return UINT64_MAX;
    }
    uint64_t sec_ticks = sec * freq;
    uint64_t rem_ticks = (rem > UINT64_MAX / freq) ? UINT64_MAX : ((rem * freq) / 1000ULL);
    if (rem_ticks > UINT64_MAX - sec_ticks) {
        return UINT64_MAX;
    }
    uint64_t ticks = sec_ticks + rem_ticks;
    return ticks > 0u ? ticks : 1u;
#else
    if (ms > UINT64_MAX / 1000000ULL) {
        return UINT64_MAX;
    }
    return ms * 1000000ULL;
#endif
}

static uint32_t cev_os_ticks_to_ms_ceil(uint64_t ticks) {
    if (ticks == 0u) return 0u;
#if defined(_WIN32)
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    uint64_t freq = (uint64_t)f.QuadPart;
    uint64_t ms = (ticks / freq) * 1000ULL +
                  ((ticks % freq) * 1000ULL + freq - 1ULL) / freq;
#else
    uint64_t ms = (ticks + 999999ULL) / 1000000ULL;
#endif
    if (ms == 0u) return 1u;
    if (ms > 60000ULL) return 60000u;
    return (uint32_t)ms;
}

int32_t cev_os_check_timeslice(CevWorker *w) {
    w->slice_budget = CEV_SLICE_BUDGET_DEFAULT;
    uint64_t now = cev_os_now_ticks();
    if (now >= w->deadline_ticks) {
        w->deadline_ticks = now + w->rt->slice_ticks;
        return 1;
    }
    return 0;
}

static int cev_ring_init(CevRing *ring, uint32_t cap, size_t elem_size) {
    size_t slots_bytes = (size_t)cap * elem_size;
    size_t seqs_bytes = (size_t)cap * sizeof(uint64_t);

    memset(ring, 0, sizeof(*ring));
    ring->slots = cev_aligned_alloc(64u, slots_bytes);
    if (ring->slots == NULL) {
        return CEV_RT_ERR_NOMEM;
    }
    ring->seqs = (uint64_t *)cev_aligned_alloc(64u, seqs_bytes);
    if (ring->seqs == NULL) {
        cev_aligned_free(ring->slots);
        ring->slots = NULL;
        return CEV_RT_ERR_NOMEM;
    }

    memset(ring->slots, 0, slots_bytes);
    for (uint32_t i = 0; i < cap; ++i) {
        ring->seqs[i] = (uint64_t)i;
    }
    ring->mask = (uint64_t)(cap - 1u);
    ring->elem_size = (uint64_t)elem_size;
    return CEV_RT_OK;
}

static void cev_ring_destroy(CevRing *ring) {
    cev_aligned_free(ring->slots);
    cev_aligned_free(ring->seqs);
    memset(ring, 0, sizeof(*ring));
}

static int cev_ring_has_readable(const CevRing *ring) {
    uint64_t deq = atomic_load_explicit(
        (const _Atomic uint64_t *)&ring->dequeue_pos, memory_order_acquire);
    uint64_t idx = deq & ring->mask;
    uint64_t seq = atomic_load_explicit(
        (const _Atomic uint64_t *)&ring->seqs[idx], memory_order_acquire);
    return ((int64_t)(seq - (deq + 1u))) >= 0;
}

/* Slow-path slab refill invoked from cev_rt.c when a worker freelist is empty. */
void *cev_os_slab_refill(CevWorker *w, int32_t cls) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL ||
        cls < 0 || (uint32_t)cls >= CEV_SLAB_CLASSES) {
        cev_rt_trap("invalid slab refill request");
    }

    CevOsState *os = (CevOsState *)w->rt->os_state;
    size_t item_size = k_slab_sizes[cls];
    size_t count = CEV_SLAB_CHUNK_BYTES / item_size;
    uint8_t *block = (uint8_t *)cev_aligned_alloc(64u, CEV_SLAB_CHUNK_BYTES);
    CevSlabChunk *chunk = (CevSlabChunk *)cev_heap_alloc(sizeof(CevSlabChunk));
    if (block == NULL || chunk == NULL) {
        cev_aligned_free(block);
        cev_heap_free(chunk);
        cev_rt_trap("out of memory refilling slab class");
    }

    /* Link slots [1..count-1] onto the worker's intrusive freelist; return slot 0. */
    void *tail = w->freelists[cls];
    for (size_t i = count; i > 1u; --i) {
        CevFrameHdr *node = (CevFrameHdr *)(block + (i - 1u) * item_size);
        node->next_ready = tail;
        tail = node;
    }
    w->freelists[cls] = tail;

    chunk->memory = block;
    cev_mutex_lock(&os->aux_lock);
    chunk->next = os->chunks_head;
    os->chunks_head = chunk;
#if CEV_RT_STATS
    os->slab_chunks_allocated += 1u;
#endif
    cev_mutex_unlock(&os->aux_lock);

    return block;
}

void *cev_os_oversize_alloc(CevWorker *w, int64_t bytes) {
    (void)w;
    if (bytes < 64) {
        bytes = 64;
    }
    void *ptr = cev_aligned_alloc(64u, (size_t)bytes);
    if (ptr == NULL) {
        cev_rt_trap("out of memory allocating oversize frame");
    }
    return ptr;
}

void cev_os_oversize_free(CevWorker *w, void *frame) {
    (void)w;
    cev_aligned_free(frame);
}

static uint32_t cev_os_logical_cpu_count(void) {
#if defined(_WIN32)
    DWORD n = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (n == 0u) {
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        n = si.dwNumberOfProcessors;
    }
    return (n > 0u) ? (uint32_t)n : 1u;
#else
#if defined(__linux__) && defined(__NR_sched_getaffinity)
    unsigned long mask[16];
    memset(mask, 0, sizeof(mask));
    long rc = syscall(__NR_sched_getaffinity, (long)0, (long)sizeof(mask), mask);
    if (rc > 0) {
        uint32_t count = 0u;
        const uint8_t *bytes = (const uint8_t *)mask;
        for (long i = 0; i < rc; ++i) {
            uint8_t b = bytes[i];
            while (b != 0u) {
                count += (uint32_t)(b & 1u);
                b >>= 1u;
            }
        }
        if (count > 0u) {
            return count;
        }
    }
#endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? (uint32_t)n : 1u;
#endif
}

static void cev_blk_maybe_spawn_overflow_locked(CevRt *rt, CevOsState *os);

void cev_os_wake_one(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    /* Lock/unlock fence ensures a parking worker cannot miss this wakeup. */
    cev_mutex_lock(&os->park_lock);
    cev_mutex_unlock(&os->park_lock);
    cev_cond_signal(&os->park_cv);
}

void cev_os_wake_all(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    cev_mutex_lock(&os->park_lock);
    cev_mutex_unlock(&os->park_lock);
    cev_cond_broadcast(&os->park_cv);

    /* Wake any dedicated offload threads parked in cev_os_ded_wait (blk_lock -> mbox_lock order). */
    cev_mutex_lock(&os->blk_lock);
    for (CevBlkSlot *s = os->blk_slots_head; s != NULL; s = s->next) {
        cev_mutex_lock(&s->mbox_lock);
        cev_cond_broadcast(&s->mbox_cv);
        cev_mutex_unlock(&s->mbox_lock);
    }
    cev_mutex_unlock(&os->blk_lock);
}

static CevBlkSlot *cev_os_ded_slot_for_worker(CevWorker *w) {
    if (w == NULL || w->rt == NULL || w->rt->os_state == NULL || w->is_dedicated == 0u) {
        cev_rt_trap("invalid dedicated worker mailbox context");
    }
    if (w->worker_id < w->rt->num_workers || w->worker_id >= UINT32_MAX - 2u) {
        cev_rt_trap("dedicated worker id out of range");
    }
    return (CevBlkSlot *)w;
}

void cev_os_ded_arm(CevWorker *w, void *frame) {
    if (frame == NULL) {
        cev_rt_trap("invalid dedicated arm frame");
    }
    CevBlkSlot *slot = cev_os_ded_slot_for_worker(w);
    CevFrameHdr *hdr = (CevFrameHdr *)frame;
    cev_mutex_lock(&slot->mbox_lock);
    slot->mbox_has_cqe = 0;
    memset(&slot->mbox_cqe, 0, sizeof(slot->mbox_cqe));
    hdr->flags |= (uint8_t)CEV_FRM_F_DEDICATED;
    atomic_store_explicit(&slot->waiting_frame, frame, memory_order_release);
    cev_mutex_unlock(&slot->mbox_lock);
}

static void cev_os_ded_deposit_inline(CevWorker *w, void *frame, const CevCqe *cqe) {
    if (frame == NULL || cqe == NULL) {
        cev_rt_trap("invalid dedicated inline deposit");
    }
    CevBlkSlot *slot = cev_os_ded_slot_for_worker(w);
    CevFrameHdr *hdr = (CevFrameHdr *)frame;
    cev_mutex_lock(&slot->mbox_lock);
    slot->mbox_cqe = *cqe;
    slot->mbox_has_cqe = 1;
    hdr->flags |= (uint8_t)CEV_FRM_F_DEDICATED;
    atomic_store_explicit(&slot->waiting_frame, frame, memory_order_release);
    cev_mutex_unlock(&slot->mbox_lock);
}

void cev_os_ded_deliver(CevRt *rt, void *parent, const CevCqe *cqe) {
    if (rt == NULL || rt->os_state == NULL || parent == NULL || cqe == NULL) {
        return;
    }
    CevOsState *os = (CevOsState *)rt->os_state;
    /* Lock order: blk_lock -> mbox_lock (prevents slot reclamation while delivering). */
    cev_mutex_lock(&os->blk_lock);
    for (CevBlkSlot *slot = os->blk_slots_head; slot != NULL; slot = slot->next) {
        if (atomic_load_explicit(&slot->waiting_frame, memory_order_acquire) != parent) {
            continue;
        }
        cev_mutex_lock(&slot->mbox_lock);
        if (atomic_load_explicit(&slot->waiting_frame, memory_order_relaxed) == parent) {
            slot->mbox_cqe = *cqe;
            slot->mbox_has_cqe = 1;
            cev_cond_signal(&slot->mbox_cv);
            cev_mutex_unlock(&slot->mbox_lock);
            cev_mutex_unlock(&os->blk_lock);
            return;
        }
        cev_mutex_unlock(&slot->mbox_lock);
    }
    cev_mutex_unlock(&os->blk_lock);
}

void *cev_os_ded_wait(CevWorker *w) {
    CevBlkSlot *slot = cev_os_ded_slot_for_worker(w);
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;

    /* Fast path: CQE already deposited inline or before entering wait. */
    cev_mutex_lock(&slot->mbox_lock);
    if (slot->mbox_has_cqe != 0 ||
        atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) != 0) {
        CevFrameHdr *f = (CevFrameHdr *)atomic_load_explicit(&slot->waiting_frame, memory_order_relaxed);
        if (slot->mbox_has_cqe != 0 && f != NULL) {
            memcpy(&f->inbox, &slot->mbox_cqe, sizeof(CevCqe));
            f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
            atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_release);
            slot->mbox_has_cqe = 0;
            cev_mutex_unlock(&slot->mbox_lock);
            return f;
        }
        if (f != NULL) {
            f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
        }
        atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_release);
        slot->mbox_has_cqe = 0;
        cev_mutex_unlock(&slot->mbox_lock);
        return NULL;
    }
    cev_mutex_unlock(&slot->mbox_lock);

    /* Slow path: register as waiting under blk_lock and break starvation if all threads are waiting. */
    cev_mutex_lock(&os->blk_lock);
    os->blk_waiting += 1u;
    cev_blk_maybe_spawn_overflow_locked(rt, os);
    cev_mutex_unlock(&os->blk_lock);

    cev_mutex_lock(&slot->mbox_lock);
    while (slot->mbox_has_cqe == 0 &&
           atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) == 0) {
        cev_cond_wait(&slot->mbox_cv, &slot->mbox_lock);
    }
    CevFrameHdr *f = (CevFrameHdr *)atomic_load_explicit(&slot->waiting_frame, memory_order_relaxed);
    void *ret = NULL;
    if (slot->mbox_has_cqe != 0 && f != NULL) {
        memcpy(&f->inbox, &slot->mbox_cqe, sizeof(CevCqe));
        f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
        ret = f;
    } else if (f != NULL) {
        f->flags &= (uint8_t)~CEV_FRM_F_DEDICATED;
    }
    atomic_store_explicit(&slot->waiting_frame, NULL, memory_order_release);
    slot->mbox_has_cqe = 0;
    cev_mutex_unlock(&slot->mbox_lock);

    cev_mutex_lock(&os->blk_lock);
    if (os->blk_waiting > 0u) {
        os->blk_waiting -= 1u;
    }
    cev_mutex_unlock(&os->blk_lock);
    return ret;
}

void cev_os_overflow_push(CevRt *rt, void *frame) {
    CevOsState *os = (CevOsState *)rt->os_state;
    CevFrameHdr *f = (CevFrameHdr *)frame;
    f->next_ready = NULL;

    cev_mutex_lock(&os->aux_lock);
    if (os->ov_tail != NULL) {
        os->ov_tail->next_ready = f;
        os->ov_tail = f;
    } else {
        os->ov_head = f;
        os->ov_tail = f;
    }
#if CEV_RT_STATS
    os->overflow_pushes += 1u;
#endif
    atomic_fetch_add_explicit((_Atomic int32_t *)&rt->overflow_count, 1, memory_order_release);
    cev_mutex_unlock(&os->aux_lock);

    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit((_Atomic int32_t *)&rt->parked_workers, memory_order_seq_cst) > 0) {
        cev_os_wake_one(rt);
    }
}

void *cev_os_overflow_pop(CevRt *rt) {
    CevOsState *os = (CevOsState *)rt->os_state;
    CevFrameHdr *f = NULL;

    cev_mutex_lock(&os->aux_lock);
    if (os->ov_head != NULL) {
        f = os->ov_head;
        os->ov_head = (CevFrameHdr *)f->next_ready;
        if (os->ov_head == NULL) {
            os->ov_tail = NULL;
        }
        f->next_ready = NULL;
        atomic_fetch_sub_explicit((_Atomic int32_t *)&rt->overflow_count, 1, memory_order_acq_rel);
    }
    cev_mutex_unlock(&os->aux_lock);

    return f;
}

void cev_os_worker_park(CevWorker *w) {
    CevRt *rt = w->rt;
    CevOsState *os = (CevOsState *)rt->os_state;

    cev_mutex_lock(&os->park_lock);
    atomic_fetch_add_explicit((_Atomic int32_t *)&rt->parked_workers, 1, memory_order_seq_cst);

    if (atomic_load_explicit((_Atomic int32_t *)&rt->shutdown, memory_order_seq_cst) == 0 &&
        atomic_load_explicit((_Atomic int64_t *)&rt->active_tasks, memory_order_seq_cst) > 0 &&
        atomic_load_explicit((_Atomic int32_t *)&rt->overflow_count, memory_order_acquire) == 0 &&
        !cev_ring_has_readable(&rt->cq) &&
        !cev_ring_has_readable(&rt->sq)) {
        cev_cond_wait(&os->park_cv, &os->park_lock);
    }

    atomic_fetch_sub_explicit((_Atomic int32_t *)&rt->parked_workers, 1, memory_order_seq_cst);
    cev_mutex_unlock(&os->park_lock);

    w->slice_budget = CEV_SLICE_BUDGET_DEFAULT;
    w->deadline_ticks = cev_os_now_ticks() + rt->slice_ticks;
}

#if defined(_WIN32)
static _Atomic uint32_t g_tls_worker_slot = TLS_OUT_OF_INDEXES;

static DWORD cev_tls_worker_key(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_worker_slot, memory_order_acquire);
    if (key != TLS_OUT_OF_INDEXES) {
        return key;
    }
    DWORD created = TlsAlloc();
    if (created == TLS_OUT_OF_INDEXES) {
        cev_rt_trap("TlsAlloc failed for worker TLS");
    }
    uint32_t expected = TLS_OUT_OF_INDEXES;
    if (atomic_compare_exchange_strong_explicit(
            &g_tls_worker_slot, &expected, (uint32_t)created,
            memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }
    TlsFree(created);
    return (DWORD)expected;
}

static void cev_tls_set_worker(CevWorker *w) {
    TlsSetValue(cev_tls_worker_key(), w);
}

static CevWorker *cev_tls_get_worker(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_worker_slot, memory_order_acquire);
    if (key == TLS_OUT_OF_INDEXES) return NULL;
    return (CevWorker *)TlsGetValue(key);
}
#else
static _Thread_local CevWorker *g_tls_worker = NULL;

static void cev_tls_set_worker(CevWorker *w) {
    g_tls_worker = w;
}

static CevWorker *cev_tls_get_worker(void) {
    return g_tls_worker;
}
#endif

CevWorker *cev_os_current_worker(void) {
    CevWorker *w = cev_tls_get_worker();
    if (w == NULL) {
        cev_rt_trap("cannot 'spawn' outside Cev runtime worker thread");
    }
    return w;
}

#if defined(_WIN32)
static DWORD WINAPI cev_thread_proc(LPVOID arg) {
    CevWorker *w = (CevWorker *)arg;
    cev_tls_set_worker(w);
    cev_rt_worker_enter(w);
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    return 0u;
}
#else
static void *cev_thread_proc(void *arg) {
    CevWorker *w = (CevWorker *)arg;
    cev_tls_set_worker(w);
    cev_rt_worker_enter(w);
    cev_mi_thread_abandon_current();
    cev_tls_set_worker(NULL);
    return NULL;
}
#endif

#if defined(_WIN32)
typedef DWORD (WINAPI *CevThreadStartFn)(LPVOID);
#else
typedef void *(*CevThreadStartFn)(void *);
#endif

static int cev_thread_spawn(CevThread *out_t,
                            CevThreadStartFn fn,
                            void *arg,
                            uint32_t stack_bytes) {
#if defined(_WIN32)
    /*
     * Reserve stack_bytes of virtual address space and commit pages lazily on
     * demand via native kernel32 CreateThread (zero CRT dependency).
     */
    HANDLE h = CreateThread(
        NULL, (SIZE_T)stack_bytes, fn, arg, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (h == NULL) {
        return 0;
    }
    *out_t = h;
    return 1;
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        return 0;
    }
    size_t ssz = (size_t)stack_bytes;
#if defined(PTHREAD_STACK_MIN)
    if (ssz < (size_t)PTHREAD_STACK_MIN) {
        ssz = (size_t)PTHREAD_STACK_MIN;
    }
#endif
    int rc = pthread_attr_setstacksize(&attr, ssz);
    if (rc == 0) {
        rc = pthread_create(out_t, &attr, fn, arg);
    }
    pthread_attr_destroy(&attr);
    return rc == 0 ? 1 : 0;
#endif
}

static void cev_thread_join(CevThread t) {
#if defined(_WIN32)
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
#else
    pthread_join(t, NULL);
#endif
}
