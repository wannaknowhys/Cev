#include "codegen_ll_internal.h"
#include "cev_version.h"
#include "num_lit.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t cev_llcg_align_up(uint64_t v, uint64_t a) {
    if (a <= 1u) return v;
    return (v + (a - 1u)) & ~(a - 1u);
}

char *cev_llcg_arena_strdup(LlCg *cg, const char *s) {
    size_t len = strlen(s);
    char *copy = cev_arena_alloc(cg->arena, len + 1u, 1u);
    if (copy == NULL) {
        cg->diags->oom = true;
        return "";
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

char *cev_llcg_arena_dup_buf(LlCg *cg, CevBuf *b) {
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

const char *cev_llcg_fresh_tmp(LlCg *cg) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%%t%zu", cg->tmp_id++);
    return cev_llcg_arena_strdup(cg, buf);
}

const char *cev_llcg_fresh_lbl(LlCg *cg, const char *prefix) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%s_%zu", prefix, cg->lbl_id++);
    return cev_llcg_arena_strdup(cg, buf);
}

const char *cev_llcg_mir_bb_lbl(LlCg *cg, MirBlockId id) {
    char buf[32];
    snprintf(buf, sizeof(buf), "bb_%u", (unsigned)id);
    return cev_llcg_arena_strdup(cg, buf);
}

void cev_llcg_emit_label(LlCg *cg, const char *lbl) {
    cev_ll_label(&cg->body_buf, lbl);
    cg->terminated = false;
}

void cev_llcg_emit_br(LlCg *cg, const char *lbl) {
    if (cg->terminated) return;
    cev_ll_br(&cg->body_buf, lbl);
    cg->terminated = true;
}

void cev_llcg_emit_cond_br(LlCg *cg, const char *cond_i1, const char *t_lbl, const char *f_lbl) {
    if (cg->terminated) return;
    cev_ll_cond_br(&cg->body_buf, cond_i1, t_lbl, f_lbl);
    cg->terminated = true;
}


const char *cev_llcg_ll_type(LlCg *cg, const SemaType *t) {
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    cev_ll_emit_type_to(&b, t);
    return cev_llcg_arena_dup_buf(cg, &b);
}

const char *cev_llcg_ll_val_type(LlCg *cg, const SemaType *t) {
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    cev_ll_emit_value_type_to(&b, t);
    return cev_llcg_arena_dup_buf(cg, &b);
}

uint64_t cev_llcg_enum_payload_size_bytes(const CevEnumDecl *ed) {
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

bool cev_llcg_is_result_type(const SemaType *ty) {
    return ty != NULL && ty->kind == STY_ENUM && ty->as.enm.decl != NULL && ty->as.enm.decl->is_result;
}

bool cev_llcg_ret_type_uses_sret(const SemaType *rt) {
    if (rt == NULL || cev_type_is_zst(rt)) return false;
    if (cev_llcg_is_result_type(rt)) {
        return cev_llcg_enum_payload_size_bytes(rt->as.enm.decl) > 16u;
    }
    return cev_ll_type_layout(rt).size > 16u;
}

bool cev_llcg_enum_has_sequential_zero_tags(const CevEnumDecl *ed) {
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

static bool fn_args_need_packed_ll(const SemaType *fn_ty) {
    for (size_t i = 0u; i < fn_ty->as.fn.param_count; i++) {
        if (cev_type_has_custom_layout(fn_ty->as.fn.param_types[i])) {
            return true;
        }
    }
    return false;
}

uint64_t cev_llcg_fn_args_layout_size(const SemaType *fn_ty, bool *out_uses_sret) {
    bool sret = cev_llcg_ret_type_uses_sret(fn_ty->as.fn.ret_type);
    if (out_uses_sret != NULL) *out_uses_sret = sret;

    bool packed_args = fn_args_need_packed_ll(fn_ty);
    uint64_t off = 0u;
    uint64_t max_a = 1u;
    bool any = false;
    if (sret) {
        off = 8u;
        max_a = packed_args ? 1u : 8u;
        any = true;
    }
    for (size_t i = 0u; i < fn_ty->as.fn.param_count; i++) {
        CevLlLayout pl = cev_ll_type_layout(fn_ty->as.fn.param_types[i]);
        if (packed_args) {
            off += pl.size;
        } else {
            off = cev_llcg_align_up(off, pl.align);
            off += pl.size;
            if (pl.align > max_a) max_a = pl.align;
        }
        any = true;
    }
    if (!any) return 1u;
    return packed_args ? off : cev_llcg_align_up(off, max_a);
}

const char *cev_llcg_build_args_ll_type(LlCg *cg, const SemaType *fn_ty) {
    bool sret = cev_llcg_ret_type_uses_sret(fn_ty->as.fn.ret_type);
    if (!sret && fn_ty->as.fn.param_count == 0u) {
        return "{ i8 }";
    }
    bool packed_args = fn_args_need_packed_ll(fn_ty);
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    cev_buf_puts(&b, packed_args ? "<{ " : "{ ");
    bool first = true;
    if (sret) {
        cev_buf_puts(&b, "ptr");
        first = false;
    }
    for (size_t i = 0u; i < fn_ty->as.fn.param_count; i++) {
        if (!first) cev_buf_puts(&b, ", ");
        cev_ll_emit_value_type_to(&b, fn_ty->as.fn.param_types[i]);
        first = false;
    }
    cev_buf_puts(&b, packed_args ? " }>" : " }");
    return cev_llcg_arena_dup_buf(cg, &b);
}

uint64_t cev_llcg_reentrant_qe_offset(const SemaType *qe_ty, uint64_t *out_node_size) {
    uint64_t off = 40u;
    uint64_t sz = 64u;
    if (qe_ty != NULL && !cev_type_is_zst(qe_ty)) {
        CevLlLayout lo = cev_ll_type_layout(qe_ty);
        /* Mailbox node is an internal byte-transport buffer (align 1 load/store into
         * aligned receiver local); cap transport padding to 8B so node stays compact. */
        uint64_t al = lo.align > 8u ? 8u : (lo.align > 0u ? lo.align : 1u);
        off = cev_llcg_align_up(40u, al);
        sz = off + lo.size;
        if (sz < 64u) sz = 64u;
    }
    if (out_node_size != NULL) *out_node_size = sz;
    return off;
}

uint64_t cev_llcg_emit_enum_pay_unit_bytes(const CevEnumDecl *ed) {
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

uint32_t cev_llcg_enum_payload_ll_idx(const CevEnumDecl *ed) {
    if (ed == NULL || !ed->has_payload) return 1u;
    if (!ed->ll_is_packed_repr) return 1u;
    uint64_t tag_sz = cev_ll_type_layout(ed->resolved_tag_type).size;
    uint64_t pay_off = cev_enum_payload_offset(ed);
    return (pay_off > tag_sz) ? 2u : 1u;
}

const char *cev_llcg_enum_payload_ll_ty(LlCg *cg, const CevEnumDecl *ed) {
    char buf[64];
    if (ed->ll_is_packed_repr) {
        uint64_t pay_off = cev_enum_payload_offset(ed);
        uint64_t pay_sz = (ed->layout_size > pay_off) ? (ed->layout_size - pay_off) : 0u;
        snprintf(buf, sizeof(buf), "[%llu x i8]", (unsigned long long)pay_sz);
        return cev_llcg_arena_strdup(cg, buf);
    }
    uint64_t max_sz = cev_llcg_enum_payload_size_bytes(ed);
    if (max_sz == 0u) {
        return "[0 x i8]";
    }
    uint64_t unit = cev_llcg_emit_enum_pay_unit_bytes(ed);
    uint64_t count = (max_sz + unit - 1u) / unit;
    if (count == 0u) count = 1u;
    snprintf(buf, sizeof(buf), "[%llu x i%llu]", (unsigned long long)count, (unsigned long long)(unit * 8u));
    return cev_llcg_arena_strdup(cg, buf);
}

const char *cev_llcg_emit_enum_payload_ptr(LlCg *cg, const CevEnumDecl *ed, const char *enum_ptr) {
    const char *pp = cev_llcg_fresh_tmp(cg);
    if (ed->ll_is_packed_repr) {
        cev_ll_gep_byte(&cg->body_buf, pp, enum_ptr, cev_enum_payload_offset(ed));
    } else {
        CevStr en = cev_ll_enum_sym(ed);
        cev_ll_gep_named(&cg->body_buf, pp, "%cev_e_", en, enum_ptr, 1u);
    }
    return pp;
}

const char *cev_llcg_emit_tuple_elem_ptr(LlCg *cg, const SemaType *tup_ty, const char *tup_ptr, size_t elem_idx) {
    const char *ep = cev_llcg_fresh_tmp(cg);
    if (cev_type_has_custom_layout(tup_ty)) {
        cev_ll_gep_byte(&cg->body_buf, ep, tup_ptr, cev_tuple_elem_offset(tup_ty, elem_idx));
    } else {
        cev_ll_gep_struct(&cg->body_buf, ep, cev_llcg_ll_type(cg, tup_ty), tup_ptr, elem_idx);
    }
    return ep;
}

static size_t append_frame_field_raw(LlCg *cg, const char *lty) {
    size_t base = (cg->cur_fn != NULL && cg->cur_fn->is_reentrant) ? 3u : 2u;
    if (cg->frame_field_count == cg->frame_field_cap) {
        size_t new_cap = cg->frame_field_cap == 0u ? 16u : cg->frame_field_cap * 2u;
        const char **nf = cev_arena_alloc(cg->arena, new_cap * sizeof(const char *), sizeof(void *));
        if (nf == NULL) {
            cg->diags->oom = true;
            return cg->has_shadow_pool ? (base + 1u) : base;
        }
        if (cg->frame_field_count > 0u) {
            memcpy(nf, cg->frame_fields, cg->frame_field_count * sizeof(const char *));
        }
        cg->frame_fields = nf;
        cg->frame_field_cap = new_cap;
    }
    size_t idx = cg->frame_field_count++;
    cg->frame_fields[idx] = lty;
    /* Normal: 0=Hdr, 1=args, [2=pool]. Reentrant: 0=Hdr, 1=UserReentrantHdr, 2=args, [3=pool]. */
    return (cg->has_shadow_pool ? (base + 1u) : base) + idx;
}

static size_t append_frame_field(LlCg *cg, const char *lty, uint64_t size, uint64_t align, bool *out_overaligned) {
    if (out_overaligned != NULL) *out_overaligned = false;
    if (!cg->frame_needs_packed) {
        return append_frame_field_raw(cg, lty);
    }
    uint64_t eff_al = align > 0u ? align : 1u;
    uint64_t target_al = (eff_al > 64u) ? 64u : eff_al;
    uint64_t aligned_off = cev_llcg_align_up(cg->frame_byte_off, target_al);
    if (aligned_off > cg->frame_byte_off) {
        char pbuf[48];
        snprintf(pbuf, sizeof(pbuf), "[%llu x i8]", (unsigned long long)(aligned_off - cg->frame_byte_off));
        (void)append_frame_field_raw(cg, cev_llcg_arena_strdup(cg, pbuf));
        cg->frame_byte_off = aligned_off;
    }
    if (eff_al > 64u) {
        /* Route A dynamic over-alignment: frame base is 64B-aligned and this field starts
         * at a 64B-aligned offset, so (size + eff_al - 64) guarantees space for an exact
         * eff_al-aligned sub-object whose address stays stable across all suspends. */
        uint64_t resv = size + (eff_al - 64u);
        char rbuf[48];
        snprintf(rbuf, sizeof(rbuf), "[%llu x i8]", (unsigned long long)resv);
        size_t idx = append_frame_field_raw(cg, cev_llcg_arena_strdup(cg, rbuf));
        cg->frame_byte_off += resv;
        if (out_overaligned != NULL) *out_overaligned = true;
        return idx;
    }
    size_t idx = append_frame_field_raw(cg, lty);
    cg->frame_byte_off += size;
    return idx;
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

size_t cev_llcg_alloc_alloca_slot_ll(LlCg *cg, const char *lty, uint64_t size, uint64_t align) {
    size_t slot = cg->slot_count;
    LlSlotInfo *info = ensure_slot(cg, slot);
    if (info == NULL) return slot;
    info->kind = LL_SLOT_ALLOCA;
    info->ll_ty = lty;
    info->size = size;
    info->align = align > 0u ? align : 8u;
    cev_ll_alloca_slot(&cg->prolog_buf, slot, lty, info->align);
    return slot;
}

size_t cev_llcg_alloc_frame_fixed_slot_ll(LlCg *cg, const char *lty, uint64_t size, uint64_t align) {
    if (!cg->is_frame_fn) {
        return cev_llcg_alloc_alloca_slot_ll(cg, lty, size, align);
    }
    size_t slot = cg->slot_count;
    LlSlotInfo *info = ensure_slot(cg, slot);
    if (info == NULL) return slot;
    info->kind = LL_SLOT_FRAME_FIXED;
    info->ll_ty = lty;
    info->size = size;
    info->align = align > 0u ? align : 8u;
    info->is_overaligned_frame = false;
    info->frame_field_idx = append_frame_field(cg, lty, size, info->align, &info->is_overaligned_frame);
    return slot;
}

size_t cev_llcg_alloc_frame_fixed_slot(LlCg *cg, const SemaType *ty) {
    CevLlLayout lo = cev_ll_type_layout(ty);
    return cev_llcg_alloc_frame_fixed_slot_ll(cg, cev_llcg_ll_type(cg, ty), lo.size, lo.align);
}

void cev_llcg_alloc_local_slot(LlCg *cg, size_t local_id, const SemaType *ty) {
    LlSlotInfo *info = ensure_slot(cg, local_id);
    if (info == NULL) return;
    if (ty == NULL || cev_type_is_zst(ty)) {
        CevLlLayout zlo = (ty != NULL) ? cev_ll_type_layout(ty) : (CevLlLayout){ 0u, 1u };
        info->kind = LL_SLOT_ALLOCA;
        info->ll_ty = "{}";
        info->size = 0u;
        info->align = zlo.align > 0u ? zlo.align : 1u;
        info->is_overaligned_frame = false;
        return;
    }
    CevLlLayout lo = cev_ll_type_layout(ty);
    const char *lty = cev_llcg_ll_type(cg, ty);
    uint64_t al = lo.align > 0u ? lo.align : 1u;
    info->ll_ty = lty;
    info->size = lo.size;
    info->align = al;
    info->is_overaligned_frame = false;

    if (!cg->is_frame_fn || cg->frame_plan.local_kinds[local_id] == CEV_SLOT_ALLOCA_ONLY) {
        info->kind = LL_SLOT_ALLOCA;
        cev_ll_alloca_slot(&cg->prolog_buf, local_id, lty, al);
    } else if (cg->frame_plan.local_kinds[local_id] == CEV_SLOT_FRAME_ONLY) {
        info->kind = LL_SLOT_FRAME_FIXED;
        info->frame_field_idx = append_frame_field(cg, lty, lo.size, al, &info->is_overaligned_frame);
    } else {
        info->kind = LL_SLOT_SHADOW;
        info->pool_offset = cg->frame_plan.local_pool_offsets[local_id];
        cev_ll_alloca_slot(&cg->prolog_buf, local_id, lty, al);
    }
}

const char *cev_llcg_slot_ptr(LlCg *cg, size_t slot) {
    const LlSlotInfo *info = &cg->slots[slot];
    if (info->size == 0u) {
        uint64_t al = info->align > 0u ? info->align : 1u;
        char sbuf[48];
        snprintf(sbuf, sizeof(sbuf), "inttoptr (i64 %" PRIu64 " to ptr)", al);
        return cev_llcg_arena_strdup(cg, sbuf);
    }
    if (info->kind == LL_SLOT_FRAME_FIXED) {
        const char *p = cev_llcg_fresh_tmp(cg);
        CevStr fs = cev_ll_fn_sym(cg->cur_fn);
        cev_ll_gep_named(&cg->body_buf, p, "%Frame_", fs, "%frame", (size_t)(info->frame_field_idx));
        if (info->is_overaligned_frame) {
            const char *i0 = cev_llcg_fresh_tmp(cg);
            const char *i1 = cev_llcg_fresh_tmp(cg);
            const char *i2 = cev_llcg_fresh_tmp(cg);
            const char *ap = cev_llcg_fresh_tmp(cg);
            uint64_t mask = ~(info->align - 1u);
            cev_ll_cast(&cg->body_buf, i0, "ptrtoint", "ptr", p, "i64");
            cev_buf_printf(&cg->body_buf, "  %s = add i64 %s, %" PRIu64 "\n",
                           i1, i0, info->align - 1u);
            cev_buf_printf(&cg->body_buf, "  %s = and i64 %s, %" PRId64 "\n",
                           i2, i1, (int64_t)mask);
            cev_ll_cast(&cg->body_buf, ap, "inttoptr", "i64", i2, "ptr");
            return ap;
        }
        return p;
    }
    char buf[32];
    snprintf(buf, sizeof(buf), "%%slot_%zu", slot);
    return cev_llcg_arena_strdup(cg, buf);
}

const char *cev_llcg_shadow_frame_ptr(LlCg *cg, size_t local_id) {
    const char *pool_p = cev_llcg_fresh_tmp(cg);
    CevStr fs = cev_ll_fn_sym(cg->cur_fn);
    size_t pool_idx = (cg->cur_fn != NULL && cg->cur_fn->is_reentrant) ? 3u : 2u;
    cev_ll_gep_named(&cg->body_buf, pool_p, "%Frame_", fs, "%frame", pool_idx);
    uint64_t off = cg->slots[local_id].pool_offset;
    if (off == 0u) {
        return pool_p;
    }
    const char *byte_p = cev_llcg_fresh_tmp(cg);
    cev_ll_gep_byte(&cg->body_buf, byte_p, pool_p, off);
    return byte_p;
}

void cev_llcg_record_resume_ip(LlCg *cg, size_t ip) {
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


const char *cev_llcg_intern_cstr(LlCg *cg, const uint8_t *bytes, size_t len) {
    return cev_ll_intern_cstr(cg->arena, cg->diags, &cg->globals_buf, &cg->str_id, bytes, len);
}

void cev_llcg_emit_trap_bb(LlCg *cg, const char *trap_sym) {
    if (cg->runtime_mode == CEV_RT_NONE) {
        (void)trap_sym;
        cev_ll_call_void(&cg->body_buf, "", "@llvm.trap", "");
    } else {
        char args[96];
        snprintf(args, sizeof(args), "ptr %s", trap_sym);
        cev_ll_call_void(&cg->body_buf, "", "@cev_rt_trap", args);
    }
    cev_ll_unreachable(&cg->body_buf);
    cg->terminated = true;
}

void cev_llcg_emit_memcpy_bytes(LlCg *cg, const char *dst, const char *src, uint64_t bytes) {
    if (bytes == 0u) return;
    cev_ll_memcpy(&cg->body_buf, dst, src, bytes, 1u);
}

void cev_llcg_emit_memmove_bytes(LlCg *cg, const char *dst, const char *src, uint64_t bytes) {
    if (bytes == 0u) return;
    cev_buf_printf(&cg->body_buf,
                   "  call void @llvm.memmove.p0.p0.i64(ptr align 1 %s, ptr align 1 %s, i64 %llu, i1 false)\n",
                   dst, src, (unsigned long long)bytes);
}

bool cev_llcg_is_large_aggregate(const SemaType *ty) {
    if (ty == NULL) return false;
    if (ty->kind != STY_STRUCT && ty->kind != STY_ARRAY &&
        ty->kind != STY_TUPLE && ty->kind != STY_ENUM) {
        return false;
    }
    return cev_ll_type_layout(ty).size > 32u;
}

void cev_llcg_emit_copy_operand_to_ptr(LlCg *cg, const char *dst_ptr, const SemaType *dst_ty, const MirOperand *src) {
    if (dst_ty == NULL || cev_type_is_zst(dst_ty) || src == NULL || cg->terminated) return;
    if (cev_llcg_is_large_aggregate(dst_ty)) {
        uint64_t sz = cev_ll_type_layout(dst_ty).size;
        if (src->kind == MIR_OP_LOCAL) {
            const char *src_p = cev_llcg_slot_ptr(cg, src->as.local);
            cev_llcg_emit_memmove_bytes(cg, dst_ptr, src_p, sz);
            return;
        }
        if (src->kind == MIR_OP_COMPTIME_VAL) {
            const char *gsym = cev_llcg_emit_comptime_val_global(cg, src->as.comptime_val);
            cev_llcg_emit_memcpy_bytes(cg, dst_ptr, gsym, sz);
            return;
        }
    }
    const char *v = cev_llcg_emit_mir_operand(cg, src);
    cev_llcg_emit_store_val(cg, dst_ptr, dst_ty, v);
}

void cev_llcg_emit_memset_zero(LlCg *cg, const char *dst, uint64_t bytes) {
    if (bytes == 0u) return;
    cev_ll_memset(&cg->body_buf, dst, 0u, bytes, 1u);
}

void cev_llcg_emit_store_val(LlCg *cg, const char *dst_ptr, const SemaType *ty, const char *val) {
    if (ty == NULL || cev_type_is_zst(ty) || val == NULL || cg->terminated) return;
    cev_ll_store(&cg->body_buf, cev_llcg_ll_type(cg, ty), val, dst_ptr, 1u);
}

const char *cev_llcg_emit_load_val(LlCg *cg, const char *src_ptr, const SemaType *ty) {
    if (ty == NULL || cev_type_is_zst(ty) || cg->terminated) return NULL;
    const char *v = cev_llcg_fresh_tmp(cg);
    cev_ll_load(&cg->body_buf, v, cev_llcg_ll_type(cg, ty), src_ptr, 1u);
    return v;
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
            "declare void @llvm.memmove.p0.p0.i64(ptr writeonly, ptr readonly, i64, i1 immarg)\n"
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
            "@.trap.oob = private unnamed_addr constant [20 x i8] c\"index out of bounds\\00\", align 1\n"
            "@.trap.memcpy_alias = private unnamed_addr constant [13 x i8] c\"memcpy alias\\00\", align 1\n"
            "@.trap.null_unwrap = private unnamed_addr constant [21 x i8] c\"unwrap null optional\\00\", align 1\n"
            "@.trap.result_unwrap = private unnamed_addr constant [20 x i8] c\"unwrap error result\\00\", align 1\n"
            "@.trap.handler = private unnamed_addr constant [22 x i8] c\"error handler trapped\\00\", align 1\n"
            "@.trap.null_cast = private unnamed_addr constant [18 x i8] c\"null pointer cast\\00\", align 1\n"
            "@.trap.enum_cast = private unnamed_addr constant [18 x i8] c\"invalid enum cast\\00\", align 1\n"
            "@.trap.opt_tag = private unnamed_addr constant [26 x i8] c\"invalid optional enum tag\\00\", align 1\n\n"
            "declare void @llvm.memcpy.p0.p0.i64(ptr noalias writeonly, ptr noalias readonly, i64, i1 immarg)\n"
            "declare void @llvm.memmove.p0.p0.i64(ptr writeonly, ptr readonly, i64, i1 immarg)\n"
            "declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)\n"
            "declare i64 @llvm.readcyclecounter()\n"
            "declare i32 @cev_rt_init(ptr, ptr)\n"
            "declare i32 @cev_rt_submit(ptr, ptr)\n"
            "declare i32 @cev_rt_run(ptr, ptr)\n"
            "declare void @cev_rt_register_fini(ptr, ptr)\n"
            "declare i32 @cev_rt_run_fini_stack(ptr)\n"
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
            "declare void @cev_os_set_process_args(i32, ptr)\n"
            "declare preserve_nonecc void @cev_fast_call_sqe(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_fast_ret_cqe(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_fast_yield(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_worker_next(ptr, ptr)\n"
            "declare preserve_nonecc ptr @cev_frame_alloc(ptr, i64)\n"
            "declare preserve_nonecc void @cev_frame_free(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_spawn_frame(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_sq_submit_new(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_reentrant_enter(ptr, ptr)\n"
            "declare preserve_nonecc ptr @cev_await_all_alloc(ptr, ptr, i64, ptr)\n"
            "declare preserve_nonecc ptr @cev_await_any_alloc(ptr, ptr, i64, ptr, i64, i64)\n"
            "declare preserve_nonecc void @cev_reentrant_launch(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_reentrant_init_ready(ptr, ptr, i32, i64, i64)\n"
            "declare preserve_nonecc void @cev_reentrant_init_fail(ptr, ptr, i32, i64, i64)\n"
            "declare preserve_nonecc void @cev_reentrant_send(ptr, ptr, ptr, ptr, i64, ptr)\n"
            "declare preserve_nonecc ptr @cev_reentrant_recv(ptr, ptr)\n"
            "declare preserve_nonecc void @cev_reentrant_reply(ptr, ptr, i32, i64, i64)\n"
            "declare preserve_nonecc void @cev_reentrant_exit(ptr, ptr)\n"
            "declare preserve_nonecc i32 @cev_reentrant_mbox_empty(ptr)\n"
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
        CevStructDecl *sd = prog->structs[i];
        if (sd->layout_state != 2u) {
            SemaType tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.kind = STY_STRUCT;
            tmp.as.strct.decl = sd;
            (void)cev_ll_type_layout(&tmp);
        }
        CevStr sn = cev_ll_struct_sym(sd);
        if (sd->layout_size == 0u) {
            for (size_t j = 0u; j < sd->field_count; j++) {
                sd->fields[j].ll_field_idx = 0u;
            }
            cev_buf_printf(&cg->types_buf, "%%cev_s_%.*s = type {}\n",
                           (int)sn.len, sn.ptr);
        } else if (!sd->ll_is_packed_repr) {
            cev_buf_printf(&cg->types_buf, "%%cev_s_%.*s = type { ",
                           (int)sn.len, sn.ptr);
            for (size_t j = 0u; j < sd->field_count; j++) {
                if (j > 0u) cev_buf_puts(&cg->types_buf, ", ");
                sd->fields[j].ll_field_idx = (uint32_t)j;
                cev_ll_emit_value_type_to(&cg->types_buf, sd->fields[j].resolved_type);
            }
            cev_buf_puts(&cg->types_buf, " }\n");
        } else {
            cev_buf_printf(&cg->types_buf, "%%cev_s_%.*s = type <{ ",
                           (int)sn.len, sn.ptr);
            uint64_t pos = 0u;
            uint32_t ll_idx = 0u;
            for (size_t j = 0u; j < sd->field_count; j++) {
                uint64_t off = sd->fields[j].layout_offset;
                if (off > pos) {
                    if (ll_idx > 0u) cev_buf_puts(&cg->types_buf, ", ");
                    cev_buf_printf(&cg->types_buf, "[%llu x i8]", (unsigned long long)(off - pos));
                    ll_idx++;
                    pos = off;
                }
                if (ll_idx > 0u) cev_buf_puts(&cg->types_buf, ", ");
                sd->fields[j].ll_field_idx = ll_idx++;
                cev_ll_emit_value_type_to(&cg->types_buf, sd->fields[j].resolved_type);
                pos += cev_ll_type_layout(sd->fields[j].resolved_type).size;
            }
            if (sd->layout_size > pos) {
                if (ll_idx > 0u) cev_buf_puts(&cg->types_buf, ", ");
                cev_buf_printf(&cg->types_buf, "[%llu x i8]", (unsigned long long)(sd->layout_size - pos));
                ll_idx++;
            }
            cev_buf_puts(&cg->types_buf, " }>\n");
        }
    }
    for (size_t i = 0u; i < prog->enum_count; i++) {
        CevEnumDecl *ed = prog->enums[i];
        if (!ed->has_payload) continue;
        if (ed->layout_state != 2u) {
            SemaType tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.kind = STY_ENUM;
            tmp.as.enm.decl = ed;
            (void)cev_ll_type_layout(&tmp);
        }
        CevStr en = cev_ll_enum_sym(ed);
        if (!ed->ll_is_packed_repr) {
            uint64_t max_sz = cev_llcg_enum_payload_size_bytes(ed);
            cev_buf_printf(&cg->types_buf, "%%cev_e_%.*s = type { ",
                           (int)en.len, en.ptr);
            cev_ll_emit_type_to(&cg->types_buf, ed->resolved_tag_type);
            if (max_sz == 0u) {
                cev_buf_puts(&cg->types_buf, ", [0 x i8] }\n");
            } else {
                uint64_t unit = cev_llcg_emit_enum_pay_unit_bytes(ed);
                uint64_t count = (max_sz + unit - 1u) / unit;
                if (count == 0u) count = 1u;
                cev_buf_printf(&cg->types_buf, ", [%llu x i%llu] }\n",
                               (unsigned long long)count, (unsigned long long)(unit * 8u));
            }
        } else {
            uint64_t tag_sz = cev_ll_type_layout(ed->resolved_tag_type).size;
            uint64_t pay_off = cev_enum_payload_offset(ed);
            uint64_t pay_sz = (ed->layout_size > pay_off) ? (ed->layout_size - pay_off) : 0u;
            cev_buf_printf(&cg->types_buf, "%%cev_e_%.*s = type <{ ",
                           (int)en.len, en.ptr);
            cev_ll_emit_type_to(&cg->types_buf, ed->resolved_tag_type);
            if (pay_off > tag_sz) {
                cev_buf_printf(&cg->types_buf, ", [%llu x i8]", (unsigned long long)(pay_off - tag_sz));
            }
            cev_buf_printf(&cg->types_buf, ", [%llu x i8] }>\n", (unsigned long long)pay_sz);
        }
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
                       cev_llcg_ll_type(cg, fn->resolved_ret_type),
                       (int)fn->name.len, fn->name.ptr);
        for (size_t j = 0u; j < fn->param_count; j++) {
            if (j > 0u) cev_buf_puts(&cg->globals_buf, ", ");
            cev_ll_emit_type_to(&cg->globals_buf, fn->params[j].resolved_type);
        }
        if (fn->is_c_variadic) {
            if (fn->param_count > 0u) cev_buf_puts(&cg->globals_buf, ", ");
            cev_buf_puts(&cg->globals_buf, "...");
        }
        cev_buf_puts(&cg->globals_buf, ")\n");
    }
    cev_buf_putc(&cg->globals_buf, '\n');
}

static void emit_function(LlCg *cg, const CevFnDecl *fn) {
    if (fn->is_inline || fn->is_comptime || fn->is_poly_template) {
        return;
    }
    if ((fn->is_extern || fn->is_handler) && fn->body == NULL) {
        return;
    }
    if (!fn->is_reachable) {
        if (fn->is_reentrant) {
            MirFn dead_mir;
            (void)cev_mir_lower_fn(fn, cg->arena, cg->diags, &dead_mir);
        }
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
    cg->frame_needs_packed = false;
    cg->frame_byte_off = 0u;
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
        cg->frame_byte_off = (fn->is_reentrant ? 144u : 96u) +
                             (cg->has_shadow_pool ? (cg->frame_plan.pool_i64_count * 8u) : 0u);
        for (uint32_t i = 0u; i < mir_fn.local_count; i++) {
            if (cg->frame_plan.local_kinds[i] == CEV_SLOT_FRAME_ONLY &&
                mir_fn.locals[i].type != NULL && !cev_type_is_zst(mir_fn.locals[i].type)) {
                CevLlLayout lo = cev_ll_type_layout(mir_fn.locals[i].type);
                if (lo.align > 8u || cev_type_has_custom_layout(mir_fn.locals[i].type)) {
                    cg->frame_needs_packed = true;
                    break;
                }
            }
        }
    }

    /* Pre-allocate slots for all MIR locals [0..mir_fn.local_count-1]. */
    for (uint32_t i = 0u; i < mir_fn.local_count; i++) {
        cev_llcg_alloc_local_slot(cg, i, mir_fn.locals[i].type);
    }

    if (fn->is_extern) {
        /* Exported extern sync fn definition using native C ABI (ccc, no %w). */
        cev_buf_printf(&cg->fns_buf, "define %s @%.*s(",
                       cev_llcg_ll_type(cg, fn->resolved_ret_type),
                       (int)fn->name.len, fn->name.ptr);
        for (size_t i = 0u; i < fn->param_count; i++) {
            if (i > 0u) cev_buf_puts(&cg->fns_buf, ", ");
            cev_buf_printf(&cg->fns_buf, "%s %%arg_%zu",
                           cev_llcg_ll_type(cg, fn->params[i].resolved_type), i);
        }
        cev_buf_printf(&cg->fns_buf, ") %s{\nentry:\n", cg->fn_san_attrs);

        for (size_t i = 0u; i < fn->param_count; i++) {
            char arg_name[32];
            snprintf(arg_name, sizeof(arg_name), "%%arg_%zu", i);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, fn->params[i].local_id),
                           fn->params[i].resolved_type, arg_name);
        }
        cev_llcg_emit_br(cg, cev_llcg_mir_bb_lbl(cg, 0u));
        cev_llcg_emit_mir_blocks(cg);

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
        CevStr fs = cev_ll_fn_sym(fn);
        const char *ret_ll = cev_type_is_zst(fn->resolved_ret_type)
                                 ? "void"
                                 : cev_llcg_ll_type(cg, fn->resolved_ret_type);
        cev_buf_printf(&cg->fns_buf, "define %spreserve_nonecc %s @cev_fn_%.*s(ptr %%w",
                       fn->is_pub ? "" : "internal ",
                       ret_ll,
                       (int)fs.len, fs.ptr);
        for (size_t i = 0u; i < fn->param_count; i++) {
            if (cev_type_is_zst(fn->params[i].resolved_type)) continue;
            cev_buf_printf(&cg->fns_buf, ", %s %%arg_%zu",
                           cev_llcg_ll_type(cg, fn->params[i].resolved_type), i);
        }
        cev_buf_printf(&cg->fns_buf, ") %s{\nentry:\n", cg->fn_san_attrs);

        for (size_t i = 0u; i < fn->param_count; i++) {
            if (cev_type_is_zst(fn->params[i].resolved_type)) continue;
            char arg_name[32];
            snprintf(arg_name, sizeof(arg_name), "%%arg_%zu", i);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, fn->params[i].local_id),
                           fn->params[i].resolved_type, arg_name);
        }
        cev_llcg_emit_br(cg, cev_llcg_mir_bb_lbl(cg, 0u));
        cev_llcg_emit_mir_blocks(cg);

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
    uint64_t abytes = cev_llcg_fn_args_layout_size(&fn_ty, &uses_sret);
    const char *args_ll = cev_llcg_build_args_ll_type(cg, &fn_ty);
    cg->ret_uses_sret = uses_sret;
    if (uses_sret) {
        SemaType ptr_ty;
        memset(&ptr_ty, 0, sizeof(ptr_ty));
        ptr_ty.kind = STY_PTR;
        cg->sret_slot = cev_llcg_alloc_frame_fixed_slot(cg, &ptr_ty);
    }

    cev_llcg_emit_label(cg, "state_0");
    if (uses_sret || fn->param_count > 0u) {
        const char *args_p = cev_llcg_fresh_tmp(cg);
        CevStr fs = cev_ll_fn_sym(fn);
        size_t args_idx = fn->is_reentrant ? 2u : 1u;
        cev_ll_gep_named(&cg->body_buf, args_p, "%Frame_", fs, "%frame", args_idx);
        const char *unpack_src = args_p;
        if (abytes > 32u) {
            const char *pi = cev_llcg_fresh_tmp(cg);
            const char *pp = cev_llcg_fresh_tmp(cg);
            cev_ll_load(&cg->body_buf, pi, "i64", args_p, 8u);
            cev_ll_cast(&cg->body_buf, pp, "inttoptr", "i64", pi, "ptr");
            unpack_src = pp;
        }
        size_t fi = 0u;
        if (uses_sret) {
            const char *fp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, fp, args_ll, unpack_src, (size_t)(fi++));
            SemaType ptr_ty;
            memset(&ptr_ty, 0, sizeof(ptr_ty));
            ptr_ty.kind = STY_PTR;
            const char *sp = cev_llcg_emit_load_val(cg, fp, &ptr_ty);
            cev_llcg_emit_store_val(cg, cev_llcg_slot_ptr(cg, cg->sret_slot), &ptr_ty, sp);
        }
        for (size_t i = 0u; i < fn->param_count; i++) {
            const SemaType *pt = fn->params[i].resolved_type;
            if (cev_type_is_zst(pt)) {
                fi++;
                continue;
            }
            const char *fp = cev_llcg_fresh_tmp(cg);
            cev_ll_gep_struct(&cg->body_buf, fp, args_ll, unpack_src, (size_t)(fi++));
            const char *dst_p = cev_llcg_slot_ptr(cg, fn->params[i].local_id);
            if (cev_llcg_is_large_aggregate(pt)) {
                cev_llcg_emit_memcpy_bytes(cg, dst_p, fp, cev_ll_type_layout(pt).size);
            } else {
                const char *pv = cev_llcg_emit_load_val(cg, fp, pt);
                cev_llcg_emit_store_val(cg, dst_p, pt, pv);
            }
        }
    }
    cev_llcg_emit_br(cg, cev_llcg_mir_bb_lbl(cg, 0u));
    cev_llcg_emit_mir_blocks(cg);

    if (cg->resume_count != cg->frame_plan.cut_count) {
        cev_diag_errorf(cg->diags, fn->span,
                        "internal frame planner error in '%.*s': cut count mismatch (%zu vs %zu)",
                        (int)fn->name.len, fn->name.ptr,
                        cg->resume_count, cg->frame_plan.cut_count);
        return;
    }

    /* Emit %Frame_<name> definition: hdr, [reentrant hdr], [4 x i64] args, optional [W x i64] shadow pool, fixed fields. */
    CevStr fs_def = cev_ll_fn_sym(fn);
    const char *open_b = cg->frame_needs_packed ? "<{" : "{";
    const char *close_b = cg->frame_needs_packed ? "}>" : "}";
    if (fn->is_reentrant) {
        cev_buf_printf(&cg->types_buf, "%%Frame_%.*s = type %s %%CevFrameHdr, %%CevUserReentrantHdr, [4 x i64]",
                       (int)fs_def.len, fs_def.ptr, open_b);
    } else {
        cev_buf_printf(&cg->types_buf, "%%Frame_%.*s = type %s %%CevFrameHdr, [4 x i64]",
                       (int)fs_def.len, fs_def.ptr, open_b);
    }
    if (cg->has_shadow_pool) {
        cev_buf_printf(&cg->types_buf, ", [%llu x i64]",
                       (unsigned long long)cg->frame_plan.pool_i64_count);
    }
    for (size_t i = 0u; i < cg->frame_field_count; i++) {
        cev_buf_printf(&cg->types_buf, ", %s", cg->frame_fields[i]);
    }
    cev_buf_printf(&cg->types_buf, " %s\n", close_b);
    cev_buf_printf(&cg->globals_buf,
                   "@cev_fn_desc_%.*s = internal constant %%CevAsyncFnDesc "
                   "{ ptr @cev_fn_%.*s_step, i64 ptrtoint (ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64) }, align 8\n",
                   (int)fs_def.len, fs_def.ptr,
                   (int)fs_def.len, fs_def.ptr,
                   (int)fs_def.len, fs_def.ptr);

    cev_buf_printf(&cg->fns_buf,
                   "define %spreserve_nonecc void @cev_fn_%.*s_step(ptr %%w, ptr %%frame) %s{\n"
                   "entry:\n",
                   fn->is_pub ? "" : "internal ",
                   (int)fs_def.len, fs_def.ptr,
                   cg->fn_san_attrs);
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

static void emit_suspend_call_void0(CevBuf *buf,
                                    const char *callee_step_sym,
                                    const char *frame_size_expr,
                                    size_t next_ip,
                                    size_t tmp_base) {
    cev_buf_printf(buf,
        "  %%s%zu_sqe = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_SQE) "\n"
        "  call void @llvm.memset.p0.i64(ptr align 8 %%s%zu_sqe, i8 0, i64 64, i1 false)\n"
        "  %%s%zu_op = getelementptr inbounds %%CevSqe, ptr %%s%zu_sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_OPCODE) "\n"
        "  store i16 1, ptr %%s%zu_op, align 8\n"
        "  %%s%zu_tg = getelementptr inbounds %%CevSqe, ptr %%s%zu_sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_TARGET) "\n"
        "  %%s%zu_fni = ptrtoint ptr %s to i64\n"
        "  store i64 %%s%zu_fni, ptr %%s%zu_tg, align 8\n"
        "  %%s%zu_ud = getelementptr inbounds %%CevSqe, ptr %%s%zu_sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_USER_DATA) "\n"
        "  %%s%zu_fri = ptrtoint ptr %%frame to i64\n"
        "  store i64 %%s%zu_fri, ptr %%s%zu_ud, align 8\n"
        "  %%s%zu_ax = getelementptr inbounds %%CevSqe, ptr %%s%zu_sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n"
        "  %%s%zu_fsz = %s\n"
        "  store i64 %%s%zu_fsz, ptr %%s%zu_ax, align 8\n"
        "  %%s%zu_ipp = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n"
        "  store i32 %zu, ptr %%s%zu_ipp, align 8\n"
        "  musttail call preserve_nonecc void @cev_fast_call_sqe(ptr %%w, ptr null)\n"
        "  ret void\n",
        tmp_base, tmp_base, tmp_base, tmp_base, tmp_base,
        tmp_base, tmp_base, tmp_base, callee_step_sym, tmp_base, tmp_base,
        tmp_base, tmp_base, tmp_base, tmp_base, tmp_base,
        tmp_base, tmp_base, tmp_base, frame_size_expr, tmp_base, tmp_base,
        tmp_base, next_ip, tmp_base);
}

static bool prog_has_pkg_lifecycle(const CevProgram *prog) {
    for (size_t i = 0u; i < prog->pkg_count; i++) {
        if (prog->pkgs[i].init_fn != NULL || prog->pkgs[i].fini_fn != NULL) {
            return true;
        }
    }
    return false;
}

static void emit_pkg_lifecycle_ir(LlCg *cg, const CevProgram *prog, const CevFnDecl *main_fn) {
    size_t n_pkgs = prog->pkg_count;
    uint32_t *deps = cev_arena_alloc(cg->arena, (n_pkgs > 0u ? n_pkgs : 1u) * sizeof(uint32_t), sizeof(uint32_t));
    if (deps == NULL) {
        cg->diags->oom = true;
        return;
    }

    for (size_t pid = 0u; pid < n_pkgs; pid++) {
        const CevPkgInfo *pkg = &prog->pkgs[pid];
        const CevFnDecl *init_fn = pkg->init_fn;
        const CevFnDecl *fini_fn = pkg->fini_fn;

        /* Static idempotency flag for this package's ensure_init. */
        cev_buf_printf(&cg->globals_buf,
                       "@__cev_pkg_%zu_init_done = internal global i8 0, align 1\n", pid);

        /* Static intrusive LIFO fini node (and Track 2 adapter if fini is Track 1 / sync). */
        if (fini_fn != NULL) {
            CevStr fs = cev_ll_fn_sym(fini_fn);
            if (fini_fn->lower_as_frame) {
                cev_buf_printf(&cg->globals_buf,
                    "@__cev_pkg_%zu_fini_node = internal global %%CevPkgFiniNode "
                    "{ ptr null, ptr @cev_fn_%.*s_step, i64 ptrtoint (ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64) }, align 8\n",
                    pid, (int)fs.len, fs.ptr, (int)fs.len, fs.ptr);
            } else {
                cev_buf_printf(&cg->fns_buf,
                    "define internal preserve_nonecc void @__cev_pkg_%zu_fini_step(ptr %%w, ptr %%frame) %s{\n"
                    "entry:\n"
                    "  call preserve_nonecc void @cev_fn_%.*s(ptr %%w)\n"
                    "  %%scqe = getelementptr inbounds %%CevWorker, ptr %%w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_CQE) "\n"
                    "  %%tag_p = getelementptr inbounds %%CevCqe, ptr %%scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n"
                    "  store i32 0, ptr %%tag_p, align 8\n"
                    "  %%p0_p = getelementptr inbounds %%CevCqe, ptr %%scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
                    "  store i64 0, ptr %%p0_p, align 8\n"
                    "  %%p1_p = getelementptr inbounds %%CevCqe, ptr %%scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 1\n"
                    "  store i64 0, ptr %%p1_p, align 8\n"
                    "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %%w, ptr %%frame)\n"
                    "  ret void\n"
                    "}\n\n",
                    pid, cg->fn_san_attrs, (int)fs.len, fs.ptr);
                cev_buf_printf(&cg->globals_buf,
                    "@__cev_pkg_%zu_fini_node = internal global %%CevPkgFiniNode "
                    "{ ptr null, ptr @__cev_pkg_%zu_fini_step, i64 64 }, align 8\n",
                    pid, pid);
            }
        }

        /* Collect unique direct package imports in deterministic source order. */
        size_t dep_count = 0u;
        for (size_t fi = 0u; fi < prog->file_count; fi++) {
            if (prog->files[fi].pkg_id != (uint32_t)pid) continue;
            for (size_t ii = 0u; ii < prog->files[fi].import_count; ii++) {
                const CevImportDecl *imp = &prog->files[fi].imports[ii];
                if (!imp->resolved || imp->target_pkg_id == (uint32_t)pid ||
                    imp->target_pkg_id >= n_pkgs) {
                    continue;
                }
                bool dup = false;
                for (size_t k = 0u; k < dep_count; k++) {
                    if (deps[k] == imp->target_pkg_id) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    deps[dep_count++] = imp->target_pkg_id;
                }
            }
        }

        bool init_is_async = (init_fn != NULL && init_fn->lower_as_frame);
        size_t suspend_count = dep_count + (init_is_async ? 1u : 0u);

        cev_buf_printf(&cg->fns_buf,
            "define internal preserve_nonecc void @__cev_pkg_%zu_ensure_init_step(ptr %%w, ptr %%frame) %s{\n"
            "entry:\n", pid, cg->fn_san_attrs);

        if (suspend_count == 0u) {
            cev_buf_printf(&cg->fns_buf,
                "  %%done_v = load i8, ptr @__cev_pkg_%zu_init_done, align 1\n"
                "  %%is_done = icmp ne i8 %%done_v, 0\n"
                "  br i1 %%is_done, label %%ret_done, label %%do_init\n"
                "do_init:\n", pid);
            if (init_fn != NULL) {
                CevStr isym = cev_ll_fn_sym(init_fn);
                cev_buf_printf(&cg->fns_buf,
                    "  call preserve_nonecc void @cev_fn_%.*s(ptr %%w)\n",
                    (int)isym.len, isym.ptr);
            }
            if (fini_fn != NULL) {
                cev_buf_printf(&cg->fns_buf,
                    "  call void @cev_rt_register_fini(ptr %%w, ptr @__cev_pkg_%zu_fini_node)\n",
                    pid);
            }
            cev_buf_printf(&cg->fns_buf,
                "  store i8 1, ptr @__cev_pkg_%zu_init_done, align 1\n"
                "  br label %%ret_done\n", pid);
        } else {
            cev_buf_puts(&cg->fns_buf,
                "  %ip_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n"
                "  %ip = load i32, ptr %ip_p, align 8\n"
                "  switch i32 %ip, label %ip_bad [\n"
                "    i32 0, label %st_0\n");
            for (size_t s = 1u; s <= suspend_count; s++) {
                cev_buf_printf(&cg->fns_buf, "    i32 %zu, label %%st_%zu\n", s, s);
            }
            cev_buf_printf(&cg->fns_buf,
                "  ]\n"
                "ip_bad:\n"
                "  unreachable\n"
                "st_0:\n"
                "  %%done_v = load i8, ptr @__cev_pkg_%zu_init_done, align 1\n"
                "  %%is_done = icmp ne i8 %%done_v, 0\n"
                "  br i1 %%is_done, label %%ret_done, label %%run_0\n", pid);

            for (size_t d = 0u; d < dep_count; d++) {
                char dep_sym[64];
                snprintf(dep_sym, sizeof(dep_sym), "@__cev_pkg_%u_ensure_init_step", deps[d]);
                if (d == 0u) {
                    cev_buf_puts(&cg->fns_buf, "run_0:\n");
                } else {
                    cev_buf_printf(&cg->fns_buf, "st_%zu:\n", d);
                }
                emit_suspend_call_void0(&cg->fns_buf, dep_sym, "add i64 0, 64", d + 1u, d);
            }

            if (dep_count == 0u) {
                cev_buf_puts(&cg->fns_buf, "run_0:\n");
            } else {
                cev_buf_printf(&cg->fns_buf, "st_%zu:\n", dep_count);
            }

            if (init_is_async) {
                CevStr isym = cev_ll_fn_sym(init_fn);
                char init_sym[256];
                char fsz_expr[256];
                snprintf(init_sym, sizeof(init_sym), "@cev_fn_%.*s_step", (int)isym.len, isym.ptr);
                snprintf(fsz_expr, sizeof(fsz_expr),
                         "ptrtoint ptr getelementptr (%%Frame_%.*s, ptr null, i32 1) to i64",
                         (int)isym.len, isym.ptr);
                emit_suspend_call_void0(&cg->fns_buf, init_sym, fsz_expr,
                                        dep_count + 1u, dep_count);
                cev_buf_printf(&cg->fns_buf, "st_%zu:\n", dep_count + 1u);
            } else if (init_fn != NULL) {
                CevStr isym = cev_ll_fn_sym(init_fn);
                cev_buf_printf(&cg->fns_buf,
                    "  call preserve_nonecc void @cev_fn_%.*s(ptr %%w)\n",
                    (int)isym.len, isym.ptr);
            }

            if (fini_fn != NULL) {
                cev_buf_printf(&cg->fns_buf,
                    "  call void @cev_rt_register_fini(ptr %%w, ptr @__cev_pkg_%zu_fini_node)\n",
                    pid);
            }
            cev_buf_printf(&cg->fns_buf,
                "  store i8 1, ptr @__cev_pkg_%zu_init_done, align 1\n"
                "  br label %%ret_done\n", pid);
        }

        cev_buf_puts(&cg->fns_buf,
            "ret_done:\n"
            "  %scqe = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_CQE) "\n"
            "  %tag_p = getelementptr inbounds %CevCqe, ptr %scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n"
            "  store i32 0, ptr %tag_p, align 8\n"
            "  %p0_p = getelementptr inbounds %CevCqe, ptr %scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
            "  store i64 0, ptr %p0_p, align 8\n"
            "  %p1_p = getelementptr inbounds %CevCqe, ptr %scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 1\n"
            "  store i64 0, ptr %p1_p, align 8\n"
            "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)\n"
            "  ret void\n"
            "}\n\n");
    }

    /* Emit root entry wrapper: await pkg_0_ensure_init -> await main -> forward exit code. */
    (void)main_fn;
    cev_buf_printf(&cg->fns_buf,
        "define internal preserve_nonecc void @__cev_entry_step(ptr %%w, ptr %%frame) %s{\n"
        "entry:\n"
        "  %%ip_p = getelementptr inbounds %%CevFrameHdr, ptr %%frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_IP) "\n"
        "  %%ip = load i32, ptr %%ip_p, align 8\n"
        "  switch i32 %%ip, label %%ip_bad [\n"
        "    i32 0, label %%st_init\n"
        "    i32 1, label %%st_main\n"
        "    i32 2, label %%st_done\n"
        "  ]\n"
        "ip_bad:\n"
        "  unreachable\n"
        "st_init:\n", cg->fn_san_attrs);
    emit_suspend_call_void0(&cg->fns_buf, "@__cev_pkg_0_ensure_init_step", "add i64 0, 64", 1u, 0u);
    cev_buf_puts(&cg->fns_buf, "st_main:\n");
    emit_suspend_call_void0(&cg->fns_buf, "@cev_fn_main_step",
                            "ptrtoint ptr getelementptr (%Frame_main, ptr null, i32 1) to i64",
                            2u, 1u);
    cev_buf_puts(&cg->fns_buf,
        "st_done:\n"
        "  %inbox_p = getelementptr inbounds %CevFrameHdr, ptr %frame, i32 0, i32 " CEV_ABI_STR(CEV_FRAME_HDR_IDX_INBOX) "\n"
        "  %in_p0_p = getelementptr inbounds %CevCqe, ptr %inbox_p, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
        "  %in_p0 = load i64, ptr %in_p0_p, align 8\n"
        "  %scqe = getelementptr inbounds %CevWorker, ptr %w, i32 0, i32 " CEV_ABI_STR(CEV_WORKER_IDX_SCRATCH_CQE) "\n"
        "  %tag_p = getelementptr inbounds %CevCqe, ptr %scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_TAG) "\n"
        "  store i32 0, ptr %tag_p, align 8\n"
        "  %p0_p = getelementptr inbounds %CevCqe, ptr %scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 0\n"
        "  store i64 %in_p0, ptr %p0_p, align 8\n"
        "  %p1_p = getelementptr inbounds %CevCqe, ptr %scqe, i32 0, i32 " CEV_ABI_STR(CEV_CQE_IDX_PAYLOAD) ", i32 1\n"
        "  store i64 0, ptr %p1_p, align 8\n"
        "  musttail call preserve_nonecc void @cev_fast_ret_cqe(ptr %w, ptr %frame)\n"
        "  ret void\n"
        "}\n\n");
}

static void emit_c_main_trampoline(LlCg *cg, const CevFnDecl *main_fn,
                                   const CevFnDecl *on_exit_fn,
                                   bool has_pkg_lifecycle) {
    bool returns_i32 = (main_fn->resolved_ret_type != NULL &&
                        main_fn->resolved_ret_type->kind == STY_INT);
    cev_buf_printf(&cg->fns_buf,
        "define i32 @main(i32 %%argc, ptr %%argv) %s{\n"
        "entry:\n", cg->fn_san_attrs);
    cev_buf_puts(&cg->fns_buf,
        "  %rt = alloca %CevRt, align 64\n"
        "  %cfg = alloca %CevRtConfig, align 8\n"
        "  %sqe = alloca %CevSqe, align 8\n"
        "  %cqe = alloca %CevCqe, align 8\n"
        "  call void @cev_os_set_process_args(i32 %argc, ptr %argv)\n"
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
        "  %tg_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_TARGET) "\n");
    if (has_pkg_lifecycle) {
        cev_buf_puts(&cg->fns_buf,
            "  %fn_i = ptrtoint ptr @__cev_entry_step to i64\n"
            "  store i64 %fn_i, ptr %tg_p, align 8\n"
            "  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n"
            "  store i64 64, ptr %ax_p, align 8\n");
    } else {
        cev_buf_puts(&cg->fns_buf,
            "  %fn_i = ptrtoint ptr @cev_fn_main_step to i64\n"
            "  store i64 %fn_i, ptr %tg_p, align 8\n"
            "  %ax_p = getelementptr inbounds %CevSqe, ptr %sqe, i32 0, i32 " CEV_ABI_STR(CEV_SQE_IDX_AUX) "\n"
            "  %fsz = ptrtoint ptr getelementptr (%Frame_main, ptr null, i32 1) to i64\n"
            "  store i64 %fsz, ptr %ax_p, align 8\n");
    }
    cev_buf_puts(&cg->fns_buf,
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
        "  %run_ok = icmp eq i32 %run_rc, 0\n");
    if (has_pkg_lifecycle) {
        cev_buf_puts(&cg->fns_buf,
            "  br i1 %run_ok, label %run_fini, label %fail_destroy\n"
            "run_fini:\n"
            "  %fini_rc = call i32 @cev_rt_run_fini_stack(ptr %rt)\n"
            "  %emerg_rc2 = call i32 @cev_rt_emergency_exit_code(ptr %rt)\n"
            "  %is_emerg2 = icmp ne i32 %emerg_rc2, 0\n"
            "  br i1 %is_emerg2, label %emerg_exit2, label %check_fini\n"
            "emerg_exit2:\n"
            "  call void @cev_rt_emergency_exit_now(i32 %emerg_rc2)\n"
            "  ret i32 %emerg_rc2\n"
            "check_fini:\n"
            "  %fini_ok = icmp eq i32 %fini_rc, 0\n"
            "  br i1 %fini_ok, label %done, label %fail_destroy\n"
            "done:\n");
    } else {
        cev_buf_puts(&cg->fns_buf,
            "  br i1 %run_ok, label %done, label %fail_destroy\n"
            "done:\n");
    }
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

static void cev_llcg_emit_blob_def(LlCg *cg,
                                   const char *sym,
                                   bool is_const,
                                   const CevComptimeBlob *blob,
                                   const char *const *sub_syms);
static const char *cev_llcg_format_reloc(LlCg *cg,
                                         const CevComptimeReloc *r,
                                         const char *const *sub_syms);

static const char *emit_ll_const_init(LlCg *cg, const CevExpr *e, const SemaType *ty) {
    if (e == NULL) return "zeroinitializer";
    switch (e->kind) {
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_OPT_UNWRAP:
    case EXPR_POSTFIX_RESULT_TRAP:
    case EXPR_POSTFIX_OK_OR:
    case EXPR_RESULT_LIFT:
        return "zeroinitializer";
    case EXPR_OPT_LIFT: {
        const SemaType *inner_ty = (ty != NULL && ty->kind == STY_OPT) ? ty->as.opt.inner : e->as.unary.target->sema_type;
        return emit_ll_const_init(cg, e->as.unary.target, inner_ty);
    }
    case EXPR_DOT_VARIANT: {
        if (e->as.dot_variant.enum_decl != NULL && !e->as.dot_variant.enum_decl->has_payload) {
            const CevEnumVariant *v = &e->as.dot_variant.enum_decl->variants[e->as.dot_variant.variant_idx];
            return cev_ll_format_int_imm(cg->arena, cg->diags, e->as.dot_variant.enum_decl->resolved_tag_type,
                                  v->tag_signed, v->tag_unsigned);
        }
        return "zeroinitializer";
    }
    case EXPR_NULL:
        if (ty != NULL && ty->kind == STY_OPT && ty->as.opt.inner != NULL &&
            ty->as.opt.inner->kind == STY_ENUM) {
            const CevEnumDecl *ed = ty->as.opt.inner->as.enm.decl;
            if (!ed->has_payload) {
                return "-1";
            }
            const char *tag_ll = cev_llcg_ll_type(cg, ed->resolved_tag_type);
            if (ed->ll_is_packed_repr) {
                uint64_t tag_sz = cev_ll_type_layout(ed->resolved_tag_type).size;
                uint64_t pay_off = cev_enum_payload_offset(ed);
                uint64_t pay_sz = (ed->layout_size > pay_off) ? (ed->layout_size - pay_off) : 0u;
                CevBuf b;
                cev_buf_init(&b, cg->arena);
                cev_buf_printf(&b, "<{ %s -1", tag_ll);
                if (pay_off > tag_sz) {
                    cev_buf_printf(&b, ", [%llu x i8] zeroinitializer", (unsigned long long)(pay_off - tag_sz));
                }
                cev_buf_printf(&b, ", [%llu x i8] zeroinitializer }>", (unsigned long long)pay_sz);
                return cev_llcg_arena_dup_buf(cg, &b);
            }
            uint64_t pay_sz = cev_llcg_enum_payload_size_bytes(ed);
            if (pay_sz == 0u) {
                CevBuf b;
                cev_buf_init(&b, cg->arena);
                cev_buf_printf(&b, "{ %s -1, [0 x i8] zeroinitializer }", tag_ll);
                return cev_llcg_arena_dup_buf(cg, &b);
            }
            uint64_t unit = cev_llcg_emit_enum_pay_unit_bytes(ed);
            uint64_t count = (pay_sz + unit - 1u) / unit;
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_printf(&b, "{ %s -1, [%llu x i%u] zeroinitializer }",
                           tag_ll, (unsigned long long)count, (unsigned)(unit * 8u));
            return cev_llcg_arena_dup_buf(cg, &b);
        }
        return "null";
    case EXPR_BOOL:
        return e->as.bool_lit.value ? "1" : "0";
    case EXPR_CHAR: {
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%u", (unsigned)e->as.char_lit.value);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, tmp);
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case EXPR_INT: {
        uint64_t mag = parse_const_u64_text(e->as.num_lit.text);
        if (ty != NULL && ty->kind == STY_FLOAT) {
            double dv = e->as.num_lit.is_neg ? -(double)mag : (double)mag;
            return cev_ll_format_double_hex(cg->arena, cg->diags, dv, ty->as.float_ty.bits == 32u);
        }
        int64_t sv = e->as.num_lit.is_neg ? (int64_t)(0u - mag) : (int64_t)mag;
        uint64_t uv = e->as.num_lit.is_neg ? (0u - mag) : mag;
        return cev_ll_format_int_imm(cg->arena, cg->diags, ty, sv, uv);
    }
    case EXPR_FLOAT:
        return cev_ll_emit_float_hex(cg->arena, cg->diags, e->as.num_lit.text, e->as.num_lit.is_neg,
                              ty != NULL && ty->as.float_ty.bits == 32u);
    case EXPR_STR: {
        const char *g = cev_llcg_intern_cstr(cg, e->as.str_lit.bytes, e->as.str_lit.byte_len);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_printf(&b, "{ ptr %s, i64 %zu }", g, e->as.str_lit.byte_len);
        return cev_llcg_arena_dup_buf(cg, &b);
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
            if (cev_type_is_zst(gd->resolved_type)) {
                uint64_t al = cev_ll_type_layout(gd->resolved_type).align;
                if (al == 0u) al = 1u;
                char sbuf[48];
                snprintf(sbuf, sizeof(sbuf), "inttoptr (i64 %" PRIu64 " to ptr)", al);
                return cev_llcg_arena_strdup(cg, sbuf);
            }
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_puts(&b, "@cev_g_");
            cev_buf_put_str(&b, cev_ll_global_sym(gd));
            return cev_llcg_arena_dup_buf(cg, &b);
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
                cev_buf_put_str(&b, cev_ll_fn_sym(d));
            } else {
                cev_buf_puts(&b, "@cev_fn_");
                cev_buf_put_str(&b, cev_ll_fn_sym(d));
            }
            return cev_llcg_arena_dup_buf(cg, &b);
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
                cev_buf_put_str(&b, cev_ll_fn_sym(d));
            } else {
                cev_buf_puts(&b, "@cev_fn_");
                cev_buf_put_str(&b, cev_ll_fn_sym(d));
            }
            return cev_llcg_arena_dup_buf(cg, &b);
        }
        if (e->as.field.is_enum_val && e->as.field.enum_decl != NULL) {
            const CevEnumDecl *ed = e->as.field.enum_decl;
            const CevEnumVariant *v = &ed->variants[e->as.field.variant_idx];
            return cev_ll_format_int_imm(cg->arena, cg->diags, ed->resolved_tag_type, v->tag_signed, v->tag_unsigned);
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
        if (slen == 0u || cev_type_is_zst(t->sema_type->as.array.elem)) {
            uint64_t ealign = cev_ll_type_layout(t->sema_type->as.array.elem).align;
            if (ealign == 0u) ealign = 1u;
            cev_buf_printf(&b, "{ ptr inttoptr (i64 %llu to ptr), i64 %llu }",
                           (unsigned long long)ealign, (unsigned long long)slen);
        } else {
            CevStr gs = cev_ll_global_sym(gd);
            const char *arr_ll = cev_llcg_ll_type(cg, t->sema_type);
            cev_buf_printf(&b,
                           "{ ptr getelementptr inbounds (%s, ptr @cev_g_%.*s, i64 0, i64 %llu), i64 %llu }",
                           arr_ll, (int)gs.len, gs.ptr,
                           (unsigned long long)lo, (unsigned long long)slen);
        }
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case EXPR_ARRAY_LIT: {
        if (ty != NULL && ty->kind == STY_SLICE) {
            uint64_t ealign = cev_ll_type_layout(ty->as.slice.elem).align;
            if (ealign == 0u) ealign = 1u;
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_printf(&b, "{ ptr inttoptr (i64 %llu to ptr), i64 0 }", (unsigned long long)ealign);
            return cev_llcg_arena_dup_buf(cg, &b);
        }
        const SemaType *et = (ty != NULL && ty->kind == STY_ARRAY) ? ty->as.array.elem : NULL;
        if (et != NULL && cev_type_is_zst(et)) {
            return "zeroinitializer";
        }
        const char *elty = cev_llcg_ll_val_type(cg, et);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "[ ");
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            if (i > 0u) cev_buf_puts(&b, ", ");
            const char *iv = emit_ll_const_init(cg, e->as.array_lit.elems[i], et);
            cev_buf_printf(&b, "%s %s", elty, iv);
        }
        cev_buf_puts(&b, " ]");
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case EXPR_STRUCT_LIT: {
        const CevStructDecl *sd = (ty != NULL && ty->kind == STY_STRUCT) ? ty->as.strct.decl : NULL;
        if (sd == NULL || sd->layout_size == 0u) return "zeroinitializer";
        if (!sd->ll_is_packed_repr) {
            if (sd->field_count == 0u) return "zeroinitializer";
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_puts(&b, "{ ");
            for (size_t fi = 0u; fi < sd->field_count; fi++) {
                if (fi > 0u) cev_buf_puts(&b, ", ");
                const SemaType *ft = sd->fields[fi].resolved_type;
                const char *flty = cev_llcg_ll_val_type(cg, ft);
                const CevExpr *fval = NULL;
                for (size_t j = 0u; j < e->as.struct_lit.field_count; j++) {
                    if (cev_str_eq(e->as.struct_lit.fields[j].name, sd->fields[fi].name)) {
                        fval = e->as.struct_lit.fields[j].value;
                        break;
                    }
                }
                const char *iv = (fval != NULL && !cev_type_is_zst(ft))
                                     ? emit_ll_const_init(cg, fval, ft)
                                     : "zeroinitializer";
                cev_buf_printf(&b, "%s %s", flty, iv);
            }
            cev_buf_puts(&b, " }");
            return cev_llcg_arena_dup_buf(cg, &b);
        }
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "<{ ");
        uint64_t pos = 0u;
        bool first = true;
        for (size_t fi = 0u; fi < sd->field_count; fi++) {
            uint64_t off = cev_struct_field_offset(sd, fi);
            if (off > pos) {
                if (!first) cev_buf_puts(&b, ", ");
                cev_buf_printf(&b, "[%llu x i8] zeroinitializer", (unsigned long long)(off - pos));
                first = false;
                pos = off;
            }
            const SemaType *ft = sd->fields[fi].resolved_type;
            const char *flty = cev_llcg_ll_val_type(cg, ft);
            const CevExpr *fval = NULL;
            for (size_t j = 0u; j < e->as.struct_lit.field_count; j++) {
                if (cev_str_eq(e->as.struct_lit.fields[j].name, sd->fields[fi].name)) {
                    fval = e->as.struct_lit.fields[j].value;
                    break;
                }
            }
            const char *iv = (fval != NULL && !cev_type_is_zst(ft))
                                 ? emit_ll_const_init(cg, fval, ft)
                                 : "zeroinitializer";
            if (!first) cev_buf_puts(&b, ", ");
            cev_buf_printf(&b, "%s %s", flty, iv);
            first = false;
            pos += cev_ll_type_layout(ft).size;
        }
        if (sd->layout_size > pos) {
            if (!first) cev_buf_puts(&b, ", ");
            cev_buf_printf(&b, "[%llu x i8] zeroinitializer", (unsigned long long)(sd->layout_size - pos));
            first = false;
        }
        cev_buf_puts(&b, " }>");
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case EXPR_TUPLE_LIT: {
        if (ty == NULL || ty->kind != STY_TUPLE || e->as.tuple_lit.elem_count == 0u ||
            cev_type_is_zst(ty)) {
            return "zeroinitializer";
        }
        if (!cev_type_has_custom_layout(ty)) {
            CevBuf b;
            cev_buf_init(&b, cg->arena);
            cev_buf_puts(&b, "{ ");
            for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
                if (i > 0u) cev_buf_puts(&b, ", ");
                const SemaType *et = ty->as.tuple.elems[i];
                if (et == NULL || cev_type_is_zst(et)) {
                    cev_buf_printf(&b, "%s zeroinitializer", cev_llcg_ll_val_type(cg, et));
                } else {
                    const char *elty = cev_llcg_ll_val_type(cg, et);
                    const char *iv = emit_ll_const_init(cg, e->as.tuple_lit.elems[i], et);
                    cev_buf_printf(&b, "%s %s", elty, iv);
                }
            }
            cev_buf_puts(&b, " }");
            return cev_llcg_arena_dup_buf(cg, &b);
        }
        CevLlLayout tlo = cev_ll_type_layout(ty);
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "<{ ");
        uint64_t pos = 0u;
        bool first = true;
        for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
            const SemaType *et = ty->as.tuple.elems[i];
            if (et == NULL || cev_type_is_zst(et)) {
                if (!first) cev_buf_puts(&b, ", ");
                cev_buf_puts(&b, "{} zeroinitializer");
                first = false;
                continue;
            }
            uint64_t off = cev_tuple_elem_offset(ty, i);
            if (off > pos) {
                if (!first) cev_buf_puts(&b, ", ");
                cev_buf_printf(&b, "[%llu x i8] zeroinitializer", (unsigned long long)(off - pos));
                first = false;
                pos = off;
            }
            const char *elty = cev_llcg_ll_type(cg, et);
            const char *iv = emit_ll_const_init(cg, e->as.tuple_lit.elems[i], et);
            if (!first) cev_buf_puts(&b, ", ");
            cev_buf_printf(&b, "%s %s", elty, iv);
            first = false;
            pos += cev_ll_type_layout(et).size;
        }
        if (tlo.size > pos) {
            if (!first) cev_buf_puts(&b, ", ");
            cev_buf_printf(&b, "[%llu x i8] zeroinitializer", (unsigned long long)(tlo.size - pos));
        }
        cev_buf_puts(&b, " }>");
        return cev_llcg_arena_dup_buf(cg, &b);
    }
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN: {
        const SemaType *qt = (e->kind == EXPR_TYPE_SIZE || e->kind == EXPR_TYPE_ALIGN)
                                 ? e->as.type_query.resolved_type
                                 : e->as.unary.target->sema_type;
        CevLlLayout lo = cev_ll_type_layout(qt);
        uint64_t val = (e->kind == EXPR_TYPE_ALIGN || e->kind == EXPR_POSTFIX_ALIGN) ? lo.align : lo.size;
        char buf[32];
        snprintf(buf, sizeof(buf), "%" PRIu64, val);
        return cev_llcg_arena_strdup(cg, buf);
    }
    case EXPR_TYPE_OWNERSHIP: {
        uint64_t val = (uint64_t)cev_type_ownership(e->as.type_query.resolved_type);
        char buf[32];
        snprintf(buf, sizeof(buf), "%" PRIu64, val);
        return cev_llcg_arena_strdup(cg, buf);
    }
    case EXPR_TYPE_INFO:
    case EXPR_TYPE_OF: {
        const SemaType *qt = (e->kind == EXPR_TYPE_INFO)
                                 ? e->as.type_query.resolved_type
                                 : e->as.unary.target->sema_type;
        return cev_llcg_intern_type_node(cg, qt);
    }
    case EXPR_CALL:
    case EXPR_BUILTIN_CALL: {
        if (((e->kind == EXPR_CALL) || cev_str_eq_cstr(e->as.builtin.name, "@comptime")) &&
            e->comptime_val != NULL) {
            const CevComptimeVal *cv = e->comptime_val;
            if (ty == NULL || cev_type_is_zst(ty)) return "zeroinitializer";
            if (ty->kind == STY_BOOL) {
                return (cv->root.size > 0u && cv->root.bytes[0] != 0u) ? "1" : "0";
            }
            if (ty->kind == STY_INT) {
                uint64_t raw = 0u;
                uint64_t nb = ty->as.int_ty.bits / 8u;
                for (uint64_t b = 0u; b < nb && b < cv->root.size; b++) {
                    raw |= ((uint64_t)cv->root.bytes[b]) << (b * 8u);
                }
                int64_t sv = (ty->as.int_ty.bits == 8u) ? (int64_t)(int8_t)raw
                           : (ty->as.int_ty.bits == 16u) ? (int64_t)(int16_t)raw
                           : (ty->as.int_ty.bits == 32u) ? (int64_t)(int32_t)raw
                           : (int64_t)raw;
                return cev_ll_format_int_imm(cg->arena, cg->diags, ty, sv, raw);
            }
            if (ty->kind == STY_FLOAT) {
                double dv = 0.0;
                if (ty->as.float_ty.bits == 32u && cv->root.size >= 4u) {
                    uint32_t u = (uint32_t)cv->root.bytes[0] | ((uint32_t)cv->root.bytes[1] << 8) |
                                 ((uint32_t)cv->root.bytes[2] << 16) | ((uint32_t)cv->root.bytes[3] << 24);
                    float fv = 0.0f;
                    memcpy(&fv, &u, 4u);
                    dv = (double)fv;
                } else if (cv->root.size >= 8u) {
                    uint64_t u = 0u;
                    for (unsigned b = 0u; b < 8u; b++) u |= ((uint64_t)cv->root.bytes[b]) << (b * 8u);
                    memcpy(&dv, &u, 8u);
                }
                return cev_ll_format_double_hex(cg->arena, cg->diags, dv, ty->as.float_ty.bits == 32u);
            }
            if (ty->kind == STY_STR || ty->kind == STY_SLICE) {
                const char **sub_syms = NULL;
                if (cv->blob_count > 0u) {
                    sub_syms = cev_arena_alloc(cg->arena, cv->blob_count * sizeof(const char *), sizeof(void *));
                    if (sub_syms == NULL) {
                        cg->diags->oom = true;
                        return "zeroinitializer";
                    }
                    for (size_t i = 0u; i < cv->blob_count; i++) {
                        char nm[48];
                        snprintf(nm, sizeof(nm), "@cev_ct_%zu", cg->ct_id++);
                        sub_syms[i] = cev_llcg_arena_strdup(cg, nm);
                    }
                    for (size_t i = 0u; i < cv->blob_count; i++) {
                        cev_llcg_emit_blob_def(cg, sub_syms[i], true, &cv->blobs[i], sub_syms);
                    }
                }
                uint64_t slen = 0u;
                for (unsigned b = 0u; b < 8u && (8u + b) < cv->root.size; b++) {
                    slen |= ((uint64_t)cv->root.bytes[8u + b]) << (b * 8u);
                }
                const char *ptr_expr = "null";
                if (cv->root.reloc_count > 0u && cv->root.relocs[0].offset == 0u) {
                    ptr_expr = cev_llcg_format_reloc(cg, &cv->root.relocs[0], sub_syms);
                } else {
                    uint64_t raw_p = 0u;
                    for (unsigned b = 0u; b < 8u && b < cv->root.size; b++) {
                        raw_p |= ((uint64_t)cv->root.bytes[b]) << (b * 8u);
                    }
                    CevBuf pb;
                    cev_buf_init(&pb, cg->arena);
                    cev_buf_printf(&pb, "inttoptr (i64 %llu to ptr)", (unsigned long long)raw_p);
                    ptr_expr = cev_llcg_arena_dup_buf(cg, &pb);
                }
                CevBuf b;
                cev_buf_init(&b, cg->arena);
                cev_buf_printf(&b, "{ ptr %s, i64 %llu }", ptr_expr, (unsigned long long)slen);
                return cev_llcg_arena_dup_buf(cg, &b);
            }
            if (ty->kind == STY_PTR || (ty->kind == STY_OPT && ty->as.opt.inner->kind == STY_PTR)) {
                if (cv->root.reloc_count > 0u && cv->root.relocs[0].offset == 0u) {
                    const char **sub_syms = NULL;
                    if (cv->blob_count > 0u) {
                        sub_syms = cev_arena_alloc(cg->arena, cv->blob_count * sizeof(const char *), sizeof(void *));
                        if (sub_syms == NULL) { cg->diags->oom = true; return "null"; }
                        for (size_t i = 0u; i < cv->blob_count; i++) {
                            char nm[48];
                            snprintf(nm, sizeof(nm), "@cev_ct_%zu", cg->ct_id++);
                            sub_syms[i] = cev_llcg_arena_strdup(cg, nm);
                        }
                        for (size_t i = 0u; i < cv->blob_count; i++) {
                            cev_llcg_emit_blob_def(cg, sub_syms[i], true, &cv->blobs[i], sub_syms);
                        }
                    }
                    return cev_llcg_format_reloc(cg, &cv->root.relocs[0], sub_syms);
                }
                return "null";
            }
        }
        return "zeroinitializer";
    }
    default:
        return "zeroinitializer";
    }
}

