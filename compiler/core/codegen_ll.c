#include "codegen_ll.h"
#include "frame_plan.h"
#include "sema.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    LL_SLOT_ALLOCA = 0,
    LL_SLOT_FRAME_FIXED = 1,
    LL_SLOT_SHADOW = 2
} LlSlotKind;

typedef struct {
    LlSlotKind kind;
    const char *ll_ty;
    uint64_t size;
    uint64_t align;
    size_t frame_field_idx; /* valid for LL_SLOT_FRAME_FIXED */
    uint64_t pool_offset;   /* valid for LL_SLOT_SHADOW */
} LlSlotInfo;

typedef struct LlDeferScope LlDeferScope;
struct LlDeferScope {
    LlDeferScope *parent;
    const CevStmt **stmts;
    size_t count;
    size_t cap;
    bool is_loop;
    size_t target_id;
    char brk_lbl[64];
    char cont_lbl[64];
    size_t res_slot;
    bool has_res_slot;
    const SemaType *res_type;
};

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    CevBuf types_buf;
    CevBuf globals_buf;
    CevBuf fns_buf;
    CevBuf thunks_buf;
    CevBuf prolog_buf;
    CevBuf body_buf;

    const CevProgram *prog;
    const CevFnDecl *cur_fn;
    const SemaType *cur_ret_type;
    bool safety_checks;
    bool is_frame_fn;
    bool in_extern_ccc_fn;
    bool ret_uses_sret;
    size_t sret_slot;

    CevFramePlan frame_plan;
    bool has_shadow_pool;
    bool addr_crosses_cut;

    const char **frame_fields;
    size_t frame_field_count;
    size_t frame_field_cap;

    LlSlotInfo *slots;
    size_t slot_count;
    size_t slot_cap;

    size_t *resume_ips;
    size_t resume_count;
    size_t resume_cap;
    size_t while_emit_count;

    LlDeferScope *defers;
    bool terminated;
    size_t tmp_id;
    size_t lbl_id;
    size_t str_id;
    size_t thunk_id;
} LlCg;

static uint64_t align_up(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

static char *arena_strdup(LlCg *cg, const char *s) {
    size_t len = strlen(s);
    char *copy = cev_arena_alloc(cg->arena, len + 1u, 1u);
    if (copy == NULL) {
        cg->diags->oom = true;
        return "";
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

static char *arena_dup_buf(LlCg *cg, CevBuf *b) {
    CevStr s = cev_buf_finish(b);
    char *copy = cev_arena_alloc(cg->arena, s.len + 1u, 1u);
    if (copy == NULL) {
        cg->diags->oom = true;
        return "";
    }
    if (s.len > 0u) memcpy(copy, s.ptr, s.len);
    copy[s.len] = '\0';
    return copy;
}

static const char *fresh_tmp(LlCg *cg) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%%t%zu", cg->tmp_id++);
    return arena_strdup(cg, buf);
}

static const char *fresh_lbl(LlCg *cg, const char *prefix) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s_%zu", prefix, cg->lbl_id++);
    return arena_strdup(cg, buf);
}

static void emit_label(LlCg *cg, const char *lbl) {
    cev_buf_printf(&cg->body_buf, "%s:\n", lbl);
    cg->terminated = false;
}

static void emit_br(LlCg *cg, const char *lbl) {
    if (cg->terminated) return;
    cev_buf_printf(&cg->body_buf, "  br label %%%s\n", lbl);
    cg->terminated = true;
}

static void emit_cond_br(LlCg *cg, const char *cond_i1, const char *t_lbl, const char *f_lbl) {
    if (cg->terminated) return;
    cev_buf_printf(&cg->body_buf, "  br i1 %s, label %%%s, label %%%s\n", cond_i1, t_lbl, f_lbl);
    cg->terminated = true;
}

static void emit_ll_type_to(CevBuf *out, const SemaType *t) {
    if (t == NULL || t->kind == STY_VOID) {
        cev_buf_puts(out, "void");
        return;
    }
    switch (t->kind) {
    case STY_BOOL:
        cev_buf_puts(out, "i8");
        break;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            cev_buf_puts(out, "i64");
        } else {
            cev_buf_printf(out, "i%u", (unsigned)t->as.int_ty.bits);
        }
        break;
    case STY_FLOAT:
        cev_buf_puts(out, t->as.float_ty.bits == 32u ? "float" : "double");
        break;
    case STY_STR:
        cev_buf_puts(out, "%cev_str");
        break;
    case STY_PTR:
    case STY_FN:
    case STY_NULL:
        cev_buf_puts(out, "ptr");
        break;
    case STY_ARRAY:
        cev_buf_printf(out, "[%llu x ", (unsigned long long)t->as.array.len);
        emit_ll_type_to(out, t->as.array.elem);
        cev_buf_putc(out, ']');
        break;
    case STY_STRUCT:
        cev_buf_puts(out, "%cev_s_");
        cev_buf_put_str(out, t->as.strct.decl->name);
        break;
    case STY_ENUM:
        if (!t->as.enm.decl->has_payload) {
            emit_ll_type_to(out, t->as.enm.decl->resolved_tag_type);
        } else {
            cev_buf_puts(out, "%cev_e_");
            cev_buf_put_str(out, t->as.enm.decl->name);
        }
        break;
    default:
        cev_buf_puts(out, "i64");
        break;
    }
}

static const char *ll_type(LlCg *cg, const SemaType *t) {
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    emit_ll_type_to(&b, t);
    return arena_dup_buf(cg, &b);
}

static uint64_t fn_args_layout_size(const SemaType *fn_ty, bool *out_uses_sret) {
    CevLlLayout rl = cev_ll_type_layout(fn_ty->as.fn.ret_type);
    bool sret = rl.size > 16u;
    if (out_uses_sret != NULL) *out_uses_sret = sret;

    uint64_t off = 0u;
    uint64_t max_a = 1u;
    bool any = false;
    if (sret) {
        off = 8u;
        max_a = 8u;
        any = true;
    }
    for (size_t i = 0u; i < fn_ty->as.fn.param_count; i++) {
        CevLlLayout pl = cev_ll_type_layout(fn_ty->as.fn.param_types[i]);
        off = align_up(off, pl.align);
        off += pl.size;
        if (pl.align > max_a) max_a = pl.align;
        any = true;
    }
    if (!any) return 1u;
    return align_up(off, max_a);
}

static const char *build_args_ll_type(LlCg *cg, const SemaType *fn_ty) {
    bool sret = cev_ll_type_layout(fn_ty->as.fn.ret_type).size > 16u;
    if (!sret && fn_ty->as.fn.param_count == 0u) {
        return "{ i8 }";
    }
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    cev_buf_puts(&b, "{ ");
    bool first = true;
    if (sret) {
        cev_buf_puts(&b, "ptr");
        first = false;
    }
    for (size_t i = 0u; i < fn_ty->as.fn.param_count; i++) {
        if (!first) cev_buf_puts(&b, ", ");
        emit_ll_type_to(&b, fn_ty->as.fn.param_types[i]);
        first = false;
    }
    cev_buf_puts(&b, " }");
    return arena_dup_buf(cg, &b);
}

static uint64_t emit_enum_pay_unit_bytes(const CevEnumDecl *ed) {
    uint64_t max_a = 1u;
    for (size_t i = 0u; i < ed->variant_count; i++) {
        if (ed->variants[i].resolved_payload != NULL) {
            CevLlLayout pl = cev_ll_type_layout(ed->variants[i].resolved_payload);
            if (pl.align > max_a) max_a = pl.align;
        }
    }
    if (max_a > 8u) max_a = 8u;
    return max_a;
}

static size_t append_frame_field(LlCg *cg, const char *lty) {
    if (cg->frame_field_count == cg->frame_field_cap) {
        size_t new_cap = cg->frame_field_cap == 0u ? 16u : cg->frame_field_cap * 2u;
        const char **nf = cev_arena_alloc(cg->arena, new_cap * sizeof(const char *), sizeof(void *));
        if (nf == NULL) {
            cg->diags->oom = true;
            return cg->has_shadow_pool ? 3u : 2u;
        }
        if (cg->frame_field_count > 0u) {
            memcpy(nf, cg->frame_fields, cg->frame_field_count * sizeof(const char *));
        }
        cg->frame_fields = nf;
        cg->frame_field_cap = new_cap;
    }
    size_t idx = cg->frame_field_count++;
    cg->frame_fields[idx] = lty;
    /* Field 0 = %CevFrameHdr, field 1 = [4 x i64], optional field 2 = shadow pool. */
    return (cg->has_shadow_pool ? 3u : 2u) + idx;
}

static LlSlotInfo *ensure_slot(LlCg *cg, size_t slot) {
    while (slot >= cg->slot_cap) {
        size_t new_cap = cg->slot_cap == 0u ? 16u : cg->slot_cap * 2u;
        LlSlotInfo *ns = cev_arena_alloc(cg->arena, new_cap * sizeof(LlSlotInfo), sizeof(void *));
        if (ns == NULL) {
            cg->diags->oom = true;
            return NULL;
        }
        memset(ns, 0, new_cap * sizeof(LlSlotInfo));
        if (cg->slot_count > 0u) {
            memcpy(ns, cg->slots, cg->slot_count * sizeof(LlSlotInfo));
        }
        cg->slots = ns;
        cg->slot_cap = new_cap;
    }
    if (slot + 1u > cg->slot_count) cg->slot_count = slot + 1u;
    return &cg->slots[slot];
}

static size_t alloc_alloca_slot_ll(LlCg *cg, const char *lty, uint64_t size, uint64_t align) {
    size_t slot = cg->slot_count;
    LlSlotInfo *info = ensure_slot(cg, slot);
    if (info == NULL) return slot;
    info->kind = LL_SLOT_ALLOCA;
    info->ll_ty = lty;
    info->size = size;
    info->align = align > 0u ? align : 8u;
    cev_buf_printf(&cg->prolog_buf, "  %%slot_%zu = alloca %s, align %llu\n",
                   slot, lty, (unsigned long long)info->align);
    return slot;
}

static size_t alloc_frame_fixed_slot_ll(LlCg *cg, const char *lty, uint64_t size, uint64_t align) {
    if (!cg->is_frame_fn) {
        return alloc_alloca_slot_ll(cg, lty, size, align);
    }
    size_t slot = cg->slot_count;
    LlSlotInfo *info = ensure_slot(cg, slot);
    if (info == NULL) return slot;
    info->kind = LL_SLOT_FRAME_FIXED;
    info->ll_ty = lty;
    info->size = size;
    info->align = align > 0u ? align : 8u;
    info->frame_field_idx = append_frame_field(cg, lty);
    return slot;
}

static size_t alloc_frame_fixed_slot(LlCg *cg, const SemaType *ty) {
    CevLlLayout lo = cev_ll_type_layout(ty);
    return alloc_frame_fixed_slot_ll(cg, ll_type(cg, ty), lo.size, lo.align);
}

static size_t alloc_temp_slot(LlCg *cg, const SemaType *ty, bool crosses_cut) {
    CevLlLayout lo = cev_ll_type_layout(ty);
    const char *lty = ll_type(cg, ty);
    if (!cg->is_frame_fn || (!crosses_cut && lo.size <= 32u)) {
        return alloc_alloca_slot_ll(cg, lty, lo.size, lo.align);
    }
    return alloc_frame_fixed_slot_ll(cg, lty, lo.size, lo.align);
}

static void alloc_local_slot(LlCg *cg, size_t local_id, const SemaType *ty) {
    CevLlLayout lo = cev_ll_type_layout(ty);
    const char *lty = ll_type(cg, ty);
    uint64_t al = lo.align > 0u ? lo.align : 1u;
    LlSlotInfo *info = ensure_slot(cg, local_id);
    if (info == NULL) return;
    info->ll_ty = lty;
    info->size = lo.size;
    info->align = al;

    if (!cg->is_frame_fn || cg->frame_plan.local_kinds[local_id] == CEV_SLOT_ALLOCA_ONLY) {
        info->kind = LL_SLOT_ALLOCA;
        cev_buf_printf(&cg->prolog_buf, "  %%slot_%zu = alloca %s, align %llu\n",
                       local_id, lty, (unsigned long long)al);
    } else if (cg->frame_plan.local_kinds[local_id] == CEV_SLOT_FRAME_ONLY) {
        info->kind = LL_SLOT_FRAME_FIXED;
        info->frame_field_idx = append_frame_field(cg, lty);
    } else {
        info->kind = LL_SLOT_SHADOW;
        info->pool_offset = cg->frame_plan.local_pool_offsets[local_id];
        cev_buf_printf(&cg->prolog_buf, "  %%slot_%zu = alloca %s, align %llu\n",
                       local_id, lty, (unsigned long long)al);
    }
}

static const char *slot_ptr(LlCg *cg, size_t slot) {
    const LlSlotInfo *info = &cg->slots[slot];
    if (info->kind == LL_SLOT_FRAME_FIXED) {
        const char *p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%Frame_%.*s, ptr %%frame, i32 0, i32 %zu\n",
                       p, (int)cg->cur_fn->name.len, cg->cur_fn->name.ptr, info->frame_field_idx);
        return p;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%%slot_%zu", slot);
    return arena_strdup(cg, buf);
}

static const char *shadow_frame_ptr(LlCg *cg, size_t local_id) {
    const char *pool_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%Frame_%.*s, ptr %%frame, i32 0, i32 2\n",
                   pool_p, (int)cg->cur_fn->name.len, cg->cur_fn->name.ptr);
    uint64_t off = cg->slots[local_id].pool_offset;
    if (off == 0u) {
        return pool_p;
    }
    const char *byte_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds i8, ptr %s, i64 %llu\n",
                   byte_p, pool_p, (unsigned long long)off);
    return byte_p;
}

static size_t alloc_resume_ip(LlCg *cg) {
    size_t ip = cg->resume_count + 1u;
    if (cg->resume_count == cg->resume_cap) {
        size_t new_cap = cg->resume_cap == 0u ? 8u : cg->resume_cap * 2u;
        size_t *nr = cev_arena_alloc(cg->arena, new_cap * sizeof(size_t), sizeof(void *));
        if (nr == NULL) {
            cg->diags->oom = true;
            return ip;
        }
        if (cg->resume_count > 0u) {
            memcpy(nr, cg->resume_ips, cg->resume_count * sizeof(size_t));
        }
        cg->resume_ips = nr;
        cg->resume_cap = new_cap;
    }
    cg->resume_ips[cg->resume_count++] = ip;
    return ip;
}

