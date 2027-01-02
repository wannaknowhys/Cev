#include "mir.h"
#include "type_layout.h"
#include "num_lit.h"

#include <stdlib.h>
#include <string.h>

typedef enum {
    MIR_SCOPE_FN = 0,
    MIR_SCOPE_BLOCK,
    MIR_SCOPE_WHILE
} MirScopeKind;

typedef struct MirScope {
    MirScopeKind kind;
    size_t target_id;
    MirBlockId break_bb;
    MirBlockId continue_bb;
    MirLocalId break_val_local;
    struct {
        const CevStmt *stmt;
        bool is_errdefer;
    } *defers;
    size_t defer_count;
    size_t defer_cap;
    struct MirScope *parent;
} MirScope;

typedef struct MirInlineFrame {
    const CevFnDecl *decl;
    MirLocalId *local_map;
    size_t local_map_len;
    MirBlockId return_bb;
    MirLocalId return_local;
    MirScope *fn_scope;
    struct MirInlineFrame *parent;
} MirInlineFrame;

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    MirFn *fn;
    MirBlockId cur_bb;
    MirScope *scope_top;
    MirInlineFrame *inline_top;
    bool oom;
} MirBuilder;

static MirLocalId map_local(const MirBuilder *b, size_t ast_local_id) {
    if (b->inline_top != NULL && ast_local_id < b->inline_top->local_map_len) {
        return b->inline_top->local_map[ast_local_id];
    }
    return (MirLocalId)ast_local_id;
}

static const CevFnDecl *active_fn_decl(const MirBuilder *b) {
    return (b->inline_top != NULL) ? b->inline_top->decl : b->fn->decl;
}

static bool is_user_local(const MirBuilder *b, MirLocalId id) {
    return id < b->fn->local_count && b->fn->locals[id].kind != MIR_LOCAL_TEMP;
}

static void *mir_alloc(MirBuilder *b, size_t size, size_t align) {
    void *p = cev_arena_alloc(b->arena, size, align);
    if (p == NULL) {
        b->oom = true;
        if (b->diags != NULL) {
            b->diags->oom = true;
        }
    }
    return p;
}

static MirBlock *cur_block(MirBuilder *b) {
    if (b->cur_bb == MIR_BLOCK_NONE || b->cur_bb >= b->fn->block_count) {
        return NULL;
    }
    return &b->fn->blocks[b->cur_bb];
}

static bool is_terminated(MirBuilder *b) {
    MirBlock *bb = cur_block(b);
    return bb == NULL || bb->term.kind != MIR_TERM_NONE;
}

static MirBlockId new_block(MirBuilder *b) {
    MirFn *fn = b->fn;
    if (fn->block_count == fn->block_cap) {
        uint32_t new_cap = (fn->block_cap == 0u) ? 8u : fn->block_cap * 2u;
        MirBlock *nb = mir_alloc(b, (size_t)new_cap * sizeof(MirBlock), sizeof(void *));
        if (nb == NULL) {
            return MIR_BLOCK_NONE;
        }
        if (fn->block_count > 0u) {
            memcpy(nb, fn->blocks, (size_t)fn->block_count * sizeof(MirBlock));
        }
        fn->blocks = nb;
        fn->block_cap = new_cap;
    }
    MirBlockId id = fn->block_count++;
    MirBlock *bb = &fn->blocks[id];
    memset(bb, 0, sizeof(*bb));
    bb->id = id;
    bb->term.kind = MIR_TERM_NONE;
    return id;
}

static MirLocalId new_temp(MirBuilder *b, const SemaType *type) {
    MirFn *fn = b->fn;
    if (fn->local_count == fn->local_cap) {
        uint32_t new_cap = (fn->local_cap == 0u) ? 16u : fn->local_cap * 2u;
        MirLocal *nl = mir_alloc(b, (size_t)new_cap * sizeof(MirLocal), sizeof(void *));
        if (nl == NULL) {
            return MIR_LOCAL_NONE;
        }
        if (fn->local_count > 0u) {
            memcpy(nl, fn->locals, (size_t)fn->local_count * sizeof(MirLocal));
        }
        fn->locals = nl;
        fn->local_cap = new_cap;
    }
    MirLocalId id = fn->local_count++;
    MirLocal *loc = &fn->locals[id];
    loc->id = id;
    loc->type = type;
    loc->kind = MIR_LOCAL_TEMP;
    loc->flags = MIR_LOCAL_FLAG_NONE;
    loc->name = cev_str_from("", 0u);
    return id;
}

static void emit_inst(MirBuilder *b, MirInst inst) {
    if (b->oom || is_terminated(b)) {
        return;
    }
    MirBlock *bb = cur_block(b);
    if (bb->inst_count == bb->inst_cap) {
        uint32_t new_cap = (bb->inst_cap == 0u) ? 8u : bb->inst_cap * 2u;
        MirInst *ni = mir_alloc(b, (size_t)new_cap * sizeof(MirInst), sizeof(void *));
        if (ni == NULL) {
            return;
        }
        if (bb->inst_count > 0u) {
            memcpy(ni, bb->insts, (size_t)bb->inst_count * sizeof(MirInst));
        }
        bb->insts = ni;
        bb->inst_cap = new_cap;
    }
    bb->insts[bb->inst_count++] = inst;
}

static void set_term(MirBuilder *b, MirTerm term) {
    if (b->oom || is_terminated(b)) {
        return;
    }
    MirBlock *bb = cur_block(b);
    bb->term = term;
}

static void emit_br(MirBuilder *b, MirBlockId target, CevSpan span) {
    MirTerm t;
    memset(&t, 0, sizeof(t));
    t.kind = MIR_TERM_BR;
    t.span = span;
    t.as.br.target = target;
    set_term(b, t);
}

static MirPlace make_local_place(MirBuilder *b, MirLocalId id) {
    MirPlace p;
    p.base = id;
    p.projs = NULL;
    p.proj_count = 0u;
    p.type = (id < b->fn->local_count) ? b->fn->locals[id].type : NULL;
    return p;
}

static MirOperand make_local_op(MirBuilder *b, MirLocalId id) {
    MirOperand op;
    memset(&op, 0, sizeof(op));
    op.kind = MIR_OP_LOCAL;
    op.type = (id < b->fn->local_count) ? b->fn->locals[id].type : NULL;
    op.as.local = id;
    return op;
}

static void emit_assign_local(MirBuilder *b, MirLocalId dst, MirOperand src, CevSpan span) {
    if (dst == MIR_LOCAL_NONE || b->oom || is_terminated(b)) {
        return;
    }
    MirInst in;
    memset(&in, 0, sizeof(in));
    in.kind = MIR_INST_ASSIGN;
    in.span = span;
    in.as.assign.dst = make_local_place(b, dst);
    in.as.assign.src = src;
    emit_inst(b, in);
}

static MirOperand make_const_unit_op(const SemaType *ty) {
    MirOperand op;
    memset(&op, 0, sizeof(op));
    op.kind = MIR_OP_CONST_UNIT;
    op.type = ty;
    return op;
}

static MirLocalId operand_to_local(MirBuilder *b, MirOperand op, CevSpan span, bool force_copy) {
    if (!force_copy && op.kind == MIR_OP_LOCAL) {
        return op.as.local;
    }
    MirLocalId tmp = new_temp(b, op.type);
    if (tmp == MIR_LOCAL_NONE) {
        return MIR_LOCAL_NONE;
    }
    emit_assign_local(b, tmp, op, span);
    return tmp;
}

static MirPlace place_append_proj(MirBuilder *b, MirPlace base, MirProj proj) {
    MirProj *np = mir_alloc(b, (size_t)(base.proj_count + 1u) * sizeof(MirProj), sizeof(void *));
    if (np == NULL) {
        return base;
    }
    if (base.proj_count > 0u) {
        memcpy(np, base.projs, (size_t)base.proj_count * sizeof(MirProj));
    }
    np[base.proj_count] = proj;
    base.projs = np;
    base.proj_count += 1u;
    base.type = proj.result_type;
    return base;
}

static bool place_has_deref(const MirPlace *p) {
    for (uint32_t i = 0u; i < p->proj_count; i++) {
        if (p->projs[i].kind == MIR_PROJ_DEREF) {
            return true;
        }
    }
    return false;
}

static MirLocalId emit_addr_of_place(MirBuilder *b, MirPlace p, const SemaType *ptr_type, CevSpan span) {
    if (!place_has_deref(&p) && p.base < b->fn->local_count) {
        b->fn->locals[p.base].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
    }
    MirLocalId dst = new_temp(b, ptr_type);
    if (dst == MIR_LOCAL_NONE) {
        return MIR_LOCAL_NONE;
    }
    MirInst in;
    memset(&in, 0, sizeof(in));
    in.kind = MIR_INST_ADDR_OF;
    in.span = span;
    in.as.addr_of.dst = dst;
    in.as.addr_of.src = p;
    emit_inst(b, in);
    return dst;
}

static uint64_t parse_u64_lit(CevStr text) {
    uint64_t val = 0u;
    if (!cev_parse_u64_literal(text, &val)) {
        abort();
    }
    return val;
}

static CevTokenKind compound_to_binop(CevTokenKind op) {
    switch (op) {
    case TOK_PLUS_EQ:       return TOK_PLUS;
    case TOK_MINUS_EQ:      return TOK_MINUS;
    case TOK_STAR_EQ:       return TOK_STAR;
    case TOK_SLASH_EQ:      return TOK_SLASH;
    case TOK_PERCENT_EQ:    return TOK_PERCENT;
    case TOK_PLUS_WRAP_EQ:  return TOK_PLUS_WRAP;
    case TOK_MINUS_WRAP_EQ: return TOK_MINUS_WRAP;
    case TOK_STAR_WRAP_EQ:  return TOK_STAR_WRAP;
    case TOK_PLUS_SAT_EQ:   return TOK_PLUS_SAT;
    case TOK_MINUS_SAT_EQ:  return TOK_MINUS_SAT;
    case TOK_STAR_SAT_EQ:   return TOK_STAR_SAT;
    case TOK_AMP_EQ:        return TOK_AMP;
    case TOK_PIPE_EQ:       return TOK_PIPE;
    case TOK_CARET_EQ:      return TOK_CARET;
    case TOK_SHL_EQ:        return TOK_SHL;
    case TOK_SHR_EQ:        return TOK_SHR;
    default:                return op;
    }
}

static uint32_t find_struct_field_idx(const CevStructDecl *sd, CevStr name) {
    for (size_t i = 0u; i < sd->field_count; i++) {
        if (cev_str_eq(sd->fields[i].name, name)) {
            return (uint32_t)i;
        }
    }
    return 0u;
}

static void lower_stmt(MirBuilder *b, const CevStmt *st);
static MirOperand lower_expr(MirBuilder *b, const CevExpr *e);
static MirPlace lower_place(MirBuilder *b, const CevExpr *e, bool snapshot_indices);

static MirScope *push_scope(MirBuilder *b,
                            MirScope *sc,
                            MirScopeKind kind,
                            size_t target_id,
                            MirBlockId break_bb,
                            MirBlockId continue_bb,
                            MirLocalId break_val_local) {
    MirScope *prev = b->scope_top;
    memset(sc, 0, sizeof(*sc));
    sc->kind = kind;
    sc->target_id = target_id;
    sc->break_bb = break_bb;
    sc->continue_bb = continue_bb;
    sc->break_val_local = break_val_local;
    sc->parent = prev;
    b->scope_top = sc;
    return prev;
}

static void pop_scope(MirBuilder *b, MirScope *prev) {
    b->scope_top = prev;
}

static void record_defer(MirBuilder *b, const CevStmt *st, bool is_errdefer) {
    MirScope *sc = b->scope_top;
    if (sc == NULL) {
        return;
    }
    if (sc->defer_count == sc->defer_cap) {
        size_t new_cap = (sc->defer_cap == 0u) ? 4u : sc->defer_cap * 2u;
        void *nd = mir_alloc(b, new_cap * sizeof(*sc->defers), sizeof(void *));
        if (nd == NULL) {
            return;
        }
        if (sc->defer_count > 0u) {
            memcpy(nd, sc->defers, sc->defer_count * sizeof(*sc->defers));
        }
        sc->defers = nd;
        sc->defer_cap = new_cap;
    }
    sc->defers[sc->defer_count].stmt = st;
    sc->defers[sc->defer_count].is_errdefer = is_errdefer;
    sc->defer_count++;
}

static void emit_return_exit(MirBuilder *b, bool has_val, MirOperand val, CevSpan span) {
    if (b->oom || is_terminated(b)) {
        return;
    }
    if (b->inline_top != NULL) {
        if (has_val && b->inline_top->return_local != MIR_LOCAL_NONE) {
            emit_assign_local(b, b->inline_top->return_local, val, span);
        }
        emit_br(b, b->inline_top->return_bb, span);
        return;
    }
    MirTerm rt;
    memset(&rt, 0, sizeof(rt));
    rt.kind = MIR_TERM_RETURN;
    rt.span = span;
    rt.as.ret.has_val = has_val;
    rt.as.ret.val = val;
    set_term(b, rt);
}

static int static_result_return_kind(const CevExpr *e) {
    if (e == NULL) return 0;
    const CevEnumDecl *ed = NULL;
    size_t idx = 0u;
    if (e->kind == EXPR_DOT_VARIANT && e->as.dot_variant.enum_decl != NULL &&
        e->as.dot_variant.enum_decl->is_result) {
        ed = e->as.dot_variant.enum_decl;
        idx = e->as.dot_variant.variant_idx;
    } else if (e->kind == EXPR_POSTFIX_FIELD && e->as.field.is_enum_val &&
               e->as.field.enum_decl != NULL && e->as.field.enum_decl->is_result) {
        ed = e->as.field.enum_decl;
        idx = e->as.field.variant_idx;
    } else {
        return 0;
    }
    if (idx >= ed->variant_count) return 0;
    return cev_str_eq_cstr(ed->variants[idx].name, "Ok") ? 1 : -1;
}

static bool has_active_errdefers(const MirBuilder *b) {
    const MirScope *stop = (b->inline_top != NULL) ? b->inline_top->fn_scope : NULL;
    for (const MirScope *sc = b->scope_top; sc != NULL; sc = sc->parent) {
        for (size_t i = 0u; i < sc->defer_count; i++) {
            if (sc->defers[i].is_errdefer) {
                return true;
            }
        }
        if (stop != NULL && sc == stop) {
            break;
        }
    }
    return false;
}

static void emit_scope_defers(MirBuilder *b, const MirScope *sc, bool include_errdefers) {
    if (sc == NULL || sc->defer_count == 0u) {
        return;
    }
    for (size_t i = sc->defer_count; i > 0u; i--) {
        if (b->oom || is_terminated(b)) {
            break;
        }
        if (sc->defers[i - 1u].is_errdefer && !include_errdefers) {
            continue;
        }
        lower_stmt(b, sc->defers[i - 1u].stmt);
    }
}

static MirScope *find_target_scope(MirBuilder *b, size_t target_id) {
    const MirScope *stop = (b->inline_top != NULL) ? b->inline_top->fn_scope : NULL;
    for (MirScope *sc = b->scope_top; sc != NULL; sc = sc->parent) {
        if ((sc->kind == MIR_SCOPE_BLOCK || sc->kind == MIR_SCOPE_WHILE) &&
            sc->target_id == target_id) {
            return sc;
        }
        if (stop != NULL && sc == stop) {
            break;
        }
    }
    return NULL;
}

static void emit_defers_up_to(MirBuilder *b, const MirScope *stop, bool inclusive, bool include_errdefers) {
    if (stop == NULL && b->inline_top != NULL) {
        stop = b->inline_top->fn_scope;
        inclusive = true;
    }
    for (MirScope *sc = b->scope_top; sc != NULL; sc = sc->parent) {
        if (!inclusive && sc == stop) {
            break;
        }
        emit_scope_defers(b, sc, include_errdefers);
        if (b->oom || is_terminated(b)) {
            break;
        }
        if (inclusive && sc == stop) {
            break;
        }
    }
}

static MirPlace lower_place(MirBuilder *b, const CevExpr *e, bool snapshot_indices) {
    MirPlace empty;
    memset(&empty, 0, sizeof(empty));
    if (e == NULL || b->oom || is_terminated(b)) {
        return empty;
    }

    switch (e->kind) {
    case EXPR_IDENT:
        if (e->as.ident.is_local) {
            return make_local_place(b, map_local(b, e->as.ident.local_id));
        }
        if (e->as.ident.is_global && e->as.ident.global_decl != NULL) {
            MirOperand addr_op;
            memset(&addr_op, 0, sizeof(addr_op));
            addr_op.kind = MIR_OP_GLOBAL_ADDR;
            addr_op.type = e->as.ident.global_decl->ptr_type;
            addr_op.as.global_decl = e->as.ident.global_decl;
            MirLocalId ptr_loc = operand_to_local(b, addr_op, e->span, snapshot_indices);
            MirPlace base = make_local_place(b, ptr_loc);
            MirProj pr;
            memset(&pr, 0, sizeof(pr));
            pr.kind = MIR_PROJ_DEREF;
            pr.result_type = e->sema_type;
            return place_append_proj(b, base, pr);
        }
        break;
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_OPT_UNWRAP:
    case EXPR_POSTFIX_RESULT_TRAP:
    case EXPR_POSTFIX_OK_OR:
    case EXPR_RESULT_LIFT:
    case EXPR_OPT_LIFT:
        return lower_place(b, e->as.unary.target, snapshot_indices);
    case EXPR_POSTFIX_DEREF: {
        MirOperand ptr_op = lower_expr(b, e->as.unary.target);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId ptr_loc = operand_to_local(b, ptr_op, e->span, snapshot_indices);
        MirPlace base = make_local_place(b, ptr_loc);
        MirProj pr;
        memset(&pr, 0, sizeof(pr));
        pr.kind = MIR_PROJ_DEREF;
        pr.result_type = e->sema_type;
        return place_append_proj(b, base, pr);
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_pkg_global && e->as.field.global_decl != NULL) {
            MirOperand addr_op;
            memset(&addr_op, 0, sizeof(addr_op));
            addr_op.kind = MIR_OP_GLOBAL_ADDR;
            addr_op.type = e->as.field.global_decl->ptr_type;
            addr_op.as.global_decl = e->as.field.global_decl;
            MirLocalId ptr_loc = operand_to_local(b, addr_op, e->span, snapshot_indices);
            MirPlace base = make_local_place(b, ptr_loc);
            MirProj pr;
            memset(&pr, 0, sizeof(pr));
            pr.kind = MIR_PROJ_DEREF;
            pr.result_type = e->sema_type;
            return place_append_proj(b, base, pr);
        }
        const CevExpr *tgt = e->as.field.target;
        const SemaType *tt = tgt->sema_type;
        MirPlace base;
        if (tgt->is_lvalue) {
            base = lower_place(b, tgt, snapshot_indices);
        } else {
            MirOperand tv = lower_expr(b, tgt);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId tloc = operand_to_local(b, tv, tgt->span, false);
            base = make_local_place(b, tloc);
        }
        if (b->oom || is_terminated(b)) return empty;
        MirProj pr;
        memset(&pr, 0, sizeof(pr));
        pr.kind = MIR_PROJ_FIELD;
        pr.result_type = e->sema_type;
        if (tt->kind == STY_STRUCT) {
            pr.as.field_idx = find_struct_field_idx(tt->as.strct.decl, e->as.field.field);
        } else if (tt->kind == STY_STR || tt->kind == STY_SLICE) {
            pr.as.field_idx = cev_str_eq_cstr(e->as.field.field, "ptr") ? 0u : 1u;
        }
        return place_append_proj(b, base, pr);
    }
    case EXPR_POSTFIX_TUPLE_INDEX: {
        const CevExpr *tgt = e->as.tuple_index.target;
        MirPlace base;
        if (tgt->is_lvalue) {
            base = lower_place(b, tgt, snapshot_indices);
        } else {
            MirOperand tv = lower_expr(b, tgt);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId tloc = operand_to_local(b, tv, tgt->span, false);
            base = make_local_place(b, tloc);
        }
        if (b->oom || is_terminated(b)) return empty;
        MirProj pr;
        memset(&pr, 0, sizeof(pr));
        pr.kind = MIR_PROJ_FIELD;
        pr.result_type = e->sema_type;
        pr.as.field_idx = (uint32_t)e->as.tuple_index.index;
        return place_append_proj(b, base, pr);
    }
    case EXPR_POSTFIX_INDEX: {
        const CevExpr *tgt = e->as.index.target;
        MirPlace base;
        if (tgt->sema_type->kind == STY_PTR) {
            MirOperand ptr_op = lower_expr(b, tgt);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId ptr_loc = operand_to_local(b, ptr_op, tgt->span, snapshot_indices);
            base = make_local_place(b, ptr_loc);
        } else if (tgt->is_lvalue) {
            base = lower_place(b, tgt, snapshot_indices);
        } else {
            MirOperand tv = lower_expr(b, tgt);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId tloc = operand_to_local(b, tv, tgt->span, false);
            base = make_local_place(b, tloc);
        }
        if (b->oom || is_terminated(b)) return empty;
        MirOperand idx_op = lower_expr(b, e->as.index.index);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId idx_loc = operand_to_local(b, idx_op, e->as.index.index->span, snapshot_indices);
        MirProj pr;
        memset(&pr, 0, sizeof(pr));
        pr.kind = MIR_PROJ_INDEX;
        pr.result_type = e->sema_type;
        pr.as.index_local = idx_loc;
        return place_append_proj(b, base, pr);
    }
    default:
        break;
    }

    MirOperand v = lower_expr(b, e);
    if (b->oom || is_terminated(b)) return empty;
    MirLocalId loc = operand_to_local(b, v, e->span, false);
    return make_local_place(b, loc);
}

