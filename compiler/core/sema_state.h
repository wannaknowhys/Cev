#ifndef CEV_SEMA_STATE_H
#define CEV_SEMA_STATE_H

#include "sema.h"
#include "sema_internal.h"
#include "comptime.h"

/*
 * Private semantic-analyzer state and cross-module seam shared strictly
 * between `sema.c` and `sema_comptime.c`. Not part of the public compiler API.
 */

typedef struct {
    CevStr name;
    SemaType *type;
    bool is_const;
    size_t local_id;
    size_t comptime_depth;
    CevSpan span;
    bool check_unused;
    bool used;
} SemaVar;

typedef struct SemaScope SemaScope;
struct SemaScope {
    SemaScope *parent;
    SemaVar *vars;
    size_t count;
    size_t cap;
};

typedef struct TargetFrame TargetFrame;
struct TargetFrame {
    TargetFrame *parent;
    bool is_loop;
    bool has_label;
    CevStr label;
    CevSpan label_span;
    bool used_break;
    bool used_continue;
    bool in_defer;
    size_t id;
    SemaType *value_type;
    bool has_value_break;
    CevExpr **break_vals;
    size_t break_val_count;
    size_t break_val_cap;
};

typedef enum {
    CTV_NONE = 0,
    CTV_TYPE,
    CTV_INT,
    CTV_BOOL,
    CTV_STR,
    CTV_ARRAY,
    CTV_TYPE_NODE,
    CTV_STRUCT_INFO,
    CTV_ENUM_INFO,
    CTV_TUPLE_INFO,
    CTV_FN_INFO,
    CTV_FIELD_INFO,
    CTV_VARIANT_INFO,
    CTV_TUPLE_ELEM_INFO,
    CTV_REFL_PAYLOAD,
    CTV_FN
} CtValKind;

typedef struct CtVal CtVal;
struct CtVal {
    CtValKind kind;
    SemaType *ty;          /* concrete SemaType (for CTV_INT/BOOL/STR/ARRAY/TYPE_NODE; s->ty_type for CTV_TYPE) */
    SemaType *type_val;    /* target SemaType for CTV_TYPE / CTV_TYPE_NODE / reflection info kinds */
    CevFnDecl *fn_decl;    /* target CevFnDecl for CTV_FN */
    bool is_signed;
    int64_t i64;           /* signed int value OR byte offset for field/tuple-elem info */
    uint64_t u64;          /* unsigned int value OR element/field/variant index */
    bool bval;
    const uint8_t *sbytes;
    size_t slen;
    CtVal *arr_elems;      /* arena-allocated element array for CTV_ARRAY */
    size_t arr_len;        /* element count for CTV_ARRAY */
};

typedef struct {
    CevStr name;
    bool is_const;
    CtVal val;
    const CevExpr *lit_subst; /* non-NULL for forwarded untyped literal in poly inline fn */
} CtLocal;

typedef struct CtScope CtScope;
struct CtScope {
    CtScope *parent;
    CtLocal *vars;
    size_t count;
    size_t cap;
};

typedef struct CtEvalCtx CtEvalCtx;
struct CtEvalCtx {
    CtScope *scope;
    const CevFnDecl *fn;
    SemaType *cur_ret_type; /* resolved return type for active comptime fn invocation */
    size_t depth;
    bool has_return;
    CtVal ret_val;
    bool has_break;
    bool has_continue;
    bool has_target_label;
    CevStr target_label;
    bool failed;
    size_t active_cache_idx;
    bool has_active_cache;
    bool in_tail_return;
    size_t aux_emit_ordinal;
};

typedef struct {
    const CevFnDecl *fn;
    CtVal *args;
    size_t arg_count;
    uint64_t hash;
    uint8_t state; /* 1 = EVALUATING, 2 = SHELL_READY, 3 = DONE, 4 = FAILED */
    CtVal result;
} CtFnCacheEntry;

typedef struct {
    CevSpan call_span;
    const char *desc;
} PolyInstFrame;