static const char *cev_llcg_format_reloc(LlCg *cg,
                                         const CevComptimeReloc *r,
                                         const char *const *sub_syms) {
    const char *base_sym = "null";
    switch (r->kind) {
    case CT_RELOC_BLOB:
        base_sym = (sub_syms != NULL) ? sub_syms[r->blob_idx] : "null";
        break;
    case CT_RELOC_TYPE_NODE:
        base_sym = cev_llcg_intern_type_node(cg, r->type_target);
        break;
    case CT_RELOC_GLOBAL: {
        CevBuf b;
        cev_buf_init(&b, cg->arena);
        cev_buf_puts(&b, "@cev_g_");
        cev_buf_put_str(&b, cev_ll_global_sym(r->global_target));
        base_sym = cev_llcg_arena_dup_buf(cg, &b);
        break;
    }
    case CT_RELOC_CSTR:
        base_sym = cev_llcg_intern_cstr(cg, r->str_bytes, r->str_len);
        break;
    }
    if (r->addend == 0u) return base_sym;
    CevBuf b;
    cev_buf_init(&b, cg->arena);
    cev_buf_printf(&b, "getelementptr (i8, ptr %s, i64 %llu)", base_sym, (unsigned long long)r->addend);
    return cev_llcg_arena_dup_buf(cg, &b);
}

