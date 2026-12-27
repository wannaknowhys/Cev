#include "sema_escape.h"
#include "sema_internal.h"
#include "ast_walk.h"

#include <string.h>

#define CEV_TAINT_LOCAL 1u
#define CEV_TAINT_PARAM 2u

typedef struct {
    size_t *ids;
    size_t count;
    size_t cap;
} LocalAliasList;

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    const SemaType *cur_ret_type;
    uint8_t *local_ptr_taint;
    size_t local_ptr_taint_cap;
    LocalAliasList *local_aliases;
    size_t local_aliases_cap;
    bool changed;
} EscapeCtx;

static bool type_may_contain_ptr_depth(const SemaType *t, int depth) {
    if (t == NULL) return false;
    if (depth > 16) return true;
    switch (t->kind) {
    case STY_PTR:
    case STY_SLICE:
    case STY_STR:
        return true;
    case STY_OPT:
        return type_may_contain_ptr_depth(t->as.opt.inner, depth + 1);
    case STY_ARRAY:
        return type_may_contain_ptr_depth(t->as.array.elem, depth + 1);
    case STY_TUPLE:
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (type_may_contain_ptr_depth(t->as.tuple.elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    case STY_STRUCT:
        if (t->as.strct.decl == NULL) return false;
        for (size_t i = 0u; i < t->as.strct.decl->field_count; i++) {
            if (type_may_contain_ptr_depth(t->as.strct.decl->fields[i].resolved_type, depth + 1)) {
                return true;
            }
        }
        return false;
    case STY_ENUM:
        if (t->as.enm.decl == NULL) return false;
        for (size_t i = 0u; i < t->as.enm.decl->variant_count; i++) {
            if (t->as.enm.decl->variants[i].resolved_payload != NULL &&
                type_may_contain_ptr_depth(t->as.enm.decl->variants[i].resolved_payload, depth + 1)) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

static bool type_may_contain_ptr(const SemaType *t) {
    return type_may_contain_ptr_depth(t, 0);
}

static bool mark_local_ptr_taint_changed(EscapeCtx *ec, size_t local_id, uint8_t bits) {
    if (bits == 0u) return false;
    if (local_id >= ec->local_ptr_taint_cap) {
        size_t new_cap = ec->local_ptr_taint_cap == 0u ? 32u : ec->local_ptr_taint_cap * 2u;
        while (new_cap <= local_id) new_cap *= 2u;
        uint8_t *nb = cev_arena_alloc(ec->arena, new_cap * sizeof(uint8_t), sizeof(uint8_t));
        if (nb == NULL) {
            ec->diags->oom = true;
            return false;
        }
        memset(nb, 0, new_cap * sizeof(uint8_t));
        if (ec->local_ptr_taint != NULL && ec->local_ptr_taint_cap > 0u) {
            memcpy(nb, ec->local_ptr_taint, ec->local_ptr_taint_cap * sizeof(uint8_t));
        }
        ec->local_ptr_taint = nb;
        ec->local_ptr_taint_cap = new_cap;
    }
    uint8_t prev = ec->local_ptr_taint[local_id];
    uint8_t next = (uint8_t)(prev | bits);
    ec->local_ptr_taint[local_id] = next;
    return next != prev;
}

static bool add_local_alias_changed(EscapeCtx *ec, size_t ptr_local_id, size_t target_local_id) {
    if (ptr_local_id >= ec->local_aliases_cap) {
        size_t new_cap = ec->local_aliases_cap == 0u ? 32u : ec->local_aliases_cap * 2u;
        while (new_cap <= ptr_local_id) new_cap *= 2u;
        LocalAliasList *na = cev_arena_alloc(ec->arena, new_cap * sizeof(LocalAliasList), sizeof(void *));
        if (na == NULL) {
            ec->diags->oom = true;
            return false;
        }
        memset(na, 0, new_cap * sizeof(LocalAliasList));
        if (ec->local_aliases != NULL && ec->local_aliases_cap > 0u) {
            memcpy(na, ec->local_aliases, ec->local_aliases_cap * sizeof(LocalAliasList));
        }
        ec->local_aliases = na;
        ec->local_aliases_cap = new_cap;
    }
    LocalAliasList *al = &ec->local_aliases[ptr_local_id];
    for (size_t i = 0u; i < al->count; i++) {
        if (al->ids[i] == target_local_id) return false;
    }
    if (al->count == al->cap) {
        size_t nc = al->cap == 0u ? 4u : al->cap * 2u;
        size_t *ni = cev_arena_alloc(ec->arena, nc * sizeof(size_t), sizeof(size_t));
        if (ni == NULL) {
            ec->diags->oom = true;
            return false;
        }
        if (al->count > 0u) {
            memcpy(ni, al->ids, al->count * sizeof(size_t));
        }
        al->ids = ni;
        al->cap = nc;
    }
    al->ids[al->count++] = target_local_id;
    return true;
}

static uint8_t get_local_ptr_taint(const EscapeCtx *ec, size_t local_id) {
    if (local_id >= ec->local_ptr_taint_cap || ec->local_ptr_taint == NULL) return 0u;
    return ec->local_ptr_taint[local_id];
}

typedef struct {
    size_t target_id;
    CevSmallPtrVec *out_vals;
    bool ok;
} BreakValCollectCtx;

static CevAstWalkAction break_val_stmt_pre(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    BreakValCollectCtx *bc = (BreakValCollectCtx *)user;
    if (st->kind == STMT_BREAK && st->as.brk.target_id == bc->target_id && st->as.brk.value != NULL) {
        if (!cev_small_ptr_vec_push(bc->out_vals, st->as.brk.value)) {
            bc->ok = false;
            return CEV_WALK_STOP;
        }
    }
    return CEV_WALK_CONTINUE;
}

/* Collect every `break :blk <val>` expression targeting `block_expr` across nested stmts/exprs. */
static bool collect_block_break_values(EscapeCtx *ec, const CevExpr *block_expr, CevSmallPtrVec *out_vals) {
    if (block_expr == NULL || block_expr->kind != EXPR_BLOCK) return true;
    CevAstWalkCtx wctx;
    cev_ast_walk_ctx_init(&wctx, &ec->arena->allocator);
    BreakValCollectCtx bc;
    bc.target_id = block_expr->as.block.codegen_id;
    bc.out_vals = out_vals;
    bc.ok = true;
    CevAstWalkCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_stmt_pre = break_val_stmt_pre;

    for (size_t i = 0u; i < block_expr->as.block.stmt_count && bc.ok && !wctx.oom; i++) {
        if (!cev_ast_walk_stmt(&wctx, block_expr->as.block.stmts[i], &cb, &bc)) {
            bc.ok = false;
            break;
        }
    }

    bool ok = bc.ok && !wctx.oom && !out_vals->oom;
    if (!ok) {
        ec->diags->oom = true;
    }
    cev_ast_walk_ctx_free(&wctx);
    return ok;
}

static uint8_t expr_ptr_taint(EscapeCtx *ec, const CevExpr *e);

static uint8_t expr_place_taint(EscapeCtx *ec, const CevExpr *e) {
    if (e == NULL) return 0u;
    switch (e->kind) {
    case EXPR_IDENT:
        return e->as.ident.is_local ? (uint8_t)CEV_TAINT_LOCAL : 0u;
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_OPT_UNWRAP:
    case EXPR_POSTFIX_RESULT_TRAP:
    case EXPR_RESULT_LIFT:
    case EXPR_OPT_LIFT:
        return expr_place_taint(ec, e->as.unary.target);
    case EXPR_POSTFIX_FIELD:
        if (e->as.field.is_pkg_global || e->as.field.is_pkg_fn || e->as.field.is_enum_val) {
            return 0u;
        }
        return expr_place_taint(ec, e->as.field.target);
    case EXPR_POSTFIX_TUPLE_INDEX:
        return expr_place_taint(ec, e->as.tuple_index.target);
    case EXPR_POSTFIX_INDEX:
        if (e->as.index.target != NULL && e->as.index.target->sema_type != NULL) {
            if (e->as.index.target->sema_type->kind == STY_ARRAY) {
                return expr_place_taint(ec, e->as.index.target);
            }
            if (e->as.index.target->sema_type->kind == STY_PTR ||
                e->as.index.target->sema_type->kind == STY_SLICE) {
                return expr_ptr_taint(ec, e->as.index.target);
            }
        }
        return 0u;
    case EXPR_POSTFIX_DEREF:
        return expr_ptr_taint(ec, e->as.unary.target);
    default:
        return 0u;
    }
}

static uint8_t expr_ptr_taint(EscapeCtx *ec, const CevExpr *e) {
    if (e == NULL) return 0u;
    switch (e->kind) {
    case EXPR_IDENT:
        return e->as.ident.is_local ? get_local_ptr_taint(ec, e->as.ident.local_id) : 0u;
    case EXPR_POSTFIX_ADDR:
        return expr_place_taint(ec, e->as.unary.target);
    case EXPR_POSTFIX_FIELD:
        if (e->as.field.is_pkg_global || e->as.field.is_pkg_fn || e->as.field.is_enum_val) {
            return 0u;
        }
        if (e->as.field.target != NULL && e->as.field.target->sema_type != NULL &&
            e->as.field.target->sema_type->kind == STY_ARRAY &&
            cev_str_eq_cstr(e->as.field.field, "ptr")) {
            return expr_place_taint(ec, e->as.field.target);
        }
        return expr_ptr_taint(ec, e->as.field.target);
    case EXPR_POSTFIX_TUPLE_INDEX:
        return expr_ptr_taint(ec, e->as.tuple_index.target);
    case EXPR_POSTFIX_INDEX:
        if (e->as.index.target != NULL && e->as.index.target->sema_type != NULL &&
            (e->as.index.target->sema_type->kind == STY_ARRAY ||
             e->as.index.target->sema_type->kind == STY_SLICE ||
             e->as.index.target->sema_type->kind == STY_PTR)) {
            return expr_ptr_taint(ec, e->as.index.target);
        }
        return 0u;
    case EXPR_POSTFIX_SLICE:
        if (e->as.slice.target != NULL && e->as.slice.target->sema_type != NULL) {
            if (e->as.slice.target->sema_type->kind == STY_ARRAY) {
                return expr_place_taint(ec, e->as.slice.target);
            }
            return expr_ptr_taint(ec, e->as.slice.target);
        }
        return 0u;
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_OPT_UNWRAP:
    case EXPR_POSTFIX_RESULT_TRAP:
    case EXPR_RESULT_LIFT:
    case EXPR_OPT_LIFT:
        return expr_ptr_taint(ec, e->as.unary.target);
    case EXPR_POSTFIX_OK_OR:
        return expr_ptr_taint(ec, e->as.ok_or.target) |
               expr_ptr_taint(ec, e->as.ok_or.err_expr);
    case EXPR_DOT_VARIANT:
        return e->as.dot_variant.has_arg ? expr_ptr_taint(ec, e->as.dot_variant.arg) : 0u;
    case EXPR_POSTFIX_CAST:
        return expr_ptr_taint(ec, e->as.cast.target);
    case EXPR_STRUCT_LIT: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            t |= expr_ptr_taint(ec, e->as.struct_lit.fields[i].value);
        }
        return t;
    }
    case EXPR_ARRAY_LIT: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            t |= expr_ptr_taint(ec, e->as.array_lit.elems[i]);
        }
        return t;
    }
    case EXPR_TUPLE_LIT: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
            t |= expr_ptr_taint(ec, e->as.tuple_lit.elems[i]);
        }
        return t;
    }
    case EXPR_CALL: {
        uint8_t t = 0u;
        if (e->as.call.is_enum_init || type_may_contain_ptr(e->sema_type)) {
            for (size_t i = 0u; i < e->as.call.arg_count; i++) {
                t |= expr_ptr_taint(ec, e->as.call.args[i]);
            }
        }
        return t;
    }
    case EXPR_AWAIT_SINGLE:
        return expr_ptr_taint(ec, e->as.await_single.expr);
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            t |= expr_ptr_taint(ec, e->as.await_group.calls[i]);
        }
        return t;
    }
    case EXPR_BUILTIN_CALL: {
        uint8_t t = 0u;
        if (cev_str_eq_cstr(e->as.builtin.name, "@offload") ||
            type_may_contain_ptr(e->sema_type)) {
            for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
                t |= expr_ptr_taint(ec, e->as.builtin.args[i]);
            }
        }
        return t;
    }
    case EXPR_IF:
        return expr_ptr_taint(ec, e->as.if_expr.then_branch) |
               expr_ptr_taint(ec, e->as.if_expr.else_branch);
    case EXPR_SWITCH: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            t |= expr_ptr_taint(ec, e->as.switch_expr.arms[i].body);
        }
        return t;
    }
    case EXPR_BLOCK: {
        uint8_t t = 0u;
        if (e->as.block.stmt_count > 0u) {
            const CevStmt *last = e->as.block.stmts[e->as.block.stmt_count - 1u];
            if (last != NULL && last->kind == STMT_EXPR) {
                t |= expr_ptr_taint(ec, last->as.expr_stmt.expr);
            }
        }
        CevSmallPtrVec bvals;
        cev_small_ptr_vec_init(&bvals, &ec->arena->allocator);
        if (!collect_block_break_values(ec, e, &bvals)) {
            cev_small_ptr_vec_free(&bvals);
            return (uint8_t)(CEV_TAINT_LOCAL | CEV_TAINT_PARAM);
        }
        for (size_t i = 0u; i < bvals.count; i++) {
            t |= expr_ptr_taint(ec, (const CevExpr *)bvals.items[i]);
        }
        cev_small_ptr_vec_free(&bvals);
        return t;
    }
    default:
        return 0u;
    }
}

