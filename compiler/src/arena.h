#ifndef CEV_ARENA_H
#define CEV_ARENA_H

#include <stdbool.h>
#include <stddef.h>

typedef struct CevArenaChunk CevArenaChunk;

typedef struct {
    CevArenaChunk *head;
    size_t default_chunk_size;
} CevArena;

typedef struct {
    const char *ptr;
    size_t len;
} CevStr;

bool cev_arena_init(CevArena *arena, size_t default_chunk_size);
void *cev_arena_alloc(CevArena *arena, size_t size, size_t align);
void cev_arena_destroy(CevArena *arena);

CevStr cev_str_from(const char *ptr, size_t len);
bool cev_str_eq(CevStr a, CevStr b);
bool cev_str_eq_cstr(CevStr a, const char *cstr);

#endif /* CEV_ARENA_H */
