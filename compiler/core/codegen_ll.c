#include "codegen_ll.h"
#include "cev_version.h"
#include "rt_abi.h"
#include <inttypes.h>
#include "frame_plan.h"
#include "mir.h"
#include "num_lit.h"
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

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    CevBuf types_buf;
    CevBuf globals_buf;
    CevBuf fns_buf;
    CevBuf thunks_buf;
    CevBuf prolog_buf;
    CevBuf body_buf;
    CevBuf edge_buf;

    const CevProgram *prog;
    const CevFnDecl *cur_fn;
    const MirFn *mir_fn;
    const SemaType *cur_ret_type;
    bool safety_checks;
    CevRuntimeMode runtime_mode;
    bool is_frame_fn;
    bool in_extern_ccc_fn;
    bool ret_uses_sret;
    size_t sret_slot;

    CevFramePlan frame_plan;
    bool has_shadow_pool;

    const char **frame_fields;
    size_t frame_field_count;
    size_t frame_field_cap;

    LlSlotInfo *slots;
    size_t slot_count;
    size_t slot_cap;

    size_t *resume_ips;
    size_t resume_count;
    size_t resume_cap;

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

static const char *mir_bb_lbl(LlCg *cg, MirBlockId id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "bb_%u", (unsigned)id);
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
    case STY_SLICE:
        cev_buf_puts(out, "%cev_str");
        break;
    case STY_PTR:
    case STY_FN:
    case STY_NULL:
    case STY_UNTYPED_DOT_VARIANT:
        cev_buf_puts(out, "ptr");
        break;
    case STY_ARRAY:
        cev_buf_printf(out, "[%llu x ", (unsigned long long)t->as.array.len);
        emit_ll_type_to(out, t->as.array.elem);
        cev_buf_putc(out, ']');
        break;
    case STY_STRUCT: {
        CevStr sn = t->as.strct.decl->link_name.len > 0u
            ? t->as.strct.decl->link_name : t->as.strct.decl->name;
        cev_buf_puts(out, "%cev_s_");
        cev_buf_put_str(out, sn);
        break;
    }
    case STY_ENUM:
        if (!t->as.enm.decl->has_payload) {
            emit_ll_type_to(out, t->as.enm.decl->resolved_tag_type);
        } else {
            CevStr en = t->as.enm.decl->link_name.len > 0u
                ? t->as.enm.decl->link_name : t->as.enm.decl->name;
            cev_buf_puts(out, "%cev_e_");
            cev_buf_put_str(out, en);
        }
        break;
    default:
        cev_buf_puts(out, "i64");
        break;
    }
}

static CevStr struct_sym(const CevStructDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

static CevStr enum_sym(const CevEnumDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

static CevStr global_sym(const CevGlobalDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

static CevStr fn_sym(const CevFnDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

static const char *ll_type(LlCg *cg, const SemaType *t) {
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    emit_ll_type_to(&b, t);
    return arena_dup_buf(cg, &b);
}

static uint64_t enum_payload_size_bytes(const CevEnumDecl *ed) {
    if (ed == NULL || !ed->has_payload) return 0u;
    uint64_t max_sz = 0u;
    for (size_t j = 0u; j < ed->variant_count; j++) {
        if (ed->variants[j].resolved_payload != NULL) {
            CevLlLayout pl = cev_ll_type_layout(ed->variants[j].resolved_payload);
            if (pl.size > max_sz) max_sz = pl.size;
        }
    }
    return max_sz;
}

static bool is_result_type(const SemaType *ty) {
    return ty != NULL && ty->kind == STY_ENUM && ty->as.enm.decl != NULL && ty->as.enm.decl->is_result;
}

static bool ret_type_uses_sret(const SemaType *rt) {
    if (rt == NULL || rt->kind == STY_VOID) return false;
    if (is_result_type(rt)) {
        return enum_payload_size_bytes(rt->as.enm.decl) > 16u;
    }
    return cev_ll_type_layout(rt).size > 16u;
}

static bool enum_has_sequential_zero_tags(const CevEnumDecl *ed) {
    if (ed == NULL || ed->resolved_tag_type == NULL) return false;
    bool is_signed = ed->resolved_tag_type->as.int_ty.is_signed;
    for (size_t k = 0u; k < ed->variant_count; k++) {
        if (is_signed) {
            if (ed->variants[k].tag_signed != (int64_t)k) return false;
        } else {
            if (ed->variants[k].tag_unsigned != (uint64_t)k) return false;
        }
    }
    return true;
}

static uint64_t fn_args_layout_size(const SemaType *fn_ty, bool *out_uses_sret) {
    bool sret = ret_type_uses_sret(fn_ty->as.fn.ret_type);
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
    bool sret = ret_type_uses_sret(fn_ty->as.fn.ret_type);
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

static void alloc_local_slot(LlCg *cg, size_t local_id, const SemaType *ty) {
    LlSlotInfo *info = ensure_slot(cg, local_id);
    if (info == NULL) return;
    if (ty == NULL || ty->kind == STY_VOID) {
        info->kind = LL_SLOT_ALLOCA;
        info->ll_ty = "void";
        info->size = 0u;
        info->align = 1u;
        return;
    }
    CevLlLayout lo = cev_ll_type_layout(ty);
    const char *lty = ll_type(cg, ty);
    uint64_t al = lo.align > 0u ? lo.align : 1u;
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
        CevStr fs = fn_sym(cg->cur_fn);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%Frame_%.*s, ptr %%frame, i32 0, i32 %zu\n",
                       p, (int)fs.len, fs.ptr, info->frame_field_idx);
        return p;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%%slot_%zu", slot);
    return arena_strdup(cg, buf);
}

static const char *shadow_frame_ptr(LlCg *cg, size_t local_id) {
    const char *pool_p = fresh_tmp(cg);
    CevStr fs = fn_sym(cg->cur_fn);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%Frame_%.*s, ptr %%frame, i32 0, i32 2\n",
                   pool_p, (int)fs.len, fs.ptr);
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

static void record_resume_ip(LlCg *cg, size_t ip) {
    if (cg->resume_count == cg->resume_cap) {
        size_t new_cap = cg->resume_cap == 0u ? 8u : cg->resume_cap * 2u;
        size_t *nr = cev_arena_alloc(cg->arena, new_cap * sizeof(size_t), sizeof(void *));
        if (nr == NULL) {
            cg->diags->oom = true;
            return;
        }
        if (cg->resume_count > 0u) {
            memcpy(nr, cg->resume_ips, cg->resume_count * sizeof(size_t));
        }
        cg->resume_ips = nr;
        cg->resume_cap = new_cap;
    }
    cg->resume_ips[cg->resume_count++] = ip;
}

static const char *format_int_imm(LlCg *cg, const SemaType *ty, int64_t vs, uint64_t vu) {
    char buf[48];
    if (ty != NULL && ty->kind == STY_INT && ty->as.int_ty.is_signed) {
        snprintf(buf, sizeof(buf), "%lld", (long long)vs);
    } else {
        snprintf(buf, sizeof(buf), "%llu", (unsigned long long)vu);
    }
    return arena_strdup(cg, buf);
}

static const char *format_enum_tag_imm(LlCg *cg, const CevEnumDecl *ed, size_t vidx) {
    const CevEnumVariant *v = &ed->variants[vidx];
    return format_int_imm(cg, ed->resolved_tag_type, v->tag_signed, v->tag_unsigned);
}

static const char *format_double_hex(LlCg *cg, double dv, bool is_f32) {
    if (is_f32) {
        dv = (double)(float)dv;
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

static const char *emit_float_hex(LlCg *cg, CevStr text, bool is_neg, bool is_f32) {
    double dv = 0.0;
    CevFloatParseStatus st = cev_parse_float_literal(
        text,
        is_neg,
        is_f32 ? 32u : 64u,
        &cg->arena->allocator,
        &dv);
    if (st == CEV_FLOAT_OOM) {
        cg->diags->oom = true;
        return "0x0000000000000000";
    }
    if (st != CEV_FLOAT_OK && st != CEV_FLOAT_UNDERFLOW) {
        fprintf(stderr, "cevc internal error: unvalidated float literal reached codegen\n");
        abort();
    }
    return format_double_hex(cg, dv, is_f32);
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
    if (cg->runtime_mode == CEV_RT_NONE) {
        (void)trap_sym;
        cev_buf_puts(&cg->body_buf, "  call void @llvm.trap()\n");
    } else {
        cev_buf_printf(&cg->body_buf, "  call void @cev_rt_trap(ptr %s)\n", trap_sym);
    }
    cev_buf_puts(&cg->body_buf, "  unreachable\n");
    cg->terminated = true;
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
        const char *r = fresh_tmp(cg);
        const char *ins = (op == TOK_SHL) ? "shl" : (is_signed ? "ashr" : "lshr");
        cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n", r, ins, lty, lv, rv);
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
    if ((src_ty->kind == STY_STR && dst_ty->kind == STY_SLICE) ||
        (src_ty->kind == STY_SLICE && dst_ty->kind == STY_STR)) return val;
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

static void emit_shadow_spill_one(LlCg *cg, size_t u) {
    const LlSlotInfo *sl = &cg->slots[u];
    const char *dst = shadow_frame_ptr(cg, u);
    const char *src = slot_ptr(cg, u);
    if (sl->size <= 8u) {
        uint64_t al = (sl->align > 8u) ? 8u : (sl->align > 0u ? sl->align : 1u);
        const char *v = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = load %s, ptr %s, align %llu\n",
                       v, sl->ll_ty, src, (unsigned long long)al);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align %llu\n",
                       sl->ll_ty, v, dst, (unsigned long long)al);
    } else {
        emit_memcpy_bytes(cg, dst, src, sl->size);
    }
}

static void emit_shadow_reload_one(LlCg *cg, size_t u) {
    const LlSlotInfo *sl = &cg->slots[u];
    const char *src = shadow_frame_ptr(cg, u);
    const char *dst = slot_ptr(cg, u);
    if (sl->size <= 8u) {
        uint64_t al = (sl->align > 8u) ? 8u : (sl->align > 0u ? sl->align : 1u);
        const char *v = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = load %s, ptr %s, align %llu\n",
                       v, sl->ll_ty, src, (unsigned long long)al);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align %llu\n",
                       sl->ll_ty, v, dst, (unsigned long long)al);
    } else {
        emit_memcpy_bytes(cg, dst, src, sl->size);
    }
}

static void emit_cut_spills(LlCg *cg, size_t cut_idx) {
    if (!cg->is_frame_fn || cg->terminated) return;
    for (size_t u = 0u; u < cg->frame_plan.local_count; u++) {
        if (cev_frame_plan_should_spill(&cg->frame_plan, cut_idx, u)) {
            emit_shadow_spill_one(cg, u);
        }
    }
}

static void emit_cut_reloads(LlCg *cg, size_t cut_idx) {
    if (!cg->is_frame_fn) return;
    for (size_t u = 0u; u < cg->frame_plan.local_count; u++) {
        if (cev_frame_plan_should_reload(&cg->frame_plan, cut_idx, u)) {
            emit_shadow_reload_one(cg, u);
        }
    }
}

/*
 * Return the LLVM branch target label for CFG edge (from_bb -> to_bb).
 * If frame_plan attached edge spills or reloads to this edge (e.g. loop
 * preheader spill or loop exit / labeled-break reload), emit a lightweight
 * trampoline block into cg->edge_buf and return its label.
 */
static const char *emit_edge_target(LlCg *cg, MirBlockId from_bb, MirBlockId to_bb) {
    if (!cg->is_frame_fn) {
        return mir_bb_lbl(cg, to_bb);
    }
    bool any = false;
    for (size_t u = 0u; u < cg->frame_plan.local_count; u++) {
        if (cev_frame_plan_edge_should_spill(&cg->frame_plan, from_bb, to_bb, u) ||
            cev_frame_plan_edge_should_reload(&cg->frame_plan, from_bb, to_bb, u)) {
            any = true;
            break;
        }
    }
    if (!any) {
        return mir_bb_lbl(cg, to_bb);
    }

    char prefix[48];
    snprintf(prefix, sizeof(prefix), "edge_%u_%u", (unsigned)from_bb, (unsigned)to_bb);
    const char *tramp = fresh_lbl(cg, prefix);

    CevBuf saved_body = cg->body_buf;
    bool saved_term = cg->terminated;
    cg->body_buf = cg->edge_buf;
    cg->terminated = false;

    emit_label(cg, tramp);
    for (size_t u = 0u; u < cg->frame_plan.local_count; u++) {
        if (cev_frame_plan_edge_should_spill(&cg->frame_plan, from_bb, to_bb, u)) {
            emit_shadow_spill_one(cg, u);
        }
    }
    for (size_t u = 0u; u < cg->frame_plan.local_count; u++) {
        if (cev_frame_plan_edge_should_reload(&cg->frame_plan, from_bb, to_bb, u)) {
            emit_shadow_reload_one(cg, u);
        }
    }
    emit_br(cg, mir_bb_lbl(cg, to_bb));

    cg->edge_buf = cg->body_buf;
    cg->body_buf = saved_body;
    cg->terminated = saved_term;
    return tramp;
}

static const char *emit_mir_operand(LlCg *cg, const MirOperand *op) {
    if (op == NULL || cg->terminated) return NULL;
    switch (op->kind) {
    case MIR_OP_LOCAL:
        return emit_load_val(cg, slot_ptr(cg, op->as.local), cg->mir_fn->locals[op->as.local].type);
    case MIR_OP_CONST_INT:
        if (op->type != NULL && op->type->kind == STY_FLOAT) {
            return format_double_hex(cg, (double)op->as.i64_val, op->type->as.float_ty.bits == 32u);
        }
        return format_int_imm(cg, op->type, op->as.i64_val, (uint64_t)op->as.i64_val);
    case MIR_OP_CONST_UINT:
        if (op->type != NULL && op->type->kind == STY_FLOAT) {
            double dv = op->num_is_neg ? -(double)op->as.u64_val : (double)op->as.u64_val;
            return format_double_hex(cg, dv, op->type->as.float_ty.bits == 32u);
        }
        return format_int_imm(cg, op->type, (int64_t)op->as.u64_val, op->as.u64_val);
    case MIR_OP_CONST_FLOAT:
        return emit_float_hex(cg, op->as.num_text, op->num_is_neg,
                              op->type != NULL && op->type->as.float_ty.bits == 32u);
    case MIR_OP_CONST_BOOL:
        return op->as.bool_val ? "1" : "0";
    case MIR_OP_CONST_NULL:
        return "null";
    case MIR_OP_CONST_STR: {
        const char *g = intern_cstr(cg, op->as.str_val.bytes, op->as.str_val.byte_len);
        const char *s0 = fresh_tmp(cg);
        const char *s1 = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = insertvalue %%cev_str undef, ptr %s, 0\n", s0, g);
        cev_buf_printf(&cg->body_buf, "  %s = insertvalue %%cev_str %s, i64 %zu, 1\n",
                       s1, s0, op->as.str_val.byte_len);
        return s1;
    }
    case MIR_OP_CONST_FN: {
        const CevFnDecl *d = op->as.fn_decl;
        if (d == NULL) return "null";
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        if (d->is_extern) {
            cev_buf_putc(&b, '@');
            cev_buf_put_str(&b, d->name);
        } else if (d->lower_as_frame) {
            cev_buf_puts(&b, "@cev_fn_desc_");
            cev_buf_put_str(&b, fn_sym(d));
        } else {
            cev_buf_puts(&b, "@cev_fn_");
            cev_buf_put_str(&b, fn_sym(d));
        }
        return arena_dup_buf(cg, &b);
    }
    case MIR_OP_GLOBAL_ADDR: {
        const CevGlobalDecl *gd = op->as.global_decl;
        if (gd == NULL) return "null";
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "@cev_g_");
        cev_buf_put_str(&b, global_sym(gd));
        return arena_dup_buf(cg, &b);
    }
    }
    return "0";
}

static const char *emit_mir_place_ptr(LlCg *cg, const MirPlace *p) {
    const char *ptr = slot_ptr(cg, p->base);
    const SemaType *cur_ty = cg->mir_fn->locals[p->base].type;

    for (uint32_t i = 0u; i < p->proj_count; i++) {
        const MirProj *pr = &p->projs[i];
        switch (pr->kind) {
        case MIR_PROJ_DEREF:
            ptr = emit_load_val(cg, ptr, cur_ty);
            cur_ty = pr->result_type;
            break;
        case MIR_PROJ_FIELD: {
            const char *fp = fresh_tmp(cg);
            if (cur_ty->kind == STY_STRUCT) {
                const CevStructDecl *sd = cur_ty->as.strct.decl;
                CevStr sn = struct_sym(sd);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_s_%.*s, ptr %s, i32 0, i32 %u\n",
                               fp, (int)sn.len, sn.ptr, ptr, (unsigned)pr->as.field_idx);
            } else {
                /* STY_STR: field 0 = ptr, field 1 = len */
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 %u\n",
                               fp, ptr, (unsigned)pr->as.field_idx);
            }
            ptr = fp;
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_INDEX: {
            const SemaType *idx_ty = cg->mir_fn->locals[pr->as.index_local].type;
            const char *iv = emit_load_val(cg, slot_ptr(cg, pr->as.index_local), idx_ty);
            const char *i64_v = iv;
            bool idx_signed = (idx_ty->kind == STY_INT && idx_ty->as.int_ty.is_signed);
            if (idx_ty->kind == STY_INT) {
                uint8_t bits = idx_ty->as.int_ty.is_size ? 64u : idx_ty->as.int_ty.bits;
                if (bits < 64u) {
                    const char *ext = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                                   ext, idx_signed ? "sext" : "zext",
                                   ll_type(cg, idx_ty), iv);
                    i64_v = ext;
                }
            }
            if (cur_ty->kind == STY_SLICE || cur_ty->kind == STY_STR) {
                const char *fp_ptr = fresh_tmp(cg);
                const char *base_p = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 0\n"
                               "  %s = load ptr, ptr %s\n",
                               fp_ptr, ptr, base_p, fp_ptr);
                if (cg->safety_checks) {
                    const char *fp_len = fresh_tmp(cg);
                    const char *len_v = fresh_tmp(cg);
                    const char *oob = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 1\n"
                                   "  %s = load i64, ptr %s\n"
                                   "  %s = icmp uge i64 %s, %s\n",
                                   fp_len, ptr, len_v, fp_len, oob, i64_v, len_v);
                    const char *bad = oob;
                    if (idx_signed) {
                        const char *neg = fresh_tmp(cg);
                        const char *comb = fresh_tmp(cg);
                        cev_buf_printf(&cg->body_buf,
                                       "  %s = icmp slt i64 %s, 0\n"
                                       "  %s = or i1 %s, %s\n",
                                       neg, i64_v, comb, neg, oob);
                        bad = comb;
                    }
                    const char *trap_bb = fresh_lbl(cg, "oob_trap");
                    const char *ok_bb = fresh_lbl(cg, "oob_ok");
                    cev_buf_printf(&cg->body_buf, "  br i1 %s, label %%%s, label %%%s\n", bad, trap_bb, ok_bb);
                    emit_label(cg, trap_bb);
                    emit_trap_bb(cg, "@.trap.oob");
                    emit_label(cg, ok_bb);
                }
                const char *ep = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %s, ptr %s, i64 %s\n",
                               ep, ll_type(cg, pr->result_type), base_p, i64_v);
                ptr = ep;
                cur_ty = pr->result_type;
                break;
            }
            if (cur_ty->kind == STY_ARRAY && cg->safety_checks) {
                const char *oob = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp uge i64 %s, %llu\n",
                               oob, i64_v, (unsigned long long)cur_ty->as.array.len);
                const char *bad = oob;
                if (idx_signed) {
                    const char *neg = fresh_tmp(cg);
                    const char *comb = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = icmp slt i64 %s, 0\n"
                                   "  %s = or i1 %s, %s\n",
                                   neg, i64_v, comb, neg, oob);
                    bad = comb;
                }
                const char *trap_bb = fresh_lbl(cg, "oob_trap");
                const char *ok_bb = fresh_lbl(cg, "oob_ok");
                cev_buf_printf(&cg->body_buf, "  br i1 %s, label %%%s, label %%%s\n", bad, trap_bb, ok_bb);
                emit_label(cg, trap_bb);
                emit_trap_bb(cg, "@.trap.oob");
                emit_label(cg, ok_bb);
            }
            const char *ep = fresh_tmp(cg);
            if (cur_ty->kind == STY_PTR) {
                const char *base_p = emit_load_val(cg, ptr, cur_ty);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %s, ptr %s, i64 %s\n",
                               ep, ll_type(cg, pr->result_type), base_p, i64_v);
            } else {
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %s\n",
                               ep, ll_type(cg, cur_ty), ptr, i64_v);
            }
            ptr = ep;
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_ENUM_PAYLOAD: {
            const CevEnumDecl *ed = cur_ty->as.enm.decl;
            CevStr en = enum_sym(ed);
            const char *pp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                           pp, (int)en.len, en.ptr, ptr);
            ptr = pp;
            cur_ty = pr->result_type;
            break;
        }
        }
    }
    return ptr;
}

