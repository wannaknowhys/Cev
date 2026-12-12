#include "codegen_c.h"
#include "sema.h"

#include <stdio.h>
#include <string.h>

typedef struct DeferScope DeferScope;
struct DeferScope {
    DeferScope *parent;
    const CevStmt **stmts;
    size_t count;
    size_t cap;
};

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    CevBuf *out;
    DeferScope *defers;
    const SemaType *cur_ret_type;
    size_t tmp_counter;
} Codegen;

static void emit_indent(Codegen *cg, int depth) {
    for (int i = 0; i < depth; i++) {
        cev_buf_puts(cg->out, "    ");
    }
}

static const char *c_int_suffix(const SemaType *t) {
    if (t->as.int_ty.is_size) {
        return t->as.int_ty.is_signed ? "isize" : "usize";
    }
    switch (t->as.int_ty.bits) {
    case 8: return t->as.int_ty.is_signed ? "i8" : "u8";
    case 16: return t->as.int_ty.is_signed ? "i16" : "u16";
    case 32: return t->as.int_ty.is_signed ? "i32" : "u32";
    case 64: return t->as.int_ty.is_signed ? "i64" : "u64";
    default: return "i32";
    }
}

static const char *c_scalar_base(const SemaType *t) {
    switch (t->kind) {
    case STY_VOID: return "void";
    case STY_BOOL: return "bool";
    case STY_STR: return "cev_str_t";
    case STY_INT:
        if (t->as.int_ty.is_size) {
            return t->as.int_ty.is_signed ? "intptr_t" : "uintptr_t";
        }
        switch (t->as.int_ty.bits) {
        case 8: return t->as.int_ty.is_signed ? "int8_t" : "uint8_t";
        case 16: return t->as.int_ty.is_signed ? "int16_t" : "uint16_t";
        case 32: return t->as.int_ty.is_signed ? "int32_t" : "uint32_t";
        case 64: return t->as.int_ty.is_signed ? "int64_t" : "uint64_t";
        default: return "int32_t";
        }
    case STY_FLOAT:
        return t->as.float_ty.bits == 32u ? "float" : "double";
    default:
        return "void";
    }
}

static void emit_c_declarator(CevBuf *out,
                              const SemaType *t,
                              const char *name,
                              bool outer_const) {
    const SemaType *layers[32];
    bool layer_const[32];
    size_t n = 0u;

    const SemaType *cur = t;
    bool prop_const = outer_const;
    while (cur != NULL && n < 32u) {
        bool c = cur->is_const || prop_const;
        layers[n] = cur;
        layer_const[n] = c;
        n++;
        if (cur->kind == STY_PTR) {
            cur = cur->as.ptr.inner;
            prop_const = false; /* pointer stop */
        } else if (cur->kind == STY_ARRAY) {
            cur = cur->as.array.elem;
            prop_const = c; /* inline array propagation */
        } else {
            break;
        }
    }

    if (n == 0u) {
        cev_buf_puts(out, "void");
        if (name != NULL && name[0] != '\0') {
            cev_buf_putc(out, ' ');
            cev_buf_puts(out, name);
        }
        return;
    }

    const SemaType *base = layers[n - 1u];
    bool base_const = layer_const[n - 1u];
    if (base_const) {
        cev_buf_puts(out, "const ");
    }
    cev_buf_puts(out, c_scalar_base(base));

    /* Build declarator core inside-out from variable name outward (indices 0 .. n-2) */
    CevArena *tmp_arena = out->arena;
    CevBuf decl;
    cev_buf_init(&decl, tmp_arena);
    if (name != NULL && name[0] != '\0') {
        cev_buf_puts(&decl, name);
    }

    for (size_t idx = 0u; idx + 1u < n; idx++) {
        const SemaType *lay = layers[idx];
        bool is_c = layer_const[idx];
        CevStr prev = cev_buf_finish(&decl);

        CevBuf next;
        cev_buf_init(&next, tmp_arena);

        if (lay->kind == STY_PTR) {
            bool wrap_parens = (idx + 1u < n && layers[idx + 1u]->kind == STY_ARRAY);
            if (wrap_parens) {
                cev_buf_putc(&next, '(');
            }
            cev_buf_putc(&next, '*');
            if (is_c) {
                cev_buf_puts(&next, "const ");
            }
            cev_buf_put_str(&next, prev);
            if (wrap_parens) {
                cev_buf_putc(&next, ')');
            }
        } else if (lay->kind == STY_ARRAY) {
            cev_buf_put_str(&next, prev);
            cev_buf_printf(&next, "[%llu]", (unsigned long long)lay->as.array.len);
        }
        decl = next;
    }

    CevStr final_decl = cev_buf_finish(&decl);
    if (final_decl.len > 0u) {
        cev_buf_putc(out, ' ');
        cev_buf_put_str(out, final_decl);
    }
}

