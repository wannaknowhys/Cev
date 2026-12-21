#include "frame_plan.h"
#include "sema.h"

#include <stdlib.h>
#include <string.h>

static uint64_t fp_align_up(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

CevLlLayout cev_ll_type_layout(const SemaType *t) {
    CevLlLayout res = {0u, 1u};
    if (t == NULL) return res;
    switch (t->kind) {
    case STY_VOID:
        res.size = 0u;
        res.align = 1u;
        return res;
    case STY_BOOL:
        res.size = 1u;
        res.align = 1u;
        return res;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            res.size = 8u;
            res.align = 8u;
        } else {
            uint64_t bytes = (uint64_t)t->as.int_ty.bits / 8u;
            res.size = bytes;
            res.align = bytes;
        }
        return res;
    case STY_FLOAT:
        res.size = t->as.float_ty.bits == 32u ? 4u : 8u;
        res.align = res.size;
        return res;
    case STY_PTR:
    case STY_FN:
    case STY_NULL:
        res.size = 8u;
        res.align = 8u;
        return res;
    case STY_STR:
        res.size = 16u;
        res.align = 8u;
        return res;
    case STY_ARRAY: {
        CevLlLayout el = cev_ll_type_layout(t->as.array.elem);
        res.size = t->as.array.len * el.size;
        res.align = el.align;
        return res;
    }
    case STY_STRUCT: {
        const CevStructDecl *sd = t->as.strct.decl;
        if (sd->field_count == 0u) {
            res.size = 1u;
            res.align = 1u;
            return res;
        }
        uint64_t off = 0u;
        uint64_t max_a = 1u;
        for (size_t i = 0u; i < sd->field_count; i++) {
            CevLlLayout fl = cev_ll_type_layout(sd->fields[i].resolved_type);
            off = fp_align_up(off, fl.align);
            off += fl.size;
            if (fl.align > max_a) max_a = fl.align;
        }
        res.size = fp_align_up(off, max_a);
        res.align = max_a;
        return res;
    }
    case STY_ENUM: {
        const CevEnumDecl *ed = t->as.enm.decl;
        CevLlLayout tl = cev_ll_type_layout(ed->resolved_tag_type);
        if (!ed->has_payload) return tl;
        uint64_t max_sz = 0u;
        uint64_t max_a = 1u;
        for (size_t i = 0u; i < ed->variant_count; i++) {
            if (ed->variants[i].resolved_payload != NULL) {
                CevLlLayout pl = cev_ll_type_layout(ed->variants[i].resolved_payload);
                if (pl.size > max_sz) max_sz = pl.size;
                if (pl.align > max_a) max_a = pl.align;
            }
        }
        if (max_a > 8u) max_a = 8u;
        uint64_t count = (max_sz + max_a - 1u) / max_a;
        if (count == 0u) count = 1u;
        uint64_t pay_sz = count * max_a;
        uint64_t off = fp_align_up(tl.size, max_a) + pay_sz;
        uint64_t total_a = tl.align > max_a ? tl.align : max_a;
        res.size = fp_align_up(off, total_a);
        res.align = total_a;
        return res;
    }
    default:
        res.size = 8u;
        res.align = 8u;
        return res;
    }
}

bool cev_is_local_rooted_lvalue(const CevExpr *e,
                                bool *out_has_index,
                                size_t *out_root_local_id) {
    bool has_idx = false;
    const CevExpr *cur = e;
    while (cur != NULL) {
        if (cur->kind == EXPR_POSTFIX_FIELD) {
            if (cur->as.field.is_enum_val) return false;
            const CevExpr *target = cur->as.field.target;
            if (target == NULL || target->sema_type == NULL ||
                target->sema_type->kind != STY_STRUCT) {
                return false;
            }
            cur = target;
        } else if (cur->kind == EXPR_POSTFIX_INDEX) {
            has_idx = true;
            cur = cur->as.index.target;
        } else if (cur->kind == EXPR_IDENT && cur->as.ident.is_local) {
            if (out_has_index != NULL) *out_has_index = has_idx;
            if (out_root_local_id != NULL) *out_root_local_id = cur->as.ident.local_id;
            return true;
        } else {
            return false;
        }
    }
    return false;
}

static bool bs_test(const uint64_t *bits, size_t idx) {
    return (bits[idx >> 6] & (1ULL << (idx & 63u))) != 0u;
}

static void bs_set(uint64_t *bits, size_t idx) {
    bits[idx >> 6] |= (1ULL << (idx & 63u));
}

static bool bs_or_changed(uint64_t *dst, const uint64_t *src, size_t wc) {
    bool changed = false;
    for (size_t i = 0u; i < wc; i++) {
        uint64_t next = dst[i] | src[i];
        if (next != dst[i]) {
            dst[i] = next;
            changed = true;
        }
    }
    return changed;
}

typedef struct {
    uint64_t *use;
    uint64_t *def;
    uint64_t *mod;
    size_t *epoch_succs;
    size_t epoch_succ_count;
    size_t epoch_succ_cap;
    bool ends_at_cut;
    size_t cut_idx;
    size_t cut_resume_node;
    bool is_loop_pre;
    bool is_loop_exit;
    size_t loop_idx;
} FpNode;

typedef struct {
    size_t pre_node;
    size_t exit_node;
    size_t node_begin;
    size_t node_end;
    size_t cut_begin;
    size_t cut_end;
} FpLoop;

typedef struct FpDeferScope FpDeferScope;
struct FpDeferScope {
    FpDeferScope *parent;
    const CevStmt **stmts;
    size_t count;
    size_t cap;
    bool is_loop;
    size_t target_id;
    size_t brk_node;
    size_t cont_node;
};

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    const CevFnDecl *fn;
    size_t local_count;
    size_t wc;

    FpNode *nodes;
    size_t node_count;
    size_t node_cap;

    size_t *cut_pre_nodes;
    size_t *cut_resume_nodes;
    size_t cut_count;
    size_t cut_cap;

    FpLoop *loops;
    size_t loop_count;
    size_t loop_cap;

    size_t cur;
    bool terminated;
    FpDeferScope *defers;
} FpBuilder;