static void emit_fn_return_val(LlCg *cg, bool has_val, const char *rv) {
    if (cg->terminated) return;
    if (!cg->is_frame_fn) {
        if (!has_val || cg->cur_ret_type == NULL || cg->cur_ret_type->kind == STY_VOID) {
            cev_buf_puts(&cg->body_buf, "  ret void\n");
        } else {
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
                   "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_CQE) "\n", cqe_p);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevCqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n", tag_p, cqe_p);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevCqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n", p0_p, cqe_p);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevCqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 1\n", p1_p, cqe_p);
    cev_buf_printf(&cg->body_buf, "  store i32 0, ptr %s, align 8\n", tag_p);
    cev_buf_printf(&cg->body_buf, "  store i64 0, ptr %s, align 8\n", p0_p);
    cev_buf_printf(&cg->body_buf, "  store i64 0, ptr %s, align 8\n", p1_p);

    if (has_val && cg->cur_ret_type != NULL && cg->cur_ret_type->kind != STY_VOID && rv != NULL) {
        if (is_result_type(cg->cur_ret_type)) {
            const CevEnumDecl *ed = cg->cur_ret_type->as.enm.decl;
            if (!ed->has_payload) {
                cev_buf_printf(&cg->body_buf, "  store i32 %s, ptr %s, align 4\n", rv, tag_p);
            } else {
                CevStr en = enum_sym(ed);
                const char *tv = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, 0\n",
                               tv, (int)en.len, en.ptr, rv);
                cev_buf_printf(&cg->body_buf, "  store i32 %s, ptr %s, align 4\n", tv, tag_p);
                if (!ret_type_uses_sret(cg->cur_ret_type)) {
                    uint64_t unit = emit_enum_pay_unit_bytes(ed);
                    uint64_t max_sz = enum_payload_size_bytes(ed);
                    uint64_t count = (max_sz + unit - 1u) / unit;
                    if (count == 0u) count = 1u;
                    const char *pv = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, 1\n",
                                   pv, (int)en.len, en.ptr, rv);
                    cev_buf_printf(&cg->body_buf, "  store [%llu x i%llu] %s, ptr %s, align 1\n",
                                   (unsigned long long)count, (unsigned long long)(unit * 8u),
                                   pv, p0_p);
                } else {
                    SemaType ptr_ty;
                    memset(&ptr_ty, 0, sizeof(ptr_ty));
                    ptr_ty.kind = STY_PTR;
                    const char *sret_p = emit_load_val(cg, slot_ptr(cg, cg->sret_slot), &ptr_ty);
                    const char *is_nn = fresh_tmp(cg);
                    const char *st_lbl = fresh_lbl(cg, "sret_st");
                    const char *sk_lbl = fresh_lbl(cg, "sret_sk");
                    cev_buf_printf(&cg->body_buf, "  %s = icmp ne ptr %s, null\n", is_nn, sret_p);
                    emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
                    emit_label(cg, st_lbl);
                    emit_store_val(cg, sret_p, cg->cur_ret_type, rv);
                    emit_br(cg, sk_lbl);
                    emit_label(cg, sk_lbl);
                }
            }
        } else if (!ret_type_uses_sret(cg->cur_ret_type)) {
            emit_store_val(cg, p0_p, cg->cur_ret_type, rv);
        } else {
            SemaType ptr_ty;
            memset(&ptr_ty, 0, sizeof(ptr_ty));
            ptr_ty.kind = STY_PTR;
            const char *sret_p = emit_load_val(cg, slot_ptr(cg, cg->sret_slot), &ptr_ty);
            const char *is_nn = fresh_tmp(cg);
            const char *st_lbl = fresh_lbl(cg, "sret_st");
            const char *sk_lbl = fresh_lbl(cg, "sret_sk");
            cev_buf_printf(&cg->body_buf, "  %s = icmp ne ptr %s, null\n", is_nn, sret_p);
            emit_cond_br(cg, is_nn, st_lbl, sk_lbl);
            emit_label(cg, st_lbl);
            emit_store_val(cg, sret_p, cg->cur_ret_type, rv);
            emit_br(cg, sk_lbl);
            emit_label(cg, sk_lbl);
        }
    }

    cev_buf_puts(&cg->body_buf,
                 "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)\n"
                 "  ret void\n");
    cg->terminated = true;
}

static void emit_unpack_cqe_to_ptr(LlCg *cg, const char *dst_ptr, const SemaType *rt,
                                   const char *tag_p, const char *p0_p) {
    if (is_result_type(rt)) {
        const CevEnumDecl *ed = rt->as.enm.decl;
        const char *tv = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = load i32, ptr %s, align 4\n", tv, tag_p);
        if (!ed->has_payload) {
            cev_buf_printf(&cg->body_buf, "  store i32 %s, ptr %s, align 1\n", tv, dst_ptr);
        } else {
            emit_memset_zero(cg, dst_ptr, cev_ll_type_layout(rt).size);
            CevStr en = enum_sym(ed);
            const char *dtp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                           dtp, (int)en.len, en.ptr, dst_ptr);
            cev_buf_printf(&cg->body_buf, "  store i32 %s, ptr %s, align 1\n", tv, dtp);
            uint64_t unit = emit_enum_pay_unit_bytes(ed);
            uint64_t max_sz = enum_payload_size_bytes(ed);
            uint64_t count = (max_sz + unit - 1u) / unit;
            if (count == 0u) count = 1u;
            const char *pv = fresh_tmp(cg);
            const char *dpp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = load [%llu x i%llu], ptr %s, align 1\n",
                           pv, (unsigned long long)count, (unsigned long long)(unit * 8u), p0_p);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                           dpp, (int)en.len, en.ptr, dst_ptr);
            cev_buf_printf(&cg->body_buf, "  store [%llu x i%llu] %s, ptr %s, align 1\n",
                           (unsigned long long)count, (unsigned long long)(unit * 8u), pv, dpp);
        }
    } else {
        const char *rv = emit_load_val(cg, p0_p, rt);
        emit_store_val(cg, dst_ptr, rt, rv);
    }
}

