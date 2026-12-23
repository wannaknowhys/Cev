/*
 * Platform-independent general-purpose allocator for Cev (runtime/cev_alloc.c).
 *
 * Design inspired by Microsoft mimalloc (MIT License, Daan Leijen, Microsoft Research):
 *   1. 64 KiB segment-aligned pages: O(1) page lookup via (ptr & ~65535), zero per-block header.
 *   2. Thread-local heaps + 34 size classes (8 B .. 8192 B, max ~25% internal fragmentation)
 *      with power-of-two alignment divisibility up to 4096 B.
 *   3. Three free lists per page: owner-only `free`, owner-only `local_free`, and lock-free
 *      MPSC atomic `thread_free` LIFO (zero ABA via owner atomic_exchange).
 *
 * Pure C11, zero CRT dependency, zero OS headers. All OS backing pages, TLS, and
 * cold-path global locking come exclusively through cev_os_* hooks in cev_rt.h.
 */

#include "cev_rt.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CEV_MI_PAGE_SHIFT       16u
#define CEV_MI_PAGE_SIZE        ((size_t)1u << CEV_MI_PAGE_SHIFT) /* 65536 */
#define CEV_MI_PAGE_MASK        (~(uintptr_t)(CEV_MI_PAGE_SIZE - 1u))

#define CEV_MI_MAX_SMALL_SIZE   8192u
#define CEV_MI_MAX_SMALL_ALIGN  4096u
#define CEV_MI_NUM_BINS         34u

#define CEV_MI_PAGE_MAGIC       0x43455650u /* "CEVP" */
#define CEV_MI_TF_ABANDONED     ((uintptr_t)1u)
#define CEV_MI_TF_PTR_MASK      (~CEV_MI_TF_ABANDONED)

#define CEV_MI_SWEEP_THRESHOLD  32u

static const uint32_t k_bin_sizes[CEV_MI_NUM_BINS] = {
    8u,    16u,   24u,   32u,
    48u,   64u,   80u,   96u,   112u,  128u,
    160u,  192u,  224u,  256u,
    320u,  384u,  448u,  512u,
    640u,  768u,  896u,  1024u,
    1280u, 1536u, 1792u, 2048u,
    2560u, 3072u, 3584u, 4096u,
    5120u, 6144u, 7168u, 8192u
};

typedef struct CevMiBlock {
    struct CevMiBlock *next;
} CevMiBlock;

typedef struct CevMiPage {
    uint32_t magic;
    uint32_t bin_idx;
    uint32_t block_size;
    uint32_t capacity;
    uint32_t used;
    uint32_t bump_idx;
    uint32_t first_off;
    uint32_t in_full_list;

    CevMiBlock *free;
    CevMiBlock *local_free;
    _Atomic uintptr_t thread_free;
    _Atomic uint64_t owner_tid;

    struct CevMiPage *next;
    struct CevMiPage *prev;
} CevMiPage;

typedef struct CevMiHeap {
    uint64_t tid;
    CevMiPage *pages[CEV_MI_NUM_BINS];
    CevMiPage *full_pages[CEV_MI_NUM_BINS];
} CevMiHeap;

/* Monotonic never-reused thread heap ID (0 is reserved for abandoned pages). */
static _Atomic uint64_t g_next_heap_tid = 1u;

/* Abandoned pages awaiting adoption or reclamation (protected by cev_os_alloc_global_lock). */
static CevMiPage *g_abandoned_bins[CEV_MI_NUM_BINS];
static _Atomic uint32_t g_abandoned_count = 0u;

static inline bool cev_mi_is_pow2(uint64_t n) {
    return n != 0u && (n & (n - 1u)) == 0u;
}

static inline size_t cev_mi_align_up(size_t val, size_t align) {
    return (val + (align - 1u)) & ~(align - 1u);
}

static void cev_mi_zero(void *dst, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) {
        p[i] = 0u;
    }
}

