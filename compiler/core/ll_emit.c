#include "ll_emit.h"
#include "num_lit.h"
#include "type_layout.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char *ll_arena_strdup(CevArena *arena, CevDiagList *diags, const char *s) {
    size_t len = strlen(s);
    char *copy = cev_arena_alloc(arena, len + 1u, 1u);
    if (copy == NULL) {
        diags->oom = true;
        return "";
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

CevStr cev_ll_struct_sym(const CevStructDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

CevStr cev_ll_enum_sym(const CevEnumDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

CevStr cev_ll_global_sym(const CevGlobalDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

CevStr cev_ll_fn_sym(const CevFnDecl *d) {
    return d->link_name.len > 0u ? d->link_name : d->name;
}

void cev_ll_emit_value_type_to(CevBuf *out, const SemaType *t) {
    if (t == NULL || t->kind == STY_VOID) {
        cev_buf_puts(out, "{}");
        return;
    }
    cev_ll_emit_type_to(out, t);
}

void cev_ll_emit_type_to(CevBuf *out, const SemaType *t) {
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
    case STY_REENTRANT:
    case STY_NULL:
    case STY_UNTYPED_DOT_VARIANT:
        cev_buf_puts(out, "ptr");
        break;
    case STY_ARRAY:
        cev_buf_printf(out, "[%llu x ", (unsigned long long)t->as.array.len);
        cev_ll_emit_value_type_to(out, t->as.array.elem);
        cev_buf_putc(out, ']');
        break;
    case STY_STRUCT: {
        CevStr sn = cev_ll_struct_sym(t->as.strct.decl);
        cev_buf_puts(out, "%cev_s_");
        cev_buf_put_str(out, sn);
        break;
    }
    case STY_ENUM:
        if (!t->as.enm.decl->has_payload) {
            cev_ll_emit_type_to(out, t->as.enm.decl->resolved_tag_type);
        } else {
            CevStr en = cev_ll_enum_sym(t->as.enm.decl);
            cev_buf_puts(out, "%cev_e_");
            cev_buf_put_str(out, en);
        }
        break;
    case STY_OPT:
        cev_ll_emit_type_to(out, t->as.opt.inner);
        break;
    case STY_TUPLE:
        if (cev_type_is_zst(t)) {
            cev_buf_puts(out, "{}");
        } else if (!cev_type_has_custom_layout(t)) {
            cev_buf_puts(out, "{ ");
            for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
                if (i > 0u) cev_buf_puts(out, ", ");
                cev_ll_emit_value_type_to(out, t->as.tuple.elems[i]);
            }
            cev_buf_puts(out, " }");
        } else {
            CevTypeLayout tlo = { 0u, 1u };
            (void)cev_type_layout(t, NULL, &tlo);
            cev_buf_puts(out, "<{ ");
            uint64_t pos = 0u;
            bool first = true;
            for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
                const SemaType *et = t->as.tuple.elems[i];
                if (et == NULL || cev_type_is_zst(et)) {
                    if (!first) cev_buf_puts(out, ", ");
                    cev_buf_puts(out, "{}");
                    first = false;
                    continue;
                }
                CevTypeLayout elo = { 0u, 1u };
                (void)cev_type_layout(et, NULL, &elo);
                uint64_t off = cev_tuple_elem_offset(t, i);
                if (off > pos) {
                    if (!first) cev_buf_puts(out, ", ");
                    cev_buf_printf(out, "[%llu x i8]", (unsigned long long)(off - pos));
                    first = false;
                    pos = off;
                }
                if (!first) cev_buf_puts(out, ", ");
                cev_ll_emit_value_type_to(out, et);
                first = false;
                pos += elo.size;
            }
            if (tlo.size > pos) {
                if (!first) cev_buf_puts(out, ", ");
                cev_buf_printf(out, "[%llu x i8]", (unsigned long long)(tlo.size - pos));
            }
            cev_buf_puts(out, " }>");
        }
        break;
    default:
        cev_buf_puts(out, "i64");
        break;
    }
}

const char *cev_ll_format_int_imm(CevArena *arena,
                                  CevDiagList *diags,
                                  const SemaType *ty,
                                  int64_t vs,
                                  uint64_t vu) {
    char buf[48];
    if (ty != NULL && ty->kind == STY_INT && ty->as.int_ty.is_signed) {
        snprintf(buf, sizeof(buf), "%lld", (long long)vs);
    } else {
        snprintf(buf, sizeof(buf), "%llu", (unsigned long long)vu);
    }
    return ll_arena_strdup(arena, diags, buf);
}

const char *cev_ll_format_enum_tag_imm(CevArena *arena,
                                       CevDiagList *diags,
                                       const CevEnumDecl *ed,
                                       size_t vidx) {
    const CevEnumVariant *v = &ed->variants[vidx];
    return cev_ll_format_int_imm(arena, diags, ed->resolved_tag_type, v->tag_signed, v->tag_unsigned);
}

const char *cev_ll_format_double_hex(CevArena *arena,
                                     CevDiagList *diags,
                                     double dv,
                                     bool is_f32) {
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
    return ll_arena_strdup(arena, diags, buf);
}

const char *cev_ll_emit_float_hex(CevArena *arena,
                                  CevDiagList *diags,
                                  CevStr text,
                                  bool is_neg,
                                  bool is_f32) {
    double dv = 0.0;
    CevFloatParseStatus st = cev_parse_float_literal(
        text,
        is_neg,
        is_f32 ? 32u : 64u,
        &arena->allocator,
        &dv);
    if (st == CEV_FLOAT_OOM) {
        diags->oom = true;
        return "0x0000000000000000";
    }
    if (st != CEV_FLOAT_OK && st != CEV_FLOAT_UNDERFLOW) {
        fprintf(stderr, "cevc internal error: unvalidated float literal reached codegen\n");
        abort();
    }
    return cev_ll_format_double_hex(arena, diags, dv, is_f32);
}

const char *cev_ll_intern_cstr(CevArena *arena,
                               CevDiagList *diags,
                               CevBuf *globals_buf,
                               size_t *str_id_io,
                               const uint8_t *bytes,
                               size_t len) {
    char name[32];
    snprintf(name, sizeof(name), "@.str.%zu", (*str_id_io)++);
    cev_buf_printf(globals_buf,
                   "%s = private unnamed_addr constant [%zu x i8] c\"",
                   name, len + 1u);
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = bytes[i];
        if (b >= 0x20u && b <= 0x7Eu && b != '"' && b != '\\') {
            cev_buf_putc(globals_buf, (char)b);
        } else {
            cev_buf_printf(globals_buf, "\\%02X", (unsigned)b);
        }
    }
    cev_buf_puts(globals_buf, "\\00\", align 1\n");
    return ll_arena_strdup(arena, diags, name);
}

