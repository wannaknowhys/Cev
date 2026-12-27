#ifndef CEV_LL_EMIT_H
#define CEV_LL_EMIT_H

#include "arena.h"
#include "ast.h"
#include "buf.h"
#include "diag.h"
#include "sema.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Thin typed LLVM IR text emitter writing directly to `CevBuf`.
 *
 * Intentionally avoids an in-memory IR object graph: every helper emits
 * canonical LLVM IR text directly to the target buffer, centralizing syntax,
 * alignments, calling conventions, and GEP/atomic formatting across codegen.
 */

/* --- Symbol & type/literal formatting helpers --- */

CevStr cev_ll_struct_sym(const CevStructDecl *d);
CevStr cev_ll_enum_sym(const CevEnumDecl *d);
CevStr cev_ll_global_sym(const CevGlobalDecl *d);
CevStr cev_ll_fn_sym(const CevFnDecl *d);

void cev_ll_emit_type_to(CevBuf *out, const SemaType *t);
void cev_ll_emit_value_type_to(CevBuf *out, const SemaType *t);

const char *cev_ll_format_int_imm(CevArena *arena,
                                  CevDiagList *diags,
                                  const SemaType *ty,
                                  int64_t vs,
                                  uint64_t vu);

const char *cev_ll_format_enum_tag_imm(CevArena *arena,
                                       CevDiagList *diags,
                                       const CevEnumDecl *ed,
                                       size_t vidx);

const char *cev_ll_format_double_hex(CevArena *arena,
                                     CevDiagList *diags,
                                     double dv,
                                     bool is_f32);

const char *cev_ll_emit_float_hex(CevArena *arena,
                                  CevDiagList *diags,
                                  CevStr text,
                                  bool is_neg,
                                  bool is_f32);

const char *cev_ll_intern_cstr(CevArena *arena,
                               CevDiagList *diags,
                               CevBuf *globals_buf,
                               size_t *str_id_io,
                               const uint8_t *bytes,
                               size_t len);

/* --- Control flow --- */

void cev_ll_label(CevBuf *out, const char *lbl);
void cev_ll_br(CevBuf *out, const char *lbl);
void cev_ll_cond_br(CevBuf *out, const char *cond_i1, const char *t_lbl, const char *f_lbl);
void cev_ll_ret_void(CevBuf *out);
void cev_ll_ret(CevBuf *out, const char *ll_ty, const char *val);
void cev_ll_unreachable(CevBuf *out);
void cev_ll_switch_begin(CevBuf *out, const char *ll_ty, const char *val, const char *def_lbl);
void cev_ll_switch_case(CevBuf *out, const char *ll_ty, const char *imm, const char *lbl);
void cev_ll_switch_end(CevBuf *out);

/* --- Memory, stack slots & GEP --- */

void cev_ll_alloca_slot(CevBuf *out, size_t slot, const char *ll_ty, uint64_t align);
void cev_ll_alloca(CevBuf *out, const char *name, const char *ll_ty, uint64_t align);
void cev_ll_load(CevBuf *out, const char *dst, const char *ll_ty, const char *ptr, uint64_t align);
void cev_ll_store(CevBuf *out, const char *ll_ty, const char *val, const char *ptr, uint64_t align);
void cev_ll_gep_struct(CevBuf *out, const char *dst, const char *struct_ty, const char *ptr, size_t field_idx);
void cev_ll_gep_named(CevBuf *out, const char *dst, const char *prefix, CevStr sym, const char *ptr, size_t field_idx);
void cev_ll_gep_struct2(CevBuf *out, const char *dst, const char *struct_ty, const char *ptr, size_t idx1, size_t idx2);
void cev_ll_gep_struct_dyn(CevBuf *out, const char *dst, const char *agg_ty, const char *ptr, const char *idx_ty, const char *idx);
void cev_ll_gep_elem(CevBuf *out, const char *dst, const char *elem_ty, const char *ptr, const char *idx_ty, const char *idx);
void cev_ll_gep_byte(CevBuf *out, const char *dst, const char *ptr, uint64_t offset);
void cev_ll_memcpy(CevBuf *out, const char *dst, const char *src, uint64_t bytes, uint64_t align);
void cev_ll_memset(CevBuf *out, const char *dst, uint8_t byte_val, uint64_t bytes, uint64_t align);

/* --- Arithmetic, comparisons, casts, aggregates & select --- */

void cev_ll_binop(CevBuf *out, const char *dst, const char *op, const char *ll_ty, const char *lhs, const char *rhs);
void cev_ll_fneg(CevBuf *out, const char *dst, const char *ll_ty, const char *val);
void cev_ll_icmp(CevBuf *out, const char *dst, const char *pred, const char *ll_ty, const char *lhs, const char *rhs);
void cev_ll_fcmp(CevBuf *out, const char *dst, const char *pred, const char *ll_ty, const char *lhs, const char *rhs);
void cev_ll_cast(CevBuf *out, const char *dst, const char *op, const char *src_ty, const char *val, const char *dst_ty);
void cev_ll_extractvalue(CevBuf *out, const char *dst, const char *agg_ty, const char *agg, unsigned idx);
void cev_ll_insertvalue(CevBuf *out, const char *dst, const char *agg_ty, const char *agg, const char *elem_ty, const char *val, unsigned idx);
void cev_ll_select(CevBuf *out, const char *dst, const char *cond_i1, const char *ll_ty, const char *tval, const char *fval);

/* --- Calls & musttail step hops --- */

/* `cc` may be "" (default ccc) or e.g. "preserve_nonecc " (include trailing space). */
void cev_ll_call_void(CevBuf *out, const char *cc, const char *callee, const char *args);
void cev_ll_call(CevBuf *out, const char *dst, const char *cc, const char *ret_ty, const char *callee, const char *args);
void cev_ll_musttail_step(CevBuf *out, const char *callee, const char *frame_arg);

/* --- Atomics --- */

void cev_ll_load_atomic(CevBuf *out, const char *dst, const char *ll_ty, const char *ptr, const char *order, uint64_t align);
void cev_ll_store_atomic(CevBuf *out, const char *ll_ty, const char *val, const char *ptr, const char *order, uint64_t align);
void cev_ll_atomicrmw(CevBuf *out, const char *dst, const char *op, const char *ptr, const char *ll_ty, const char *val, const char *order, uint64_t align);
void cev_ll_cmpxchg(CevBuf *out, const char *dst, const char *ptr, const char *ll_ty, const char *expected, const char *desired, const char *succ_order, const char *fail_order, uint64_t align);

#endif /* CEV_LL_EMIT_H */
