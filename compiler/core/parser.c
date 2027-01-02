#include "parser.h"

#include <string.h>

typedef struct {
    const CevToken *tokens;
    size_t count;
    size_t pos;
    CevArena *arena;
    CevDiagList *diags;
    bool uses_reflect;
    bool fatal;
} Parser;

static const CevToken *cur(const Parser *p) {
    if (p->pos >= p->count) {
        return &p->tokens[p->count - 1u];
    }
    return &p->tokens[p->pos];
}

static const CevToken *peek(const Parser *p, size_t ahead) {
    size_t idx = p->pos + ahead;
    if (idx >= p->count) {
        return &p->tokens[p->count - 1u];
    }
    return &p->tokens[idx];
}

static const CevToken *prev_tok(const Parser *p) {
    if (p->pos == 0u) {
        return &p->tokens[0];
    }
    return &p->tokens[p->pos - 1u];
}

static const CevToken *advance(Parser *p) {
    const CevToken *t = cur(p);
    if (t->kind != TOK_EOF) {
        p->pos++;
    }
    return t;
}

static bool match(Parser *p, CevTokenKind kind) {
    if (cur(p)->kind == kind) {
        advance(p);
        return true;
    }
    return false;
}

static bool expect(Parser *p, CevTokenKind kind, const char *what) {
    if (cur(p)->kind == kind) {
        advance(p);
        return true;
    }
    cev_diag_errorf(p->diags, cur(p)->span, "expected %s, got '%s'",
                    what, cev_token_kind_name(cur(p)->kind));
    return false;
}

static bool is_adjacent(const CevToken *a, const CevToken *b) {
    return (uint64_t)b->span.offset == (uint64_t)a->span.offset + (uint64_t)a->span.len;
}

static CevSpan span_cover(CevSpan a, CevSpan b) {
    uint32_t start = a.offset < b.offset ? a.offset : b.offset;
    uint32_t end_a = a.offset + a.len;
    uint32_t end_b = b.offset + b.len;
    uint32_t end = end_a > end_b ? end_a : end_b;
    CevSpan out = a;
    out.offset = start;
    out.len = end - start;
    return out;
}

static void *alloc_node(Parser *p, size_t size) {
    void *ptr = cev_arena_alloc(p->arena, size, sizeof(void *));
    if (ptr == NULL) {
        p->diags->oom = true;
        p->fatal = true;
    }
    return ptr;
}

static CevType *parse_type(Parser *p);
static CevExpr *parse_primary(Parser *p);
static CevExpr *parse_postfix(Parser *p);
static CevExpr *parse_unary(Parser *p);
static CevExpr *parse_expr(Parser *p);
static CevExpr *parse_block(Parser *p);
static CevStmt *parse_stmt(Parser *p);
static CevExpr **parse_comptime_arg_list(Parser *p, size_t *out_count, CevSpan *out_end_span);
static bool parse_struct_modifiers(Parser *p,
                                   bool *out_is_packed,
                                   bool *out_is_opaque,
                                   CevOwnership *out_own,
                                   CevExpr **out_align_expr,
                                   const CevToken *opt_name_tok);
static bool parse_enum_modifiers(Parser *p,
                                 bool *out_is_opaque,
                                 CevOwnership *out_own,
                                 const CevToken *opt_name_tok);
static bool parse_struct_fields_body(Parser *p,
                                     CevStructField **out_fields,
                                     size_t *out_count,
                                     CevStructPadding **out_paddings,
                                     size_t *out_padding_count,
                                     CevSpan *out_end_span);
static bool parse_enum_variants_body(Parser *p,
                                     CevSpan kw_span,
                                     const char *err_subject,
                                     CevStr display_name,
                                     CevEnumVariant **out_variants,
                                     size_t *out_count,
                                     CevSpan *out_end_span);
static bool parse_struct_lit_body(Parser *p,
                                  CevStructInitField **out_fields,
                                  size_t *out_count,
                                  CevSpan *out_end_span);

static bool can_start_type(CevTokenKind k) {
    return k == TOK_KW_CONST || k == TOK_DOT_STAR || k == TOK_QUESTION || k == TOK_LBRACKET ||
           k == TOK_IDENT || k == TOK_KW_FN || k == TOK_KW_SYNC || k == TOK_KW_REENTRANT ||
           k == TOK_KW_EXTERN || k == TOK_KW_AWAIT || k == TOK_LPAREN;
}

static CevType *parse_type(Parser *p);

