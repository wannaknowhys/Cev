#include "comptime.h"
#include "ast_walk.h"
#include "mir.h"
#include "num_lit.h"
#include "type_layout.h"

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    CEV_COMPTIME_MAX_STEPS = 1000000u,
    CEV_COMPTIME_MAX_DEPTH = 128u,
    CEV_COMPTIME_MAX_MEM   = 16u * 1024u * 1024u
};

static void ct_write_u16_le(uint8_t *dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void ct_write_u32_le(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void ct_write_u64_le(uint8_t *dst, uint64_t v) {
    for (unsigned i = 0u; i < 8u; i++) {
        dst[i] = (uint8_t)((v >> (i * 8u)) & 0xFFu);
    }
}

static uint16_t ct_read_u16_le(const uint8_t *src) {
    return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
}

static uint32_t ct_read_u32_le(const uint8_t *src) {
    return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static uint64_t ct_read_u64_le(const uint8_t *src) {
    uint64_t v = 0u;
    for (unsigned i = 0u; i < 8u; i++) {
        v |= ((uint64_t)src[i]) << (i * 8u);
    }
    return v;
}

static void ct_write_int_le(uint8_t *dst, uint64_t bits, uint64_t v) {
    if (bits == 8u) dst[0] = (uint8_t)(v & 0xFFu);
    else if (bits == 16u) ct_write_u16_le(dst, (uint16_t)v);
    else if (bits == 32u) ct_write_u32_le(dst, (uint32_t)v);
    else ct_write_u64_le(dst, v);
}

static uint64_t ct_read_uint_le(const uint8_t *src, uint64_t bits) {
    if (bits == 8u) return (uint64_t)src[0];
    if (bits == 16u) return (uint64_t)ct_read_u16_le(src);
    if (bits == 32u) return (uint64_t)ct_read_u32_le(src);
    return ct_read_u64_le(src);
}

static int64_t ct_sign_extend(uint64_t v, uint64_t bits) {
    if (bits == 8u) return (int64_t)(int8_t)(uint8_t)v;
    if (bits == 16u) return (int64_t)(int16_t)(uint16_t)v;
    if (bits == 32u) return (int64_t)(int32_t)(uint32_t)v;
    return (int64_t)v;
}

static uint64_t ct_mask_bits(uint64_t v, uint64_t bits) {
    if (bits >= 64u) return v;
    return v & ((1ULL << bits) - 1ULL);
}

static CevTypeLayout ct_layout(const SemaType *ty) {
    CevTypeLayout lo = { 0u, 1u };
    if (ty != NULL) {
        (void)cev_type_layout(ty, NULL, &lo);
    }
    return lo;
}

static uint64_t ct_struct_field_offset(const CevStructDecl *sd, uint32_t field_idx) {
    return cev_struct_field_offset(sd, (size_t)field_idx);
}

static uint64_t ct_tuple_elem_offset(const SemaType *tup_ty, uint32_t idx) {
    return cev_tuple_elem_offset(tup_ty, (size_t)idx);
}

static uint64_t ct_enum_payload_offset(const CevEnumDecl *ed) {
    return cev_enum_payload_offset(ed);
}

static uint64_t ct_enum_payload_max_size(const CevEnumDecl *ed) {
    if (ed == NULL || !ed->has_payload) return 0u;
    uint64_t max_sz = 0u;
    for (size_t i = 0u; i < ed->variant_count; i++) {
        if (ed->variants[i].resolved_payload != NULL) {
            CevTypeLayout pl = ct_layout(ed->variants[i].resolved_payload);
            if (pl.size > max_sz) max_sz = pl.size;
        }
    }
    return max_sz;
}

/* =========================================================================
 * Canonical Type Identity
 * ========================================================================= */

bool cev_type_canonical_eq(const SemaType *a, const SemaType *b) {
    if (a == b) return true;
    if (a == NULL || b == NULL) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case STY_VOID:
    case STY_ANYOPAQUE:
    case STY_BOOL:
    case STY_STR:
        return true;
    case STY_INT:
        return a->as.int_ty.bits == b->as.int_ty.bits &&
               a->as.int_ty.is_signed == b->as.int_ty.is_signed &&
               a->as.int_ty.is_size == b->as.int_ty.is_size;
    case STY_FLOAT:
        return a->as.float_ty.bits == b->as.float_ty.bits;
    case STY_PTR:
        return a->as.ptr.inner != NULL && b->as.ptr.inner != NULL &&
               a->as.ptr.inner->is_const == b->as.ptr.inner->is_const &&
               cev_type_canonical_eq(a->as.ptr.inner, b->as.ptr.inner);
    case STY_SLICE:
        return a->as.slice.elem != NULL && b->as.slice.elem != NULL &&
               a->as.slice.elem->is_const == b->as.slice.elem->is_const &&
               cev_type_canonical_eq(a->as.slice.elem, b->as.slice.elem);
    case STY_ARRAY:
        return a->as.array.len == b->as.array.len &&
               a->as.array.elem != NULL && b->as.array.elem != NULL &&
               a->as.array.elem->is_const == b->as.array.elem->is_const &&
               cev_type_canonical_eq(a->as.array.elem, b->as.array.elem);
    case STY_STRUCT:
        return a->as.strct.decl == b->as.strct.decl;
    case STY_ENUM:
        if (a->as.enm.decl == b->as.enm.decl) return true;
        if (a->as.enm.decl != NULL && b->as.enm.decl != NULL &&
            a->as.enm.decl->is_result && b->as.enm.decl->is_result) {
            return cev_type_canonical_eq(a->as.enm.decl->result_ok_type,
                                         b->as.enm.decl->result_ok_type) &&
                   cev_type_canonical_eq(a->as.enm.decl->result_err_type,
                                         b->as.enm.decl->result_err_type);
        }
        return false;
    case STY_OPT:
        return cev_type_canonical_eq(a->as.opt.inner, b->as.opt.inner);
    case STY_FN:
        if (a->as.fn.is_sync != b->as.fn.is_sync ||
            a->as.fn.is_extern != b->as.fn.is_extern ||
            a->as.fn.param_count != b->as.fn.param_count) {
            return false;
        }
        if (!cev_type_canonical_eq(a->as.fn.ret_type, b->as.fn.ret_type)) return false;
        for (size_t i = 0u; i < a->as.fn.param_count; i++) {
            if (!cev_type_canonical_eq(a->as.fn.param_types[i], b->as.fn.param_types[i])) {
                return false;
            }
        }
        return true;
    case STY_REENTRANT:
        return cev_type_canonical_eq(a->as.reentrant.qe_type, b->as.reentrant.qe_type) &&
               cev_type_canonical_eq(a->as.reentrant.reply_type, b->as.reentrant.reply_type);
    case STY_TUPLE:
        if (a->as.tuple.elem_count != b->as.tuple.elem_count) return false;
        for (size_t i = 0u; i < a->as.tuple.elem_count; i++) {
            if (!cev_type_canonical_eq(a->as.tuple.elems[i], b->as.tuple.elems[i])) {
                return false;
            }
        }
        return true;
    default:
        return false;
    }
}

/* =========================================================================
 * Layout-Exact TypeNode Builder (shared by ComptimeVM and codegen_ll)
 * ========================================================================= */

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    uint8_t *bytes;
    uint64_t size;
    uint64_t align;
    CevComptimeReloc *relocs;
    size_t reloc_count;
    size_t reloc_cap;
} BlobBuilder;

static bool bb_init(BlobBuilder *bb, CevArena *arena, CevDiagList *diags, uint64_t size, uint64_t align) {
    memset(bb, 0, sizeof(*bb));
    bb->arena = arena;
    bb->diags = diags;
    bb->size = size;
    bb->align = align > 0u ? align : 1u;
    if (size > 0u) {
        bb->bytes = cev_arena_alloc(arena, (size_t)size, 8u);
        if (bb->bytes == NULL) {
            diags->oom = true;
            return false;
        }
        memset(bb->bytes, 0, (size_t)size);
    }
    return true;
}

static bool bb_add_reloc(BlobBuilder *bb, CevComptimeReloc r) {
    if (bb->reloc_count == bb->reloc_cap) {
        size_t nc = bb->reloc_cap == 0u ? 8u : bb->reloc_cap * 2u;
        CevComptimeReloc *nr = cev_arena_alloc(bb->arena, nc * sizeof(CevComptimeReloc), sizeof(void *));
        if (nr == NULL) {
            bb->diags->oom = true;
            return false;
        }
        if (bb->reloc_count > 0u) {
            memcpy(nr, bb->relocs, bb->reloc_count * sizeof(CevComptimeReloc));
        }
        bb->relocs = nr;
        bb->reloc_cap = nc;
    }
    /* Keep relocs sorted by ascending offset. */
    size_t pos = bb->reloc_count;
    while (pos > 0u && bb->relocs[pos - 1u].offset > r.offset) {
        bb->relocs[pos] = bb->relocs[pos - 1u];
        pos--;
    }
    bb->relocs[pos] = r;
    bb->reloc_count++;
    return true;
}

static bool bb_write_str_at(BlobBuilder *bb, uint64_t off, CevStr s) {
    if (s.len > 0u) {
        CevComptimeReloc r;
        memset(&r, 0, sizeof(r));
        r.offset = off;
        r.kind = CT_RELOC_CSTR;
        r.str_bytes = (const uint8_t *)s.ptr;
        r.str_len = s.len;
        if (!bb_add_reloc(bb, r)) return false;
    } else {
        /* Empty string: aligned non-null sentinel pointer (align 1 -> 1) or cstr "" */
        CevComptimeReloc r;
        memset(&r, 0, sizeof(r));
        r.offset = off;
        r.kind = CT_RELOC_CSTR;
        r.str_bytes = (const uint8_t *)"";
        r.str_len = 0u;
        if (!bb_add_reloc(bb, r)) return false;
    }
    ct_write_u64_le(bb->bytes + off + 8u, (uint64_t)s.len);
    return true;
}

static bool bb_write_type_ptr_at(BlobBuilder *bb, uint64_t off, const SemaType *ty) {
    CevComptimeReloc r;
    memset(&r, 0, sizeof(r));
    r.offset = off;
    r.kind = CT_RELOC_TYPE_NODE;
    r.type_target = ty;
    return bb_add_reloc(bb, r);
}

static bool bb_write_slice_at(BlobBuilder *bb,
                              uint64_t off,
                              uint64_t elem_align,
                              uint32_t blob_idx,
                              uint64_t len) {
    if (len == 0u) {
        ct_write_u64_le(bb->bytes + off, elem_align > 0u ? elem_align : 1u);
        ct_write_u64_le(bb->bytes + off + 8u, 0u);
        return true;
    }
    CevComptimeReloc r;
    memset(&r, 0, sizeof(r));
    r.offset = off;
    r.kind = CT_RELOC_BLOB;
    r.blob_idx = blob_idx;
    if (!bb_add_reloc(bb, r)) return false;
    ct_write_u64_le(bb->bytes + off + 8u, len);
    return true;
}

static uint32_t find_enum_variant_idx_cstr(const CevEnumDecl *ed, const char *name) {
    for (size_t i = 0u; i < ed->variant_count; i++) {
        if (cev_str_eq_cstr(ed->variants[i].name, name)) {
            return (uint32_t)i;
        }
    }
    return 0u;
}

static uint32_t find_struct_field_idx_cstr(const CevStructDecl *sd, const char *name) {
    for (size_t i = 0u; i < sd->field_count; i++) {
        if (cev_str_eq_cstr(sd->fields[i].name, name)) {
            return (uint32_t)i;
        }
    }
    return 0u;
}

static void write_int_type_struct(BlobBuilder *bb,
                                  uint64_t base_off,
                                  const CevStructDecl *int_sd,
                                  uint16_t bits,
                                  bool is_signed,
                                  bool is_size) {
    uint64_t f_bits = ct_struct_field_offset(int_sd, find_struct_field_idx_cstr(int_sd, "bits"));
    uint64_t f_signed = ct_struct_field_offset(int_sd, find_struct_field_idx_cstr(int_sd, "signed"));
    uint64_t f_size = ct_struct_field_offset(int_sd, find_struct_field_idx_cstr(int_sd, "is_size"));
    ct_write_u16_le(bb->bytes + base_off + f_bits, bits);
    bb->bytes[base_off + f_signed] = is_signed ? 1u : 0u;
    bb->bytes[base_off + f_size] = is_size ? 1u : 0u;
}

bool cev_reflect_build_type_node_val(const CevProgram *prog,
                                     const SemaType *target_ty,
                                     CevArena *arena,
                                     CevDiagList *diags,
                                     CevComptimeVal *out_val) {
    if (prog == NULL || target_ty == NULL || !prog->reflect.resolved || out_val == NULL) {
        return false;
    }
    memset(out_val, 0, sizeof(*out_val));
    const CevReflectTypes *rt = &prog->reflect;
    const CevEnumDecl *tn_ed = rt->type_node_enum;
    CevTypeLayout tn_lo = ct_layout(tn_ed->resolved_type);
    uint64_t pay_off = ct_enum_payload_offset(tn_ed);

    BlobBuilder root_bb;
    if (!bb_init(&root_bb, arena, diags, tn_lo.size, tn_lo.align)) return false;

    CevComptimeBlob *sub_blobs = NULL;
    size_t sub_count = 0u;

    const char *vname = "Void";
    switch (target_ty->kind) {
    case STY_VOID:
        vname = "Void";
        break;
    case STY_ANYOPAQUE:
        vname = "AnyOpaque";
        break;
    case STY_BOOL:
        vname = "Bool";
        break;
    case STY_INT:
        vname = "Int";
        write_int_type_struct(&root_bb, pay_off, rt->int_type_st,
                              (uint16_t)target_ty->as.int_ty.bits,
                              target_ty->as.int_ty.is_signed,
                              target_ty->as.int_ty.is_size);
        break;
    case STY_FLOAT:
        vname = "Float";
        ct_write_u16_le(root_bb.bytes + pay_off, (uint16_t)target_ty->as.float_ty.bits);
        break;
    case STY_STR:
        vname = "Str";
        break;
    case STY_PTR: {
        vname = "Pointer";
        const CevStructDecl *sd = rt->pointer_type_st;
        uint64_t f_pt = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "pointee"));
        uint64_t f_pc = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "pointee_const"));
        if (!bb_write_type_ptr_at(&root_bb, pay_off + f_pt, target_ty->as.ptr.inner)) return false;
        root_bb.bytes[pay_off + f_pc] = target_ty->as.ptr.inner->is_const ? 1u : 0u;
        break;
    }
    case STY_SLICE: {
        vname = "Slice";
        const CevStructDecl *sd = rt->slice_type_st;
        uint64_t f_el = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "elem"));
        uint64_t f_ec = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "elem_const"));
        if (!bb_write_type_ptr_at(&root_bb, pay_off + f_el, target_ty->as.slice.elem)) return false;
        root_bb.bytes[pay_off + f_ec] = target_ty->as.slice.elem->is_const ? 1u : 0u;
        break;
    }
    case STY_ARRAY: {
        vname = "Array";
        const CevStructDecl *sd = rt->array_type_st;
        uint64_t f_el = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "elem"));
        uint64_t f_len = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "len"));
        uint64_t f_ec = ct_struct_field_offset(sd, find_struct_field_idx_cstr(sd, "elem_const"));
        if (!bb_write_type_ptr_at(&root_bb, pay_off + f_el, target_ty->as.array.elem)) return false;
        ct_write_u64_le(root_bb.bytes + pay_off + f_len, target_ty->as.array.len);
        root_bb.bytes[pay_off + f_ec] = target_ty->as.array.elem->is_const ? 1u : 0u;
        break;
    }
    case STY_STRUCT: {
        vname = "Struct";
        const CevStructDecl *t_sd = target_ty->as.strct.decl;
        const CevStructDecl *st_sd = rt->struct_type_st;
        const CevStructDecl *tf_sd = rt->type_field_st;
        CevTypeLayout t_lo = ct_layout(target_ty);
        CevTypeLayout tf_lo = ct_layout(tf_sd->resolved_type);

        uint64_t f_name = ct_struct_field_offset(st_sd, find_struct_field_idx_cstr(st_sd, "name"));
        uint64_t f_fields = ct_struct_field_offset(st_sd, find_struct_field_idx_cstr(st_sd, "fields"));
        uint64_t f_size = ct_struct_field_offset(st_sd, find_struct_field_idx_cstr(st_sd, "size"));
        uint64_t f_align = ct_struct_field_offset(st_sd, find_struct_field_idx_cstr(st_sd, "align"));
        uint64_t f_packed = ct_struct_field_offset(st_sd, find_struct_field_idx_cstr(st_sd, "packed"));

        if (!bb_write_str_at(&root_bb, pay_off + f_name, t_sd->name)) return false;
        ct_write_u64_le(root_bb.bytes + pay_off + f_size, t_lo.size);
        ct_write_u64_le(root_bb.bytes + pay_off + f_align, t_lo.align);
        root_bb.bytes[pay_off + f_packed] = t_sd->is_packed ? 1u : 0u;

        if (t_sd->field_count > 0u && !t_sd->is_opaque) {
            BlobBuilder fb;
            if (!bb_init(&fb, arena, diags, tf_lo.size * (uint64_t)t_sd->field_count, tf_lo.align)) {
                return false;
            }
            uint64_t tf_name = ct_struct_field_offset(tf_sd, find_struct_field_idx_cstr(tf_sd, "name"));
            uint64_t tf_ty = ct_struct_field_offset(tf_sd, find_struct_field_idx_cstr(tf_sd, "field_type"));
            uint64_t tf_off = ct_struct_field_offset(tf_sd, find_struct_field_idx_cstr(tf_sd, "offset"));
            for (size_t i = 0u; i < t_sd->field_count; i++) {
                uint64_t elem_off = tf_lo.size * (uint64_t)i;
                if (!bb_write_str_at(&fb, elem_off + tf_name, t_sd->fields[i].name)) return false;
                if (!bb_write_type_ptr_at(&fb, elem_off + tf_ty, t_sd->fields[i].resolved_type)) return false;
                ct_write_u64_le(fb.bytes + elem_off + tf_off,
                                ct_struct_field_offset(t_sd, (uint32_t)i));
            }
            sub_blobs = cev_arena_alloc(arena, sizeof(CevComptimeBlob), sizeof(void *));
            if (sub_blobs == NULL) {
                diags->oom = true;
                return false;
            }
            sub_blobs[0].bytes = fb.bytes;
            sub_blobs[0].size = fb.size;
            sub_blobs[0].align = fb.align;
            sub_blobs[0].relocs = fb.relocs;
            sub_blobs[0].reloc_count = fb.reloc_count;
            sub_count = 1u;
            if (!bb_write_slice_at(&root_bb, pay_off + f_fields, tf_lo.align, 0u,
                                   (uint64_t)t_sd->field_count)) {
                return false;
            }
        } else {
            if (!bb_write_slice_at(&root_bb, pay_off + f_fields, tf_lo.align, 0u, 0u)) return false;
        }
        break;
    }
    case STY_ENUM: {
        const CevEnumDecl *t_ed = target_ty->as.enm.decl;
        CevTypeLayout t_lo = ct_layout(target_ty);
        if (t_ed->is_result) {
            vname = "Result";
            const CevStructDecl *rsd = rt->result_type_st;
            uint64_t f_ok = ct_struct_field_offset(rsd, find_struct_field_idx_cstr(rsd, "ok"));
            uint64_t f_err = ct_struct_field_offset(rsd, find_struct_field_idx_cstr(rsd, "err"));
            uint64_t f_size = ct_struct_field_offset(rsd, find_struct_field_idx_cstr(rsd, "size"));
            uint64_t f_align = ct_struct_field_offset(rsd, find_struct_field_idx_cstr(rsd, "align"));
            if (!bb_write_type_ptr_at(&root_bb, pay_off + f_ok, t_ed->result_ok_type)) return false;
            if (!bb_write_type_ptr_at(&root_bb, pay_off + f_err, t_ed->result_err_type)) return false;
            ct_write_u64_le(root_bb.bytes + pay_off + f_size, t_lo.size);
            ct_write_u64_le(root_bb.bytes + pay_off + f_align, t_lo.align);
        } else {
            vname = "Enum";
            const CevStructDecl *esd = rt->enum_type_st;
            const CevStructDecl *tv_sd = rt->type_variant_st;
            CevTypeLayout tv_lo = ct_layout(tv_sd->resolved_type);
            uint64_t f_name = ct_struct_field_offset(esd, find_struct_field_idx_cstr(esd, "name"));
            uint64_t f_tag = ct_struct_field_offset(esd, find_struct_field_idx_cstr(esd, "tag"));
            uint64_t f_vars = ct_struct_field_offset(esd, find_struct_field_idx_cstr(esd, "variants"));
            uint64_t f_size = ct_struct_field_offset(esd, find_struct_field_idx_cstr(esd, "size"));
            uint64_t f_align = ct_struct_field_offset(esd, find_struct_field_idx_cstr(esd, "align"));

            if (!bb_write_str_at(&root_bb, pay_off + f_name, t_ed->name)) return false;
            write_int_type_struct(&root_bb, pay_off + f_tag, rt->int_type_st,
                                  (uint16_t)t_ed->resolved_tag_type->as.int_ty.bits,
                                  t_ed->resolved_tag_type->as.int_ty.is_signed,
                                  t_ed->resolved_tag_type->as.int_ty.is_size);
            ct_write_u64_le(root_bb.bytes + pay_off + f_size, t_lo.size);
            ct_write_u64_le(root_bb.bytes + pay_off + f_align, t_lo.align);

            if (t_ed->variant_count > 0u) {
                BlobBuilder vb;
                if (!bb_init(&vb, arena, diags, tv_lo.size * (uint64_t)t_ed->variant_count, tv_lo.align)) {
                    return false;
                }
                uint64_t tv_name = ct_struct_field_offset(tv_sd, find_struct_field_idx_cstr(tv_sd, "name"));
                uint64_t tv_val = ct_struct_field_offset(tv_sd, find_struct_field_idx_cstr(tv_sd, "tag_value"));
                uint64_t tv_pay = ct_struct_field_offset(tv_sd, find_struct_field_idx_cstr(tv_sd, "payload"));
                bool tag_signed = t_ed->resolved_tag_type->as.int_ty.is_signed;
                for (size_t i = 0u; i < t_ed->variant_count; i++) {
                    uint64_t elem_off = tv_lo.size * (uint64_t)i;
                    if (!bb_write_str_at(&vb, elem_off + tv_name, t_ed->variants[i].name)) return false;
                    uint64_t raw_tv = tag_signed ? (uint64_t)t_ed->variants[i].tag_signed
                                                 : t_ed->variants[i].tag_unsigned;
                    ct_write_u64_le(vb.bytes + elem_off + tv_val, raw_tv);
                    if (t_ed->variants[i].resolved_payload != NULL) {
                        if (!bb_write_type_ptr_at(&vb, elem_off + tv_pay,
                                                  t_ed->variants[i].resolved_payload)) {
                            return false;
                        }
                    }
                }
                sub_blobs = cev_arena_alloc(arena, sizeof(CevComptimeBlob), sizeof(void *));
                if (sub_blobs == NULL) {
                    diags->oom = true;
                    return false;
                }
                sub_blobs[0].bytes = vb.bytes;
                sub_blobs[0].size = vb.size;
                sub_blobs[0].align = vb.align;
                sub_blobs[0].relocs = vb.relocs;
                sub_blobs[0].reloc_count = vb.reloc_count;
                sub_count = 1u;
                if (!bb_write_slice_at(&root_bb, pay_off + f_vars, tv_lo.align, 0u,
                                       (uint64_t)t_ed->variant_count)) {
                    return false;
                }
            } else {
                if (!bb_write_slice_at(&root_bb, pay_off + f_vars, tv_lo.align, 0u, 0u)) return false;
            }
        }
        break;
    }
    case STY_FN: {
        vname = "Fn";
        const CevStructDecl *fsd = rt->fn_type_st;
        uint64_t f_kind = ct_struct_field_offset(fsd, find_struct_field_idx_cstr(fsd, "kind"));
        uint64_t f_params = ct_struct_field_offset(fsd, find_struct_field_idx_cstr(fsd, "params"));
        uint64_t f_ret = ct_struct_field_offset(fsd, find_struct_field_idx_cstr(fsd, "ret"));
        const char *fk_name = "Async";
        if (target_ty->as.fn.is_extern) {
            fk_name = target_ty->as.fn.is_sync ? "ExternSync" : "ExternAwait";
        } else if (target_ty->as.fn.is_sync) {
            fk_name = "Sync";
        }
        uint32_t fk_idx = find_enum_variant_idx_cstr(rt->fn_kind_enum, fk_name);
        ct_write_int_le(root_bb.bytes + pay_off + f_kind,
                        rt->fn_kind_enum->resolved_tag_type->as.int_ty.bits,
                        rt->fn_kind_enum->variants[fk_idx].tag_unsigned);
        if (!bb_write_type_ptr_at(&root_bb, pay_off + f_ret, target_ty->as.fn.ret_type)) return false;
        if (target_ty->as.fn.param_count > 0u) {
            BlobBuilder pb;
            if (!bb_init(&pb, arena, diags, 8u * (uint64_t)target_ty->as.fn.param_count, 8u)) {
                return false;
            }
            for (size_t i = 0u; i < target_ty->as.fn.param_count; i++) {
                if (!bb_write_type_ptr_at(&pb, 8u * (uint64_t)i, target_ty->as.fn.param_types[i])) {
                    return false;
                }
            }
            sub_blobs = cev_arena_alloc(arena, sizeof(CevComptimeBlob), sizeof(void *));
            if (sub_blobs == NULL) {
                diags->oom = true;
                return false;
            }
            sub_blobs[0].bytes = pb.bytes;
            sub_blobs[0].size = pb.size;
            sub_blobs[0].align = pb.align;
            sub_blobs[0].relocs = pb.relocs;
            sub_blobs[0].reloc_count = pb.reloc_count;
            sub_count = 1u;
            if (!bb_write_slice_at(&root_bb, pay_off + f_params, 8u, 0u,
                                   (uint64_t)target_ty->as.fn.param_count)) {
                return false;
            }
        } else {
            if (!bb_write_slice_at(&root_bb, pay_off + f_params, 8u, 0u, 0u)) return false;
        }
        break;
    }
    case STY_REENTRANT: {
        vname = "Reentrant";
        const CevStructDecl *rsd = rt->reentrant_type_st;
        uint64_t f_qe = ct_struct_field_offset(rsd, find_struct_field_idx_cstr(rsd, "qe_type"));
        uint64_t f_rep = ct_struct_field_offset(rsd, find_struct_field_idx_cstr(rsd, "reply_type"));
        if (!bb_write_type_ptr_at(&root_bb, pay_off + f_qe, target_ty->as.reentrant.qe_type)) return false;
        if (!bb_write_type_ptr_at(&root_bb, pay_off + f_rep, target_ty->as.reentrant.reply_type)) return false;
        break;
    }
    case STY_OPT:
        vname = "Optional";
        if (!bb_write_type_ptr_at(&root_bb, pay_off, target_ty->as.opt.inner)) return false;
        break;
    case STY_TUPLE: {
        vname = "Tuple";
        const CevStructDecl *tsd = rt->tuple_type_st;
        const CevStructDecl *te_sd = rt->tuple_elem_st;
        CevTypeLayout t_lo = ct_layout(target_ty);
        CevTypeLayout te_lo = ct_layout(te_sd->resolved_type);
        uint64_t f_elems = ct_struct_field_offset(tsd, find_struct_field_idx_cstr(tsd, "elems"));
        uint64_t f_size = ct_struct_field_offset(tsd, find_struct_field_idx_cstr(tsd, "size"));
        uint64_t f_align = ct_struct_field_offset(tsd, find_struct_field_idx_cstr(tsd, "align"));
        ct_write_u64_le(root_bb.bytes + pay_off + f_size, t_lo.size);
        ct_write_u64_le(root_bb.bytes + pay_off + f_align, t_lo.align);
        if (target_ty->as.tuple.elem_count > 0u) {
            BlobBuilder eb;
            if (!bb_init(&eb, arena, diags, te_lo.size * (uint64_t)target_ty->as.tuple.elem_count, te_lo.align)) {
                return false;
            }
            uint64_t te_ty = ct_struct_field_offset(te_sd, find_struct_field_idx_cstr(te_sd, "elem_type"));
            uint64_t te_off = ct_struct_field_offset(te_sd, find_struct_field_idx_cstr(te_sd, "offset"));
            for (size_t i = 0u; i < target_ty->as.tuple.elem_count; i++) {
                uint64_t elem_off = te_lo.size * (uint64_t)i;
                if (!bb_write_type_ptr_at(&eb, elem_off + te_ty, target_ty->as.tuple.elems[i])) return false;
                ct_write_u64_le(eb.bytes + elem_off + te_off, ct_tuple_elem_offset(target_ty, (uint32_t)i));
            }
            sub_blobs = cev_arena_alloc(arena, sizeof(CevComptimeBlob), sizeof(void *));
            if (sub_blobs == NULL) {
                diags->oom = true;
                return false;
            }
            sub_blobs[0].bytes = eb.bytes;
            sub_blobs[0].size = eb.size;
            sub_blobs[0].align = eb.align;
            sub_blobs[0].relocs = eb.relocs;
            sub_blobs[0].reloc_count = eb.reloc_count;
            sub_count = 1u;
            if (!bb_write_slice_at(&root_bb, pay_off + f_elems, te_lo.align, 0u,
                                   (uint64_t)target_ty->as.tuple.elem_count)) {
                return false;
            }
        } else {
            if (!bb_write_slice_at(&root_bb, pay_off + f_elems, te_lo.align, 0u, 0u)) return false;
        }
        break;
    }
    default:
        return false;
    }

    uint32_t vidx = find_enum_variant_idx_cstr(tn_ed, vname);
    ct_write_int_le(root_bb.bytes, tn_ed->resolved_tag_type->as.int_ty.bits,
                    tn_ed->variants[vidx].tag_unsigned);

    out_val->type = tn_ed->resolved_type;
    out_val->root.bytes = root_bb.bytes;
    out_val->root.size = root_bb.size;
    out_val->root.align = root_bb.align;
    out_val->root.relocs = root_bb.relocs;
    out_val->root.reloc_count = root_bb.reloc_count;
    out_val->blobs = sub_blobs;
    out_val->blob_count = sub_count;
    return true;
}