static void emit_c_preamble(CevBuf *out) {
    cev_buf_puts(out,
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n"
        "#include <stdint.h>\n"
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n\n"
        "typedef struct { const char *ptr; size_t len; } cev_str_t;\n\n"
        "static void cev_trap(const char *msg) {\n"
        "    fprintf(stderr, \"cev runtime error: %s\\n\", msg);\n"
        "    abort();\n"
        "}\n\n"
        "#define CEV_DEF_SIGNED_OPS(T, UT, MIN_V, MAX_V, SFX) \\\n"
        "static inline T cev_add_##SFX(T a, T b) { \\\n"
        "    if ((b > 0 && a > (T)((MAX_V) - b)) || (b < 0 && a < (T)((MIN_V) - b))) cev_trap(\"integer overflow\"); \\\n"
        "    return (T)(a + b); \\\n"
        "} \\\n"
        "static inline T cev_sub_##SFX(T a, T b) { \\\n"
        "    if ((b < 0 && a > (T)((MAX_V) + b)) || (b > 0 && a < (T)((MIN_V) + b))) cev_trap(\"integer overflow\"); \\\n"
        "    return (T)(a - b); \\\n"
        "} \\\n"
        "static inline T cev_mul_##SFX(T a, T b) { \\\n"
        "    if (a > 0) { \\\n"
        "        if (b > 0 && a > (T)((MAX_V) / b)) cev_trap(\"integer overflow\"); \\\n"
        "        else if (b < 0 && b < (T)((MIN_V) / a)) cev_trap(\"integer overflow\"); \\\n"
        "    } else if (a < 0) { \\\n"
        "        if (b > 0 && a < (T)((MIN_V) / b)) cev_trap(\"integer overflow\"); \\\n"
        "        else if (b < 0 && b < (T)((MAX_V) / a)) cev_trap(\"integer overflow\"); \\\n"
        "    } \\\n"
        "    return (T)(a * b); \\\n"
        "} \\\n"
        "static inline T cev_div_##SFX(T a, T b) { \\\n"
        "    if (b == 0 || (a == (MIN_V) && b == (T)-1)) cev_trap(\"integer divide overflow\"); \\\n"
        "    return (T)(a / b); \\\n"
        "} \\\n"
        "static inline T cev_mod_##SFX(T a, T b) { \\\n"
        "    if (b == 0 || (a == (MIN_V) && b == (T)-1)) cev_trap(\"integer modulo overflow\"); \\\n"
        "    return (T)(a % b); \\\n"
        "} \\\n"
        "static inline T cev_neg_##SFX(T a) { \\\n"
        "    if (a == (MIN_V)) cev_trap(\"integer overflow\"); \\\n"
        "    return (T)(-a); \\\n"
        "} \\\n"
        "static inline T cev_wadd_##SFX(T a, T b) { \\\n"
        "    UT u = (UT)((UT)a + (UT)b); T r; memcpy(&r, &u, sizeof(r)); return r; \\\n"
        "} \\\n"
        "static inline T cev_wsub_##SFX(T a, T b) { \\\n"
        "    UT u = (UT)((UT)a - (UT)b); T r; memcpy(&r, &u, sizeof(r)); return r; \\\n"
        "} \\\n"
        "static inline T cev_wmul_##SFX(T a, T b) { \\\n"
        "    UT u = (UT)((UT)a * (UT)b); T r; memcpy(&r, &u, sizeof(r)); return r; \\\n"
        "} \\\n"
        "static inline T cev_sadd_##SFX(T a, T b) { \\\n"
        "    if (b > 0 && a > (T)((MAX_V) - b)) return (MAX_V); \\\n"
        "    if (b < 0 && a < (T)((MIN_V) - b)) return (MIN_V); \\\n"
        "    return (T)(a + b); \\\n"
        "} \\\n"
        "static inline T cev_ssub_##SFX(T a, T b) { \\\n"
        "    if (b < 0 && a > (T)((MAX_V) + b)) return (MAX_V); \\\n"
        "    if (b > 0 && a < (T)((MIN_V) + b)) return (MIN_V); \\\n"
        "    return (T)(a - b); \\\n"
        "} \\\n"
        "static inline T cev_smul_##SFX(T a, T b) { \\\n"
        "    if (a > 0) { \\\n"
        "        if (b > 0 && a > (T)((MAX_V) / b)) return (MAX_V); \\\n"
        "        if (b < 0 && b < (T)((MIN_V) / a)) return (MIN_V); \\\n"
        "    } else if (a < 0) { \\\n"
        "        if (b > 0 && a < (T)((MIN_V) / b)) return (MIN_V); \\\n"
        "        if (b < 0 && b < (T)((MAX_V) / a)) return (MAX_V); \\\n"
        "    } \\\n"
        "    return (T)(a * b); \\\n"
        "}\n\n"
    );
    cev_buf_puts(out,
        "#define CEV_DEF_UNSIGNED_OPS(T, MAX_V, SFX) \\\n"
        "static inline T cev_add_##SFX(T a, T b) { \\\n"
        "    if (a > (T)((MAX_V) - b)) cev_trap(\"integer overflow\"); \\\n"
        "    return (T)(a + b); \\\n"
        "} \\\n"
        "static inline T cev_sub_##SFX(T a, T b) { \\\n"
        "    if (a < b) cev_trap(\"integer overflow\"); \\\n"
        "    return (T)(a - b); \\\n"
        "} \\\n"
        "static inline T cev_mul_##SFX(T a, T b) { \\\n"
        "    if (b != 0 && a > (T)((MAX_V) / b)) cev_trap(\"integer overflow\"); \\\n"
        "    return (T)(a * b); \\\n"
        "} \\\n"
        "static inline T cev_div_##SFX(T a, T b) { \\\n"
        "    if (b == 0) cev_trap(\"divide by zero\"); \\\n"
        "    return (T)(a / b); \\\n"
        "} \\\n"
        "static inline T cev_mod_##SFX(T a, T b) { \\\n"
        "    if (b == 0) cev_trap(\"divide by zero\"); \\\n"
        "    return (T)(a % b); \\\n"
        "} \\\n"
        "static inline T cev_wadd_##SFX(T a, T b) { return (T)(a + b); } \\\n"
        "static inline T cev_wsub_##SFX(T a, T b) { return (T)(a - b); } \\\n"
        "static inline T cev_wmul_##SFX(T a, T b) { return (T)(a * b); } \\\n"
        "static inline T cev_sadd_##SFX(T a, T b) { return (a > (T)((MAX_V) - b)) ? (MAX_V) : (T)(a + b); } \\\n"
        "static inline T cev_ssub_##SFX(T a, T b) { return (a < b) ? (T)0 : (T)(a - b); } \\\n"
        "static inline T cev_smul_##SFX(T a, T b) { return (b != 0 && a > (T)((MAX_V) / b)) ? (MAX_V) : (T)(a * b); }\n\n"
    );
    cev_buf_puts(out,
        "CEV_DEF_SIGNED_OPS(int8_t, uint8_t, INT8_MIN, INT8_MAX, i8)\n"
        "CEV_DEF_SIGNED_OPS(int16_t, uint16_t, INT16_MIN, INT16_MAX, i16)\n"
        "CEV_DEF_SIGNED_OPS(int32_t, uint32_t, INT32_MIN, INT32_MAX, i32)\n"
        "CEV_DEF_SIGNED_OPS(int64_t, uint64_t, INT64_MIN, INT64_MAX, i64)\n"
        "CEV_DEF_SIGNED_OPS(intptr_t, uintptr_t, INTPTR_MIN, INTPTR_MAX, isize)\n"
        "CEV_DEF_UNSIGNED_OPS(uint8_t, UINT8_MAX, u8)\n"
        "CEV_DEF_UNSIGNED_OPS(uint16_t, UINT16_MAX, u16)\n"
        "CEV_DEF_UNSIGNED_OPS(uint32_t, UINT32_MAX, u32)\n"
        "CEV_DEF_UNSIGNED_OPS(uint64_t, UINT64_MAX, u64)\n"
        "CEV_DEF_UNSIGNED_OPS(uintptr_t, UINTPTR_MAX, usize)\n\n"
    );
}