static CevType *parse_type_atom(Parser *p) {
    if (p->fatal) {
        return NULL;
    }
    const CevToken *t = cur(p);

    if (t->kind == TOK_LPAREN) {
        advance(p);
        if (cur(p)->kind == TOK_RPAREN) {
            advance(p);
            CevType *node = alloc_node(p, sizeof(CevType));
            if (node == NULL) return NULL;
            node->kind = TY_TUPLE;
            node->span = span_cover(t->span, prev_tok(p)->span);
            node->as.tuple.elems = NULL;
            node->as.tuple.elem_count = 0u;
            return node;
        }
        CevType *first = parse_type(p);
        if (first == NULL) return NULL;
        if (cur(p)->kind == TOK_RPAREN) {
            advance(p);
            first->span = span_cover(t->span, prev_tok(p)->span);
            return first;
        }
        if (!expect(p, TOK_COMMA, "',' or ')' in tuple/parenthesized type")) {
            return NULL;
        }
        size_t cap = 4u;
        size_t count = 1u;
        CevType **elems = alloc_node(p, cap * sizeof(CevType *));
        if (elems == NULL) return NULL;
        elems[0] = first;
        while (cur(p)->kind != TOK_RPAREN && cur(p)->kind != TOK_EOF) {
            CevType *et = parse_type(p);
            if (et == NULL) return NULL;
            if (count == cap) {
                size_t new_cap = cap * 2u;
                CevType **ne = alloc_node(p, new_cap * sizeof(CevType *));
                if (ne == NULL) return NULL;
                memcpy(ne, elems, count * sizeof(CevType *));
                elems = ne;
                cap = new_cap;
            }
            elems[count++] = et;
            if (match(p, TOK_COMMA)) {
                continue;
            }
            break;
        }
        if (!expect(p, TOK_RPAREN, "')' after tuple type")) {
            return NULL;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_TUPLE;
        node->span = span_cover(t->span, prev_tok(p)->span);
        node->as.tuple.elems = elems;
        node->as.tuple.elem_count = count;
        return node;
    }

    if (t->kind == TOK_KW_AWAIT) {
        cev_diag_errorf(p->diags, t->span,
                        "cannot use 'await' on non-extern function type (normal 'fn' is already async; use 'extern await fn')");
        return NULL;
    }

    if (t->kind == TOK_KW_REENTRANT) {
        advance(p);
        if (!expect(p, TOK_LPAREN, "'(' after 'reentrant' in handle type")) {
            return NULL;
        }
        CevType *qe_ty = NULL;
        if (cur(p)->kind != TOK_RPAREN) {
            qe_ty = parse_type(p);
            if (qe_ty == NULL) return NULL;
        }
        if (!expect(p, TOK_RPAREN, "')' after reentrant QE type")) {
            return NULL;
        }
        CevType *reply_ty = NULL;
        CevSpan end_sp = prev_tok(p)->span;
        if (can_start_type(cur(p)->kind)) {
            reply_ty = parse_type(p);
            if (reply_ty == NULL) return NULL;
            end_sp = reply_ty->span;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_REENTRANT;
        node->span = span_cover(t->span, end_sp);
        node->as.reentrant_type.qe_type = qe_ty;
        node->as.reentrant_type.reply_type = reply_ty;
        return node;
    }

    if (t->kind == TOK_KW_EXTERN || t->kind == TOK_KW_SYNC || t->kind == TOK_KW_FN) {
        bool is_extern = false;
        bool is_sync = false;
        if (t->kind == TOK_KW_EXTERN) {
            is_extern = true;
            advance(p);
            if (cur(p)->kind == TOK_KW_SYNC) {
                is_sync = true;
                advance(p);
            } else if (cur(p)->kind == TOK_KW_AWAIT) {
                is_sync = false;
                advance(p);
            } else {
                cev_diag_errorf(p->diags, cur(p)->span,
                                "expected 'sync' or 'await' after 'extern' (use 'extern sync fn' or 'extern await fn')");
                return NULL;
            }
            if (!expect(p, TOK_KW_FN, "'fn' after 'extern sync'/'extern await'")) {
                return NULL;
            }
        } else if (t->kind == TOK_KW_SYNC) {
            is_sync = true;
            advance(p);
            if (cur(p)->kind == TOK_KW_EXTERN) {
                cev_diag_errorf(p->diags, cur(p)->span,
                                "write 'extern sync fn', not 'sync extern fn'");
                return NULL;
            }
            if (!expect(p, TOK_KW_FN, "'fn' after 'sync'")) {
                return NULL;
            }
        } else {
            advance(p);
        }
        if (!expect(p, TOK_LPAREN, "'(' after 'fn' in function type")) {
            return NULL;
        }
        size_t cap = 4u;
        size_t count = 0u;
        CevType **ptypes = NULL;
        if (cur(p)->kind != TOK_RPAREN) {
            ptypes = alloc_node(p, cap * sizeof(CevType *));
            if (ptypes == NULL) return NULL;
            for (;;) {
                if (cur(p)->kind == TOK_IDENT && peek(p, 1u)->kind == TOK_COLON) {
                    advance(p);
                    advance(p);
                }
                CevType *pt = parse_type(p);
                if (pt == NULL) return NULL;
                if (count == cap) {
                    size_t new_cap = cap * 2u;
                    CevType **next_pt = alloc_node(p, new_cap * sizeof(CevType *));
                    if (next_pt == NULL) return NULL;
                    memcpy(next_pt, ptypes, count * sizeof(CevType *));
                    ptypes = next_pt;
                    cap = new_cap;
                }
                ptypes[count++] = pt;
                if (match(p, TOK_COMMA)) {
                    if (cur(p)->kind == TOK_RPAREN) break;
                    continue;
                }
                break;
            }
        }
        if (!expect(p, TOK_RPAREN, "')' after function type parameters")) {
            return NULL;
        }
        CevType *ret_ty = NULL;
        CevSpan end_sp = prev_tok(p)->span;
        if (can_start_type(cur(p)->kind)) {
            ret_ty = parse_type(p);
            if (ret_ty == NULL) return NULL;
            end_sp = ret_ty->span;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_FN;
        node->span = span_cover(t->span, end_sp);
        node->as.fn_type.is_sync = is_sync;
        node->as.fn_type.is_extern = is_extern;
        node->as.fn_type.param_types = ptypes;
        node->as.fn_type.param_count = count;
        node->as.fn_type.ret_type = ret_ty;
        return node;
    }

    if (t->kind == TOK_KW_CONST) {
        advance(p);
        CevType *inner = parse_type_atom(p);
        if (inner == NULL) {
            return NULL;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_CONST;
        node->span = span_cover(t->span, inner->span);
        node->as.const_qual.inner = inner;
        return node;
    }

    if (t->kind == TOK_QUESTION) {
        advance(p);
        CevType *inner = parse_type_atom(p);
        if (inner == NULL) {
            return NULL;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_OPT;
        node->span = span_cover(t->span, inner->span);
        node->as.opt.inner = inner;
        return node;
    }

    if (t->kind == TOK_DOT_STAR) {
        advance(p);
        CevType *inner = parse_type_atom(p);
        if (inner == NULL) {
            return NULL;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_PTR;
        node->span = span_cover(t->span, inner->span);
        node->as.ptr.inner = inner;
        return node;
    }

    if (t->kind == TOK_LBRACKET) {
        advance(p);
        CevExpr *len_expr = NULL;
        if (cur(p)->kind != TOK_RBRACKET) {
            len_expr = parse_expr(p);
            if (len_expr == NULL) {
                return NULL;
            }
        }
        if (!expect(p, TOK_RBRACKET, "']'")) {
            return NULL;
        }
        CevType *elem = parse_type_atom(p);
        if (elem == NULL) {
            return NULL;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_ARRAY;
        node->span = span_cover(t->span, elem->span);
        node->as.array.len_expr = len_expr;
        node->as.array.elem = elem;
        return node;
    }

    if (t->kind == TOK_IDENT) {
        advance(p);
        CevStr pkg_alias = {NULL, 0u};
        CevStr name = t->text;
        CevSpan sp = t->span;
        if (cur(p)->kind == TOK_DOT && peek(p, 1u)->kind == TOK_IDENT) {
            advance(p); /* '.' */
            const CevToken *nt = advance(p);
            pkg_alias = t->text;
            name = nt->text;
            sp = span_cover(t->span, nt->span);
        }
        if (cur(p)->kind == TOK_LPAREN && is_adjacent(prev_tok(p), cur(p))) {
            size_t arg_count = 0u;
            CevSpan end_span = cur(p)->span;
            size_t err_before = p->diags->count;
            CevExpr **args = parse_comptime_arg_list(p, &arg_count, &end_span);
            if (p->diags->count > err_before || p->fatal) return NULL;
            CevType *node = alloc_node(p, sizeof(CevType));
            if (node == NULL) return NULL;
            node->kind = TY_CALL;
            node->span = span_cover(t->span, end_span);
            node->as.call.pkg_alias = pkg_alias;
            node->as.call.name = name;
            node->as.call.args = args;
            node->as.call.arg_count = arg_count;
            return node;
        }
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_NAMED;
        node->span = sp;
        node->as.named.pkg_alias = pkg_alias;
        node->as.named.name = name;
        return node;
    }

    cev_diag_errorf(p->diags, t->span, "expected type expression, got '%s'",
                    cev_token_kind_name(t->kind));
    return NULL;
}

static CevType *parse_type(Parser *p) {
    CevType *lhs = parse_type_atom(p);
    if (lhs == NULL) return NULL;
    while (cur(p)->kind == TOK_BANG) {
        advance(p);
        CevType *rhs = parse_type_atom(p);
        if (rhs == NULL) return NULL;
        CevType *node = alloc_node(p, sizeof(CevType));
        if (node == NULL) return NULL;
        node->kind = TY_RESULT;
        node->span = span_cover(lhs->span, rhs->span);
        node->as.result.ok_type = lhs;
        node->as.result.err_type = rhs;
        lhs = node;
    }
    return lhs;
}

static bool is_prefix_builtin(CevStr name) {
    return cev_str_eq_cstr(name, "@print") ||
           cev_str_eq_cstr(name, "@println") ||
           cev_str_eq_cstr(name, "@not") ||
           cev_str_eq_cstr(name, "@neg") ||
           cev_str_eq_cstr(name, "@bnot") ||
           cev_str_eq_cstr(name, "@yield") ||
           cev_str_eq_cstr(name, "@mbox_empty") ||
           cev_str_eq_cstr(name, "@__sleep_ms") ||
           cev_str_eq_cstr(name, "@__io_submit") ||
           cev_str_eq_cstr(name, "@__read_cycle_counter") ||
           cev_str_eq_cstr(name, "@atomic_load") ||
           cev_str_eq_cstr(name, "@atomic_store") ||
           cev_str_eq_cstr(name, "@atomic_fetch_add") ||
           cev_str_eq_cstr(name, "@atomic_fetch_sub") ||
           cev_str_eq_cstr(name, "@atomic_swap") ||
           cev_str_eq_cstr(name, "@atomic_cas") ||
           cev_str_eq_cstr(name, "@memcpy") ||
           cev_str_eq_cstr(name, "@memmove") ||
           cev_str_eq_cstr(name, "@memset") ||
           cev_str_eq_cstr(name, "@offload") ||
           cev_str_eq_cstr(name, "@mode_require") ||
           cev_str_eq_cstr(name, "@comptime") ||
           cev_str_eq_cstr(name, "@compile_error") ||
           cev_str_eq_cstr(name, "@replace") ||
           cev_str_eq_cstr(name, "@forget");
}

static bool is_postfix_only_builtin_bare(CevStr name) {
    return cev_str_eq_cstr(name, "@cast") ||
           cev_str_eq_cstr(name, "@tag");
}

static bool is_prefix_only_name(CevStr name) {
    return cev_str_eq_cstr(name, "print") ||
           cev_str_eq_cstr(name, "println") ||
           cev_str_eq_cstr(name, "not") ||
           cev_str_eq_cstr(name, "neg") ||
           cev_str_eq_cstr(name, "bnot") ||
           cev_str_eq_cstr(name, "yield") ||
           cev_str_eq_cstr(name, "__sleep_ms") ||
           cev_str_eq_cstr(name, "__io_submit") ||
           cev_str_eq_cstr(name, "__read_cycle_counter") ||
           cev_str_eq_cstr(name, "offload") ||
           cev_str_eq_cstr(name, "mode_require") ||
           cev_str_eq_cstr(name, "memcpy") ||
           cev_str_eq_cstr(name, "memmove") ||
           cev_str_eq_cstr(name, "memset");
}

static CevExpr **parse_comptime_arg_list(Parser *p, size_t *out_count, CevSpan *out_end_span) {
    *out_count = 0u;
    if (!expect(p, TOK_LPAREN, "'('")) {
        return NULL;
    }
    if (cur(p)->kind == TOK_RPAREN) {
        *out_end_span = advance(p)->span;
        return NULL;
    }

    size_t cap = 4u;
    size_t count = 0u;
    CevExpr **args = alloc_node(p, cap * sizeof(CevExpr *));
    if (args == NULL) return NULL;

    for (;;) {
        CevExpr *arg = NULL;
        size_t saved_pos = p->pos;
        size_t saved_diags = p->diags->count;
        size_t saved_errs = p->diags->error_count;
        size_t saved_omitted = p->diags->omitted_count;
        bool saved_reflect = p->uses_reflect;
        bool saved_fatal = p->fatal;

        CevType *ty = parse_type(p);
        if (ty != NULL &&
            p->diags->count == saved_diags &&
            p->diags->error_count == saved_errs &&
            !p->fatal &&
            (cur(p)->kind == TOK_COMMA || cur(p)->kind == TOK_RPAREN)) {
            arg = alloc_node(p, sizeof(CevExpr));
            if (arg == NULL) return NULL;
            arg->kind = EXPR_TYPE_ARG;
            arg->span = ty->span;
            arg->as.type_query.type = ty;
            arg->as.type_query.resolved_type = NULL;
        } else {
            p->pos = saved_pos;
            p->diags->count = saved_diags;
            p->diags->error_count = saved_errs;
            p->diags->omitted_count = saved_omitted;
            p->uses_reflect = saved_reflect;
            p->fatal = saved_fatal;
            arg = parse_expr(p);
            if (arg == NULL) {
                return NULL;
            }
        }

        if (count == cap) {
            size_t new_cap = cap * 2u;
            CevExpr **new_args = alloc_node(p, new_cap * sizeof(CevExpr *));
            if (new_args == NULL) return NULL;
            memcpy(new_args, args, count * sizeof(CevExpr *));
            args = new_args;
            cap = new_cap;
        }
        args[count++] = arg;

        if (match(p, TOK_COMMA)) {
            if (cur(p)->kind == TOK_RPAREN) {
                break;
            }
            continue;
        }
        break;
    }

    if (!expect(p, TOK_RPAREN, "')'")) {
        return NULL;
    }
    *out_end_span = prev_tok(p)->span;
    *out_count = count;
    return args;
}

static bool is_unambiguous_type_expr_start(CevTokenKind k) {
    return k == TOK_DOT_STAR || k == TOK_QUESTION || k == TOK_KW_CONST ||
           k == TOK_KW_FN || k == TOK_KW_SYNC || k == TOK_KW_EXTERN ||
           k == TOK_KW_REENTRANT;
}

static bool peek_starts_array_type_elem(const Parser *p) {
    size_t idx = p->pos;
    while (idx < p->count && p->tokens[idx].kind == TOK_LBRACKET) {
        size_t depth = 1u;
        idx++;
        while (idx < p->count && depth > 0u) {
            CevTokenKind k = p->tokens[idx].kind;
            if (k == TOK_LBRACKET) depth++;
            else if (k == TOK_RBRACKET) depth--;
            else if (k == TOK_EOF) return false;
            idx++;
        }
    }
    if (idx >= p->count) return false;
    CevTokenKind k = p->tokens[idx].kind;
    return k == TOK_IDENT || is_unambiguous_type_expr_start(k);
}

static bool peek_is_call_struct_lit(const Parser *p) {
    size_t idx = p->pos;
    if (idx >= p->count || p->tokens[idx].kind != TOK_IDENT) return false;
    idx++;
    if (idx + 1u < p->count &&
        p->tokens[idx].kind == TOK_DOT &&
        p->tokens[idx + 1u].kind == TOK_IDENT) {
        idx += 2u;
    }
    if (idx >= p->count || p->tokens[idx].kind != TOK_LPAREN) return false;
    size_t depth = 1u;
    idx++;
    while (idx < p->count && depth > 0u) {
        CevTokenKind k = p->tokens[idx].kind;
        if (k == TOK_LPAREN) depth++;
        else if (k == TOK_RPAREN) depth--;
        else if (k == TOK_EOF) return false;
        idx++;
    }
    if (idx >= p->count || p->tokens[idx].kind != TOK_LBRACE) return false;
    if (idx + 1u < p->count && p->tokens[idx + 1u].kind == TOK_RBRACE) return true;
    if (idx + 2u < p->count &&
        p->tokens[idx + 1u].kind == TOK_IDENT &&
        p->tokens[idx + 2u].kind == TOK_COLON) {
        return true;
    }
    return false;
}

static bool parse_struct_lit_body(Parser *p,
                                  CevStructInitField **out_fields,
                                  size_t *out_count,
                                  CevSpan *out_end_span) {
    if (!expect(p, TOK_LBRACE, "'{' for struct literal")) return false;
    size_t cap = 4u;
    size_t count = 0u;
    CevStructInitField *fields = NULL;
    if (cur(p)->kind != TOK_RBRACE) {
        fields = alloc_node(p, cap * sizeof(CevStructInitField));
        if (fields == NULL) return false;
        for (;;) {
            const CevToken *fname = cur(p);
            if (fname->kind != TOK_IDENT) {
                cev_diag_errorf(p->diags, fname->span, "expected field name in struct literal");
                return false;
            }
            advance(p);
            if (!expect(p, TOK_COLON, "':' after field name")) return false;
            CevExpr *fval = parse_expr(p);
            if (fval == NULL) return false;
            if (count == cap) {
                size_t new_cap = cap * 2u;
                CevStructInitField *next_f = alloc_node(p, new_cap * sizeof(CevStructInitField));
                if (next_f == NULL) return false;
                memcpy(next_f, fields, count * sizeof(CevStructInitField));
                fields = next_f;
                cap = new_cap;
            }
            fields[count].name = fname->text;
            fields[count].value = fval;
            fields[count].span = span_cover(fname->span, fval->span);
            count++;
            if (match(p, TOK_COMMA)) {
                if (cur(p)->kind == TOK_RBRACE) break;
                continue;
            }
            break;
        }
    }
    if (!expect(p, TOK_RBRACE, "'}' after struct literal")) return false;
    *out_fields = fields;
    *out_count = count;
    *out_end_span = prev_tok(p)->span;
    return true;
}

static CevExpr **parse_arg_list(Parser *p, size_t *out_count, CevSpan *out_end_span) {
    *out_count = 0u;
    if (!expect(p, TOK_LPAREN, "'('")) {
        return NULL;
    }
    if (cur(p)->kind == TOK_RPAREN) {
        *out_end_span = advance(p)->span;
        return NULL;
    }

    size_t cap = 4u;
    size_t count = 0u;
    CevExpr **args = alloc_node(p, cap * sizeof(CevExpr *));
    if (args == NULL) return NULL;

    for (;;) {
        CevExpr *arg = parse_expr(p);
        if (arg == NULL) {
            return NULL;
        }
        if (count == cap) {
            size_t new_cap = cap * 2u;
            CevExpr **new_args = alloc_node(p, new_cap * sizeof(CevExpr *));
            if (new_args == NULL) return NULL;
            memcpy(new_args, args, count * sizeof(CevExpr *));
            args = new_args;
            cap = new_cap;
        }
        args[count++] = arg;

        if (match(p, TOK_COMMA)) {
            if (cur(p)->kind == TOK_RPAREN) {
                break;
            }
            continue;
        }
        break;
    }

    if (!expect(p, TOK_RPAREN, "')'")) {
        return NULL;
    }
    *out_end_span = prev_tok(p)->span;
    *out_count = count;
    return args;
}

static CevExpr *parse_if_expr(Parser *p) {
    const CevToken *if_tok = advance(p);
    if (!expect(p, TOK_LPAREN, "'(' after 'if'")) {
        return NULL;
    }
    CevExpr *cond = parse_expr(p);
    if (cond == NULL) return NULL;
    if (!expect(p, TOK_RPAREN, "')' after 'if' condition")) {
        return NULL;
    }

    CevExpr *then_branch = NULL;
    if (cur(p)->kind == TOK_LBRACE) {
        then_branch = parse_block(p);
    } else {
        then_branch = parse_expr(p);
    }
    if (then_branch == NULL) return NULL;

    CevExpr *else_branch = NULL;
    if (match(p, TOK_KW_ELSE)) {
        if (cur(p)->kind == TOK_KW_IF) {
            else_branch = parse_if_expr(p);
        } else if (cur(p)->kind == TOK_LBRACE) {
            else_branch = parse_block(p);
        } else {
            else_branch = parse_expr(p);
        }
        if (else_branch == NULL) return NULL;
    }

    CevExpr *node = alloc_node(p, sizeof(CevExpr));
    if (node == NULL) return NULL;
    node->kind = EXPR_IF;
    node->span = span_cover(if_tok->span,
                            else_branch != NULL ? else_branch->span : then_branch->span);
    node->as.if_expr.cond = cond;
    node->as.if_expr.then_branch = then_branch;
    node->as.if_expr.else_branch = else_branch;
    return node;
}

static bool is_switch_bound_start(Parser *p) {
    const CevToken *t = cur(p);
    if (t->kind == TOK_INT_LIT || t->kind == TOK_CHAR_LIT || t->kind == TOK_IDENT) {
        return true;
    }
    if (t->kind == TOK_MINUS && peek(p, 1u)->kind == TOK_INT_LIT && is_adjacent(t, peek(p, 1u))) {
        return true;
    }
    if (t->kind == TOK_FLOAT_LIT || (t->kind == TOK_MINUS && peek(p, 1u)->kind == TOK_FLOAT_LIT)) {
        return true;
    }
    if (t->kind == TOK_DOT) {
        return true;
    }
    return false;
}

static CevExpr *parse_switch_bound_expr(Parser *p) {
    const CevToken *t = cur(p);
    if (t->kind == TOK_FLOAT_LIT ||
        (t->kind == TOK_MINUS && peek(p, 1u)->kind == TOK_FLOAT_LIT)) {
        cev_diag_errorf(p->diags, t->span,
                        "floating-point literals are not allowed in switch case patterns");
        return NULL;
    }
    if (t->kind == TOK_DOT) {
        cev_diag_errorf(p->diags, t->span,
                        "enum variant ranges are not allowed in switch case patterns");
        return NULL;
    }
    if (t->kind == TOK_INT_LIT || t->kind == TOK_CHAR_LIT ||
        (t->kind == TOK_MINUS && peek(p, 1u)->kind == TOK_INT_LIT && is_adjacent(t, peek(p, 1u)))) {
        CevExpr *lit = parse_primary(p);
        if (lit == NULL) return NULL;
        if (lit->kind != EXPR_INT && lit->kind != EXPR_CHAR) {
            cev_diag_errorf(p->diags, lit->span,
                            "expected integer, character, or constant bound in switch range pattern");
            return NULL;
        }
        return lit;
    }
    if (t->kind == TOK_IDENT) {
        const CevToken *id = advance(p);
        CevExpr *base = alloc_node(p, sizeof(CevExpr));
        if (base == NULL) return NULL;
        base->kind = EXPR_IDENT;
        base->span = id->span;
        base->as.ident.name = id->text;
        if (cur(p)->kind == TOK_DOT && peek(p, 1u)->kind == TOK_IDENT) {
            advance(p);
            const CevToken *fld = advance(p);
            CevExpr *fe = alloc_node(p, sizeof(CevExpr));
            if (fe == NULL) return NULL;
            fe->kind = EXPR_POSTFIX_FIELD;
            fe->span = span_cover(id->span, fld->span);
            fe->as.field.target = base;
            fe->as.field.field = fld->text;
            return fe;
        }
        return base;
    }
    cev_diag_errorf(p->diags, t->span,
                    "expected integer, character, or constant bound in switch range pattern");
    return NULL;
}

static bool parse_switch_pat_rec(Parser *p, CevSwitchPat *out, bool in_nested, size_t depth) {
    memset(out, 0, sizeof(*out));
    if (depth > 64u) {
        cev_diag_errorf(p->diags, cur(p)->span, "switch pattern nesting depth exceeded (64)");
        return false;
    }
    const CevToken *t = cur(p);
    CevSpan start_span = t->span;
    CevSpan end_span = t->span;

    /* Tuple or parenthesized pattern: (), (p0,), (p0, p1, ...), or (p0) */
    if (t->kind == TOK_LPAREN) {
        advance(p);
        if (match(p, TOK_RPAREN)) {
            out->kind = SPAT_TUPLE;
            out->elems = NULL;
            out->elem_count = 0u;
            out->span = span_cover(start_span, prev_tok(p)->span);
            return true;
        }
        size_t cap = 4u;
        size_t count = 0u;
        CevSwitchPat *elems = alloc_node(p, cap * sizeof(CevSwitchPat));
        if (elems == NULL) return false;
        bool saw_comma = false;
        for (;;) {
            if (count == cap) {
                size_t ncap = cap * 2u;
                CevSwitchPat *ne = alloc_node(p, ncap * sizeof(CevSwitchPat));
                if (ne == NULL) return false;
                memcpy(ne, elems, count * sizeof(CevSwitchPat));
                elems = ne;
                cap = ncap;
            }
            if (!parse_switch_pat_rec(p, &elems[count], true, depth + 1u)) {
                return false;
            }
            count++;
            if (match(p, TOK_COMMA)) {
                saw_comma = true;
                if (cur(p)->kind == TOK_RPAREN) {
                    break;
                }
                continue;
            }
            break;
        }
        if (!expect(p, TOK_RPAREN, "')' after tuple pattern")) {
            return false;
        }
        CevSpan close_span = prev_tok(p)->span;
        if (count == 1u && !saw_comma) {
            *out = elems[0];
            out->span = span_cover(start_span, close_span);
            return true;
        }
        out->kind = SPAT_TUPLE;
        out->elems = elems;
        out->elem_count = count;
        out->span = span_cover(start_span, close_span);
        return true;
    }

    /* Open-lower range pattern: ..hi or ..=hi */
    if (t->kind == TOK_DOT_DOT || t->kind == TOK_DOT_DOT_EQ) {
        bool inc = (t->kind == TOK_DOT_DOT_EQ);
        advance(p);
        CevExpr *hi = parse_switch_bound_expr(p);
        if (hi == NULL) return false;
        out->kind = SPAT_RANGE;
        out->range_lo = NULL;
        out->range_hi = hi;
        out->range_inclusive = inc;
        out->span = span_cover(start_span, hi->span);
        return true;
    }

    /* Enum variant (.V or E.V or pkg.E.V), wildcard (_), binding (x / x.&), or const/range */
    if (t->kind == TOK_DOT) {
        advance(p);
        const CevToken *vtok = cur(p);
        if (vtok->kind != TOK_IDENT || !is_adjacent(t, vtok)) {
            cev_diag_errorf(p->diags, vtok->span,
                            "expected variant identifier immediately after '.'");
            return false;
        }
        advance(p);
        out->kind = SPAT_ENUM_VARIANT;
        out->has_type_name = false;
        out->variant_name = vtok->text;
        end_span = vtok->span;
        if (match(p, TOK_LPAREN)) {
            CevSwitchPat *sub = alloc_node(p, sizeof(CevSwitchPat));
            if (sub == NULL) return false;
            if (!parse_switch_pat_rec(p, sub, true, depth + 1u)) {
                return false;
            }
            if (!expect(p, TOK_RPAREN, "')' after switch pattern")) {
                return false;
            }
            end_span = prev_tok(p)->span;
            out->payload_pat = sub;
            /* Mirror flat single-level bindings for legacy fast-path & diagnostics. */
            if (sub->kind == SPAT_WILDCARD) {
                out->bind_kind = SBIND_DISCARD;
            } else if (sub->kind == SPAT_BIND) {
                out->bind_kind = sub->bind_kind;
                out->bind_name = sub->bind_name;
                out->bind_span = sub->bind_span;
            }
        }
        if (cur(p)->kind == TOK_DOT_DOT || cur(p)->kind == TOK_DOT_DOT_EQ) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "enum variant ranges are not allowed in switch case patterns");
            return false;
        }
        out->span = span_cover(start_span, end_span);
        return true;
    }

    if (t->kind == TOK_KW_NULL) {
        advance(p);
        out->kind = SPAT_NULL;
        out->span = t->span;
        return true;
    }

    if (t->kind == TOK_KW_TRUE || t->kind == TOK_KW_FALSE) {
        advance(p);
        CevExpr *be = alloc_node(p, sizeof(CevExpr));
        if (be == NULL) return NULL != NULL;
        be->kind = EXPR_BOOL;
        be->span = t->span;
        be->as.bool_lit.value = (t->kind == TOK_KW_TRUE);
        out->kind = SPAT_EXPR;
        out->lit_expr = be;
        out->span = t->span;
        return true;
    }

    if (t->kind == TOK_FLOAT_LIT ||
        (t->kind == TOK_MINUS && peek(p, 1u)->kind == TOK_FLOAT_LIT)) {
        cev_diag_errorf(p->diags, t->span,
                        "floating-point literals are not allowed in switch case patterns");
        return false;
    }

    if (t->kind == TOK_INT_LIT || t->kind == TOK_CHAR_LIT ||
        (t->kind == TOK_MINUS && peek(p, 1u)->kind == TOK_INT_LIT &&
         is_adjacent(t, peek(p, 1u)))) {
        CevExpr *lit = parse_primary(p);
        if (lit == NULL) return false;
        if (lit->kind != EXPR_INT && lit->kind != EXPR_CHAR) {
            cev_diag_errorf(p->diags, lit->span,
                            "expected integer or character literal in switch case");
            return false;
        }
        if (cur(p)->kind == TOK_DOT_DOT || cur(p)->kind == TOK_DOT_DOT_EQ) {
            const CevToken *rop = advance(p);
            bool inc = (rop->kind == TOK_DOT_DOT_EQ);
            CevExpr *hi = NULL;
            if (is_switch_bound_start(p)) {
                hi = parse_switch_bound_expr(p);
                if (hi == NULL) return false;
            } else if (inc) {
                cev_diag_errorf(p->diags, rop->span,
                                "inclusive range '..=' requires an upper bound");
                return false;
            }
            out->kind = SPAT_RANGE;
            out->range_lo = lit;
            out->range_hi = hi;
            out->range_inclusive = inc;
            out->span = span_cover(start_span, hi != NULL ? hi->span : rop->span);
            return true;
        }
        out->kind = SPAT_EXPR;
        out->lit_expr = lit;
        out->span = lit->span;
        return true;
    }

    if (t->kind == TOK_IDENT) {
        if (cev_str_eq_cstr(t->text, "_")) {
            advance(p);
            if (cur(p)->kind == TOK_DOT_AMP) {
                cev_diag_errorf(p->diags, cur(p)->span,
                                "cannot take pointer binding '.&' on wildcard '_'");
                return false;
            }
            out->kind = SPAT_WILDCARD;
            out->span = t->span;
            return true;
        }

        /* Pointer binding: x.& */
        if (peek(p, 1u)->kind == TOK_DOT_AMP) {
            const CevToken *btok = advance(p);
            if (!is_adjacent(btok, cur(p))) {
                cev_diag_errorf(p->diags, cur(p)->span,
                                "whitespace is not allowed before '.&' in switch binding");
                return false;
            }
            const CevToken *amp = advance(p);
            out->kind = SPAT_BIND;
            out->bind_kind = SBIND_PTR;
            out->bind_name = btok->text;
            out->bind_span = span_cover(btok->span, amp->span);
            out->span = out->bind_span;
            return true;
        }

        /* Qualified enum variant (E.V / pkg.E.V) or package-qualified const (pkg.CONST) / range */
        if (peek(p, 1u)->kind == TOK_DOT) {
            advance(p); /* first ident */
            advance(p); /* '.' */
            const CevToken *vtok = cur(p);
            if (vtok->kind != TOK_IDENT) {
                cev_diag_errorf(p->diags, vtok->span,
                                "expected variant or constant identifier after '.' in switch case");
                return false;
            }
            advance(p);
            if (cur(p)->kind == TOK_DOT && peek(p, 1u)->kind == TOK_IDENT) {
                /* 3-segment: pkg.Enum.Variant[(sub_pat)] */
                advance(p);
                const CevToken *vtok2 = advance(p);
                out->kind = SPAT_ENUM_VARIANT;
                out->has_type_name = true;
                out->pkg_alias = t->text;
                out->type_name = vtok->text;
                out->variant_name = vtok2->text;
                end_span = vtok2->span;
                if (match(p, TOK_LPAREN)) {
                    CevSwitchPat *sub = alloc_node(p, sizeof(CevSwitchPat));
                    if (sub == NULL) return false;
                    if (!parse_switch_pat_rec(p, sub, true, depth + 1u)) return false;
                    if (!expect(p, TOK_RPAREN, "')' after switch pattern")) return false;
                    end_span = prev_tok(p)->span;
                    out->payload_pat = sub;
                    if (sub->kind == SPAT_WILDCARD) out->bind_kind = SBIND_DISCARD;
                    else if (sub->kind == SPAT_BIND) {
                        out->bind_kind = sub->bind_kind;
                        out->bind_name = sub->bind_name;
                        out->bind_span = sub->bind_span;
                    }
                }
                if (cur(p)->kind == TOK_DOT_DOT || cur(p)->kind == TOK_DOT_DOT_EQ) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "enum variant ranges are not allowed in switch case patterns");
                    return false;
                }
                out->span = span_cover(start_span, end_span);
                return true;
            }
            /* 2-segment a.b followed by .. / ..= -> pkg.CONST range */
            if (cur(p)->kind == TOK_DOT_DOT || cur(p)->kind == TOK_DOT_DOT_EQ) {
                CevExpr *base = alloc_node(p, sizeof(CevExpr));
                CevExpr *lo = alloc_node(p, sizeof(CevExpr));
                if (base == NULL || lo == NULL) return false;
                base->kind = EXPR_IDENT;
                base->span = t->span;
                base->as.ident.name = t->text;
                lo->kind = EXPR_POSTFIX_FIELD;
                lo->span = span_cover(t->span, vtok->span);
                lo->as.field.target = base;
                lo->as.field.field = vtok->text;
                const CevToken *rop = advance(p);
                bool inc = (rop->kind == TOK_DOT_DOT_EQ);
                CevExpr *hi = NULL;
                if (is_switch_bound_start(p)) {
                    hi = parse_switch_bound_expr(p);
                    if (hi == NULL) return false;
                } else if (inc) {
                    cev_diag_errorf(p->diags, rop->span,
                                    "inclusive range '..=' requires an upper bound");
                    return false;
                }
                out->kind = SPAT_RANGE;
                out->range_lo = lo;
                out->range_hi = hi;
                out->range_inclusive = inc;
                out->span = span_cover(start_span, hi != NULL ? hi->span : rop->span);
                return true;
            }
            /* 2-segment a.b[(sub_pat)]: Enum.Variant or pkg.CONST (disambiguated in sema) */
            out->kind = SPAT_ENUM_VARIANT;
            out->has_type_name = true;
            out->type_name = t->text;
            out->variant_name = vtok->text;
            end_span = vtok->span;
            if (match(p, TOK_LPAREN)) {
                CevSwitchPat *sub = alloc_node(p, sizeof(CevSwitchPat));
                if (sub == NULL) return false;
                if (!parse_switch_pat_rec(p, sub, true, depth + 1u)) return false;
                if (!expect(p, TOK_RPAREN, "')' after switch pattern")) return false;
                end_span = prev_tok(p)->span;
                out->payload_pat = sub;
                if (sub->kind == SPAT_WILDCARD) out->bind_kind = SBIND_DISCARD;
                else if (sub->kind == SPAT_BIND) {
                    out->bind_kind = sub->bind_kind;
                    out->bind_name = sub->bind_name;
                    out->bind_span = sub->bind_span;
                }
            }
            out->span = span_cover(start_span, end_span);
            return true;
        }

        /* Bare IDENT followed by .. / ..= -> const range lower bound */
        if (peek(p, 1u)->kind == TOK_DOT_DOT || peek(p, 1u)->kind == TOK_DOT_DOT_EQ) {
            const CevToken *id = advance(p);
            CevExpr *lo = alloc_node(p, sizeof(CevExpr));
            if (lo == NULL) return false;
            lo->kind = EXPR_IDENT;
            lo->span = id->span;
            lo->as.ident.name = id->text;
            const CevToken *rop = advance(p);
            bool inc = (rop->kind == TOK_DOT_DOT_EQ);
            CevExpr *hi = NULL;
            if (is_switch_bound_start(p)) {
                hi = parse_switch_bound_expr(p);
                if (hi == NULL) return false;
            } else if (inc) {
                cev_diag_errorf(p->diags, rop->span,
                                "inclusive range '..=' requires an upper bound");
                return false;
            }
            out->kind = SPAT_RANGE;
            out->range_lo = lo;
            out->range_hi = hi;
            out->range_inclusive = inc;
            out->span = span_cover(start_span, hi != NULL ? hi->span : rop->span);
            return true;
        }

        /* Plain bare IDENT: binding inside nested patterns; compile-time const at top-level. */
        const CevToken *id = advance(p);
        if (in_nested) {
            out->kind = SPAT_BIND;
            out->bind_kind = SBIND_VAL;
            out->bind_name = id->text;
            out->bind_span = id->span;
            out->span = id->span;
            return true;
        }
        CevExpr *ie = alloc_node(p, sizeof(CevExpr));
        if (ie == NULL) return false;
        ie->kind = EXPR_IDENT;
        ie->span = id->span;
        ie->as.ident.name = id->text;
        out->kind = SPAT_EXPR;
        out->lit_expr = ie;
        out->span = id->span;
        return true;
    }

    cev_diag_errorf(p->diags, t->span,
                    "expected switch pattern (enum variant, tuple, literal, range, constant, or '_')");
    return false;
}

static bool parse_switch_pat(Parser *p, CevSwitchPat *out) {
    return parse_switch_pat_rec(p, out, false, 0u);
}

static CevExpr *parse_switch_expr(Parser *p) {
    const CevToken *sw_tok = advance(p);
    if (!expect(p, TOK_LPAREN, "'(' after 'switch'")) return NULL;
    bool is_move = match(p, TOK_KW_MOVE);
    CevExpr *cond = parse_expr(p);
    if (cond == NULL) return NULL;
    if (!is_move && cond->kind == EXPR_MOVE) {
        is_move = true;
        cond = cond->as.unary.target;
    }
    if (!expect(p, TOK_RPAREN, "')' after 'switch' condition")) return NULL;
    if (!expect(p, TOK_LBRACE, "'{' after 'switch' header")) return NULL;

    size_t arm_cap = 4u;
    size_t arm_count = 0u;
    CevSwitchArm *arms = alloc_node(p, arm_cap * sizeof(CevSwitchArm));
    if (arms == NULL) return NULL;

    while (cur(p)->kind != TOK_RBRACE && cur(p)->kind != TOK_EOF) {
        const CevToken *arm_start = cur(p);
        CevSwitchArm arm;
        memset(&arm, 0, sizeof(arm));

        if (match(p, TOK_KW_ELSE)) {
            arm.is_else = true;
            if (match(p, TOK_LPAREN)) {
                const CevToken *bt = cur(p);
                if (!expect(p, TOK_IDENT, "identifier in 'else (name):'")) return NULL;
                if (!expect(p, TOK_RPAREN, "')' after 'else' binding")) return NULL;
                arm.else_has_bind = true;
                arm.else_bind_name = bt->text;
                arm.else_bind_span = bt->span;
            }
            if (!expect(p, TOK_COLON, "':' after 'else'")) return NULL;
        } else if (match(p, TOK_KW_CASE)) {
            size_t pat_cap = 4u;
            size_t pat_count = 0u;
            CevSwitchPat *pats = alloc_node(p, pat_cap * sizeof(CevSwitchPat));
            if (pats == NULL) return NULL;
            for (;;) {
                CevSwitchPat pat;
                if (!parse_switch_pat(p, &pat)) return NULL;
                if (pat_count == pat_cap) {
                    size_t new_cap = pat_cap * 2u;
                    CevSwitchPat *next_p = alloc_node(p, new_cap * sizeof(CevSwitchPat));
                    if (next_p == NULL) return NULL;
                    memcpy(next_p, pats, pat_count * sizeof(CevSwitchPat));
                    pats = next_p;
                    pat_cap = new_cap;
                }
                pats[pat_count++] = pat;
                if (match(p, TOK_COMMA)) {
                    if (cur(p)->kind == TOK_COLON) {
                        cev_diag_errorf(p->diags, cur(p)->span,
                                        "expected pattern after ',' in switch case");
                        return NULL;
                    }
                    continue;
                }
                break;
            }
            if (!expect(p, TOK_COLON, "':' after case pattern")) return NULL;
            arm.pats = pats;
            arm.pat_count = pat_count;
        } else {
            cev_diag_errorf(p->diags, cur(p)->span, "expected 'case' or 'else' in switch");
            return NULL;
        }

        CevExpr *body = NULL;
        if (cur(p)->kind == TOK_LBRACE) {
            body = parse_block(p);
        } else {
            body = parse_expr(p);
        }
        if (body == NULL) return NULL;
        arm.body = body;
        arm.span = span_cover(arm_start->span, body->span);

        if (arm_count == arm_cap) {
            size_t new_cap = arm_cap * 2u;
            CevSwitchArm *next_a = alloc_node(p, new_cap * sizeof(CevSwitchArm));
            if (next_a == NULL) return NULL;
            memcpy(next_a, arms, arm_count * sizeof(CevSwitchArm));
            arms = next_a;
            arm_cap = new_cap;
        }
        arms[arm_count++] = arm;

        if (match(p, TOK_COMMA)) {
            continue;
        }
        if (cur(p)->kind != TOK_RBRACE && body->kind != EXPR_BLOCK) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "expected ',' or '}' after switch branch expression");
            return NULL;
        }
    }

    if (arm_count == 0u) {
        cev_diag_errorf(p->diags, sw_tok->span, "switch must contain at least one branch");
        return NULL;
    }
    if (!expect(p, TOK_RBRACE, "'}' after switch")) return NULL;

    CevExpr *node = alloc_node(p, sizeof(CevExpr));
    if (node == NULL) return NULL;
    node->kind = EXPR_SWITCH;
    node->span = span_cover(sw_tok->span, prev_tok(p)->span);
    node->as.switch_expr.cond = cond;
    node->as.switch_expr.is_move = is_move;
    node->as.switch_expr.arms = arms;
    node->as.switch_expr.arm_count = arm_count;
    return node;
}

static int hex_digit_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool decode_escape_seq(Parser *p,
                              const char *s,
                              size_t len,
                              size_t *io_idx,
                              CevSpan span,
                              uint8_t *out_byte) {
    /* Consume leading backslash */
    (*io_idx)++;
    if (*io_idx >= len) {
        cev_diag_errorf(p->diags, span, "unterminated escape sequence");
        return false;
    }
    char esc = s[(*io_idx)++];
    switch (esc) {
    case 'n': *out_byte = (uint8_t)'\n'; return true;
    case 't': *out_byte = (uint8_t)'\t'; return true;
    case 'r': *out_byte = (uint8_t)'\r'; return true;
    case '0': *out_byte = 0u; return true;
    case '\\': *out_byte = (uint8_t)'\\'; return true;
    case '"': *out_byte = (uint8_t)'"'; return true;
    case '\'': *out_byte = (uint8_t)'\''; return true;
    case 'x': {
        if (*io_idx + 2u > len) {
            cev_diag_errorf(
                p->diags, span,
                "invalid hex escape sequence; expected two hex digits after '\\x'");
            return false;
        }
        int hi = hex_digit_val(s[*io_idx]);
        int lo = hex_digit_val(s[*io_idx + 1u]);
        if (hi < 0 || lo < 0) {
            cev_diag_errorf(
                p->diags, span,
                "invalid hex escape sequence; expected two hex digits after '\\x'");
            return false;
        }
        *io_idx += 2u;
        *out_byte = (uint8_t)((hi << 4) | lo);
        return true;
    }
    default: {
        unsigned char uc = (unsigned char)esc;
        cev_diag_errorf(p->diags, span, "unknown escape sequence '\\%c'",
                        (uc >= 0x20u && uc <= 0x7Eu) ? esc : '?');
        return false;
    }
    }
}

static CevExpr *parse_primary(Parser *p) {
    if (p->fatal) {
        return NULL;
    }
    const CevToken *t = cur(p);

    if (t->kind == TOK_KW_AWAIT) {
        advance(p);
        if (match(p, TOK_DOT)) {
            const CevToken *mod = cur(p);
            bool is_all = (mod->kind == TOK_IDENT && cev_str_eq_cstr(mod->text, "all"));
            bool is_any = (mod->kind == TOK_IDENT && cev_str_eq_cstr(mod->text, "any"));
            if (!is_all && !is_any) {
                cev_diag_errorf(p->diags, mod->span, "expected 'all' or 'any' after 'await.'");
                return NULL;
            }
            advance(p);
            if (!expect(p, TOK_LPAREN, "'(' after await combinator")) return NULL;
            CevExpr *stack_calls[16];
            CevExpr **calls = stack_calls;
            size_t cap = 16u;
            size_t count = 0u;
            while (cur(p)->kind != TOK_RPAREN && cur(p)->kind != TOK_EOF) {
                CevExpr *arg = parse_expr(p);
                if (arg == NULL) return NULL;
                if (count == cap) {
                    size_t ncap = cap * 2u;
                    CevExpr **nb = cev_arena_alloc(p->arena, ncap * sizeof(CevExpr *), sizeof(CevExpr *));
                    if (nb == NULL) { p->diags->oom = true; p->fatal = true; return NULL; }
                    memcpy(nb, calls, count * sizeof(CevExpr *));
                    calls = nb;
                    cap = ncap;
                }
                calls[count++] = arg;
                if (!match(p, TOK_COMMA)) break;
            }
            if (!expect(p, TOK_RPAREN, "')' after await arguments")) return NULL;
            if (count == 0u) {
                cev_diag_errorf(p->diags, t->span, "await.%s requires at least one call argument", is_all ? "all" : "any");
                return NULL;
            }
            CevExpr **stored = cev_arena_alloc(p->arena, count * sizeof(CevExpr *), sizeof(CevExpr *));
            if (stored == NULL) { p->diags->oom = true; p->fatal = true; return NULL; }
            memcpy(stored, calls, count * sizeof(CevExpr *));
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = is_all ? EXPR_AWAIT_ALL : EXPR_AWAIT_ANY;
            node->span = span_cover(t->span, prev_tok(p)->span);
            node->as.await_group.calls = stored;
            node->as.await_group.call_count = count;
            return node;
        }
        CevExpr *inner = parse_postfix(p);
        if (inner == NULL) return NULL;
        /* Re-associate trailing '!' so 'await f()!' parses as '(await f())!'. */
        CevExpr *unwrap_top = NULL;
        CevExpr *unwrap_bot = NULL;
        while (inner->kind == EXPR_POSTFIX_UNWRAP) {
            if (unwrap_top == NULL) unwrap_top = inner;
            unwrap_bot = inner;
            inner = inner->as.unary.target;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_AWAIT_SINGLE;
        node->span = span_cover(t->span, inner->span);
        node->as.await_single.expr = inner;
        if (unwrap_top != NULL) {
            unwrap_bot->as.unary.target = node;
            unwrap_top->span = span_cover(t->span, unwrap_top->span);
            return unwrap_top;
        }
        return node;
    }

    if (t->kind == TOK_MINUS) {
        const CevToken *next = peek(p, 1u);
        if ((next->kind == TOK_INT_LIT || next->kind == TOK_FLOAT_LIT) &&
            is_adjacent(t, next)) {
            advance(p);
            advance(p);
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = next->kind == TOK_INT_LIT ? EXPR_INT : EXPR_FLOAT;
            node->span = span_cover(t->span, next->span);
            node->as.num_lit.text = next->text;
            node->as.num_lit.is_neg = true;
            return node;
        }
        /* General prefix '-' expression is handled in parse_unary(); fall through to parse_unary. */
        return parse_unary(p);
    }

    if (t->kind == TOK_BANG) {
        cev_diag_errorf(p->diags, t->span, "prefix '!' is not allowed; use @not(expr)");
        return NULL;
    }

    if (t->kind == TOK_TILDE) {
        cev_diag_errorf(p->diags, t->span, "prefix '~' is not allowed; use @bnot(expr)");
        return NULL;
    }

    if (t->kind == TOK_INT_LIT || t->kind == TOK_FLOAT_LIT) {
        advance(p);
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = t->kind == TOK_INT_LIT ? EXPR_INT : EXPR_FLOAT;
        node->span = t->span;
        node->as.num_lit.text = t->text;
        node->as.num_lit.is_neg = false;
        return node;
    }

    if (t->kind == TOK_STR_LIT) {
        advance(p);
        const char *raw = t->text.ptr + 1;
        size_t inner_len = t->text.len - 2u;
        uint8_t *bytes = cev_arena_alloc(p->arena, inner_len + 1u, 1u);
        if (bytes == NULL) {
            p->diags->oom = true;
            p->fatal = true;
            return NULL;
        }
        size_t i = 0u;
        size_t out_len = 0u;
        while (i < inner_len) {
            uint8_t b = 0u;
            if (raw[i] == '\\') {
                if (!decode_escape_seq(p, raw, inner_len, &i, t->span, &b)) {
                    return NULL;
                }
            } else {
                b = (uint8_t)raw[i++];
            }
            bytes[out_len++] = b;
        }
        bytes[out_len] = 0u;

        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_STR;
        node->span = t->span;
        node->as.str_lit.text = t->text;
        node->as.str_lit.bytes = bytes;
        node->as.str_lit.byte_len = out_len;
        return node;
    }

    if (t->kind == TOK_CHAR_LIT) {
        advance(p);
        const char *raw = t->text.ptr + 1;
        size_t inner_len = t->text.len - 2u;
        if (inner_len == 0u) {
            cev_diag_errorf(p->diags, t->span, "empty character literal");
            return NULL;
        }
        size_t idx = 0u;
        uint8_t val = 0u;
        if (raw[0] == '\\') {
            if (!decode_escape_seq(p, raw, inner_len, &idx, t->span, &val)) {
                return NULL;
            }
        } else {
            val = (uint8_t)raw[0];
            idx = 1u;
        }
        if (idx != inner_len) {
            cev_diag_errorf(p->diags, t->span, "character literal must contain exactly one byte");
            return NULL;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_CHAR;
        node->span = t->span;
        node->as.char_lit.text = t->text;
        node->as.char_lit.value = val;
        return node;
    }

    if (t->kind == TOK_KW_RECEIVE) {
        advance(p);
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_RECEIVE;
        node->span = t->span;
        return node;
    }

    if (t->kind == TOK_KW_TRUE || t->kind == TOK_KW_FALSE) {
        advance(p);
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_BOOL;
        node->span = t->span;
        node->as.bool_lit.value = (t->kind == TOK_KW_TRUE);
        return node;
    }

    if (t->kind == TOK_KW_NULL) {
        advance(p);
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_NULL;
        node->span = t->span;
        return node;
    }

    if (t->kind == TOK_DOT && peek(p, 1u)->kind == TOK_IDENT) {
        advance(p); /* '.' */
        const CevToken *vname = cur(p);
        advance(p); /* variant name */
        CevExpr *arg = NULL;
        bool has_arg = false;
        CevSpan end_sp = vname->span;
        if (match(p, TOK_LPAREN)) {
            if (cur(p)->kind == TOK_RPAREN) {
                cev_diag_errorf(p->diags, cur(p)->span,
                                "expected payload expression inside '.%.*s(...)' (omit '()' for payloadless variant)",
                                (int)vname->text.len, vname->text.ptr);
                return NULL;
            }
            arg = parse_expr(p);
            if (arg == NULL) return NULL;
            if (!expect(p, TOK_RPAREN, "')' after variant payload")) {
                return NULL;
            }
            has_arg = true;
            end_sp = prev_tok(p)->span;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_DOT_VARIANT;
        node->span = span_cover(t->span, end_sp);
        node->as.dot_variant.variant_name = vname->text;
        node->as.dot_variant.arg = arg;
        node->as.dot_variant.has_arg = has_arg;
        return node;
    }

    if (t->kind == TOK_IDENT) {
        if (peek(p, 1u)->kind == TOK_COLON && peek(p, 2u)->kind == TOK_LBRACE) {
            advance(p); /* label */
            advance(p); /* ':' */
            CevExpr *blk = parse_block(p);
            if (blk == NULL) return NULL;
            blk->span = span_cover(t->span, blk->span);
            blk->as.block.has_label = true;
            blk->as.block.label = t->text;
            blk->as.block.label_span = t->span;
            return blk;
        }
        if (peek_is_call_struct_lit(p)) {
            CevType *ty = parse_type_atom(p);
            if (ty == NULL) return NULL;
            CevStructInitField *fields = NULL;
            size_t count = 0u;
            CevSpan end_sp = ty->span;
            if (!parse_struct_lit_body(p, &fields, &count, &end_sp)) return NULL;
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_STRUCT_LIT;
            node->span = span_cover(t->span, end_sp);
            node->as.struct_lit.pkg_alias = ty->as.call.pkg_alias;
            node->as.struct_lit.type_name = ty->as.call.name;
            node->as.struct_lit.type_expr = ty;
            node->as.struct_lit.fields = fields;
            node->as.struct_lit.field_count = count;
            return node;
        }
        bool is_qual_struct_lit = (peek(p, 1u)->kind == TOK_DOT &&
                                   peek(p, 2u)->kind == TOK_IDENT &&
                                   peek(p, 3u)->kind == TOK_LBRACE);
        if (peek(p, 1u)->kind == TOK_LBRACE || is_qual_struct_lit) {
            CevStr pkg_alias = {NULL, 0u};
            CevStr type_name = t->text;
            if (is_qual_struct_lit) {
                advance(p); /* pkg alias */
                advance(p); /* '.' */
                const CevToken *nt = advance(p); /* struct name */
                pkg_alias = t->text;
                type_name = nt->text;
            } else {
                advance(p); /* struct name */
            }
            CevStructInitField *fields = NULL;
            size_t count = 0u;
            CevSpan end_sp = t->span;
            if (!parse_struct_lit_body(p, &fields, &count, &end_sp)) return NULL;
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_STRUCT_LIT;
            node->span = span_cover(t->span, end_sp);
            node->as.struct_lit.pkg_alias = pkg_alias;
            node->as.struct_lit.type_name = type_name;
            node->as.struct_lit.type_expr = NULL;
            node->as.struct_lit.fields = fields;
            node->as.struct_lit.field_count = count;
            return node;
        }
        advance(p);
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_IDENT;
        node->span = t->span;
        node->as.ident.name = t->text;
        return node;
    }

    if (is_unambiguous_type_expr_start(t->kind)) {
        CevType *ty = parse_type(p);
        if (ty == NULL) return NULL;
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_TYPE_ARG;
        node->span = ty->span;
        node->as.type_query.type = ty;
        node->as.type_query.resolved_type = NULL;
        return node;
    }

    if (t->kind == TOK_LBRACKET) {
        advance(p);
        if (cur(p)->kind == TOK_RBRACKET) {
            advance(p);
            if (peek_starts_array_type_elem(p) || cur(p)->kind == TOK_LPAREN) {
                CevType *elem = parse_type_atom(p);
                if (elem == NULL) return NULL;
                CevType *arr_ty = alloc_node(p, sizeof(CevType));
                if (arr_ty == NULL) return NULL;
                arr_ty->kind = TY_ARRAY;
                arr_ty->span = span_cover(t->span, elem->span);
                arr_ty->as.array.len_expr = NULL;
                arr_ty->as.array.elem = elem;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_TYPE_ARG;
                node->span = arr_ty->span;
                node->as.type_query.type = arr_ty;
                node->as.type_query.resolved_type = NULL;
                return node;
            }
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_ARRAY_LIT;
            node->span = span_cover(t->span, prev_tok(p)->span);
            node->as.array_lit.elems = NULL;
            node->as.array_lit.elem_count = 0u;
            return node;
        }
        size_t cap = 4u;
        size_t count = 0u;
        bool had_comma = false;
        CevExpr **elems = alloc_node(p, cap * sizeof(CevExpr *));
        if (elems == NULL) return NULL;
        for (;;) {
            CevExpr *el = parse_expr(p);
            if (el == NULL) return NULL;
            if (count == cap) {
                size_t new_cap = cap * 2u;
                CevExpr **next_e = alloc_node(p, new_cap * sizeof(CevExpr *));
                if (next_e == NULL) return NULL;
                memcpy(next_e, elems, count * sizeof(CevExpr *));
                elems = next_e;
                cap = new_cap;
            }
            elems[count++] = el;
            if (match(p, TOK_COMMA)) {
                had_comma = true;
                if (cur(p)->kind == TOK_RBRACKET) break;
                continue;
            }
            break;
        }
        if (!expect(p, TOK_RBRACKET, "']' after array literal")) return NULL;
        if (count == 1u && !had_comma && peek_starts_array_type_elem(p)) {
            CevType *elem = parse_type_atom(p);
            if (elem == NULL) return NULL;
            CevType *arr_ty = alloc_node(p, sizeof(CevType));
            if (arr_ty == NULL) return NULL;
            arr_ty->kind = TY_ARRAY;
            arr_ty->span = span_cover(t->span, elem->span);
            arr_ty->as.array.len_expr = elems[0];
            arr_ty->as.array.elem = elem;
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_TYPE_ARG;
            node->span = arr_ty->span;
            node->as.type_query.type = arr_ty;
            node->as.type_query.resolved_type = NULL;
            return node;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_ARRAY_LIT;
        node->span = span_cover(t->span, prev_tok(p)->span);
        node->as.array_lit.elems = elems;
        node->as.array_lit.elem_count = count;
        return node;
    }

    if (t->kind == TOK_BUILTIN) {
        advance(p);
        if (cev_str_eq_cstr(t->text, "@emit")) {
            if (cur(p)->kind == TOK_KW_STRUCT) {
                advance(p);
                bool is_packed = false;
                bool is_opaque = false;
                CevOwnership decl_own = CEV_OWN_COPYABLE;
                CevExpr *align_expr = NULL;
                if (!parse_struct_modifiers(p, &is_packed, &is_opaque, &decl_own, &align_expr, NULL)) return NULL;
                CevStructField *fields = NULL;
                size_t fcount = 0u;
                CevStructPadding *paddings = NULL;
                size_t pcount = 0u;
                CevSpan end_sp = prev_tok(p)->span;
                if (!parse_struct_fields_body(p, &fields, &fcount, &paddings, &pcount, &end_sp)) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_EMIT_STRUCT;
                node->span = span_cover(t->span, end_sp);
                node->as.emit_struct.is_packed = is_packed;
                node->as.emit_struct.is_opaque = is_opaque;
                node->as.emit_struct.declared_ownership = decl_own;
                node->as.emit_struct.align_expr = align_expr;
                node->as.emit_struct.fields = fields;
                node->as.emit_struct.field_count = fcount;
                node->as.emit_struct.paddings = paddings;
                node->as.emit_struct.padding_count = pcount;
                return node;
            }
            if (cur(p)->kind == TOK_KW_ENUM) {
                const CevToken *ekw = advance(p);
                bool is_opaque = false;
                CevOwnership decl_own = CEV_OWN_COPYABLE;
                if (!parse_enum_modifiers(p, &is_opaque, &decl_own, NULL)) return NULL;
                CevType *tag_ty = NULL;
                if (match(p, TOK_COLON)) {
                    tag_ty = parse_type(p);
                    if (tag_ty == NULL) return NULL;
                }
                CevEnumVariant *variants = NULL;
                size_t vcount = 0u;
                CevSpan end_sp = ekw->span;
                if (!parse_enum_variants_body(p, ekw->span, "@emit enum", cev_str_from("", 0u),
                                              &variants, &vcount, &end_sp)) {
                    return NULL;
                }
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_EMIT_ENUM;
                node->span = span_cover(t->span, end_sp);
                node->as.emit_enum.is_opaque = is_opaque;
                node->as.emit_enum.declared_ownership = decl_own;
                node->as.emit_enum.tag_type = tag_ty;
                node->as.emit_enum.variants = variants;
                node->as.emit_enum.variant_count = vcount;
                return node;
            }
            cev_diag_errorf(p->diags, cur(p)->span,
                            "expected 'struct' or 'enum' after '@emit'");
            return NULL;
        }
        if (cev_str_eq_cstr(t->text, "@size") ||
            cev_str_eq_cstr(t->text, "@align") ||
            cev_str_eq_cstr(t->text, "@type_node") ||
            cev_str_eq_cstr(t->text, "@ownership_of")) {
            bool is_align = cev_str_eq_cstr(t->text, "@align");
            bool is_type = cev_str_eq_cstr(t->text, "@type_node");
            bool is_own = cev_str_eq_cstr(t->text, "@ownership_of");
            const char *lp_msg = is_own ? "'(' after '@ownership_of'"
                                        : (is_type ? "'(' after '@type_node'"
                                                   : (is_align ? "'(' after '@align'" : "'(' after '@size'"));
            const char *rp_msg = is_own ? "')' after '@ownership_of' type"
                                        : (is_type ? "')' after '@type_node' type"
                                                   : (is_align ? "')' after '@align' type" : "')' after '@size' type"));
            if (!expect(p, TOK_LPAREN, lp_msg)) {
                return NULL;
            }
            CevType *ty = parse_type(p);
            if (ty == NULL) return NULL;
            if (!expect(p, TOK_RPAREN, rp_msg)) {
                return NULL;
            }
            if (is_type) {
                p->uses_reflect = true;
            }
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = is_own ? EXPR_TYPE_OWNERSHIP
                                : (is_type ? EXPR_TYPE_INFO : (is_align ? EXPR_TYPE_ALIGN : EXPR_TYPE_SIZE));
            node->span = span_cover(t->span, prev_tok(p)->span);
            node->as.type_query.type = ty;
            node->as.type_query.resolved_type = NULL;
            return node;
        }
        if (is_postfix_only_builtin_bare(t->text)) {
            cev_diag_errorf(
                p->diags, t->span,
                "builtin '%.*s' must be written in postfix form (e.g. expr.%.*s)",
                (int)t->text.len, t->text.ptr,
                (int)t->text.len, t->text.ptr);
            return NULL;
        }
        if (!is_prefix_builtin(t->text)) {
            cev_diag_errorf(p->diags, t->span, "unknown prefix builtin '%.*s'",
                            (int)t->text.len, t->text.ptr);
            return NULL;
        }
        size_t arg_count = 0u;
        CevSpan end_span = t->span;
        size_t err_before = p->diags->count;
        CevExpr **args = parse_arg_list(p, &arg_count, &end_span);
        if (p->diags->count > err_before || p->fatal) {
            return NULL;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_BUILTIN_CALL;
        node->span = span_cover(t->span, end_span);
        node->as.builtin.name = t->text;
        node->as.builtin.args = args;
        node->as.builtin.arg_count = arg_count;
        return node;
    }

    if (t->kind == TOK_LPAREN) {
        advance(p);
        if (cur(p)->kind == TOK_RPAREN) {
            advance(p);
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_TUPLE_LIT;
            node->span = span_cover(t->span, prev_tok(p)->span);
            node->as.tuple_lit.elems = NULL;
            node->as.tuple_lit.elem_count = 0u;
            return node;
        }
        CevExpr *first = parse_expr(p);
        if (first == NULL) return NULL;
        if (cur(p)->kind == TOK_RPAREN) {
            advance(p);
            first->span = span_cover(t->span, prev_tok(p)->span);
            return first;
        }
        if (!expect(p, TOK_COMMA, "',' or ')' in tuple/parenthesized expression")) {
            return NULL;
        }
        size_t cap = 4u;
        size_t count = 1u;
        CevExpr **elems = alloc_node(p, cap * sizeof(CevExpr *));
        if (elems == NULL) return NULL;
        elems[0] = first;
        while (cur(p)->kind != TOK_RPAREN && cur(p)->kind != TOK_EOF) {
            CevExpr *el = parse_expr(p);
            if (el == NULL) return NULL;
            if (count == cap) {
                size_t new_cap = cap * 2u;
                CevExpr **ne = alloc_node(p, new_cap * sizeof(CevExpr *));
                if (ne == NULL) return NULL;
                memcpy(ne, elems, count * sizeof(CevExpr *));
                elems = ne;
                cap = new_cap;
            }
            elems[count++] = el;
            if (match(p, TOK_COMMA)) {
                continue;
            }
            break;
        }
        if (!expect(p, TOK_RPAREN, "')' after tuple literal")) {
            return NULL;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_TUPLE_LIT;
        node->span = span_cover(t->span, prev_tok(p)->span);
        node->as.tuple_lit.elems = elems;
        node->as.tuple_lit.elem_count = count;
        return node;
    }

    if (t->kind == TOK_KW_IF) {
        return parse_if_expr(p);
    }

    if (t->kind == TOK_KW_SWITCH) {
        return parse_switch_expr(p);
    }

    if (t->kind == TOK_LBRACE) {
        return parse_block(p);
    }

    cev_diag_errorf(p->diags, t->span, "expected expression, got '%s'",
                    cev_token_kind_name(t->kind));
    return NULL;
}

static bool is_postfix_token(CevTokenKind k) {
    return k == TOK_DOT_STAR || k == TOK_DOT_AMP || k == TOK_DOT_AT ||
           k == TOK_DOT_QUESTION || k == TOK_BANG || k == TOK_LBRACKET || k == TOK_DOT ||
           k == TOK_LPAREN;
}

static CevExpr *parse_postfix(Parser *p) {
    CevExpr *expr = parse_primary(p);
    if (expr == NULL) {
        return NULL;
    }

    for (;;) {
        const CevToken *anchor = prev_tok(p);
        const CevToken *t = cur(p);
        if (!is_postfix_token(t->kind)) {
            break;
        }

        if (!is_adjacent(anchor, t)) {
            cev_diag_errorf(p->diags, t->span,
                            "whitespace is not allowed inside a postfix unary chain before '%s'",
                            cev_token_kind_name(t->kind));
            return NULL;
        }

        if (t->kind == TOK_DOT_STAR || t->kind == TOK_DOT_AMP ||
            t->kind == TOK_BANG || t->kind == TOK_DOT_QUESTION) {
            advance(p);
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            if (t->kind == TOK_DOT_STAR) node->kind = EXPR_POSTFIX_DEREF;
            else if (t->kind == TOK_DOT_AMP) node->kind = EXPR_POSTFIX_ADDR;
            else if (t->kind == TOK_DOT_QUESTION) node->kind = EXPR_POSTFIX_OPT_UNWRAP;
            else node->kind = EXPR_POSTFIX_UNWRAP;
            node->span = span_cover(expr->span, t->span);
            node->as.unary.target = expr;
            expr = node;
            continue;
        }

        if (t->kind == TOK_LBRACKET) {
            advance(p);
            if (cur(p)->kind == TOK_DOT_DOT) {
                advance(p);
                CevExpr *hi = NULL;
                if (cur(p)->kind != TOK_RBRACKET) {
                    hi = parse_expr(p);
                    if (hi == NULL) return NULL;
                }
                if (!expect(p, TOK_RBRACKET, "']'")) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_SLICE;
                node->span = span_cover(expr->span, prev_tok(p)->span);
                node->as.slice.target = expr;
                node->as.slice.lo = NULL;
                node->as.slice.hi = hi;
                expr = node;
                continue;
            }
            CevExpr *index = parse_expr(p);
            if (index == NULL) return NULL;
            if (match(p, TOK_DOT_DOT)) {
                CevExpr *hi = NULL;
                if (cur(p)->kind != TOK_RBRACKET) {
                    hi = parse_expr(p);
                    if (hi == NULL) return NULL;
                }
                if (!expect(p, TOK_RBRACKET, "']'")) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_SLICE;
                node->span = span_cover(expr->span, prev_tok(p)->span);
                node->as.slice.target = expr;
                node->as.slice.lo = index;
                node->as.slice.hi = hi;
                expr = node;
                continue;
            }
            if (!expect(p, TOK_RBRACKET, "']'")) return NULL;
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_POSTFIX_INDEX;
            node->span = span_cover(expr->span, prev_tok(p)->span);
            node->as.index.target = expr;
            node->as.index.index = index;
            expr = node;
            continue;
        }

        if (t->kind == TOK_DOT) {
            advance(p);
            const CevToken *fld = cur(p);
            if (fld->kind == TOK_IDENT && is_adjacent(t, fld)) {
                advance(p);
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_FIELD;
                node->span = span_cover(expr->span, fld->span);
                node->as.field.target = expr;
                node->as.field.field = fld->text;
                expr = node;
                continue;
            }
            if (fld->kind == TOK_INT_LIT && is_adjacent(t, fld)) {
                size_t idx = 0u;
                bool ok_idx = (fld->text.len > 0u);
                for (size_t k = 0u; k < fld->text.len && ok_idx; k++) {
                    char ch = fld->text.ptr[k];
                    if (ch < '0' || ch > '9') {
                        ok_idx = false;
                        break;
                    }
                    if (idx > (SIZE_MAX - (size_t)(ch - '0')) / 10u) {
                        ok_idx = false;
                        break;
                    }
                    idx = idx * 10u + (size_t)(ch - '0');
                }
                if (!ok_idx) {
                    cev_diag_errorf(p->diags, fld->span,
                                    "invalid tuple index '%.*s' (expected plain decimal index)",
                                    (int)fld->text.len, fld->text.ptr);
                    return NULL;
                }
                advance(p);
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_TUPLE_INDEX;
                node->span = span_cover(expr->span, fld->span);
                node->as.tuple_index.target = expr;
                node->as.tuple_index.index = idx;
                expr = node;
                continue;
            }
            if (fld->kind == TOK_FLOAT_LIT && is_adjacent(t, fld)) {
                /* Split nested tuple index like `t.0.1` lexed as '.' followed by FLOAT_LIT "0.1". */
                size_t dot_pos = 0u;
                bool found_dot = false;
                bool ok_pair = true;
                for (size_t k = 0u; k < fld->text.len; k++) {
                    char ch = fld->text.ptr[k];
                    if (ch == '.') {
                        if (found_dot) {
                            ok_pair = false;
                            break;
                        }
                        found_dot = true;
                        dot_pos = k;
                    } else if (ch < '0' || ch > '9') {
                        ok_pair = false;
                        break;
                    }
                }
                if (!found_dot || dot_pos == 0u || dot_pos + 1u >= fld->text.len) {
                    ok_pair = false;
                }
                size_t idx1 = 0u, idx2 = 0u;
                for (size_t k = 0u; k < dot_pos && ok_pair; k++) {
                    size_t d = (size_t)(fld->text.ptr[k] - '0');
                    if (idx1 > (SIZE_MAX - d) / 10u) { ok_pair = false; break; }
                    idx1 = idx1 * 10u + d;
                }
                for (size_t k = dot_pos + 1u; k < fld->text.len && ok_pair; k++) {
                    size_t d = (size_t)(fld->text.ptr[k] - '0');
                    if (idx2 > (SIZE_MAX - d) / 10u) { ok_pair = false; break; }
                    idx2 = idx2 * 10u + d;
                }
                if (!ok_pair) {
                    cev_diag_errorf(p->diags, fld->span,
                                    "invalid nested tuple index '%.*s'",
                                    (int)fld->text.len, fld->text.ptr);
                    return NULL;
                }
                advance(p);
                CevSpan first_span = fld->span;
                first_span.len = (uint32_t)dot_pos;
                CevExpr *n1 = alloc_node(p, sizeof(CevExpr));
                if (n1 == NULL) return NULL;
                n1->kind = EXPR_POSTFIX_TUPLE_INDEX;
                n1->span = span_cover(expr->span, first_span);
                n1->as.tuple_index.target = expr;
                n1->as.tuple_index.index = idx1;
                CevExpr *n2 = alloc_node(p, sizeof(CevExpr));
                if (n2 == NULL) return NULL;
                n2->kind = EXPR_POSTFIX_TUPLE_INDEX;
                n2->span = span_cover(expr->span, fld->span);
                n2->as.tuple_index.target = n1;
                n2->as.tuple_index.index = idx2;
                expr = n2;
                continue;
            }
            cev_diag_errorf(p->diags, fld->span, "expected field identifier or tuple index immediately after '.'");
            return NULL;
        }

        if (t->kind == TOK_DOT_AT) {
            advance(p);
            const CevToken *name = cur(p);
            if (name->kind != TOK_IDENT || !is_adjacent(t, name)) {
                cev_diag_errorf(p->diags, name->span, "expected builtin name immediately after '.@'");
                return NULL;
            }
            advance(p);

            if (is_prefix_only_name(name->text)) {
                cev_diag_errorf(
                    p->diags, name->span,
                    "'@%.*s' is a prefix builtin; write @%.*s(...)",
                    (int)name->text.len, name->text.ptr,
                    (int)name->text.len, name->text.ptr);
                return NULL;
            }

            if (cev_str_eq_cstr(name->text, "cast")) {
                if (!expect(p, TOK_LPAREN, "'(' after '.@cast'")) return NULL;
                CevType *ty = parse_type(p);
                if (ty == NULL) return NULL;
                if (!expect(p, TOK_RPAREN, "')' after cast type")) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_CAST;
                node->span = span_cover(expr->span, prev_tok(p)->span);
                node->as.cast.target = expr;
                node->as.cast.type = ty;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "size")) {
                if (cur(p)->kind == TOK_LPAREN) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "'.@size' takes no parentheses; write expr.@size");
                    return NULL;
                }
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_SIZE;
                node->span = span_cover(expr->span, name->span);
                node->as.unary.target = expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "align")) {
                if (cur(p)->kind == TOK_LPAREN) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "'.@align' takes no parentheses; write expr.@align");
                    return NULL;
                }
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_ALIGN;
                node->span = span_cover(expr->span, name->span);
                node->as.unary.target = expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "type_node")) {
                if (cur(p)->kind == TOK_LPAREN) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "'.@type_node' takes no parentheses; write expr.@type_node");
                    return NULL;
                }
                p->uses_reflect = true;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_TYPE_OF;
                node->span = span_cover(expr->span, name->span);
                node->as.unary.target = expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "type")) {
                if (cur(p)->kind == TOK_LPAREN) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "'.@type' takes no parentheses; write expr.@type");
                    return NULL;
                }
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_EXPR_TYPE;
                node->span = span_cover(expr->span, name->span);
                node->as.unary.target = expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "field")) {
                if (!expect(p, TOK_LPAREN, "'(' after '.@field'")) return NULL;
                CevExpr *name_expr = parse_expr(p);
                if (name_expr == NULL) return NULL;
                if (!expect(p, TOK_RPAREN, "')' after '.@field' field name")) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_FIELD_BY_NAME;
                node->span = span_cover(expr->span, prev_tok(p)->span);
                node->as.field_by_name.target = expr;
                node->as.field_by_name.name_expr = name_expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "tag")) {
                if (cur(p)->kind == TOK_LPAREN) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "'.@tag' takes no parentheses; write expr.@tag");
                    return NULL;
                }
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_TAG;
                node->span = span_cover(expr->span, name->span);
                node->as.unary.target = expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "ok_or")) {
                if (!expect(p, TOK_LPAREN, "'(' after '.@ok_or'")) return NULL;
                CevExpr *err_expr = parse_expr(p);
                if (err_expr == NULL) return NULL;
                if (!expect(p, TOK_RPAREN, "')' after '.@ok_or' error argument")) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_OK_OR;
                node->span = span_cover(expr->span, prev_tok(p)->span);
                node->as.ok_or.target = expr;
                node->as.ok_or.err_expr = err_expr;
                expr = node;
                continue;
            }

            if (cev_str_eq_cstr(name->text, "unwrap")) {
                if (!expect(p, TOK_LPAREN, "'(' after '.@unwrap'")) return NULL;
                if (!expect(p, TOK_RPAREN, "')' after '.@unwrap('")) return NULL;
                CevExpr *node = alloc_node(p, sizeof(CevExpr));
                if (node == NULL) return NULL;
                node->kind = EXPR_POSTFIX_RESULT_TRAP;
                node->span = span_cover(expr->span, prev_tok(p)->span);
                node->as.unary.target = expr;
                expr = node;
                continue;
            }

            cev_diag_errorf(p->diags, name->span, "unknown postfix builtin '.@%.*s'",
                            (int)name->text.len, name->text.ptr);
            return NULL;
        }

        if (t->kind == TOK_LPAREN) {
            size_t arg_count = 0u;
            CevSpan end_span = t->span;
            size_t err_before = p->diags->count;
            CevExpr **args = parse_arg_list(p, &arg_count, &end_span);
            if (p->diags->count > err_before || p->fatal) return NULL;
            CevExpr *node = alloc_node(p, sizeof(CevExpr));
            if (node == NULL) return NULL;
            node->kind = EXPR_CALL;
            node->span = span_cover(expr->span, end_span);
            node->as.call.callee = expr;
            node->as.call.args = args;
            node->as.call.arg_count = arg_count;
            expr = node;
            continue;
        }
    }

    return expr;
}

