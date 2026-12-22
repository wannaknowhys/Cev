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
    bool is_loop;
    bool has_label;
    CevStr label;
    size_t target_id;
    const char *result_var;
    const SemaType *result_type;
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

static void emit_c_scalar_base(CevBuf *out, const SemaType *t) {
    switch (t->kind) {
    case STY_VOID: cev_buf_puts(out, "void"); break;
    case STY_BOOL: cev_buf_puts(out, "bool"); break;
    case STY_STR: cev_buf_puts(out, "cev_str_t"); break;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            cev_buf_puts(out, t->as.int_ty.is_signed ? "intptr_t" : "uintptr_t");
        } else {
            switch (t->as.int_ty.bits) {
            case 8: cev_buf_puts(out, t->as.int_ty.is_signed ? "int8_t" : "uint8_t"); break;
            case 16: cev_buf_puts(out, t->as.int_ty.is_signed ? "int16_t" : "uint16_t"); break;
            case 32: cev_buf_puts(out, t->as.int_ty.is_signed ? "int32_t" : "uint32_t"); break;
            case 64: cev_buf_puts(out, t->as.int_ty.is_signed ? "int64_t" : "uint64_t"); break;
            default: cev_buf_puts(out, "int32_t"); break;
            }
        }
        break;
    case STY_FLOAT:
        cev_buf_puts(out, t->as.float_ty.bits == 32u ? "float" : "double");
        break;
    case STY_STRUCT:
        cev_buf_puts(out, "cev_s_");
        cev_buf_put_str(out, t->as.strct.decl->name);
        break;
    case STY_ENUM:
        cev_buf_puts(out, "cev_e_");
        cev_buf_put_str(out, t->as.enm.decl->name);
        break;
    default:
        cev_buf_puts(out, "void");
        break;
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
            prop_const = false;
        } else if (cur->kind == STY_ARRAY) {
            cur = cur->as.array.elem;
            prop_const = c;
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
    if (base->kind == STY_FN) {
        emit_c_declarator(out, base->as.fn.ret_type, "", false);
        cev_buf_puts(out, " (*");
        if (name != NULL && name[0] != '\0') {
            cev_buf_puts(out, name);
        }
        cev_buf_puts(out, ")(");
        if (base->as.fn.param_count == 0u) {
            cev_buf_puts(out, "void");
        } else {
            for (size_t i = 0u; i < base->as.fn.param_count; i++) {
                if (i > 0u) cev_buf_puts(out, ", ");
                emit_c_declarator(out, base->as.fn.param_types[i], "", false);
            }
        }
        cev_buf_putc(out, ')');
        return;
    }

    if (base_const) {
        cev_buf_puts(out, "const ");
    }
    emit_c_scalar_base(out, base);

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

static void emit_int_const_typed(CevBuf *out,
                                 const SemaType *ty,
                                 int64_t val_s,
                                 uint64_t val_u) {
    cev_buf_puts(out, "((");
    emit_c_declarator(out, ty, "", false);
    cev_buf_puts(out, ")(");
    if (ty->as.int_ty.is_signed) {
        if (val_s == INT64_MIN) {
            cev_buf_puts(out, "-9223372036854775807LL - 1LL");
        } else {
            cev_buf_printf(out, "%lldLL", (long long)val_s);
        }
    } else {
        cev_buf_printf(out, "%lluULL", (unsigned long long)val_u);
    }
    cev_buf_puts(out, "))");
}

static void emit_enum_tag_c(CevBuf *out, const CevEnumDecl *ed, size_t vidx) {
    const CevEnumVariant *v = &ed->variants[vidx];
    emit_int_const_typed(out, ed->resolved_tag_type, v->tag_signed, v->tag_unsigned);
}

static void emit_expr(Codegen *cg, const CevExpr *e);
static void emit_stmt(Codegen *cg, const CevStmt *st, int depth);
static void emit_block(Codegen *cg, const CevExpr *block, int depth,
                       bool is_loop, bool has_label, CevStr label,
                       size_t target_id, const char *result_var,
                       const SemaType *result_type, bool emit_brk_label,
                       bool emit_cont_label);
static void emit_switch_stmt(Codegen *cg,
                             const CevExpr *sw,
                             int depth,
                             const char *result_var,
                             const SemaType *result_type);

static void hoist_expr_blocks(Codegen *cg, const CevExpr *e, int depth) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            hoist_expr_blocks(cg, e->as.struct_lit.fields[i].value, depth);
        }
        break;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            hoist_expr_blocks(cg, e->as.array_lit.elems[i], depth);
        }
        break;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_TAG:
        hoist_expr_blocks(cg, e->as.unary.target, depth);
        break;
    case EXPR_POSTFIX_INDEX:
        hoist_expr_blocks(cg, e->as.index.target, depth);
        hoist_expr_blocks(cg, e->as.index.index, depth);
        break;
    case EXPR_POSTFIX_FIELD:
        hoist_expr_blocks(cg, e->as.field.target, depth);
        break;
    case EXPR_POSTFIX_CAST:
        hoist_expr_blocks(cg, e->as.cast.target, depth);
        break;
    case EXPR_CALL:
        hoist_expr_blocks(cg, e->as.call.callee, depth);
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            hoist_expr_blocks(cg, e->as.call.args[i], depth);
        }
        if (e->as.call.is_enum_init) {
            const CevEnumDecl *ed = e->as.call.enum_decl;
            const CevEnumVariant *v = &ed->variants[e->as.call.variant_idx];
            const CevExpr *arg = e->as.call.args[0];
            if (v->resolved_payload->kind == STY_ARRAY && arg->kind != EXPR_ARRAY_LIT) {
                emit_indent(cg, depth);
                cev_buf_puts(cg->out, "cev_e_");
                cev_buf_put_str(cg->out, ed->name);
                cev_buf_printf(cg->out, " _cev_ei_%zu = { .tag = ", e->as.call.codegen_id);
                emit_enum_tag_c(cg->out, ed, e->as.call.variant_idx);
                cev_buf_puts(cg->out, " };\n");
                emit_indent(cg, depth);
                cev_buf_printf(cg->out, "memcpy(&_cev_ei_%zu.as.cev_v_", e->as.call.codegen_id);
                cev_buf_put_str(cg->out, v->name);
                cev_buf_puts(cg->out, ", &(");
                emit_expr(cg, arg);
                cev_buf_printf(cg->out, "), sizeof(_cev_ei_%zu.as.cev_v_", e->as.call.codegen_id);
                cev_buf_put_str(cg->out, v->name);
                cev_buf_puts(cg->out, "));\n");
            }
        }
        break;
    case EXPR_BUILTIN_CALL:
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            hoist_expr_blocks(cg, e->as.builtin.args[i], depth);
        }
        break;
    case EXPR_BINARY:
        hoist_expr_blocks(cg, e->as.binary.lhs, depth);
        hoist_expr_blocks(cg, e->as.binary.rhs, depth);
        break;
    case EXPR_IF:
        /* Only hoist condition eagerly; branches stay guarded */
        hoist_expr_blocks(cg, e->as.if_expr.cond, depth);
        break;
    case EXPR_SWITCH:
        if (e->as.switch_expr.is_value_switch) {
            char res_var[48];
            snprintf(res_var, sizeof(res_var), "_cev_sw_%zu", e->as.switch_expr.codegen_id);
            SemaType res_ty = *e->sema_type;
            res_ty.is_const = false;
            emit_indent(cg, depth);
            emit_c_declarator(cg->out, &res_ty, res_var, false);
            cev_buf_puts(cg->out, " = {0};\n");
            emit_switch_stmt(cg, e, depth, res_var, &res_ty);
        }
        break;
    case EXPR_AWAIT_SINGLE:
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        break;
    case EXPR_BLOCK:
        if (e->as.block.is_value_block) {
            char res_var[48];
            snprintf(res_var, sizeof(res_var), "_cev_blk_%zu", e->as.block.codegen_id);
            SemaType res_ty = *e->sema_type;
            res_ty.is_const = false;
            emit_indent(cg, depth);
            emit_c_declarator(cg->out, &res_ty, res_var, false);
            cev_buf_puts(cg->out, " = {0};\n");
            emit_block(cg, e, depth, false, e->as.block.has_label, e->as.block.label,
                       e->as.block.codegen_id, res_var, &res_ty,
                       e->as.block.used_break, false);
        }
        break;
    default:
        break;
    }
}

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

