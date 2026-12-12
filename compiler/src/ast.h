#ifndef CEV_AST_H
#define CEV_AST_H

#include "arena.h"
#include "diag.h"
#include "lexer.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef struct CevType CevType;
typedef struct CevExpr CevExpr;
typedef struct CevStmt CevStmt;

typedef enum {
    TY_NAMED = 0,
    TY_PTR,
    TY_ARRAY,
    TY_CONST
} CevTypeKind;

struct CevType {
    CevTypeKind kind;
    CevSpan span;
    union {
        struct {
            CevStr name;
        } named;
        struct {
            CevType *inner;
        } ptr;
        struct {
            CevExpr *len_expr; /* NULL means dynamic/unsized [] */
            CevType *elem;
        } array;
        struct {
            CevType *inner;
        } const_qual;
    } as;
};

typedef enum {
    EXPR_INT = 0,
    EXPR_FLOAT,
    EXPR_STR,
    EXPR_BOOL,
    EXPR_IDENT,
    EXPR_POSTFIX_DEREF,  /* expr.* */
    EXPR_POSTFIX_ADDR,   /* expr.& */
    EXPR_POSTFIX_UNWRAP, /* expr! */
    EXPR_POSTFIX_INDEX,  /* expr[index] */
    EXPR_POSTFIX_FIELD,  /* expr.field */
    EXPR_POSTFIX_CAST,   /* expr.@cast(type) */
    EXPR_POSTFIX_SIZE,   /* expr.@size */
    EXPR_CALL,           /* callee(args...) */
    EXPR_BUILTIN_CALL,   /* @name(args...) */
    EXPR_BINARY,         /* lhs op rhs */
    EXPR_IF,             /* if (cond) then_expr [else else_expr] */
    EXPR_BLOCK           /* { stmts... } */
} CevExprKind;

struct CevExpr {
    CevExprKind kind;
    CevSpan span;
    union {
        struct {
            CevStr text;
            bool is_neg;
        } num_lit;
        struct {
            CevStr text;
        } str_lit;
        struct {
            bool value;
        } bool_lit;
        struct {
            CevStr name;
        } ident;
        struct {
            CevExpr *target;
        } unary;
        struct {
            CevExpr *target;
            CevExpr *index;
        } index;
        struct {
            CevExpr *target;
            CevStr field;
        } field;
        struct {
            CevExpr *target;
            CevType *type;
        } cast;
        struct {
            CevExpr *callee;
            CevExpr **args;
            size_t arg_count;
        } call;
        struct {
            CevStr name; /* includes leading '@' */
            CevExpr **args;
            size_t arg_count;
        } builtin;
        struct {
            CevTokenKind op;
            CevExpr *lhs;
            CevExpr *rhs;
        } binary;
        struct {
            CevExpr *cond;
            CevExpr *then_branch;
            CevExpr *else_branch; /* optional, may be NULL */
        } if_expr;
        struct {
            CevStmt **stmts;
            size_t stmt_count;
        } block;
    } as;
};

typedef enum {
    STMT_VAR = 0,
    STMT_ASSIGN,
    STMT_RETURN,
    STMT_DEFER,
    STMT_WHILE,
    STMT_EXPR
} CevStmtKind;

struct CevStmt {
    CevStmtKind kind;
    CevSpan span;
    union {
        struct {
            bool is_const;
            CevStr name;
            CevType *type; /* optional, may be NULL */
            CevExpr *init; /* optional, may be NULL */
        } var_decl;
        struct {
            CevExpr *lhs;
            CevExpr *rhs;
        } assign;
        struct {
            CevExpr *value; /* optional, may be NULL */
        } ret;
        struct {
            CevStmt *stmt;
        } defer_stmt;
        struct {
            CevExpr *cond;
            CevExpr *body; /* EXPR_BLOCK */
        } while_stmt;
        struct {
            CevExpr *expr;
        } expr_stmt;
    } as;
};

typedef struct {
    CevStr name;
    CevType *type;
    CevSpan span;
} CevParam;

typedef struct {
    CevStr name;
    CevParam *params;
    size_t param_count;
    CevType *return_type; /* NULL means void */
    CevExpr *body;        /* EXPR_BLOCK */
    CevSpan span;
} CevFnDecl;

typedef struct {
    CevFnDecl **fns;
    size_t fn_count;
} CevProgram;

void cev_ast_dump(const CevProgram *prog, FILE *out);

#endif /* CEV_AST_H */