static bool find_root_local_id(const CevExpr *e, size_t *out_id) {
    while (e != NULL) {
        if (e->kind == EXPR_IDENT) {
            if (e->as.ident.is_local) {
                *out_id = e->as.ident.local_id;
                return true;
            }
            return false;
        } else if (e->kind == EXPR_POSTFIX_FIELD) {
            e = e->as.field.target;
        } else if (e->kind == EXPR_POSTFIX_TUPLE_INDEX) {
            e = e->as.tuple_index.target;
        } else if (e->kind == EXPR_POSTFIX_INDEX) {
            if (e->as.index.target != NULL && e->as.index.target->sema_type != NULL &&
                e->as.index.target->sema_type->kind == STY_ARRAY) {
                e = e->as.index.target;
            } else {
                return false;
            }
        } else if (e->kind == EXPR_POSTFIX_UNWRAP || e->kind == EXPR_RESULT_LIFT) {
            e = e->as.unary.target;
        } else {
            return false;
        }
    }
    return false;
}

static bool collect_expr_alias_targets(EscapeCtx *ec,
                                       const CevExpr *root,
                                       CevSmallIdVec *out) {
    if (root == NULL) return true;
    CevSmallPtrVec work;
    cev_small_ptr_vec_init(&work, &ec->arena->allocator);
    bool ok = true;

    if (!cev_small_ptr_vec_push(&work, root)) {
        ok = false;
    }

    while (ok && work.count > 0u) {
        const CevExpr *e = (const CevExpr *)work.items[--work.count];
        if (e == NULL) continue;
        switch (e->kind) {
        case EXPR_POSTFIX_ADDR: {
            size_t rid = 0u;
            if (find_root_local_id(e->as.unary.target, &rid)) {
                if (!cev_small_id_vec_push_unique(out, rid)) {
                    ok = false;
                }
            }
            break;
        }
        case EXPR_IDENT:
            if (e->as.ident.is_local &&
                e->as.ident.local_id < ec->local_aliases_cap &&
                ec->local_aliases != NULL) {
                const LocalAliasList *al = &ec->local_aliases[e->as.ident.local_id];
                for (size_t i = 0u; i < al->count; i++) {
                    if (!cev_small_id_vec_push_unique(out, al->ids[i])) {
                        ok = false;
                        break;
                    }
                }
            }
            break;
        case EXPR_POSTFIX_CAST:
            ok = cev_small_ptr_vec_push(&work, e->as.cast.target);
            break;
        case EXPR_POSTFIX_UNWRAP:
        case EXPR_POSTFIX_OPT_UNWRAP:
        case EXPR_POSTFIX_RESULT_TRAP:
        case EXPR_RESULT_LIFT:
        case EXPR_OPT_LIFT:
            ok = cev_small_ptr_vec_push(&work, e->as.unary.target);
            break;
        case EXPR_POSTFIX_OK_OR:
            ok = cev_small_ptr_vec_push(&work, e->as.ok_or.target) &&
                 cev_small_ptr_vec_push(&work, e->as.ok_or.err_expr);
            break;
        case EXPR_DOT_VARIANT:
            if (e->as.dot_variant.has_arg) {
                ok = cev_small_ptr_vec_push(&work, e->as.dot_variant.arg);
            }
            break;
        case EXPR_IF:
            ok = cev_small_ptr_vec_push(&work, e->as.if_expr.then_branch) &&
                 cev_small_ptr_vec_push(&work, e->as.if_expr.else_branch);
            break;
        case EXPR_SWITCH:
            for (size_t i = 0u; ok && i < e->as.switch_expr.arm_count; i++) {
                ok = cev_small_ptr_vec_push(&work, e->as.switch_expr.arms[i].body);
            }
            break;
        case EXPR_BLOCK: {
            if (e->as.block.stmt_count > 0u) {
                const CevStmt *last = e->as.block.stmts[e->as.block.stmt_count - 1u];
                if (last != NULL && last->kind == STMT_EXPR) {
                    ok = cev_small_ptr_vec_push(&work, last->as.expr_stmt.expr);
                }
            }
            if (ok) {
                CevSmallPtrVec bvals;
                cev_small_ptr_vec_init(&bvals, &ec->arena->allocator);
                if (!collect_block_break_values(ec, e, &bvals)) {
                    ok = false;
                } else {
                    for (size_t i = 0u; ok && i < bvals.count; i++) {
                        ok = cev_small_ptr_vec_push(&work, bvals.items[i]);
                    }
                }
                cev_small_ptr_vec_free(&bvals);
            }
            break;
        }
        default:
            break;
        }
    }

    if (!ok || work.oom || out->oom) {
        ec->diags->oom = true;
        ok = false;
    }
    cev_small_ptr_vec_free(&work);
    return ok;
}