static void emit_expr(Codegen *cg, const CevExpr *e);
static void emit_stmt(Codegen *cg, const CevStmt *st, int depth);

static void emit_cast_if_needed(Codegen *cg, const SemaType *dst, const CevExpr *rhs) {
    if (dst != NULL && rhs != NULL && dst->kind == STY_PTR &&
        rhs->sema_type != NULL && rhs->sema_type->kind == STY_PTR) {
        cev_buf_putc(cg->out, '(');
        emit_c_declarator(cg->out, dst, "", false);
        cev_buf_puts(cg->out, ")(");
        emit_expr(cg, rhs);
        cev_buf_putc(cg->out, ')');
        return;
    }
    emit_expr(cg, rhs);
}

static void emit_num_text(Codegen *cg, CevStr text) {
    for (size_t i = 0u; i < text.len; i++) {
        if (text.ptr[i] != '_') {
            cev_buf_putc(cg->out, text.ptr[i]);
        }
    }
}

static void emit_print_call(Codegen *cg, const CevExpr *e, bool newline) {
    cev_buf_puts(cg->out, "do { ");
    for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
        if (i > 0u) {
            cev_buf_puts(cg->out, "putchar(' '); ");
        }
        const CevExpr *arg = e->as.builtin.args[i];
        const SemaType *at = arg->sema_type;
        if (at->kind == STY_STR) {
            cev_buf_puts(cg->out, "{ cev_str_t _s = ");
            emit_expr(cg, arg);
            cev_buf_puts(cg->out, "; fwrite(_s.ptr, 1u, _s.len, stdout); } ");
        } else if (at->kind == STY_BOOL) {
            cev_buf_puts(cg->out, "fputs((");
            emit_expr(cg, arg);
            cev_buf_puts(cg->out, ") ? \"true\" : \"false\", stdout); ");
        } else if (at->kind == STY_INT) {
            if (at->as.int_ty.is_signed) {
                cev_buf_puts(cg->out, "printf(\"%lld\", (long long)(");
            } else {
                cev_buf_puts(cg->out, "printf(\"%llu\", (unsigned long long)(");
            }
            emit_expr(cg, arg);
            cev_buf_puts(cg->out, ")); ");
        } else if (at->kind == STY_FLOAT) {
            cev_buf_puts(cg->out, "printf(\"%g\", (double)(");
            emit_expr(cg, arg);
            cev_buf_puts(cg->out, ")); ");
        } else if (at->kind == STY_PTR) {
            cev_buf_puts(cg->out, "printf(\"%p\", (const void *)(");
            emit_expr(cg, arg);
            cev_buf_puts(cg->out, ")); ");
        }
    }
    if (newline) {
        cev_buf_puts(cg->out, "putchar('\\n'); ");
    }
    cev_buf_puts(cg->out, "} while (0)");
}