/* =========================================================================
 * Layout-Exact CFG-MIR Sync Interpreter (ComptimeVM)
 * ========================================================================= */

typedef struct {
    uint64_t offset;
    uint32_t target_alloc;
    uint64_t target_offset;
    bool is_fn;
    const CevFnDecl *fn_decl;
} VmReloc;

typedef enum {
    VM_ALLOC_STACK = 0,
    VM_ALLOC_HEAP,
    VM_ALLOC_GLOBAL,
    VM_ALLOC_CSTR,
    VM_ALLOC_TYPE_NODE,
    VM_ALLOC_TYPE_SUB
} VmAllocKind;

typedef struct {
    uint32_t id;
    VmAllocKind kind;
    uint8_t *bytes;
    uint64_t size;
    uint64_t align;
    bool freed;
    const SemaType *type_target;
    const CevGlobalDecl *global_target;
    const uint8_t *cstr_bytes;
    size_t cstr_len;
    VmReloc *relocs;
    size_t reloc_count;
    size_t reloc_cap;
} VmAlloc;

typedef struct {
    uint32_t alloc_id; /* 0 = raw integer / null / dangling sentinel */
    uint64_t offset;
    bool is_fn;
    const CevFnDecl *fn_decl;
} VmPtr;

typedef struct {
    const SemaType *ty;
    uint32_t alloc_id;
} VmTypeNodeCache;

typedef struct {
    const CevGlobalDecl *gd;
    uint32_t alloc_id;
    uint8_t state; /* 1 = evaluating, 2 = done */
} VmGlobalCache;

typedef struct {
    const CevFnDecl *decl;
    MirFn mir;
} VmMirCache;

typedef struct {
    CevProgram *prog;
    CevArena *arena;
    CevDiagList *diags;

    VmAlloc *allocs;
    uint32_t alloc_count;
    uint32_t alloc_cap;

    VmTypeNodeCache *tn_cache;
    size_t tn_count;
    size_t tn_cap;

    VmGlobalCache *gl_cache;
    size_t gl_count;
    size_t gl_cap;

    VmMirCache *mir_cache;
    size_t mir_count;
    size_t mir_cap;

    uint64_t steps;
    uint64_t mem_bytes;
    uint32_t depth;
    bool failed;
} ComptimeVm;

static void vm_fail(ComptimeVm *vm, CevSpan span, const char *msg) {
    if (!vm->failed) {
        vm->failed = true;
        cev_diag_errorf(vm->diags, span, "%s", msg);
    }
}

static uint32_t vm_new_alloc(ComptimeVm *vm,
                             VmAllocKind kind,
                             uint64_t size,
                             uint64_t align,
                             CevSpan span) {
    if (size > (uint64_t)CEV_COMPTIME_MAX_MEM ||
        vm->mem_bytes > (uint64_t)CEV_COMPTIME_MAX_MEM - size) {
        vm_fail(vm, span, "comptime memory budget exceeded (limit 16 MiB)");
        return 0u;
    }
    if (vm->alloc_count == vm->alloc_cap) {
        uint32_t nc = vm->alloc_cap == 0u ? 64u : vm->alloc_cap * 2u;
        VmAlloc *na = cev_arena_alloc(vm->arena, (size_t)nc * sizeof(VmAlloc), sizeof(void *));
        if (na == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return 0u;
        }
        if (vm->alloc_count > 0u) {
            memcpy(na, vm->allocs, (size_t)vm->alloc_count * sizeof(VmAlloc));
        }
        vm->allocs = na;
        vm->alloc_cap = nc;
    }
    if (vm->alloc_count == 0u) {
        /* Reserve id 0 as null / sentinel. */
        memset(&vm->allocs[0], 0, sizeof(VmAlloc));
        vm->alloc_count = 1u;
    }
    uint32_t id = vm->alloc_count++;
    VmAlloc *a = &vm->allocs[id];
    memset(a, 0, sizeof(*a));
    a->id = id;
    a->kind = kind;
    a->size = size;
    a->align = align > 0u ? align : 1u;
    if (size > 0u) {
        a->bytes = cev_arena_alloc(vm->arena, (size_t)size, 8u);
        if (a->bytes == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return 0u;
        }
        memset(a->bytes, 0, (size_t)size);
        vm->mem_bytes += size;
    }
    return id;
}

static VmAlloc *vm_get_alloc(ComptimeVm *vm, uint32_t id) {
    if (id == 0u || id >= vm->alloc_count) return NULL;
    return &vm->allocs[id];
}

static void vm_clear_relocs_range(VmAlloc *a, uint64_t off, uint64_t len) {
    if (a == NULL || len == 0u || a->reloc_count == 0u) return;
    size_t dst = 0u;
    for (size_t i = 0u; i < a->reloc_count; i++) {
        uint64_t ro = a->relocs[i].offset;
        if (ro + 8u <= off || ro >= off + len) {
            a->relocs[dst++] = a->relocs[i];
        }
    }
    a->reloc_count = dst;
}