static void emit_mir_print(LlCg *cg, const MirOperand *args, uint32_t argc, bool newline) {
    for (uint32_t i = 0u; i < argc; i++) {
        if (i > 0u) {
            cev_buf_puts(&cg->body_buf, "  call void @cev_rt_print_byte(i32 32)\n");
        }
        const SemaType *at = args[i].type;
        const char *av = emit_mir_operand(cg, &args[i]);
        if (cg->terminated || at == NULL) return;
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


static size_t emit_offload_thunk(LlCg *cg,
                                 const SemaType *ft,
                                 const char *fn_ref,
                                 bool is_direct,
                                 bool is_extern,
                                 const char *args_ll,
                                 bool uses_sret,
                                 char *out_tname,
                                 size_t out_tcap) {
    uint32_t argc = (uint32_t)ft->as.fn.param_count;
    const SemaType *ret_ty = ft->as.fn.ret_type;
    bool has_ret = (ret_ty != NULL && ret_ty->kind != STY_VOID);
    size_t tid = cg->thunk_id++;
    snprintf(out_tname, out_tcap, "@__cev_blk_thunk_%zu", tid);
    cev_buf_printf(&cg->thunks_buf,
                   "define internal void %s(ptr %%w_ded, ptr %%ap, ptr %%cqe_p) {\nentry:\n",
                   out_tname);
    size_t tfi = 0u;
    const char *tcal = fn_ref;
    if (!is_direct) {
        cev_buf_printf(&cg->thunks_buf,
                       "  %%t_cfp = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n"
                       "  %%t_cal = load ptr, ptr %%t_cfp, align 8\n",
                       args_ll, tfi++);
        tcal = "%t_cal";
    }
    if (uses_sret) {
        cev_buf_printf(&cg->thunks_buf,
                       "  %%t_sfp = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n"
                       "  %%t_sret = load ptr, ptr %%t_sfp, align 8\n",
                       args_ll, tfi++);
    }
    for (uint32_t i = 0u; i < argc; i++) {
        const char *pty = ll_type(cg, ft->as.fn.param_types[i]);
        cev_buf_printf(&cg->thunks_buf,
                       "  %%t_afp_%u = getelementptr inbounds %s, ptr %%ap, i32 0, i32 %zu\n"
                       "  %%t_a_%u = load %s, ptr %%t_afp_%u, align 1\n",
                       (unsigned)i, args_ll, tfi++, (unsigned)i, pty, (unsigned)i);
    }
    const char *rty = has_ret ? ll_type(cg, ret_ty) : "void";
    if (is_extern) {
        if (!has_ret) cev_buf_printf(&cg->thunks_buf, "  call void %s(", tcal);
        else cev_buf_printf(&cg->thunks_buf, "  %%t_rv = call %s %s(", rty, tcal);
        for (uint32_t i = 0u; i < argc; i++) {
            if (i > 0u) cev_buf_puts(&cg->thunks_buf, ", ");
            cev_buf_printf(&cg->thunks_buf, "%s %%t_a_%u",
                           ll_type(cg, ft->as.fn.param_types[i]), (unsigned)i);
        }
        cev_buf_puts(&cg->thunks_buf, ")\n");
    } else {
        if (!has_ret) cev_buf_printf(&cg->thunks_buf, "  call preserve_nonecc void %s(ptr %%w_ded", tcal);
        else cev_buf_printf(&cg->thunks_buf, "  %%t_rv = call preserve_nonecc %s %s(ptr %%w_ded", rty, tcal);
        for (uint32_t i = 0u; i < argc; i++) {
            cev_buf_printf(&cg->thunks_buf, ", %s %%t_a_%u",
                           ll_type(cg, ft->as.fn.param_types[i]), (unsigned)i);
        }
        cev_buf_puts(&cg->thunks_buf, ")\n");
    }
    if (has_ret) {
        if (is_result_type(ret_ty)) {
            const CevEnumDecl *ed = ret_ty->as.enm.decl;
            cev_buf_puts(&cg->thunks_buf,
                         "  %t_tagp = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n");
            if (!ed->has_payload) {
                cev_buf_puts(&cg->thunks_buf, "  store i32 %t_rv, ptr %t_tagp, align 4\n");
            } else {
                CevStr en = enum_sym(ed);
                cev_buf_printf(&cg->thunks_buf, "  %%t_tag = extractvalue %%cev_e_%.*s %%t_rv, 0\n",
                               (int)en.len, en.ptr);
                cev_buf_puts(&cg->thunks_buf, "  store i32 %t_tag, ptr %t_tagp, align 4\n");
                if (uses_sret) {
                    cev_buf_printf(&cg->thunks_buf, "  store %s %%t_rv, ptr %%t_sret, align 1\n", rty);
                } else {
                    uint64_t unit = emit_enum_pay_unit_bytes(ed);
                    uint64_t max_sz = enum_payload_size_bytes(ed);
                    uint64_t count = (max_sz + unit - 1u) / unit;
                    if (count == 0u) count = 1u;
                    cev_buf_printf(&cg->thunks_buf, "  %%t_pay = extractvalue %%cev_e_%.*s %%t_rv, 1\n",
                                   (int)en.len, en.ptr);
                    cev_buf_puts(&cg->thunks_buf,
                                 "  %t_p0 = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n");
                    cev_buf_printf(&cg->thunks_buf, "  store [%llu x i%llu] %%t_pay, ptr %%t_p0, align 1\n",
                                   (unsigned long long)count, (unsigned long long)(unit * 8u));
                }
            }
        } else if (uses_sret) {
            cev_buf_printf(&cg->thunks_buf, "  store %s %%t_rv, ptr %%t_sret, align 1\n", rty);
        } else {
            cev_buf_puts(&cg->thunks_buf,
                         "  %t_p0 = getelementptr inbounds %CevCqe, ptr %cqe_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n");
            cev_buf_printf(&cg->thunks_buf, "  store %s %%t_rv, ptr %%t_p0, align 1\n", rty);
        }
    }
    cev_buf_puts(&cg->thunks_buf, "  ret void\n}\n\n");
    return tid;
}

static void emit_extern_await_step_wrapper(LlCg *cg,
                                           const SemaType *ft,
                                           const CevFnDecl *direct_decl,
                                           char *out_step_name,
                                           size_t out_step_cap,
                                           const char **out_args_ll,
                                           uint64_t *out_abytes,
                                           bool *out_uses_sret) {
    bool is_direct = (direct_decl != NULL);
    uint32_t argc = (uint32_t)ft->as.fn.param_count;
    const SemaType *ret_ty = ft->as.fn.ret_type;
    bool uses_sret = ret_type_uses_sret(ret_ty);
    *out_uses_sret = uses_sret;

    CevBuf tb;
    cev_buf_init(&tb, cg->arena);
    cev_buf_puts(&tb, "{ ");
    size_t fcount = 0u;
    uint64_t off = 0u;
    if (!is_direct) {
        cev_buf_puts(&tb, "ptr");
        off = align_up(off, 8u) + 8u;
        fcount++;
    }
    if (uses_sret) {
        if (fcount > 0u) cev_buf_puts(&tb, ", ");
        cev_buf_puts(&tb, "ptr");
        off = align_up(off, 8u) + 8u;
        fcount++;
    }
    for (uint32_t i = 0u; i < argc; i++) {
        if (fcount > 0u) cev_buf_puts(&tb, ", ");
        cev_buf_puts(&tb, ll_type(cg, ft->as.fn.param_types[i]));
        CevLlLayout ly = cev_ll_type_layout(ft->as.fn.param_types[i]);
        uint64_t al = ly.align > 0u ? ly.align : 1u;
        off = align_up(off, al) + ly.size;
        fcount++;
    }
    if (fcount == 0u) {
        cev_buf_puts(&tb, "i8");
        off = 1u;
    }
    cev_buf_puts(&tb, " }");
    const char *args_ll = tb.data != NULL ? tb.data : "{ i8 }";
    uint64_t abytes = align_up(off, 8u);
    *out_args_ll = args_ll;
    *out_abytes = abytes;

    const char *direct_ref = NULL;
    if (is_direct) {
        CevBuf cb;
        cev_buf_init(&cb, cg->arena);
        cev_buf_printf(&cb, "@%.*s", (int)direct_decl->name.len, direct_decl->name.ptr);
        direct_ref = cb.data != NULL ? cb.data : "";
    }
    char tname[64];
    size_t tid = emit_offload_thunk(cg, ft, direct_ref, is_direct, true, args_ll, uses_sret,
                                    tname, sizeof(tname));
    snprintf(out_step_name, out_step_cap, "@__cev_ext_step_%zu", tid);

    /* 2) Synthesized 2-state preserve_nonecc step function (frame size = 96B). */
    cev_buf_printf(&cg->thunks_buf,
                   "define internal preserve_nonecc void %s(ptr %%w, ptr %%frame) {\n"
                   "entry:\n"
                   "  %%ip_p = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n"
                   "  %%ip = load i32, ptr %%ip_p, align 8\n"
                   "  %%is0 = icmp eq i32 %%ip, 0\n"
                   "  br i1 %%is0, label %%s0, label %%s1\n"
                   "s0:\n"
                   "  store i32 1, ptr %%ip_p, align 8\n"
                   "  %%args_slot = getelementptr inbounds i8, ptr %%frame, i64 64\n",
                   out_step_name);
    if (abytes > 32u) {
        cev_buf_puts(&cg->thunks_buf,
                     "  %ap_i = load i64, ptr %args_slot, align 8\n"
                     "  %ap_ptr = inttoptr i64 %ap_i to ptr\n");
    } else {
        cev_buf_puts(&cg->thunks_buf,
                     "  %ap_ptr = getelementptr inbounds i8, ptr %args_slot, i64 0\n");
    }
    cev_buf_printf(&cg->thunks_buf,
                   "  call void @cev_os_offload_thunk(ptr %%w, ptr %%frame, ptr %s, ptr %%ap_ptr)\n"
                   "  musttail call preserve_nonecc void @cev_worker_next(ptr %%w, ptr null)\n"
                   "  ret void\n"
                   "s1:\n"
                   "  %%src_cqe = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) "\n"
                   "  %%dst_cqe = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_CQE) "\n"
                   "  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %%dst_cqe, ptr align 8 %%src_cqe, i64 32, i1 false)\n"
                   "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %%w, ptr %%frame)\n"
                   "  ret void\n"
                   "}\n\n",
                   tname);
}

static void emit_mir_inst(LlCg *cg, const MirInst *in) {
    if (cg->terminated) return;
    switch (in->kind) {
    case MIR_INST_ASSIGN: {
        if (in->as.assign.dst.type == NULL || in->as.assign.dst.type->kind == STY_VOID) {
            return;
        }
        const char *val = emit_mir_operand(cg, &in->as.assign.src);
        const char *dst_p = emit_mir_place_ptr(cg, &in->as.assign.dst);
        emit_store_val(cg, dst_p, in->as.assign.dst.type, val);
        break;
    }
    case MIR_INST_LOAD: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.load.dst].type;
        if (dst_ty == NULL || dst_ty->kind == STY_VOID) return;
        const char *src_p = emit_mir_place_ptr(cg, &in->as.load.src);
        const char *v = emit_load_val(cg, src_p, in->as.load.src.type);
        emit_store_val(cg, slot_ptr(cg, in->as.load.dst), dst_ty, v);
        break;
    }
    case MIR_INST_ADDR_OF: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.addr_of.dst].type;
        const char *p = emit_mir_place_ptr(cg, &in->as.addr_of.src);
        emit_store_val(cg, slot_ptr(cg, in->as.addr_of.dst), dst_ty, p);
        break;
    }
    case MIR_INST_UNARY: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.unary.dst].type;
        const char *av = emit_mir_operand(cg, &in->as.unary.src);
        const char *res = NULL;
        if (in->as.unary.op == MIR_UNOP_NOT) {
            res = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = xor i8 %s, 1\n", res, av);
        } else if (in->as.unary.op == MIR_UNOP_NEG) {
            if (dst_ty->kind == STY_FLOAT) {
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = fneg %s %s\n", res, ll_type(cg, dst_ty), av);
            } else if (!cg->safety_checks) {
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = sub nsw %s 0, %s\n",
                               res, ll_type(cg, dst_ty), av);
            } else {
                int64_t mn = 0, mx = 0;
                emit_int_minmax(cg, dst_ty, &mn, &mx);
                const char *lty = ll_type(cg, dst_ty);
                const char *is_min = fresh_tmp(cg);
                const char *trap_bb = fresh_lbl(cg, "neg_trap");
                const char *ok_bb = fresh_lbl(cg, "neg_ok");
                cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, %lld\n",
                               is_min, lty, av, (long long)mn);
                emit_cond_br(cg, is_min, trap_bb, ok_bb);
                emit_label(cg, trap_bb);
                emit_trap_bb(cg, "@.trap.ovf");
                emit_label(cg, ok_bb);
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = sub %s 0, %s\n", res, lty, av);
            }
        } else {
            res = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = xor %s %s, -1\n", res, ll_type(cg, dst_ty), av);
        }
        emit_store_val(cg, slot_ptr(cg, in->as.unary.dst), dst_ty, res);
        break;
    }
    case MIR_INST_BINARY: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.binary.dst].type;
        const SemaType *lt = in->as.binary.lhs.type;
        const char *lv = emit_mir_operand(cg, &in->as.binary.lhs);
        const char *rv = emit_mir_operand(cg, &in->as.binary.rhs);
        CevTokenKind op = in->as.binary.op;
        const char *res = NULL;

        if (op == TOK_EQ_EQ || op == TOK_NEQ || op == TOK_LT ||
            op == TOK_LE || op == TOK_GT || op == TOK_GE) {
            const char *cmp = fresh_tmp(cg);
            const char *z = fresh_tmp(cg);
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
            cev_buf_printf(&cg->body_buf, "  %s = zext i1 %s to i8\n", z, cmp);
            res = z;
        } else if (lt->kind == STY_FLOAT) {
            const char *r = fresh_tmp(cg);
            const char *ins = "fadd";
            if (op == TOK_MINUS) ins = "fsub";
            else if (op == TOK_STAR) ins = "fmul";
            else if (op == TOK_SLASH) ins = "fdiv";
            else if (op == TOK_PERCENT) ins = "frem";
            cev_buf_printf(&cg->body_buf, "  %s = %s %s %s, %s\n", r, ins, ll_type(cg, lt), lv, rv);
            res = r;
        } else {
            res = emit_int_binop(cg, op, lt, lv, rv);
        }
        emit_store_val(cg, slot_ptr(cg, in->as.binary.dst), dst_ty, res);
        break;
    }
    case MIR_INST_CAST: {
        const char *sv = emit_mir_operand(cg, &in->as.cast.src);
        const char *cv = emit_cast_val(cg, in->as.cast.from_type, in->as.cast.to_type, sv);
        emit_store_val(cg, slot_ptr(cg, in->as.cast.dst), in->as.cast.to_type, cv);
        break;
    }
    case MIR_INST_STRUCT_INIT: {
        const CevStructDecl *sd = in->as.struct_init.decl;
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.struct_init.dst].type;
        const char *sp = slot_ptr(cg, in->as.struct_init.dst);
        emit_memset_zero(cg, sp, cev_ll_type_layout(dst_ty).size);
        for (uint32_t i = 0u; i < in->as.struct_init.field_count; i++) {
            const char *fv = emit_mir_operand(cg, &in->as.struct_init.fields[i]);
            const char *fp = fresh_tmp(cg);
            CevStr sn = struct_sym(sd);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_s_%.*s, ptr %s, i32 0, i32 %u\n",
                           fp, (int)sn.len, sn.ptr, sp, (unsigned)i);
            emit_store_val(cg, fp, sd->fields[i].resolved_type, fv);
        }
        break;
    }
    case MIR_INST_ARRAY_INIT: {
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.array_init.dst].type;
        const char *ap = slot_ptr(cg, in->as.array_init.dst);
        if (dst_ty->kind == STY_SLICE) {
            uint64_t ealign = cev_ll_type_layout(dst_ty->as.slice.elem).align;
            if (ealign == 0u) ealign = 1u;
            const char *p0 = fresh_tmp(cg);
            const char *p1 = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 0\n"
                           "  store ptr inttoptr (i64 %llu to ptr), ptr %s\n"
                           "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 1\n"
                           "  store i64 0, ptr %s\n",
                           p0, ap, (unsigned long long)ealign, p0, p1, ap, p1);
            break;
        }
        const char *alty = ll_type(cg, dst_ty);
        for (uint32_t i = 0u; i < in->as.array_init.elem_count; i++) {
            const char *ev = emit_mir_operand(cg, &in->as.array_init.elems[i]);
            const char *ep = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %u\n",
                           ep, alty, ap, (unsigned)i);
            emit_store_val(cg, ep, dst_ty->as.array.elem, ev);
        }
        break;
    }
    case MIR_INST_SLICE: {
        const char *bv = emit_mir_operand(cg, &in->as.slice.base);
        const char *base_p = bv;
        const char *base_len = NULL;
        bool has_base_len = false;
        if (in->as.slice.base_kind == 0u) {
            char lbuf[32];
            snprintf(lbuf, sizeof(lbuf), "%llu", (unsigned long long)in->as.slice.arr_len);
            CevBuf b; cev_buf_init(&b, cg->arena); cev_buf_puts(&b, lbuf);
            base_len = arena_dup_buf(cg, &b);
            has_base_len = true;
        } else if (in->as.slice.base_kind == 1u) {
            const char *bp = fresh_tmp(cg);
            const char *bl = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = extractvalue %%cev_str %s, 0\n"
                           "  %s = extractvalue %%cev_str %s, 1\n",
                           bp, bv, bl, bv);
            base_p = bp;
            base_len = bl;
            has_base_len = true;
        }
        const char *lo64 = "0";
        bool lo_signed = false;
        if (in->as.slice.has_lo) {
            const char *lv = emit_mir_operand(cg, &in->as.slice.lo);
            lo64 = lv;
            const SemaType *lt = in->as.slice.lo_type;
            if (lt != NULL && lt->kind == STY_INT) {
                lo_signed = lt->as.int_ty.is_signed;
                uint8_t bits = lt->as.int_ty.is_size ? 64u : lt->as.int_ty.bits;
                if (bits < 64u) {
                    const char *ext = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                                   ext, lo_signed ? "sext" : "zext", ll_type(cg, lt), lv);
                    lo64 = ext;
                }
            }
        }
        const char *hi64 = base_len;
        bool hi_signed = false;
        if (in->as.slice.has_hi) {
            const char *hv = emit_mir_operand(cg, &in->as.slice.hi);
            hi64 = hv;
            const SemaType *ht = in->as.slice.hi_type;
            if (ht != NULL && ht->kind == STY_INT) {
                hi_signed = ht->as.int_ty.is_signed;
                uint8_t bits = ht->as.int_ty.is_size ? 64u : ht->as.int_ty.bits;
                if (bits < 64u) {
                    const char *ext = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = %s %s %s to i64\n",
                                   ext, hi_signed ? "sext" : "zext", ll_type(cg, ht), hv);
                    hi64 = ext;
                }
            }
        }
        if (cg->safety_checks) {
            const char *bad = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = icmp ugt i64 %s, %s\n", bad, lo64, hi64);
            if (lo_signed) {
                const char *neg = fresh_tmp(cg);
                const char *c = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp slt i64 %s, 0\n  %s = or i1 %s, %s\n",
                               neg, lo64, c, bad, neg);
                bad = c;
            }
            if (hi_signed) {
                const char *neg = fresh_tmp(cg);
                const char *c = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp slt i64 %s, 0\n  %s = or i1 %s, %s\n",
                               neg, hi64, c, bad, neg);
                bad = c;
            }
            if (has_base_len && in->as.slice.has_hi) {
                const char *ov = fresh_tmp(cg);
                const char *c = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = icmp ugt i64 %s, %s\n  %s = or i1 %s, %s\n",
                               ov, hi64, base_len, c, bad, ov);
                bad = c;
            }
            const char *trap_bb = fresh_lbl(cg, "slice_trap");
            const char *ok_bb = fresh_lbl(cg, "slice_ok");
            cev_buf_printf(&cg->body_buf, "  br i1 %s, label %%%s, label %%%s\n", bad, trap_bb, ok_bb);
            emit_label(cg, trap_bb);
            emit_trap_bb(cg, "@.trap.oob");
            emit_label(cg, ok_bb);
        }
        /* IMPORTANT: never emit 'inbounds' on sub-slice GEP so empty-slice sentinel
         * pointers (inttoptr(align_of(T))) sliced with [0..0] cannot become poison. */
        const char *elem_ll = (in->as.slice.elem_type != NULL) ? ll_type(cg, in->as.slice.elem_type) : "i8";
        const char *new_p = fresh_tmp(cg);
        const char *new_len = fresh_tmp(cg);
        const char *dp = slot_ptr(cg, in->as.slice.dst);
        const char *d0 = fresh_tmp(cg);
        const char *d1 = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr %s, ptr %s, i64 %s\n"
                       "  %s = sub i64 %s, %s\n"
                       "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 0\n"
                       "  store ptr %s, ptr %s\n"
                       "  %s = getelementptr inbounds %%cev_str, ptr %s, i32 0, i32 1\n"
                       "  store i64 %s, ptr %s\n",
                       new_p, elem_ll, base_p, lo64,
                       new_len, hi64, lo64,
                       d0, dp, new_p, d0,
                       d1, dp, new_len, d1);
        break;
    }
    case MIR_INST_ENUM_INIT: {
        const CevEnumDecl *ed = in->as.enum_init.decl;
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.enum_init.dst].type;
        const char *ep = slot_ptr(cg, in->as.enum_init.dst);
        if (!ed->has_payload) {
            const char *tv = format_enum_tag_imm(cg, ed, in->as.enum_init.variant_idx);
            emit_store_val(cg, ep, dst_ty, tv);
            break;
        }
        emit_memset_zero(cg, ep, cev_ll_type_layout(dst_ty).size);
        CevStr en = enum_sym(ed);
        const char *tp = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                       tp, (int)en.len, en.ptr, ep);
        cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                       ll_type(cg, ed->resolved_tag_type),
                       format_enum_tag_imm(cg, ed, in->as.enum_init.variant_idx), tp);
        if (in->as.enum_init.has_payload) {
            const CevEnumVariant *v = &ed->variants[in->as.enum_init.variant_idx];
            const char *pv = emit_mir_operand(cg, &in->as.enum_init.payload);
            const char *pp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                           pp, (int)en.len, en.ptr, ep);
            emit_store_val(cg, pp, v->resolved_payload, pv);
        }
        break;
    }
    case MIR_INST_ENUM_TAG: {
        const CevEnumDecl *ed = in->as.enum_tag.decl;
        const SemaType *dst_ty = cg->mir_fn->locals[in->as.enum_tag.dst].type;
        if (!ed->has_payload) {
            const char *v = emit_mir_operand(cg, &in->as.enum_tag.src);
            emit_store_val(cg, slot_ptr(cg, in->as.enum_tag.dst), dst_ty, v);
        } else if (in->as.enum_tag.src.kind == MIR_OP_LOCAL) {
            const char *ep = slot_ptr(cg, in->as.enum_tag.src.as.local);
            const char *tp = fresh_tmp(cg);
            CevStr en = enum_sym(ed);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                           tp, (int)en.len, en.ptr, ep);
            const char *tv = emit_load_val(cg, tp, ed->resolved_tag_type);
            emit_store_val(cg, slot_ptr(cg, in->as.enum_tag.dst), dst_ty, tv);
        } else {
            CevStr en = enum_sym(ed);
            const char *ev = emit_mir_operand(cg, &in->as.enum_tag.src);
            const char *tv = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = extractvalue %%cev_e_%.*s %s, 0\n",
                           tv, (int)en.len, en.ptr, ev);
            emit_store_val(cg, slot_ptr(cg, in->as.enum_tag.dst), dst_ty, tv);
        }
        break;
    }
    case MIR_INST_RESULT_CONV: {
        const SemaType *src_ty = in->as.result_conv.src_type;
        const SemaType *dst_ty = in->as.result_conv.dst_type;
        const CevEnumDecl *src_ed = src_ty->as.enm.decl;
        const CevEnumDecl *dst_ed = dst_ty->as.enm.decl;
        const char *src_ptr = slot_ptr(cg, in->as.result_conv.src.as.local);
        const char *dst_ptr = slot_ptr(cg, in->as.result_conv.dst);

        /* Step 1: Load src_tag */
        const char *src_tag = NULL;
        if (!src_ed->has_payload) {
            src_tag = emit_load_val(cg, src_ptr, src_ed->resolved_tag_type);
        } else {
            CevStr sen = enum_sym(src_ed);
            const char *stp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                           stp, (int)sen.len, sen.ptr, src_ptr);
            src_tag = emit_load_val(cg, stp, src_ed->resolved_tag_type);
        }

        /* Step 2: Map src_tag -> dst_tag */
        const char *dst_tag = NULL;
        if (src_ed->is_result && dst_ed->is_result) {
            dst_tag = src_tag;
        } else if (!src_ed->is_result && dst_ed->is_result) {
            /* Lift E -> T ! E */
            if (enum_has_sequential_zero_tags(src_ed)) {
                unsigned sbits = src_ed->resolved_tag_type->as.int_ty.bits;
                const char *wtag = src_tag;
                if (sbits < 32u) {
                    wtag = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = zext %s %s to i32\n",
                                   wtag, ll_type(cg, src_ed->resolved_tag_type), src_tag);
                } else if (sbits > 32u) {
                    wtag = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = trunc %s %s to i32\n",
                                   wtag, ll_type(cg, src_ed->resolved_tag_type), src_tag);
                }
                dst_tag = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = add i32 %s, 1\n", dst_tag, wtag);
            } else {
                const char *cur_v = "1";
                const char *st_ll = ll_type(cg, src_ed->resolved_tag_type);
                for (size_t k = 0u; k < src_ed->variant_count; k++) {
                    const char *cmp = fresh_tmp(cg);
                    const char *sel = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = icmp eq %s %s, %s\n",
                                   cmp, st_ll, src_tag, format_enum_tag_imm(cg, src_ed, k));
                    cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, i32 %zu, i32 %s\n",
                                   sel, cmp, k + 1u, cur_v);
                    cur_v = sel;
                }
                dst_tag = cur_v;
            }
        } else {
            /* Unlift T ! E -> E */
            const char *dt_ll = ll_type(cg, dst_ed->resolved_tag_type);
            if (enum_has_sequential_zero_tags(dst_ed)) {
                const char *subv = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = sub i32 %s, 1\n", subv, src_tag);
                unsigned dbits = dst_ed->resolved_tag_type->as.int_ty.bits;
                if (dbits < 32u) {
                    dst_tag = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = trunc i32 %s to %s\n", dst_tag, subv, dt_ll);
                } else if (dbits > 32u) {
                    dst_tag = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = zext i32 %s to %s\n", dst_tag, subv, dt_ll);
                } else {
                    dst_tag = subv;
                }
            } else {
                const char *cur_v = format_enum_tag_imm(cg, dst_ed, 0u);
                for (size_t k = 0u; k < dst_ed->variant_count; k++) {
                    const char *cmp = fresh_tmp(cg);
                    const char *sel = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = icmp eq i32 %s, %zu\n", cmp, src_tag, k + 1u);
                    cev_buf_printf(&cg->body_buf, "  %s = select i1 %s, %s %s, %s %s\n",
                                   sel, cmp, dt_ll, format_enum_tag_imm(cg, dst_ed, k), dt_ll, cur_v);
                    cur_v = sel;
                }
                dst_tag = cur_v;
            }
        }

        /* Step 3: Write dst_tag + error payload bytes */
        if (!dst_ed->has_payload) {
            emit_store_val(cg, dst_ptr, dst_ed->resolved_tag_type, dst_tag);
        } else {
            emit_memset_zero(cg, dst_ptr, cev_ll_type_layout(dst_ty).size);
            CevStr den = enum_sym(dst_ed);
            const char *dtp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 0\n",
                           dtp, (int)den.len, den.ptr, dst_ptr);
            cev_buf_printf(&cg->body_buf, "  store %s %s, ptr %s, align 1\n",
                           ll_type(cg, dst_ed->resolved_tag_type), dst_tag, dtp);
            const CevEnumDecl *err_ed = !src_ed->is_result
                                            ? src_ed
                                            : (!dst_ed->is_result ? dst_ed : src_ed->result_err_type->as.enm.decl);
            uint64_t copy_sz = enum_payload_size_bytes(err_ed);
            if (copy_sz > 0u && src_ed->has_payload) {
                CevStr sen = enum_sym(src_ed);
                const char *spp = fresh_tmp(cg);
                const char *dpp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                               spp, (int)sen.len, sen.ptr, src_ptr);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%cev_e_%.*s, ptr %s, i32 0, i32 1\n",
                               dpp, (int)den.len, den.ptr, dst_ptr);
                cev_buf_printf(&cg->body_buf,
                               "  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %s, ptr align 1 %s, i64 %llu, i1 false)\n",
                               dpp, spp, (unsigned long long)copy_sz);
            }
        }
        break;
    }
    case MIR_INST_CALL_SYNC: {
        const SemaType *ft = in->as.call_sync.fn_type;
        bool is_extern = in->as.call_sync.is_extern;
        bool is_direct = in->as.call_sync.is_direct;
        const char *fn_ref = NULL;
        if (is_direct) {
            const CevFnDecl *decl = in->as.call_sync.callee.as.fn_decl;
            CevBuf fb;
            cev_buf_init(&fb, cg->arena);
            if (is_extern) {
                cev_buf_putc(&fb, '@');
                cev_buf_put_str(&fb, decl->name);
            } else {
                cev_buf_puts(&fb, "@cev_fn_");
                cev_buf_put_str(&fb, fn_sym(decl));
            }
            fn_ref = arena_dup_buf(cg, &fb);
        } else {
            fn_ref = emit_mir_operand(cg, &in->as.call_sync.callee);
        }

        uint32_t argc = in->as.call_sync.arg_count;
        const char **final_args = NULL;
        if (argc > 0u) {
            final_args = cev_arena_alloc(cg->arena, (size_t)argc * sizeof(const char *), sizeof(void *));
            if (final_args == NULL) { cg->diags->oom = true; return; }
            for (uint32_t i = 0u; i < argc; i++) {
                final_args[i] = emit_mir_operand(cg, &in->as.call_sync.args[i]);
            }
        }

        bool has_ret = (ft->as.fn.ret_type != NULL && ft->as.fn.ret_type->kind != STY_VOID);
        const char *rty = ll_type(cg, ft->as.fn.ret_type);
        const char *res = NULL;
        if (is_extern) {
            if (!has_ret) {
                cev_buf_printf(&cg->body_buf, "  call void %s(", fn_ref);
            } else {
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = call %s %s(", res, rty, fn_ref);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                cev_buf_printf(&cg->body_buf, "%s %s",
                               ll_type(cg, ft->as.fn.param_types[i]), final_args[i]);
            }
            cev_buf_puts(&cg->body_buf, ")\n");
        } else {
            const char *w_arg = cg->in_extern_ccc_fn ? "null" : "%w";
            if (!has_ret) {
                cev_buf_printf(&cg->body_buf, "  call preserve_nonecc void %s(ptr %s", fn_ref, w_arg);
            } else {
                res = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = call preserve_nonecc %s %s(ptr %s",
                               res, rty, fn_ref, w_arg);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                cev_buf_printf(&cg->body_buf, ", %s %s",
                               ll_type(cg, ft->as.fn.param_types[i]), final_args[i]);
            }
            cev_buf_puts(&cg->body_buf, ")\n");
        }

        if (has_ret && in->as.call_sync.dst != MIR_LOCAL_NONE) {
            emit_store_val(cg, slot_ptr(cg, in->as.call_sync.dst), ft->as.fn.ret_type, res);
        }
        break;
    }
    case MIR_INST_SPAWN: {
        const SemaType *ft = in->as.spawn.fn_type;
        bool is_direct = in->as.spawn.is_direct;
        bool is_ext_await = (ft->as.fn.is_extern && !ft->as.fn.is_sync);
        uint32_t argc = in->as.spawn.arg_count;
        bool uses_sret = false;
        uint64_t abytes = 0u;
        const char *args_ll = NULL;
        const char *indirect_ext_fn = NULL;

        const char *w_ptr = "%w";
        if (cg->cur_fn != NULL && cg->cur_fn->is_sync) {
            w_ptr = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = call ptr @cev_os_current_worker()\n", w_ptr);
        }

        const char *tg_val = fresh_tmp(cg);
        const char *fsz = NULL;
        if (is_ext_await) {
            char step_sym[64];
            const CevFnDecl *decl = is_direct ? in->as.spawn.callee.as.fn_decl : NULL;
            if (!is_direct) {
                indirect_ext_fn = emit_mir_operand(cg, &in->as.spawn.callee);
            }
            emit_extern_await_step_wrapper(cg, ft, decl, step_sym, sizeof(step_sym),
                                           &args_ll, &abytes, &uses_sret);
            cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", tg_val, step_sym);
            fsz = "96";
        } else {
            abytes = fn_args_layout_size(ft, &uses_sret);
            args_ll = build_args_ll_type(cg, ft);
            if (is_direct) {
                const CevFnDecl *decl = in->as.spawn.callee.as.fn_decl;
                CevStr fs = fn_sym(decl);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                               tg_val, (int)fs.len, fs.ptr);
                fsz = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                               fsz, (int)fs.len, fs.ptr);
            } else {
                const char *cv = emit_mir_operand(cg, &in->as.spawn.callee);
                const char *step_p = fresh_tmp(cg);
                const char *step_fn = fresh_tmp(cg);
                const char *fsz_p = fresh_tmp(cg);
                fsz = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_STEP_FN) "\n"
                               "  %s = load ptr, ptr %s, align 8\n"
                               "  %s = ptrtoint ptr %s to i64\n"
                               "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_FRAME_SIZE) "\n"
                               "  %s = load i64, ptr %s, align 8\n",
                               step_p, cv, step_fn, step_p, tg_val, step_fn, fsz_p, cv, fsz, fsz_p);
            }
        }

        if (abytes <= 32u) {
            const char *sqe_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevWorker, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_SQE) "\n", sqe_p, w_ptr);
            const char *sqe_args_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_ARGS) "\n",
                           sqe_args_p, sqe_p);
            emit_memset_zero(cg, sqe_args_p, 32u);

            size_t field_idx = 0u;
            if (indirect_ext_fn != NULL) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, sqe_args_p, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", indirect_ext_fn, fp);
            }
            if (uses_sret) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, sqe_args_p, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr null, ptr %s, align 1\n", fp);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = emit_mir_operand(cg, &in->as.spawn.args[i]);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, sqe_args_p, field_idx++);
                emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            const char *op_p = fresh_tmp(cg);
            const char *fl_p = fresh_tmp(cg);
            const char *sl_p = fresh_tmp(cg);
            const char *kd_p = fresh_tmp(cg);
            const char *tg_p = fresh_tmp(cg);
            const char *ud_p = fresh_tmp(cg);
            const char *ax_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_OPCODE) "\n", op_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 1, ptr %s, align 8\n", op_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_FLAGS) "\n", fl_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 16, ptr %s, align 2\n", fl_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_SLOT) "\n", sl_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 4\n", sl_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_KIND) "\n", kd_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", kd_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_TARGET) "\n", tg_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", tg_val, tg_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_USER_DATA) "\n", ud_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i64 0, ptr %s, align 8\n", ud_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n", ax_p, sqe_p);
            if (fsz != NULL) {
                cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", fsz, ax_p);
            } else {
                cev_buf_printf(&cg->body_buf, "  store i64 2048, ptr %s, align 8\n", ax_p);
            }
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_sq_submit_new(ptr %s, ptr %s)\n", w_ptr, sqe_p);
        } else {
            const char *total = fresh_tmp(cg);
            if (fsz != NULL) {
                cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %llu\n",
                               total, fsz, (unsigned long long)abytes);
            } else {
                cev_buf_printf(&cg->body_buf, "  %s = add i64 2048, %llu\n",
                               total, (unsigned long long)abytes);
            }
            const char *child = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = call preserve_nonecc ptr @cev_frame_alloc(ptr %s, i64 %s)\n",
                           child, w_ptr, total);
            const char *fn_ptr = fresh_tmp(cg);
            const char *fn_p = fresh_tmp(cg);
            const char *par_p = fresh_tmp(cg);
            const char *fl_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = inttoptr i64 %s to ptr\n", fn_ptr, tg_val);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_STEP_FN) "\n", fn_p, child);
            cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 8\n", fn_ptr, fn_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_PARENT) "\n", par_p, child);
            cev_buf_printf(&cg->body_buf, "  store ptr null, ptr %s, align 8\n", par_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_FLAGS) "\n", fl_p, child);
            cev_buf_printf(&cg->body_buf, "  store i8 2, ptr %s, align 1\n", fl_p);

            const char *pack_dst = fresh_tmp(cg);
            if (fsz != NULL) {
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 %s\n",
                               pack_dst, child, fsz);
            } else {
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 2048\n",
                               pack_dst, child);
            }
            emit_memset_zero(cg, pack_dst, abytes);

            size_t field_idx = 0u;
            if (indirect_ext_fn != NULL) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, pack_dst, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", indirect_ext_fn, fp);
            }
            if (uses_sret) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, pack_dst, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr null, ptr %s, align 1\n", fp);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = emit_mir_operand(cg, &in->as.spawn.args[i]);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, pack_dst, field_idx++);
                emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            const char *args_slot = fresh_tmp(cg);
            const char *pack_i = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 64\n", args_slot, child);
            cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", pack_i, pack_dst);
            cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", pack_i, args_slot);
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_spawn_frame(ptr %s, ptr %s)\n", w_ptr, child);
        }
        break;
    }
    case MIR_INST_BUILTIN: {
        switch (in->as.builtin.kind) {
        case MIR_BUILTIN_PRINT:
            emit_mir_print(cg, in->as.builtin.args, in->as.builtin.arg_count, false);
            break;
        case MIR_BUILTIN_PRINTLN:
            emit_mir_print(cg, in->as.builtin.args, in->as.builtin.arg_count, true);
            break;
        case MIR_BUILTIN_MODE_REQUIRE: {
            if (!cg->safety_checks) break;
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
                           "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_IS_DEDICATED) "\n", ded_p);
            cev_buf_printf(&cg->body_buf, "  %s = load i32, ptr %s, align 4\n", ded_v, ded_p);
            cev_buf_printf(&cg->body_buf, "  %s = icmp ne i32 %s, 0\n", is_ded, ded_v);
            emit_cond_br(cg, is_ded, ok_bb, trap_bb);
            emit_label(cg, trap_bb);
            emit_trap_bb(cg, "@.trap.mode_offload");
            emit_label(cg, ok_bb);
            break;
        }
        case MIR_BUILTIN_SIZEOF: {
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = ptrtoint ptr getelementptr (%s, ptr null, i32 1) to i64\n",
                           r, ll_type(cg, in->as.builtin.target_type));
            emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_READ_CYCLE_COUNTER: {
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = call i64 @llvm.readcyclecounter()\n", r);
            emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_ATOMIC_LOAD: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *lty = ll_type(cg, elem_ty);
            uint64_t al = cev_ll_type_layout(elem_ty).align;
            const char *p = emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = load atomic %s, ptr %s acquire, align %" PRIu64 "\n",
                           r, lty, p, al);
            emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_ATOMIC_STORE: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const char *lty = ll_type(cg, elem_ty);
            uint64_t al = cev_ll_type_layout(elem_ty).align;
            const char *p = emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *v = emit_mir_operand(cg, &in->as.builtin.args[1]);
            cev_buf_printf(&cg->body_buf,
                           "  store atomic %s %s, ptr %s release, align %" PRIu64 "\n",
                           lty, v, p, al);
            break;
        }
        case MIR_BUILTIN_ATOMIC_FETCH_ADD:
        case MIR_BUILTIN_ATOMIC_FETCH_SUB: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *lty = ll_type(cg, elem_ty);
            uint64_t al = cev_ll_type_layout(elem_ty).align;
            const char *op = (in->as.builtin.kind == MIR_BUILTIN_ATOMIC_FETCH_ADD) ? "add" : "sub";
            const char *p = emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *v = emit_mir_operand(cg, &in->as.builtin.args[1]);
            const char *r = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = atomicrmw %s ptr %s, %s %s acq_rel, align %" PRIu64 "\n",
                           r, op, p, lty, v, al);
            emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            break;
        }
        case MIR_BUILTIN_ATOMIC_SWAP: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *p = emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *v = emit_mir_operand(cg, &in->as.builtin.args[1]);
            if (elem_ty->kind == STY_PTR) {
                const char *vi = fresh_tmp(cg);
                const char *ri = fresh_tmp(cg);
                const char *r = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", vi, v);
                cev_buf_printf(&cg->body_buf,
                               "  %s = atomicrmw xchg ptr %s, i64 %s acq_rel, align 8\n",
                               ri, p, vi);
                cev_buf_printf(&cg->body_buf, "  %s = inttoptr i64 %s to ptr\n", r, ri);
                emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            } else {
                const char *lty = ll_type(cg, elem_ty);
                uint64_t al = cev_ll_type_layout(elem_ty).align;
                const char *r = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = atomicrmw xchg ptr %s, %s %s acq_rel, align %" PRIu64 "\n",
                               r, p, lty, v, al);
                emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, r);
            }
            break;
        }
        case MIR_BUILTIN_ATOMIC_CAS: {
            const SemaType *elem_ty = in->as.builtin.target_type;
            const SemaType *dst_ty = cg->mir_fn->locals[in->as.builtin.dst].type;
            const char *p = emit_mir_operand(cg, &in->as.builtin.args[0]);
            const char *ev = emit_mir_operand(cg, &in->as.builtin.args[1]);
            const char *dv = emit_mir_operand(cg, &in->as.builtin.args[2]);
            const char *res = fresh_tmp(cg);
            const char *ok1 = fresh_tmp(cg);
            const char *ok8 = fresh_tmp(cg);
            if (elem_ty->kind == STY_PTR) {
                const char *ei = fresh_tmp(cg);
                const char *di = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", ei, ev);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", di, dv);
                cev_buf_printf(&cg->body_buf,
                               "  %s = cmpxchg ptr %s, i64 %s, i64 %s acq_rel acquire, align 8\n",
                               res, p, ei, di);
                cev_buf_printf(&cg->body_buf,
                               "  %s = extractvalue { i64, i1 } %s, 1\n", ok1, res);
            } else {
                const char *lty = ll_type(cg, elem_ty);
                uint64_t al = cev_ll_type_layout(elem_ty).align;
                cev_buf_printf(&cg->body_buf,
                               "  %s = cmpxchg ptr %s, %s %s, %s %s acq_rel acquire, align %" PRIu64 "\n",
                               res, p, lty, ev, lty, dv, al);
                cev_buf_printf(&cg->body_buf,
                               "  %s = extractvalue { %s, i1 } %s, 1\n", ok1, lty, res);
            }
            cev_buf_printf(&cg->body_buf, "  %s = zext i1 %s to i8\n", ok8, ok1);
            emit_store_val(cg, slot_ptr(cg, in->as.builtin.dst), dst_ty, ok8);
            break;
        }

        }
        break;
    }
    }
}