static void emit_c_bytes_literal(CevBuf *out, const uint8_t *bytes, uint64_t len) {
    cev_buf_puts(out, "c\"");
    for (uint64_t i = 0u; i < len; i++) {
        uint8_t c = bytes[i];
        if (c >= 32u && c <= 126u && c != '"' && c != '\\') {
            cev_buf_putc(out, (char)c);
        } else {
            cev_buf_printf(out, "\\%02X", (unsigned)c);
        }
    }
    cev_buf_putc(out, '"');
}

static void cev_llcg_emit_blob_def(LlCg *cg,
                                   const char *sym,
                                   bool is_const,
                                   const CevComptimeBlob *blob,
                                   const char *const *sub_syms) {
    uint64_t al = blob->align > 0u ? blob->align : 1u;
    if (blob->size == 0u) {
        cev_buf_printf(&cg->globals_buf, "%s = internal %s [1 x i8] zeroinitializer, align %" PRIu64 "\n",
                       sym, is_const ? "constant" : "global", al);
        return;
    }
    if (blob->reloc_count == 0u) {
        CevBuf def;
        cev_buf_init(&def, cg->arena);
        cev_buf_printf(&def, "%s = internal %s [%" PRIu64 " x i8] ",
                       sym, is_const ? "constant" : "global", blob->size);
        emit_c_bytes_literal(&def, blob->bytes, blob->size);
        cev_buf_printf(&def, ", align %" PRIu64 "\n", al);
        cev_buf_put_str(&cg->globals_buf, cev_buf_finish(&def));
        return;
    }
    /* Resolve all relocation targets BEFORE appending this definition to globals_buf. */
    const char **rsyms = cev_arena_alloc(cg->arena, blob->reloc_count * sizeof(const char *), sizeof(void *));
    if (rsyms == NULL) {
        cg->diags->oom = true;
        return;
    }
    for (size_t i = 0u; i < blob->reloc_count; i++) {
        rsyms[i] = cev_llcg_format_reloc(cg, &blob->relocs[i], sub_syms);
    }

    CevBuf ty_b, val_b;
    cev_buf_init(&ty_b, cg->arena);
    cev_buf_init(&val_b, cg->arena);
    cev_buf_puts(&ty_b, "<{ ");
    cev_buf_puts(&val_b, "<{ ");

    uint64_t pos = 0u;
    bool first = true;
    for (size_t i = 0u; i < blob->reloc_count; i++) {
        uint64_t ro = blob->relocs[i].offset;
        if (ro > pos) {
            uint64_t gap = ro - pos;
            if (!first) { cev_buf_puts(&ty_b, ", "); cev_buf_puts(&val_b, ", "); }
            cev_buf_printf(&ty_b, "[%" PRIu64 " x i8]", gap);
            cev_buf_printf(&val_b, "[%" PRIu64 " x i8] ", gap);
            emit_c_bytes_literal(&val_b, blob->bytes + pos, gap);
            first = false;
        }
        if (!first) { cev_buf_puts(&ty_b, ", "); cev_buf_puts(&val_b, ", "); }
        cev_buf_puts(&ty_b, "ptr");
        cev_buf_printf(&val_b, "ptr %s", rsyms[i]);
        first = false;
        pos = ro + 8u;
    }
    if (pos < blob->size) {
        uint64_t tail = blob->size - pos;
        if (!first) { cev_buf_puts(&ty_b, ", "); cev_buf_puts(&val_b, ", "); }
        cev_buf_printf(&ty_b, "[%" PRIu64 " x i8]", tail);
        cev_buf_printf(&val_b, "[%" PRIu64 " x i8] ", tail);
        emit_c_bytes_literal(&val_b, blob->bytes + pos, tail);
    }
    cev_buf_puts(&ty_b, " }>");
    cev_buf_puts(&val_b, " }>");

    CevStr ts = cev_buf_finish(&ty_b);
    CevStr vs = cev_buf_finish(&val_b);
    cev_buf_printf(&cg->globals_buf, "%s = internal %s %.*s %.*s, align %" PRIu64 "\n",
                   sym, is_const ? "constant" : "global",
                   (int)ts.len, ts.ptr, (int)vs.len, vs.ptr, al);
}