typedef enum {
    BIN_NONE = 0,
    BIN_MUL,      /* * / % */
    BIN_ADD,      /* + - */
    BIN_CMP,      /* == != < <= > >= */
    BIN_AND,      /* && */
    BIN_OR,       /* || */
    BIN_BIT_AND,  /* & */
    BIN_BIT_OR,   /* | */
    BIN_BIT_XOR,  /* ^ */
    BIN_SHIFT,    /* << >> */
    BIN_WRAP_ADD, /* +% -% */
    BIN_WRAP_MUL, /* *% */
    BIN_SAT_ADD,  /* +| -| */
    BIN_SAT_MUL   /* *| */
} BinClass;

typedef enum {
    REL_LEFT = 0,
    REL_RIGHT,
    REL_ERROR
} BinRel;

static BinClass classify_binop(CevTokenKind k) {
    switch (k) {
    case TOK_STAR:
    case TOK_SLASH:
    case TOK_PERCENT:
        return BIN_MUL;
    case TOK_PLUS:
    case TOK_MINUS:
        return BIN_ADD;
    case TOK_EQ_EQ:
    case TOK_NEQ:
    case TOK_LT:
    case TOK_LE:
    case TOK_GT:
    case TOK_GE:
        return BIN_CMP;
    case TOK_AND_AND:
        return BIN_AND;
    case TOK_OR_OR:
        return BIN_OR;
    case TOK_AMP:
        return BIN_BIT_AND;
    case TOK_PIPE:
        return BIN_BIT_OR;
    case TOK_CARET:
        return BIN_BIT_XOR;
    case TOK_SHL:
    case TOK_SHR:
        return BIN_SHIFT;
    case TOK_PLUS_WRAP:
    case TOK_MINUS_WRAP:
        return BIN_WRAP_ADD;
    case TOK_STAR_WRAP:
        return BIN_WRAP_MUL;
    case TOK_PLUS_SAT:
    case TOK_MINUS_SAT:
        return BIN_SAT_ADD;
    case TOK_STAR_SAT:
        return BIN_SAT_MUL;
    default:
        return BIN_NONE;
    }
}