static bool vm_set_reloc(ComptimeVm *vm, VmAlloc *a, VmReloc r) {
    vm_clear_relocs_range(a, r.offset, 8u);
    if (a->reloc_count == a->reloc_cap) {
        size_t nc = a->reloc_cap == 0u ? 4u : a->reloc_cap * 2u;
        VmReloc *nr = cev_arena_alloc(vm->arena, nc * sizeof(VmReloc), sizeof(void *));
        if (nr == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return false;
        }
        if (a->reloc_count > 0u) {
            memcpy(nr, a->relocs, a->reloc_count * sizeof(VmReloc));
        }
        a->relocs = nr;
        a->reloc_cap = nc;
    }
    a->relocs[a->reloc_count++] = r;
    return true;
}

static const VmReloc *vm_find_reloc(const VmAlloc *a, uint64_t off) {
    if (a == NULL) return NULL;
    for (size_t i = 0u; i < a->reloc_count; i++) {
        if (a->relocs[i].offset == off) return &a->relocs[i];
    }
    return NULL;
}

static bool vm_check_range(ComptimeVm *vm, uint32_t id, uint64_t off, uint64_t len, CevSpan span) {
    if (len == 0u) return true;
    VmAlloc *a = vm_get_alloc(vm, id);
    if (a == NULL) {
        vm_fail(vm, span, "comptime dereference of null or invalid pointer");
        return false;
    }
    if (a->freed) {
        vm_fail(vm, span, "comptime use-after-free of deallocated memory");
        return false;
    }
    if (off > a->size || len > a->size - off) {
        vm_fail(vm, span, "comptime out-of-bounds memory access");
        return false;
    }
    return true;
}

static bool vm_copy_bytes(ComptimeVm *vm,
                          uint32_t dst_id,
                          uint64_t dst_off,
                          uint32_t src_id,
                          uint64_t src_off,
                          uint64_t len,
                          bool check_overlap,
                          CevSpan span) {
    if (len == 0u) return true;
    if (dst_id == src_id && dst_off == src_off) return true;
    if (!vm_check_range(vm, dst_id, dst_off, len, span)) return false;
    if (!vm_check_range(vm, src_id, src_off, len, span)) return false;
    if (check_overlap && dst_id == src_id) {
        uint64_t diff = (dst_off > src_off) ? (dst_off - src_off) : (src_off - dst_off);
        if (diff < len) {
            vm_fail(vm, span, "comptime @memcpy overlapping memory regions (use @memmove)");
            return false;
        }
    }
    VmAlloc *da = vm_get_alloc(vm, dst_id);
    VmAlloc *sa = vm_get_alloc(vm, src_id);
    /* Snapshot source relocs in range before modifying dst (safe for memmove on same alloc). */
    VmReloc *snap = NULL;
    size_t snap_cnt = 0u;
    if (sa->reloc_count > 0u) {
        snap = cev_arena_alloc(vm->arena, sa->reloc_count * sizeof(VmReloc), sizeof(void *));
        if (snap == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return false;
        }
        for (size_t i = 0u; i < sa->reloc_count; i++) {
            uint64_t ro = sa->relocs[i].offset;
            if (ro >= src_off && ro + 8u <= src_off + len) {
                VmReloc nr = sa->relocs[i];
                nr.offset = dst_off + (ro - src_off);
                snap[snap_cnt++] = nr;
            }
        }
    }
    memmove(da->bytes + dst_off, sa->bytes + src_off, (size_t)len);
    vm_clear_relocs_range(da, dst_off, len);
    for (size_t i = 0u; i < snap_cnt; i++) {
        if (!vm_set_reloc(vm, da, snap[i])) return false;
    }
    return true;
}

static bool vm_set_bytes(ComptimeVm *vm,
                         uint32_t dst_id,
                         uint64_t dst_off,
                         uint8_t val,
                         uint64_t len,
                         CevSpan span) {
    if (len == 0u) return true;
    if (!vm_check_range(vm, dst_id, dst_off, len, span)) return false;
    VmAlloc *da = vm_get_alloc(vm, dst_id);
    memset(da->bytes + dst_off, (int)val, (size_t)len);
    vm_clear_relocs_range(da, dst_off, len);
    return true;
}

static bool vm_write_ptr(ComptimeVm *vm, uint32_t dst_id, uint64_t off, VmPtr p, CevSpan span) {
    if (!vm_check_range(vm, dst_id, off, 8u, span)) return false;
    VmAlloc *a = vm_get_alloc(vm, dst_id);
    if (p.is_fn && p.fn_decl != NULL) {
        ct_write_u64_le(a->bytes + off, 0u);
        VmReloc r;
        memset(&r, 0, sizeof(r));
        r.offset = off;
        r.is_fn = true;
        r.fn_decl = p.fn_decl;
        return vm_set_reloc(vm, a, r);
    }
    if (p.alloc_id != 0u) {
        ct_write_u64_le(a->bytes + off, 0u);
        VmReloc r;
        memset(&r, 0, sizeof(r));
        r.offset = off;
        r.target_alloc = p.alloc_id;
        r.target_offset = p.offset;
        return vm_set_reloc(vm, a, r);
    }
    vm_clear_relocs_range(a, off, 8u);
    ct_write_u64_le(a->bytes + off, p.offset);
    return true;
}

static VmPtr vm_read_ptr(ComptimeVm *vm, uint32_t src_id, uint64_t off, CevSpan span) {
    VmPtr out;
    memset(&out, 0, sizeof(out));
    if (!vm_check_range(vm, src_id, off, 8u, span)) return out;
    VmAlloc *a = vm_get_alloc(vm, src_id);
    const VmReloc *r = vm_find_reloc(a, off);
    if (r != NULL) {
        out.alloc_id = r->target_alloc;
        out.offset = r->target_offset;
        out.is_fn = r->is_fn;
        out.fn_decl = r->fn_decl;
        return out;
    }
    out.alloc_id = 0u;
    out.offset = ct_read_u64_le(a->bytes + off);
    return out;
}

static uint32_t vm_intern_cstr(ComptimeVm *vm, const uint8_t *bytes, size_t len, CevSpan span) {
    for (uint32_t i = 1u; i < vm->alloc_count; i++) {
        if (vm->allocs[i].kind == VM_ALLOC_CSTR && vm->allocs[i].cstr_len == len &&
            (len == 0u || memcmp(vm->allocs[i].cstr_bytes, bytes, len) == 0)) {
            return i;
        }
    }
    uint32_t id = vm_new_alloc(vm, VM_ALLOC_CSTR, (uint64_t)len + 1u, 1u, span);
    if (id == 0u) return 0u;
    VmAlloc *a = vm_get_alloc(vm, id);
    if (len > 0u) memcpy(a->bytes, bytes, len);
    a->bytes[len] = 0u;
    a->cstr_bytes = a->bytes;
    a->cstr_len = len;
    return id;
}

static uint32_t vm_intern_type_node(ComptimeVm *vm, const SemaType *ty, CevSpan span);

static bool vm_import_blob_into_alloc(ComptimeVm *vm,
                                      uint32_t dst_id,
                                      const CevComptimeBlob *blob,
                                      const uint32_t *sub_ids,
                                      CevSpan span) {
    VmAlloc *da = vm_get_alloc(vm, dst_id);
    if (blob->size > 0u && blob->bytes != NULL) {
        memcpy(da->bytes, blob->bytes, (size_t)blob->size);
    }
    for (size_t i = 0u; i < blob->reloc_count; i++) {
        const CevComptimeReloc *cr = &blob->relocs[i];
        VmPtr p;
        memset(&p, 0, sizeof(p));
        switch (cr->kind) {
        case CT_RELOC_BLOB:
            p.alloc_id = sub_ids[cr->blob_idx];
            p.offset = cr->addend;
            break;
        case CT_RELOC_TYPE_NODE:
            p.alloc_id = vm_intern_type_node(vm, cr->type_target, span);
            p.offset = cr->addend;
            if (vm->failed) return false;
            break;
        case CT_RELOC_CSTR:
            p.alloc_id = vm_intern_cstr(vm, cr->str_bytes, cr->str_len, span);
            p.offset = cr->addend;
            if (vm->failed) return false;
            break;
        case CT_RELOC_GLOBAL:
            /* Handled on demand if ever needed. */
            break;
        }
        if (!vm_write_ptr(vm, dst_id, cr->offset, p, span)) return false;
    }
    return true;
}

static uint32_t vm_intern_type_node(ComptimeVm *vm, const SemaType *ty, CevSpan span) {
    for (size_t i = 0u; i < vm->tn_count; i++) {
        if (cev_type_canonical_eq(vm->tn_cache[i].ty, ty)) {
            return vm->tn_cache[i].alloc_id;
        }
    }
    CevComptimeVal val;
    if (!cev_reflect_build_type_node_val(vm->prog, ty, vm->arena, vm->diags, &val)) {
        vm_fail(vm, span, "failed to construct TypeNode descriptor inside '@comptime'");
        return 0u;
    }
    uint32_t root_id = vm_new_alloc(vm, VM_ALLOC_TYPE_NODE, val.root.size, val.root.align, span);
    if (root_id == 0u) return 0u;
    vm_get_alloc(vm, root_id)->type_target = ty;

    /* Register BEFORE populating children so cyclic structs/enums break recursion! */
    if (vm->tn_count == vm->tn_cap) {
        size_t nc = vm->tn_cap == 0u ? 16u : vm->tn_cap * 2u;
        VmTypeNodeCache *nt = cev_arena_alloc(vm->arena, nc * sizeof(VmTypeNodeCache), sizeof(void *));
        if (nt == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return 0u;
        }
        if (vm->tn_count > 0u) {
            memcpy(nt, vm->tn_cache, vm->tn_count * sizeof(VmTypeNodeCache));
        }
        vm->tn_cache = nt;
        vm->tn_cap = nc;
    }
    vm->tn_cache[vm->tn_count].ty = ty;
    vm->tn_cache[vm->tn_count].alloc_id = root_id;
    vm->tn_count++;

    uint32_t *sub_ids = NULL;
    if (val.blob_count > 0u) {
        sub_ids = cev_arena_alloc(vm->arena, val.blob_count * sizeof(uint32_t), sizeof(uint32_t));
        if (sub_ids == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return 0u;
        }
        for (size_t i = 0u; i < val.blob_count; i++) {
            sub_ids[i] = vm_new_alloc(vm, VM_ALLOC_TYPE_SUB, val.blobs[i].size, val.blobs[i].align, span);
            if (sub_ids[i] == 0u) return 0u;
        }
        for (size_t i = 0u; i < val.blob_count; i++) {
            if (!vm_import_blob_into_alloc(vm, sub_ids[i], &val.blobs[i], sub_ids, span)) return 0u;
        }
    }
    if (!vm_import_blob_into_alloc(vm, root_id, &val.root, sub_ids, span)) return 0u;
    return root_id;
}

static bool vm_exec_fn(ComptimeVm *vm,
                       const MirFn *fn,
                       const uint32_t *arg_allocs,
                       uint32_t arg_count,
                       uint32_t ret_alloc,
                       CevSpan call_span);

static uint32_t vm_get_global_alloc(ComptimeVm *vm, const CevGlobalDecl *gd, CevSpan span);

static bool vm_eval_const_ast_into(ComptimeVm *vm,
                                   const CevExpr *e,
                                   const SemaType *ty,
                                   uint32_t dst_id,
                                   uint64_t dst_off,
                                   CevSpan span) {
    if (e == NULL || ty == NULL || cev_type_is_zst(ty)) return true;
    if ((e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@comptime")) ||
        (e->kind == EXPR_CALL && e->comptime_val != NULL)) {
        if (e->comptime_val == NULL) {
            MirFn expr_mir;
            if (!cev_mir_lower_expr_as_fn(e->as.builtin.args[0], NULL, vm->arena, vm->diags, &expr_mir)) {
                vm->failed = true;
                return false;
            }
            CevTypeLayout lo = ct_layout(ty);
            uint32_t tmp = vm_new_alloc(vm, VM_ALLOC_STACK, lo.size, lo.align, span);
            if (tmp == 0u) return false;
            if (!vm_exec_fn(vm, &expr_mir, NULL, 0u, tmp, span)) return false;
            return vm_copy_bytes(vm, dst_id, dst_off, tmp, 0u, lo.size, false, span);
        }
        const CevComptimeVal *cv = e->comptime_val;
        uint32_t *sub_ids = NULL;
        if (cv->blob_count > 0u) {
            sub_ids = cev_arena_alloc(vm->arena, cv->blob_count * sizeof(uint32_t), sizeof(uint32_t));
            if (sub_ids == NULL) {
                vm->diags->oom = true;
                vm->failed = true;
                return false;
            }
            for (size_t i = 0u; i < cv->blob_count; i++) {
                sub_ids[i] = vm_new_alloc(vm, VM_ALLOC_HEAP, cv->blobs[i].size, cv->blobs[i].align, span);
                if (sub_ids[i] == 0u) return false;
            }
            for (size_t i = 0u; i < cv->blob_count; i++) {
                if (!vm_import_blob_into_alloc(vm, sub_ids[i], &cv->blobs[i], sub_ids, span)) return false;
            }
        }
        uint32_t rtmp = vm_new_alloc(vm, VM_ALLOC_STACK, cv->root.size, cv->root.align, span);
        if (rtmp == 0u) return false;
        if (!vm_import_blob_into_alloc(vm, rtmp, &cv->root, sub_ids, span)) return false;
        return vm_copy_bytes(vm, dst_id, dst_off, rtmp, 0u, cv->root.size, false, span);
    }

    VmAlloc *da = vm_get_alloc(vm, dst_id);
    switch (e->kind) {
    case EXPR_BOOL:
        da->bytes[dst_off] = e->as.bool_lit.value ? 1u : 0u;
        return true;
    case EXPR_CHAR:
        ct_write_int_le(da->bytes + dst_off, ty->as.int_ty.bits, (uint64_t)e->as.char_lit.value);
        return true;
    case EXPR_INT: {
        uint64_t mag = 0u;
        (void)cev_parse_u64_literal(e->as.num_lit.text, &mag);
        if (ty->kind == STY_FLOAT) {
            double dv = e->as.num_lit.is_neg ? -(double)mag : (double)mag;
            if (ty->as.float_ty.bits == 32u) {
                float fv = (float)dv;
                uint32_t u = 0u;
                memcpy(&u, &fv, 4u);
                ct_write_u32_le(da->bytes + dst_off, u);
            } else {
                uint64_t u = 0u;
                memcpy(&u, &dv, 8u);
                ct_write_u64_le(da->bytes + dst_off, u);
            }
            return true;
        }
        uint64_t val = e->as.num_lit.is_neg ? (0ULL - mag) : mag;
        ct_write_int_le(da->bytes + dst_off, ty->as.int_ty.bits, val);
        return true;
    }
    case EXPR_FLOAT: {
        char buf[256];
        size_t n = e->as.num_lit.text.len < sizeof(buf) - 1u ? e->as.num_lit.text.len : sizeof(buf) - 1u;
        memcpy(buf, e->as.num_lit.text.ptr, n);
        buf[n] = '\0';
        double dv = strtod(buf, NULL);
        if (e->as.num_lit.is_neg) dv = -dv;
        if (ty->as.float_ty.bits == 32u) {
            float fv = (float)dv;
            uint32_t u = 0u;
            memcpy(&u, &fv, 4u);
            ct_write_u32_le(da->bytes + dst_off, u);
        } else {
            uint64_t u = 0u;
            memcpy(&u, &dv, 8u);
            ct_write_u64_le(da->bytes + dst_off, u);
        }
        return true;
    }
    case EXPR_STR: {
        uint32_t sid = vm_intern_cstr(vm, e->as.str_lit.bytes, e->as.str_lit.byte_len, span);
        if (sid == 0u) return false;
        VmPtr p = { sid, 0u, false, NULL };
        if (!vm_write_ptr(vm, dst_id, dst_off, p, span)) return false;
        ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes + dst_off + 8u, (uint64_t)e->as.str_lit.byte_len);
        return true;
    }
    case EXPR_NULL: {
        if (ty->kind == STY_OPT && ty->as.opt.inner != NULL && ty->as.opt.inner->kind == STY_ENUM) {
            const CevEnumDecl *ed = ty->as.opt.inner->as.enm.decl;
            ct_write_int_le(da->bytes + dst_off, ed->resolved_tag_type->as.int_ty.bits, ~0ULL);
            return true;
        }
        VmPtr p = { 0u, 0u, false, NULL };
        return vm_write_ptr(vm, dst_id, dst_off, p, span);
    }
    case EXPR_OPT_LIFT:
        return vm_eval_const_ast_into(vm, e->as.unary.target,
                                      ty->kind == STY_OPT ? ty->as.opt.inner : ty,
                                      dst_id, dst_off, span);
    case EXPR_DOT_VARIANT: {
        const CevEnumDecl *ed = e->as.dot_variant.enum_decl;
        const CevEnumVariant *v = &ed->variants[e->as.dot_variant.variant_idx];
        uint64_t raw = ed->resolved_tag_type->as.int_ty.is_signed ? (uint64_t)v->tag_signed : v->tag_unsigned;
        ct_write_int_le(da->bytes + dst_off, ed->resolved_tag_type->as.int_ty.bits, raw);
        return true;
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_pkg_fn && e->as.field.fn_decl != NULL) {
            VmPtr p = { 0u, 0u, true, e->as.field.fn_decl };
            return vm_write_ptr(vm, dst_id, dst_off, p, span);
        }
        if (e->as.field.is_enum_val && e->as.field.enum_decl != NULL) {
            const CevEnumDecl *ed = e->as.field.enum_decl;
            const CevEnumVariant *v = &ed->variants[e->as.field.variant_idx];
            uint64_t raw = ed->resolved_tag_type->as.int_ty.is_signed ? (uint64_t)v->tag_signed : v->tag_unsigned;
            ct_write_int_le(da->bytes + dst_off, ed->resolved_tag_type->as.int_ty.bits, raw);
            return true;
        }
        return true;
    }
    case EXPR_IDENT: {
        if (e->sema_type != NULL && e->sema_type->kind == STY_FN && e->sema_type->as.fn.decl != NULL) {
            VmPtr p = { 0u, 0u, true, e->sema_type->as.fn.decl };
            return vm_write_ptr(vm, dst_id, dst_off, p, span);
        }
        return true;
    }
    case EXPR_POSTFIX_ADDR: {
        const CevExpr *t = e->as.unary.target;
        const CevGlobalDecl *gd = NULL;
        if (t->kind == EXPR_IDENT && t->as.ident.is_global) gd = t->as.ident.global_decl;
        else if (t->kind == EXPR_POSTFIX_FIELD && t->as.field.is_pkg_global) gd = t->as.field.global_decl;
        if (gd == NULL) {
            vm_fail(vm, span, "unsupported address expression in comptime global initializer");
            return false;
        }
        uint32_t gid = vm_get_global_alloc(vm, gd, span);
        if (gid == 0u) return false;
        VmPtr p = { gid, 0u, false, NULL };
        return vm_write_ptr(vm, dst_id, dst_off, p, span);
    }
    case EXPR_POSTFIX_SLICE: {
        const CevExpr *t = e->as.slice.target;
        const CevGlobalDecl *gd = NULL;
        if (t->kind == EXPR_IDENT && t->as.ident.is_global) gd = t->as.ident.global_decl;
        else if (t->kind == EXPR_POSTFIX_FIELD && t->as.field.is_pkg_global) gd = t->as.field.global_decl;
        if (gd == NULL || t->sema_type == NULL || t->sema_type->kind != STY_ARRAY) return false;
        uint32_t gid = vm_get_global_alloc(vm, gd, span);
        if (gid == 0u) return false;
        uint64_t lo = 0u;
        uint64_t hi = t->sema_type->as.array.len;
        if (e->as.slice.lo != NULL && e->as.slice.lo->kind == EXPR_INT) {
            (void)cev_parse_u64_literal(e->as.slice.lo->as.num_lit.text, &lo);
        }
        if (e->as.slice.hi != NULL && e->as.slice.hi->kind == EXPR_INT) {
            (void)cev_parse_u64_literal(e->as.slice.hi->as.num_lit.text, &hi);
        }
        CevTypeLayout elo = ct_layout(t->sema_type->as.array.elem);
        uint64_t slen = (hi >= lo) ? (hi - lo) : 0u;
        VmPtr p = (slen == 0u) ? (VmPtr){ 0u, elo.align > 0u ? elo.align : 1u, false, NULL }
                               : (VmPtr){ gid, lo * elo.size, false, NULL };
        if (!vm_write_ptr(vm, dst_id, dst_off, p, span)) return false;
        ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes + dst_off + 8u, slen);
        return true;
    }
    case EXPR_ARRAY_LIT: {
        if (ty->kind == STY_SLICE) {
            CevTypeLayout elo = ct_layout(ty->as.slice.elem);
            VmPtr p = { 0u, elo.align > 0u ? elo.align : 1u, false, NULL };
            if (!vm_write_ptr(vm, dst_id, dst_off, p, span)) return false;
            ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes + dst_off + 8u, 0u);
            return true;
        }
        CevTypeLayout elo = ct_layout(ty->as.array.elem);
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            if (!vm_eval_const_ast_into(vm, e->as.array_lit.elems[i], ty->as.array.elem,
                                        dst_id, dst_off + elo.size * (uint64_t)i, span)) {
                return false;
            }
        }
        return true;
    }
    case EXPR_STRUCT_LIT: {
        const CevStructDecl *sd = ty->as.strct.decl;
        for (size_t fi = 0u; fi < sd->field_count; fi++) {
            const CevExpr *fv = NULL;
            for (size_t j = 0u; j < e->as.struct_lit.field_count; j++) {
                if (cev_str_eq(e->as.struct_lit.fields[j].name, sd->fields[fi].name)) {
                    fv = e->as.struct_lit.fields[j].value;
                    break;
                }
            }
            if (fv != NULL) {
                uint64_t foff = ct_struct_field_offset(sd, (uint32_t)fi);
                if (!vm_eval_const_ast_into(vm, fv, sd->fields[fi].resolved_type,
                                            dst_id, dst_off + foff, span)) {
                    return false;
                }
            }
        }
        return true;
    }
    case EXPR_TUPLE_LIT: {
        for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
            uint64_t eoff = ct_tuple_elem_offset(ty, (uint32_t)i);
            if (!vm_eval_const_ast_into(vm, e->as.tuple_lit.elems[i], ty->as.tuple.elems[i],
                                        dst_id, dst_off + eoff, span)) {
                return false;
            }
        }
        return true;
    }
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN: {
        const SemaType *qt = (e->kind == EXPR_TYPE_SIZE || e->kind == EXPR_TYPE_ALIGN)
                                 ? e->as.type_query.resolved_type
                                 : e->as.unary.target->sema_type;
        CevTypeLayout qlo = ct_layout(qt);
        uint64_t val = (e->kind == EXPR_TYPE_ALIGN || e->kind == EXPR_POSTFIX_ALIGN) ? qlo.align : qlo.size;
        ct_write_u64_le(da->bytes + dst_off, val);
        return true;
    }
    case EXPR_TYPE_OWNERSHIP: {
        da->bytes[dst_off] = (uint8_t)cev_type_ownership(e->as.type_query.resolved_type);
        return true;
    }
    case EXPR_TYPE_INFO:
    case EXPR_TYPE_OF: {
        const SemaType *qt = (e->kind == EXPR_TYPE_INFO) ? e->as.type_query.resolved_type
                                                         : e->as.unary.target->sema_type;
        uint32_t tid = vm_intern_type_node(vm, qt, span);
        if (tid == 0u) return false;
        VmPtr p = { tid, 0u, false, NULL };
        return vm_write_ptr(vm, dst_id, dst_off, p, span);
    }
    default:
        vm_fail(vm, span, "unsupported constant global initializer inside '@comptime'");
        return false;
    }
}