static bool parse_u64_lit(CevStr text, uint64_t *out_val) {
    uint64_t base = 10u;
    size_t i = 0u;
    if (text.len >= 2u && text.ptr[0] == '0') {
        if (text.ptr[1] == 'x' || text.ptr[1] == 'X') {
            base = 16u;
            i = 2u;
        } else if (text.ptr[1] == 'b' || text.ptr[1] == 'B') {
            base = 2u;
            i = 2u;
        } else if (text.ptr[1] == 'o' || text.ptr[1] == 'O') {
            base = 8u;
            i = 2u;
        }
    }
    uint64_t val = 0u;
    for (; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '_') continue;
        uint64_t d = 0u;
        if (c >= '0' && c <= '9') d = (uint64_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint64_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint64_t)(c - 'A' + 10);
        else return false;
        if (d >= base) return false;
        val = val * base + d;
    }
    *out_val = val;
    return true;
}

static void emit_num_text(Codegen *cg, CevStr text) {
    for (size_t i = 0u; i < text.len; i++) {
        if (text.ptr[i] != '_') {
            cev_buf_putc(cg->out, text.ptr[i]);
        }
    }
}

static void emit_c_escaped_bytes(CevBuf *out, const uint8_t *bytes, size_t len) {
    cev_buf_putc(out, '"');
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];
        if (b == '\\') {
            cev_buf_puts(out, "\\\\");
        } else if (b == '"') {
            cev_buf_puts(out, "\\\"");
        } else if (b == '\n') {
            cev_buf_puts(out, "\\n");
        } else if (b == '\r') {
            cev_buf_puts(out, "\\r");
        } else if (b == '\t') {
            cev_buf_puts(out, "\\t");
        } else if (b >= 0x20u && b <= 0x7Eu) {
            cev_buf_putc(out, (char)b);
        } else {
            cev_buf_printf(out, "\\%03o", (unsigned)b);
        }
    }
    cev_buf_putc(out, '"');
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

static void emit_array_lit_braced(Codegen *cg, const CevExpr *e) {
    cev_buf_puts(cg->out, "{ ");
    for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
        if (i > 0u) cev_buf_puts(cg->out, ", ");
        emit_cast_if_needed(cg, e->sema_type->as.array.elem, e->as.array_lit.elems[i]);
    }
    cev_buf_puts(cg->out, " }");
}