static int standard_tier(BinClass c) {
    switch (c) {
    case BIN_MUL: return 4;
    case BIN_ADD: return 3;
    case BIN_CMP: return 2;
    case BIN_AND:
    case BIN_OR:
        return 1;
    default:
        return 0;
    }
}

static BinRel bin_rel(BinClass left, BinClass right) {
    if (left == right) {
        if (left == BIN_CMP || left == BIN_SHIFT) {
            return REL_ERROR;
        }
        return REL_LEFT;
    }

    int tl = standard_tier(left);
    int tr = standard_tier(right);
    if (tl > 0 && tr > 0) {
        if (tl == tr) {
            return REL_ERROR;
        }
        return tl > tr ? REL_LEFT : REL_RIGHT;
    }

    return REL_ERROR;
}

static CevExpr *make_binary(Parser *p, CevTokenKind op, CevExpr *lhs, CevExpr *rhs) {
    CevExpr *node = alloc_node(p, sizeof(CevExpr));
    if (node == NULL) return NULL;
    node->kind = EXPR_BINARY;
    node->span = span_cover(lhs->span, rhs->span);
    node->as.binary.op = op;
    node->as.binary.lhs = lhs;
    node->as.binary.rhs = rhs;
    return node;
}

static CevExpr *parse_unary(Parser *p) {
    const CevToken *t = cur(p);
    if (t->kind == TOK_KW_MOVE) {
        advance(p);
        CevExpr *operand = parse_unary(p);
        if (operand == NULL) return NULL;
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) return NULL;
        node->kind = EXPR_MOVE;
        node->span = span_cover(t->span, operand->span);
        node->as.unary.target = operand;
        return node;
    }
    if (t->kind == TOK_MINUS) {
        const CevToken *next = peek(p, 1u);
        if ((next->kind == TOK_INT_LIT || next->kind == TOK_FLOAT_LIT) &&
            is_adjacent(t, next)) {
            return parse_postfix(p);
        }
        advance(p);
        CevExpr *operand = parse_unary(p);
        if (operand == NULL) {
            return NULL;
        }
        CevExpr *node = alloc_node(p, sizeof(CevExpr));
        if (node == NULL) {
            return NULL;
        }
        CevExpr **args = cev_arena_alloc(p->arena, sizeof(CevExpr *), sizeof(void *));
        if (args == NULL) {
            p->diags->oom = true;
            return NULL;
        }
        args[0] = operand;
        node->kind = EXPR_BUILTIN_CALL;
        node->span = span_cover(t->span, operand->span);
        node->as.builtin.name = cev_str_from("@neg", 4u);
        node->as.builtin.args = args;
        node->as.builtin.arg_count = 1u;
        return node;
    }
    return parse_postfix(p);
}

