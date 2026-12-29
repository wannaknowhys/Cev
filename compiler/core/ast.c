#include "ast.h"

static void indent(CevBuf *out, int depth) {
    for (int i = 0; i < depth; i++) {
        cev_buf_puts(out, "  ");
    }
}

static void dump_expr(const CevExpr *e, CevBuf *out, int depth);
static void dump_stmt(const CevStmt *s, CevBuf *out, int depth);

static void dump_type(const CevType *t, CevBuf *out) {
    if (t == NULL) {
        cev_buf_puts(out, "void");
        return;
    }
    switch (t->kind) {
    case TY_NAMED:
        if (t->as.named.pkg_alias.len > 0u) {
            cev_buf_put_str(out, t->as.named.pkg_alias);
            cev_buf_putc(out, '.');
        }
        cev_buf_put_str(out, t->as.named.name);
        break;
    case TY_CALL:
        if (t->as.call.pkg_alias.len > 0u) {
            cev_buf_put_str(out, t->as.call.pkg_alias);
            cev_buf_putc(out, '.');
        }
        cev_buf_put_str(out, t->as.call.name);
        cev_buf_putc(out, '(');
        for (size_t i = 0u; i < t->as.call.arg_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            if (t->as.call.args[i]->kind == EXPR_TYPE_ARG) {
                dump_type(t->as.call.args[i]->as.type_query.type, out);
            } else {
                dump_expr(t->as.call.args[i], out, 0);
            }
        }
        cev_buf_putc(out, ')');
        break;
    case TY_PTR:
        cev_buf_puts(out, ".*");
        if (t->as.ptr.inner != NULL) {
            cev_buf_putc(out, ' ');
            dump_type(t->as.ptr.inner, out);
        }
        break;
    case TY_ARRAY:
        cev_buf_putc(out, '[');
        if (t->as.array.len_expr != NULL) {
            if (t->as.array.len_expr->kind == EXPR_INT) {
                cev_buf_put_str(out, t->as.array.len_expr->as.num_lit.text);
            } else if (t->as.array.len_expr->kind == EXPR_IDENT) {
                cev_buf_put_str(out, t->as.array.len_expr->as.ident.name);
            } else {
                cev_buf_puts(out, "<expr>");
            }
        }
        cev_buf_putc(out, ']');
        if (t->as.array.elem != NULL) {
            cev_buf_putc(out, ' ');
            dump_type(t->as.array.elem, out);
        }
        break;
    case TY_CONST:
        cev_buf_puts(out, "const ");
        dump_type(t->as.const_qual.inner, out);
        break;
    case TY_FN:
        if (t->as.fn_type.is_extern) {
            cev_buf_puts(out, "extern ");
        }
        if (t->as.fn_type.is_sync) {
            cev_buf_puts(out, "sync ");
        }
        cev_buf_puts(out, "fn(");
        for (size_t i = 0u; i < t->as.fn_type.param_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_type(t->as.fn_type.param_types[i], out);
        }
        cev_buf_putc(out, ')');
        if (t->as.fn_type.ret_type != NULL) {
            cev_buf_putc(out, ' ');
            dump_type(t->as.fn_type.ret_type, out);
        }
        break;
    case TY_REENTRANT:
        cev_buf_puts(out, "reentrant(");
        if (t->as.reentrant_type.qe_type != NULL) {
            dump_type(t->as.reentrant_type.qe_type, out);
        }
        cev_buf_putc(out, ')');
        if (t->as.reentrant_type.reply_type != NULL) {
            cev_buf_putc(out, ' ');
            dump_type(t->as.reentrant_type.reply_type, out);
        }
        break;
    case TY_RESULT:
        dump_type(t->as.result.ok_type, out);
        cev_buf_puts(out, " ! ");
        dump_type(t->as.result.err_type, out);
        break;
    case TY_OPT:
        cev_buf_putc(out, '?');
        dump_type(t->as.opt.inner, out);
        break;
    case TY_TUPLE:
        cev_buf_putc(out, '(');
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_type(t->as.tuple.elems[i], out);
        }
        if (t->as.tuple.elem_count == 1u) {
            cev_buf_putc(out, ',');
        }
        cev_buf_putc(out, ')');
        break;
    }
}