static bool parse_u64_lit(CevStr text, uint64_t *out_val) {
    uint64_t base = 10u;
    size_t i = 0u;
    if (text.len >= 2u && text.ptr[0] == '0') {
        if (text.ptr[1] == 'x' || text.ptr[1] == 'X') { base = 16u; i = 2u; }
        else if (text.ptr[1] == 'b' || text.ptr[1] == 'B') { base = 2u; i = 2u; }
        else if (text.ptr[1] == 'o' || text.ptr[1] == 'O') { base = 8u; i = 2u; }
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

static const char *format_int_imm(LlCg *cg, const SemaType *ty, int64_t vs, uint64_t vu) {
    char buf[48];
    if (ty->as.int_ty.is_signed) {
        if (ty->as.int_ty.bits == 64u || ty->as.int_ty.is_size) {
            snprintf(buf, sizeof(buf), "%lld", (long long)vs);
        } else {
            snprintf(buf, sizeof(buf), "%lld", (long long)vs);
        }
    } else {
        snprintf(buf, sizeof(buf), "%llu", (unsigned long long)vu);
    }
    return arena_strdup(cg, buf);
}

static const char *format_enum_tag_imm(LlCg *cg, const CevEnumDecl *ed, size_t vidx) {
    const CevEnumVariant *v = &ed->variants[vidx];
    return format_int_imm(cg, ed->resolved_tag_type, v->tag_signed, v->tag_unsigned);
}

static const char *emit_float_hex(LlCg *cg, CevStr text, bool is_neg, bool is_f32) {
    char cleaned[128];
    size_t pos = 0u;
    if (is_neg && pos + 1u < sizeof(cleaned)) cleaned[pos++] = '-';
    for (size_t i = 0u; i < text.len && pos + 1u < sizeof(cleaned); i++) {
        if (text.ptr[i] != '_') cleaned[pos++] = text.ptr[i];
    }
    cleaned[pos] = '\0';

    double dv = 0.0;
    if (is_f32) {
        float fv = (float)strtod(cleaned, NULL);
        dv = (double)fv;
    } else {
        dv = strtod(cleaned, NULL);
    }
    uint64_t bits = 0u;
    memcpy(&bits, &dv, sizeof(bits));
    if (is_f32) {
        bits &= ~((1ULL << 29) - 1ULL);
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%016llX", (unsigned long long)bits);
    return arena_strdup(cg, buf);
}

static const char *intern_cstr(LlCg *cg, const uint8_t *bytes, size_t len) {
    char name[32];
    snprintf(name, sizeof(name), "@.str.%zu", cg->str_id++);
    cev_buf_printf(&cg->globals_buf,
                   "%s = private unnamed_addr constant [%zu x i8] c\"",
                   name, len + 1u);
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];
        if (b >= 0x20u && b <= 0x7Eu && b != '"' && b != '\\') {
            cev_buf_putc(&cg->globals_buf, (char)b);
        } else {
            cev_buf_printf(&cg->globals_buf, "\\%02X", (unsigned)b);
        }
    }
    cev_buf_puts(&cg->globals_buf, "\\00\", align 1\n");
    return arena_strdup(cg, name);
}

static void emit_trap_bb(LlCg *cg, const char *trap_sym) {
    cev_buf_printf(&cg->body_buf, "  call void @cev_rt_trap(ptr %s)\n", trap_sym);
    cev_buf_puts(&cg->body_buf, "  unreachable\n");
    cg->terminated = true;
}

static bool expr_may_suspend(const LlCg *cg, const CevExpr *e);

static bool stmt_may_suspend(const LlCg *cg, const CevStmt *st) {
    if (!cg->is_frame_fn || st == NULL) return false;
    switch (st->kind) {
    case STMT_VAR:
        return expr_may_suspend(cg, st->as.var_decl.init);
    case STMT_ASSIGN:
        return expr_may_suspend(cg, st->as.assign.lhs) ||
               expr_may_suspend(cg, st->as.assign.rhs);
    case STMT_RETURN:
        return expr_may_suspend(cg, st->as.ret.value);
    case STMT_DEFER:
        return stmt_may_suspend(cg, st->as.defer_stmt.stmt);
    case STMT_WHILE:
        return expr_may_suspend(cg, st->as.while_stmt.cond) ||
               expr_may_suspend(cg, st->as.while_stmt.body);
    case STMT_BREAK:
        return expr_may_suspend(cg, st->as.brk.value);
    case STMT_CONTINUE:
        return false;
    case STMT_EXPR:
        return expr_may_suspend(cg, st->as.expr_stmt.expr);
    }
    return false;
}

static bool block_has_suspending_defer(const LlCg *cg, const CevExpr *e) {
    if (!cg->is_frame_fn || e == NULL) return false;
    switch (e->kind) {
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            const CevStmt *st = e->as.block.stmts[i];
            if (st->kind == STMT_DEFER && stmt_may_suspend(cg, st->as.defer_stmt.stmt)) {
                return true;
            }
            if (st->kind == STMT_WHILE && block_has_suspending_defer(cg, st->as.while_stmt.body)) {
                return true;
            }
            if (st->kind == STMT_EXPR && block_has_suspending_defer(cg, st->as.expr_stmt.expr)) {
                return true;
            }
            if (st->kind == STMT_VAR && block_has_suspending_defer(cg, st->as.var_decl.init)) {
                return true;
            }
            if (st->kind == STMT_ASSIGN &&
                (block_has_suspending_defer(cg, st->as.assign.lhs) ||
                 block_has_suspending_defer(cg, st->as.assign.rhs))) {
                return true;
            }
        }
        return false;
    case EXPR_IF:
        return block_has_suspending_defer(cg, e->as.if_expr.then_branch) ||
               block_has_suspending_defer(cg, e->as.if_expr.else_branch);
    case EXPR_SWITCH:
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            if (block_has_suspending_defer(cg, e->as.switch_expr.arms[i].body)) return true;
        }
        return false;
    default:
        return false;
    }
}

static bool active_defers_may_suspend(const LlCg *cg) {
    if (!cg->is_frame_fn) return false;
    for (const LlDeferScope *sc = cg->defers; sc != NULL; sc = sc->parent) {
        for (size_t i = 0u; i < sc->count; i++) {
            if (stmt_may_suspend(cg, sc->stmts[i])) return true;
        }
    }
    return false;
}

static bool expr_may_suspend(const LlCg *cg, const CevExpr *e) {
    if (!cg->is_frame_fn || e == NULL) return false;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
    case EXPR_IDENT:
        return false;
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            if (expr_may_suspend(cg, e->as.struct_lit.fields[i].value)) return true;
        }
        return false;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            if (expr_may_suspend(cg, e->as.array_lit.elems[i])) return true;
        }
        return false;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_TAG:
        return expr_may_suspend(cg, e->as.unary.target);
    case EXPR_POSTFIX_INDEX:
        return expr_may_suspend(cg, e->as.index.target) ||
               expr_may_suspend(cg, e->as.index.index);
    case EXPR_POSTFIX_FIELD:
        return expr_may_suspend(cg, e->as.field.target);
    case EXPR_POSTFIX_CAST:
        return expr_may_suspend(cg, e->as.cast.target);
    case EXPR_CALL:
        if (e->as.call.is_enum_init) {
            return expr_may_suspend(cg, e->as.call.args[0]);
        }
        if (e->as.call.is_offloaded) return true;
        if (e->as.call.callee->sema_type != NULL &&
            e->as.call.callee->sema_type->kind == STY_FN) {
            const CevFnDecl *d = e->as.call.callee->sema_type->as.fn.decl;
            if (d != NULL) {
                if (d->is_extern && !d->is_sync) return true;
                if (!d->is_extern && d->lower_as_frame) return true;
            } else if (!e->as.call.callee->sema_type->as.fn.is_sync) {
                return true;
            }
        }
        if (expr_may_suspend(cg, e->as.call.callee)) return true;
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            if (expr_may_suspend(cg, e->as.call.args[i])) return true;
        }
        return false;
    case EXPR_BUILTIN_CALL:
        if (cev_str_eq_cstr(e->as.builtin.name, "@yield") ||
            cev_str_eq_cstr(e->as.builtin.name, "@offload")) {
            return true;
        }
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            if (expr_may_suspend(cg, e->as.builtin.args[i])) return true;
        }
        return false;
    case EXPR_BINARY:
        return expr_may_suspend(cg, e->as.binary.lhs) ||
               expr_may_suspend(cg, e->as.binary.rhs);
    case EXPR_IF:
        return expr_may_suspend(cg, e->as.if_expr.cond) ||
               expr_may_suspend(cg, e->as.if_expr.then_branch) ||
               expr_may_suspend(cg, e->as.if_expr.else_branch);
    case EXPR_SWITCH:
        if (expr_may_suspend(cg, e->as.switch_expr.cond)) return true;
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            if (expr_may_suspend(cg, e->as.switch_expr.arms[i].body)) return true;
        }
        return false;
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            if (stmt_may_suspend(cg, e->as.block.stmts[i])) return true;
        }
        return false;
    }
    return false;
}

static bool any_expr_after_suspends(const LlCg *cg, CevExpr *const *exprs, size_t count, size_t idx) {
    if (!cg->is_frame_fn) return false;
    for (size_t j = idx + 1u; j < count; j++) {
        if (expr_may_suspend(cg, exprs[j])) return true;
    }
    return false;
}

static void emit_memcpy_bytes(LlCg *cg, const char *dst, const char *src, uint64_t bytes) {
    if (bytes == 0u) return;
    cev_buf_printf(&cg->body_buf,
                   "  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %s, ptr align 1 %s, i64 %llu, i1 false)\n",
                   dst, src, (unsigned long long)bytes);
}

static void emit_memset_zero(LlCg *cg, const char *dst, uint64_t bytes) {
    if (bytes == 0u) return;
    cev_buf_printf(&cg->body_buf,
                   "  call void @llvm.memset.p0.i64(ptr align 1 %s, i8 0, i64 %llu, i1 false)\n",
                   dst, (unsigned long long)bytes);
}

static const char *emit_expr(LlCg *cg, const CevExpr *e);
static const char *emit_addr(LlCg *cg, const CevExpr *e);
static void emit_stmt(LlCg *cg, const CevStmt *st);
static void emit_block(LlCg *cg,
                       const CevExpr *block,
                       bool is_loop,
                       size_t target_id,
                       bool has_res_slot,
                       size_t res_slot,
                       const SemaType *res_type,
                       const char *brk_lbl,
                       const char *cont_lbl);

static void emit_store_val(LlCg *cg, const char *dst_ptr, const SemaType *ty, const char *val) {
    if (ty == NULL || ty->kind == STY_VOID || val == NULL || cg->terminated) return;
    cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n", ll_type(cg, ty), val, dst_ptr);
}

static const char *emit_load_val(LlCg *cg, const char *src_ptr, const SemaType *ty) {
    if (ty == NULL || ty->kind == STY_VOID || cg->terminated) return NULL;
    const char *v = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = load %s, ptr %s, align 1\n", v, ll_type(cg, ty), src_ptr);
    return v;
}

static void emit_int_minmax(LlCg *cg, const SemaType *ty, int64_t *out_min, int64_t *out_max) {
    uint8_t bits = ty->as.int_ty.is_size ? 64u : ty->as.int_ty.bits;
    (void)cg;
    if (bits == 8u) { *out_min = INT8_MIN; *out_max = INT8_MAX; }
    else if (bits == 16u) { *out_min = INT16_MIN; *out_max = INT16_MAX; }
    else if (bits == 32u) { *out_min = INT32_MIN; *out_max = INT32_MAX; }
    else { *out_min = INT64_MIN; *out_max = INT64_MAX; }
}

static const char *emit_int_binop(LlCg *cg,
                                  CevTokenKind op,
                                  const SemaType *ty,
                                  const char *lv,
                                  const char *rv) {
    uint8_t bits = ty->as.int_ty.is_size ? 64u : ty->as.int_ty.bits;
    bool is_signed = ty->as.int_ty.is_signed;
    const char *lty = ll_type(cg, ty);

    switch (op) {
    case TOK_PLUS:
    case TOK_MINUS:
    case TOK_STAR: {
        if (!cg->safety_checks) {
            const char *ins = (op == TOK_PLUS) ? "add" : (op == TOK_MINUS ? "sub" : "mul");
            const char *flag = is_signed ? "nsw" : "nuw";
            const char *res = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s %s, %s\n",
                           res, ins, flag, lty, lv, rv);
            return res;
        }
        const char *intr = NULL;
        if (op == TOK_PLUS) intr = is_signed ? "sadd" : "uadd";
        else if (op == TOK_MINUS) intr = is_signed ? "ssub" : "usub";
        else intr = is_signed ? "smul" : "umul";
        const char *pair = fresh_tmp(cg);
        const char *val = fresh_tmp(cg);
        const char *ovf = fresh_tmp(cg);
        const char *trap_bb = fresh_lbl(cg, "ovf_trap");
        const char *ok_bb = fresh_lbl(cg, "ovf_ok");
        cev_buf_printf(&cg->body_buf,
                       "  %s = call { %s, i1 } @llvm.%s.with.overflow.%s(%s %s, %s %s)\n",
                       pair, lty, intr, lty, lty, lv, lty, rv);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 0\n", val, lty, pair);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 1\n", ovf, lty, pair);
        emit_cond_br(cg, ovf, trap_bb, ok_bb);
        emit_label(cg, trap_bb);
        emit_trap_bb(cg, "@.trap.ovf");
        emit_label(cg, ok_bb);
        return val;
    }
    case TOK_SLASH:
    case TOK_PERCENT: {
        if (!cg->safety_checks) {
            const char *res = fresh_tmp(cg);
            const char *ins = (op == TOK_SLASH) ? (is_signed ? "sdiv" : "udiv")
                                                : (is_signed ? "srem" : "urem");
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n", res, ins, lty, lv, rv);
            return res;
        }
        const char *is_zero = fresh_tmp(cg);
        const char *trap_bb = fresh_lbl(cg, "div_trap");
        const char *chk_ok = fresh_lbl(cg, "div_ok");
        cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, 0\n", is_zero, lty, rv);
        if (is_signed) {
            int64_t mn = 0, mx = 0;
            emit_int_minmax(cg, ty, &mn, &mx);
            const char *is_min = fresh_tmp(cg);
            const char *is_neg1 = fresh_tmp(cg);
            const char *min_ovf = fresh_tmp(cg);
            const char *bad = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, %lld\n", is_min, lty, lv, (long long)mn);
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, -1\n", is_neg1, lty, rv);
            cev_buf_printf(&cg->body_buf, "  %s = and i1 %s, %s\n", min_ovf, is_min, is_neg1);
            cev_buf_printf(&cg->body_buf, "  %s = or i1 %s, %s\n", bad, is_zero, min_ovf);
            emit_cond_br(cg, bad, trap_bb, chk_ok);
        } else {
            emit_cond_br(cg, is_zero, trap_bb, chk_ok);
        }
        emit_label(cg, trap_bb);
        emit_trap_bb(cg, op == TOK_SLASH ? "@.trap.div" : "@.trap.mod");
        emit_label(cg, chk_ok);
        const char *res = fresh_tmp(cg);
        const char *ins = (op == TOK_SLASH) ? (is_signed ? "sdiv" : "udiv")
                                            : (is_signed ? "srem" : "urem");
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n", res, ins, lty, lv, rv);
        return res;
    }
    case TOK_PLUS_WRAP: {
        const char *res = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = add %s %s, %s\n", res, lty, lv, rv);
        return res;
    }
    case TOK_MINUS_WRAP: {
        const char *res = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = sub %s %s, %s\n", res, lty, lv, rv);
        return res;
    }
    case TOK_STAR_WRAP: {
        const char *res = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = mul %s %s, %s\n", res, lty, lv, rv);
        return res;
    }
    case TOK_PLUS_SAT:
    case TOK_MINUS_SAT: {
        const char *intr = (op == TOK_PLUS_SAT) ? (is_signed ? "sadd" : "uadd")
                                                : (is_signed ? "ssub" : "usub");
        const char *res = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = call %s @llvm.%s.sat.%s(%s %s, %s %s)\n",
                       res, lty, intr, lty, lty, lv, lty, rv);
        return res;
    }
    case TOK_STAR_SAT: {
        const char *pair = fresh_tmp(cg);
        const char *val = fresh_tmp(cg);
        const char *ovf = fresh_tmp(cg);
        const char *res = fresh_tmp(cg);
        if (!is_signed) {
            cev_buf_printf(&cg->body_buf,
                           "  %s = call { %s, i1 } @llvm.umul.with.overflow.%s(%s %s, %s %s)\n",
                           pair, lty, lty, lty, lv, lty, rv);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 0\n", val, lty, pair);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 1\n", ovf, lty, pair);
            cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, %s -1, %s %s\n", res, ovf, lty, lty, val);
            return res;
        }
        int64_t mn = 0, mx = 0;
        emit_int_minmax(cg, ty, &mn, &mx);
        const char *x = fresh_tmp(cg);
        const char *neg = fresh_tmp(cg);
        const char *clamp = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = call { %s, i1 } @llvm.smul.with.overflow.%s(%s %s, %s %s)\n",
                       pair, lty, lty, lty, lv, lty, rv);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 0\n", val, lty, pair);
        cev_buf_printf(&cg->body_buf, "  %s = extractvalue { %s, i1 } %s, 1\n", ovf, lty, pair);
        cev_buf_printf(&cg->body_buf, "  %s = xor %s %s, %s\n", x, lty, lv, rv);
        cev_buf_printf(&cg->body_buf, "  %s = icmp slt %s %s, 0\n", neg, lty, x);
        cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, %s %lld, %s %lld\n",
                       clamp, neg, lty, (long long)mn, lty, (long long)mx);
        cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, %s %s, %s %s\n",
                       res, ovf, lty, clamp, lty, val);
        return res;
    }
    case TOK_AMP: {
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = and %s %s, %s\n", r, lty, lv, rv);
        return r;
    }
    case TOK_PIPE: {
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = or %s %s, %s\n", r, lty, lv, rv);
        return r;
    }
    case TOK_CARET: {
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = xor %s %s, %s\n", r, lty, lv, rv);
        return r;
    }
    case TOK_SHL:
    case TOK_SHR: {
        const char *sh_rv = rv;
        (void)bits;
        const char *r = fresh_tmp(cg);
        const char *ins = (op == TOK_SHL) ? "shl" : (is_signed ? "ashr" : "lshr");
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n", r, ins, lty, lv, sh_rv);
        return r;
    }
    default:
        return lv;
    }
}

