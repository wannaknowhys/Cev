#include "ast.h"

static void indent(FILE *out, int depth) {
    for (int i = 0; i < depth; i++) {
        fputs("  ", out);
    }
}

static void dump_str(FILE *out, CevStr s) {
    fwrite(s.ptr, 1u, s.len, out);
}

static void dump_expr(const CevExpr *e, FILE *out, int depth);
static void dump_stmt(const CevStmt *s, FILE *out, int depth);

static void dump_type(const CevType *t, FILE *out) {
    if (t == NULL) {
        fputs("void", out);
        return;
    }
    switch (t->kind) {
    case TY_NAMED:
        dump_str(out, t->as.named.name);
        break;
    case TY_PTR:
        fputs(".*", out);
        if (t->as.ptr.inner != NULL) {
            fputc(' ', out);
            dump_type(t->as.ptr.inner, out);
        }
        break;
    case TY_ARRAY:
        fputc('[', out);
        if (t->as.array.len_expr != NULL) {
            if (t->as.array.len_expr->kind == EXPR_INT) {
                dump_str(out, t->as.array.len_expr->as.num_lit.text);
            } else if (t->as.array.len_expr->kind == EXPR_IDENT) {
                dump_str(out, t->as.array.len_expr->as.ident.name);
            } else {
                fputs("<expr>", out);
            }
        }
        fputc(']', out);
        if (t->as.array.elem != NULL) {
            fputc(' ', out);
            dump_type(t->as.array.elem, out);
        }
        break;
    case TY_CONST:
        fputs("const ", out);
        dump_type(t->as.const_qual.inner, out);
        break;
    }
}