static void emit_expr(Codegen *cg, const CevExpr *e) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_INT: {
        uint64_t mag = 0u;
        cev_buf_putc(cg->out, '(');
        emit_c_declarator(cg->out, e->sema_type, "", false);
        cev_buf_puts(cg->out, ")(");
        if (parse_u64_lit(e->as.num_lit.text, &mag)) {
            if (e->as.num_lit.is_neg && mag != 0u) {
                if (mag == (uint64_t)INT64_MAX + 1ULL) {
                    cev_buf_puts(cg->out, "(-9223372036854775807LL - 1LL)");
                } else {
                    cev_buf_printf(cg->out, "-%lluLL", (unsigned long long)mag);
                }
            } else {
                cev_buf_printf(cg->out, "%lluULL", (unsigned long long)mag);
            }
        } else {
            if (e->as.num_lit.is_neg) {
                cev_buf_putc(cg->out, '-');
            }
            emit_num_text(cg, e->as.num_lit.text);
        }
        cev_buf_putc(cg->out, ')');
        break;
    }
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
        emit_c_escaped_bytes(cg->out, e->as.str_lit.bytes, e->as.str_lit.byte_len);
        cev_buf_printf(cg->out, ", %zuu })", e->as.str_lit.byte_len);
        break;
    case EXPR_CHAR:
        cev_buf_puts(cg->out, "((");
        emit_c_declarator(cg->out, e->sema_type, "", false);
        cev_buf_printf(cg->out, ")%uu)", (unsigned)e->as.char_lit.value);
        break;
    case EXPR_BOOL:
        cev_buf_puts(cg->out, e->as.bool_lit.value ? "true" : "false");
        break;
    case EXPR_NULL:
        cev_buf_puts(cg->out, "((");
        emit_c_declarator(cg->out, e->sema_type, "", false);
        cev_buf_puts(cg->out, ")NULL)");
        break;
    case EXPR_IDENT:
        if (e->as.ident.is_local) {
            cev_buf_puts(cg->out, "cev_v_");
        } else if (e->sema_type != NULL && e->sema_type->kind == STY_FN &&
                   e->sema_type->as.fn.decl != NULL && e->sema_type->as.fn.decl->is_extern) {
            /* Emit bare C symbol name for extern functions. */
        } else {
            cev_buf_puts(cg->out, "cev_fn_");
        }
        cev_buf_put_str(cg->out, e->as.ident.name);
        break;
    case EXPR_STRUCT_LIT: {
        const CevStructDecl *sd = e->sema_type->as.strct.decl;
        cev_buf_puts(cg->out, "((cev_s_");
        cev_buf_put_str(cg->out, sd->name);
        cev_buf_puts(cg->out, "){ ");
        if (e->as.struct_lit.field_count == 0u) {
            cev_buf_puts(cg->out, "0");
        } else {
            for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
                if (i > 0u) cev_buf_puts(cg->out, ", ");
                const CevStructInitField *init_f = &e->as.struct_lit.fields[i];
                const SemaType *ft = NULL;
                for (size_t j = 0u; j < sd->field_count; j++) {
                    if (cev_str_eq(sd->fields[j].name, init_f->name)) {
                        ft = sd->fields[j].resolved_type;
                        break;
                    }
                }
                cev_buf_puts(cg->out, ".cev_f_");
                cev_buf_put_str(cg->out, init_f->name);
                cev_buf_puts(cg->out, " = ");
                emit_cast_if_needed(cg, ft, init_f->value);
            }
        }
        cev_buf_puts(cg->out, " })");
        break;
    }
    case EXPR_ARRAY_LIT:
        cev_buf_puts(cg->out, "((");
        emit_c_declarator(cg->out, e->sema_type, "", false);
        cev_buf_putc(cg->out, ')');
        emit_array_lit_braced(cg, e);
        cev_buf_putc(cg->out, ')');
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
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_enum_val) {
            const CevEnumDecl *ed = e->as.field.enum_decl;
            cev_buf_puts(cg->out, "((cev_e_");
            cev_buf_put_str(cg->out, ed->name);
            if (!ed->has_payload) {
                cev_buf_putc(cg->out, ')');
                emit_enum_tag_c(cg->out, ed, e->as.field.variant_idx);
                cev_buf_putc(cg->out, ')');
            } else {
                cev_buf_puts(cg->out, "){ .tag = ");
                emit_enum_tag_c(cg->out, ed, e->as.field.variant_idx);
                cev_buf_puts(cg->out, " })");
            }
            break;
        }
        const SemaType *tt = e->as.field.target->sema_type;
        if (tt->kind == STY_ARRAY) {
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                cev_buf_puts(cg->out, "(&( (");
                emit_expr(cg, e->as.field.target);
                cev_buf_puts(cg->out, ")[0] ))");
            } else {
                cev_buf_printf(cg->out, "((uintptr_t)%lluULL)",
                               (unsigned long long)tt->as.array.len);
            }
        } else if (tt->kind == STY_STR) {
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                cev_buf_puts(cg->out, "((const uint8_t *)((");
                emit_expr(cg, e->as.field.target);
                cev_buf_puts(cg->out, ").ptr))");
            } else {
                cev_buf_puts(cg->out, "((uintptr_t)(");
                emit_expr(cg, e->as.field.target);
                cev_buf_puts(cg->out, ").len)");
            }
        } else if (tt->kind == STY_STRUCT) {
            cev_buf_putc(cg->out, '(');
            emit_expr(cg, e->as.field.target);
            cev_buf_puts(cg->out, ".cev_f_");
            cev_buf_put_str(cg->out, e->as.field.field);
            cev_buf_putc(cg->out, ')');
        }
        break;
    }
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
    case EXPR_POSTFIX_TAG: {
        const CevEnumDecl *ed = e->as.unary.target->sema_type->as.enm.decl;
        if (!ed->has_payload) {
            cev_buf_putc(cg->out, '(');
            emit_expr(cg, e->as.unary.target);
            cev_buf_putc(cg->out, ')');
        } else {
            cev_buf_puts(cg->out, "((");
            emit_expr(cg, e->as.unary.target);
            cev_buf_puts(cg->out, ").tag)");
        }
        break;
    }
    case EXPR_CALL:
        if (e->as.call.is_enum_init) {
            const CevEnumDecl *ed = e->as.call.enum_decl;
            const CevEnumVariant *v = &ed->variants[e->as.call.variant_idx];
            const CevExpr *arg = e->as.call.args[0];
            if (v->resolved_payload->kind == STY_ARRAY && arg->kind != EXPR_ARRAY_LIT) {
                cev_buf_printf(cg->out, "_cev_ei_%zu", e->as.call.codegen_id);
            } else {
                cev_buf_puts(cg->out, "((cev_e_");
                cev_buf_put_str(cg->out, ed->name);
                cev_buf_puts(cg->out, "){ .tag = ");
                emit_enum_tag_c(cg->out, ed, e->as.call.variant_idx);
                cev_buf_puts(cg->out, ", .as.cev_v_");
                cev_buf_put_str(cg->out, v->name);
                cev_buf_puts(cg->out, " = ");
                if (arg->kind == EXPR_ARRAY_LIT) {
                    emit_array_lit_braced(cg, arg);
                } else {
                    emit_cast_if_needed(cg, v->resolved_payload, arg);
                }
                cev_buf_puts(cg->out, " })");
            }
            break;
        }
        const SemaType *ct = e->as.call.callee->sema_type;
        if (e->as.call.callee->kind == EXPR_IDENT && !e->as.call.callee->as.ident.is_local) {
            if (ct != NULL && ct->kind == STY_FN && ct->as.fn.decl != NULL &&
                ct->as.fn.decl->is_extern) {
                cev_buf_put_str(cg->out, e->as.call.callee->as.ident.name);
            } else {
                cev_buf_puts(cg->out, "cev_fn_");
                cev_buf_put_str(cg->out, e->as.call.callee->as.ident.name);
            }
        } else {
            cev_buf_putc(cg->out, '(');
            emit_expr(cg, e->as.call.callee);
            cev_buf_putc(cg->out, ')');
        }
        cev_buf_putc(cg->out, '(');
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            if (i > 0u) cev_buf_puts(cg->out, ", ");
            emit_cast_if_needed(cg, ct->as.fn.param_types[i], e->as.call.args[i]);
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
        } else if (cev_str_eq_cstr(n, "@yield") || cev_str_eq_cstr(n, "@mode_require")) {
            cev_buf_puts(cg->out, "((void)0)");
        } else if (cev_str_eq_cstr(n, "@offload")) {
            emit_expr(cg, e->as.builtin.args[0]);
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
    case EXPR_SWITCH:
        if (e->as.switch_expr.is_value_switch) {
            cev_buf_printf(cg->out, "_cev_sw_%zu", e->as.switch_expr.codegen_id);
        }
        break;
    case EXPR_AWAIT_SINGLE:
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        break;
    case EXPR_BLOCK:
        if (e->as.block.is_value_block) {
            cev_buf_printf(cg->out, "_cev_blk_%zu", e->as.block.codegen_id);
        }
        break;
    default:
        break;
    }
}