static uint32_t vm_get_global_alloc(ComptimeVm *vm, const CevGlobalDecl *gd, CevSpan span) {
    if (!gd->is_const) {
        if (!vm->failed) {
            vm->failed = true;
            cev_diag_errorf(vm->diags, span,
                            "cannot access mutable 'global var' '%.*s' inside '@comptime(...)'",
                            (int)gd->name.len, gd->name.ptr);
        }
        return 0u;
    }
    for (size_t i = 0u; i < vm->gl_count; i++) {
        if (vm->gl_cache[i].gd == gd) {
            if (vm->gl_cache[i].state == 1u) {
                vm_fail(vm, span, "cyclic 'global const' dependency during '@comptime' evaluation");
                return 0u;
            }
            return vm->gl_cache[i].alloc_id;
        }
    }
    CevTypeLayout lo = ct_layout(gd->resolved_type);
    uint32_t gid = vm_new_alloc(vm, VM_ALLOC_GLOBAL, lo.size, lo.align, span);
    if (gid == 0u) return 0u;
    vm_get_alloc(vm, gid)->global_target = gd;

    if (vm->gl_count == vm->gl_cap) {
        size_t nc = vm->gl_cap == 0u ? 16u : vm->gl_cap * 2u;
        VmGlobalCache *ng = cev_arena_alloc(vm->arena, nc * sizeof(VmGlobalCache), sizeof(void *));
        if (ng == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return 0u;
        }
        if (vm->gl_count > 0u) {
            memcpy(ng, vm->gl_cache, vm->gl_count * sizeof(VmGlobalCache));
        }
        vm->gl_cache = ng;
        vm->gl_cap = nc;
    }
    size_t idx = vm->gl_count++;
    vm->gl_cache[idx].gd = gd;
    vm->gl_cache[idx].alloc_id = gid;
    vm->gl_cache[idx].state = 1u;

    if (gd->init != NULL) {
        if (!vm_eval_const_ast_into(vm, gd->init, gd->resolved_type, gid, 0u, span)) {
            return 0u;
        }
    }
    vm->gl_cache[idx].state = 2u;
    return gid;
}

static const MirFn *vm_get_fn_mir(ComptimeVm *vm, CevFnDecl *decl, CevSpan span) {
    for (size_t i = 0u; i < vm->mir_count; i++) {
        if (vm->mir_cache[i].decl == decl) {
            return &vm->mir_cache[i].mir;
        }
    }
    if (vm->mir_count == vm->mir_cap) {
        size_t nc = vm->mir_cap == 0u ? 16u : vm->mir_cap * 2u;
        VmMirCache *nm = cev_arena_alloc(vm->arena, nc * sizeof(VmMirCache), sizeof(void *));
        if (nm == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            return NULL;
        }
        if (vm->mir_count > 0u) {
            memcpy(nm, vm->mir_cache, vm->mir_count * sizeof(VmMirCache));
        }
        vm->mir_cache = nm;
        vm->mir_cap = nc;
    }
    size_t idx = vm->mir_count++;
    vm->mir_cache[idx].decl = decl;
    if (!cev_mir_lower_fn(decl, vm->arena, vm->diags, &vm->mir_cache[idx].mir)) {
        vm_fail(vm, span, "failed to lower function for '@comptime' evaluation");
        return NULL;
    }
    return &vm->mir_cache[idx].mir;
}

static bool vm_eval_operand_into(ComptimeVm *vm,
                                 const uint32_t *local_allocs,
                                 const MirOperand *op,
                                 uint32_t dst_id,
                                 uint64_t dst_off,
                                 CevSpan span) {
    if (op == NULL || op->type == NULL || cev_type_is_zst(op->type)) return true;
    CevTypeLayout lo = ct_layout(op->type);
    switch (op->kind) {
    case MIR_OP_LOCAL:
        return vm_copy_bytes(vm, dst_id, dst_off, local_allocs[op->as.local], 0u, lo.size, false, span);
    case MIR_OP_CONST_INT:
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes + dst_off,
                        op->type->as.int_ty.bits, (uint64_t)op->as.i64_val);
        return true;
    case MIR_OP_CONST_UINT: {
        uint64_t v = op->num_is_neg ? (0ULL - op->as.u64_val) : op->as.u64_val;
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes + dst_off, op->type->as.int_ty.bits, v);
        return true;
    }
    case MIR_OP_CONST_FLOAT: {
        char buf[256];
        size_t n = op->as.num_text.len < sizeof(buf) - 1u ? op->as.num_text.len : sizeof(buf) - 1u;
        memcpy(buf, op->as.num_text.ptr, n);
        buf[n] = '\0';
        double dv = strtod(buf, NULL);
        if (op->num_is_neg) dv = -dv;
        if (op->type->as.float_ty.bits == 32u) {
            float fv = (float)dv;
            uint32_t u = 0u;
            memcpy(&u, &fv, 4u);
            ct_write_u32_le(vm_get_alloc(vm, dst_id)->bytes + dst_off, u);
        } else {
            uint64_t u = 0u;
            memcpy(&u, &dv, 8u);
            ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes + dst_off, u);
        }
        return true;
    }
    case MIR_OP_CONST_BOOL:
        vm_get_alloc(vm, dst_id)->bytes[dst_off] = op->as.bool_val ? 1u : 0u;
        return true;
    case MIR_OP_CONST_NULL:
        if (op->type->kind == STY_OPT && op->type->as.opt.inner != NULL &&
            op->type->as.opt.inner->kind == STY_ENUM) {
            const CevEnumDecl *ed = op->type->as.opt.inner->as.enm.decl;
            memset(vm_get_alloc(vm, dst_id)->bytes + dst_off, 0, (size_t)lo.size);
            ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes + dst_off,
                            ed->resolved_tag_type->as.int_ty.bits, ~0ULL);
            return true;
        }
        return vm_write_ptr(vm, dst_id, dst_off, (VmPtr){ 0u, 0u, false, NULL }, span);
    case MIR_OP_CONST_STR: {
        uint32_t sid = vm_intern_cstr(vm, op->as.str_val.bytes, op->as.str_val.byte_len, span);
        if (sid == 0u) return false;
        if (!vm_write_ptr(vm, dst_id, dst_off, (VmPtr){ sid, 0u, false, NULL }, span)) return false;
        ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes + dst_off + 8u, (uint64_t)op->as.str_val.byte_len);
        return true;
    }
    case MIR_OP_CONST_FN:
        return vm_write_ptr(vm, dst_id, dst_off, (VmPtr){ 0u, 0u, true, op->as.fn_decl }, span);
    case MIR_OP_GLOBAL_ADDR: {
        uint32_t gid = vm_get_global_alloc(vm, op->as.global_decl, span);
        if (gid == 0u) return false;
        return vm_write_ptr(vm, dst_id, dst_off, (VmPtr){ gid, 0u, false, NULL }, span);
    }
    case MIR_OP_CONST_UNIT:
        return true;
    case MIR_OP_TYPE_INFO: {
        uint32_t tid = vm_intern_type_node(vm, op->as.type_info_target, span);
        if (tid == 0u) return false;
        return vm_write_ptr(vm, dst_id, dst_off, (VmPtr){ tid, 0u, false, NULL }, span);
    }
    case MIR_OP_COMPTIME_VAL: {
        const CevComptimeVal *cv = op->as.comptime_val;
        uint32_t *sub_ids = NULL;
        if (cv->blob_count > 0u) {
            sub_ids = cev_arena_alloc(vm->arena, cv->blob_count * sizeof(uint32_t), sizeof(uint32_t));
            if (sub_ids == NULL) {
                vm->diags->oom = true;
                vm->failed = true;
                return false;
            }
            for (size_t i = 0u; i < cv->blob_count; i++) {
                sub_ids[i] = vm_new_alloc(vm, VM_ALLOC_HEAP, cv->blobs[i].size, cv->blobs[i].align, span);
                if (sub_ids[i] == 0u) return false;
            }
            for (size_t i = 0u; i < cv->blob_count; i++) {
                if (!vm_import_blob_into_alloc(vm, sub_ids[i], &cv->blobs[i], sub_ids, span)) return false;
            }
        }
        uint32_t rtmp = vm_new_alloc(vm, VM_ALLOC_STACK, cv->root.size, cv->root.align, span);
        if (rtmp == 0u) return false;
        if (!vm_import_blob_into_alloc(vm, rtmp, &cv->root, sub_ids, span)) return false;
        return vm_copy_bytes(vm, dst_id, dst_off, rtmp, 0u, cv->root.size, false, span);
    }
    }
    return false;
}

static bool vm_eval_operand_scalar_u64(ComptimeVm *vm,
                                       const uint32_t *local_allocs,
                                       const MirOperand *op,
                                       uint64_t *out_u,
                                       CevSpan span) {
    CevTypeLayout lo = ct_layout(op->type);
    uint32_t tmp = vm_new_alloc(vm, VM_ALLOC_STACK, lo.size > 0u ? lo.size : 8u, 8u, span);
    if (tmp == 0u) return false;
    if (!vm_eval_operand_into(vm, local_allocs, op, tmp, 0u, span)) return false;
    const uint8_t *b = vm_get_alloc(vm, tmp)->bytes;
    if (op->type->kind == STY_BOOL) {
        *out_u = b[0] != 0u ? 1u : 0u;
    } else if (op->type->kind == STY_INT) {
        *out_u = ct_read_uint_le(b, op->type->as.int_ty.bits);
    } else if (op->type->kind == STY_ENUM && !op->type->as.enm.decl->has_payload) {
        *out_u = ct_read_uint_le(b, op->type->as.enm.decl->resolved_tag_type->as.int_ty.bits);
    } else {
        *out_u = ct_read_u64_le(b);
    }
    return true;
}

static bool vm_eval_operand_f64(ComptimeVm *vm,
                                const uint32_t *local_allocs,
                                const MirOperand *op,
                                double *out_d,
                                CevSpan span) {
    CevTypeLayout lo = ct_layout(op->type);
    uint32_t tmp = vm_new_alloc(vm, VM_ALLOC_STACK, lo.size, lo.align, span);
    if (tmp == 0u) return false;
    if (!vm_eval_operand_into(vm, local_allocs, op, tmp, 0u, span)) return false;
    const uint8_t *b = vm_get_alloc(vm, tmp)->bytes;
    if (op->type->as.float_ty.bits == 32u) {
        uint32_t u = ct_read_u32_le(b);
        float f = 0.0f;
        memcpy(&f, &u, 4u);
        *out_d = (double)f;
    } else {
        uint64_t u = ct_read_u64_le(b);
        double d = 0.0;
        memcpy(&d, &u, 8u);
        *out_d = d;
    }
    return true;
}

