#include "sema_callgraph.h"
#include "ast_walk.h"

#include <string.h>

/* =========================================================================
 * Pass 3a: Track 1/2 coloring & @mode_require(offload) static verification
 * ========================================================================= */

enum { CEV_COLOR_COST_LIMIT = 256 };

typedef struct {
    size_t callee_idx;
    CevSpan call_span;
} NonOffloadEdge;

typedef struct {
    size_t own_ops;
    bool has_loop;
    bool has_async_op;
    bool has_non_spawn_async_op; /* true for await/@yield/reentrant/extern await/non-sync callee (excludes bare spawn) */
    size_t *callees;
    size_t callee_count;
    size_t callee_cap;
    NonOffloadEdge *non_offload_edges;
    size_t non_offload_count;
    size_t non_offload_cap;
    NonOffloadEdge *async_roots;
    size_t async_root_count;
    size_t async_root_cap;
} FnColorInfo;

static void color_add_async_root(FnColorInfo *info,
                                 size_t idx,
                                 CevSpan span,
                                 CevArena *arena,
                                 CevDiagList *diags) {
    if (info->async_root_count == info->async_root_cap) {
        size_t new_cap = info->async_root_cap == 0u ? 4u : info->async_root_cap * 2u;
        NonOffloadEdge *next = cev_arena_alloc(
            arena, new_cap * sizeof(NonOffloadEdge), sizeof(void *));
        if (next == NULL) {
            diags->oom = true;
            return;
        }
        if (info->async_root_count > 0u) {
            memcpy(next, info->async_roots,
                   info->async_root_count * sizeof(NonOffloadEdge));
        }
        info->async_roots = next;
        info->async_root_cap = new_cap;
    }
    info->async_roots[info->async_root_count].callee_idx = idx;
    info->async_roots[info->async_root_count].call_span = span;
    info->async_root_count++;
}

static void color_add_non_offload_edge(FnColorInfo *info,
                                       size_t idx,
                                       CevSpan span,
                                       CevArena *arena,
                                       CevDiagList *diags) {
    if (info->non_offload_count == info->non_offload_cap) {
        size_t new_cap = info->non_offload_cap == 0u ? 8u : info->non_offload_cap * 2u;
        NonOffloadEdge *next = cev_arena_alloc(
            arena, new_cap * sizeof(NonOffloadEdge), sizeof(void *));
        if (next == NULL) {
            diags->oom = true;
            return;
        }
        if (info->non_offload_count > 0u) {
            memcpy(next, info->non_offload_edges,
                   info->non_offload_count * sizeof(NonOffloadEdge));
        }
        info->non_offload_edges = next;
        info->non_offload_cap = new_cap;
    }
    info->non_offload_edges[info->non_offload_count].callee_idx = idx;
    info->non_offload_edges[info->non_offload_count].call_span = span;
    info->non_offload_count++;
}

static size_t find_fn_index(const CevProgram *prog, const CevFnDecl *fn) {
    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (prog->fns[i] == fn) return i;
    }
    return prog->fn_count;
}

static void color_add_callee(FnColorInfo *info, size_t idx, CevArena *arena, CevDiagList *diags) {
    if (info->callee_count == info->callee_cap) {
        size_t new_cap = info->callee_cap == 0u ? 8u : info->callee_cap * 2u;
        size_t *next = cev_arena_alloc(arena, new_cap * sizeof(size_t), sizeof(void *));
        if (next == NULL) {
            diags->oom = true;
            return;
        }
        if (info->callee_count > 0u) {
            memcpy(next, info->callees, info->callee_count * sizeof(size_t));
        }
        info->callees = next;
        info->callee_cap = new_cap;
    }
    info->callees[info->callee_count++] = idx;
}

typedef struct {
    CevProgram *prog;
    FnColorInfo *info;
    CevArena *arena;
    CevDiagList *diags;
} ColorWalkUser;