static size_t fp_alloc_loop(FpBuilder *b) {
    if (b->loop_count == b->loop_cap) {
        size_t new_cap = b->loop_cap == 0u ? 4u : b->loop_cap * 2u;
        FpLoop *nl = cev_arena_alloc(b->arena, new_cap * sizeof(FpLoop), sizeof(void *));
        if (nl == NULL) {
            b->diags->oom = true;
            return 0u;
        }
        if (b->loop_count > 0u) {
            memcpy(nl, b->loops, b->loop_count * sizeof(FpLoop));
        }
        b->loops = nl;
        b->loop_cap = new_cap;
    }
    size_t id = b->loop_count++;
    memset(&b->loops[id], 0, sizeof(FpLoop));
    return id;
}

static uint64_t *fp_alloc_bits(FpBuilder *b) {
    if (b->wc == 0u) return NULL;
    uint64_t *p = cev_arena_alloc(b->arena, b->wc * sizeof(uint64_t), sizeof(uint64_t));
    if (p == NULL) {
        b->diags->oom = true;
        return NULL;
    }
    memset(p, 0, b->wc * sizeof(uint64_t));
    return p;
}

static size_t fp_new_node(FpBuilder *b) {
    if (b->node_count == b->node_cap) {
        size_t new_cap = b->node_cap == 0u ? 16u : b->node_cap * 2u;
        FpNode *nn = cev_arena_alloc(b->arena, new_cap * sizeof(FpNode), sizeof(void *));
        if (nn == NULL) {
            b->diags->oom = true;
            return 0u;
        }
        if (b->node_count > 0u) {
            memcpy(nn, b->nodes, b->node_count * sizeof(FpNode));
        }
        b->nodes = nn;
        b->node_cap = new_cap;
    }
    size_t id = b->node_count++;
    FpNode *n = &b->nodes[id];
    memset(n, 0, sizeof(*n));
    n->use = fp_alloc_bits(b);
    n->def = fp_alloc_bits(b);
    n->mod = fp_alloc_bits(b);
    return id;
}

static void fp_add_epoch_edge(FpBuilder *b, size_t from, size_t to) {
    if (from >= b->node_count || to >= b->node_count) return;
    FpNode *n = &b->nodes[from];
    for (size_t i = 0u; i < n->epoch_succ_count; i++) {
        if (n->epoch_succs[i] == to) return;
    }
    if (n->epoch_succ_count == n->epoch_succ_cap) {
        size_t new_cap = n->epoch_succ_cap == 0u ? 4u : n->epoch_succ_cap * 2u;
        size_t *ns = cev_arena_alloc(b->arena, new_cap * sizeof(size_t), sizeof(void *));
        if (ns == NULL) {
            b->diags->oom = true;
            return;
        }
        if (n->epoch_succ_count > 0u) {
            memcpy(ns, n->epoch_succs, n->epoch_succ_count * sizeof(size_t));
        }
        n->epoch_succs = ns;
        n->epoch_succ_cap = new_cap;
    }
    n->epoch_succs[n->epoch_succ_count++] = to;
}

static size_t fp_record_cut(FpBuilder *b, size_t pre_node, size_t resume_node) {
    if (b->cut_count == b->cut_cap) {
        size_t new_cap = b->cut_cap == 0u ? 8u : b->cut_cap * 2u;
        size_t *np = cev_arena_alloc(b->arena, new_cap * sizeof(size_t), sizeof(void *));
        size_t *nr = cev_arena_alloc(b->arena, new_cap * sizeof(size_t), sizeof(void *));
        if (np == NULL || nr == NULL) {
            b->diags->oom = true;
            return 0u;
        }
        if (b->cut_count > 0u) {
            memcpy(np, b->cut_pre_nodes, b->cut_count * sizeof(size_t));
            memcpy(nr, b->cut_resume_nodes, b->cut_count * sizeof(size_t));
        }
        b->cut_pre_nodes = np;
        b->cut_resume_nodes = nr;
        b->cut_cap = new_cap;
    }
    size_t cid = b->cut_count++;
    b->cut_pre_nodes[cid] = pre_node;
    b->cut_resume_nodes[cid] = resume_node;
    if (pre_node < b->node_count) {
        b->nodes[pre_node].ends_at_cut = true;
        b->nodes[pre_node].cut_idx = cid;
        b->nodes[pre_node].cut_resume_node = resume_node;
    }
    return cid;
}

static void fp_record_read(FpBuilder *b, size_t lid) {
    if (b->terminated || lid >= b->local_count || b->wc == 0u) return;
    FpNode *n = &b->nodes[b->cur];
    if (!bs_test(n->def, lid)) {
        bs_set(n->use, lid);
    }
}

static void fp_record_full_write(FpBuilder *b, size_t lid) {
    if (b->terminated || lid >= b->local_count || b->wc == 0u) return;
    FpNode *n = &b->nodes[b->cur];
    bs_set(n->def, lid);
    bs_set(n->mod, lid);
}

static void fp_record_partial_write(FpBuilder *b, size_t lid) {
    if (b->terminated || lid >= b->local_count || b->wc == 0u) return;
    FpNode *n = &b->nodes[b->cur];
    if (!bs_test(n->def, lid)) {
        bs_set(n->use, lid);
    }
    bs_set(n->mod, lid);
}

static void fp_walk_expr(FpBuilder *b, const CevExpr *e);
static void fp_walk_stmt(FpBuilder *b, const CevStmt *st);

static bool fp_push_defer_scope(FpBuilder *b,
                                bool is_loop,
                                size_t target_id,
                                size_t brk_node,
                                size_t cont_node) {
    FpDeferScope *sc = cev_arena_alloc(b->arena, sizeof(FpDeferScope), sizeof(void *));
    if (sc == NULL) {
        b->diags->oom = true;
        return false;
    }
    memset(sc, 0, sizeof(*sc));
    sc->parent = b->defers;
    sc->is_loop = is_loop;
    sc->target_id = target_id;
    sc->brk_node = brk_node;
    sc->cont_node = cont_node;
    b->defers = sc;
    return true;
}

static void fp_pop_defer_scope(FpBuilder *b) {
    if (b->defers != NULL) b->defers = b->defers->parent;
}