static const char *emit_cast_val(LlCg *cg,
                                 const SemaType *src_ty,
                                 const SemaType *dst_ty,
                                 const char *val) {
    if (src_ty == NULL || dst_ty == NULL || val == NULL) return val;
    if (src_ty->kind == STY_ENUM && !src_ty->as.enm.decl->has_payload) {
        src_ty = src_ty->as.enm.decl->resolved_tag_type;
    }
    if (dst_ty->kind == STY_ENUM && !dst_ty->as.enm.decl->has_payload) {
        dst_ty = dst_ty->as.enm.decl->resolved_tag_type;
    }

    const char *slty = ll_type(cg, src_ty);
    const char *dlty = ll_type(cg, dst_ty);

    if (src_ty->kind == STY_PTR && dst_ty->kind == STY_PTR) return val;
    if (src_ty->kind == STY_FN && dst_ty->kind == STY_FN) return val;
    if (src_ty->kind == STY_NULL && dst_ty->kind == STY_PTR) return "null";

    if (src_ty->kind == STY_BOOL && dst_ty->kind == STY_INT) {
        uint8_t db = dst_ty->as.int_ty.is_size ? 64u : dst_ty->as.int_ty.bits;
        if (db == 8u) return val;
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = zext i8 %s to %s\n", r, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_INT) {
        uint8_t sb = src_ty->as.int_ty.is_size ? 64u : src_ty->as.int_ty.bits;
        uint8_t db = dst_ty->as.int_ty.is_size ? 64u : dst_ty->as.int_ty.bits;
        if (sb == db) return val;
        const char *r = fresh_tmp(cg);
        if (db < sb) {
            cev_buf_printf(&cg->body_buf, "  %s = trunc %s %s to %s\n", r, slty, val, dlty);
        } else if (src_ty->as.int_ty.is_signed) {
            cev_buf_printf(&cg->body_buf, "  %s = sext %s %s to %s\n", r, slty, val, dlty);
        } else {
            cev_buf_printf(&cg->body_buf, "  %s = zext %s %s to %s\n", r, slty, val, dlty);
        }
        return r;
    }
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_FLOAT) {
        const char *r = fresh_tmp(cg);
        const char *ins = src_ty->as.int_ty.is_signed ? "sitofp" : "uitofp";
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to %s\n", r, ins, slty, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_FLOAT && dst_ty->kind == STY_INT) {
        const char *r = fresh_tmp(cg);
        const char *ins = dst_ty->as.int_ty.is_signed ? "fptosi" : "fptoui";
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to %s\n", r, ins, slty, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_FLOAT && dst_ty->kind == STY_FLOAT) {
        if (src_ty->as.float_ty.bits == dst_ty->as.float_ty.bits) return val;
        const char *r = fresh_tmp(cg);
        const char *ins = (dst_ty->as.float_ty.bits > src_ty->as.float_ty.bits) ? "fpext" : "fptrunc";
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to %s\n", r, ins, slty, val, dlty);
        return r;
    }
    if (src_ty->kind == STY_PTR && dst_ty->kind == STY_INT) {
        const char *i64v = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", i64v, val);
        uint8_t db = dst_ty->as.int_ty.is_size ? 64u : dst_ty->as.int_ty.bits;
        if (db == 64u) return i64v;
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = trunc i64 %s to %s\n", r, i64v, dlty);
        return r;
    }
    if (src_ty->kind == STY_INT && dst_ty->kind == STY_PTR) {
        uint8_t sb = src_ty->as.int_ty.is_size ? 64u : src_ty->as.int_ty.bits;
        const char *i64v = val;
        if (sb < 64u) {
            const char *ext = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                           ext, src_ty->as.int_ty.is_signed ? "sext" : "zext", slty, val);
            i64v = ext;
        }
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = inttoptr i64 %s to ptr\n", r, i64v);
        return r;
    }
    return val;
}

static bool push_defer_scope(LlCg *cg,
                             bool is_loop,
                             size_t target_id,
                             bool has_res_slot,
                             size_t res_slot,
                             const SemaType *res_type,
                             const char *brk_lbl,
                             const char *cont_lbl) {
    LlDeferScope *sc = cev_arena_alloc(cg->arena, sizeof(LlDeferScope), sizeof(void *));
    if (sc == NULL) {
        cg->diags->oom = true;
        return false;
    }
    memset(sc, 0, sizeof(*sc));
    sc->parent = cg->defers;
    sc->is_loop = is_loop;
    sc->target_id = target_id;
    sc->has_res_slot = has_res_slot;
    sc->res_slot = res_slot;
    sc->res_type = res_type;
    if (brk_lbl != NULL) snprintf(sc->brk_lbl, sizeof(sc->brk_lbl), "%s", brk_lbl);
    if (cont_lbl != NULL) snprintf(sc->cont_lbl, sizeof(sc->cont_lbl), "%s", cont_lbl);
    cg->defers = sc;
    return true;
}

static void pop_defer_scope(LlCg *cg) {
    if (cg->defers != NULL) cg->defers = cg->defers->parent;
}

static void record_defer(LlCg *cg, const CevStmt *st) {
    LlDeferScope *sc = cg->defers;
    if (sc->count == sc->cap) {
        size_t new_cap = sc->cap == 0u ? 4u : sc->cap * 2u;
        const CevStmt **next = cev_arena_alloc(cg->arena, new_cap * sizeof(CevStmt *), sizeof(void *));
        if (next == NULL) {
            cg->diags->oom = true;
            return;
        }
        if (sc->count > 0u) memcpy(next, sc->stmts, sc->count * sizeof(CevStmt *));
        sc->stmts = next;
        sc->cap = new_cap;
    }
    sc->stmts[sc->count++] = st;
}

static void emit_scope_defers(LlCg *cg, const LlDeferScope *sc) {
    for (size_t i = sc->count; i > 0u && !cg->terminated; i--) {
        emit_stmt(cg, sc->stmts[i - 1u]);
    }
}

static void emit_all_defers(LlCg *cg) {
    for (const LlDeferScope *sc = cg->defers; sc != NULL && !cg->terminated; sc = sc->parent) {
        emit_scope_defers(cg, sc);
    }
}

static LlDeferScope *find_target_scope(LlCg *cg, size_t target_id) {
    for (LlDeferScope *sc = cg->defers; sc != NULL; sc = sc->parent) {
        if (sc->target_id == target_id) return sc;
    }
    return NULL;
}

static void emit_defers_up_to(LlCg *cg, const LlDeferScope *stop) {
    for (const LlDeferScope *sc = cg->defers; sc != NULL && !cg->terminated; sc = sc->parent) {
        emit_scope_defers(cg, sc);
        if (sc == stop) break;
    }
}

static void emit_shadow_spill_one(LlCg *cg, size_t u) {
    const LlSlotInfo *sl = &cg->slots[u];
    const char *dst = shadow_frame_ptr(cg, u);
    const char *src = slot_ptr(cg, u);
    if (sl->size <= 8u) {
        const char *v = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = load %s, ptr %s, align 1\n",
                       v, sl->ll_ty, src);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                       sl->ll_ty, v, dst);
    } else {
        emit_memcpy_bytes(cg, dst, src, sl->size);
    }
}

static void emit_shadow_reload_one(LlCg *cg, size_t u) {
    const LlSlotInfo *sl = &cg->slots[u];
    const char *src = shadow_frame_ptr(cg, u);
    const char *dst = slot_ptr(cg, u);
    if (sl->size <= 8u) {
        const char *v = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = load %s, ptr %s, align 1\n",
                       v, sl->ll_ty, src);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                       sl->ll_ty, v, dst);
    } else {
        emit_memcpy_bytes(cg, dst, src, sl->size);
    }
}

static void emit_cut_spills(LlCg *cg, size_t cut_idx) {
    if (!cg->is_frame_fn || cg->terminated) return;
    for (size_t u = 0u; u < cg->cur_fn->local_count; u++) {
        if (cev_frame_plan_should_spill(&cg->frame_plan, cut_idx, u)) {
            emit_shadow_spill_one(cg, u);
        }
    }
}

static void emit_cut_reloads(LlCg *cg, size_t cut_idx) {
    if (!cg->is_frame_fn) return;
    for (size_t u = 0u; u < cg->cur_fn->local_count; u++) {
        if (cev_frame_plan_should_reload(&cg->frame_plan, cut_idx, u)) {
            emit_shadow_reload_one(cg, u);
        }
    }
}

static void emit_loop_preheader_spills(LlCg *cg, size_t loop_idx) {
    if (!cg->is_frame_fn || cg->terminated) return;
    for (size_t u = 0u; u < cg->cur_fn->local_count; u++) {
        if (cev_frame_plan_should_loop_pre_spill(&cg->frame_plan, loop_idx, u)) {
            emit_shadow_spill_one(cg, u);
        }
    }
}

static void emit_loop_exit_reloads(LlCg *cg, size_t loop_idx) {
    if (!cg->is_frame_fn) return;
    for (size_t u = 0u; u < cg->cur_fn->local_count; u++) {
        if (cev_frame_plan_should_loop_exit_reload(&cg->frame_plan, loop_idx, u)) {
            emit_shadow_reload_one(cg, u);
        }
    }
}

static void emit_fn_return(LlCg *cg, bool has_val, size_t ret_val_slot) {
    if (cg->terminated) return;
    if (!cg->is_frame_fn) {
        if (!has_val || cg->cur_ret_type->kind == STY_VOID) {
            cev_buf_puts(&cg->body_buf, "  ret void\n");
        } else {
            const char *rv = emit_load_val(cg, slot_ptr(cg, ret_val_slot), cg->cur_ret_type);
            cev_buf_printf(&cg->body_buf, "  ret %s %s\n", ll_type(cg, cg->cur_ret_type), rv);
        }
        cg->terminated = true;
        return;
    }

    const char *cqe_p = fresh_tmp(cg);
    const char *tag_p = fresh_tmp(cg);
    const char *p0_p = fresh_tmp(cg);
    const char *p1_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 14\n", cqe_p);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevCqe, ptr %s, i32 0, i32 1\n", tag_p, cqe_p);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevCqe, ptr %s, i32 0, i32 4, i32 0\n", p0_p, cqe_p);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevCqe, ptr %s, i32 0, i32 4, i32 1\n", p1_p, cqe_p);
    cev_buf_printf(&cg->body_buf, "  store i32 0, ptr %s, align 8\n", tag_p);
    cev_buf_printf(&cg->body_buf, "  store i64 0, ptr %s, align 8\n", p0_p);
    cev_buf_printf(&cg->body_buf, "  store i64 0, ptr %s, align 8\n", p1_p);

    if (has_val && cg->cur_ret_type->kind != STY_VOID) {
        CevLlLayout rl = cev_ll_type_layout(cg->cur_ret_type);
        const char *rv_p = slot_ptr(cg, ret_val_slot);
        if (rl.size <= 16u) {
            emit_memcpy_bytes(cg, p0_p, rv_p, rl.size);
        } else {
            const char *sret_p = emit_load_val(cg, slot_ptr(cg, cg->sret_slot),
                                               &(SemaType){ .kind = STY_PTR });
            emit_memcpy_bytes(cg, sret_p, rv_p, rl.size);
        }
    }

    cev_buf_puts(&cg->body_buf,
                 "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)\n"
                 "  ret void\n");
    cg->terminated = true;
}

static void emit_yield_call(LlCg *cg) {
    if (cg->terminated || !cg->is_frame_fn) return;
    size_t nip = alloc_resume_ip(cg);
    emit_cut_spills(cg, nip - 1u);
    const char *ip_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 3\n", ip_p);
    cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    cev_buf_puts(&cg->body_buf,
                 "  musttail call preserve_nonecc void @cev_fast_yield(ptr %w, ptr %frame)\n"
                 "  ret void\n");
    char rlbl[32];
    snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
    emit_label(cg, rlbl);
    emit_cut_reloads(cg, nip - 1u);
}