static const char *bin_helper_prefix(CevTokenKind op) {
    switch (op) {
    case TOK_PLUS: return "cev_add";
    case TOK_MINUS: return "cev_sub";
    case TOK_STAR: return "cev_mul";
    case TOK_SLASH: return "cev_div";
    case TOK_PERCENT: return "cev_mod";
    case TOK_PLUS_WRAP: return "cev_wadd";
    case TOK_MINUS_WRAP: return "cev_wsub";
    case TOK_STAR_WRAP: return "cev_wmul";
    case TOK_PLUS_SAT: return "cev_sadd";
    case TOK_MINUS_SAT: return "cev_ssub";
    case TOK_STAR_SAT: return "cev_smul";
    default: return NULL;
    }
}

static void emit_expr(Codegen *cg, const CevExpr *e) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_INT:
        cev_buf_putc(cg->out, '(');
        emit_c_declarator(cg->out, e->sema_type, "", false);
        cev_buf_puts(cg->out, ")(");
        if (e->as.num_lit.is_neg) {
            cev_buf_putc(cg->out, '-');
        }
        emit_num_text(cg, e->as.num_lit.text);
        cev_buf_putc(cg->out, ')');
        break;
    case EXPR_FLOAT:
        if (e->as.num_lit.is_neg) {
            cev_buf_putc(cg->out, '-');
        }
        emit_num_text(cg, e->as.num_lit.text);
        if (e->sema_type != NULL && e->sema_type->kind == STY_FLOAT &&
            e->sema_type->as.float_ty.bits == 32u) {
            cev_buf_putc(cg->out, 'f');
        }
        break;
    case EXPR_STR:
        cev_buf_puts(cg->out, "((cev_str_t){ ");
        cev_buf_put_str(cg->out, e->as.str_lit.text);
        cev_buf_puts(cg->out, ", sizeof(");
        cev_buf_put_str(cg->out, e->as.str_lit.text);
        cev_buf_puts(cg->out, ") - 1u })");
        break;
    case EXPR_BOOL:
        cev_buf_puts(cg->out, e->as.bool_lit.value ? "true" : "false");
        break;
    case EXPR_IDENT:
        cev_buf_puts(cg->out, "cev_v_");
        cev_buf_put_str(cg->out, e->as.ident.name);
        break;
    case EXPR_POSTFIX_DEREF:
        cev_buf_puts(cg->out, "(*(");
        emit_expr(cg, e->as.unary.target);
        cev_buf_puts(cg->out, "))");
        break;
    case EXPR_POSTFIX_ADDR:
        cev_buf_puts(cg->out, "(&(");
        emit_expr(cg, e->as.unary.target);
        cev_buf_puts(cg->out, "))");
        break;
    case EXPR_POSTFIX_INDEX:
        cev_buf_putc(cg->out, '(');
        emit_expr(cg, e->as.index.target);
        cev_buf_puts(cg->out, ")[");
        emit_expr(cg, e->as.index.index);
        cev_buf_putc(cg->out, ']');
        break;
    case EXPR_POSTFIX_CAST:
        cev_buf_puts(cg->out, "((");
        emit_c_declarator(cg->out, e->as.cast.resolved_type, "", false);
        cev_buf_puts(cg->out, ")(");
        emit_expr(cg, e->as.cast.target);
        cev_buf_puts(cg->out, "))");
        break;
    case EXPR_POSTFIX_SIZE:
        cev_buf_puts(cg->out, "((uintptr_t)sizeof(");
        emit_expr(cg, e->as.unary.target);
        cev_buf_puts(cg->out, "))");
        break;
    case EXPR_CALL:
        cev_buf_puts(cg->out, "cev_fn_");
        cev_buf_put_str(cg->out, e->as.call.callee->as.ident.name);
        cev_buf_putc(cg->out, '(');
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            if (i > 0u) cev_buf_puts(cg->out, ", ");
            const CevFnDecl *callee = e->as.call.callee->sema_type->as.fn.decl;
            emit_cast_if_needed(cg, callee->params[i].resolved_type, e->as.call.args[i]);
        }
        cev_buf_putc(cg->out, ')');
        break;
    case EXPR_BUILTIN_CALL: {
        CevStr n = e->as.builtin.name;
        if (cev_str_eq_cstr(n, "@print")) {
            emit_print_call(cg, e, false);
        } else if (cev_str_eq_cstr(n, "@println")) {
            emit_print_call(cg, e, true);
        } else if (cev_str_eq_cstr(n, "@not")) {
            cev_buf_puts(cg->out, "(!(");
            emit_expr(cg, e->as.builtin.args[0]);
            cev_buf_puts(cg->out, "))");
        } else if (cev_str_eq_cstr(n, "@neg")) {
            if (e->sema_type->kind == STY_INT) {
                cev_buf_printf(cg->out, "cev_neg_%s(", c_int_suffix(e->sema_type));
                emit_expr(cg, e->as.builtin.args[0]);
                cev_buf_putc(cg->out, ')');
            } else {
                cev_buf_puts(cg->out, "(-(");
                emit_expr(cg, e->as.builtin.args[0]);
                cev_buf_puts(cg->out, "))");
            }
        } else if (cev_str_eq_cstr(n, "@bnot")) {
            cev_buf_putc(cg->out, '(');
            emit_c_declarator(cg->out, e->sema_type, "", false);
            cev_buf_puts(cg->out, ")(~(");
            emit_expr(cg, e->as.builtin.args[0]);
            cev_buf_puts(cg->out, "))");
        }
        break;
    }
    case EXPR_BINARY: {
        CevTokenKind op = e->as.binary.op;
        const SemaType *lt = e->as.binary.lhs->sema_type;
        const char *helper = bin_helper_prefix(op);
        if (helper != NULL && lt->kind == STY_INT) {
            cev_buf_printf(cg->out, "%s_%s(", helper, c_int_suffix(lt));
            emit_expr(cg, e->as.binary.lhs);
            cev_buf_puts(cg->out, ", ");
            emit_expr(cg, e->as.binary.rhs);
            cev_buf_putc(cg->out, ')');
        } else {
            cev_buf_putc(cg->out, '(');
            emit_expr(cg, e->as.binary.lhs);
            cev_buf_printf(cg->out, " %s ", cev_token_kind_name(op));
            emit_expr(cg, e->as.binary.rhs);
            cev_buf_putc(cg->out, ')');
        }
        break;
    }
    case EXPR_IF:
        cev_buf_puts(cg->out, "((");
        emit_expr(cg, e->as.if_expr.cond);
        cev_buf_puts(cg->out, ") ? (");
        emit_expr(cg, e->as.if_expr.then_branch);
        cev_buf_puts(cg->out, ") : (");
        emit_expr(cg, e->as.if_expr.else_branch);
        cev_buf_puts(cg->out, "))");
        break;
    default:
        break;
    }
}