static void fp_record_defer(FpBuilder *b, const CevStmt *st) {
    FpDeferScope *sc = b->defers;
    if (sc == NULL) return;
    if (sc->count == sc->cap) {
        size_t new_cap = sc->cap == 0u ? 4u : sc->cap * 2u;
        const CevStmt **next = cev_arena_alloc(b->arena, new_cap * sizeof(CevStmt *), sizeof(void *));
        if (next == NULL) {
            b->diags->oom = true;
            return;
        }
        if (sc->count > 0u) memcpy(next, sc->stmts, sc->count * sizeof(CevStmt *));
        sc->stmts = next;
        sc->cap = new_cap;
    }
    sc->stmts[sc->count++] = st;
}

static void fp_emit_scope_defers(FpBuilder *b, const FpDeferScope *sc) {
    for (size_t i = sc->count; i > 0u && !b->terminated; i--) {
        fp_walk_stmt(b, sc->stmts[i - 1u]);
    }
}

static void fp_emit_all_defers(FpBuilder *b) {
    for (const FpDeferScope *sc = b->defers; sc != NULL && !b->terminated; sc = sc->parent) {
        fp_emit_scope_defers(b, sc);
    }
}

static FpDeferScope *fp_find_target_scope(FpBuilder *b, size_t target_id) {
    for (FpDeferScope *sc = b->defers; sc != NULL; sc = sc->parent) {
        if (sc->target_id == target_id) return sc;
    }
    return NULL;
}

static void fp_emit_defers_up_to(FpBuilder *b, const FpDeferScope *stop) {
    for (const FpDeferScope *sc = b->defers; sc != NULL && !b->terminated; sc = sc->parent) {
        fp_emit_scope_defers(b, sc);
        if (sc == stop) break;
    }
}

static void fp_walk_local_lvalue_indices(FpBuilder *b, const CevExpr *e) {
    if (e == NULL || b->terminated) return;
    if (e->kind == EXPR_POSTFIX_FIELD) {
        fp_walk_local_lvalue_indices(b, e->as.field.target);
    } else if (e->kind == EXPR_POSTFIX_INDEX) {
        fp_walk_local_lvalue_indices(b, e->as.index.target);
        if (!b->terminated) {
            fp_walk_expr(b, e->as.index.index);
        }
    }
}

static void fp_walk_addr(FpBuilder *b, const CevExpr *e) {
    if (e == NULL || b->terminated) return;
    bool has_idx = false;
    size_t root_lid = 0u;
    if (cev_is_local_rooted_lvalue(e, &has_idx, &root_lid)) {
        if (has_idx) {
            fp_walk_local_lvalue_indices(b, e);
        }
        fp_record_read(b, root_lid);
        return;
    }
    switch (e->kind) {
    case EXPR_POSTFIX_DEREF:
        fp_walk_expr(b, e->as.unary.target);
        return;
    case EXPR_POSTFIX_INDEX:
        fp_walk_addr(b, e->as.index.target);
        if (!b->terminated) fp_walk_expr(b, e->as.index.index);
        return;
    case EXPR_POSTFIX_FIELD:
        if (e->as.field.target->sema_type != NULL &&
            e->as.field.target->sema_type->kind == STY_STRUCT) {
            fp_walk_addr(b, e->as.field.target);
            return;
        }
        break;
    default:
        break;
    }
    fp_walk_expr(b, e);
}

static void fp_walk_block(FpBuilder *b,
                          const CevExpr *block,
                          bool is_loop,
                          size_t target_id,
                          size_t brk_node,
                          size_t cont_node) {
    if (!fp_push_defer_scope(b, is_loop, target_id, brk_node, cont_node)) return;
    for (size_t i = 0u; i < block->as.block.stmt_count && !b->terminated; i++) {
        fp_walk_stmt(b, block->as.block.stmts[i]);
    }
    if (!b->terminated) {
        fp_emit_scope_defers(b, b->defers);
    }
    fp_pop_defer_scope(b);
}

static void fp_walk_call(FpBuilder *b, const CevExpr *e) {
    if (e->as.call.is_enum_init) {
        fp_walk_expr(b, e->as.call.args[0]);
        return;
    }

    const CevExpr *callee = e->as.call.callee;
    const SemaType *ft = callee->sema_type;
    const CevFnDecl *decl = ft->as.fn.decl;
    bool is_extern = ft->as.fn.is_extern;
    bool is_offloaded = e->as.call.is_offloaded;
    bool is_direct = (callee->kind == EXPR_IDENT && !callee->as.ident.is_local && decl != NULL);
    bool target_is_frame = is_extern ? false : ((decl != NULL) ? decl->lower_as_frame : !ft->as.fn.is_sync);
    bool needs_offload_dispatch = is_offloaded || (is_extern && !ft->as.fn.is_sync);

    if (!is_direct) {
        fp_walk_expr(b, callee);
        if (b->terminated) return;
    }
    for (size_t i = 0u; i < e->as.call.arg_count; i++) {
        fp_walk_expr(b, e->as.call.args[i]);
        if (b->terminated) return;
    }

    /* Path A: inline direct sync or fast-path call (0 cuts). */
    if (!needs_offload_dispatch && !target_is_frame) {
        return;
    }

    /* Path C2: runtime dedicated-thread diamond (inline path skips cut; offload path cuts). */
    if (needs_offload_dispatch && (is_extern || !target_is_frame)) {
        size_t hdr = b->cur;
        size_t merge_node = fp_new_node(b);
        size_t off_node = fp_new_node(b);
        size_t res_node = fp_new_node(b);
        fp_add_epoch_edge(b, hdr, merge_node);
        fp_add_epoch_edge(b, hdr, off_node);
        (void)fp_record_cut(b, off_node, res_node);
        fp_add_epoch_edge(b, res_node, merge_node);
        b->cur = merge_node;
        b->terminated = false;
        return;
    }

    /* Path B & C1: unconditional Track 2 Heap Frame cut. */
    size_t pre_node = b->cur;
    size_t res_node = fp_new_node(b);
    (void)fp_record_cut(b, pre_node, res_node);
    b->cur = res_node;
    b->terminated = false;
}