static const CevExpr *find_deref_base_ptr(const CevExpr *lhs) {
    while (lhs != NULL) {
        if (lhs->kind == EXPR_POSTFIX_DEREF) {
            return lhs->as.unary.target;
        }
        if (lhs->kind == EXPR_POSTFIX_FIELD) {
            if (lhs->as.field.target != NULL &&
                lhs->as.field.target->sema_type != NULL &&
                lhs->as.field.target->sema_type->kind == STY_PTR) {
                return lhs->as.field.target;
            }
            lhs = lhs->as.field.target;
            continue;
        }
        if (lhs->kind == EXPR_POSTFIX_TUPLE_INDEX) {
            lhs = lhs->as.tuple_index.target;
            continue;
        }
        if (lhs->kind == EXPR_POSTFIX_INDEX) {
            if (lhs->as.index.target != NULL &&
                lhs->as.index.target->sema_type != NULL &&
                lhs->as.index.target->sema_type->kind == STY_PTR) {
                return lhs->as.index.target;
            }
            lhs = lhs->as.index.target;
            continue;
        }
        break;
    }
    return NULL;
}

static CevAstWalkAction propagate_expr_post(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    (void)wctx;
    EscapeCtx *ec = (EscapeCtx *)user;
    if (ec->diags->oom) return CEV_WALK_STOP;
    if (e->kind != EXPR_SWITCH) {
        return CEV_WALK_CONTINUE;
    }
    const CevExpr *cond = e->as.switch_expr.cond;
    uint8_t cond_taint = expr_ptr_taint(ec, cond);
    uint8_t cond_addr_taint = expr_place_taint(ec, cond);
    CevSmallIdVec cond_aliases;
    cev_small_id_vec_init(&cond_aliases, &ec->arena->allocator);
    if (!collect_expr_alias_targets(ec, cond, &cond_aliases)) {
        cev_small_id_vec_free(&cond_aliases);
        return CEV_WALK_STOP;
    }
    size_t cond_root = 0u;
    bool cond_has_root = find_root_local_id(cond, &cond_root);

    for (size_t i = 0u; i < e->as.switch_expr.arm_count && !ec->diags->oom; i++) {
        const CevSwitchArm *arm = &e->as.switch_expr.arms[i];
        if (arm->is_else && arm->else_has_bind &&
            !(arm->else_bind_name.len == 1u && arm->else_bind_name.ptr[0] == '_')) {
            if (mark_local_ptr_taint_changed(ec, arm->else_local_id, cond_taint)) {
                ec->changed = true;
            }
            for (size_t ai = 0u; ai < cond_aliases.count && !ec->diags->oom; ai++) {
                if (add_local_alias_changed(ec, arm->else_local_id, cond_aliases.items[ai])) {
                    ec->changed = true;
                }
            }
        } else if (!arm->is_else && arm->pat_count == 1u) {
            const CevSwitchPat *pat = &arm->pats[0];
            if (pat->bind_kind == SBIND_VAL) {
                if (mark_local_ptr_taint_changed(ec, pat->local_id, cond_taint)) {
                    ec->changed = true;
                }
                for (size_t ai = 0u; ai < cond_aliases.count && !ec->diags->oom; ai++) {
                    if (add_local_alias_changed(ec, pat->local_id, cond_aliases.items[ai])) {
                        ec->changed = true;
                    }
                }
            } else if (pat->bind_kind == SBIND_PTR) {
                if (mark_local_ptr_taint_changed(ec, pat->local_id, cond_addr_taint)) {
                    ec->changed = true;
                }
                if (cond_has_root && add_local_alias_changed(ec, pat->local_id, cond_root)) {
                    ec->changed = true;
                }
            }
        }
    }
    cev_small_id_vec_free(&cond_aliases);
    return ec->diags->oom ? CEV_WALK_STOP : CEV_WALK_CONTINUE;
}