static MirOperand lower_inline_call(MirBuilder *b, const CevExpr *e, const CevFnDecl *callee) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));

    uint32_t argc = (uint32_t)e->as.call.arg_count;
    MirOperand *args = NULL;
    if (argc > 0u) {
        args = mir_alloc(b, (size_t)argc * sizeof(MirOperand), sizeof(void *));
        if (args == NULL) return empty;
        for (uint32_t i = 0u; i < argc; i++) {
            MirOperand av = lower_expr(b, e->as.call.args[i]);
            if (b->oom || is_terminated(b)) return empty;
            if (i + 1u < argc && av.kind == MIR_OP_LOCAL && is_user_local(b, av.as.local)) {
                MirLocalId snap = operand_to_local(b, av, e->as.call.args[i]->span, true);
                av = make_local_op(b, snap);
            }
            args[i] = av;
        }
    }

    MirLocalId *lmap = NULL;
    if (callee->local_count > 0u) {
        lmap = mir_alloc(b, callee->local_count * sizeof(MirLocalId), sizeof(void *));
        if (lmap == NULL) return empty;
        for (size_t i = 0u; i < callee->local_count; i++) {
            const SemaType *lt = (callee->local_types != NULL) ? callee->local_types[i] : NULL;
            MirLocalId nid = new_temp(b, lt);
            if (nid == MIR_LOCAL_NONE) return empty;
            b->fn->locals[nid].kind = MIR_LOCAL_USER;
            if (callee->local_flags != NULL && (callee->local_flags[i] & CEV_LOCAL_ADDR_TAKEN) != 0u) {
                b->fn->locals[nid].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
            }
            lmap[i] = nid;
        }
    }

    for (uint32_t i = 0u; i < argc && i < (uint32_t)callee->param_count; i++) {
        size_t pid = callee->params[i].local_id;
        if (lmap != NULL && pid < callee->local_count) {
            MirLocalId dst_p = lmap[pid];
            b->fn->locals[dst_p].name = callee->params[i].name;
            if (!cev_type_is_zst(callee->params[i].resolved_type)) {
                emit_assign_local(b, dst_p, args[i], e->as.call.args[i]->span);
            }
        }
    }

    const SemaType *ret_ty = callee->resolved_ret_type;
    bool has_ret = (ret_ty != NULL && !cev_type_is_zst(ret_ty));
    MirLocalId ret_local = has_ret ? new_temp(b, ret_ty) : MIR_LOCAL_NONE;
    MirBlockId ret_bb = new_block(b);
    if (b->oom) return empty;

    MirScope fn_sc;
    MirScope *prev_sc = push_scope(b, &fn_sc, MIR_SCOPE_FN, 0u, MIR_BLOCK_NONE, MIR_BLOCK_NONE, MIR_LOCAL_NONE);

    MirInlineFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.decl = callee;
    frame.local_map = lmap;
    frame.local_map_len = callee->local_count;
    frame.return_bb = ret_bb;
    frame.return_local = ret_local;
    frame.fn_scope = &fn_sc;
    frame.parent = b->inline_top;
    b->inline_top = &frame;

    if (callee->body != NULL) {
        for (size_t i = 0u; i < callee->body->as.block.stmt_count; i++) {
            if (b->oom || is_terminated(b)) break;
            lower_stmt(b, callee->body->as.block.stmts[i]);
        }
    }

    if (!b->oom && !is_terminated(b)) {
        emit_defers_up_to(b, &fn_sc, true, false);
        if (!b->oom && !is_terminated(b)) {
            emit_br(b, ret_bb, e->span);
        }
    }

    b->inline_top = frame.parent;
    pop_scope(b, prev_sc);
    b->cur_bb = ret_bb;

    if (has_ret && ret_local != MIR_LOCAL_NONE) {
        return make_local_op(b, ret_local);
    }
    if (ret_ty != NULL) {
        MirOperand u;
        memset(&u, 0, sizeof(u));
        u.kind = MIR_OP_CONST_UNIT;
        u.type = ret_ty;
        return u;
    }
    return empty;
}

static MirOperand lower_call(MirBuilder *b, const CevExpr *e, bool forced_offload) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));

    if (e->as.call.is_enum_init) {
        MirOperand payload = lower_expr(b, e->as.call.args[0]);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_ENUM_INIT;
        in.span = e->span;
        in.as.enum_init.dst = dst;
        in.as.enum_init.decl = e->as.call.enum_decl;
        in.as.enum_init.variant_idx = (uint32_t)e->as.call.variant_idx;
        in.as.enum_init.has_payload = true;
        in.as.enum_init.payload = payload;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }

    const CevExpr *callee_expr = e->as.call.callee;
    const SemaType *ft = callee_expr->sema_type;
    bool is_reent_handle = (ft->kind == STY_REENTRANT);
    const CevFnDecl *decl = is_reent_handle ? NULL : ft->as.fn.decl;
    if (decl != NULL && decl->is_inline) {
        return lower_inline_call(b, e, decl);
    }
    bool is_extern = is_reent_handle ? false : ft->as.fn.is_extern;
    bool is_offloaded = forced_offload || e->as.call.is_offloaded;
    bool is_direct = !is_reent_handle &&
                     (((callee_expr->kind == EXPR_IDENT && !callee_expr->as.ident.is_local) ||
                       (callee_expr->kind == EXPR_POSTFIX_FIELD && callee_expr->as.field.is_pkg_fn)) &&
                      decl != NULL);
    bool target_is_frame = is_reent_handle
                               ? true
                               : (is_extern ? false : ((decl != NULL) ? decl->lower_as_frame : !ft->as.fn.is_sync));
    bool needs_offload = is_offloaded || (is_extern && !ft->as.fn.is_sync);
    bool suspends = needs_offload || target_is_frame;

    MirOperand callee_op;
    memset(&callee_op, 0, sizeof(callee_op));
    if (is_direct) {
        callee_op.kind = MIR_OP_CONST_FN;
        callee_op.type = ft;
        callee_op.as.fn_decl = decl;
    } else {
        callee_op = lower_expr(b, callee_expr);
        if (b->oom || is_terminated(b)) return empty;
        if (suspends || e->as.call.arg_count > 0u) {
            MirLocalId cloc = operand_to_local(b, callee_op, callee_expr->span, true);
            callee_op = make_local_op(b, cloc);
        }
    }

    uint32_t argc = (uint32_t)e->as.call.arg_count;
    MirOperand *args = NULL;
    if (argc > 0u) {
        args = mir_alloc(b, (size_t)argc * sizeof(MirOperand), sizeof(void *));
        if (args == NULL) return empty;
        for (uint32_t i = 0u; i < argc; i++) {
            MirOperand av = lower_expr(b, e->as.call.args[i]);
            if (b->oom || is_terminated(b)) return empty;
            if (i + 1u < argc && av.kind == MIR_OP_LOCAL && is_user_local(b, av.as.local)) {
                MirLocalId snap = operand_to_local(b, av, e->as.call.args[i]->span, true);
                av = make_local_op(b, snap);
            }
            args[i] = av;
        }
    }

    const SemaType *call_ret_ty = is_reent_handle ? ft->as.reentrant.reply_type : ft->as.fn.ret_type;
    bool has_ret = (call_ret_ty != NULL && !cev_type_is_zst(call_ret_ty));
    MirLocalId dst = has_ret ? new_temp(b, call_ret_ty) : MIR_LOCAL_NONE;

    if (!suspends) {
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_CALL_SYNC;
        in.span = e->span;
        in.as.call_sync.dst = dst;
        in.as.call_sync.fn_type = ft;
        in.as.call_sync.callee = callee_op;
        in.as.call_sync.args = args;
        in.as.call_sync.arg_count = argc;
        in.as.call_sync.is_extern = is_extern;
        in.as.call_sync.is_direct = is_direct;
        emit_inst(b, in);
        return has_ret ? make_local_op(b, dst) : make_const_unit_op(call_ret_ty);
    }

    MirSuspendKind sk = MIR_SUSP_FRAME_CALL;
    if (needs_offload && (is_extern || !target_is_frame)) {
        sk = MIR_SUSP_OFFLOAD_THUNK;
    } else if (needs_offload) {
        sk = MIR_SUSP_OFFLOAD_FRAME;
    }

    uint32_t cut_id = b->fn->cut_count++;
    MirBlockId resume_bb = new_block(b);
    MirTerm term;
    memset(&term, 0, sizeof(term));
    term.kind = MIR_TERM_CALL_SUSPEND;
    term.span = e->span;
    term.as.call_suspend.cut_id = cut_id;
    term.as.call_suspend.susp_kind = sk;
    term.as.call_suspend.dst = dst;
    term.as.call_suspend.fn_type = ft;
    term.as.call_suspend.callee = callee_op;
    term.as.call_suspend.args = args;
    term.as.call_suspend.arg_count = argc;
    term.as.call_suspend.is_extern = is_extern;
    term.as.call_suspend.is_direct = is_direct;
    term.as.call_suspend.resume_bb = resume_bb;
    set_term(b, term);
    b->cur_bb = resume_bb;

    return has_ret ? make_local_op(b, dst) : make_const_unit_op(call_ret_ty);
}

static MirOperand lower_await_group(MirBuilder *b,
                                    const CevExpr *group_expr,
                                    bool is_any,
                                    bool is_destruct,
                                    MirLocalId *destruct_dsts) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));
    uint32_t n = (uint32_t)group_expr->as.await_group.call_count;
    MirAwaitBranch *branches = mir_alloc(b, n * sizeof(MirAwaitBranch), sizeof(void *));
    if (branches == NULL) return empty;
    memset(branches, 0, n * sizeof(MirAwaitBranch));
    for (uint32_t bi = 0u; bi < n; bi++) {
        const CevExpr *call = group_expr->as.await_group.calls[bi];
        const SemaType *ft = call->as.call.callee->sema_type;
        bool is_reent_handle = (ft->kind == STY_REENTRANT);
        const CevFnDecl *fdecl = is_reent_handle ? NULL : ft->as.fn.decl;
        bool is_direct = !is_reent_handle &&
                         (((call->as.call.callee->kind == EXPR_IDENT &&
                            !call->as.call.callee->as.ident.is_local) ||
                           (call->as.call.callee->kind == EXPR_POSTFIX_FIELD &&
                            call->as.call.callee->as.field.is_pkg_fn)) &&
                          fdecl != NULL);
        MirOperand callee_op;
        memset(&callee_op, 0, sizeof(callee_op));
        if (is_direct) {
            callee_op.kind = MIR_OP_CONST_FN;
            callee_op.type = ft;
            callee_op.as.fn_decl = fdecl;
        } else {
            callee_op = lower_expr(b, call->as.call.callee);
            if (b->oom || is_terminated(b)) return empty;
            if (call->as.call.arg_count > 0u || bi + 1u < n) {
                MirLocalId cloc = operand_to_local(b, callee_op, call->as.call.callee->span, true);
                callee_op = make_local_op(b, cloc);
            }
        }
        uint32_t argc = (uint32_t)call->as.call.arg_count;
        MirOperand *args = NULL;
        if (argc > 0u) {
            args = mir_alloc(b, argc * sizeof(MirOperand), sizeof(void *));
            if (args == NULL) return empty;
            for (uint32_t ai = 0u; ai < argc; ai++) {
                MirOperand av = lower_expr(b, call->as.call.args[ai]);
                if (b->oom || is_terminated(b)) return empty;
                if ((ai + 1u < argc || bi + 1u < n) &&
                    av.kind == MIR_OP_LOCAL && is_user_local(b, av.as.local)) {
                    MirLocalId snap = operand_to_local(b, av, call->as.call.args[ai]->span, true);
                    av = make_local_op(b, snap);
                }
                args[ai] = av;
            }
        }
        branches[bi].fn_type = ft;
        branches[bi].callee = callee_op;
        branches[bi].args = args;
        branches[bi].arg_count = argc;
        branches[bi].is_direct = is_direct;
    }
    MirLocalId dst = MIR_LOCAL_NONE;
    if (!is_destruct && group_expr->sema_type != NULL && !cev_type_is_zst(group_expr->sema_type)) {
        dst = new_temp(b, group_expr->sema_type);
    }
    MirLocalId rbuf = MIR_LOCAL_NONE;
    if (!is_any) {
        bool need_rbuf = false;
        for (uint32_t bi = 0u; bi < n; bi++) {
            const SemaType *bft = branches[bi].fn_type;
            const SemaType *rt = (bft->kind == STY_REENTRANT) ? bft->as.reentrant.reply_type : bft->as.fn.ret_type;
            if (rt != NULL && !cev_type_is_zst(rt)) {
                need_rbuf = true;
                break;
            }
        }
        if (need_rbuf) {
            SemaType *u64_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
            SemaType *arr_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
            if (u64_ty == NULL || arr_ty == NULL) return empty;
            memset(u64_ty, 0, sizeof(SemaType));
            u64_ty->kind = STY_INT;
            u64_ty->as.int_ty.bits = 64u;
            u64_ty->as.int_ty.is_signed = false;
            memset(arr_ty, 0, sizeof(SemaType));
            arr_ty->kind = STY_ARRAY;
            arr_ty->as.array.len = (uint64_t)n * 4u;
            arr_ty->as.array.elem = u64_ty;
            rbuf = new_temp(b, arr_ty);
            b->fn->locals[rbuf].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
        }
    }
    uint32_t cut_id = b->fn->cut_count++;
    MirBlockId resume_bb = new_block(b);
    MirTerm term;
    memset(&term, 0, sizeof(term));
    term.kind = MIR_TERM_AWAIT_GROUP;
    term.span = group_expr->span;
    term.as.await_group.cut_id = cut_id;
    term.as.await_group.is_any = is_any;
    term.as.await_group.is_destruct = is_destruct;
    term.as.await_group.dst = dst;
    term.as.await_group.destruct_dsts = destruct_dsts;
    term.as.await_group.results_buf_local = rbuf;
    term.as.await_group.branches = branches;
    term.as.await_group.branch_count = n;
    term.as.await_group.resume_bb = resume_bb;
    set_term(b, term);
    b->cur_bb = resume_bb;
    return (dst != MIR_LOCAL_NONE) ? make_local_op(b, dst) : make_const_unit_op(group_expr->sema_type);
}

static MirOperand lower_block(MirBuilder *b, const CevExpr *blk, bool is_fn_body) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));

    bool has_val = !is_fn_body && blk->as.block.is_value_block &&
                   blk->sema_type != NULL && !cev_type_is_zst(blk->sema_type);
    MirLocalId res_local = has_val ? new_temp(b, blk->sema_type) : MIR_LOCAL_NONE;
    MirBlockId exit_bb = (!is_fn_body && blk->as.block.used_break) ? new_block(b) : MIR_BLOCK_NONE;

    MirScope sc;
    MirScope *prev_scope = push_scope(b, &sc, is_fn_body ? MIR_SCOPE_FN : MIR_SCOPE_BLOCK,
                                      blk->as.block.codegen_id, exit_bb, MIR_BLOCK_NONE, res_local);

    for (size_t i = 0u; i < blk->as.block.stmt_count; i++) {
        if (b->oom || is_terminated(b)) {
            break;
        }
        lower_stmt(b, blk->as.block.stmts[i]);
    }

    if (!b->oom && !is_terminated(b)) {
        emit_scope_defers(b, &sc, false);
    }
    pop_scope(b, prev_scope);

    if (exit_bb != MIR_BLOCK_NONE) {
        if (!b->oom && !is_terminated(b)) {
            emit_br(b, exit_bb, blk->span);
        }
        b->cur_bb = exit_bb;
    }

    return has_val ? make_local_op(b, res_local) : make_const_unit_op(blk->sema_type);
}

static MirOperand make_mir_const_int(const SemaType *int_ty, int64_t sv, uint64_t uv) {
    MirOperand op;
    memset(&op, 0, sizeof(op));
    op.type = int_ty;
    if (int_ty->as.int_ty.is_signed) {
        op.kind = MIR_OP_CONST_INT;
        op.as.i64_val = sv;
    } else {
        op.kind = MIR_OP_CONST_UINT;
        op.as.u64_val = uv;
    }
    return op;
}

static void lower_pat_match(MirBuilder *b,
                            MirPlace place,
                            const SemaType *val_ty,
                            bool place_is_ptr,
                            const CevSwitchPat *pat,
                            MirBlockId match_bb,
                            MirBlockId fail_bb) {
    if (b->oom || is_terminated(b)) return;

    SemaType *bool_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
    if (bool_ty == NULL) return;
    memset(bool_ty, 0, sizeof(*bool_ty));
    bool_ty->kind = STY_BOOL;

    switch (pat->kind) {
    case SPAT_WILDCARD:
        emit_br(b, match_bb, pat->span);
        return;

    case SPAT_BIND:
        if (pat->bind_kind == SBIND_PTR || place_is_ptr) {
            if (!place_has_deref(&place) && place.base < b->fn->local_count) {
                b->fn->locals[place.base].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
            }
            MirInst ao;
            memset(&ao, 0, sizeof(ao));
            ao.kind = MIR_INST_ADDR_OF;
            ao.span = pat->bind_span;
            ao.as.addr_of.dst = map_local(b, pat->local_id);
            ao.as.addr_of.src = place;
            emit_inst(b, ao);
        } else if (!cev_type_is_zst(val_ty)) {
            MirInst ld;
            memset(&ld, 0, sizeof(ld));
            ld.kind = MIR_INST_LOAD;
            ld.span = pat->bind_span;
            ld.as.load.dst = map_local(b, pat->local_id);
            ld.as.load.src = place;
            emit_inst(b, ld);
        }
        emit_br(b, match_bb, pat->span);
        return;

    case SPAT_NULL: {
        MirLocalId opt_loc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = pat->span;
        ld.as.load.dst = opt_loc;
        ld.as.load.src = place;
        ld.as.load.is_borrow = true;
        emit_inst(b, ld);

        MirLocalId is_null = new_temp(b, bool_ty);
        MirInst ni;
        memset(&ni, 0, sizeof(ni));
        ni.kind = MIR_INST_OPT_IS_NULL;
        ni.span = pat->span;
        ni.as.opt_op.dst = is_null;
        ni.as.opt_op.src = make_local_op(b, opt_loc);
        ni.as.opt_op.opt_type = val_ty;
        emit_inst(b, ni);

        MirTerm br;
        memset(&br, 0, sizeof(br));
        br.kind = MIR_TERM_COND_BR;
        br.span = pat->span;
        br.as.cond_br.cond = make_local_op(b, is_null);
        br.as.cond_br.true_bb = match_bb;
        br.as.cond_br.false_bb = fail_bb;
        set_term(b, br);
        return;
    }

    case SPAT_EXPR: {
        MirLocalId vloc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = pat->span;
        ld.as.load.dst = vloc;
        ld.as.load.src = place;
        emit_inst(b, ld);

        MirOperand rhs;
        if (val_ty->kind == STY_BOOL) {
            memset(&rhs, 0, sizeof(rhs));
            rhs.kind = MIR_OP_CONST_BOOL;
            rhs.type = bool_ty;
            rhs.as.bool_val = pat->resolved_bool;
        } else {
            rhs = make_mir_const_int(val_ty, pat->resolved_i64, pat->resolved_u64);
        }

        MirLocalId eq = new_temp(b, bool_ty);
        MirInst cmp;
        memset(&cmp, 0, sizeof(cmp));
        cmp.kind = MIR_INST_BINARY;
        cmp.span = pat->span;
        cmp.as.binary.dst = eq;
        cmp.as.binary.op = TOK_EQ_EQ;
        cmp.as.binary.lhs = make_local_op(b, vloc);
        cmp.as.binary.rhs = rhs;
        emit_inst(b, cmp);

        MirTerm br;
        memset(&br, 0, sizeof(br));
        br.kind = MIR_TERM_COND_BR;
        br.span = pat->span;
        br.as.cond_br.cond = make_local_op(b, eq);
        br.as.cond_br.true_bb = match_bb;
        br.as.cond_br.false_bb = fail_bb;
        set_term(b, br);
        return;
    }

    case SPAT_RANGE: {
        MirLocalId vloc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = pat->span;
        ld.as.load.dst = vloc;
        ld.as.load.src = place;
        emit_inst(b, ld);

        MirLocalId ge = new_temp(b, bool_ty);
        MirInst cmp_lo;
        memset(&cmp_lo, 0, sizeof(cmp_lo));
        cmp_lo.kind = MIR_INST_BINARY;
        cmp_lo.span = pat->span;
        cmp_lo.as.binary.dst = ge;
        cmp_lo.as.binary.op = TOK_GE;
        cmp_lo.as.binary.lhs = make_local_op(b, vloc);
        cmp_lo.as.binary.rhs = make_mir_const_int(val_ty, pat->range_lo_s, pat->range_lo_u);
        emit_inst(b, cmp_lo);

        MirBlockId hi_bb = new_block(b);
        MirTerm br1;
        memset(&br1, 0, sizeof(br1));
        br1.kind = MIR_TERM_COND_BR;
        br1.span = pat->span;
        br1.as.cond_br.cond = make_local_op(b, ge);
        br1.as.cond_br.true_bb = hi_bb;
        br1.as.cond_br.false_bb = fail_bb;
        set_term(b, br1);

        b->cur_bb = hi_bb;
        MirLocalId le = new_temp(b, bool_ty);
        MirInst cmp_hi;
        memset(&cmp_hi, 0, sizeof(cmp_hi));
        cmp_hi.kind = MIR_INST_BINARY;
        cmp_hi.span = pat->span;
        cmp_hi.as.binary.dst = le;
        cmp_hi.as.binary.op = TOK_LE;
        cmp_hi.as.binary.lhs = make_local_op(b, vloc);
        cmp_hi.as.binary.rhs = make_mir_const_int(val_ty, pat->range_hi_s, pat->range_hi_u);
        emit_inst(b, cmp_hi);

        MirTerm br2;
        memset(&br2, 0, sizeof(br2));
        br2.kind = MIR_TERM_COND_BR;
        br2.span = pat->span;
        br2.as.cond_br.cond = make_local_op(b, le);
        br2.as.cond_br.true_bb = match_bb;
        br2.as.cond_br.false_bb = fail_bb;
        set_term(b, br2);
        return;
    }

    case SPAT_TUPLE: {
        if (pat->elem_count == 0u || val_ty->kind == STY_VOID) {
            emit_br(b, match_bb, pat->span);
            return;
        }
        bool tup_zst = cev_type_is_zst(val_ty);
        for (size_t i = 0u; i < pat->elem_count; i++) {
            MirBlockId next_ok = (i + 1u < pat->elem_count) ? new_block(b) : match_bb;
            const SemaType *et = val_ty->as.tuple.elems[i];
            MirPlace elem_place = place;
            if (!tup_zst && !cev_type_is_zst(et)) {
                MirProj fp;
                memset(&fp, 0, sizeof(fp));
                fp.kind = MIR_PROJ_FIELD;
                fp.as.field_idx = (uint32_t)i;
                fp.result_type = et;
                elem_place = place_append_proj(b, place, fp);
            }
            lower_pat_match(b, elem_place, et, place_is_ptr,
                            &pat->elems[i], next_ok, fail_bb);
            if (i + 1u < pat->elem_count) {
                b->cur_bb = next_ok;
            }
        }
        return;
    }

    case SPAT_ENUM_VARIANT: {
        if (val_ty->kind == STY_OPT) {
            MirLocalId opt_loc = new_temp(b, val_ty);
            MirInst ld;
            memset(&ld, 0, sizeof(ld));
            ld.kind = MIR_INST_LOAD;
            ld.span = pat->span;
            ld.as.load.dst = opt_loc;
            ld.as.load.src = place;
            ld.as.load.is_borrow = true;
            emit_inst(b, ld);

            MirLocalId is_null = new_temp(b, bool_ty);
            MirInst ni;
            memset(&ni, 0, sizeof(ni));
            ni.kind = MIR_INST_OPT_IS_NULL;
            ni.span = pat->span;
            ni.as.opt_op.dst = is_null;
            ni.as.opt_op.src = make_local_op(b, opt_loc);
            ni.as.opt_op.opt_type = val_ty;
            emit_inst(b, ni);

            MirBlockId some_bb = new_block(b);
            MirTerm br;
            memset(&br, 0, sizeof(br));
            br.kind = MIR_TERM_COND_BR;
            br.span = pat->span;
            br.as.cond_br.cond = make_local_op(b, is_null);
            br.as.cond_br.true_bb = fail_bb;
            br.as.cond_br.false_bb = some_bb;
            set_term(b, br);

            b->cur_bb = some_bb;
            const SemaType *inner_ty = val_ty->as.opt.inner;
            if (pat->payload_pat == NULL || pat->payload_pat->kind == SPAT_WILDCARD) {
                emit_br(b, match_bb, pat->span);
                return;
            }
            if (place_is_ptr || pat->payload_pat->kind == SPAT_BIND) {
                if (place_is_ptr || pat->payload_pat->bind_kind == SBIND_PTR) {
                    /* Niche-layout optional shares exact in-memory address with inner T. */
                    if (!place_has_deref(&place) && place.base < b->fn->local_count) {
                        b->fn->locals[place.base].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
                    }
                    SemaType *p_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
                    if (p_ty == NULL) return;
                    memset(p_ty, 0, sizeof(*p_ty));
                    p_ty->kind = STY_PTR;
                    p_ty->as.ptr.inner = (SemaType *)inner_ty;
                    MirLocalId ptr_loc = new_temp(b, p_ty);
                    MirInst ao;
                    memset(&ao, 0, sizeof(ao));
                    ao.kind = MIR_INST_ADDR_OF;
                    ao.span = pat->span;
                    ao.as.addr_of.dst = ptr_loc;
                    ao.as.addr_of.src = place;
                    emit_inst(b, ao);
                    MirPlace inner_place = make_local_place(b, ptr_loc);
                    MirProj dp;
                    memset(&dp, 0, sizeof(dp));
                    dp.kind = MIR_PROJ_DEREF;
                    dp.result_type = inner_ty;
                    inner_place = place_append_proj(b, inner_place, dp);
                    lower_pat_match(b, inner_place, inner_ty, place_is_ptr,
                                    pat->payload_pat, match_bb, fail_bb);
                    return;
                }
            }
            /* Value unwrap ?T -> T into temp local for nested sub-pattern matching. */
            MirLocalId inner_loc = new_temp(b, inner_ty);
            MirInst ci;
            memset(&ci, 0, sizeof(ci));
            ci.kind = MIR_INST_CAST;
            ci.span = pat->span;
            ci.as.cast.dst = inner_loc;
            ci.as.cast.from_type = val_ty;
            ci.as.cast.to_type = inner_ty;
            ci.as.cast.src = make_local_op(b, opt_loc);
            emit_inst(b, ci);
            lower_pat_match(b, make_local_place(b, inner_loc), inner_ty, false,
                            pat->payload_pat, match_bb, fail_bb);
            return;
        }

        const CevEnumDecl *ed = val_ty->as.enm.decl;
        const CevEnumVariant *v = &ed->variants[pat->resolved_variant_idx];
        const SemaType *tag_ty = ed->resolved_tag_type;

        MirLocalId ev_loc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = pat->span;
        ld.as.load.dst = ev_loc;
        ld.as.load.src = place;
        ld.as.load.is_borrow = true;
        emit_inst(b, ld);

        MirOperand tag_op;
        if (ed->has_payload) {
            MirLocalId tag_loc = new_temp(b, tag_ty);
            MirInst ti;
            memset(&ti, 0, sizeof(ti));
            ti.kind = MIR_INST_ENUM_TAG;
            ti.span = pat->span;
            ti.as.enum_tag.dst = tag_loc;
            ti.as.enum_tag.decl = ed;
            ti.as.enum_tag.src = make_local_op(b, ev_loc);
            emit_inst(b, ti);
            tag_op = make_local_op(b, tag_loc);
        } else {
            tag_op = make_local_op(b, ev_loc);
        }

        MirLocalId eq = new_temp(b, bool_ty);
        MirInst cmp;
        memset(&cmp, 0, sizeof(cmp));
        cmp.kind = MIR_INST_BINARY;
        cmp.span = pat->span;
        cmp.as.binary.dst = eq;
        cmp.as.binary.op = TOK_EQ_EQ;
        cmp.as.binary.lhs = tag_op;
        cmp.as.binary.rhs = make_mir_const_int(tag_ty, v->tag_signed, v->tag_unsigned);
        emit_inst(b, cmp);

        if (v->resolved_payload == NULL || pat->payload_pat == NULL ||
            pat->payload_pat->kind == SPAT_WILDCARD) {
            MirTerm br;
            memset(&br, 0, sizeof(br));
            br.kind = MIR_TERM_COND_BR;
            br.span = pat->span;
            br.as.cond_br.cond = make_local_op(b, eq);
            br.as.cond_br.true_bb = match_bb;
            br.as.cond_br.false_bb = fail_bb;
            set_term(b, br);
            return;
        }

        MirBlockId pay_bb = new_block(b);
        MirTerm br;
        memset(&br, 0, sizeof(br));
        br.kind = MIR_TERM_COND_BR;
        br.span = pat->span;
        br.as.cond_br.cond = make_local_op(b, eq);
        br.as.cond_br.true_bb = pay_bb;
        br.as.cond_br.false_bb = fail_bb;
        set_term(b, br);

        b->cur_bb = pay_bb;
        MirPlace pay_place = place;
        if (!cev_type_is_zst(v->resolved_payload)) {
            MirProj ppr;
            memset(&ppr, 0, sizeof(ppr));
            ppr.kind = MIR_PROJ_ENUM_PAYLOAD;
            ppr.as.variant_idx = (uint32_t)pat->resolved_variant_idx;
            ppr.result_type = v->resolved_payload;
            pay_place = place_append_proj(b, place, ppr);
        }
        lower_pat_match(b, pay_place, v->resolved_payload, place_is_ptr,
                        pat->payload_pat, match_bb, fail_bb);
        return;
    }
    }
}