static void fp_walk_switch(FpBuilder *b, const CevExpr *sw) {
    const CevExpr *cond = sw->as.switch_expr.cond;
    const SemaType *ct = cond->sema_type;
    bool cond_is_ptr = sw->as.switch_expr.cond_is_ptr;
    const CevEnumDecl *ed = NULL;
    if (cond_is_ptr) ed = ct->as.ptr.inner->as.enm.decl;
    else if (ct->kind == STY_ENUM) ed = ct->as.enm.decl;

    bool is_payload_enum = (ed != NULL && ed->has_payload);
    if (is_payload_enum && !cond_is_ptr) {
        fp_walk_addr(b, cond);
    } else {
        fp_walk_expr(b, cond);
    }
    if (b->terminated) return;

    size_t hdr = b->cur;
    size_t end_node = fp_new_node(b);
    bool any_fallthrough = false;

    for (size_t i = 0u; i < sw->as.switch_expr.arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        size_t arm_node = fp_new_node(b);
        fp_add_epoch_edge(b, hdr, arm_node);
        b->cur = arm_node;
        b->terminated = false;

        if (!arm->is_else && is_payload_enum && arm->pat_count == 1u) {
            const CevSwitchPat *pat = &arm->pats[0];
            if (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR) {
                fp_record_full_write(b, pat->local_id);
            }
        }

        fp_walk_expr(b, arm->body);
        if (!b->terminated) {
            if (arm->body_is_noreturn) {
                b->terminated = true;
            } else {
                fp_add_epoch_edge(b, b->cur, end_node);
                any_fallthrough = true;
            }
        }
    }

    if (any_fallthrough) {
        b->cur = end_node;
        b->terminated = false;
    } else {
        b->terminated = true;
    }
}

static void fp_walk_expr(FpBuilder *b, const CevExpr *e) {
    if (e == NULL || b->terminated) return;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
        return;
    case EXPR_IDENT:
        if (e->as.ident.is_local) {
            fp_record_read(b, e->as.ident.local_id);
        }
        return;
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count && !b->terminated; i++) {
            fp_walk_expr(b, e->as.struct_lit.fields[i].value);
        }
        return;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count && !b->terminated; i++) {
            fp_walk_expr(b, e->as.array_lit.elems[i]);
        }
        return;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_SIZE:
        fp_walk_expr(b, e->as.unary.target);
        return;
    case EXPR_POSTFIX_ADDR:
        fp_walk_addr(b, e->as.unary.target);
        return;
    case EXPR_POSTFIX_TAG: {
        const CevEnumDecl *ed = e->as.unary.target->sema_type->as.enm.decl;
        if (ed->has_payload) {
            fp_walk_addr(b, e->as.unary.target);
        } else {
            fp_walk_expr(b, e->as.unary.target);
        }
        return;
    }
    case EXPR_POSTFIX_INDEX:
        fp_walk_addr(b, e);
        return;
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_enum_val) return;
        const SemaType *tt = e->as.field.target->sema_type;
        if (tt->kind == STY_ARRAY) {
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                fp_walk_addr(b, e->as.field.target);
            } else {
                fp_walk_expr(b, e->as.field.target);
            }
            return;
        }
        if (tt->kind == STY_STR) {
            fp_walk_expr(b, e->as.field.target);
            return;
        }
        fp_walk_addr(b, e);
        return;
    }
    case EXPR_POSTFIX_CAST:
        fp_walk_expr(b, e->as.cast.target);
        return;
    case EXPR_CALL:
        fp_walk_call(b, e);
        return;
    case EXPR_BUILTIN_CALL: {
        CevStr n = e->as.builtin.name;
        if (cev_str_eq_cstr(n, "@print") || cev_str_eq_cstr(n, "@println")) {
            for (size_t i = 0u; i < e->as.builtin.arg_count && !b->terminated; i++) {
                fp_walk_expr(b, e->as.builtin.args[i]);
            }
            return;
        }
        if (cev_str_eq_cstr(n, "@yield")) {
            size_t pre_node = b->cur;
            size_t res_node = fp_new_node(b);
            (void)fp_record_cut(b, pre_node, res_node);
            b->cur = res_node;
            b->terminated = false;
            return;
        }
        if (cev_str_eq_cstr(n, "@offload")) {
            fp_walk_call(b, e->as.builtin.args[0]);
            return;
        }
        if (cev_str_eq_cstr(n, "@mode_require")) {
            return;
        }
        if (e->as.builtin.arg_count > 0u) {
            fp_walk_expr(b, e->as.builtin.args[0]);
        }
        return;
    }
    case EXPR_BINARY: {
        CevTokenKind op = e->as.binary.op;
        if (op == TOK_AND_AND || op == TOK_OR_OR) {
            fp_walk_expr(b, e->as.binary.lhs);
            if (b->terminated) return;
            size_t hdr = b->cur;
            size_t rhs_node = fp_new_node(b);
            size_t short_node = fp_new_node(b);
            size_t end_node = fp_new_node(b);
            fp_add_epoch_edge(b, hdr, short_node);
            fp_add_epoch_edge(b, hdr, rhs_node);
            fp_add_epoch_edge(b, short_node, end_node);
            b->cur = rhs_node;
            b->terminated = false;
            fp_walk_expr(b, e->as.binary.rhs);
            if (!b->terminated) {
                fp_add_epoch_edge(b, b->cur, end_node);
            }
            b->cur = end_node;
            b->terminated = false;
            return;
        }
        fp_walk_expr(b, e->as.binary.lhs);
        if (!b->terminated) {
            fp_walk_expr(b, e->as.binary.rhs);
        }
        return;
    }
    case EXPR_IF: {
        fp_walk_expr(b, e->as.if_expr.cond);
        if (b->terminated) return;
        size_t hdr = b->cur;
        size_t then_node = fp_new_node(b);
        size_t merge_node = fp_new_node(b);
        size_t else_node = (e->as.if_expr.else_branch != NULL) ? fp_new_node(b) : merge_node;
        fp_add_epoch_edge(b, hdr, then_node);
        fp_add_epoch_edge(b, hdr, else_node);

        bool any_end = (e->as.if_expr.else_branch == NULL);
        b->cur = then_node;
        b->terminated = false;
        fp_walk_expr(b, e->as.if_expr.then_branch);
        if (!b->terminated) {
            fp_add_epoch_edge(b, b->cur, merge_node);
            any_end = true;
        }

        if (e->as.if_expr.else_branch != NULL) {
            b->cur = else_node;
            b->terminated = false;
            fp_walk_expr(b, e->as.if_expr.else_branch);
            if (!b->terminated) {
                fp_add_epoch_edge(b, b->cur, merge_node);
                any_end = true;
            }
        }

        if (any_end) {
            b->cur = merge_node;
            b->terminated = false;
        } else {
            b->terminated = true;
        }
        return;
    }
    case EXPR_SWITCH:
        fp_walk_switch(b, e);
        return;
    case EXPR_BLOCK: {
        size_t end_node = fp_new_node(b);
        fp_walk_block(b, e, false, e->as.block.codegen_id, end_node, SIZE_MAX);
        if (!b->terminated) {
            fp_add_epoch_edge(b, b->cur, end_node);
        }
        b->cur = end_node;
        b->terminated = false;
        return;
    }
    }
}