static const char *emit_call_expr(LlCg *cg, const CevExpr *e) {
    if (e->as.call.is_enum_init) {
        const CevEnumDecl *ed = e->as.call.enum_decl;
        const CevEnumVariant *v = &ed->variants[e->as.call.variant_idx];
        const char *av = emit_expr(cg, e->as.call.args[0]);
        if (cg->terminated) return NULL;
        size_t eslot = alloc_temp_slot(cg, ed->resolved_type, expr_may_suspend(cg, e->as.call.args[0]));
        const char *ep = slot_ptr(cg, eslot);
        emit_memset_zero(cg, ep, cev_ll_type_layout(ed->resolved_type).size);
        const char *tag_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                       tag_p, (int)ed->name.len, ed->name.ptr, ep);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                       ll_type(cg, ed->resolved_tag_type),
                       format_enum_tag_imm(cg, ed, e->as.call.variant_idx), tag_p);
        const char *pay_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                       pay_p, (int)ed->name.len, ed->name.ptr, ep);
        emit_store_val(cg, pay_p, v->resolved_payload, av);
        return emit_load_val(cg, ep, ed->resolved_type);
    }

    const CevExpr *callee = e->as.call.callee;
    const SemaType *ft = callee->sema_type;
    const CevFnDecl *decl = ft->as.fn.decl;
    bool is_extern = ft->as.fn.is_extern;
    bool is_offloaded = e->as.call.is_offloaded;
    bool is_direct = (callee->kind == EXPR_IDENT && !callee->as.ident.is_local && decl != NULL);
    bool target_is_frame = is_extern ? false : ((decl != NULL) ? decl->lower_as_frame : !ft->as.fn.is_sync);
    bool needs_offload_dispatch = is_offloaded || (is_extern && !ft->as.fn.is_sync);

    /* Evaluate callee expression first if indirect (left-to-right). */
    size_t callee_slot = 0u;
    const char *callee_val = NULL;
    if (!is_direct) {
        callee_val = emit_expr(cg, callee);
        if (cg->terminated) return NULL;
        if (any_expr_after_suspends(cg, e->as.call.args, e->as.call.arg_count, (size_t)-1)) {
            SemaType ptr_ty = { .kind = STY_PTR };
            callee_slot = alloc_frame_fixed_slot(cg, &ptr_ty);
            emit_store_val(cg, slot_ptr(cg, callee_slot), &ptr_ty, callee_val);
            callee_val = NULL;
        }
    }

    /* Evaluate all arguments strictly left-to-right; spill into fixed frame slots only when a later arg suspends. */
    size_t argc = e->as.call.arg_count;
    size_t *arg_slots = NULL;
    const char **arg_vals = NULL;
    if (argc > 0u) {
        arg_slots = cev_arena_alloc(cg->arena, argc * sizeof(size_t), sizeof(void *));
        arg_vals = cev_arena_alloc(cg->arena, argc * sizeof(const char *), sizeof(void *));
        if (arg_slots == NULL || arg_vals == NULL) {
            cg->diags->oom = true;
            return NULL;
        }
        memset(arg_slots, 0, argc * sizeof(size_t));
        memset(arg_vals, 0, argc * sizeof(const char *));
        for (size_t i = 0u; i < argc; i++) {
            const char *v = emit_expr(cg, e->as.call.args[i]);
            if (cg->terminated) return NULL;
            if (any_expr_after_suspends(cg, e->as.call.args, argc, i)) {
                size_t sl = alloc_frame_fixed_slot(cg, ft->as.fn.param_types[i]);
                emit_store_val(cg, slot_ptr(cg, sl), ft->as.fn.param_types[i], v);
                arg_slots[i] = sl;
            } else {
                arg_vals[i] = v;
            }
        }
    }

    /* Path A: direct inline call (extern sync ccc or Track 1 preserve_nonecc). */
    if (!needs_offload_dispatch && !target_is_frame) {
        const char *fn_ref = NULL;
        if (is_direct) {
            CevBuf fb;
            cev_buf_init(&fb, cg->arena);
            if (is_extern) {
                cev_buf_putc(&fb, '@');
            } else {
                cev_buf_puts(&fb, "@cev_fn_");
            }
            cev_buf_put_str(&fb, decl->name);
            fn_ref = arena_dup_buf(cg, &fb);
        } else if (callee_val != NULL) {
            fn_ref = callee_val;
        } else {
            SemaType ptr_ty = { .kind = STY_PTR };
            fn_ref = emit_load_val(cg, slot_ptr(cg, callee_slot), &ptr_ty);
        }

        const char **final_args = NULL;
        if (argc > 0u) {
            final_args = cev_arena_alloc(cg->arena, argc * sizeof(const char *), sizeof(void *));
            if (final_args == NULL) { cg->diags->oom = true; return NULL; }
            for (size_t i = 0u; i < argc; i++) {
                final_args[i] = (arg_vals[i] != NULL)
                                    ? arg_vals[i]
                                    : emit_load_val(cg, slot_ptr(cg, arg_slots[i]), ft->as.fn.param_types[i]);
            }
        }

        const char *rty = ll_type(cg, ft->as.fn.ret_type);
        const char *res = NULL;
        if (is_extern) {
            if (ft->as.fn.ret_type->kind == STY_VOID) {
                cev_buf_printf(&cg->body_buf, "  call void %s(", fn_ref);
            } else {
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = call %s %s(", res, rty, fn_ref);
            }
            for (size_t i = 0u; i < argc; i++) {
                if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                cev_buf_printf(&cg->body_buf, "%s %s", ll_type(cg, ft->as.fn.param_types[i]), final_args[i]);
            }
            cev_buf_puts(&cg->body_buf, ")\n");
            return res;
        }

        const char *w_arg = cg->in_extern_ccc_fn ? "null" : "%w";
        if (ft->as.fn.ret_type->kind == STY_VOID) {
            cev_buf_printf(&cg->body_buf, "  call preserve_nonecc void %s(ptr %s", fn_ref, w_arg);
        } else {
            res = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = call preserve_nonecc %s %s(ptr %s", res, rty, fn_ref, w_arg);
        }
        for (size_t i = 0u; i < argc; i++) {
            cev_buf_printf(&cg->body_buf, ", %s %s", ll_type(cg, ft->as.fn.param_types[i]), final_args[i]);
        }
        cev_buf_puts(&cg->body_buf, ")\n");
        return res;
    }

    /* Path C2: offloaded extern or Track 1 call via dedicated blocking-pool thunk. */
    if (needs_offload_dispatch && (is_extern || !target_is_frame)) {
        const SemaType *ret_ty = ft->as.fn.ret_type;
        bool has_ret = (ret_ty->kind != STY_VOID);
        CevLlLayout rl = cev_ll_type_layout(ret_ty);
        bool uses_sret = has_ret && (rl.size > 16u);
        size_t res_slot = has_ret ? alloc_frame_fixed_slot(cg, ret_ty) : 0u;

        const char *fn_ref = NULL;
        if (is_direct) {
            CevBuf fb;
            cev_buf_init(&fb, cg->arena);
            if (is_extern) cev_buf_putc(&fb, '@');
            else cev_buf_puts(&fb, "@cev_fn_");
            cev_buf_put_str(&fb, decl->name);
            fn_ref = arena_dup_buf(cg, &fb);
        }

        const char *ded_p = fresh_tmp(cg);
        const char *ded_v = fresh_tmp(cg);
        const char *is_ded = fresh_tmp(cg);
        const char *ded_lbl = fresh_lbl(cg, "blk_inline");
        const char *off_lbl = fresh_lbl(cg, "blk_offload");
        const char *merge_lbl = fresh_lbl(cg, "blk_merge");
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 5\n", ded_p);
        cev_buf_printf(&cg->body_buf, "  %s = load i32, ptr %s, align 4\n", ded_v, ded_p);
        cev_buf_printf(&cg->body_buf, "  %s = icmp ne i32 %s, 0\n", is_ded, ded_v);
        emit_cond_br(cg, is_ded, ded_lbl, off_lbl);

        /* Fast inline execution when already on a dedicated blocking thread. */
        emit_label(cg, ded_lbl);
        {
            const char *cal_use = fn_ref;
            if (!is_direct) {
                if (callee_val != NULL) {
                    cal_use = callee_val;
                } else {
                    SemaType ptr_ty = { .kind = STY_PTR };
                    cal_use = emit_load_val(cg, slot_ptr(cg, callee_slot), &ptr_ty);
                }
            }
            const char **dargs = NULL;
            if (argc > 0u) {
                dargs = cev_arena_alloc(cg->arena, argc * sizeof(const char *), sizeof(void *));
                if (dargs == NULL) { cg->diags->oom = true; return NULL; }
                for (size_t i = 0u; i < argc; i++) {
                    dargs[i] = (arg_vals[i] != NULL)
                                   ? arg_vals[i]
                                   : emit_load_val(cg, slot_ptr(cg, arg_slots[i]), ft->as.fn.param_types[i]);
                }
            }
            const char *rty = ll_type(cg, ret_ty);
            const char *dv = NULL;
            if (is_extern) {
                if (!has_ret) {
                    cev_buf_printf(&cg->body_buf, "  call void %s(", cal_use);
                } else {
                    dv = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call %s %s(", dv, rty, cal_use);
                }
                for (size_t i = 0u; i < argc; i++) {
                    if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                    cev_buf_printf(&cg->body_buf, "%s %s", ll_type(cg, ft->as.fn.param_types[i]), dargs[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            } else {
                if (!has_ret) {
                    cev_buf_printf(&cg->body_buf, "  call preserve_nonecc void %s(ptr %%w", cal_use);
                } else {
                    dv = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call preserve_nonecc %s %s(ptr %%w", dv, rty, cal_use);
                }
                for (size_t i = 0u; i < argc; i++) {
                    cev_buf_printf(&cg->body_buf, ", %s %s", ll_type(cg, ft->as.fn.param_types[i]), dargs[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            }
            if (has_ret) {
                emit_store_val(cg, slot_ptr(cg, res_slot), ret_ty, dv);
            }
            emit_br(cg, merge_lbl);
        }

        /* Offload to the instance-shared dedicated blocking pool via thunk. */
        emit_label(cg, off_lbl);
        {
            CevBuf aty;
            cev_buf_init(&aty, cg->arena);
            cev_buf_puts(&aty, "{ ");
            bool first_f = true;
            uint64_t blk_sz = 0u;
            if (!is_direct) {
                cev_buf_puts(&aty, "ptr");
                blk_sz = 8u;
                first_f = false;
            }
            if (uses_sret) {
                if (!first_f) cev_buf_puts(&aty, ", ");
                cev_buf_puts(&aty, "ptr");
                blk_sz = align_up(blk_sz, 8u) + 8u;
                first_f = false;
            }
            for (size_t i = 0u; i < argc; i++) {
                if (!first_f) cev_buf_puts(&aty, ", ");
                CevLlLayout pl = cev_ll_type_layout(ft->as.fn.param_types[i]);
                blk_sz = align_up(blk_sz, pl.align) + pl.size;
                emit_ll_type_to(&aty, ft->as.fn.param_types[i]);
                first_f = false;
            }
            if (first_f) {
                cev_buf_puts(&aty, "i8");
                blk_sz = 1u;
            }
            cev_buf_puts(&aty, " }");
            const char *blk_args_ll = arena_dup_buf(cg, &aty);

            /* Escaping parameter packet read asynchronously by dedicated OS thread. */
            size_t blk_args_slot = alloc_frame_fixed_slot_ll(cg, blk_args_ll, blk_sz, 8u);
            const char *ap_ptr = slot_ptr(cg, blk_args_slot);
            size_t fi = 0u;
            if (!is_direct) {
                SemaType ptr_ty = { .kind = STY_PTR };
                const char *cv = (callee_val != NULL)
                                     ? callee_val
                                     : emit_load_val(cg, slot_ptr(cg, callee_slot), &ptr_ty);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, blk_args_ll, ap_ptr, fi++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", cv, fp);
            }
            if (uses_sret) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, blk_args_ll, ap_ptr, fi++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n",
                               slot_ptr(cg, res_slot), fp);
            }
            for (size_t i = 0u; i < argc; i++) {
                const char *av = (arg_vals[i] != NULL)
                                     ? arg_vals[i]
                                     : emit_load_val(cg, slot_ptr(cg, arg_slots[i]), ft->as.fn.param_types[i]);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, blk_args_ll, ap_ptr, fi++);
                emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            size_t tid = cg->thunk_id++;
            char tname[64];
            snprintf(tname, sizeof(tname), "@__cev_blk_thunk_%zu", tid);
            cev_buf_printf(&cg->thunks_buf,
                           "define internal void %s(ptr %%w_ded, ptr %%ap, ptr %%cqe_p) {\nentry:\n",
                           tname);
            size_t tfi = 0u;
            const char *tcal = fn_ref;
            if (!is_direct) {
                cev_buf_printf(&cg->thunks_buf,
                               "  %%t_cfp = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n",
                               blk_args_ll, tfi++);
                cev_buf_puts(&cg->thunks_buf, "  %t_cal = load ptr, ptr %t_cfp, align 1\n");
                tcal = "%t_cal";
            }
            if (uses_sret) {
                cev_buf_printf(&cg->thunks_buf,
                               "  %%t_sfp = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n",
                               blk_args_ll, tfi++);
                cev_buf_puts(&cg->thunks_buf, "  %t_sret = load ptr, ptr %t_sfp, align 1\n");
            }
            for (size_t i = 0u; i < argc; i++) {
                const char *pty = ll_type(cg, ft->as.fn.param_types[i]);
                cev_buf_printf(&cg->thunks_buf,
                               "  %%t_afp_%zu = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n",
                               i, blk_args_ll, tfi++);
                cev_buf_printf(&cg->thunks_buf,
                               "  %%t_a_%zu = load %s, ptr %%t_afp_%zu, align 1\n",
                               i, pty, i);
            }
            const char *rty = ll_type(cg, ret_ty);
            if (is_extern) {
                if (!has_ret) cev_buf_printf(&cg->thunks_buf, "  call void %s(", tcal);
                else cev_buf_printf(&cg->thunks_buf, "  %%t_rv = call %s %s(", rty, tcal);
                for (size_t i = 0u; i < argc; i++) {
                    if (i > 0u) cev_buf_puts(&cg->thunks_buf, ", ");
                    cev_buf_printf(&cg->thunks_buf, "%s %%t_a_%zu",
                                   ll_type(cg, ft->as.fn.param_types[i]), i);
                }
                cev_buf_puts(&cg->thunks_buf, ")\n");
            } else {
                if (!has_ret) cev_buf_printf(&cg->thunks_buf, "  call preserve_nonecc void %s(ptr %%w_ded", tcal);
                else cev_buf_printf(&cg->thunks_buf, "  %%t_rv = call preserve_nonecc %s %s(ptr %%w_ded", rty, tcal);
                for (size_t i = 0u; i < argc; i++) {
                    cev_buf_printf(&cg->thunks_buf, ", %s %%t_a_%zu",
                                   ll_type(cg, ft->as.fn.param_types[i]), i);
                }
                cev_buf_puts(&cg->thunks_buf, ")\n");
            }
            if (has_ret) {
                if (uses_sret) {
                    cev_buf_printf(&cg->thunks_buf, "  store %s %%t_rv, ptr %%t_sret, align 1\n", rty);
                } else {
                    cev_buf_puts(&cg->thunks_buf,
                                 "  %t_p0 = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 4, i32 0\n");
                    cev_buf_printf(&cg->thunks_buf, "  store %s %%t_rv, ptr %%t_p0, align 1\n", rty);
                }
            }
            cev_buf_puts(&cg->thunks_buf, "  ret void\n}\n\n");

            size_t nip = alloc_resume_ip(cg);
            emit_cut_spills(cg, nip - 1u);
            const char *ip_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 3\n", ip_p);
            cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
            cev_buf_printf(&cg->body_buf,
                           "  call void @cev_os_offload_thunk(ptr %%w, ptr %%frame, ptr %s, ptr %s)\n",
                           tname, ap_ptr);
            cev_buf_puts(&cg->body_buf,
                         "  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)\n"
                         "  ret void\n");
            char rlbl[32];
            snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
            emit_label(cg, rlbl);
            emit_cut_reloads(cg, nip - 1u);
            if (has_ret && !uses_sret) {
                const char *in_p = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 7, i32 4, i32 0\n",
                               in_p);
                const char *rv = emit_load_val(cg, in_p, ret_ty);
                emit_store_val(cg, slot_ptr(cg, res_slot), ret_ty, rv);
            }
            emit_br(cg, merge_lbl);
        }

        emit_label(cg, merge_lbl);
        if (!has_ret) return NULL;
        return emit_load_val(cg, slot_ptr(cg, res_slot), ret_ty);
    }

    /* Path B & C1: Track 2 Heap Frame call via w->scratch_sqe (fast-path or @offload SQE). */
    bool uses_sret = false;
    uint64_t abytes = fn_args_layout_size(ft, &uses_sret);
    const char *args_ll = build_args_ll_type(cg, ft);
    size_t ret_slot = 0u;
    if (uses_sret) {
        ret_slot = alloc_frame_fixed_slot(cg, ft->as.fn.ret_type);
    }

    const char *sqe_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 13\n", sqe_p);
    const char *sqe_args_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 7\n", sqe_args_p, sqe_p);
    emit_memset_zero(cg, sqe_args_p, 32u);

    const char *pack_dst = sqe_args_p;
    if (abytes > 32u) {
        size_t out_args_slot = alloc_frame_fixed_slot_ll(cg, args_ll, abytes, 8u);
        pack_dst = slot_ptr(cg, out_args_slot);
        emit_memset_zero(cg, pack_dst, abytes);
        const char *ap_i = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", ap_i, pack_dst);
        cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", ap_i, sqe_args_p);
    }

    size_t field_idx = 0u;
    if (uses_sret) {
        const char *srp = slot_ptr(cg, ret_slot);
        const char *fp = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                       fp, args_ll, pack_dst, field_idx++);
        cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", srp, fp);
    }
    for (size_t i = 0u; i < argc; i++) {
        const char *av = (arg_vals[i] != NULL)
                             ? arg_vals[i]
                             : emit_load_val(cg, slot_ptr(cg, arg_slots[i]), ft->as.fn.param_types[i]);
        const char *fp = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                       fp, args_ll, pack_dst, field_idx++);
        emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
    }

    const char *op_p = fresh_tmp(cg);
    const char *fl_p = fresh_tmp(cg);
    const char *sl_p = fresh_tmp(cg);
    const char *kd_p = fresh_tmp(cg);
    const char *tg_p = fresh_tmp(cg);
    const char *ud_p = fresh_tmp(cg);
    const char *ax_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 0\n", op_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 1, ptr %s, align 8\n", op_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 1\n", fl_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", fl_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 2\n", sl_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 4\n", sl_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 3\n", kd_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", kd_p);

    const char *tg_val = fresh_tmp(cg);
    if (is_direct) {
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                       tg_val, (int)decl->name.len, decl->name.ptr);
    } else {
        SemaType ptr_ty = { .kind = STY_PTR };
        const char *cv = (callee_val != NULL) ? callee_val : emit_load_val(cg, slot_ptr(cg, callee_slot), &ptr_ty);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", tg_val, cv);
    }
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 4\n", tg_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", tg_val, tg_p);

    const char *ud_val = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %%frame to i64\n", ud_val);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 5\n", ud_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", ud_val, ud_p);

    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 6\n", ax_p, sqe_p);
    if (is_direct) {
        const char *fsz = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                       fsz, (int)decl->name.len, decl->name.ptr);
        cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", fsz, ax_p);
    } else {
        /* Indirect async fn pointer calls allocate a 2048B size-class 5 frame from the worker pool. */
        cev_buf_printf(&cg->body_buf, "  store i64 2048, ptr %s, align 8\n", ax_p);
    }

    size_t nip = alloc_resume_ip(cg);
    emit_cut_spills(cg, nip - 1u);
    const char *ip_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 3\n", ip_p);
    cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    if (is_offloaded) {
        const char *ded_p = fresh_tmp(cg);
        const char *ded_v = fresh_tmp(cg);
        const char *is_ded = fresh_tmp(cg);
        const char *ded_lbl = fresh_lbl(cg, "off_inline");
        const char *pool_lbl = fresh_lbl(cg, "off_pool");
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 5\n", ded_p);
        cev_buf_printf(&cg->body_buf, "  %s = load i32, ptr %s, align 4\n", ded_v, ded_p);
        cev_buf_printf(&cg->body_buf, "  %s = icmp ne i32 %s, 0\n", is_ded, ded_v);
        emit_cond_br(cg, is_ded, ded_lbl, pool_lbl);
        emit_label(cg, ded_lbl);
        cev_buf_puts(&cg->body_buf,
                     "  musttail call preserve_nonecc void @cev_fast_call_sqe(ptr %w, ptr null)\n"
                     "  ret void\n");
        emit_label(cg, pool_lbl);
        cev_buf_puts(&cg->body_buf,
                     "  call void @cev_os_offload_sqe(ptr %w)\n"
                     "  musttail call preserve_nonecc void @cev_worker_next(ptr %w, ptr null)\n"
                     "  ret void\n");
    } else {
        cev_buf_puts(&cg->body_buf,
                     "  musttail call preserve_nonecc void @cev_fast_call_sqe(ptr %w, ptr null)\n"
                     "  ret void\n");
    }
    char rlbl[32];
    snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
    emit_label(cg, rlbl);
    emit_cut_reloads(cg, nip - 1u);

    if (ft->as.fn.ret_type->kind == STY_VOID) return NULL;
    if (uses_sret) {
        return emit_load_val(cg, slot_ptr(cg, ret_slot), ft->as.fn.ret_type);
    }
    const char *in_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 7, i32 4, i32 0\n",
                   in_p);
    return emit_load_val(cg, in_p, ft->as.fn.ret_type);
}