static bool push_defer_scope(Codegen *cg,
                             bool is_loop,
                             bool has_label,
                             CevStr label,
                             size_t target_id,
                             const char *result_var,
                             const SemaType *result_type) {
    DeferScope *sc = cev_arena_alloc(cg->arena, sizeof(DeferScope), sizeof(void *));
    if (sc == NULL) {
        cg->diags->oom = true;
        return false;
    }
    sc->parent = cg->defers;
    sc->stmts = NULL;
    sc->count = 0u;
    sc->cap = 0u;
    sc->is_loop = is_loop;
    sc->has_label = has_label;
    sc->label = label;
    sc->target_id = target_id;
    sc->result_var = result_var;
    sc->result_type = result_type;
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

static DeferScope *find_target_scope(Codegen *cg, size_t target_id) {
    for (DeferScope *sc = cg->defers; sc != NULL; sc = sc->parent) {
        if (sc->target_id == target_id) {
            return sc;
        }
    }
    return NULL;
}

static void emit_defers_up_to(Codegen *cg, const DeferScope *stop_scope, int depth) {
    for (const DeferScope *sc = cg->defers; sc != NULL; sc = sc->parent) {
        emit_scope_defers(cg, sc, depth);
        if (sc == stop_scope) {
            break;
        }
    }
}

static void emit_block(Codegen *cg,
                       const CevExpr *block,
                       int depth,
                       bool is_loop,
                       bool has_label,
                       CevStr label,
                       size_t target_id,
                       const char *result_var,
                       const SemaType *result_type,
                       bool emit_brk_label,
                       bool emit_cont_label) {
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "{\n");
    if (!push_defer_scope(cg, is_loop, has_label, label, target_id, result_var, result_type)) {
        return;
    }

    bool terminated = false;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        const CevStmt *st = block->as.block.stmts[i];
        emit_stmt(cg, st, depth + 1);
        if (st->kind == STMT_RETURN || st->kind == STMT_BREAK || st->kind == STMT_CONTINUE) {
            terminated = true;
            break;
        }
    }
    if (!terminated) {
        emit_scope_defers(cg, cg->defers, depth + 1);
    }
    if (emit_cont_label) {
        emit_indent(cg, depth + 1);
        cev_buf_printf(cg->out, "_cev_cont_%zu: ;\n", target_id);
    }
    pop_defer_scope(cg);
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "}\n");
    if (emit_brk_label) {
        emit_indent(cg, depth);
        cev_buf_printf(cg->out, "_cev_brk_%zu: ;\n", target_id);
    }
}

static void emit_if_stmt(Codegen *cg, const CevExpr *ie, int depth) {
    hoist_expr_blocks(cg, ie->as.if_expr.cond, depth);
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "if (");
    emit_expr(cg, ie->as.if_expr.cond);
    cev_buf_puts(cg->out, ") ");
    if (ie->as.if_expr.then_branch->kind == EXPR_BLOCK) {
        const CevExpr *tb = ie->as.if_expr.then_branch;
        cev_buf_putc(cg->out, '\n');
        emit_block(cg, tb, depth, false, tb->as.block.has_label, tb->as.block.label,
                   tb->as.block.codegen_id, NULL, NULL, tb->as.block.used_break, false);
    } else {
        cev_buf_puts(cg->out, "{\n");
        hoist_expr_blocks(cg, ie->as.if_expr.then_branch, depth + 1);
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
            const CevExpr *eb = ie->as.if_expr.else_branch;
            cev_buf_putc(cg->out, '\n');
            emit_block(cg, eb, depth, false, eb->as.block.has_label, eb->as.block.label,
                       eb->as.block.codegen_id, NULL, NULL, eb->as.block.used_break, false);
        } else {
            cev_buf_puts(cg->out, "{\n");
            hoist_expr_blocks(cg, ie->as.if_expr.else_branch, depth + 1);
            emit_indent(cg, depth + 1);
            emit_expr(cg, ie->as.if_expr.else_branch);
            cev_buf_puts(cg->out, ";\n");
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "}\n");
        }
    }
}