static void fp_walk_stmt(FpBuilder *b, const CevStmt *st) {
    if (st == NULL || b->terminated) return;
    switch (st->kind) {
    case STMT_VAR:
        if (st->as.var_decl.init != NULL) {
            fp_walk_expr(b, st->as.var_decl.init);
        }
        if (!b->terminated) {
            fp_record_full_write(b, st->as.var_decl.local_id);
        }
        return;
    case STMT_ASSIGN: {
        const CevExpr *lhs = st->as.assign.lhs;
        const CevExpr *rhs = st->as.assign.rhs;
        bool has_idx = false;
        size_t root_lid = 0u;
        if (cev_is_local_rooted_lvalue(lhs, &has_idx, &root_lid)) {
            if (!has_idx) {
                fp_walk_expr(b, rhs);
                if (!b->terminated) {
                    if (st->as.assign.op == TOK_ASSIGN && lhs->kind == EXPR_IDENT) {
                        fp_record_full_write(b, root_lid);
                    } else {
                        fp_record_partial_write(b, root_lid);
                    }
                }
            } else {
                fp_walk_local_lvalue_indices(b, lhs);
                if (!b->terminated) {
                    fp_walk_expr(b, rhs);
                }
                if (!b->terminated) {
                    fp_record_partial_write(b, root_lid);
                }
            }
            return;
        }
        fp_walk_addr(b, lhs);
        if (!b->terminated) {
            fp_walk_expr(b, rhs);
        }
        return;
    }
    case STMT_RETURN:
        if (st->as.ret.value != NULL) {
            fp_walk_expr(b, st->as.ret.value);
            if (b->terminated) return;
        }
        fp_emit_all_defers(b);
        b->terminated = true;
        return;
    case STMT_DEFER:
        fp_record_defer(b, st->as.defer_stmt.stmt);
        return;
    case STMT_WHILE: {
        size_t loop_idx = fp_alloc_loop(b);
        size_t pre_node = fp_new_node(b);
        size_t exit_node = fp_new_node(b);
        size_t after_node = fp_new_node(b);
        if (pre_node < b->node_count) {
            b->nodes[pre_node].is_loop_pre = true;
            b->nodes[pre_node].loop_idx = loop_idx;
        }
        if (exit_node < b->node_count) {
            b->nodes[exit_node].is_loop_exit = true;
            b->nodes[exit_node].loop_idx = loop_idx;
        }
        fp_add_epoch_edge(b, b->cur, pre_node);
        fp_add_epoch_edge(b, exit_node, after_node);

        size_t node_begin = b->node_count;
        size_t cut_begin = b->cut_count;

        size_t hdr = fp_new_node(b);
        size_t body_node = fp_new_node(b);
        size_t cont_node = fp_new_node(b);
        fp_add_epoch_edge(b, pre_node, hdr);

        b->cur = hdr;
        b->terminated = false;
        fp_walk_expr(b, st->as.while_stmt.cond);
        if (!b->terminated) {
            fp_add_epoch_edge(b, b->cur, body_node);
            fp_add_epoch_edge(b, b->cur, exit_node);
        }

        /* Always walk body to mirror codegen_ll emit_label(body_bb). */
        b->cur = body_node;
        b->terminated = false;
        fp_walk_block(b, st->as.while_stmt.body, true, st->as.while_stmt.codegen_id,
                      exit_node, cont_node);
        if (!b->terminated) {
            fp_add_epoch_edge(b, b->cur, cont_node);
        }
        fp_add_epoch_edge(b, cont_node, hdr);

        if (loop_idx < b->loop_count) {
            b->loops[loop_idx].pre_node = pre_node;
            b->loops[loop_idx].exit_node = exit_node;
            b->loops[loop_idx].node_begin = node_begin;
            b->loops[loop_idx].node_end = b->node_count;
            b->loops[loop_idx].cut_begin = cut_begin;
            b->loops[loop_idx].cut_end = b->cut_count;
        }

        b->cur = after_node;
        b->terminated = false;
        return;
    }
    case STMT_BREAK: {
        FpDeferScope *sc = fp_find_target_scope(b, st->as.brk.target_id);
        if (sc == NULL) return;
        if (st->as.brk.value != NULL) {
            fp_walk_expr(b, st->as.brk.value);
            if (b->terminated) return;
        }
        fp_emit_defers_up_to(b, sc);
        if (!b->terminated && sc->brk_node != SIZE_MAX) {
            fp_add_epoch_edge(b, b->cur, sc->brk_node);
        }
        b->terminated = true;
        return;
    }
    case STMT_CONTINUE: {
        FpDeferScope *sc = fp_find_target_scope(b, st->as.cont.target_id);
        if (sc == NULL) return;
        fp_emit_defers_up_to(b, sc);
        if (!b->terminated && sc->cont_node != SIZE_MAX) {
            fp_add_epoch_edge(b, b->cur, sc->cont_node);
        }
        b->terminated = true;
        return;
    }
    case STMT_EXPR:
        fp_walk_expr(b, st->as.expr_stmt.expr);
        return;
    }
}

