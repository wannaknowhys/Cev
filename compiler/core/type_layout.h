#ifndef CEV_TYPE_LAYOUT_H
#define CEV_TYPE_LAYOUT_H

#include "sema.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CEV_LAYOUT_OK = 0,
    CEV_LAYOUT_ERR_INVALID = 1,
    CEV_LAYOUT_ERR_CYCLE = 2,
    CEV_LAYOUT_ERR_OVERFLOW = 3,
    CEV_LAYOUT_ERR_OOM = 4
} CevLayoutStatus;

typedef struct {
    uint64_t size;
    uint64_t align;
} CevTypeLayout;

/*
 * Authoritative C-compatible layout calculator (purely iterative 3-color DFS
 * with declaration-level memoization, O(|V| + |E|), zero recursion stack cap).
 *
 * When alloc is non-NULL, growth beyond the inline stack buffer uses alloc;
 * when alloc is NULL (post-sema lookup where structs/enums are already cached),
 * uses standard malloc/free as a fallback for deeply nested inline arrays.
 */
CevLayoutStatus cev_type_layout(const SemaType *t,
                                const CevAllocator *alloc,
                                CevTypeLayout *out);

/*
 * Iterative value-containment reachability check (O(|V| + |E|), zero depth cap).
 * Used on the error path when a value-recursion cycle is detected so sema can
 * attribute exact field/variant spans.
 */
bool cev_type_contains_by_value(const SemaType *root,
                                SemaTypeKind target_kind,
                                const void *target_decl,
                                const CevAllocator *alloc,
                                bool *out_oom);

bool cev_type_is_zst(const SemaType *t);

const char *cev_layout_status_name(CevLayoutStatus st);

#endif /* CEV_TYPE_LAYOUT_H */
