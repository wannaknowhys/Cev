#ifndef CEV_SEMA_INTERNAL_H
#define CEV_SEMA_INTERNAL_H

#include "sema.h"

#include <stdint.h>
#include <string.h>

/*
 * Internal helpers shared across sema modules (`sema.c`, `sema_c_abi.c`,
 * `sema_escape.c`, `sema_callgraph.c`). Private to `compiler/core/`.
 */

const char *cev_sema_type_str(CevArena *arena, CevDiagList *diags, const SemaType *t);

/* =========================================================================
 * Lightweight allocator-backed small buffers (stack inline + heap spill)
 * ========================================================================= */

typedef struct {
    const CevAllocator *alloc;
    const void **items;
    size_t count;
    size_t cap;
    bool oom;
    const void *inline_buf[64];
} CevSmallPtrVec;

static inline void cev_small_ptr_vec_init(CevSmallPtrVec *v, const CevAllocator *alloc) {
    v->alloc = alloc;
    v->items = v->inline_buf;
    v->count = 0u;
    v->cap = 64u;
    v->oom = false;
}

static inline void cev_small_ptr_vec_free(CevSmallPtrVec *v) {
    if (v->items != NULL && v->items != v->inline_buf) {
        v->alloc->free(v->alloc->ctx, (void *)v->items);
    }
    v->items = NULL;
    v->count = 0u;
    v->cap = 0u;
}

static inline bool cev_small_ptr_vec_push(CevSmallPtrVec *v, const void *ptr) {
    if (v->oom) return false;
    if (v->count == v->cap) {
        if (v->cap > (SIZE_MAX / 2u) / sizeof(const void *)) {
            v->oom = true;
            return false;
        }
        size_t new_cap = v->cap * 2u;
        const void **nb = (const void **)v->alloc->alloc(v->alloc->ctx, new_cap * sizeof(const void *));
        if (nb == NULL) {
            v->oom = true;
            return false;
        }
        memcpy((void *)nb, (const void *)v->items, v->count * sizeof(const void *));
        if (v->items != v->inline_buf) {
            v->alloc->free(v->alloc->ctx, (void *)v->items);
        }
        v->items = nb;
        v->cap = new_cap;
    }
    v->items[v->count++] = ptr;
    return true;
}

typedef struct {
    const CevAllocator *alloc;
    size_t *items;
    size_t count;
    size_t cap;
    bool oom;
    size_t inline_buf[64];
} CevSmallIdVec;

static inline void cev_small_id_vec_init(CevSmallIdVec *v, const CevAllocator *alloc) {
    v->alloc = alloc;
    v->items = v->inline_buf;
    v->count = 0u;
    v->cap = 64u;
    v->oom = false;
}

static inline void cev_small_id_vec_free(CevSmallIdVec *v) {
    if (v->items != NULL && v->items != v->inline_buf) {
        v->alloc->free(v->alloc->ctx, v->items);
    }
    v->items = NULL;
    v->count = 0u;
    v->cap = 0u;
}

static inline bool cev_small_id_vec_push_unique(CevSmallIdVec *v, size_t id) {
    if (v->oom) return false;
    for (size_t i = 0u; i < v->count; i++) {
        if (v->items[i] == id) return true;
    }
    if (v->count == v->cap) {
        if (v->cap > (SIZE_MAX / 2u) / sizeof(size_t)) {
            v->oom = true;
            return false;
        }
        size_t new_cap = v->cap * 2u;
        size_t *nb = (size_t *)v->alloc->alloc(v->alloc->ctx, new_cap * sizeof(size_t));
        if (nb == NULL) {
            v->oom = true;
            return false;
        }
        memcpy(nb, v->items, v->count * sizeof(size_t));
        if (v->items != v->inline_buf) {
            v->alloc->free(v->alloc->ctx, v->items);
        }
        v->items = nb;
        v->cap = new_cap;
    }
    v->items[v->count++] = id;
    return true;
}

typedef struct {
    const CevAllocator *alloc;
    const void **slots;
    size_t count;
    size_t cap;
    bool oom;
    const void *inline_slots[128];
} CevPtrHashSet;

static inline void cev_ptr_hash_set_init(CevPtrHashSet *hs, const CevAllocator *alloc) {
    hs->alloc = alloc;
    hs->slots = hs->inline_slots;
    hs->count = 0u;
    hs->cap = 128u;
    hs->oom = false;
    memset((void *)hs->inline_slots, 0, sizeof(hs->inline_slots));
}

static inline void cev_ptr_hash_set_free(CevPtrHashSet *hs) {
    if (hs->slots != NULL && hs->slots != hs->inline_slots) {
        hs->alloc->free(hs->alloc->ctx, (void *)hs->slots);
    }
    hs->slots = NULL;
    hs->count = 0u;
    hs->cap = 0u;
}

static inline size_t cev_ptr_hash_slot(const void *p, size_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (size_t)(h & (uint64_t)mask);
}

/* Returns true if newly inserted, false if already present or OOM (check hs->oom). */
static inline bool cev_ptr_hash_set_insert(CevPtrHashSet *hs, const void *key) {
    if (key == NULL || hs->oom) return false;
    if ((hs->count + 1u) * 2u > hs->cap) {
        if (hs->cap > (SIZE_MAX / 2u) / sizeof(const void *)) {
            hs->oom = true;
            return false;
        }
        size_t new_cap = hs->cap * 2u;
        const void **ns = (const void **)hs->alloc->alloc(hs->alloc->ctx, new_cap * sizeof(const void *));
        if (ns == NULL) {
            hs->oom = true;
            return false;
        }
        memset((void *)ns, 0, new_cap * sizeof(const void *));
        size_t nmask = new_cap - 1u;
        for (size_t i = 0u; i < hs->cap; i++) {
            const void *k = hs->slots[i];
            if (k == NULL) continue;
            size_t idx = cev_ptr_hash_slot(k, nmask);
            while (ns[idx] != NULL) {
                idx = (idx + 1u) & nmask;
            }
            ns[idx] = k;
        }
        if (hs->slots != hs->inline_slots) {
            hs->alloc->free(hs->alloc->ctx, (void *)hs->slots);
        }
        hs->slots = ns;
        hs->cap = new_cap;
    }
    size_t mask = hs->cap - 1u;
    size_t idx = cev_ptr_hash_slot(key, mask);
    while (hs->slots[idx] != NULL) {
        if (hs->slots[idx] == key) return false;
        idx = (idx + 1u) & mask;
    }
    hs->slots[idx] = key;
    hs->count++;
    return true;
}

#endif /* CEV_SEMA_INTERNAL_H */