static inline bool cev_mi_is_small(uint64_t len, uint64_t align) {
    return len <= (uint64_t)CEV_MI_MAX_SMALL_SIZE &&
           align <= (uint64_t)CEV_MI_MAX_SMALL_ALIGN;
}

/*
 * Map (len, align) in the small domain to the smallest bin whose block_size >= len
 * and is divisible by align. Every block in that bin is guaranteed aligned to the
 * largest power-of-two factor of block_size (capped at 4096), which is >= align.
 */
static uint32_t cev_mi_select_bin(uint64_t len, uint64_t align) {
    uint32_t req = (len < 8u) ? 8u : (uint32_t)len;
    uint32_t al = (align < 8u) ? 8u : (uint32_t)align;

    uint32_t lo = 0u;
    uint32_t hi = CEV_MI_NUM_BINS - 1u;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if (k_bin_sizes[mid] < req) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }

    while (lo < CEV_MI_NUM_BINS) {
        if ((k_bin_sizes[lo] & (al - 1u)) == 0u) {
            return lo;
        }
        lo += 1u;
    }
    return CEV_MI_NUM_BINS - 1u;
}

/* Doubly-linked list helpers (caller owns list or holds global lock). */
static void cev_mi_list_push(CevMiPage **head, CevMiPage *page) {
    page->prev = NULL;
    page->next = *head;
    if (*head != NULL) {
        (*head)->prev = page;
    }
    *head = page;
}

static void cev_mi_list_remove(CevMiPage **head, CevMiPage *page) {
    if (page->prev != NULL) {
        page->prev->next = page->next;
    } else if (*head == page) {
        *head = page->next;
    }
    if (page->next != NULL) {
        page->next->prev = page->prev;
    }
    page->prev = NULL;
    page->next = NULL;
}

/*
 * Drain remote `thread_free` into owner-only `free`, decrementing `used`.
 * Must be called either by the exclusive live owner thread (preserve_abandoned=false)
 * or under cev_os_alloc_global_lock on an abandoned page (preserve_abandoned=true).
 */
static uint32_t cev_mi_collect_thread_free(CevMiPage *page, bool preserve_abandoned) {
    uintptr_t empty_val = preserve_abandoned ? CEV_MI_TF_ABANDONED : (uintptr_t)0u;
    uintptr_t raw = atomic_load_explicit(&page->thread_free, memory_order_relaxed);
    if ((raw & CEV_MI_TF_PTR_MASK) == 0u) {
        return 0u;
    }

    raw = atomic_exchange_explicit(&page->thread_free, empty_val, memory_order_acq_rel);
    CevMiBlock *head = (CevMiBlock *)(raw & CEV_MI_TF_PTR_MASK);
    if (head == NULL) {
        return 0u;
    }

    uint32_t count = 0u;
    CevMiBlock *tail = head;
    for (;;) {
        count += 1u;
        if (tail->next == NULL) {
            break;
        }
        tail = tail->next;
    }
    tail->next = page->free;
    page->free = head;

    if (count > page->used) {
        cev_rt_trap("MiAllocator: thread_free count exceeds page used count");
    }
    page->used -= count;
    return count;
}

/* Rotate owner-only `local_free` and remote `thread_free` into `free`. */
static void cev_mi_page_collect(CevMiPage *page) {
    if (page->local_free != NULL) {
        if (page->free == NULL) {
            page->free = page->local_free;
        } else {
            CevMiBlock *tail = page->local_free;
            while (tail->next != NULL) {
                tail = tail->next;
            }
            tail->next = page->free;
            page->free = page->local_free;
        }
        page->local_free = NULL;
    }
    (void)cev_mi_collect_thread_free(page, false);
}

static inline bool cev_mi_page_has_free(const CevMiPage *page) {
    return page->free != NULL || page->bump_idx < page->capacity;
}