typedef struct {
    size_t local_id;
    uint64_t size;
    uint64_t align;
} FpShadowItem;

static int cmp_shadow_item(const void *pa, const void *pb) {
    const FpShadowItem *a = (const FpShadowItem *)pa;
    const FpShadowItem *b = (const FpShadowItem *)pb;
    if (a->size != b->size) return (a->size > b->size) ? -1 : 1;
    if (a->align != b->align) return (a->align > b->align) ? -1 : 1;
    if (a->local_id != b->local_id) return (a->local_id < b->local_id) ? -1 : 1;
    return 0;
}

bool cev_frame_plan_build(const CevFnDecl *fn,
                          CevArena *arena,
                          CevDiagList *diags,
                          CevFramePlan *out) {
    memset(out, 0, sizeof(*out));
    size_t n = fn->local_count;
    size_t wc = (n + 63u) / 64u;
    out->local_count = n;
    out->word_count = wc;

    if (n > 0u) {
        out->local_kinds = cev_arena_alloc(arena, n * sizeof(CevLocalSlotKind), sizeof(void *));
        out->local_pool_offsets = cev_arena_alloc(arena, n * sizeof(uint64_t), sizeof(uint64_t));
        if (out->local_kinds == NULL || out->local_pool_offsets == NULL) {
            diags->oom = true;
            return false;
        }
        memset(out->local_pool_offsets, 0, n * sizeof(uint64_t));
        for (size_t i = 0u; i < n; i++) {
            out->local_kinds[i] = CEV_SLOT_ALLOCA_ONLY;
        }
    }

    FpBuilder b;
    memset(&b, 0, sizeof(b));
    b.arena = arena;
    b.diags = diags;
    b.fn = fn;
    b.local_count = n;
    b.wc = wc;

    size_t entry = fp_new_node(&b);
    b.cur = entry;
    b.terminated = false;
    for (size_t i = 0u; i < fn->param_count; i++) {
        fp_record_full_write(&b, fn->params[i].local_id);
    }
    if (fn->body != NULL) {
        fp_walk_block(&b, fn->body, false, 0u, SIZE_MAX, SIZE_MAX);
    }
    if (diags->oom) return false;

    out->cut_count = b.cut_count;
    out->loop_count = b.loop_count;
    if (n == 0u || b.cut_count == 0u) {
        /* No locals or no cuts: every local without address-taken stays ALLOCA_ONLY. */
        for (size_t u = 0u; u < n; u++) {
            CevLlLayout lo = cev_ll_type_layout(fn->local_types[u]);
            uint8_t flags = (fn->local_flags != NULL) ? fn->local_flags[u] : 0u;
            if ((flags & CEV_LOCAL_ADDR_TAKEN) != 0u || lo.size > 32u || lo.size == 0u) {
                out->local_kinds[u] = CEV_SLOT_FRAME_ONLY;
            } else {
                out->local_kinds[u] = CEV_SLOT_ALLOCA_ONLY;
            }
        }
        return true;
    }

    size_t nc = b.node_count;
    size_t cc = b.cut_count;
    uint64_t *live_in = cev_arena_alloc(arena, nc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *live_out = cev_arena_alloc(arena, nc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *dirty_in = cev_arena_alloc(arena, nc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *dirty_out = cev_arena_alloc(arena, nc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *valid_in = cev_arena_alloc(arena, nc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *valid_out = cev_arena_alloc(arena, nc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *need_frame = cev_arena_alloc(arena, wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *shadow_mask = cev_arena_alloc(arena, wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *spill_bits = cev_arena_alloc(arena, cc * wc * sizeof(uint64_t), sizeof(uint64_t));
    uint64_t *reload_bits = cev_arena_alloc(arena, cc * wc * sizeof(uint64_t), sizeof(uint64_t));
    if (!live_in || !live_out || !dirty_in || !dirty_out || !valid_in || !valid_out ||
        !need_frame || !shadow_mask || !spill_bits || !reload_bits) {
        diags->oom = true;
        return false;
    }
    memset(live_in, 0, nc * wc * sizeof(uint64_t));
    memset(live_out, 0, nc * wc * sizeof(uint64_t));
    memset(dirty_in, 0, nc * wc * sizeof(uint64_t));
    memset(dirty_out, 0, nc * wc * sizeof(uint64_t));
    memset(valid_in, 0, nc * wc * sizeof(uint64_t));
    memset(valid_out, 0, nc * wc * sizeof(uint64_t));
    memset(need_frame, 0, wc * sizeof(uint64_t));
    memset(shadow_mask, 0, wc * sizeof(uint64_t));
    memset(spill_bits, 0, cc * wc * sizeof(uint64_t));
    memset(reload_bits, 0, cc * wc * sizeof(uint64_t));

    /* Pass 1: Backward liveness on G_full (includes cut -> resume edges). */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = nc; i > 0u; i--) {
            size_t id = i - 1u;
            const FpNode *nd = &b.nodes[id];
            uint64_t *lo = live_out + id * wc;
            uint64_t *li = live_in + id * wc;
            for (size_t e = 0u; e < nd->epoch_succ_count; e++) {
                size_t s = nd->epoch_succs[e];
                if (bs_or_changed(lo, live_in + s * wc, wc)) changed = true;
            }
            if (nd->ends_at_cut) {
                size_t s = nd->cut_resume_node;
                if (bs_or_changed(lo, live_in + s * wc, wc)) changed = true;
            }
            for (size_t w = 0u; w < wc; w++) {
                uint64_t next_li = nd->use[w] | (lo[w] & ~nd->def[w]);
                if (next_li != li[w]) {
                    li[w] = next_li;
                    changed = true;
                }
            }
        }
    }

    for (size_t k = 0u; k < cc; k++) {
        size_t res = b.cut_resume_nodes[k];
        (void)bs_or_changed(need_frame, live_in + res * wc, wc);
    }

    /* Classify every user local slot. */
    size_t shadow_count = 0u;
    for (size_t u = 0u; u < n; u++) {
        CevLlLayout lo = cev_ll_type_layout(fn->local_types[u]);
        uint8_t flags = (fn->local_flags != NULL) ? fn->local_flags[u] : 0u;
        if ((flags & CEV_LOCAL_ADDR_TAKEN) != 0u || lo.size > 32u || lo.size == 0u) {
            out->local_kinds[u] = CEV_SLOT_FRAME_ONLY;
        } else if (bs_test(need_frame, u)) {
            out->local_kinds[u] = CEV_SLOT_SHADOW;
            bs_set(shadow_mask, u);
            shadow_count++;
        } else {
            out->local_kinds[u] = CEV_SLOT_ALLOCA_ONLY;
        }
    }

    size_t lc = b.loop_count;
    uint64_t *inv_live_masks = NULL;
    uint64_t *pure_cold_masks = NULL;
    uint64_t *loop_pre_spill_bits = NULL;
    uint64_t *loop_exit_reload_bits = NULL;
    if (lc > 0u) {
        inv_live_masks = cev_arena_alloc(arena, lc * wc * sizeof(uint64_t), sizeof(uint64_t));
        pure_cold_masks = cev_arena_alloc(arena, lc * wc * sizeof(uint64_t), sizeof(uint64_t));
        loop_pre_spill_bits = cev_arena_alloc(arena, lc * wc * sizeof(uint64_t), sizeof(uint64_t));
        loop_exit_reload_bits = cev_arena_alloc(arena, lc * wc * sizeof(uint64_t), sizeof(uint64_t));
        uint64_t *mod_in_loop = cev_arena_alloc(arena, wc * sizeof(uint64_t), sizeof(uint64_t));
        uint64_t *use_in_loop = cev_arena_alloc(arena, wc * sizeof(uint64_t), sizeof(uint64_t));
        uint64_t *live_at_cuts = cev_arena_alloc(arena, wc * sizeof(uint64_t), sizeof(uint64_t));
        if (!inv_live_masks || !pure_cold_masks || !loop_pre_spill_bits ||
            !loop_exit_reload_bits || !mod_in_loop || !use_in_loop || !live_at_cuts) {
            diags->oom = true;
            return false;
        }
        memset(inv_live_masks, 0, lc * wc * sizeof(uint64_t));
        memset(pure_cold_masks, 0, lc * wc * sizeof(uint64_t));
        memset(loop_pre_spill_bits, 0, lc * wc * sizeof(uint64_t));
        memset(loop_exit_reload_bits, 0, lc * wc * sizeof(uint64_t));
        for (size_t l = 0u; l < lc; l++) {
            const FpLoop *lp = &b.loops[l];
            if (lp->cut_end <= lp->cut_begin) continue;
            memset(mod_in_loop, 0, wc * sizeof(uint64_t));
            memset(use_in_loop, 0, wc * sizeof(uint64_t));
            memset(live_at_cuts, 0, wc * sizeof(uint64_t));
            for (size_t id = lp->node_begin; id < lp->node_end; id++) {
                (void)bs_or_changed(mod_in_loop, b.nodes[id].mod, wc);
                (void)bs_or_changed(use_in_loop, b.nodes[id].use, wc);
            }
            for (size_t k = lp->cut_begin; k < lp->cut_end; k++) {
                (void)bs_or_changed(live_at_cuts, live_in + b.cut_resume_nodes[k] * wc, wc);
            }
            uint64_t *inv = inv_live_masks + l * wc;
            uint64_t *cold = pure_cold_masks + l * wc;
            for (size_t w = 0u; w < wc; w++) {
                inv[w] = shadow_mask[w] & live_at_cuts[w] & ~mod_in_loop[w];
                cold[w] = inv[w] & ~use_in_loop[w];
            }
        }
    }

    /* Pass 2: Forward may_dirty on G_epoch (hoists loop-invariant spills to loop preheaders). */
    changed = true;
    while (changed) {
        changed = false;
        for (size_t id = 0u; id < nc; id++) {
            const FpNode *nd = &b.nodes[id];
            const uint64_t *di = dirty_in + id * wc;
            uint64_t *dout = dirty_out + id * wc;
            for (size_t w = 0u; w < wc; w++) {
                uint64_t next_do = nd->is_loop_pre
                                       ? (di[w] & ~inv_live_masks[nd->loop_idx * wc + w])
                                       : (di[w] | nd->mod[w]);
                if (next_do != dout[w]) {
                    dout[w] = next_do;
                    changed = true;
                }
            }
            for (size_t e = 0u; e < nd->epoch_succ_count; e++) {
                size_t s = nd->epoch_succs[e];
                if (bs_or_changed(dirty_in + s * wc, dout, wc)) changed = true;
            }
        }
    }

    for (size_t l = 0u; l < lc; l++) {
        const uint64_t *pdi = dirty_in + b.loops[l].pre_node * wc;
        const uint64_t *inv = inv_live_masks + l * wc;
        uint64_t *lps = loop_pre_spill_bits + l * wc;
        for (size_t w = 0u; w < wc; w++) {
            lps[w] = pdi[w] & inv[w];
        }
    }

    for (size_t k = 0u; k < cc; k++) {
        size_t pre = b.cut_pre_nodes[k];
        size_t res = b.cut_resume_nodes[k];
        uint64_t *sp = spill_bits + k * wc;
        const uint64_t *la = live_in + res * wc;
        const uint64_t *dout = dirty_out + pre * wc;
        for (size_t w = 0u; w < wc; w++) {
            sp[w] = shadow_mask[w] & la[w] & dout[w];
        }
    }

    /*
     * Pass 3: Backward need_valid on G_epoch.
     * Treating spill_bits[k] and loop_pre_spill_bits[l] as implicit uses guarantees that any
     * shadow local conditionally written (may_mod \ must_def) before a spill is reloaded
     * beforehand, preventing undef stack garbage from overwriting %Frame.
     * Pure-cold loop invariants are sunk to loop_exit so they are not reloaded per iteration.
     */
    changed = true;
    while (changed) {
        changed = false;
        for (size_t i = nc; i > 0u; i--) {
            size_t id = i - 1u;
            const FpNode *nd = &b.nodes[id];
            uint64_t *vo = valid_out + id * wc;
            uint64_t *vi = valid_in + id * wc;
            for (size_t e = 0u; e < nd->epoch_succ_count; e++) {
                size_t s = nd->epoch_succs[e];
                if (bs_or_changed(vo, valid_in + s * wc, wc)) changed = true;
            }
            if (nd->ends_at_cut) {
                if (bs_or_changed(vo, spill_bits + nd->cut_idx * wc, wc)) changed = true;
            }
            if (nd->is_loop_pre) {
                if (bs_or_changed(vo, loop_pre_spill_bits + nd->loop_idx * wc, wc)) changed = true;
            }
            for (size_t w = 0u; w < wc; w++) {
                uint64_t next_vi = nd->is_loop_exit
                                       ? (vo[w] & ~pure_cold_masks[nd->loop_idx * wc + w])
                                       : (nd->use[w] | (vo[w] & ~nd->def[w]));
                if (next_vi != vi[w]) {
                    vi[w] = next_vi;
                    changed = true;
                }
            }
        }
    }

    for (size_t l = 0u; l < lc; l++) {
        size_t ex = b.loops[l].exit_node;
        const uint64_t *evo = valid_out + ex * wc;
        const uint64_t *eli = live_in + ex * wc;
        const uint64_t *cold = pure_cold_masks + l * wc;
        uint64_t *ler = loop_exit_reload_bits + l * wc;
        for (size_t w = 0u; w < wc; w++) {
            ler[w] = shadow_mask[w] & eli[w] & evo[w] & cold[w];
        }
    }

    for (size_t k = 0u; k < cc; k++) {
        size_t res = b.cut_resume_nodes[k];
        uint64_t *rl = reload_bits + k * wc;
        const uint64_t *la = live_in + res * wc;
        const uint64_t *vi = valid_in + res * wc;
        for (size_t w = 0u; w < wc; w++) {
            rl[w] = shadow_mask[w] & la[w] & vi[w];
        }
    }

    /* Pass 4: First-Fit temporal byte-offset compaction for CEV_SLOT_SHADOW locals. */
    if (shadow_count > 0u) {
        FpShadowItem *items = cev_arena_alloc(arena, shadow_count * sizeof(FpShadowItem), sizeof(void *));
        uint64_t *sizes = cev_arena_alloc(arena, n * sizeof(uint64_t), sizeof(uint64_t));
        uint8_t *placed = cev_arena_alloc(arena, n * sizeof(uint8_t), 1u);
        if (!items || !sizes || !placed) {
            diags->oom = true;
            return false;
        }
        memset(sizes, 0, n * sizeof(uint64_t));
        memset(placed, 0, n * sizeof(uint8_t));

        size_t idx = 0u;
        for (size_t u = 0u; u < n; u++) {
            if (out->local_kinds[u] != CEV_SLOT_SHADOW) continue;
            CevLlLayout lo = cev_ll_type_layout(fn->local_types[u]);
            uint64_t al = lo.align;
            if (al < 1u) al = 1u;
            if (al > 8u) al = 8u;
            sizes[u] = lo.size;
            items[idx].local_id = u;
            items[idx].size = lo.size;
            items[idx].align = al;
            idx++;
        }
        qsort(items, shadow_count, sizeof(FpShadowItem), cmp_shadow_item);

        uint64_t max_end = 0u;
        for (size_t i = 0u; i < shadow_count; i++) {
            size_t u = items[i].local_id;
            uint64_t usz = items[i].size;
            uint64_t ual = items[i].align;
            uint64_t cand = 0u;

            for (;;) {
                cand = fp_align_up(cand, ual);
                uint64_t cend = cand + usz;
                bool conflict = false;
                for (size_t j = 0u; j < i; j++) {
                    size_t v = items[j].local_id;
                    if (!placed[v]) continue;
                    bool interferes = false;
                    for (size_t k = 0u; k < cc; k++) {
                        const uint64_t *la = live_in + b.cut_resume_nodes[k] * wc;
                        if (bs_test(la, u) && bs_test(la, v)) {
                            interferes = true;
                            break;
                        }
                    }
                    if (!interferes) continue;
                    uint64_t voff = out->local_pool_offsets[v];
                    uint64_t vend = voff + sizes[v];
                    if (cand < vend && voff < cend) {
                        cand = vend;
                        conflict = true;
                        break;
                    }
                }
                if (!conflict) break;
            }

            out->local_pool_offsets[u] = cand;
            placed[u] = 1u;
            if (cand + usz > max_end) max_end = cand + usz;
        }

        out->pool_bytes = max_end;
        out->pool_i64_count = (max_end + 7u) / 8u;
    }

    out->spill_bits = spill_bits;
    out->reload_bits = reload_bits;
    out->loop_pre_spill_bits = loop_pre_spill_bits;
    out->loop_exit_reload_bits = loop_exit_reload_bits;
    return true;
}

bool cev_frame_plan_should_spill(const CevFramePlan *plan, size_t cut_idx, size_t local_id) {
    if (plan == NULL || plan->spill_bits == NULL ||
        cut_idx >= plan->cut_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(plan->spill_bits + cut_idx * plan->word_count, local_id);
}

bool cev_frame_plan_should_reload(const CevFramePlan *plan, size_t cut_idx, size_t local_id) {
    if (plan == NULL || plan->reload_bits == NULL ||
        cut_idx >= plan->cut_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(plan->reload_bits + cut_idx * plan->word_count, local_id);
}

bool cev_frame_plan_should_loop_pre_spill(const CevFramePlan *plan, size_t loop_idx, size_t local_id) {
    if (plan == NULL || plan->loop_pre_spill_bits == NULL ||
        loop_idx >= plan->loop_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(plan->loop_pre_spill_bits + loop_idx * plan->word_count, local_id);
}

bool cev_frame_plan_should_loop_exit_reload(const CevFramePlan *plan, size_t loop_idx, size_t local_id) {
    if (plan == NULL || plan->loop_exit_reload_bits == NULL ||
        loop_idx >= plan->loop_count || local_id >= plan->local_count) {
        return false;
    }
    return bs_test(plan->loop_exit_reload_bits + loop_idx * plan->word_count, local_id);
}
