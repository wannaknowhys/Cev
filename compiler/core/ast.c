#include "ast.h"

static void indent(CevBuf *out, int depth) {
    for (int i = 0; i < depth; i++) {
        cev_buf_puts(out, "  ");
    }
}

static void dump_expr(const CevExpr *e, CevBuf *out, int depth);

static void dump_switch_pat(const CevSwitchPat *pat, CevBuf *out) {
    if (pat == NULL) return;
    switch (pat->kind) {
    case SPAT_NULL:
        cev_buf_puts(out, "null");
        break;
    case SPAT_WILDCARD:
        cev_buf_putc(out, '_');
        break;
    case SPAT_BIND:
        cev_buf_put_str(out, pat->bind_name);
        if (pat->bind_kind == SBIND_PTR) {
            cev_buf_puts(out, ".&");
        }
        break;
    case SPAT_TUPLE:
        cev_buf_putc(out, '(');
        for (size_t i = 0u; i < pat->elem_count; i++) {
            if (i > 0u) cev_buf_puts(out, ", ");
            dump_switch_pat(&pat->elems[i], out);
        }
        if (pat->elem_count == 1u) cev_buf_putc(out, ',');
        cev_buf_putc(out, ')');
        break;
    case SPAT_RANGE:
        if (pat->range_lo != NULL) dump_expr(pat->range_lo, out, 0);
        cev_buf_puts(out, pat->range_inclusive ? "..=" : "..");
        if (pat->range_hi != NULL) dump_expr(pat->range_hi, out, 0);
        break;
    case SPAT_ENUM_VARIANT:
        if (pat->has_type_name) {
            if (pat->pkg_alias.len > 0u) {
                cev_buf_put_str(out, pat->pkg_alias);
                cev_buf_putc(out, '.');
            }
            cev_buf_put_str(out, pat->type_name);
        }
        cev_buf_putc(out, '.');
        cev_buf_put_str(out, pat->variant_name);
        if (pat->payload_pat != NULL) {
            cev_buf_putc(out, '(');
            dump_switch_pat(pat->payload_pat, out);
            cev_buf_putc(out, ')');
        } else if (pat->bind_kind == SBIND_DISCARD) {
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
        break;
    case SPAT_EXPR:
        if (pat->lit_expr != NULL) {
            dump_expr(pat->lit_expr, out, 0);
        }
        break;
    }
}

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
    if (pat->kind == DESTRUCT_LEAF) {
        cev_buf_put_str(out, pat->name);
        if (pat->type != NULL) {
            cev_buf_puts(out, ": ");
            dump_type(pat->type, out);
        }
        return;
    }
    char open = '(';
    char close = ')';
    if (pat->kind == DESTRUCT_STRUCT) {
        open = '{';
        close = '}';
    } else if (pat->kind == DESTRUCT_ARRAY) {
        open = '[';
        close = ']';
    }
    cev_buf_putc(out, open);
    for (size_t i = 0u; i < pat->elem_count; i++) {
        if (i > 0u) cev_buf_puts(out, ", ");
        if (pat->kind == DESTRUCT_STRUCT && pat->elems[i].field_name.len > 0u) {
            cev_buf_put_str(out, pat->elems[i].field_name);
            if (pat->elems[i].kind != DESTRUCT_LEAF ||
                !cev_str_eq(pat->elems[i].field_name, pat->elems[i].name)) {
                cev_buf_puts(out, ": ");
                dump_destruct_pat(&pat->elems[i], out);
            }
            continue;
        }
        dump_destruct_pat(&pat->elems[i], out);
    }
    if (pat->kind == DESTRUCT_TUPLE && pat->elem_count == 1u) {
        cev_buf_putc(out, ',');
    }
    cev_buf_putc(out, close);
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
    case EXPR_TYPE_OWNERSHIP:
        cev_buf_puts(out, "(type-ownership ");
        dump_type(e->as.type_query.type, out);
        cev_buf_putc(out, ')');
        break;
    case EXPR_MOVE:
        cev_buf_puts(out, "(move\n");
        dump_expr(e->as.unary.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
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
    case EXPR_POSTFIX_FIELD_BY_NAME:
        cev_buf_puts(out, "(postfix .@field\n");
        dump_expr(e->as.field_by_name.target, out, depth + 1);
        cev_buf_putc(out, '\n');
        dump_expr(e->as.field_by_name.name_expr, out, depth + 1);
        cev_buf_putc(out, '\n');
        indent(out, depth);
        cev_buf_putc(out, ')');
        break;
    case EXPR_POSTFIX_EXPR_TYPE:
        cev_buf_puts(out, "(postfix .@type\n");
        dump_expr(e->as.unary.target, out, depth + 1);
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
                    cev_buf_putc(out, ' ');
                    dump_switch_pat(&arm->pats[j], out);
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
        if (e->as.emit_struct.is_packed) {
            cev_buf_puts(out, " packed");
        }
        if (e->as.emit_struct.is_opaque) {
            cev_buf_puts(out, " opaque");
        }
        if (e->as.emit_struct.declared_ownership == CEV_OWN_NONCOPYABLE) {
            cev_buf_puts(out, " noncopyable");
        } else if (e->as.emit_struct.declared_ownership == CEV_OWN_MUST_CONSUME) {
            cev_buf_puts(out, " must_consume");
        }
        if (e->as.emit_struct.align_expr != NULL) {
            cev_buf_puts(out, " (align ");
            dump_expr(e->as.emit_struct.align_expr, out, depth + 1);
            cev_buf_putc(out, ')');
        }
        for (size_t i = 0u; i < e->as.emit_struct.field_count; i++) {
            for (size_t pi = 0u; pi < e->as.emit_struct.padding_count; pi++) {
                if (e->as.emit_struct.paddings[pi].before_field == i) {
                    cev_buf_puts(out, " (padding ");
                    dump_expr(e->as.emit_struct.paddings[pi].bytes_expr, out, depth + 1);
                    cev_buf_putc(out, ')');
                }
            }
            cev_buf_puts(out, " (");
            cev_buf_put_str(out, e->as.emit_struct.fields[i].name);
            cev_buf_puts(out, ": ");
            dump_type(e->as.emit_struct.fields[i].type, out);
            cev_buf_putc(out, ')');
        }
        for (size_t pi = 0u; pi < e->as.emit_struct.padding_count; pi++) {
            if (e->as.emit_struct.paddings[pi].before_field == e->as.emit_struct.field_count) {
                cev_buf_puts(out, " (padding ");
                dump_expr(e->as.emit_struct.paddings[pi].bytes_expr, out, depth + 1);
                cev_buf_putc(out, ')');
            }
        }
        cev_buf_putc(out, ')');
        break;
    case EXPR_EMIT_ENUM:
        cev_buf_puts(out, "(emit-enum");
        if (e->as.emit_enum.is_opaque) {
            cev_buf_puts(out, " opaque");
        }
        if (e->as.emit_enum.declared_ownership == CEV_OWN_NONCOPYABLE) {
            cev_buf_puts(out, " noncopyable");
        } else if (e->as.emit_enum.declared_ownership == CEV_OWN_MUST_CONSUME) {
            cev_buf_puts(out, " must_consume");
        }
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
        if (st->is_packed) {
            cev_buf_puts(out, " packed");
        }
        if (st->is_opaque) {
            cev_buf_puts(out, " opaque");
        }
        if (st->declared_ownership == CEV_OWN_NONCOPYABLE) {
            cev_buf_puts(out, " noncopyable");
        } else if (st->declared_ownership == CEV_OWN_MUST_CONSUME) {
            cev_buf_puts(out, " must_consume");
        }
        if (st->align_expr != NULL) {
            cev_buf_puts(out, " align");
        }
        cev_buf_putc(out, '\n');
        for (size_t j = 0u; j < st->field_count; j++) {
            for (size_t pi = 0u; pi < st->padding_count; pi++) {
                if (st->paddings[pi].before_field == j) {
                    indent(out, 2);
                    cev_buf_puts(out, "(padding)\n");
                }
            }
            indent(out, 2);
            cev_buf_putc(out, '(');
            cev_buf_put_str(out, st->fields[j].name);
            cev_buf_puts(out, ": ");
            dump_type(st->fields[j].type, out);
            cev_buf_puts(out, ")\n");
        }
        for (size_t pi = 0u; pi < st->padding_count; pi++) {
            if (st->paddings[pi].before_field == st->field_count) {
                indent(out, 2);
                cev_buf_puts(out, "(padding)\n");
            }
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
            if (fn->params[j].is_comptime) {
                cev_buf_puts(out, "comptime ");
            }
            if (fn->params[j].name.len > 0u) {
                cev_buf_put_str(out, fn->params[j].name);
                if (fn->params[j].is_variadic) {
                    cev_buf_puts(out, "...");
                } else if (fn->params[j].type != NULL) {
                    cev_buf_puts(out, ": ");
                }
            }
            if (fn->params[j].type != NULL) {
                dump_type(fn->params[j].type, out);
            }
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

/* =========================================================================
 * Deep AST Cloner (used for polymorphic inline fn specialization & ct-for)
 * ========================================================================= */

static void *ast_clone_alloc(CevArena *arena, CevDiagList *diags, size_t sz) {
    void *p = cev_arena_alloc(arena, sz, sizeof(void *));
    if (p == NULL) {
        diags->oom = true;
    }
    return p;
}

CevType *cev_ast_clone_type(const CevType *t, CevArena *arena, CevDiagList *diags) {
    if (t == NULL) return NULL;
    CevType *c = ast_clone_alloc(arena, diags, sizeof(CevType));
    if (c == NULL) return NULL;
    *c = *t;
    switch (t->kind) {
    case TY_NAMED:
        break;
    case TY_CALL:
        if (t->as.call.arg_count > 0u) {
            c->as.call.args = ast_clone_alloc(arena, diags, t->as.call.arg_count * sizeof(CevExpr *));
            if (c->as.call.args == NULL) return NULL;
            for (size_t i = 0u; i < t->as.call.arg_count; i++) {
                c->as.call.args[i] = cev_ast_clone_expr(t->as.call.args[i], arena, diags);
                if (diags->oom) return NULL;
            }
        }
        break;
    case TY_PTR:
        c->as.ptr.inner = cev_ast_clone_type(t->as.ptr.inner, arena, diags);
        break;
    case TY_ARRAY:
        c->as.array.len_expr = cev_ast_clone_expr(t->as.array.len_expr, arena, diags);
        c->as.array.elem = cev_ast_clone_type(t->as.array.elem, arena, diags);
        break;
    case TY_CONST:
        c->as.const_qual.inner = cev_ast_clone_type(t->as.const_qual.inner, arena, diags);
        break;
    case TY_FN:
        if (t->as.fn_type.param_count > 0u) {
            c->as.fn_type.param_types = ast_clone_alloc(
                arena, diags, t->as.fn_type.param_count * sizeof(CevType *));
            if (c->as.fn_type.param_types == NULL) return NULL;
            for (size_t i = 0u; i < t->as.fn_type.param_count; i++) {
                c->as.fn_type.param_types[i] = cev_ast_clone_type(t->as.fn_type.param_types[i], arena, diags);
            }
        }
        c->as.fn_type.ret_type = cev_ast_clone_type(t->as.fn_type.ret_type, arena, diags);
        break;
    case TY_REENTRANT:
        c->as.reentrant_type.qe_type = cev_ast_clone_type(t->as.reentrant_type.qe_type, arena, diags);
        c->as.reentrant_type.reply_type = cev_ast_clone_type(t->as.reentrant_type.reply_type, arena, diags);
        break;
    case TY_RESULT:
        c->as.result.ok_type = cev_ast_clone_type(t->as.result.ok_type, arena, diags);
        c->as.result.err_type = cev_ast_clone_type(t->as.result.err_type, arena, diags);
        break;
    case TY_OPT:
        c->as.opt.inner = cev_ast_clone_type(t->as.opt.inner, arena, diags);
        break;
    case TY_TUPLE:
        if (t->as.tuple.elem_count > 0u) {
            c->as.tuple.elems = ast_clone_alloc(arena, diags, t->as.tuple.elem_count * sizeof(CevType *));
            if (c->as.tuple.elems == NULL) return NULL;
            for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
                c->as.tuple.elems[i] = cev_ast_clone_type(t->as.tuple.elems[i], arena, diags);
            }
        }
        break;
    }
    return diags->oom ? NULL : c;
}

static bool clone_destruct_pat(const CevDestructPat *src,
                               CevDestructPat *dst,
                               CevArena *arena,
                               CevDiagList *diags) {
    *dst = *src;
    dst->resolved_type = NULL;
    dst->local_id = 0u;
    dst->resolved_field_idx = 0u;
    dst->resolved_agg_type = NULL;
    if (src->kind == DESTRUCT_LEAF) {
        dst->type = cev_ast_clone_type(src->type, arena, diags);
        return !diags->oom;
    }
    if (src->elem_count > 0u) {
        dst->elems = ast_clone_alloc(arena, diags, src->elem_count * sizeof(CevDestructPat));
        if (dst->elems == NULL) return false;
        for (size_t i = 0u; i < src->elem_count; i++) {
            if (!clone_destruct_pat(&src->elems[i], &dst->elems[i], arena, diags)) return false;
        }
    }
    return true;
}

static bool clone_switch_pat(const CevSwitchPat *src, CevSwitchPat *dst,
                             CevArena *arena, CevDiagList *diags) {
    *dst = *src;
    dst->resolved_variant_idx = 0u;
    dst->resolved_bind_type = NULL;
    dst->local_id = 0u;
    dst->is_const_resolved = false;
    dst->lit_expr = cev_ast_clone_expr(src->lit_expr, arena, diags);
    dst->range_lo = cev_ast_clone_expr(src->range_lo, arena, diags);
    dst->range_hi = cev_ast_clone_expr(src->range_hi, arena, diags);
    if (src->payload_pat != NULL) {
        dst->payload_pat = ast_clone_alloc(arena, diags, sizeof(CevSwitchPat));
        if (dst->payload_pat == NULL) return false;
        if (!clone_switch_pat(src->payload_pat, dst->payload_pat, arena, diags)) return false;
    }
    if (src->elem_count > 0u) {
        dst->elems = ast_clone_alloc(arena, diags, src->elem_count * sizeof(CevSwitchPat));
        if (dst->elems == NULL) return false;
        for (size_t i = 0u; i < src->elem_count; i++) {
            if (!clone_switch_pat(&src->elems[i], &dst->elems[i], arena, diags)) return false;
        }
    }
    return true;
}

CevExpr *cev_ast_clone_expr(const CevExpr *e, CevArena *arena, CevDiagList *diags) {
    if (e == NULL) return NULL;
    CevExpr *c = ast_clone_alloc(arena, diags, sizeof(CevExpr));
    if (c == NULL) return NULL;
    *c = *e;
    c->sema_type = NULL;
    c->comptime_val = NULL;
    c->is_lvalue = false;
    c->is_mutable = false;

    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
    case EXPR_RECEIVE:
        break;
    case EXPR_IDENT:
        c->as.ident.is_local = false;
        c->as.ident.local_id = 0u;
        c->as.ident.is_global = false;
        c->as.ident.global_decl = NULL;
        break;
    case EXPR_DOT_VARIANT:
        c->as.dot_variant.arg = cev_ast_clone_expr(e->as.dot_variant.arg, arena, diags);
        c->as.dot_variant.enum_decl = NULL;
        c->as.dot_variant.variant_idx = 0u;
        break;
    case EXPR_STRUCT_LIT:
        c->as.struct_lit.type_expr = cev_ast_clone_type(e->as.struct_lit.type_expr, arena, diags);
        if (e->as.struct_lit.field_count > 0u) {
            c->as.struct_lit.fields = ast_clone_alloc(
                arena, diags, e->as.struct_lit.field_count * sizeof(CevStructInitField));
            if (c->as.struct_lit.fields == NULL) return NULL;
            for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
                c->as.struct_lit.fields[i] = e->as.struct_lit.fields[i];
                c->as.struct_lit.fields[i].value = cev_ast_clone_expr(
                    e->as.struct_lit.fields[i].value, arena, diags);
            }
        }
        break;
    case EXPR_ARRAY_LIT:
        if (e->as.array_lit.elem_count > 0u) {
            c->as.array_lit.elems = ast_clone_alloc(
                arena, diags, e->as.array_lit.elem_count * sizeof(CevExpr *));
            if (c->as.array_lit.elems == NULL) return NULL;
            for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
                c->as.array_lit.elems[i] = cev_ast_clone_expr(e->as.array_lit.elems[i], arena, diags);
            }
        }
        break;
    case EXPR_TUPLE_LIT:
        if (e->as.tuple_lit.elem_count > 0u) {
            c->as.tuple_lit.elems = ast_clone_alloc(
                arena, diags, e->as.tuple_lit.elem_count * sizeof(CevExpr *));
            if (c->as.tuple_lit.elems == NULL) return NULL;
            for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
                c->as.tuple_lit.elems[i] = cev_ast_clone_expr(e->as.tuple_lit.elems[i], arena, diags);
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
        c->as.unary.target = cev_ast_clone_expr(e->as.unary.target, arena, diags);
        c->as.unary.resolved_handler = NULL;
        break;
    case EXPR_POSTFIX_OK_OR:
        c->as.ok_or.target = cev_ast_clone_expr(e->as.ok_or.target, arena, diags);
        c->as.ok_or.err_expr = cev_ast_clone_expr(e->as.ok_or.err_expr, arena, diags);
        break;
    case EXPR_POSTFIX_INDEX:
        c->as.index.target = cev_ast_clone_expr(e->as.index.target, arena, diags);
        c->as.index.index = cev_ast_clone_expr(e->as.index.index, arena, diags);
        break;
    case EXPR_POSTFIX_SLICE:
        c->as.slice.target = cev_ast_clone_expr(e->as.slice.target, arena, diags);
        c->as.slice.lo = cev_ast_clone_expr(e->as.slice.lo, arena, diags);
        c->as.slice.hi = cev_ast_clone_expr(e->as.slice.hi, arena, diags);
        break;
    case EXPR_POSTFIX_FIELD:
        c->as.field.target = cev_ast_clone_expr(e->as.field.target, arena, diags);
        c->as.field.is_enum_val = false;
        c->as.field.enum_decl = NULL;
        c->as.field.variant_idx = 0u;
        c->as.field.is_pkg_fn = false;
        c->as.field.fn_decl = NULL;
        c->as.field.is_pkg_global = false;
        c->as.field.global_decl = NULL;
        break;
    case EXPR_POSTFIX_FIELD_BY_NAME:
        c->as.field_by_name.target = cev_ast_clone_expr(e->as.field_by_name.target, arena, diags);
        c->as.field_by_name.name_expr = cev_ast_clone_expr(e->as.field_by_name.name_expr, arena, diags);
        break;
    case EXPR_POSTFIX_TUPLE_INDEX:
        c->as.tuple_index.target = cev_ast_clone_expr(e->as.tuple_index.target, arena, diags);
        break;
    case EXPR_POSTFIX_CAST:
        c->as.cast.target = cev_ast_clone_expr(e->as.cast.target, arena, diags);
        c->as.cast.type = cev_ast_clone_type(e->as.cast.type, arena, diags);
        c->as.cast.resolved_type = NULL;
        break;
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN:
    case EXPR_TYPE_INFO:
    case EXPR_TYPE_OWNERSHIP:
    case EXPR_TYPE_ARG:
        c->as.type_query.type = cev_ast_clone_type(e->as.type_query.type, arena, diags);
        c->as.type_query.resolved_type = NULL;
        break;
    case EXPR_EMIT_STRUCT:
        c->as.emit_struct.is_packed = e->as.emit_struct.is_packed;
        c->as.emit_struct.is_opaque = e->as.emit_struct.is_opaque;
        c->as.emit_struct.declared_ownership = e->as.emit_struct.declared_ownership;
        c->as.emit_struct.align_expr = cev_ast_clone_expr(e->as.emit_struct.align_expr, arena, diags);
        if (e->as.emit_struct.field_count > 0u) {
            c->as.emit_struct.fields = ast_clone_alloc(
                arena, diags, e->as.emit_struct.field_count * sizeof(CevStructField));
            if (c->as.emit_struct.fields == NULL) return NULL;
            for (size_t i = 0u; i < e->as.emit_struct.field_count; i++) {
                c->as.emit_struct.fields[i] = e->as.emit_struct.fields[i];
                c->as.emit_struct.fields[i].type = cev_ast_clone_type(
                    e->as.emit_struct.fields[i].type, arena, diags);
                c->as.emit_struct.fields[i].resolved_type = NULL;
                c->as.emit_struct.fields[i].layout_offset = 0u;
                c->as.emit_struct.fields[i].ll_field_idx = 0u;
            }
        }
        if (e->as.emit_struct.padding_count > 0u) {
            c->as.emit_struct.paddings = ast_clone_alloc(
                arena, diags, e->as.emit_struct.padding_count * sizeof(CevStructPadding));
            if (c->as.emit_struct.paddings == NULL) return NULL;
            for (size_t i = 0u; i < e->as.emit_struct.padding_count; i++) {
                c->as.emit_struct.paddings[i] = e->as.emit_struct.paddings[i];
                c->as.emit_struct.paddings[i].bytes_expr = cev_ast_clone_expr(
                    e->as.emit_struct.paddings[i].bytes_expr, arena, diags);
                c->as.emit_struct.paddings[i].resolved_bytes = 0u;
            }
        }
        break;
    case EXPR_EMIT_ENUM:
        c->as.emit_enum.is_opaque = e->as.emit_enum.is_opaque;
        c->as.emit_enum.declared_ownership = e->as.emit_enum.declared_ownership;
        c->as.emit_enum.tag_type = cev_ast_clone_type(e->as.emit_enum.tag_type, arena, diags);
        if (e->as.emit_enum.variant_count > 0u) {
            c->as.emit_enum.variants = ast_clone_alloc(
                arena, diags, e->as.emit_enum.variant_count * sizeof(CevEnumVariant));
            if (c->as.emit_enum.variants == NULL) return NULL;
            for (size_t i = 0u; i < e->as.emit_enum.variant_count; i++) {
                c->as.emit_enum.variants[i] = e->as.emit_enum.variants[i];
                c->as.emit_enum.variants[i].payload_type = cev_ast_clone_type(
                    e->as.emit_enum.variants[i].payload_type, arena, diags);
                c->as.emit_enum.variants[i].resolved_payload = NULL;
                c->as.emit_enum.variants[i].tag_expr = cev_ast_clone_expr(
                    e->as.emit_enum.variants[i].tag_expr, arena, diags);
            }
        }
        break;
    case EXPR_CALL:
        c->as.call.callee = cev_ast_clone_expr(e->as.call.callee, arena, diags);
        c->as.call.is_enum_init = false;
        c->as.call.is_offloaded = false;
        c->as.call.enum_decl = NULL;
        c->as.call.variant_idx = 0u;
        c->as.call.codegen_id = 0u;
        if (e->as.call.arg_count > 0u) {
            c->as.call.args = ast_clone_alloc(arena, diags, e->as.call.arg_count * sizeof(CevExpr *));
            if (c->as.call.args == NULL) return NULL;
            for (size_t i = 0u; i < e->as.call.arg_count; i++) {
                c->as.call.args[i] = cev_ast_clone_expr(e->as.call.args[i], arena, diags);
            }
        }
        break;
    case EXPR_BUILTIN_CALL:
        if (e->as.builtin.arg_count > 0u) {
            c->as.builtin.args = ast_clone_alloc(
                arena, diags, e->as.builtin.arg_count * sizeof(CevExpr *));
            if (c->as.builtin.args == NULL) return NULL;
            for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
                c->as.builtin.args[i] = cev_ast_clone_expr(e->as.builtin.args[i], arena, diags);
            }
        }
        break;
    case EXPR_BINARY:
        c->as.binary.lhs = cev_ast_clone_expr(e->as.binary.lhs, arena, diags);
        c->as.binary.rhs = cev_ast_clone_expr(e->as.binary.rhs, arena, diags);
        break;
    case EXPR_IF:
        c->as.if_expr.cond = cev_ast_clone_expr(e->as.if_expr.cond, arena, diags);
        c->as.if_expr.then_branch = cev_ast_clone_expr(e->as.if_expr.then_branch, arena, diags);
        c->as.if_expr.else_branch = cev_ast_clone_expr(e->as.if_expr.else_branch, arena, diags);
        break;
    case EXPR_SWITCH:
        c->as.switch_expr.cond = cev_ast_clone_expr(e->as.switch_expr.cond, arena, diags);
        c->as.switch_expr.is_value_switch = false;
        c->as.switch_expr.cond_is_ptr = false;
        c->as.switch_expr.use_pattern_matrix = false;
        c->as.switch_expr.codegen_id = 0u;
        if (e->as.switch_expr.arm_count > 0u) {
            c->as.switch_expr.arms = ast_clone_alloc(
                arena, diags, e->as.switch_expr.arm_count * sizeof(CevSwitchArm));
            if (c->as.switch_expr.arms == NULL) return NULL;
            for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                const CevSwitchArm *sa = &e->as.switch_expr.arms[i];
                CevSwitchArm *da = &c->as.switch_expr.arms[i];
                *da = *sa;
                da->else_local_id = 0u;
                da->else_bind_type = NULL;
                da->arm_binds = NULL;
                da->arm_bind_count = 0u;
                da->body_is_noreturn = false;
                if (sa->pat_count > 0u) {
                    da->pats = ast_clone_alloc(arena, diags, sa->pat_count * sizeof(CevSwitchPat));
                    if (da->pats == NULL) return NULL;
                    for (size_t j = 0u; j < sa->pat_count; j++) {
                        if (!clone_switch_pat(&sa->pats[j], &da->pats[j], arena, diags)) return NULL;
                    }
                }
                da->body = cev_ast_clone_expr(sa->body, arena, diags);
            }
        }
        break;
    case EXPR_BLOCK:
        c->as.block.is_value_block = false;
        c->as.block.used_break = false;
        c->as.block.codegen_id = 0u;
        if (e->as.block.stmt_count > 0u) {
            c->as.block.stmts = ast_clone_alloc(
                arena, diags, e->as.block.stmt_count * sizeof(CevStmt *));
            if (c->as.block.stmts == NULL) return NULL;
            for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
                c->as.block.stmts[i] = cev_ast_clone_stmt(e->as.block.stmts[i], arena, diags);
            }
        }
        break;
    case EXPR_AWAIT_SINGLE:
        c->as.await_single.expr = cev_ast_clone_expr(e->as.await_single.expr, arena, diags);
        break;
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        if (e->as.await_group.call_count > 0u) {
            c->as.await_group.calls = ast_clone_alloc(
                arena, diags, e->as.await_group.call_count * sizeof(CevExpr *));
            if (c->as.await_group.calls == NULL) return NULL;
            for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
                c->as.await_group.calls[i] = cev_ast_clone_expr(e->as.await_group.calls[i], arena, diags);
            }
        }
        break;
    }
    return diags->oom ? NULL : c;
}