static CevAstWalkAction color_expr_pre(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    ColorWalkUser *cu = (ColorWalkUser *)user;
    if (cu->diags->oom) return CEV_WALK_STOP;

    /* Enum variant constructors do not count or traverse their callee field node. */
    const CevAstWalkFrame *parent = cev_ast_walk_parent(wctx, 0u);
    if (parent != NULL &&
        parent->kind == CEV_WALK_NODE_EXPR &&
        parent->as.expr->kind == EXPR_CALL &&
        parent->as.expr->as.call.is_enum_init &&
        parent->as.expr->as.call.callee == e) {
        return CEV_WALK_SKIP_CHILDREN;
    }

    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
    case EXPR_IDENT:
    case EXPR_BLOCK:
    case EXPR_AWAIT_SINGLE:
    case EXPR_TYPE_INFO:
    case EXPR_TYPE_ARG:
    case EXPR_EMIT_STRUCT:
    case EXPR_EMIT_ENUM:
    case EXPR_POSTFIX_EXPR_TYPE:
    case EXPR_POSTFIX_FIELD_BY_NAME:
        break;
    case EXPR_TYPE_OF:
        return CEV_WALK_SKIP_CHILDREN;
    case EXPR_POSTFIX_FIELD:
        cu->info->own_ops++;
        if (e->as.field.is_pkg_fn || e->as.field.is_pkg_global || e->as.field.is_enum_val) {
            return CEV_WALK_SKIP_CHILDREN;
        }
        break;
    case EXPR_BUILTIN_CALL:
        if (cev_str_eq_cstr(e->as.builtin.name, "@comptime")) {
            return CEV_WALK_SKIP_CHILDREN;
        }
        cu->info->own_ops++;
        if (cev_str_eq_cstr(e->as.builtin.name, "@yield") ||
            cev_str_eq_cstr(e->as.builtin.name, "@__sleep_ms") ||
            cev_str_eq_cstr(e->as.builtin.name, "@__io_submit") ||
            cev_str_eq_cstr(e->as.builtin.name, "@offload")) {
            cu->info->has_async_op = true;
            cu->info->has_non_spawn_async_op = true;
        }
        break;
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
    case EXPR_RECEIVE:
        cu->info->own_ops++;
        cu->info->has_async_op = true;
        cu->info->has_non_spawn_async_op = true;
        break;
    default:
        cu->info->own_ops++;
        break;
    }
    return CEV_WALK_CONTINUE;
}

static CevAstWalkAction color_expr_post(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    ColorWalkUser *cu = (ColorWalkUser *)user;
    if (cu->diags->oom) return CEV_WALK_STOP;

    if (e->kind == EXPR_CALL && !e->as.call.is_enum_init) {
        const CevAstWalkFrame *parent = cev_ast_walk_parent(wctx, 0u);
        if (parent != NULL &&
            parent->kind == CEV_WALK_NODE_STMT &&
            parent->as.stmt->kind == STMT_SPAWN &&
            parent->as.stmt->as.spawn_stmt.call == e) {
            return CEV_WALK_CONTINUE;
        }
        if (e->as.call.is_offloaded) {
            cu->info->has_async_op = true;
            cu->info->has_non_spawn_async_op = true;
        }
        if (e->as.call.callee->sema_type != NULL &&
            e->as.call.callee->sema_type->kind == STY_REENTRANT) {
            cu->info->has_async_op = true;
            cu->info->has_non_spawn_async_op = true;
        } else if (e->as.call.callee->sema_type != NULL &&
                   e->as.call.callee->sema_type->kind == STY_FN) {
            const CevFnDecl *callee = e->as.call.callee->sema_type->as.fn.decl;
            if (callee != NULL) {
                if (callee->is_extern) {
                    if (!callee->is_sync) {
                        cu->info->has_async_op = true;
                        cu->info->has_non_spawn_async_op = true;
                    }
                } else {
                    if (callee->is_reentrant) {
                        cu->info->has_async_op = true;
                        cu->info->has_non_spawn_async_op = true;
                    } else if (!callee->is_sync && !callee->is_inline) {
                        cu->info->has_non_spawn_async_op = true;
                    }
                    size_t cidx = find_fn_index(cu->prog, callee);
                    if (cidx < cu->prog->fn_count) {
                        color_add_callee(cu->info, cidx, cu->arena, cu->diags);
                        if (!e->as.call.is_offloaded) {
                            color_add_non_offload_edge(cu->info, cidx, e->span, cu->arena, cu->diags);
                        }
                    }
                }
            } else if (!e->as.call.callee->sema_type->as.fn.is_sync) {
                cu->info->has_async_op = true;
                cu->info->has_non_spawn_async_op = true;
            }
        }
    } else if (e->kind == EXPR_POSTFIX_UNWRAP && e->as.unary.resolved_handler != NULL) {
        const CevFnDecl *h = e->as.unary.resolved_handler;
        if (h->body != NULL) {
            size_t cidx = find_fn_index(cu->prog, h);
            if (cidx < cu->prog->fn_count) {
                color_add_callee(cu->info, cidx, cu->arena, cu->diags);
                color_add_non_offload_edge(cu->info, cidx, e->span, cu->arena, cu->diags);
            }
        }
    } else if (e->kind == EXPR_AWAIT_ALL || e->kind == EXPR_AWAIT_ANY) {
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            const CevExpr *c = e->as.await_group.calls[i];
            if (c != NULL && c->kind == EXPR_CALL &&
                c->as.call.callee != NULL &&
                c->as.call.callee->sema_type != NULL &&
                c->as.call.callee->sema_type->kind == STY_FN) {
                const CevFnDecl *callee = c->as.call.callee->sema_type->as.fn.decl;
                if (callee != NULL && !callee->is_extern && !callee->is_sync) {
                    size_t cidx = find_fn_index(cu->prog, callee);
                    if (cidx < cu->prog->fn_count) {
                        cu->prog->fns[cidx]->lower_as_frame = true;
                        color_add_async_root(cu->info, cidx, c->span, cu->arena, cu->diags);
                    }
                }
            }
        }
    }
    return cu->diags->oom ? CEV_WALK_STOP : CEV_WALK_CONTINUE;
}