static void propagate_destruct_pat(EscapeCtx *ec,
                                   const CevDestructPat *pat,
                                   const CevExpr *init,
                                   uint8_t fallback_taint) {
    if (pat == NULL || ec->diags->oom) return;
    if (!pat->is_tuple) {
        if (pat->name.len == 1u && pat->name.ptr[0] == '_') return;
        uint8_t taint = (init != NULL) ? expr_ptr_taint(ec, init) : fallback_taint;
        if (mark_local_ptr_taint_changed(ec, pat->local_id, taint)) {
            ec->changed = true;
        }
        if (init != NULL) {
            CevSmallIdVec aliases;
            cev_small_id_vec_init(&aliases, &ec->arena->allocator);
            if (collect_expr_alias_targets(ec, init, &aliases)) {
                for (size_t i = 0u; i < aliases.count && !ec->diags->oom; i++) {
                    if (add_local_alias_changed(ec, pat->local_id, aliases.items[i])) {
                        ec->changed = true;
                    }
                }
            }
            cev_small_id_vec_free(&aliases);
        }
        return;
    }
    uint8_t cur_taint = (init != NULL) ? expr_ptr_taint(ec, init) : fallback_taint;
    for (size_t i = 0u; i < pat->elem_count && !ec->diags->oom; i++) {
        const CevExpr *sub = NULL;
        if (init != NULL && init->kind == EXPR_AWAIT_ALL && i < init->as.await_group.call_count) {
            sub = init->as.await_group.calls[i];
        } else if (init != NULL && init->kind == EXPR_TUPLE_LIT && i < init->as.tuple_lit.elem_count) {
            sub = init->as.tuple_lit.elems[i];
        }
        propagate_destruct_pat(ec, &pat->elems[i], sub, cur_taint);
    }
}

