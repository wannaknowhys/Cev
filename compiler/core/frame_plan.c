#include "frame_plan.h"

#include <stdlib.h>
#include <string.h>

static uint64_t fp_align_up(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + a - 1u) & ~(a - 1u);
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
    CevLlLayout lo = { 0u, 1u };
    if (t == NULL) return lo;
    switch (t->kind) {
    case STY_VOID:
        return lo;
    case STY_BOOL:
        lo.size = 1u;
        lo.align = 1u;
        return lo;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            lo.size = 8u;
            lo.align = 8u;
        } else {
            lo.size = (uint64_t)(t->as.int_ty.bits / 8u);
            lo.align = lo.size;
        }
        return lo;
    case STY_FLOAT:
        lo.size = (uint64_t)(t->as.float_ty.bits / 8u);
        lo.align = lo.size;
        return lo;
    case STY_PTR:
    case STY_FN:
    case STY_NULL:
    case STY_UNTYPED_DOT_VARIANT:
        lo.size = 8u;
        lo.align = 8u;
        return lo;
    case STY_STR:
    case STY_SLICE:
    case STY_UNTYPED_EMPTY_SLICE:
        lo.size = 16u;
        lo.align = 8u;
        return lo;
    case STY_ARRAY: {
        CevLlLayout el = cev_ll_type_layout(t->as.array.elem);
        lo.align = el.align;
        lo.size = fp_align_up(el.size, el.align) * t->as.array.len;
        return lo;
    }
    case STY_STRUCT: {
        const CevStructDecl *sd = t->as.strct.decl;
        uint64_t off = 0u;
        uint64_t max_a = 1u;
        for (size_t i = 0u; i < sd->field_count; i++) {
            CevLlLayout fl = cev_ll_type_layout(sd->fields[i].resolved_type);
            if (fl.align > max_a) max_a = fl.align;
            off = fp_align_up(off, fl.align);
            off += fl.size;
        }
        lo.align = max_a;
        lo.size = (sd->field_count == 0u) ? 1u : fp_align_up(off, max_a);
        return lo;
    }
    case STY_ENUM: {
        const CevEnumDecl *ed = t->as.enm.decl;
        CevLlLayout tl = cev_ll_type_layout(ed->resolved_tag_type);
        if (!ed->has_payload) return tl;
        uint64_t max_p = 1u;
        uint64_t max_a = tl.align;
        for (size_t i = 0u; i < ed->variant_count; i++) {
            if (ed->variants[i].resolved_payload == NULL) continue;
            CevLlLayout pl = cev_ll_type_layout(ed->variants[i].resolved_payload);
            if (pl.size > max_p) max_p = pl.size;
            if (pl.align > max_a) max_a = pl.align;
        }
        uint64_t pay_off = fp_align_up(tl.size, max_a);
        lo.align = max_a;
        lo.size = fp_align_up(pay_off + max_p, max_a);
        return lo;
    }
    case STY_UNTYPED_INT:
    case STY_UNTYPED_CHAR:
    case STY_UNTYPED_FLOAT:
        lo.size = 8u;
        lo.align = 8u;
        return lo;
    }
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

static bool bs_and_changed(uint64_t *dst, const uint64_t *src, size_t wc) {
    bool changed = false;
    for (size_t i = 0u; i < wc; i++) {
        uint64_t nv = dst[i] & src[i];
        if (nv != dst[i]) {
            dst[i] = nv;
            changed = true;
        }
    }
    return changed;
}

static uint64_t *alloc_zero_bits(CevArena *arena, CevDiagList *diags, size_t count) {
    uint64_t *p = cev_arena_alloc(arena, count * sizeof(uint64_t), sizeof(uint64_t));
    if (p == NULL) {
        if (diags != NULL) diags->oom = true;
        return NULL;
    }
    memset(p, 0, count * sizeof(uint64_t));
    return p;
}

static bool place_has_deref(const MirPlace *p) {
    for (uint32_t i = 0u; i < p->proj_count; i++) {
        if (p->projs[i].kind == MIR_PROJ_DEREF) return true;
    }
    return false;
}

static void mark_read(uint64_t *use, const uint64_t *def, uint64_t *any_read,
                      size_t lid, size_t local_count) {
    if (lid >= local_count) return;
    bs_set(any_read, lid);
    if (!bs_test(def, lid)) {
        bs_set(use, lid);
    }
}

static void mark_full_write(uint64_t *def, uint64_t *mod, size_t lid, size_t local_count) {
    if (lid >= local_count) return;
    bs_set(def, lid);
    bs_set(mod, lid);
}

static void mark_partial_write(uint64_t *use, const uint64_t *def, uint64_t *any_read,
                               uint64_t *mod, size_t lid, size_t local_count) {
    if (lid >= local_count) return;
    bs_set(any_read, lid);
    if (!bs_test(def, lid)) {
        bs_set(use, lid);
    }
    bs_set(mod, lid);
}

static void scan_op_read(const MirOperand *op, uint64_t *use, const uint64_t *def,
                         uint64_t *any_read, size_t lc) {
    if (op->kind == MIR_OP_LOCAL) {
        mark_read(use, def, any_read, op->as.local, lc);
    }
}