static CevAstWalkAction color_stmt_pre(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    ColorWalkUser *cu = (ColorWalkUser *)user;
    if (cu->diags->oom) return CEV_WALK_STOP;
    if (st->kind != STMT_EXPR) {
        cu->info->own_ops++;
    }
    if (st->kind == STMT_SPAWN) {
        cu->info->has_async_op = true;
    } else if (st->kind == STMT_WHILE || st->kind == STMT_FOR) {
        cu->info->has_loop = true;
    }
    return CEV_WALK_CONTINUE;
}

static CevAstWalkAction color_stmt_post(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    ColorWalkUser *cu = (ColorWalkUser *)user;
    if (cu->diags->oom) return CEV_WALK_STOP;
    if (st->kind == STMT_SPAWN &&
        st->as.spawn_stmt.call != NULL &&
        st->as.spawn_stmt.call->as.call.callee != NULL &&
        st->as.spawn_stmt.call->as.call.callee->sema_type != NULL &&
        st->as.spawn_stmt.call->as.call.callee->sema_type->kind == STY_FN) {
        const CevFnDecl *callee = st->as.spawn_stmt.call->as.call.callee->sema_type->as.fn.decl;
        if (callee != NULL && !callee->is_extern && !callee->is_sync) {
            size_t cidx = find_fn_index(cu->prog, callee);
            if (cidx < cu->prog->fn_count) {
                cu->prog->fns[cidx]->lower_as_frame = true;
                color_add_async_root(cu->info, cidx, st->as.spawn_stmt.call->span, cu->arena, cu->diags);
            }
        }
    }
    return cu->diags->oom ? CEV_WALK_STOP : CEV_WALK_CONTINUE;
}

static void color_walk_fn_body(CevProgram *prog,
                               FnColorInfo *info,
                               CevExpr *body,
                               CevArena *arena,
                               CevDiagList *diags) {
    if (body == NULL) return;
    CevAstWalkCtx wctx;
    cev_ast_walk_ctx_init(&wctx, &arena->allocator);
    CevAstWalkCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_expr_pre = color_expr_pre;
    cb.on_expr_post = color_expr_post;
    cb.on_stmt_pre = color_stmt_pre;
    cb.on_stmt_post = color_stmt_post;
    ColorWalkUser cu;
    cu.prog = prog;
    cu.info = info;
    cu.arena = arena;
    cu.diags = diags;
    if (!cev_ast_walk_expr(&wctx, body, &cb, &cu)) {
        diags->oom = true;
    }
    cev_ast_walk_ctx_free(&wctx);
}

static bool color_detect_cycle(const CevProgram *prog,
                               const FnColorInfo *infos,
                               uint8_t *state,
                               size_t idx) {
    const CevFnDecl *fn = prog->fns[idx];
    if (fn->is_sync || fn->lower_as_frame) {
        return false;
    }
    if (state[idx] == 1u) {
        return true;
    }
    if (state[idx] == 2u) {
        return false;
    }
    state[idx] = 1u;
    bool in_cycle = false;
    for (size_t i = 0u; i < infos[idx].callee_count; i++) {
        size_t c = infos[idx].callees[i];
        if (color_detect_cycle(prog, infos, state, c)) {
            in_cycle = true;
        }
    }
    state[idx] = 2u;
    if (in_cycle) {
        prog->fns[idx]->lower_as_frame = true;
    }
    return in_cycle;
}

static size_t color_compute_cost(const CevProgram *prog,
                                 const FnColorInfo *infos,
                                 size_t *memo,
                                 uint8_t *vis,
                                 size_t idx) {
    const CevFnDecl *fn = prog->fns[idx];
    if (fn->is_sync) return 1u;
    if (fn->lower_as_frame) return (size_t)CEV_COLOR_COST_LIMIT + 1u;
    if (vis[idx] == 2u) return memo[idx];
    if (vis[idx] == 1u) return (size_t)CEV_COLOR_COST_LIMIT + 1u;

    vis[idx] = 1u;
    size_t cost = infos[idx].own_ops;
    for (size_t i = 0u; i < infos[idx].callee_count; i++) {
        size_t c = infos[idx].callees[i];
        size_t sub = color_compute_cost(prog, infos, memo, vis, c);
        if (cost > (size_t)CEV_COLOR_COST_LIMIT || sub > (size_t)CEV_COLOR_COST_LIMIT - cost) {
            cost = (size_t)CEV_COLOR_COST_LIMIT + 1u;
            break;
        }
        cost += sub;
    }
    vis[idx] = 2u;
    memo[idx] = cost;
    return cost;
}