static MirOperand lower_switch_matrix(MirBuilder *b, const CevExpr *sw) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));

    const CevExpr *cond = sw->as.switch_expr.cond;
    bool cond_is_ptr = sw->as.switch_expr.cond_is_ptr;
    const SemaType *val_ty = cond_is_ptr ? cond->sema_type->as.ptr.inner : cond->sema_type;

    MirPlace cond_place;
    memset(&cond_place, 0, sizeof(cond_place));
    if (cond_is_ptr) {
        MirOperand cp = lower_expr(b, cond);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId ploc = operand_to_local(b, cp, cond->span, false);
        cond_place = make_local_place(b, ploc);
        MirProj dpr;
        memset(&dpr, 0, sizeof(dpr));
        dpr.kind = MIR_PROJ_DEREF;
        dpr.result_type = val_ty;
        cond_place = place_append_proj(b, cond_place, dpr);
    } else if (sw->as.switch_expr.is_move && cond->kind == EXPR_IDENT && !cond->as.ident.is_global) {
        MirLocalId src_lid = map_local(b, cond->as.ident.local_id);
        MirLocalId dst_lid = new_temp(b, val_ty);
        MirInst mv;
        memset(&mv, 0, sizeof(mv));
        mv.kind = MIR_INST_MOVE;
        mv.span = cond->span;
        mv.as.move_op.dst = dst_lid;
        mv.as.move_op.src = src_lid;
        emit_inst(b, mv);
        if (!cev_type_is_zst(val_ty)) {
            cond_place = make_local_place(b, dst_lid);
        }
    } else if (cond->is_lvalue && !cev_type_is_zst(val_ty)) {
        cond_place = lower_place(b, cond, false);
        if (b->oom || is_terminated(b)) return empty;
    } else {
        MirOperand cv = lower_expr(b, cond);
        if (b->oom || is_terminated(b)) return empty;
        if (!cev_type_is_zst(val_ty)) {
            MirLocalId cloc = operand_to_local(b, cv, cond->span, false);
            cond_place = make_local_place(b, cloc);
        }
    }

    size_t arm_count = sw->as.switch_expr.arm_count;
    MirBlockId *arm_bbs = mir_alloc(b, arm_count * sizeof(MirBlockId), sizeof(void *));
    if (arm_bbs == NULL) return empty;
    size_t else_idx = arm_count;
    for (size_t i = 0u; i < arm_count; i++) {
        arm_bbs[i] = new_block(b);
        if (sw->as.switch_expr.arms[i].is_else) {
            else_idx = i;
        }
    }

    MirBlockId fallthrough_bb = (else_idx < arm_count) ? arm_bbs[else_idx] : new_block(b);

    /* Emit ordered first-match pattern dispatch chain across all case arms & or-alternatives. */
    for (size_t i = 0u; i < arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        if (arm->is_else) continue;
        for (size_t j = 0u; j < arm->pat_count; j++) {
            MirBlockId next_try = new_block(b);
            lower_pat_match(b, cond_place, val_ty, cond_is_ptr,
                            &arm->pats[j], arm_bbs[i], next_try);
            b->cur_bb = next_try;
        }
    }
    emit_br(b, fallthrough_bb, sw->span);

    if (else_idx == arm_count) {
        b->cur_bb = fallthrough_bb;
        MirTerm trap_t;
        memset(&trap_t, 0, sizeof(trap_t));
        trap_t.kind = MIR_TERM_TRAP;
        trap_t.span = sw->span;
        set_term(b, trap_t);
    }

    bool has_val = sw->as.switch_expr.is_value_switch &&
                   sw->sema_type != NULL && !cev_type_is_zst(sw->sema_type);
    MirLocalId res_local = has_val ? new_temp(b, sw->sema_type) : MIR_LOCAL_NONE;
    MirBlockId merge_bb = new_block(b);
    bool any_reaches_merge = false;

    for (size_t i = 0u; i < arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        b->cur_bb = arm_bbs[i];

        if (arm->is_else && arm->else_has_bind &&
            !(arm->else_bind_name.len == 1u && arm->else_bind_name.ptr[0] == '_')) {
            MirLocalId ctmp = new_temp(b, val_ty);
            MirInst cld;
            memset(&cld, 0, sizeof(cld));
            cld.kind = MIR_INST_LOAD;
            cld.span = arm->else_bind_span;
            cld.as.load.dst = ctmp;
            cld.as.load.src = cond_place;
            emit_inst(b, cld);

            MirInst rc;
            memset(&rc, 0, sizeof(rc));
            rc.kind = MIR_INST_RESULT_CONV;
            rc.span = arm->else_bind_span;
            rc.as.result_conv.dst = map_local(b, arm->else_local_id);
            rc.as.result_conv.src = make_local_op(b, ctmp);
            rc.as.result_conv.src_type = val_ty;
            rc.as.result_conv.dst_type = arm->else_bind_type;
            emit_inst(b, rc);
        }

        MirOperand av = lower_expr(b, arm->body);
        if (!b->oom && !is_terminated(b)) {
            if (has_val && !arm->body_is_noreturn) {
                emit_assign_local(b, res_local, av, arm->span);
            }
            emit_br(b, merge_bb, arm->span);
            any_reaches_merge = true;
        }
    }

    b->cur_bb = merge_bb;
    if (!any_reaches_merge) {
        MirTerm trap_t;
        memset(&trap_t, 0, sizeof(trap_t));
        trap_t.kind = MIR_TERM_TRAP;
        trap_t.span = sw->span;
        set_term(b, trap_t);
    }
    return has_val ? make_local_op(b, res_local) : make_const_unit_op(sw->sema_type);
}

static MirOperand lower_switch(MirBuilder *b, const CevExpr *sw) {
    if (sw->as.switch_expr.use_pattern_matrix) {
        return lower_switch_matrix(b, sw);
    }
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));

    const CevExpr *cond = sw->as.switch_expr.cond;
    bool cond_is_ptr = sw->as.switch_expr.cond_is_ptr;
    MirPlace cond_place;
    memset(&cond_place, 0, sizeof(cond_place));
    MirOperand cond_op;
    memset(&cond_op, 0, sizeof(cond_op));
    bool has_cond_place = false;

    if (cond_is_ptr) {
        cond_op = lower_expr(b, cond);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId ploc = operand_to_local(b, cond_op, cond->span, false);
        cond_place = make_local_place(b, ploc);
        MirProj dpr;
        memset(&dpr, 0, sizeof(dpr));
        dpr.kind = MIR_PROJ_DEREF;
        dpr.result_type = cond->sema_type->as.ptr.inner;
        cond_place = place_append_proj(b, cond_place, dpr);
        has_cond_place = true;
    } else if (sw->as.switch_expr.is_move && cond->kind == EXPR_IDENT && !cond->as.ident.is_global) {
        const SemaType *val_ty = cond->sema_type;
        MirLocalId src_lid = map_local(b, cond->as.ident.local_id);
        MirLocalId dst_lid = new_temp(b, val_ty);
        MirInst mv;
        memset(&mv, 0, sizeof(mv));
        mv.kind = MIR_INST_MOVE;
        mv.span = cond->span;
        mv.as.move_op.dst = dst_lid;
        mv.as.move_op.src = src_lid;
        emit_inst(b, mv);
        if ((val_ty->kind == STY_ENUM && val_ty->as.enm.decl->has_payload) ||
            val_ty->kind == STY_OPT) {
            cond_place = make_local_place(b, dst_lid);
            has_cond_place = true;
        } else {
            cond_op = make_local_op(b, dst_lid);
        }
    } else if ((cond->sema_type->kind == STY_ENUM && cond->sema_type->as.enm.decl->has_payload) ||
               cond->sema_type->kind == STY_OPT) {
        if (cond->is_lvalue) {
            cond_place = lower_place(b, cond, false);
        } else {
            MirOperand cv = lower_expr(b, cond);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId cloc = operand_to_local(b, cv, cond->span, false);
            cond_place = make_local_place(b, cloc);
        }
        if (b->oom || is_terminated(b)) return empty;
        has_cond_place = true;
    } else {
        cond_op = lower_expr(b, cond);
        if (b->oom || is_terminated(b)) return empty;
    }

    const SemaType *val_ty = cond_is_ptr ? cond->sema_type->as.ptr.inner : cond->sema_type;
    if (val_ty->kind == STY_OPT) {
        MirLocalId opt_val_loc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = cond->span;
        ld.as.load.dst = opt_val_loc;
        ld.as.load.src = cond_place;
        ld.as.load.is_borrow = true;
        emit_inst(b, ld);

        SemaType *bool_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
        if (bool_ty == NULL) return empty;
        memset(bool_ty, 0, sizeof(*bool_ty));
        bool_ty->kind = STY_BOOL;
        MirLocalId is_null_loc = new_temp(b, bool_ty);
        MirInst ni;
        memset(&ni, 0, sizeof(ni));
        ni.kind = MIR_INST_OPT_IS_NULL;
        ni.span = cond->span;
        ni.as.opt_op.dst = is_null_loc;
        ni.as.opt_op.src = make_local_op(b, opt_val_loc);
        ni.as.opt_op.opt_type = val_ty;
        emit_inst(b, ni);

        size_t arm_count = sw->as.switch_expr.arm_count;
        MirBlockId *arm_bbs = mir_alloc(b, arm_count * sizeof(MirBlockId), sizeof(void *));
        if (arm_bbs == NULL) return empty;
        size_t else_idx = arm_count;
        size_t null_arm = arm_count;
        size_t some_arm = arm_count;
        for (size_t i = 0u; i < arm_count; i++) {
            arm_bbs[i] = new_block(b);
            const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
            if (arm->is_else) {
                else_idx = i;
            } else {
                for (size_t j = 0u; j < arm->pat_count; j++) {
                    if (arm->pats[j].kind == SPAT_NULL) null_arm = i;
                    else if (arm->pats[j].kind == SPAT_ENUM_VARIANT) some_arm = i;
                }
            }
        }
        MirBlockId null_bb = (null_arm < arm_count) ? arm_bbs[null_arm] : arm_bbs[else_idx];
        MirBlockId some_bb = (some_arm < arm_count) ? arm_bbs[some_arm] : arm_bbs[else_idx];

        MirTerm br;
        memset(&br, 0, sizeof(br));
        br.kind = MIR_TERM_COND_BR;
        br.span = sw->span;
        br.as.cond_br.cond = make_local_op(b, is_null_loc);
        br.as.cond_br.true_bb = null_bb;
        br.as.cond_br.false_bb = some_bb;
        set_term(b, br);

        bool has_val = sw->as.switch_expr.is_value_switch &&
                       sw->sema_type != NULL && !cev_type_is_zst(sw->sema_type);
        MirLocalId res_local = has_val ? new_temp(b, sw->sema_type) : MIR_LOCAL_NONE;
        MirBlockId merge_bb = new_block(b);
        bool any_reaches_merge = false;

        for (size_t i = 0u; i < arm_count; i++) {
            const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
            b->cur_bb = arm_bbs[i];
            if (!arm->is_else && arm->pat_count == 1u &&
                arm->pats[0].kind == SPAT_ENUM_VARIANT) {
                const CevSwitchPat *pat = &arm->pats[0];
                if (pat->bind_kind == SBIND_VAL && !cond_is_ptr) {
                    MirInst ci;
                    memset(&ci, 0, sizeof(ci));
                    ci.kind = MIR_INST_CAST;
                    ci.span = pat->bind_span;
                    ci.as.cast.dst = map_local(b, pat->local_id);
                    ci.as.cast.from_type = val_ty;
                    ci.as.cast.to_type = pat->resolved_bind_type;
                    ci.as.cast.src = make_local_op(b, opt_val_loc);
                    emit_inst(b, ci);
                } else if (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR) {
                    if (!place_has_deref(&cond_place) && cond_place.base < b->fn->local_count) {
                        b->fn->locals[cond_place.base].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
                    }
                    MirInst ao;
                    memset(&ao, 0, sizeof(ao));
                    ao.kind = MIR_INST_ADDR_OF;
                    ao.span = pat->bind_span;
                    ao.as.addr_of.dst = map_local(b, pat->local_id);
                    ao.as.addr_of.src = cond_place;
                    emit_inst(b, ao);
                }
            }
            MirOperand av = lower_expr(b, arm->body);
            if (!b->oom && !is_terminated(b)) {
                if (has_val) {
                    emit_assign_local(b, res_local, av, arm->body->span);
                }
                emit_br(b, merge_bb, arm->span);
                any_reaches_merge = true;
            }
        }
        b->cur_bb = merge_bb;
        if (!any_reaches_merge) {
            MirTerm trap_t;
            memset(&trap_t, 0, sizeof(trap_t));
            trap_t.kind = MIR_TERM_TRAP;
            trap_t.span = sw->span;
            set_term(b, trap_t);
        }
        return has_val ? make_local_op(b, res_local) : make_const_unit_op(sw->sema_type);
    }

    MirOperand discr = cond_op;
    if (val_ty->kind == STY_ENUM && val_ty->as.enm.decl->has_payload) {
        MirLocalId enum_val_loc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = cond->span;
        ld.as.load.dst = enum_val_loc;
        ld.as.load.src = cond_place;
        ld.as.load.is_borrow = true;
        emit_inst(b, ld);

        MirLocalId tag_loc = new_temp(b, val_ty->as.enm.decl->resolved_tag_type);
        MirInst ti;
        memset(&ti, 0, sizeof(ti));
        ti.kind = MIR_INST_ENUM_TAG;
        ti.span = cond->span;
        ti.as.enum_tag.dst = tag_loc;
        ti.as.enum_tag.decl = val_ty->as.enm.decl;
        ti.as.enum_tag.src = make_local_op(b, enum_val_loc);
        emit_inst(b, ti);
        discr = make_local_op(b, tag_loc);
    } else if (cond_is_ptr) {
        MirLocalId vloc = new_temp(b, val_ty);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = cond->span;
        ld.as.load.dst = vloc;
        ld.as.load.src = cond_place;
        emit_inst(b, ld);
        discr = make_local_op(b, vloc);
    }

    size_t arm_count = sw->as.switch_expr.arm_count;
    MirBlockId *arm_bbs = mir_alloc(b, arm_count * sizeof(MirBlockId), sizeof(void *));
    if (arm_bbs == NULL) return empty;

    uint32_t total_cases = 0u;
    size_t else_idx = arm_count;
    for (size_t i = 0u; i < arm_count; i++) {
        arm_bbs[i] = new_block(b);
        if (sw->as.switch_expr.arms[i].is_else) {
            else_idx = i;
        } else {
            total_cases += (uint32_t)sw->as.switch_expr.arms[i].pat_count;
        }
    }

    MirBlockId default_bb = (else_idx < arm_count) ? arm_bbs[else_idx] : new_block(b);
    MirSwitchCase *cases = NULL;
    if (total_cases > 0u) {
        cases = mir_alloc(b, (size_t)total_cases * sizeof(MirSwitchCase), sizeof(void *));
        if (cases == NULL) return empty;
    }

    bool discr_signed = (val_ty->kind == STY_INT && val_ty->as.int_ty.is_signed) ||
                        (val_ty->kind == STY_ENUM && val_ty->as.enm.decl->resolved_tag_type->as.int_ty.is_signed);

    uint32_t ci = 0u;
    for (size_t i = 0u; i < arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        if (arm->is_else) continue;
        for (size_t j = 0u; j < arm->pat_count; j++) {
            const CevSwitchPat *pat = &arm->pats[j];
            cases[ci].is_signed = discr_signed;
            if (pat->kind == SPAT_ENUM_VARIANT) {
                const CevEnumVariant *v = &val_ty->as.enm.decl->variants[pat->resolved_variant_idx];
                cases[ci].s_val = v->tag_signed;
                cases[ci].u_val = v->tag_unsigned;
            } else {
                cases[ci].s_val = pat->resolved_i64;
                cases[ci].u_val = pat->resolved_u64;
            }
            cases[ci].target_bb = arm_bbs[i];
            ci++;
        }
    }

    MirTerm sterm;
    memset(&sterm, 0, sizeof(sterm));
    sterm.kind = MIR_TERM_SWITCH_INT;
    sterm.span = sw->span;
    sterm.as.switch_int.discr = discr;
    sterm.as.switch_int.cases = cases;
    sterm.as.switch_int.case_count = total_cases;
    sterm.as.switch_int.default_bb = default_bb;
    set_term(b, sterm);

    if (else_idx == arm_count) {
        b->cur_bb = default_bb;
        MirTerm trap_t;
        memset(&trap_t, 0, sizeof(trap_t));
        trap_t.kind = MIR_TERM_TRAP;
        trap_t.span = sw->span;
        set_term(b, trap_t);
    }

    bool has_val = sw->as.switch_expr.is_value_switch &&
                   sw->sema_type != NULL && !cev_type_is_zst(sw->sema_type);
    MirLocalId res_local = has_val ? new_temp(b, sw->sema_type) : MIR_LOCAL_NONE;
    MirBlockId merge_bb = new_block(b);
    bool any_reaches_merge = false;

    for (size_t i = 0u; i < arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        b->cur_bb = arm_bbs[i];

        if (arm->is_else && arm->else_has_bind && has_cond_place &&
            !(arm->else_bind_name.len == 1u && arm->else_bind_name.ptr[0] == '_')) {
            MirLocalId ctmp = new_temp(b, val_ty);
            MirInst cld;
            memset(&cld, 0, sizeof(cld));
            cld.kind = MIR_INST_LOAD;
            cld.span = arm->else_bind_span;
            cld.as.load.dst = ctmp;
            cld.as.load.src = cond_place;
            emit_inst(b, cld);

            MirInst rc;
            memset(&rc, 0, sizeof(rc));
            rc.kind = MIR_INST_RESULT_CONV;
            rc.span = arm->else_bind_span;
            rc.as.result_conv.dst = map_local(b, arm->else_local_id);
            rc.as.result_conv.src = make_local_op(b, ctmp);
            rc.as.result_conv.src_type = val_ty;
            rc.as.result_conv.dst_type = arm->else_bind_type;
            emit_inst(b, rc);
        } else if (!arm->is_else && arm->pat_count == 1u &&
            arm->pats[0].kind == SPAT_ENUM_VARIANT && has_cond_place) {
            const CevSwitchPat *pat = &arm->pats[0];
            if (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR) {
                MirProj ppr;
                memset(&ppr, 0, sizeof(ppr));
                ppr.kind = MIR_PROJ_ENUM_PAYLOAD;
                ppr.as.variant_idx = (uint32_t)pat->resolved_variant_idx;
                ppr.result_type = val_ty->as.enm.decl->variants[pat->resolved_variant_idx].resolved_payload;
                MirPlace pay_place = place_append_proj(b, cond_place, ppr);
                if (pat->bind_kind == SBIND_VAL && !cond_is_ptr) {
                    MirInst ld;
                    memset(&ld, 0, sizeof(ld));
                    ld.kind = MIR_INST_LOAD;
                    ld.span = pat->bind_span;
                    ld.as.load.dst = map_local(b, pat->local_id);
                    ld.as.load.src = pay_place;
                    emit_inst(b, ld);
                } else {
                    if (!place_has_deref(&pay_place) && pay_place.base < b->fn->local_count) {
                        b->fn->locals[pay_place.base].flags |= MIR_LOCAL_FLAG_ADDR_TAKEN;
                    }
                    MirInst ao;
                    memset(&ao, 0, sizeof(ao));
                    ao.kind = MIR_INST_ADDR_OF;
                    ao.span = pat->bind_span;
                    ao.as.addr_of.dst = map_local(b, pat->local_id);
                    ao.as.addr_of.src = pay_place;
                    emit_inst(b, ao);
                }
            }
        }

        MirOperand av = lower_expr(b, arm->body);
        if (!b->oom && !is_terminated(b)) {
            if (has_val && !arm->body_is_noreturn) {
                emit_assign_local(b, res_local, av, arm->span);
            }
            emit_br(b, merge_bb, arm->span);
            any_reaches_merge = true;
        }
    }

    b->cur_bb = merge_bb;
    if (!any_reaches_merge) {
        MirTerm trap_t;
        memset(&trap_t, 0, sizeof(trap_t));
        trap_t.kind = MIR_TERM_TRAP;
        trap_t.span = sw->span;
        set_term(b, trap_t);
    }
    return has_val ? make_local_op(b, res_local) : make_const_unit_op(sw->sema_type);
}