static CevAstWalkAction propagate_stmt_post(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    EscapeCtx *ec = (EscapeCtx *)user;
    if (ec->diags->oom) return CEV_WALK_STOP;

    switch (st->kind) {
    case STMT_VAR:
        if (st->as.var_decl.init != NULL) {
            const CevExpr *init = st->as.var_decl.init;
            uint8_t taint = expr_ptr_taint(ec, init);
            if (mark_local_ptr_taint_changed(ec, st->as.var_decl.local_id, taint)) {
                ec->changed = true;
            }
            CevSmallIdVec aliases;
            cev_small_id_vec_init(&aliases, &ec->arena->allocator);
            if (!collect_expr_alias_targets(ec, init, &aliases)) {
                cev_small_id_vec_free(&aliases);
                return CEV_WALK_STOP;
            }
            for (size_t i = 0u; i < aliases.count && !ec->diags->oom; i++) {
                if (add_local_alias_changed(ec, st->as.var_decl.local_id, aliases.items[i])) {
                    ec->changed = true;
                }
            }
            cev_small_id_vec_free(&aliases);
        }
        break;
    case STMT_DESTRUCT_VAR:
        if (st->as.destruct_var.init != NULL) {
            propagate_destruct_pat(ec, &st->as.destruct_var.pattern, st->as.destruct_var.init, 0u);
        }
        break;
    case STMT_ASSIGN:
        if (st->as.assign.op == TOK_ASSIGN) {
            const CevExpr *lhs = st->as.assign.lhs;
            const CevExpr *rhs = st->as.assign.rhs;
            uint8_t taint = expr_ptr_taint(ec, rhs);
            CevSmallIdVec rhs_aliases;
            cev_small_id_vec_init(&rhs_aliases, &ec->arena->allocator);
            if (!collect_expr_alias_targets(ec, rhs, &rhs_aliases)) {
                cev_small_id_vec_free(&rhs_aliases);
                return CEV_WALK_STOP;
            }
            size_t root_id = 0u;
            if (find_root_local_id(lhs, &root_id)) {
                if (mark_local_ptr_taint_changed(ec, root_id, taint)) {
                    ec->changed = true;
                }
                for (size_t i = 0u; i < rhs_aliases.count && !ec->diags->oom; i++) {
                    if (add_local_alias_changed(ec, root_id, rhs_aliases.items[i])) {
                        ec->changed = true;
                    }
                }
            } else {
                const CevExpr *base_ptr = find_deref_base_ptr(lhs);
                if (base_ptr != NULL && (taint != 0u || rhs_aliases.count > 0u)) {
                    CevSmallIdVec dst_targets;
                    cev_small_id_vec_init(&dst_targets, &ec->arena->allocator);
                    if (!collect_expr_alias_targets(ec, base_ptr, &dst_targets)) {
                        cev_small_id_vec_free(&dst_targets);
                        cev_small_id_vec_free(&rhs_aliases);
                        return CEV_WALK_STOP;
                    }
                    for (size_t i = 0u; i < dst_targets.count && !ec->diags->oom; i++) {
                        if (taint != 0u && mark_local_ptr_taint_changed(ec, dst_targets.items[i], taint)) {
                            ec->changed = true;
                        }
                        for (size_t j = 0u; j < rhs_aliases.count && !ec->diags->oom; j++) {
                            if (add_local_alias_changed(ec, dst_targets.items[i], rhs_aliases.items[j])) {
                                ec->changed = true;
                            }
                        }
                    }
                    cev_small_id_vec_free(&dst_targets);
                }
            }
            cev_small_id_vec_free(&rhs_aliases);
        }
        break;
    default:
        break;
    }
    return ec->diags->oom ? CEV_WALK_STOP : CEV_WALK_CONTINUE;
}