static bool inline_detect_cycle(const CevProgram *prog,
                                const FnColorInfo *infos,
                                uint8_t *state,
                                size_t idx) {
    const CevFnDecl *fn = prog->fns[idx];
    if (!fn->is_inline) {
        return false;
    }
    if (state[idx] == 1u) {
        return true;
    }
    if (state[idx] == 2u) {
        return false;
    }
    state[idx] = 1u;
    bool in_cycle = false;
    for (size_t i = 0u; i < infos[idx].callee_count; i++) {
        size_t c = infos[idx].callees[i];
        if (prog->fns[c]->is_inline && inline_detect_cycle(prog, infos, state, c)) {
            in_cycle = true;
        }
    }
    state[idx] = 2u;
    return in_cycle;
}

void cev_sema_run_coloring_pass(CevProgram *prog, CevArena *arena, CevDiagList *diags) {
    if (prog->fn_count == 0u) return;

    FnColorInfo *infos = cev_arena_alloc(arena, prog->fn_count * sizeof(FnColorInfo), sizeof(void *));
    uint8_t *state = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
    size_t *memo = cev_arena_alloc(arena, prog->fn_count * sizeof(size_t), sizeof(void *));
    if (infos == NULL || state == NULL || memo == NULL) {
        diags->oom = true;
        return;
    }
    memset(infos, 0, prog->fn_count * sizeof(FnColorInfo));

    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (fn->is_comptime || fn->is_poly_template) {
            fn->lower_as_frame = false;
            continue;
        }
        if (fn->is_extern && fn->body == NULL) {
            fn->lower_as_frame = false;
            continue;
        }
        if (fn->is_sync) {
            fn->lower_as_frame = false;
            if (fn->body != NULL) {
                color_walk_fn_body(prog, &infos[i], fn->body, arena, diags);
                if (diags->oom) return;
            }
            continue;
        }
        if (cev_str_eq_cstr(fn->name, "main")) {
            fn->lower_as_frame = true;
            if (fn->requires_offload) {
                cev_diag_errorf(diags, fn->span,
                                "entry function 'main' cannot require '@offload' mode");
                return;
            }
            if (fn->is_reentrant) {
                fn->lower_as_frame = true;
                infos[i].has_async_op = true;
                infos[i].has_non_spawn_async_op = true;
            }
            color_walk_fn_body(prog, &infos[i], fn->body, arena, diags);
            if (diags->oom) return;
            continue;
        }
        if (fn->is_reentrant) {
            fn->lower_as_frame = true;
            infos[i].has_async_op = true;
            infos[i].has_non_spawn_async_op = true;
        }
        color_walk_fn_body(prog, &infos[i], fn->body, arena, diags);
        if (diags->oom) return;
        if (infos[i].has_loop || infos[i].has_async_op ||
            infos[i].own_ops > (size_t)CEV_COLOR_COST_LIMIT) {
            fn->lower_as_frame = true;
        }
    }

    /* Inline fn recursion check (pure inline->inline cycles cannot terminate expansion). */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (!fn->is_inline) continue;
        memset(state, 0, prog->fn_count * sizeof(uint8_t));
        if (inline_detect_cycle(prog, infos, state, i)) {
            cev_diag_errorf(diags, fn->span,
                            "recursive 'inline fn' '%.*s' is not allowed",
                            (int)fn->name.len, fn->name.ptr);
        }
    }
    if (diags->error_count != 0u) {
        return;
    }

    /* Transitive async-effect propagation for adaptive 'inline fn'. */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (fn->is_inline && infos[i].has_non_spawn_async_op) {
            fn->inline_is_async = true;
        }
    }
    {
        bool inline_changed = true;
        while (inline_changed) {
            inline_changed = false;
            for (size_t i = 0u; i < prog->fn_count; i++) {
                CevFnDecl *fn = prog->fns[i];
                if (!fn->is_inline || fn->inline_is_async) continue;
                for (size_t k = 0u; k < infos[i].callee_count; k++) {
                    const CevFnDecl *callee = prog->fns[infos[i].callees[k]];
                    if (callee->is_inline && callee->inline_is_async) {
                        fn->inline_is_async = true;
                        inline_changed = true;
                        break;
                    }
                }
            }
        }
    }

    /* Reject sync fn / handler calling an inline fn with transitive async effects. */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (!fn->is_sync) continue;
        const FnColorInfo *fi = &infos[i];
        for (size_t e_i = 0u; e_i < fi->non_offload_count; e_i++) {
            const CevFnDecl *target = prog->fns[fi->non_offload_edges[e_i].callee_idx];
            if (target->is_inline && target->inline_is_async) {
                if (fn->is_handler) {
                    cev_diag_errorf_note(
                        diags,
                        fi->non_offload_edges[e_i].call_span,
                        target->span,
                        "async 'inline fn' declared here",
                        "cannot call async 'inline fn' '%.*s' from error handler",
                        (int)target->name.len, target->name.ptr);
                } else {
                    cev_diag_errorf_note(
                        diags,
                        fi->non_offload_edges[e_i].call_span,
                        target->span,
                        "async 'inline fn' declared here",
                        "cannot call async 'inline fn' '%.*s' from 'sync fn' '%.*s'",
                        (int)target->name.len, target->name.ptr,
                        (int)fn->name.len, fn->name.ptr);
                }
            }
        }
    }
    if (diags->error_count != 0u) {
        return;
    }

    /*
     * Static verification: reject direct non-offloaded call chains to @mode_require(offload)
     * from all non-offloaded roots:
     *   1) main (when present),
     *   2) all spawn / await.all / await.any target functions (which always execute on
     *      regular async workers even when launched from inside an @offload block),
     *   3) in library units without main, all non-extern, non-sync, non-requires_offload fns.
     */
    if (prog->fn_count > 0u) {
        size_t main_idx = prog->fn_count;
        for (size_t i = 0u; i < prog->fn_count; i++) {
            if (cev_str_eq_cstr(prog->fns[i]->name, "main")) {
                main_idx = i;
                break;
            }
        }
        uint8_t *visited = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
        uint8_t *reported = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
        size_t *queue = cev_arena_alloc(arena, prog->fn_count * sizeof(size_t), sizeof(void *));
        if (visited == NULL || reported == NULL || queue == NULL) {
            diags->oom = true;
            return;
        }
        memset(visited, 0, prog->fn_count * sizeof(uint8_t));
        memset(reported, 0, prog->fn_count * sizeof(uint8_t));
        size_t qh = 0u, qt = 0u;
        if (main_idx < prog->fn_count) {
            visited[main_idx] = 1u;
            queue[qt++] = main_idx;
        } else {
            for (size_t i = 0u; i < prog->fn_count; i++) {
                const CevFnDecl *fn = prog->fns[i];
                if (!fn->is_extern && !fn->is_sync && !fn->is_inline &&
                    !fn->is_inline_thunk && !fn->requires_offload) {
                    visited[i] = 1u;
                    queue[qt++] = i;
                }
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1) {
                for (size_t i = 0u; i < prog->fn_count; i++) {
                    const FnColorInfo *fi = &infos[i];
                    for (size_t r_i = 0u; r_i < fi->async_root_count; r_i++) {
                        size_t r = fi->async_roots[r_i].callee_idx;
                        CevFnDecl *target = prog->fns[r];
                        if (target->requires_offload) {
                            if (!reported[r]) {
                                reported[r] = 1u;
                                cev_diag_errorf_note(
                                    diags,
                                    fi->async_roots[r_i].call_span,
                                    target->span,
                                    "function declares '@mode_require(offload)' here",
                                    "function '%.*s' requires '@offload' mode; cannot launch directly on async worker",
                                    (int)target->name.len, target->name.ptr);
                            }
                            continue;
                        }
                        if (!visited[r]) {
                            visited[r] = 1u;
                            queue[qt++] = r;
                        }
                    }
                }
            }
            while (qh < qt) {
                size_t u = queue[qh++];
                const FnColorInfo *ui = &infos[u];
                for (size_t e_i = 0u; e_i < ui->non_offload_count; e_i++) {
                    size_t v = ui->non_offload_edges[e_i].callee_idx;
                    CevFnDecl *target = prog->fns[v];
                    if (target->requires_offload) {
                        reported[v] = 1u;
                        cev_diag_errorf_note(
                            diags,
                            ui->non_offload_edges[e_i].call_span,
                            target->span,
                            "function declares '@mode_require(offload)' here",
                            "function '%.*s' requires '@offload' mode; wrap call in '@offload(...)'",
                            (int)target->name.len, target->name.ptr);
                        continue;
                    }
                    if (!visited[v]) {
                        visited[v] = 1u;
                        queue[qt++] = v;
                    }
                }
            }
        }
    }

    /* Detect recursion cycles among unmarked functions (mark all participants as frame). */
    for (size_t start = 0u; start < prog->fn_count; start++) {
        CevFnDecl *fn = prog->fns[start];
        if (fn->is_sync || fn->lower_as_frame) continue;
        memset(state, 0, prog->fn_count * sizeof(uint8_t));
        (void)color_detect_cycle(prog, infos, state, start);
    }

    /* Fixpoint upward propagation of frame requirement and static transitive cost > K. */
    bool changed = true;
    while (changed) {
        changed = false;
        memset(state, 0, prog->fn_count * sizeof(uint8_t));
        memset(memo, 0, prog->fn_count * sizeof(size_t));
        for (size_t i = 0u; i < prog->fn_count; i++) {
            CevFnDecl *fn = prog->fns[i];
            if (fn->is_sync || fn->lower_as_frame) continue;
            for (size_t k = 0u; k < infos[i].callee_count; k++) {
                size_t c = infos[i].callees[k];
                if (prog->fns[c]->lower_as_frame) {
                    fn->lower_as_frame = true;
                    changed = true;
                    break;
                }
            }
            if (fn->lower_as_frame) continue;
            size_t cost = color_compute_cost(prog, infos, memo, state, i);
            if (cost > (size_t)CEV_COLOR_COST_LIMIT) {
                fn->lower_as_frame = true;
                changed = true;
            }
        }
    }
}