static void emit_switch_stmt(Codegen *cg,
                             const CevExpr *sw,
                             int depth,
                             const char *result_var,
                             const SemaType *result_type) {
    const CevExpr *cond = sw->as.switch_expr.cond;
    const SemaType *ct = cond->sema_type;
    size_t sid = sw->as.switch_expr.codegen_id;

    hoist_expr_blocks(cg, cond, depth);
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "{\n");

    bool cond_is_ptr = sw->as.switch_expr.cond_is_ptr;
    bool use_ptr = cond_is_ptr || (ct->kind == STY_ENUM && cond->is_lvalue);
    const CevEnumDecl *ed = NULL;
    if (cond_is_ptr) {
        ed = ct->as.ptr.inner->as.enm.decl;
    } else if (ct->kind == STY_ENUM) {
        ed = ct->as.enm.decl;
    }

    char sw_var[48];
    if (use_ptr) {
        snprintf(sw_var, sizeof(sw_var), "_cev_swp_%zu", sid);
        emit_indent(cg, depth + 1);
        if (cond_is_ptr) {
            emit_c_declarator(cg->out, ct, sw_var, true);
            cev_buf_puts(cg->out, " = ");
            emit_expr(cg, cond);
        } else {
            SemaType inner = *ct;
            if (!cond->is_mutable || ct->is_const) {
                inner.is_const = true;
            }
            SemaType ptr_ty;
            ptr_ty.kind = STY_PTR;
            ptr_ty.is_const = false;
            ptr_ty.as.ptr.inner = &inner;
            emit_c_declarator(cg->out, &ptr_ty, sw_var, true);
            cev_buf_puts(cg->out, " = &(");
            emit_expr(cg, cond);
            cev_buf_putc(cg->out, ')');
        }
        cev_buf_puts(cg->out, ";\n");
    } else {
        snprintf(sw_var, sizeof(sw_var), "_cev_swv_%zu", sid);
        emit_indent(cg, depth + 1);
        emit_c_declarator(cg->out, ct, sw_var, true);
        cev_buf_puts(cg->out, " = ");
        emit_expr(cg, cond);
        cev_buf_puts(cg->out, ";\n");
    }

    emit_indent(cg, depth + 1);
    cev_buf_puts(cg->out, "switch (");
    if (ed != NULL) {
        if (use_ptr) {
            if (ed->has_payload) {
                cev_buf_printf(cg->out, "%s->tag", sw_var);
            } else {
                cev_buf_printf(cg->out, "(*%s)", sw_var);
            }
        } else {
            if (ed->has_payload) {
                cev_buf_printf(cg->out, "%s.tag", sw_var);
            } else {
                cev_buf_puts(cg->out, sw_var);
            }
        }
    } else {
        cev_buf_puts(cg->out, sw_var);
    }
    cev_buf_puts(cg->out, ") {\n");

    bool has_else = false;
    for (size_t i = 0u; i < sw->as.switch_expr.arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        if (arm->is_else) {
            has_else = true;
            emit_indent(cg, depth + 1);
            cev_buf_puts(cg->out, "default:\n");
        } else {
            for (size_t j = 0u; j < arm->pat_count; j++) {
                const CevSwitchPat *pat = &arm->pats[j];
                emit_indent(cg, depth + 1);
                cev_buf_puts(cg->out, "case ");
                if (ed != NULL) {
                    emit_enum_tag_c(cg->out, ed, pat->resolved_variant_idx);
                } else {
                    emit_int_const_typed(cg->out, ct, pat->resolved_i64, pat->resolved_u64);
                }
                cev_buf_puts(cg->out, ":\n");
            }
        }

        emit_indent(cg, depth + 2);
        cev_buf_puts(cg->out, "{\n");

        if (!arm->is_else && ed != NULL && arm->pat_count == 1u) {
            const CevSwitchPat *pat = &arm->pats[0];
            if (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR) {
                const CevEnumVariant *v = &ed->variants[pat->resolved_variant_idx];
                char bname[256];
                snprintf(bname, sizeof(bname), "cev_v_%.*s",
                         (int)pat->bind_name.len, pat->bind_name.ptr);
                emit_indent(cg, depth + 3);
                if (cond_is_ptr || pat->bind_kind == SBIND_PTR) {
                    emit_c_declarator(cg->out, pat->resolved_bind_type, bname, true);
                    cev_buf_printf(cg->out, " = &(%s->as.cev_v_", sw_var);
                    cev_buf_put_str(cg->out, v->name);
                    cev_buf_puts(cg->out, ");\n");
                } else if (pat->resolved_bind_type->kind == STY_ARRAY) {
                    SemaType arr_ty = *pat->resolved_bind_type;
                    arr_ty.is_const = false;
                    emit_c_declarator(cg->out, &arr_ty, bname, false);
                    cev_buf_printf(cg->out, ";\n");
                    emit_indent(cg, depth + 3);
                    cev_buf_printf(cg->out, "memcpy(&%s, &(%s%sas.cev_v_",
                                   bname, sw_var, use_ptr ? "->" : ".");
                    cev_buf_put_str(cg->out, v->name);
                    cev_buf_printf(cg->out, "), sizeof(%s));\n", bname);
                } else {
                    emit_c_declarator(cg->out, pat->resolved_bind_type, bname, true);
                    cev_buf_printf(cg->out, " = %s%sas.cev_v_",
                                   sw_var, use_ptr ? "->" : ".");
                    cev_buf_put_str(cg->out, v->name);
                    cev_buf_puts(cg->out, ";\n");
                }
            }
        }

        const CevExpr *body = arm->body;
        if (result_var != NULL) {
            if (arm->body_is_noreturn) {
                if (body->kind == EXPR_BLOCK) {
                    emit_block(cg, body, depth + 3, false, body->as.block.has_label,
                               body->as.block.label, body->as.block.codegen_id,
                               NULL, NULL, body->as.block.used_break, false);
                } else if (body->kind == EXPR_IF) {
                    emit_if_stmt(cg, body, depth + 3);
                } else if (body->kind == EXPR_SWITCH) {
                    emit_switch_stmt(cg, body, depth + 3, NULL, NULL);
                }
            } else {
                hoist_expr_blocks(cg, body, depth + 3);
                if (result_type != NULL && result_type->kind == STY_ARRAY) {
                    char tmp_name[32];
                    snprintf(tmp_name, sizeof(tmp_name), "_cev_swarr_%zu", cg->tmp_counter++);
                    emit_indent(cg, depth + 3);
                    emit_c_declarator(cg->out, result_type, tmp_name, false);
                    if (body->kind == EXPR_ARRAY_LIT) {
                        cev_buf_puts(cg->out, " = ");
                        emit_array_lit_braced(cg, body);
                        cev_buf_puts(cg->out, ";\n");
                    } else {
                        cev_buf_puts(cg->out, " = {0};\n");
                        emit_indent(cg, depth + 3);
                        cev_buf_printf(cg->out, "memcpy(&%s, &(", tmp_name);
                        emit_expr(cg, body);
                        cev_buf_printf(cg->out, "), sizeof(%s));\n", tmp_name);
                    }
                    emit_indent(cg, depth + 3);
                    cev_buf_printf(cg->out, "memcpy(&%s, &%s, sizeof(%s));\n",
                                   result_var, tmp_name, result_var);
                } else {
                    emit_indent(cg, depth + 3);
                    cev_buf_printf(cg->out, "%s = ", result_var);
                    emit_cast_if_needed(cg, result_type, body);
                    cev_buf_puts(cg->out, ";\n");
                }
            }
        } else {
            if (body->kind == EXPR_BLOCK && !body->as.block.is_value_block) {
                emit_block(cg, body, depth + 3, false, body->as.block.has_label,
                           body->as.block.label, body->as.block.codegen_id,
                           NULL, NULL, body->as.block.used_break, false);
            } else if (body->kind == EXPR_IF) {
                emit_if_stmt(cg, body, depth + 3);
            } else if (body->kind == EXPR_SWITCH && !body->as.switch_expr.is_value_switch) {
                emit_switch_stmt(cg, body, depth + 3, NULL, NULL);
            } else {
                hoist_expr_blocks(cg, body, depth + 3);
                emit_indent(cg, depth + 3);
                emit_expr(cg, body);
                cev_buf_puts(cg->out, ";\n");
            }
        }

        if (!arm->body_is_noreturn) {
            emit_indent(cg, depth + 3);
            cev_buf_puts(cg->out, "break;\n");
        }
        emit_indent(cg, depth + 2);
        cev_buf_puts(cg->out, "}\n");
    }

    if (!has_else) {
        emit_indent(cg, depth + 1);
        cev_buf_puts(cg->out, "default: break;\n");
    }
    emit_indent(cg, depth + 1);
    cev_buf_puts(cg->out, "}\n");
    emit_indent(cg, depth);
    cev_buf_puts(cg->out, "}\n");
}

