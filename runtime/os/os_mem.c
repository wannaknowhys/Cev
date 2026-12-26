/* OS-backed aligned memory/page allocation and MiAllocator TLS/lock hooks. */

static void *cev_aligned_alloc(size_t alignment, size_t size) {
    if (alignment < 16u) {
        alignment = 16u;
    }
    if ((alignment & (alignment - 1u)) != 0u) {
        size_t p = 16u;
        while (p < alignment && p <= (SIZE_MAX >> 1)) {
            p <<= 1;
        }
        alignment = p;
    }
    if (size == 0u) {
        size = 1u;
    }
    size_t hdr_span = (sizeof(CevRtAllocHdr) + alignment - 1u) & ~(alignment - 1u);
    if (size > SIZE_MAX - hdr_span) {
        return NULL;
    }
    size_t total = hdr_span + size;
    void *base = cev_mi_alloc((uint64_t)total, (uint64_t)alignment);
    if (base == NULL) {
        return NULL;
    }
    uint8_t *user = (uint8_t *)base + hdr_span;
    CevRtAllocHdr *hdr = ((CevRtAllocHdr *)user) - 1;
    hdr->total_len = (uint64_t)total;
    hdr->align = (uint64_t)alignment;
    hdr->base = base;
    hdr->_pad = 0u;
    return (void *)user;
}

static void cev_aligned_free(void *ptr) {
    if (ptr == NULL) {
        return;
    }
    CevRtAllocHdr *hdr = ((CevRtAllocHdr *)ptr) - 1;
    void *base = hdr->base;
    uint64_t total_len = hdr->total_len;
    uint64_t align = hdr->align;
    cev_mi_free(base, total_len, align);
}

static void *cev_heap_alloc(size_t size) {
    return cev_aligned_alloc(16u, size);
}

static void *cev_heap_calloc(size_t count, size_t size) {
    if (count != 0u && size > (SIZE_MAX / count)) {
        return NULL;
    }
    size_t total = count * size;
    void *p = cev_aligned_alloc(16u, total);
    if (p != NULL && total > 0u) {
        memset(p, 0, total);
    }
    return p;
}

static void cev_heap_free(void *ptr) {
    cev_aligned_free(ptr);
}

/*
 * ===========================================================================
 * Hosted OS Aligned Page Allocator & Allocator TLS/Lock Hooks
 * ===========================================================================
 */
