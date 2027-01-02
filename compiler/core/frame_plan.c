#include "frame_plan.h"
#include "type_layout.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FP_LOCAL_UNTOUCHED UINT32_MAX
#define FP_LOCAL_MULTI_BB  (UINT32_MAX - 1u)
#define FP_LOC_FULL_DEF_FIRST 1u
#define FP_LOC_USED_BEFORE_DEF 2u

static uint64_t fp_align_up(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + a - 1u) & ~(a - 1u);
}

static bool fp_mul_overflow(size_t a, size_t b, size_t *out) {
    if (a != 0u && b > SIZE_MAX / a) {
        return true;
    }
    *out = a * b;
    return false;
}

static void *fp_alloc_array(CevArena *arena,
                            CevDiagList *diags,
                            size_t count,
                            size_t elem_size,
                            size_t align) {
    size_t bytes = 0u;
    if (fp_mul_overflow(count, elem_size, &bytes)) {
        if (diags != NULL) diags->oom = true;
        return NULL;
    }
    void *p = cev_arena_alloc(arena, bytes, align);
    if (p == NULL) {
        if (diags != NULL) diags->oom = true;
        return NULL;
    }
    return p;
}

static uint64_t *alloc_zero_bits(CevArena *arena, CevDiagList *diags, size_t count) {
    return (uint64_t *)fp_alloc_array(arena, diags, count, sizeof(uint64_t), sizeof(uint64_t));
}

/* Sparse profile table for Track 2 stack vs. heap-frame budgets. */
static const CevFrameBudget k_budget_profiles[CEV_BUDGET_PROFILE_COUNT] = {
    /* CEV_BUDGET_PROFILE_DESKTOP: 64-bit desktop / workstation / X3D */
    {
        CEV_BUDGET_PROFILE_DESKTOP,
        32u,                   /* shadow_max_slot_size: 32 B */
        32u * 1024u,           /* alloca_only_max_slot: 32 KiB */
        64u * 1024u,           /* alloca_only_step_budget: 64 KiB */
        4u * 1024u * 1024u     /* recommended_worker_stack: 4 MiB */
    },
    /* CEV_BUDGET_PROFILE_SERVER: many-core server */
    {
        CEV_BUDGET_PROFILE_SERVER,
        32u,                   /* shadow_max_slot_size: 32 B */
        16u * 1024u,           /* alloca_only_max_slot: 16 KiB */
        32u * 1024u,           /* alloca_only_step_budget: 32 KiB */
        2u * 1024u * 1024u     /* recommended_worker_stack: 2 MiB */
    },
    /* CEV_BUDGET_PROFILE_EMBEDDED: freestanding / small-RAM embedded */
    {
        CEV_BUDGET_PROFILE_EMBEDDED,
        16u,                   /* shadow_max_slot_size: 16 B */
        256u,                  /* alloca_only_max_slot: 256 B */
        2048u,                 /* alloca_only_step_budget: 2 KiB */
        16u * 1024u            /* recommended_worker_stack: 16 KiB */
    },
    /* CEV_BUDGET_PROFILE_TINY_MCU: ultra-constrained 4-8 KiB stack MCU */
    {
        CEV_BUDGET_PROFILE_TINY_MCU,
        8u,                    /* shadow_max_slot_size: 8 B */
        64u,                   /* alloca_only_max_slot: 64 B */
        512u,                  /* alloca_only_step_budget: 512 B */
        4u * 1024u             /* recommended_worker_stack: 4 KiB */
    }
};

CevFrameBudget cev_frame_budget_resolve(const CevFrameBudget *override_or_null) {
    CevBudgetProfile prof = CEV_BUDGET_PROFILE_DESKTOP;
    if (override_or_null != NULL &&
        (unsigned)override_or_null->profile < (unsigned)CEV_BUDGET_PROFILE_COUNT) {
        prof = override_or_null->profile;
    }
    CevFrameBudget b = k_budget_profiles[prof];
    if (override_or_null != NULL) {
        if (override_or_null->shadow_max_slot_size != 0u) {
            b.shadow_max_slot_size = override_or_null->shadow_max_slot_size;
        }
        if (override_or_null->alloca_only_max_slot != 0u) {
            b.alloca_only_max_slot = override_or_null->alloca_only_max_slot;
        }
        if (override_or_null->alloca_only_step_budget != 0u) {
            b.alloca_only_step_budget = override_or_null->alloca_only_step_budget;
        }
        if (override_or_null->recommended_worker_stack != 0u) {
            b.recommended_worker_stack = override_or_null->recommended_worker_stack;
        }
    }
    if (b.alloca_only_max_slot > b.alloca_only_step_budget) {
        b.alloca_only_max_slot = b.alloca_only_step_budget;
    }
    return b;
}

CevLlLayout cev_ll_type_layout(const SemaType *t) {
    CevTypeLayout tl = { 0u, 1u };
    CevLayoutStatus st = cev_type_layout(t, NULL, &tl);
    if (st != CEV_LAYOUT_OK) {
        fprintf(stderr, "cevc: internal error: type layout failed post-sema (%s)\n",
                cev_layout_status_name(st));
        abort();
    }
    CevLlLayout lo;
    lo.size = tl.size;
    lo.align = tl.align;
    return lo;
}

bool cev_is_local_rooted_lvalue(const CevExpr *e,
                                bool *out_has_index,
                                size_t *out_root_local_id) {
    bool has_idx = false;
    while (e != NULL) {
        if (e->kind == EXPR_IDENT) {
            if (!e->as.ident.is_local) return false;
            if (out_has_index != NULL) *out_has_index = has_idx;
            if (out_root_local_id != NULL) *out_root_local_id = e->as.ident.local_id;
            return true;
        }
        if (e->kind == EXPR_POSTFIX_UNWRAP || e->kind == EXPR_RESULT_LIFT) {
            e = e->as.unary.target;
            continue;
        }
        if (e->kind == EXPR_POSTFIX_FIELD) {
            if (e->as.field.is_enum_val) return false;
            e = e->as.field.target;
            continue;
        }
        if (e->kind == EXPR_POSTFIX_INDEX) {
            if (e->as.index.target->sema_type != NULL &&
                e->as.index.target->sema_type->kind == STY_PTR) {
                return false;
            }
            has_idx = true;
            e = e->as.index.target;
            continue;
        }
        return false;
    }
    return false;
}

static bool bs_test(const uint64_t *bits, size_t idx) {
    return (bits[idx >> 6u] & (UINT64_C(1) << (idx & 63u))) != 0u;
}

static void bs_set(uint64_t *bits, size_t idx) {
    bits[idx >> 6u] |= (UINT64_C(1) << (idx & 63u));
}

static void bs_clear(uint64_t *bits, size_t idx) {
    bits[idx >> 6u] &= ~(UINT64_C(1) << (idx & 63u));
}

static bool bs_or_changed(uint64_t *dst, const uint64_t *src, size_t wc) {
    bool changed = false;
    for (size_t i = 0u; i < wc; i++) {
        uint64_t nv = dst[i] | src[i];
        if (nv != dst[i]) {
            dst[i] = nv;
            changed = true;
        }
    }
    return changed;
}

static bool place_has_deref(const MirPlace *p) {
    for (uint32_t i = 0u; i < p->proj_count; i++) {
        if (p->projs[i].kind == MIR_PROJ_DEREF) return true;
    }
    return false;
}

/*
 * Dual-mode block scanner:
 *  - pass0 == true: tracks per-local block residency and read-before-def so
 *    single-block temporaries can be excluded from cross-block bitsets.
 *  - pass0 == false: populates compact active-local use/def/mod/any_read bits.
 */
typedef struct {
    bool pass0;
    size_t lc;
    uint32_t cur_bb;
    /* Pass 0 state */
    uint32_t *first_bb;
    uint8_t *loc_state;
    /* Pass 1 state */
    const uint32_t *active_id;
    uint64_t *use;
    uint64_t *def;
    uint64_t *mod;
    uint64_t *any_read;
} BlockScanCtx;

static void scan_mark_read(BlockScanCtx *ctx, size_t lid) {
    if (lid >= ctx->lc) return;
    if (ctx->pass0) {
        uint32_t fb = ctx->first_bb[lid];
        if (fb == FP_LOCAL_UNTOUCHED) {
            ctx->first_bb[lid] = ctx->cur_bb;
            ctx->loc_state[lid] |= FP_LOC_USED_BEFORE_DEF;
        } else if (fb != ctx->cur_bb) {
            ctx->first_bb[lid] = FP_LOCAL_MULTI_BB;
        } else if ((ctx->loc_state[lid] & FP_LOC_FULL_DEF_FIRST) == 0u) {
            ctx->loc_state[lid] |= FP_LOC_USED_BEFORE_DEF;
        }
        return;
    }
    uint32_t aid = ctx->active_id[lid];
    if (aid == UINT32_MAX) return;
    bs_set(ctx->any_read, aid);
    if (!bs_test(ctx->def, aid)) {
        bs_set(ctx->use, aid);
    }
}