static void emit_stmt(Codegen *cg, const CevStmt *st, int depth) {
    if (st == NULL) return;
    switch (st->kind) {
    case STMT_VAR: {
        if (st->as.var_decl.init != NULL) {
            hoist_expr_blocks(cg, st->as.var_decl.init, depth);
        }
        char var_name[256];
        snprintf(var_name, sizeof(var_name), "cev_v_%.*s",
                 (int)st->as.var_decl.name.len, st->as.var_decl.name.ptr);
        emit_indent(cg, depth);
        emit_c_declarator(cg->out, st->as.var_decl.resolved_type, var_name,
                          st->as.var_decl.is_const);
        if (st->as.var_decl.init != NULL) {
            cev_buf_puts(cg->out, " = ");
            if (st->as.var_decl.init->kind == EXPR_ARRAY_LIT) {
                emit_array_lit_braced(cg, st->as.var_decl.init);
            } else {
                emit_cast_if_needed(cg, st->as.var_decl.resolved_type, st->as.var_decl.init);
            }
        } else if (st->as.var_decl.resolved_type != NULL &&
                   st->as.var_decl.resolved_type->kind == STY_ENUM) {
            const CevEnumDecl *ed = st->as.var_decl.resolved_type->as.enm.decl;
            if (!ed->has_payload) {
                cev_buf_puts(cg->out, " = ");
                emit_enum_tag_c(cg->out, ed, 0u);
            } else {
                cev_buf_puts(cg->out, " = { .tag = ");
                emit_enum_tag_c(cg->out, ed, 0u);
                cev_buf_puts(cg->out, " }");
            }
        } else {
            cev_buf_puts(cg->out, " = {0}");
        }
        cev_buf_puts(cg->out, ";\n");
        break;
    }
    case STMT_ASSIGN:
        hoist_expr_blocks(cg, st->as.assign.lhs, depth);
        hoist_expr_blocks(cg, st->as.assign.rhs, depth);
        if (st->as.assign.op != TOK_ASSIGN) {
            const SemaType *lt = st->as.assign.lhs->sema_type;
            SemaType inner = *lt;
            inner.is_const = false;
            SemaType ptr_ty;
            ptr_ty.kind = STY_PTR;
            ptr_ty.is_const = false;
            ptr_ty.as.ptr.inner = &inner;

            char lhs_ptr[32];
            snprintf(lhs_ptr, sizeof(lhs_ptr), "_cev_lhs_%zu", cg->tmp_counter++);

            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "{\n");
            emit_indent(cg, depth + 1);
            emit_c_declarator(cg->out, &ptr_ty, lhs_ptr, false);
            cev_buf_puts(cg->out, " = &(");
            emit_expr(cg, st->as.assign.lhs);
            cev_buf_puts(cg->out, ");\n");

            emit_indent(cg, depth + 1);
            cev_buf_printf(cg->out, "*%s = ", lhs_ptr);
            CevTokenKind op = st->as.assign.op;
            const char *helper = bin_helper_prefix(op);
            if (helper != NULL && lt->kind == STY_INT) {
                cev_buf_printf(cg->out, "%s_%s(*%s, ", helper, c_int_suffix(lt), lhs_ptr);
                emit_expr(cg, st->as.assign.rhs);
                cev_buf_puts(cg->out, ");\n");
            } else {
                cev_buf_putc(cg->out, '(');
                emit_c_declarator(cg->out, &inner, "", false);
                cev_buf_printf(cg->out, ")((*%s) %s (", lhs_ptr, cev_token_kind_name(op));
                emit_expr(cg, st->as.assign.rhs);
                cev_buf_puts(cg->out, "));\n");
            }
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "}\n");
        } else if (st->as.assign.lhs->sema_type != NULL &&
                   st->as.assign.lhs->sema_type->kind == STY_ARRAY) {
            char tmp_name[32];
            snprintf(tmp_name, sizeof(tmp_name), "_cev_arr_%zu", cg->tmp_counter++);
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "{\n");
            emit_indent(cg, depth + 1);
            emit_c_declarator(cg->out, st->as.assign.lhs->sema_type, tmp_name, false);
            cev_buf_puts(cg->out, " = ");
            if (st->as.assign.rhs->kind == EXPR_ARRAY_LIT) {
                emit_array_lit_braced(cg, st->as.assign.rhs);
                cev_buf_puts(cg->out, ";\n");
            } else {
                cev_buf_puts(cg->out, "{0};\n");
                emit_indent(cg, depth + 1);
                cev_buf_printf(cg->out, "memcpy(&%s, &(", tmp_name);
                emit_expr(cg, st->as.assign.rhs);
                cev_buf_printf(cg->out, "), sizeof(%s));\n", tmp_name);
            }
            emit_indent(cg, depth + 1);
            cev_buf_puts(cg->out, "memcpy(&(");
            emit_expr(cg, st->as.assign.lhs);
            cev_buf_printf(cg->out, "), &%s, sizeof(%s));\n", tmp_name, tmp_name);
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "}\n");
        } else {
            emit_indent(cg, depth);
            emit_expr(cg, st->as.assign.lhs);
            cev_buf_puts(cg->out, " = ");
            emit_cast_if_needed(cg, st->as.assign.lhs->sema_type, st->as.assign.rhs);
            cev_buf_puts(cg->out, ";\n");
        }
        break;
    case STMT_RETURN:
        if (st->as.ret.value == NULL) {
            emit_all_defers(cg, depth);
            emit_indent(cg, depth);
            cev_buf_puts(cg->out, "return;\n");
        } else {
            hoist_expr_blocks(cg, st->as.ret.value, depth);
            if (has_any_defers(cg)) {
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
        }
        break;
    case STMT_DEFER:
        record_defer(cg, st->as.defer_stmt.stmt);
        break;
    case STMT_DESTRUCT_VAR:
    case STMT_SPAWN:
        break;
    case STMT_WHILE:
        emit_indent(cg, depth);
        cev_buf_puts(cg->out, "while (");
        emit_expr(cg, st->as.while_stmt.cond);
        cev_buf_puts(cg->out, ")\n");
        emit_block(cg, st->as.while_stmt.body, depth, true,
                   st->as.while_stmt.has_label, st->as.while_stmt.label,
                   st->as.while_stmt.codegen_id, NULL, NULL,
                   st->as.while_stmt.used_break, st->as.while_stmt.used_continue);
        break;
    case STMT_BREAK: {
        DeferScope *target = find_target_scope(cg, st->as.brk.target_id);
        if (st->as.brk.value != NULL && target != NULL && target->result_var != NULL) {
            hoist_expr_blocks(cg, st->as.brk.value, depth);
            emit_indent(cg, depth);
            cev_buf_printf(cg->out, "%s = ", target->result_var);
            emit_cast_if_needed(cg, target->result_type, st->as.brk.value);
            cev_buf_puts(cg->out, ";\n");
        }
        emit_defers_up_to(cg, target, depth);
        emit_indent(cg, depth);
        cev_buf_printf(cg->out, "goto _cev_brk_%zu;\n", st->as.brk.target_id);
        break;
    }
    case STMT_CONTINUE: {
        DeferScope *target = find_target_scope(cg, st->as.cont.target_id);
        emit_defers_up_to(cg, target, depth);
        emit_indent(cg, depth);
        cev_buf_printf(cg->out, "goto _cev_cont_%zu;\n", st->as.cont.target_id);
        break;
    }
    case STMT_EXPR: {
        const CevExpr *ex = st->as.expr_stmt.expr;
        if (ex->kind == EXPR_IF) {
            emit_if_stmt(cg, ex, depth);
        } else if (ex->kind == EXPR_SWITCH) {
            if (ex->as.switch_expr.is_value_switch) {
                hoist_expr_blocks(cg, ex, depth);
            } else {
                emit_switch_stmt(cg, ex, depth, NULL, NULL);
            }
        } else if (ex->kind == EXPR_BLOCK) {
            if (ex->as.block.is_value_block) {
                hoist_expr_blocks(cg, ex, depth);
            } else {
                emit_block(cg, ex, depth, false, ex->as.block.has_label, ex->as.block.label,
                           ex->as.block.codegen_id, NULL, NULL, ex->as.block.used_break, false);
            }
        } else {
            hoist_expr_blocks(cg, ex, depth);
            emit_indent(cg, depth);
            emit_expr(cg, ex);
            cev_buf_puts(cg->out, ";\n");
        }
        break;
    }
    }
}