static int cev_is_pow2_u64(uint64_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static int cev_align_up_u64(uint64_t v, uint64_t align, uint64_t *out) {
    uint64_t mask = align - 1u;
    if (v > UINT64_MAX - mask) {
        return 0;
    }
    *out = (v + mask) & ~mask;
    return 1;
}

static uint64_t cev_os_page_granularity(void) {
#if defined(_WIN32)
    return 4096u;
#else
    long ps = sysconf(_SC_PAGESIZE);
    if (ps <= 0 || !cev_is_pow2_u64((uint64_t)ps)) {
        return 4096u;
    }
    return (uint64_t)ps;
#endif
}

void *cev_os_page_alloc_aligned(uint64_t len, uint64_t align) {
    if (len == 0u || !cev_is_pow2_u64(align)) {
        return NULL;
    }
    uint64_t page_sz = cev_os_page_granularity();
    uint64_t alloc_len = 0u;
    if (!cev_align_up_u64(len, page_sz, &alloc_len)) {
        return NULL;
    }
#if defined(_WIN32)
    /* VirtualAlloc natively guarantees 64 KiB alignment. */
    if (align <= 65536u) {
        return VirtualAlloc(NULL, (SIZE_T)alloc_len, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (alloc_len > UINT64_MAX - align) {
        return NULL;
    }
    uint64_t total = alloc_len + align;
    void *raw = VirtualAlloc(NULL, (SIZE_T)total, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (raw == NULL) {
        return NULL;
    }
    uintptr_t base = (uintptr_t)raw + sizeof(void *);
    uintptr_t aligned = (base + (uintptr_t)(align - 1u)) & ~(uintptr_t)(align - 1u);
    ((void **)aligned)[-1] = raw;
    return (void *)aligned;
#else
    if (align <= page_sz) {
        void *p = mmap(NULL, (size_t)alloc_len, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        return (p == MAP_FAILED) ? NULL : p;
    }
    if (alloc_len > UINT64_MAX - align) {
        return NULL;
    }
    uint64_t total = alloc_len + align;
    void *raw = mmap(NULL, (size_t)total, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) {
        return NULL;
    }
    uintptr_t raw_addr = (uintptr_t)raw;
    uintptr_t aligned = (raw_addr + (uintptr_t)(align - 1u)) & ~(uintptr_t)(align - 1u);
    size_t lead = (size_t)(aligned - raw_addr);
    size_t trail = (size_t)((raw_addr + (uintptr_t)total) - (aligned + (uintptr_t)alloc_len));
    if (lead > 0u) {
        (void)munmap(raw, lead);
    }
    if (trail > 0u) {
        (void)munmap((void *)(aligned + (uintptr_t)alloc_len), trail);
    }
    return (void *)aligned;
#endif
}

int32_t cev_os_page_resize_aligned(void *ptr, uint64_t old_len, uint64_t align, uint64_t new_len) {
    if (ptr == NULL || old_len == 0u || !cev_is_pow2_u64(align)) {
        return (old_len == 0u && new_len == 0u) ? 1 : 0;
    }
    if (new_len == 0u) {
        return 0;
    }
    uint64_t page_sz = cev_os_page_granularity();
    uint64_t old_pages = 0u;
    uint64_t new_pages = 0u;
    if (!cev_align_up_u64(old_len, page_sz, &old_pages) ||
        !cev_align_up_u64(new_len, page_sz, &new_pages)) {
        return 0;
    }
    /* Strictly in-place: succeed iff the OS page span is unchanged so free() unmaps identically. */
    return (old_pages == new_pages) ? 1 : 0;
}

void cev_os_page_free_aligned(void *ptr, uint64_t len, uint64_t align) {
    if (ptr == NULL || len == 0u || !cev_is_pow2_u64(align)) {
        return;
    }
#if defined(_WIN32)
    if (align <= 65536u) {
        (void)VirtualFree(ptr, 0u, MEM_RELEASE);
    } else {
        void *raw = ((void **)ptr)[-1];
        (void)VirtualFree(raw, 0u, MEM_RELEASE);
    }
#else
    uint64_t page_sz = cev_os_page_granularity();
    uint64_t alloc_len = 0u;
    if (!cev_align_up_u64(len, page_sz, &alloc_len)) {
        return;
    }
    (void)munmap(ptr, (size_t)alloc_len);
#endif
}

#if defined(_WIN32)
static _Atomic uint32_t g_tls_alloc_slot = FLS_OUT_OF_INDEXES;
static SRWLOCK g_alloc_global_lock = SRWLOCK_INIT;

static VOID WINAPI cev_alloc_fls_dtor(PVOID heap) {
    if (heap != NULL) {
        cev_mi_thread_abandon_heap(heap);
    }
}

static DWORD cev_tls_alloc_key(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_alloc_slot, memory_order_acquire);
    if (key != FLS_OUT_OF_INDEXES) {
        return key;
    }
    DWORD created = FlsAlloc(cev_alloc_fls_dtor);
    if (created == FLS_OUT_OF_INDEXES) {
        cev_rt_trap("FlsAlloc failed for allocator FLS");
    }
    uint32_t expected = FLS_OUT_OF_INDEXES;
    if (atomic_compare_exchange_strong_explicit(
            &g_tls_alloc_slot, &expected, (uint32_t)created,
            memory_order_acq_rel, memory_order_acquire)) {
        return created;
    }
    FlsFree(created);
    return (DWORD)expected;
}

void *cev_os_alloc_tls_get(void) {
    DWORD key = (DWORD)atomic_load_explicit(&g_tls_alloc_slot, memory_order_acquire);
    if (key == FLS_OUT_OF_INDEXES) {
        return NULL;
    }
    return FlsGetValue(key);
}

void cev_os_alloc_tls_set(void *heap) {
    if (!FlsSetValue(cev_tls_alloc_key(), heap)) {
        cev_rt_trap("FlsSetValue failed for allocator FLS");
    }
}

void cev_os_alloc_global_lock(void) {
    AcquireSRWLockExclusive(&g_alloc_global_lock);
}

void cev_os_alloc_global_unlock(void) {
    ReleaseSRWLockExclusive(&g_alloc_global_lock);
}
#else
static _Thread_local void *g_tls_alloc_heap = NULL;
static pthread_mutex_t g_alloc_global_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t g_alloc_key_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_alloc_pthread_key;
static int g_alloc_key_ready = 0;

static void cev_alloc_pthread_dtor(void *heap) {
    g_tls_alloc_heap = NULL;
    if (heap != NULL) {
        cev_mi_thread_abandon_heap(heap);
    }
}

static void cev_alloc_key_init(void) {
    if (pthread_key_create(&g_alloc_pthread_key, cev_alloc_pthread_dtor) == 0) {
        g_alloc_key_ready = 1;
    }
}

void *cev_os_alloc_tls_get(void) {
    return g_tls_alloc_heap;
}

void cev_os_alloc_tls_set(void *heap) {
    g_tls_alloc_heap = heap;
    pthread_once(&g_alloc_key_once, cev_alloc_key_init);
    if (g_alloc_key_ready) {
        (void)pthread_setspecific(g_alloc_pthread_key, heap);
    }
}

void cev_os_alloc_global_lock(void) {
    pthread_mutex_lock(&g_alloc_global_lock);
}

void cev_os_alloc_global_unlock(void) {
    pthread_mutex_unlock(&g_alloc_global_lock);
}
#endif
