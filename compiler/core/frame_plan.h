#ifndef CEV_FRAME_PLAN_H
#define CEV_FRAME_PLAN_H

#include "ast.h"
#include "mir.h"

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

typedef enum {
    CEV_BUDGET_PROFILE_DESKTOP = 0, /* 64-bit desktop / workstation / X3D */
    CEV_BUDGET_PROFILE_SERVER,      /* many-core server */
    CEV_BUDGET_PROFILE_EMBEDDED,    /* small-RAM / freestanding embedded */
    CEV_BUDGET_PROFILE_TINY_MCU,    /* ultra-constrained 4-8 KiB stack MCU */
    CEV_BUDGET_PROFILE_COUNT
} CevBudgetProfile;

/*
 * Sparse configuration struct for Track 2 stack vs. heap-frame budgets.
 * Any numeric field set to 0 falls back to the selected profile's default.
 */
typedef struct {
    CevBudgetProfile profile;
    uint64_t shadow_max_slot_size;     /* max byte size for cross-cut SLOT_SHADOW */
    uint64_t alloca_only_max_slot;     /* max byte size for single ALLOCA_ONLY local */
    uint64_t alloca_only_step_budget;  /* max total byte budget for ALLOCA_ONLY per step */
    uint64_t recommended_worker_stack; /* suggested OS thread stack size for runtime */
} CevFrameBudget;

typedef struct {
    MirBlockId from_bb;
    MirBlockId to_bb;
    uint64_t *bits; /* [word_count] */
} CevEdgeAction;

typedef struct {
    size_t local_count;
    size_t word_count;
    size_t cut_count;
    size_t loop_count; /* Populated only when cut_count > 0 and at least one SHADOW local exists. */
    CevFrameBudget resolved_budget;
    uint64_t alloca_only_bytes;
    CevLocalSlotKind *local_kinds;   /* [local_count] */
    uint64_t *local_pool_offsets;    /* [local_count], valid for CEV_SLOT_SHADOW */
    uint64_t pool_bytes;
    uint64_t pool_i64_count;
    uint64_t *spill_bits;            /* [cut_count * word_count] */
    uint64_t *reload_bits;           /* [cut_count * word_count] */
    uint64_t *loop_pre_spill_bits;   /* [loop_count * word_count] */
    uint64_t *loop_exit_reload_bits; /* [loop_count * word_count] */

    /* Exact CFG edge actions for MIR-driven codegen (sorted by (from_bb, to_bb)). */
    CevEdgeAction *edge_spills;
    size_t edge_spill_count;
    CevEdgeAction *edge_reloads;
    size_t edge_reload_count;
} CevFramePlan;

/* Resolve a sparse budget override against the profile table (NULL -> Desktop default). */
CevFrameBudget cev_frame_budget_resolve(const CevFrameBudget *override_or_null);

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
 * Build Track 2 slot classification, cut-point spill/reload sets, CFG loop
 * hoisting/sinking actions, and First-Fit byte-offset pool layout directly
 * from a lowered MirFn.
 */
bool cev_frame_plan_build_mir(const MirFn *mir_fn,
                              const CevFrameBudget *budget_or_null,
                              CevArena *arena,
                              CevDiagList *diags,
                              CevFramePlan *out);

/*
 * Compatibility entry point (lowers AST function to MIR then calls
 * cev_frame_plan_build_mir with default Desktop budget).
 */
bool cev_frame_plan_build(const CevFnDecl *fn,
                          CevArena *arena,
                          CevDiagList *diags,
                          CevFramePlan *out);

bool cev_frame_plan_should_spill(const CevFramePlan *plan, size_t cut_idx, size_t local_id);
bool cev_frame_plan_should_reload(const CevFramePlan *plan, size_t cut_idx, size_t local_id);
bool cev_frame_plan_should_loop_pre_spill(const CevFramePlan *plan, size_t loop_idx, size_t local_id);
bool cev_frame_plan_should_loop_exit_reload(const CevFramePlan *plan, size_t loop_idx, size_t local_id);
const uint64_t *cev_frame_plan_edge_spill_bits(const CevFramePlan *plan, MirBlockId from_bb, MirBlockId to_bb);
const uint64_t *cev_frame_plan_edge_reload_bits(const CevFramePlan *plan, MirBlockId from_bb, MirBlockId to_bb);
bool cev_frame_plan_edge_should_spill(const CevFramePlan *plan, MirBlockId from_bb, MirBlockId to_bb, size_t local_id);
bool cev_frame_plan_edge_should_reload(const CevFramePlan *plan, MirBlockId from_bb, MirBlockId to_bb, size_t local_id);

#endif /* CEV_FRAME_PLAN_H */
