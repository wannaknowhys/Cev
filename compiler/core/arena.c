#include "arena.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define CEV_ARENA_DEFAULT_CHUNK (64u * 1024u)

struct CevArenaChunk {
    CevArenaChunk *next;
    size_t cap;
    size_t used;
    unsigned char data[];
};

static void *default_alloc(void *ctx, size_t size) {
    (void)ctx;
    return malloc(size);
}

static void default_free(void *ctx, void *ptr) {
    (void)ctx;
    free(ptr);
}

static size_t align_up(size_t value, size_t align) {
    size_t mask = align - 1u;
    return (value + mask) & ~mask;
}

bool cev_arena_init(CevArena *arena, size_t default_chunk_size, const CevAllocator *alloc) {
    if (arena == NULL) {
        return false;
    }
    arena->head = NULL;
    arena->default_chunk_size =
        default_chunk_size > 0u ? default_chunk_size : CEV_ARENA_DEFAULT_CHUNK;
    if (alloc != NULL && alloc->alloc != NULL && alloc->free != NULL) {
        arena->allocator = *alloc;
    } else {
        arena->allocator.ctx = NULL;
        arena->allocator.alloc = default_alloc;
        arena->allocator.free = default_free;
    }
    return true;
}

void *cev_arena_alloc(CevArena *arena, size_t size, size_t align) {
    if (arena == NULL) {
        return NULL;
    }
    if (align == 0u) {
        align = 8u;
    }
    if (size == 0u) {
        size = 1u;
    }

    CevArenaChunk *chunk = arena->head;
    if (chunk != NULL) {
        size_t aligned = align_up(chunk->used, align);
        if (aligned <= chunk->cap && size <= chunk->cap - aligned) {
            void *ptr = chunk->data + aligned;
            memset(ptr, 0, size);
            chunk->used = aligned + size;
            return ptr;
        }
    }

    size_t min_cap = size + align;
    size_t cap = arena->default_chunk_size;
    if (min_cap > cap) {
        cap = min_cap;
    }

    if (cap > SIZE_MAX - sizeof(CevArenaChunk)) {
        return NULL;
    }
    CevArenaChunk *next = arena->allocator.alloc(
        arena->allocator.ctx, sizeof(CevArenaChunk) + cap);
    if (next == NULL) {
        return NULL;
    }
    next->next = arena->head;
    next->cap = cap;
    next->used = align_up(0u, align) + size;
    arena->head = next;

    void *ptr = next->data + align_up(0u, align);
    memset(ptr, 0, size);
    return ptr;
}

void cev_arena_destroy(CevArena *arena) {
    if (arena == NULL) {
        return;
    }
    CevArenaChunk *cur = arena->head;
    while (cur != NULL) {
        CevArenaChunk *next = cur->next;
        arena->allocator.free(arena->allocator.ctx, cur);
        cur = next;
    }
    arena->head = NULL;
}

CevStr cev_str_from(const char *ptr, size_t len) {
    CevStr s = {ptr, len};
    return s;
}

bool cev_str_eq(CevStr a, CevStr b) {
    if (a.len != b.len) {
        return false;
    }
    if (a.len == 0u) {
        return true;
    }
    return memcmp(a.ptr, b.ptr, a.len) == 0;
}

bool cev_str_eq_cstr(CevStr a, const char *cstr) {
    if (cstr == NULL) {
        return false;
    }
    size_t len = strlen(cstr);
    if (a.len != len) {
        return false;
    }
    if (len == 0u) {
        return true;
    }
    return memcmp(a.ptr, cstr, len) == 0;
}