/* =========================================================================
 * Pass 3b: Static sync-spawn purity propagation (Scheme A)
 * ========================================================================= */

typedef struct {
    bool has_direct_spawn;
    CevSpan direct_spawn_span;
    size_t *callees;
    CevSpan *call_spans;
    size_t callee_count;
    size_t callee_cap;
} SyncSpawnInfo;

static void sync_spawn_add_callee(SyncSpawnInfo *info,
                                  size_t idx,
                                  CevSpan call_span,
                                  CevArena *arena,
                                  CevDiagList *diags) {
    if (info->callee_count == info->callee_cap) {
        size_t new_cap = info->callee_cap == 0u ? 8u : info->callee_cap * 2u;
        size_t *next_idx = cev_arena_alloc(arena, new_cap * sizeof(size_t), sizeof(void *));
        CevSpan *next_sp = cev_arena_alloc(arena, new_cap * sizeof(CevSpan), sizeof(void *));
        if (next_idx == NULL || next_sp == NULL) {
            diags->oom = true;
            return;
        }
        if (info->callee_count > 0u) {
            memcpy(next_idx, info->callees, info->callee_count * sizeof(size_t));
            memcpy(next_sp, info->call_spans, info->callee_count * sizeof(CevSpan));
        }
        info->callees = next_idx;
        info->call_spans = next_sp;
        info->callee_cap = new_cap;
    }
    info->callees[info->callee_count] = idx;
    info->call_spans[info->callee_count] = call_span;
    info->callee_count++;
}