static void scan_mark_full_write(BlockScanCtx *ctx, size_t lid) {
    if (lid >= ctx->lc) return;
    if (ctx->pass0) {
        uint32_t fb = ctx->first_bb[lid];
        if (fb == FP_LOCAL_UNTOUCHED) {
            ctx->first_bb[lid] = ctx->cur_bb;
            ctx->loc_state[lid] |= FP_LOC_FULL_DEF_FIRST;
        } else if (fb != ctx->cur_bb) {
            ctx->first_bb[lid] = FP_LOCAL_MULTI_BB;
        } else {
            ctx->loc_state[lid] |= FP_LOC_FULL_DEF_FIRST;
        }
        return;
    }
    uint32_t aid = ctx->active_id[lid];
    if (aid == UINT32_MAX) return;
    bs_set(ctx->def, aid);
    bs_set(ctx->mod, aid);
}

static void scan_mark_partial_write(BlockScanCtx *ctx, size_t lid) {
    if (lid >= ctx->lc) return;
    if (ctx->pass0) {
        /* Partial write reads before full def, identical to read for Pass 0. */
        scan_mark_read(ctx, lid);
        return;
    }
    uint32_t aid = ctx->active_id[lid];
    if (aid == UINT32_MAX) return;
    bs_set(ctx->any_read, aid);
    if (!bs_test(ctx->def, aid)) {
        bs_set(ctx->use, aid);
    }
    bs_set(ctx->mod, aid);
}

static void scan_op_read(BlockScanCtx *ctx, const MirOperand *op) {
    if (op->kind == MIR_OP_LOCAL) {
        scan_mark_read(ctx, op->as.local);
    }
}

static void scan_place_indices(BlockScanCtx *ctx, const MirPlace *p) {
    for (uint32_t i = 0u; i < p->proj_count; i++) {
        if (p->projs[i].kind == MIR_PROJ_INDEX) {
            scan_mark_read(ctx, p->projs[i].as.index_local);
        }
    }
}

static void scan_place_read(BlockScanCtx *ctx, const MirPlace *p) {
    scan_mark_read(ctx, p->base);
    scan_place_indices(ctx, p);
}

static void scan_place_write(BlockScanCtx *ctx, const MirPlace *p) {
    scan_place_indices(ctx, p);
    if (p->proj_count == 0u) {
        scan_mark_full_write(ctx, p->base);
    } else if (!place_has_deref(p)) {
        scan_mark_partial_write(ctx, p->base);
    } else {
        /* Writing through a dereferenced pointer reads the pointer local. */
        scan_mark_read(ctx, p->base);
    }
}

static void scan_block_effects(BlockScanCtx *ctx,
                               const MirFn *mir_fn,
                               size_t bi,
                               const MirLocalId *resume_def,
                               const uint32_t *await_head,
                               const uint32_t *await_next) {
    const MirBlock *bb = &mir_fn->blocks[bi];
    ctx->cur_bb = (uint32_t)bi;

    if (resume_def[bi] != MIR_LOCAL_NONE) {
        scan_mark_full_write(ctx, resume_def[bi]);
    }
    for (uint32_t cbi = await_head[bi]; cbi != UINT32_MAX; cbi = await_next[cbi]) {
        const MirTerm *ct = &mir_fn->blocks[cbi].term;
        if (ct->as.await_group.results_buf_local != MIR_LOCAL_NONE) {
            scan_mark_read(ctx, ct->as.await_group.results_buf_local);
        }
        if (ct->as.await_group.is_destruct) {
            for (uint32_t k = 0u; k < ct->as.await_group.branch_count; k++) {
                scan_mark_full_write(ctx, ct->as.await_group.destruct_dsts[k]);
            }
        } else if (ct->as.await_group.dst != MIR_LOCAL_NONE) {
            scan_mark_full_write(ctx, ct->as.await_group.dst);
        }
    }

    for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
        const MirInst *in = &bb->insts[ii];
        switch (in->kind) {
        case MIR_INST_ASSIGN:
            scan_op_read(ctx, &in->as.assign.src);
            scan_place_write(ctx, &in->as.assign.dst);
            break;
        case MIR_INST_MOVE:
            scan_mark_read(ctx, in->as.move_op.src);
            scan_mark_full_write(ctx, in->as.move_op.dst);
            break;
        case MIR_INST_LOAD:
            scan_place_read(ctx, &in->as.load.src);
            scan_mark_full_write(ctx, in->as.load.dst);
            break;
        case MIR_INST_ADDR_OF:
            scan_place_indices(ctx, &in->as.addr_of.src);
            if (place_has_deref(&in->as.addr_of.src)) {
                scan_mark_read(ctx, in->as.addr_of.src.base);
            }
            scan_mark_full_write(ctx, in->as.addr_of.dst);
            break;
        case MIR_INST_UNARY:
            scan_op_read(ctx, &in->as.unary.src);
            scan_mark_full_write(ctx, in->as.unary.dst);
            break;
        case MIR_INST_BINARY:
            scan_op_read(ctx, &in->as.binary.lhs);
            scan_op_read(ctx, &in->as.binary.rhs);
            scan_mark_full_write(ctx, in->as.binary.dst);
            break;
        case MIR_INST_CAST:
            scan_op_read(ctx, &in->as.cast.src);
            scan_mark_full_write(ctx, in->as.cast.dst);
            break;
        case MIR_INST_STRUCT_INIT:
            for (uint32_t k = 0u; k < in->as.struct_init.field_count; k++) {
                scan_op_read(ctx, &in->as.struct_init.fields[k]);
            }
            scan_mark_full_write(ctx, in->as.struct_init.dst);
            break;
        case MIR_INST_ARRAY_INIT:
        case MIR_INST_TUPLE_INIT:
            for (uint32_t k = 0u; k < in->as.array_init.elem_count; k++) {
                scan_op_read(ctx, &in->as.array_init.elems[k]);
            }
            scan_mark_full_write(ctx, in->as.array_init.dst);
            break;
        case MIR_INST_SLICE:
            scan_op_read(ctx, &in->as.slice.base);
            if (in->as.slice.has_lo) scan_op_read(ctx, &in->as.slice.lo);
            if (in->as.slice.has_hi) scan_op_read(ctx, &in->as.slice.hi);
            scan_mark_full_write(ctx, in->as.slice.dst);
            break;
        case MIR_INST_ENUM_INIT:
            if (in->as.enum_init.has_payload) {
                scan_op_read(ctx, &in->as.enum_init.payload);
            }
            scan_mark_full_write(ctx, in->as.enum_init.dst);
            break;
        case MIR_INST_ENUM_TAG:
            scan_op_read(ctx, &in->as.enum_tag.src);
            scan_mark_full_write(ctx, in->as.enum_tag.dst);
            break;
        case MIR_INST_RESULT_CONV:
            scan_op_read(ctx, &in->as.result_conv.src);
            scan_mark_full_write(ctx, in->as.result_conv.dst);
            break;
        case MIR_INST_OPT_IS_NULL:
        case MIR_INST_OPT_UNWRAP:
            scan_op_read(ctx, &in->as.opt_op.src);
            scan_mark_full_write(ctx, in->as.opt_op.dst);
            break;
        case MIR_INST_CALL_SYNC:
            scan_op_read(ctx, &in->as.call_sync.callee);
            for (uint32_t k = 0u; k < in->as.call_sync.arg_count; k++) {
                scan_op_read(ctx, &in->as.call_sync.args[k]);
            }
            if (in->as.call_sync.dst != MIR_LOCAL_NONE) {
                scan_mark_full_write(ctx, in->as.call_sync.dst);
            }
            break;
        case MIR_INST_SPAWN:
            scan_op_read(ctx, &in->as.spawn.callee);
            for (uint32_t k = 0u; k < in->as.spawn.arg_count; k++) {
                scan_op_read(ctx, &in->as.spawn.args[k]);
            }
            break;
        case MIR_INST_BUILTIN:
            for (uint32_t k = 0u; k < in->as.builtin.arg_count; k++) {
                scan_op_read(ctx, &in->as.builtin.args[k]);
            }
            if (in->as.builtin.dst != MIR_LOCAL_NONE) {
                scan_mark_full_write(ctx, in->as.builtin.dst);
            }
            break;
        case MIR_INST_REENTRANT_REPLY:
            if (in->as.reply.has_val) {
                scan_op_read(ctx, &in->as.reply.val);
            }
            break;
        }
    }

    switch (bb->term.kind) {
    case MIR_TERM_COND_BR:
        scan_op_read(ctx, &bb->term.as.cond_br.cond);
        break;
    case MIR_TERM_SWITCH_INT:
        scan_op_read(ctx, &bb->term.as.switch_int.discr);
        break;
    case MIR_TERM_RETURN:
        if (bb->term.as.ret.has_val) {
            scan_op_read(ctx, &bb->term.as.ret.val);
        }
        break;
    case MIR_TERM_SLEEP_MS:
        scan_op_read(ctx, &bb->term.as.sleep_ms.ms);
        break;
    case MIR_TERM_IO_SUBMIT:
        scan_op_read(ctx, &bb->term.as.io_submit.op);
        scan_op_read(ctx, &bb->term.as.io_submit.handle);
        scan_op_read(ctx, &bb->term.as.io_submit.buf);
        scan_op_read(ctx, &bb->term.as.io_submit.len);
        scan_op_read(ctx, &bb->term.as.io_submit.offset);
        break;
    case MIR_TERM_CALL_SUSPEND:
        scan_op_read(ctx, &bb->term.as.call_suspend.callee);
        for (uint32_t k = 0u; k < bb->term.as.call_suspend.arg_count; k++) {
            scan_op_read(ctx, &bb->term.as.call_suspend.args[k]);
        }
        break;
    case MIR_TERM_AWAIT_GROUP:
        for (uint32_t bki = 0u; bki < bb->term.as.await_group.branch_count; bki++) {
            const MirAwaitBranch *br = &bb->term.as.await_group.branches[bki];
            scan_op_read(ctx, &br->callee);
            for (uint32_t k = 0u; k < br->arg_count; k++) {
                scan_op_read(ctx, &br->args[k]);
            }
        }
        break;
    default:
        break;
    }
}