static bool push_defer_scope(Codegen *cg) {
    DeferScope *sc = cev_arena_alloc(cg->arena, sizeof(DeferScope), sizeof(void *));
    if (sc == NULL) {
        cg->diags->oom = true;
        return false;
    }
    sc->parent = cg->defers;
    sc->stmts = NULL;
    sc->count = 0u;
    sc->cap = 0u;
    cg->defers = sc;
    return true;
}

static void pop_defer_scope(Codegen *cg) {
    if (cg->defers != NULL) {
        cg->defers = cg->defers->parent;
    }
}

static bool record_defer(Codegen *cg, const CevStmt *st) {
    DeferScope *sc = cg->defers;
    if (sc->count == sc->cap) {
        size_t new_cap = sc->cap == 0u ? 4u : sc->cap * 2u;
        const CevStmt **next = cev_arena_alloc(
            cg->arena, new_cap * sizeof(CevStmt *), sizeof(void *));
        if (next == NULL) {
            cg->diags->oom = true;
            return false;
        }
        if (sc->count > 0u) {
            memcpy(next, sc->stmts, sc->count * sizeof(CevStmt *));
        }
        sc->stmts = next;
        sc->cap = new_cap;
    }
    sc->stmts[sc->count++] = st;
    return true;
}

static void emit_scope_defers(Codegen *cg, const DeferScope *sc, int depth) {
    for (size_t i = sc->count; i > 0u; i--) {
        emit_stmt(cg, sc->stmts[i - 1u], depth);
    }
}