static bool vm_resolve_place(ComptimeVm *vm,
                             const MirFn *fn,
                             const uint32_t *local_allocs,
                             const MirPlace *p,
                             uint32_t *out_alloc,
                             uint64_t *out_off,
                             CevSpan span) {
    uint32_t cur_id = local_allocs[p->base];
    uint64_t cur_off = 0u;
    const SemaType *cur_ty = fn->locals[p->base].type;

    for (uint32_t i = 0u; i < p->proj_count; i++) {
        const MirProj *pr = &p->projs[i];
        switch (pr->kind) {
        case MIR_PROJ_DEREF: {
            VmPtr ptr = vm_read_ptr(vm, cur_id, cur_off, span);
            if (vm->failed) return false;
            cur_id = ptr.alloc_id;
            cur_off = ptr.offset;
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_FIELD: {
            if (cur_ty->kind == STY_STRUCT) {
                cur_off += ct_struct_field_offset(cur_ty->as.strct.decl, pr->as.field_idx);
            } else if (cur_ty->kind == STY_TUPLE) {
                cur_off += ct_tuple_elem_offset(cur_ty, pr->as.field_idx);
            } else if (cur_ty->kind == STY_SLICE || cur_ty->kind == STY_STR) {
                cur_off += (pr->as.field_idx == 1u) ? 8u : 0u;
            }
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_INDEX: {
            const SemaType *idx_ty = fn->locals[pr->as.index_local].type;
            const uint8_t *ib = vm_get_alloc(vm, local_allocs[pr->as.index_local])->bytes;
            uint64_t raw_idx = ct_read_uint_le(ib, idx_ty->as.int_ty.bits);
            if (idx_ty->as.int_ty.is_signed) {
                int64_t sidx = ct_sign_extend(raw_idx, idx_ty->as.int_ty.bits);
                if (sidx < 0) {
                    vm_fail(vm, span, "comptime negative index out of bounds");
                    return false;
                }
                raw_idx = (uint64_t)sidx;
            }
            if (cur_ty->kind == STY_ARRAY) {
                if (raw_idx >= cur_ty->as.array.len) {
                    vm_fail(vm, span, "comptime array index out of bounds");
                    return false;
                }
                CevTypeLayout elo = ct_layout(cur_ty->as.array.elem);
                cur_off += raw_idx * elo.size;
            } else if (cur_ty->kind == STY_SLICE || cur_ty->kind == STY_STR) {
                VmPtr sp = vm_read_ptr(vm, cur_id, cur_off, span);
                if (vm->failed) return false;
                if (!vm_check_range(vm, cur_id, cur_off + 8u, 8u, span)) return false;
                uint64_t slen = ct_read_u64_le(vm_get_alloc(vm, cur_id)->bytes + cur_off + 8u);
                if (raw_idx >= slen) {
                    vm_fail(vm, span, "comptime slice/str index out of bounds");
                    return false;
                }
                uint64_t esz = (cur_ty->kind == STY_STR) ? 1u : ct_layout(cur_ty->as.slice.elem).size;
                cur_id = sp.alloc_id;
                cur_off = sp.offset + raw_idx * esz;
            } else if (cur_ty->kind == STY_PTR) {
                VmPtr pp = vm_read_ptr(vm, cur_id, cur_off, span);
                if (vm->failed) return false;
                CevTypeLayout elo = ct_layout(cur_ty->as.ptr.inner);
                cur_id = pp.alloc_id;
                cur_off = pp.offset + raw_idx * elo.size;
            }
            cur_ty = pr->result_type;
            break;
        }
        case MIR_PROJ_ENUM_PAYLOAD: {
            const CevEnumDecl *ed = cur_ty->as.enm.decl;
            cur_off += ct_enum_payload_offset(ed);
            cur_ty = pr->result_type;
            break;
        }
        }
    }

    *out_alloc = cur_id;
    *out_off = cur_off;
    return true;
}

static bool vm_is_mem_comptime_stub(const CevProgram *prog,
                                    const CevFnDecl *fn,
                                    int *out_kind) {
    if (prog == NULL || fn == NULL || fn->pkg_id >= prog->pkg_count) return false;
    if (!cev_str_eq_cstr(prog->pkgs[fn->pkg_id].name, "mem")) return false;
    if (cev_str_eq_cstr(fn->name, "comptime_vtable_alloc")) { *out_kind = 1; return true; }
    if (cev_str_eq_cstr(fn->name, "comptime_vtable_resize")) { *out_kind = 2; return true; }
    if (cev_str_eq_cstr(fn->name, "comptime_vtable_free")) { *out_kind = 3; return true; }
    return false;
}

static bool vm_handle_comptime_alloc_stub(ComptimeVm *vm,
                                          int kind,
                                          const MirFn *caller_fn,
                                          const uint32_t *arg_allocs,
                                          const SemaType *ret_ty,
                                          uint32_t ret_alloc,
                                          CevSpan span) {
    (void)caller_fn;
    if (kind == 1) {
        /* alloc(ctx, len, align) -> [] u8 ! AllocError */
        uint64_t len = ct_read_u64_le(vm_get_alloc(vm, arg_allocs[1])->bytes);
        uint64_t align = ct_read_u64_le(vm_get_alloc(vm, arg_allocs[2])->bytes);
        const CevEnumDecl *res_ed = ret_ty->as.enm.decl;
        uint64_t pay_off = ct_enum_payload_offset(res_ed);
        if (len > (uint64_t)CEV_COMPTIME_MAX_MEM ||
            vm->mem_bytes > (uint64_t)CEV_COMPTIME_MAX_MEM - len) {
            /* Return .OutOfMemory cleanly (allows testing OOM inside @comptime!). */
            uint32_t oom_idx = find_enum_variant_idx_cstr(res_ed, "OutOfMemory");
            ct_write_int_le(vm_get_alloc(vm, ret_alloc)->bytes,
                            res_ed->resolved_tag_type->as.int_ty.bits,
                            res_ed->variants[oom_idx].tag_unsigned);
            return true;
        }
        uint32_t hid = vm_new_alloc(vm, VM_ALLOC_HEAP, len, align, span);
        if (hid == 0u) return false;
        ct_write_int_le(vm_get_alloc(vm, ret_alloc)->bytes,
                        res_ed->resolved_tag_type->as.int_ty.bits, 0u);
        if (!vm_write_ptr(vm, ret_alloc, pay_off, (VmPtr){ hid, 0u, false, NULL }, span)) return false;
        ct_write_u64_le(vm_get_alloc(vm, ret_alloc)->bytes + pay_off + 8u, len);
        return true;
    }
    if (kind == 2) {
        /* resize(ctx, buf, align, new_len) -> bool */
        VmPtr bp = vm_read_ptr(vm, arg_allocs[1], 0u, span);
        uint64_t new_len = ct_read_u64_le(vm_get_alloc(vm, arg_allocs[3])->bytes);
        VmAlloc *ba = vm_get_alloc(vm, bp.alloc_id);
        bool ok = (ba != NULL && !ba->freed && bp.offset == 0u && new_len <= ba->size);
        vm_get_alloc(vm, ret_alloc)->bytes[0] = ok ? 1u : 0u;
        return true;
    }
    if (kind == 3) {
        /* free(ctx, buf, align) -> void */
        VmPtr bp = vm_read_ptr(vm, arg_allocs[1], 0u, span);
        VmAlloc *ba = vm_get_alloc(vm, bp.alloc_id);
        if (ba != NULL && ba->kind == VM_ALLOC_HEAP) {
            ba->freed = true;
        }
        return true;
    }
    return false;
}

static bool vm_exec_binary(ComptimeVm *vm,
                           const MirFn *fn,
                           const uint32_t *local_allocs,
                           const MirInst *in) {
    const SemaType *lty = in->as.binary.lhs.type;
    const SemaType *dty = fn->locals[in->as.binary.dst].type;
    uint32_t dst_id = local_allocs[in->as.binary.dst];
    CevTokenKind op = in->as.binary.op;

    if (lty->kind == STY_FLOAT) {
        double a = 0.0, b = 0.0;
        if (!vm_eval_operand_f64(vm, local_allocs, &in->as.binary.lhs, &a, in->span)) return false;
        if (!vm_eval_operand_f64(vm, local_allocs, &in->as.binary.rhs, &b, in->span)) return false;
        bool is_f32 = (lty->as.float_ty.bits == 32u);
        if (dty->kind == STY_BOOL) {
            bool r = false;
            if (op == TOK_EQ_EQ) r = (a == b);
            else if (op == TOK_NEQ) r = (a != b);
            else if (op == TOK_LT) r = (a < b);
            else if (op == TOK_LE) r = (a <= b);
            else if (op == TOK_GT) r = (a > b);
            else if (op == TOK_GE) r = (a >= b);
            vm_get_alloc(vm, dst_id)->bytes[0] = r ? 1u : 0u;
            return true;
        }
        double res = 0.0;
        if (is_f32) {
            float fa = (float)a, fb = (float)b, fr = 0.0f;
            if (op == TOK_PLUS) fr = fa + fb;
            else if (op == TOK_MINUS) fr = fa - fb;
            else if (op == TOK_STAR) fr = fa * fb;
            else if (op == TOK_SLASH) fr = fa / fb;
            uint32_t u = 0u;
            memcpy(&u, &fr, 4u);
            ct_write_u32_le(vm_get_alloc(vm, dst_id)->bytes, u);
            return true;
        }
        if (op == TOK_PLUS) res = a + b;
        else if (op == TOK_MINUS) res = a - b;
        else if (op == TOK_STAR) res = a * b;
        else if (op == TOK_SLASH) res = a / b;
        uint64_t u = 0u;
        memcpy(&u, &res, 8u);
        ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes, u);
        return true;
    }

    if (lty->kind == STY_PTR || lty->kind == STY_FN || lty->kind == STY_REENTRANT ||
        (lty->kind == STY_OPT && lty->as.opt.inner != NULL &&
         (lty->as.opt.inner->kind == STY_PTR || lty->as.opt.inner->kind == STY_FN ||
          lty->as.opt.inner->kind == STY_REENTRANT))) {
        uint32_t ta = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
        uint32_t tb = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
        if (ta == 0u || tb == 0u) return false;
        if (!vm_eval_operand_into(vm, local_allocs, &in->as.binary.lhs, ta, 0u, in->span)) return false;
        if (!vm_eval_operand_into(vm, local_allocs, &in->as.binary.rhs, tb, 0u, in->span)) return false;
        VmPtr pa = vm_read_ptr(vm, ta, 0u, in->span);
        VmPtr pb = vm_read_ptr(vm, tb, 0u, in->span);
        bool eq = (pa.is_fn == pb.is_fn) &&
                  (pa.is_fn ? (pa.fn_decl == pb.fn_decl)
                            : (pa.alloc_id == pb.alloc_id && pa.offset == pb.offset));
        vm_get_alloc(vm, dst_id)->bytes[0] = (op == TOK_EQ_EQ ? eq : !eq) ? 1u : 0u;
        return true;
    }

    uint64_t au = 0u, bu = 0u;
    if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.binary.lhs, &au, in->span)) return false;
    if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.binary.rhs, &bu, in->span)) return false;

    if (lty->kind == STY_BOOL || lty->kind == STY_ENUM || lty->kind == STY_OPT) {
        bool eq = (au == bu);
        vm_get_alloc(vm, dst_id)->bytes[0] = (op == TOK_EQ_EQ ? eq : !eq) ? 1u : 0u;
        return true;
    }

    uint64_t bits = lty->as.int_ty.bits;
    bool is_signed = lty->as.int_ty.is_signed;
    int64_t as = ct_sign_extend(au, bits);
    int64_t bs = ct_sign_extend(bu, bits);
    uint64_t am = ct_mask_bits(au, bits);
    uint64_t bm = ct_mask_bits(bu, bits);
    uint64_t umax = (bits == 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
    int64_t smax = (bits == 64u) ? INT64_MAX : ((int64_t)((1ULL << (bits - 1u)) - 1ULL));
    int64_t smin = (bits == 64u) ? INT64_MIN : (-smax - 1);

    if (dty->kind == STY_BOOL) {
        bool r = false;
        if (op == TOK_EQ_EQ) r = (am == bm);
        else if (op == TOK_NEQ) r = (am != bm);
        else if (op == TOK_LT) r = is_signed ? (as < bs) : (am < bm);
        else if (op == TOK_LE) r = is_signed ? (as <= bs) : (am <= bm);
        else if (op == TOK_GT) r = is_signed ? (as > bs) : (am > bm);
        else if (op == TOK_GE) r = is_signed ? (as >= bs) : (am >= bm);
        vm_get_alloc(vm, dst_id)->bytes[0] = r ? 1u : 0u;
        return true;
    }

    uint64_t res = 0u;
    switch (op) {
    case TOK_PLUS:
        if (is_signed) {
            if ((bs > 0 && as > smax - bs) || (bs < 0 && as < smin - bs)) {
                vm_fail(vm, in->span, "comptime signed integer addition overflow");
                return false;
            }
            res = (uint64_t)(as + bs);
        } else {
            if (am > umax - bm) {
                vm_fail(vm, in->span, "comptime unsigned integer addition overflow");
                return false;
            }
            res = am + bm;
        }
        break;
    case TOK_MINUS:
        if (is_signed) {
            if ((bs < 0 && as > smax + bs) || (bs > 0 && as < smin + bs)) {
                vm_fail(vm, in->span, "comptime signed integer subtraction overflow");
                return false;
            }
            res = (uint64_t)(as - bs);
        } else {
            if (am < bm) {
                vm_fail(vm, in->span, "comptime unsigned integer subtraction underflow");
                return false;
            }
            res = am - bm;
        }
        break;
    case TOK_STAR:
        if (is_signed) {
            if (as != 0 && bs != 0) {
                if ((as == smin && bs == -1) || (bs == smin && as == -1)) {
                    vm_fail(vm, in->span, "comptime signed integer multiplication overflow");
                    return false;
                }
                int64_t prod = (int64_t)((uint64_t)as * (uint64_t)bs);
                if (prod < smin || prod > smax || prod / as != bs) {
                    vm_fail(vm, in->span, "comptime signed integer multiplication overflow");
                    return false;
                }
                res = (uint64_t)prod;
            } else {
                res = 0u;
            }
        } else {
            if (am != 0u && bm > umax / am) {
                vm_fail(vm, in->span, "comptime unsigned integer multiplication overflow");
                return false;
            }
            res = am * bm;
        }
        break;
    case TOK_SLASH:
        if (bm == 0u) {
            vm_fail(vm, in->span, "comptime division by zero");
            return false;
        }
        if (is_signed) {
            if (as == smin && bs == -1) {
                vm_fail(vm, in->span, "comptime signed integer division overflow");
                return false;
            }
            res = (uint64_t)(as / bs);
        } else {
            res = am / bm;
        }
        break;
    case TOK_PERCENT:
        if (bm == 0u) {
            vm_fail(vm, in->span, "comptime modulo by zero");
            return false;
        }
        if (is_signed) {
            if (as == smin && bs == -1) {
                vm_fail(vm, in->span, "comptime signed integer modulo overflow");
                return false;
            }
            res = (uint64_t)(as % bs);
        } else {
            res = am % bm;
        }
        break;
    case TOK_PLUS_WRAP:  res = ct_mask_bits(am + bm, bits); break;
    case TOK_MINUS_WRAP: res = ct_mask_bits(am - bm, bits); break;
    case TOK_STAR_WRAP:  res = ct_mask_bits(am * bm, bits); break;
    case TOK_PLUS_SAT:
        if (is_signed) {
            if (bs > 0 && as > smax - bs) res = (uint64_t)smax;
            else if (bs < 0 && as < smin - bs) res = (uint64_t)smin;
            else res = (uint64_t)(as + bs);
        } else {
            res = (am > umax - bm) ? umax : (am + bm);
        }
        break;
    case TOK_MINUS_SAT:
        if (is_signed) {
            if (bs < 0 && as > smax + bs) res = (uint64_t)smax;
            else if (bs > 0 && as < smin + bs) res = (uint64_t)smin;
            else res = (uint64_t)(as - bs);
        } else {
            res = (am < bm) ? 0u : (am - bm);
        }
        break;
    case TOK_STAR_SAT:
        if (is_signed) {
            if (as == 0 || bs == 0) res = 0u;
            else if ((as == smin && bs == -1) || (bs == smin && as == -1)) res = (uint64_t)smax;
            else {
                int64_t prod = (int64_t)((uint64_t)as * (uint64_t)bs);
                if (prod / as != bs || prod > smax || prod < smin) {
                    res = ((as > 0) == (bs > 0)) ? (uint64_t)smax : (uint64_t)smin;
                } else {
                    res = (uint64_t)prod;
                }
            }
        } else {
            res = (am != 0u && bm > umax / am) ? umax : (am * bm);
        }
        break;
    case TOK_AMP:   res = am & bm; break;
    case TOK_PIPE:  res = am | bm; break;
    case TOK_CARET: res = am ^ bm; break;
    case TOK_SHL:
        if (bm >= bits) {
            vm_fail(vm, in->span, "comptime shift count out of range");
            return false;
        }
        res = ct_mask_bits(am << bm, bits);
        break;
    case TOK_SHR:
        if (bm >= bits) {
            vm_fail(vm, in->span, "comptime shift count out of range");
            return false;
        }
        res = is_signed ? (uint64_t)(as >> bm) : (am >> bm);
        break;
    default:
        vm_fail(vm, in->span, "unsupported binary operator inside '@comptime'");
        return false;
    }

    ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, bits, res);
    return true;
}

