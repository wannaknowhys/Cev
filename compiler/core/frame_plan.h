#ifndef CEV_FRAME_PLAN_H
#define CEV_FRAME_PLAN_H

#include "ast.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t size;
    uint64_t align;
} CevLlLayout;

typedef enum {
    CEV_SLOT_ALLOCA_ONLY = 0,
    CEV_SLOT_FRAME_ONLY = 1,
    CEV_SLOT_SHADOW = 2
} CevLocalSlotKind;

typedef struct {
    size_t local_count;
    size_t word_count;
    size_t cut_count;
    size_t loop_count;
    CevLocalSlotKind *local_kinds;   /* [local_count] */
    uint64_t *local_pool_offsets;    /* [local_count], valid for CEV_SLOT_SHADOW */
    uint64_t pool_bytes;
    uint64_t pool_i64_count;
    uint64_t *spill_bits;            /* [cut_count * word_count] */
    uint64_t *reload_bits;           /* [cut_count * word_count] */
    uint64_t *loop_pre_spill_bits;   /* [loop_count * word_count] */
    uint64_t *loop_exit_reload_bits; /* [loop_count * word_count] */
} CevFramePlan;

/* Compute C-compatible byte size and alignment for a resolved Cev type. */
CevLlLayout cev_ll_type_layout(const SemaType *t);

/*
 * Check whether an lvalue expression is rooted at a local variable through
 * struct field projections and array indices (stopping at pointer dereference).
 */
bool cev_is_local_rooted_lvalue(const CevExpr *e,
                                bool *out_has_index,
                                size_t *out_root_local_id);

/*
 * Build the Track 2 slot classification, cut-point spill/reload sets, and
 * First-Fit temporal byte-offset pool layout for a heap-frame function.
 */
bool cev_frame_plan_build(const CevFnDecl *fn,
                          CevArena *arena,
                          CevDiagList *diags,
                          CevFramePlan *out);

bool cev_frame_plan_should_spill(const CevFramePlan *plan, size_t cut_idx, size_t local_id);
bool cev_frame_plan_should_reload(const CevFramePlan *plan, size_t cut_idx, size_t local_id);
bool cev_frame_plan_should_loop_pre_spill(const CevFramePlan *plan, size_t loop_idx, size_t local_id);
bool cev_frame_plan_should_loop_exit_reload(const CevFramePlan *plan, size_t loop_idx, size_t local_id);

#endif /* CEV_FRAME_PLAN_H */