static CevMiHeap *cev_mi_get_or_create_heap(void) {
    CevMiHeap *heap = (CevMiHeap *)cev_os_alloc_tls_get();
    if (heap != NULL) {
        return heap;
    }
    heap = (CevMiHeap *)cev_os_page_alloc_aligned(4096u, 4096u);
    if (heap == NULL) {
        return NULL;
    }
    cev_mi_zero(heap, sizeof(*heap));
    heap->tid = atomic_fetch_add_explicit(&g_next_heap_tid, 1u, memory_order_relaxed);
    cev_os_alloc_tls_set(heap);
    return heap;
}

static CevMiPage *cev_mi_page_create(uint32_t bin_idx, uint64_t tid) {
    CevMiPage *page = (CevMiPage *)cev_os_page_alloc_aligned(CEV_MI_PAGE_SIZE, CEV_MI_PAGE_SIZE);
    if (page == NULL) {
        return NULL;
    }

    uint32_t bsz = k_bin_sizes[bin_idx];
    /* Largest power-of-two factor of bsz, capped at CEV_MI_MAX_SMALL_ALIGN. */
    uint32_t balign = bsz & (0u - bsz);
    if (balign < 8u) {
        balign = 8u;
    }
    if (balign > CEV_MI_MAX_SMALL_ALIGN) {
        balign = CEV_MI_MAX_SMALL_ALIGN;
    }

    size_t first_off = cev_mi_align_up(sizeof(CevMiPage), (size_t)balign);
    uint32_t cap = (uint32_t)((CEV_MI_PAGE_SIZE - first_off) / (size_t)bsz);

    page->magic = CEV_MI_PAGE_MAGIC;
    page->bin_idx = bin_idx;
    page->block_size = bsz;
    page->capacity = cap;
    page->used = 0u;
    page->bump_idx = 0u;
    page->first_off = (uint32_t)first_off;
    page->in_full_list = 0u;
    page->free = NULL;
    page->local_free = NULL;
    atomic_init(&page->thread_free, (uintptr_t)0u);
    atomic_init(&page->owner_tid, tid);
    page->next = NULL;
    page->prev = NULL;
    return page;
}

/*
 * Must be called while holding cev_os_alloc_global_lock().
 * Reclaims abandoned pages whose remaining live blocks were remotely freed.
 */
static void cev_mi_sweep_abandoned_locked(void) {
    for (uint32_t b = 0u; b < CEV_MI_NUM_BINS; ++b) {
        CevMiPage *p = g_abandoned_bins[b];
        while (p != NULL) {
            CevMiPage *next = p->next;
            (void)cev_mi_collect_thread_free(p, true);
            if (p->used == 0u) {
                cev_mi_list_remove(&g_abandoned_bins[b], p);
                uint32_t cnt = atomic_load_explicit(&g_abandoned_count, memory_order_relaxed);
                if (cnt > 0u) {
                    atomic_store_explicit(&g_abandoned_count, cnt - 1u, memory_order_release);
                }
                p->magic = 0u;
                cev_os_page_free_aligned(p, CEV_MI_PAGE_SIZE, CEV_MI_PAGE_SIZE);
            }
            p = next;
        }
    }
}