const char *cev_llcg_intern_type_node(LlCg *cg, const SemaType *ty) {
    for (size_t i = 0u; i < cg->tn_count; i++) {
        if (cev_type_canonical_eq(cg->tn_entries[i].ty, ty)) {
            return cg->tn_entries[i].sym;
        }
    }
    if (cg->tn_count == cg->tn_cap) {
        size_t nc = cg->tn_cap == 0u ? 16u : cg->tn_cap * 2u;
        LlTypeNodeEntry *ne = cev_arena_alloc(cg->arena, nc * sizeof(LlTypeNodeEntry), sizeof(void *));
        if (ne == NULL) {
            cg->diags->oom = true;
            return "null";
        }
        if (cg->tn_count > 0u) {
            memcpy(ne, cg->tn_entries, cg->tn_count * sizeof(LlTypeNodeEntry));
        }
        cg->tn_entries = ne;
        cg->tn_cap = nc;
    }
    size_t id = cg->tn_count++;
    char nm[48];
    snprintf(nm, sizeof(nm), "@cev_tn_%zu", id);
    const char *sym = cev_llcg_arena_strdup(cg, nm);
    cg->tn_entries[id].ty = ty;
    cg->tn_entries[id].sym = sym;

    CevComptimeVal val;
    if (!cev_reflect_build_type_node_val(cg->prog, ty, cg->arena, cg->diags, &val)) {
        return sym;
    }
    const char **sub_syms = NULL;
    if (val.blob_count > 0u) {
        sub_syms = cev_arena_alloc(cg->arena, val.blob_count * sizeof(const char *), sizeof(void *));
        if (sub_syms == NULL) {
            cg->diags->oom = true;
            return sym;
        }
        for (size_t i = 0u; i < val.blob_count; i++) {
            char snm[48];
            snprintf(snm, sizeof(snm), "@cev_tn_%zu_b%zu", id, i);
            sub_syms[i] = cev_llcg_arena_strdup(cg, snm);
        }
        for (size_t i = 0u; i < val.blob_count; i++) {
            cev_llcg_emit_blob_def(cg, sub_syms[i], true, &val.blobs[i], sub_syms);
        }
    }
    cev_llcg_emit_blob_def(cg, sym, true, &val.root, sub_syms);
    return sym;
}