static bool has_any_defers(const Codegen *cg) {
    for (const DeferScope *sc = cg->defers; sc != NULL; sc = sc->parent) {
        if (sc->count > 0u) return true;
    }
    return false;
}

static void emit_all_defers(Codegen *cg, int depth) {
    for (const DeferScope *sc = cg->defers; sc != NULL; sc = sc->parent) {
        emit_scope_defers(cg, sc, depth);
    }
}

static void emit_block(Codegen *cg, const CevExpr *block, int depth) {
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "{\n");
    if (!push_defer_scope(cg)) return;

    bool returned = false;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        const CevStmt *st = block->as.block.stmts[i];
        emit_stmt(cg, st, depth + 1);
        if (st->kind == STMT_RETURN) {
            returned = true;
            break;
        }
    }
    if (!returned) {
        emit_scope_defers(cg, cg->defers, depth + 1);
    }
    pop_defer_scope(cg);
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "}\n");
}

static void emit_if_stmt(Codegen *cg, const CevExpr *ie, int depth) {
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "if (");
    emit_expr(cg, ie->as.if_expr.cond);
    cev_buf_puts(cg->out, ") ");
    if (ie->as.if_expr.then_branch->kind == EXPR_BLOCK) {
        cev_buf_putc(cg->out, '\n');
        emit_block(cg, ie->as.if_expr.then_branch, depth);
    } else {
        cev_buf_puts(cg->out, "{\n");
        emit_indent(cg, depth + 1);
        emit_expr(cg, ie->as.if_expr.then_branch);
        cev_buf_puts(cg->out, ";\n");
        emit_indent(cg, depth);
        cev_buf_puts(cg->out, "}\n");
    }
    if (ie->as.if_expr.else_branch != NULL) {
        emit_indent(cg, depth);
        cev_buf_puts(cg->out, "else ");
        if (ie->as.if_expr.else_branch->kind == EXPR_IF) {
            cev_buf_putc(cg->out, '\n');
            emit_if_stmt(cg, ie->as.if_expr.else_branch, depth);
        } else if (ie->as.if_expr.else_branch->kind == EXPR_BLOCK) {
            cev_buf_putc(cg->out, '\n');
            emit_block(cg, ie->as.if_expr.else_branch, depth);
        } else {
            cev_buf_puts(cg->out, "{\n");
            emit_indent(cg, depth + 1);
            emit_expr(cg, ie->as.if_expr.else_branch);
            cev_buf_puts(cg->out, ";\n");
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "}\n");
        }
    }
}