/* Try to adopt an abandoned page for `bin_idx` into `heap`. */
static CevMiPage *cev_mi_adopt_abandoned(CevMiHeap *heap, uint32_t bin_idx) {
    if (atomic_load_explicit(&g_abandoned_count, memory_order_acquire) == 0u) {
        return NULL;
    }

    CevMiPage *adopted = NULL;
    cev_os_alloc_global_lock();

    CevMiPage *p = g_abandoned_bins[bin_idx];
    while (p != NULL) {
        CevMiPage *next = p->next;
        (void)cev_mi_collect_thread_free(p, true);
        if (p->used == 0u) {
            /* Fully empty abandoned page: adopt (resetting bump cursor) or reclaim. */
            cev_mi_list_remove(&g_abandoned_bins[bin_idx], p);
            uint32_t cnt = atomic_load_explicit(&g_abandoned_count, memory_order_relaxed);
            if (cnt > 0u) {
                atomic_store_explicit(&g_abandoned_count, cnt - 1u, memory_order_release);
            }
            if (adopted == NULL) {
                p->free = NULL;
                p->local_free = NULL;
                p->bump_idx = 0u;
                adopted = p;
                break;
            }
            p->magic = 0u;
            cev_os_page_free_aligned(p, CEV_MI_PAGE_SIZE, CEV_MI_PAGE_SIZE);
        } else if (cev_mi_page_has_free(p)) {
            cev_mi_list_remove(&g_abandoned_bins[bin_idx], p);
            uint32_t cnt = atomic_load_explicit(&g_abandoned_count, memory_order_relaxed);
            if (cnt > 0u) {
                atomic_store_explicit(&g_abandoned_count, cnt - 1u, memory_order_release);
            }
            adopted = p;
            break;
        }
        p = next;
    }

    if (atomic_load_explicit(&g_abandoned_count, memory_order_relaxed) >= CEV_MI_SWEEP_THRESHOLD) {
        cev_mi_sweep_abandoned_locked();
    }

    if (adopted != NULL) {
        atomic_fetch_and_explicit(&adopted->thread_free, CEV_MI_TF_PTR_MASK, memory_order_acq_rel);
        atomic_store_explicit(&adopted->owner_tid, heap->tid, memory_order_release);
        adopted->in_full_list = 0u;
        adopted->next = NULL;
        adopted->prev = NULL;
    }

    cev_os_alloc_global_unlock();
    return adopted;
}

static inline void *cev_mi_page_pop_fast(CevMiPage *page) {
    if (page->free != NULL) {
        CevMiBlock *blk = page->free;
        page->free = blk->next;
        page->used += 1u;
        return (void *)blk;
    }
    if (page->bump_idx < page->capacity) {
        uint32_t idx = page->bump_idx;
        page->bump_idx = idx + 1u;
        page->used += 1u;
        return (void *)((uint8_t *)page + page->first_off + (size_t)idx * (size_t)page->block_size);
    }
    return NULL;
}

/* Slow path: collect existing pages, scan full_pages for remote frees, adopt abandoned, or map new page. */
static void *cev_mi_alloc_slow(CevMiHeap *heap, uint32_t bin_idx) {
    /* 1. Walk active pages in this bin and collect local/remote frees. */
    CevMiPage *p = heap->pages[bin_idx];
    while (p != NULL) {
        CevMiPage *next = p->next;
        cev_mi_page_collect(p);
        if (cev_mi_page_has_free(p)) {
            if (p != heap->pages[bin_idx]) {
                cev_mi_list_remove(&heap->pages[bin_idx], p);
                cev_mi_list_push(&heap->pages[bin_idx], p);
            }
            return cev_mi_page_pop_fast(p);
        }
        /* Still full: park on full_pages so fast path skips it. */
        cev_mi_list_remove(&heap->pages[bin_idx], p);
        p->in_full_list = 1u;
        cev_mi_list_push(&heap->full_pages[bin_idx], p);
        p = next;
    }

    /* 2. Check full_pages for remote thread_free returns. */
    p = heap->full_pages[bin_idx];
    while (p != NULL) {
        CevMiPage *next = p->next;
        cev_mi_page_collect(p);
        if (cev_mi_page_has_free(p)) {
            cev_mi_list_remove(&heap->full_pages[bin_idx], p);
            p->in_full_list = 0u;
            cev_mi_list_push(&heap->pages[bin_idx], p);
            return cev_mi_page_pop_fast(p);
        }
        p = next;
    }

    /* 3. Try adopting an abandoned page from an exited thread. */
    CevMiPage *fresh = cev_mi_adopt_abandoned(heap, bin_idx);
    if (fresh == NULL) {
        /* 4. Allocate a brand-new 64 KiB segment-aligned page from the OS. */
        fresh = cev_mi_page_create(bin_idx, heap->tid);
        if (fresh == NULL) {
            return NULL;
        }
    }

    cev_mi_list_push(&heap->pages[bin_idx], fresh);
    return cev_mi_page_pop_fast(fresh);
}