const char *cev_llcg_emit_comptime_val_global(LlCg *cg, const CevComptimeVal *val) {
    const char **sub_syms = NULL;
    if (val->blob_count > 0u) {
        sub_syms = cev_arena_alloc(cg->arena, val->blob_count * sizeof(const char *), sizeof(void *));
        if (sub_syms == NULL) {
            cg->diags->oom = true;
            return "null";
        }
        for (size_t i = 0u; i < val->blob_count; i++) {
            char snm[48];
            snprintf(snm, sizeof(snm), "@cev_ct_%zu", cg->ct_id++);
            sub_syms[i] = cev_llcg_arena_strdup(cg, snm);
        }
        for (size_t i = 0u; i < val->blob_count; i++) {
            cev_llcg_emit_blob_def(cg, sub_syms[i], true, &val->blobs[i], sub_syms);
        }
    }
    char rnm[48];
    snprintf(rnm, sizeof(rnm), "@cev_ct_%zu", cg->ct_id++);
    const char *rsym = cev_llcg_arena_strdup(cg, rnm);
    cev_llcg_emit_blob_def(cg, rsym, true, &val->root, sub_syms);
    return rsym;
}

static void emit_user_globals(LlCg *cg, const CevProgram *prog) {
    for (size_t i = 0u; i < prog->global_count; i++) {
        const CevGlobalDecl *gd = prog->globals[i];
        if (gd->resolved_type == NULL || cev_type_is_zst(gd->resolved_type)) continue;
        CevStr gn = cev_ll_global_sym(gd);
        if (gd->init != NULL &&
            ((gd->init->kind == EXPR_BUILTIN_CALL &&
              cev_str_eq_cstr(gd->init->as.builtin.name, "@comptime")) ||
             gd->init->kind == EXPR_CALL) &&
            gd->init->comptime_val != NULL) {
            const CevComptimeVal *val = gd->init->comptime_val;
            const char **sub_syms = NULL;
            if (val->blob_count > 0u) {
                sub_syms = cev_arena_alloc(cg->arena, val->blob_count * sizeof(const char *), sizeof(void *));
                if (sub_syms == NULL) {
                    cg->diags->oom = true;
                    return;
                }
                for (size_t bi = 0u; bi < val->blob_count; bi++) {
                    char snm[48];
                    snprintf(snm, sizeof(snm), "@cev_ct_%zu", cg->ct_id++);
                    sub_syms[bi] = cev_llcg_arena_strdup(cg, snm);
                }
                for (size_t bi = 0u; bi < val->blob_count; bi++) {
                    cev_llcg_emit_blob_def(cg, sub_syms[bi], true, &val->blobs[bi], sub_syms);
                }
            }
            CevBuf gsym_b;
            cev_buf_init(&gsym_b, cg->arena);
            cev_buf_puts(&gsym_b, "@cev_g_");
            cev_buf_put_str(&gsym_b, gn);
            const char *gsym = cev_llcg_arena_dup_buf(cg, &gsym_b);
            cev_llcg_emit_blob_def(cg, gsym, gd->is_const, &val->root, sub_syms);
            continue;
        }
        const char *lty = cev_llcg_ll_type(cg, gd->resolved_type);
        uint64_t al = cev_ll_type_layout(gd->resolved_type).align;
        const char *init_str = (gd->init != NULL)
                                   ? emit_ll_const_init(cg, gd->init, gd->resolved_type)
                                   : "zeroinitializer";
        cev_buf_printf(&cg->globals_buf,
                       "@cev_g_%.*s = internal %s %s %s, align %" PRIu64 "\n",
                       (int)gn.len, gn.ptr,
                       gd->is_const ? "constant" : "global",
                       lty, init_str, al);
    }
}