static void emit_print_builtin(LlCg *cg, const CevExpr *e, bool newline) {
    for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
        if (i > 0u) {
            cev_buf_puts(&cg->body_buf, "  call void @cev_rt_print_byte(i32 32)\n");
        }
        const CevExpr *arg = e->as.builtin.args[i];
        const SemaType *at = arg->sema_type;
        const char *av = emit_expr(cg, arg);
        if (cg->terminated) return;
        if (at->kind == STY_STR) {
            const char *sp = fresh_tmp(cg);
            const char *sl = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_str %s, 0\n", sp, av);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_str %s, 1\n", sl, av);
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_str(ptr %s, i64 %s)\n", sp, sl);
        } else if (at->kind == STY_BOOL) {
            const char *bv = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = zext i8 %s to i32\n", bv, av);
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_bool(i32 %s)\n", bv);
        } else if (at->kind == STY_INT) {
            uint8_t bits = at->as.int_ty.is_size ? 64u : at->as.int_ty.bits;
            const char *v64 = av;
            if (bits < 64u) {
                const char *ext = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                               ext, at->as.int_ty.is_signed ? "sext" : "zext", ll_type(cg, at), av);
                v64 = ext;
            }
            if (at->as.int_ty.is_signed) {
                cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_i64(i64 %s)\n", v64);
            } else {
                cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_u64(i64 %s)\n", v64);
            }
        } else if (at->kind == STY_FLOAT) {
            const char *dv = av;
            if (at->as.float_ty.bits == 32u) {
                const char *ext = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = fpext float %s to double\n", ext, av);
                dv = ext;
            }
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_f64(double %s)\n", dv);
        } else if (at->kind == STY_PTR) {
            cev_buf_printf(&cg->body_buf, "  call void @cev_rt_print_ptr(ptr %s)\n", av);
        }
    }
    if (newline) {
        cev_buf_puts(&cg->body_buf, "  call void @cev_rt_print_byte(i32 10)\n");
    }
}

static const char *emit_local_lvalue_offset(LlCg *cg, const CevExpr *e, size_t *out_root_lid) {
    if (e->kind == EXPR_IDENT) {
        *out_root_lid = e->as.ident.local_id;
        return "0";
    }
    if (e->kind == EXPR_POSTFIX_FIELD) {
        const char *base_off = emit_local_lvalue_offset(cg, e->as.field.target, out_root_lid);
        if (cg->terminated) return NULL;
        const CevStructDecl *sd = e->as.field.target->sema_type->as.strct.decl;
        size_t fi = 0u;
        for (size_t i = 0u; i < sd->field_count; i++) {
            if (cev_str_eq(sd->fields[i].name, e->as.field.field)) { fi = i; break; }
        }
        const char *fp = fresh_tmp(cg);
        const char *foff = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr %%cev_s_%.*s, ptr null, i32 0, i32 %zu\n",
                       fp, (int)sd->name.len, sd->name.ptr, fi);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", foff, fp);
        if (strcmp(base_off, "0") == 0) return foff;
        const char *sum = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %s\n", sum, base_off, foff);
        return sum;
    }
    /* EXPR_POSTFIX_INDEX */
    const char *base_off = emit_local_lvalue_offset(cg, e->as.index.target, out_root_lid);
    if (cg->terminated) return NULL;
    bool spill_base = (strcmp(base_off, "0") != 0) && expr_may_suspend(cg, e->as.index.index);
    size_t bslot = 0u;
    SemaType i64_ty;
    memset(&i64_ty, 0, sizeof(i64_ty));
    i64_ty.kind = STY_INT;
    i64_ty.as.int_ty.bits = 64u;
    if (spill_base) {
        bslot = alloc_frame_fixed_slot(cg, &i64_ty);
        emit_store_val(cg, slot_ptr(cg, bslot), &i64_ty, base_off);
    }
    const char *iv = emit_expr(cg, e->as.index.index);
    if (cg->terminated) return NULL;
    if (spill_base) {
        base_off = emit_load_val(cg, slot_ptr(cg, bslot), &i64_ty);
    }
    const SemaType *it = e->as.index.index->sema_type;
    const char *i64v = iv;
    uint8_t bits = it->as.int_ty.is_size ? 64u : it->as.int_ty.bits;
    if (bits < 64u) {
        const char *ext = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                       ext, it->as.int_ty.is_signed ? "sext" : "zext", ll_type(cg, it), iv);
        i64v = ext;
    }
    const char *ep = fresh_tmp(cg);
    const char *eoff = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr %s, ptr null, i64 0, i64 %s\n",
                   ep, ll_type(cg, e->as.index.target->sema_type), i64v);
    cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", eoff, ep);
    if (strcmp(base_off, "0") == 0) return eoff;
    const char *sum = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %s\n", sum, base_off, eoff);
    return sum;
}

static const char *emit_addr(LlCg *cg, const CevExpr *e) {
    if (e == NULL || cg->terminated) return NULL;
    switch (e->kind) {
    case EXPR_IDENT:
        if (e->as.ident.is_local) {
            return slot_ptr(cg, e->as.ident.local_id);
        }
        break;
    case EXPR_POSTFIX_DEREF:
        return emit_expr(cg, e->as.unary.target);
    case EXPR_POSTFIX_INDEX: {
        bool has_idx = false;
        size_t root_lid = 0u;
        if (cg->is_frame_fn && cev_is_local_rooted_lvalue(e, &has_idx, &root_lid) &&
            expr_may_suspend(cg, e)) {
            const char *off_v = emit_local_lvalue_offset(cg, e, &root_lid);
            if (cg->terminated) return NULL;
            const char *el_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 %s\n",
                           el_p, slot_ptr(cg, root_lid), off_v);
            return el_p;
        }
        bool spilled = cg->is_frame_fn && expr_may_suspend(cg, e->as.index.index);
        bool prev_cross = cg->addr_crosses_cut;
        if (spilled) cg->addr_crosses_cut = true;
        const char *arr_p = emit_addr(cg, e->as.index.target);
        cg->addr_crosses_cut = prev_cross;
        if (cg->terminated) return NULL;
        size_t p_slot = 0u;
        if (spilled) {
            SemaType ptr_ty = { .kind = STY_PTR };
            p_slot = alloc_frame_fixed_slot(cg, &ptr_ty);
            emit_store_val(cg, slot_ptr(cg, p_slot), &ptr_ty, arr_p);
        }
        const char *iv = emit_expr(cg, e->as.index.index);
        if (cg->terminated) return NULL;
        if (spilled) {
            SemaType ptr_ty = { .kind = STY_PTR };
            arr_p = emit_load_val(cg, slot_ptr(cg, p_slot), &ptr_ty);
        }
        const SemaType *it = e->as.index.index->sema_type;
        const char *i64v = iv;
        uint8_t bits = it->as.int_ty.is_size ? 64u : it->as.int_ty.bits;
        if (bits < 64u) {
            const char *ext = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                           ext, it->as.int_ty.is_signed ? "sext" : "zext", ll_type(cg, it), iv);
            i64v = ext;
        }
        const char *el_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %s\n",
                       el_p, ll_type(cg, e->as.index.target->sema_type), arr_p, i64v);
        return el_p;
    }
    case EXPR_POSTFIX_FIELD: {
        const SemaType *tt = e->as.field.target->sema_type;
        if (tt->kind == STY_STRUCT) {
            const CevStructDecl *sd = tt->as.strct.decl;
            size_t fi = 0u;
            for (size_t i = 0u; i < sd->field_count; i++) {
                if (cev_str_eq(sd->fields[i].name, e->as.field.field)) { fi = i; break; }
            }
            const char *sp = emit_addr(cg, e->as.field.target);
            if (cg->terminated) return NULL;
            const char *fp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_s_%.*s, ptr %s, i32 0, i32 %zu\n",
                           fp, (int)sd->name.len, sd->name.ptr, sp, fi);
            return fp;
        }
        break;
    }
    default:
        break;
    }
    /* Fallback for rvalue aggregate/enum/array whose address is required. */
    const char *v = emit_expr(cg, e);
    if (cg->terminated || v == NULL) return NULL;
    size_t sl = alloc_temp_slot(cg, e->sema_type, cg->addr_crosses_cut);
    const char *sp = slot_ptr(cg, sl);
    emit_store_val(cg, sp, e->sema_type, v);
    return sp;
}

static void emit_switch_node(LlCg *cg,
                             const CevExpr *sw,
                             bool has_res_slot,
                             size_t res_slot,
                             const SemaType *res_type) {
    const CevExpr *cond = sw->as.switch_expr.cond;
    const SemaType *ct = cond->sema_type;
    bool cond_is_ptr = sw->as.switch_expr.cond_is_ptr;
    const CevEnumDecl *ed = NULL;
    if (cond_is_ptr) ed = ct->as.ptr.inner->as.enm.decl;
    else if (ct->kind == STY_ENUM) ed = ct->as.enm.decl;

    bool is_payload_enum = (ed != NULL && ed->has_payload);
    size_t ptr_slot = 0u;
    const char *tag_val = NULL;
    const SemaType *tag_ty = NULL;

    if (is_payload_enum) {
        SemaType ptr_ty = { .kind = STY_PTR };
        const char *ep = cond_is_ptr ? emit_expr(cg, cond) : emit_addr(cg, cond);
        if (cg->terminated) return;
        ptr_slot = alloc_temp_slot(cg, &ptr_ty, false);
        emit_store_val(cg, slot_ptr(cg, ptr_slot), &ptr_ty, ep);
        const char *tag_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                       tag_p, (int)ed->name.len, ed->name.ptr, ep);
        tag_ty = ed->resolved_tag_type;
        tag_val = emit_load_val(cg, tag_p, tag_ty);
    } else {
        tag_val = emit_expr(cg, cond);
        if (cg->terminated) return;
        tag_ty = (ed != NULL) ? ed->resolved_tag_type : ct;
    }

    const char *tag_ll = ll_type(cg, tag_ty);
    size_t arm_count = sw->as.switch_expr.arm_count;
    const char **arm_lbls = cev_arena_alloc(cg->arena, arm_count * sizeof(const char *), sizeof(void *));
    if (arm_lbls == NULL) { cg->diags->oom = true; return; }
    const char *else_lbl = NULL;
    const char *end_lbl = fresh_lbl(cg, "sw_end");
    for (size_t i = 0u; i < arm_count; i++) {
        arm_lbls[i] = fresh_lbl(cg, sw->as.switch_expr.arms[i].is_else ? "sw_else" : "sw_arm");
        if (sw->as.switch_expr.arms[i].is_else) else_lbl = arm_lbls[i];
    }
    const char *default_lbl = (else_lbl != NULL) ? else_lbl : fresh_lbl(cg, "sw_unreach");

    cev_buf_printf(&cg->body_buf, "  switch %s %s, label %%%s [\n", tag_ll, tag_val, default_lbl);
    for (size_t i = 0u; i < arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        if (arm->is_else) continue;
        for (size_t j = 0u; j < arm->pat_count; j++) {
            const CevSwitchPat *pat = &arm->pats[j];
            if (ed != NULL) {
                cev_buf_printf(&cg->body_buf, "    %s %s, label %%%s\n",
                               tag_ll, format_enum_tag_imm(cg, ed, pat->resolved_variant_idx), arm_lbls[i]);
            } else {
                cev_buf_printf(&cg->body_buf, "    %s %s, label %%%s\n",
                               tag_ll, format_int_imm(cg, tag_ty, pat->resolved_i64, pat->resolved_u64), arm_lbls[i]);
            }
        }
    }
    cev_buf_puts(&cg->body_buf, "  ]\n");
    cg->terminated = true;

    bool any_fallthrough = false;
    for (size_t i = 0u; i < arm_count; i++) {
        const CevSwitchArm *arm = &sw->as.switch_expr.arms[i];
        emit_label(cg, arm_lbls[i]);
        if (!arm->is_else && is_payload_enum && arm->pat_count == 1u) {
            const CevSwitchPat *pat = &arm->pats[0];
            if (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR) {
                SemaType ptr_ty = { .kind = STY_PTR };
                const char *ep = emit_load_val(cg, slot_ptr(cg, ptr_slot), &ptr_ty);
                const char *pay_p = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                               pay_p, (int)ed->name.len, ed->name.ptr, ep);
                const char *bp = slot_ptr(cg, pat->local_id);
                if (pat->bind_kind == SBIND_PTR || cond_is_ptr) {
                    emit_store_val(cg, bp, &ptr_ty, pay_p);
                } else {
                    emit_memcpy_bytes(cg, bp, pay_p, cev_ll_type_layout(pat->resolved_bind_type).size);
                }
            }
        }

        const CevExpr *body = arm->body;
        if (has_res_slot && !arm->body_is_noreturn) {
            const char *bv = emit_expr(cg, body);
            if (!cg->terminated && bv != NULL) {
                emit_store_val(cg, slot_ptr(cg, res_slot), res_type, bv);
            }
        } else if (body->kind == EXPR_BLOCK && !body->as.block.is_value_block) {
            const char *blk_end = fresh_lbl(cg, "swblk_end");
            emit_block(cg, body, false, body->as.block.codegen_id, false, 0u, NULL, blk_end, NULL);
            if (!cg->terminated) emit_br(cg, blk_end);
            emit_label(cg, blk_end);
        } else {
            (void)emit_expr(cg, body);
        }

        if (!cg->terminated) {
            if (arm->body_is_noreturn) {
                cev_buf_puts(&cg->body_buf, "  unreachable\n");
                cg->terminated = true;
            } else {
                any_fallthrough = true;
                emit_br(cg, end_lbl);
            }
        }
    }

    if (else_lbl == NULL) {
        emit_label(cg, default_lbl);
        cev_buf_puts(&cg->body_buf, "  unreachable\n");
        cg->terminated = true;
    }
    if (any_fallthrough) {
        emit_label(cg, end_lbl);
    } else {
        cg->terminated = true;
    }
}