typedef struct {
    const CevProgram *prog;
    SyncSpawnInfo *info;
    CevArena *arena;
    CevDiagList *diags;
} SyncSpawnWalkUser;

static CevAstWalkAction sync_spawn_expr_pre(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    (void)wctx;
    SyncSpawnWalkUser *su = (SyncSpawnWalkUser *)user;
    if (su->diags->oom) return CEV_WALK_STOP;
    if (e->kind == EXPR_TYPE_OF ||
        (e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@comptime"))) {
        return CEV_WALK_SKIP_CHILDREN;
    }
    if (e->kind == EXPR_POSTFIX_FIELD &&
        (e->as.field.is_pkg_fn || e->as.field.is_pkg_global || e->as.field.is_enum_val)) {
        return CEV_WALK_SKIP_CHILDREN;
    }
    return CEV_WALK_CONTINUE;
}

static CevAstWalkAction sync_spawn_expr_post(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    (void)wctx;
    SyncSpawnWalkUser *su = (SyncSpawnWalkUser *)user;
    if (su->diags->oom) return CEV_WALK_STOP;
    if (e->kind == EXPR_CALL && !e->as.call.is_enum_init &&
        e->as.call.callee->sema_type != NULL &&
        e->as.call.callee->sema_type->kind == STY_FN) {
        const CevFnDecl *callee = e->as.call.callee->sema_type->as.fn.decl;
        if (callee != NULL && (callee->is_sync || callee->is_inline) && callee->body != NULL) {
            size_t cidx = find_fn_index(su->prog, callee);
            if (cidx < su->prog->fn_count) {
                sync_spawn_add_callee(su->info, cidx, e->span, su->arena, su->diags);
            }
        }
    }
    if (e->kind == EXPR_POSTFIX_UNWRAP && e->as.unary.resolved_handler != NULL) {
        const CevFnDecl *h = e->as.unary.resolved_handler;
        if (h->body != NULL) {
            size_t cidx = find_fn_index(su->prog, h);
            if (cidx < su->prog->fn_count) {
                sync_spawn_add_callee(su->info, cidx, e->span, su->arena, su->diags);
            }
        }
    }
    return su->diags->oom ? CEV_WALK_STOP : CEV_WALK_CONTINUE;
}

static CevAstWalkAction sync_spawn_stmt_pre(const CevAstWalkCtx *wctx, CevStmt *st, void *user) {
    (void)wctx;
    SyncSpawnWalkUser *su = (SyncSpawnWalkUser *)user;
    if (su->diags->oom) return CEV_WALK_STOP;
    if (st->kind == STMT_SPAWN && !su->info->has_direct_spawn) {
        su->info->has_direct_spawn = true;
        su->info->direct_spawn_span = st->span;
    }
    return CEV_WALK_CONTINUE;
}

void cev_sema_run_sync_spawn_purity_pass(const CevProgram *prog,
                                         CevArena *arena,
                                         CevDiagList *diags) {
    if (prog->fn_count == 0u) return;

    SyncSpawnInfo *infos = cev_arena_alloc(arena, prog->fn_count * sizeof(SyncSpawnInfo), sizeof(void *));
    bool *uses_spawn = cev_arena_alloc(arena, prog->fn_count * sizeof(bool), 1u);
    bool *is_direct = cev_arena_alloc(arena, prog->fn_count * sizeof(bool), 1u);
    CevSpan *origin_span = cev_arena_alloc(arena, prog->fn_count * sizeof(CevSpan), sizeof(void *));
    CevSpan *entry_call_span = cev_arena_alloc(arena, prog->fn_count * sizeof(CevSpan), sizeof(void *));
    if (infos == NULL || uses_spawn == NULL || is_direct == NULL ||
        origin_span == NULL || entry_call_span == NULL) {
        diags->oom = true;
        return;
    }
    memset(infos, 0, prog->fn_count * sizeof(SyncSpawnInfo));
    memset(uses_spawn, 0, prog->fn_count * sizeof(bool));
    memset(is_direct, 0, prog->fn_count * sizeof(bool));

    CevAstWalkCtx wctx;
    cev_ast_walk_ctx_init(&wctx, &arena->allocator);
    CevAstWalkCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_expr_pre = sync_spawn_expr_pre;
    cb.on_expr_post = sync_spawn_expr_post;
    cb.on_stmt_pre = sync_spawn_stmt_pre;

    bool any_spawn = false;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if ((!fn->is_sync && !fn->is_inline) || fn->body == NULL) {
            continue;
        }
        SyncSpawnWalkUser su;
        su.prog = prog;
        su.info = &infos[i];
        su.arena = arena;
        su.diags = diags;
        wctx.stopped = false;
        if (!cev_ast_walk_expr(&wctx, fn->body, &cb, &su)) {
            diags->oom = true;
            cev_ast_walk_ctx_free(&wctx);
            return;
        }
        if (diags->oom) {
            cev_ast_walk_ctx_free(&wctx);
            return;
        }
        if (infos[i].has_direct_spawn) {
            uses_spawn[i] = true;
            is_direct[i] = true;
            origin_span[i] = infos[i].direct_spawn_span;
            any_spawn = true;
        }
    }
    cev_ast_walk_ctx_free(&wctx);

    if (!any_spawn) return;

    /* Fixed-point transitive propagation across direct sync-to-sync call edges */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0u; i < prog->fn_count; i++) {
            if (uses_spawn[i]) continue;
            const SyncSpawnInfo *fi = &infos[i];
            for (size_t e_i = 0u; e_i < fi->callee_count; e_i++) {
                size_t cidx = fi->callees[e_i];
                if (uses_spawn[cidx]) {
                    uses_spawn[i] = true;
                    is_direct[i] = false;
                    origin_span[i] = origin_span[cidx];
                    entry_call_span[i] = fi->call_spans[e_i];
                    changed = true;
                    break;
                }
            }
        }
    }

    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (!uses_spawn[i]) continue;
        const CevFnDecl *fn = prog->fns[i];
        if (fn->is_extern && fn->body != NULL) {
            if (is_direct[i]) {
                cev_diag_errorf_note(
                    diags,
                    origin_span[i],
                    fn->span,
                    "exported 'extern sync fn' declared here",
                    "exported 'extern sync fn' '%.*s' cannot use 'spawn' (C callbacks may run outside Cev runtime worker threads)",
                    (int)fn->name.len, fn->name.ptr);
            } else {
                cev_diag_errorf_note(
                    diags,
                    entry_call_span[i],
                    origin_span[i],
                    "'spawn' occurs here",
                    "exported 'extern sync fn' '%.*s' cannot transitively call 'spawn' (C callbacks may run outside Cev runtime worker threads)",
                    (int)fn->name.len, fn->name.ptr);
            }
        } else if (fn->is_handler) {
            if (!is_direct[i]) {
                cev_diag_errorf_note(
                    diags,
                    entry_call_span[i],
                    origin_span[i],
                    "'spawn' occurs here",
                    "error handler cannot transitively call 'spawn'");
            }
        } else if (fn->pkg_id == 0u && cev_str_eq_cstr(fn->name, "on_exit")) {
            /* Direct spawn in on_exit is already rejected during Pass 2 */
            if (!is_direct[i]) {
                cev_diag_errorf_note(
                    diags,
                    entry_call_span[i],
                    origin_span[i],
                    "'spawn' occurs here",
                    "lifecycle hook 'on_exit' cannot transitively call 'spawn'");
            }
        }
    }
}