static bool vm_exec_cast(ComptimeVm *vm,
                         const MirFn *fn,
                         const uint32_t *local_allocs,
                         const MirInst *in) {
    (void)fn;
    const SemaType *ft = in->as.cast.from_type;
    const SemaType *tt = in->as.cast.to_type;
    uint32_t dst_id = local_allocs[in->as.cast.dst];

    if (cev_type_is_zst(tt)) return true;

    CevTypeLayout flo = ct_layout(ft);
    uint32_t src_tmp = vm_new_alloc(vm, VM_ALLOC_STACK, flo.size > 0u ? flo.size : 8u, 8u, in->span);
    if (src_tmp == 0u) return false;
    if (!vm_eval_operand_into(vm, local_allocs, &in->as.cast.src, src_tmp, 0u, in->span)) return false;

    /* Slice / str conversions (16B fat pointer copy preserving reloc). */
    if ((ft->kind == STY_STR || ft->kind == STY_SLICE) &&
        (tt->kind == STY_STR || tt->kind == STY_SLICE)) {
        return vm_copy_bytes(vm, dst_id, 0u, src_tmp, 0u, 16u, false, in->span);
    }

    /* Ptr / Fn / Opt-Ptr / Opt-Fn conversions preserving provenance. */
    bool f_is_ptr_like = (ft->kind == STY_PTR || ft->kind == STY_FN || ft->kind == STY_REENTRANT ||
                          (ft->kind == STY_OPT && ft->as.opt.inner != NULL &&
                           ft->as.opt.inner->kind != STY_ENUM));
    bool t_is_ptr_like = (tt->kind == STY_PTR || tt->kind == STY_FN || tt->kind == STY_REENTRANT ||
                          (tt->kind == STY_OPT && tt->as.opt.inner != NULL &&
                           tt->as.opt.inner->kind != STY_ENUM));
    if (f_is_ptr_like && t_is_ptr_like) {
        VmPtr p = vm_read_ptr(vm, src_tmp, 0u, in->span);
        if (tt->kind == STY_PTR && !p.is_fn && p.alloc_id == 0u && p.offset == 0u) {
            vm_fail(vm, in->span, "comptime cast of null pointer to non-null pointer");
            return false;
        }
        return vm_write_ptr(vm, dst_id, 0u, p, in->span);
    }

    /* int -> ptr / ?ptr (sentinel / synthetic addr). */
    if (ft->kind == STY_INT && t_is_ptr_like) {
        uint64_t v = ct_read_uint_le(vm_get_alloc(vm, src_tmp)->bytes, ft->as.int_ty.bits);
        if (tt->kind == STY_PTR && v == 0u) {
            vm_fail(vm, in->span, "comptime cast of 0 to non-null pointer");
            return false;
        }
        return vm_write_ptr(vm, dst_id, 0u, (VmPtr){ 0u, v, false, NULL }, in->span);
    }

    /* ptr / ?ptr -> int (synthetic aligned address for align_forward math). */
    if (f_is_ptr_like && tt->kind == STY_INT) {
        VmPtr p = vm_read_ptr(vm, src_tmp, 0u, in->span);
        uint64_t addr = (p.alloc_id == 0u) ? p.offset : (((uint64_t)p.alloc_id << 24) + p.offset);
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, tt->as.int_ty.bits, addr);
        return true;
    }

    /* Enum <-> ?Enum same underlying layout. */
    if ((ft->kind == STY_ENUM && tt->kind == STY_OPT && tt->as.opt.inner->kind == STY_ENUM) ||
        (ft->kind == STY_OPT && ft->as.opt.inner->kind == STY_ENUM && tt->kind == STY_ENUM)) {
        return vm_copy_bytes(vm, dst_id, 0u, src_tmp, 0u, flo.size, false, in->span);
    }

    /* int -> Enum / ?Enum */
    if (ft->kind == STY_INT &&
        (tt->kind == STY_ENUM || (tt->kind == STY_OPT && tt->as.opt.inner->kind == STY_ENUM))) {
        bool to_opt = (tt->kind == STY_OPT);
        const CevEnumDecl *ed = to_opt ? tt->as.opt.inner->as.enm.decl : tt->as.enm.decl;
        uint64_t raw = ct_read_uint_le(vm_get_alloc(vm, src_tmp)->bytes, ft->as.int_ty.bits);
        int64_t sv = ft->as.int_ty.is_signed ? ct_sign_extend(raw, ft->as.int_ty.bits) : (int64_t)raw;
        bool valid = false;
        uint64_t matched = 0u;
        for (size_t i = 0u; i < ed->variant_count; i++) {
            if (ed->resolved_tag_type->as.int_ty.is_signed) {
                if (ft->as.int_ty.is_signed ? (sv == ed->variants[i].tag_signed)
                                            : (ed->variants[i].tag_signed >= 0 && raw == (uint64_t)ed->variants[i].tag_signed)) {
                    valid = true;
                    matched = (uint64_t)ed->variants[i].tag_signed;
                    break;
                }
            } else {
                if (!ft->as.int_ty.is_signed ? (raw == ed->variants[i].tag_unsigned)
                                             : (sv >= 0 && (uint64_t)sv == ed->variants[i].tag_unsigned)) {
                    valid = true;
                    matched = ed->variants[i].tag_unsigned;
                    break;
                }
            }
        }
        if (!valid) {
            if (to_opt) {
                ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, ed->resolved_tag_type->as.int_ty.bits, ~0ULL);
                return true;
            }
            vm_fail(vm, in->span, "comptime invalid enum cast");
            return false;
        }
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, ed->resolved_tag_type->as.int_ty.bits, matched);
        return true;
    }

    /* Enum -> int */
    if (ft->kind == STY_ENUM && tt->kind == STY_INT) {
        const SemaType *tag_ty = ft->as.enm.decl->resolved_tag_type;
        uint64_t raw = ct_read_uint_le(vm_get_alloc(vm, src_tmp)->bytes, tag_ty->as.int_ty.bits);
        uint64_t ext = tag_ty->as.int_ty.is_signed ? (uint64_t)ct_sign_extend(raw, tag_ty->as.int_ty.bits) : raw;
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, tt->as.int_ty.bits, ext);
        return true;
    }

    /* int <-> int */
    if (ft->kind == STY_INT && tt->kind == STY_INT) {
        uint64_t raw = ct_read_uint_le(vm_get_alloc(vm, src_tmp)->bytes, ft->as.int_ty.bits);
        uint64_t ext = ft->as.int_ty.is_signed ? (uint64_t)ct_sign_extend(raw, ft->as.int_ty.bits) : raw;
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, tt->as.int_ty.bits, ext);
        return true;
    }

    /* int -> float */
    if (ft->kind == STY_INT && tt->kind == STY_FLOAT) {
        uint64_t raw = ct_read_uint_le(vm_get_alloc(vm, src_tmp)->bytes, ft->as.int_ty.bits);
        double dv = ft->as.int_ty.is_signed ? (double)ct_sign_extend(raw, ft->as.int_ty.bits) : (double)raw;
        if (tt->as.float_ty.bits == 32u) {
            float fv = (float)dv;
            uint32_t u = 0u;
            memcpy(&u, &fv, 4u);
            ct_write_u32_le(vm_get_alloc(vm, dst_id)->bytes, u);
        } else {
            uint64_t u = 0u;
            memcpy(&u, &dv, 8u);
            ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes, u);
        }
        return true;
    }

    /* float -> int */
    if (ft->kind == STY_FLOAT && tt->kind == STY_INT) {
        double dv = 0.0;
        if (ft->as.float_ty.bits == 32u) {
            uint32_t u = ct_read_u32_le(vm_get_alloc(vm, src_tmp)->bytes);
            float fv = 0.0f;
            memcpy(&fv, &u, 4u);
            dv = (double)fv;
        } else {
            uint64_t u = ct_read_u64_le(vm_get_alloc(vm, src_tmp)->bytes);
            memcpy(&dv, &u, 8u);
        }
        uint64_t res = tt->as.int_ty.is_signed ? (uint64_t)(int64_t)dv : (uint64_t)dv;
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, tt->as.int_ty.bits, res);
        return true;
    }

    /* float <-> float */
    if (ft->kind == STY_FLOAT && tt->kind == STY_FLOAT) {
        double dv = 0.0;
        if (ft->as.float_ty.bits == 32u) {
            uint32_t u = ct_read_u32_le(vm_get_alloc(vm, src_tmp)->bytes);
            float fv = 0.0f;
            memcpy(&fv, &u, 4u);
            dv = (double)fv;
        } else {
            uint64_t u = ct_read_u64_le(vm_get_alloc(vm, src_tmp)->bytes);
            memcpy(&dv, &u, 8u);
        }
        if (tt->as.float_ty.bits == 32u) {
            float fv = (float)dv;
            uint32_t u = 0u;
            memcpy(&u, &fv, 4u);
            ct_write_u32_le(vm_get_alloc(vm, dst_id)->bytes, u);
        } else {
            uint64_t u = 0u;
            memcpy(&u, &dv, 8u);
            ct_write_u64_le(vm_get_alloc(vm, dst_id)->bytes, u);
        }
        return true;
    }

    /* bool -> int */
    if (ft->kind == STY_BOOL && tt->kind == STY_INT) {
        uint64_t bv = vm_get_alloc(vm, src_tmp)->bytes[0] != 0u ? 1u : 0u;
        ct_write_int_le(vm_get_alloc(vm, dst_id)->bytes, tt->as.int_ty.bits, bv);
        return true;
    }

    return vm_copy_bytes(vm, dst_id, 0u, src_tmp, 0u, ct_layout(tt).size, false, in->span);
}