typedef struct {
    MirPlace lp;
    MirPlace rp;
    const SemaType *ty;
} TupleEqLeaf;

static size_t count_tuple_eq_leaves(const SemaType *ty) {
    if (ty == NULL || cev_type_is_zst(ty)) return 0u;
    if (ty->kind != STY_TUPLE) return 1u;
    size_t total = 0u;
    for (size_t i = 0u; i < ty->as.tuple.elem_count; i++) {
        total += count_tuple_eq_leaves(ty->as.tuple.elems[i]);
    }
    return total;
}

static void collect_tuple_eq_leaves(MirBuilder *b,
                                    MirPlace lp,
                                    MirPlace rp,
                                    const SemaType *ty,
                                    TupleEqLeaf *out,
                                    size_t *out_n) {
    if (b->oom || ty == NULL || cev_type_is_zst(ty)) return;
    if (ty->kind != STY_TUPLE) {
        out[*out_n].lp = lp;
        out[*out_n].rp = rp;
        out[*out_n].ty = ty;
        (*out_n)++;
        return;
    }
    for (size_t i = 0u; i < ty->as.tuple.elem_count; i++) {
        const SemaType *et = ty->as.tuple.elems[i];
        if (cev_type_is_zst(et)) continue;
        MirProj pr;
        memset(&pr, 0, sizeof(pr));
        pr.kind = MIR_PROJ_FIELD;
        pr.result_type = et;
        pr.as.field_idx = (uint32_t)i;
        MirPlace clp = place_append_proj(b, lp, pr);
        MirPlace crp = place_append_proj(b, rp, pr);
        collect_tuple_eq_leaves(b, clp, crp, et, out, out_n);
    }
}

static MirOperand lower_tuple_eq(MirBuilder *b,
                                 const CevExpr *e,
                                 MirOperand lv,
                                 MirOperand rv) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));
    bool is_ne = (e->as.binary.op == TOK_NEQ);
    const SemaType *tup_ty = e->as.binary.lhs->sema_type;
    size_t total_leaves = count_tuple_eq_leaves(tup_ty);
    if (total_leaves == 0u) {
        MirOperand bc;
        memset(&bc, 0, sizeof(bc));
        bc.kind = MIR_OP_CONST_BOOL;
        bc.type = e->sema_type;
        bc.as.bool_val = !is_ne;
        return bc;
    }
    MirLocalId l_loc = operand_to_local(b, lv, e->as.binary.lhs->span, false);
    MirLocalId r_loc = operand_to_local(b, rv, e->as.binary.rhs->span, false);
    if (b->oom) return empty;
    TupleEqLeaf *leaves = mir_alloc(b, total_leaves * sizeof(TupleEqLeaf), sizeof(void *));
    if (leaves == NULL) return empty;
    size_t leaf_n = 0u;
    collect_tuple_eq_leaves(b, make_local_place(b, l_loc), make_local_place(b, r_loc),
                            tup_ty, leaves, &leaf_n);
    if (b->oom) return empty;
    MirLocalId res = new_temp(b, e->sema_type);
    MirBlockId short_bb = new_block(b);
    MirBlockId merge_bb = new_block(b);
    for (size_t li = 0u; li < leaf_n; li++) {
        MirLocalId el = new_temp(b, leaves[li].ty);
        MirInst ldl;
        memset(&ldl, 0, sizeof(ldl));
        ldl.kind = MIR_INST_LOAD;
        ldl.span = e->span;
        ldl.as.load.dst = el;
        ldl.as.load.src = leaves[li].lp;
        emit_inst(b, ldl);

        MirLocalId er = new_temp(b, leaves[li].ty);
        MirInst ldr;
        memset(&ldr, 0, sizeof(ldr));
        ldr.kind = MIR_INST_LOAD;
        ldr.span = e->span;
        ldr.as.load.dst = er;
        ldr.as.load.src = leaves[li].rp;
        emit_inst(b, ldr);

        MirLocalId cmp_loc = new_temp(b, e->sema_type);
        MirInst ci;
        memset(&ci, 0, sizeof(ci));
        ci.kind = MIR_INST_BINARY;
        ci.span = e->span;
        ci.as.binary.dst = cmp_loc;
        ci.as.binary.op = e->as.binary.op;
        ci.as.binary.lhs = make_local_op(b, el);
        ci.as.binary.rhs = make_local_op(b, er);
        emit_inst(b, ci);

        if (li + 1u < leaf_n) {
            MirBlockId next_bb = new_block(b);
            MirTerm cbr;
            memset(&cbr, 0, sizeof(cbr));
            cbr.kind = MIR_TERM_COND_BR;
            cbr.span = e->span;
            cbr.as.cond_br.cond = make_local_op(b, cmp_loc);
            cbr.as.cond_br.true_bb = is_ne ? short_bb : next_bb;
            cbr.as.cond_br.false_bb = is_ne ? next_bb : short_bb;
            set_term(b, cbr);
            b->cur_bb = next_bb;
        } else {
            emit_assign_local(b, res, make_local_op(b, cmp_loc), e->span);
            emit_br(b, merge_bb, e->span);
        }
    }
    b->cur_bb = short_bb;
    MirOperand sv;
    memset(&sv, 0, sizeof(sv));
    sv.kind = MIR_OP_CONST_BOOL;
    sv.type = e->sema_type;
    sv.as.bool_val = is_ne;
    emit_assign_local(b, res, sv, e->span);
    emit_br(b, merge_bb, e->span);
    b->cur_bb = merge_bb;
    return make_local_op(b, res);
}

static MirOperand lower_tuple_lit(MirBuilder *b, const CevExpr *e) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));
    uint32_t ec = (uint32_t)e->as.tuple_lit.elem_count;
    if (ec == 0u) {
        MirOperand u;
        memset(&u, 0, sizeof(u));
        u.kind = MIR_OP_CONST_UNIT;
        u.type = e->sema_type;
        return u;
    }
    MirOperand *elems = mir_alloc(b, (size_t)ec * sizeof(MirOperand), sizeof(void *));
    if (elems == NULL) return empty;
    for (uint32_t i = 0u; i < ec; i++) {
        MirOperand ev = lower_expr(b, e->as.tuple_lit.elems[i]);
        if (b->oom || is_terminated(b)) return empty;
        if (i + 1u < ec && !cev_type_is_zst(e->as.tuple_lit.elems[i]->sema_type)) {
            MirLocalId snap = operand_to_local(b, ev, e->as.tuple_lit.elems[i]->span, true);
            if (b->oom) return empty;
            ev = make_local_op(b, snap);
        }
        elems[i] = ev;
    }
    if (cev_type_is_zst(e->sema_type)) {
        MirOperand u;
        memset(&u, 0, sizeof(u));
        u.kind = MIR_OP_CONST_UNIT;
        u.type = e->sema_type;
        return u;
    }
    MirLocalId dst = new_temp(b, e->sema_type);
    MirInst in;
    memset(&in, 0, sizeof(in));
    in.kind = MIR_INST_TUPLE_INIT;
    in.span = e->span;
    in.as.array_init.dst = dst;
    in.as.array_init.elems = elems;
    in.as.array_init.elem_count = ec;
    emit_inst(b, in);
    return make_local_op(b, dst);
}

static MirOperand lower_tuple_index_expr(MirBuilder *b, const CevExpr *e) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));
    if (cev_type_is_zst(e->sema_type)) {
        (void)lower_expr(b, e->as.tuple_index.target);
        MirOperand u;
        memset(&u, 0, sizeof(u));
        u.kind = MIR_OP_CONST_UNIT;
        u.type = e->sema_type;
        return u;
    }
    MirPlace pl = lower_place(b, e, false);
    if (b->oom || is_terminated(b)) return empty;
    MirLocalId dst = new_temp(b, e->sema_type);
    MirInst in;
    memset(&in, 0, sizeof(in));
    in.kind = MIR_INST_LOAD;
    in.span = e->span;
    in.as.load.dst = dst;
    in.as.load.src = pl;
    emit_inst(b, in);
    return make_local_op(b, dst);
}

static MirOperand lower_layout_query(MirBuilder *b, const CevExpr *e, bool is_align, const SemaType *target_ty) {
    MirLocalId dst = new_temp(b, e->sema_type);
    MirInst in;
    memset(&in, 0, sizeof(in));
    in.kind = MIR_INST_BUILTIN;
    in.span = e->span;
    in.as.builtin.dst = dst;
    in.as.builtin.kind = is_align ? MIR_BUILTIN_ALIGNOF : MIR_BUILTIN_SIZEOF;
    in.as.builtin.target_type = target_ty;
    emit_inst(b, in);
    return make_local_op(b, dst);
}