void *cev_mi_alloc(uint64_t len, uint64_t align) {
    if (len == 0u || !cev_mi_is_pow2(align)) {
        return NULL;
    }
    if (!cev_mi_is_small(len, align)) {
        return cev_os_page_alloc_aligned(len, align);
    }

    CevMiHeap *heap = cev_mi_get_or_create_heap();
    if (heap == NULL) {
        return NULL;
    }

    uint32_t bin_idx = cev_mi_select_bin(len, align);
    CevMiPage *page = heap->pages[bin_idx];
    if (page != NULL) {
        void *ptr = cev_mi_page_pop_fast(page);
        if (ptr != NULL) {
            return ptr;
        }
    }
    return cev_mi_alloc_slow(heap, bin_idx);
}

int32_t cev_mi_resize(void *ptr, uint64_t old_len, uint64_t align, uint64_t new_len) {
    if (ptr == NULL || old_len == 0u || !cev_mi_is_pow2(align)) {
        return (old_len == 0u && new_len == 0u) ? 1 : 0;
    }
    if (new_len == 0u) {
        return 0;
    }

    bool old_small = cev_mi_is_small(old_len, align);
    bool new_small = cev_mi_is_small(new_len, align);
    /* Never cross small/large boundary so subsequent free(ptr, new_len, align) classifies identically. */
    if (old_small != new_small) {
        return 0;
    }

    if (!old_small) {
        return cev_os_page_resize_aligned(ptr, old_len, align, new_len);
    }

    CevMiPage *page = (CevMiPage *)((uintptr_t)ptr & CEV_MI_PAGE_MASK);
    if (page->magic != CEV_MI_PAGE_MAGIC) {
        cev_rt_trap("MiAllocator: resize on invalid pointer or corrupted page");
    }
    return (new_len <= (uint64_t)page->block_size) ? 1 : 0;
}

void cev_mi_free(void *ptr, uint64_t len, uint64_t align) {
    if (ptr == NULL || len == 0u || !cev_mi_is_pow2(align)) {
        return;
    }
    if (!cev_mi_is_small(len, align)) {
        cev_os_page_free_aligned(ptr, len, align);
        return;
    }

    CevMiPage *page = (CevMiPage *)((uintptr_t)ptr & CEV_MI_PAGE_MASK);
    if (page->magic != CEV_MI_PAGE_MAGIC) {
        cev_rt_trap("MiAllocator: invalid pointer or corrupted page header");
    }

    uintptr_t offset = (uintptr_t)ptr - (uintptr_t)page;
    if (offset < (uintptr_t)page->first_off ||
        ((offset - (uintptr_t)page->first_off) % (uintptr_t)page->block_size) != 0u) {
        cev_rt_trap("MiAllocator: misaligned or interior pointer passed to free");
    }

    CevMiHeap *my_heap = (CevMiHeap *)cev_os_alloc_tls_get();
    uint64_t owner = atomic_load_explicit(&page->owner_tid, memory_order_acquire);

    if (my_heap != NULL && owner == my_heap->tid) {
        /* Local free: exclusive owner path, zero atomics. */
        if (page->used == 0u) {
            cev_rt_trap("MiAllocator: double free detected");
        }
        CevMiBlock *blk = (CevMiBlock *)ptr;
        blk->next = page->local_free;
        page->local_free = blk;
        page->used -= 1u;

        uint32_t bin_idx = page->bin_idx;
        if (page->in_full_list != 0u) {
            /* Page now has a free slot: move back to active list. */
            cev_mi_list_remove(&my_heap->full_pages[bin_idx], page);
            page->in_full_list = 0u;
            cev_mi_list_push(&my_heap->pages[bin_idx], page);
        }

        if (page->used == 0u) {
            /* Keep at most one cached empty page per bin; return extras to OS to bound RSS. */
            bool has_other = (page->prev != NULL || page->next != NULL);
            if (has_other) {
                cev_mi_list_remove(&my_heap->pages[bin_idx], page);
                page->magic = 0u;
                cev_os_page_free_aligned(page, CEV_MI_PAGE_SIZE, CEV_MI_PAGE_SIZE);
            }
        }
        return;
    }

    /*
     * Remote free: lock-free MPSC CAS push onto page->thread_free.
     * CRITICAL: NEVER read or write `page` after the CAS succeeds!
     */
    CevMiBlock *blk = (CevMiBlock *)ptr;
    uintptr_t old_val = atomic_load_explicit(&page->thread_free, memory_order_acquire);
    for (;;) {
        uintptr_t ab_bit = old_val & CEV_MI_TF_ABANDONED;
        blk->next = (CevMiBlock *)(old_val & CEV_MI_TF_PTR_MASK);
        uintptr_t new_val = (uintptr_t)blk | ab_bit;
        if (atomic_compare_exchange_weak_explicit(
                &page->thread_free, &old_val, new_val,
                memory_order_acq_rel, memory_order_acquire)) {
            return;
        }
    }
}