static bool vm_exec_fn(ComptimeVm *vm,
                       const MirFn *fn,
                       const uint32_t *arg_allocs,
                       uint32_t arg_count,
                       uint32_t ret_alloc,
                       CevSpan call_span) {
    if (vm->depth >= (uint32_t)CEV_COMPTIME_MAX_DEPTH) {
        vm_fail(vm, call_span, "comptime recursion depth limit exceeded (max 128)");
        return false;
    }
    vm->depth++;

    uint32_t *local_allocs = NULL;
    if (fn->local_count > 0u) {
        local_allocs = cev_arena_alloc(vm->arena, (size_t)fn->local_count * sizeof(uint32_t), sizeof(uint32_t));
        if (local_allocs == NULL) {
            vm->diags->oom = true;
            vm->failed = true;
            vm->depth--;
            return false;
        }
        for (uint32_t i = 0u; i < fn->local_count; i++) {
            CevTypeLayout lo = ct_layout(fn->locals[i].type);
            local_allocs[i] = vm_new_alloc(vm, VM_ALLOC_STACK, lo.size, lo.align, call_span);
            if (vm->failed) {
                vm->depth--;
                return false;
            }
        }
    }

    /* Copy parameter values into param locals. */
    if (fn->decl != NULL) {
        for (uint32_t i = 0u; i < arg_count && i < (uint32_t)fn->decl->param_count; i++) {
            size_t pid = fn->decl->params[i].local_id;
            if (pid < fn->local_count) {
                CevTypeLayout plo = ct_layout(fn->locals[pid].type);
                if (!vm_copy_bytes(vm, local_allocs[pid], 0u, arg_allocs[i], 0u, plo.size, false, call_span)) {
                    vm->depth--;
                    return false;
                }
            }
        }
    }

    MirBlockId cur_bb = 0u;
    bool ok = true;
    while (ok && !vm->failed) {
        if (cur_bb >= fn->block_count) {
            vm_fail(vm, call_span, "comptime control flow reached invalid block");
            ok = false;
            break;
        }
        const MirBlock *bb = &fn->blocks[cur_bb];
        for (uint32_t ii = 0u; ii < bb->inst_count && ok && !vm->failed; ii++) {
            if (++vm->steps > (uint64_t)CEV_COMPTIME_MAX_STEPS) {
                vm_fail(vm, bb->insts[ii].span, "comptime step budget exceeded (limit 1000000 steps)");
                ok = false;
                break;
            }
            const MirInst *in = &bb->insts[ii];
            switch (in->kind) {
            case MIR_INST_ASSIGN: {
                uint32_t pa = 0u;
                uint64_t po = 0u;
                if (!vm_resolve_place(vm, fn, local_allocs, &in->as.assign.dst, &pa, &po, in->span)) {
                    ok = false;
                    break;
                }
                if (!vm_eval_operand_into(vm, local_allocs, &in->as.assign.src, pa, po, in->span)) {
                    ok = false;
                }
                break;
            }
            case MIR_INST_MOVE: {
                CevTypeLayout lo = ct_layout(fn->locals[in->as.move_op.dst].type);
                if (!vm_copy_bytes(vm, local_allocs[in->as.move_op.dst], 0u,
                                   local_allocs[in->as.move_op.src], 0u, lo.size, false, in->span)) {
                    ok = false;
                }
                break;
            }
            case MIR_INST_LOAD: {
                uint32_t pa = 0u;
                uint64_t po = 0u;
                if (!vm_resolve_place(vm, fn, local_allocs, &in->as.load.src, &pa, &po, in->span)) {
                    ok = false;
                    break;
                }
                CevTypeLayout lo = ct_layout(fn->locals[in->as.load.dst].type);
                if (!vm_copy_bytes(vm, local_allocs[in->as.load.dst], 0u, pa, po, lo.size, false, in->span)) {
                    ok = false;
                }
                break;
            }
            case MIR_INST_ADDR_OF: {
                uint32_t pa = 0u;
                uint64_t po = 0u;
                if (!vm_resolve_place(vm, fn, local_allocs, &in->as.addr_of.src, &pa, &po, in->span)) {
                    ok = false;
                    break;
                }
                if (!vm_write_ptr(vm, local_allocs[in->as.addr_of.dst], 0u,
                                  (VmPtr){ pa, po, false, NULL }, in->span)) {
                    ok = false;
                }
                break;
            }
            case MIR_INST_UNARY: {
                const SemaType *sty = in->as.unary.src.type;
                uint32_t did = local_allocs[in->as.unary.dst];
                if (in->as.unary.op == MIR_UNOP_NOT) {
                    uint64_t v = 0u;
                    if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.unary.src, &v, in->span)) {
                        ok = false;
                        break;
                    }
                    vm_get_alloc(vm, did)->bytes[0] = (v == 0u) ? 1u : 0u;
                } else if (in->as.unary.op == MIR_UNOP_NEG) {
                    if (sty->kind == STY_FLOAT) {
                        double d = 0.0;
                        if (!vm_eval_operand_f64(vm, local_allocs, &in->as.unary.src, &d, in->span)) {
                            ok = false;
                            break;
                        }
                        d = -d;
                        if (sty->as.float_ty.bits == 32u) {
                            float f = (float)d;
                            uint32_t u = 0u;
                            memcpy(&u, &f, 4u);
                            ct_write_u32_le(vm_get_alloc(vm, did)->bytes, u);
                        } else {
                            uint64_t u = 0u;
                            memcpy(&u, &d, 8u);
                            ct_write_u64_le(vm_get_alloc(vm, did)->bytes, u);
                        }
                    } else {
                        uint64_t raw = 0u;
                        if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.unary.src, &raw, in->span)) {
                            ok = false;
                            break;
                        }
                        uint64_t bits = sty->as.int_ty.bits;
                        int64_t sv = ct_sign_extend(raw, bits);
                        int64_t smin = (bits == 64u) ? INT64_MIN : (-(int64_t)((1ULL << (bits - 1u)) - 1ULL) - 1);
                        if (sv == smin) {
                            vm_fail(vm, in->span, "comptime signed integer negation overflow");
                            ok = false;
                            break;
                        }
                        ct_write_int_le(vm_get_alloc(vm, did)->bytes, bits, (uint64_t)(-sv));
                    }
                } else if (in->as.unary.op == MIR_UNOP_BNOT) {
                    uint64_t raw = 0u;
                    if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.unary.src, &raw, in->span)) {
                        ok = false;
                        break;
                    }
                    ct_write_int_le(vm_get_alloc(vm, did)->bytes, sty->as.int_ty.bits, ~raw);
                }
                break;
            }
            case MIR_INST_BINARY:
                if (!vm_exec_binary(vm, fn, local_allocs, in)) ok = false;
                break;
            case MIR_INST_CAST:
                if (!vm_exec_cast(vm, fn, local_allocs, in)) ok = false;
                break;
            case MIR_INST_STRUCT_INIT: {
                const CevStructDecl *sd = in->as.struct_init.decl;
                uint32_t did = local_allocs[in->as.struct_init.dst];
                VmAlloc *da = vm_get_alloc(vm, did);
                if (da != NULL && da->bytes != NULL && da->size > 0u) {
                    memset(da->bytes, 0, (size_t)da->size);
                    da->reloc_count = 0u;
                }
                for (uint32_t fi = 0u; fi < in->as.struct_init.field_count; fi++) {
                    uint64_t foff = ct_struct_field_offset(sd, fi);
                    if (!vm_eval_operand_into(vm, local_allocs, &in->as.struct_init.fields[fi],
                                              did, foff, in->span)) {
                        ok = false;
                        break;
                    }
                }
                break;
            }
            case MIR_INST_ARRAY_INIT: {
                const SemaType *aty = fn->locals[in->as.array_init.dst].type;
                uint32_t did = local_allocs[in->as.array_init.dst];
                if (aty->kind == STY_SLICE) {
                    CevTypeLayout elo = ct_layout(aty->as.slice.elem);
                    uint64_t al = elo.align > 0u ? elo.align : 1u;
                    if (!vm_write_ptr(vm, did, 0u, (VmPtr){ 0u, al, false, NULL }, in->span)) {
                        ok = false;
                        break;
                    }
                    ct_write_u64_le(vm_get_alloc(vm, did)->bytes + 8u, 0u);
                    break;
                }
                CevTypeLayout elo = ct_layout(aty->as.array.elem);
                if (elo.size == 0u) break;
                for (uint32_t ei = 0u; ei < in->as.array_init.elem_count; ei++) {
                    if (!vm_eval_operand_into(vm, local_allocs, &in->as.array_init.elems[ei],
                                              did, elo.size * (uint64_t)ei, in->span)) {
                        ok = false;
                        break;
                    }
                }
                break;
            }
            case MIR_INST_TUPLE_INIT: {
                const SemaType *tty = fn->locals[in->as.array_init.dst].type;
                uint32_t did = local_allocs[in->as.array_init.dst];
                for (uint32_t ei = 0u; ei < in->as.array_init.elem_count; ei++) {
                    uint64_t eoff = ct_tuple_elem_offset(tty, ei);
                    if (!vm_eval_operand_into(vm, local_allocs, &in->as.array_init.elems[ei],
                                              did, eoff, in->span)) {
                        ok = false;
                        break;
                    }
                }
                break;
            }
            case MIR_INST_SLICE: {
                uint32_t did = local_allocs[in->as.slice.dst];
                VmPtr base_ptr = { 0u, 0u, false, NULL };
                uint64_t base_len = 0u;
                bool has_base_len = true;
                if (in->as.slice.base_kind == 0u) {
                    /* Array: base is pointer to first element. */
                    uint32_t bt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    if (bt == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.slice.base, bt, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    base_ptr = vm_read_ptr(vm, bt, 0u, in->span);
                    base_len = in->as.slice.arr_len;
                } else if (in->as.slice.base_kind == 1u) {
                    /* Slice / str */
                    uint32_t bt = vm_new_alloc(vm, VM_ALLOC_STACK, 16u, 8u, in->span);
                    if (bt == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.slice.base, bt, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    base_ptr = vm_read_ptr(vm, bt, 0u, in->span);
                    base_len = ct_read_u64_le(vm_get_alloc(vm, bt)->bytes + 8u);
                } else {
                    /* Pointer */
                    uint32_t bt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    if (bt == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.slice.base, bt, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    base_ptr = vm_read_ptr(vm, bt, 0u, in->span);
                    has_base_len = false;
                }
                uint64_t lo_i = 0u;
                if (in->as.slice.has_lo) {
                    uint64_t raw = 0u;
                    if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.slice.lo, &raw, in->span)) {
                        ok = false;
                        break;
                    }
                    if (in->as.slice.lo_type->as.int_ty.is_signed) {
                        int64_t sv = ct_sign_extend(raw, in->as.slice.lo_type->as.int_ty.bits);
                        if (sv < 0) {
                            vm_fail(vm, in->span, "comptime slice lower bound is negative");
                            ok = false;
                            break;
                        }
                        lo_i = (uint64_t)sv;
                    } else {
                        lo_i = raw;
                    }
                }
                uint64_t hi_i = base_len;
                if (in->as.slice.has_hi) {
                    uint64_t raw = 0u;
                    if (!vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.slice.hi, &raw, in->span)) {
                        ok = false;
                        break;
                    }
                    if (in->as.slice.hi_type->as.int_ty.is_signed) {
                        int64_t sv = ct_sign_extend(raw, in->as.slice.hi_type->as.int_ty.bits);
                        if (sv < 0) {
                            vm_fail(vm, in->span, "comptime slice upper bound is negative");
                            ok = false;
                            break;
                        }
                        hi_i = (uint64_t)sv;
                    } else {
                        hi_i = raw;
                    }
                }
                if (lo_i > hi_i || (has_base_len && hi_i > base_len)) {
                    vm_fail(vm, in->span, "comptime slice bounds out of range");
                    ok = false;
                    break;
                }
                uint64_t slen = hi_i - lo_i;
                CevTypeLayout elo = (in->as.slice.elem_type != NULL) ? ct_layout(in->as.slice.elem_type)
                                                                     : (CevTypeLayout){ 1u, 1u };
                VmPtr rp = (slen == 0u)
                               ? (VmPtr){ 0u, elo.align > 0u ? elo.align : 1u, false, NULL }
                               : (VmPtr){ base_ptr.alloc_id, base_ptr.offset + lo_i * elo.size, false, NULL };
                if (!vm_write_ptr(vm, did, 0u, rp, in->span)) {
                    ok = false;
                    break;
                }
                ct_write_u64_le(vm_get_alloc(vm, did)->bytes + 8u, slen);
                break;
            }
            case MIR_INST_ENUM_INIT: {
                const CevEnumDecl *ed = in->as.enum_init.decl;
                const CevEnumVariant *v = &ed->variants[in->as.enum_init.variant_idx];
                uint32_t did = local_allocs[in->as.enum_init.dst];
                uint64_t raw = ed->resolved_tag_type->as.int_ty.is_signed
                                   ? (uint64_t)v->tag_signed
                                   : v->tag_unsigned;
                ct_write_int_le(vm_get_alloc(vm, did)->bytes, ed->resolved_tag_type->as.int_ty.bits, raw);
                if (in->as.enum_init.has_payload) {
                    uint64_t poff = ct_enum_payload_offset(ed);
                    if (!vm_eval_operand_into(vm, local_allocs, &in->as.enum_init.payload,
                                              did, poff, in->span)) {
                        ok = false;
                    }
                }
                break;
            }
            case MIR_INST_ENUM_TAG: {
                const CevEnumDecl *ed = in->as.enum_tag.decl;
                CevTypeLayout elo = ct_layout(ed->resolved_type);
                uint32_t st = vm_new_alloc(vm, VM_ALLOC_STACK, elo.size, elo.align, in->span);
                if (st == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.enum_tag.src, st, 0u, in->span)) {
                    ok = false;
                    break;
                }
                uint64_t raw = ct_read_uint_le(vm_get_alloc(vm, st)->bytes, ed->resolved_tag_type->as.int_ty.bits);
                ct_write_int_le(vm_get_alloc(vm, local_allocs[in->as.enum_tag.dst])->bytes,
                                ed->resolved_tag_type->as.int_ty.bits, raw);
                break;
            }
            case MIR_INST_RESULT_CONV: {
                const SemaType *st = in->as.result_conv.src_type;
                const SemaType *dt = in->as.result_conv.dst_type;
                const CevEnumDecl *sed = st->as.enm.decl;
                const CevEnumDecl *ded = dt->as.enm.decl;
                CevTypeLayout slo = ct_layout(st);
                uint32_t src_a = vm_new_alloc(vm, VM_ALLOC_STACK, slo.size, slo.align, in->span);
                if (src_a == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.result_conv.src, src_a, 0u, in->span)) {
                    ok = false;
                    break;
                }
                uint64_t stag = ct_read_uint_le(vm_get_alloc(vm, src_a)->bytes,
                                                sed->resolved_tag_type->as.int_ty.bits);
                uint64_t dtag = stag;
                if (!sed->is_result && ded->is_result) {
                    /* E -> T ! E: locate matching variant index k => tag = 1 + k */
                    for (size_t k = 0u; k < sed->variant_count; k++) {
                        uint64_t vt = sed->resolved_tag_type->as.int_ty.is_signed
                                          ? ct_mask_bits((uint64_t)sed->variants[k].tag_signed, sed->resolved_tag_type->as.int_ty.bits)
                                          : sed->variants[k].tag_unsigned;
                        if (vt == stag) {
                            dtag = (uint64_t)(k + 1u);
                            break;
                        }
                    }
                } else if (sed->is_result && !ded->is_result) {
                    /* T ! E -> E: variant index = stag - 1 */
                    size_t k = (stag > 0u) ? (size_t)(stag - 1u) : 0u;
                    if (k < ded->variant_count) {
                        dtag = ded->resolved_tag_type->as.int_ty.is_signed
                                   ? (uint64_t)ded->variants[k].tag_signed
                                   : ded->variants[k].tag_unsigned;
                    }
                }
                uint32_t did = local_allocs[in->as.result_conv.dst];
                ct_write_int_le(vm_get_alloc(vm, did)->bytes, ded->resolved_tag_type->as.int_ty.bits, dtag);
                const CevEnumDecl *err_ed = !sed->is_result ? sed
                                                            : (!ded->is_result ? ded : sed->result_err_type->as.enm.decl);
                uint64_t csz = ct_enum_payload_max_size(err_ed);
                if (csz > 0u && sed->has_payload && ded->has_payload) {
                    if (!vm_copy_bytes(vm, did, ct_enum_payload_offset(ded),
                                       src_a, ct_enum_payload_offset(sed), csz, false, in->span)) {
                        ok = false;
                    }
                }
                break;
            }
            case MIR_INST_OPT_IS_NULL:
            case MIR_INST_OPT_UNWRAP: {
                const SemaType *ot = in->as.opt_op.opt_type;
                const SemaType *inner = ot->as.opt.inner;
                CevTypeLayout olo = ct_layout(ot);
                uint32_t src_a = vm_new_alloc(vm, VM_ALLOC_STACK, olo.size, olo.align, in->span);
                if (src_a == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.opt_op.src, src_a, 0u, in->span)) {
                    ok = false;
                    break;
                }
                bool is_null = false;
                if (inner->kind == STY_ENUM) {
                    const CevEnumDecl *ed = inner->as.enm.decl;
                    uint64_t bits = ed->resolved_tag_type->as.int_ty.bits;
                    uint64_t tag = ct_read_uint_le(vm_get_alloc(vm, src_a)->bytes, bits);
                    uint64_t null_sent = ct_mask_bits(~0ULL, bits);
                    is_null = (tag == null_sent);
                } else {
                    VmPtr p = vm_read_ptr(vm, src_a, 0u, in->span);
                    is_null = (!p.is_fn && p.alloc_id == 0u && p.offset == 0u);
                }
                if (in->kind == MIR_INST_OPT_IS_NULL) {
                    vm_get_alloc(vm, local_allocs[in->as.opt_op.dst])->bytes[0] = is_null ? 1u : 0u;
                } else {
                    if (is_null) {
                        vm_fail(vm, in->span, "comptime unwrap of null optional");
                        ok = false;
                        break;
                    }
                    if (!vm_copy_bytes(vm, local_allocs[in->as.opt_op.dst], 0u, src_a, 0u,
                                       ct_layout(inner).size, false, in->span)) {
                        ok = false;
                    }
                }
                break;
            }
            case MIR_INST_CALL_SYNC: {
                const CevFnDecl *callee = NULL;
                if (in->as.call_sync.is_direct && in->as.call_sync.callee.kind == MIR_OP_CONST_FN) {
                    callee = in->as.call_sync.callee.as.fn_decl;
                } else {
                    uint32_t ct = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    if (ct == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.call_sync.callee, ct, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    VmPtr cp = vm_read_ptr(vm, ct, 0u, in->span);
                    if (!cp.is_fn || cp.fn_decl == NULL) {
                        vm_fail(vm, in->span, "comptime call through null or invalid function pointer");
                        ok = false;
                        break;
                    }
                    callee = cp.fn_decl;
                }
                if (callee->is_extern) {
                    if (!vm->failed) {
                        vm->failed = true;
                        cev_diag_errorf(vm->diags, in->span,
                                        "cannot call extern function '%.*s' inside '@comptime(...)'",
                                        (int)callee->name.len, callee->name.ptr);
                    }
                    ok = false;
                    break;
                }
                if (!callee->is_sync && !callee->is_inline) {
                    if (!vm->failed) {
                        vm->failed = true;
                        cev_diag_errorf(vm->diags, in->span,
                                        "cannot call async function '%.*s' inside '@comptime(...)'",
                                        (int)callee->name.len, callee->name.ptr);
                    }
                    ok = false;
                    break;
                }
                uint32_t argc = in->as.call_sync.arg_count;
                uint32_t *cargs = NULL;
                if (argc > 0u) {
                    cargs = cev_arena_alloc(vm->arena, (size_t)argc * sizeof(uint32_t), sizeof(uint32_t));
                    if (cargs == NULL) {
                        vm->diags->oom = true;
                        vm->failed = true;
                        ok = false;
                        break;
                    }
                    for (uint32_t ai = 0u; ai < argc; ai++) {
                        CevTypeLayout alo = ct_layout(in->as.call_sync.args[ai].type);
                        cargs[ai] = vm_new_alloc(vm, VM_ALLOC_STACK, alo.size, alo.align, in->span);
                        if (vm->failed ||
                            !vm_eval_operand_into(vm, local_allocs, &in->as.call_sync.args[ai],
                                                  cargs[ai], 0u, in->span)) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok) break;
                }
                uint32_t dst_a = (in->as.call_sync.dst != MIR_LOCAL_NONE)
                                     ? local_allocs[in->as.call_sync.dst]
                                     : 0u;
                int stub_kind = 0;
                if (vm_is_mem_comptime_stub(vm->prog, callee, &stub_kind)) {
                    const SemaType *rty = (in->as.call_sync.dst != MIR_LOCAL_NONE)
                                              ? fn->locals[in->as.call_sync.dst].type
                                              : NULL;
                    if (!vm_handle_comptime_alloc_stub(vm, stub_kind, fn, cargs, rty, dst_a, in->span)) {
                        ok = false;
                    }
                    break;
                }
                /* Mark callee used_in_comptime so DCE won't emit spurious unused-fn warning. */
                ((CevFnDecl *)callee)->used_in_comptime = true;
                const MirFn *cmir = vm_get_fn_mir(vm, (CevFnDecl *)callee, in->span);
                if (cmir == NULL) {
                    ok = false;
                    break;
                }
                if (!vm_exec_fn(vm, cmir, cargs, argc, dst_a, in->span)) {
                    ok = false;
                }
                break;
            }
            case MIR_INST_BUILTIN: {
                switch (in->as.builtin.kind) {
                case MIR_BUILTIN_SIZEOF:
                case MIR_BUILTIN_ALIGNOF: {
                    CevTypeLayout qlo = ct_layout(in->as.builtin.target_type);
                    uint64_t val = (in->as.builtin.kind == MIR_BUILTIN_ALIGNOF) ? qlo.align : qlo.size;
                    ct_write_u64_le(vm_get_alloc(vm, local_allocs[in->as.builtin.dst])->bytes, val);
                    break;
                }
                case MIR_BUILTIN_MEMCPY:
                case MIR_BUILTIN_MEMMOVE: {
                    uint32_t dt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    uint32_t st = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    uint64_t n = 0u;
                    if (dt == 0u || st == 0u ||
                        !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[0], dt, 0u, in->span) ||
                        !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[1], st, 0u, in->span) ||
                        !vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.builtin.args[2], &n, in->span)) {
                        ok = false;
                        break;
                    }
                    VmPtr dp = vm_read_ptr(vm, dt, 0u, in->span);
                    VmPtr sp = vm_read_ptr(vm, st, 0u, in->span);
                    if (!vm_copy_bytes(vm, dp.alloc_id, dp.offset, sp.alloc_id, sp.offset, n,
                                       in->as.builtin.kind == MIR_BUILTIN_MEMCPY, in->span)) {
                        ok = false;
                    }
                    break;
                }
                case MIR_BUILTIN_MEMSET: {
                    uint32_t dt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    uint64_t val = 0u;
                    uint64_t n = 0u;
                    if (dt == 0u ||
                        !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[0], dt, 0u, in->span) ||
                        !vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.builtin.args[1], &val, in->span) ||
                        !vm_eval_operand_scalar_u64(vm, local_allocs, &in->as.builtin.args[2], &n, in->span)) {
                        ok = false;
                        break;
                    }
                    VmPtr dp = vm_read_ptr(vm, dt, 0u, in->span);
                    if (!vm_set_bytes(vm, dp.alloc_id, dp.offset, (uint8_t)(val & 0xFFu), n, in->span)) {
                        ok = false;
                    }
                    break;
                }
                case MIR_BUILTIN_REPLACE: {
                    uint32_t pt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    if (pt == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[0], pt, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    VmPtr p = vm_read_ptr(vm, pt, 0u, in->span);
                    CevTypeLayout dlo = ct_layout(fn->locals[in->as.builtin.dst].type);
                    if (!vm_copy_bytes(vm, local_allocs[in->as.builtin.dst], 0u, p.alloc_id, p.offset, dlo.size, false, in->span) ||
                        !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[1], p.alloc_id, p.offset, in->span)) {
                        ok = false;
                    }
                    break;
                }
                case MIR_BUILTIN_FORGET:
                    break;
                case MIR_BUILTIN_ATOMIC_LOAD: {
                    uint32_t pt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    if (pt == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[0], pt, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    VmPtr p = vm_read_ptr(vm, pt, 0u, in->span);
                    CevTypeLayout dlo = ct_layout(fn->locals[in->as.builtin.dst].type);
                    if (!vm_copy_bytes(vm, local_allocs[in->as.builtin.dst], 0u, p.alloc_id, p.offset, dlo.size, false, in->span)) {
                        ok = false;
                    }
                    break;
                }
                case MIR_BUILTIN_ATOMIC_STORE: {
                    uint32_t pt = vm_new_alloc(vm, VM_ALLOC_STACK, 8u, 8u, in->span);
                    if (pt == 0u || !vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[0], pt, 0u, in->span)) {
                        ok = false;
                        break;
                    }
                    VmPtr p = vm_read_ptr(vm, pt, 0u, in->span);
                    if (!vm_eval_operand_into(vm, local_allocs, &in->as.builtin.args[1], p.alloc_id, p.offset, in->span)) {
                        ok = false;
                    }
                    break;
                }
                default:
                    vm_fail(vm, in->span, "builtin is not allowed inside '@comptime(...)'");
                    ok = false;
                    break;
                }
                break;
            }
            case MIR_INST_SPAWN:
                vm_fail(vm, in->span, "cannot use 'spawn' inside '@comptime(...)'");
                ok = false;
                break;
            case MIR_INST_REENTRANT_REPLY:
                vm_fail(vm, in->span, "cannot use 'reply' inside '@comptime(...)'");
                ok = false;
                break;
            }
        }
        if (!ok || vm->failed) break;

        /* Execute block terminator. */
        const MirTerm *tm = &bb->term;
        switch (tm->kind) {
        case MIR_TERM_BR:
            cur_bb = tm->as.br.target;
            break;
        case MIR_TERM_COND_BR: {
            uint64_t cv = 0u;
            if (!vm_eval_operand_scalar_u64(vm, local_allocs, &tm->as.cond_br.cond, &cv, tm->span)) {
                ok = false;
                break;
            }
            cur_bb = (cv != 0u) ? tm->as.cond_br.true_bb : tm->as.cond_br.false_bb;
            break;
        }
        case MIR_TERM_SWITCH_INT: {
            uint64_t dv = 0u;
            if (!vm_eval_operand_scalar_u64(vm, local_allocs, &tm->as.switch_int.discr, &dv, tm->span)) {
                ok = false;
                break;
            }
            const SemaType *dty = tm->as.switch_int.discr.type;
            uint64_t bits = (dty->kind == STY_INT) ? dty->as.int_ty.bits
                                                   : ((dty->kind == STY_ENUM) ? dty->as.enm.decl->resolved_tag_type->as.int_ty.bits : 64u);
            bool is_s = (dty->kind == STY_INT) ? dty->as.int_ty.is_signed
                                               : ((dty->kind == STY_ENUM) ? dty->as.enm.decl->resolved_tag_type->as.int_ty.is_signed : false);
            int64_t ds = ct_sign_extend(dv, bits);
            uint64_t dm = ct_mask_bits(dv, bits);
            MirBlockId target = tm->as.switch_int.default_bb;
            for (uint32_t ci = 0u; ci < tm->as.switch_int.case_count; ci++) {
                const MirSwitchCase *sc = &tm->as.switch_int.cases[ci];
                if (is_s ? (ds == sc->s_val) : (dm == sc->u_val)) {
                    target = sc->target_bb;
                    break;
                }
            }
            cur_bb = target;
            break;
        }
        case MIR_TERM_RETURN: {
            if (tm->as.ret.has_val && ret_alloc != 0u) {
                if (!vm_eval_operand_into(vm, local_allocs, &tm->as.ret.val, ret_alloc, 0u, tm->span)) {
                    ok = false;
                }
            }
            goto done_fn;
        }
        case MIR_TERM_TRAP:
            if (!vm->failed) {
                vm->failed = true;
                cev_diag_errorf(vm->diags, tm->span,
                                "comptime evaluation trapped (%s)",
                                tm->as.trap.trap_sym != NULL ? tm->as.trap.trap_sym : "trap");
            }
            ok = false;
            break;
        default:
            vm_fail(vm, tm->span, "async suspension or non-sync control flow is not allowed inside '@comptime(...)'");
            ok = false;
            break;
        }
    }

