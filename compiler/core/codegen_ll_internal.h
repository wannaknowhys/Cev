#ifndef CEV_CODEGEN_LL_INTERNAL_H
#define CEV_CODEGEN_LL_INTERNAL_H

#include "codegen_ll.h"
#include "comptime.h"
#include "frame_plan.h"
#include "ll_emit.h"
#include "mir.h"
#include "rt_abi.h"
#include "sema.h"
#include "type_layout.h"

/*
 * Internal declarations shared across the codegen_ll translation units:
 *   - `ll_emit.{h,c}`       : thin typed LLVM IR text emitter & formatting
 *   - `codegen_ll.c`        : LlCg core helpers & module-level orchestration
 *   - `codegen_ll_inst.c`   : MIR operand/place/instruction lowering
 *   - `codegen_ll_async.c`  : Track 2 frame shadow/spill, suspend, await groups, terminators
 *
 * Private to `compiler/core/`.
 */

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
    size_t frame_field_idx;    /* valid for LL_SLOT_FRAME_FIXED */
    uint64_t pool_offset;      /* valid for LL_SLOT_SHADOW */
    bool is_overaligned_frame; /* true when align > 64 inside %Frame_ (Route A dynamic align) */
} LlSlotInfo;

typedef struct {
    const SemaType *ty;
    const char *sym;
} LlTypeNodeEntry;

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
    const char *fn_san_attrs; /* "" or space-separated sanitizer attrs with trailing space */
    bool is_frame_fn;
    bool in_extern_ccc_fn;
    bool ret_uses_sret;
    size_t sret_slot;

    CevFramePlan frame_plan;
    bool has_shadow_pool;
    bool frame_needs_packed;
    uint64_t frame_byte_off;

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
    size_t ct_id;
    LlTypeNodeEntry *tn_entries;
    size_t tn_count;
    size_t tn_cap;
} LlCg;

/* --- Core LlCg helpers (defined in codegen_ll.c) --- */