static const char *emit_expr(LlCg *cg, const CevExpr *e) {
    if (e == NULL || cg->terminated) return NULL;
    switch (e->kind) {
    case EXPR_INT: {
        uint64_t mag = 0u;
        parse_u64_lit(e->as.num_lit.text, &mag);
        if (e->sema_type->kind == STY_FLOAT) {
            double dv = (double)mag;
            if (e->as.num_lit.is_neg) dv = -dv;
            if (e->sema_type->as.float_ty.bits == 32u) dv = (double)(float)dv;
            uint64_t bits = 0u;
            memcpy(&bits, &dv, sizeof(bits));
            if (e->sema_type->as.float_ty.bits == 32u) bits &= ~((1ULL << 29) - 1ULL);
            char buf[32];
            snprintf(buf, sizeof(buf), "0x%016llX", (unsigned long long)bits);
            return arena_strdup(cg, buf);
        }
        int64_t vs = e->as.num_lit.is_neg ? (int64_t)(0ULL - mag) : (int64_t)mag;
        return format_int_imm(cg, e->sema_type, vs, mag);
    }
    case EXPR_FLOAT:
        return emit_float_hex(cg, e->as.num_lit.text, e->as.num_lit.is_neg,
                              e->sema_type->as.float_ty.bits == 32u);
    case EXPR_STR: {
        const char *g = intern_cstr(cg, e->as.str_lit.bytes, e->as.str_lit.byte_len);
        const char *s0 = fresh_tmp(cg);
        const char *s1 = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = insertvalue %%cev_str undef, ptr %s, 0\n", s0, g);
        cev_buf_printf(&cg->body_buf, "  %s = insertvalue %%cev_str %s, i64 %zu, 1\n",
                       s1, s0, e->as.str_lit.byte_len);
        return s1;
    }
    case EXPR_CHAR:
        return format_int_imm(cg, e->sema_type, (int64_t)e->as.char_lit.value, (uint64_t)e->as.char_lit.value);
    case EXPR_BOOL:
        return e->as.bool_lit.value ? "1" : "0";
    case EXPR_NULL:
        return "null";
    case EXPR_IDENT:
        if (e->as.ident.is_local) {
            return emit_load_val(cg, slot_ptr(cg, e->as.ident.local_id), e->sema_type);
        }
        if (e->sema_type != NULL && e->sema_type->kind == STY_FN && e->sema_type->as.fn.decl != NULL) {
            const CevFnDecl *d = e->sema_type->as.fn.decl;
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            if (d->is_extern) {
                cev_buf_putc(&b, '@');
                cev_buf_put_str(&b, d->name);
            } else {
                cev_buf_puts(&b, "@cev_fn_");
                cev_buf_put_str(&b, d->name);
                if (d->lower_as_frame) cev_buf_puts(&b, "_step");
            }
            return arena_dup_buf(cg, &b);
        }
        return "null";
    case EXPR_STRUCT_LIT: {
        const CevStructDecl *sd = e->sema_type->as.strct.decl;
        size_t sl = alloc_temp_slot(cg, e->sema_type, expr_may_suspend(cg, e));
        emit_memset_zero(cg, slot_ptr(cg, sl), cev_ll_type_layout(e->sema_type).size);
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            const CevStructInitField *inf = &e->as.struct_lit.fields[i];
            size_t fi = 0u;
            for (size_t k = 0u; k < sd->field_count; k++) {
                if (cev_str_eq(sd->fields[k].name, inf->name)) { fi = k; break; }
            }
            const char *fv = emit_expr(cg, inf->value);
            if (cg->terminated) return NULL;
            const char *sp = slot_ptr(cg, sl);
            const char *fp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_s_%.*s, ptr %s, i32 0, i32 %zu\n",
                           fp, (int)sd->name.len, sd->name.ptr, sp, fi);
            emit_store_val(cg, fp, sd->fields[fi].resolved_type, fv);
        }
        return emit_load_val(cg, slot_ptr(cg, sl), e->sema_type);
    }
    case EXPR_ARRAY_LIT: {
        size_t sl = alloc_temp_slot(cg, e->sema_type, expr_may_suspend(cg, e));
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            const char *ev = emit_expr(cg, e->as.array_lit.elems[i]);
            if (cg->terminated) return NULL;
            const char *ap = slot_ptr(cg, sl);
            const char *ep = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %zu\n",
                           ep, ll_type(cg, e->sema_type), ap, i);
            emit_store_val(cg, ep, e->sema_type->as.array.elem, ev);
        }
        return emit_load_val(cg, slot_ptr(cg, sl), e->sema_type);
    }
    case EXPR_POSTFIX_DEREF: {
        const char *p = emit_expr(cg, e->as.unary.target);
        if (cg->terminated) return NULL;
        return emit_load_val(cg, p, e->sema_type);
    }
    case EXPR_POSTFIX_ADDR:
        return emit_addr(cg, e->as.unary.target);
    case EXPR_POSTFIX_UNWRAP:
        return emit_expr(cg, e->as.unary.target);
    case EXPR_POSTFIX_INDEX: {
        const char *ep = emit_addr(cg, e);
        if (cg->terminated) return NULL;
        return emit_load_val(cg, ep, e->sema_type);
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_enum_val) {
            const CevEnumDecl *ed = e->as.field.enum_decl;
            if (!ed->has_payload) {
                return format_enum_tag_imm(cg, ed, e->as.field.variant_idx);
            }
            size_t sl = alloc_temp_slot(cg, ed->resolved_type, false);
            const char *ep = slot_ptr(cg, sl);
            emit_memset_zero(cg, ep, cev_ll_type_layout(ed->resolved_type).size);
            const char *tp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                           tp, (int)ed->name.len, ed->name.ptr, ep);
            cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                           ll_type(cg, ed->resolved_tag_type),
                           format_enum_tag_imm(cg, ed, e->as.field.variant_idx), tp);
            return emit_load_val(cg, ep, ed->resolved_type);
        }
        const SemaType *tt = e->as.field.target->sema_type;
        if (tt->kind == STY_ARRAY) {
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                return emit_addr(cg, e->as.field.target);
            }
            (void)emit_expr(cg, e->as.field.target);
            char buf[32];
            snprintf(buf, sizeof(buf), "%llu", (unsigned long long)tt->as.array.len);
            return arena_strdup(cg, buf);
        }
        if (tt->kind == STY_STR) {
            const char *sv = emit_expr(cg, e->as.field.target);
            if (cg->terminated) return NULL;
            const char *r = fresh_tmp(cg);
            unsigned fi = cev_str_eq_cstr(e->as.field.field, "ptr") ? 0u : 1u;
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_str %s, %u\n", r, sv, fi);
            return r;
        }
        const char *fp = emit_addr(cg, e);
        if (cg->terminated) return NULL;
        return emit_load_val(cg, fp, e->sema_type);
    }
    case EXPR_POSTFIX_CAST: {
        const char *v = emit_expr(cg, e->as.cast.target);
        if (cg->terminated) return NULL;
        return emit_cast_val(cg, e->as.cast.target->sema_type, e->as.cast.resolved_type, v);
    }
    case EXPR_POSTFIX_SIZE: {
        (void)emit_expr(cg, e->as.unary.target);
        if (cg->terminated) return NULL;
        const char *r = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr getelementptr (%s, ptr null, i32 1) to i64\n",
                       r, ll_type(cg, e->as.unary.target->sema_type));
        return r;
    }
    case EXPR_POSTFIX_TAG: {
        const CevEnumDecl *ed = e->as.unary.target->sema_type->as.enm.decl;
        if (!ed->has_payload) {
            return emit_expr(cg, e->as.unary.target);
        }
        const char *ep = emit_addr(cg, e->as.unary.target);
        if (cg->terminated) return NULL;
        const char *tp = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                       tp, (int)ed->name.len, ed->name.ptr, ep);
        return emit_load_val(cg, tp, ed->resolved_tag_type);
    }
    case EXPR_CALL:
        return emit_call_expr(cg, e);
    case EXPR_BUILTIN_CALL: {
        CevStr n = e->as.builtin.name;
        if (cev_str_eq_cstr(n, "@print")) { emit_print_builtin(cg, e, false); return NULL; }
        if (cev_str_eq_cstr(n, "@println")) { emit_print_builtin(cg, e, true); return NULL; }
        if (cev_str_eq_cstr(n, "@yield")) { emit_yield_call(cg); return NULL; }
        if (cev_str_eq_cstr(n, "@offload")) { return emit_call_expr(cg, e->as.builtin.args[0]); }
        if (cev_str_eq_cstr(n, "@mode_require")) {
            if (!cg->safety_checks) return NULL;
            const char *w_null = fresh_tmp(cg);
            const char *chk_bb = fresh_lbl(cg, "mode_chk");
            const char *trap_bb = fresh_lbl(cg, "mode_trap");
            const char *ok_bb = fresh_lbl(cg, "mode_ok");
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq ptr %%w, null\n", w_null);
            emit_cond_br(cg, w_null, trap_bb, chk_bb);
            emit_label(cg, chk_bb);
            const char *ded_p = fresh_tmp(cg);
            const char *ded_v = fresh_tmp(cg);
            const char *is_ded = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 5\n", ded_p);
            cev_buf_printf(&cg->body_buf, "  %s = load i32, ptr %s, align 4\n", ded_v, ded_p);
            cev_buf_printf(&cg->body_buf, "  %s = icmp ne i32 %s, 0\n", is_ded, ded_v);
            emit_cond_br(cg, is_ded, ok_bb, trap_bb);
            emit_label(cg, trap_bb);
            emit_trap_bb(cg, "@.trap.mode_offload");
            emit_label(cg, ok_bb);
            return NULL;
        }
        const char *av = emit_expr(cg, e->as.builtin.args[0]);
        if (cg->terminated) return NULL;
        if (cev_str_eq_cstr(n, "@not")) {
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = xor i8 %s, 1\n", r, av);
            return r;
        }
        if (cev_str_eq_cstr(n, "@neg")) {
            if (e->sema_type->kind == STY_FLOAT) {
                const char *r = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = fneg %s %s\n", r, ll_type(cg, e->sema_type), av);
                return r;
            }
            if (!cg->safety_checks) {
                const char *r = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = sub nsw %s 0, %s\n",
                               r, ll_type(cg, e->sema_type), av);
                return r;
            }
            int64_t mn = 0, mx = 0;
            emit_int_minmax(cg, e->sema_type, &mn, &mx);
            const char *lty = ll_type(cg, e->sema_type);
            const char *is_min = fresh_tmp(cg);
            const char *trap_bb = fresh_lbl(cg, "neg_trap");
            const char *ok_bb = fresh_lbl(cg, "neg_ok");
            cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, %lld\n", is_min, lty, av, (long long)mn);
            emit_cond_br(cg, is_min, trap_bb, ok_bb);
            emit_label(cg, trap_bb);
            emit_trap_bb(cg, "@.trap.ovf");
            emit_label(cg, ok_bb);
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = sub %s 0, %s\n", r, lty, av);
            return r;
        }
        if (cev_str_eq_cstr(n, "@bnot")) {
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = xor %s %s, -1\n", r, ll_type(cg, e->sema_type), av);
            return r;
        }
        return NULL;
    }
    case EXPR_BINARY: {
        CevTokenKind op = e->as.binary.op;
        if (op == TOK_AND_AND || op == TOK_OR_OR) {
            size_t rs = alloc_temp_slot(cg, e->sema_type, false);
            const char *lv = emit_expr(cg, e->as.binary.lhs);
            if (cg->terminated) return NULL;
            const char *lcond = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = icmp ne i8 %s, 0\n", lcond, lv);
            const char *rhs_bb = fresh_lbl(cg, op == TOK_AND_AND ? "and_rhs" : "or_rhs");
            const char *short_bb = fresh_lbl(cg, op == TOK_AND_AND ? "and_short" : "or_short");
            const char *end_bb = fresh_lbl(cg, "log_end");
            if (op == TOK_AND_AND) emit_cond_br(cg, lcond, rhs_bb, short_bb);
            else emit_cond_br(cg, lcond, short_bb, rhs_bb);
            emit_label(cg, short_bb);
            emit_store_val(cg, slot_ptr(cg, rs), e->sema_type, op == TOK_AND_AND ? "0" : "1");
            emit_br(cg, end_bb);
            emit_label(cg, rhs_bb);
            const char *rv = emit_expr(cg, e->as.binary.rhs);
            if (!cg->terminated) {
                emit_store_val(cg, slot_ptr(cg, rs), e->sema_type, rv);
                emit_br(cg, end_bb);
            }
            emit_label(cg, end_bb);
            return emit_load_val(cg, slot_ptr(cg, rs), e->sema_type);
        }

        const char *lv = emit_expr(cg, e->as.binary.lhs);
        if (cg->terminated) return NULL;
        bool spill = cg->is_frame_fn && expr_may_suspend(cg, e->as.binary.rhs);
        size_t lslot = 0u;
        if (spill) {
            lslot = alloc_frame_fixed_slot(cg, e->as.binary.lhs->sema_type);
            emit_store_val(cg, slot_ptr(cg, lslot), e->as.binary.lhs->sema_type, lv);
        }
        const char *rv = emit_expr(cg, e->as.binary.rhs);
        if (cg->terminated) return NULL;
        if (spill) {
            lv = emit_load_val(cg, slot_ptr(cg, lslot), e->as.binary.lhs->sema_type);
        }

        const SemaType *lt = e->as.binary.lhs->sema_type;
        if (op == TOK_EQ_EQ || op == TOK_NEQ || op == TOK_LT ||
            op == TOK_LE || op == TOK_GT || op == TOK_GE) {
            const char *cmp = fresh_tmp(cg);
            const char *res = fresh_tmp(cg);
            const char *lty = ll_type(cg, lt);
            if (lt->kind == STY_FLOAT) {
                const char *pred = "oeq";
                if (op == TOK_NEQ) pred = "one";
                else if (op == TOK_LT) pred = "olt";
                else if (op == TOK_LE) pred = "ole";
                else if (op == TOK_GT) pred = "ogt";
                else if (op == TOK_GE) pred = "oge";
                cev_buf_printf(&cg->body_buf, "  %s = fcmp %s %s %s, %s\n", cmp, pred, lty, lv, rv);
            } else {
                bool is_s = (lt->kind == STY_INT && lt->as.int_ty.is_signed) ||
                            (lt->kind == STY_ENUM && lt->as.enm.decl->resolved_tag_type->as.int_ty.is_signed);
                const char *pred = "eq";
                if (op == TOK_NEQ) pred = "ne";
                else if (op == TOK_LT) pred = is_s ? "slt" : "ult";
                else if (op == TOK_LE) pred = is_s ? "sle" : "ule";
                else if (op == TOK_GT) pred = is_s ? "sgt" : "ugt";
                else if (op == TOK_GE) pred = is_s ? "sge" : "uge";
                cev_buf_printf(&cg->body_buf, "  %s = icmp %s %s %s, %s\n", cmp, pred, lty, lv, rv);
            }
            cev_buf_printf(&cg->body_buf, "  %s = zext i1 %s to i8\n", res, cmp);
            return res;
        }
        if (lt->kind == STY_FLOAT) {
            const char *r = fresh_tmp(cg);
            const char *ins = "fadd";
            if (op == TOK_MINUS) ins = "fsub";
            else if (op == TOK_STAR) ins = "fmul";
            else if (op == TOK_SLASH) ins = "fdiv";
            else if (op == TOK_PERCENT) ins = "frem";
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n", r, ins, ll_type(cg, lt), lv, rv);
            return r;
        }
        return emit_int_binop(cg, op, lt, lv, rv);
    }
    case EXPR_IF: {
        bool is_val = (e->sema_type != NULL && e->sema_type->kind != STY_VOID &&
                       e->as.if_expr.else_branch != NULL);
        size_t rs = is_val ? alloc_temp_slot(cg, e->sema_type, false) : 0u;
        const char *cv = emit_expr(cg, e->as.if_expr.cond);
        if (cg->terminated) return NULL;
        const char *c1 = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = icmp ne i8 %s, 0\n", c1, cv);
        const char *t_bb = fresh_lbl(cg, "if_then");
        const char *e_bb = (e->as.if_expr.else_branch != NULL) ? fresh_lbl(cg, "if_else") : NULL;
        const char *m_bb = fresh_lbl(cg, "if_end");
        emit_cond_br(cg, c1, t_bb, e_bb != NULL ? e_bb : m_bb);

        bool any_end = (e_bb == NULL);
        emit_label(cg, t_bb);
        const CevExpr *tb = e->as.if_expr.then_branch;
        if (is_val) {
            const char *tv = emit_expr(cg, tb);
            if (!cg->terminated && tv != NULL) emit_store_val(cg, slot_ptr(cg, rs), e->sema_type, tv);
        } else if (tb->kind == EXPR_BLOCK && !tb->as.block.is_value_block) {
            emit_block(cg, tb, false, tb->as.block.codegen_id, false, 0u, NULL, m_bb, NULL);
        } else {
            (void)emit_expr(cg, tb);
        }
        if (!cg->terminated) { any_end = true; emit_br(cg, m_bb); }

        if (e_bb != NULL) {
            emit_label(cg, e_bb);
            const CevExpr *eb = e->as.if_expr.else_branch;
            if (is_val) {
                const char *ev = emit_expr(cg, eb);
                if (!cg->terminated && ev != NULL) emit_store_val(cg, slot_ptr(cg, rs), e->sema_type, ev);
            } else if (eb->kind == EXPR_BLOCK && !eb->as.block.is_value_block) {
                emit_block(cg, eb, false, eb->as.block.codegen_id, false, 0u, NULL, m_bb, NULL);
            } else {
                (void)emit_expr(cg, eb);
            }
            if (!cg->terminated) { any_end = true; emit_br(cg, m_bb); }
        }

        if (any_end) {
            emit_label(cg, m_bb);
            return is_val ? emit_load_val(cg, slot_ptr(cg, rs), e->sema_type) : NULL;
        }
        cg->terminated = true;
        return NULL;
    }
    case EXPR_SWITCH: {
        bool is_val = e->as.switch_expr.is_value_switch;
        size_t rs = is_val ? alloc_temp_slot(cg, e->sema_type, false) : 0u;
        emit_switch_node(cg, e, is_val, rs, e->sema_type);
        if (cg->terminated || !is_val) return NULL;
        return emit_load_val(cg, slot_ptr(cg, rs), e->sema_type);
    }
    case EXPR_BLOCK: {
        bool is_val = e->as.block.is_value_block;
        size_t rs = is_val ? alloc_temp_slot(cg, e->sema_type, block_has_suspending_defer(cg, e)) : 0u;
        const char *end_bb = fresh_lbl(cg, "blk_end");
        emit_block(cg, e, false, e->as.block.codegen_id, is_val, rs, e->sema_type, end_bb, NULL);
        if (!cg->terminated) emit_br(cg, end_bb);
        emit_label(cg, end_bb);
        return is_val ? emit_load_val(cg, slot_ptr(cg, rs), e->sema_type) : NULL;
    }
    }
    return NULL;
}