CevStmt *cev_ast_clone_stmt(const CevStmt *st, CevArena *arena, CevDiagList *diags) {
    if (st == NULL) return NULL;
    CevStmt *c = ast_clone_alloc(arena, diags, sizeof(CevStmt));
    if (c == NULL) return NULL;
    *c = *st;

    switch (st->kind) {
    case STMT_VAR:
        c->as.var_decl.type = cev_ast_clone_type(st->as.var_decl.type, arena, diags);
        c->as.var_decl.init = cev_ast_clone_expr(st->as.var_decl.init, arena, diags);
        c->as.var_decl.resolved_type = NULL;
        c->as.var_decl.local_id = 0u;
        break;
    case STMT_DESTRUCT_VAR:
        if (!clone_destruct_pat(&st->as.destruct_var.pattern, &c->as.destruct_var.pattern, arena, diags)) {
            return NULL;
        }
        c->as.destruct_var.init = cev_ast_clone_expr(st->as.destruct_var.init, arena, diags);
        break;
    case STMT_ASSIGN:
        c->as.assign.lhs = cev_ast_clone_expr(st->as.assign.lhs, arena, diags);
        c->as.assign.rhs = cev_ast_clone_expr(st->as.assign.rhs, arena, diags);
        break;
    case STMT_RETURN:
    case STMT_REPLY:
        c->as.ret.value = cev_ast_clone_expr(st->as.ret.value, arena, diags);
        break;
    case STMT_DEFER:
        c->as.defer_stmt.stmt = cev_ast_clone_stmt(st->as.defer_stmt.stmt, arena, diags);
        break;
    case STMT_SPAWN:
        c->as.spawn_stmt.call = cev_ast_clone_expr(st->as.spawn_stmt.call, arena, diags);
        break;
    case STMT_WHILE:
        c->as.while_stmt.cond = cev_ast_clone_expr(st->as.while_stmt.cond, arena, diags);
        c->as.while_stmt.body = cev_ast_clone_expr(st->as.while_stmt.body, arena, diags);
        c->as.while_stmt.used_break = false;
        c->as.while_stmt.used_continue = false;
        c->as.while_stmt.codegen_id = 0u;
        break;
    case STMT_FOR:
        c->as.for_stmt.idx_local_id = 0u;
        c->as.for_stmt.val_local_id = 0u;
        c->as.for_stmt.val_resolved_type = NULL;
        c->as.for_stmt.range_type = NULL;
        c->as.for_stmt.iter_expr = cev_ast_clone_expr(st->as.for_stmt.iter_expr, arena, diags);
        c->as.for_stmt.range_lo = cev_ast_clone_expr(st->as.for_stmt.range_lo, arena, diags);
        c->as.for_stmt.range_hi = cev_ast_clone_expr(st->as.for_stmt.range_hi, arena, diags);
        c->as.for_stmt.body = cev_ast_clone_expr(st->as.for_stmt.body, arena, diags);
        c->as.for_stmt.used_break = false;
        c->as.for_stmt.used_continue = false;
        c->as.for_stmt.codegen_id = 0u;
        break;
    case STMT_BREAK:
        c->as.brk.value = cev_ast_clone_expr(st->as.brk.value, arena, diags);
        c->as.brk.target_id = 0u;
        break;
    case STMT_CONTINUE:
        c->as.cont.target_id = 0u;
        break;
    case STMT_EXPR:
        c->as.expr_stmt.expr = cev_ast_clone_expr(st->as.expr_stmt.expr, arena, diags);
        break;
    }
    return diags->oom ? NULL : c;
}
