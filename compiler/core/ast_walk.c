#include "ast_walk.h"

#include <stdint.h>
#include <string.h>

void cev_ast_walk_ctx_init(CevAstWalkCtx *ctx, const CevAllocator *alloc) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->alloc = alloc;
    ctx->stack = ctx->inline_stack;
    ctx->cap = sizeof(ctx->inline_stack) / sizeof(ctx->inline_stack[0]);
}

void cev_ast_walk_ctx_free(CevAstWalkCtx *ctx) {
    if (ctx->stack != NULL && ctx->stack != ctx->inline_stack) {
        ctx->alloc->free(ctx->alloc->ctx, ctx->stack);
    }
    ctx->stack = NULL;
    ctx->depth = 0u;
    ctx->cap = 0u;
}

const CevAstWalkFrame *cev_ast_walk_parent(const CevAstWalkCtx *ctx, size_t up) {
    /*
     * While a callback runs for the current node, `ctx->stack[0 .. ctx->depth - 1]`
     * contains strict ancestors of the current node (the current node is pushed
     * only before descending into its children).
     */
    if (ctx == NULL || up >= ctx->depth) {
        return NULL;
    }
    return &ctx->stack[ctx->depth - 1u - up];
}

static bool walk_push_frame(CevAstWalkCtx *ctx, CevAstWalkFrame f) {
    if (ctx->oom) {
        return false;
    }
    if (ctx->depth == ctx->cap) {
        if (ctx->cap > (SIZE_MAX / 2u) / sizeof(CevAstWalkFrame)) {
            ctx->oom = true;
            return false;
        }
        size_t new_cap = ctx->cap * 2u;
        CevAstWalkFrame *nb = (CevAstWalkFrame *)ctx->alloc->alloc(
            ctx->alloc->ctx, new_cap * sizeof(CevAstWalkFrame));
        if (nb == NULL) {
            ctx->oom = true;
            return false;
        }
        memcpy(nb, ctx->stack, ctx->depth * sizeof(CevAstWalkFrame));
        if (ctx->stack != ctx->inline_stack) {
            ctx->alloc->free(ctx->alloc->ctx, ctx->stack);
        }
        ctx->stack = nb;
        ctx->cap = new_cap;
    }
    ctx->stack[ctx->depth++] = f;
    return true;
}

static void walk_pop_frame(CevAstWalkCtx *ctx) {
    if (ctx->depth > 0u) {
        ctx->depth--;
    }
}

static bool walk_switch_pat(CevAstWalkCtx *ctx, CevSwitchPat *pat, const CevAstWalkCallbacks *cb, void *user) {
    if (pat == NULL || ctx->stopped) return true;
    if (pat->kind == SPAT_EXPR && pat->lit_expr != NULL) {
        return cev_ast_walk_expr(ctx, pat->lit_expr, cb, user);
    }
    if (pat->kind == SPAT_RANGE) {
        if (pat->range_lo != NULL && !cev_ast_walk_expr(ctx, pat->range_lo, cb, user)) return false;
        if (pat->range_hi != NULL && !cev_ast_walk_expr(ctx, pat->range_hi, cb, user)) return false;
        return true;
    }
    if (pat->kind == SPAT_ENUM_VARIANT && pat->payload_pat != NULL) {
        return walk_switch_pat(ctx, pat->payload_pat, cb, user);
    }
    if (pat->kind == SPAT_TUPLE) {
        for (size_t i = 0u; i < pat->elem_count && !ctx->stopped; i++) {
            if (!walk_switch_pat(ctx, &pat->elems[i], cb, user)) return false;
        }
    }
    return true;
}

