#ifndef CEV_AST_WALK_H
#define CEV_AST_WALK_H

#include "ast.h"

/*
 * Shared read-only AST traversal skeleton with a built-in ancestor stack.
 *
 * Consumers supply pre/post callbacks for expressions and statements and may
 * inspect the current traversal path via `CevAstWalkCtx` (depth, parent
 * frames, defer/loop nesting) without maintaining their own shadow stacks.
 *
 * Both `CevExprKind` and `CevStmtKind` switches in `ast_walk.c` are exhaustive
 * (no `default:` label), so adding a new AST node triggers `-Wswitch -Werror`.
 */

typedef enum {
    CEV_WALK_CONTINUE = 0,
    CEV_WALK_SKIP_CHILDREN,
    CEV_WALK_STOP
} CevAstWalkAction;

typedef enum {
    CEV_WALK_NODE_EXPR = 0,
    CEV_WALK_NODE_STMT
} CevAstWalkNodeKind;

typedef struct {
    CevAstWalkNodeKind kind;
    union {
        const CevExpr *expr;
        const CevStmt *stmt;
    } as;
} CevAstWalkFrame;

typedef struct {
    const CevAllocator *alloc;
    CevAstWalkFrame *stack;
    size_t depth;
    size_t cap;
    size_t defer_depth;
    size_t loop_depth;
    bool stopped;
    bool oom;
    CevAstWalkFrame inline_stack[64];
} CevAstWalkCtx;

typedef struct {
    CevAstWalkAction (*on_expr_pre)(const CevAstWalkCtx *ctx, CevExpr *e, void *user);
    CevAstWalkAction (*on_expr_post)(const CevAstWalkCtx *ctx, CevExpr *e, void *user);
    CevAstWalkAction (*on_stmt_pre)(const CevAstWalkCtx *ctx, CevStmt *st, void *user);
    CevAstWalkAction (*on_stmt_post)(const CevAstWalkCtx *ctx, CevStmt *st, void *user);
} CevAstWalkCallbacks;

void cev_ast_walk_ctx_init(CevAstWalkCtx *ctx, const CevAllocator *alloc);
void cev_ast_walk_ctx_free(CevAstWalkCtx *ctx);

/*
 * Query an ancestor of the currently visited node.
 * `up == 0` returns the immediate parent of the current node, `up == 1` its
 * grandparent, etc. Returns NULL if `up` exceeds the current ancestor depth.
 */
const CevAstWalkFrame *cev_ast_walk_parent(const CevAstWalkCtx *ctx, size_t up);

/*
 * Walk an expression or statement subtree. Returns false on OOM (sets
 * `ctx->oom = true`), true otherwise (check `ctx->stopped` for early stop).
 */
bool cev_ast_walk_expr(CevAstWalkCtx *ctx,
                       CevExpr *e,
                       const CevAstWalkCallbacks *cb,
                       void *user);

bool cev_ast_walk_stmt(CevAstWalkCtx *ctx,
                       CevStmt *st,
                       const CevAstWalkCallbacks *cb,
                       void *user);

#endif /* CEV_AST_WALK_H */