static CevExpr *parse_binary(Parser *p) {
    CevExpr *first = parse_unary(p);
    if (first == NULL) {
        return NULL;
    }

    if (classify_binop(cur(p)->kind) == BIN_NONE) {
        return first;
    }

    CevExpr *vals[64];
    CevToken ops[64];
    size_t val_sp = 0u;
    size_t op_sp = 0u;
    vals[val_sp++] = first;

    while (classify_binop(cur(p)->kind) != BIN_NONE) {
        CevToken next_op = *cur(p);
        BinClass next_cls = classify_binop(next_op.kind);

        while (op_sp > 0u) {
            CevToken top_op = ops[op_sp - 1u];
            BinClass top_cls = classify_binop(top_op.kind);
            BinRel rel = bin_rel(top_cls, next_cls);

            if (rel == REL_ERROR) {
                cev_diag_errorf_note(
                    p->diags, next_op.span, top_op.span,
                    "previous unparenthesized operator here",
                    "explicit parentheses required when mixing '%s' and '%s'",
                    cev_token_kind_name(top_op.kind),
                    cev_token_kind_name(next_op.kind));
                return NULL;
            }
            if (rel == REL_RIGHT) {
                break;
            }

            CevExpr *rhs = vals[--val_sp];
            CevExpr *lhs = vals[--val_sp];
            op_sp--;
            CevExpr *combined = make_binary(p, top_op.kind, lhs, rhs);
            if (combined == NULL) return NULL;
            vals[val_sp++] = combined;
        }

        if (op_sp >= 64u || val_sp >= 64u) {
            cev_diag_errorf(p->diags, next_op.span, "expression nesting exceeds parser limit");
            return NULL;
        }

        advance(p);
        ops[op_sp++] = next_op;
        CevExpr *rhs = parse_unary(p);
        if (rhs == NULL) return NULL;
        vals[val_sp++] = rhs;
    }

    while (op_sp > 0u) {
        CevToken top_op = ops[--op_sp];
        CevExpr *rhs = vals[--val_sp];
        CevExpr *lhs = vals[--val_sp];
        CevExpr *combined = make_binary(p, top_op.kind, lhs, rhs);
        if (combined == NULL) return NULL;
        vals[val_sp++] = combined;
    }

    return vals[0];
}

static CevExpr *parse_expr(Parser *p) {
    return parse_binary(p);
}

static bool parse_destruct_pat(Parser *p, CevDestructPat *out, int depth) {
    if (depth > 64) {
        cev_diag_errorf(p->diags, cur(p)->span, "destructuring pattern nesting too deep");
        return false;
    }
    memset(out, 0, sizeof(*out));
    const CevToken *lp = cur(p);
    CevTokenKind close_tok = TOK_RPAREN;
    const char *close_msg = "')' after destructuring bindings";
    if (lp->kind == TOK_LPAREN) {
        out->kind = DESTRUCT_TUPLE;
        close_tok = TOK_RPAREN;
        close_msg = "')' after tuple destructuring bindings";
    } else if (lp->kind == TOK_LBRACE) {
        out->kind = DESTRUCT_STRUCT;
        close_tok = TOK_RBRACE;
        close_msg = "'}' after struct destructuring bindings";
    } else if (lp->kind == TOK_LBRACKET) {
        out->kind = DESTRUCT_ARRAY;
        close_tok = TOK_RBRACKET;
        close_msg = "']' after array destructuring bindings";
    } else {
        cev_diag_errorf(p->diags, lp->span, "expected '(', '{', or '[' to start destructuring pattern");
        return false;
    }
    advance(p);
    if (cur(p)->kind == close_tok) {
        advance(p);
        out->span = span_cover(lp->span, prev_tok(p)->span);
        out->elems = NULL;
        out->elem_count = 0u;
        return true;
    }
    CevDestructPat stack_b[16];
    CevDestructPat *bs = stack_b;
    size_t cap = 16u;
    size_t count = 0u;
    bool saw_comma = false;
    while (cur(p)->kind != close_tok && cur(p)->kind != TOK_EOF) {
        CevDestructPat elem;
        memset(&elem, 0, sizeof(elem));
        if (out->kind == DESTRUCT_STRUCT) {
            const CevToken *fname = cur(p);
            if (fname->kind != TOK_IDENT) {
                cev_diag_errorf(p->diags, fname->span,
                                "expected field name in struct destructuring pattern");
                return false;
            }
            advance(p);
            if (match(p, TOK_COLON)) {
                CevTokenKind nk = cur(p)->kind;
                if (nk == TOK_LPAREN || nk == TOK_LBRACE || nk == TOK_LBRACKET) {
                    if (!parse_destruct_pat(p, &elem, depth + 1)) return false;
                    elem.field_name = fname->text;
                    elem.span = span_cover(fname->span, elem.span);
                } else {
                    const CevToken *bname = cur(p);
                    if (bname->kind != TOK_IDENT) {
                        cev_diag_errorf(p->diags, bname->span,
                                        "expected binding name or nested pattern after '%.*s:'",
                                        (int)fname->text.len, fname->text.ptr);
                        return false;
                    }
                    advance(p);
                    elem.kind = DESTRUCT_LEAF;
                    elem.field_name = fname->text;
                    elem.name = bname->text;
                    elem.span = span_cover(fname->span, bname->span);
                }
            } else {
                if (fname->text.len == 1u && fname->text.ptr[0] == '_') {
                    cev_diag_errorf(p->diags, fname->span,
                                    "cannot use '_' without a field name in struct destructuring (write 'field: _')");
                    return false;
                }
                elem.kind = DESTRUCT_LEAF;
                elem.field_name = fname->text;
                elem.name = fname->text;
                elem.span = fname->span;
            }
        } else {
            CevTokenKind nk = cur(p)->kind;
            if (nk == TOK_LPAREN || nk == TOK_LBRACE || nk == TOK_LBRACKET) {
                if (!parse_destruct_pat(p, &elem, depth + 1)) return false;
            } else {
                const CevToken *bname = cur(p);
                if (bname->kind != TOK_IDENT) {
                    cev_diag_errorf(p->diags, bname->span,
                                    "expected binding name or nested pattern in destructuring declaration");
                    return false;
                }
                advance(p);
                CevType *bty = NULL;
                CevSpan end_sp = bname->span;
                if (match(p, TOK_COLON)) {
                    bty = parse_type(p);
                    if (bty == NULL) return false;
                    end_sp = bty->span;
                }
                elem.kind = DESTRUCT_LEAF;
                elem.name = bname->text;
                elem.span = span_cover(bname->span, end_sp);
                elem.type = bty;
            }
        }
        if (count == cap) {
            size_t ncap = cap * 2u;
            CevDestructPat *nb = cev_arena_alloc(p->arena, ncap * sizeof(CevDestructPat), sizeof(void *));
            if (nb == NULL) { p->diags->oom = true; p->fatal = true; return false; }
            memcpy(nb, bs, count * sizeof(CevDestructPat));
            bs = nb;
            cap = ncap;
        }
        bs[count++] = elem;
        if (match(p, TOK_COMMA)) {
            saw_comma = true;
            continue;
        }
        break;
    }
    if (!expect(p, close_tok, close_msg)) return false;
    if (out->kind == DESTRUCT_TUPLE && count == 1u && !saw_comma) {
        cev_diag_errorf(p->diags, span_cover(lp->span, prev_tok(p)->span),
                        "single-element tuple destructuring requires a trailing comma (e.g. '(x,)')");
        return false;
    }
    CevDestructPat *stored = cev_arena_alloc(p->arena, count * sizeof(CevDestructPat), sizeof(void *));
    if (stored == NULL) { p->diags->oom = true; p->fatal = true; return false; }
    memcpy(stored, bs, count * sizeof(CevDestructPat));
    out->span = span_cover(lp->span, prev_tok(p)->span);
    out->elems = stored;
    out->elem_count = count;
    return true;
}

static CevStmt *parse_var_stmt(Parser *p) {
    const CevToken *kw = advance(p);
    bool is_const = (kw->kind == TOK_KW_CONST);

    if (cur(p)->kind == TOK_LPAREN || cur(p)->kind == TOK_LBRACE || cur(p)->kind == TOK_LBRACKET) {
        CevDestructPat pat;
        if (!parse_destruct_pat(p, &pat, 0)) return NULL;
        if (!expect(p, TOK_ASSIGN, "'=' in destructuring declaration")) return NULL;
        CevExpr *init = parse_expr(p);
        if (init == NULL) return NULL;
        if (!expect(p, TOK_SEMI, "';' after destructuring declaration")) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_DESTRUCT_VAR;
        st->span = span_cover(kw->span, prev_tok(p)->span);
        st->as.destruct_var.is_const = is_const;
        st->as.destruct_var.pattern = pat;
        st->as.destruct_var.init = init;
        return st;
    }

    const CevToken *name = cur(p);
    if (name->kind != TOK_IDENT) {
        cev_diag_errorf(p->diags, name->span, "expected variable name after '%s'",
                        is_const ? "const" : "var");
        return NULL;
    }
    advance(p);

    CevType *ty = NULL;
    if (match(p, TOK_COLON)) {
        ty = parse_type(p);
        if (ty == NULL) return NULL;
    }

    CevExpr *init = NULL;
    if (match(p, TOK_ASSIGN)) {
        init = parse_expr(p);
        if (init == NULL) return NULL;
    }

    if (ty == NULL && init == NULL) {
        cev_diag_errorf(p->diags, kw->span,
                        "declaration of '%.*s' requires a type annotation or initializer",
                        (int)name->text.len, name->text.ptr);
        return NULL;
    }

    if (!expect(p, TOK_SEMI, "';' after variable declaration")) {
        return NULL;
    }

    CevStmt *st = alloc_node(p, sizeof(CevStmt));
    if (st == NULL) return NULL;
    st->kind = STMT_VAR;
    st->span = span_cover(kw->span, prev_tok(p)->span);
    st->as.var_decl.is_const = is_const;
    st->as.var_decl.name = name->text;
    st->as.var_decl.type = ty;
    st->as.var_decl.init = init;
    return st;
}