done_fn:
    /* Mark this call frame's stack allocations freed so escaping pointers are caught immediately! */
    for (uint32_t i = 0u; i < fn->local_count; i++) {
        VmAlloc *la = vm_get_alloc(vm, local_allocs[i]);
        if (la != NULL) la->freed = true;
    }
    vm->depth--;
    return ok && !vm->failed;
}

/* =========================================================================
 * Result Materializer (ComptimeVm -> CevComptimeVal)
 * ========================================================================= */

typedef struct {
    ComptimeVm *vm;
    CevSpan span;
    uint32_t *alloc_to_blob; /* indexed by vm alloc_id; UINT32_MAX = not yet serialized */
    CevComptimeBlob *blobs;
    size_t blob_count;
    size_t blob_cap;
} CtSerializer;

static bool ct_ser_validate_type(CtSerializer *ser,
                                 uint32_t alloc_id,
                                 uint64_t off,
                                 const SemaType *ty) {
    if (ty == NULL || cev_type_is_zst(ty)) return true;
    switch (ty->kind) {
    case STY_VOID:
    case STY_BOOL:
    case STY_INT:
    case STY_FLOAT:
        return true;
    case STY_ANYOPAQUE:
        vm_fail(ser->vm, ser->span, "comptime result cannot materialize opaque type 'anyopaque'");
        return false;
    case STY_FN:
    case STY_REENTRANT:
        vm_fail(ser->vm, ser->span,
                "comptime result cannot materialize function pointer or reentrant handle");
        return false;
    case STY_STR: {
        VmPtr p = vm_read_ptr(ser->vm, alloc_id, off, ser->span);
        uint64_t len = ct_read_u64_le(vm_get_alloc(ser->vm, alloc_id)->bytes + off + 8u);
        if (len > 0u) {
            if (!vm_check_range(ser->vm, p.alloc_id, p.offset, len, ser->span)) return false;
            VmAlloc *ba = vm_get_alloc(ser->vm, p.alloc_id);
            if (ba->kind == VM_ALLOC_STACK) {
                vm_fail(ser->vm, ser->span, "comptime result 'str' points to freed stack memory");
                return false;
            }
        }
        return true;
    }
    case STY_SLICE: {
        VmPtr p = vm_read_ptr(ser->vm, alloc_id, off, ser->span);
        uint64_t len = ct_read_u64_le(vm_get_alloc(ser->vm, alloc_id)->bytes + off + 8u);
        if (len == 0u) return true;
        if (!ty->as.slice.elem->is_const) {
            vm_fail(ser->vm, ser->span,
                    "comptime result cannot expose mutable slice '[] T' to read-only comptime memory; return '[] const T', 'str', or a value type");
            return false;
        }
        CevTypeLayout elo = ct_layout(ty->as.slice.elem);
        if (elo.size == 0u) {
            uint64_t al = elo.align > 0u ? elo.align : 1u;
            (void)vm_write_ptr(ser->vm, alloc_id, off, (VmPtr){ 0u, al, false, NULL }, ser->span);
            return true;
        }
        if (!vm_check_range(ser->vm, p.alloc_id, p.offset, len * elo.size, ser->span)) return false;
        VmAlloc *ba = vm_get_alloc(ser->vm, p.alloc_id);
        if (ba->kind == VM_ALLOC_STACK) {
            vm_fail(ser->vm, ser->span, "comptime result slice points to freed stack memory");
            return false;
        }
        for (uint64_t i = 0u; i < len; i++) {
            if (!ct_ser_validate_type(ser, p.alloc_id, p.offset + i * elo.size, ty->as.slice.elem)) {
                return false;
            }
        }
        return true;
    }
    case STY_PTR: {
        VmPtr p = vm_read_ptr(ser->vm, alloc_id, off, ser->span);
        if (!ty->as.ptr.inner->is_const) {
            vm_fail(ser->vm, ser->span,
                    "comptime result cannot expose mutable pointer '.* T' to read-only comptime memory; return '.* const T' or a value type");
            return false;
        }
        if (cev_type_is_zst(ty->as.ptr.inner)) {
            CevTypeLayout ilo = ct_layout(ty->as.ptr.inner);
            uint64_t al = ilo.align > 0u ? ilo.align : 1u;
            (void)vm_write_ptr(ser->vm, alloc_id, off, (VmPtr){ 0u, al, false, NULL }, ser->span);
            return true;
        }
        if (p.alloc_id == 0u) {
            vm_fail(ser->vm, ser->span, "comptime result contains invalid or raw integer pointer");
            return false;
        }
        VmAlloc *ba = vm_get_alloc(ser->vm, p.alloc_id);
        if (ba == NULL || ba->freed || ba->kind == VM_ALLOC_STACK) {
            vm_fail(ser->vm, ser->span, "comptime result pointer points to freed or stack memory");
            return false;
        }
        if (ba->kind == VM_ALLOC_TYPE_NODE) return true;
        return ct_ser_validate_type(ser, p.alloc_id, p.offset, ty->as.ptr.inner);
    }
    case STY_OPT: {
        const SemaType *in = ty->as.opt.inner;
        if (in->kind == STY_FN || in->kind == STY_REENTRANT) {
            vm_fail(ser->vm, ser->span,
                    "comptime result cannot materialize optional function pointer or reentrant handle");
            return false;
        }
        if (in->kind == STY_PTR) {
            VmPtr p = vm_read_ptr(ser->vm, alloc_id, off, ser->span);
            if (!p.is_fn && p.alloc_id == 0u && p.offset == 0u) return true;
            return ct_ser_validate_type(ser, alloc_id, off, in);
        }
        if (in->kind == STY_ENUM) {
            const CevEnumDecl *ed = in->as.enm.decl;
            uint64_t bits = ed->resolved_tag_type->as.int_ty.bits;
            uint64_t tag = ct_read_uint_le(vm_get_alloc(ser->vm, alloc_id)->bytes + off, bits);
            if (tag == ct_mask_bits(~0ULL, bits)) return true;
            return ct_ser_validate_type(ser, alloc_id, off, in);
        }
        return true;
    }
    case STY_ARRAY: {
        CevTypeLayout elo = ct_layout(ty->as.array.elem);
        for (uint64_t i = 0u; i < ty->as.array.len; i++) {
            if (!ct_ser_validate_type(ser, alloc_id, off + i * elo.size, ty->as.array.elem)) return false;
        }
        return true;
    }
    case STY_STRUCT: {
        const CevStructDecl *sd = ty->as.strct.decl;
        for (size_t i = 0u; i < sd->field_count; i++) {
            uint64_t foff = ct_struct_field_offset(sd, (uint32_t)i);
            if (!ct_ser_validate_type(ser, alloc_id, off + foff, sd->fields[i].resolved_type)) return false;
        }
        return true;
    }
    case STY_TUPLE: {
        for (size_t i = 0u; i < ty->as.tuple.elem_count; i++) {
            uint64_t eoff = ct_tuple_elem_offset(ty, (uint32_t)i);
            if (!ct_ser_validate_type(ser, alloc_id, off + eoff, ty->as.tuple.elems[i])) return false;
        }
        return true;
    }
    case STY_ENUM: {
        const CevEnumDecl *ed = ty->as.enm.decl;
        if (!ed->has_payload) return true;
        uint64_t bits = ed->resolved_tag_type->as.int_ty.bits;
        uint64_t tag = ct_read_uint_le(vm_get_alloc(ser->vm, alloc_id)->bytes + off, bits);
        for (size_t k = 0u; k < ed->variant_count; k++) {
            uint64_t vt = ed->resolved_tag_type->as.int_ty.is_signed
                              ? ct_mask_bits((uint64_t)ed->variants[k].tag_signed, bits)
                              : ed->variants[k].tag_unsigned;
            if (vt == tag && ed->variants[k].resolved_payload != NULL) {
                return ct_ser_validate_type(ser, alloc_id, off + ct_enum_payload_offset(ed),
                                            ed->variants[k].resolved_payload);
            }
        }
        return true;
    }
    default:
        return true;
    }
}

static uint32_t ct_ser_export_alloc(CtSerializer *ser, uint32_t alloc_id);

static bool ct_ser_fill_blob(CtSerializer *ser,
                             const VmAlloc *a,
                             CevComptimeBlob *out_blob) {
    BlobBuilder bb;
    if (!bb_init(&bb, ser->vm->arena, ser->vm->diags, a->size, a->align)) return false;
    if (a->size > 0u && a->bytes != NULL) {
        memcpy(bb.bytes, a->bytes, (size_t)a->size);
    }
    for (size_t i = 0u; i < a->reloc_count; i++) {
        const VmReloc *vr = &a->relocs[i];
        if (vr->is_fn) {
            vm_fail(ser->vm, ser->span, "comptime result cannot contain function pointer relocation");
            return false;
        }
        const VmAlloc *ta = vm_get_alloc(ser->vm, vr->target_alloc);
        if (ta == NULL || ta->freed || ta->kind == VM_ALLOC_STACK) {
            vm_fail(ser->vm, ser->span, "comptime result contains dangling pointer relocation");
            return false;
        }
        CevComptimeReloc cr;
        memset(&cr, 0, sizeof(cr));
        cr.offset = vr->offset;
        cr.addend = vr->target_offset;
        if (ta->kind == VM_ALLOC_TYPE_NODE) {
            cr.kind = CT_RELOC_TYPE_NODE;
            cr.type_target = ta->type_target;
        } else if (ta->kind == VM_ALLOC_GLOBAL) {
            cr.kind = CT_RELOC_GLOBAL;
            cr.global_target = ta->global_target;
        } else if (ta->kind == VM_ALLOC_CSTR) {
            cr.kind = CT_RELOC_CSTR;
            cr.str_bytes = ta->cstr_bytes;
            cr.str_len = ta->cstr_len;
        } else {
            uint32_t bidx = ct_ser_export_alloc(ser, vr->target_alloc);
            if (bidx == UINT32_MAX) return false;
            cr.kind = CT_RELOC_BLOB;
            cr.blob_idx = bidx;
        }
        if (!bb_add_reloc(&bb, cr)) return false;
    }
    out_blob->bytes = bb.bytes;
    out_blob->size = bb.size;
    out_blob->align = bb.align;
    out_blob->relocs = bb.relocs;
    out_blob->reloc_count = bb.reloc_count;
    return true;
}

static uint32_t ct_ser_export_alloc(CtSerializer *ser, uint32_t alloc_id) {
    if (ser->alloc_to_blob[alloc_id] != UINT32_MAX) {
        return ser->alloc_to_blob[alloc_id];
    }
    if (ser->blob_count == ser->blob_cap) {
        size_t nc = ser->blob_cap == 0u ? 8u : ser->blob_cap * 2u;
        CevComptimeBlob *nb = cev_arena_alloc(ser->vm->arena, nc * sizeof(CevComptimeBlob), sizeof(void *));
        if (nb == NULL) {
            ser->vm->diags->oom = true;
            ser->vm->failed = true;
            return UINT32_MAX;
        }
        if (ser->blob_count > 0u) {
            memcpy(nb, ser->blobs, ser->blob_count * sizeof(CevComptimeBlob));
        }
        ser->blobs = nb;
        ser->blob_cap = nc;
    }
    uint32_t idx = (uint32_t)ser->blob_count++;
    ser->alloc_to_blob[alloc_id] = idx;
    CevComptimeBlob tmp;
    memset(&tmp, 0, sizeof(tmp));
    if (!ct_ser_fill_blob(ser, vm_get_alloc(ser->vm, alloc_id), &tmp)) {
        return UINT32_MAX;
    }
    ser->blobs[idx] = tmp;
    return idx;
}

static bool eval_single_comptime_expr(ComptimeVm *vm,
                                      CevExpr *comptime_expr,
                                      const CevFnDecl *enclosing_fn) {
    if (comptime_expr->comptime_val != NULL) return true;
    vm->steps = 0u;
    vm->mem_bytes = 0u;
    vm->depth = 0u;
    vm->failed = false;

    MirFn expr_mir;
    if (!cev_mir_lower_expr_as_fn(comptime_expr->as.builtin.args[0],
                                  enclosing_fn,
                                  vm->arena,
                                  vm->diags,
                                  &expr_mir)) {
        return false;
    }
    CevTypeLayout rlo = ct_layout(comptime_expr->sema_type);
    uint32_t ret_id = vm_new_alloc(vm, VM_ALLOC_HEAP, rlo.size, rlo.align, comptime_expr->span);
    if (vm->failed) return false;
    if (!vm_exec_fn(vm, &expr_mir, NULL, 0u, ret_id, comptime_expr->span)) {
        return false;
    }

    CtSerializer ser;
    memset(&ser, 0, sizeof(ser));
    ser.vm = vm;
    ser.span = comptime_expr->span;
    ser.alloc_to_blob = cev_arena_alloc(vm->arena, (size_t)vm->alloc_count * sizeof(uint32_t), sizeof(uint32_t));
    if (ser.alloc_to_blob == NULL) {
        vm->diags->oom = true;
        return false;
    }
    for (uint32_t i = 0u; i < vm->alloc_count; i++) {
        ser.alloc_to_blob[i] = UINT32_MAX;
    }

    if (!ct_ser_validate_type(&ser, ret_id, 0u, comptime_expr->sema_type)) {
        return false;
    }

    CevComptimeVal *val = cev_arena_alloc(vm->arena, sizeof(CevComptimeVal), sizeof(void *));
    if (val == NULL) {
        vm->diags->oom = true;
        return false;
    }
    memset(val, 0, sizeof(*val));
    val->type = comptime_expr->sema_type;
    if (!ct_ser_fill_blob(&ser, vm_get_alloc(vm, ret_id), &val->root)) {
        return false;
    }
    val->blobs = ser.blobs;
    val->blob_count = ser.blob_count;
    comptime_expr->comptime_val = val;
    return true;
}

typedef struct {
    ComptimeVm *vm;
    const CevFnDecl *enclosing_fn;
} CtWalkUser;

static CevAstWalkAction ct_walk_expr_pre(const CevAstWalkCtx *wctx, CevExpr *e, void *user) {
    (void)wctx;
    CtWalkUser *u = (CtWalkUser *)user;
    if (u->vm->diags->oom) return CEV_WALK_STOP;
    if ((e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@comptime")) ||
        (e->kind == EXPR_CALL && e->comptime_val != NULL)) {
        (void)eval_single_comptime_expr(u->vm, e, u->enclosing_fn);
        return CEV_WALK_SKIP_CHILDREN;
    }
    return CEV_WALK_CONTINUE;
}

bool cev_comptime_eval_program(CevProgram *prog,
                               CevArena *arena,
                               CevDiagList *diags) {
    if (prog == NULL || arena == NULL || diags == NULL) return false;

    ComptimeVm vm;
    memset(&vm, 0, sizeof(vm));
    vm.prog = prog;
    vm.arena = arena;
    vm.diags = diags;

    CevAstWalkCtx wctx;
    cev_ast_walk_ctx_init(&wctx, &arena->allocator);
    CevAstWalkCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.on_expr_pre = ct_walk_expr_pre;

    CtWalkUser u;
    u.vm = &vm;
    u.enclosing_fn = NULL;

    for (size_t i = 0u; i < prog->global_count && !diags->oom; i++) {
        if (prog->globals[i]->init != NULL) {
            wctx.stopped = false;
            if (!cev_ast_walk_expr(&wctx, prog->globals[i]->init, &cb, &u)) {
                diags->oom = true;
                break;
            }
        }
    }

    for (size_t i = 0u; i < prog->fn_count && !diags->oom; i++) {
        if (prog->fns[i]->body != NULL && !prog->fns[i]->is_comptime && !prog->fns[i]->is_poly_template) {
            u.enclosing_fn = prog->fns[i];
            wctx.stopped = false;
            if (!cev_ast_walk_expr(&wctx, prog->fns[i]->body, &cb, &u)) {
                diags->oom = true;
                break;
            }
        }
    }

    cev_ast_walk_ctx_free(&wctx);
    return diags->error_count == 0u && !diags->oom;
}