typedef struct {
    const CevFnDecl *tmpl;
    SemaType **rt_arg_types;
    size_t rt_arg_count;
    CtVal *ct_args;
    size_t ct_arg_count;
    uint64_t hash;
    uint8_t state; /* 0 = evicted (speculative failure), 1 = SPECIALIZING, 2 = DONE, 3 = FAILED */
    CevFnDecl *spec_fn;
} PolyInlineSpecEntry;

typedef struct {
    CevArena *arena;
    CevDiagList *diags;
    CevProgram *prog;
    CevRuntimeMode runtime_mode;
    SemaScope *scope;
    CtScope *sema_ct_scope; /* compile-time bindings active in current fn body / poly inline spec */
    TargetFrame *targets;
    size_t next_target_id;
    uint32_t cur_pkg_id;
    uint32_t cur_file_id;
    uint32_t poly_caller_pkg_id;
    bool has_poly_caller_pkg;
    CevFnDecl *cur_fn;
    SemaType *cur_ret_type;
    bool inferring_ret_type;
    SemaType *inferred_ret_type;
    bool inferred_ret_seen;
    CevExpr **inferred_ret_exprs;
    size_t inferred_ret_expr_count;
    size_t inferred_ret_expr_cap;
    const CevExpr *allow_mode_require_expr;
    const CevExpr *allow_sync_spawn_call;
    size_t cur_receive_count;
    size_t in_comptime_depth;
    size_t speculative_diag_depth; /* > 0 during speculative probes that may roll back s->diags */
    bool allow_type_type;
    CtEvalCtx *ct_ctx;
    size_t ct_steps;
    bool ct_step_limit_hit;
    CtFnCacheEntry *ct_cache;
    size_t ct_cache_count;
    size_t ct_cache_cap;
    size_t *ct_cache_buckets; /* 0 = empty, otherwise (cache_idx + 1) */
    size_t ct_cache_bucket_cap;
    size_t next_ct_decl_id;
    PolyInlineSpecEntry *poly_specs;
    size_t poly_spec_count;
    size_t poly_spec_cap;
    size_t poly_spec_depth;
    size_t next_poly_id;
    PolyInstFrame poly_inst_stack[64];
    size_t poly_inst_depth;
    size_t poly_noted_diag_end;
    uint8_t *global_ct_state; /* 0 = unvisited, 1 = visiting, 2 = done, 3 = failed */
    CtVal *global_ct_vals;
    uint8_t *typedef_state; /* 0 = unvisited, 1 = visiting, 2 = done */
    bool decl_types_ready;  /* true once Pass 0 has resolved all struct/enum/typedef decls */

    SemaType *ty_void;
    SemaType *ty_anyopaque;
    SemaType *ty_bool;
    SemaType *ty_i8;
    SemaType *ty_i16;
    SemaType *ty_i32;
    SemaType *ty_i64;
    SemaType *ty_isize;
    SemaType *ty_u8;
    SemaType *ty_u16;
    SemaType *ty_u32;
    SemaType *ty_u64;
    SemaType *ty_usize;
    SemaType *ty_f32;
    SemaType *ty_f64;
    SemaType *ty_str;
    SemaType *ty_type;
    SemaType *ty_error;
    SemaType *ty_untyped_int;
    SemaType *ty_untyped_char;
    SemaType *ty_untyped_float;
    SemaType *ty_null;
    SemaType *ty_untyped_dot_variant;
    SemaType *ty_untyped_empty_slice;
    size_t next_result_id;
} Sema;

typedef struct {
    size_t diag_count;
    size_t error_count;
    size_t omitted_count;
    size_t poly_noted_diag_end;
    size_t depth;
} SemaDiagCheckpoint;

/*
 * Begin a speculative diagnostic probe that may roll back s->diags on failure.
 * Invariants:
 *   1. Add any new diagnostic-companion state to SemaDiagCheckpoint here instead
 *      of hand-writing save/restore logic at probe call sites.
 *   2. Any new failure-cache write site must check s->speculative_diag_depth and
 *      must not write a FAILED entry while speculative_diag_depth > 0
 *      (currently 3 sites: ct_cache, global_ct_state, poly_specs).
 */