static void emit_stmt(Codegen *cg, const CevStmt *st, int depth) {
    if (st == NULL) return;
    switch (st->kind) {
    case STMT_VAR: {
        char var_name[256];
        snprintf(var_name, sizeof(var_name), "cev_v_%.*s",
                 (int)st->as.var_decl.name.len, st->as.var_decl.name.ptr);
        emit_indent(cg, depth);
        emit_c_declarator(cg->out, st->as.var_decl.resolved_type, var_name,
                          st->as.var_decl.is_const);
        if (st->as.var_decl.init != NULL) {
            cev_buf_puts(cg->out, " = ");
            emit_cast_if_needed(cg, st->as.var_decl.resolved_type, st->as.var_decl.init);
        } else {
            cev_buf_puts(cg->out, " = {0}");
        }
        cev_buf_puts(cg->out, ";\n");
        break;
    }
    case STMT_ASSIGN:
        emit_indent(cg, depth);
        emit_expr(cg, st->as.assign.lhs);
        cev_buf_puts(cg->out, " = ");
        emit_cast_if_needed(cg, st->as.assign.lhs->sema_type, st->as.assign.rhs);
        cev_buf_puts(cg->out, ";\n");
        break;
    case STMT_RETURN:
        if (st->as.ret.value == NULL) {
            emit_all_defers(cg, depth);
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "return;\n");
        } else if (has_any_defers(cg)) {
            char tmp_name[32];
            snprintf(tmp_name, sizeof(tmp_name), "_cev_ret_%zu", cg->tmp_counter++);
            emit_indent(cg, depth);
            emit_c_declarator(cg->out, cg->cur_ret_type, tmp_name, false);
            cev_buf_puts(cg->out, " = ");
            emit_cast_if_needed(cg, cg->cur_ret_type, st->as.ret.value);
            cev_buf_puts(cg->out, ";\n");
            emit_all_defers(cg, depth);
            emit_indent(cg, depth);
            cev_buf_printf(cg->out, "return %s;\n", tmp_name);
        } else {
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "return ");
            emit_cast_if_needed(cg, cg->cur_ret_type, st->as.ret.value);
            cev_buf_puts(cg->out, ";\n");
        }
        break;
    case STMT_DEFER:
        record_defer(cg, st->as.defer_stmt.stmt);
        break;
    case STMT_WHILE:
        emit_indent(cg, depth);
        cev_buf_puts(cg->out, "while (");
        emit_expr(cg, st->as.while_stmt.cond);
        cev_buf_puts(cg->out, ")\n");
        emit_block(cg, st->as.while_stmt.body, depth);
        break;
    case STMT_EXPR: {
        const CevExpr *ex = st->as.expr_stmt.expr;
        if (ex->kind == EXPR_IF) {
            emit_if_stmt(cg, ex, depth);
        } else if (ex->kind == EXPR_BLOCK) {
            emit_block(cg, ex, depth);
        } else {
            emit_indent(cg, depth);
            emit_expr(cg, ex);
            cev_buf_puts(cg->out, ";\n");
        }
        break;
    }
    }
}