static void emit_call_suspend(LlCg *cg, MirBlockId from_bb, const MirTerm *term) {
    uint32_t cut_id = term->as.call_suspend.cut_id;
    size_t nip = (size_t)cut_id + 1u;
    record_resume_ip(cg, nip);

    MirSuspendKind sk = term->as.call_suspend.susp_kind;
    const SemaType *ft = term->as.call_suspend.fn_type;
    const SemaType *ret_ty = ft->as.fn.ret_type;
    bool has_ret = (ret_ty != NULL && ret_ty->kind != STY_VOID);
    bool is_extern = term->as.call_suspend.is_extern;
    bool is_direct = term->as.call_suspend.is_direct;
    uint32_t argc = term->as.call_suspend.arg_count;
    MirLocalId dst = term->as.call_suspend.dst;
    const char *next_lbl = emit_edge_target(cg, from_bb, term->as.call_suspend.resume_bb);

    if (sk == MIR_SUSP_OFFLOAD_THUNK) {
        /* Path C2: offloaded extern or Track 1 call via dedicated blocking-pool thunk. */
        bool uses_sret = has_ret && ret_type_uses_sret(ret_ty);
        size_t res_slot = uses_sret ? alloc_frame_fixed_slot(cg, ret_ty) : 0u;

        const char *fn_ref = NULL;
        if (is_direct) {
            const CevFnDecl *decl = term->as.call_suspend.callee.as.fn_decl;
            CevBuf fb;
            cev_buf_init(&fb, cg->arena);
            if (is_extern) {
                cev_buf_putc(&fb, '@');
                cev_buf_put_str(&fb, decl->name);
            } else {
                cev_buf_puts(&fb, "@cev_fn_");
                cev_buf_put_str(&fb, fn_sym(decl));
            }
            fn_ref = arena_dup_buf(cg, &fb);
        }

        const char *ded_p = fresh_tmp(cg);
        const char *ded_v = fresh_tmp(cg);
        const char *is_ded = fresh_tmp(cg);
        const char *ded_lbl = fresh_lbl(cg, "blk_inline");
        const char *off_lbl = fresh_lbl(cg, "blk_offload");
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_IS_DEDICATED) "\n", ded_p);
        cev_buf_printf(&cg->body_buf, "  %s = load i32, ptr %s, align 4\n", ded_v, ded_p);
        cev_buf_printf(&cg->body_buf, "  %s = icmp ne i32 %s, 0\n", is_ded, ded_v);
        emit_cond_br(cg, is_ded, ded_lbl, off_lbl);

        /* Fast inline execution when already on a dedicated blocking thread. */
        emit_label(cg, ded_lbl);
        {
            const char *cal_use = is_direct ? fn_ref : emit_mir_operand(cg, &term->as.call_suspend.callee);
            const char **dargs = NULL;
            if (argc > 0u) {
                dargs = cev_arena_alloc(cg->arena, (size_t)argc * sizeof(const char *), sizeof(void *));
                if (dargs == NULL) { cg->diags->oom = true; return; }
                for (uint32_t i = 0u; i < argc; i++) {
                    dargs[i] = emit_mir_operand(cg, &term->as.call_suspend.args[i]);
                }
            }
            const char *rty = ll_type(cg, ret_ty);
            const char *dv = NULL;
            if (is_extern) {
                if (!has_ret) cev_buf_printf(&cg->body_buf, "  call void %s(", cal_use);
                else {
                    dv = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call %s %s(", dv, rty, cal_use);
                }
                for (uint32_t i = 0u; i < argc; i++) {
                    if (i > 0u) cev_buf_puts(&cg->body_buf, ", ");
                    cev_buf_printf(&cg->body_buf, "%s %s",
                                   ll_type(cg, ft->as.fn.param_types[i]), dargs[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            } else {
                if (!has_ret) {
                    cev_buf_printf(&cg->body_buf, "  call preserve_nonecc void %s(ptr %%w", cal_use);
                } else {
                    dv = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf, "  %s = call preserve_nonecc %s %s(ptr %%w",
                                   dv, rty, cal_use);
                }
                for (uint32_t i = 0u; i < argc; i++) {
                    cev_buf_printf(&cg->body_buf, ", %s %s",
                                   ll_type(cg, ft->as.fn.param_types[i]), dargs[i]);
                }
                cev_buf_puts(&cg->body_buf, ")\n");
            }
            if (has_ret && dst != MIR_LOCAL_NONE) {
                emit_store_val(cg, slot_ptr(cg, dst), ret_ty, dv);
            }
            emit_br(cg, next_lbl);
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
            for (uint32_t i = 0u; i < argc; i++) {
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
                const char *cv = emit_mir_operand(cg, &term->as.call_suspend.callee);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, blk_args_ll, ap_ptr, fi++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 8\n", cv, fp);
            }
            if (uses_sret) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, blk_args_ll, ap_ptr, fi++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 8\n",
                               slot_ptr(cg, res_slot), fp);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = emit_mir_operand(cg, &term->as.call_suspend.args[i]);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, blk_args_ll, ap_ptr, fi++);
                emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            char tname[64];
            (void)emit_offload_thunk(cg, ft, fn_ref, is_direct, is_extern, blk_args_ll, uses_sret,
                                     tname, sizeof(tname));

            emit_cut_spills(cg, cut_id);
            const char *ip_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n", ip_p);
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
            emit_cut_reloads(cg, cut_id);
            if (has_ret && dst != MIR_LOCAL_NONE) {
                if (uses_sret) {
                    const char *rv = emit_load_val(cg, slot_ptr(cg, res_slot), ret_ty);
                    emit_store_val(cg, slot_ptr(cg, dst), ret_ty, rv);
                } else {
                    const char *in_tag = fresh_tmp(cg);
                    const char *in_p = fresh_tmp(cg);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n",
                                   in_tag);
                    cev_buf_printf(&cg->body_buf,
                                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                                   in_p);
                    emit_unpack_cqe_to_ptr(cg, slot_ptr(cg, dst), ret_ty, in_tag, in_p);
                }
            }
            emit_br(cg, next_lbl);
        }
        return;
    }

    /* Path B & C1: Track 2 Heap Frame call via w->scratch_sqe (fast-path or @offload SQE). */
    bool uses_sret = false;
    uint64_t abytes = fn_args_layout_size(ft, &uses_sret);
    const char *args_ll = build_args_ll_type(cg, ft);
    size_t ret_slot = uses_sret ? alloc_frame_fixed_slot(cg, ret_ty) : 0u;

    const char *sqe_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_SQE) "\n", sqe_p);
    const char *sqe_args_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_ARGS) "\n", sqe_args_p, sqe_p);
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
    for (uint32_t i = 0u; i < argc; i++) {
        const char *av = emit_mir_operand(cg, &term->as.call_suspend.args[i]);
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
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_OPCODE) "\n", op_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 1, ptr %s, align 8\n", op_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_FLAGS) "\n", fl_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", fl_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_SLOT) "\n", sl_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 4\n", sl_p);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_KIND) "\n", kd_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", kd_p);

    const char *tg_val = fresh_tmp(cg);
    const char *indirect_fsz = NULL;
    if (is_direct) {
        const CevFnDecl *decl = term->as.call_suspend.callee.as.fn_decl;
        CevStr fs = fn_sym(decl);
        cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                       tg_val, (int)fs.len, fs.ptr);
    } else {
        const char *cv = emit_mir_operand(cg, &term->as.call_suspend.callee);
        const char *step_p = fresh_tmp(cg);
        const char *step_fn = fresh_tmp(cg);
        const char *fsz_p = fresh_tmp(cg);
        indirect_fsz = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_STEP_FN) "\n"
                       "  %s = load ptr, ptr %s, align 8\n"
                       "  %s = ptrtoint ptr %s to i64\n"
                       "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_FRAME_SIZE) "\n"
                       "  %s = load i64, ptr %s, align 8\n",
                       step_p, cv, step_fn, step_p, tg_val, step_fn, fsz_p, cv, indirect_fsz, fsz_p);
    }
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_TARGET) "\n", tg_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", tg_val, tg_p);

    const char *ud_val = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %%frame to i64\n", ud_val);
    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_USER_DATA) "\n", ud_p, sqe_p);
    cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", ud_val, ud_p);

    cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n", ax_p, sqe_p);
    if (is_direct) {
        const CevFnDecl *decl = term->as.call_suspend.callee.as.fn_decl;
        CevStr fs = fn_sym(decl);
        const char *fsz = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                       fsz, (int)fs.len, fs.ptr);
        cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", fsz, ax_p);
    } else {
        cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", indirect_fsz, ax_p);
    }

    emit_cut_spills(cg, cut_id);
    const char *ip_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n", ip_p);
    cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    if (sk == MIR_SUSP_OFFLOAD_FRAME) {
        const char *ded_p = fresh_tmp(cg);
        const char *ded_v = fresh_tmp(cg);
        const char *is_ded = fresh_tmp(cg);
        const char *ded_lbl = fresh_lbl(cg, "off_inline");
        const char *pool_lbl = fresh_lbl(cg, "off_pool");
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_IS_DEDICATED) "\n", ded_p);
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
    emit_cut_reloads(cg, cut_id);
    if (has_ret && dst != MIR_LOCAL_NONE) {
        if (uses_sret) {
            const char *rv = emit_load_val(cg, slot_ptr(cg, ret_slot), ret_ty);
            emit_store_val(cg, slot_ptr(cg, dst), ret_ty, rv);
        } else {
            const char *in_tag = fresh_tmp(cg);
            const char *in_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n",
                           in_tag);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                           in_p);
            emit_unpack_cqe_to_ptr(cg, slot_ptr(cg, dst), ret_ty, in_tag, in_p);
        }
    }
    emit_br(cg, next_lbl);
}