static void dump_destruct_pat(const CevDestructPat *pat, CevBuf *out) {
    if (!pat->is_tuple) {
        cev_buf_put_str(out, pat->name);
        if (pat->type != NULL) {
            cev_buf_puts(out, ": ");
            dump_type(pat->type, out);
        }
        return;
    }
    cev_buf_putc(out, '(');
    for (size_t i = 0u; i < pat->elem_count; i++) {
        if (i > 0u) cev_buf_puts(out, ", ");
        dump_destruct_pat(&pat->elems[i], out);
    }
    if (pat->elem_count == 1u) {
        cev_buf_putc(out, ',');
    }
    cev_buf_putc(out, ')');
}

static void dump_stmt(const CevStmt *s, CevBuf *out, int depth) {
    if (s == NULL) {
        return;
    }
    indent(out, depth);
    switch (s->kind) {
    case STMT_VAR:
        cev_buf_printf(out, "(%s ", s->as.var_decl.is_const ? "const" : "var");
        cev_buf_put_str(out, s->as.var_decl.name);
        if (s->as.var_decl.type != NULL) {
            cev_buf_puts(out, " : ");
            dump_type(s->as.var_decl.type, out);
        }
        if (s->as.var_decl.init != NULL) {
            cev_buf_putc(out, '\n');
            dump_expr(s->as.var_decl.init, out, depth + 1);
            cev_buf_putc(out, '\n');
            indent(out, depth);
        }
        cev_buf_puts(out, ")\n");
        break;
    case STMT_ASSIGN:
        if (s->as.assign.op == TOK_ASSIGN) {
            cev_buf_puts(out, "(assign\n");
        } else {
            cev_buf_printf(out, "(assign %s=\n", cev_token_kind_name(s->as.assign.op));
        }
        dump_expr(s->as.assign.lhs, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(s->as.assign.rhs, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    case STMT_RETURN:
        if (s->as.ret.value == NULL) {
            cev_buf_puts(out, "(return)\n");
        } else {
            cev_buf_puts(out, "(return\n");
            dump_expr(s->as.ret.value, out, depth + 1);
            cev_buf_putc(out, '\n');
            indent(out, depth);
            cev_buf_puts(out, ")\n");
        }
        break;
    case STMT_REPLY:
        if (s->as.ret.value == NULL) {
            cev_buf_puts(out, "(reply)\n");
        } else {
            cev_buf_puts(out, "(reply\n");
            dump_expr(s->as.ret.value, out, depth + 1);
            cev_buf_putc(out, '\n');
            indent(out, depth);
            cev_buf_puts(out, ")\n");
        }
        break;
    case STMT_DEFER:
        cev_buf_puts(out, "(defer\n");
        dump_stmt(s->as.defer_stmt.stmt, out, depth + 1);
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    case STMT_DESTRUCT_VAR:
        cev_buf_puts(out, s->as.destruct_var.is_const ? "(const-destruct " : "(var-destruct ");
        dump_destruct_pat(&s->as.destruct_var.pattern, out);
        cev_buf_putc(out, '\n');
        dump_expr(s->as.destruct_var.init, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    case STMT_SPAWN:
        cev_buf_puts(out, "(spawn\n");
        dump_expr(s->as.spawn_stmt.call, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    case STMT_WHILE:
        cev_buf_puts(out, "(while");
        if (s->as.while_stmt.has_label) {
            cev_buf_puts(out, " :");
            cev_buf_put_str(out, s->as.while_stmt.label);
        }
        cev_buf_putc(out, '\n');
        dump_expr(s->as.while_stmt.cond, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(s->as.while_stmt.body, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    case STMT_FOR:
        cev_buf_puts(out, "(for");
        if (s->as.for_stmt.has_label) {
            cev_buf_puts(out, " :");
            cev_buf_put_str(out, s->as.for_stmt.label);
        }
        cev_buf_putc(out, ' ');
        if (s->as.for_stmt.has_index) {
            cev_buf_put_str(out, s->as.for_stmt.idx_name);
            cev_buf_puts(out, ", ");
        }
        cev_buf_put_str(out, s->as.for_stmt.val_name);
        if (s->as.for_stmt.val_by_ptr) cev_buf_puts(out, ".&");
        cev_buf_puts(out, " in\n");
        if (s->as.for_stmt.is_range) {
            dump_expr(s->as.for_stmt.range_lo, out, depth + 1);
            cev_buf_putc(out, '\n');
            indent(out, depth + 1);
            cev_buf_puts(out, s->as.for_stmt.range_inclusive ? "..=\n" : "..\n");
            dump_expr(s->as.for_stmt.range_hi, out, depth + 1);
            cev_buf_putc(out, '\n');
        } else {
            dump_expr(s->as.for_stmt.iter_expr, out, depth + 1);
            cev_buf_putc(out, '\n');
        }
        dump_expr(s->as.for_stmt.body, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    case STMT_BREAK:
        cev_buf_puts(out, "(break");
        if (s->as.brk.has_label) {
            cev_buf_puts(out, " :");
            cev_buf_put_str(out, s->as.brk.label);
        }
        if (s->as.brk.value != NULL) {
            cev_buf_putc(out, '\n');
            dump_expr(s->as.brk.value, out, depth + 1);
            cev_buf_putc(out, '\n');
            indent(out, depth);
        }
        cev_buf_puts(out, ")\n");
        break;
    case STMT_CONTINUE:
        cev_buf_puts(out, "(continue");
        if (s->as.cont.has_label) {
            cev_buf_puts(out, " :");
            cev_buf_put_str(out, s->as.cont.label);
        }
        cev_buf_puts(out, ")\n");
        break;
    case STMT_EXPR:
        cev_buf_puts(out, "(expr-stmt\n");
        dump_expr(s->as.expr_stmt.expr, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_puts(out, ")\n");
        break;
    }
}

static void dump_expr(const CevExpr *e, CevBuf *out, int depth) {
    if (e == NULL) {
        return;
    }
    indent(out, depth);
    switch (e->kind) {
    case EXPR_INT:
        cev_buf_puts(out, "(int ");
        if (e->as.num_lit.is_neg) {
            cev_buf_putc(out, '-');
        }
        cev_buf_put_str(out, e->as.num_lit.text);
        cev_buf_putc(out, ')');
        break;
    case EXPR_FLOAT:
        cev_buf_puts(out, "(float ");
        if (e->as.num_lit.is_neg) {
            cev_buf_putc(out, '-');
        }
        cev_buf_put_str(out, e->as.num_lit.text);
        cev_buf_putc(out, ')');
        break;
    case EXPR_STR:
        cev_buf_puts(out, "(str ");
        cev_buf_put_str(out, e->as.str_lit.text);
        cev_buf_putc(out, ')');
        break;
    case EXPR_CHAR:
        cev_buf_puts(out, "(char ");
        cev_buf_put_str(out, e->as.char_lit.text);
        cev_buf_putc(out, ')');
        break;
    case EXPR_BOOL:
        cev_buf_printf(out, "(bool %s)", e->as.bool_lit.value ? "true" : "false");
        break;
    case EXPR_NULL:
        cev_buf_puts(out, "(null)");
        break;
    case EXPR_DOT_VARIANT:
        cev_buf_puts(out, "(dot-variant .");
        cev_buf_put_str(out, e->as.dot_variant.variant_name);
        if (e->as.dot_variant.has_arg && e->as.dot_variant.arg != NULL) {
            cev_buf_putc(out, ' ');
            dump_expr(e->as.dot_variant.arg, out, depth);
        }
        cev_buf_putc(out, ')');
        break;
    case EXPR_IDENT:
        cev_buf_puts(out, "(ident ");
        cev_buf_put_str(out, e->as.ident.name);
        cev_buf_putc(out, ')');
        break;
    case EXPR_STRUCT_LIT:
        cev_buf_puts(out, "(struct-lit ");
        if (e->as.struct_lit.type_expr != NULL) {
            dump_type(e->as.struct_lit.type_expr, out);
        } else {
            if (e->as.struct_lit.pkg_alias.len > 0u) {
                cev_buf_put_str(out, e->as.struct_lit.pkg_alias);
                cev_buf_putc(out, '.');
            }
            cev_buf_put_str(out, e->as.struct_lit.type_name);
        }
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            cev_buf_putc(out, '\n');
            indent(out, depth + 1);
            cev_buf_putc(out, '(');
            cev_buf_put_str(out, e->as.struct_lit.fields[i].name);
            cev_buf_putc(out, '\n');
            dump_expr(e->as.struct_lit.fields[i].value, out, depth + 2);
            cev_buf_putc(out, '\n');
            indent(out, depth + 1);
            cev_buf_putc(out, ')');
        }
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_ARRAY_LIT:
        cev_buf_puts(out, "(array-lit\n");
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            dump_expr(e->as.array_lit.elems[i], out, depth + 1);
            cev_buf_putc(out, '\n');
        }
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_TUPLE_LIT:
        if (e->as.tuple_lit.elem_count == 0u) {
            cev_buf_puts(out, "(unit)");
        } else {
            cev_buf_puts(out, "(tuple-lit\n");
            for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
                dump_expr(e->as.tuple_lit.elems[i], out, depth + 1);
                cev_buf_putc(out, '\n');
            }
            indent(out, depth);
            cev_buf_putc(out, ')');
        }
        break;
    case EXPR_POSTFIX_DEREF:
        cev_buf_puts(out, "(postfix .* \n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_ADDR:
        cev_buf_puts(out, "(postfix .&\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_RESULT_LIFT:
    case EXPR_POSTFIX_UNWRAP:
        cev_buf_puts(out, "(postfix !\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_OPT_LIFT:
    case EXPR_POSTFIX_OPT_UNWRAP:
        cev_buf_puts(out, "(postfix .?\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_RESULT_TRAP:
        cev_buf_puts(out, "(postfix .@unwrap\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_OK_OR:
        cev_buf_puts(out, "(postfix .@ok_or\n");
        dump_expr(e->as.ok_or.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.ok_or.err_expr, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_SIZE:
        cev_buf_puts(out, "(postfix .@size\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_ALIGN:
        cev_buf_puts(out, "(postfix .@align\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_TYPE_SIZE:
        cev_buf_puts(out, "(type-size ");
        dump_type(e->as.type_query.type, out);
        cev_buf_putc(out, ')');
        break;
    case EXPR_TYPE_ALIGN:
        cev_buf_puts(out, "(type-align ");
        dump_type(e->as.type_query.type, out);
        cev_buf_putc(out, ')');
        break;
    case EXPR_TYPE_INFO:
        cev_buf_puts(out, "(type-info ");
        dump_type(e->as.type_query.type, out);
        cev_buf_putc(out, ')');
        break;
    case EXPR_TYPE_OF:
        cev_buf_puts(out, "(type-of\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_TAG:
        cev_buf_puts(out, "(postfix .@tag\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_INDEX:
        cev_buf_puts(out, "(postfix []\n");
        dump_expr(e->as.index.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.index.index, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_SLICE:
        cev_buf_puts(out, "(postfix [..]\n");
        dump_expr(e->as.slice.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        if (e->as.slice.lo != NULL) { dump_expr(e->as.slice.lo, out, depth + 1); cev_buf_putc(out, '\n'); }
        if (e->as.slice.hi != NULL) { dump_expr(e->as.slice.hi, out, depth + 1); cev_buf_putc(out, '\n'); }
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_FIELD:
        cev_buf_puts(out, "(postfix .");
        cev_buf_put_str(out, e->as.field.field);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.field.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_TUPLE_INDEX:
        cev_buf_printf(out, "(postfix .%zu\n", e->as.tuple_index.index);
        dump_expr(e->as.tuple_index.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_CAST:
        cev_buf_puts(out, "(postfix .@cast ");
        dump_type(e->as.cast.type, out);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.cast.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_CALL:
        cev_buf_puts(out, "(call\n");
        dump_expr(e->as.call.callee, out, depth + 1);
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            cev_buf_putc(out, '\n');
            dump_expr(e->as.call.args[i], out, depth + 1);
        }
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_BUILTIN_CALL:
        cev_buf_puts(out, "(builtin ");
        cev_buf_put_str(out, e->as.builtin.name);
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            cev_buf_putc(out, '\n');
            dump_expr(e->as.builtin.args[i], out, depth + 1);
        }
        if (e->as.builtin.arg_count > 0u) {
            cev_buf_putc(out, '\n');
            indent(out, depth);
        }
        cev_buf_putc(out, ')');
        break;
    case EXPR_BINARY:
        cev_buf_printf(out, "(bin %s\n", cev_token_kind_name(e->as.binary.op));
        dump_expr(e->as.binary.lhs, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.binary.rhs, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_IF:
        cev_buf_puts(out, "(if\n");
        dump_expr(e->as.if_expr.cond, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.if_expr.then_branch, out, depth + 1);
        if (e->as.if_expr.else_branch != NULL) {
            cev_buf_putc(out, '\n');
            dump_expr(e->as.if_expr.else_branch, out, depth + 1);
        }
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_SWITCH:
        cev_buf_puts(out, "(switch\n");
        dump_expr(e->as.switch_expr.cond, out, depth + 1);
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            const CevSwitchArm *arm = &e->as.switch_expr.arms[i];
            cev_buf_putc(out, '\n');
            indent(out, depth + 1);
            if (arm->is_else) {
                cev_buf_puts(out, "(else\n");
            } else {
                cev_buf_puts(out, "(case");
                for (size_t j = 0u; j < arm->pat_count; j++) {
                    const CevSwitchPat *pat = &arm->pats[j];
                    cev_buf_putc(out, ' ');
                    if (pat->kind == SPAT_NULL) {
                        cev_buf_puts(out, "null");
                    } else if (pat->kind == SPAT_ENUM_VARIANT) {
                        if (pat->has_type_name) {
                            cev_buf_put_str(out, pat->type_name);
                        }
                        cev_buf_putc(out, '.');
                        cev_buf_put_str(out, pat->variant_name);
                        if (pat->bind_kind == SBIND_DISCARD) {
                            cev_buf_puts(out, "(_)");
                        } else if (pat->bind_kind == SBIND_VAL) {
                            cev_buf_putc(out, '(');
                            cev_buf_put_str(out, pat->bind_name);
                            cev_buf_putc(out, ')');
                        } else if (pat->bind_kind == SBIND_PTR) {
                            cev_buf_putc(out, '(');
                            cev_buf_put_str(out, pat->bind_name);
                            cev_buf_puts(out, ".&)");
                        }
                    } else if (pat->lit_expr != NULL) {
                        dump_expr(pat->lit_expr, out, 0);
                    }
                }
                cev_buf_putc(out, '\n');
            }
            dump_expr(arm->body, out, depth + 2);
            cev_buf_putc(out, '\n');
            indent(out, depth + 1);
            cev_buf_putc(out, ')');
        }
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_AWAIT_SINGLE:
        cev_buf_puts(out, "(await\n");
        dump_expr(e->as.await_single.expr, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        cev_buf_puts(out, e->kind == EXPR_AWAIT_ALL ? "(await.all\n" : "(await.any\n");
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            dump_expr(e->as.await_group.calls[i], out, depth + 1);
            cev_buf_putc(out, '\n');
        }
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_TYPE_ARG:
        cev_buf_puts(out, "(type-arg ");
        dump_type(e->as.type_query.type, out);
        cev_buf_putc(out, ')');
        break;
    case EXPR_EMIT_STRUCT:
        cev_buf_puts(out, "(emit-struct");
        for (size_t i = 0u; i < e->as.emit_struct.field_count; i++) {
            cev_buf_puts(out, " (");
            cev_buf_put_str(out, e->as.emit_struct.fields[i].name);
            cev_buf_puts(out, ": ");
            dump_type(e->as.emit_struct.fields[i].type, out);
            cev_buf_putc(out, ')');
        }
        cev_buf_putc(out, ')');
        break;
    case EXPR_EMIT_ENUM:
        cev_buf_puts(out, "(emit-enum");
        if (e->as.emit_enum.tag_type != NULL) {
            cev_buf_puts(out, " : ");
            dump_type(e->as.emit_enum.tag_type, out);
        }
        for (size_t i = 0u; i < e->as.emit_enum.variant_count; i++) {
            cev_buf_puts(out, " (");
            cev_buf_put_str(out, e->as.emit_enum.variants[i].name);
            if (e->as.emit_enum.variants[i].payload_type != NULL) {
                cev_buf_puts(out, ": ");
                dump_type(e->as.emit_enum.variants[i].payload_type, out);
            }
            cev_buf_putc(out, ')');
        }
        cev_buf_putc(out, ')');
        break;
    case EXPR_RECEIVE:
        cev_buf_puts(out, "(receive)");
        break;
    case EXPR_BLOCK:
        cev_buf_puts(out, "(block");
        if (e->as.block.has_label) {
            cev_buf_puts(out, " :");
            cev_buf_put_str(out, e->as.block.label);
        }
        cev_buf_putc(out, '\n');
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            dump_stmt(e->as.block.stmts[i], out, depth + 1);
        }
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    }
}

void cev_ast_dump_buf(const CevProgram *prog, CevBuf *out) {
    if (prog == NULL || out == NULL) {
        return;
    }
    cev_buf_puts(out, "(program\n");
    for (size_t i = 0u; i < prog->typedef_count; i++) {
        const CevTypedefDecl *td = prog->typedefs[i];
        indent(out, 1);
        cev_buf_puts(out, "(typedef ");
        cev_buf_put_str(out, td->name);
        cev_buf_puts(out, " = ");
        dump_type(td->type, out);
        cev_buf_puts(out, ")\n");
    }
    for (size_t i = 0u; i < prog->struct_count; i++) {
        const CevStructDecl *st = prog->structs[i];
        indent(out, 1);
        cev_buf_puts(out, "(struct ");
        cev_buf_put_str(out, st->name);
        cev_buf_putc(out, '\n');
        for (size_t j = 0u; j < st->field_count; j++) {
            indent(out, 2);
            cev_buf_putc(out, '(');
            cev_buf_put_str(out, st->fields[j].name);
            cev_buf_puts(out, ": ");
            dump_type(st->fields[j].type, out);
            cev_buf_puts(out, ")\n");
        }
        indent(out, 1);
        cev_buf_puts(out, ")\n");
    }
    for (size_t i = 0u; i < prog->enum_count; i++) {
        const CevEnumDecl *ed = prog->enums[i];
        indent(out, 1);
        cev_buf_puts(out, "(enum ");
        cev_buf_put_str(out, ed->name);
        if (ed->tag_type != NULL) {
            cev_buf_puts(out, " : ");
            dump_type(ed->tag_type, out);
        }
        cev_buf_putc(out, '\n');
        for (size_t j = 0u; j < ed->variant_count; j++) {
            const CevEnumVariant *v = &ed->variants[j];
            indent(out, 2);
            cev_buf_putc(out, '(');
            cev_buf_put_str(out, v->name);
            if (v->payload_type != NULL) {
                cev_buf_puts(out, ": ");
                dump_type(v->payload_type, out);
            }
            if (v->tag_expr != NULL) {
                cev_buf_puts(out, " = ");
                if (v->tag_expr->as.num_lit.is_neg) {
                    cev_buf_putc(out, '-');
                }
                cev_buf_put_str(out, v->tag_expr->as.num_lit.text);
            }
            cev_buf_puts(out, ")\n");
        }
        indent(out, 1);
        cev_buf_puts(out, ")\n");
    }
    for (size_t i = 0u; i < prog->global_count; i++) {
        const CevGlobalDecl *gd = prog->globals[i];
        indent(out, 1);
        cev_buf_puts(out, gd->is_const ? "(global-const " : "(global-var ");
        cev_buf_put_str(out, gd->name);
        if (gd->type != NULL) {
            cev_buf_puts(out, " : ");
            dump_type(gd->type, out);
        }
        if (gd->init != NULL) {
            cev_buf_puts(out, " = ");
            dump_expr(gd->init, out, 2);
        }
        cev_buf_puts(out, ")\n");
    }
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        indent(out, 1);
        if (fn->is_handler) {
            cev_buf_puts(out, fn->is_handler_trap ? "(handler-trap " : "(handler ");
        } else if (fn->is_extern) {
            cev_buf_puts(out, fn->is_sync ? "(extern-sync-fn " : "(extern-fn ");
        } else if (fn->is_reentrant) {
            cev_buf_puts(out, "(reentrant-fn ");
        } else if (fn->is_inline) {
            cev_buf_puts(out, "(inline-fn ");
        } else if (fn->is_comptime) {
            cev_buf_puts(out, "(comptime-fn ");
        } else {
            cev_buf_puts(out, fn->is_sync ? "(sync-fn " : "(fn ");
        }
        cev_buf_put_str(out, fn->name);
        cev_buf_puts(out, " (");
        for (size_t j = 0u; j < fn->param_count; j++) {
            if (j > 0u) {
                cev_buf_puts(out, ", ");
            }
            if (fn->params[j].name.len > 0u) {
                cev_buf_put_str(out, fn->params[j].name);
                cev_buf_puts(out, ": ");
            }
            dump_type(fn->params[j].type, out);
        }
        cev_buf_puts(out, ") ");
        if (fn->is_handler && fn->is_handler_trap) {
            cev_buf_puts(out, "trap");
        } else if (fn->is_reentrant) {
            if (fn->init_err_type != NULL) {
                cev_buf_puts(out, "! ");
                dump_type(fn->init_err_type, out);
                cev_buf_putc(out, ' ');
            }
            cev_buf_putc(out, '(');
            if (fn->qe_type != NULL) {
                dump_type(fn->qe_type, out);
            }
            cev_buf_puts(out, ") ");
            dump_type(fn->reply_type, out);
        } else {
            dump_type(fn->return_type, out);
        }
        if (fn->body != NULL) {
            cev_buf_putc(out, '\n');
            dump_expr(fn->body, out, 2);
            cev_buf_putc(out, '\n');
            indent(out, 1);
        }
        cev_buf_puts(out, ")\n");
    }
    cev_buf_puts(out, ")\n");
}