static CevAstWalkAction verify_expr_pre(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    EscapeCtx *ec = (EscapeCtx *)user;
    if (e->kind == EXPR_CALL) {
        const CevAstWalkFrame *parent = cev_ast_walk_parent(wctx, 0u);
        if (parent != NULL &&
            parent->kind == CEV_WALK_NODE_EXPR &&
            parent->as.expr->kind == EXPR_AWAIT_ANY) {
            for (size_t ai = 0u; ai < e->as.call.arg_count; ai++) {
                uint8_t taint = expr_ptr_taint(ec, e->as.call.args[ai]);
                if ((taint & CEV_TAINT_LOCAL) != 0u) {
                    cev_diag_errorf(
                        ec->diags, e->as.call.args[ai]->span,
                        "cannot pass pointer to local variable into 'await.any' (losing branches may outlive the current frame; use 'global' or heap storage)");
                } else if ((taint & CEV_TAINT_PARAM) != 0u) {
                    cev_diag_errorf(
                        ec->diags, e->as.call.args[ai]->span,
                        "cannot pass parameter-derived pointer or slice into 'await.any' (losing branches detach and may outlive the caller's borrow; pass by value or heap-owned handle)");
                }
            }
        }
    }
    return CEV_WALK_CONTINUE;
}

static CevAstWalkAction verify_stmt_pre(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    EscapeCtx *ec = (EscapeCtx *)user;
    if (st->kind == STMT_SPAWN &&
        st->as.spawn_stmt.call != NULL &&
        st->as.spawn_stmt.call->kind == EXPR_CALL) {
        const CevExpr *call = st->as.spawn_stmt.call;
        for (size_t ai = 0u; ai < call->as.call.arg_count; ai++) {
            if ((expr_ptr_taint(ec, call->as.call.args[ai]) & CEV_TAINT_LOCAL) != 0u) {
                cev_diag_errorf(
                    ec->diags, call->as.call.args[ai]->span,
                    "cannot pass pointer to local variable into 'spawn' (local frame may not outlive spawned task; use 'global' or heap storage)");
            }
        }
    }
    return CEV_WALK_CONTINUE;
}