static const char *build_fn_san_attrs(CevArena *arena, CevDiagList *diags, uint32_t sanitize_flags) {
    if (sanitize_flags == 0u) {
        return "";
    }
    CevBuf b;
    cev_buf_init(&b, arena);
    if ((sanitize_flags & (uint32_t)CEV_SANITIZE_ADDRESS) != 0u) {
        cev_buf_puts(&b, "sanitize_address ");
    }
    if ((sanitize_flags & (uint32_t)CEV_SANITIZE_THREAD) != 0u) {
        cev_buf_puts(&b, "sanitize_thread ");
    }
    if ((sanitize_flags & (uint32_t)CEV_SANITIZE_MEMORY) != 0u) {
        cev_buf_puts(&b, "sanitize_memory ");
    }
    if (b.oom) {
        diags->oom = true;
        return "";
    }
    CevStr s = cev_buf_finish(&b);
    if (s.len == 0u) {
        return "";
    }
    char *copy = cev_arena_alloc(arena, s.len + 1u, 1u);
    if (copy == NULL) {
        diags->oom = true;
        return "";
    }
    memcpy(copy, s.ptr, s.len);
    copy[s.len] = '\0';
    return copy;
}

bool cev_codegen_ll(const CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevOptMode opt_mode,
                    CevRuntimeMode runtime_mode,
                    uint32_t sanitize_flags,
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
    cg.fn_san_attrs = build_fn_san_attrs(arena, diags, sanitize_flags);
    if (diags->oom) return false;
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
        bool has_pkg_lc = prog_has_pkg_lifecycle(prog);
        if (has_pkg_lc) {
            emit_pkg_lifecycle_ir(&cg, prog, main_fn);
            if (diags->oom) return false;
        }
        emit_c_main_trampoline(&cg, main_fn, on_exit_fn, has_pkg_lc);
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
    return diags->error_count == 0u;
}