static CevTokenKind compound_assign_binop(CevTokenKind k) {
    switch (k) {
    case TOK_PLUS_EQ: return TOK_PLUS;
    case TOK_MINUS_EQ: return TOK_MINUS;
    case TOK_STAR_EQ: return TOK_STAR;
    case TOK_SLASH_EQ: return TOK_SLASH;
    case TOK_PERCENT_EQ: return TOK_PERCENT;
    case TOK_PLUS_WRAP_EQ: return TOK_PLUS_WRAP;
    case TOK_MINUS_WRAP_EQ: return TOK_MINUS_WRAP;
    case TOK_STAR_WRAP_EQ: return TOK_STAR_WRAP;
    case TOK_PLUS_SAT_EQ: return TOK_PLUS_SAT;
    case TOK_MINUS_SAT_EQ: return TOK_MINUS_SAT;
    case TOK_STAR_SAT_EQ: return TOK_STAR_SAT;
    case TOK_AMP_EQ: return TOK_AMP;
    case TOK_PIPE_EQ: return TOK_PIPE;
    case TOK_CARET_EQ: return TOK_CARET;
    case TOK_SHL_EQ: return TOK_SHL;
    case TOK_SHR_EQ: return TOK_SHR;
    default: return TOK_EOF;
    }
}

static bool expr_ends_with_block(const CevExpr *e) {
    while (e != NULL) {
        if (e->kind == EXPR_BLOCK || e->kind == EXPR_SWITCH) {
            return true;
        }
        if (e->kind == EXPR_IF) {
            e = (e->as.if_expr.else_branch != NULL)
                    ? e->as.if_expr.else_branch
                    : e->as.if_expr.then_branch;
            continue;
        }
        return false;
    }
    return false;
}

static CevStmt *parse_stmt(Parser *p) {
    if (p->fatal) return NULL;
    const CevToken *t = cur(p);

    if (t->kind == TOK_KW_VAR || t->kind == TOK_KW_CONST) {
        return parse_var_stmt(p);
    }

    if (t->kind == TOK_KW_RETURN || t->kind == TOK_KW_REPLY) {
        bool is_reply = (t->kind == TOK_KW_REPLY);
        advance(p);
        CevExpr *val = NULL;
        if (cur(p)->kind != TOK_SEMI) {
            val = parse_expr(p);
            if (val == NULL) return NULL;
        }
        if (!expect(p, TOK_SEMI, is_reply ? "';' after reply" : "';' after return")) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = is_reply ? STMT_REPLY : STMT_RETURN;
        st->span = span_cover(t->span, prev_tok(p)->span);
        st->as.ret.value = val;
        return st;
    }

    if (t->kind == TOK_KW_DEFER || t->kind == TOK_KW_ERRDEFER) {
        bool is_err = (t->kind == TOK_KW_ERRDEFER);
        advance(p);
        CevStmt *inner = parse_stmt(p);
        if (inner == NULL) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_DEFER;
        st->span = span_cover(t->span, inner->span);
        st->as.defer_stmt.stmt = inner;
        st->as.defer_stmt.is_errdefer = is_err;
        return st;
    }

    if (t->kind == TOK_KW_SPAWN) {
        advance(p);
        CevExpr *call = parse_expr(p);
        if (call == NULL) return NULL;
        if (call->kind != EXPR_CALL) {
            cev_diag_errorf(p->diags, call->span, "expected function call after 'spawn'");
            return NULL;
        }
        if (!expect(p, TOK_SEMI, "';' after 'spawn' statement")) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_SPAWN;
        st->span = span_cover(t->span, call->span);
        st->as.spawn_stmt.call = call;
        return st;
    }

    if (t->kind == TOK_IDENT && peek(p, 1u)->kind == TOK_COLON &&
        peek(p, 2u)->kind == TOK_KW_WHILE) {
        advance(p); /* label */
        advance(p); /* ':' */
        advance(p); /* 'while' */
        if (!expect(p, TOK_LPAREN, "'(' after 'while'")) return NULL;
        CevExpr *cond = parse_expr(p);
        if (cond == NULL) return NULL;
        if (!expect(p, TOK_RPAREN, "')' after 'while' condition")) return NULL;
        CevExpr *body = parse_block(p);
        if (body == NULL) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_WHILE;
        st->span = span_cover(t->span, body->span);
        st->as.while_stmt.cond = cond;
        st->as.while_stmt.body = body;
        st->as.while_stmt.has_label = true;
        st->as.while_stmt.label = t->text;
        st->as.while_stmt.label_span = t->span;
        return st;
    }

    if (t->kind == TOK_KW_WHILE) {
        advance(p);
        if (!expect(p, TOK_LPAREN, "'(' after 'while'")) return NULL;
        CevExpr *cond = parse_expr(p);
        if (cond == NULL) return NULL;
        if (!expect(p, TOK_RPAREN, "')' after 'while' condition")) return NULL;
        CevExpr *body = parse_block(p);
        if (body == NULL) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_WHILE;
        st->span = span_cover(t->span, body->span);
        st->as.while_stmt.cond = cond;
        st->as.while_stmt.body = body;
        return st;
    }

    if ((t->kind == TOK_KW_FOR) ||
        (t->kind == TOK_IDENT && peek(p, 1u)->kind == TOK_COLON &&
         peek(p, 2u)->kind == TOK_KW_FOR)) {
        bool has_label = false;
        CevStr label = { NULL, 0u };
        CevSpan label_span = t->span;
        if (t->kind == TOK_IDENT) {
            has_label = true;
            label = t->text;
            label_span = t->span;
            advance(p); /* label */
            advance(p); /* ':' */
        }
        advance(p); /* 'for' */
        if (!expect(p, TOK_LPAREN, "'(' after 'for'")) return NULL;

        const CevToken *first = cur(p);
        if (first->kind != TOK_IDENT) {
            cev_diag_errorf(p->diags, first->span, "expected loop binding identifier in 'for'");
            return NULL;
        }
        advance(p);

        bool has_index = false;
        CevStr idx_name = { NULL, 0u };
        CevSpan idx_span = first->span;
        CevStr val_name = first->text;
        CevSpan val_span = first->span;
        bool val_by_ptr = false;

        if (match(p, TOK_COMMA)) {
            has_index = true;
            idx_name = first->text;
            idx_span = first->span;
            const CevToken *second = cur(p);
            if (second->kind != TOK_IDENT) {
                cev_diag_errorf(p->diags, second->span,
                                "expected value binding identifier after ',' in 'for'");
                return NULL;
            }
            advance(p);
            val_name = second->text;
            val_span = second->span;
        }

        if (cur(p)->kind == TOK_DOT_AMP) {
            if (!is_adjacent(prev_tok(p), cur(p))) {
                cev_diag_errorf(p->diags, cur(p)->span,
                                "postfix '.&' in 'for' binding must be adjacent to identifier");
                return NULL;
            }
            if (val_name.len == 1u && val_name.ptr[0] == '_') {
                cev_diag_errorf(p->diags, val_span,
                                "cannot apply '.&' to discard binding '_' in 'for'");
                return NULL;
            }
            advance(p);
            val_by_ptr = true;
        }

        if (!expect(p, TOK_KW_IN, "'in' after 'for' binding")) return NULL;

        CevExpr *lhs = parse_expr(p);
        if (lhs == NULL) return NULL;

        bool is_range = false;
        bool range_inclusive = false;
        CevExpr *rhs = NULL;
        if (cur(p)->kind == TOK_DOT_DOT || cur(p)->kind == TOK_DOT_DOT_EQ) {
            is_range = true;
            range_inclusive = (cur(p)->kind == TOK_DOT_DOT_EQ);
            advance(p);
            rhs = parse_expr(p);
            if (rhs == NULL) return NULL;
        }

        if (!expect(p, TOK_RPAREN, "')' after 'for' iterable")) return NULL;
        CevExpr *body = parse_block(p);
        if (body == NULL) return NULL;

        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_FOR;
        st->span = span_cover(t->span, body->span);
        st->as.for_stmt.has_index = has_index;
        st->as.for_stmt.idx_name = idx_name;
        st->as.for_stmt.idx_span = idx_span;
        st->as.for_stmt.idx_is_discard = has_index && idx_name.len == 1u && idx_name.ptr[0] == '_';
        st->as.for_stmt.val_name = val_name;
        st->as.for_stmt.val_span = val_span;
        st->as.for_stmt.val_is_discard = (val_name.len == 1u && val_name.ptr[0] == '_');
        st->as.for_stmt.val_by_ptr = val_by_ptr;
        st->as.for_stmt.is_range = is_range;
        st->as.for_stmt.range_inclusive = range_inclusive;
        if (is_range) {
            st->as.for_stmt.range_lo = lhs;
            st->as.for_stmt.range_hi = rhs;
        } else {
            st->as.for_stmt.iter_expr = lhs;
        }
        st->as.for_stmt.body = body;
        st->as.for_stmt.has_label = has_label;
        st->as.for_stmt.label = label;
        st->as.for_stmt.label_span = label_span;
        return st;
    }

    if (t->kind == TOK_KW_BREAK) {
        advance(p);
        bool has_label = false;
        CevStr label = {NULL, 0u};
        CevSpan label_span = t->span;
        if (match(p, TOK_COLON)) {
            const CevToken *ltok = cur(p);
            if (ltok->kind != TOK_IDENT || !is_adjacent(prev_tok(p), ltok)) {
                cev_diag_errorf(p->diags, ltok->span, "expected label identifier after ':'");
                return NULL;
            }
            advance(p);
            has_label = true;
            label = ltok->text;
            label_span = ltok->span;
        }
        CevExpr *val = NULL;
        if (cur(p)->kind != TOK_SEMI) {
            val = parse_expr(p);
            if (val == NULL) return NULL;
        }
        if (!expect(p, TOK_SEMI, "';' after break")) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_BREAK;
        st->span = span_cover(t->span, prev_tok(p)->span);
        st->as.brk.has_label = has_label;
        st->as.brk.label = label;
        st->as.brk.label_span = label_span;
        st->as.brk.value = val;
        return st;
    }

    if (t->kind == TOK_KW_CONTINUE) {
        advance(p);
        bool has_label = false;
        CevStr label = {NULL, 0u};
        CevSpan label_span = t->span;
        if (match(p, TOK_COLON)) {
            const CevToken *ltok = cur(p);
            if (ltok->kind != TOK_IDENT || !is_adjacent(prev_tok(p), ltok)) {
                cev_diag_errorf(p->diags, ltok->span, "expected label identifier after ':'");
                return NULL;
            }
            advance(p);
            has_label = true;
            label = ltok->text;
            label_span = ltok->span;
        }
        if (!expect(p, TOK_SEMI, "';' after continue")) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_CONTINUE;
        st->span = span_cover(t->span, prev_tok(p)->span);
        st->as.cont.has_label = has_label;
        st->as.cont.label = label;
        st->as.cont.label_span = label_span;
        return st;
    }

    if (t->kind == TOK_KW_IF || t->kind == TOK_KW_SWITCH || t->kind == TOK_LBRACE ||
        (t->kind == TOK_IDENT && peek(p, 1u)->kind == TOK_COLON && peek(p, 2u)->kind == TOK_LBRACE)) {
        CevExpr *bexpr = NULL;
        if (t->kind == TOK_KW_IF) {
            bexpr = parse_if_expr(p);
        } else if (t->kind == TOK_KW_SWITCH) {
            bexpr = parse_switch_expr(p);
        } else if (t->kind == TOK_LBRACE) {
            bexpr = parse_block(p);
        } else {
            advance(p); /* label */
            advance(p); /* ':' */
            bexpr = parse_block(p);
            if (bexpr != NULL) {
                bexpr->span = span_cover(t->span, bexpr->span);
                bexpr->as.block.has_label = true;
                bexpr->as.block.label = t->text;
                bexpr->as.block.label_span = t->span;
            }
        }
        if (bexpr == NULL) return NULL;
        if (expr_ends_with_block(bexpr)) {
            match(p, TOK_SEMI);
        } else {
            if (!expect(p, TOK_SEMI, "';' after expression")) return NULL;
        }
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_EXPR;
        st->span = bexpr->span;
        st->as.expr_stmt.expr = bexpr;
        return st;
    }

    CevExpr *expr = parse_expr(p);
    if (expr == NULL) return NULL;

    CevTokenKind cur_kind = cur(p)->kind;
    CevTokenKind compound_op = compound_assign_binop(cur_kind);
    if (cur_kind == TOK_ASSIGN || compound_op != TOK_EOF) {
        advance(p);
        CevExpr *rhs = parse_expr(p);
        if (rhs == NULL) return NULL;
        if (!expect(p, TOK_SEMI, "';' after assignment")) return NULL;
        CevStmt *st = alloc_node(p, sizeof(CevStmt));
        if (st == NULL) return NULL;
        st->kind = STMT_ASSIGN;
        st->span = span_cover(expr->span, prev_tok(p)->span);
        st->as.assign.op = (cur_kind == TOK_ASSIGN) ? TOK_ASSIGN : compound_op;
        st->as.assign.lhs = expr;
        st->as.assign.rhs = rhs;
        return st;
    }

    if (!expect(p, TOK_SEMI, "';' after expression")) return NULL;

    CevStmt *st = alloc_node(p, sizeof(CevStmt));
    if (st == NULL) return NULL;
    st->kind = STMT_EXPR;
    st->span = expr->span;
    st->as.expr_stmt.expr = expr;
    return st;
}

static void sync_stmt(Parser *p) {
    while (cur(p)->kind != TOK_EOF) {
        if (cur(p)->kind == TOK_SEMI) {
            advance(p);
            return;
        }
        if (cur(p)->kind == TOK_RBRACE) {
            return;
        }
        advance(p);
    }
}

static CevExpr *parse_block(Parser *p) {
    const CevToken *lb = cur(p);
    if (!expect(p, TOK_LBRACE, "'{'")) {
        return NULL;
    }

    size_t cap = 8u;
    size_t count = 0u;
    CevStmt **stmts = alloc_node(p, cap * sizeof(CevStmt *));
    if (stmts == NULL) return NULL;

    while (cur(p)->kind != TOK_RBRACE && cur(p)->kind != TOK_EOF) {
        CevStmt *st = parse_stmt(p);
        if (st == NULL) {
            if (p->fatal) return NULL;
            sync_stmt(p);
            continue;
        }
        if (count == cap) {
            size_t new_cap = cap * 2u;
            CevStmt **new_stmts = alloc_node(p, new_cap * sizeof(CevStmt *));
            if (new_stmts == NULL) return NULL;
            memcpy(new_stmts, stmts, count * sizeof(CevStmt *));
            stmts = new_stmts;
            cap = new_cap;
        }
        stmts[count++] = st;
    }

    if (!expect(p, TOK_RBRACE, "'}'")) {
        return NULL;
    }

    CevExpr *block = alloc_node(p, sizeof(CevExpr));
    if (block == NULL) return NULL;
    block->kind = EXPR_BLOCK;
    block->span = span_cover(lb->span, prev_tok(p)->span);
    block->as.block.stmts = stmts;
    block->as.block.stmt_count = count;
    return block;
}