static void scan_place_indices(const MirPlace *p, uint64_t *use, const uint64_t *def,
                               uint64_t *any_read, size_t lc) {
    for (uint32_t i = 0u; i < p->proj_count; i++) {
        if (p->projs[i].kind == MIR_PROJ_INDEX) {
            mark_read(use, def, any_read, p->projs[i].as.index_local, lc);
        }
    }
}

static void scan_place_read(const MirPlace *p, uint64_t *use, const uint64_t *def,
                            uint64_t *any_read, size_t lc) {
    mark_read(use, def, any_read, p->base, lc);
    scan_place_indices(p, use, def, any_read, lc);
}

static void scan_place_write(const MirPlace *p, uint64_t *use, uint64_t *def,
                             uint64_t *any_read, uint64_t *mod, size_t lc) {
    scan_place_indices(p, use, def, any_read, lc);
    if (p->proj_count == 0u) {
        mark_full_write(def, mod, p->base, lc);
    } else if (!place_has_deref(p)) {
        mark_partial_write(use, def, any_read, mod, p->base, lc);
    } else {
        /* Writing through a dereferenced pointer reads the pointer local. */
        mark_read(use, def, any_read, p->base, lc);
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
    return false;
}

static uint32_t block_succs(const MirBlock *bb, MirBlockId *out_buf, uint32_t cap) {
    const MirTerm *t = &bb->term;
    switch (t->kind) {
    case MIR_TERM_BR:
        if (cap >= 1u) out_buf[0] = t->as.br.target;
        return 1u;
    case MIR_TERM_COND_BR:
        if (cap >= 2u) {
            out_buf[0] = t->as.cond_br.true_bb;
            out_buf[1] = t->as.cond_br.false_bb;
        }
        return 2u;
    case MIR_TERM_SWITCH_INT: {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < t->as.switch_int.case_count; i++) {
            if (n < cap) out_buf[n] = t->as.switch_int.cases[i].target_bb;
            n++;
        }
        if (n < cap) out_buf[n] = t->as.switch_int.default_bb;
        return n + 1u;
    }
    case MIR_TERM_YIELD:
        if (cap >= 1u) out_buf[0] = t->as.yield_term.resume_bb;
        return 1u;
    case MIR_TERM_SLEEP_MS:
        if (cap >= 1u) out_buf[0] = t->as.sleep_ms.resume_bb;
        return 1u;
    case MIR_TERM_IO_SUBMIT:
        if (cap >= 1u) out_buf[0] = t->as.io_submit.resume_bb;
        return 1u;
    case MIR_TERM_CALL_SUSPEND:
        if (cap >= 1u) out_buf[0] = t->as.call_suspend.resume_bb;
        return 1u;
    case MIR_TERM_AWAIT_GROUP:
        if (cap >= 1u) out_buf[0] = t->as.await_group.resume_bb;
        return 1u;
    case MIR_TERM_RETURN:
    case MIR_TERM_TRAP:
    case MIR_TERM_NONE:
        return 0u;
    }
    return 0u;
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
    CevEdgeAction *items;
    size_t count;
    size_t cap;
} EdgeActionVec;