/* --- Control flow --- */

void cev_ll_label(CevBuf *out, const char *lbl) {
    cev_buf_printf(out, "%s:\n", lbl);
}

void cev_ll_br(CevBuf *out, const char *lbl) {
    cev_buf_printf(out, "  br label %%%s\n", lbl);
}

void cev_ll_cond_br(CevBuf *out, const char *cond_i1, const char *t_lbl, const char *f_lbl) {
    cev_buf_printf(out, "  br i1 %s, label %%%s, label %%%s\n", cond_i1, t_lbl, f_lbl);
}

void cev_ll_ret_void(CevBuf *out) {
    cev_buf_puts(out, "  ret void\n");
}

void cev_ll_ret(CevBuf *out, const char *ll_ty, const char *val) {
    cev_buf_printf(out, "  ret %s %s\n", ll_ty, val);
}

void cev_ll_unreachable(CevBuf *out) {
    cev_buf_puts(out, "  unreachable\n");
}

void cev_ll_switch_begin(CevBuf *out, const char *ll_ty, const char *val, const char *def_lbl) {
    cev_buf_printf(out, "  switch %s %s, label %%%s [\n", ll_ty, val, def_lbl);
}

void cev_ll_switch_case(CevBuf *out, const char *ll_ty, const char *imm, const char *lbl) {
    cev_buf_printf(out, "    %s %s, label %%%s\n", ll_ty, imm, lbl);
}

void cev_ll_switch_end(CevBuf *out) {
    cev_buf_puts(out, "  ]\n");
}

/* --- Memory, stack slots & GEP --- */