static bool term_is_cut(const MirTerm *t, uint32_t *out_cut_id, MirBlockId *out_resume_bb) {
    if (t->kind == MIR_TERM_YIELD) {
        if (out_cut_id != NULL) *out_cut_id = t->as.yield_term.cut_id;
        if (out_resume_bb != NULL) *out_resume_bb = t->as.yield_term.resume_bb;
        return true;
    }
    if (t->kind == MIR_TERM_SLEEP_MS) {
        if (out_cut_id != NULL) *out_cut_id = t->as.sleep_ms.cut_id;
        if (out_resume_bb != NULL) *out_resume_bb = t->as.sleep_ms.resume_bb;
        return true;
    }
    if (t->kind == MIR_TERM_IO_SUBMIT) {
        if (out_cut_id != NULL) *out_cut_id = t->as.io_submit.cut_id;
        if (out_resume_bb != NULL) *out_resume_bb = t->as.io_submit.resume_bb;
        return true;
    }
    if (t->kind == MIR_TERM_CALL_SUSPEND) {
        if (out_cut_id != NULL) *out_cut_id = t->as.call_suspend.cut_id;
        if (out_resume_bb != NULL) *out_resume_bb = t->as.call_suspend.resume_bb;
        return true;
    }
    if (t->kind == MIR_TERM_AWAIT_GROUP) {
        if (out_cut_id != NULL) *out_cut_id = t->as.await_group.cut_id;
        if (out_resume_bb != NULL) *out_resume_bb = t->as.await_group.resume_bb;
        return true;
    }
    if (t->kind == MIR_TERM_REENTRANT_RECV) {
        if (out_cut_id != NULL) *out_cut_id = t->as.reentrant_recv.cut_id;
        if (out_resume_bb != NULL) *out_resume_bb = t->as.reentrant_recv.resume_bb;
        return true;
    }
    return false;
}

static uint32_t block_succ_count(const MirBlock *bb) {
    const MirTerm *t = &bb->term;
    switch (t->kind) {
    case MIR_TERM_BR:             return 1u;
    case MIR_TERM_COND_BR:        return 2u;
    case MIR_TERM_SWITCH_INT:     return t->as.switch_int.case_count + 1u;
    case MIR_TERM_YIELD:          return 1u;
    case MIR_TERM_SLEEP_MS:       return 1u;
    case MIR_TERM_IO_SUBMIT:      return 1u;
    case MIR_TERM_CALL_SUSPEND:   return 1u;
    case MIR_TERM_AWAIT_GROUP:    return 1u;
    case MIR_TERM_REENTRANT_RECV: return 1u;
    case MIR_TERM_REENTRANT_EXIT:
    case MIR_TERM_RETURN:
    case MIR_TERM_TRAP:
    case MIR_TERM_NONE:           return 0u;
    }
    return 0u;
}

static MirBlockId block_succ_at(const MirBlock *bb, uint32_t idx) {
    const MirTerm *t = &bb->term;
    switch (t->kind) {
    case MIR_TERM_BR:             return t->as.br.target;
    case MIR_TERM_COND_BR:        return (idx == 0u) ? t->as.cond_br.true_bb : t->as.cond_br.false_bb;
    case MIR_TERM_SWITCH_INT:
        if (idx < t->as.switch_int.case_count) {
            return t->as.switch_int.cases[idx].target_bb;
        }
        return t->as.switch_int.default_bb;
    case MIR_TERM_YIELD:          return t->as.yield_term.resume_bb;
    case MIR_TERM_SLEEP_MS:       return t->as.sleep_ms.resume_bb;
    case MIR_TERM_IO_SUBMIT:      return t->as.io_submit.resume_bb;
    case MIR_TERM_CALL_SUSPEND:   return t->as.call_suspend.resume_bb;
    case MIR_TERM_AWAIT_GROUP:    return t->as.await_group.resume_bb;
    case MIR_TERM_REENTRANT_RECV: return t->as.reentrant_recv.resume_bb;
    case MIR_TERM_REENTRANT_EXIT:
    case MIR_TERM_RETURN:
    case MIR_TERM_TRAP:
    case MIR_TERM_NONE:           return MIR_BLOCK_NONE;
    }
    return MIR_BLOCK_NONE;
}

typedef struct {
    size_t local_id;
    uint64_t size;
    uint64_t align;
} SlotPackItem;

static int cmp_slot_desc(const void *pa, const void *pb) {
    const SlotPackItem *a = (const SlotPackItem *)pa;
    const SlotPackItem *b = (const SlotPackItem *)pb;
    if (a->size != b->size) return (a->size > b->size) ? -1 : 1;
    if (a->align != b->align) return (a->align > b->align) ? -1 : 1;
    if (a->local_id != b->local_id) return (a->local_id < b->local_id) ? -1 : 1;
    return 0;
}

typedef struct {
    MirBlockId from_bb;
    MirBlockId to_bb;
} EdgePair;

typedef struct {
    CevEdgeAction *items;
    size_t count;
    size_t cap;
} EdgeActionVec;

static int cmp_edge_action(const void *pa, const void *pb) {
    const CevEdgeAction *a = (const CevEdgeAction *)pa;
    const CevEdgeAction *b = (const CevEdgeAction *)pb;
    if (a->from_bb != b->from_bb) return (a->from_bb < b->from_bb) ? -1 : 1;
    if (a->to_bb != b->to_bb) return (a->to_bb < b->to_bb) ? -1 : 1;
    return 0;
}

static uint64_t *edge_vec_get_or_add(EdgeActionVec *vec,
                                     MirBlockId from_bb,
                                     MirBlockId to_bb,
                                     size_t wc,
                                     CevArena *scratch,
                                     CevArena *out_arena,
                                     CevDiagList *diags) {
    for (size_t i = 0u; i < vec->count; i++) {
        if (vec->items[i].from_bb == from_bb && vec->items[i].to_bb == to_bb) {
            return vec->items[i].bits;
        }
    }
    if (vec->count == vec->cap) {
        size_t ncap = (vec->cap == 0u) ? 8u : vec->cap * 2u;
        if (ncap < vec->cap) {
            if (diags != NULL) diags->oom = true;
            return NULL;
        }
        CevEdgeAction *ni = (CevEdgeAction *)fp_alloc_array(
            scratch, diags, ncap, sizeof(CevEdgeAction), sizeof(void *));
        if (ni == NULL) return NULL;
        if (vec->count > 0u) {
            memcpy(ni, vec->items, vec->count * sizeof(CevEdgeAction));
        }
        vec->items = ni;
        vec->cap = ncap;
    }
    uint64_t *bits = alloc_zero_bits(out_arena, diags, wc);
    if (bits == NULL) return NULL;
    vec->items[vec->count].from_bb = from_bb;
    vec->items[vec->count].to_bb = to_bb;
    vec->items[vec->count].bits = bits;
    vec->count++;
    return bits;
}

static uint32_t chk_intersect(const uint32_t *idom_rpo, uint32_t f1, uint32_t f2) {
    while (f1 != f2) {
        while (f1 > f2) f1 = idom_rpo[f1];
        while (f2 > f1) f2 = idom_rpo[f2];
    }
    return f1;
}