static CevFnDecl *parse_fn_decl(Parser *p) {
    const CevToken *kw = cur(p);
    bool is_extern = false;
    bool is_sync = false;
    bool is_reentrant = false;
    bool is_inline = false;
    bool is_comptime = false;
    if (cur(p)->kind == TOK_KW_AWAIT) {
        cev_diag_errorf(p->diags, cur(p)->span,
                        "cannot use 'await' on non-extern function (normal 'fn' is already async; use 'extern await fn' for blocking C functions)");
        return NULL;
    }
    if (cur(p)->kind == TOK_KW_COMPTIME) {
        is_comptime = true;
        advance(p);
        if (cur(p)->kind == TOK_KW_SYNC || cur(p)->kind == TOK_KW_INLINE ||
            cur(p)->kind == TOK_KW_EXTERN || cur(p)->kind == TOK_KW_REENTRANT ||
            cur(p)->kind == TOK_KW_AWAIT) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "'comptime fn' cannot be combined with 'sync', 'inline', 'extern', 'reentrant', or 'await'");
            return NULL;
        }
    } else if (cur(p)->kind == TOK_KW_INLINE) {
        is_inline = true;
        advance(p);
        if (cur(p)->kind == TOK_KW_SYNC || cur(p)->kind == TOK_KW_EXTERN ||
            cur(p)->kind == TOK_KW_REENTRANT || cur(p)->kind == TOK_KW_AWAIT ||
            cur(p)->kind == TOK_KW_COMPTIME) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "'inline fn' cannot be combined with 'sync', 'extern', 'reentrant', 'comptime', or 'await' (it adapts to its caller context)");
            return NULL;
        }
    } else if (cur(p)->kind == TOK_KW_REENTRANT) {
        is_reentrant = true;
        advance(p);
        if (cur(p)->kind == TOK_KW_SYNC || cur(p)->kind == TOK_KW_EXTERN ||
            cur(p)->kind == TOK_KW_AWAIT || cur(p)->kind == TOK_KW_INLINE ||
            cur(p)->kind == TOK_KW_COMPTIME) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "'reentrant fn' cannot be combined with 'sync', 'extern', 'inline', 'comptime', or 'await'");
            return NULL;
        }
    } else if (cur(p)->kind == TOK_KW_EXTERN) {
        is_extern = true;
        advance(p);
        if (cur(p)->kind == TOK_KW_SYNC) {
            is_sync = true;
            advance(p);
        } else if (cur(p)->kind == TOK_KW_AWAIT) {
            is_sync = false;
            advance(p);
        } else {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "expected 'sync' or 'await' after 'extern' (use 'extern sync fn' or 'extern await fn')");
            return NULL;
        }
    } else if (cur(p)->kind == TOK_KW_SYNC) {
        is_sync = true;
        advance(p);
        if (cur(p)->kind == TOK_KW_EXTERN) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "write 'extern sync fn', not 'sync extern fn'");
            return NULL;
        }
        if (cur(p)->kind == TOK_KW_REENTRANT) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "'reentrant fn' cannot be declared 'sync'");
            return NULL;
        }
        if (cur(p)->kind == TOK_KW_INLINE) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "'inline fn' cannot be declared 'sync' (write 'inline fn'; it adapts to sync and async callers)");
            return NULL;
        }
        if (cur(p)->kind == TOK_KW_COMPTIME) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "'comptime fn' cannot be declared 'sync' (write 'comptime fn')");
            return NULL;
        }
    }
    if (!expect(p, TOK_KW_FN, "'fn'")) {
        return NULL;
    }
    const CevToken *name = cur(p);
    if (name->kind != TOK_IDENT) {
        cev_diag_errorf(p->diags, name->span, "expected function name after 'fn'");
        return NULL;
    }
    advance(p);

    if (!expect(p, TOK_LPAREN, "'(' after function name")) {
        return NULL;
    }

    size_t cap = 4u;
    size_t param_count = 0u;
    CevParam *params = NULL;
    bool has_poly_param = false;
    bool is_c_variadic = false;

    if (cur(p)->kind != TOK_RPAREN) {
        params = alloc_node(p, cap * sizeof(CevParam));
        if (params == NULL) return NULL;

        for (;;) {
            if (cur(p)->kind == TOK_ELLIPSIS) {
                const CevToken *el = advance(p);
                if (!is_extern) {
                    cev_diag_errorf(p->diags, el->span,
                                    "C variadic '...' is only allowed on 'extern sync fn' declarations");
                    return NULL;
                }
                if (param_count == 0u) {
                    cev_diag_errorf(p->diags, el->span,
                                    "C variadic 'extern sync fn' requires at least one fixed parameter before '...'");
                    return NULL;
                }
                is_c_variadic = true;
                if (match(p, TOK_COMMA)) {
                    if (cur(p)->kind != TOK_RPAREN) {
                        cev_diag_errorf(p->diags, cur(p)->span,
                                        "C variadic '...' must be the last parameter");
                        return NULL;
                    }
                }
                break;
            }
            CevStr pname_text = {NULL, 0u};
            CevSpan pstart = cur(p)->span;
            CevSpan pend = pstart;
            bool p_is_comptime = false;
            bool p_is_variadic = false;
            CevType *ptype = NULL;

            if (cur(p)->kind == TOK_KW_COMPTIME) {
                const CevToken *ctk = advance(p);
                if (!is_inline && !is_reentrant) {
                    cev_diag_errorf(p->diags, ctk->span,
                                    "'comptime' parameters are only allowed on 'inline fn' or 'reentrant fn'");
                    return NULL;
                }
                p_is_comptime = true;
                has_poly_param = true;
            }

            if (is_extern) {
                if (cur(p)->kind == TOK_IDENT && peek(p, 1u)->kind == TOK_COLON) {
                    pname_text = cur(p)->text;
                    advance(p);
                    advance(p);
                }
                ptype = parse_type(p);
                if (ptype == NULL) return NULL;
                pend = ptype->span;
            } else {
                const CevToken *pname = cur(p);
                if (pname->kind != TOK_IDENT) {
                    cev_diag_errorf(p->diags, pname->span, "expected parameter name");
                    return NULL;
                }
                pname_text = pname->text;
                pend = pname->span;
                advance(p);
                if (cur(p)->kind == TOK_ELLIPSIS) {
                    const CevToken *el = advance(p);
                    if (!is_inline) {
                        cev_diag_errorf(p->diags, el->span,
                                        "variadic tuple pack '%.*s...' is only allowed on 'inline fn'",
                                        (int)pname_text.len, pname_text.ptr);
                        return NULL;
                    }
                    if (p_is_comptime) {
                        cev_diag_errorf(p->diags, el->span,
                                        "variadic tuple pack '%.*s...' cannot be marked 'comptime'",
                                        (int)pname_text.len, pname_text.ptr);
                        return NULL;
                    }
                    p_is_variadic = true;
                    has_poly_param = true;
                    pend = el->span;
                } else if (match(p, TOK_COLON)) {
                    ptype = parse_type(p);
                    if (ptype == NULL) return NULL;
                    pend = ptype->span;
                } else if (cur(p)->kind == TOK_COMMA || cur(p)->kind == TOK_RPAREN) {
                    if (!is_inline && !is_reentrant) {
                        cev_diag_errorf(p->diags, pname->span,
                                        "untyped polymorphic parameter '%.*s' is only allowed on 'inline fn' or 'reentrant fn'",
                                        (int)pname_text.len, pname_text.ptr);
                        return NULL;
                    }
                    has_poly_param = true;
                } else {
                    cev_diag_errorf(p->diags, cur(p)->span, "expected ':' after parameter name");
                    return NULL;
                }
            }

            if (param_count == cap) {
                size_t new_cap = cap * 2u;
                CevParam *new_params = alloc_node(p, new_cap * sizeof(CevParam));
                if (new_params == NULL) return NULL;
                memcpy(new_params, params, param_count * sizeof(CevParam));
                params = new_params;
                cap = new_cap;
            }
            params[param_count].name = pname_text;
            params[param_count].type = ptype;
            params[param_count].resolved_type = NULL;
            params[param_count].local_id = 0u;
            params[param_count].is_comptime = p_is_comptime;
            params[param_count].is_variadic = p_is_variadic;
            params[param_count].span = span_cover(pstart, pend);
            param_count++;

            if (match(p, TOK_COMMA)) {
                if (cur(p)->kind == TOK_RPAREN) break;
                if (p_is_variadic) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "variadic tuple pack '%.*s...' must be the last parameter",
                                    (int)pname_text.len, pname_text.ptr);
                    return NULL;
                }
                continue;
            }
            break;
        }
    }

    if (!expect(p, TOK_RPAREN, "')' after parameter list")) {
        return NULL;
    }

    CevType *ret_ty = NULL;
    CevType *init_err_ty = NULL;
    CevType *qe_ty = NULL;
    CevType *reply_ty = NULL;
    if (is_reentrant) {
        if (match(p, TOK_BANG)) {
            init_err_ty = parse_type_atom(p);
            if (init_err_ty == NULL) return NULL;
        }
        if (!expect(p, TOK_LPAREN, "'(' for reentrant QE parameter type")) {
            return NULL;
        }
        if (cur(p)->kind != TOK_RPAREN) {
            qe_ty = parse_type(p);
            if (qe_ty == NULL) return NULL;
        }
        if (!expect(p, TOK_RPAREN, "')' after reentrant QE type")) {
            return NULL;
        }
        if (cur(p)->kind != TOK_LBRACE && cur(p)->kind != TOK_SEMI) {
            reply_ty = parse_type(p);
            if (reply_ty == NULL) return NULL;
        }
    } else if (cur(p)->kind != TOK_LBRACE && cur(p)->kind != TOK_SEMI) {
        ret_ty = parse_type(p);
        if (ret_ty == NULL) return NULL;
    }

    CevExpr *body = NULL;
    CevSpan end_span = prev_tok(p)->span;
    if (cur(p)->kind == TOK_SEMI) {
        end_span = advance(p)->span;
        if (!is_extern) {
            cev_diag_errorf(p->diags, end_span,
                            "non-extern function '%.*s' must have a body '{ ... }'",
                            (int)name->text.len, name->text.ptr);
            return NULL;
        }
        if (is_c_variadic && !is_sync) {
            cev_diag_errorf(p->diags, kw->span,
                            "C variadic '...' is only allowed on 'extern sync fn' (not 'extern await fn')");
            return NULL;
        }
    } else if (cur(p)->kind == TOK_LBRACE) {
        if (is_c_variadic) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "C variadic 'extern sync fn' cannot have a function body in Cev");
            return NULL;
        }
        if (is_extern && !is_sync) {
            cev_diag_errorf(
                p->diags, cur(p)->span,
                "exported 'extern' function definition with a body must be declared 'extern sync fn'");
            return NULL;
        }
        if (is_extern) {
            for (size_t i = 0u; i < param_count; i++) {
                if (params[i].name.len == 0u) {
                    cev_diag_errorf(p->diags, params[i].span,
                                    "parameter name is required in function definition");
                    return NULL;
                }
            }
        }
        body = parse_block(p);
        if (body == NULL) return NULL;
        end_span = body->span;
    } else {
        cev_diag_errorf(p->diags, cur(p)->span,
                        is_extern ? "expected ';' or '{' after extern function signature"
                                  : "expected '{' after function signature");
        return NULL;
    }

    CevFnDecl *fn = alloc_node(p, sizeof(CevFnDecl));
    if (fn == NULL) return NULL;
    fn->name = name->text;
    fn->is_sync = is_sync;
    fn->is_extern = is_extern;
    fn->is_c_variadic = is_c_variadic;
    fn->is_reentrant = is_reentrant;
    fn->is_inline = is_inline;
    fn->is_poly_template = (is_inline || is_reentrant) && has_poly_param;
    fn->has_inferred_ret = is_inline && has_poly_param && (ret_ty == NULL);
    fn->is_comptime = is_comptime;
    fn->requires_offload = false;
    fn->lower_as_frame = false;
    fn->params = params;
    fn->param_count = param_count;
    fn->return_type = ret_ty;
    fn->init_err_type = init_err_ty;
    fn->qe_type = qe_ty;
    fn->reply_type = reply_ty;
    fn->resolved_ret_type = NULL;
    fn->local_count = 0u;
    fn->local_types = NULL;
    fn->body = body;
    fn->span = span_cover(kw->span, end_span);
    return fn;
}

static bool parse_struct_modifiers(Parser *p,
                                   bool *out_is_packed,
                                   bool *out_is_opaque,
                                   CevOwnership *out_own,
                                   CevExpr **out_align_expr,
                                   const CevToken *opt_name_tok) {
    bool is_packed = false;
    bool is_opaque = false;
    CevOwnership own = CEV_OWN_COPYABLE;
    CevExpr *align_expr = NULL;

    if (opt_name_tok != NULL &&
        (cev_str_eq_cstr(opt_name_tok->text, "opaque") ||
         cev_str_eq_cstr(opt_name_tok->text, "noncopyable") ||
         cev_str_eq_cstr(opt_name_tok->text, "must_consume")) &&
        cur(p)->kind == TOK_IDENT) {
        cev_diag_errorf(p->diags, cur(p)->span,
                        "unexpected identifier '%.*s' after struct name '%.*s'; place '%.*s' after the struct name, e.g. 'struct %.*s %.*s { ... }'",
                        (int)cur(p)->text.len, cur(p)->text.ptr,
                        (int)opt_name_tok->text.len, opt_name_tok->text.ptr,
                        (int)opt_name_tok->text.len, opt_name_tok->text.ptr,
                        (int)cur(p)->text.len, cur(p)->text.ptr,
                        (int)opt_name_tok->text.len, opt_name_tok->text.ptr);
        return false;
    }

    for (;;) {
        const CevToken *tok = cur(p);
        if (tok->kind == TOK_LBRACE) {
            break;
        }
        if (tok->kind == TOK_LPAREN && opt_name_tok != NULL &&
            cev_str_eq_cstr(opt_name_tok->text, "align") &&
            !is_packed && align_expr == NULL) {
            cev_diag_errorf(p->diags, tok->span,
                            "missing struct name before 'align(...)'; place modifiers after the struct name, e.g. 'struct Name align(64) { ... }'");
            return false;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "packed")) {
            if (is_packed) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'packed' modifier on struct");
                return false;
            }
            is_packed = true;
            advance(p);
            continue;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "opaque")) {
            if (is_opaque) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'opaque' modifier on struct");
                return false;
            }
            is_opaque = true;
            advance(p);
            continue;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "noncopyable")) {
            if (own == CEV_OWN_NONCOPYABLE) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'noncopyable' modifier on struct");
                return false;
            }
            if (own == CEV_OWN_MUST_CONSUME) {
                cev_diag_errorf(p->diags, tok->span, "'must_consume' already implies 'noncopyable'; remove redundant 'noncopyable'");
                return false;
            }
            own = CEV_OWN_NONCOPYABLE;
            advance(p);
            continue;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "must_consume")) {
            if (own == CEV_OWN_MUST_CONSUME) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'must_consume' modifier on struct");
                return false;
            }
            if (own == CEV_OWN_NONCOPYABLE) {
                cev_diag_errorf(p->diags, tok->span, "'must_consume' already implies 'noncopyable'; remove redundant 'noncopyable'");
                return false;
            }
            own = CEV_OWN_MUST_CONSUME;
            advance(p);
            continue;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "align")) {
            if (align_expr != NULL) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'align(...)' modifier on struct");
                return false;
            }
            advance(p);
            if (!expect(p, TOK_LPAREN, "'(' after 'align' modifier")) return false;
            if (cur(p)->kind == TOK_RPAREN) {
                cev_diag_errorf(p->diags, cur(p)->span, "expected alignment expression inside 'align(...)'");
                return false;
            }
            align_expr = parse_expr(p);
            if (align_expr == NULL) return false;
            if (!expect(p, TOK_RPAREN, "')' after alignment expression")) return false;
            continue;
        }
        if (tok->kind == TOK_IDENT && opt_name_tok != NULL &&
            cev_str_eq_cstr(opt_name_tok->text, "packed") &&
            !is_packed && align_expr == NULL) {
            cev_diag_errorf(p->diags, tok->span,
                            "unexpected identifier '%.*s' after struct name 'packed'; place 'packed' after the struct name, e.g. 'struct %.*s packed { ... }'",
                            (int)tok->text.len, tok->text.ptr,
                            (int)tok->text.len, tok->text.ptr);
            return false;
        }
        break;
    }

    *out_is_packed = is_packed;
    *out_is_opaque = is_opaque;
    *out_own = own;
    *out_align_expr = align_expr;
    return true;
}

static bool parse_enum_modifiers(Parser *p,
                                 bool *out_is_opaque,
                                 CevOwnership *out_own,
                                 const CevToken *opt_name_tok) {
    bool is_opaque = false;
    CevOwnership own = CEV_OWN_COPYABLE;

    if (opt_name_tok != NULL &&
        (cev_str_eq_cstr(opt_name_tok->text, "opaque") ||
         cev_str_eq_cstr(opt_name_tok->text, "noncopyable") ||
         cev_str_eq_cstr(opt_name_tok->text, "must_consume")) &&
        cur(p)->kind == TOK_IDENT) {
        cev_diag_errorf(p->diags, cur(p)->span,
                        "unexpected identifier '%.*s' after enum name '%.*s'; place '%.*s' after the enum name",
                        (int)cur(p)->text.len, cur(p)->text.ptr,
                        (int)opt_name_tok->text.len, opt_name_tok->text.ptr,
                        (int)opt_name_tok->text.len, opt_name_tok->text.ptr);
        return false;
    }

    for (;;) {
        const CevToken *tok = cur(p);
        if (tok->kind == TOK_LBRACE || tok->kind == TOK_COLON) {
            break;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "opaque")) {
            if (is_opaque) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'opaque' modifier on enum");
                return false;
            }
            is_opaque = true;
            advance(p);
            continue;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "noncopyable")) {
            if (own == CEV_OWN_NONCOPYABLE) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'noncopyable' modifier on enum");
                return false;
            }
            if (own == CEV_OWN_MUST_CONSUME) {
                cev_diag_errorf(p->diags, tok->span, "'must_consume' already implies 'noncopyable'; remove redundant 'noncopyable'");
                return false;
            }
            own = CEV_OWN_NONCOPYABLE;
            advance(p);
            continue;
        }
        if (tok->kind == TOK_IDENT && cev_str_eq_cstr(tok->text, "must_consume")) {
            if (own == CEV_OWN_MUST_CONSUME) {
                cev_diag_errorf(p->diags, tok->span, "duplicate 'must_consume' modifier on enum");
                return false;
            }
            if (own == CEV_OWN_NONCOPYABLE) {
                cev_diag_errorf(p->diags, tok->span, "'must_consume' already implies 'noncopyable'; remove redundant 'noncopyable'");
                return false;
            }
            own = CEV_OWN_MUST_CONSUME;
            advance(p);
            continue;
        }
        break;
    }

    *out_is_opaque = is_opaque;
    *out_own = own;
    return true;
}

static bool parse_struct_fields_body(Parser *p,
                                     CevStructField **out_fields,
                                     size_t *out_count,
                                     CevStructPadding **out_paddings,
                                     size_t *out_padding_count,
                                     CevSpan *out_end_span) {
    if (!expect(p, TOK_LBRACE, "'{' before struct fields")) return false;
    size_t cap = 4u;
    size_t count = 0u;
    CevStructField *fields = NULL;
    size_t pcap = 0u;
    size_t pcount = 0u;
    CevStructPadding *paddings = NULL;
    if (cur(p)->kind != TOK_RBRACE) {
        fields = alloc_node(p, cap * sizeof(CevStructField));
        if (fields == NULL) return false;
        for (;;) {
            const CevToken *fname = cur(p);
            if (fname->kind == TOK_IDENT &&
                cev_str_eq_cstr(fname->text, "padding") &&
                peek(p, 1u)->kind == TOK_LPAREN) {
                advance(p); /* 'padding' */
                advance(p); /* '(' */
                if (cur(p)->kind == TOK_RPAREN) {
                    cev_diag_errorf(p->diags, cur(p)->span,
                                    "expected byte count expression inside 'padding(...)'");
                    return false;
                }
                CevExpr *bexpr = parse_expr(p);
                if (bexpr == NULL) return false;
                if (!expect(p, TOK_RPAREN, "')' after padding byte count")) return false;
                if (pcount == pcap) {
                    size_t new_pcap = pcap == 0u ? 4u : pcap * 2u;
                    CevStructPadding *next_p = alloc_node(p, new_pcap * sizeof(CevStructPadding));
                    if (next_p == NULL) return false;
                    if (pcount > 0u) {
                        memcpy(next_p, paddings, pcount * sizeof(CevStructPadding));
                    }
                    paddings = next_p;
                    pcap = new_pcap;
                }
                paddings[pcount].before_field = count;
                paddings[pcount].bytes_expr = bexpr;
                paddings[pcount].resolved_bytes = 0u;
                paddings[pcount].span = span_cover(fname->span, prev_tok(p)->span);
                pcount++;
                if (match(p, TOK_COMMA)) {
                    if (cur(p)->kind == TOK_RBRACE) break;
                    continue;
                }
                break;
            }
            if (fname->kind != TOK_IDENT) {
                cev_diag_errorf(p->diags, fname->span, "expected field name in struct");
                return false;
            }
            advance(p);
            if (!expect(p, TOK_COLON, "':' after field name")) return false;
            CevType *ftype = parse_type(p);
            if (ftype == NULL) return false;
            if (count == cap) {
                size_t new_cap = cap * 2u;
                CevStructField *next_f = alloc_node(p, new_cap * sizeof(CevStructField));
                if (next_f == NULL) return false;
                memcpy(next_f, fields, count * sizeof(CevStructField));
                fields = next_f;
                cap = new_cap;
            }
            fields[count].name = fname->text;
            fields[count].type = ftype;
            fields[count].resolved_type = NULL;
            fields[count].layout_offset = 0u;
            fields[count].ll_field_idx = 0u;
            fields[count].span = span_cover(fname->span, ftype->span);
            count++;
            if (match(p, TOK_COMMA)) {
                if (cur(p)->kind == TOK_RBRACE) break;
                continue;
            }
            break;
        }
    }
    if (!expect(p, TOK_RBRACE, "'}' after struct fields")) return false;
    *out_fields = fields;
    *out_count = count;
    *out_paddings = paddings;
    *out_padding_count = pcount;
    *out_end_span = prev_tok(p)->span;
    return true;
}

static CevStructDecl *parse_struct_decl(Parser *p) {
    const CevToken *kw = cur(p);
    if (!expect(p, TOK_KW_STRUCT, "'struct'")) return NULL;
    const CevToken *name = cur(p);
    if (name->kind != TOK_IDENT) {
        cev_diag_errorf(p->diags, name->span, "expected struct name after 'struct'");
        return NULL;
    }
    advance(p);
    bool is_packed = false;
    bool is_opaque = false;
    CevOwnership decl_own = CEV_OWN_COPYABLE;
    CevExpr *align_expr = NULL;
    if (!parse_struct_modifiers(p, &is_packed, &is_opaque, &decl_own, &align_expr, name)) return NULL;
    CevStructField *fields = NULL;
    size_t count = 0u;
    CevStructPadding *paddings = NULL;
    size_t pcount = 0u;
    CevSpan end_sp = name->span;
    if (!parse_struct_fields_body(p, &fields, &count, &paddings, &pcount, &end_sp)) return NULL;
    CevStructDecl *st = alloc_node(p, sizeof(CevStructDecl));
    if (st == NULL) return NULL;
    st->name = name->text;
    st->is_packed = is_packed;
    st->is_opaque = is_opaque;
    st->declared_ownership = decl_own;
    st->align_expr = align_expr;
    st->explicit_align = 0u;
    st->fields = fields;
    st->field_count = count;
    st->paddings = paddings;
    st->padding_count = pcount;
    st->resolved_type = NULL;
    st->span = span_cover(kw->span, end_sp);
    return st;
}