static void emit_await_group(LlCg *cg, MirBlockId bb_id, const MirTerm *term) {
    uint32_t cut_id = term->as.await_group.cut_id;
    bool is_any = term->as.await_group.is_any;
    bool is_destruct = term->as.await_group.is_destruct;
    MirLocalId dst = term->as.await_group.dst;
    MirLocalId *destruct_dsts = term->as.await_group.destruct_dsts;
    MirLocalId rbuf = term->as.await_group.results_buf_local;
    const MirAwaitBranch *branches = term->as.await_group.branches;
    uint32_t n = term->as.await_group.branch_count;

    size_t nip = (size_t)cut_id + 1u;
    record_resume_ip(cg, nip);
    const char *next_lbl = emit_edge_target(cg, bb_id, term->as.await_group.resume_bb);

    const SemaType *any_ret_ty = is_any ? branches[0].fn_type->as.fn.ret_type : NULL;
    uint64_t any_rsz = (is_any && any_ret_ty != NULL && any_ret_ty->kind != STY_VOID)
                           ? cev_ll_type_layout(any_ret_ty).size
                           : 0u;
    bool any_sret = ret_type_uses_sret(any_ret_ty);
    uint64_t any_sret_stride = any_sret ? ((any_rsz + 7u) & ~7ull) : 0u;

    /* Allocate the reentrant any-frame (starts owned with mbox_head = SENTINEL). */
    const char *af = fresh_tmp(cg);
    if (!is_any) {
        const char *rptr = (rbuf != MIR_LOCAL_NONE) ? slot_ptr(cg, rbuf) : "null";
        cev_buf_printf(&cg->body_buf,
                       "  %s = call preserve_nonecc ptr @cev_await_all_alloc(ptr %%w, ptr %%frame, i64 %u, ptr %s)\n",
                       af, n, rptr);
    } else {
        const char *csret = (any_sret && dst != MIR_LOCAL_NONE) ? slot_ptr(cg, dst) : "null";
        cev_buf_printf(&cg->body_buf,
                       "  %s = call preserve_nonecc ptr @cev_await_any_alloc(ptr %%w, ptr %%frame, i64 %u, ptr %s, i64 %llu, i64 %llu)\n",
                       af, n, csret, (unsigned long long)any_rsz, (unsigned long long)any_sret_stride);
    }

    const char *af_i = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", af_i, af);

    /* Submit every branch as a child task with parent = af, parent_slot = bi. */
    for (uint32_t bi = 0u; bi < n; bi++) {
        const MirAwaitBranch *br = &branches[bi];
        const SemaType *ft = br->fn_type;
        bool is_direct = br->is_direct;
        bool is_ext_await = (ft->as.fn.is_extern && !ft->as.fn.is_sync);
        uint32_t argc = br->arg_count;
        bool uses_sret = false;
        uint64_t abytes = 0u;
        const char *args_ll = NULL;
        const char *indirect_ext_fn = NULL;

        const char *tg_val = fresh_tmp(cg);
        const char *fsz = NULL;
        if (is_ext_await) {
            char step_sym[64];
            const CevFnDecl *decl = is_direct ? br->callee.as.fn_decl : NULL;
            if (!is_direct) {
                indirect_ext_fn = emit_mir_operand(cg, &br->callee);
            }
            emit_extern_await_step_wrapper(cg, ft, decl, step_sym, sizeof(step_sym),
                                           &args_ll, &abytes, &uses_sret);
            cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", tg_val, step_sym);
            fsz = "96";
        } else {
            abytes = fn_args_layout_size(ft, &uses_sret);
            args_ll = build_args_ll_type(cg, ft);
            if (is_direct) {
                const CevFnDecl *decl = br->callee.as.fn_decl;
                CevStr fs = fn_sym(decl);
                cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr @cev_fn_%.*s_step to i64\n",
                               tg_val, (int)fs.len, fs.ptr);
                fsz = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64\n",
                               fsz, (int)fs.len, fs.ptr);
            } else {
                const char *cv = emit_mir_operand(cg, &br->callee);
                const char *step_p = fresh_tmp(cg);
                const char *step_fn = fresh_tmp(cg);
                const char *fsz_p = fresh_tmp(cg);
                fsz = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_STEP_FN) "\n"
                               "  %s = load ptr, ptr %s, align 8\n"
                               "  %s = ptrtoint ptr %s to i64\n"
                               "  %s = getelementptr inbounds %%CevAsyncFnDesc, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_ASYNC_FN_DESC_IDX_FRAME_SIZE) "\n"
                               "  %s = load i64, ptr %s, align 8\n",
                               step_p, cv, step_fn, step_p, tg_val, step_fn, fsz_p, cv, fsz, fsz_p);
            }
        }

        const char *sret_ptr = "null";
        if (uses_sret) {
            if (is_any) {
                uint64_t off = 144u + (uint64_t)bi * any_sret_stride;
                const char *sp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 %llu\n",
                               sp, af, (unsigned long long)off);
                sret_ptr = sp;
            } else if (is_destruct) {
                sret_ptr = slot_ptr(cg, destruct_dsts[bi]);
            } else if (dst != MIR_LOCAL_NONE) {
                const char *arr_ll = ll_type(cg, cg->mir_fn->locals[dst].type);
                const char *ep = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %u\n",
                               ep, arr_ll, slot_ptr(cg, dst), bi);
                sret_ptr = ep;
            }
        }

        if (abytes <= 32u) {
            const char *sqe_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_SQE) "\n", sqe_p);
            const char *sqe_args_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_ARGS) "\n",
                           sqe_args_p, sqe_p);
            emit_memset_zero(cg, sqe_args_p, 32u);

            size_t field_idx = 0u;
            if (indirect_ext_fn != NULL) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, sqe_args_p, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", indirect_ext_fn, fp);
            }
            if (uses_sret) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, sqe_args_p, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", sret_ptr, fp);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = emit_mir_operand(cg, &br->args[i]);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, sqe_args_p, field_idx++);
                emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            const char *op_p = fresh_tmp(cg);
            const char *fl_p = fresh_tmp(cg);
            const char *sl_p = fresh_tmp(cg);
            const char *kd_p = fresh_tmp(cg);
            const char *tg_p = fresh_tmp(cg);
            const char *ud_p = fresh_tmp(cg);
            const char *ax_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_OPCODE) "\n", op_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 1, ptr %s, align 8\n", op_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_FLAGS) "\n", fl_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", fl_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_SLOT) "\n", sl_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 %u, ptr %s, align 4\n", bi, sl_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_KIND) "\n", kd_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i16 0, ptr %s, align 2\n", kd_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_TARGET) "\n", tg_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", tg_val, tg_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_USER_DATA) "\n", ud_p, sqe_p);
            cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", af_i, ud_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevSqe, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n", ax_p, sqe_p);
            if (fsz != NULL) {
                cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", fsz, ax_p);
            } else {
                cev_buf_printf(&cg->body_buf, "  store i64 2048, ptr %s, align 8\n", ax_p);
            }
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_sq_submit_new(ptr %%w, ptr %s)\n", sqe_p);
        } else {
            const char *total = fresh_tmp(cg);
            if (fsz != NULL) {
                cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %llu\n",
                               total, fsz, (unsigned long long)abytes);
            } else {
                cev_buf_printf(&cg->body_buf, "  %s = add i64 2048, %llu\n",
                               total, (unsigned long long)abytes);
            }
            const char *child = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = call preserve_nonecc ptr @cev_frame_alloc(ptr %%w, i64 %s)\n",
                           child, total);
            const char *fn_ptr = fresh_tmp(cg);
            const char *fn_p = fresh_tmp(cg);
            const char *par_p = fresh_tmp(cg);
            const char *fl_p = fresh_tmp(cg);
            const char *ps_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = inttoptr i64 %s to ptr\n", fn_ptr, tg_val);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_STEP_FN) "\n", fn_p, child);
            cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 8\n", fn_ptr, fn_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_PARENT) "\n", par_p, child);
            cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 8\n", af, par_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_FLAGS) "\n", fl_p, child);
            cev_buf_printf(&cg->body_buf, "  store i8 0, ptr %s, align 1\n", fl_p);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %%CevFrameHdr, ptr %s, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_PARENT_SLOT) "\n", ps_p, child);
            cev_buf_printf(&cg->body_buf, "  store i16 %u, ptr %s, align 2\n", bi, ps_p);

            const char *pack_dst = fresh_tmp(cg);
            if (fsz != NULL) {
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 %s\n",
                               pack_dst, child, fsz);
            } else {
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 2048\n",
                               pack_dst, child);
            }
            emit_memset_zero(cg, pack_dst, abytes);

            size_t field_idx = 0u;
            if (indirect_ext_fn != NULL) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, pack_dst, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", indirect_ext_fn, fp);
            }
            if (uses_sret) {
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, pack_dst, field_idx++);
                cev_buf_printf(&cg->body_buf, "  store ptr %s, ptr %s, align 1\n", sret_ptr, fp);
            }
            for (uint32_t i = 0u; i < argc; i++) {
                const char *av = emit_mir_operand(cg, &br->args[i]);
                const char *fp = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                               fp, args_ll, pack_dst, field_idx++);
                emit_store_val(cg, fp, ft->as.fn.param_types[i], av);
            }

            const char *args_slot = fresh_tmp(cg);
            const char *pack_i = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf, "  %s = getelementptr inbounds i8, ptr %s, i64 64\n", args_slot, child);
            cev_buf_printf(&cg->body_buf, "  %s = ptrtoint ptr %s to i64\n", pack_i, pack_dst);
            cev_buf_printf(&cg->body_buf, "  store i64 %s, ptr %s, align 8\n", pack_i, args_slot);
            cev_buf_printf(&cg->body_buf,
                           "  call preserve_nonecc void @cev_spawn_frame(ptr %%w, ptr %s)\n", child);
        }
    }

    emit_cut_spills(cg, cut_id);
    const char *ip_p = fresh_tmp(cg);
    cev_buf_printf(&cg->body_buf,
                   "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n", ip_p);
    cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
    cev_buf_printf(&cg->body_buf,
                   "  musttail call preserve_nonecc void @cev_reentrant_enter(ptr %%w, ptr %s)\n"
                   "  ret void\n", af);

    char rlbl[32];
    snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
    emit_label(cg, rlbl);
    emit_cut_reloads(cg, cut_id);

    if (is_any) {
        if (dst != MIR_LOCAL_NONE && !any_sret && any_ret_ty != NULL && any_ret_ty->kind != STY_VOID) {
            const char *in_tag = fresh_tmp(cg);
            const char *in_p = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n",
                           in_tag);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n",
                           in_p);
            emit_unpack_cqe_to_ptr(cg, slot_ptr(cg, dst), any_ret_ty, in_tag, in_p);
        }
    } else {
        for (uint32_t bi = 0u; bi < n; bi++) {
            const SemaType *rt = branches[bi].fn_type->as.fn.ret_type;
            if (rt == NULL || rt->kind == STY_VOID) continue;
            if (ret_type_uses_sret(rt)) continue;
            const char *rtag = fresh_tmp(cg);
            const char *rp = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds i8, ptr %s, i64 %llu\n",
                           rtag, slot_ptr(cg, rbuf), (unsigned long long)bi * 32u);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds i8, ptr %s, i64 %llu\n",
                           rp, slot_ptr(cg, rbuf), (unsigned long long)bi * 32u + 8u);
            if (is_destruct) {
                emit_unpack_cqe_to_ptr(cg, slot_ptr(cg, destruct_dsts[bi]), rt, rtag, rp);
            } else if (dst != MIR_LOCAL_NONE) {
                const char *arr_ll = ll_type(cg, cg->mir_fn->locals[dst].type);
                const char *ep = fresh_tmp(cg);
                cev_buf_printf(&cg->body_buf,
                               "  %s = getelementptr inbounds %s, ptr %s, i64 0, i64 %u\n",
                               ep, arr_ll, slot_ptr(cg, dst), bi);
                emit_unpack_cqe_to_ptr(cg, ep, rt, rtag, rp);
            }
        }
    }
    emit_br(cg, next_lbl);
}