uint64_t cev_llcg_align_up(uint64_t v, uint64_t a);
char *cev_llcg_arena_strdup(LlCg *cg, const char *s);
char *cev_llcg_arena_dup_buf(LlCg *cg, CevBuf *b);
const char *cev_llcg_fresh_tmp(LlCg *cg);
const char *cev_llcg_fresh_lbl(LlCg *cg, const char *prefix);
const char *cev_llcg_mir_bb_lbl(LlCg *cg, MirBlockId id);
void cev_llcg_emit_label(LlCg *cg, const char *lbl);
void cev_llcg_emit_br(LlCg *cg, const char *lbl);
void cev_llcg_emit_cond_br(LlCg *cg, const char *cond_i1, const char *t_lbl, const char *f_lbl);
const char *cev_llcg_ll_type(LlCg *cg, const SemaType *t);
const char *cev_llcg_ll_val_type(LlCg *cg, const SemaType *t);
uint64_t cev_llcg_enum_payload_size_bytes(const CevEnumDecl *ed);
bool cev_llcg_is_result_type(const SemaType *ty);
bool cev_llcg_ret_type_uses_sret(const SemaType *rt);
bool cev_llcg_enum_has_sequential_zero_tags(const CevEnumDecl *ed);
uint64_t cev_llcg_fn_args_layout_size(const SemaType *fn_ty, bool *out_uses_sret);
const char *cev_llcg_build_args_ll_type(LlCg *cg, const SemaType *fn_ty);
uint64_t cev_llcg_reentrant_qe_offset(const SemaType *qe_ty, uint64_t *out_node_size);
uint64_t cev_llcg_emit_enum_pay_unit_bytes(const CevEnumDecl *ed);
uint32_t cev_llcg_enum_payload_ll_idx(const CevEnumDecl *ed);
const char *cev_llcg_enum_payload_ll_ty(LlCg *cg, const CevEnumDecl *ed);
const char *cev_llcg_emit_enum_payload_ptr(LlCg *cg, const CevEnumDecl *ed, const char *enum_ptr);
const char *cev_llcg_emit_tuple_elem_ptr(LlCg *cg, const SemaType *tup_ty, const char *tup_ptr, size_t elem_idx);
size_t cev_llcg_alloc_alloca_slot_ll(LlCg *cg, const char *lty, uint64_t size, uint64_t align);
size_t cev_llcg_alloc_frame_fixed_slot_ll(LlCg *cg, const char *lty, uint64_t size, uint64_t align);
size_t cev_llcg_alloc_frame_fixed_slot(LlCg *cg, const SemaType *ty);
void cev_llcg_alloc_local_slot(LlCg *cg, size_t local_id, const SemaType *ty);
const char *cev_llcg_slot_ptr(LlCg *cg, size_t slot);
const char *cev_llcg_shadow_frame_ptr(LlCg *cg, size_t local_id);
void cev_llcg_record_resume_ip(LlCg *cg, size_t ip);
const char *cev_llcg_intern_cstr(LlCg *cg, const uint8_t *bytes, size_t len);
const char *cev_llcg_intern_type_node(LlCg *cg, const SemaType *ty);
const char *cev_llcg_emit_comptime_val_global(LlCg *cg, const CevComptimeVal *val);
void cev_llcg_emit_trap_bb(LlCg *cg, const char *trap_sym);
void cev_llcg_emit_memcpy_bytes(LlCg *cg, const char *dst, const char *src, uint64_t bytes);
void cev_llcg_emit_memmove_bytes(LlCg *cg, const char *dst, const char *src, uint64_t bytes);
void cev_llcg_emit_memset_zero(LlCg *cg, const char *dst, uint64_t bytes);
bool cev_llcg_is_large_aggregate(const SemaType *ty);
void cev_llcg_emit_copy_operand_to_ptr(LlCg *cg, const char *dst_ptr, const SemaType *dst_ty, const MirOperand *src);
void cev_llcg_emit_store_val(LlCg *cg, const char *dst_ptr, const SemaType *ty, const char *val);
const char *cev_llcg_emit_load_val(LlCg *cg, const char *src_ptr, const SemaType *ty);

/* --- MIR operand/place/instruction lowering (defined in codegen_ll_inst.c) --- */

const char *cev_llcg_emit_mir_operand(LlCg *cg, const MirOperand *op);
const char *cev_llcg_emit_mir_place_ptr(LlCg *cg, const MirPlace *p);
void cev_llcg_emit_mir_inst(LlCg *cg, const MirInst *in);

/* --- Track 2 async lowering, thunks & block emission (defined in codegen_ll_async.c) --- */

size_t cev_llcg_emit_offload_thunk(LlCg *cg,
                                   const SemaType *ft,
                                   const char *fn_ref,
                                   bool is_direct,
                                   bool is_extern,
                                   const char *args_ll,
                                   bool uses_sret,
                                   char *out_tname,
                                   size_t out_tcap);
void cev_llcg_emit_extern_await_step_wrapper(LlCg *cg,
                                             const SemaType *ft,
                                             const CevFnDecl *direct_decl,
                                             char *out_step_name,
                                             size_t out_step_cap,
                                             const char **out_args_ll,
                                             uint64_t *out_abytes,
                                             bool *out_uses_sret);
void cev_llcg_emit_reentrant_reply(LlCg *cg, const MirInst *in);
void cev_llcg_emit_reentrant_send(LlCg *cg,
                                  const char *w_ptr,
                                  const char *caller_ptr,
                                  const MirOperand *callee_op,
                                  const SemaType *re_ty,
                                  const MirOperand *arg_op_or_null,
                                  uint32_t caller_slot,
                                  const char *sret_ptr,
                                  bool suspend_caller,
                                  uint32_t cut_id,
                                  size_t nip);
void cev_llcg_emit_mir_blocks(LlCg *cg);

#endif /* CEV_CODEGEN_LL_INTERNAL_H */