static MirOperand lower_expr(MirBuilder *b, const CevExpr *e) {
    MirOperand empty;
    memset(&empty, 0, sizeof(empty));
    if (e == NULL || b->oom || is_terminated(b)) {
        return empty;
    }

    switch (e->kind) {
    case EXPR_TYPE_ARG:
    case EXPR_EMIT_STRUCT:
    case EXPR_EMIT_ENUM:
    case EXPR_POSTFIX_EXPR_TYPE:
    case EXPR_POSTFIX_FIELD_BY_NAME:
        return empty;
    case EXPR_RECEIVE: {
        const SemaType *qtype = e->sema_type;
        bool has_val = (qtype != NULL && !cev_type_is_zst(qtype));
        MirLocalId dst = has_val ? new_temp(b, qtype) : MIR_LOCAL_NONE;
        uint32_t cut_id = b->fn->cut_count++;
        MirBlockId resume_bb = new_block(b);
        MirTerm rt;
        memset(&rt, 0, sizeof(rt));
        rt.kind = MIR_TERM_REENTRANT_RECV;
        rt.span = e->span;
        rt.as.reentrant_recv.cut_id = cut_id;
        rt.as.reentrant_recv.dst = dst;
        rt.as.reentrant_recv.resume_bb = resume_bb;
        set_term(b, rt);
        b->cur_bb = resume_bb;
        return has_val ? make_local_op(b, dst) : make_const_unit_op(qtype);
    }
    case EXPR_INT: {
        uint64_t mag = parse_u64_lit(e->as.num_lit.text);
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.type = e->sema_type;
        if (e->sema_type != NULL && e->sema_type->kind == STY_INT && e->sema_type->as.int_ty.is_signed) {
            op.kind = MIR_OP_CONST_INT;
            if (e->as.num_lit.is_neg) {
                op.as.i64_val = (mag == 0u) ? 0 : (-(int64_t)(mag - 1u) - 1);
            } else {
                op.as.i64_val = (int64_t)mag;
            }
        } else {
            op.kind = MIR_OP_CONST_UINT;
            op.as.u64_val = mag;
            op.num_is_neg = e->as.num_lit.is_neg;
        }
        return op;
    }
    case EXPR_FLOAT: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.kind = MIR_OP_CONST_FLOAT;
        op.type = e->sema_type;
        op.as.num_text = e->as.num_lit.text;
        op.num_is_neg = e->as.num_lit.is_neg;
        return op;
    }
    case EXPR_CHAR: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.type = e->sema_type;
        if (e->sema_type != NULL && e->sema_type->kind == STY_INT && e->sema_type->as.int_ty.is_signed) {
            op.kind = MIR_OP_CONST_INT;
            op.as.i64_val = (int64_t)e->as.char_lit.value;
        } else {
            op.kind = MIR_OP_CONST_UINT;
            op.as.u64_val = (uint64_t)e->as.char_lit.value;
        }
        return op;
    }
    case EXPR_BOOL: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.kind = MIR_OP_CONST_BOOL;
        op.type = e->sema_type;
        op.as.bool_val = e->as.bool_lit.value;
        return op;
    }
    case EXPR_NULL: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.kind = MIR_OP_CONST_NULL;
        op.type = e->sema_type;
        return op;
    }
    case EXPR_DOT_VARIANT: {
        MirOperand pay_op;
        memset(&pay_op, 0, sizeof(pay_op));
        if (e->as.dot_variant.has_arg) {
            pay_op = lower_expr(b, e->as.dot_variant.arg);
            if (b->oom || is_terminated(b)) return empty;
        }
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_ENUM_INIT;
        in.span = e->span;
        in.as.enum_init.dst = dst;
        in.as.enum_init.decl = e->as.dot_variant.enum_decl;
        in.as.enum_init.variant_idx = (uint32_t)e->as.dot_variant.variant_idx;
        in.as.enum_init.has_payload = e->as.dot_variant.has_arg;
        in.as.enum_init.payload = pay_op;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_STR: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.kind = MIR_OP_CONST_STR;
        op.type = e->sema_type;
        op.as.str_val.raw_text = e->as.str_lit.text;
        op.as.str_val.bytes = e->as.str_lit.bytes;
        op.as.str_val.byte_len = e->as.str_lit.byte_len;
        return op;
    }
    case EXPR_IDENT: {
        if (e->as.ident.is_local) {
            return make_local_op(b, map_local(b, e->as.ident.local_id));
        }
        if (e->as.ident.is_global && e->as.ident.global_decl != NULL) {
            MirPlace p = lower_place(b, e, false);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId dst = new_temp(b, e->sema_type);
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_LOAD;
            in.span = e->span;
            in.as.load.dst = dst;
            in.as.load.src = p;
            emit_inst(b, in);
            return make_local_op(b, dst);
        }
        if (e->sema_type != NULL && e->sema_type->kind == STY_FN && e->sema_type->as.fn.decl != NULL) {
            MirOperand op;
            memset(&op, 0, sizeof(op));
            op.kind = MIR_OP_CONST_FN;
            op.type = e->sema_type;
            op.as.fn_decl = e->sema_type->as.fn.decl;
            return op;
        }
        return empty;
    }
    case EXPR_STRUCT_LIT: {
        const CevStructDecl *sd = e->sema_type->as.strct.decl;
        uint32_t fc = (uint32_t)sd->field_count;
        MirOperand *vals = NULL;
        if (fc > 0u) {
            vals = mir_alloc(b, (size_t)fc * sizeof(MirOperand), sizeof(void *));
            if (vals == NULL) return empty;
            for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
                uint32_t fi = find_struct_field_idx(sd, e->as.struct_lit.fields[i].name);
                MirOperand fv = lower_expr(b, e->as.struct_lit.fields[i].value);
                if (b->oom || is_terminated(b)) return empty;
                if (i + 1u < e->as.struct_lit.field_count &&
                    !cev_type_is_zst(e->as.struct_lit.fields[i].value->sema_type)) {
                    MirLocalId snap = operand_to_local(b, fv, e->as.struct_lit.fields[i].value->span, true);
                    if (b->oom) return empty;
                    fv = make_local_op(b, snap);
                }
                vals[fi] = fv;
            }
        }
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_STRUCT_INIT;
        in.span = e->span;
        in.as.struct_init.dst = dst;
        in.as.struct_init.decl = sd;
        in.as.struct_init.fields = vals;
        in.as.struct_init.field_count = fc;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_ARRAY_LIT: {
        uint32_t ec = (uint32_t)e->as.array_lit.elem_count;
        MirOperand *elems = NULL;
        if (ec > 0u) {
            elems = mir_alloc(b, (size_t)ec * sizeof(MirOperand), sizeof(void *));
            if (elems == NULL) return empty;
            for (uint32_t i = 0u; i < ec; i++) {
                MirOperand ev = lower_expr(b, e->as.array_lit.elems[i]);
                if (b->oom || is_terminated(b)) return empty;
                if (i + 1u < ec && !cev_type_is_zst(e->as.array_lit.elems[i]->sema_type)) {
                    MirLocalId snap = operand_to_local(b, ev, e->as.array_lit.elems[i]->span, true);
                    if (b->oom) return empty;
                    ev = make_local_op(b, snap);
                }
                elems[i] = ev;
            }
        }
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_ARRAY_INIT;
        in.span = e->span;
        in.as.array_init.dst = dst;
        in.as.array_init.elems = elems;
        in.as.array_init.elem_count = ec;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_TUPLE_LIT:
        return lower_tuple_lit(b, e);
    case EXPR_POSTFIX_TUPLE_INDEX:
        return lower_tuple_index_expr(b, e);
    case EXPR_POSTFIX_ADDR: {
        MirPlace p = lower_place(b, e->as.unary.target, false);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst = emit_addr_of_place(b, p, e->sema_type, e->span);
        return make_local_op(b, dst);
    }
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_INDEX: {
        MirPlace p = lower_place(b, e, false);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_LOAD;
        in.span = e->span;
        in.as.load.dst = dst;
        in.as.load.src = p;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_POSTFIX_SLICE: {
        const CevExpr *tgt = e->as.slice.target;
        const SemaType *tt = tgt->sema_type;
        bool has_lo = (e->as.slice.lo != NULL);
        bool has_hi = (e->as.slice.hi != NULL);
        MirOperand base_op;
        uint8_t base_kind = 0u;
        uint64_t arr_len = 0u;
        if (tt->kind == STY_ARRAY) {
            MirPlace bp = lower_place(b, tgt, has_lo || has_hi);
            if (b->oom || is_terminated(b)) return empty;
            SemaType *pty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
            if (pty == NULL) return empty;
            memset(pty, 0, sizeof(*pty));
            pty->kind = STY_PTR;
            pty->as.ptr.inner = tt->as.array.elem;
            MirLocalId ptr_loc = new_temp(b, pty);
            MirInst ao;
            memset(&ao, 0, sizeof(ao));
            ao.kind = MIR_INST_ADDR_OF;
            ao.span = tgt->span;
            ao.as.addr_of.dst = ptr_loc;
            ao.as.addr_of.src = bp;
            emit_inst(b, ao);
            base_op = make_local_op(b, ptr_loc);
            base_kind = 0u;
            arr_len = tt->as.array.len;
        } else if (tt->kind == STY_SLICE || tt->kind == STY_STR) {
            base_op = lower_expr(b, tgt);
            if (b->oom || is_terminated(b)) return empty;
            if (has_lo || has_hi) {
                MirLocalId snap = operand_to_local(b, base_op, tgt->span, true);
                if (b->oom) return empty;
                base_op = make_local_op(b, snap);
            }
            base_kind = 1u;
        } else {
            base_op = lower_expr(b, tgt);
            if (b->oom || is_terminated(b)) return empty;
            if (has_lo || has_hi) {
                MirLocalId snap = operand_to_local(b, base_op, tgt->span, true);
                if (b->oom) return empty;
                base_op = make_local_op(b, snap);
            }
            base_kind = 2u;
        }
        MirOperand lo_op;
        memset(&lo_op, 0, sizeof(lo_op));
        if (has_lo) {
            lo_op = lower_expr(b, e->as.slice.lo);
            if (b->oom || is_terminated(b)) return empty;
            if (has_hi) {
                MirLocalId snap = operand_to_local(b, lo_op, e->as.slice.lo->span, true);
                if (b->oom) return empty;
                lo_op = make_local_op(b, snap);
            }
        }
        MirOperand hi_op;
        memset(&hi_op, 0, sizeof(hi_op));
        if (has_hi) {
            hi_op = lower_expr(b, e->as.slice.hi);
            if (b->oom || is_terminated(b)) return empty;
        }
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_SLICE;
        in.span = e->span;
        in.as.slice.dst = dst;
        in.as.slice.base_kind = base_kind;
        in.as.slice.base = base_op;
        in.as.slice.arr_len = arr_len;
        in.as.slice.has_lo = has_lo;
        in.as.slice.has_hi = has_hi;
        in.as.slice.lo = lo_op;
        in.as.slice.hi = hi_op;
        in.as.slice.lo_type = has_lo ? e->as.slice.lo->sema_type : NULL;
        in.as.slice.hi_type = has_hi ? e->as.slice.hi->sema_type : NULL;
        in.as.slice.elem_type = (e->sema_type->kind == STY_SLICE) ? e->sema_type->as.slice.elem : NULL;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_RESULT_LIFT: {
        CevExpr *inner = e->as.unary.target;
        MirOperand src_op = lower_expr(b, inner);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId src_loc = operand_to_local(b, src_op, e->span, false);
        MirLocalId dst_loc = new_temp(b, e->sema_type);
        MirInst rc;
        memset(&rc, 0, sizeof(rc));
        rc.kind = MIR_INST_RESULT_CONV;
        rc.span = e->span;
        rc.as.result_conv.dst = dst_loc;
        rc.as.result_conv.src = make_local_op(b, src_loc);
        rc.as.result_conv.src_type = inner->sema_type;
        rc.as.result_conv.dst_type = e->sema_type;
        emit_inst(b, rc);
        return make_local_op(b, dst_loc);
    }
    case EXPR_OPT_LIFT: {
        CevExpr *inner = e->as.unary.target;
        MirOperand src_op = lower_expr(b, inner);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst_loc = new_temp(b, e->sema_type);
        MirInst ci;
        memset(&ci, 0, sizeof(ci));
        ci.kind = MIR_INST_CAST;
        ci.span = e->span;
        ci.as.cast.dst = dst_loc;
        ci.as.cast.from_type = inner->sema_type;
        ci.as.cast.to_type = e->sema_type;
        ci.as.cast.src = src_op;
        emit_inst(b, ci);
        return make_local_op(b, dst_loc);
    }
    case EXPR_POSTFIX_OPT_UNWRAP: {
        CevExpr *target = e->as.unary.target;
        MirOperand opt_op = lower_expr(b, target);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst_loc = new_temp(b, e->sema_type);
        MirInst ui;
        memset(&ui, 0, sizeof(ui));
        ui.kind = MIR_INST_OPT_UNWRAP;
        ui.span = e->span;
        ui.as.opt_op.dst = dst_loc;
        ui.as.opt_op.src = opt_op;
        ui.as.opt_op.opt_type = target->sema_type;
        emit_inst(b, ui);
        return make_local_op(b, dst_loc);
    }
    case EXPR_POSTFIX_RESULT_TRAP: {
        CevExpr *target = e->as.unary.target;
        MirOperand res_op = lower_expr(b, target);
        if (b->oom || is_terminated(b)) return empty;

        MirLocalId res_loc = operand_to_local(b, res_op, e->span, false);
        const CevEnumDecl *res_decl = target->sema_type->as.enm.decl;

        MirLocalId tag_loc = new_temp(b, res_decl->resolved_tag_type);
        MirInst ti;
        memset(&ti, 0, sizeof(ti));
        ti.kind = MIR_INST_ENUM_TAG;
        ti.span = e->span;
        ti.as.enum_tag.dst = tag_loc;
        ti.as.enum_tag.decl = res_decl;
        ti.as.enum_tag.src = make_local_op(b, res_loc);
        emit_inst(b, ti);

        MirBlockId ok_bb = new_block(b);
        MirBlockId err_bb = new_block(b);
        MirSwitchCase *sc = mir_alloc(b, sizeof(MirSwitchCase), sizeof(void *));
        if (b->oom || sc == NULL) return empty;
        sc[0].is_signed = false;
        sc[0].s_val = 0;
        sc[0].u_val = 0u;
        sc[0].target_bb = ok_bb;

        MirTerm swt;
        memset(&swt, 0, sizeof(swt));
        swt.kind = MIR_TERM_SWITCH_INT;
        swt.span = e->span;
        swt.as.switch_int.discr = make_local_op(b, tag_loc);
        swt.as.switch_int.cases = sc;
        swt.as.switch_int.case_count = 1u;
        swt.as.switch_int.default_bb = err_bb;
        set_term(b, swt);

        /* Unconditional trap in all 4 optimization modes on error result. */
        b->cur_bb = err_bb;
        MirTerm trap_t;
        memset(&trap_t, 0, sizeof(trap_t));
        trap_t.kind = MIR_TERM_TRAP;
        trap_t.span = e->span;
        trap_t.as.trap.trap_sym = "@.trap.result_unwrap";
        set_term(b, trap_t);

        b->cur_bb = ok_bb;
        if (e->sema_type == NULL || cev_type_is_zst(e->sema_type)) {
            return make_const_unit_op(e->sema_type);
        }
        MirProj ok_proj;
        memset(&ok_proj, 0, sizeof(ok_proj));
        ok_proj.kind = MIR_PROJ_ENUM_PAYLOAD;
        ok_proj.as.variant_idx = 0u;
        ok_proj.result_type = e->sema_type;
        MirPlace res_place = make_local_place(b, res_loc);
        MirPlace ok_pay_place = place_append_proj(b, res_place, ok_proj);
        MirLocalId ok_loc = new_temp(b, e->sema_type);
        MirInst ld;
        memset(&ld, 0, sizeof(ld));
        ld.kind = MIR_INST_LOAD;
        ld.span = e->span;
        ld.as.load.dst = ok_loc;
        ld.as.load.src = ok_pay_place;
        emit_inst(b, ld);
        return make_local_op(b, ok_loc);
    }
    case EXPR_POSTFIX_OK_OR: {
        CevExpr *target = e->as.ok_or.target;
        CevExpr *err_expr = e->as.ok_or.err_expr;
        MirOperand opt_op = lower_expr(b, target);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId opt_loc = operand_to_local(b, opt_op, target->span, false);

        SemaType *bool_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
        if (bool_ty == NULL) return empty;
        memset(bool_ty, 0, sizeof(*bool_ty));
        bool_ty->kind = STY_BOOL;
        MirLocalId is_null_loc = new_temp(b, bool_ty);
        MirInst ni;
        memset(&ni, 0, sizeof(ni));
        ni.kind = MIR_INST_OPT_IS_NULL;
        ni.span = e->span;
        ni.as.opt_op.dst = is_null_loc;
        ni.as.opt_op.src = make_local_op(b, opt_loc);
        ni.as.opt_op.opt_type = target->sema_type;
        emit_inst(b, ni);

        const CevEnumDecl *res_decl = e->sema_type->as.enm.decl;
        MirLocalId res_loc = new_temp(b, e->sema_type);
        MirBlockId err_bb = new_block(b);
        MirBlockId ok_bb = new_block(b);
        MirBlockId merge_bb = new_block(b);

        MirTerm br;
        memset(&br, 0, sizeof(br));
        br.kind = MIR_TERM_COND_BR;
        br.span = e->span;
        br.as.cond_br.cond = make_local_op(b, is_null_loc);
        br.as.cond_br.true_bb = err_bb;
        br.as.cond_br.false_bb = ok_bb;
        set_term(b, br);

        b->cur_bb = ok_bb;
        MirLocalId unwrapped = new_temp(b, res_decl->result_ok_type);
        MirInst ci;
        memset(&ci, 0, sizeof(ci));
        ci.kind = MIR_INST_CAST;
        ci.span = e->span;
        ci.as.cast.dst = unwrapped;
        ci.as.cast.from_type = target->sema_type;
        ci.as.cast.to_type = res_decl->result_ok_type;
        ci.as.cast.src = make_local_op(b, opt_loc);
        emit_inst(b, ci);

        MirInst ei;
        memset(&ei, 0, sizeof(ei));
        ei.kind = MIR_INST_ENUM_INIT;
        ei.span = e->span;
        ei.as.enum_init.dst = res_loc;
        ei.as.enum_init.decl = res_decl;
        ei.as.enum_init.variant_idx = 0u;
        ei.as.enum_init.has_payload = true;
        ei.as.enum_init.payload = make_local_op(b, unwrapped);
        emit_inst(b, ei);
        emit_br(b, merge_bb, e->span);

        b->cur_bb = err_bb;
        MirOperand err_op = lower_expr(b, err_expr);
        if (!b->oom && !is_terminated(b)) {
            MirLocalId err_loc = operand_to_local(b, err_op, err_expr->span, false);
            MirInst rc;
            memset(&rc, 0, sizeof(rc));
            rc.kind = MIR_INST_RESULT_CONV;
            rc.span = e->span;
            rc.as.result_conv.dst = res_loc;
            rc.as.result_conv.src = make_local_op(b, err_loc);
            rc.as.result_conv.src_type = err_expr->sema_type;
            rc.as.result_conv.dst_type = e->sema_type;
            emit_inst(b, rc);
            emit_br(b, merge_bb, e->span);
        }

        b->cur_bb = merge_bb;
        return make_local_op(b, res_loc);
    }
    case EXPR_POSTFIX_UNWRAP: {
        CevExpr *target = e->as.unary.target;
        const CevFnDecl *handler_fn = e->as.unary.resolved_handler;
        MirOperand res_op = lower_expr(b, target);
        if (b->oom || is_terminated(b)) return empty;

        MirLocalId res_loc = operand_to_local(b, res_op, e->span, false);
        const CevEnumDecl *res_decl = target->sema_type->as.enm.decl;

        MirLocalId tag_loc = new_temp(b, res_decl->resolved_tag_type);
        MirInst ti;
        memset(&ti, 0, sizeof(ti));
        ti.kind = MIR_INST_ENUM_TAG;
        ti.span = e->span;
        ti.as.enum_tag.dst = tag_loc;
        ti.as.enum_tag.decl = res_decl;
        ti.as.enum_tag.src = make_local_op(b, res_loc);
        emit_inst(b, ti);

        MirBlockId ok_bb = new_block(b);
        MirBlockId err_bb = new_block(b);
        MirSwitchCase *sc = mir_alloc(b, sizeof(MirSwitchCase), sizeof(void *));
        if (b->oom || sc == NULL) return empty;
        sc[0].is_signed = false;
        sc[0].s_val = 0;
        sc[0].u_val = 0u;
        sc[0].target_bb = ok_bb;

        MirTerm swt;
        memset(&swt, 0, sizeof(swt));
        swt.kind = MIR_TERM_SWITCH_INT;
        swt.span = e->span;
        swt.as.switch_int.discr = make_local_op(b, tag_loc);
        swt.as.switch_int.cases = sc;
        swt.as.switch_int.case_count = 1u;
        swt.as.switch_int.default_bb = err_bb;
        set_term(b, swt);

        /* Error path: direct propagation, static package conversion handler, or hard trap handler. */
        b->cur_bb = err_bb;
        if (handler_fn != NULL && handler_fn->is_handler_trap) {
            if (handler_fn->body != NULL) {
                const SemaType *err_in_ty = res_decl->result_err_type;
                MirLocalId err_in_loc = new_temp(b, err_in_ty);
                MirInst unlift;
                memset(&unlift, 0, sizeof(unlift));
                unlift.kind = MIR_INST_RESULT_CONV;
                unlift.span = e->span;
                unlift.as.result_conv.dst = err_in_loc;
                unlift.as.result_conv.src = make_local_op(b, res_loc);
                unlift.as.result_conv.src_type = target->sema_type;
                unlift.as.result_conv.dst_type = err_in_ty;
                emit_inst(b, unlift);

                SemaType *h_ft = mir_alloc(b, sizeof(SemaType), sizeof(void *));
                SemaType **h_pt = mir_alloc(b, sizeof(SemaType *), sizeof(void *));
                MirOperand *h_args = mir_alloc(b, sizeof(MirOperand), sizeof(void *));
                if (b->oom || h_ft == NULL || h_pt == NULL || h_args == NULL) return empty;
                memset(h_ft, 0, sizeof(*h_ft));
                h_ft->kind = STY_FN;
                h_ft->as.fn.is_sync = true;
                h_ft->as.fn.is_extern = false;
                h_ft->as.fn.param_count = 1u;
                h_pt[0] = handler_fn->params[0].resolved_type;
                h_ft->as.fn.param_types = h_pt;
                h_ft->as.fn.ret_type = handler_fn->resolved_ret_type;
                h_ft->as.fn.decl = (CevFnDecl *)handler_fn;

                MirOperand h_cal;
                memset(&h_cal, 0, sizeof(h_cal));
                h_cal.kind = MIR_OP_CONST_FN;
                h_cal.type = h_ft;
                h_cal.as.fn_decl = handler_fn;
                h_args[0] = make_local_op(b, err_in_loc);

                MirInst call_h;
                memset(&call_h, 0, sizeof(call_h));
                call_h.kind = MIR_INST_CALL_SYNC;
                call_h.span = e->span;
                call_h.as.call_sync.dst = MIR_LOCAL_NONE;
                call_h.as.call_sync.fn_type = h_ft;
                call_h.as.call_sync.callee = h_cal;
                call_h.as.call_sync.args = h_args;
                call_h.as.call_sync.arg_count = 1u;
                call_h.as.call_sync.is_extern = false;
                call_h.as.call_sync.is_direct = true;
                emit_inst(b, call_h);
            }
            MirTerm trap_t;
            memset(&trap_t, 0, sizeof(trap_t));
            trap_t.kind = MIR_TERM_TRAP;
            trap_t.span = e->span;
            trap_t.as.trap.trap_sym = "@.trap.handler";
            set_term(b, trap_t);
        } else if (handler_fn != NULL) {
            const SemaType *err_in_ty = res_decl->result_err_type;
            const SemaType *err_out_ty = handler_fn->resolved_ret_type;

            MirLocalId err_in_loc = new_temp(b, err_in_ty);
            MirInst unlift;
            memset(&unlift, 0, sizeof(unlift));
            unlift.kind = MIR_INST_RESULT_CONV;
            unlift.span = e->span;
            unlift.as.result_conv.dst = err_in_loc;
            unlift.as.result_conv.src = make_local_op(b, res_loc);
            unlift.as.result_conv.src_type = target->sema_type;
            unlift.as.result_conv.dst_type = err_in_ty;
            emit_inst(b, unlift);

            SemaType *h_ft = mir_alloc(b, sizeof(SemaType), sizeof(void *));
            SemaType **h_pt = mir_alloc(b, sizeof(SemaType *), sizeof(void *));
            MirOperand *h_args = mir_alloc(b, sizeof(MirOperand), sizeof(void *));
            if (b->oom || h_ft == NULL || h_pt == NULL || h_args == NULL) return empty;
            memset(h_ft, 0, sizeof(*h_ft));
            h_ft->kind = STY_FN;
            h_ft->as.fn.is_sync = true;
            h_ft->as.fn.is_extern = false;
            h_ft->as.fn.param_count = 1u;
            h_pt[0] = handler_fn->params[0].resolved_type;
            h_ft->as.fn.param_types = h_pt;
            h_ft->as.fn.ret_type = handler_fn->resolved_ret_type;
            h_ft->as.fn.decl = (CevFnDecl *)handler_fn;

            MirOperand h_cal;
            memset(&h_cal, 0, sizeof(h_cal));
            h_cal.kind = MIR_OP_CONST_FN;
            h_cal.type = h_ft;
            h_cal.as.fn_decl = handler_fn;
            h_args[0] = make_local_op(b, err_in_loc);

            MirLocalId err_out_loc = new_temp(b, err_out_ty);
            MirInst call_h;
            memset(&call_h, 0, sizeof(call_h));
            call_h.kind = MIR_INST_CALL_SYNC;
            call_h.span = e->span;
            call_h.as.call_sync.dst = err_out_loc;
            call_h.as.call_sync.fn_type = h_ft;
            call_h.as.call_sync.callee = h_cal;
            call_h.as.call_sync.args = h_args;
            call_h.as.call_sync.arg_count = 1u;
            call_h.as.call_sync.is_extern = false;
            call_h.as.call_sync.is_direct = true;
            emit_inst(b, call_h);

            MirLocalId ret_loc = new_temp(b, active_fn_decl(b)->resolved_ret_type);
            MirInst lift;
            memset(&lift, 0, sizeof(lift));
            lift.kind = MIR_INST_RESULT_CONV;
            lift.span = e->span;
            lift.as.result_conv.dst = ret_loc;
            lift.as.result_conv.src = make_local_op(b, err_out_loc);
            lift.as.result_conv.src_type = err_out_ty;
            lift.as.result_conv.dst_type = active_fn_decl(b)->resolved_ret_type;
            emit_inst(b, lift);

            emit_defers_up_to(b, NULL, true, true);
            emit_return_exit(b, true, make_local_op(b, ret_loc), e->span);
        } else {
            MirLocalId ret_loc = new_temp(b, active_fn_decl(b)->resolved_ret_type);
            MirInst rci;
            memset(&rci, 0, sizeof(rci));
            rci.kind = MIR_INST_RESULT_CONV;
            rci.span = e->span;
            rci.as.result_conv.dst = ret_loc;
            rci.as.result_conv.src = make_local_op(b, res_loc);
            rci.as.result_conv.src_type = target->sema_type;
            rci.as.result_conv.dst_type = active_fn_decl(b)->resolved_ret_type;
            emit_inst(b, rci);

            emit_defers_up_to(b, NULL, true, true);
            emit_return_exit(b, true, make_local_op(b, ret_loc), e->span);
        }

        /* Ok path: extract Ok payload (or return unit for void ! E). */
        b->cur_bb = ok_bb;
        if (e->sema_type == NULL || cev_type_is_zst(e->sema_type)) {
            MirOperand u;
            memset(&u, 0, sizeof(u));
            u.kind = MIR_OP_CONST_UNIT;
            u.type = e->sema_type;
            return u;
        }
        MirProj ok_proj;
        memset(&ok_proj, 0, sizeof(ok_proj));
        ok_proj.kind = MIR_PROJ_ENUM_PAYLOAD;
        ok_proj.as.variant_idx = 0u;
        ok_proj.result_type = e->sema_type;
        MirPlace res_place = make_local_place(b, res_loc);
        MirPlace ok_pay_place = place_append_proj(b, res_place, ok_proj);

        MirLocalId ok_val_loc = new_temp(b, e->sema_type);
        MirInst old;
        memset(&old, 0, sizeof(old));
        old.kind = MIR_INST_LOAD;
        old.span = e->span;
        old.as.load.dst = ok_val_loc;
        old.as.load.src = ok_pay_place;
        emit_inst(b, old);
        return make_local_op(b, ok_val_loc);
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_pkg_fn && e->as.field.fn_decl != NULL) {
            MirOperand op;
            memset(&op, 0, sizeof(op));
            op.kind = MIR_OP_CONST_FN;
            op.type = e->sema_type;
            op.as.fn_decl = e->as.field.fn_decl;
            return op;
        }
        if (e->as.field.is_pkg_global && e->as.field.global_decl != NULL) {
            MirPlace gp = lower_place(b, e, false);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId dst = new_temp(b, e->sema_type);
            MirInst ld;
            memset(&ld, 0, sizeof(ld));
            ld.kind = MIR_INST_LOAD;
            ld.span = e->span;
            ld.as.load.dst = dst;
            ld.as.load.src = gp;
            emit_inst(b, ld);
            return make_local_op(b, dst);
        }
        if (e->as.field.is_enum_val) {
            MirLocalId dst = new_temp(b, e->sema_type);
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_ENUM_INIT;
            in.span = e->span;
            in.as.enum_init.dst = dst;
            in.as.enum_init.decl = e->as.field.enum_decl;
            in.as.enum_init.variant_idx = (uint32_t)e->as.field.variant_idx;
            in.as.enum_init.has_payload = false;
            emit_inst(b, in);
            return make_local_op(b, dst);
        }
        const SemaType *tt = e->as.field.target->sema_type;
        if (tt->kind == STY_TUPLE || tt->kind == STY_VOID) {
            (void)lower_expr(b, e->as.field.target);
            if (b->oom || is_terminated(b)) return empty;
            MirOperand op;
            memset(&op, 0, sizeof(op));
            op.kind = MIR_OP_CONST_UINT;
            op.type = e->sema_type;
            op.as.u64_val = (tt->kind == STY_TUPLE) ? (uint64_t)tt->as.tuple.elem_count : 0u;
            return op;
        }
        if (tt->kind == STY_ARRAY) {
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                MirPlace p = lower_place(b, e->as.field.target, false);
                if (b->oom || is_terminated(b)) return empty;
                MirLocalId dst = emit_addr_of_place(b, p, e->sema_type, e->span);
                return make_local_op(b, dst);
            }
            (void)lower_expr(b, e->as.field.target);
            if (b->oom || is_terminated(b)) return empty;
            MirOperand op;
            memset(&op, 0, sizeof(op));
            op.kind = MIR_OP_CONST_UINT;
            op.type = e->sema_type;
            op.as.u64_val = tt->as.array.len;
            return op;
        }
        MirPlace p = lower_place(b, e, false);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_LOAD;
        in.span = e->span;
        in.as.load.dst = dst;
        in.as.load.src = p;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_POSTFIX_CAST: {
        MirOperand src = lower_expr(b, e->as.cast.target);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst = new_temp(b, e->as.cast.resolved_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_CAST;
        in.span = e->span;
        in.as.cast.dst = dst;
        in.as.cast.from_type = e->as.cast.target->sema_type;
        in.as.cast.to_type = e->as.cast.resolved_type;
        in.as.cast.src = src;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN:
        return lower_layout_query(b, e, e->kind == EXPR_POSTFIX_ALIGN, e->as.unary.target->sema_type);
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN:
        return lower_layout_query(b, e, e->kind == EXPR_TYPE_ALIGN, e->as.type_query.resolved_type);
    case EXPR_TYPE_OWNERSHIP: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.kind = MIR_OP_CONST_UINT;
        op.type = e->sema_type;
        op.as.u64_val = (uint64_t)cev_type_ownership(e->as.type_query.resolved_type);
        return op;
    }
    case EXPR_MOVE: {
        const CevExpr *t = e->as.unary.target;
        if (t->kind == EXPR_IDENT && !t->as.ident.is_global) {
            MirLocalId src_lid = map_local(b, t->as.ident.local_id);
            MirLocalId dst_lid = new_temp(b, e->sema_type);
            MirInst mv;
            memset(&mv, 0, sizeof(mv));
            mv.kind = MIR_INST_MOVE;
            mv.span = e->span;
            mv.as.move_op.dst = dst_lid;
            mv.as.move_op.src = src_lid;
            emit_inst(b, mv);
            return make_local_op(b, dst_lid);
        }
        return lower_expr(b, t);
    }
    case EXPR_TYPE_INFO:
    case EXPR_TYPE_OF: {
        MirOperand op;
        memset(&op, 0, sizeof(op));
        op.kind = MIR_OP_TYPE_INFO;
        op.type = e->sema_type;
        op.as.type_info_target = (e->kind == EXPR_TYPE_INFO)
                                     ? e->as.type_query.resolved_type
                                     : e->as.unary.target->sema_type;
        return op;
    }
    case EXPR_POSTFIX_TAG: {
        MirOperand src = lower_expr(b, e->as.unary.target);
        if (b->oom || is_terminated(b)) return empty;
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_ENUM_TAG;
        in.span = e->span;
        in.as.enum_tag.dst = dst;
        in.as.enum_tag.decl = e->as.unary.target->sema_type->as.enm.decl;
        in.as.enum_tag.src = src;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_CALL:
        if (e->comptime_val != NULL) {
            MirOperand op;
            memset(&op, 0, sizeof(op));
            op.kind = MIR_OP_COMPTIME_VAL;
            op.type = e->sema_type;
            op.as.comptime_val = e->comptime_val;
            return op;
        }
        return lower_call(b, e, false);
    case EXPR_BUILTIN_CALL: {
        CevStr n = e->as.builtin.name;
        if (cev_str_eq_cstr(n, "@comptime")) {
            if (e->comptime_val != NULL) {
                MirOperand op;
                memset(&op, 0, sizeof(op));
                op.kind = MIR_OP_COMPTIME_VAL;
                op.type = e->sema_type;
                op.as.comptime_val = e->comptime_val;
                return op;
            }
            return lower_expr(b, e->as.builtin.args[0]);
        }
        if (cev_str_eq_cstr(n, "@mbox_empty")) {
            MirLocalId dst = new_temp(b, e->sema_type);
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.kind = MIR_BUILTIN_MBOX_EMPTY;
            in.as.builtin.dst = dst;
            in.as.builtin.arg_count = 0u;
            emit_inst(b, in);
            return make_local_op(b, dst);
        }
        if (cev_str_eq_cstr(n, "@yield")) {
            uint32_t cut_id = b->fn->cut_count++;
            MirBlockId resume_bb = new_block(b);
            MirTerm t;
            memset(&t, 0, sizeof(t));
            t.kind = MIR_TERM_YIELD;
            t.span = e->span;
            t.as.yield_term.cut_id = cut_id;
            t.as.yield_term.resume_bb = resume_bb;
            set_term(b, t);
            b->cur_bb = resume_bb;
            return empty;
        }
        if (cev_str_eq_cstr(n, "@__read_cycle_counter")) {
            MirLocalId dst = new_temp(b, e->sema_type);
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.kind = MIR_BUILTIN_READ_CYCLE_COUNTER;
            in.as.builtin.dst = dst;
            in.as.builtin.arg_count = 0u;
            emit_inst(b, in);
            return make_local_op(b, dst);
        }
        if (cev_str_eq_cstr(n, "@__sleep_ms")) {
            MirOperand ms_op = lower_expr(b, e->as.builtin.args[0]);
            uint32_t cut_id = b->fn->cut_count++;
            MirBlockId resume_bb = new_block(b);
            MirTerm t;
            memset(&t, 0, sizeof(t));
            t.kind = MIR_TERM_SLEEP_MS;
            t.span = e->span;
            t.as.sleep_ms.ms = ms_op;
            t.as.sleep_ms.cut_id = cut_id;
            t.as.sleep_ms.resume_bb = resume_bb;
            set_term(b, t);
            b->cur_bb = resume_bb;
            return empty;
        }
        if (cev_str_eq_cstr(n, "@__io_submit")) {
            MirOperand op_v = lower_expr(b, e->as.builtin.args[0]);
            MirOperand h_v = lower_expr(b, e->as.builtin.args[1]);
            MirOperand buf_v = lower_expr(b, e->as.builtin.args[2]);
            MirOperand len_v = lower_expr(b, e->as.builtin.args[3]);
            MirOperand off_v = lower_expr(b, e->as.builtin.args[4]);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId dst = new_temp(b, e->sema_type);
            uint32_t cut_id = b->fn->cut_count++;
            MirBlockId resume_bb = new_block(b);
            MirTerm t;
            memset(&t, 0, sizeof(t));
            t.kind = MIR_TERM_IO_SUBMIT;
            t.span = e->span;
            t.as.io_submit.op = op_v;
            t.as.io_submit.handle = h_v;
            t.as.io_submit.buf = buf_v;
            t.as.io_submit.len = len_v;
            t.as.io_submit.offset = off_v;
            t.as.io_submit.dst = dst;
            t.as.io_submit.cut_id = cut_id;
            t.as.io_submit.resume_bb = resume_bb;
            set_term(b, t);
            b->cur_bb = resume_bb;
            return make_local_op(b, dst);
        }
        if (cev_str_eq_cstr(n, "@offload")) {
            return lower_call(b, e->as.builtin.args[0], true);
        }
        if (cev_str_eq_cstr(n, "@mode_require")) {
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.dst = MIR_LOCAL_NONE;
            in.as.builtin.kind = MIR_BUILTIN_MODE_REQUIRE;
            emit_inst(b, in);
            return empty;
        }
        if (cev_str_eq_cstr(n, "@atomic_load") ||
            cev_str_eq_cstr(n, "@atomic_store") ||
            cev_str_eq_cstr(n, "@atomic_fetch_add") ||
            cev_str_eq_cstr(n, "@atomic_fetch_sub") ||
            cev_str_eq_cstr(n, "@atomic_swap") ||
            cev_str_eq_cstr(n, "@atomic_cas")) {
            MirBuiltinKind bk = MIR_BUILTIN_ATOMIC_LOAD;
            if (cev_str_eq_cstr(n, "@atomic_store")) bk = MIR_BUILTIN_ATOMIC_STORE;
            else if (cev_str_eq_cstr(n, "@atomic_fetch_add")) bk = MIR_BUILTIN_ATOMIC_FETCH_ADD;
            else if (cev_str_eq_cstr(n, "@atomic_fetch_sub")) bk = MIR_BUILTIN_ATOMIC_FETCH_SUB;
            else if (cev_str_eq_cstr(n, "@atomic_swap")) bk = MIR_BUILTIN_ATOMIC_SWAP;
            else if (cev_str_eq_cstr(n, "@atomic_cas")) bk = MIR_BUILTIN_ATOMIC_CAS;
            uint32_t argc = (uint32_t)e->as.builtin.arg_count;
            MirOperand *args = mir_alloc(b, (size_t)argc * sizeof(MirOperand), sizeof(void *));
            if (args == NULL) return empty;
            for (uint32_t i = 0u; i < argc; i++) {
                args[i] = lower_expr(b, e->as.builtin.args[i]);
                if (b->oom || is_terminated(b)) return empty;
            }
            const SemaType *elem_ty = e->as.builtin.args[0]->sema_type->as.ptr.inner;
            MirLocalId dst = MIR_LOCAL_NONE;
            if (bk != MIR_BUILTIN_ATOMIC_STORE) {
                dst = new_temp(b, e->sema_type);
            }
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.dst = dst;
            in.as.builtin.kind = bk;
            in.as.builtin.target_type = elem_ty;
            in.as.builtin.args = args;
            in.as.builtin.arg_count = argc;
            emit_inst(b, in);
            if (dst == MIR_LOCAL_NONE) return empty;
            return make_local_op(b, dst);
        }
        if (cev_str_eq_cstr(n, "@replace")) {
            MirOperand *args = mir_alloc(b, 2u * sizeof(MirOperand), sizeof(void *));
            if (args == NULL) return empty;
            MirOperand p_op = lower_expr(b, e->as.builtin.args[0]);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId p_snap = operand_to_local(b, p_op, e->as.builtin.args[0]->span, true);
            if (b->oom) return empty;
            args[0] = make_local_op(b, p_snap);
            MirOperand v_op = lower_expr(b, e->as.builtin.args[1]);
            if (b->oom || is_terminated(b)) return empty;
            args[1] = v_op;
            MirLocalId dst = new_temp(b, e->sema_type);
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.dst = dst;
            in.as.builtin.kind = MIR_BUILTIN_REPLACE;
            in.as.builtin.target_type = e->sema_type;
            in.as.builtin.args = args;
            in.as.builtin.arg_count = 2u;
            emit_inst(b, in);
            return make_local_op(b, dst);
        }
        if (cev_str_eq_cstr(n, "@forget")) {
            MirOperand *args = mir_alloc(b, sizeof(MirOperand), sizeof(void *));
            if (args == NULL) return empty;
            args[0] = lower_expr(b, e->as.builtin.args[0]);
            if (b->oom || is_terminated(b)) return empty;
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.dst = MIR_LOCAL_NONE;
            in.as.builtin.kind = MIR_BUILTIN_FORGET;
            in.as.builtin.target_type = e->as.builtin.args[0]->sema_type;
            in.as.builtin.args = args;
            in.as.builtin.arg_count = 1u;
            emit_inst(b, in);
            return empty;
        }
        if (cev_str_eq_cstr(n, "@memcpy") || cev_str_eq_cstr(n, "@memmove") ||
            cev_str_eq_cstr(n, "@memset")) {
            MirOperand *args = mir_alloc(b, 3u * sizeof(MirOperand), sizeof(void *));
            if (args == NULL) return empty;
            for (uint32_t i = 0u; i < 3u; i++) {
                MirOperand av = lower_expr(b, e->as.builtin.args[i]);
                if (b->oom || is_terminated(b)) return empty;
                if (i + 1u < 3u) {
                    MirLocalId snap = operand_to_local(b, av, e->as.builtin.args[i]->span, true);
                    if (b->oom) return empty;
                    av = make_local_op(b, snap);
                }
                args[i] = av;
            }
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.dst = MIR_LOCAL_NONE;
            if (cev_str_eq_cstr(n, "@memcpy")) {
                in.as.builtin.kind = MIR_BUILTIN_MEMCPY;
            } else if (cev_str_eq_cstr(n, "@memmove")) {
                in.as.builtin.kind = MIR_BUILTIN_MEMMOVE;
            } else {
                in.as.builtin.kind = MIR_BUILTIN_MEMSET;
            }
            in.as.builtin.args = args;
            in.as.builtin.arg_count = 3u;
            emit_inst(b, in);
            return empty;
        }
        if (cev_str_eq_cstr(n, "@print") || cev_str_eq_cstr(n, "@println")) {
            uint32_t argc = (uint32_t)e->as.builtin.arg_count;
            MirOperand *args = NULL;
            if (argc > 0u) {
                args = mir_alloc(b, (size_t)argc * sizeof(MirOperand), sizeof(void *));
                if (args == NULL) return empty;
                for (uint32_t i = 0u; i < argc; i++) {
                    MirOperand av = lower_expr(b, e->as.builtin.args[i]);
                    if (b->oom || is_terminated(b)) return empty;
                    if (i + 1u < argc) {
                        MirLocalId snap = operand_to_local(b, av, e->as.builtin.args[i]->span, true);
                        if (b->oom) return empty;
                        av = make_local_op(b, snap);
                    }
                    args[i] = av;
                }
            }
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_BUILTIN;
            in.span = e->span;
            in.as.builtin.dst = MIR_LOCAL_NONE;
            in.as.builtin.kind = cev_str_eq_cstr(n, "@println")
                                     ? MIR_BUILTIN_PRINTLN
                                     : MIR_BUILTIN_PRINT;
            in.as.builtin.args = args;
            in.as.builtin.arg_count = argc;
            emit_inst(b, in);
            return empty;
        }
        MirOperand av = lower_expr(b, e->as.builtin.args[0]);
        if (b->oom || is_terminated(b)) return empty;
        MirUnopKind uo = MIR_UNOP_NOT;
        if (cev_str_eq_cstr(n, "@neg")) uo = MIR_UNOP_NEG;
        else if (cev_str_eq_cstr(n, "@bnot")) uo = MIR_UNOP_BNOT;
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_UNARY;
        in.span = e->span;
        in.as.unary.dst = dst;
        in.as.unary.op = uo;
        in.as.unary.src = av;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_BINARY: {
        if (e->as.binary.op == TOK_AND_AND || e->as.binary.op == TOK_OR_OR) {
            bool is_and = (e->as.binary.op == TOK_AND_AND);
            MirLocalId res = new_temp(b, e->sema_type);
            if ((e->as.binary.op == TOK_EQ_EQ || e->as.binary.op == TOK_NEQ) &&
            e->as.binary.lhs->sema_type->kind == STY_OPT &&
            (e->as.binary.lhs->kind == EXPR_NULL || e->as.binary.rhs->kind == EXPR_NULL)) {
            const CevExpr *opt_expr = (e->as.binary.lhs->kind == EXPR_NULL)
                                          ? e->as.binary.rhs
                                          : e->as.binary.lhs;
            MirOperand ov = lower_expr(b, opt_expr);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId is_null_loc = new_temp(b, e->sema_type);
            MirInst ni;
            memset(&ni, 0, sizeof(ni));
            ni.kind = MIR_INST_OPT_IS_NULL;
            ni.span = e->span;
            ni.as.opt_op.dst = is_null_loc;
            ni.as.opt_op.src = ov;
            ni.as.opt_op.opt_type = opt_expr->sema_type;
            emit_inst(b, ni);
            if (e->as.binary.op == TOK_NEQ) {
                MirLocalId not_loc = new_temp(b, e->sema_type);
                MirInst ui;
                memset(&ui, 0, sizeof(ui));
                ui.kind = MIR_INST_UNARY;
                ui.span = e->span;
                ui.as.unary.dst = not_loc;
                ui.as.unary.op = MIR_UNOP_NOT;
                ui.as.unary.src = make_local_op(b, is_null_loc);
                emit_inst(b, ui);
                return make_local_op(b, not_loc);
            }
            return make_local_op(b, is_null_loc);
        }

        MirOperand lv = lower_expr(b, e->as.binary.lhs);
            if (b->oom || is_terminated(b)) return empty;

            MirBlockId rhs_bb = new_block(b);
            MirBlockId short_bb = new_block(b);
            MirBlockId merge_bb = new_block(b);

            MirTerm br;
            memset(&br, 0, sizeof(br));
            br.kind = MIR_TERM_COND_BR;
            br.span = e->span;
            br.as.cond_br.cond = lv;
            br.as.cond_br.true_bb = is_and ? rhs_bb : short_bb;
            br.as.cond_br.false_bb = is_and ? short_bb : rhs_bb;
            set_term(b, br);

            b->cur_bb = short_bb;
            MirOperand short_val;
            memset(&short_val, 0, sizeof(short_val));
            short_val.kind = MIR_OP_CONST_BOOL;
            short_val.type = e->sema_type;
            short_val.as.bool_val = !is_and;
            emit_assign_local(b, res, short_val, e->span);
            emit_br(b, merge_bb, e->span);

            b->cur_bb = rhs_bb;
            MirOperand rv = lower_expr(b, e->as.binary.rhs);
            if (!b->oom && !is_terminated(b)) {
                emit_assign_local(b, res, rv, e->span);
                emit_br(b, merge_bb, e->span);
            }

            b->cur_bb = merge_bb;
            return make_local_op(b, res);
        }

        if ((e->as.binary.op == TOK_EQ_EQ || e->as.binary.op == TOK_NEQ) &&
            e->as.binary.lhs->sema_type->kind == STY_OPT &&
            (e->as.binary.lhs->kind == EXPR_NULL || e->as.binary.rhs->kind == EXPR_NULL)) {
            const CevExpr *opt_expr = (e->as.binary.lhs->kind == EXPR_NULL)
                                          ? e->as.binary.rhs
                                          : e->as.binary.lhs;
            MirOperand ov = lower_expr(b, opt_expr);
            if (b->oom || is_terminated(b)) return empty;
            MirLocalId is_null_loc = new_temp(b, e->sema_type);
            MirInst ni;
            memset(&ni, 0, sizeof(ni));
            ni.kind = MIR_INST_OPT_IS_NULL;
            ni.span = e->span;
            ni.as.opt_op.dst = is_null_loc;
            ni.as.opt_op.src = ov;
            ni.as.opt_op.opt_type = opt_expr->sema_type;
            emit_inst(b, ni);
            if (e->as.binary.op == TOK_NEQ) {
                MirLocalId not_loc = new_temp(b, e->sema_type);
                MirInst ui;
                memset(&ui, 0, sizeof(ui));
                ui.kind = MIR_INST_UNARY;
                ui.span = e->span;
                ui.as.unary.dst = not_loc;
                ui.as.unary.op = MIR_UNOP_NOT;
                ui.as.unary.src = make_local_op(b, is_null_loc);
                emit_inst(b, ui);
                return make_local_op(b, not_loc);
            }
            return make_local_op(b, is_null_loc);
        }

        MirOperand lv = lower_expr(b, e->as.binary.lhs);
        if (b->oom || is_terminated(b)) return empty;
        if (!cev_type_is_zst(e->as.binary.lhs->sema_type) &&
            lv.kind == MIR_OP_LOCAL && is_user_local(b, lv.as.local)) {
            MirLocalId snap = operand_to_local(b, lv, e->as.binary.lhs->span, true);
            lv = make_local_op(b, snap);
        }
        MirOperand rv = lower_expr(b, e->as.binary.rhs);
        if (b->oom || is_terminated(b)) return empty;
        if ((e->as.binary.op == TOK_EQ_EQ || e->as.binary.op == TOK_NEQ) &&
            (cev_type_is_zst(e->as.binary.lhs->sema_type) ||
             e->as.binary.lhs->sema_type->kind == STY_TUPLE)) {
            return lower_tuple_eq(b, e, lv, rv);
        }
        MirLocalId dst = new_temp(b, e->sema_type);
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_BINARY;
        in.span = e->span;
        in.as.binary.dst = dst;
        in.as.binary.op = e->as.binary.op;
        in.as.binary.lhs = lv;
        in.as.binary.rhs = rv;
        emit_inst(b, in);
        return make_local_op(b, dst);
    }
    case EXPR_IF: {
        MirOperand cv = lower_expr(b, e->as.if_expr.cond);
        if (b->oom || is_terminated(b)) return empty;

        bool has_val = (e->sema_type != NULL && !cev_type_is_zst(e->sema_type) &&
                        e->as.if_expr.else_branch != NULL);
        MirLocalId res = has_val ? new_temp(b, e->sema_type) : MIR_LOCAL_NONE;
        MirBlockId then_bb = new_block(b);
        MirBlockId merge_bb = new_block(b);
        MirBlockId else_bb = (e->as.if_expr.else_branch != NULL) ? new_block(b) : merge_bb;

        MirTerm br;
        memset(&br, 0, sizeof(br));
        br.kind = MIR_TERM_COND_BR;
        br.span = e->span;
        br.as.cond_br.cond = cv;
        br.as.cond_br.true_bb = then_bb;
        br.as.cond_br.false_bb = else_bb;
        set_term(b, br);

        bool reaches_merge = (e->as.if_expr.else_branch == NULL);

        b->cur_bb = then_bb;
        MirOperand tv = lower_expr(b, e->as.if_expr.then_branch);
        if (!b->oom && !is_terminated(b)) {
            if (has_val) emit_assign_local(b, res, tv, e->as.if_expr.then_branch->span);
            emit_br(b, merge_bb, e->span);
            reaches_merge = true;
        }

        if (e->as.if_expr.else_branch != NULL) {
            b->cur_bb = else_bb;
            MirOperand ev = lower_expr(b, e->as.if_expr.else_branch);
            if (!b->oom && !is_terminated(b)) {
                if (has_val) emit_assign_local(b, res, ev, e->as.if_expr.else_branch->span);
                emit_br(b, merge_bb, e->span);
                reaches_merge = true;
            }
        }

        b->cur_bb = merge_bb;
        if (!reaches_merge) {
            MirTerm trap_t;
            memset(&trap_t, 0, sizeof(trap_t));
            trap_t.kind = MIR_TERM_TRAP;
            trap_t.span = e->span;
            set_term(b, trap_t);
        }
        return has_val ? make_local_op(b, res) : empty;
    }
    case EXPR_SWITCH:
        return lower_switch(b, e);
    case EXPR_BLOCK:
        return lower_block(b, e, false);
    case EXPR_AWAIT_SINGLE:
        return lower_expr(b, e->as.await_single.expr);
    case EXPR_AWAIT_ALL:
        return lower_await_group(b, e, false, false, NULL);
    case EXPR_AWAIT_ANY:
        return lower_await_group(b, e, true, false, NULL);
    }
    return empty;
}

static void lower_destruct_pat(MirBuilder *b,
                               const CevDestructPat *pat,
                               MirPlace src_place,
                               bool src_is_zst,
                               bool is_const,
                               CevSpan span) {
    if (pat == NULL || b->oom || is_terminated(b)) return;
    if (pat->kind == DESTRUCT_LEAF) {
        if (pat->name.len == 1u && pat->name.ptr[0] == '_') return;
        MirLocalId lid = map_local(b, pat->local_id);
        if (lid < b->fn->local_count) {
            b->fn->locals[lid].name = pat->name;
            if (!is_const) {
                b->fn->locals[lid].flags |= MIR_LOCAL_FLAG_MUTABLE;
            }
        }
        if (!src_is_zst && !cev_type_is_zst(pat->resolved_type)) {
            MirInst ld;
            memset(&ld, 0, sizeof(ld));
            ld.kind = MIR_INST_LOAD;
            ld.span = span;
            ld.as.load.dst = lid;
            ld.as.load.src = src_place;
            emit_inst(b, ld);
        }
        return;
    }
    if (pat->elem_count == 0u) return;
    const SemaType *agg_ty = pat->resolved_agg_type;
    bool zst = src_is_zst || cev_type_is_zst(agg_ty);
    if (pat->kind == DESTRUCT_STRUCT) {
        const CevStructDecl *sd = (agg_ty != NULL && agg_ty->kind == STY_STRUCT) ? agg_ty->as.strct.decl : NULL;
        for (size_t i = 0u; i < pat->elem_count; i++) {
            size_t fidx = pat->elems[i].resolved_field_idx;
            const SemaType *ft = (sd != NULL && fidx < sd->field_count) ? sd->fields[fidx].resolved_type : NULL;
            MirPlace elem_place = src_place;
            if (!zst && !cev_type_is_zst(ft)) {
                MirProj pr;
                memset(&pr, 0, sizeof(pr));
                pr.kind = MIR_PROJ_FIELD;
                pr.result_type = ft;
                pr.as.field_idx = (uint32_t)fidx;
                elem_place = place_append_proj(b, src_place, pr);
            }
            lower_destruct_pat(b, &pat->elems[i], elem_place, zst || cev_type_is_zst(ft), is_const, span);
        }
        return;
    }
    if (pat->kind == DESTRUCT_ARRAY) {
        const SemaType *et = (agg_ty != NULL && agg_ty->kind == STY_ARRAY) ? agg_ty->as.array.elem : NULL;
        SemaType *usize_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
        if (usize_ty == NULL) return;
        memset(usize_ty, 0, sizeof(*usize_ty));
        usize_ty->kind = STY_INT;
        usize_ty->as.int_ty.bits = 64u;
        usize_ty->as.int_ty.is_signed = false;
        usize_ty->as.int_ty.is_size = true;
        for (size_t i = 0u; i < pat->elem_count; i++) {
            MirPlace elem_place = src_place;
            if (!zst && !cev_type_is_zst(et)) {
                MirLocalId idx_loc = new_temp(b, usize_ty);
                MirOperand idx_op;
                memset(&idx_op, 0, sizeof(idx_op));
                idx_op.kind = MIR_OP_CONST_UINT;
                idx_op.type = usize_ty;
                idx_op.as.u64_val = (uint64_t)i;
                emit_assign_local(b, idx_loc, idx_op, span);
                MirProj pr;
                memset(&pr, 0, sizeof(pr));
                pr.kind = MIR_PROJ_INDEX;
                pr.result_type = et;
                pr.as.index_local = idx_loc;
                elem_place = place_append_proj(b, src_place, pr);
            }
            lower_destruct_pat(b, &pat->elems[i], elem_place, zst || cev_type_is_zst(et), is_const, span);
        }
        return;
    }
    for (size_t i = 0u; i < pat->elem_count; i++) {
        const SemaType *et = (agg_ty != NULL && agg_ty->kind == STY_TUPLE && i < agg_ty->as.tuple.elem_count)
                                 ? agg_ty->as.tuple.elems[i]
                                 : NULL;
        MirPlace elem_place = src_place;
        if (!zst && !cev_type_is_zst(et)) {
            MirProj pr;
            memset(&pr, 0, sizeof(pr));
            pr.kind = MIR_PROJ_FIELD;
            pr.result_type = et;
            pr.as.field_idx = (uint32_t)i;
            elem_place = place_append_proj(b, src_place, pr);
        }
        lower_destruct_pat(b, &pat->elems[i], elem_place, zst || cev_type_is_zst(et), is_const, span);
    }
}

static void lower_stmt(MirBuilder *b, const CevStmt *st) {
    if (st == NULL || b->oom || is_terminated(b)) {
        return;
    }

    switch (st->kind) {
    case STMT_REPLY: {
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_REENTRANT_REPLY;
        in.span = st->span;
        if (st->as.ret.value != NULL) {
            MirOperand rv = lower_expr(b, st->as.ret.value);
            if (b->oom || is_terminated(b)) break;
            if (!cev_type_is_zst(st->as.ret.value->sema_type)) {
                in.as.reply.has_val = true;
                in.as.reply.val = rv;
            } else {
                in.as.reply.has_val = false;
            }
        } else {
            in.as.reply.has_val = false;
        }
        emit_inst(b, in);
        break;
    }
    case STMT_DESTRUCT_VAR: {
        MirOperand iv = lower_expr(b, st->as.destruct_var.init);
        if (b->oom || is_terminated(b)) break;
        const SemaType *init_ty = st->as.destruct_var.init->sema_type;
        bool is_zst = cev_type_is_zst(init_ty);
        MirPlace base_place;
        memset(&base_place, 0, sizeof(base_place));
        if (!is_zst) {
            MirLocalId src_loc = operand_to_local(b, iv, st->as.destruct_var.init->span, false);
            if (b->oom) break;
            base_place = make_local_place(b, src_loc);
        }
        lower_destruct_pat(b, &st->as.destruct_var.pattern, base_place, is_zst,
                           st->as.destruct_var.is_const, st->span);
        break;
    }
    case STMT_VAR: {
        MirLocalId lid = map_local(b, st->as.var_decl.local_id);
        if (lid < b->fn->local_count) {
            b->fn->locals[lid].name = st->as.var_decl.name;
            if (!st->as.var_decl.is_const) {
                b->fn->locals[lid].flags |= MIR_LOCAL_FLAG_MUTABLE;
            }
        }
        if (st->as.var_decl.init != NULL) {
            MirOperand iv = lower_expr(b, st->as.var_decl.init);
            if (!b->oom && !is_terminated(b) && !cev_type_is_zst(st->as.var_decl.resolved_type)) {
                emit_assign_local(b, lid, iv, st->span);
            }
        }
        break;
    }
    case STMT_ASSIGN: {
        if (st->as.assign.op == TOK_ASSIGN &&
            st->as.assign.lhs->kind == EXPR_IDENT &&
            st->as.assign.lhs->as.ident.name.len == 1u &&
            st->as.assign.lhs->as.ident.name.ptr[0] == '_') {
            (void)lower_expr(b, st->as.assign.rhs);
            break;
        }
        bool is_compound = (st->as.assign.op != TOK_ASSIGN);
        MirPlace dst = lower_place(b, st->as.assign.lhs, true);
        if (b->oom || is_terminated(b)) break;

        if (!is_compound) {
            MirOperand rv = lower_expr(b, st->as.assign.rhs);
            if (b->oom || is_terminated(b)) break;
            MirInst in;
            memset(&in, 0, sizeof(in));
            in.kind = MIR_INST_ASSIGN;
            in.span = st->span;
            in.as.assign.dst = dst;
            in.as.assign.src = rv;
            emit_inst(b, in);
        } else {
            MirOperand old_op;
            if (dst.proj_count == 0u) {
                MirLocalId snap = operand_to_local(b, make_local_op(b, dst.base), st->span, true);
                old_op = make_local_op(b, snap);
            } else {
                MirLocalId old_loc = new_temp(b, st->as.assign.lhs->sema_type);
                MirInst ld;
                memset(&ld, 0, sizeof(ld));
                ld.kind = MIR_INST_LOAD;
                ld.span = st->span;
                ld.as.load.dst = old_loc;
                ld.as.load.src = dst;
                emit_inst(b, ld);
                old_op = make_local_op(b, old_loc);
            }
            MirOperand rv = lower_expr(b, st->as.assign.rhs);
            if (b->oom || is_terminated(b)) break;

            MirLocalId new_loc = new_temp(b, st->as.assign.lhs->sema_type);
            MirInst bin;
            memset(&bin, 0, sizeof(bin));
            bin.kind = MIR_INST_BINARY;
            bin.span = st->span;
            bin.as.binary.dst = new_loc;
            bin.as.binary.op = compound_to_binop(st->as.assign.op);
            bin.as.binary.lhs = old_op;
            bin.as.binary.rhs = rv;
            emit_inst(b, bin);

            MirInst asg;
            memset(&asg, 0, sizeof(asg));
            asg.kind = MIR_INST_ASSIGN;
            asg.span = st->span;
            asg.as.assign.dst = dst;
            asg.as.assign.src = make_local_op(b, new_loc);
            emit_inst(b, asg);
        }
        break;
    }
    case STMT_RETURN: {
        bool has_val = (st->as.ret.value != NULL);
        MirOperand rv;
        memset(&rv, 0, sizeof(rv));
        MirLocalId ret_tmp = 0u;
        if (has_val) {
            rv = lower_expr(b, st->as.ret.value);
            if (b->oom || is_terminated(b)) break;
            if (cev_type_is_zst(st->as.ret.value->sema_type)) {
                has_val = false;
            } else {
                /* Snapshot return value before defers run so defers cannot overwrite it. */
                ret_tmp = operand_to_local(b, rv, st->span, true);
                rv = make_local_op(b, ret_tmp);
            }
        }
        if (has_val && has_active_errdefers(b) &&
            active_fn_decl(b)->resolved_ret_type != NULL &&
            active_fn_decl(b)->resolved_ret_type->kind == STY_ENUM &&
            active_fn_decl(b)->resolved_ret_type->as.enm.decl != NULL &&
            active_fn_decl(b)->resolved_ret_type->as.enm.decl->is_result) {
            int static_rk = static_result_return_kind(st->as.ret.value);
            if (static_rk > 0) {
                emit_defers_up_to(b, NULL, true, false);
                emit_return_exit(b, true, rv, st->span);
                break;
            }
            if (static_rk < 0) {
                emit_defers_up_to(b, NULL, true, true);
                emit_return_exit(b, true, rv, st->span);
                break;
            }
            const CevEnumDecl *ret_decl = active_fn_decl(b)->resolved_ret_type->as.enm.decl;
            MirLocalId tag_loc = new_temp(b, ret_decl->resolved_tag_type);
            MirInst ti;
            memset(&ti, 0, sizeof(ti));
            ti.kind = MIR_INST_ENUM_TAG;
            ti.span = st->span;
            ti.as.enum_tag.dst = tag_loc;
            ti.as.enum_tag.decl = ret_decl;
            ti.as.enum_tag.src = make_local_op(b, ret_tmp);
            emit_inst(b, ti);

            MirBlockId ok_bb = new_block(b);
            MirBlockId err_bb = new_block(b);
            MirSwitchCase *sc = mir_alloc(b, sizeof(MirSwitchCase), sizeof(void *));
            if (b->oom || sc == NULL) break;
            sc[0].is_signed = false;
            sc[0].s_val = 0;
            sc[0].u_val = 0u;
            sc[0].target_bb = ok_bb;

            MirTerm swt;
            memset(&swt, 0, sizeof(swt));
            swt.kind = MIR_TERM_SWITCH_INT;
            swt.span = st->span;
            swt.as.switch_int.discr = make_local_op(b, tag_loc);
            swt.as.switch_int.cases = sc;
            swt.as.switch_int.case_count = 1u;
            swt.as.switch_int.default_bb = err_bb;
            set_term(b, swt);

            b->cur_bb = ok_bb;
            emit_defers_up_to(b, NULL, true, false);
            emit_return_exit(b, true, rv, st->span);

            b->cur_bb = err_bb;
            emit_defers_up_to(b, NULL, true, true);
            emit_return_exit(b, true, rv, st->span);
            break;
        }
        emit_defers_up_to(b, NULL, true, false);
        emit_return_exit(b, has_val, rv, st->span);
        break;
    }
    case STMT_DEFER:
        record_defer(b, st->as.defer_stmt.stmt, st->as.defer_stmt.is_errdefer);
        break;
    case STMT_SPAWN: {
        const CevExpr *call = st->as.spawn_stmt.call;
        const SemaType *ft = call->as.call.callee->sema_type;
        bool is_reent_handle = (ft->kind == STY_REENTRANT);
        const CevFnDecl *fdecl = is_reent_handle ? NULL : ft->as.fn.decl;
        bool is_direct = !is_reent_handle &&
                         (((call->as.call.callee->kind == EXPR_IDENT &&
                            !call->as.call.callee->as.ident.is_local) ||
                           (call->as.call.callee->kind == EXPR_POSTFIX_FIELD &&
                            call->as.call.callee->as.field.is_pkg_fn)) &&
                          fdecl != NULL);
        MirOperand callee_op;
        memset(&callee_op, 0, sizeof(callee_op));
        if (is_direct) {
            callee_op.kind = MIR_OP_CONST_FN;
            callee_op.type = ft;
            callee_op.as.fn_decl = fdecl;
        } else {
            callee_op = lower_expr(b, call->as.call.callee);
            if (b->oom || is_terminated(b)) break;
            if (call->as.call.arg_count > 0u) {
                MirLocalId cloc = operand_to_local(b, callee_op, call->as.call.callee->span, true);
                callee_op = make_local_op(b, cloc);
            }
        }
        uint32_t argc = (uint32_t)call->as.call.arg_count;
        MirOperand *args = NULL;
        if (argc > 0u) {
            args = mir_alloc(b, argc * sizeof(MirOperand), sizeof(void *));
            if (args == NULL) break;
            for (uint32_t i = 0u; i < argc; i++) {
                MirOperand av = lower_expr(b, call->as.call.args[i]);
                if (b->oom || is_terminated(b)) break;
                if (i + 1u < argc && av.kind == MIR_OP_LOCAL && is_user_local(b, av.as.local)) {
                    MirLocalId snap = operand_to_local(b, av, call->as.call.args[i]->span, true);
                    av = make_local_op(b, snap);
                }
                args[i] = av;
            }
            if (b->oom || is_terminated(b)) break;
        }
        MirInst in;
        memset(&in, 0, sizeof(in));
        in.kind = MIR_INST_SPAWN;
        in.span = st->span;
        in.as.spawn.fn_type = ft;
        in.as.spawn.callee = callee_op;
        in.as.spawn.args = args;
        in.as.spawn.arg_count = argc;
        in.as.spawn.is_direct = is_direct;
        emit_inst(b, in);
        break;
    }
    case STMT_WHILE: {
        MirBlockId header_bb = new_block(b);
        MirBlockId body_bb = new_block(b);
        MirBlockId exit_bb = new_block(b);

        emit_br(b, header_bb, st->span);
        b->cur_bb = header_bb;

        MirOperand cv = lower_expr(b, st->as.while_stmt.cond);
        if (!b->oom && !is_terminated(b)) {
            MirTerm br;
            memset(&br, 0, sizeof(br));
            br.kind = MIR_TERM_COND_BR;
            br.span = st->span;
            br.as.cond_br.cond = cv;
            br.as.cond_br.true_bb = body_bb;
            br.as.cond_br.false_bb = exit_bb;
            set_term(b, br);
        }

        MirScope wsc;
        MirScope *prev_wsc = push_scope(b, &wsc, MIR_SCOPE_WHILE, st->as.while_stmt.codegen_id,
                                        exit_bb, header_bb, MIR_LOCAL_NONE);

        b->cur_bb = body_bb;
        (void)lower_expr(b, st->as.while_stmt.body);
        if (!b->oom && !is_terminated(b)) {
            emit_br(b, header_bb, st->span);
        }

        pop_scope(b, prev_wsc);
        b->cur_bb = exit_bb;
        break;
    }
    case STMT_FOR: {
        SemaType *bool_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
        SemaType *usize_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
        if (bool_ty == NULL || usize_ty == NULL) break;
        memset(bool_ty, 0, sizeof(*bool_ty));
        bool_ty->kind = STY_BOOL;
        memset(usize_ty, 0, sizeof(*usize_ty));
        usize_ty->kind = STY_INT;
        usize_ty->as.int_ty.bits = 64u;
        usize_ty->as.int_ty.is_signed = false;
        usize_ty->as.int_ty.is_size = true;

        if (st->as.for_stmt.is_range) {
            const SemaType *rty = st->as.for_stmt.range_type;
            MirOperand lo_op = lower_expr(b, st->as.for_stmt.range_lo);
            if (b->oom || is_terminated(b)) break;
            MirLocalId cur_loc = operand_to_local(b, lo_op, st->as.for_stmt.range_lo->span, true);
            MirOperand hi_op = lower_expr(b, st->as.for_stmt.range_hi);
            if (b->oom || is_terminated(b)) break;
            MirLocalId end_loc = operand_to_local(b, hi_op, st->as.for_stmt.range_hi->span, true);

            MirOperand one_op;
            memset(&one_op, 0, sizeof(one_op));
            one_op.kind = rty->as.int_ty.is_signed ? MIR_OP_CONST_INT : MIR_OP_CONST_UINT;
            one_op.type = rty;
            one_op.as.i64_val = 1;
            one_op.as.u64_val = 1u;

            if (st->as.for_stmt.range_inclusive) {
                /* Overflow-proof inclusive range lo..=hi (safe up to T::MAX):
                 * precheck: cur <= end ? body : exit
                 * body -> step_bb: cur == end ? exit : inc_bb
                 * inc_bb: cur = cur +% 1 -> body
                 */
                MirBlockId body_bb = new_block(b);
                MirBlockId step_bb = new_block(b);
                MirBlockId inc_bb = new_block(b);
                MirBlockId exit_bb = new_block(b);

                MirLocalId init_cond = new_temp(b, bool_ty);
                MirInst cmp0;
                memset(&cmp0, 0, sizeof(cmp0));
                cmp0.kind = MIR_INST_BINARY;
                cmp0.span = st->span;
                cmp0.as.binary.dst = init_cond;
                cmp0.as.binary.op = TOK_LE;
                cmp0.as.binary.lhs = make_local_op(b, cur_loc);
                cmp0.as.binary.rhs = make_local_op(b, end_loc);
                emit_inst(b, cmp0);

                MirTerm br0;
                memset(&br0, 0, sizeof(br0));
                br0.kind = MIR_TERM_COND_BR;
                br0.span = st->span;
                br0.as.cond_br.cond = make_local_op(b, init_cond);
                br0.as.cond_br.true_bb = body_bb;
                br0.as.cond_br.false_bb = exit_bb;
                set_term(b, br0);

                MirScope fsc;
                MirScope *prev_fsc = push_scope(b, &fsc, MIR_SCOPE_WHILE, st->as.for_stmt.codegen_id,
                                                exit_bb, step_bb, MIR_LOCAL_NONE);

                b->cur_bb = body_bb;
                if (!st->as.for_stmt.val_is_discard) {
                    emit_assign_local(b, map_local(b, st->as.for_stmt.val_local_id),
                                      make_local_op(b, cur_loc), st->as.for_stmt.val_span);
                }
                (void)lower_expr(b, st->as.for_stmt.body);
                if (!b->oom && !is_terminated(b)) {
                    emit_br(b, step_bb, st->span);
                }

                pop_scope(b, prev_fsc);

                b->cur_bb = step_bb;
                MirLocalId done_cond = new_temp(b, bool_ty);
                MirInst cmpeq;
                memset(&cmpeq, 0, sizeof(cmpeq));
                cmpeq.kind = MIR_INST_BINARY;
                cmpeq.span = st->span;
                cmpeq.as.binary.dst = done_cond;
                cmpeq.as.binary.op = TOK_EQ_EQ;
                cmpeq.as.binary.lhs = make_local_op(b, cur_loc);
                cmpeq.as.binary.rhs = make_local_op(b, end_loc);
                emit_inst(b, cmpeq);

                MirTerm br1;
                memset(&br1, 0, sizeof(br1));
                br1.kind = MIR_TERM_COND_BR;
                br1.span = st->span;
                br1.as.cond_br.cond = make_local_op(b, done_cond);
                br1.as.cond_br.true_bb = exit_bb;
                br1.as.cond_br.false_bb = inc_bb;
                set_term(b, br1);

                b->cur_bb = inc_bb;
                MirLocalId next_val = new_temp(b, rty);
                MirInst add1;
                memset(&add1, 0, sizeof(add1));
                add1.kind = MIR_INST_BINARY;
                add1.span = st->span;
                add1.as.binary.dst = next_val;
                add1.as.binary.op = TOK_PLUS_WRAP;
                add1.as.binary.lhs = make_local_op(b, cur_loc);
                add1.as.binary.rhs = one_op;
                emit_inst(b, add1);
                emit_assign_local(b, cur_loc, make_local_op(b, next_val), st->span);
                emit_br(b, body_bb, st->span);

                b->cur_bb = exit_bb;
            } else {
                /* Half-open range lo..hi */
                MirBlockId header_bb = new_block(b);
                MirBlockId body_bb = new_block(b);
                MirBlockId step_bb = new_block(b);
                MirBlockId exit_bb = new_block(b);

                emit_br(b, header_bb, st->span);
                b->cur_bb = header_bb;

                MirLocalId cond_loc = new_temp(b, bool_ty);
                MirInst cmplt;
                memset(&cmplt, 0, sizeof(cmplt));
                cmplt.kind = MIR_INST_BINARY;
                cmplt.span = st->span;
                cmplt.as.binary.dst = cond_loc;
                cmplt.as.binary.op = TOK_LT;
                cmplt.as.binary.lhs = make_local_op(b, cur_loc);
                cmplt.as.binary.rhs = make_local_op(b, end_loc);
                emit_inst(b, cmplt);

                MirTerm br0;
                memset(&br0, 0, sizeof(br0));
                br0.kind = MIR_TERM_COND_BR;
                br0.span = st->span;
                br0.as.cond_br.cond = make_local_op(b, cond_loc);
                br0.as.cond_br.true_bb = body_bb;
                br0.as.cond_br.false_bb = exit_bb;
                set_term(b, br0);

                MirScope fsc;
                MirScope *prev_fsc = push_scope(b, &fsc, MIR_SCOPE_WHILE, st->as.for_stmt.codegen_id,
                                                exit_bb, step_bb, MIR_LOCAL_NONE);

                b->cur_bb = body_bb;
                if (!st->as.for_stmt.val_is_discard) {
                    emit_assign_local(b, map_local(b, st->as.for_stmt.val_local_id),
                                      make_local_op(b, cur_loc), st->as.for_stmt.val_span);
                }
                (void)lower_expr(b, st->as.for_stmt.body);
                if (!b->oom && !is_terminated(b)) {
                    emit_br(b, step_bb, st->span);
                }

                pop_scope(b, prev_fsc);

                b->cur_bb = step_bb;
                MirLocalId next_val = new_temp(b, rty);
                MirInst add1;
                memset(&add1, 0, sizeof(add1));
                add1.kind = MIR_INST_BINARY;
                add1.span = st->span;
                add1.as.binary.dst = next_val;
                add1.as.binary.op = TOK_PLUS_WRAP;
                add1.as.binary.lhs = make_local_op(b, cur_loc);
                add1.as.binary.rhs = one_op;
                emit_inst(b, add1);
                emit_assign_local(b, cur_loc, make_local_op(b, next_val), st->span);
                emit_br(b, header_bb, st->span);

                b->cur_bb = exit_bb;
            }
        } else {
            /* Sequence iteration: [N] T, [] T, [] const T, str */
            const CevExpr *iter = st->as.for_stmt.iter_expr;
            const SemaType *ity = iter->sema_type;
            MirLocalId seq_loc = MIR_LOCAL_NONE;
            MirLocalId arr_ptr_loc = MIR_LOCAL_NONE;
            MirLocalId len_loc = new_temp(b, usize_ty);

            if (ity->kind == STY_ARRAY) {
                if (st->as.for_stmt.val_by_ptr) {
                    MirPlace ap = lower_place(b, iter, false);
                    if (b->oom || is_terminated(b)) break;
                    SemaType *ap_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
                    if (ap_ty == NULL) break;
                    memset(ap_ty, 0, sizeof(*ap_ty));
                    ap_ty->kind = STY_PTR;
                    ap_ty->as.ptr.inner = (SemaType *)ity;
                    arr_ptr_loc = new_temp(b, ap_ty);
                    MirInst ao;
                    memset(&ao, 0, sizeof(ao));
                    ao.kind = MIR_INST_ADDR_OF;
                    ao.span = iter->span;
                    ao.as.addr_of.dst = arr_ptr_loc;
                    ao.as.addr_of.src = ap;
                    emit_inst(b, ao);
                } else {
                    MirOperand sv = lower_expr(b, iter);
                    if (b->oom || is_terminated(b)) break;
                    seq_loc = operand_to_local(b, sv, iter->span, true);
                }
                MirOperand alen;
                memset(&alen, 0, sizeof(alen));
                alen.kind = MIR_OP_CONST_UINT;
                alen.type = usize_ty;
                alen.as.u64_val = ity->as.array.len;
                emit_assign_local(b, len_loc, alen, iter->span);
            } else {
                /* STY_SLICE or STY_STR */
                MirOperand sv = lower_expr(b, iter);
                if (b->oom || is_terminated(b)) break;
                seq_loc = operand_to_local(b, sv, iter->span, true);
                MirProj lp;
                memset(&lp, 0, sizeof(lp));
                lp.kind = MIR_PROJ_FIELD;
                lp.as.field_idx = 1u;
                lp.result_type = usize_ty;
                MirPlace lplace = place_append_proj(b, make_local_place(b, seq_loc), lp);
                MirInst lld;
                memset(&lld, 0, sizeof(lld));
                lld.kind = MIR_INST_LOAD;
                lld.span = iter->span;
                lld.as.load.dst = len_loc;
                lld.as.load.src = lplace;
                emit_inst(b, lld);
            }

            MirLocalId idx_loc = new_temp(b, usize_ty);
            MirOperand zero_op;
            memset(&zero_op, 0, sizeof(zero_op));
            zero_op.kind = MIR_OP_CONST_UINT;
            zero_op.type = usize_ty;
            zero_op.as.u64_val = 0u;
            emit_assign_local(b, idx_loc, zero_op, st->span);

            MirBlockId header_bb = new_block(b);
            MirBlockId body_bb = new_block(b);
            MirBlockId step_bb = new_block(b);
            MirBlockId exit_bb = new_block(b);

            emit_br(b, header_bb, st->span);
            b->cur_bb = header_bb;

            MirLocalId cond_loc = new_temp(b, bool_ty);
            MirInst cmplt;
            memset(&cmplt, 0, sizeof(cmplt));
            cmplt.kind = MIR_INST_BINARY;
            cmplt.span = st->span;
            cmplt.as.binary.dst = cond_loc;
            cmplt.as.binary.op = TOK_LT;
            cmplt.as.binary.lhs = make_local_op(b, idx_loc);
            cmplt.as.binary.rhs = make_local_op(b, len_loc);
            emit_inst(b, cmplt);

            MirTerm br0;
            memset(&br0, 0, sizeof(br0));
            br0.kind = MIR_TERM_COND_BR;
            br0.span = st->span;
            br0.as.cond_br.cond = make_local_op(b, cond_loc);
            br0.as.cond_br.true_bb = body_bb;
            br0.as.cond_br.false_bb = exit_bb;
            set_term(b, br0);

            MirScope fsc;
            MirScope *prev_fsc = push_scope(b, &fsc, MIR_SCOPE_WHILE, st->as.for_stmt.codegen_id,
                                            exit_bb, step_bb, MIR_LOCAL_NONE);

            b->cur_bb = body_bb;
            if (st->as.for_stmt.has_index && !st->as.for_stmt.idx_is_discard) {
                emit_assign_local(b, map_local(b, st->as.for_stmt.idx_local_id),
                                  make_local_op(b, idx_loc), st->as.for_stmt.idx_span);
            }
            if (!st->as.for_stmt.val_is_discard) {
                const SemaType *elem_ty = NULL;
                if (ity->kind == STY_ARRAY) elem_ty = ity->as.array.elem;
                else if (ity->kind == STY_SLICE) elem_ty = ity->as.slice.elem;
                else {
                    SemaType *u8_ty = mir_alloc(b, sizeof(SemaType), sizeof(void *));
                    if (u8_ty == NULL) break;
                    memset(u8_ty, 0, sizeof(*u8_ty));
                    u8_ty->kind = STY_INT;
                    u8_ty->as.int_ty.bits = 8u;
                    u8_ty->as.int_ty.is_signed = false;
                    elem_ty = u8_ty;
                }
                MirPlace eplace;
                if (arr_ptr_loc != MIR_LOCAL_NONE) {
                    MirProj dp;
                    memset(&dp, 0, sizeof(dp));
                    dp.kind = MIR_PROJ_DEREF;
                    dp.result_type = ity;
                    eplace = place_append_proj(b, make_local_place(b, arr_ptr_loc), dp);
                } else {
                    eplace = make_local_place(b, seq_loc);
                }
                MirProj ip;
                memset(&ip, 0, sizeof(ip));
                ip.kind = MIR_PROJ_INDEX;
                ip.as.index_local = idx_loc;
                ip.result_type = elem_ty;
                eplace = place_append_proj(b, eplace, ip);

                MirLocalId dst_val = map_local(b, st->as.for_stmt.val_local_id);
                if (st->as.for_stmt.val_by_ptr) {
                    MirInst ao;
                    memset(&ao, 0, sizeof(ao));
                    ao.kind = MIR_INST_ADDR_OF;
                    ao.span = st->as.for_stmt.val_span;
                    ao.as.addr_of.dst = dst_val;
                    ao.as.addr_of.src = eplace;
                    emit_inst(b, ao);
                } else {
                    MirInst ld;
                    memset(&ld, 0, sizeof(ld));
                    ld.kind = MIR_INST_LOAD;
                    ld.span = st->as.for_stmt.val_span;
                    ld.as.load.dst = dst_val;
                    ld.as.load.src = eplace;
                    emit_inst(b, ld);
                }
            }

            (void)lower_expr(b, st->as.for_stmt.body);
            if (!b->oom && !is_terminated(b)) {
                emit_br(b, step_bb, st->span);
            }

            pop_scope(b, prev_fsc);

            b->cur_bb = step_bb;
            MirOperand one_u;
            memset(&one_u, 0, sizeof(one_u));
            one_u.kind = MIR_OP_CONST_UINT;
            one_u.type = usize_ty;
            one_u.as.u64_val = 1u;
            MirLocalId next_idx = new_temp(b, usize_ty);
            MirInst add1;
            memset(&add1, 0, sizeof(add1));
            add1.kind = MIR_INST_BINARY;
            add1.span = st->span;
            add1.as.binary.dst = next_idx;
            add1.as.binary.op = TOK_PLUS_WRAP;
            add1.as.binary.lhs = make_local_op(b, idx_loc);
            add1.as.binary.rhs = one_u;
            emit_inst(b, add1);
            emit_assign_local(b, idx_loc, make_local_op(b, next_idx), st->span);
            emit_br(b, header_bb, st->span);

            b->cur_bb = exit_bb;
        }
        break;
    }
    case STMT_BREAK: {
        MirScope *tgt = find_target_scope(b, st->as.brk.target_id);
        if (tgt == NULL) break;
        if (st->as.brk.value != NULL) {
            MirOperand bv = lower_expr(b, st->as.brk.value);
            if (b->oom || is_terminated(b)) break;
            if (tgt->break_val_local != MIR_LOCAL_NONE) {
                emit_assign_local(b, tgt->break_val_local, bv, st->span);
            }
        }
        emit_defers_up_to(b, tgt, true, false);
        if (!b->oom && !is_terminated(b)) {
            emit_br(b, tgt->break_bb, st->span);
        }
        break;
    }
    case STMT_CONTINUE: {
        MirScope *tgt = find_target_scope(b, st->as.cont.target_id);
        if (tgt == NULL) break;
        emit_defers_up_to(b, tgt, false, false);
        if (!b->oom && !is_terminated(b)) {
            emit_br(b, tgt->continue_bb, st->span);
        }
        break;
    }
    case STMT_EXPR:
        (void)lower_expr(b, st->as.expr_stmt.expr);
        break;
    }
}

bool cev_mir_lower_fn(const CevFnDecl *decl,
                           CevArena *arena,
                           CevDiagList *diags,
                           MirFn *out_fn) {
    memset(out_fn, 0, sizeof(*out_fn));
    out_fn->decl = decl;
    out_fn->is_extern_ccc = decl->is_extern;
    out_fn->is_frame_fn = decl->is_extern ? false : decl->lower_as_frame;
    out_fn->user_local_count = (uint32_t)decl->local_count;

    MirBuilder b;
    memset(&b, 0, sizeof(b));
    b.arena = arena;
    b.diags = diags;
    b.fn = out_fn;
    b.cur_bb = MIR_BLOCK_NONE;

    uint32_t init_cap = (uint32_t)(decl->local_count > 16u ? decl->local_count : 16u);
    out_fn->locals = mir_alloc(&b, (size_t)init_cap * sizeof(MirLocal), sizeof(void *));
    if (out_fn->locals == NULL) return false;
    out_fn->local_cap = init_cap;
    out_fn->local_count = (uint32_t)decl->local_count;

    for (size_t i = 0u; i < decl->local_count; i++) {
        MirLocal *loc = &out_fn->locals[i];
        loc->id = (MirLocalId)i;
        loc->type = decl->local_types[i];
        loc->kind = MIR_LOCAL_USER;
        loc->flags = ((decl->local_flags[i] & CEV_LOCAL_ADDR_TAKEN) != 0u)
                         ? MIR_LOCAL_FLAG_ADDR_TAKEN
                         : MIR_LOCAL_FLAG_NONE;
        loc->name = cev_str_from("", 0u);
    }

    for (size_t i = 0u; i < decl->param_count; i++) {
        size_t lid = decl->params[i].local_id;
        if (lid < out_fn->local_count) {
            out_fn->locals[lid].kind = MIR_LOCAL_PARAM;
            out_fn->locals[lid].name = decl->params[i].name;
        }
    }

    b.cur_bb = new_block(&b);
    if (b.oom) return false;

    if (decl->body != NULL) {
        (void)lower_block(&b, decl->body, true);
    }

    if (!b.oom && !is_terminated(&b)) {
        MirTerm rt;
        memset(&rt, 0, sizeof(rt));
        rt.kind = decl->is_reentrant ? MIR_TERM_REENTRANT_EXIT : MIR_TERM_RETURN;
        rt.span = decl->span;
        rt.as.ret.has_val = false;
        set_term(&b, rt);
    }

    if (b.oom) return false;
    if (decl->is_reentrant) {
        /*
         * Exact O(|V| + |E|) 5-state forward dataflow validation on MIR CFG:
         *   RE_BOT(0) < { RE_INIT(1), RE_NO_REQ(2), RE_HAS_REQ(4) } < RE_READY(3) < RE_CONFLICT(5)
         * Ensures:
         *   - No 'reply' before first 'receive' or duplicate 'reply'.
         *   - No 'receive' while an earlier request is unreplied.
         *   - No 'return' / '!' error propagation after 'receive' (only valid in RE_INIT).
         *   - No exit with unreplied request or without ever reaching 'receive'.
         *   - No branch merge with mismatched reply state (HAS_REQ vs non-HAS_REQ).
         */
        enum {
            RE_BOT = 0,
            RE_INIT = 1,
            RE_NO_REQ = 2,
            RE_READY = 3,
            RE_HAS_REQ = 4,
            RE_CONFLICT = 5
        };
        uint32_t bc = out_fn->block_count;
        uint8_t *in_st = cev_arena_alloc(arena, (size_t)bc * sizeof(uint8_t), 1u);
        uint32_t *wl = cev_arena_alloc(arena, (size_t)bc * 4u * sizeof(uint32_t), sizeof(uint32_t));
        uint8_t *in_wl = cev_arena_alloc(arena, (size_t)bc * sizeof(uint8_t), 1u);
        if (in_st == NULL || wl == NULL || in_wl == NULL) {
            diags->oom = true;
            return false;
        }
        memset(in_st, 0, bc);
        memset(in_wl, 0, bc);

        size_t errs_before = diags->error_count;
        uint32_t wl_head = 0u;
        uint32_t wl_tail = 0u;
        uint32_t wl_cap = bc * 4u;
        in_st[0] = RE_INIT;
        wl[wl_tail++] = 0u;
        in_wl[0] = 1u;

        /* Phase 1: Converge the 5-state lattice to an exact fixpoint without emitting diagnostics. */
        while (wl_head != wl_tail) {
            uint32_t bid = wl[wl_head++];
            if (wl_head == wl_cap) wl_head = 0u;
            in_wl[bid] = 0u;

            const MirBlock *bb = &out_fn->blocks[bid];
            uint8_t st = in_st[bid];
            if (st == RE_BOT || st == RE_CONFLICT) continue;

            bool inst_err = false;
            for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
                const MirInst *in = &bb->insts[ii];
                if (in->kind == MIR_INST_REENTRANT_REPLY) {
                    if (st == RE_HAS_REQ) {
                        st = RE_NO_REQ;
                    } else {
                        inst_err = true;
                        break;
                    }
                }
            }
            if (inst_err) continue;

            uint32_t succs[64];
            uint32_t *succ_buf = succs;
            uint32_t succ_cnt = 0u;
            uint8_t out_st = st;

            switch (bb->term.kind) {
            case MIR_TERM_BR:
                succs[succ_cnt++] = bb->term.as.br.target;
                break;
            case MIR_TERM_COND_BR:
                if (bb->term.as.cond_br.cond.kind == MIR_OP_CONST_BOOL) {
                    succs[succ_cnt++] = bb->term.as.cond_br.cond.as.bool_val
                                            ? bb->term.as.cond_br.true_bb
                                            : bb->term.as.cond_br.false_bb;
                } else {
                    succs[succ_cnt++] = bb->term.as.cond_br.true_bb;
                    succs[succ_cnt++] = bb->term.as.cond_br.false_bb;
                }
                break;
            case MIR_TERM_SWITCH_INT: {
                uint32_t total = bb->term.as.switch_int.case_count + 1u;
                if (total > 64u) {
                    succ_buf = cev_arena_alloc(arena, (size_t)total * sizeof(uint32_t), sizeof(uint32_t));
                    if (succ_buf == NULL) { diags->oom = true; return false; }
                }
                for (uint32_t ci = 0u; ci < bb->term.as.switch_int.case_count; ci++) {
                    succ_buf[succ_cnt++] = bb->term.as.switch_int.cases[ci].target_bb;
                }
                succ_buf[succ_cnt++] = bb->term.as.switch_int.default_bb;
                break;
            }
            case MIR_TERM_YIELD:
                succs[succ_cnt++] = bb->term.as.yield_term.resume_bb;
                break;
            case MIR_TERM_SLEEP_MS:
                succs[succ_cnt++] = bb->term.as.sleep_ms.resume_bb;
                break;
            case MIR_TERM_IO_SUBMIT:
                succs[succ_cnt++] = bb->term.as.io_submit.resume_bb;
                break;
            case MIR_TERM_CALL_SUSPEND:
                succs[succ_cnt++] = bb->term.as.call_suspend.resume_bb;
                break;
            case MIR_TERM_AWAIT_GROUP:
                succs[succ_cnt++] = bb->term.as.await_group.resume_bb;
                break;
            case MIR_TERM_REENTRANT_RECV:
                if (st == RE_HAS_REQ) {
                    continue;
                }
                out_st = RE_HAS_REQ;
                succs[succ_cnt++] = bb->term.as.reentrant_recv.resume_bb;
                break;
            case MIR_TERM_RETURN:
            case MIR_TERM_REENTRANT_EXIT:
            case MIR_TERM_TRAP:
            case MIR_TERM_NONE:
                continue;
            }

            for (uint32_t si = 0u; si < succ_cnt; si++) {
                uint32_t sb = succ_buf[si];
                if (sb >= bc) continue;
                uint8_t cur = in_st[sb];
                uint8_t joined;
                if (cur == RE_BOT) {
                    joined = out_st;
                } else if (cur == out_st) {
                    joined = cur;
                } else if ((cur == RE_INIT || cur == RE_NO_REQ || cur == RE_READY) &&
                           (out_st == RE_INIT || out_st == RE_NO_REQ || out_st == RE_READY)) {
                    joined = RE_READY;
                } else {
                    joined = RE_CONFLICT;
                }
                if (joined != cur) {
                    in_st[sb] = joined;
                    if (in_wl[sb] == 0u) {
                        wl[wl_tail++] = sb;
                        if (wl_tail == wl_cap) wl_tail = 0u;
                        in_wl[sb] = 1u;
                    }
                }
            }
        }

        /* Phase 2: Single deterministic pass over converged states to emit non-duplicate diagnostics. */
        for (uint32_t bid = 0u; bid < bc; bid++) {
            uint8_t st = in_st[bid];
            if (st == RE_BOT) continue;
            const MirBlock *bb = &out_fn->blocks[bid];
            if (st == RE_CONFLICT) {
                CevSpan sp = (bb->inst_count > 0u) ? bb->insts[0].span : bb->term.span;
                cev_diag_errorf(diags, sp,
                                "inconsistent 'reply' state across control-flow branches in reentrant function '%.*s'",
                                (int)decl->name.len, decl->name.ptr);
                continue;
            }
            bool aborted = false;
            for (uint32_t ii = 0u; ii < bb->inst_count; ii++) {
                const MirInst *in = &bb->insts[ii];
                if (in->kind == MIR_INST_REENTRANT_REPLY) {
                    if (st == RE_HAS_REQ) {
                        st = RE_NO_REQ;
                    } else if (st == RE_INIT) {
                        cev_diag_errorf(diags, in->span,
                                        "cannot 'reply' before 'receive' in reentrant function '%.*s'",
                                        (int)decl->name.len, decl->name.ptr);
                        aborted = true;
                        break;
                    } else {
                        cev_diag_errorf(diags, in->span,
                                        "duplicate 'reply' without an intervening 'receive' in reentrant function '%.*s'",
                                        (int)decl->name.len, decl->name.ptr);
                        aborted = true;
                        break;
                    }
                }
            }
            if (aborted) continue;

            if (bb->term.kind == MIR_TERM_REENTRANT_RECV && st == RE_HAS_REQ) {
                cev_diag_errorf(diags, bb->term.span,
                                "previous received request was not replied to before next 'receive' in reentrant function '%.*s'",
                                (int)decl->name.len, decl->name.ptr);
            } else if (bb->term.kind == MIR_TERM_RETURN && st != RE_INIT) {
                cev_diag_errorf(diags, bb->term.span,
                                "cannot 'return' (or propagate init error with '!') after 'receive' in reentrant function '%.*s'; use 'reply' and exit loop",
                                (int)decl->name.len, decl->name.ptr);
            } else if (bb->term.kind == MIR_TERM_REENTRANT_EXIT) {
                if (st == RE_HAS_REQ) {
                    cev_diag_errorf(diags, bb->term.span,
                                    "reentrant function '%.*s' may exit without replying to the current request",
                                    (int)decl->name.len, decl->name.ptr);
                } else if (st == RE_INIT || st == RE_READY) {
                    cev_diag_errorf(diags, bb->term.span,
                                    "reentrant function '%.*s' may exit without reaching 'receive'",
                                    (int)decl->name.len, decl->name.ptr);
                }
            }
        }
        if (diags->error_count != errs_before) {
            return false;
        }
    }

    return !b.oom;
}

bool cev_mir_lower_expr_as_fn(const CevExpr *expr,
                              const CevFnDecl *enclosing_fn,
                              CevArena *arena,
                              CevDiagList *diags,
                              MirFn *out_fn) {
    if (expr == NULL || arena == NULL || diags == NULL || out_fn == NULL) {
        return false;
    }
    memset(out_fn, 0, sizeof(*out_fn));

    CevFnDecl *synth = cev_arena_alloc(arena, sizeof(CevFnDecl), sizeof(void *));
    if (synth == NULL) {
        diags->oom = true;
        return false;
    }
    memset(synth, 0, sizeof(*synth));
    synth->name = cev_str_from("__comptime_expr", 15u);
    synth->is_sync = true;
    synth->resolved_ret_type = expr->sema_type;
    synth->span = expr->span;
    if (enclosing_fn != NULL) {
        synth->pkg_id = enclosing_fn->pkg_id;
        synth->file_id = enclosing_fn->file_id;
        synth->local_count = enclosing_fn->local_count;
        synth->local_types = enclosing_fn->local_types;
        synth->local_flags = enclosing_fn->local_flags;
    }

    out_fn->decl = synth;
    out_fn->is_extern_ccc = false;
    out_fn->is_frame_fn = false;
    out_fn->user_local_count = (uint32_t)synth->local_count;

    MirBuilder b;
    memset(&b, 0, sizeof(b));
    b.arena = arena;
    b.diags = diags;
    b.fn = out_fn;
    b.cur_bb = MIR_BLOCK_NONE;

    uint32_t init_cap = (uint32_t)(synth->local_count > 16u ? synth->local_count : 16u);
    out_fn->locals = mir_alloc(&b, (size_t)init_cap * sizeof(MirLocal), sizeof(void *));
    if (out_fn->locals == NULL) return false;
    out_fn->local_cap = init_cap;
    out_fn->local_count = (uint32_t)synth->local_count;
    for (size_t i = 0u; i < synth->local_count; i++) {
        MirLocal *loc = &out_fn->locals[i];
        loc->id = (MirLocalId)i;
        loc->type = synth->local_types[i];
        loc->kind = MIR_LOCAL_USER;
        loc->flags = ((synth->local_flags[i] & CEV_LOCAL_ADDR_TAKEN) != 0u)
                         ? MIR_LOCAL_FLAG_ADDR_TAKEN
                         : MIR_LOCAL_FLAG_NONE;
        loc->name = cev_str_from("", 0u);
    }

    b.cur_bb = new_block(&b);
    if (b.oom) return false;

    MirOperand rv = lower_expr(&b, expr);
    if (!b.oom && !is_terminated(&b)) {
        bool has_val = (expr->sema_type != NULL && !cev_type_is_zst(expr->sema_type));
        emit_return_exit(&b, has_val, rv, expr->span);
    }
    return !b.oom;
}

bool cev_mir_lower_program(const CevProgram *prog,
                           CevArena *arena,
                           CevDiagList *diags,
                           MirProgram *out_mir) {
    if (prog == NULL || arena == NULL || diags == NULL || out_mir == NULL) {
        return false;
    }
    memset(out_mir, 0, sizeof(*out_mir));
    out_mir->ast_prog = prog;

    uint32_t count = 0u;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (prog->fns[i]->body != NULL && prog->fns[i]->is_reachable &&
            !prog->fns[i]->is_inline && !prog->fns[i]->is_comptime && !prog->fns[i]->is_poly_template) {
            count++;
        }
    }
    if (count == 0u) {
        return true;
    }

    out_mir->fns = cev_arena_alloc(arena, (size_t)count * sizeof(MirFn), sizeof(void *));
    if (out_mir->fns == NULL) {
        diags->oom = true;
        return false;
    }
    out_mir->fn_count = count;

    uint32_t idx = 0u;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (prog->fns[i]->body == NULL || prog->fns[i]->is_inline || prog->fns[i]->is_comptime || prog->fns[i]->is_poly_template) {
            continue;
        }
        if (!prog->fns[i]->is_reachable) {
            if (prog->fns[i]->is_reentrant) {
                MirFn tmp_fn;
                if (!cev_mir_lower_fn(prog->fns[i], arena, diags, &tmp_fn)) {
                    return false;
                }
            }
            continue;
        }
        if (!cev_mir_lower_fn(prog->fns[i], arena, diags, &out_mir->fns[idx++])) {
            return false;
        }
    }
    return true;
}