static void dump_stmt(const CevStmt *s, FILE *out, int depth) {
    if (s == NULL) {
        return;
    }
    indent(out, depth);
    switch (s->kind) {
    case STMT_VAR:
        fprintf(out, "(%s ", s->as.var_decl.is_const ? "const" : "var");
        dump_str(out, s->as.var_decl.name);
        if (s->as.var_decl.type != NULL) {
            fputs(" : ", out);
            dump_type(s->as.var_decl.type, out);
        }
        if (s->as.var_decl.init != NULL) {
            fputs("\n", out);
            dump_expr(s->as.var_decl.init, out, depth + 1);
            fputc('\n', out);
            indent(out, depth);
        }
        fputs(")\n", out);
        break;
    case STMT_ASSIGN:
        fputs("(assign\n", out);
        dump_expr(s->as.assign.lhs, out, depth + 1);
        fputc('\n', out);
        dump_expr(s->as.assign.rhs, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case STMT_RETURN:
        if (s->as.ret.value == NULL) {
            fputs("(return)\n", out);
        } else {
            fputs("(return\n", out);
            dump_expr(s->as.ret.value, out, depth + 1);
            fputc('\n', out);
            indent(out, depth);
            fputs(")\n", out);
        }
        break;
    case STMT_DEFER:
        fputs("(defer\n", out);
        dump_stmt(s->as.defer_stmt.stmt, out, depth + 1);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case STMT_WHILE:
        fputs("(while\n", out);
        dump_expr(s->as.while_stmt.cond, out, depth + 1);
        fputc('\n', out);
        dump_expr(s->as.while_stmt.body, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputs(")\n", out);
        break;
    case STMT_EXPR:
        fputs("(expr-stmt\n", out);
        dump_expr(s->as.expr_stmt.expr, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputs(")\n", out);
        break;
    }
}

static void dump_expr(const CevExpr *e, FILE *out, int depth) {
    if (e == NULL) {
        return;
    }
    indent(out, depth);
    switch (e->kind) {
    case EXPR_INT:
        fputs("(int ", out);
        if (e->as.num_lit.is_neg) {
            fputc('-', out);
        }
        dump_str(out, e->as.num_lit.text);
        fputc(')', out);
        break;
    case EXPR_FLOAT:
        fputs("(float ", out);
        if (e->as.num_lit.is_neg) {
            fputc('-', out);
        }
        dump_str(out, e->as.num_lit.text);
        fputc(')', out);
        break;
    case EXPR_STR:
        fputs("(str ", out);
        dump_str(out, e->as.str_lit.text);
        fputc(')', out);
        break;
    case EXPR_BOOL:
        fprintf(out, "(bool %s)", e->as.bool_lit.value ? "true" : "false");
        break;
    case EXPR_IDENT:
        fputs("(ident ", out);
        dump_str(out, e->as.ident.name);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_DEREF:
        fputs("(postfix .* \n", out);
        dump_expr(e->as.unary.target, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_ADDR:
        fputs("(postfix .&\n", out);
        dump_expr(e->as.unary.target, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_UNWRAP:
        fputs("(postfix !\n", out);
        dump_expr(e->as.unary.target, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_SIZE:
        fputs("(postfix .@size\n", out);
        dump_expr(e->as.unary.target, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_INDEX:
        fputs("(postfix []\n", out);
        dump_expr(e->as.index.target, out, depth + 1);
        fputc('\n', out);
        dump_expr(e->as.index.index, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_FIELD:
        fputs("(postfix .", out);
        dump_str(out, e->as.field.field);
        fputc('\n', out);
        dump_expr(e->as.field.target, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_POSTFIX_CAST:
        fputs("(postfix .@cast ", out);
        dump_type(e->as.cast.type, out);
        fputc('\n', out);
        dump_expr(e->as.cast.target, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_CALL:
        fputs("(call\n", out);
        dump_expr(e->as.call.callee, out, depth + 1);
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            fputc('\n', out);
            dump_expr(e->as.call.args[i], out, depth + 1);
        }
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_BUILTIN_CALL:
        fputs("(builtin ", out);
        dump_str(out, e->as.builtin.name);
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            fputc('\n', out);
            dump_expr(e->as.builtin.args[i], out, depth + 1);
        }
        if (e->as.builtin.arg_count > 0u) {
            fputc('\n', out);
            indent(out, depth);
        }
        fputc(')', out);
        break;
    case EXPR_BINARY:
        fprintf(out, "(bin %s\n", cev_token_kind_name(e->as.binary.op));
        dump_expr(e->as.binary.lhs, out, depth + 1);
        fputc('\n', out);
        dump_expr(e->as.binary.rhs, out, depth + 1);
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_IF:
        fputs("(if\n", out);
        dump_expr(e->as.if_expr.cond, out, depth + 1);
        fputc('\n', out);
        dump_expr(e->as.if_expr.then_branch, out, depth + 1);
        if (e->as.if_expr.else_branch != NULL) {
            fputc('\n', out);
            dump_expr(e->as.if_expr.else_branch, out, depth + 1);
        }
        fputc('\n', out);
        indent(out, depth);
        fputc(')', out);
        break;
    case EXPR_BLOCK:
        fputs("(block\n", out);
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            dump_stmt(e->as.block.stmts[i], out, depth + 1);
        }
        indent(out, depth);
        fputc(')', out);
        break;
    }
}

void cev_ast_dump(const CevProgram *prog, FILE *out) {
    if (prog == NULL || out == NULL) {
        return;
    }
    fputs("(program\n", out);
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        indent(out, 1);
        fputs("(fn ", out);
        dump_str(out, fn->name);
        fputs(" (", out);
        for (size_t j = 0u; j < fn->param_count; j++) {
            if (j > 0u) {
                fputs(", ", out);
            }
            dump_str(out, fn->params[j].name);
            fputs(": ", out);
            dump_type(fn->params[j].type, out);
        }
        fputs(") ", out);
        dump_type(fn->return_type, out);
        fputc('\n', out);
        dump_expr(fn->body, out, 2);
        fputc('\n', out);
        indent(out, 1);
        fputs(")\n", out);
    }
    fputs(")\n", out);
}