static CevAstWalkAction verify_stmt_post(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    EscapeCtx *ec = (EscapeCtx *)user;
    if (st->kind == STMT_RETURN && st->as.ret.value != NULL) {
        if (ec->cur_ret_type != NULL &&
            type_may_contain_ptr(ec->cur_ret_type) &&
            (expr_ptr_taint(ec, st->as.ret.value) & CEV_TAINT_LOCAL) != 0u) {
            cev_diag_errorf(
                ec->diags, st->as.ret.value->span,
                "cannot return pointer or slice referencing a local variable (dangling reference after frame exit)");
        }
    }
    return CEV_WALK_CONTINUE;
}

void cev_sema_check_fn_escapes(CevArena *arena,
                               CevDiagList *diags,
                               const CevFnDecl *fn) {
    if (fn == NULL || fn->body == NULL) return;
    EscapeCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.arena = arena;
    ec.diags = diags;
    ec.cur_ret_type = fn->resolved_ret_type;

    for (size_t k = 0u; k < fn->param_count && !diags->oom; k++) {
        if (fn->params[k].resolved_type != NULL &&
            type_may_contain_ptr(fn->params[k].resolved_type)) {
            (void)mark_local_ptr_taint_changed(&ec, fn->params[k].local_id, CEV_TAINT_PARAM);
        }
    }

    CevAstWalkCtx wctx;
    cev_ast_walk_ctx_init(&wctx, &arena->allocator);

    CevAstWalkCallbacks prop_cb;
    memset(&prop_cb, 0, sizeof(prop_cb));
    prop_cb.on_expr_post = propagate_expr_post;
    prop_cb.on_stmt_post = propagate_stmt_post;

    do {
        ec.changed = false;
        wctx.stopped = false;
        if (!cev_ast_walk_expr(&wctx, fn->body, &prop_cb, &ec)) {
            diags->oom = true;
            break;
        }
    } while (ec.changed && !diags->oom);

    if (!diags->oom) {
        CevAstWalkCallbacks ver_cb;
        memset(&ver_cb, 0, sizeof(ver_cb));
        ver_cb.on_expr_pre = verify_expr_pre;
        ver_cb.on_stmt_pre = verify_stmt_pre;
        ver_cb.on_stmt_post = verify_stmt_post;
        wctx.stopped = false;
        if (!cev_ast_walk_expr(&wctx, fn->body, &ver_cb, &ec)) {
            diags->oom = true;
        }
    }

    cev_ast_walk_ctx_free(&wctx);
}