static bool dominates_bb(const uint32_t *rpo_num,
                         const uint32_t *dom_tin,
                         const uint32_t *dom_tout,
                         MirBlockId h,
                         MirBlockId u) {
    uint32_t rh = rpo_num[h];
    uint32_t ru = rpo_num[u];
    if (rh == UINT32_MAX || ru == UINT32_MAX) return false;
    return dom_tin[rh] <= dom_tin[ru] && dom_tout[ru] <= dom_tout[rh];
}

static const uint64_t *find_edge_bits(const CevEdgeAction *items,
                                      size_t count,
                                      MirBlockId from_bb,
                                      MirBlockId to_bb) {
    size_t lo = 0u;
    size_t hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        const CevEdgeAction *e = &items[mid];
        if (e->from_bb < from_bb || (e->from_bb == from_bb && e->to_bb < to_bb)) {
            lo = mid + 1u;
        } else if (e->from_bb > from_bb || e->to_bb > to_bb) {
            hi = mid;
        } else {
            return e->bits;
        }
    }
    return NULL;
}

bool cev_frame_plan_build_mir(const MirFn *mir_fn,
                              const CevFrameBudget *budget_or_null,
                              CevArena *arena,
                              CevDiagList *diags,
                              CevFramePlan *out) {
    if (mir_fn == NULL || arena == NULL || diags == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->resolved_budget = cev_frame_budget_resolve(budget_or_null);

    size_t lc = mir_fn->local_count;
    size_t bc = mir_fn->block_count;
    size_t cc = mir_fn->cut_count;
    size_t wc = (lc + 63u) / 64u;
    if (wc == 0u) wc = 1u;

    out->local_count = lc;
    out->word_count = wc;
    out->cut_count = cc;

    if (lc > 0u) {
        out->local_kinds = (CevLocalSlotKind *)fp_alloc_array(
            arena, diags, lc, sizeof(CevLocalSlotKind), sizeof(void *));
        out->local_pool_offsets = (uint64_t *)fp_alloc_array(
            arena, diags, lc, sizeof(uint64_t), sizeof(uint64_t));
        if (out->local_kinds == NULL || out->local_pool_offsets == NULL) {
            return false;
        }
        for (size_t i = 0u; i < lc; i++) {
            out->local_kinds[i] = CEV_SLOT_ALLOCA_ONLY;
        }
    }

    if (bc == 0u || lc == 0u) {
        return true;
    }
    if (bc >= (size_t)FP_LOCAL_MULTI_BB || lc >= (size_t)UINT32_MAX) {
        diags->oom = true;
        return false;
    }

    /* All transient analysis buffers live in a function-scoped scratch arena. */
    CevArena scratch;
    if (!cev_arena_init(&scratch, 0u, &arena->allocator)) {
        diags->oom = true;
        return false;
    }

    bool ok = false;

    MirBlockId *cut_bb = (cc > 0u)
        ? (MirBlockId *)fp_alloc_array(&scratch, diags, cc, sizeof(MirBlockId), sizeof(MirBlockId))
        : NULL;
    MirBlockId *cut_resume = (cc > 0u)
        ? (MirBlockId *)fp_alloc_array(&scratch, diags, cc, sizeof(MirBlockId), sizeof(MirBlockId))
        : NULL;
    uint32_t *block_cut_id = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    MirLocalId *resume_def = (MirLocalId *)fp_alloc_array(
        &scratch, diags, bc, sizeof(MirLocalId), sizeof(MirLocalId));
    uint32_t *await_head = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *await_tail = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *await_next = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    if (block_cut_id == NULL || resume_def == NULL ||
        await_head == NULL || await_tail == NULL || await_next == NULL ||
        (cc > 0u && (cut_bb == NULL || cut_resume == NULL))) {
        goto cleanup;
    }
    for (size_t bi = 0u; bi < bc; bi++) {
        block_cut_id[bi] = UINT32_MAX;
        resume_def[bi] = MIR_LOCAL_NONE;
        await_head[bi] = UINT32_MAX;
        await_tail[bi] = UINT32_MAX;
        await_next[bi] = UINT32_MAX;
    }
    for (size_t ci = 0u; ci < cc; ci++) {
        cut_bb[ci] = MIR_BLOCK_NONE;
        cut_resume[ci] = MIR_BLOCK_NONE;
    }

    /* Single O(B) pre-scan: map cutpoints, resume_defs, and await_group targets. */
    for (size_t bi = 0u; bi < bc; bi++) {
        const MirBlock *bb = &mir_fn->blocks[bi];
        uint32_t cid = 0u;
        MirBlockId rbb = MIR_BLOCK_NONE;
        if (term_is_cut(&bb->term, &cid, &rbb)) {
            if (cid < cc) {
                cut_bb[cid] = (MirBlockId)bi;
                cut_resume[cid] = rbb;
                block_cut_id[bi] = cid;
            }
            if (rbb < bc) {
                if (bb->term.kind == MIR_TERM_CALL_SUSPEND &&
                    bb->term.as.call_suspend.dst != MIR_LOCAL_NONE) {
                    resume_def[rbb] = bb->term.as.call_suspend.dst;
                } else if (bb->term.kind == MIR_TERM_IO_SUBMIT &&
                           bb->term.as.io_submit.dst != MIR_LOCAL_NONE) {
                    resume_def[rbb] = bb->term.as.io_submit.dst;
                } else if (bb->term.kind == MIR_TERM_REENTRANT_RECV &&
                           bb->term.as.reentrant_recv.dst != MIR_LOCAL_NONE) {
                    resume_def[rbb] = bb->term.as.reentrant_recv.dst;
                } else if (bb->term.kind == MIR_TERM_AWAIT_GROUP) {
                    if (await_head[rbb] == UINT32_MAX) {
                        await_head[rbb] = (uint32_t)bi;
                    } else {
                        await_next[await_tail[rbb]] = (uint32_t)bi;
                    }
                    await_tail[rbb] = (uint32_t)bi;
                }
            }
        }
    }

    /*
     * Pass 0: Exact cross-block local compaction.
     * Any non-param local touched in at most one basic block and never read or
     * partially written before a full write in that block has use[b][u] == 0
     * for every block b, so live_in/live_out[b][u] is identically 0 across the
     * entire CFG and it can never be live across a cutpoint or become SHADOW.
     */
    uint32_t *first_bb = (uint32_t *)fp_alloc_array(
        &scratch, diags, lc, sizeof(uint32_t), sizeof(uint32_t));
    uint8_t *loc_state = (uint8_t *)fp_alloc_array(
        &scratch, diags, lc, sizeof(uint8_t), 1u);
    uint32_t *active_id = (uint32_t *)fp_alloc_array(
        &scratch, diags, lc, sizeof(uint32_t), sizeof(uint32_t));
    if (first_bb == NULL || loc_state == NULL || active_id == NULL) {
        goto cleanup;
    }
    for (size_t u = 0u; u < lc; u++) {
        first_bb[u] = FP_LOCAL_UNTOUCHED;
        active_id[u] = UINT32_MAX;
    }

    BlockScanCtx scan_ctx;
    memset(&scan_ctx, 0, sizeof(scan_ctx));
    scan_ctx.pass0 = true;
    scan_ctx.lc = lc;
    scan_ctx.first_bb = first_bb;
    scan_ctx.loc_state = loc_state;
    for (size_t bi = 0u; bi < bc; bi++) {
        scan_block_effects(&scan_ctx, mir_fn, bi, resume_def, await_head, await_next);
    }

    size_t active_lc = 0u;
    for (size_t u = 0u; u < lc; u++) {
        if (mir_fn->locals[u].kind == MIR_LOCAL_PARAM ||
            first_bb[u] == FP_LOCAL_MULTI_BB ||
            (loc_state[u] & FP_LOC_USED_BEFORE_DEF) != 0u) {
            active_id[u] = (uint32_t)active_lc;
            active_lc++;
        }
    }
    size_t active_wc = (active_lc + 63u) / 64u;

    /* 1-2. Compute per-block compact bitsets and backward liveness fixpoint. */
    uint64_t *bb_use = NULL;
    uint64_t *bb_def = NULL;
    uint64_t *bb_mod = NULL;
    uint64_t *bb_read = NULL;
    uint64_t *live_in = NULL;
    uint64_t *live_out = NULL;
    uint64_t *need_frame = NULL;

    if (active_lc > 0u) {
        size_t mat_words = 0u;
        if (fp_mul_overflow(bc, active_wc, &mat_words)) {
            diags->oom = true;
            goto cleanup;
        }
        bb_use = alloc_zero_bits(&scratch, diags, mat_words);
        bb_def = alloc_zero_bits(&scratch, diags, mat_words);
        bb_mod = alloc_zero_bits(&scratch, diags, mat_words);
        bb_read = alloc_zero_bits(&scratch, diags, mat_words);
        live_in = alloc_zero_bits(&scratch, diags, mat_words);
        live_out = alloc_zero_bits(&scratch, diags, mat_words);
        need_frame = alloc_zero_bits(&scratch, diags, active_wc);
        if (bb_use == NULL || bb_def == NULL || bb_mod == NULL || bb_read == NULL ||
            live_in == NULL || live_out == NULL || need_frame == NULL) {
            goto cleanup;
        }

        scan_ctx.pass0 = false;
        scan_ctx.active_id = active_id;
        for (size_t bi = 0u; bi < bc; bi++) {
            scan_ctx.use = &bb_use[bi * active_wc];
            scan_ctx.def = &bb_def[bi * active_wc];
            scan_ctx.mod = &bb_mod[bi * active_wc];
            scan_ctx.any_read = &bb_read[bi * active_wc];
            scan_block_effects(&scan_ctx, mir_fn, bi, resume_def, await_head, await_next);
        }

        bool changed = true;
        while (changed) {
            changed = false;
            for (size_t bi = bc; bi > 0u; bi--) {
                size_t b = bi - 1u;
                const MirBlock *bb = &mir_fn->blocks[b];
                uint32_t sn = block_succ_count(bb);
                uint64_t *lo = &live_out[b * active_wc];
                for (uint32_t si = 0u; si < sn; si++) {
                    MirBlockId sb = block_succ_at(bb, si);
                    if (sb < bc) {
                        if (bs_or_changed(lo, &live_in[sb * active_wc], active_wc)) {
                            changed = true;
                        }
                    }
                }
                uint64_t *li = &live_in[b * active_wc];
                const uint64_t *u_bits = &bb_use[b * active_wc];
                const uint64_t *d_bits = &bb_def[b * active_wc];
                for (size_t w = 0u; w < active_wc; w++) {
                    uint64_t nv = u_bits[w] | (lo[w] & ~d_bits[w]);
                    if (nv != li[w]) {
                        li[w] = nv;
                        changed = true;
                    }
                }
            }
        }

        /* Union of active locals live across at least one cutpoint. */
        for (size_t ci = 0u; ci < cc; ci++) {
            MirBlockId rbb = cut_resume[ci];
            if (rbb < bc) {
                bs_or_changed(need_frame, &live_in[rbb * active_wc], active_wc);
            }
        }
    }

    /* 3. Classify locals using the sparse target budget table. */
    SlotPackItem *alloca_cands = (SlotPackItem *)fp_alloc_array(
        &scratch, diags, lc, sizeof(SlotPackItem), sizeof(void *));
    SlotPackItem *shadow_items = (SlotPackItem *)fp_alloc_array(
        &scratch, diags, lc, sizeof(SlotPackItem), sizeof(void *));
    uint64_t *force_frame = alloc_zero_bits(&scratch, diags, wc);
    if (alloca_cands == NULL || shadow_items == NULL || force_frame == NULL) {
        goto cleanup;
    }

    for (size_t bi = 0u; bi < bc; bi++) {
        const MirTerm *ct = &mir_fn->blocks[bi].term;
        if (ct->kind == MIR_TERM_AWAIT_GROUP) {
            if (ct->as.await_group.results_buf_local != MIR_LOCAL_NONE) {
                bs_set(force_frame, ct->as.await_group.results_buf_local);
            }
            if (ct->as.await_group.is_any) {
                if (ct->as.await_group.dst != MIR_LOCAL_NONE) {
                    const SemaType *ft0 = ct->as.await_group.branches[0].fn_type;
                    const SemaType *rt = (ft0->kind == STY_REENTRANT) ? ft0->as.reentrant.reply_type : ft0->as.fn.ret_type;
                    if (rt != NULL && cev_ll_type_layout(rt).size > 16u) {
                        bs_set(force_frame, ct->as.await_group.dst);
                    }
                }
            } else if (ct->as.await_group.is_destruct) {
                for (uint32_t k = 0u; k < ct->as.await_group.branch_count; k++) {
                    const SemaType *ftk = ct->as.await_group.branches[k].fn_type;
                    const SemaType *rt = (ftk->kind == STY_REENTRANT) ? ftk->as.reentrant.reply_type : ftk->as.fn.ret_type;
                    if (rt != NULL && cev_ll_type_layout(rt).size > 16u) {
                        bs_set(force_frame, ct->as.await_group.destruct_dsts[k]);
                    }
                }
            } else if (ct->as.await_group.dst != MIR_LOCAL_NONE) {
                for (uint32_t k = 0u; k < ct->as.await_group.branch_count; k++) {
                    const SemaType *ftk = ct->as.await_group.branches[k].fn_type;
                    const SemaType *rt = (ftk->kind == STY_REENTRANT) ? ftk->as.reentrant.reply_type : ftk->as.fn.ret_type;
                    if (rt != NULL && cev_ll_type_layout(rt).size > 16u) {
                        bs_set(force_frame, ct->as.await_group.dst);
                        break;
                    }
                }
            }
        }
    }

    size_t alloca_cand_count = 0u;
    size_t shadow_count = 0u;
    uint64_t alloca_total_bytes = 0u;
    const CevFrameBudget *bud = &out->resolved_budget;

    for (size_t u = 0u; u < lc; u++) {
        const MirLocal *loc = &mir_fn->locals[u];
        if (loc->type == NULL || cev_type_is_zst(loc->type)) {
            out->local_kinds[u] = CEV_SLOT_ALLOCA_ONLY;
            continue;
        }
        CevLlLayout lo = cev_ll_type_layout(loc->type);
        if (lo.size == 0u) {
            out->local_kinds[u] = CEV_SLOT_ALLOCA_ONLY;
            continue;
        }
        if ((loc->flags & MIR_LOCAL_FLAG_ADDR_TAKEN) != 0u || bs_test(force_frame, u)) {
            out->local_kinds[u] = CEV_SLOT_FRAME_ONLY;
            continue;
        }
        bool live_across_cut = (need_frame != NULL && active_id[u] != UINT32_MAX &&
                                bs_test(need_frame, active_id[u]));
        if (live_across_cut) {
            if (lo.size <= bud->shadow_max_slot_size && lo.align <= 8u) {
                out->local_kinds[u] = CEV_SLOT_SHADOW;
                shadow_items[shadow_count].local_id = u;
                shadow_items[shadow_count].size = lo.size;
                shadow_items[shadow_count].align = lo.align;
                shadow_count++;
            } else {
                out->local_kinds[u] = CEV_SLOT_FRAME_ONLY;
            }
        } else {
            if (lo.size > bud->alloca_only_max_slot) {
                out->local_kinds[u] = CEV_SLOT_FRAME_ONLY;
            } else {
                out->local_kinds[u] = CEV_SLOT_ALLOCA_ONLY;
                alloca_cands[alloca_cand_count].local_id = u;
                alloca_cands[alloca_cand_count].size = lo.size;
                alloca_cands[alloca_cand_count].align = lo.align;
                alloca_cand_count++;
                alloca_total_bytes += lo.size;
            }
        }
    }

    /* Enforce per-step ALLOCA_ONLY total budget by demoting largest candidates first. */
    if (alloca_total_bytes > bud->alloca_only_step_budget && alloca_cand_count > 0u) {
        qsort(alloca_cands, alloca_cand_count, sizeof(SlotPackItem), cmp_slot_desc);
        for (size_t i = 0u; i < alloca_cand_count && alloca_total_bytes > bud->alloca_only_step_budget; i++) {
            out->local_kinds[alloca_cands[i].local_id] = CEV_SLOT_FRAME_ONLY;
            alloca_total_bytes -= alloca_cands[i].size;
        }
    }
    out->alloca_only_bytes = alloca_total_bytes;

    /* 4. First-Fit temporal byte-offset compaction for SLOT_SHADOW locals. */
    if (shadow_count > 0u) {
        qsort(shadow_items, shadow_count, sizeof(SlotPackItem), cmp_slot_desc);
        uint64_t pool_end = 0u;
        for (size_t i = 0u; i < shadow_count; i++) {
            size_t ui = shadow_items[i].local_id;
            uint32_t ai = active_id[ui];
            uint64_t sz = shadow_items[i].size;
            uint64_t al = shadow_items[i].align;
            if (al == 0u) al = 1u;

            uint64_t cand = 0u;
            for (;;) {
                cand = fp_align_up(cand, al);
                uint64_t cand_end = cand + sz;
                uint64_t bump_to = cand;
                bool conflict = false;
                for (size_t j = 0u; j < i; j++) {
                    size_t uj = shadow_items[j].local_id;
                    uint64_t oj = out->local_pool_offsets[uj];
                    uint64_t ej = oj + shadow_items[j].size;
                    if (cand_end <= oj || ej <= cand) continue;

                    uint32_t aj = active_id[uj];
                    bool overlap = false;
                    for (size_t ci = 0u; ci < cc; ci++) {
                        MirBlockId rbb = cut_resume[ci];
                        if (rbb < bc &&
                            bs_test(&live_in[rbb * active_wc], ai) &&
                            bs_test(&live_in[rbb * active_wc], aj)) {
                            overlap = true;
                            break;
                        }
                    }
                    if (overlap) {
                        conflict = true;
                        if (ej > bump_to) bump_to = ej;
                    }
                }
                if (!conflict) break;
                cand = bump_to;
            }
            out->local_pool_offsets[ui] = cand;
            if (cand + sz > pool_end) pool_end = cand + sz;
        }
        out->pool_bytes = fp_align_up(pool_end, 8u);
        out->pool_i64_count = out->pool_bytes / 8u;
    }

    /* Early bypass: without cutpoints or shadow locals, no spill/reload/loop hoisting applies. */
    if (cc == 0u || shadow_count == 0u) {
        out->loop_count = 0u;
        ok = true;
        goto cleanup;
    }

    /* 5-6. Cut-free forward dirty analysis & initial per-cut spill/reload sets. */
    size_t mat_words = 0u;
    size_t cut_words = 0u;
    if (fp_mul_overflow(bc, active_wc, &mat_words) ||
        fp_mul_overflow(cc, wc, &cut_words)) {
        diags->oom = true;
        goto cleanup;
    }
    uint64_t *dirty_in = alloc_zero_bits(&scratch, diags, mat_words);
    uint64_t *dirty_out = alloc_zero_bits(&scratch, diags, mat_words);
    if (dirty_in == NULL || dirty_out == NULL) {
        goto cleanup;
    }

    for (size_t u = 0u; u < lc; u++) {
        if (mir_fn->locals[u].kind == MIR_LOCAL_PARAM && active_id[u] != UINT32_MAX) {
            bs_set(&dirty_in[0], active_id[u]);
        }
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t b = 0u; b < bc; b++) {
            uint64_t *di = &dirty_in[b * active_wc];
            uint64_t *do_ = &dirty_out[b * active_wc];
            const uint64_t *m = &bb_mod[b * active_wc];
            for (size_t w = 0u; w < active_wc; w++) {
                uint64_t nv = di[w] | m[w];
                if (nv != do_[w]) {
                    do_[w] = nv;
                    changed = true;
                }
            }
            const MirBlock *bb = &mir_fn->blocks[b];
            if (!term_is_cut(&bb->term, NULL, NULL)) {
                uint32_t sn = block_succ_count(bb);
                for (uint32_t si = 0u; si < sn; si++) {
                    MirBlockId sb = block_succ_at(bb, si);
                    if (sb < bc && bs_or_changed(&dirty_in[sb * active_wc], do_, active_wc)) {
                        changed = true;
                    }
                }
            }
        }
    }

    out->spill_bits = alloc_zero_bits(arena, diags, cut_words);
    out->reload_bits = alloc_zero_bits(arena, diags, cut_words);
    if (out->spill_bits == NULL || out->reload_bits == NULL) {
        goto cleanup;
    }

    for (size_t ci = 0u; ci < cc; ci++) {
        MirBlockId cbb = cut_bb[ci];
        MirBlockId rbb = cut_resume[ci];
        if (cbb >= bc || rbb >= bc) continue;
        const uint64_t *rbb_live = &live_in[rbb * active_wc];
        const uint64_t *cbb_dirty = &dirty_out[cbb * active_wc];
        uint64_t *sp_row = &out->spill_bits[ci * wc];
        uint64_t *rl_row = &out->reload_bits[ci * wc];
        for (size_t si = 0u; si < shadow_count; si++) {
            size_t u = shadow_items[si].local_id;
            uint32_t a = active_id[u];
            if (bs_test(rbb_live, a)) {
                bs_set(rl_row, u);
                if (bs_test(cbb_dirty, a)) {
                    bs_set(sp_row, u);
                }
            }
        }
    }

    /*
     * 7. Natural loop detection via iterative DFS + sparse CSR predecessors +
     *    Cooper-Harvey-Kennedy iterative dominator tree + O(1) Euler dominance.
     */
    uint32_t *dfs_node = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *dfs_si = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    uint8_t *dfs_state = (uint8_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint8_t), 1u);
    MirBlockId *post_order = (MirBlockId *)fp_alloc_array(
        &scratch, diags, bc, sizeof(MirBlockId), sizeof(MirBlockId));
    if (dfs_node == NULL || dfs_si == NULL || dfs_state == NULL || post_order == NULL) {
        goto cleanup;
    }

    size_t sp = 0u;
    size_t post_cnt = 0u;
    bool has_back_edge = false;
    dfs_state[0] = 1u;
    dfs_node[sp] = 0u;
    dfs_si[sp] = 0u;
    sp++;
    while (sp > 0u) {
        uint32_t u = dfs_node[sp - 1u];
        uint32_t si = dfs_si[sp - 1u];
        const MirBlock *bb = &mir_fn->blocks[u];
        uint32_t sn = block_succ_count(bb);
        if (si < sn) {
            dfs_si[sp - 1u] = si + 1u;
            MirBlockId v = block_succ_at(bb, si);
            if (v >= bc) continue;
            if (dfs_state[v] == 0u) {
                dfs_state[v] = 1u;
                dfs_node[sp] = v;
                dfs_si[sp] = 0u;
                sp++;
            } else if (dfs_state[v] == 1u) {
                has_back_edge = true;
            }
        } else {
            dfs_state[u] = 2u;
            post_order[post_cnt++] = (MirBlockId)u;
            sp--;
        }
    }

    /* Early bypass: an acyclic reachable CFG cannot contain any natural loops. */
    if (!has_back_edge) {
        out->loop_count = 0u;
        ok = true;
        goto cleanup;
    }

    size_t reach_count = post_cnt;
    MirBlockId *rpo_order = (MirBlockId *)fp_alloc_array(
        &scratch, diags, reach_count, sizeof(MirBlockId), sizeof(MirBlockId));
    uint32_t *rpo_num = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    if (rpo_order == NULL || rpo_num == NULL) {
        goto cleanup;
    }
    for (size_t b = 0u; b < bc; b++) {
        rpo_num[b] = UINT32_MAX;
    }
    for (size_t ri = 0u; ri < reach_count; ri++) {
        MirBlockId b = post_order[reach_count - 1u - ri];
        rpo_order[ri] = b;
        rpo_num[b] = (uint32_t)ri;
    }

    /* Build deduplicated sparse CSR predecessors (ascending predecessor block order). */
    uint32_t *pred_off = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc + 1u, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *pred_cur = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *last_src = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    if (pred_off == NULL || pred_cur == NULL || last_src == NULL) {
        goto cleanup;
    }
    for (size_t b = 0u; b < bc; b++) last_src[b] = UINT32_MAX;

    size_t total_edges = 0u;
    for (size_t u = 0u; u < bc; u++) {
        if (rpo_num[u] == UINT32_MAX) continue;
        const MirBlock *bb = &mir_fn->blocks[u];
        uint32_t sn = block_succ_count(bb);
        for (uint32_t si = 0u; si < sn; si++) {
            MirBlockId v = block_succ_at(bb, si);
            if (v >= bc || last_src[v] == (uint32_t)u) continue;
            last_src[v] = (uint32_t)u;
            pred_cur[v]++;
            total_edges++;
        }
    }
    if (total_edges > (size_t)UINT32_MAX) {
        diags->oom = true;
        goto cleanup;
    }
    pred_off[0] = 0u;
    for (size_t b = 0u; b < bc; b++) {
        pred_off[b + 1u] = pred_off[b] + pred_cur[b];
        pred_cur[b] = pred_off[b];
        last_src[b] = UINT32_MAX;
    }

    MirBlockId *pred_data = (MirBlockId *)fp_alloc_array(
        &scratch, diags, total_edges > 0u ? total_edges : 1u,
        sizeof(MirBlockId), sizeof(MirBlockId));
    if (pred_data == NULL) {
        goto cleanup;
    }
    for (size_t u = 0u; u < bc; u++) {
        if (rpo_num[u] == UINT32_MAX) continue;
        const MirBlock *bb = &mir_fn->blocks[u];
        uint32_t sn = block_succ_count(bb);
        for (uint32_t si = 0u; si < sn; si++) {
            MirBlockId v = block_succ_at(bb, si);
            if (v >= bc || last_src[v] == (uint32_t)u) continue;
            last_src[v] = (uint32_t)u;
            pred_data[pred_cur[v]++] = (MirBlockId)u;
        }
    }

    /* Cooper-Harvey-Kennedy iterative dominators in RPO index space. */
    uint32_t *idom_rpo = (uint32_t *)fp_alloc_array(
        &scratch, diags, reach_count, sizeof(uint32_t), sizeof(uint32_t));
    if (idom_rpo == NULL) {
        goto cleanup;
    }
    for (size_t ri = 0u; ri < reach_count; ri++) idom_rpo[ri] = UINT32_MAX;
    idom_rpo[0] = 0u;

    changed = true;
    while (changed) {
        changed = false;
        for (size_t ri = 1u; ri < reach_count; ri++) {
            MirBlockId b = rpo_order[ri];
            uint32_t new_idom = UINT32_MAX;
            uint32_t p_start = pred_off[b];
            uint32_t p_end = pred_off[b + 1u];
            for (uint32_t pe = p_start; pe < p_end; pe++) {
                uint32_t pr = rpo_num[pred_data[pe]];
                if (idom_rpo[pr] == UINT32_MAX) continue;
                if (new_idom == UINT32_MAX) {
                    new_idom = pr;
                } else {
                    new_idom = chk_intersect(idom_rpo, pr, new_idom);
                }
            }
            if (new_idom != UINT32_MAX && idom_rpo[ri] != new_idom) {
                idom_rpo[ri] = new_idom;
                changed = true;
            }
        }
    }

    /* Build dominator-tree CSR children and iterative Euler tour for O(1) dominance queries. */
    uint32_t *dom_child_off = (uint32_t *)fp_alloc_array(
        &scratch, diags, reach_count + 1u, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *dom_child_cur = (uint32_t *)fp_alloc_array(
        &scratch, diags, reach_count, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *dom_child_data = (uint32_t *)fp_alloc_array(
        &scratch, diags, reach_count, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *dom_tin = (uint32_t *)fp_alloc_array(
        &scratch, diags, reach_count, sizeof(uint32_t), sizeof(uint32_t));
    uint32_t *dom_tout = (uint32_t *)fp_alloc_array(
        &scratch, diags, reach_count, sizeof(uint32_t), sizeof(uint32_t));
    if (dom_child_off == NULL || dom_child_cur == NULL || dom_child_data == NULL ||
        dom_tin == NULL || dom_tout == NULL) {
        goto cleanup;
    }
    for (size_t ri = 1u; ri < reach_count; ri++) {
        dom_child_cur[idom_rpo[ri]]++;
    }
    dom_child_off[0] = 0u;
    for (size_t ri = 0u; ri < reach_count; ri++) {
        dom_child_off[ri + 1u] = dom_child_off[ri] + dom_child_cur[ri];
        dom_child_cur[ri] = dom_child_off[ri];
    }
    for (size_t ri = 1u; ri < reach_count; ri++) {
        dom_child_data[dom_child_cur[idom_rpo[ri]]++] = (uint32_t)ri;
    }

    uint32_t euler_t = 0u;
    sp = 0u;
    dom_tin[0] = euler_t++;
    dfs_node[sp] = 0u;
    dfs_si[sp] = dom_child_off[0];
    sp++;
    while (sp > 0u) {
        uint32_t ri = dfs_node[sp - 1u];
        uint32_t ci = dfs_si[sp - 1u];
        if (ci < dom_child_off[ri + 1u]) {
            dfs_si[sp - 1u] = ci + 1u;
            uint32_t ch = dom_child_data[ci];
            dom_tin[ch] = euler_t++;
            dfs_node[sp] = ch;
            dfs_si[sp] = dom_child_off[ch];
            sp++;
        } else {
            dom_tout[ri] = euler_t;
            sp--;
        }
    }

    /* Collect unique natural loop headers in ascending block order (matches AST while order). */
    uint8_t *is_header = (uint8_t *)fp_alloc_array(&scratch, diags, bc, sizeof(uint8_t), 1u);
    if (is_header == NULL) {
        goto cleanup;
    }
    size_t loop_count = 0u;
    for (size_t h = 0u; h < bc; h++) {
        if (rpo_num[h] == UINT32_MAX) continue;
        uint32_t p_start = pred_off[h];
        uint32_t p_end = pred_off[h + 1u];
        for (uint32_t pe = p_start; pe < p_end; pe++) {
            if (dominates_bb(rpo_num, dom_tin, dom_tout, (MirBlockId)h, pred_data[pe])) {
                is_header[h] = 1u;
                loop_count++;
                break;
            }
        }
    }

    out->loop_count = loop_count;
    if (loop_count == 0u) {
        ok = true;
        goto cleanup;
    }

    size_t loop_words = 0u;
    if (fp_mul_overflow(loop_count, wc, &loop_words)) {
        diags->oom = true;
        goto cleanup;
    }
    out->loop_pre_spill_bits = alloc_zero_bits(arena, diags, loop_words);
    out->loop_exit_reload_bits = alloc_zero_bits(arena, diags, loop_words);
    uint32_t *loop_stamp = (uint32_t *)fp_alloc_array(
        &scratch, diags, bc, sizeof(uint32_t), sizeof(uint32_t));
    MirBlockId *loop_nodes = (MirBlockId *)fp_alloc_array(
        &scratch, diags, bc, sizeof(MirBlockId), sizeof(MirBlockId));
    uint32_t *loop_cuts = (uint32_t *)fp_alloc_array(
        &scratch, diags, cc, sizeof(uint32_t), sizeof(uint32_t));
    EdgePair *loop_exits = (EdgePair *)fp_alloc_array(
        &scratch, diags, total_edges > 0u ? total_edges : 1u,
        sizeof(EdgePair), sizeof(MirBlockId));
    uint64_t *l_mod = alloc_zero_bits(&scratch, diags, active_wc);
    uint64_t *l_read = alloc_zero_bits(&scratch, diags, active_wc);
    uint64_t *l_cuts_live = alloc_zero_bits(&scratch, diags, active_wc);
    uint64_t *l_pre_dirty = alloc_zero_bits(&scratch, diags, active_wc);
    if (out->loop_pre_spill_bits == NULL || out->loop_exit_reload_bits == NULL ||
        loop_stamp == NULL || loop_nodes == NULL || loop_cuts == NULL || loop_exits == NULL ||
        l_mod == NULL || l_read == NULL || l_cuts_live == NULL || l_pre_dirty == NULL) {
        goto cleanup;
    }

    EdgeActionVec edge_spills = { NULL, 0u, 0u };
    EdgeActionVec edge_reloads = { NULL, 0u, 0u };
    uint32_t cur_stamp = 0u;
    size_t lidx = 0u;

    for (size_t h = 0u; h < bc; h++) {
        if (!is_header[h]) continue;
        cur_stamp++;

        /* Reconstruct natural loop body via reverse BFS over sparse CSR predecessors. */
        size_t node_cnt = 0u;
        loop_stamp[h] = cur_stamp;
        loop_nodes[node_cnt++] = (MirBlockId)h;

        uint32_t hp_start = pred_off[h];
        uint32_t hp_end = pred_off[h + 1u];
        for (uint32_t pe = hp_start; pe < hp_end; pe++) {
            MirBlockId tail = pred_data[pe];
            if (dominates_bb(rpo_num, dom_tin, dom_tout, (MirBlockId)h, tail) &&
                loop_stamp[tail] != cur_stamp) {
                loop_stamp[tail] = cur_stamp;
                loop_nodes[node_cnt++] = tail;
            }
        }
        size_t qh = 1u; /* Index 0 is header h; never walk backward past header. */
        while (qh < node_cnt) {
            MirBlockId cur = loop_nodes[qh++];
            uint32_t p_start = pred_off[cur];
            uint32_t p_end = pred_off[cur + 1u];
            for (uint32_t pe = p_start; pe < p_end; pe++) {
                MirBlockId p = pred_data[pe];
                if (loop_stamp[p] != cur_stamp) {
                    loop_stamp[p] = cur_stamp;
                    loop_nodes[node_cnt++] = p;
                }
            }
        }

        memset(l_mod, 0, active_wc * sizeof(uint64_t));
        memset(l_read, 0, active_wc * sizeof(uint64_t));
        memset(l_cuts_live, 0, active_wc * sizeof(uint64_t));
        memset(l_pre_dirty, 0, active_wc * sizeof(uint64_t));

        size_t loop_cut_cnt = 0u;
        for (size_t ni = 0u; ni < node_cnt; ni++) {
            MirBlockId b = loop_nodes[ni];
            bs_or_changed(l_mod, &bb_mod[b * active_wc], active_wc);
            bs_or_changed(l_read, &bb_read[b * active_wc], active_wc);
            uint32_t cid = block_cut_id[b];
            if (cid != UINT32_MAX) {
                loop_cuts[loop_cut_cnt++] = cid;
                MirBlockId rbb = cut_resume[cid];
                if (rbb < bc) {
                    bs_or_changed(l_cuts_live, &live_in[rbb * active_wc], active_wc);
                }
            }
        }

        if (loop_cut_cnt > 0u) {
            /* Gather dirty bits from preheader edges entering h from outside the loop. */
            for (uint32_t pe = hp_start; pe < hp_end; pe++) {
                MirBlockId p = pred_data[pe];
                if (loop_stamp[p] != cur_stamp &&
                    !term_is_cut(&mir_fn->blocks[p].term, NULL, NULL)) {
                    bs_or_changed(l_pre_dirty, &dirty_out[p * active_wc], active_wc);
                }
            }

            /* Pre-collect deduplicated loop exit edges once per loop. */
            size_t loop_exit_cnt = 0u;
            for (size_t ni = 0u; ni < node_cnt; ni++) {
                MirBlockId b = loop_nodes[ni];
                const MirBlock *bb = &mir_fn->blocks[b];
                uint32_t sn = block_succ_count(bb);
                for (uint32_t si = 0u; si < sn; si++) {
                    MirBlockId dst = block_succ_at(bb, si);
                    if (dst < bc && loop_stamp[dst] != cur_stamp) {
                        bool dup = false;
                        for (size_t k = loop_exit_cnt; k > 0u && loop_exits[k - 1u].from_bb == b; k--) {
                            if (loop_exits[k - 1u].to_bb == dst) {
                                dup = true;
                                break;
                            }
                        }
                        if (!dup) {
                            loop_exits[loop_exit_cnt].from_bb = b;
                            loop_exits[loop_exit_cnt].to_bb = dst;
                            loop_exit_cnt++;
                        }
                    }
                }
            }

            uint64_t *pre_sp = &out->loop_pre_spill_bits[lidx * wc];
            uint64_t *ex_rl = &out->loop_exit_reload_bits[lidx * wc];

            for (size_t si = 0u; si < shadow_count; si++) {
                size_t u = shadow_items[si].local_id;
                uint32_t a = active_id[u];
                if (!bs_test(l_cuts_live, a)) continue;
                if (bs_test(l_mod, a)) continue;

                /* Loop-invariant shadow variable: hoist spill to preheader edges if still spilled in loop. */
                bool needs_spill_in_loop = false;
                for (size_t ci = 0u; ci < loop_cut_cnt; ci++) {
                    if (bs_test(&out->spill_bits[loop_cuts[ci] * wc], u)) {
                        needs_spill_in_loop = true;
                        break;
                    }
                }
                if (needs_spill_in_loop && bs_test(l_pre_dirty, a)) {
                    bs_set(pre_sp, u);
                    for (uint32_t pe = hp_start; pe < hp_end; pe++) {
                        MirBlockId p = pred_data[pe];
                        if (loop_stamp[p] != cur_stamp) {
                            uint64_t *eb = edge_vec_get_or_add(
                                &edge_spills, p, (MirBlockId)h, wc, &scratch, arena, diags);
                            if (eb == NULL) goto cleanup;
                            bs_set(eb, u);
                        }
                    }
                }
                for (size_t ci = 0u; ci < loop_cut_cnt; ci++) {
                    bs_clear(&out->spill_bits[loop_cuts[ci] * wc], u);
                }

                /* Pure-cold shadow variable (neither read nor written in loop): sink reload to all exit edges. */
                if (!bs_test(l_read, a)) {
                    for (size_t ci = 0u; ci < loop_cut_cnt; ci++) {
                        bs_clear(&out->reload_bits[loop_cuts[ci] * wc], u);
                    }
                    for (size_t ei = 0u; ei < loop_exit_cnt; ei++) {
                        MirBlockId b = loop_exits[ei].from_bb;
                        MirBlockId dst = loop_exits[ei].to_bb;
                        if (bs_test(&live_in[dst * active_wc], a)) {
                            bs_set(ex_rl, u);
                            uint64_t *eb = edge_vec_get_or_add(
                                &edge_reloads, b, dst, wc, &scratch, arena, diags);
                            if (eb == NULL) goto cleanup;
                            bs_set(eb, u);
                        }
                    }
                }
            }
        }
        lidx++;
    }

    /* Sort edge action tables and publish exact-sized copies into caller's arena. */
    if (edge_spills.count > 0u) {
        if (edge_spills.count > 1u) {
            qsort(edge_spills.items, edge_spills.count, sizeof(CevEdgeAction), cmp_edge_action);
        }
        out->edge_spills = (CevEdgeAction *)fp_alloc_array(
            arena, diags, edge_spills.count, sizeof(CevEdgeAction), sizeof(void *));
        if (out->edge_spills == NULL) goto cleanup;
        memcpy(out->edge_spills, edge_spills.items, edge_spills.count * sizeof(CevEdgeAction));
        out->edge_spill_count = edge_spills.count;
    }
    if (edge_reloads.count > 0u) {
        if (edge_reloads.count > 1u) {
            qsort(edge_reloads.items, edge_reloads.count, sizeof(CevEdgeAction), cmp_edge_action);
        }
        out->edge_reloads = (CevEdgeAction *)fp_alloc_array(
            arena, diags, edge_reloads.count, sizeof(CevEdgeAction), sizeof(void *));
        if (out->edge_reloads == NULL) goto cleanup;
        memcpy(out->edge_reloads, edge_reloads.items, edge_reloads.count * sizeof(CevEdgeAction));
        out->edge_reload_count = edge_reloads.count;
    }

    ok = true;

cleanup:
    cev_arena_destroy(&scratch);
    return ok;
}

bool cev_frame_plan_build(const CevFnDecl *fn,
                          CevArena *arena,
                          CevDiagList *diags,
                          CevFramePlan *out) {
    if (fn == NULL || arena == NULL || diags == NULL || out == NULL) {
        return false;
    }
    MirFn mir_fn;
    if (!cev_mir_lower_fn(fn, arena, diags, &mir_fn)) {
        return false;
    }
    return cev_frame_plan_build_mir(&mir_fn, NULL, arena, diags, out);
}

bool cev_frame_plan_should_spill(const CevFramePlan *plan, size_t cut_idx, size_t local_id) {
    if (plan == NULL || plan->spill_bits == NULL ||
        cut_idx >= plan->cut_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(&plan->spill_bits[cut_idx * plan->word_count], local_id);
}

bool cev_frame_plan_should_reload(const CevFramePlan *plan, size_t cut_idx, size_t local_id) {
    if (plan == NULL || plan->reload_bits == NULL ||
        cut_idx >= plan->cut_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(&plan->reload_bits[cut_idx * plan->word_count], local_id);
}

bool cev_frame_plan_should_loop_pre_spill(const CevFramePlan *plan, size_t loop_idx, size_t local_id) {
    if (plan == NULL || plan->loop_pre_spill_bits == NULL ||
        loop_idx >= plan->loop_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(&plan->loop_pre_spill_bits[loop_idx * plan->word_count], local_id);
}

bool cev_frame_plan_should_loop_exit_reload(const CevFramePlan *plan, size_t loop_idx, size_t local_id) {
    if (plan == NULL || plan->loop_exit_reload_bits == NULL ||
        loop_idx >= plan->loop_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(&plan->loop_exit_reload_bits[loop_idx * plan->word_count], local_id);
}

const uint64_t *cev_frame_plan_edge_spill_bits(const CevFramePlan *plan,
                                               MirBlockId from_bb,
                                               MirBlockId to_bb) {
    if (plan == NULL || plan->edge_spill_count == 0u || plan->edge_spills == NULL) {
        return NULL;
    }
    return find_edge_bits(plan->edge_spills, plan->edge_spill_count, from_bb, to_bb);
}

const uint64_t *cev_frame_plan_edge_reload_bits(const CevFramePlan *plan,
                                                MirBlockId from_bb,
                                                MirBlockId to_bb) {
    if (plan == NULL || plan->edge_reload_count == 0u || plan->edge_reloads == NULL) {
        return NULL;
    }
    return find_edge_bits(plan->edge_reloads, plan->edge_reload_count, from_bb, to_bb);
}

bool cev_frame_plan_edge_should_spill(const CevFramePlan *plan,
                                      MirBlockId from_bb,
                                      MirBlockId to_bb,
                                      size_t local_id) {
    if (plan == NULL || local_id >= plan->local_count) return false;
    const uint64_t *bits = cev_frame_plan_edge_spill_bits(plan, from_bb, to_bb);
    return (bits != NULL) && bs_test(bits, local_id);
}

bool cev_frame_plan_edge_should_reload(const CevFramePlan *plan,
                                       MirBlockId from_bb,
                                       MirBlockId to_bb,
                                       size_t local_id) {
    if (plan == NULL || local_id >= plan->local_count) return false;
    const uint64_t *bits = cev_frame_plan_edge_reload_bits(plan, from_bb, to_bb);
    return (bits != NULL) && bs_test(bits, local_id);
}