static void emit_mir_term(LlCg *cg, const MirBlock *bb) {
    if (cg->terminated) return;
    const MirTerm *term = &bb->term;
    switch (term->kind) {
    case MIR_TERM_NONE:
        emit_fn_return_val(cg, false, NULL);
        break;
    case MIR_TERM_BR: {
        const char *tgt = emit_edge_target(cg, bb->id, term->as.br.target);
        emit_br(cg, tgt);
        break;
    }
    case MIR_TERM_COND_BR: {
        const char *cv = emit_mir_operand(cg, &term->as.cond_br.cond);
        const char *c1 = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf, "  %s = icmp ne i8 %s, 0\n", c1, cv);
        const char *t_lbl = emit_edge_target(cg, bb->id, term->as.cond_br.true_bb);
        const char *f_lbl = emit_edge_target(cg, bb->id, term->as.cond_br.false_bb);
        emit_cond_br(cg, c1, t_lbl, f_lbl);
        break;
    }
    case MIR_TERM_SWITCH_INT: {
        const char *dv = emit_mir_operand(cg, &term->as.switch_int.discr);
        const SemaType *dt = term->as.switch_int.discr.type;
        const char *dty = ll_type(cg, dt);
        const char *def_lbl = emit_edge_target(cg, bb->id, term->as.switch_int.default_bb);
        uint32_t cc = term->as.switch_int.case_count;
        const char **case_lbls = NULL;
        if (cc > 0u) {
            case_lbls = cev_arena_alloc(cg->arena, (size_t)cc * sizeof(const char *), sizeof(void *));
            if (case_lbls == NULL) { cg->diags->oom = true; return; }
            for (uint32_t i = 0u; i < cc; i++) {
                case_lbls[i] = emit_edge_target(cg, bb->id, term->as.switch_int.cases[i].target_bb);
            }
        }
        cev_buf_printf(&cg->body_buf, "  switch %s %s, label %%%s [\n", dty, dv, def_lbl);
        for (uint32_t i = 0u; i < cc; i++) {
            const MirSwitchCase *sc = &term->as.switch_int.cases[i];
            if (sc->is_signed) {
                cev_buf_printf(&cg->body_buf, "    %s %lld, label %%%s\n",
                               dty, (long long)sc->s_val, case_lbls[i]);
            } else {
                cev_buf_printf(&cg->body_buf, "    %s %llu, label %%%s\n",
                               dty, (unsigned long long)sc->u_val, case_lbls[i]);
            }
        }
        cev_buf_puts(&cg->body_buf, "  ]\n");
        cg->terminated = true;
        break;
    }
    case MIR_TERM_RETURN: {
        if (!term->as.ret.has_val || cg->cur_ret_type == NULL || cg->cur_ret_type->kind == STY_VOID) {
            emit_fn_return_val(cg, false, NULL);
        } else {
            const char *rv = emit_mir_operand(cg, &term->as.ret.val);
            emit_fn_return_val(cg, true, rv);
        }
        break;
    }
    case MIR_TERM_TRAP:
        cev_buf_puts(&cg->body_buf, "  unreachable\n");
        cg->terminated = true;
        break;
    case MIR_TERM_YIELD: {
        uint32_t cut_id = term->as.yield_term.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        record_resume_ip(cg, nip);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n", ip_p);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        cev_buf_puts(&cg->body_buf,
                     "  musttail call preserve_nonecc void @cev_fast_yield(ptr %w, ptr %frame)\n"
                     "  ret void\n");
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        emit_br(cg, emit_edge_target(cg, bb->id, term->as.yield_term.resume_bb));
        break;
    }
    case MIR_TERM_SLEEP_MS: {
        uint32_t cut_id = term->as.sleep_ms.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        record_resume_ip(cg, nip);
        const char *ms_val = emit_mir_operand(cg, &term->as.sleep_ms.ms);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n", ip_p);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        const char *is_zero = fresh_tmp(cg);
        const char *z_lbl = fresh_lbl(cg, "sleep_zero");
        const char *a_lbl = fresh_lbl(cg, "sleep_arm");
        cev_buf_printf(&cg->body_buf, "  %s = icmp eq i64 %s, 0\n", is_zero, ms_val);
        cev_buf_printf(&cg->body_buf, "  br i1 %s, label %%%s, label %%%s\n", is_zero, z_lbl, a_lbl);
        emit_label(cg, z_lbl);
        cev_buf_puts(&cg->body_buf,
                     "  musttail call preserve_nonecc void @cev_fast_yield(ptr %w, ptr %frame)\n"
                     "  ret void\n");
        emit_label(cg, a_lbl);
        cev_buf_printf(&cg->body_buf,
                       "  call void @cev_os_timer_arm(ptr %%w, ptr %%frame, i64 %s)\n"
                       "  musttail call preserve_nonecc void @cev_worker_next(ptr %%w, ptr null)\n"
                       "  ret void\n", ms_val);
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        emit_br(cg, emit_edge_target(cg, bb->id, term->as.sleep_ms.resume_bb));
        break;
    }
    case MIR_TERM_IO_SUBMIT: {
        uint32_t cut_id = term->as.io_submit.cut_id;
        size_t nip = (size_t)cut_id + 1u;
        record_resume_ip(cg, nip);
        const char *op_v = emit_mir_operand(cg, &term->as.io_submit.op);
        const char *h_v = emit_mir_operand(cg, &term->as.io_submit.handle);
        const char *buf_v = emit_mir_operand(cg, &term->as.io_submit.buf);
        const char *len_v = emit_mir_operand(cg, &term->as.io_submit.len);
        const char *off_v = emit_mir_operand(cg, &term->as.io_submit.offset);
        emit_cut_spills(cg, cut_id);
        const char *ip_p = fresh_tmp(cg);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n", ip_p);
        cev_buf_printf(&cg->body_buf, "  store i32 %zu, ptr %s, align 8\n", nip, ip_p);
        cev_buf_printf(&cg->body_buf,
                       "  call void @cev_os_io_submit(ptr %%w, ptr %%frame, i32 %s, i64 %s, ptr %s, i64 %s, i64 %s)\n"
                       "  musttail call preserve_nonecc void @cev_worker_next(ptr %%w, ptr null)\n"
                       "  ret void\n",
                       op_v, h_v, buf_v, len_v, off_v);
        char rlbl[32];
        snprintf(rlbl, sizeof(rlbl), "resume_%zu", nip);
        emit_label(cg, rlbl);
        emit_cut_reloads(cg, cut_id);
        if (term->as.io_submit.dst != MIR_LOCAL_NONE) {
            const char *in_p = fresh_tmp(cg);
            const char *res_v = fresh_tmp(cg);
            cev_buf_printf(&cg->body_buf,
                           "  %s = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) ", i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
                           "  %s = load i64, ptr %s, align 8\n"
                           "  store i64 %s, ptr %s, align 8\n",
                           in_p, res_v, in_p, res_v, slot_ptr(cg, term->as.io_submit.dst));
        }
        emit_br(cg, emit_edge_target(cg, bb->id, term->as.io_submit.resume_bb));
        break;
    }
    case MIR_TERM_CALL_SUSPEND:
        emit_call_suspend(cg, bb->id, term);
        break;
    case MIR_TERM_AWAIT_GROUP:
        emit_await_group(cg, bb->id, term);
        break;
    }
}