static void emit_block(LlCg *cg,
                       const CevExpr *block,
                       bool is_loop,
                       size_t target_id,
                       bool has_res_slot,
                       size_t res_slot,
                       const SemaType *res_type,
                       const char *brk_lbl,
                       const char *cont_lbl) {
    if (!push_defer_scope(cg, is_loop, target_id, has_res_slot, res_slot, res_type, brk_lbl, cont_lbl)) {
        return;
    }
    for (size_t i = 0u; i < block->as.block.stmt_count && !cg->terminated; i++) {
        emit_stmt(cg, block->as.block.stmts[i]);
    }
    if (!cg->terminated) {
        emit_scope_defers(cg, cg->defers);
    }
    pop_defer_scope(cg);
}

static void emit_stmt(LlCg *cg, const CevStmt *st) {
    if (st == NULL || cg->terminated) return;
    switch (st->kind) {
    case STMT_VAR: {
        const SemaType *vt = st->as.var_decl.resolved_type;
        const char *vp = slot_ptr(cg, st->as.var_decl.local_id);
        if (st->as.var_decl.init != NULL) {
            const char *iv = emit_expr(cg, st->as.var_decl.init);
            if (!cg->terminated && iv != NULL) {
                emit_store_val(cg, slot_ptr(cg, st->as.var_decl.local_id), vt, iv);
            }
        } else if (vt->kind == STY_ENUM) {
            const CevEnumDecl *ed = vt->as.enm.decl;
            emit_memset_zero(cg, vp, cev_ll_type_layout(vt).size);
            if (ed->has_payload) {
                const char *tp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                               tp, (int)ed->name.len, ed->name.ptr, vp);
                cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                               ll_type(cg, ed->resolved_tag_type), format_enum_tag_imm(cg, ed, 0u), tp);
            } else {
                cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                               ll_type(cg, ed->resolved_tag_type), format_enum_tag_imm(cg, ed, 0u), vp);
            }
        } else {
            emit_memset_zero(cg, vp, cev_ll_type_layout(vt).size);
        }
        break;
    }
    case STMT_ASSIGN: {
        const CevExpr *lhs = st->as.assign.lhs;
        const CevExpr *rhs = st->as.assign.rhs;
        SemaType ptr_ty = { .kind = STY_PTR };
        const char *lp = NULL;
        const char *rv = NULL;
        bool has_idx = false;
        size_t root_lid = 0u;
        if (cg->is_frame_fn && cev_is_local_rooted_lvalue(lhs, &has_idx, &root_lid)) {
            if (!has_idx) {
                /* Evaluate rhs before taking local alloca address so it cannot dangle across cuts. */
                rv = emit_expr(cg, rhs);
                if (cg->terminated) return;
                lp = emit_addr(cg, lhs);
                if (cg->terminated) return;
            } else {
                /* Spill relative byte offset instead of an alloca-derived pointer. */
                const char *off_v = emit_local_lvalue_offset(cg, lhs, &root_lid);
                if (cg->terminated) return;
                bool spill_off = expr_may_suspend(cg, rhs);
                size_t off_slot = 0u;
                SemaType i64_ty;
                memset(&i64_ty, 0, sizeof(i64_ty));
                i64_ty.kind = STY_INT;
                i64_ty.as.int_ty.bits = 64u;
                if (spill_off) {
                    off_slot = alloc_frame_fixed_slot(cg, &i64_ty);
                    emit_store_val(cg, slot_ptr(cg, off_slot), &i64_ty, off_v);
                }
                rv = emit_expr(cg, rhs);
                if (cg->terminated) return;
                if (spill_off) {
                    off_v = emit_load_val(cg, slot_ptr(cg, off_slot), &i64_ty);
                }
                const char *el_p = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 %s\n",
                               el_p, slot_ptr(cg, root_lid), off_v);
                lp = el_p;
            }
        } else {
            bool spill = cg->is_frame_fn && expr_may_suspend(cg, rhs);
            bool prev_cross = cg->addr_crosses_cut;
            if (spill) cg->addr_crosses_cut = true;
            lp = emit_addr(cg, lhs);
            cg->addr_crosses_cut = prev_cross;
            if (cg->terminated) return;
            size_t lp_slot = 0u;
            if (spill) {
                lp_slot = alloc_frame_fixed_slot(cg, &ptr_ty);
                emit_store_val(cg, slot_ptr(cg, lp_slot), &ptr_ty, lp);
            }
            rv = emit_expr(cg, rhs);
            if (cg->terminated) return;
            if (spill) {
                lp = emit_load_val(cg, slot_ptr(cg, lp_slot), &ptr_ty);
            }
        }
        if (st->as.assign.op == TOK_ASSIGN) {
            emit_store_val(cg, lp, lhs->sema_type, rv);
        } else {
            const char *lv = emit_load_val(cg, lp, lhs->sema_type);
            const char *res = NULL;
            if (lhs->sema_type->kind == STY_FLOAT) {
                const char *ins = "fadd";
                if (st->as.assign.op == TOK_MINUS) ins = "fsub";
                else if (st->as.assign.op == TOK_STAR) ins = "fmul";
                else if (st->as.assign.op == TOK_SLASH) ins = "fdiv";
                else if (st->as.assign.op == TOK_PERCENT) ins = "frem";
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n",
                               res, ins, ll_type(cg, lhs->sema_type), lv, rv);
            } else {
                res = emit_int_binop(cg, st->as.assign.op, lhs->sema_type, lv, rv);
            }
            emit_store_val(cg, lp, lhs->sema_type, res);
        }
        break;
    }
    case STMT_RETURN: {
        bool has_val = (st->as.ret.value != NULL);
        size_t rslot = 0u;
        if (has_val) {
            rslot = alloc_temp_slot(cg, cg->cur_ret_type, active_defers_may_suspend(cg));
            const char *rv = emit_expr(cg, st->as.ret.value);
            if (cg->terminated) return;
            emit_store_val(cg, slot_ptr(cg, rslot), cg->cur_ret_type, rv);
        }
        emit_all_defers(cg);
        if (!cg->terminated) {
            emit_fn_return(cg, has_val, rslot);
        }
        break;
    }
    case STMT_DEFER:
        record_defer(cg, st->as.defer_stmt.stmt);
        break;
    case STMT_WHILE: {
        size_t loop_idx = cg->while_emit_count++;
        const char *hdr_bb = fresh_lbl(cg, "while_cond");
        const char *body_bb = fresh_lbl(cg, "while_body");
        const char *cont_bb = fresh_lbl(cg, "while_cont");
        const char *end_bb = fresh_lbl(cg, "while_end");
        emit_loop_preheader_spills(cg, loop_idx);
        emit_br(cg, hdr_bb);
        emit_label(cg, hdr_bb);
        const char *cv = emit_expr(cg, st->as.while_stmt.cond);
        if (!cg->terminated) {
            const char *c1 = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = icmp ne i8 %s, 0\n", c1, cv);
            emit_cond_br(cg, c1, body_bb, end_bb);
        }
        emit_label(cg, body_bb);
        emit_block(cg, st->as.while_stmt.body, true, st->as.while_stmt.codegen_id,
                   false, 0u, NULL, end_bb, cont_bb);
        if (!cg->terminated) emit_br(cg, cont_bb);
        emit_label(cg, cont_bb);
        emit_br(cg, hdr_bb);
        emit_label(cg, end_bb);
        emit_loop_exit_reloads(cg, loop_idx);
        break;
    }
    case STMT_BREAK: {
        LlDeferScope *sc = find_target_scope(cg, st->as.brk.target_id);
        if (sc == NULL) return;
        if (st->as.brk.value != NULL && sc->has_res_slot) {
            const char *bv = emit_expr(cg, st->as.brk.value);
            if (!cg->terminated && bv != NULL) {
                emit_store_val(cg, slot_ptr(cg, sc->res_slot), sc->res_type, bv);
            }
        }
        emit_defers_up_to(cg, sc);
        if (!cg->terminated) emit_br(cg, sc->brk_lbl);
        break;
    }
    case STMT_CONTINUE: {
        LlDeferScope *sc = find_target_scope(cg, st->as.cont.target_id);
        if (sc == NULL) return;
        emit_defers_up_to(cg, sc);
        if (!cg->terminated) emit_br(cg, sc->cont_lbl);
        break;
    }
    case STMT_EXPR:
        (void)emit_expr(cg, st->as.expr_stmt.expr);
        break;
    }
}

static void emit_runtime_preamble(LlCg *cg) {
    cev_buf_puts(&cg->types_buf,
        "; Generated by cevc (default LLVM IR backend)\n\n"
        "%cev_str = type { ptr, i64 }\n"
        "%CevSqe = type { i16, i16, i16, i16, i64, i64, i64, [4 x i64] }\n"
        "%CevCqe = type { i64, i32, i16, i16, [2 x i64] }\n"
        "%CevFrameHdr = type { ptr, ptr, ptr, i32, i8, i8, i16, %CevCqe }\n"
        "%CevRing = type { ptr, ptr, i64, i64, i64, [3 x i64], i64, [7 x i64] }\n"
        "%CevWorker = type { ptr, i32, i32, [6 x ptr], i32, i32, i64, i64, i64, i64, i64, i64, i64, %CevSqe, %CevCqe, i64, i64, i64, i64 }\n"
        "%CevRt = type { %CevRing, %CevRing, i64, i32, i32, i32, i32, ptr, ptr, i64, [2 x i64], %CevCqe, [4 x i64] }\n"
        "%CevRtConfig = type { i32, i32, i32, i32, i32 }\n\n"
    );

    cev_buf_puts(&cg->globals_buf,
        "@.trap.ovf = private unnamed_addr constant [17 x i8] c\"integer overflow\\00\", align 1\n"
        "@.trap.div = private unnamed_addr constant [24 x i8] c\"integer divide overflow\\00\", align 1\n"
        "@.trap.mod = private unnamed_addr constant [24 x i8] c\"integer modulo overflow\\00\", align 1\n"
        "@.trap.mode_offload = private unnamed_addr constant [34 x i8] c\"function requires '@offload' mode\\00\", align 1\n\n"
        "declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly, ptr noalias readonly, i64, i1 immarg)\n"
        "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)\n"
        "declare i32 @cev_rt_init(ptr, ptr)\n"
        "declare i32 @cev_rt_submit(ptr, ptr)\n"
        "declare i32 @cev_rt_run(ptr, ptr)\n"
        "declare void @cev_rt_destroy(ptr)\n"
        "declare void @cev_rt_print_str(ptr, i64)\n"
        "declare void @cev_rt_print_i64(i64)\n"
        "declare void @cev_rt_print_u64(i64)\n"
        "declare void @cev_rt_print_f64(double)\n"
        "declare void @cev_rt_print_bool(i32)\n"
        "declare void @cev_rt_print_ptr(ptr)\n"
        "declare void @cev_rt_print_byte(i32)\n"
        "declare void @cev_rt_trap(ptr)\n"
        "declare void @cev_os_offload_sqe(ptr)\n"
        "declare void @cev_os_offload_thunk(ptr, ptr, ptr, ptr)\n"
        "declare preserve_nonecc void @cev_fast_call_sqe(ptr, ptr)\n"
        "declare preserve_nonecc void @cev_fast_ret_cqe(ptr, ptr)\n"
        "declare preserve_nonecc void @cev_fast_yield(ptr, ptr)\n"
        "declare preserve_nonecc void @cev_worker_next(ptr, ptr)\n"
    );

    static const char *const ovf_intr[] = {
        "sadd.with.overflow", "uadd.with.overflow",
        "ssub.with.overflow", "usub.with.overflow",
        "smul.with.overflow", "umul.with.overflow"
    };
    static const char *const sat_intr[] = {
        "sadd.sat", "uadd.sat", "ssub.sat", "usub.sat"
    };
    static const unsigned widths[] = { 8u, 16u, 32u, 64u };
    for (size_t i = 0u; i < sizeof(ovf_intr) / sizeof(ovf_intr[0]); i++) {
        for (size_t w = 0u; w < 4u; w++) {
            cev_buf_printf(&cg->globals_buf,
                           "declare { i%u, i1 } @llvm.%s.i%u(i%u, i%u)\n",
                           widths[w], ovf_intr[i], widths[w], widths[w], widths[w]);
        }
    }
    for (size_t i = 0u; i < sizeof(sat_intr) / sizeof(sat_intr[0]); i++) {
        for (size_t w = 0u; w < 4u; w++) {
            cev_buf_printf(&cg->globals_buf,
                           "declare i%u @llvm.%s.i%u(i%u, i%u)\n",
                           widths[w], sat_intr[i], widths[w], widths[w], widths[w]);
        }
    }
    cev_buf_putc(&cg->globals_buf, '\n');
}

static void emit_user_types(LlCg *cg, const CevProgram *prog) {
    for (size_t i = 0u; i < prog->struct_count; i++) {
        const CevStructDecl *sd = prog->structs[i];
        cev_buf_printf(&cg->types_buf, "%%cev_s_%.*s = type { ",
                       (int)sd->name.len, sd->name.ptr);
        if (sd->field_count == 0u) {
            cev_buf_puts(&cg->types_buf, "i8");
        } else {
            for (size_t j = 0u; j < sd->field_count; j++) {
                if (j > 0u) cev_buf_puts(&cg->types_buf, ", ");
                emit_ll_type_to(&cg->types_buf, sd->fields[j].resolved_type);
            }
        }
        cev_buf_puts(&cg->types_buf, " }\n");
    }
    for (size_t i = 0u; i < prog->enum_count; i++) {
        const CevEnumDecl *ed = prog->enums[i];
        if (!ed->has_payload) continue;
        uint64_t unit = emit_enum_pay_unit_bytes(ed);
        uint64_t max_sz = 0u;
        for (size_t j = 0u; j < ed->variant_count; j++) {
            if (ed->variants[j].resolved_payload != NULL) {
                CevLlLayout pl = cev_ll_type_layout(ed->variants[j].resolved_payload);
                if (pl.size > max_sz) max_sz = pl.size;
            }
        }
        uint64_t count = (max_sz + unit - 1u) / unit;
        if (count == 0u) count = 1u;
        cev_buf_printf(&cg->types_buf, "%%cev_e_%.*s = type { ",
                       (int)ed->name.len, ed->name.ptr);
        emit_ll_type_to(&cg->types_buf, ed->resolved_tag_type);
        cev_buf_printf(&cg->types_buf, ", [%llu x i%llu] }\n",
                       (unsigned long long)count, (unsigned long long)(unit * 8u));
    }
    cev_buf_putc(&cg->types_buf, '\n');
}