static void emit_struct_def_dfs(Codegen *cg,
                                const CevProgram *prog,
                                size_t idx,
                                uint8_t *struct_state,
                                uint8_t *enum_state);

static void emit_enum_def_dfs(Codegen *cg,
                              const CevProgram *prog,
                              size_t idx,
                              uint8_t *struct_state,
                              uint8_t *enum_state);

static void emit_agg_deps_in_type(Codegen *cg,
                                  const CevProgram *prog,
                                  const SemaType *t,
                                  uint8_t *struct_state,
                                  uint8_t *enum_state) {
    if (t == NULL) return;
    if (t->kind == STY_ARRAY) {
        emit_agg_deps_in_type(cg, prog, t->as.array.elem, struct_state, enum_state);
        return;
    }
    if (t->kind == STY_STRUCT) {
        for (size_t i = 0u; i < prog->struct_count; i++) {
            if (prog->structs[i] == t->as.strct.decl) {
                emit_struct_def_dfs(cg, prog, i, struct_state, enum_state);
                break;
            }
        }
        return;
    }
    if (t->kind == STY_ENUM && t->as.enm.decl->has_payload) {
        for (size_t i = 0u; i < prog->enum_count; i++) {
            if (prog->enums[i] == t->as.enm.decl) {
                emit_enum_def_dfs(cg, prog, i, struct_state, enum_state);
                break;
            }
        }
    }
}