bool cev_ast_walk_expr(CevAstWalkCtx *ctx,
                       CevExpr *e,
                       const CevAstWalkCallbacks *cb,
                       void *user) {
    if (e == NULL || ctx->stopped || ctx->oom) {
        return !ctx->oom;
    }

    CevAstWalkAction act = CEV_WALK_CONTINUE;
    if (cb != NULL && cb->on_expr_pre != NULL) {
        act = cb->on_expr_pre(ctx, e, user);
        if (act == CEV_WALK_STOP) {
            ctx->stopped = true;
            return !ctx->oom;
        }
    }

    if (act == CEV_WALK_CONTINUE) {
        CevAstWalkFrame frame;
        frame.kind = CEV_WALK_NODE_EXPR;
        frame.as.expr = e;
        if (!walk_push_frame(ctx, frame)) {
            return false;
        }

        switch (e->kind) {
        case EXPR_INT:
        case EXPR_FLOAT:
        case EXPR_STR:
        case EXPR_CHAR:
        case EXPR_BOOL:
        case EXPR_NULL:
        case EXPR_IDENT:
        case EXPR_RECEIVE:
        case EXPR_TYPE_SIZE:
        case EXPR_TYPE_ALIGN:
        case EXPR_TYPE_INFO:
        case EXPR_TYPE_OWNERSHIP:
        case EXPR_TYPE_ARG:
        case EXPR_EMIT_ENUM:
            break;

        case EXPR_EMIT_STRUCT:
            if (e->as.emit_struct.align_expr != NULL) {
                if (!cev_ast_walk_expr(ctx, e->as.emit_struct.align_expr, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            for (size_t i = 0u; i < e->as.emit_struct.padding_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.emit_struct.paddings[i].bytes_expr, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_DOT_VARIANT:
            if (e->as.dot_variant.has_arg) {
                if (!cev_ast_walk_expr(ctx, e->as.dot_variant.arg, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_STRUCT_LIT:
            for (size_t i = 0u; i < e->as.struct_lit.field_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.struct_lit.fields[i].value, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_ARRAY_LIT:
            for (size_t i = 0u; i < e->as.array_lit.elem_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.array_lit.elems[i], cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_TUPLE_LIT:
            for (size_t i = 0u; i < e->as.tuple_lit.elem_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.tuple_lit.elems[i], cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_POSTFIX_DEREF:
        case EXPR_POSTFIX_ADDR:
        case EXPR_POSTFIX_UNWRAP:
        case EXPR_POSTFIX_OPT_UNWRAP:
        case EXPR_POSTFIX_RESULT_TRAP:
        case EXPR_RESULT_LIFT:
        case EXPR_OPT_LIFT:
        case EXPR_POSTFIX_SIZE:
        case EXPR_POSTFIX_ALIGN:
        case EXPR_POSTFIX_TAG:
        case EXPR_POSTFIX_EXPR_TYPE:
        case EXPR_TYPE_OF:
        case EXPR_MOVE:
            if (!cev_ast_walk_expr(ctx, e->as.unary.target, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_OK_OR:
            if (!cev_ast_walk_expr(ctx, e->as.ok_or.target, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.ok_or.err_expr, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_INDEX:
            if (!cev_ast_walk_expr(ctx, e->as.index.target, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.index.index, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_SLICE:
            if (!cev_ast_walk_expr(ctx, e->as.slice.target, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.slice.lo, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.slice.hi, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_FIELD:
            if (!cev_ast_walk_expr(ctx, e->as.field.target, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_FIELD_BY_NAME:
            if (!cev_ast_walk_expr(ctx, e->as.field_by_name.target, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.field_by_name.name_expr, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_TUPLE_INDEX:
            if (!cev_ast_walk_expr(ctx, e->as.tuple_index.target, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_POSTFIX_CAST:
            if (!cev_ast_walk_expr(ctx, e->as.cast.target, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_CALL:
            if (!cev_ast_walk_expr(ctx, e->as.call.callee, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            for (size_t i = 0u; i < e->as.call.arg_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.call.args[i], cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_BUILTIN_CALL:
            for (size_t i = 0u; i < e->as.builtin.arg_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.builtin.args[i], cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_BINARY:
            if (!cev_ast_walk_expr(ctx, e->as.binary.lhs, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.binary.rhs, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_IF:
            if (!cev_ast_walk_expr(ctx, e->as.if_expr.cond, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.if_expr.then_branch, cb, user) ||
                !cev_ast_walk_expr(ctx, e->as.if_expr.else_branch, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_SWITCH:
            if (!cev_ast_walk_expr(ctx, e->as.switch_expr.cond, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            for (size_t i = 0u; i < e->as.switch_expr.arm_count && !ctx->stopped; i++) {
                CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                for (size_t p = 0u; p < arm->pat_count && !ctx->stopped; p++) {
                    if (!walk_switch_pat(ctx, &arm->pats[p], cb, user)) {
                        walk_pop_frame(ctx);
                        return false;
                    }
                }
                if (!cev_ast_walk_expr(ctx, arm->body, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_BLOCK:
            for (size_t i = 0u; i < e->as.block.stmt_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_stmt(ctx, e->as.block.stmts[i], cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;

        case EXPR_AWAIT_SINGLE:
            if (!cev_ast_walk_expr(ctx, e->as.await_single.expr, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case EXPR_AWAIT_ALL:
        case EXPR_AWAIT_ANY:
            for (size_t i = 0u; i < e->as.await_group.call_count && !ctx->stopped; i++) {
                if (!cev_ast_walk_expr(ctx, e->as.await_group.calls[i], cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            break;
        }

        walk_pop_frame(ctx);
    }

    if (!ctx->stopped && !ctx->oom && cb != NULL && cb->on_expr_post != NULL) {
        if (cb->on_expr_post(ctx, e, user) == CEV_WALK_STOP) {
            ctx->stopped = true;
        }
    }
    return !ctx->oom;
}

bool cev_ast_walk_stmt(CevAstWalkCtx *ctx,
                       CevStmt *st,
                       const CevAstWalkCallbacks *cb,
                       void *user) {
    if (st == NULL || ctx->stopped || ctx->oom) {
        return !ctx->oom;
    }

    CevAstWalkAction act = CEV_WALK_CONTINUE;
    if (cb != NULL && cb->on_stmt_pre != NULL) {
        act = cb->on_stmt_pre(ctx, st, user);
        if (act == CEV_WALK_STOP) {
            ctx->stopped = true;
            return !ctx->oom;
        }
    }

    if (act == CEV_WALK_CONTINUE) {
        CevAstWalkFrame frame;
        frame.kind = CEV_WALK_NODE_STMT;
        frame.as.stmt = st;
        if (!walk_push_frame(ctx, frame)) {
            return false;
        }

        switch (st->kind) {
        case STMT_VAR:
            if (!cev_ast_walk_expr(ctx, st->as.var_decl.init, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case STMT_DESTRUCT_VAR:
            if (!cev_ast_walk_expr(ctx, st->as.destruct_var.init, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case STMT_ASSIGN:
            if (!cev_ast_walk_expr(ctx, st->as.assign.lhs, cb, user) ||
                !cev_ast_walk_expr(ctx, st->as.assign.rhs, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case STMT_RETURN:
        case STMT_REPLY:
            if (!cev_ast_walk_expr(ctx, st->as.ret.value, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case STMT_DEFER:
            ctx->defer_depth++;
            if (!cev_ast_walk_stmt(ctx, st->as.defer_stmt.stmt, cb, user)) {
                ctx->defer_depth--;
                walk_pop_frame(ctx);
                return false;
            }
            ctx->defer_depth--;
            break;

        case STMT_SPAWN:
            if (!cev_ast_walk_expr(ctx, st->as.spawn_stmt.call, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case STMT_WHILE:
            if (!cev_ast_walk_expr(ctx, st->as.while_stmt.cond, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            ctx->loop_depth++;
            if (!cev_ast_walk_expr(ctx, st->as.while_stmt.body, cb, user)) {
                ctx->loop_depth--;
                walk_pop_frame(ctx);
                return false;
            }
            ctx->loop_depth--;
            break;

        case STMT_FOR:
            if (st->as.for_stmt.is_range) {
                if (!cev_ast_walk_expr(ctx, st->as.for_stmt.range_lo, cb, user) ||
                    !cev_ast_walk_expr(ctx, st->as.for_stmt.range_hi, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            } else {
                if (!cev_ast_walk_expr(ctx, st->as.for_stmt.iter_expr, cb, user)) {
                    walk_pop_frame(ctx);
                    return false;
                }
            }
            ctx->loop_depth++;
            if (!cev_ast_walk_expr(ctx, st->as.for_stmt.body, cb, user)) {
                ctx->loop_depth--;
                walk_pop_frame(ctx);
                return false;
            }
            ctx->loop_depth--;
            break;

        case STMT_BREAK:
            if (!cev_ast_walk_expr(ctx, st->as.brk.value, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;

        case STMT_CONTINUE:
            break;

        case STMT_EXPR:
            if (!cev_ast_walk_expr(ctx, st->as.expr_stmt.expr, cb, user)) {
                walk_pop_frame(ctx);
                return false;
            }
            break;
        }

        walk_pop_frame(ctx);
    }

    if (!ctx->stopped && !ctx->oom && cb != NULL && cb->on_stmt_post != NULL) {
        if (cb->on_stmt_post(ctx, st, user) == CEV_WALK_STOP) {
            ctx->stopped = true;
        }
    }
    return !ctx->oom;
}