/* =========================================================================
 * Pass 3c: Generic function-reference collector & reachability DCE
 * ========================================================================= */

typedef struct {
    size_t fn_count;
    uint8_t *visited;
    size_t *queue;
    size_t *q_tail;
} FnRefCollector;

static void ref_collector_add(FnRefCollector *rc, const CevFnDecl *fn) {
    if (fn == NULL) return;
    size_t idx = fn->fn_index;
    if (idx >= rc->fn_count) return;
    if (!rc->visited[idx]) {
        rc->visited[idx] = 1u;
        rc->queue[(*rc->q_tail)++] = idx;
    }
}

static CevAstWalkAction fn_ref_expr_pre(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    (void)wctx;
    FnRefCollector *rc = (FnRefCollector *)user;
    if (e->kind == EXPR_TYPE_OF ||
        (e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@comptime"))) {
        return CEV_WALK_SKIP_CHILDREN;
    }
    if (e->sema_type != NULL &&
        e->sema_type->kind == STY_FN &&
        e->sema_type->as.fn.decl != NULL) {
        ref_collector_add(rc, e->sema_type->as.fn.decl);
    }
    if (e->kind == EXPR_POSTFIX_FIELD &&
        e->as.field.is_pkg_fn &&
        e->as.field.fn_decl != NULL) {
        ref_collector_add(rc, e->as.field.fn_decl);
    }
    if (e->kind == EXPR_POSTFIX_UNWRAP &&
        e->as.unary.resolved_handler != NULL) {
        ref_collector_add(rc, e->as.unary.resolved_handler);
    }
    return CEV_WALK_CONTINUE;
}

void cev_sema_run_reachability_pass(CevProgram *prog,
                                    CevArena *arena,
                                    CevDiagList *diags,
                                    bool whole_program_exe) {
    if (prog->fn_count == 0u) return;

    uint8_t *visited = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
    size_t *queue = cev_arena_alloc(arena, prog->fn_count * sizeof(size_t), sizeof(void *));
    if (visited == NULL || queue == NULL) {
        diags->oom = true;
        return;
    }
    memset(visited, 0, prog->fn_count * sizeof(uint8_t));

    bool has_main = false;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        fn->fn_index = i;
        if (fn->pkg_id == 0u && cev_str_eq_cstr(fn->name, "main")) {
            has_main = true;
        }
    }
    bool prune_pub = whole_program_exe && has_main;

    size_t q_head = 0u;
    size_t q_tail = 0u;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        bool is_root = false;
        if (fn->is_comptime || fn->is_poly_template) {
            continue;
        }
        if (fn->pkg_id == 0u &&
            (cev_str_eq_cstr(fn->name, "main") || cev_str_eq_cstr(fn->name, "on_exit"))) {
            is_root = true;
        } else if (fn->body != NULL &&
                   (cev_str_eq_cstr(fn->name, "init") || cev_str_eq_cstr(fn->name, "fini"))) {
            is_root = true;
        } else if (fn->is_extern && fn->body != NULL) {
            is_root = true;
        } else if (!prune_pub && fn->is_pub && fn->body != NULL) {
            is_root = true;
        }
        if (is_root && !visited[i]) {
            visited[i] = 1u;
            queue[q_tail++] = i;
        }
    }

    CevAstWalkCtx wctx;
    cev_ast_walk_ctx_init(&wctx, &arena->allocator);
    CevAstWalkCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_expr_pre = fn_ref_expr_pre;

    /* Seed functions referenced from global variable/constant initializers, then BFS. */
    FnRefCollector rc;
    rc.fn_count = prog->fn_count;
    rc.visited = visited;
    rc.queue = queue;
    rc.q_tail = &q_tail;
    for (size_t g = 0u; g < prog->global_count; g++) {
        if (prog->globals[g]->init != NULL) {
            wctx.stopped = false;
            if (!cev_ast_walk_expr(&wctx, prog->globals[g]->init, &cb, &rc)) {
                diags->oom = true;
                cev_ast_walk_ctx_free(&wctx);
                return;
            }
        }
    }

    while (q_head < q_tail) {
        size_t cur = queue[q_head++];
        const CevFnDecl *fn = prog->fns[cur];
        if (fn->body == NULL) continue;
        wctx.stopped = false;
        if (!cev_ast_walk_expr(&wctx, fn->body, &cb, &rc)) {
            diags->oom = true;
            cev_ast_walk_ctx_free(&wctx);
            return;
        }
    }
    cev_ast_walk_ctx_free(&wctx);

    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        fn->is_reachable = (visited[i] != 0u);
        if (fn->body != NULL && !fn->is_reachable && !fn->used_in_comptime &&
            !fn->is_comptime && !fn->is_poly_template && !fn->is_inline_thunk &&
            fn->pkg_id == 0u && !fn->is_pub && !fn->is_extern) {
            if (fn->name.len == 0u || fn->name.ptr[0] != '_') {
                cev_diag_warningf(diags, fn->span,
                                  "unused private function '%.*s' (prefix with '_' to ignore)",
                                  (int)fn->name.len, fn->name.ptr);
            }
        }
    }
}