static void cev_mi_abandon_page_list(CevMiPage *head, uint32_t bin_idx) {
    CevMiPage *p = head;
    while (p != NULL) {
        CevMiPage *next = p->next;
        p->next = NULL;
        p->prev = NULL;
        p->in_full_list = 0u;

        cev_mi_page_collect(p);
        if (p->used == 0u) {
            p->magic = 0u;
            cev_os_page_free_aligned(p, CEV_MI_PAGE_SIZE, CEV_MI_PAGE_SIZE);
        } else {
            cev_os_alloc_global_lock();
            atomic_store_explicit(&p->owner_tid, 0u, memory_order_release);
            atomic_fetch_or_explicit(&p->thread_free, CEV_MI_TF_ABANDONED, memory_order_acq_rel);
            /* Re-collect once after marking abandoned in case the last remote free raced. */
            (void)cev_mi_collect_thread_free(p, true);
            if (p->used == 0u) {
                p->magic = 0u;
                cev_os_page_free_aligned(p, CEV_MI_PAGE_SIZE, CEV_MI_PAGE_SIZE);
            } else {
                cev_mi_list_push(&g_abandoned_bins[bin_idx], p);
                uint32_t cnt = atomic_load_explicit(&g_abandoned_count, memory_order_relaxed);
                atomic_store_explicit(&g_abandoned_count, cnt + 1u, memory_order_release);
            }
            cev_os_alloc_global_unlock();
        }
        p = next;
    }
}

void cev_mi_thread_abandon_heap(void *heap_ptr) {
    CevMiHeap *heap = (CevMiHeap *)heap_ptr;
    if (heap == NULL) {
        return;
    }

    for (uint32_t b = 0u; b < CEV_MI_NUM_BINS; ++b) {
        cev_mi_abandon_page_list(heap->pages[b], b);
        heap->pages[b] = NULL;
        cev_mi_abandon_page_list(heap->full_pages[b], b);
        heap->full_pages[b] = NULL;
    }

    if (atomic_load_explicit(&g_abandoned_count, memory_order_acquire) > 0u) {
        cev_os_alloc_global_lock();
        cev_mi_sweep_abandoned_locked();
        cev_os_alloc_global_unlock();
    }

    cev_os_page_free_aligned(heap, 4096u, 4096u);
}

void cev_mi_thread_abandon_current(void) {
    CevMiHeap *heap = (CevMiHeap *)cev_os_alloc_tls_get();
    if (heap == NULL) {
        return;
    }
    cev_os_alloc_tls_set(NULL);
    cev_mi_thread_abandon_heap(heap);
}