void cev_ll_alloca_slot(CevBuf *out, size_t slot, const char *ll_ty, uint64_t align) {
    cev_buf_printf(out, "  %%slot_%zu = alloca %s, align %llu\n",
                   slot, ll_ty, (unsigned long long)align);
}

void cev_ll_alloca(CevBuf *out, const char *name, const char *ll_ty, uint64_t align) {
    cev_buf_printf(out, "  %s = alloca %s, align %llu\n",
                   name, ll_ty, (unsigned long long)align);
}

void cev_ll_load(CevBuf *out, const char *dst, const char *ll_ty, const char *ptr, uint64_t align) {
    cev_buf_printf(out, "  %s = load %s, ptr %s, align %llu\n",
                   dst, ll_ty, ptr, (unsigned long long)align);
}

void cev_ll_store(CevBuf *out, const char *ll_ty, const char *val, const char *ptr, uint64_t align) {
    cev_buf_printf(out, "  store %s %s, ptr %s, align %llu\n",
                   ll_ty, val, ptr, (unsigned long long)align);
}

void cev_ll_gep_struct(CevBuf *out, const char *dst, const char *struct_ty, const char *ptr, size_t field_idx) {
    cev_buf_printf(out, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu\n",
                   dst, struct_ty, ptr, field_idx);
}

void cev_ll_gep_named(CevBuf *out, const char *dst, const char *prefix, CevStr sym, const char *ptr, size_t field_idx) {
    cev_buf_printf(out, "  %s = getelementptr inbounds %s%.*s, ptr %s, i32 0, i32 %zu\n",
                   dst, prefix, (int)sym.len, sym.ptr, ptr, field_idx);
}

void cev_ll_gep_struct2(CevBuf *out, const char *dst, const char *struct_ty, const char *ptr, size_t idx1, size_t idx2) {
    cev_buf_printf(out, "  %s = getelementptr inbounds %s, ptr %s, i32 0, i32 %zu, i32 %zu\n",
                   dst, struct_ty, ptr, idx1, idx2);
}

void cev_ll_gep_struct_dyn(CevBuf *out, const char *dst, const char *agg_ty, const char *ptr, const char *idx_ty, const char *idx) {
    cev_buf_printf(out, "  %s = getelementptr inbounds %s, ptr %s, i32 0, %s %s\n",
                   dst, agg_ty, ptr, idx_ty, idx);
}

void cev_ll_gep_elem(CevBuf *out, const char *dst, const char *elem_ty, const char *ptr, const char *idx_ty, const char *idx) {
    cev_buf_printf(out, "  %s = getelementptr inbounds %s, ptr %s, %s %s\n",
                   dst, elem_ty, ptr, idx_ty, idx);
}

void cev_ll_gep_byte(CevBuf *out, const char *dst, const char *ptr, uint64_t offset) {
    cev_buf_printf(out, "  %s = getelementptr inbounds i8, ptr %s, i64 %llu\n",
                   dst, ptr, (unsigned long long)offset);
}

void cev_ll_memcpy(CevBuf *out, const char *dst, const char *src, uint64_t bytes, uint64_t align) {
    if (bytes == 0u) return;
    cev_buf_printf(out,
                   "  call void @llvm.memcpy.p0.p0.i64(ptr align %llu %s, ptr align %llu %s, i64 %llu, i1 false)\n",
                   (unsigned long long)align, dst,
                   (unsigned long long)align, src,
                   (unsigned long long)bytes);
}

void cev_ll_memset(CevBuf *out, const char *dst, uint8_t byte_val, uint64_t bytes, uint64_t align) {
    if (bytes == 0u) return;
    cev_buf_printf(out,
                   "  call void @llvm.memset.p0.i64(ptr align %llu %s, i8 %u, i64 %llu, i1 false)\n",
                   (unsigned long long)align, dst,
                   (unsigned)byte_val,
                   (unsigned long long)bytes);
}

/* --- Arithmetic, comparisons, casts, aggregates & select --- */

void cev_ll_binop(CevBuf *out, const char *dst, const char *op, const char *ll_ty, const char *lhs, const char *rhs) {
    cev_buf_printf(out, "  %s = %s %s %s, %s\n", dst, op, ll_ty, lhs, rhs);
}