static void emit_struct_def_dfs(Codegen *cg,
                                const CevProgram *prog,
                                size_t idx,
                                uint8_t *struct_state,
                                uint8_t *enum_state) {
    if (struct_state[idx] != 0u) return;
    struct_state[idx] = 1u;
    const CevStructDecl *sd = prog->structs[idx];
    for (size_t j = 0u; j < sd->field_count; j++) {
        emit_agg_deps_in_type(cg, prog, sd->fields[j].resolved_type, struct_state, enum_state);
    }

    cev_buf_puts(cg->out, "struct cev_s_");
    cev_buf_put_str(cg->out, sd->name);
    cev_buf_puts(cg->out, " {\n");
    if (sd->field_count == 0u) {
        cev_buf_puts(cg->out, "    uint8_t _cev_empty;\n");
    } else {
        for (size_t j = 0u; j < sd->field_count; j++) {
            char fname[256];
            snprintf(fname, sizeof(fname), "cev_f_%.*s",
                     (int)sd->fields[j].name.len, sd->fields[j].name.ptr);
            cev_buf_puts(cg->out, "    ");
            emit_c_declarator(cg->out, sd->fields[j].resolved_type, fname, false);
            cev_buf_puts(cg->out, ";\n");
        }
    }
    cev_buf_puts(cg->out, "};\n\n");
    struct_state[idx] = 2u;
}

static void emit_enum_def_dfs(Codegen *cg,
                              const CevProgram *prog,
                              size_t idx,
                              uint8_t *struct_state,
                              uint8_t *enum_state) {
    const CevEnumDecl *ed = prog->enums[idx];
    if (!ed->has_payload || enum_state[idx] != 0u) return;
    enum_state[idx] = 1u;
    for (size_t j = 0u; j < ed->variant_count; j++) {
        if (ed->variants[j].resolved_payload != NULL) {
            emit_agg_deps_in_type(cg, prog, ed->variants[j].resolved_payload,
                                  struct_state, enum_state);
        }
    }

    cev_buf_puts(cg->out, "struct cev_e_");
    cev_buf_put_str(cg->out, ed->name);
    cev_buf_puts(cg->out, " {\n    ");
    emit_c_declarator(cg->out, ed->resolved_tag_type, "tag", false);
    cev_buf_puts(cg->out, ";\n    union {\n");
    for (size_t j = 0u; j < ed->variant_count; j++) {
        const CevEnumVariant *v = &ed->variants[j];
        if (v->resolved_payload == NULL) continue;
        SemaType member_ty = *v->resolved_payload;
        member_ty.is_const = false;
        char vname[256];
        snprintf(vname, sizeof(vname), "cev_v_%.*s", (int)v->name.len, v->name.ptr);
        cev_buf_puts(cg->out, "        ");
        emit_c_declarator(cg->out, &member_ty, vname, false);
        cev_buf_puts(cg->out, ";\n");
    }
    cev_buf_puts(cg->out, "    } as;\n};\n\n");
    enum_state[idx] = 2u;
}

static void emit_fn_signature(Codegen *cg, const CevFnDecl *fn) {
    char fn_name[256];
    if (fn->is_extern) {
        snprintf(fn_name, sizeof(fn_name), "%.*s", (int)fn->name.len, fn->name.ptr);
    } else {
        snprintf(fn_name, sizeof(fn_name), "cev_fn_%.*s",
                 (int)fn->name.len, fn->name.ptr);
    }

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
            if (fn->params[i].name.len > 0u) {
                snprintf(pname, sizeof(pname), "cev_v_%.*s",
                         (int)fn->params[i].name.len, fn->params[i].name.ptr);
            } else {
                pname[0] = '\0';
            }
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

    /* Forward typedefs for all structs and enums */
    for (size_t i = 0u; i < prog->struct_count; i++) {
        cev_buf_puts(out, "typedef struct cev_s_");
        cev_buf_put_str(out, prog->structs[i]->name);
        cev_buf_puts(out, " cev_s_");
        cev_buf_put_str(out, prog->structs[i]->name);
        cev_buf_puts(out, ";\n");
    }
    for (size_t i = 0u; i < prog->enum_count; i++) {
        const CevEnumDecl *ed = prog->enums[i];
        if (!ed->has_payload) {
            char ename[256];
            snprintf(ename, sizeof(ename), "cev_e_%.*s", (int)ed->name.len, ed->name.ptr);
            cev_buf_puts(out, "typedef ");
            emit_c_declarator(out, ed->resolved_tag_type, ename, false);
            cev_buf_puts(out, ";\n");
        } else {
            cev_buf_puts(out, "typedef struct cev_e_");
            cev_buf_put_str(out, ed->name);
            cev_buf_puts(out, " cev_e_");
            cev_buf_put_str(out, ed->name);
            cev_buf_puts(out, ";\n");
        }
    }
    if (prog->struct_count > 0u || prog->enum_count > 0u) {
        cev_buf_putc(out, '\n');
        uint8_t *struct_state = NULL;
        uint8_t *enum_state = NULL;
        if (prog->struct_count > 0u) {
            struct_state = cev_arena_alloc(arena, prog->struct_count * sizeof(uint8_t), 1u);
            if (struct_state == NULL) {
                diags->oom = true;
                return false;
            }
        }
        if (prog->enum_count > 0u) {
            enum_state = cev_arena_alloc(arena, prog->enum_count * sizeof(uint8_t), 1u);
            if (enum_state == NULL) {
                diags->oom = true;
                return false;
            }
        }
        for (size_t i = 0u; i < prog->struct_count; i++) {
            emit_struct_def_dfs(&cg, prog, i, struct_state, enum_state);
        }
        for (size_t i = 0u; i < prog->enum_count; i++) {
            emit_enum_def_dfs(&cg, prog, i, struct_state, enum_state);
        }
    }

    /* Forward declarations for functions */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (prog->fns[i]->is_extern && prog->fns[i]->body == NULL) {
            cev_buf_puts(out, "extern ");
        }
        emit_fn_signature(&cg, prog->fns[i]);
        cev_buf_puts(out, ";\n");
    }
    if (prog->fn_count > 0u) {
        cev_buf_putc(out, '\n');
    }

    const CevFnDecl *main_fn = NULL;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (fn->is_extern && fn->body == NULL) {
            continue;
        }
        if (cev_str_eq_cstr(fn->name, "main")) {
            main_fn = fn;
        }
        cg.cur_ret_type = fn->resolved_ret_type;
        emit_fn_signature(&cg, fn);
        cev_buf_putc(out, '\n');
        emit_block(&cg, fn->body, 0, false, false, cev_str_from(NULL, 0u), 0u, NULL, NULL, false, false);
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