static void emit_extern_decls(LlCg *cg, const CevProgram *prog) {
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (!fn->is_extern || fn->body != NULL) continue;
        cev_buf_printf(&cg->globals_buf, "declare %s @%.*s(",
                       ll_type(cg, fn->resolved_ret_type),
                       (int)fn->name.len, fn->name.ptr);
        for (size_t j = 0u; j < fn->param_count; j++) {
            if (j > 0u) cev_buf_puts(&cg->globals_buf, ", ");
            emit_ll_type_to(&cg->globals_buf, fn->params[j].resolved_type);
        }
        cev_buf_puts(&cg->globals_buf, ")\n");
    }
    cev_buf_putc(&cg->globals_buf, '\n');
}

static void emit_function(LlCg *cg, const CevFnDecl *fn) {
    if (fn->is_extern && fn->body == NULL) {
        return;
    }
    cg->cur_fn = fn;
    cg->cur_ret_type = fn->resolved_ret_type;
    cg->is_frame_fn = fn->is_extern ? false : fn->lower_as_frame;
    cg->in_extern_ccc_fn = fn->is_extern;
    cg->ret_uses_sret = false;
    cg->sret_slot = 0u;
    memset(&cg->frame_plan, 0, sizeof(cg->frame_plan));
    cg->has_shadow_pool = false;
    cg->addr_crosses_cut = false;
    cg->frame_fields = NULL;
    cg->frame_field_count = 0u;
    cg->frame_field_cap = 0u;
    cg->slots = NULL;
    cg->slot_count = 0u;
    cg->slot_cap = 0u;
    cg->resume_ips = NULL;
    cg->resume_count = 0u;
    cg->resume_cap = 0u;
    cg->while_emit_count = 0u;
    cg->defers = NULL;
    cg->terminated = false;
    cg->tmp_id = 0u;
    cg->lbl_id = 0u;

    cev_buf_init(&cg->prolog_buf, cg->arena);
    cev_buf_init(&cg->body_buf, cg->arena);

    if (cg->is_frame_fn) {
        if (!cev_frame_plan_build(fn, cg->arena, cg->diags, &cg->frame_plan)) {
            return;
        }
        cg->has_shadow_pool = (cg->frame_plan.pool_i64_count > 0u);
    }

    /* Pre-allocate slots for all sema-indexed user locals [0..fn->local_count-1]. */
    for (size_t i = 0u; i < fn->local_count; i++) {
        alloc_local_slot(cg, i, fn->local_types[i]);
    }

    if (fn->is_extern) {
        /* Exported extern sync fn definition using native C ABI (ccc, no %w). */
        cev_buf_printf(&cg->fns_buf, "define %s @%.*s(",
                       ll_type(cg, fn->resolved_ret_type),
                       (int)fn->name.len, fn->name.ptr);
        for (size_t i = 0u; i < fn->param_count; i++) {
            if (i > 0u) cev_buf_puts(&cg->fns_buf, ", ");
            cev_buf_printf(&cg->fns_buf, "%s %%arg_%zu",
                           ll_type(cg, fn->params[i].resolved_type), i);
        }
        cev_buf_puts(&cg->fns_buf, ") {\nentry:\n");

        for (size_t i = 0u; i < fn->param_count; i++) {
            char arg_name[32];
            snprintf(arg_name, sizeof(arg_name), "%%arg_%zu", i);
            emit_store_val(cg, slot_ptr(cg, fn->params[i].local_id),
                           fn->params[i].resolved_type, arg_name);
        }

        if (fn->body != NULL) {
            emit_block(cg, fn->body, false, 0u, false, 0u, NULL, NULL, NULL);
        }
        if (!cg->terminated) {
            emit_fn_return(cg, false, 0u);
        }

        CevStr p = cev_buf_finish(&cg->prolog_buf);
        CevStr b = cev_buf_finish(&cg->body_buf);
        cev_buf_put_str(&cg->fns_buf, p);
        cev_buf_put_str(&cg->fns_buf, b);
        cev_buf_puts(&cg->fns_buf, "}\n\n");
        return;
    }

    if (!cg->is_frame_fn) {
        /* Track 1: direct register / scratch-stack preserve_nonecc function. */
        cev_buf_printf(&cg->fns_buf, "define preserve_nonecc %s @cev_fn_%.*s(ptr %%w",
                       ll_type(cg, fn->resolved_ret_type),
                       (int)fn->name.len, fn->name.ptr);
        for (size_t i = 0u; i < fn->param_count; i++) {
            cev_buf_printf(&cg->fns_buf, ", %s %%arg_%zu",
                           ll_type(cg, fn->params[i].resolved_type), i);
        }
        cev_buf_puts(&cg->fns_buf, ") {\nentry:\n");

        for (size_t i = 0u; i < fn->param_count; i++) {
            char arg_name[32];
            snprintf(arg_name, sizeof(arg_name), "%%arg_%zu", i);
            emit_store_val(cg, slot_ptr(cg, fn->params[i].local_id),
                           fn->params[i].resolved_type, arg_name);
        }

        if (fn->body != NULL) {
            emit_block(cg, fn->body, false, 0u, false, 0u, NULL, NULL, NULL);
        }
        if (!cg->terminated) {
            emit_fn_return(cg, false, 0u);
        }

        CevStr p = cev_buf_finish(&cg->prolog_buf);
        CevStr b = cev_buf_finish(&cg->body_buf);
        cev_buf_put_str(&cg->fns_buf, p);
        cev_buf_put_str(&cg->fns_buf, b);
        cev_buf_puts(&cg->fns_buf, "}\n\n");
        return;
    }

    /* Track 2: heap Slab Frame + scratch_sqe/scratch_cqe musttail step function. */
    SemaType fn_ty;
    memset(&fn_ty, 0, sizeof(fn_ty));
    fn_ty.kind = STY_FN;
    fn_ty.as.fn.ret_type = fn->resolved_ret_type;
    fn_ty.as.fn.param_count = fn->param_count;
    if (fn->param_count > 0u) {
        fn_ty.as.fn.param_types = cev_arena_alloc(
            cg->arena, fn->param_count * sizeof(SemaType *), sizeof(void *));
        if (fn_ty.as.fn.param_types == NULL) { cg->diags->oom = true; return; }
        for (size_t i = 0u; i < fn->param_count; i++) {
            fn_ty.as.fn.param_types[i] = fn->params[i].resolved_type;
        }
    }

    bool uses_sret = false;
    uint64_t abytes = fn_args_layout_size(&fn_ty, &uses_sret);
    const char *args_ll = build_args_ll_type(cg, &fn_ty);
    cg->ret_uses_sret = uses_sret;
    if (uses_sret) {
        SemaType ptr_ty = { .kind = STY_PTR };
        cg->sret_slot = alloc_frame_fixed_slot(cg, &ptr_ty);
    }

    emit_label(cg, "state_0");
    if (uses_sret || fn->param_count > 0u) {
        const char *args_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%Frame_%.*s, ptr %%frame, i32 0, i32 1\n",
                       args_p, (int)fn->name.len, fn->name.ptr);
        const char *unpack_src = args_p;
        if (abytes > 32u) {
            const char *pi = fresh_tmp(cg);
            const char *pp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = load i64, ptr %s, align 8\n", pi, args_p);
            cev_buf_printf(&cg->body_buf, "  %s = inttoptr i64 %s to ptr\n", pp, pi);
            unpack_src = pp;
        }
        size_t fi = 0u;
        if (uses_sret) {
            const char *fp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                           fp, args_ll, unpack_src, fi++);
            SemaType ptr_ty = { .kind = STY_PTR };
            const char *sp = emit_load_val(cg, fp, &ptr_ty);
            emit_store_val(cg, slot_ptr(cg, cg->sret_slot), &ptr_ty, sp);
        }
        for (size_t i = 0u; i < fn->param_count; i++) {
            const char *fp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                           fp, args_ll, unpack_src, fi++);
            const char *pv = emit_load_val(cg, fp, fn->params[i].resolved_type);
            emit_store_val(cg, slot_ptr(cg, fn->params[i].local_id),
                           fn->params[i].resolved_type, pv);
        }
    }

    if (fn->body != NULL) {
        emit_block(cg, fn->body, false, 0u, false, 0u, NULL, NULL, NULL);
    }
    if (!cg->terminated) {
        emit_fn_return(cg, false, 0u);
    }

    if (cg->resume_count != cg->frame_plan.cut_count) {
        cev_diag_errorf(cg->diags, fn->span,
                        "internal frame planner error in '%.*s': cut count mismatch (%zu vs %zu)",
                        (int)fn->name.len, fn->name.ptr,
                        cg->resume_count, cg->frame_plan.cut_count);
        return;
    }
    if (cg->while_emit_count != cg->frame_plan.loop_count) {
        cev_diag_errorf(cg->diags, fn->span,
                        "internal frame planner error in '%.*s': loop count mismatch (%zu vs %zu)",
                        (int)fn->name.len, fn->name.ptr,
                        cg->while_emit_count, cg->frame_plan.loop_count);
        return;
    }

    /* Emit %Frame_<name> definition: hdr, [4 x i64] args, optional [W x i64] shadow pool, fixed fields. */
    cev_buf_printf(&cg->types_buf, "%%Frame_%.*s = type { %%CevFrameHdr, [4 x i64]",
                   (int)fn->name.len, fn->name.ptr);
    if (cg->has_shadow_pool) {
        cev_buf_printf(&cg->types_buf, ", [%llu x i64]",
                       (unsigned long long)cg->frame_plan.pool_i64_count);
    }
    for (size_t i = 0u; i < cg->frame_field_count; i++) {
        cev_buf_printf(&cg->types_buf, ", %s", cg->frame_fields[i]);
    }
    cev_buf_puts(&cg->types_buf, " }\n");

    cev_buf_printf(&cg->fns_buf,
                   "define preserve_nonecc void @cev_fn_%.*s_step(ptr %%w, ptr %%frame) {\n"
                   "entry:\n",
                   (int)fn->name.len, fn->name.ptr);
    CevStr p = cev_buf_finish(&cg->prolog_buf);
    cev_buf_put_str(&cg->fns_buf, p);
    cev_buf_puts(&cg->fns_buf,
                 "  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 3\n"
                 "  %ip = load i32, ptr %ip_p, align 8\n"
                 "  switch i32 %ip, label %ip_bad [\n"
                 "    i32 0, label %state_0\n");
    for (size_t i = 0u; i < cg->resume_count; i++) {
        cev_buf_printf(&cg->fns_buf, "    i32 %zu, label %%resume_%zu\n",
                       cg->resume_ips[i], cg->resume_ips[i]);
    }
    cev_buf_puts(&cg->fns_buf, "  ]\nip_bad:\n  unreachable\n");
    CevStr b = cev_buf_finish(&cg->body_buf);
    cev_buf_put_str(&cg->fns_buf, b);
    cev_buf_puts(&cg->fns_buf, "}\n\n");
}

static void emit_c_main_trampoline(LlCg *cg, const CevFnDecl *main_fn) {
    bool returns_i32 = (main_fn->resolved_ret_type != NULL &&
                        main_fn->resolved_ret_type->kind == STY_INT);
    cev_buf_puts(&cg->fns_buf,
        "define i32 @main() {\n"
        "entry:\n"
        "  %rt = alloca %CevRt, align 64\n"
        "  %cfg = alloca %CevRtConfig, align 8\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %cfg, i8 0, i64 20, i1 false)\n"
        "  %init_rc = call i32 @cev_rt_init(ptr %rt, ptr %cfg)\n"
        "  %init_ok = icmp eq i32 %init_rc, 0\n"
        "  br i1 %init_ok, label %submit, label %fail\n"
        "submit:\n"
        "  %sqe = alloca %CevSqe, align 8\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %sqe, i8 0, i64 64, i1 false)\n"
        "  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 0\n"
        "  store i16 1, ptr %op_p, align 8\n"
        "  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 1\n"
        "  store i16 32, ptr %fl_p, align 2\n"
        "  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 4\n"
        "  %fn_i = ptrtoint ptr @cev_fn_main_step to i64\n"
        "  store i64 %fn_i, ptr %tg_p, align 8\n"
        "  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 6\n"
        "  %fsz = ptrtoint ptr getelementptr (%Frame_main, ptr null, i32 1) to i64\n"
        "  store i64 %fsz, ptr %ax_p, align 8\n"
        "  %sub_rc = call i32 @cev_rt_submit(ptr %rt, ptr %sqe)\n"
        "  %sub_ok = icmp eq i32 %sub_rc, 0\n"
        "  br i1 %sub_ok, label %run, label %fail_destroy\n"
        "run:\n"
        "  %cqe = alloca %CevCqe, align 8\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %cqe, i8 0, i64 32, i1 false)\n"
        "  %run_rc = call i32 @cev_rt_run(ptr %rt, ptr %cqe)\n"
        "  call void @cev_rt_destroy(ptr %rt)\n"
        "  %run_ok = icmp eq i32 %run_rc, 0\n"
        "  br i1 %run_ok, label %done, label %fail\n"
        "done:\n"
    );
    if (returns_i32) {
        cev_buf_puts(&cg->fns_buf,
            "  %p0_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 4, i32 0\n"
            "  %p0 = load i64, ptr %p0_p, align 8\n"
            "  %rc = trunc i64 %p0 to i32\n"
            "  ret i32 %rc\n"
        );
    } else {
        cev_buf_puts(&cg->fns_buf, "  ret i32 0\n");
    }
    cev_buf_puts(&cg->fns_buf,
        "fail_destroy:\n"
        "  call void @cev_rt_destroy(ptr %rt)\n"
        "  br label %fail\n"
        "fail:\n"
        "  ret i32 1\n"
        "}\n"
    );
}

bool cev_codegen_ll(const CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevOptMode opt_mode,
                    CevBuf *out) {
    if (prog == NULL || arena == NULL || diags == NULL || out == NULL) {
        return false;
    }

    LlCg cg;
    memset(&cg, 0, sizeof(cg));
    cg.arena = arena;
    cg.diags = diags;
    cg.prog = prog;
    cg.safety_checks = (opt_mode == CEV_OPT_DEBUG || opt_mode == CEV_OPT_RELEASE_SAFE);
    cev_buf_init(&cg.types_buf, arena);
    cev_buf_init(&cg.globals_buf, arena);
    cev_buf_init(&cg.fns_buf, arena);
    cev_buf_init(&cg.thunks_buf, arena);

    emit_runtime_preamble(&cg);
    emit_user_types(&cg, prog);
    emit_extern_decls(&cg, prog);

    const CevFnDecl *main_fn = NULL;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        emit_function(&cg, prog->fns[i]);
        if (diags->oom) return false;
        if (cev_str_eq_cstr(prog->fns[i]->name, "main")) {
            main_fn = prog->fns[i];
        }
    }

    if (main_fn != NULL) {
        emit_c_main_trampoline(&cg, main_fn);
    }

    cev_buf_put_str(out, cev_buf_finish(&cg.types_buf));
    cev_buf_putc(out, '\n');
    cev_buf_put_str(out, cev_buf_finish(&cg.globals_buf));
    cev_buf_putc(out, '\n');
    cev_buf_put_str(out, cev_buf_finish(&cg.thunks_buf));
    cev_buf_put_str(out, cev_buf_finish(&cg.fns_buf));

    if (cg.types_buf.oom || cg.globals_buf.oom || cg.thunks_buf.oom || cg.fns_buf.oom || out->oom) {
        diags->oom = true;
        return false;
    }
    return true;
}