static inline void sema_diag_checkpoint_begin(Sema *s, SemaDiagCheckpoint *cp) {
    cp->diag_count = s->diags->count;
    cp->error_count = s->diags->error_count;
    cp->omitted_count = s->diags->omitted_count;
    cp->poly_noted_diag_end = s->poly_noted_diag_end;
    cp->depth = s->speculative_diag_depth;
    s->speculative_diag_depth++;
}

static inline void sema_diag_checkpoint_rollback(Sema *s, const SemaDiagCheckpoint *cp) {
    s->diags->count = cp->diag_count;
    s->diags->error_count = cp->error_count;
    s->diags->omitted_count = cp->omitted_count;
    s->poly_noted_diag_end = cp->poly_noted_diag_end;
    s->speculative_diag_depth = cp->depth;
}

static inline void sema_diag_checkpoint_commit(Sema *s, const SemaDiagCheckpoint *cp) {
    s->speculative_diag_depth = cp->depth;
}

/* Helpers provided by sema.c for sema_comptime.c */
SemaType *cev_sema_make_type(Sema *s, SemaTypeKind kind);
bool cev_sema_same_base_type(const SemaType *a, const SemaType *b, bool check_const);
bool cev_sema_int_literal_fits(CevStr text, bool is_neg, const SemaType *target);
bool cev_sema_int_type_bounds(const SemaType *t, int64_t *out_min, int64_t *out_max, uint64_t *out_umax);
bool cev_sema_extract_int_pat_value(CevExpr *lit, const SemaType *ty, int64_t *out_s, uint64_t *out_u);
SemaType *cev_sema_resolve_type(Sema *s, const CevType *t);
SemaType *cev_sema_check_expr_type_only(Sema *s, CevExpr *e);
bool cev_sema_resolve_import_alias(const Sema *s, CevStr alias, uint32_t *out_pkg_id);
CevStr cev_sema_pkg_display_name(const Sema *s, uint32_t pkg_id);
SemaVar *cev_sema_lookup_var(Sema *s, CevStr name);
CevFnDecl *cev_sema_lookup_fn(Sema *s, CevStr name);
CevFnDecl *cev_sema_lookup_fn_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name);
CevGlobalDecl *cev_sema_lookup_global(const Sema *s, CevStr name);
CevGlobalDecl *cev_sema_lookup_global_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name);
const char *cev_sema_type_node_variant_name(const SemaType *t);
bool cev_sema_validate_explicit_align(Sema *s, uint64_t val, CevSpan span);

/* Frontend comptime evaluator entry points provided by sema_comptime.c */
bool cev_sema_ct_type_is_supported_val(const Sema *s, const SemaType *t);
CtLocal *cev_sema_ct_lookup_var(CtScope *sc, CevStr name);
bool cev_sema_ct_push_scope_ptr(Sema *s, CtScope **head);
void cev_sema_ct_pop_scope_ptr(CtScope **head);
bool cev_sema_ct_bind_var(Sema *s,
                          CtScope *sc,
                          CevStr name,
                          bool is_const,
                          CtVal val,
                          const CevExpr *lit_subst);
bool cev_sema_ct_val_eq(const CtVal *a, const CtVal *b);
uint64_t cev_sema_ct_hash_val(const CtVal *v);
uint64_t cev_sema_ct_hash_type(const SemaType *t);
bool cev_sema_ct_eval_type_arg(Sema *s, const CevExpr *arg, SemaType **out_ty);
bool cev_sema_ct_eval_scalar_arg(Sema *s, const CevExpr *arg, SemaType *target_ty, CtVal *out_val);
bool cev_sema_ct_try_eval_expr(Sema *s, const CevExpr *e, CtVal *out_val);
bool cev_sema_eval_comptime_fn_call(Sema *s,
                                    CevFnDecl *fn,
                                    CevExpr **args,
                                    size_t arg_count,
                                    CevSpan call_span,
                                    CtVal *out_val);
bool cev_sema_eval_comptime_usize(Sema *s, const CevExpr *e, uint64_t *out_val);
CevComptimeVal *cev_sema_ct_val_to_comptime_val(Sema *s, const CtVal *v);
bool cev_sema_try_eval_comptime_type_call_expr(Sema *s, const CevExpr *e, SemaType **out_ty);

#endif /* CEV_SEMA_STATE_H */
