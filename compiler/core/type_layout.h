#ifndef CEV_TYPE_LAYOUT_H
#define CEV_TYPE_LAYOUT_H

#include "sema.h"

#include <stdbool.h>
#include <stdint.h>

#define CEV_MAX_STRUCT_ALIGN 4096u

typedef enum {
    CEV_LAYOUT_OK = 0,
    CEV_LAYOUT_ERR_INVALID = 1,
    CEV_LAYOUT_ERR_CYCLE = 2,
    CEV_LAYOUT_ERR_OVERFLOW = 3,
    CEV_LAYOUT_ERR_OOM = 4,
    CEV_LAYOUT_ERR_ALIGN_TOO_SMALL = 5
} CevLayoutStatus;

typedef struct {
    uint64_t size;
    uint64_t align;
} CevTypeLayout;

/*
 * Authoritative layout calculator (purely iterative 3-color DFS with
 * declaration-level memoization, O(|V| + |E|), zero recursion stack cap).
 *
 * Also populates CevStructField.layout_offset, CevStructDecl.ll_is_packed_repr,
 * CevEnumDecl.payload_offset, and CevEnumDecl.ll_is_packed_repr.
 */
CevLayoutStatus cev_type_layout(const SemaType *t,
                                const CevAllocator *alloc,
                                CevTypeLayout *out);

/*
 * Authoritative offset queries (post-layout).
 */
uint64_t cev_struct_field_offset(const CevStructDecl *sd, size_t field_idx);
uint64_t cev_tuple_elem_offset(const SemaType *tup_ty, size_t idx);
uint64_t cev_enum_payload_offset(const CevEnumDecl *ed);

/*
 * True if 't' or any nested by-value type uses explicit packed/align layout
 * (requiring LLVM IR '<{ ... }>' with explicit byte padding in outer aggregates).
 */
bool cev_type_has_custom_layout(const SemaType *t);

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