static void emit_mir_blocks(LlCg *cg) {
    for (uint32_t i = 0u; i < cg->mir_fn->block_count; i++) {
        const MirBlock *bb = &cg->mir_fn->blocks[i];
        emit_label(cg, mir_bb_lbl(cg, bb->id));
        for (uint32_t j = 0u; j < bb->inst_count; j++) {
            emit_mir_inst(cg, &bb->insts[j]);
            if (cg->diags->oom) return;
        }
        emit_mir_term(cg, bb);
        if (cg->diags->oom) return;
    }
}

static void emit_runtime_preamble(LlCg *cg) {
    cev_buf_printf(&cg->types_buf,
        "; Generated by cevc %s (rt-abi %u, default LLVM IR backend)\n\n"
        "%%cev_str = type { ptr, i64 }\n",
        CEV_VERSION_STR, (unsigned)CEV_RT_ABI_VERSION);
    if (cg->runtime_mode != CEV_RT_NONE) {
        cev_buf_puts(&cg->types_buf, CEV_RT_LLVM_TYPES_IR);
    }
    cev_buf_putc(&cg->types_buf, '\n');

    if (cg->runtime_mode == CEV_RT_NONE) {
        cev_buf_puts(&cg->globals_buf,
            "declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly, ptr noalias readonly, i64, i1 immarg)\n"
            "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)\n"
            "declare void @llvm.trap()\n"
            "declare i64 @llvm.readcyclecounter()\n"
        );
    } else {
        cev_buf_puts(&cg->globals_buf,
            "@.trap.ovf = private unnamed_addr constant [17 x i8] c\"integer overflow\\00\", align 1\n"
            "@.trap.div = private unnamed_addr constant [24 x i8] c\"integer divide overflow\\00\", align 1\n"
            "@.trap.mod = private unnamed_addr constant [24 x i8] c\"integer modulo overflow\\00\", align 1\n"
            "@.trap.mode_offload = private unnamed_addr constant [34 x i8] c\"function requires '@offload' mode\\00\", align 1\n"
            "@.trap.oob = private unnamed_addr constant [20 x i8] c\"index out of bounds\\00\", align 1\n\n"
            "declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly, ptr noalias readonly, i64, i1 immarg)\n"
            "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)\n"
            "declare i64 @llvm.readcyclecounter()\n"
            "declare i32 @cev_rt_init(ptr, ptr)\n"
            "declare i32 @cev_rt_submit(ptr, ptr)\n"
            "declare i32 @cev_rt_run(ptr, ptr)\n"
            "declare i32 @cev_rt_emergency_exit_code(ptr)\n"
            "declare void @cev_rt_emergency_exit_now(i32)\n"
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
            "declare ptr @cev_os_current_worker()\n"
            "declare void @cev_os_timer_arm(ptr, ptr, i64)\n"
            "declare void @cev_os_io_submit(ptr, ptr, i32, i64, ptr, i64, i64)\n"
            "declare preserve_nonecc void @cev_fast_call_sqe(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_fast_ret_cqe(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_fast_yield(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_worker_next(ptr, ptr)\n"
            "declare preserve_nonecc ptr @cev_frame_alloc(ptr, i64)\n"
            "declare preserve_nonecc void @cev_spawn_frame(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_sq_submit_new(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_reentrant_enter(ptr, ptr)\n"
            "declare preserve_nonecc ptr @cev_await_all_alloc(ptr, ptr, i64, ptr)\n"
            "declare preserve_nonecc ptr @cev_await_any_alloc(ptr, ptr, i64, ptr, i64, i64)\n"
        );
    }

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
        CevStr sn = struct_sym(sd);
        cev_buf_printf(&cg->types_buf, "%%cev_s_%.*s = type { ",
                       (int)sn.len, sn.ptr);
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
        CevStr en = enum_sym(ed);
        cev_buf_printf(&cg->types_buf, "%%cev_e_%.*s = type { ",
                       (int)en.len, en.ptr);
        emit_ll_type_to(&cg->types_buf, ed->resolved_tag_type);
        cev_buf_printf(&cg->types_buf, ", [%llu x i%llu] }\n",
                       (unsigned long long)count, (unsigned long long)(unit * 8u));
    }
    cev_buf_putc(&cg->types_buf, '\n');
}