static uint64_t *edge_vec_get_or_add(EdgeActionVec *vec,
                                     MirBlockId from_bb,
                                     MirBlockId to_bb,
                                     size_t wc,
                                     CevArena *arena,
                                     CevDiagList *diags) {
    for (size_t i = 0u; i < vec->count; i++) {
        if (vec->items[i].from_bb == from_bb && vec->items[i].to_bb == to_bb) {
            return vec->items[i].bits;
        }
    }
    if (vec->count == vec->cap) {
        size_t ncap = (vec->cap == 0u) ? 8u : vec->cap * 2u;
        CevEdgeAction *ni = cev_arena_alloc(arena, ncap * sizeof(CevEdgeAction), sizeof(void *));
        if (ni == NULL) {
            if (diags != NULL) diags->oom = true;
            return NULL;
        }
        if (vec->count > 0u) {
            memcpy(ni, vec->items, vec->count * sizeof(CevEdgeAction));
        }
        vec->items = ni;
        vec->cap = ncap;
    }
    uint64_t *bits = alloc_zero_bits(arena, diags, wc);
    if (bits == NULL) return NULL;
    vec->items[vec->count].from_bb = from_bb;
    vec->items[vec->count].to_bb = to_bb;
    vec->items[vec->count].bits = bits;
    vec->count++;
    return bits;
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
        out->local_kinds = cev_arena_alloc(arena, lc * sizeof(CevLocalSlotKind), sizeof(void *));
        out->local_pool_offsets = cev_arena_alloc(arena, lc * sizeof(uint64_t), sizeof(uint64_t));
        if (out->local_kinds == NULL || out->local_pool_offsets == NULL) {
            diags->oom = true;
            return false;
        }
        memset(out->local_pool_offsets, 0, lc * sizeof(uint64_t));
        for (size_t i = 0u; i < lc; i++) {
            out->local_kinds[i] = CEV_SLOT_ALLOCA_ONLY;
        }
    }

    if (bc == 0u || lc == 0u) {
        return true;
    }

    /* 1. Compute per-block use/def/mod/any_read bitsets and cutpoint map. */
    uint64_t *bb_use = alloc_zero_bits(arena, diags, bc * wc);
    uint64_t *bb_def = alloc_zero_bits(arena, diags, bc * wc);
    uint64_t *bb_mod = alloc_zero_bits(arena, diags, bc * wc);
    uint64_t *bb_read = alloc_zero_bits(arena, diags, bc * wc);
    MirBlockId *cut_bb = (cc > 0u) ? cev_arena_alloc(arena, cc * sizeof(MirBlockId), sizeof(MirBlockId)) : NULL;
    MirBlockId *cut_resume = (cc > 0u) ? cev_arena_alloc(arena, cc * sizeof(MirBlockId), sizeof(MirBlockId)) : NULL;
    MirLocalId *resume_def = cev_arena_alloc(arena, bc * sizeof(MirLocalId), sizeof(MirLocalId));
    uint8_t *is_resume_bb = cev_arena_alloc(arena, bc * sizeof(uint8_t), 1u);
    if (bb_use == NULL || bb_def == NULL || bb_mod == NULL || bb_read == NULL ||
        resume_def == NULL || is_resume_bb == NULL ||
        (cc > 0u && (cut_bb == NULL || cut_resume == NULL))) {
        diags->oom = true;
        return false;
    }
    memset(is_resume_bb, 0, bc);
    for (size_t bi = 0u; bi < bc; bi++) resume_def[bi] = MIR_LOCAL_NONE;

    /* Pre-record suspend call return definitions at the entry of their resume_bb. */
    for (size_t bi = 0u; bi < bc; bi++) {
        const MirBlock *bb = &mir_fn->blocks[bi];
        uint32_t cid = 0u;
        MirBlockId rbb = MIR_BLOCK_NONE;
        if (term_is_cut(&bb->term, &cid, &rbb)) {
            if (cid < cc) {
                cut_bb[cid] = (MirBlockId)bi;
                cut_resume[cid] = rbb;
            }
            if (rbb < bc) {
                is_resume_bb[rbb] = 1u;
                if (bb->term.kind == MIR_TERM_CALL_SUSPEND &&
                    bb->term.as.call_suspend.dst != MIR_LOCAL_NONE) {
                    resume_def[rbb] = bb->term.as.call_suspend.dst;
                } else if (bb->term.kind == MIR_TERM_IO_SUBMIT &&
                           bb->term.as.io_submit.dst != MIR_LOCAL_NONE) {
                    resume_def[rbb] = bb->term.as.io_submit.dst;
                }
            }
        }
    }

    for (size_t bi = 0u; bi < bc; bi++) {
        const MirBlock *bb = &mir_fn->blocks[bi];
        uint64_t *u = &bb_use[bi * wc];
        uint64_t *d = &bb_def[bi * wc];
        uint64_t *m = &bb_mod[bi * wc];
        uint64_t *r = &bb_read[bi * wc];

        if (resume_def[bi] != MIR_LOCAL_NONE) {
            mark_full_write(d, m, resume_def[bi], lc);
        }
        for (size_t cbi = 0u; cbi < bc; cbi++) {
            const MirTerm *ct = &mir_fn->blocks[cbi].term;
            if (ct->kind == MIR_TERM_AWAIT_GROUP && ct->as.await_group.resume_bb == (MirBlockId)bi) {
                if (ct->as.await_group.results_buf_local != MIR_LOCAL_NONE) {
                    mark_read(u, d, r, ct->as.await_group.results_buf_local, lc);
                }
                if (ct->as.await_group.is_destruct) {
                    for (uint32_t k = 0u; k < ct->as.await_group.branch_count; k++) {
                        mark_full_write(d, m, ct->as.await_group.destruct_dsts[k], lc);
                    }
                } else if (ct->as.await_group.dst != MIR_LOCAL_NONE) {
                    mark_full_write(d, m, ct->as.await_group.dst, lc);
                }
            }
        }

        for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
            const MirInst *in = &bb->insts[ii];
            switch (in->kind) {
            case MIR_INST_ASSIGN:
                scan_op_read(&in->as.assign.src, u, d, r, lc);
                scan_place_write(&in->as.assign.dst, u, d, r, m, lc);
                break;
            case MIR_INST_LOAD:
                scan_place_read(&in->as.load.src, u, d, r, lc);
                mark_full_write(d, m, in->as.load.dst, lc);
                break;
            case MIR_INST_ADDR_OF:
                scan_place_indices(&in->as.addr_of.src, u, d, r, lc);
                if (place_has_deref(&in->as.addr_of.src)) {
                    mark_read(u, d, r, in->as.addr_of.src.base, lc);
                }
                mark_full_write(d, m, in->as.addr_of.dst, lc);
                break;
            case MIR_INST_UNARY:
                scan_op_read(&in->as.unary.src, u, d, r, lc);
                mark_full_write(d, m, in->as.unary.dst, lc);
                break;
            case MIR_INST_BINARY:
                scan_op_read(&in->as.binary.lhs, u, d, r, lc);
                scan_op_read(&in->as.binary.rhs, u, d, r, lc);
                mark_full_write(d, m, in->as.binary.dst, lc);
                break;
            case MIR_INST_CAST:
                scan_op_read(&in->as.cast.src, u, d, r, lc);
                mark_full_write(d, m, in->as.cast.dst, lc);
                break;
            case MIR_INST_STRUCT_INIT:
                for (uint32_t k = 0u; k < in->as.struct_init.field_count; k++) {
                    scan_op_read(&in->as.struct_init.fields[k], u, d, r, lc);
                }
                mark_full_write(d, m, in->as.struct_init.dst, lc);
                break;
            case MIR_INST_ARRAY_INIT:
                for (uint32_t k = 0u; k < in->as.array_init.elem_count; k++) {
                    scan_op_read(&in->as.array_init.elems[k], u, d, r, lc);
                }
                mark_full_write(d, m, in->as.array_init.dst, lc);
                break;
            case MIR_INST_SLICE:
                scan_op_read(&in->as.slice.base, u, d, r, lc);
                if (in->as.slice.has_lo) scan_op_read(&in->as.slice.lo, u, d, r, lc);
                if (in->as.slice.has_hi) scan_op_read(&in->as.slice.hi, u, d, r, lc);
                mark_full_write(d, m, in->as.slice.dst, lc);
                break;
            case MIR_INST_ENUM_INIT:
                if (in->as.enum_init.has_payload) {
                    scan_op_read(&in->as.enum_init.payload, u, d, r, lc);
                }
                mark_full_write(d, m, in->as.enum_init.dst, lc);
                break;
            case MIR_INST_ENUM_TAG:
                scan_op_read(&in->as.enum_tag.src, u, d, r, lc);
                mark_full_write(d, m, in->as.enum_tag.dst, lc);
                break;
            case MIR_INST_RESULT_CONV:
                scan_op_read(&in->as.result_conv.src, u, d, r, lc);
                mark_full_write(d, m, in->as.result_conv.dst, lc);
                break;
            case MIR_INST_CALL_SYNC:
                scan_op_read(&in->as.call_sync.callee, u, d, r, lc);
                for (uint32_t k = 0u; k < in->as.call_sync.arg_count; k++) {
                    scan_op_read(&in->as.call_sync.args[k], u, d, r, lc);
                }
                if (in->as.call_sync.dst != MIR_LOCAL_NONE) {
                    mark_full_write(d, m, in->as.call_sync.dst, lc);
                }
                break;
            case MIR_INST_SPAWN:
                scan_op_read(&in->as.spawn.callee, u, d, r, lc);
                for (uint32_t k = 0u; k < in->as.spawn.arg_count; k++) {
                    scan_op_read(&in->as.spawn.args[k], u, d, r, lc);
                }
                break;
            case MIR_INST_BUILTIN:
                for (uint32_t k = 0u; k < in->as.builtin.arg_count; k++) {
                    scan_op_read(&in->as.builtin.args[k], u, d, r, lc);
                }
                if (in->as.builtin.dst != MIR_LOCAL_NONE) {
                    mark_full_write(d, m, in->as.builtin.dst, lc);
                }
                break;
            }
        }

        switch (bb->term.kind) {
        case MIR_TERM_COND_BR:
            scan_op_read(&bb->term.as.cond_br.cond, u, d, r, lc);
            break;
        case MIR_TERM_SWITCH_INT:
            scan_op_read(&bb->term.as.switch_int.discr, u, d, r, lc);
            break;
        case MIR_TERM_RETURN:
            if (bb->term.as.ret.has_val) {
                scan_op_read(&bb->term.as.ret.val, u, d, r, lc);
            }
            break;
        case MIR_TERM_SLEEP_MS:
            scan_op_read(&bb->term.as.sleep_ms.ms, u, d, r, lc);
            break;
        case MIR_TERM_IO_SUBMIT:
            scan_op_read(&bb->term.as.io_submit.op, u, d, r, lc);
            scan_op_read(&bb->term.as.io_submit.handle, u, d, r, lc);
            scan_op_read(&bb->term.as.io_submit.buf, u, d, r, lc);
            scan_op_read(&bb->term.as.io_submit.len, u, d, r, lc);
            scan_op_read(&bb->term.as.io_submit.offset, u, d, r, lc);
            break;
        case MIR_TERM_CALL_SUSPEND:
            scan_op_read(&bb->term.as.call_suspend.callee, u, d, r, lc);
            for (uint32_t k = 0u; k < bb->term.as.call_suspend.arg_count; k++) {
                scan_op_read(&bb->term.as.call_suspend.args[k], u, d, r, lc);
            }
            break;
        case MIR_TERM_AWAIT_GROUP:
            for (uint32_t bki = 0u; bki < bb->term.as.await_group.branch_count; bki++) {
                const MirAwaitBranch *br = &bb->term.as.await_group.branches[bki];
                scan_op_read(&br->callee, u, d, r, lc);
                for (uint32_t k = 0u; k < br->arg_count; k++) {
                    scan_op_read(&br->args[k], u, d, r, lc);
                }
            }
            break;
        default:
            break;
        }
    }

    /* 2. Full-CFG backward liveness fixpoint. */
    uint64_t *live_in = alloc_zero_bits(arena, diags, bc * wc);
    uint64_t *live_out = alloc_zero_bits(arena, diags, bc * wc);
    if (live_in == NULL || live_out == NULL) return false;

    uint32_t max_succ = 4u;
    for (size_t bi = 0u; bi < bc; bi++) {
        uint32_t n = block_succs(&mir_fn->blocks[bi], NULL, 0u);
        if (n > max_succ) max_succ = n;
    }
    MirBlockId *succ_buf = cev_arena_alloc(arena, (size_t)max_succ * sizeof(MirBlockId), sizeof(MirBlockId));
    if (succ_buf == NULL) {
        diags->oom = true;
        return false;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t bi = bc; bi > 0u; bi--) {
            size_t b = bi - 1u;
            uint32_t sn = block_succs(&mir_fn->blocks[b], succ_buf, max_succ);
            uint64_t *lo = &live_out[b * wc];
            for (uint32_t si = 0u; si < sn; si++) {
                MirBlockId sb = succ_buf[si];
                if (sb < bc) {
                    if (bs_or_changed(lo, &live_in[sb * wc], wc)) {
                        changed = true;
                    }
                }
            }
            uint64_t *li = &live_in[b * wc];
            const uint64_t *u = &bb_use[b * wc];
            const uint64_t *d = &bb_def[b * wc];
            for (size_t w = 0u; w < wc; w++) {
                uint64_t nv = u[w] | (lo[w] & ~d[w]);
                if (nv != li[w]) {
                    li[w] = nv;
                    changed = true;
                }
            }
        }
    }

    /* Union of locals live across at least one cutpoint. */
    uint64_t *need_frame = alloc_zero_bits(arena, diags, wc);
    if (need_frame == NULL) return false;
    for (size_t ci = 0u; ci < cc; ci++) {
        MirBlockId rbb = cut_resume[ci];
        if (rbb < bc) {
            bs_or_changed(need_frame, &live_in[rbb * wc], wc);
        }
    }

    /* 3. Classify locals using the sparse target budget table. */
    SlotPackItem *alloca_cands = cev_arena_alloc(arena, lc * sizeof(SlotPackItem), sizeof(void *));
    SlotPackItem *shadow_items = cev_arena_alloc(arena, lc * sizeof(SlotPackItem), sizeof(void *));
    if (alloca_cands == NULL || shadow_items == NULL) {
        diags->oom = true;
        return false;
    }
    size_t alloca_cand_count = 0u;
    size_t shadow_count = 0u;
    uint64_t alloca_total_bytes = 0u;

    uint64_t *force_frame = alloc_zero_bits(arena, diags, wc);
    if (force_frame == NULL) return false;
    for (size_t bi = 0u; bi < bc; bi++) {
        const MirTerm *ct = &mir_fn->blocks[bi].term;
        if (ct->kind == MIR_TERM_AWAIT_GROUP) {
            if (ct->as.await_group.results_buf_local != MIR_LOCAL_NONE) {
                bs_set(force_frame, ct->as.await_group.results_buf_local);
            }
            if (ct->as.await_group.is_any) {
                if (ct->as.await_group.dst != MIR_LOCAL_NONE) {
                    const SemaType *rt = ct->as.await_group.branches[0].fn_type->as.fn.ret_type;
                    if (rt != NULL && cev_ll_type_layout(rt).size > 16u) {
                        bs_set(force_frame, ct->as.await_group.dst);
                    }
                }
            } else if (ct->as.await_group.is_destruct) {
                for (uint32_t k = 0u; k < ct->as.await_group.branch_count; k++) {
                    const SemaType *rt = ct->as.await_group.branches[k].fn_type->as.fn.ret_type;
                    if (rt != NULL && cev_ll_type_layout(rt).size > 16u) {
                        bs_set(force_frame, ct->as.await_group.destruct_dsts[k]);
                    }
                }
            } else if (ct->as.await_group.dst != MIR_LOCAL_NONE) {
                const SemaType *rt = ct->as.await_group.branches[0].fn_type->as.fn.ret_type;
                if (rt != NULL && cev_ll_type_layout(rt).size > 16u) {
                    bs_set(force_frame, ct->as.await_group.dst);
                }
            }
        }
    }
    const CevFrameBudget *bud = &out->resolved_budget;
    for (size_t u = 0u; u < lc; u++) {
        const MirLocal *loc = &mir_fn->locals[u];
        CevLlLayout lo = cev_ll_type_layout(loc->type);
        if (lo.size == 0u) {
            out->local_kinds[u] = CEV_SLOT_ALLOCA_ONLY;
            continue;
        }
        if ((loc->flags & MIR_LOCAL_FLAG_ADDR_TAKEN) != 0u || bs_test(force_frame, u)) {
            out->local_kinds[u] = CEV_SLOT_FRAME_ONLY;
            continue;
        }
        if (bs_test(need_frame, u)) {
            if (lo.size <= bud->shadow_max_slot_size) {
                out->local_kinds[u] = CEV_SLOT_SHADOW;
                shadow_items[shadow_count].local_id = u;
                shadow_items[shadow_count].size = lo.size;
                shadow_items[shadow_count].align = (lo.align > 8u) ? 8u : lo.align;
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

    uint64_t *shadow_mask = alloc_zero_bits(arena, diags, wc);
    if (shadow_mask == NULL) return false;
    for (size_t i = 0u; i < shadow_count; i++) {
        bs_set(shadow_mask, shadow_items[i].local_id);
    }

    /* 4. First-Fit temporal byte-offset compaction for SLOT_SHADOW locals. */
    if (shadow_count > 0u) {
        qsort(shadow_items, shadow_count, sizeof(SlotPackItem), cmp_slot_desc);
        uint64_t pool_end = 0u;
        for (size_t i = 0u; i < shadow_count; i++) {
            size_t ui = shadow_items[i].local_id;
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

                    /* Check if ui and uj are simultaneously live across any cutpoint. */
                    bool overlap = false;
                    for (size_t ci = 0u; ci < cc; ci++) {
                        MirBlockId rbb = cut_resume[ci];
                        if (rbb < bc &&
                            bs_test(&live_in[rbb * wc], ui) &&
                            bs_test(&live_in[rbb * wc], uj)) {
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

    /* 5-6. Cut-free forward dirty analysis & initial per-cut spill/reload sets. */
    uint64_t *dirty_in = NULL;
    uint64_t *dirty_out = NULL;
    if (cc > 0u && shadow_count > 0u) {
        dirty_in = alloc_zero_bits(arena, diags, bc * wc);
        dirty_out = alloc_zero_bits(arena, diags, bc * wc);
        if (dirty_in == NULL || dirty_out == NULL) return false;

        for (size_t u = 0u; u < lc; u++) {
            if (mir_fn->locals[u].kind == MIR_LOCAL_PARAM) {
                bs_set(&dirty_in[0], u);
            }
        }

        changed = true;
        while (changed) {
            changed = false;
            for (size_t b = 0u; b < bc; b++) {
                uint64_t *di = &dirty_in[b * wc];
                uint64_t *do_ = &dirty_out[b * wc];
                const uint64_t *m = &bb_mod[b * wc];
                for (size_t w = 0u; w < wc; w++) {
                    uint64_t nv = di[w] | m[w];
                    if (nv != do_[w]) {
                        do_[w] = nv;
                        changed = true;
                    }
                }
                if (!term_is_cut(&mir_fn->blocks[b].term, NULL, NULL)) {
                    uint32_t sn = block_succs(&mir_fn->blocks[b], succ_buf, max_succ);
                    for (uint32_t si = 0u; si < sn; si++) {
                        MirBlockId sb = succ_buf[si];
                        if (sb < bc && bs_or_changed(&dirty_in[sb * wc], do_, wc)) {
                            changed = true;
                        }
                    }
                }
            }
        }

        out->spill_bits = alloc_zero_bits(arena, diags, cc * wc);
        out->reload_bits = alloc_zero_bits(arena, diags, cc * wc);
        if (out->spill_bits == NULL || out->reload_bits == NULL) return false;

        for (size_t ci = 0u; ci < cc; ci++) {
            MirBlockId cbb = cut_bb[ci];
            MirBlockId rbb = cut_resume[ci];
            if (cbb >= bc || rbb >= bc) continue;
            for (size_t w = 0u; w < wc; w++) {
                uint64_t live_sh = live_in[rbb * wc + w] & shadow_mask[w];
                out->spill_bits[ci * wc + w] = live_sh & dirty_out[cbb * wc + w];
                out->reload_bits[ci * wc + w] = live_sh;
            }
        }
    }

    /* 7. Natural loop detection on CFG via iterative dominators. */
    size_t bwc = (bc + 63u) / 64u;
    uint64_t *dom = alloc_zero_bits(arena, diags, bc * bwc);
    uint64_t *pred_bits = alloc_zero_bits(arena, diags, bc * bwc);
    uint8_t *reach = cev_arena_alloc(arena, bc * sizeof(uint8_t), 1u);
    MirBlockId *bfs_q = cev_arena_alloc(arena, bc * sizeof(MirBlockId), sizeof(MirBlockId));
    if (dom == NULL || pred_bits == NULL || reach == NULL || bfs_q == NULL) {
        diags->oom = true;
        return false;
    }
    memset(reach, 0, bc);
    size_t qh = 0u, qt = 0u;
    reach[0] = 1u;
    bfs_q[qt++] = 0u;
    while (qh < qt) {
        MirBlockId cur = bfs_q[qh++];
        uint32_t sn = block_succs(&mir_fn->blocks[cur], succ_buf, max_succ);
        for (uint32_t si = 0u; si < sn; si++) {
            MirBlockId sb = succ_buf[si];
            if (sb < bc) {
                bs_set(&pred_bits[sb * bwc], cur);
                if (!reach[sb]) {
                    reach[sb] = 1u;
                    bfs_q[qt++] = sb;
                }
            }
        }
    }

    bs_set(&dom[0], 0u);
    for (size_t b = 1u; b < bc; b++) {
        if (!reach[b]) continue;
        for (size_t r = 0u; r < bc; r++) {
            if (reach[r]) bs_set(&dom[b * bwc], r);
        }
    }
    uint64_t *tmp_dom = alloc_zero_bits(arena, diags, bwc);
    if (tmp_dom == NULL) return false;
    changed = true;
    while (changed) {
        changed = false;
        for (size_t b = 1u; b < bc; b++) {
            if (!reach[b]) continue;
            bool first = true;
            for (size_t p = 0u; p < bc; p++) {
                if (!reach[p] || !bs_test(&pred_bits[b * bwc], p)) continue;
                if (first) {
                    memcpy(tmp_dom, &dom[p * bwc], bwc * sizeof(uint64_t));
                    first = false;
                } else {
                    bs_and_changed(tmp_dom, &dom[p * bwc], bwc);
                }
            }
            if (!first) {
                bs_set(tmp_dom, b);
                if (memcmp(tmp_dom, &dom[b * bwc], bwc * sizeof(uint64_t)) != 0) {
                    memcpy(&dom[b * bwc], tmp_dom, bwc * sizeof(uint64_t));
                    changed = true;
                }
            }
        }
    }

    /* Collect unique natural loop headers in ascending block order (matches AST while order). */
    uint8_t *is_header = cev_arena_alloc(arena, bc * sizeof(uint8_t), 1u);
    if (is_header == NULL) {
        diags->oom = true;
        return false;
    }
    memset(is_header, 0, bc);
    size_t loop_count = 0u;
    for (size_t u = 0u; u < bc; u++) {
        if (!reach[u]) continue;
        uint32_t sn = block_succs(&mir_fn->blocks[u], succ_buf, max_succ);
        for (uint32_t si = 0u; si < sn; si++) {
            MirBlockId h = succ_buf[si];
            if (h < bc && bs_test(&dom[u * bwc], h)) {
                if (!is_header[h]) {
                    is_header[h] = 1u;
                    loop_count++;
                }
            }
        }
    }

    out->loop_count = loop_count;
    if (loop_count == 0u || cc == 0u || shadow_count == 0u) {
        return true;
    }

    out->loop_pre_spill_bits = alloc_zero_bits(arena, diags, loop_count * wc);
    out->loop_exit_reload_bits = alloc_zero_bits(arena, diags, loop_count * wc);
    uint8_t *in_loop = cev_arena_alloc(arena, bc * sizeof(uint8_t), 1u);
    uint64_t *l_mod = alloc_zero_bits(arena, diags, wc);
    uint64_t *l_read = alloc_zero_bits(arena, diags, wc);
    uint64_t *l_cuts_live = alloc_zero_bits(arena, diags, wc);
    uint64_t *l_pre_dirty = alloc_zero_bits(arena, diags, wc);
    if (out->loop_pre_spill_bits == NULL || out->loop_exit_reload_bits == NULL ||
        in_loop == NULL || l_mod == NULL || l_read == NULL ||
        l_cuts_live == NULL || l_pre_dirty == NULL) {
        diags->oom = true;
        return false;
    }

    EdgeActionVec edge_spills = { NULL, 0u, 0u };
    EdgeActionVec edge_reloads = { NULL, 0u, 0u };

    size_t lidx = 0u;
    for (size_t h = 0u; h < bc; h++) {
        if (!is_header[h]) continue;

        /* Reconstruct natural loop body via reverse BFS from all back-edge tails. */
        memset(in_loop, 0, bc);
        qh = 0u;
        qt = 0u;
        in_loop[h] = 1u;
        for (size_t u = 0u; u < bc; u++) {
            if (!reach[u]) continue;
            uint32_t sn = block_succs(&mir_fn->blocks[u], succ_buf, max_succ);
            for (uint32_t si = 0u; si < sn; si++) {
                if (succ_buf[si] == h && bs_test(&dom[u * bwc], h)) {
                    if (!in_loop[u]) {
                        in_loop[u] = 1u;
                        bfs_q[qt++] = (MirBlockId)u;
                    }
                }
            }
        }
        while (qh < qt) {
            MirBlockId cur = bfs_q[qh++];
            for (size_t p = 0u; p < bc; p++) {
                if (reach[p] && bs_test(&pred_bits[cur * bwc], p) && !in_loop[p]) {
                    in_loop[p] = 1u;
                    bfs_q[qt++] = (MirBlockId)p;
                }
            }
        }

        memset(l_mod, 0, wc * sizeof(uint64_t));
        memset(l_read, 0, wc * sizeof(uint64_t));
        memset(l_cuts_live, 0, wc * sizeof(uint64_t));
        memset(l_pre_dirty, 0, wc * sizeof(uint64_t));

        bool has_cut = false;
        for (size_t b = 0u; b < bc; b++) {
            if (!in_loop[b]) continue;
            bs_or_changed(l_mod, &bb_mod[b * wc], wc);
            bs_or_changed(l_read, &bb_read[b * wc], wc);
        }
        for (size_t ci = 0u; ci < cc; ci++) {
            if (cut_bb[ci] < bc && in_loop[cut_bb[ci]]) {
                has_cut = true;
                MirBlockId rbb = cut_resume[ci];
                if (rbb < bc) {
                    bs_or_changed(l_cuts_live, &live_in[rbb * wc], wc);
                }
            }
        }

        if (has_cut) {
            /* Gather dirty bits from preheader edges entering h from outside the loop. */
            for (size_t p = 0u; p < bc; p++) {
                if (reach[p] && !in_loop[p] && bs_test(&pred_bits[h * bwc], p)) {
                    if (!term_is_cut(&mir_fn->blocks[p].term, NULL, NULL)) {
                        bs_or_changed(l_pre_dirty, &dirty_out[p * wc], wc);
                    }
                }
            }

            uint64_t *pre_sp = &out->loop_pre_spill_bits[lidx * wc];
            uint64_t *ex_rl = &out->loop_exit_reload_bits[lidx * wc];

            for (size_t u = 0u; u < lc; u++) {
                if (!bs_test(shadow_mask, u) || !bs_test(l_cuts_live, u)) continue;
                if (bs_test(l_mod, u)) continue;

                /* Loop-invariant shadow variable: hoist spill to preheader edges if still spilled in loop. */
                bool needs_spill_in_loop = false;
                for (size_t ci = 0u; ci < cc; ci++) {
                    if (cut_bb[ci] < bc && in_loop[cut_bb[ci]] &&
                        bs_test(&out->spill_bits[ci * wc], u)) {
                        needs_spill_in_loop = true;
                        break;
                    }
                }
                if (needs_spill_in_loop && bs_test(l_pre_dirty, u)) {
                    bs_set(pre_sp, u);
                    for (size_t p = 0u; p < bc; p++) {
                        if (reach[p] && !in_loop[p] && bs_test(&pred_bits[h * bwc], p)) {
                            uint64_t *eb = edge_vec_get_or_add(
                                &edge_spills, (MirBlockId)p, (MirBlockId)h, wc, arena, diags);
                            if (eb == NULL) return false;
                            bs_set(eb, u);
                        }
                    }
                }
                for (size_t ci = 0u; ci < cc; ci++) {
                    if (cut_bb[ci] < bc && in_loop[cut_bb[ci]]) {
                        bs_clear(&out->spill_bits[ci * wc], u);
                    }
                }

                /* Pure-cold shadow variable (neither read nor written in loop): sink reload to all exit edges. */
                if (!bs_test(l_read, u)) {
                    for (size_t ci = 0u; ci < cc; ci++) {
                        if (cut_bb[ci] < bc && in_loop[cut_bb[ci]]) {
                            bs_clear(&out->reload_bits[ci * wc], u);
                        }
                    }
                    for (size_t b = 0u; b < bc; b++) {
                        if (!in_loop[b]) continue;
                        uint32_t sn = block_succs(&mir_fn->blocks[b], succ_buf, max_succ);
                        for (uint32_t si = 0u; si < sn; si++) {
                            MirBlockId dst = succ_buf[si];
                            if (dst < bc && !in_loop[dst] && bs_test(&live_in[dst * wc], u)) {
                                bs_set(ex_rl, u);
                                uint64_t *eb = edge_vec_get_or_add(
                                    &edge_reloads, (MirBlockId)b, dst, wc, arena, diags);
                                if (eb == NULL) return false;
                                bs_set(eb, u);
                            }
                        }
                    }
                }
            }
        }
        lidx++;
    }

    out->edge_spills = edge_spills.items;
    out->edge_spill_count = edge_spills.count;
    out->edge_reloads = edge_reloads.items;
    out->edge_reload_count = edge_reloads.count;
    return true;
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

bool cev_frame_plan_edge_should_spill(const CevFramePlan *plan,
                                      MirBlockId from_bb,
                                      MirBlockId to_bb,
                                      size_t local_id) {
    if (plan == NULL || local_id >= plan->local_count) return false;
    for (size_t i = 0u; i < plan->edge_spill_count; i++) {
        if (plan->edge_spills[i].from_bb == from_bb && plan->edge_spills[i].to_bb == to_bb) {
            return bs_test(plan->edge_spills[i].bits, local_id);
        }
    }
    return false;
}

bool cev_frame_plan_edge_should_reload(const CevFramePlan *plan,
                                       MirBlockId from_bb,
                                       MirBlockId to_bb,
                                       size_t local_id) {
    if (plan == NULL || local_id >= plan->local_count) return false;
    for (size_t i = 0u; i < plan->edge_reload_count; i++) {
        if (plan->edge_reloads[i].from_bb == from_bb && plan->edge_reloads[i].to_bb == to_bb) {
            return bs_test(plan->edge_reloads[i].bits, local_id);
        }
    }
    return false;
}