static void emit_fn_signature(Codegen *cg, const CevFnDecl *fn) {
    char fn_name[256];
    snprintf(fn_name, sizeof(fn_name), "cev_fn_%.*s",
             (int)fn->name.len, fn->name.ptr);

    CevBuf inner;
    cev_buf_init(&inner, cg->arena);
    cev_buf_puts(&inner, fn_name);
    cev_buf_putc(&inner, '(');
    if (fn->param_count == 0u) {
        cev_buf_puts(&inner, "void");
    } else {
        for (size_t i = 0u; i < fn->param_count; i++) {
            if (i > 0u) cev_buf_puts(&inner, ", ");
            char pname[256];
            snprintf(pname, sizeof(pname), "cev_v_%.*s",
                     (int)fn->params[i].name.len, fn->params[i].name.ptr);
            emit_c_declarator(&inner, fn->params[i].resolved_type, pname, false);
        }
    }
    cev_buf_putc(&inner, ')');

    CevStr core = cev_buf_finish(&inner);
    emit_c_declarator(cg->out, fn->resolved_ret_type, core.ptr, false);
}

bool cev_codegen_c(const CevProgram *prog, CevArena *arena, CevDiagList *diags, CevBuf *out) {
    if (prog == NULL || arena == NULL || diags == NULL || out == NULL) {
        return false;
    }

    Codegen cg;
    cg.arena = arena;
    cg.diags = diags;
    cg.out = out;
    cg.defers = NULL;
    cg.cur_ret_type = NULL;
    cg.tmp_counter = 0u;

    emit_c_preamble(out);

    /* Forward declarations */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        emit_fn_signature(&cg, prog->fns[i]);
        cev_buf_puts(out, ";\n");
    }
    if (prog->fn_count > 0u) {
        cev_buf_putc(out, '\n');
    }

    const CevFnDecl *main_fn = NULL;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (cev_str_eq_cstr(fn->name, "main")) {
            main_fn = fn;
        }
        cg.cur_ret_type = fn->resolved_ret_type;
        emit_fn_signature(&cg, fn);
        cev_buf_putc(out, '\n');
        emit_block(&cg, fn->body, 0);
        cev_buf_putc(out, '\n');
    }

    if (main_fn != NULL) {
        cev_buf_puts(out, "int main(void) {\n");
        if (main_fn->resolved_ret_type != NULL &&
            main_fn->resolved_ret_type->kind == STY_INT) {
            cev_buf_puts(out, "    return (int)cev_fn_main();\n");
        } else {
            cev_buf_puts(out, "    cev_fn_main();\n    return 0;\n");
        }
        cev_buf_puts(out, "}\n");
    }

    return !out->oom && !diags->oom;
}