void cev_ll_fneg(CevBuf *out, const char *dst, const char *ll_ty, const char *val) {
    cev_buf_printf(out, "  %s = fneg %s %s\n", dst, ll_ty, val);
}

void cev_ll_icmp(CevBuf *out, const char *dst, const char *pred, const char *ll_ty, const char *lhs, const char *rhs) {
    cev_buf_printf(out, "  %s = icmp %s %s %s, %s\n", dst, pred, ll_ty, lhs, rhs);
}

void cev_ll_fcmp(CevBuf *out, const char *dst, const char *pred, const char *ll_ty, const char *lhs, const char *rhs) {
    cev_buf_printf(out, "  %s = fcmp %s %s %s, %s\n", dst, pred, ll_ty, lhs, rhs);
}

void cev_ll_cast(CevBuf *out, const char *dst, const char *op, const char *src_ty, const char *val, const char *dst_ty) {
    cev_buf_printf(out, "  %s = %s %s %s to %s\n", dst, op, src_ty, val, dst_ty);
}

void cev_ll_extractvalue(CevBuf *out, const char *dst, const char *agg_ty, const char *agg, unsigned idx) {
    cev_buf_printf(out, "  %s = extractvalue %s %s, %u\n", dst, agg_ty, agg, idx);
}

void cev_ll_insertvalue(CevBuf *out, const char *dst, const char *agg_ty, const char *agg, const char *elem_ty, const char *val, unsigned idx) {
    cev_buf_printf(out, "  %s = insertvalue %s %s, %s %s, %u\n", dst, agg_ty, agg, elem_ty, val, idx);
}

void cev_ll_select(CevBuf *out, const char *dst, const char *cond_i1, const char *ll_ty, const char *tval, const char *fval) {
    cev_buf_printf(out, "  %s = select i1 %s, %s %s, %s %s\n", dst, cond_i1, ll_ty, tval, ll_ty, fval);
}

/* --- Calls & musttail step hops --- */

void cev_ll_call_void(CevBuf *out, const char *cc, const char *callee, const char *args) {
    cev_buf_printf(out, "  call %svoid %s(%s)\n", cc != NULL ? cc : "", callee, args != NULL ? args : "");
}

void cev_ll_call(CevBuf *out, const char *dst, const char *cc, const char *ret_ty, const char *callee, const char *args) {
    cev_buf_printf(out, "  %s = call %s%s %s(%s)\n",
                   dst, cc != NULL ? cc : "", ret_ty, callee, args != NULL ? args : "");
}

void cev_ll_musttail_step(CevBuf *out, const char *callee, const char *frame_arg) {
    cev_buf_printf(out, "  musttail call preserve_nonecc void %s(ptr %%w, ptr %s)\n  ret void\n",
                   callee, frame_arg);
}

/* --- Atomics --- */

void cev_ll_load_atomic(CevBuf *out, const char *dst, const char *ll_ty, const char *ptr, const char *order, uint64_t align) {
    cev_buf_printf(out, "  %s = load atomic %s, ptr %s %s, align %" PRIu64 "\n",
                   dst, ll_ty, ptr, order, align);
}

void cev_ll_store_atomic(CevBuf *out, const char *ll_ty, const char *val, const char *ptr, const char *order, uint64_t align) {
    cev_buf_printf(out, "  store atomic %s %s, ptr %s %s, align %" PRIu64 "\n",
                   ll_ty, val, ptr, order, align);
}

void cev_ll_atomicrmw(CevBuf *out, const char *dst, const char *op, const char *ptr, const char *ll_ty, const char *val, const char *order, uint64_t align) {
    cev_buf_printf(out, "  %s = atomicrmw %s ptr %s, %s %s %s, align %" PRIu64 "\n",
                   dst, op, ptr, ll_ty, val, order, align);
}

void cev_ll_cmpxchg(CevBuf *out, const char *dst, const char *ptr, const char *ll_ty, const char *expected, const char *desired, const char *succ_order, const char *fail_order, uint64_t align) {
    cev_buf_printf(out, "  %s = cmpxchg ptr %s, %s %s, %s %s %s %s, align %" PRIu64 "\n",
                   dst, ptr, ll_ty, expected, ll_ty, desired, succ_order, fail_order, align);
}