static bool parse_enum_variants_body(Parser *p,
                                     CevSpan kw_span,
                                     const char *err_subject,
                                     CevStr display_name,
                                     CevEnumVariant **out_variants,
                                     size_t *out_count,
                                     CevSpan *out_end_span) {
    if (!expect(p, TOK_LBRACE, "'{' after enum header")) return false;

    size_t cap = 4u;
    size_t count = 0u;
    CevEnumVariant *variants = NULL;
    if (cur(p)->kind != TOK_RBRACE) {
        variants = alloc_node(p, cap * sizeof(CevEnumVariant));
        if (variants == NULL) return false;
        for (;;) {
            const CevToken *vname = cur(p);
            if (vname->kind != TOK_IDENT) {
                cev_diag_errorf(p->diags, vname->span, "expected variant name in enum");
                return false;
            }
            advance(p);
            CevType *pay_ty = NULL;
            CevSpan vend = vname->span;
            if (match(p, TOK_COLON)) {
                pay_ty = parse_type(p);
                if (pay_ty == NULL) return false;
                vend = pay_ty->span;
            }
            CevExpr *tag_expr = NULL;
            if (match(p, TOK_ASSIGN)) {
                const CevToken *t = cur(p);
                bool is_neg = false;
                CevSpan lit_start = t->span;
                if (t->kind == TOK_MINUS) {
                    const CevToken *next = peek(p, 1u);
                    if (next->kind != TOK_INT_LIT || !is_adjacent(t, next)) {
                        cev_diag_errorf(p->diags, t->span,
                                        "expected integer literal after '=' in enum variant");
                        return false;
                    }
                    is_neg = true;
                    advance(p);
                    t = advance(p);
                } else if (t->kind == TOK_INT_LIT) {
                    advance(p);
                } else {
                    cev_diag_errorf(p->diags, t->span,
                                    "expected integer literal after '=' in enum variant");
                    return false;
                }
                tag_expr = alloc_node(p, sizeof(CevExpr));
                if (tag_expr == NULL) return false;
                tag_expr->kind = EXPR_INT;
                tag_expr->span = span_cover(lit_start, t->span);
                tag_expr->as.num_lit.text = t->text;
                tag_expr->as.num_lit.is_neg = is_neg;
                vend = tag_expr->span;
            }
            if (count == cap) {
                size_t new_cap = cap * 2u;
                CevEnumVariant *next_v = alloc_node(p, new_cap * sizeof(CevEnumVariant));
                if (next_v == NULL) return false;
                memcpy(next_v, variants, count * sizeof(CevEnumVariant));
                variants = next_v;
                cap = new_cap;
            }
            memset(&variants[count], 0, sizeof(CevEnumVariant));
            variants[count].name = vname->text;
            variants[count].payload_type = pay_ty;
            variants[count].tag_expr = tag_expr;
            variants[count].span = span_cover(vname->span, vend);
            count++;
            if (match(p, TOK_COMMA)) {
                if (cur(p)->kind == TOK_RBRACE) break;
                continue;
            }
            break;
        }
    }

    if (count == 0u) {
        if (display_name.len > 0u) {
            cev_diag_errorf(p->diags, kw_span, "%s '%.*s' must declare at least one variant",
                            err_subject, (int)display_name.len, display_name.ptr);
        } else {
            cev_diag_errorf(p->diags, kw_span, "%s must declare at least one variant",
                            err_subject);
        }
        return false;
    }
    if (!expect(p, TOK_RBRACE, "'}' after enum variants")) return false;
    *out_variants = variants;
    *out_count = count;
    *out_end_span = prev_tok(p)->span;
    return true;
}

static CevEnumDecl *parse_enum_decl(Parser *p) {
    const CevToken *kw = cur(p);
    if (!expect(p, TOK_KW_ENUM, "'enum'")) return NULL;
    const CevToken *name = cur(p);
    if (name->kind != TOK_IDENT) {
        cev_diag_errorf(p->diags, name->span, "expected enum name after 'enum'");
        return NULL;
    }
    advance(p);

    bool is_opaque = false;
    CevOwnership decl_own = CEV_OWN_COPYABLE;
    if (!parse_enum_modifiers(p, &is_opaque, &decl_own, name)) return NULL;

    CevType *tag_ty = NULL;
    if (match(p, TOK_COLON)) {
        tag_ty = parse_type(p);
        if (tag_ty == NULL) return NULL;
    }

    CevEnumVariant *variants = NULL;
    size_t count = 0u;
    CevSpan end_sp = name->span;
    if (!parse_enum_variants_body(p, kw->span, "enum", name->text, &variants, &count, &end_sp)) {
        return NULL;
    }

    CevEnumDecl *ed = alloc_node(p, sizeof(CevEnumDecl));
    if (ed == NULL) return NULL;
    ed->name = name->text;
    ed->is_opaque = is_opaque;
    ed->declared_ownership = decl_own;
    ed->tag_type = tag_ty;
    ed->resolved_tag_type = NULL;
    ed->variants = variants;
    ed->variant_count = count;
    ed->has_payload = false;
    ed->resolved_type = NULL;
    ed->span = span_cover(kw->span, end_sp);
    return ed;
}

static CevTypedefDecl *parse_typedef_decl(Parser *p) {
    const CevToken *kw = cur(p);
    if (!expect(p, TOK_KW_TYPEDEF, "'typedef'")) return NULL;
    const CevToken *name = cur(p);
    if (name->kind != TOK_IDENT) {
        cev_diag_errorf(p->diags, name->span, "expected type alias name after 'typedef'");
        return NULL;
    }
    advance(p);
    if (!expect(p, TOK_ASSIGN, "'=' after typedef name")) return NULL;
    CevType *ty = parse_type(p);
    if (ty == NULL) return NULL;
    if (!expect(p, TOK_SEMI, "';' after typedef")) return NULL;
    CevTypedefDecl *td = alloc_node(p, sizeof(CevTypedefDecl));
    if (td == NULL) return NULL;
    td->name = name->text;
    td->type = ty;
    td->resolved_type = NULL;
    td->span = span_cover(kw->span, prev_tok(p)->span);
    return td;
}

static CevGlobalDecl *parse_global_decl(Parser *p) {
    const CevToken *gkw = cur(p);
    if (!expect(p, TOK_KW_GLOBAL, "'global'")) return NULL;
    const CevToken *vkw = cur(p);
    if (vkw->kind != TOK_KW_VAR && vkw->kind != TOK_KW_CONST) {
        cev_diag_errorf(p->diags, vkw->span, "expected 'var' or 'const' after 'global'");
        return NULL;
    }
    advance(p);
    bool is_const = (vkw->kind == TOK_KW_CONST);
    const CevToken *name = cur(p);
    if (!expect(p, TOK_IDENT, "global variable name")) return NULL;

    CevType *ty = NULL;
    if (match(p, TOK_COLON)) {
        ty = parse_type(p);
        if (ty == NULL) return NULL;
    }

    CevExpr *init = NULL;
    if (match(p, TOK_ASSIGN)) {
        init = parse_expr(p);
        if (init == NULL) return NULL;
    }

    if (!expect(p, TOK_SEMI, "';' after global declaration")) return NULL;

    if (is_const && init == NULL) {
        cev_diag_errorf(p->diags, gkw->span, "'global const' declaration requires an initializer");
        return NULL;
    }
    if (!is_const && ty == NULL && init == NULL) {
        cev_diag_errorf(p->diags, gkw->span, "'global var' declaration requires a type annotation or initializer");
        return NULL;
    }

    CevGlobalDecl *gd = alloc_node(p, sizeof(CevGlobalDecl));
    if (gd == NULL) return NULL;
    gd->name = name->text;
    gd->is_const = is_const;
    gd->type = ty;
    gd->init = init;
    gd->span = gkw->span;
    return gd;
}

static bool is_toplevel_handler_tok(const CevToken *t) {
    return t->kind == TOK_IDENT && cev_str_eq_cstr(t->text, "handler");
}

static CevFnDecl *parse_handler_decl(Parser *p) {
    const CevToken *hkw = advance(p); /* contextual 'handler' */
    if (!expect(p, TOK_LPAREN, "'(' after 'handler'")) return NULL;

    CevStr pname = cev_str_from("_", 1u);
    CevSpan pspan = cur(p)->span;
    if (cur(p)->kind == TOK_IDENT && peek(p, 1u)->kind == TOK_COLON) {
        const CevToken *ntok = advance(p);
        pname = ntok->text;
        pspan = ntok->span;
        advance(p); /* ':' */
    }
    CevType *in_ty = parse_type(p);
    if (in_ty == NULL) return NULL;
    pspan = span_cover(pspan, in_ty->span);
    if (!expect(p, TOK_RPAREN, "')' after handler error type")) return NULL;

    bool is_trap = false;
    CevType *out_ty = NULL;
    CevExpr *body = NULL;
    CevSpan end_span = prev_tok(p)->span;

    if (cur(p)->kind == TOK_IDENT && cev_str_eq_cstr(cur(p)->text, "trap")) {
        const CevToken *ttok = advance(p);
        is_trap = true;
        end_span = ttok->span;
        if (match(p, TOK_SEMI)) {
            end_span = prev_tok(p)->span;
        } else if (cur(p)->kind == TOK_LBRACE) {
            body = parse_block(p);
            if (body == NULL) return NULL;
            end_span = body->span;
        } else {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "expected ';' or '{' after 'trap' in handler declaration, got '%s'",
                            cev_token_kind_name(cur(p)->kind));
            return NULL;
        }
    } else {
        out_ty = parse_type(p);
        if (out_ty == NULL) return NULL;
        if (cur(p)->kind != TOK_LBRACE) {
            cev_diag_errorf(p->diags, cur(p)->span,
                            "expected '{' for handler body, got '%s'",
                            cev_token_kind_name(cur(p)->kind));
            return NULL;
        }
        body = parse_block(p);
        if (body == NULL) return NULL;
        end_span = body->span;
    }

    CevParam *params = alloc_node(p, sizeof(CevParam));
    if (params == NULL) return NULL;
    params[0].name = pname;
    params[0].type = in_ty;
    params[0].resolved_type = NULL;
    params[0].local_id = 0u;
    params[0].span = pspan;

    CevFnDecl *fn = alloc_node(p, sizeof(CevFnDecl));
    if (fn == NULL) return NULL;
    fn->name = cev_str_from("__cev_handler", 13u);
    fn->is_pub = false;
    fn->is_sync = true;
    fn->is_extern = false;
    fn->is_reentrant = false;
    fn->is_handler = true;
    fn->is_handler_trap = is_trap;
    fn->params = params;
    fn->param_count = 1u;
    fn->return_type = out_ty;
    fn->body = body;
    fn->span = span_cover(hkw->span, end_span);
    return fn;
}

static bool is_toplevel_sync_tok(CevTokenKind k) {
    return k == TOK_EOF || k == TOK_KW_PUB || k == TOK_KW_CONST ||
           k == TOK_KW_FN || k == TOK_KW_SYNC || k == TOK_KW_INLINE ||
           k == TOK_KW_COMPTIME ||
           k == TOK_KW_REENTRANT || k == TOK_KW_EXTERN ||
           k == TOK_KW_STRUCT || k == TOK_KW_ENUM ||
           k == TOK_KW_TYPEDEF || k == TOK_KW_GLOBAL;
}

static void skip_to_toplevel_sync(Parser *p) {
    while (!is_toplevel_sync_tok(cur(p)->kind) && !is_toplevel_handler_tok(cur(p))) {
        advance(p);
    }
}

static bool parse_import_decl(Parser *p, CevImportDecl *out) {
    const CevToken *kw_const = advance(p); /* 'const' */
    const CevToken *alias = cur(p);
    if (alias->kind != TOK_IDENT) {
        cev_diag_errorf(p->diags, alias->span,
                        "expected import alias identifier after top-level 'const'");
        return false;
    }
    advance(p);
    if (!expect(p, TOK_ASSIGN, "'=' after import alias")) return false;
    if (!expect(p, TOK_KW_IMPORT, "'import' in top-level const import declaration")) return false;
    const CevToken *spec_tok = cur(p);
    if (spec_tok->kind != TOK_STR_LIT) {
        cev_diag_errorf(p->diags, spec_tok->span,
                        "expected string literal path after 'import'");
        return false;
    }
    advance(p);
    const CevToken *semi = cur(p);
    if (!expect(p, TOK_SEMI, "';' after import declaration")) return false;

    /* Strip surrounding quotes from string literal */
    CevStr raw = spec_tok->text;
    if (raw.len < 2u || raw.ptr[0] != '"' || raw.ptr[raw.len - 1u] != '"') {
        cev_diag_errorf(p->diags, spec_tok->span, "invalid import path string literal");
        return false;
    }
    CevStr inner = cev_str_from(raw.ptr + 1u, raw.len - 2u);
    if (inner.len == 0u) {
        cev_diag_errorf(p->diags, spec_tok->span, "import path cannot be empty");
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->alias = alias->text;
    out->spec = inner;
    out->span = span_cover(kw_const->span, semi->span);
    return true;
}

bool cev_parse(const CevTokenList *tokens,
               CevArena *arena,
               CevDiagList *diags,
               CevProgram *out_prog) {
    if (tokens == NULL || tokens->count == 0u || arena == NULL ||
        diags == NULL || out_prog == NULL) {
        return false;
    }

    memset(out_prog, 0, sizeof(*out_prog));

    Parser p;
    memset(&p, 0, sizeof(p));
    p.tokens = tokens->items;
    p.count = tokens->count;
    p.pos = 0u;
    p.arena = arena;
    p.diags = diags;
    p.uses_reflect = false;
    p.fatal = false;

    size_t imp_cap = 4u, imp_count = 0u;
    CevImportDecl *imports = alloc_node(&p, imp_cap * sizeof(CevImportDecl));
    size_t st_cap = 4u, st_count = 0u;
    CevStructDecl **structs = alloc_node(&p, st_cap * sizeof(CevStructDecl *));
    size_t en_cap = 4u, en_count = 0u;
    CevEnumDecl **enums = alloc_node(&p, en_cap * sizeof(CevEnumDecl *));
    size_t td_cap = 4u, td_count = 0u;
    CevTypedefDecl **typedefs = alloc_node(&p, td_cap * sizeof(CevTypedefDecl *));
    size_t gl_cap = 4u, gl_count = 0u;
    CevGlobalDecl **globals = alloc_node(&p, gl_cap * sizeof(CevGlobalDecl *));
    size_t fn_cap = 8u, fn_count = 0u, non_handler_fn_count = 0u;
    CevFnDecl **fns = alloc_node(&p, fn_cap * sizeof(CevFnDecl *));
    if (imports == NULL || structs == NULL || enums == NULL ||
        typedefs == NULL || globals == NULL || fns == NULL) return false;

    while (cur(&p)->kind != TOK_EOF) {
        bool is_pub = false;
        const CevToken *pub_tok = NULL;
        if (cur(&p)->kind == TOK_KW_PUB) {
            pub_tok = advance(&p);
            is_pub = true;
        }

        if (cur(&p)->kind == TOK_KW_CONST) {
            if (is_pub) {
                cev_diag_errorf(p.diags, pub_tok->span,
                                "import declarations cannot be marked 'pub'");
            }
            CevImportDecl imp;
            if (!parse_import_decl(&p, &imp)) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            if (imp_count == imp_cap) {
                size_t new_cap = imp_cap * 2u;
                CevImportDecl *next_i = alloc_node(&p, new_cap * sizeof(CevImportDecl));
                if (next_i == NULL) return false;
                memcpy(next_i, imports, imp_count * sizeof(CevImportDecl));
                imports = next_i;
                imp_cap = new_cap;
            }
            imports[imp_count++] = imp;
        } else if (cur(&p)->kind == TOK_KW_STRUCT) {
            CevStructDecl *st = parse_struct_decl(&p);
            if (st == NULL) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            st->is_pub = is_pub;
            if (st_count == st_cap) {
                size_t new_cap = st_cap * 2u;
                CevStructDecl **next_s = alloc_node(&p, new_cap * sizeof(CevStructDecl *));
                if (next_s == NULL) return false;
                memcpy(next_s, structs, st_count * sizeof(CevStructDecl *));
                structs = next_s;
                st_cap = new_cap;
            }
            structs[st_count++] = st;
        } else if (cur(&p)->kind == TOK_KW_ENUM) {
            CevEnumDecl *ed = parse_enum_decl(&p);
            if (ed == NULL) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            ed->is_pub = is_pub;
            if (en_count == en_cap) {
                size_t new_cap = en_cap * 2u;
                CevEnumDecl **next_e = alloc_node(&p, new_cap * sizeof(CevEnumDecl *));
                if (next_e == NULL) return false;
                memcpy(next_e, enums, en_count * sizeof(CevEnumDecl *));
                enums = next_e;
                en_cap = new_cap;
            }
            enums[en_count++] = ed;
        } else if (cur(&p)->kind == TOK_KW_TYPEDEF) {
            CevTypedefDecl *td = parse_typedef_decl(&p);
            if (td == NULL) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            td->is_pub = is_pub;
            if (td_count == td_cap) {
                size_t new_cap = td_cap * 2u;
                CevTypedefDecl **next_t = alloc_node(&p, new_cap * sizeof(CevTypedefDecl *));
                if (next_t == NULL) return false;
                memcpy(next_t, typedefs, td_count * sizeof(CevTypedefDecl *));
                typedefs = next_t;
                td_cap = new_cap;
            }
            typedefs[td_count++] = td;
        } else if (cur(&p)->kind == TOK_KW_GLOBAL) {
            CevGlobalDecl *gd = parse_global_decl(&p);
            if (gd == NULL) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            gd->is_pub = is_pub;
            if (!gd->is_const && non_handler_fn_count > 0u) {
                cev_diag_errorf(p.diags, gd->span,
                                "'global var' must appear before all function declarations");
                continue;
            }
            if (gl_count == gl_cap) {
                size_t new_cap = gl_cap * 2u;
                CevGlobalDecl **next_g = alloc_node(&p, new_cap * sizeof(CevGlobalDecl *));
                if (next_g == NULL) return false;
                memcpy(next_g, globals, gl_count * sizeof(CevGlobalDecl *));
                globals = next_g;
                gl_cap = new_cap;
            }
            globals[gl_count++] = gd;
        } else if (is_toplevel_handler_tok(cur(&p))) {
            if (is_pub) {
                cev_diag_errorf(p.diags, pub_tok->span,
                                "package error handler cannot be marked 'pub' (handlers are strictly package-private)");
            }
            CevFnDecl *fn = parse_handler_decl(&p);
            if (fn == NULL) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            if (fn_count == fn_cap) {
                size_t new_cap = fn_cap * 2u;
                CevFnDecl **new_fns = alloc_node(&p, new_cap * sizeof(CevFnDecl *));
                if (new_fns == NULL) return false;
                memcpy(new_fns, fns, fn_count * sizeof(CevFnDecl *));
                fns = new_fns;
                fn_cap = new_cap;
            }
            fns[fn_count++] = fn;
        } else {
            CevFnDecl *fn = parse_fn_decl(&p);
            if (fn == NULL) {
                if (p.fatal) return false;
                skip_to_toplevel_sync(&p);
                continue;
            }
            fn->is_pub = is_pub;
            if (fn_count == fn_cap) {
                size_t new_cap = fn_cap * 2u;
                CevFnDecl **new_fns = alloc_node(&p, new_cap * sizeof(CevFnDecl *));
                if (new_fns == NULL) return false;
                memcpy(new_fns, fns, fn_count * sizeof(CevFnDecl *));
                fns = new_fns;
                fn_cap = new_cap;
            }
            fns[fn_count++] = fn;
            non_handler_fn_count++;
        }
    }

    out_prog->imports = imports;
    out_prog->import_count = imp_count;
    out_prog->uses_reflect = p.uses_reflect;
    out_prog->structs = structs;
    out_prog->struct_count = st_count;
    out_prog->enums = enums;
    out_prog->enum_count = en_count;
    out_prog->typedefs = typedefs;
    out_prog->typedef_count = td_count;
    out_prog->globals = globals;
    out_prog->global_count = gl_count;
    out_prog->fns = fns;
    out_prog->fn_count = fn_count;
    return diags->count == 0u && !diags->oom;
}