static void emit_extern_decls(LlCg *cg, const CevProgram *prog) {
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (!fn->is_extern || fn->body != NULL || !fn->is_reachable) continue;
        bool already_emitted = false;
        for (size_t k = 0u; k < prog->fn_count; k++) {
            const CevFnDecl *prev = prog->fns[k];
            if (!prev->is_reachable) continue;
            if (prev->is_extern && prev->body != NULL && cev_str_eq(prev->name, fn->name)) {
                already_emitted = true;
                break;
            }
            if (k < i && prev->is_extern && prev->body == NULL && cev_str_eq(prev->name, fn->name)) {
                already_emitted = true;
                break;
            }
        }
        if (already_emitted) continue;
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
    if ((fn->is_extern && fn->body == NULL) || !fn->is_reachable) {
        return;
    }

    MirFn mir_fn;
    if (!cev_mir_lower_fn(fn, cg->arena, cg->diags, &mir_fn)) {
        return;
    }

    cg->cur_fn = fn;
    cg->mir_fn = &mir_fn;
    cg->cur_ret_type = fn->resolved_ret_type;
    cg->is_frame_fn = mir_fn.is_frame_fn;
    cg->in_extern_ccc_fn = mir_fn.is_extern_ccc;
    cg->ret_uses_sret = false;
    cg->sret_slot = 0u;
    memset(&cg->frame_plan, 0, sizeof(cg->frame_plan));
    cg->has_shadow_pool = false;
    cg->frame_fields = NULL;
    cg->frame_field_count = 0u;
    cg->frame_field_cap = 0u;
    cg->slots = NULL;
    cg->slot_count = 0u;
    cg->slot_cap = 0u;
    cg->resume_ips = NULL;
    cg->resume_count = 0u;
    cg->resume_cap = 0u;
    cg->terminated = false;
    cg->tmp_id = 0u;
    cg->lbl_id = 0u;

    cev_buf_init(&cg->prolog_buf, cg->arena);
    cev_buf_init(&cg->body_buf, cg->arena);
    cev_buf_init(&cg->edge_buf, cg->arena);

    if (cg->is_frame_fn) {
        if (!cev_frame_plan_build_mir(&mir_fn, NULL, cg->arena, cg->diags, &cg->frame_plan)) {
            return;
        }
        cg->has_shadow_pool = (cg->frame_plan.pool_i64_count > 0u);
    }

    /* Pre-allocate slots for all MIR locals [0..mir_fn.local_count-1]. */
    for (uint32_t i = 0u; i < mir_fn.local_count; i++) {
        alloc_local_slot(cg, i, mir_fn.locals[i].type);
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
        emit_br(cg, mir_bb_lbl(cg, 0u));
        emit_mir_blocks(cg);

        CevStr p = cev_buf_finish(&cg->prolog_buf);
        CevStr b = cev_buf_finish(&cg->body_buf);
        CevStr e = cev_buf_finish(&cg->edge_buf);
        cev_buf_put_str(&cg->fns_buf, p);
        cev_buf_put_str(&cg->fns_buf, b);
        cev_buf_put_str(&cg->fns_buf, e);
        cev_buf_puts(&cg->fns_buf, "}\n\n");
        return;
    }

    if (!cg->is_frame_fn) {
        /* Track 1: direct register / scratch-stack preserve_nonecc function. */
        CevStr fs = fn_sym(fn);
        cev_buf_printf(&cg->fns_buf, "define %spreserve_nonecc %s @cev_fn_%.*s(ptr %%w",
                       fn->is_pub ? "" : "internal ",
                       ll_type(cg, fn->resolved_ret_type),
                       (int)fs.len, fs.ptr);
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
        emit_br(cg, mir_bb_lbl(cg, 0u));
        emit_mir_blocks(cg);

        CevStr p = cev_buf_finish(&cg->prolog_buf);
        CevStr b = cev_buf_finish(&cg->body_buf);
        CevStr e = cev_buf_finish(&cg->edge_buf);
        cev_buf_put_str(&cg->fns_buf, p);
        cev_buf_put_str(&cg->fns_buf, b);
        cev_buf_put_str(&cg->fns_buf, e);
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
        SemaType ptr_ty;
        memset(&ptr_ty, 0, sizeof(ptr_ty));
        ptr_ty.kind = STY_PTR;
        cg->sret_slot = alloc_frame_fixed_slot(cg, &ptr_ty);
    }

    emit_label(cg, "state_0");
    if (uses_sret || fn->param_count > 0u) {
        const char *args_p = fresh_tmp(cg);
        CevStr fs = fn_sym(fn);
        cev_buf_printf(&cg->body_buf,
                       "  %s = getelementptr inbounds %%Frame_%.*s, ptr %%frame, i32 0, i32 1\n",
                       args_p, (int)fs.len, fs.ptr);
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
            SemaType ptr_ty;
            memset(&ptr_ty, 0, sizeof(ptr_ty));
            ptr_ty.kind = STY_PTR;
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
    emit_br(cg, mir_bb_lbl(cg, 0u));
    emit_mir_blocks(cg);

    if (cg->resume_count != cg->frame_plan.cut_count) {
        cev_diag_errorf(cg->diags, fn->span,
                        "internal frame planner error in '%.*s': cut count mismatch (%zu vs %zu)",
                        (int)fn->name.len, fn->name.ptr,
                        cg->resume_count, cg->frame_plan.cut_count);
        return;
    }

    /* Emit %Frame_<name> definition: hdr, [4 x i64] args, optional [W x i64] shadow pool, fixed fields. */
    CevStr fs_def = fn_sym(fn);
    cev_buf_printf(&cg->types_buf, "%%Frame_%.*s = type { %%CevFrameHdr, [4 x i64]",
                   (int)fs_def.len, fs_def.ptr);
    if (cg->has_shadow_pool) {
        cev_buf_printf(&cg->types_buf, ", [%llu x i64]",
                       (unsigned long long)cg->frame_plan.pool_i64_count);
    }
    for (size_t i = 0u; i < cg->frame_field_count; i++) {
        cev_buf_printf(&cg->types_buf, ", %s", cg->frame_fields[i]);
    }
    cev_buf_puts(&cg->types_buf, " }\n");
    cev_buf_printf(&cg->globals_buf,
                   "@cev_fn_desc_%.*s = internal constant %%CevAsyncFnDesc "
                   "{ ptr @cev_fn_%.*s_step, i64 ptrtoint (ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64) }, align 8\n",
                   (int)fs_def.len, fs_def.ptr,
                   (int)fs_def.len, fs_def.ptr,
                   (int)fs_def.len, fs_def.ptr);

    cev_buf_printf(&cg->fns_buf,
                   "define %spreserve_nonecc void @cev_fn_%.*s_step(ptr %%w, ptr %%frame) {\n"
                   "entry:\n",
                   fn->is_pub ? "" : "internal ",
                   (int)fs_def.len, fs_def.ptr);
    CevStr p = cev_buf_finish(&cg->prolog_buf);
    cev_buf_put_str(&cg->fns_buf, p);
    cev_buf_puts(&cg->fns_buf,
                 "  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n"
                 "  %ip = load i32, ptr %ip_p, align 8\n"
                 "  switch i32 %ip, label %ip_bad [\n"
                 "    i32 0, label %state_0\n");
    for (size_t i = 0u; i < cg->resume_count; i++) {
        cev_buf_printf(&cg->fns_buf, "    i32 %zu, label %%resume_%zu\n",
                       cg->resume_ips[i], cg->resume_ips[i]);
    }
    cev_buf_puts(&cg->fns_buf, "  ]\nip_bad:\n  unreachable\n");
    CevStr b = cev_buf_finish(&cg->body_buf);
    CevStr e = cev_buf_finish(&cg->edge_buf);
    cev_buf_put_str(&cg->fns_buf, b);
    cev_buf_put_str(&cg->fns_buf, e);
    cev_buf_puts(&cg->fns_buf, "}\n\n");
}

static void emit_c_main_trampoline(LlCg *cg, const CevFnDecl *main_fn,
                                   const CevFnDecl *on_exit_fn) {
    bool returns_i32 = (main_fn->resolved_ret_type != NULL &&
                        main_fn->resolved_ret_type->kind == STY_INT);
    cev_buf_puts(&cg->fns_buf,
        "define i32 @main() {\n"
        "entry:\n"
        "  %rt = alloca %CevRt, align 64\n"
        "  %cfg = alloca %CevRtConfig, align 8\n"
        "  %sqe = alloca %CevSqe, align 8\n"
        "  %cqe = alloca %CevCqe, align 8\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %cfg, i8 0, i64 44, i1 false)\n"
        "  %sig_p = getelementptr inbounds %CevRtConfig, ptr %cfg, i32 0, i32 " CEV_ABI_STR(CEV_RT_CFG_IDX_INSTALL_SIGNAL_HANDLERS) "\n"
        "  store i32 1, ptr %sig_p, align 4\n"
        "  %init_rc = call i32 @cev_rt_init(ptr %rt, ptr %cfg)\n"
        "  %init_ok = icmp eq i32 %init_rc, 0\n"
        "  br i1 %init_ok, label %submit, label %fail\n"
        "submit:\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %sqe, i8 0, i64 64, i1 false)\n"
        "  %op_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_OPCODE) "\n"
        "  store i16 1, ptr %op_p, align 8\n"
        "  %fl_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_FLAGS) "\n"
        "  store i16 32, ptr %fl_p, align 2\n"
        "  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_TARGET) "\n"
        "  %fn_i = ptrtoint ptr @cev_fn_main_step to i64\n"
        "  store i64 %fn_i, ptr %tg_p, align 8\n"
        "  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n"
        "  %fsz = ptrtoint ptr getelementptr (%Frame_main, ptr null, i32 1) to i64\n"
        "  store i64 %fsz, ptr %ax_p, align 8\n"
        "  %sub_rc = call i32 @cev_rt_submit(ptr %rt, ptr %sqe)\n"
        "  %sub_ok = icmp eq i32 %sub_rc, 0\n"
        "  br i1 %sub_ok, label %run, label %fail_destroy\n"
        "run:\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %cqe, i8 0, i64 32, i1 false)\n"
        "  %run_rc = call i32 @cev_rt_run(ptr %rt, ptr %cqe)\n"
        "  %emerg_rc = call i32 @cev_rt_emergency_exit_code(ptr %rt)\n"
        "  %is_emerg = icmp ne i32 %emerg_rc, 0\n"
        "  br i1 %is_emerg, label %emerg_exit, label %check_run\n"
        "emerg_exit:\n"
        "  call void @cev_rt_emergency_exit_now(i32 %emerg_rc)\n"
        "  ret i32 %emerg_rc\n"
        "check_run:\n"
        "  %run_ok = icmp eq i32 %run_rc, 0\n"
        "  br i1 %run_ok, label %done, label %fail_destroy\n"
        "done:\n"
    );
    if (returns_i32) {
        cev_buf_puts(&cg->fns_buf,
            "  %p0_p = getelementptr inbounds %CevCqe, ptr %cqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
            "  %p0 = load i64, ptr %p0_p, align 8\n"
            "  %main_rc = trunc i64 %p0 to i32\n"
        );
    }
    if (on_exit_fn != NULL) {
        if (returns_i32) {
            cev_buf_puts(&cg->fns_buf,
                "  %final_rc = call preserve_nonecc i32 @cev_fn_on_exit(ptr null, i32 %main_rc)\n"
            );
        } else {
            cev_buf_puts(&cg->fns_buf,
                "  %final_rc = call preserve_nonecc i32 @cev_fn_on_exit(ptr null, i32 0)\n"
            );
        }
        cev_buf_puts(&cg->fns_buf,
            "  call void @cev_rt_destroy(ptr %rt)\n"
            "  ret i32 %final_rc\n"
        );
    } else if (returns_i32) {
        cev_buf_puts(&cg->fns_buf,
            "  call void @cev_rt_destroy(ptr %rt)\n"
            "  ret i32 %main_rc\n"
        );
    } else {
        cev_buf_puts(&cg->fns_buf,
            "  call void @cev_rt_destroy(ptr %rt)\n"
            "  ret i32 0\n"
        );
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

static uint64_t parse_const_u64_text(CevStr text) {
    uint64_t v = 0u;
    if (!cev_parse_u64_literal(text, &v)) {
        fprintf(stderr, "cevc internal error: unvalidated integer literal reached codegen\n");
        abort();
    }
    return v;
}

static uint64_t parse_u64_lit_ll(CevStr text) {
    return parse_const_u64_text(text);
}

static const char *emit_ll_const_init(LlCg *cg, const CevExpr *e, const SemaType *ty) {
    if (e == NULL) return "zeroinitializer";
    switch (e->kind) {
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
        return "zeroinitializer";
    case EXPR_DOT_VARIANT: {
        if (e->as.dot_variant.enum_decl != NULL && !e->as.dot_variant.enum_decl->has_payload) {
            const CevEnumVariant *v = &e->as.dot_variant.enum_decl->variants[e->as.dot_variant.variant_idx];
            return format_int_imm(cg, e->as.dot_variant.enum_decl->resolved_tag_type,
                                  v->tag_signed, v->tag_unsigned);
        }
        return "zeroinitializer";
    }
    case EXPR_NULL:
        return "null";
    case EXPR_BOOL:
        return e->as.bool_lit.value ? "1" : "0";
    case EXPR_CHAR: {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%u", (unsigned)e->as.char_lit.value);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, tmp);
        return arena_dup_buf(cg, &b);
    }
    case EXPR_INT: {
        uint64_t mag = parse_const_u64_text(e->as.num_lit.text);
        if (ty != NULL && ty->kind == STY_FLOAT) {
            double dv = e->as.num_lit.is_neg ? -(double)mag : (double)mag;
            return format_double_hex(cg, dv, ty->as.float_ty.bits == 32u);
        }
        int64_t sv = e->as.num_lit.is_neg ? (int64_t)(0u - mag) : (int64_t)mag;
        uint64_t uv = e->as.num_lit.is_neg ? (0u - mag) : mag;
        return format_int_imm(cg, ty, sv, uv);
    }
    case EXPR_FLOAT:
        return emit_float_hex(cg, e->as.num_lit.text, e->as.num_lit.is_neg,
                              ty != NULL && ty->as.float_ty.bits == 32u);
    case EXPR_STR: {
        const char *g = intern_cstr(cg, e->as.str_lit.bytes, e->as.str_lit.byte_len);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_printf(&b, "{ ptr %s, i64 %zu }", g, e->as.str_lit.byte_len);
        return arena_dup_buf(cg, &b);
    }
    case EXPR_POSTFIX_ADDR: {
        const CevExpr *t = e->as.unary.target;
        const CevGlobalDecl *gd = NULL;
        if (t != NULL && t->kind == EXPR_IDENT && t->as.ident.is_global) {
            gd = t->as.ident.global_decl;
        } else if (t != NULL && t->kind == EXPR_POSTFIX_FIELD && t->as.field.is_pkg_global) {
            gd = t->as.field.global_decl;
        }
        if (gd != NULL) {
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_puts(&b, "@cev_g_");
            cev_buf_put_str(&b, global_sym(gd));
            return arena_dup_buf(cg, &b);
        }
        return "null";
    }
    case EXPR_IDENT: {
        if (e->sema_type != NULL && e->sema_type->kind == STY_FN &&
            e->sema_type->as.fn.decl != NULL) {
            const CevFnDecl *d = e->sema_type->as.fn.decl;
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            if (d->is_extern) {
                cev_buf_putc(&b, '@');
                cev_buf_put_str(&b, d->name);
            } else if (d->lower_as_frame) {
                cev_buf_puts(&b, "@cev_fn_desc_");
                cev_buf_put_str(&b, fn_sym(d));
            } else {
                cev_buf_puts(&b, "@cev_fn_");
                cev_buf_put_str(&b, fn_sym(d));
            }
            return arena_dup_buf(cg, &b);
        }
        return "zeroinitializer";
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_pkg_fn && e->as.field.fn_decl != NULL) {
            const CevFnDecl *d = e->as.field.fn_decl;
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            if (d->is_extern) {
                cev_buf_putc(&b, '@');
                cev_buf_put_str(&b, d->name);
            } else if (d->lower_as_frame) {
                cev_buf_puts(&b, "@cev_fn_desc_");
                cev_buf_put_str(&b, fn_sym(d));
            } else {
                cev_buf_puts(&b, "@cev_fn_");
                cev_buf_put_str(&b, fn_sym(d));
            }
            return arena_dup_buf(cg, &b);
        }
        if (e->as.field.is_enum_val && e->as.field.enum_decl != NULL) {
            const CevEnumDecl *ed = e->as.field.enum_decl;
            const CevEnumVariant *v = &ed->variants[e->as.field.variant_idx];
            return format_int_imm(cg, ed->resolved_tag_type, v->tag_signed, v->tag_unsigned);
        }
        return "zeroinitializer";
    }
    case EXPR_POSTFIX_SLICE: {
        const CevExpr *t = e->as.slice.target;
        const CevGlobalDecl *gd = NULL;
        if (t != NULL && t->kind == EXPR_IDENT && t->as.ident.is_global) {
            gd = t->as.ident.global_decl;
        } else if (t != NULL && t->kind == EXPR_POSTFIX_FIELD && t->as.field.is_pkg_global) {
            gd = t->as.field.global_decl;
        }
        if (gd == NULL || t->sema_type == NULL || t->sema_type->kind != STY_ARRAY) {
            return "zeroinitializer";
        }
        uint64_t arr_len = t->sema_type->as.array.len;
        uint64_t lo = 0u;
        uint64_t hi = arr_len;
        if (e->as.slice.lo != NULL && e->as.slice.lo->kind == EXPR_INT) {
            lo = parse_u64_lit_ll(e->as.slice.lo->as.num_lit.text);
        }
        if (e->as.slice.hi != NULL && e->as.slice.hi->kind == EXPR_INT) {
            hi = parse_u64_lit_ll(e->as.slice.hi->as.num_lit.text);
        }
        uint64_t slen = (hi >= lo) ? (hi - lo) : 0u;
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        if (slen == 0u) {
            uint64_t ealign = cev_ll_type_layout(t->sema_type->as.array.elem).align;
            if (ealign == 0u) ealign = 1u;
            cev_buf_printf(&b, "{ ptr inttoptr (i64 %llu to ptr), i64 0 }", (unsigned long long)ealign);
        } else {
            CevStr gs = global_sym(gd);
            const char *arr_ll = ll_type(cg, t->sema_type);
            cev_buf_printf(&b,
                           "{ ptr getelementptr inbounds (%s, ptr @cev_g_%.*s, i64 0, i64 %llu), i64 %llu }",
                           arr_ll, (int)gs.len, gs.ptr,
                           (unsigned long long)lo, (unsigned long long)slen);
        }
        return arena_dup_buf(cg, &b);
    }
    case EXPR_ARRAY_LIT: {
        if (ty != NULL && ty->kind == STY_SLICE) {
            uint64_t ealign = cev_ll_type_layout(ty->as.slice.elem).align;
            if (ealign == 0u) ealign = 1u;
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_printf(&b, "{ ptr inttoptr (i64 %llu to ptr), i64 0 }", (unsigned long long)ealign);
            return arena_dup_buf(cg, &b);
        }
        const SemaType *et = (ty != NULL && ty->kind == STY_ARRAY) ? ty->as.array.elem : NULL;
        const char *elty = ll_type(cg, et);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "[ ");
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            if (i > 0u) cev_buf_puts(&b, ", ");
            const char *iv = emit_ll_const_init(cg, e->as.array_lit.elems[i], et);
            cev_buf_printf(&b, "%s %s", elty, iv);
        }
        cev_buf_puts(&b, " ]");
        return arena_dup_buf(cg, &b);
    }
    case EXPR_STRUCT_LIT: {
        const CevStructDecl *sd = (ty != NULL && ty->kind == STY_STRUCT) ? ty->as.strct.decl : NULL;
        if (sd == NULL) return "zeroinitializer";
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "{ ");
        for (size_t fi = 0u; fi < sd->field_count; fi++) {
            if (fi > 0u) cev_buf_puts(&b, ", ");
            const SemaType *ft = sd->fields[fi].resolved_type;
            const char *flty = ll_type(cg, ft);
            const CevExpr *fval = NULL;
            for (size_t j = 0u; j < e->as.struct_lit.field_count; j++) {
                if (cev_str_eq(e->as.struct_lit.fields[j].name, sd->fields[fi].name)) {
                    fval = e->as.struct_lit.fields[j].value;
                    break;
                }
            }
            const char *iv = (fval != NULL) ? emit_ll_const_init(cg, fval, ft) : "zeroinitializer";
            cev_buf_printf(&b, "%s %s", flty, iv);
        }
        cev_buf_puts(&b, " }");
        return arena_dup_buf(cg, &b);
    }
    default:
        return "zeroinitializer";
    }
}

static void emit_user_globals(LlCg *cg, const CevProgram *prog) {
    for (size_t i = 0u; i < prog->global_count; i++) {
        const CevGlobalDecl *gd = prog->globals[i];
        if (gd->resolved_type == NULL) continue;
        const char *lty = ll_type(cg, gd->resolved_type);
        uint64_t al = cev_ll_type_layout(gd->resolved_type).align;
        const char *init_str = (gd->init != NULL)
                                   ? emit_ll_const_init(cg, gd->init, gd->resolved_type)
                                   : "zeroinitializer";
        CevStr gn = global_sym(gd);
        cev_buf_printf(&cg->globals_buf,
                       "@cev_g_%.*s = internal %s %s %s, align %" PRIu64 "\n",
                       (int)gn.len, gn.ptr,
                       gd->is_const ? "constant" : "global",
                       lty, init_str, al);
    }
}

bool cev_codegen_ll(const CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevOptMode opt_mode,
                    CevRuntimeMode runtime_mode,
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
    cg.runtime_mode = runtime_mode;
    cev_buf_init(&cg.types_buf, arena);
    cev_buf_init(&cg.globals_buf, arena);
    cev_buf_init(&cg.fns_buf, arena);
    cev_buf_init(&cg.thunks_buf, arena);

    emit_runtime_preamble(&cg);
    emit_user_types(&cg, prog);
    emit_extern_decls(&cg, prog);
    emit_user_globals(&cg, prog);

    const CevFnDecl *main_fn = NULL;
    const CevFnDecl *on_exit_fn = NULL;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        emit_function(&cg, prog->fns[i]);
        if (diags->oom) return false;
        if (prog->fns[i]->pkg_id == 0u && cev_str_eq_cstr(prog->fns[i]->name, "main")) {
            main_fn = prog->fns[i];
        } else if (prog->fns[i]->pkg_id == 0u && cev_str_eq_cstr(prog->fns[i]->name, "on_exit")) {
            on_exit_fn = prog->fns[i];
        }
    }

    if (main_fn != NULL && cg.runtime_mode != CEV_RT_NONE) {
        emit_c_main_trampoline(&cg, main_fn, on_exit_fn);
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
