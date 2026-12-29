#include "sema.h"
#include "sema_internal.h"
#include "sema_c_abi.h"
#include "sema_escape.h"
#include "sema_callgraph.h"
#include "comptime.h"
#include "num_lit.h"
#include "type_layout.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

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
    CTV_STR
} CtValKind;

typedef struct {
    CtValKind kind;
    SemaType *ty;          /* concrete SemaType (for CTV_INT/BOOL/STR; s->ty_type for CTV_TYPE) */
    SemaType *type_val;    /* non-NULL when kind == CTV_TYPE */
    bool is_signed;
    int64_t i64;
    uint64_t u64;
    bool bval;
    const uint8_t *sbytes;
    size_t slen;
} CtVal;

typedef struct {
    CevStr name;
    bool is_const;
    CtVal val;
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
    CevArena *arena;
    CevDiagList *diags;
    CevProgram *prog;
    CevRuntimeMode runtime_mode;
    SemaScope *scope;
    TargetFrame *targets;
    size_t next_target_id;
    uint32_t cur_pkg_id;
    uint32_t cur_file_id;
    CevFnDecl *cur_fn;
    SemaType *cur_ret_type;
    const CevExpr *allow_mode_require_expr;
    const CevExpr *allow_sync_spawn_call;
    size_t cur_receive_count;
    size_t in_comptime_depth;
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
    uint8_t *global_ct_state; /* 0 = unvisited, 1 = visiting, 2 = done, 3 = failed */
    CtVal *global_ct_vals;
    uint8_t *typedef_state; /* 0 = unvisited, 1 = visiting, 2 = done */
    bool decl_types_ready;  /* true once Pass 0 has resolved all struct/enum/typedef decls */

    SemaType *ty_void;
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
    SemaType *ty_untyped_int;
    SemaType *ty_untyped_char;
    SemaType *ty_untyped_float;
    SemaType *ty_null;
    SemaType *ty_untyped_dot_variant;
    SemaType *ty_untyped_empty_slice;
    size_t next_result_id;
} Sema;

static SemaType *make_type(Sema *s, SemaTypeKind kind) {
    SemaType *t = cev_arena_alloc(s->arena, sizeof(SemaType), sizeof(void *));
    if (t == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    t->kind = kind;
    t->is_const = false;
    return t;
}

static SemaType *make_int_type(Sema *s, uint8_t bits, bool is_signed, bool is_size) {
    SemaType *t = make_type(s, STY_INT);
    if (t == NULL) return NULL;
    t->as.int_ty.bits = bits;
    t->as.int_ty.is_signed = is_signed;
    t->as.int_ty.is_size = is_size;
    return t;
}

static SemaType *make_float_type(Sema *s, uint8_t bits) {
    SemaType *t = make_type(s, STY_FLOAT);
    if (t == NULL) return NULL;
    t->as.float_ty.bits = bits;
    return t;
}

static SemaType *with_const(Sema *s, SemaType *base) {
    if (base == NULL || base->is_const) {
        return base;
    }
    SemaType *copy = cev_arena_alloc(s->arena, sizeof(SemaType), sizeof(void *));
    if (copy == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    *copy = *base;
    copy->is_const = true;
    return copy;
}

static void init_builtin_types(Sema *s) {
    s->ty_void = make_type(s, STY_VOID);
    s->ty_bool = make_type(s, STY_BOOL);
    s->ty_i8 = make_int_type(s, 8u, true, false);
    s->ty_i16 = make_int_type(s, 16u, true, false);
    s->ty_i32 = make_int_type(s, 32u, true, false);
    s->ty_i64 = make_int_type(s, 64u, true, false);
    s->ty_isize = make_int_type(s, 64u, true, true);
    s->ty_u8 = make_int_type(s, 8u, false, false);
    s->ty_u16 = make_int_type(s, 16u, false, false);
    s->ty_u32 = make_int_type(s, 32u, false, false);
    s->ty_u64 = make_int_type(s, 64u, false, false);
    s->ty_usize = make_int_type(s, 64u, false, true);
    s->ty_f32 = make_float_type(s, 32u);
    s->ty_f64 = make_float_type(s, 64u);
    s->ty_str = make_type(s, STY_STR);
    s->ty_type = make_type(s, STY_TYPE);
    s->ty_untyped_int = make_type(s, STY_UNTYPED_INT);
    s->ty_untyped_char = make_type(s, STY_UNTYPED_CHAR);
    s->ty_untyped_float = make_type(s, STY_UNTYPED_FLOAT);
    s->ty_null = make_type(s, STY_NULL);
    s->ty_untyped_dot_variant = make_type(s, STY_UNTYPED_DOT_VARIANT);
    s->ty_untyped_empty_slice = make_type(s, STY_UNTYPED_EMPTY_SLICE);
}

static bool is_untyped_kind(SemaTypeKind k) {
    return k == STY_UNTYPED_INT || k == STY_UNTYPED_CHAR ||
           k == STY_UNTYPED_FLOAT || k == STY_NULL ||
           k == STY_UNTYPED_DOT_VARIANT || k == STY_UNTYPED_EMPTY_SLICE;
}

static bool is_u8_type(const SemaType *t) {
    return t != NULL && t->kind == STY_INT && !t->as.int_ty.is_signed &&
           !t->as.int_ty.is_size && t->as.int_ty.bits == 8u;
}

static bool is_numeric(const SemaType *t) {
    return t != NULL && (t->kind == STY_INT || t->kind == STY_FLOAT ||
                         t->kind == STY_UNTYPED_INT || t->kind == STY_UNTYPED_CHAR ||
                         t->kind == STY_UNTYPED_FLOAT);
}

static bool is_integer(const SemaType *t) {
    return t != NULL && (t->kind == STY_INT || t->kind == STY_UNTYPED_INT ||
                         t->kind == STY_UNTYPED_CHAR);
}

static void format_type_name(const SemaType *t, char *buf, size_t cap, size_t *pos) {
    if (t == NULL || *pos + 1u >= cap) return;
    if (t->is_const) {
        int n = snprintf(buf + *pos, cap - *pos, "const ");
        if (n > 0) *pos += (size_t)n;
        if (*pos >= cap) { *pos = cap - 1u; return; }
    }
    int n = 0;
    switch (t->kind) {
    case STY_VOID: n = snprintf(buf + *pos, cap - *pos, "void"); break;
    case STY_BOOL: n = snprintf(buf + *pos, cap - *pos, "bool"); break;
    case STY_STR: n = snprintf(buf + *pos, cap - *pos, "str"); break;
    case STY_TYPE: n = snprintf(buf + *pos, cap - *pos, "type"); break;
    case STY_UNTYPED_INT: n = snprintf(buf + *pos, cap - *pos, "int-literal"); break;
    case STY_UNTYPED_CHAR: n = snprintf(buf + *pos, cap - *pos, "char-literal"); break;
    case STY_UNTYPED_FLOAT: n = snprintf(buf + *pos, cap - *pos, "float-literal"); break;
    case STY_NULL: n = snprintf(buf + *pos, cap - *pos, "null"); break;
    case STY_UNTYPED_DOT_VARIANT: n = snprintf(buf + *pos, cap - *pos, "dot-variant"); break;
    case STY_UNTYPED_EMPTY_SLICE: n = snprintf(buf + *pos, cap - *pos, "empty-slice"); break;
    case STY_INT:
        if (t->as.int_ty.is_size) {
            n = snprintf(buf + *pos, cap - *pos, "%s", t->as.int_ty.is_signed ? "isize" : "usize");
        } else {
            n = snprintf(buf + *pos, cap - *pos, "%c%u", t->as.int_ty.is_signed ? 'i' : 'u', t->as.int_ty.bits);
        }
        break;
    case STY_FLOAT:
        n = snprintf(buf + *pos, cap - *pos, "f%u", t->as.float_ty.bits);
        break;
    case STY_PTR:
        n = snprintf(buf + *pos, cap - *pos, ".* ");
        if (n > 0) *pos += (size_t)n;
        format_type_name(t->as.ptr.inner, buf, cap, pos);
        return;
    case STY_ARRAY:
        n = snprintf(buf + *pos, cap - *pos, "[%llu] ", (unsigned long long)t->as.array.len);
        if (n > 0) *pos += (size_t)n;
        format_type_name(t->as.array.elem, buf, cap, pos);
        return;
    case STY_SLICE:
        n = snprintf(buf + *pos, cap - *pos, "[] ");
        if (n > 0) *pos += (size_t)n;
        format_type_name(t->as.slice.elem, buf, cap, pos);
        return;
    case STY_STRUCT:
        n = snprintf(buf + *pos, cap - *pos, "%.*s",
                     (int)t->as.strct.decl->name.len, t->as.strct.decl->name.ptr);
        break;
    case STY_ENUM:
        if (t->as.enm.decl != NULL && t->as.enm.decl->is_result) {
            format_type_name(t->as.enm.decl->result_ok_type, buf, cap, pos);
            n = snprintf(buf + *pos, cap - *pos, " ! ");
            if (n > 0) *pos += (size_t)n;
            format_type_name(t->as.enm.decl->result_err_type, buf, cap, pos);
            return;
        }
        n = snprintf(buf + *pos, cap - *pos, "%.*s",
                     (int)t->as.enm.decl->name.len, t->as.enm.decl->name.ptr);
        break;
    case STY_FN:
        if (t->as.fn.is_extern) {
            n = snprintf(buf + *pos, cap - *pos, "%s",
                         t->as.fn.is_sync ? "extern sync fn(...)" : "extern await fn(...)");
        } else {
            n = snprintf(buf + *pos, cap - *pos, "%s",
                         t->as.fn.is_sync ? "sync fn(...)" : "fn(...)");
        }
        break;
    case STY_REENTRANT:
        n = snprintf(buf + *pos, cap - *pos, "reentrant(");
        if (n > 0) *pos += (size_t)n;
        if (t->as.reentrant.qe_type != NULL && t->as.reentrant.qe_type->kind != STY_VOID) {
            format_type_name(t->as.reentrant.qe_type, buf, cap, pos);
        }
        if (*pos + 1u < cap) {
            buf[(*pos)++] = ')';
        }
        if (t->as.reentrant.reply_type != NULL && t->as.reentrant.reply_type->kind != STY_VOID) {
            if (*pos + 1u < cap) {
                buf[(*pos)++] = ' ';
            }
            format_type_name(t->as.reentrant.reply_type, buf, cap, pos);
        }
        return;
    case STY_OPT:
        n = snprintf(buf + *pos, cap - *pos, "?");
        if (n > 0) *pos += (size_t)n;
        format_type_name(t->as.opt.inner, buf, cap, pos);
        return;
    case STY_TUPLE:
        if (*pos + 1u < cap) buf[(*pos)++] = '(';
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (i > 0u) {
                n = snprintf(buf + *pos, cap - *pos, ", ");
                if (n > 0) *pos += (size_t)n;
                if (*pos >= cap) { *pos = cap - 1u; return; }
            }
            format_type_name(t->as.tuple.elems[i], buf, cap, pos);
        }
        if (t->as.tuple.elem_count == 1u && *pos + 1u < cap) {
            buf[(*pos)++] = ',';
        }
        if (*pos + 1u < cap) buf[(*pos)++] = ')';
        return;
    }
    if (n > 0) {
        *pos += (size_t)n;
        if (*pos >= cap) *pos = cap - 1u;
    }
}

const char *cev_sema_type_str(CevArena *arena, CevDiagList *diags, const SemaType *t) {
    char tmp[128];
    size_t pos = 0u;
    tmp[0] = '\0';
    format_type_name(t, tmp, sizeof(tmp), &pos);
    tmp[pos] = '\0';
    char *copy = cev_arena_alloc(arena, pos + 1u, 1u);
    if (copy == NULL) {
        diags->oom = true;
        return "<type>";
    }
    memcpy(copy, tmp, pos + 1u);
    return copy;
}

static const char *type_str(Sema *s, const SemaType *t) {
    return cev_sema_type_str(s->arena, s->diags, t);
}

static bool same_base_type(const SemaType *a, const SemaType *b, bool check_const) {
    if (a == NULL || b == NULL) return a == b;
    if (check_const && a->is_const != b->is_const) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case STY_VOID:
    case STY_BOOL:
    case STY_STR:
    case STY_TYPE:
    case STY_UNTYPED_INT:
    case STY_UNTYPED_CHAR:
    case STY_UNTYPED_FLOAT:
    case STY_NULL:
    case STY_UNTYPED_DOT_VARIANT:
    case STY_UNTYPED_EMPTY_SLICE:
        return true;
    case STY_INT:
        return a->as.int_ty.bits == b->as.int_ty.bits &&
               a->as.int_ty.is_signed == b->as.int_ty.is_signed &&
               a->as.int_ty.is_size == b->as.int_ty.is_size;
    case STY_FLOAT:
        return a->as.float_ty.bits == b->as.float_ty.bits;
    case STY_PTR:
        return same_base_type(a->as.ptr.inner, b->as.ptr.inner, true);
    case STY_ARRAY:
        return a->as.array.len == b->as.array.len &&
               same_base_type(a->as.array.elem, b->as.array.elem, true);
    case STY_SLICE:
        return same_base_type(a->as.slice.elem, b->as.slice.elem, true);
    case STY_STRUCT:
        return a->as.strct.decl == b->as.strct.decl;
    case STY_ENUM:
        return a->as.enm.decl == b->as.enm.decl;
    case STY_FN:
        if (a->as.fn.is_sync != b->as.fn.is_sync) return false;
        if (a->as.fn.is_extern != b->as.fn.is_extern) return false;
        if (a->as.fn.param_count != b->as.fn.param_count) return false;
        for (size_t i = 0u; i < a->as.fn.param_count; i++) {
            if (!same_base_type(a->as.fn.param_types[i], b->as.fn.param_types[i], true)) {
                return false;
            }
        }
        return same_base_type(a->as.fn.ret_type, b->as.fn.ret_type, true);
    case STY_REENTRANT:
        return same_base_type(a->as.reentrant.qe_type, b->as.reentrant.qe_type, true) &&
               same_base_type(a->as.reentrant.reply_type, b->as.reentrant.reply_type, true);
    case STY_OPT:
        return same_base_type(a->as.opt.inner, b->as.opt.inner, true);
    case STY_TUPLE:
        if (a->as.tuple.elem_count != b->as.tuple.elem_count) return false;
        for (size_t i = 0u; i < a->as.tuple.elem_count; i++) {
            if (!same_base_type(a->as.tuple.elems[i], b->as.tuple.elems[i], true)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool parse_u64_literal(CevStr text, uint64_t *out_val) {
    return cev_parse_u64_literal(text, out_val);
}

static bool uint64_fits_int(uint64_t mag, bool is_neg, const SemaType *target) {
    if (!target->as.int_ty.is_signed) {
        if (is_neg && mag != 0u) return false;
        if (target->as.int_ty.bits == 64u) return true;
        uint64_t max_u = (1ULL << target->as.int_ty.bits) - 1ULL;
        return mag <= max_u;
    }
    if (target->as.int_ty.bits == 64u) {
        uint64_t max_s = (uint64_t)INT64_MAX;
        if (!is_neg) return mag <= max_s;
        return mag <= max_s + 1ULL;
    }
    uint64_t max_s = (1ULL << (target->as.int_ty.bits - 1u)) - 1ULL;
    if (!is_neg) return mag <= max_s;
    return mag <= max_s + 1ULL;
}

static bool int_literal_fits(CevStr text, bool is_neg, const SemaType *target) {
    uint64_t mag = 0u;
    if (!parse_u64_literal(text, &mag)) {
        return false;
    }
    return uint64_fits_int(mag, is_neg, target);
}

static bool check_ptr_compat(Sema *s,
                             const SemaType *dst_inner,
                             const SemaType *src_inner,
                             bool all_outer_const,
                             CevSpan span) {
    if (src_inner->is_const && !dst_inner->is_const) {
        cev_diag_errorf(s->diags, span,
                        "cannot discard 'const' qualifier without explicit .@cast(...)");
        return false;
    }
    bool added_const = (!src_inner->is_const && dst_inner->is_const);
    if (added_const && !all_outer_const) {
        cev_diag_errorf(
            s->diags, span,
            "cannot add inner 'const' qualification without 'const' on outer pointer levels");
        return false;
    }

    if (dst_inner->kind == STY_PTR && src_inner->kind == STY_PTR) {
        return check_ptr_compat(s,
                                dst_inner->as.ptr.inner,
                                src_inner->as.ptr.inner,
                                all_outer_const && dst_inner->is_const,
                                span);
    }

    if (dst_inner->kind == STY_ARRAY && src_inner->kind == STY_ARRAY) {
        if (dst_inner->as.array.len != src_inner->as.array.len) {
            cev_diag_errorf(s->diags, span, "array length mismatch (%llu vs %llu)",
                            (unsigned long long)dst_inner->as.array.len,
                            (unsigned long long)src_inner->as.array.len);
            return false;
        }
        return check_ptr_compat(s,
                                dst_inner->as.array.elem,
                                src_inner->as.array.elem,
                                all_outer_const && dst_inner->is_const,
                                span);
    }

    if (!same_base_type(dst_inner, src_inner, false)) {
        cev_diag_errorf(s->diags, span, "incompatible pointer target types '%s' and '%s'",
                        type_str(s, dst_inner), type_str(s, src_inner));
        return false;
    }
    return true;
}

static bool push_scope(Sema *s) {
    SemaScope *sc = cev_arena_alloc(s->arena, sizeof(SemaScope), sizeof(void *));
    if (sc == NULL) {
        s->diags->oom = true;
        return false;
    }
    sc->parent = s->scope;
    sc->vars = NULL;
    sc->count = 0u;
    sc->cap = 0u;
    s->scope = sc;
    return true;
}

static void pop_scope(Sema *s) {
    if (s->scope != NULL) {
        SemaScope *sc = s->scope;
        for (size_t i = 0u; i < sc->count; i++) {
            const SemaVar *v = &sc->vars[i];
            if (v->check_unused && !v->used &&
                !(v->name.len >= 1u && v->name.ptr[0] == '_')) {
                cev_diag_errorf(s->diags, v->span,
                                "unused local variable '%.*s' (prefix with '_' to ignore)",
                                (int)v->name.len, v->name.ptr);
            }
        }
        s->scope = sc->parent;
    }
}

static SemaType *make_fn_decl_type(Sema *s, CevFnDecl *fn) {
    SemaType *ft = make_type(s, STY_FN);
    if (ft == NULL) return NULL;
    ft->as.fn.is_sync = fn->is_sync;
    ft->as.fn.is_extern = fn->is_extern;
    ft->as.fn.param_count = fn->param_count;
    ft->as.fn.param_types = NULL;
    ft->as.fn.ret_type = fn->resolved_ret_type;
    ft->as.fn.decl = fn;
    if (fn->param_count > 0u) {
        ft->as.fn.param_types = cev_arena_alloc(
            s->arena, fn->param_count * sizeof(SemaType *), sizeof(void *));
        if (ft->as.fn.param_types == NULL) {
            s->diags->oom = true;
            return NULL;
        }
        for (size_t i = 0u; i < fn->param_count; i++) {
            ft->as.fn.param_types[i] = fn->params[i].resolved_type;
        }
    }
    return ft;
}

static bool declare_var(Sema *s,
                        CevStr name,
                        SemaType *type,
                        bool is_const,
                        CevSpan span,
                        size_t *out_local_id) {
    SemaScope *sc = s->scope;
    for (size_t i = 0u; i < sc->count; i++) {
        if (cev_str_eq(sc->vars[i].name, name)) {
            cev_diag_errorf_note(s->diags, span, sc->vars[i].span,
                                 "previous declaration here",
                                 "redeclaration of '%.*s' in the same scope",
                                 (int)name.len, name.ptr);
            return false;
        }
    }
    if (sc->count == sc->cap) {
        size_t new_cap = sc->cap == 0u ? 8u : sc->cap * 2u;
        SemaVar *next = cev_arena_alloc(s->arena, new_cap * sizeof(SemaVar), sizeof(void *));
        if (next == NULL) {
            s->diags->oom = true;
            return false;
        }
        if (sc->count > 0u) {
            memcpy(next, sc->vars, sc->count * sizeof(SemaVar));
        }
        sc->vars = next;
        sc->cap = new_cap;
    }

    size_t lid = 0u;
    if (s->cur_fn != NULL) {
        lid = s->cur_fn->local_count;
        size_t new_count = lid + 1u;
        size_t old_cap = 1u;
        while (old_cap < lid) old_cap *= 2u;
        if (lid == 0u || new_count > old_cap) {
            size_t new_cap = lid == 0u ? 8u : old_cap * 2u;
            SemaType **nt = cev_arena_alloc(s->arena, new_cap * sizeof(SemaType *), sizeof(void *));
            uint8_t *nf = cev_arena_alloc(s->arena, new_cap * sizeof(uint8_t), 1u);
            if (nt == NULL || nf == NULL) {
                s->diags->oom = true;
                return false;
            }
            if (lid > 0u) {
                memcpy(nt, s->cur_fn->local_types, lid * sizeof(SemaType *));
                memcpy(nf, s->cur_fn->local_flags, lid * sizeof(uint8_t));
            }
            s->cur_fn->local_types = nt;
            s->cur_fn->local_flags = nf;
        }
        s->cur_fn->local_types[lid] = type;
        s->cur_fn->local_flags[lid] = 0u;
        s->cur_fn->local_count = new_count;
    }

    SemaVar *v = &sc->vars[sc->count++];
    v->name = name;
    v->type = type;
    v->is_const = is_const;
    v->local_id = lid;
    v->comptime_depth = s->in_comptime_depth;
    v->span = span;
    v->check_unused = false;
    v->used = false;
    if (out_local_id != NULL) {
        *out_local_id = lid;
    }
    return true;
}

static void mark_lvalue_root_addr_taken(Sema *s, const CevExpr *e) {
    if (s->cur_fn == NULL || s->cur_fn->local_flags == NULL) {
        return;
    }
    const CevExpr *cur = e;
    while (cur != NULL) {
        if (cur->kind == EXPR_POSTFIX_FIELD) {
            if (cur->as.field.is_enum_val) {
                return;
            }
            const CevExpr *target = cur->as.field.target;
            if (target == NULL || target->sema_type == NULL ||
                target->sema_type->kind != STY_STRUCT) {
                return;
            }
            cur = target;
        } else if (cur->kind == EXPR_POSTFIX_INDEX) {
            cur = cur->as.index.target;
        } else if (cur->kind == EXPR_POSTFIX_TUPLE_INDEX) {
            cur = cur->as.tuple_index.target;
        } else if (cur->kind == EXPR_IDENT) {
            if (cur->as.ident.is_local && cur->as.ident.local_id < s->cur_fn->local_count) {
                s->cur_fn->local_flags[cur->as.ident.local_id] |= (uint8_t)CEV_LOCAL_ADDR_TAKEN;
            }
            return;
        } else {
            /* Stop at EXPR_POSTFIX_DEREF and all non-local-rooted expressions. */
            return;
        }
    }
}

static SemaVar *lookup_var(Sema *s, CevStr name) {
    for (SemaScope *sc = s->scope; sc != NULL; sc = sc->parent) {
        for (size_t i = 0u; i < sc->count; i++) {
            if (cev_str_eq(sc->vars[i].name, name)) {
                sc->vars[i].used = true;
                return &sc->vars[i];
            }
        }
    }
    return NULL;
}

static bool is_pkg_lifecycle_name(CevStr name) {
    return cev_str_eq_cstr(name, "init") || cev_str_eq_cstr(name, "fini");
}

static CevStr pkg_display_name(const Sema *s, uint32_t pkg_id) {
    if (s->prog->pkgs != NULL && pkg_id < s->prog->pkg_count) {
        return s->prog->pkgs[pkg_id].name;
    }
    return cev_str_from("main", 4u);
}

static bool resolve_import_alias(const Sema *s, CevStr alias, uint32_t *out_pkg_id) {
    if (s->prog->files == NULL || s->cur_file_id >= s->prog->file_count) {
        return false;
    }
    const CevFileInfo *fi = &s->prog->files[s->cur_file_id];
    for (size_t i = 0u; i < fi->import_count; i++) {
        if (fi->imports[i].resolved && cev_str_eq(fi->imports[i].alias, alias)) {
            *out_pkg_id = fi->imports[i].target_pkg_id;
            return true;
        }
    }
    return false;
}

static CevFnDecl *lookup_fn_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name) {
    for (size_t i = 0u; i < s->prog->fn_count; i++) {
        if (!s->prog->fns[i]->is_handler &&
            s->prog->fns[i]->pkg_id == pkg_id &&
            cev_str_eq(s->prog->fns[i]->name, name)) {
            return s->prog->fns[i];
        }
    }
    return NULL;
}

static bool validate_handler_err_enum(Sema *s, SemaType *ty, CevSpan span, const char *role) {
    if (ty == NULL) return false;
    if (ty->kind == STY_ENUM && ty->as.enm.decl != NULL && ty->as.enm.decl->is_result) {
        cev_diag_errorf(s->diags, span,
                        "handler %s type cannot be an error union '%s'",
                        role, type_str(s, ty));
        return false;
    }
    if (ty->kind != STY_ENUM || ty->as.enm.decl == NULL) {
        cev_diag_errorf(s->diags, span,
                        "handler %s type must be an error enum, got '%s'",
                        role, type_str(s, ty));
        return false;
    }
    const CevEnumDecl *ed = ty->as.enm.decl;
    if (ed->variant_count == 0u) {
        cev_diag_errorf(s->diags, span,
                        "handler %s enum '%.*s' must declare at least one variant",
                        role, (int)ed->name.len, ed->name.ptr);
        return false;
    }
    for (size_t k = 0u; k < ed->variant_count; k++) {
        if (cev_str_eq_cstr(ed->variants[k].name, "Ok")) {
            cev_diag_errorf(s->diags, span,
                            "handler %s enum '%.*s' cannot declare a variant named 'Ok'",
                            role, (int)ed->name.len, ed->name.ptr);
            return false;
        }
    }
    return true;
}

static CevFnDecl *lookup_pkg_handler_conv(const Sema *s,
                                          uint32_t pkg_id,
                                          const SemaType *in_err,
                                          const SemaType *out_err) {
    for (size_t i = 0u; i < s->prog->fn_count; i++) {
        CevFnDecl *fn = s->prog->fns[i];
        if (!fn->is_handler || fn->is_handler_trap || fn->pkg_id != pkg_id) continue;
        if (fn->param_count == 1u &&
            fn->params[0].resolved_type != NULL &&
            fn->resolved_ret_type != NULL &&
            same_base_type(fn->params[0].resolved_type, in_err, false) &&
            same_base_type(fn->resolved_ret_type, out_err, false)) {
            return fn;
        }
    }
    return NULL;
}

static CevFnDecl *lookup_pkg_handler_trap(const Sema *s,
                                          uint32_t pkg_id,
                                          const SemaType *in_err) {
    for (size_t i = 0u; i < s->prog->fn_count; i++) {
        CevFnDecl *fn = s->prog->fns[i];
        if (!fn->is_handler || !fn->is_handler_trap || fn->pkg_id != pkg_id) continue;
        if (fn->param_count == 1u &&
            fn->params[0].resolved_type != NULL &&
            same_base_type(fn->params[0].resolved_type, in_err, false)) {
            return fn;
        }
    }
    return NULL;
}

static CevFnDecl *lookup_fn(Sema *s, CevStr name) {
    return lookup_fn_in_pkg(s, s->cur_pkg_id, name);
}

static CevStructDecl *lookup_struct_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name) {
    for (size_t i = 0u; i < s->prog->struct_count; i++) {
        if (s->prog->structs[i]->pkg_id == pkg_id && cev_str_eq(s->prog->structs[i]->name, name)) {
            return s->prog->structs[i];
        }
    }
    return NULL;
}

static CevStructDecl *lookup_struct(Sema *s, CevStr name) {
    return lookup_struct_in_pkg(s, s->cur_pkg_id, name);
}

static CevEnumDecl *lookup_enum_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name) {
    for (size_t i = 0u; i < s->prog->enum_count; i++) {
        if (s->prog->enums[i]->pkg_id == pkg_id && cev_str_eq(s->prog->enums[i]->name, name)) {
            return s->prog->enums[i];
        }
    }
    return NULL;
}

static CevEnumDecl *lookup_enum(Sema *s, CevStr name) {
    return lookup_enum_in_pkg(s, s->cur_pkg_id, name);
}

static CevGlobalDecl *lookup_global_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name) {
    for (size_t i = 0u; i < s->prog->global_count; i++) {
        if (s->prog->globals[i]->pkg_id == pkg_id && cev_str_eq(s->prog->globals[i]->name, name)) {
            return s->prog->globals[i];
        }
    }
    return NULL;
}

static CevEnumDecl *resolve_enum_name_in_pkg(Sema *s,
                                             uint32_t pkg_id,
                                             CevStr name,
                                             bool check_pub,
                                             CevSpan span,
                                             bool *out_priv_err) {
    if (out_priv_err != NULL) *out_priv_err = false;
    CevEnumDecl *ed = lookup_enum_in_pkg(s, pkg_id, name);
    if (ed != NULL) {
        if (check_pub && pkg_id != s->cur_pkg_id && !ed->is_pub) {
            CevStr pn = pkg_display_name(s, pkg_id);
            cev_diag_errorf(s->diags, span,
                            "cannot access private enum '%.*s' from package '%.*s'",
                            (int)name.len, name.ptr, (int)pn.len, pn.ptr);
            if (out_priv_err != NULL) *out_priv_err = true;
            return NULL;
        }
        return ed;
    }
    for (size_t i = 0u; i < s->prog->typedef_count; i++) {
        CevTypedefDecl *td = s->prog->typedefs[i];
        if (td->pkg_id == pkg_id && cev_str_eq(td->name, name)) {
            if (check_pub && pkg_id != s->cur_pkg_id && !td->is_pub) {
                CevStr pn = pkg_display_name(s, pkg_id);
                cev_diag_errorf(s->diags, span,
                                "cannot access private typedef '%.*s' from package '%.*s'",
                                (int)name.len, name.ptr, (int)pn.len, pn.ptr);
                if (out_priv_err != NULL) *out_priv_err = true;
                return NULL;
            }
            SemaType *rt = td->resolved_type;
            if (rt != NULL && rt->kind == STY_ENUM && !rt->is_const) {
                return rt->as.enm.decl;
            }
            break;
        }
    }
    return NULL;
}

static CevEnumDecl *resolve_enum_name(Sema *s, CevStr name) {
    return resolve_enum_name_in_pkg(s, s->cur_pkg_id, name, false, (CevSpan){0, 0, 0, 0, 0}, NULL);
}

static bool find_enum_variant(const CevEnumDecl *ed, CevStr vname, size_t *out_idx) {
    for (size_t i = 0u; i < ed->variant_count; i++) {
        if (cev_str_eq(ed->variants[i].name, vname)) {
            *out_idx = i;
            return true;
        }
    }
    return false;
}

static bool is_builtin_type_name(CevStr n) {
    return cev_str_eq_cstr(n, "void") || cev_str_eq_cstr(n, "bool") ||
           cev_str_eq_cstr(n, "i8") || cev_str_eq_cstr(n, "i16") ||
           cev_str_eq_cstr(n, "i32") || cev_str_eq_cstr(n, "i64") ||
           cev_str_eq_cstr(n, "isize") || cev_str_eq_cstr(n, "u8") ||
           cev_str_eq_cstr(n, "u16") || cev_str_eq_cstr(n, "u32") ||
           cev_str_eq_cstr(n, "u64") || cev_str_eq_cstr(n, "usize") ||
           cev_str_eq_cstr(n, "f32") || cev_str_eq_cstr(n, "f64") ||
           cev_str_eq_cstr(n, "str") || cev_str_eq_cstr(n, "type");
}

static SemaType *resolve_type(Sema *s, const CevType *t);
static bool check_c_abi_type(Sema *s, const SemaType *t, bool allow_void, CevSpan span);
static bool int_type_bounds(const SemaType *t, int64_t *out_min, int64_t *out_max, uint64_t *out_umax);
static bool extract_int_pat_value(CevExpr *lit, const SemaType *ty, int64_t *out_s, uint64_t *out_u);
static CevGlobalDecl *lookup_global(const Sema *s, CevStr name);
static bool eval_comptime_fn_call(Sema *s,
                                  CevFnDecl *fn,
                                  CevExpr **args,
                                  size_t arg_count,
                                  CevSpan call_span,
                                  CtVal *out_val);
static bool eval_comptime_usize(Sema *s, const CevExpr *e, uint64_t *out_val);
static CevComptimeVal *ct_val_to_comptime_val(Sema *s, const CtVal *v);
static CtLocal *ct_lookup_var(CtScope *sc, CevStr name);

static SemaType *resolve_typedef_idx(Sema *s, size_t idx) {
    CevTypedefDecl *td = s->prog->typedefs[idx];
    if (s->typedef_state[idx] == 2u) {
        return td->resolved_type;
    }
    if (s->typedef_state[idx] == 1u) {
        cev_diag_errorf(s->diags, td->span, "circular typedef '%.*s'",
                        (int)td->name.len, td->name.ptr);
        return NULL;
    }
    uint32_t saved_pkg = s->cur_pkg_id;
    uint32_t saved_file = s->cur_file_id;
    s->cur_pkg_id = td->pkg_id;
    s->cur_file_id = td->file_id;
    s->typedef_state[idx] = 1u;
    SemaType *res = resolve_type(s, td->type);
    s->typedef_state[idx] = 2u;
    td->resolved_type = res;
    s->cur_pkg_id = saved_pkg;
    s->cur_file_id = saved_file;
    return res;
}

static bool check_opt_enum_sentinel(Sema *s, const CevEnumDecl *ed, CevSpan span) {
    if (ed == NULL || ed->resolved_tag_type == NULL) return true;
    const SemaType *tag_ty = ed->resolved_tag_type;
    bool is_signed = tag_ty->as.int_ty.is_signed;
    uint8_t bits = tag_ty->as.int_ty.is_size ? 64u : tag_ty->as.int_ty.bits;
    uint64_t all_ones_u = (bits == 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
    for (size_t i = 0u; i < ed->variant_count; i++) {
        bool hit = is_signed ? (ed->variants[i].tag_signed == -1)
                             : (ed->variants[i].tag_unsigned == all_ones_u);
        if (hit) {
            cev_diag_errorf(
                s->diags, span,
                "cannot form optional '?%.*s': variant '%.*s' occupies the canonical null sentinel (all-ones); use a wider tag type or an explicit tagged union",
                (int)ed->name.len, ed->name.ptr,
                (int)ed->variants[i].name.len, ed->variants[i].name.ptr);
            return false;
        }
    }
    return true;
}

static bool validate_type_opt_enums_depth(Sema *s, const SemaType *t, CevSpan span, int depth) {
    if (t == NULL || depth > 64) return true;
    switch (t->kind) {
    case STY_OPT:
        if (t->as.opt.inner != NULL && t->as.opt.inner->kind == STY_ENUM) {
            if (!check_opt_enum_sentinel(s, t->as.opt.inner->as.enm.decl, span)) {
                return false;
            }
        }
        return validate_type_opt_enums_depth(s, t->as.opt.inner, span, depth + 1);
    case STY_PTR:
        return validate_type_opt_enums_depth(s, t->as.ptr.inner, span, depth + 1);
    case STY_ARRAY:
        return validate_type_opt_enums_depth(s, t->as.array.elem, span, depth + 1);
    case STY_SLICE:
        return validate_type_opt_enums_depth(s, t->as.slice.elem, span, depth + 1);
    case STY_FN:
        for (size_t i = 0u; i < t->as.fn.param_count; i++) {
            if (!validate_type_opt_enums_depth(s, t->as.fn.param_types[i], span, depth + 1)) {
                return false;
            }
        }
        return validate_type_opt_enums_depth(s, t->as.fn.ret_type, span, depth + 1);
    case STY_REENTRANT:
        if (!validate_type_opt_enums_depth(s, t->as.reentrant.qe_type, span, depth + 1)) {
            return false;
        }
        return validate_type_opt_enums_depth(s, t->as.reentrant.reply_type, span, depth + 1);
    default:
        return true;
    }
}

static bool type_has_nonzero_opt_sentinel_depth(const SemaType *t, int depth) {
    if (t == NULL || depth > 32) return false;
    switch (t->kind) {
    case STY_OPT:
        return t->as.opt.inner != NULL && t->as.opt.inner->kind == STY_ENUM;
    case STY_ARRAY:
        return type_has_nonzero_opt_sentinel_depth(t->as.array.elem, depth + 1);
    case STY_TUPLE:
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (type_has_nonzero_opt_sentinel_depth(t->as.tuple.elems[i], depth + 1)) {
                return true;
            }
        }
        return false;
    case STY_STRUCT:
        if (t->as.strct.decl == NULL) return false;
        for (size_t i = 0u; i < t->as.strct.decl->field_count; i++) {
            if (type_has_nonzero_opt_sentinel_depth(t->as.strct.decl->fields[i].resolved_type, depth + 1)) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

static SemaType *make_opt_type(Sema *s, SemaType *inner, CevSpan span) {
    if (inner == NULL) return NULL;
    if (inner->kind == STY_OPT) {
        cev_diag_errorf(s->diags, span,
                        "nested optional type '?%s' is not allowed",
                        type_str(s, inner));
        return NULL;
    }
    if (inner->kind == STY_BOOL) {
        cev_diag_errorf(s->diags, span,
                        "optional '?bool' is not supported; define a 3-variant enum instead");
        return NULL;
    }
    if (inner->kind == STY_ENUM && inner->as.enm.decl != NULL && inner->as.enm.decl->is_result) {
        cev_diag_errorf(s->diags, span,
                        "optional error union '?(%s)' is not allowed",
                        type_str(s, inner));
        return NULL;
    }
    if (inner->kind != STY_PTR && inner->kind != STY_FN &&
        inner->kind != STY_REENTRANT && inner->kind != STY_ENUM) {
        cev_diag_errorf(s->diags, span,
                        "type '%s' has no deterministic niche for optional '?%s'; use an explicit tagged union instead",
                        type_str(s, inner), type_str(s, inner));
        return NULL;
    }
    if (inner->kind == STY_ENUM && s->decl_types_ready) {
        if (!check_opt_enum_sentinel(s, inner->as.enm.decl, span)) {
            return NULL;
        }
    }
    SemaType *opt = make_type(s, STY_OPT);
    if (opt == NULL) return NULL;
    opt->as.opt.inner = inner;
    return opt;
}

static SemaType *make_result_type(Sema *s,
                                  SemaType *ok_ty,
                                  SemaType *err_ty,
                                  CevSpan span,
                                  CevSpan ok_span,
                                  CevSpan err_span) {
    if (ok_ty == NULL || err_ty == NULL) return NULL;
    if (ok_ty->kind == STY_ENUM && ok_ty->as.enm.decl != NULL && ok_ty->as.enm.decl->is_result) {
        cev_diag_errorf(s->diags, span,
                        "nested error union '(%s) ! %s' is not allowed",
                        type_str(s, ok_ty), type_str(s, err_ty));
        return NULL;
    }
    if (err_ty->kind == STY_ENUM && err_ty->as.enm.decl != NULL && err_ty->as.enm.decl->is_result) {
        cev_diag_errorf(s->diags, err_span,
                        "error type in 'T ! E' cannot be an error union '%s'",
                        type_str(s, err_ty));
        return NULL;
    }
    if (err_ty->kind != STY_ENUM || err_ty->as.enm.decl == NULL) {
        cev_diag_errorf(s->diags, err_span,
                        "error type in 'T ! E' must be an enum, got '%s'",
                        type_str(s, err_ty));
        return NULL;
    }
    CevEnumDecl *err_ed = err_ty->as.enm.decl;
    if (err_ed->variant_count == 0u) {
        cev_diag_errorf(s->diags, err_span,
                        "error enum '%.*s' in 'T ! E' must declare at least one variant",
                        (int)err_ed->name.len, err_ed->name.ptr);
        return NULL;
    }
    for (size_t k = 0u; k < err_ed->variant_count; k++) {
        if (cev_str_eq_cstr(err_ed->variants[k].name, "Ok")) {
            cev_diag_errorf(s->diags, err_span,
                            "error enum '%.*s' in 'T ! E' cannot declare a variant named 'Ok' (reserved for result success)",
                            (int)err_ed->name.len, err_ed->name.ptr);
            return NULL;
        }
    }
    for (size_t i = 0u; i < s->prog->enum_count; i++) {
        CevEnumDecl *ed = s->prog->enums[i];
        if (ed->is_result &&
            same_base_type(ed->result_ok_type, ok_ty, true) &&
            same_base_type(ed->result_err_type, err_ty, true)) {
            return ed->resolved_type;
        }
    }
    size_t total_vars = 1u + err_ed->variant_count;
    CevEnumDecl *ed = cev_arena_alloc(s->arena, sizeof(CevEnumDecl), sizeof(void *));
    CevEnumVariant *vars = cev_arena_alloc(s->arena, total_vars * sizeof(CevEnumVariant), sizeof(void *));
    if (ed == NULL || vars == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    memset(ed, 0, sizeof(*ed));
    memset(vars, 0, total_vars * sizeof(CevEnumVariant));
    char name_buf[48];
    int nlen = snprintf(name_buf, sizeof(name_buf), "__cev_res_%zu", s->next_result_id++);
    char *ncopy = cev_arena_alloc(s->arena, (size_t)nlen + 1u, 1u);
    if (ncopy == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    memcpy(ncopy, name_buf, (size_t)nlen + 1u);
    ed->name.ptr = ncopy;
    ed->name.len = (size_t)nlen;
    ed->resolved_tag_type = s->ty_u32;
    ed->variants = vars;
    ed->variant_count = total_vars;
    ed->is_result = true;
    ed->result_ok_type = ok_ty;
    ed->result_err_type = err_ty;
    ed->span = span;

    vars[0].name.ptr = "Ok";
    vars[0].name.len = 2u;
    vars[0].resolved_payload = (ok_ty->kind == STY_VOID) ? NULL : ok_ty;
    vars[0].tag_signed = 0;
    vars[0].tag_unsigned = 0u;
    vars[0].span = ok_span;

    bool any_payload = (ok_ty->kind != STY_VOID);
    for (size_t k = 0u; k < err_ed->variant_count; k++) {
        SemaType *vp = err_ed->variants[k].resolved_payload;
        if (vp == NULL && err_ed->variants[k].payload_type != NULL) {
            vp = resolve_type(s, err_ed->variants[k].payload_type);
            if (vp == NULL) return NULL;
        }
        vars[1u + k].name = err_ed->variants[k].name;
        vars[1u + k].resolved_payload = vp;
        vars[1u + k].tag_signed = (int64_t)(1u + k);
        vars[1u + k].tag_unsigned = (uint64_t)(1u + k);
        vars[1u + k].span = err_ed->variants[k].span;
        if (vp != NULL) any_payload = true;
    }
    ed->has_payload = any_payload;

    SemaType *rt = make_type(s, STY_ENUM);
    if (rt == NULL) return NULL;
    rt->as.enm.decl = ed;
    ed->resolved_type = rt;

    size_t new_count = s->prog->enum_count + 1u;
    CevEnumDecl **next_enums = cev_arena_alloc(s->arena, new_count * sizeof(CevEnumDecl *), sizeof(void *));
    if (next_enums == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    if (s->prog->enum_count > 0u) {
        memcpy(next_enums, s->prog->enums, s->prog->enum_count * sizeof(CevEnumDecl *));
    }
    next_enums[s->prog->enum_count] = ed;
    s->prog->enums = next_enums;
    s->prog->enum_count = new_count;
    if (s->decl_types_ready) {
        CevTypeLayout rlo = { 0u, 1u };
        CevLayoutStatus rst = cev_type_layout(rt, &s->arena->allocator, &rlo);
        if (rst == CEV_LAYOUT_ERR_OOM) {
            s->diags->oom = true;
            return NULL;
        }
        if (rst != CEV_LAYOUT_OK) {
            cev_diag_errorf(s->diags, span,
                            "result type size overflows maximum object size");
            return NULL;
        }
    }
    return rt;
}

static SemaType *resolve_type(Sema *s, const CevType *t) {
    if (t == NULL) {
        return s->ty_void;
    }
    switch (t->kind) {
    case TY_NAMED: {
        CevStr n = t->as.named.name;
        if (t->as.named.pkg_alias.len > 0u) {
            uint32_t target_pkg = 0u;
            if (!resolve_import_alias(s, t->as.named.pkg_alias, &target_pkg)) {
                cev_diag_errorf(s->diags, t->span, "unknown package alias '%.*s'",
                                (int)t->as.named.pkg_alias.len, t->as.named.pkg_alias.ptr);
                return NULL;
            }
            CevStr pn = pkg_display_name(s, target_pkg);
            CevStructDecl *st = lookup_struct_in_pkg(s, target_pkg, n);
            if (st != NULL) {
                if (target_pkg != s->cur_pkg_id && !st->is_pub) {
                    cev_diag_errorf(s->diags, t->span,
                                    "cannot access private struct '%.*s' from package '%.*s'",
                                    (int)n.len, n.ptr, (int)pn.len, pn.ptr);
                    return NULL;
                }
                return st->resolved_type;
            }
            CevEnumDecl *ed = lookup_enum_in_pkg(s, target_pkg, n);
            if (ed != NULL) {
                if (target_pkg != s->cur_pkg_id && !ed->is_pub) {
                    cev_diag_errorf(s->diags, t->span,
                                    "cannot access private enum '%.*s' from package '%.*s'",
                                    (int)n.len, n.ptr, (int)pn.len, pn.ptr);
                    return NULL;
                }
                return ed->resolved_type;
            }
            for (size_t i = 0u; i < s->prog->typedef_count; i++) {
                CevTypedefDecl *td = s->prog->typedefs[i];
                if (td->pkg_id == target_pkg && cev_str_eq(td->name, n)) {
                    if (target_pkg != s->cur_pkg_id && !td->is_pub) {
                        cev_diag_errorf(s->diags, t->span,
                                        "cannot access private typedef '%.*s' from package '%.*s'",
                                        (int)n.len, n.ptr, (int)pn.len, pn.ptr);
                        return NULL;
                    }
                    return resolve_typedef_idx(s, i);
                }
            }
            cev_diag_errorf(s->diags, t->span, "package '%.*s' has no type '%.*s'",
                            (int)t->as.named.pkg_alias.len, t->as.named.pkg_alias.ptr,
                            (int)n.len, n.ptr);
            return NULL;
        }
        if (cev_str_eq_cstr(n, "type")) {
            if (!s->allow_type_type) {
                cev_diag_errorf(s->diags, t->span,
                                "'type' is only allowed in comptime context");
                return NULL;
            }
            return s->ty_type;
        }
        if (s->ct_ctx != NULL) {
            CtLocal *lv = ct_lookup_var(s->ct_ctx->scope, n);
            if (lv != NULL) {
                if (lv->val.kind != CTV_TYPE || lv->val.type_val == NULL) {
                    cev_diag_errorf(s->diags, t->span,
                                    "comptime variable '%.*s' is not a type",
                                    (int)n.len, n.ptr);
                    return NULL;
                }
                return lv->val.type_val;
            }
        }
        if (cev_str_eq_cstr(n, "void")) return s->ty_void;
        if (cev_str_eq_cstr(n, "bool")) return s->ty_bool;
        if (cev_str_eq_cstr(n, "i8")) return s->ty_i8;
        if (cev_str_eq_cstr(n, "i16")) return s->ty_i16;
        if (cev_str_eq_cstr(n, "i32")) return s->ty_i32;
        if (cev_str_eq_cstr(n, "i64")) return s->ty_i64;
        if (cev_str_eq_cstr(n, "isize")) return s->ty_isize;
        if (cev_str_eq_cstr(n, "u8")) return s->ty_u8;
        if (cev_str_eq_cstr(n, "u16")) return s->ty_u16;
        if (cev_str_eq_cstr(n, "u32")) return s->ty_u32;
        if (cev_str_eq_cstr(n, "u64")) return s->ty_u64;
        if (cev_str_eq_cstr(n, "usize")) return s->ty_usize;
        if (cev_str_eq_cstr(n, "f32")) return s->ty_f32;
        if (cev_str_eq_cstr(n, "f64")) return s->ty_f64;
        if (cev_str_eq_cstr(n, "str")) return s->ty_str;
        CevStructDecl *st = lookup_struct(s, n);
        if (st != NULL) {
            return st->resolved_type;
        }
        CevEnumDecl *ed = lookup_enum(s, n);
        if (ed != NULL) {
            return ed->resolved_type;
        }
        for (size_t i = 0u; i < s->prog->typedef_count; i++) {
            if (s->prog->typedefs[i]->pkg_id == s->cur_pkg_id &&
                cev_str_eq(s->prog->typedefs[i]->name, n)) {
                return resolve_typedef_idx(s, i);
            }
        }
        cev_diag_errorf(s->diags, t->span, "unknown type '%.*s'", (int)n.len, n.ptr);
        return NULL;
    }
    case TY_CALL: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        CevFnDecl *fn = NULL;
        if (t->as.call.pkg_alias.len > 0u) {
            uint32_t target_pkg = 0u;
            if (!resolve_import_alias(s, t->as.call.pkg_alias, &target_pkg)) {
                cev_diag_errorf(s->diags, t->span, "unknown package alias '%.*s'",
                                (int)t->as.call.pkg_alias.len, t->as.call.pkg_alias.ptr);
                s->allow_type_type = saved_allow;
                return NULL;
            }
            fn = lookup_fn_in_pkg(s, target_pkg, t->as.call.name);
            if (fn == NULL) {
                cev_diag_errorf(s->diags, t->span, "package '%.*s' has no comptime function '%.*s'",
                                (int)t->as.call.pkg_alias.len, t->as.call.pkg_alias.ptr,
                                (int)t->as.call.name.len, t->as.call.name.ptr);
                s->allow_type_type = saved_allow;
                return NULL;
            }
            if (target_pkg != s->cur_pkg_id && !fn->is_pub) {
                CevStr pn = pkg_display_name(s, target_pkg);
                cev_diag_errorf(s->diags, t->span,
                                "cannot access private comptime function '%.*s' from package '%.*s'",
                                (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
                s->allow_type_type = saved_allow;
                return NULL;
            }
        } else {
            fn = lookup_fn(s, t->as.call.name);
            if (fn == NULL) {
                cev_diag_errorf(s->diags, t->span, "unknown type constructor '%.*s'",
                                (int)t->as.call.name.len, t->as.call.name.ptr);
                s->allow_type_type = saved_allow;
                return NULL;
            }
        }
        if (!fn->is_comptime) {
            cev_diag_errorf(s->diags, t->span,
                            "'%.*s' is not a 'comptime fn' and cannot be called in type position",
                            (int)fn->name.len, fn->name.ptr);
            s->allow_type_type = saved_allow;
            return NULL;
        }
        CtVal res;
        memset(&res, 0, sizeof(res));
        if (!eval_comptime_fn_call(s, fn, t->as.call.args, t->as.call.arg_count, t->span, &res)) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        s->allow_type_type = saved_allow;
        if (res.kind != CTV_TYPE || res.type_val == NULL) {
            cev_diag_errorf(s->diags, t->span,
                            "comptime function '%.*s' returned '%s', expected 'type'",
                            (int)fn->name.len, fn->name.ptr,
                            res.ty != NULL ? type_str(s, res.ty) : "<non-type>");
            return NULL;
        }
        return res.type_val;
    }
    case TY_CONST: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        SemaType *inner = resolve_type(s, t->as.const_qual.inner);
        s->allow_type_type = saved_allow;
        if (inner == NULL) return NULL;
        if (inner->kind == STY_VOID) {
            cev_diag_errorf(s->diags, t->span, "'const void' is not allowed");
            return NULL;
        }
        return with_const(s, inner);
    }
    case TY_PTR: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        SemaType *inner = resolve_type(s, t->as.ptr.inner);
        s->allow_type_type = saved_allow;
        if (inner == NULL) return NULL;
        SemaType *ptr = make_type(s, STY_PTR);
        if (ptr == NULL) return NULL;
        ptr->as.ptr.inner = inner;
        return ptr;
    }
    case TY_ARRAY: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        if (t->as.array.len_expr == NULL) {
            SemaType *elem = resolve_type(s, t->as.array.elem);
            s->allow_type_type = saved_allow;
            if (elem == NULL) return NULL;
            if (elem->kind == STY_VOID) {
                cev_diag_errorf(s->diags, t->span, "slice element cannot be 'void'");
                return NULL;
            }
            SemaType *sl = make_type(s, STY_SLICE);
            if (sl == NULL) return NULL;
            sl->as.slice.elem = elem;
            return sl;
        }
        uint64_t len = 0u;
        if (!eval_comptime_usize(s, t->as.array.len_expr, &len)) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        if (len == 0u) {
            cev_diag_errorf(s->diags, t->as.array.len_expr->span,
                            "array length must be a positive integer (got 0)");
            s->allow_type_type = saved_allow;
            return NULL;
        }
        SemaType *elem = resolve_type(s, t->as.array.elem);
        s->allow_type_type = saved_allow;
        if (elem == NULL) return NULL;
        if (elem->kind == STY_VOID) {
            cev_diag_errorf(s->diags, t->span, "array element cannot be 'void'");
            return NULL;
        }
        SemaType *arr = make_type(s, STY_ARRAY);
        if (arr == NULL) return NULL;
        arr->as.array.len = len;
        arr->as.array.elem = elem;
        if (s->decl_types_ready) {
            CevTypeLayout lo = { 0u, 1u };
            CevLayoutStatus st = cev_type_layout(arr, &s->arena->allocator, &lo);
            if (st == CEV_LAYOUT_ERR_OOM) {
                s->diags->oom = true;
                return NULL;
            }
            if (st != CEV_LAYOUT_OK) {
                cev_diag_errorf(s->diags, t->span,
                                "array type size overflows maximum object size");
                return NULL;
            }
        }
        return arr;
    }
    case TY_FN: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        SemaType *ft = make_type(s, STY_FN);
        if (ft == NULL) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        ft->as.fn.is_sync = t->as.fn_type.is_sync;
        ft->as.fn.is_extern = t->as.fn_type.is_extern;
        ft->as.fn.param_count = t->as.fn_type.param_count;
        ft->as.fn.param_types = NULL;
        ft->as.fn.decl = NULL;
        if (t->as.fn_type.param_count > 0u) {
            ft->as.fn.param_types = cev_arena_alloc(
                s->arena, t->as.fn_type.param_count * sizeof(SemaType *), sizeof(void *));
            if (ft->as.fn.param_types == NULL) {
                s->diags->oom = true;
                s->allow_type_type = saved_allow;
                return NULL;
            }
            for (size_t i = 0u; i < t->as.fn_type.param_count; i++) {
                SemaType *pt = resolve_type(s, t->as.fn_type.param_types[i]);
                if (pt == NULL) {
                    s->allow_type_type = saved_allow;
                    return NULL;
                }
                if (ft->as.fn.is_extern &&
                    !check_c_abi_type(s, pt, false, t->as.fn_type.param_types[i]->span)) {
                    s->allow_type_type = saved_allow;
                    return NULL;
                }
                ft->as.fn.param_types[i] = pt;
            }
        }
        ft->as.fn.ret_type = resolve_type(s, t->as.fn_type.ret_type);
        s->allow_type_type = saved_allow;
        if (ft->as.fn.ret_type == NULL) return NULL;
        if (ft->as.fn.is_extern &&
            !check_c_abi_type(s, ft->as.fn.ret_type, true,
                              t->as.fn_type.ret_type != NULL ? t->as.fn_type.ret_type->span : t->span)) {
            return NULL;
        }
        return ft;
    }
    case TY_REENTRANT: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        SemaType *rt = make_type(s, STY_REENTRANT);
        if (rt == NULL) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        rt->as.reentrant.qe_type = (t->as.reentrant_type.qe_type != NULL)
                                       ? resolve_type(s, t->as.reentrant_type.qe_type)
                                       : s->ty_void;
        if (rt->as.reentrant.qe_type == NULL) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        rt->as.reentrant.reply_type = (t->as.reentrant_type.reply_type != NULL)
                                          ? resolve_type(s, t->as.reentrant_type.reply_type)
                                          : s->ty_void;
        s->allow_type_type = saved_allow;
        if (rt->as.reentrant.reply_type == NULL) return NULL;
        return rt;
    }
    case TY_RESULT: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        SemaType *ok_ty = resolve_type(s, t->as.result.ok_type);
        if (ok_ty == NULL) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        SemaType *err_ty = resolve_type(s, t->as.result.err_type);
        s->allow_type_type = saved_allow;
        if (err_ty == NULL) return NULL;
        return make_result_type(s, ok_ty, err_ty, t->span,
                                t->as.result.ok_type->span, t->as.result.err_type->span);
    }
    case TY_OPT: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        SemaType *inner = resolve_type(s, t->as.opt.inner);
        s->allow_type_type = saved_allow;
        if (inner == NULL) return NULL;
        return make_opt_type(s, inner, t->span);
    }
    case TY_TUPLE: {
        bool saved_allow = s->allow_type_type;
        s->allow_type_type = false;
        if (t->as.tuple.elem_count == 0u) {
            s->allow_type_type = saved_allow;
            return s->ty_void;
        }
        SemaType *tup = make_type(s, STY_TUPLE);
        if (tup == NULL) {
            s->allow_type_type = saved_allow;
            return NULL;
        }
        SemaType **elems = cev_arena_alloc(
            s->arena, t->as.tuple.elem_count * sizeof(SemaType *), sizeof(void *));
        if (elems == NULL) {
            s->diags->oom = true;
            s->allow_type_type = saved_allow;
            return NULL;
        }
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            elems[i] = resolve_type(s, t->as.tuple.elems[i]);
            if (elems[i] == NULL) {
                s->allow_type_type = saved_allow;
                return NULL;
            }
        }
        s->allow_type_type = saved_allow;
        tup->as.tuple.elems = elems;
        tup->as.tuple.elem_count = t->as.tuple.elem_count;
        if (s->decl_types_ready) {
            CevTypeLayout lo = { 0u, 1u };
            CevLayoutStatus st = cev_type_layout(tup, &s->arena->allocator, &lo);
            if (st == CEV_LAYOUT_ERR_OOM) {
                s->diags->oom = true;
                return NULL;
            }
            if (st != CEV_LAYOUT_OK) {
                cev_diag_errorf(s->diags, t->span,
                                "tuple type size overflows maximum object size");
                return NULL;
            }
        }
        return tup;
    }
    }
    return NULL;
}

static bool check_c_abi_type(Sema *s, const SemaType *t, bool allow_void, CevSpan span) {
    return cev_sema_check_c_abi_type(s->arena, s->diags, t, allow_void, span);
}

/* =========================================================================
 * Step 3C-2: Compile-Time Function ('comptime fn') & '@emit struct/enum'
 * ========================================================================= */

#define CEV_CT_FN_MAX_STEPS 1000000u
#define CEV_CT_FN_MAX_DEPTH 128u

static bool ct_type_is_supported_val(const SemaType *t) {
    if (t == NULL) return false;
    return t->kind == STY_TYPE || t->kind == STY_INT ||
           t->kind == STY_BOOL || t->kind == STY_STR;
}

static CtLocal *ct_lookup_var(CtScope *sc, CevStr name) {
    for (CtScope *cur = sc; cur != NULL; cur = cur->parent) {
        for (size_t i = cur->count; i > 0u; i--) {
            if (cev_str_eq(cur->vars[i - 1u].name, name)) {
                return &cur->vars[i - 1u];
            }
        }
    }
    return NULL;
}

static bool ct_push_scope(Sema *s, CtEvalCtx *ctx) {
    CtScope *sc = cev_arena_alloc(s->arena, sizeof(CtScope), sizeof(void *));
    if (sc == NULL) {
        s->diags->oom = true;
        ctx->failed = true;
        return false;
    }
    memset(sc, 0, sizeof(*sc));
    sc->parent = ctx->scope;
    ctx->scope = sc;
    return true;
}

static void ct_pop_scope(CtEvalCtx *ctx) {
    if (ctx->scope != NULL) {
        ctx->scope = ctx->scope->parent;
    }
}

static bool ct_declare_var(Sema *s, CtEvalCtx *ctx, CevStr name, bool is_const, CtVal val, CevSpan span) {
    CtScope *sc = ctx->scope;
    for (size_t i = 0u; i < sc->count; i++) {
        if (cev_str_eq(sc->vars[i].name, name)) {
            cev_diag_errorf(s->diags, span, "duplicate comptime variable '%.*s' in the same scope",
                            (int)name.len, name.ptr);
            ctx->failed = true;
            return false;
        }
    }
    if (sc->count == sc->cap) {
        size_t ncap = sc->cap == 0u ? 8u : sc->cap * 2u;
        CtLocal *nv = cev_arena_alloc(s->arena, ncap * sizeof(CtLocal), sizeof(void *));
        if (nv == NULL) {
            s->diags->oom = true;
            ctx->failed = true;
            return false;
        }
        if (sc->count > 0u) memcpy(nv, sc->vars, sc->count * sizeof(CtLocal));
        sc->vars = nv;
        sc->cap = ncap;
    }
    sc->vars[sc->count].name = name;
    sc->vars[sc->count].is_const = is_const;
    sc->vars[sc->count].val = val;
    sc->count++;
    return true;
}

static bool ct_step(Sema *s, CtEvalCtx *ctx, CevSpan span) {
    if (++s->ct_steps > CEV_CT_FN_MAX_STEPS) {
        if (!s->ct_step_limit_hit) {
            s->ct_step_limit_hit = true;
            cev_diag_errorf(s->diags, span,
                            "comptime evaluation exceeded maximum step budget (%u steps)",
                            (unsigned)CEV_CT_FN_MAX_STEPS);
        }
        if (ctx != NULL) ctx->failed = true;
        return false;
    }
    return true;
}

static uint64_t ct_hash_mix(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 1099511628211ULL;
    return h;
}

static uint64_t ct_hash_bytes(uint64_t h, const uint8_t *p, size_t len) {
    h = ct_hash_mix(h, (uint64_t)len);
    for (size_t i = 0u; i < len; i++) {
        h ^= (uint64_t)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t ct_hash_type(uint64_t h, const SemaType *t, int depth) {
    if (t == NULL || depth > 32) return ct_hash_mix(h, 0u);
    h = ct_hash_mix(h, (uint64_t)t->kind);
    h = ct_hash_mix(h, t->is_const ? 1u : 0u);
    switch (t->kind) {
    case STY_INT:
        h = ct_hash_mix(h, (uint64_t)t->as.int_ty.bits);
        h = ct_hash_mix(h, t->as.int_ty.is_signed ? 1u : 0u);
        h = ct_hash_mix(h, t->as.int_ty.is_size ? 1u : 0u);
        break;
    case STY_FLOAT:
        h = ct_hash_mix(h, (uint64_t)t->as.float_ty.bits);
        break;
    case STY_PTR:
        h = ct_hash_type(h, t->as.ptr.inner, depth + 1);
        break;
    case STY_ARRAY:
        h = ct_hash_mix(h, t->as.array.len);
        h = ct_hash_type(h, t->as.array.elem, depth + 1);
        break;
    case STY_SLICE:
        h = ct_hash_type(h, t->as.slice.elem, depth + 1);
        break;
    case STY_STRUCT:
        if (t->as.strct.decl != NULL) {
            h = ct_hash_mix(h, (uint64_t)t->as.strct.decl->pkg_id);
            h = ct_hash_bytes(h, (const uint8_t *)t->as.strct.decl->name.ptr, t->as.strct.decl->name.len);
            h = ct_hash_bytes(h, (const uint8_t *)t->as.strct.decl->link_name.ptr, t->as.strct.decl->link_name.len);
        }
        break;
    case STY_ENUM:
        if (t->as.enm.decl != NULL) {
            h = ct_hash_mix(h, (uint64_t)t->as.enm.decl->pkg_id);
            h = ct_hash_mix(h, t->as.enm.decl->is_result ? 1u : 0u);
            h = ct_hash_bytes(h, (const uint8_t *)t->as.enm.decl->name.ptr, t->as.enm.decl->name.len);
            h = ct_hash_bytes(h, (const uint8_t *)t->as.enm.decl->link_name.ptr, t->as.enm.decl->link_name.len);
        }
        break;
    case STY_FN:
        h = ct_hash_mix(h, t->as.fn.is_sync ? 1u : 0u);
        h = ct_hash_mix(h, t->as.fn.is_extern ? 1u : 0u);
        h = ct_hash_mix(h, (uint64_t)t->as.fn.param_count);
        for (size_t i = 0u; i < t->as.fn.param_count; i++) {
            h = ct_hash_type(h, t->as.fn.param_types[i], depth + 1);
        }
        h = ct_hash_type(h, t->as.fn.ret_type, depth + 1);
        break;
    case STY_REENTRANT:
        h = ct_hash_type(h, t->as.reentrant.qe_type, depth + 1);
        h = ct_hash_type(h, t->as.reentrant.reply_type, depth + 1);
        break;
    case STY_OPT:
        h = ct_hash_type(h, t->as.opt.inner, depth + 1);
        break;
    case STY_TUPLE:
        h = ct_hash_mix(h, (uint64_t)t->as.tuple.elem_count);
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            h = ct_hash_type(h, t->as.tuple.elems[i], depth + 1);
        }
        break;
    default:
        break;
    }
    return h;
}

static uint64_t ct_hash_key(const CevFnDecl *fn, const CtVal *args, size_t arg_count) {
    uint64_t h = 14695981039346656037ULL;
    h = ct_hash_mix(h, (uint64_t)fn->pkg_id);
    h = ct_hash_mix(h, (uint64_t)fn->file_id);
    h = ct_hash_mix(h, (uint64_t)fn->span.offset);
    h = ct_hash_bytes(h, (const uint8_t *)fn->name.ptr, fn->name.len);
    h = ct_hash_mix(h, (uint64_t)arg_count);
    for (size_t i = 0u; i < arg_count; i++) {
        const CtVal *a = &args[i];
        h = ct_hash_mix(h, (uint64_t)a->kind);
        switch (a->kind) {
        case CTV_TYPE:
            h = ct_hash_type(h, a->type_val, 0);
            break;
        case CTV_INT:
            h = ct_hash_type(h, a->ty, 0);
            h = ct_hash_mix(h, a->is_signed ? (uint64_t)a->i64 : a->u64);
            break;
        case CTV_BOOL:
            h = ct_hash_mix(h, a->bval ? 1u : 0u);
            break;
        case CTV_STR:
            h = ct_hash_bytes(h, a->sbytes, a->slen);
            break;
        default:
            break;
        }
    }
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return h;
}

static bool ct_cache_rehash(Sema *s, size_t new_cap) {
    size_t *nb = cev_arena_alloc(s->arena, new_cap * sizeof(size_t), sizeof(size_t));
    if (nb == NULL) {
        s->diags->oom = true;
        return false;
    }
    memset(nb, 0, new_cap * sizeof(size_t));
    size_t mask = new_cap - 1u;
    for (size_t i = 0u; i < s->ct_cache_count; i++) {
        size_t slot = (size_t)(s->ct_cache[i].hash & (uint64_t)mask);
        while (nb[slot] != 0u) {
            slot = (slot + 1u) & mask;
        }
        nb[slot] = i + 1u;
    }
    s->ct_cache_buckets = nb;
    s->ct_cache_bucket_cap = new_cap;
    return true;
}

static bool ct_val_eq(const CtVal *a, const CtVal *b);

static size_t ct_cache_find(const Sema *s,
                            const CevFnDecl *fn,
                            const CtVal *args,
                            size_t arg_count,
                            uint64_t hash) {
    if (s->ct_cache_bucket_cap == 0u || s->ct_cache_buckets == NULL) {
        return SIZE_MAX;
    }
    size_t mask = s->ct_cache_bucket_cap - 1u;
    size_t slot = (size_t)(hash & (uint64_t)mask);
    while (s->ct_cache_buckets[slot] != 0u) {
        size_t idx = s->ct_cache_buckets[slot] - 1u;
        const CtFnCacheEntry *ent = &s->ct_cache[idx];
        if (ent->hash == hash && ent->fn == fn && ent->arg_count == arg_count) {
            bool match = true;
            for (size_t k = 0u; k < arg_count; k++) {
                if (!ct_val_eq(&ent->args[k], &args[k])) {
                    match = false;
                    break;
                }
            }
            if (match) return idx;
        }
        slot = (slot + 1u) & mask;
    }
    return SIZE_MAX;
}

static bool ct_cache_insert_bucket(Sema *s, size_t cache_idx, uint64_t hash) {
    if (s->ct_cache_bucket_cap == 0u) {
        return ct_cache_rehash(s, 64u);
    }
    if ((s->ct_cache_count + 1u) * 2u > s->ct_cache_bucket_cap) {
        if (s->ct_cache_bucket_cap > (SIZE_MAX / 2u) / sizeof(size_t)) {
            s->diags->oom = true;
            return false;
        }
        return ct_cache_rehash(s, s->ct_cache_bucket_cap * 2u);
    }
    size_t mask = s->ct_cache_bucket_cap - 1u;
    size_t slot = (size_t)(hash & (uint64_t)mask);
    while (s->ct_cache_buckets[slot] != 0u) {
        slot = (slot + 1u) & mask;
    }
    s->ct_cache_buckets[slot] = cache_idx + 1u;
    return true;
}

static bool ct_val_eq(const CtVal *a, const CtVal *b) {
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case CTV_NONE:
        return true;
    case CTV_TYPE:
        return same_base_type(a->type_val, b->type_val, true);
    case CTV_INT:
        if (!same_base_type(a->ty, b->ty, false)) return false;
        return a->is_signed ? (a->i64 == b->i64) : (a->u64 == b->u64);
    case CTV_BOOL:
        return a->bval == b->bval;
    case CTV_STR:
        return a->slen == b->slen &&
               (a->slen == 0u || memcmp(a->sbytes, b->sbytes, a->slen) == 0);
    }
    return false;
}

static bool ct_coerce_val(Sema *s, CtVal *val, SemaType *target, CevSpan span) {
    if (target == NULL) return false;
    if (target->kind == STY_TYPE) {
        if (val->kind != CTV_TYPE || val->type_val == NULL) {
            cev_diag_errorf(s->diags, span, "expected compile-time 'type', got '%s'",
                            val->ty != NULL ? type_str(s, val->ty) : "<none>");
            return false;
        }
        val->ty = s->ty_type;
        return true;
    }
    if (target->kind == STY_BOOL) {
        if (val->kind != CTV_BOOL) {
            cev_diag_errorf(s->diags, span, "expected 'bool' in comptime expression, got '%s'",
                            val->ty != NULL ? type_str(s, val->ty) : "<none>");
            return false;
        }
        val->ty = s->ty_bool;
        return true;
    }
    if (target->kind == STY_STR) {
        if (val->kind != CTV_STR) {
            cev_diag_errorf(s->diags, span, "expected 'str' in comptime expression, got '%s'",
                            val->ty != NULL ? type_str(s, val->ty) : "<none>");
            return false;
        }
        val->ty = s->ty_str;
        return true;
    }
    if (target->kind == STY_INT) {
        if (val->kind != CTV_INT) {
            cev_diag_errorf(s->diags, span, "expected integer '%s' in comptime expression, got '%s'",
                            type_str(s, target),
                            val->ty != NULL ? type_str(s, val->ty) : "<none>");
            return false;
        }
        if (val->ty != NULL && val->ty->kind == STY_INT) {
            if (!same_base_type(val->ty, target, false)) {
                cev_diag_errorf(s->diags, span,
                                "type mismatch in comptime expression: expected '%s', got '%s'",
                                type_str(s, target), type_str(s, val->ty));
                return false;
            }
            return true;
        }
        /* Untyped integer literal -> check exact range for target integer type. */
        int64_t min_s = 0, max_s = 0;
        uint64_t max_u = 0u;
        int_type_bounds(target, &min_s, &max_s, &max_u);
        if (target->as.int_ty.is_signed) {
            if (val->is_signed) {
                if (val->i64 < min_s || val->i64 > max_s) {
                    cev_diag_errorf(s->diags, span, "integer value out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                val->u64 = (uint64_t)val->i64;
            } else {
                if (val->u64 > (uint64_t)max_s) {
                    cev_diag_errorf(s->diags, span, "integer value out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                val->i64 = (int64_t)val->u64;
                val->is_signed = true;
            }
        } else {
            if (val->is_signed) {
                if (val->i64 < 0 || (uint64_t)val->i64 > max_u) {
                    cev_diag_errorf(s->diags, span, "integer value out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                val->u64 = (uint64_t)val->i64;
                val->is_signed = false;
            } else {
                if (val->u64 > max_u) {
                    cev_diag_errorf(s->diags, span, "integer value out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                val->i64 = (int64_t)val->u64;
            }
        }
        val->ty = target;
        return true;
    }
    cev_diag_errorf(s->diags, span, "unsupported comptime value type '%s'", type_str(s, target));
    return false;
}

static bool ct_finalize_default(Sema *s, CtVal *val, CevSpan span) {
    if (val->kind == CTV_INT && (val->ty == NULL || val->ty->kind == STY_UNTYPED_INT ||
                                 val->ty->kind == STY_UNTYPED_CHAR)) {
        return ct_coerce_val(s, val, s->ty_i32, span);
    }
    return true;
}

static bool ct_eval_expr(Sema *s, CtEvalCtx *ctx, const CevExpr *e, SemaType *hint, CtVal *out);
static bool ct_eval_stmt(Sema *s, CtEvalCtx *ctx, const CevStmt *st);

static bool eval_global_const_ct(Sema *s, CevGlobalDecl *gd, CevSpan use_span, CtVal *out) {
    if (!gd->is_const || gd->init == NULL) {
        cev_diag_errorf(s->diags, use_span,
                        "global '%.*s' is not a compile-time constant",
                        (int)gd->name.len, gd->name.ptr);
        return false;
    }
    size_t gidx = SIZE_MAX;
    for (size_t i = 0u; i < s->prog->global_count; i++) {
        if (s->prog->globals[i] == gd) {
            gidx = i;
            break;
        }
    }
    if (gidx == SIZE_MAX || s->global_ct_state == NULL) return false;
    if (s->global_ct_state[gidx] == 2u) {
        *out = s->global_ct_vals[gidx];
        return true;
    }
    if (s->global_ct_state[gidx] == 3u) {
        return false;
    }
    if (s->global_ct_state[gidx] == 1u) {
        cev_diag_errorf(s->diags, use_span,
                        "cyclic compile-time constant global '%.*s'",
                        (int)gd->name.len, gd->name.ptr);
        return false;
    }
    s->global_ct_state[gidx] = 1u;
    uint32_t saved_pkg = s->cur_pkg_id;
    uint32_t saved_file = s->cur_file_id;
    CtEvalCtx *saved_ctx = s->ct_ctx;
    if (saved_ctx == NULL) {
        s->ct_steps = 0u;
        s->ct_step_limit_hit = false;
    }
    s->cur_pkg_id = gd->pkg_id;
    s->cur_file_id = gd->file_id;

    CtEvalCtx tmp_ctx;
    memset(&tmp_ctx, 0, sizeof(tmp_ctx));
    tmp_ctx.depth = (saved_ctx != NULL) ? saved_ctx->depth : 0u;
    s->ct_ctx = &tmp_ctx;

    SemaType *hint = gd->resolved_type;
    if (hint == NULL && gd->type != NULL) {
        hint = resolve_type(s, gd->type);
    }
    CtVal res;
    memset(&res, 0, sizeof(res));
    bool ok = ct_eval_expr(s, &tmp_ctx, gd->init, hint, &res);
    if (ok && hint != NULL) {
        ok = ct_coerce_val(s, &res, hint, gd->init->span);
    } else if (ok) {
        ok = ct_finalize_default(s, &res, gd->init->span);
    }
    s->cur_pkg_id = saved_pkg;
    s->cur_file_id = saved_file;
    s->ct_ctx = saved_ctx;
    if (!ok) {
        s->global_ct_state[gidx] = 3u;
        return false;
    }
    s->global_ct_vals[gidx] = res;
    s->global_ct_state[gidx] = 2u;
    *out = res;
    return true;
}

static bool ct_eval_type_arg_as_type(Sema *s, const CevExpr *arg, SemaType **out_ty) {
    if (arg == NULL) return false;
    if (arg->kind == EXPR_TYPE_ARG) {
        SemaType *rt = resolve_type(s, arg->as.type_query.type);
        if (rt == NULL) return false;
        *out_ty = rt;
        return true;
    }
    if (arg->kind == EXPR_IDENT) {
        CevType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = TY_NAMED;
        tmp.span = arg->span;
        tmp.as.named.name = arg->as.ident.name;
        SemaType *rt = resolve_type(s, &tmp);
        if (rt == NULL) return false;
        *out_ty = rt;
        return true;
    }
    if (arg->kind == EXPR_POSTFIX_FIELD && arg->as.field.target->kind == EXPR_IDENT) {
        CevType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = TY_NAMED;
        tmp.span = arg->span;
        tmp.as.named.pkg_alias = arg->as.field.target->as.ident.name;
        tmp.as.named.name = arg->as.field.field;
        SemaType *rt = resolve_type(s, &tmp);
        if (rt == NULL) return false;
        *out_ty = rt;
        return true;
    }
    if (arg->kind == EXPR_CALL) {
        const CevExpr *callee = arg->as.call.callee;
        CevType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = TY_CALL;
        tmp.span = arg->span;
        tmp.as.call.args = arg->as.call.args;
        tmp.as.call.arg_count = arg->as.call.arg_count;
        if (callee->kind == EXPR_IDENT) {
            tmp.as.call.name = callee->as.ident.name;
        } else if (callee->kind == EXPR_POSTFIX_FIELD && callee->as.field.target->kind == EXPR_IDENT) {
            tmp.as.call.pkg_alias = callee->as.field.target->as.ident.name;
            tmp.as.call.name = callee->as.field.field;
        } else {
            cev_diag_errorf(s->diags, arg->span, "expected compile-time type argument");
            return false;
        }
        SemaType *rt = resolve_type(s, &tmp);
        if (rt == NULL) return false;
        *out_ty = rt;
        return true;
    }
    if (arg->kind == EXPR_TUPLE_LIT) {
        if (arg->as.tuple_lit.elem_count == 0u) {
            *out_ty = s->ty_void;
            return true;
        }
        SemaType **elems = cev_arena_alloc(
            s->arena, arg->as.tuple_lit.elem_count * sizeof(SemaType *), sizeof(void *));
        if (elems == NULL) {
            s->diags->oom = true;
            return false;
        }
        for (size_t i = 0u; i < arg->as.tuple_lit.elem_count; i++) {
            if (!ct_eval_type_arg_as_type(s, arg->as.tuple_lit.elems[i], &elems[i])) {
                return false;
            }
        }
        SemaType *tup = make_type(s, STY_TUPLE);
        if (tup == NULL) return false;
        tup->as.tuple.elems = elems;
        tup->as.tuple.elem_count = arg->as.tuple_lit.elem_count;
        *out_ty = tup;
        return true;
    }
    cev_diag_errorf(s->diags, arg->span, "expected compile-time type argument");
    return false;
}

static bool ct_eval_type_arg_as_val(Sema *s, CtEvalCtx *ctx, const CevType *ty, SemaType *hint, CtVal *out) {
    if (ty->kind == TY_NAMED) {
        if (ty->as.named.pkg_alias.len == 0u) {
            if (ctx != NULL) {
                CtLocal *lv = ct_lookup_var(ctx->scope, ty->as.named.name);
                if (lv != NULL) {
                    *out = lv->val;
                    return true;
                }
            }
            CevGlobalDecl *gd = lookup_global(s, ty->as.named.name);
            if (gd != NULL) {
                return eval_global_const_ct(s, gd, ty->span, out);
            }
        } else {
            uint32_t tpkg = 0u;
            if (!resolve_import_alias(s, ty->as.named.pkg_alias, &tpkg)) {
                cev_diag_errorf(s->diags, ty->span, "unknown package alias '%.*s'",
                                (int)ty->as.named.pkg_alias.len, ty->as.named.pkg_alias.ptr);
                return false;
            }
            CevGlobalDecl *gd = lookup_global_in_pkg(s, tpkg, ty->as.named.name);
            if (gd != NULL) {
                if (tpkg != s->cur_pkg_id && !gd->is_pub) {
                    CevStr pn = pkg_display_name(s, tpkg);
                    cev_diag_errorf(s->diags, ty->span,
                                    "cannot access private global '%.*s' from package '%.*s'",
                                    (int)gd->name.len, gd->name.ptr, (int)pn.len, pn.ptr);
                    return false;
                }
                return eval_global_const_ct(s, gd, ty->span, out);
            }
        }
        cev_diag_errorf(s->diags, ty->span,
                        "expected compile-time value%s%s, got type or unknown symbol '%.*s'",
                        hint != NULL ? " of type " : "",
                        hint != NULL ? type_str(s, hint) : "",
                        (int)ty->as.named.name.len, ty->as.named.name.ptr);
        return false;
    }
    if (ty->kind == TY_CALL) {
        CevFnDecl *fn = NULL;
        if (ty->as.call.pkg_alias.len > 0u) {
            uint32_t tpkg = 0u;
            if (!resolve_import_alias(s, ty->as.call.pkg_alias, &tpkg)) {
                cev_diag_errorf(s->diags, ty->span, "unknown package alias '%.*s'",
                                (int)ty->as.call.pkg_alias.len, ty->as.call.pkg_alias.ptr);
                return false;
            }
            fn = lookup_fn_in_pkg(s, tpkg, ty->as.call.name);
            if (fn != NULL && tpkg != s->cur_pkg_id && !fn->is_pub) {
                CevStr pn = pkg_display_name(s, tpkg);
                cev_diag_errorf(s->diags, ty->span,
                                "cannot access private comptime function '%.*s' from package '%.*s'",
                                (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
                return false;
            }
        } else {
            fn = lookup_fn(s, ty->as.call.name);
        }
        if (fn == NULL || !fn->is_comptime) {
            cev_diag_errorf(s->diags, ty->span,
                            "'%.*s' is not a 'comptime fn'",
                            (int)ty->as.call.name.len, ty->as.call.name.ptr);
            return false;
        }
        return eval_comptime_fn_call(s, fn, ty->as.call.args, ty->as.call.arg_count, ty->span, out);
    }
    cev_diag_errorf(s->diags, ty->span, "expected compile-time value, got type expression");
    return false;
}

static bool ct_eval_int_binop(Sema *s,
                              CevTokenKind op,
                              CtVal lhs,
                              CtVal rhs,
                              CevSpan span,
                              CtVal *out) {
    SemaType *ty = NULL;
    if (lhs.ty != NULL && lhs.ty->kind == STY_INT) {
        ty = lhs.ty;
    } else if (rhs.ty != NULL && rhs.ty->kind == STY_INT) {
        ty = rhs.ty;
    } else {
        ty = s->ty_i64;
    }
    if (!ct_coerce_val(s, &lhs, ty, span) || !ct_coerce_val(s, &rhs, ty, span)) {
        return false;
    }
    uint8_t bits = ty->as.int_ty.is_size ? 64u : ty->as.int_ty.bits;
    bool is_signed = ty->as.int_ty.is_signed;
    int64_t min_s = 0, max_s = 0;
    uint64_t max_u = 0u;
    int_type_bounds(ty, &min_s, &max_s, &max_u);
    uint64_t mask = (bits == 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);

    if (op == TOK_EQ_EQ || op == TOK_NEQ || op == TOK_LT || op == TOK_LE ||
        op == TOK_GT || op == TOK_GE) {
        bool res = false;
        if (is_signed) {
            if (op == TOK_EQ_EQ) res = lhs.i64 == rhs.i64;
            else if (op == TOK_NEQ) res = lhs.i64 != rhs.i64;
            else if (op == TOK_LT) res = lhs.i64 < rhs.i64;
            else if (op == TOK_LE) res = lhs.i64 <= rhs.i64;
            else if (op == TOK_GT) res = lhs.i64 > rhs.i64;
            else res = lhs.i64 >= rhs.i64;
        } else {
            if (op == TOK_EQ_EQ) res = lhs.u64 == rhs.u64;
            else if (op == TOK_NEQ) res = lhs.u64 != rhs.u64;
            else if (op == TOK_LT) res = lhs.u64 < rhs.u64;
            else if (op == TOK_LE) res = lhs.u64 <= rhs.u64;
            else if (op == TOK_GT) res = lhs.u64 > rhs.u64;
            else res = lhs.u64 >= rhs.u64;
        }
        memset(out, 0, sizeof(*out));
        out->kind = CTV_BOOL;
        out->ty = s->ty_bool;
        out->bval = res;
        return true;
    }

    int64_t rs = 0;
    uint64_t ru = 0u;
    switch (op) {
    case TOK_PLUS:
        if (is_signed) {
            if ((rhs.i64 > 0 && lhs.i64 > max_s - rhs.i64) ||
                (rhs.i64 < 0 && lhs.i64 < min_s - rhs.i64)) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime addition");
                return false;
            }
            rs = (int64_t)((uint64_t)lhs.i64 + (uint64_t)rhs.i64);
            ru = (uint64_t)rs;
        } else {
            if (lhs.u64 > max_u - rhs.u64) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime addition");
                return false;
            }
            ru = lhs.u64 + rhs.u64;
            rs = (int64_t)ru;
        }
        break;
    case TOK_MINUS:
        if (is_signed) {
            if ((rhs.i64 > 0 && lhs.i64 < min_s + rhs.i64) ||
                (rhs.i64 < 0 && lhs.i64 > max_s + rhs.i64)) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime subtraction");
                return false;
            }
            rs = (int64_t)((uint64_t)lhs.i64 - (uint64_t)rhs.i64);
            ru = (uint64_t)rs;
        } else {
            if (lhs.u64 < rhs.u64) {
                cev_diag_errorf(s->diags, span, "integer underflow in comptime subtraction");
                return false;
            }
            ru = lhs.u64 - rhs.u64;
            rs = (int64_t)ru;
        }
        break;
    case TOK_STAR:
        if (is_signed) {
            uint64_t ua = lhs.i64 < 0 ? (0ULL - (uint64_t)lhs.i64) : (uint64_t)lhs.i64;
            uint64_t ub = rhs.i64 < 0 ? (0ULL - (uint64_t)rhs.i64) : (uint64_t)rhs.i64;
            bool neg = (lhs.i64 < 0) != (rhs.i64 < 0);
            uint64_t lim = neg ? (0ULL - (uint64_t)min_s) : (uint64_t)max_s;
            if (ua != 0u && ub != 0u && ua > lim / ub) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime multiplication");
                return false;
            }
            uint64_t prod = ua * ub;
            rs = neg ? (int64_t)(0ULL - prod) : (int64_t)prod;
            ru = (uint64_t)rs;
        } else {
            if (rhs.u64 != 0u && lhs.u64 > max_u / rhs.u64) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime multiplication");
                return false;
            }
            ru = lhs.u64 * rhs.u64;
            rs = (int64_t)ru;
        }
        break;
    case TOK_SLASH:
        if (is_signed) {
            if (rhs.i64 == 0) {
                cev_diag_errorf(s->diags, span, "division by zero in comptime expression");
                return false;
            }
            if (lhs.i64 == min_s && rhs.i64 == -1) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime division");
                return false;
            }
            rs = lhs.i64 / rhs.i64;
            ru = (uint64_t)rs;
        } else {
            if (rhs.u64 == 0u) {
                cev_diag_errorf(s->diags, span, "division by zero in comptime expression");
                return false;
            }
            ru = lhs.u64 / rhs.u64;
            rs = (int64_t)ru;
        }
        break;
    case TOK_PERCENT:
        if (is_signed) {
            if (rhs.i64 == 0) {
                cev_diag_errorf(s->diags, span, "modulo by zero in comptime expression");
                return false;
            }
            if (lhs.i64 == min_s && rhs.i64 == -1) {
                cev_diag_errorf(s->diags, span, "integer overflow in comptime modulo");
                return false;
            }
            rs = lhs.i64 % rhs.i64;
            ru = (uint64_t)rs;
        } else {
            if (rhs.u64 == 0u) {
                cev_diag_errorf(s->diags, span, "modulo by zero in comptime expression");
                return false;
            }
            ru = lhs.u64 % rhs.u64;
            rs = (int64_t)ru;
        }
        break;
    case TOK_PLUS_WRAP:
    case TOK_MINUS_WRAP:
    case TOK_STAR_WRAP: {
        uint64_t raw = (op == TOK_PLUS_WRAP)
                           ? ((lhs.u64 + rhs.u64) & mask)
                           : ((op == TOK_MINUS_WRAP) ? ((lhs.u64 - rhs.u64) & mask)
                                                     : ((lhs.u64 * rhs.u64) & mask));
        if (is_signed && bits < 64u && (raw & (1ULL << (bits - 1u))) != 0u) {
            rs = (int64_t)(raw | ~mask);
            ru = (uint64_t)rs;
        } else {
            ru = raw;
            rs = (int64_t)raw;
        }
        break;
    }
    case TOK_AMP:
        ru = (lhs.u64 & rhs.u64) & mask;
        rs = (is_signed && bits < 64u && (ru & (1ULL << (bits - 1u))) != 0u)
                 ? (int64_t)(ru | ~mask)
                 : (int64_t)ru;
        break;
    case TOK_PIPE:
        ru = (lhs.u64 | rhs.u64) & mask;
        rs = (is_signed && bits < 64u && (ru & (1ULL << (bits - 1u))) != 0u)
                 ? (int64_t)(ru | ~mask)
                 : (int64_t)ru;
        break;
    case TOK_CARET:
        ru = (lhs.u64 ^ rhs.u64) & mask;
        rs = (is_signed && bits < 64u && (ru & (1ULL << (bits - 1u))) != 0u)
                 ? (int64_t)(ru | ~mask)
                 : (int64_t)ru;
        break;
    case TOK_SHL:
        if (is_signed && rhs.i64 < 0) {
            cev_diag_errorf(s->diags, span, "negative shift count in comptime expression");
            return false;
        }
        if (rhs.u64 >= (uint64_t)bits) {
            cev_diag_errorf(s->diags, span, "shift count out of range in comptime expression");
            return false;
        }
        ru = (lhs.u64 << rhs.u64) & mask;
        rs = (is_signed && bits < 64u && (ru & (1ULL << (bits - 1u))) != 0u)
                 ? (int64_t)(ru | ~mask)
                 : (int64_t)ru;
        break;
    case TOK_SHR:
        if (is_signed && rhs.i64 < 0) {
            cev_diag_errorf(s->diags, span, "negative shift count in comptime expression");
            return false;
        }
        if (rhs.u64 >= (uint64_t)bits) {
            cev_diag_errorf(s->diags, span, "shift count out of range in comptime expression");
            return false;
        }
        if (is_signed) {
            rs = (lhs.i64 < 0)
                     ? (int64_t)(~((~(uint64_t)lhs.i64) >> rhs.u64))
                     : (int64_t)((uint64_t)lhs.i64 >> rhs.u64);
            ru = (uint64_t)rs;
        } else {
            ru = (lhs.u64 & mask) >> rhs.u64;
            rs = (int64_t)ru;
        }
        break;
    default:
        cev_diag_errorf(s->diags, span, "unsupported operator '%s' in comptime expression",
                        cev_token_kind_name(op));
        return false;
    }

    memset(out, 0, sizeof(*out));
    out->kind = CTV_INT;
    out->ty = ty;
    out->is_signed = is_signed;
    out->i64 = rs;
    out->u64 = ru;
    return true;
}

static CevStr ct_format_inst_name(Sema *s, const CtEvalCtx *ctx, bool is_aux) {
    CevBuf b;
    cev_buf_init(&b, s->arena);
    if (ctx != NULL && ctx->fn != NULL) {
        cev_buf_put_str(&b, ctx->fn->name);
        if (ctx->has_active_cache && ctx->active_cache_idx < s->ct_cache_count) {
            const CtFnCacheEntry *ent = &s->ct_cache[ctx->active_cache_idx];
            cev_buf_putc(&b, '(');
            for (size_t i = 0u; i < ent->arg_count; i++) {
                if (i > 0u) cev_buf_puts(&b, ", ");
                const CtVal *a = &ent->args[i];
                if (a->kind == CTV_TYPE) {
                    cev_buf_puts(&b, type_str(s, a->type_val));
                } else if (a->kind == CTV_INT) {
                    if (a->is_signed) cev_buf_printf(&b, "%lld", (long long)a->i64);
                    else cev_buf_printf(&b, "%llu", (unsigned long long)a->u64);
                } else if (a->kind == CTV_BOOL) {
                    cev_buf_puts(&b, a->bval ? "true" : "false");
                } else if (a->kind == CTV_STR) {
                    cev_buf_putc(&b, '"');
                    cev_buf_put_str(&b, cev_str_from((const char *)a->sbytes, a->slen));
                    cev_buf_putc(&b, '"');
                }
            }
            cev_buf_putc(&b, ')');
        }
    } else {
        cev_buf_puts(&b, "__ct");
    }
    if (is_aux && ctx != NULL) {
        cev_buf_printf(&b, ".__emit_%zu", ctx->aux_emit_ordinal);
    }
    if (b.oom) {
        s->diags->oom = true;
        return cev_str_from("__ct", 4u);
    }
    return cev_buf_finish(&b);
}

static CevStr ct_make_link_name(Sema *s, const CtEvalCtx *ctx) {
    char buf[96];
    CevStr fn_nm = (ctx != NULL && ctx->fn != NULL) ? ctx->fn->name : cev_str_from("anon", 4u);
    int n = snprintf(buf, sizeof(buf), "__cev_ct_%zu_%.*s",
                     s->next_ct_decl_id++, (int)fn_nm.len, fn_nm.ptr);
    if (n <= 0) return cev_str_from("__cev_ct", 8u);
    char *copy = cev_arena_alloc(s->arena, (size_t)n + 1u, 1u);
    if (copy == NULL) {
        s->diags->oom = true;
        return cev_str_from("__cev_ct", 8u);
    }
    memcpy(copy, buf, (size_t)n + 1u);
    return cev_str_from(copy, (size_t)n);
}

static bool ct_emit_struct(Sema *s, CtEvalCtx *ctx, const CevExpr *e, CtVal *out) {
    if (ctx == NULL || ctx->fn == NULL) {
        cev_diag_errorf(s->diags, e->span, "'@emit struct' is only allowed inside 'comptime fn'");
        return false;
    }
    bool is_tail = ctx->in_tail_return && ctx->has_active_cache &&
                   ctx->active_cache_idx < s->ct_cache_count;
    CevStructDecl *sd = cev_arena_alloc(s->arena, sizeof(CevStructDecl), sizeof(void *));
    if (sd == NULL) {
        s->diags->oom = true;
        ctx->failed = true;
        return false;
    }
    memset(sd, 0, sizeof(*sd));
    sd->name = ct_format_inst_name(s, ctx, !is_tail);
    if (!is_tail) ctx->aux_emit_ordinal++;
    sd->link_name = ct_make_link_name(s, ctx);
    sd->pkg_id = ctx->fn->pkg_id;
    sd->file_id = ctx->fn->file_id;
    sd->is_pub = ctx->fn->is_pub;
    sd->field_count = e->as.emit_struct.field_count;
    sd->span = e->span;
    if (sd->field_count > 0u) {
        sd->fields = cev_arena_alloc(s->arena, sd->field_count * sizeof(CevStructField), sizeof(void *));
        if (sd->fields == NULL) {
            s->diags->oom = true;
            ctx->failed = true;
            return false;
        }
        memcpy(sd->fields, e->as.emit_struct.fields, sd->field_count * sizeof(CevStructField));
        for (size_t j = 0u; j < sd->field_count; j++) {
            sd->fields[j].resolved_type = NULL;
        }
    }

    SemaType *st = make_type(s, STY_STRUCT);
    if (st == NULL) {
        ctx->failed = true;
        return false;
    }
    st->as.strct.decl = sd;
    sd->resolved_type = st;

    size_t new_count = s->prog->struct_count + 1u;
    CevStructDecl **next_structs = cev_arena_alloc(
        s->arena, new_count * sizeof(CevStructDecl *), sizeof(void *));
    if (next_structs == NULL) {
        s->diags->oom = true;
        ctx->failed = true;
        return false;
    }
    if (s->prog->struct_count > 0u) {
        memcpy(next_structs, s->prog->structs, s->prog->struct_count * sizeof(CevStructDecl *));
    }
    next_structs[s->prog->struct_count] = sd;
    s->prog->structs = next_structs;
    s->prog->struct_count = new_count;

    CtVal tv;
    memset(&tv, 0, sizeof(tv));
    tv.kind = CTV_TYPE;
    tv.ty = s->ty_type;
    tv.type_val = st;

    /* Pre-register shell in cache slot on tail return so recursive Node(T) resolves cleanly. */
    if (is_tail) {
        s->ct_cache[ctx->active_cache_idx].state = 2u; /* SHELL_READY */
        s->ct_cache[ctx->active_cache_idx].result = tv;
    }

    bool saved_tail = ctx->in_tail_return;
    ctx->in_tail_return = false;
    for (size_t j = 0u; j < sd->field_count; j++) {
        for (size_t k = 0u; k < j; k++) {
            if (cev_str_eq(sd->fields[k].name, sd->fields[j].name)) {
                cev_diag_errorf_note(s->diags, sd->fields[j].span, sd->fields[k].span,
                                     "previous field here",
                                     "duplicate field '%.*s' in struct '%.*s'",
                                     (int)sd->fields[j].name.len, sd->fields[j].name.ptr,
                                     (int)sd->name.len, sd->name.ptr);
                sd->layout_state = 3u;
                sd->layout_err = (uint8_t)CEV_LAYOUT_ERR_INVALID;
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            }
        }
        SemaType *ft = resolve_type(s, sd->fields[j].type);
        if (ft == NULL) {
            sd->layout_state = 3u;
            sd->layout_err = (uint8_t)CEV_LAYOUT_ERR_INVALID;
            ctx->failed = true;
            ctx->in_tail_return = saved_tail;
            return false;
        }
        if (ft->kind == STY_VOID) {
            cev_diag_errorf(s->diags, sd->fields[j].span, "struct field cannot have type 'void'");
            sd->layout_state = 3u;
            sd->layout_err = (uint8_t)CEV_LAYOUT_ERR_INVALID;
            ctx->failed = true;
            ctx->in_tail_return = saved_tail;
            return false;
        }
        sd->fields[j].resolved_type = ft;
    }
    ctx->in_tail_return = saved_tail;
    *out = tv;
    return true;
}

static bool ct_emit_enum(Sema *s, CtEvalCtx *ctx, const CevExpr *e, CtVal *out) {
    if (ctx == NULL || ctx->fn == NULL) {
        cev_diag_errorf(s->diags, e->span, "'@emit enum' is only allowed inside 'comptime fn'");
        return false;
    }
    bool is_tail = ctx->in_tail_return && ctx->has_active_cache &&
                   ctx->active_cache_idx < s->ct_cache_count;
    CevEnumDecl *ed = cev_arena_alloc(s->arena, sizeof(CevEnumDecl), sizeof(void *));
    if (ed == NULL) {
        s->diags->oom = true;
        ctx->failed = true;
        return false;
    }
    memset(ed, 0, sizeof(*ed));
    ed->name = ct_format_inst_name(s, ctx, !is_tail);
    if (!is_tail) ctx->aux_emit_ordinal++;
    ed->link_name = ct_make_link_name(s, ctx);
    ed->pkg_id = ctx->fn->pkg_id;
    ed->file_id = ctx->fn->file_id;
    ed->is_pub = ctx->fn->is_pub;
    ed->tag_type = e->as.emit_enum.tag_type;
    ed->variant_count = e->as.emit_enum.variant_count;
    ed->span = e->span;
    if (ed->variant_count > 0u) {
        ed->variants = cev_arena_alloc(s->arena, ed->variant_count * sizeof(CevEnumVariant), sizeof(void *));
        if (ed->variants == NULL) {
            s->diags->oom = true;
            ctx->failed = true;
            return false;
        }
        memcpy(ed->variants, e->as.emit_enum.variants, ed->variant_count * sizeof(CevEnumVariant));
        for (size_t j = 0u; j < ed->variant_count; j++) {
            ed->variants[j].resolved_payload = NULL;
        }
    }

    SemaType *et = make_type(s, STY_ENUM);
    if (et == NULL) {
        ctx->failed = true;
        return false;
    }
    et->as.enm.decl = ed;
    ed->resolved_type = et;

    size_t new_count = s->prog->enum_count + 1u;
    CevEnumDecl **next_enums = cev_arena_alloc(
        s->arena, new_count * sizeof(CevEnumDecl *), sizeof(void *));
    if (next_enums == NULL) {
        s->diags->oom = true;
        ctx->failed = true;
        return false;
    }
    if (s->prog->enum_count > 0u) {
        memcpy(next_enums, s->prog->enums, s->prog->enum_count * sizeof(CevEnumDecl *));
    }
    next_enums[s->prog->enum_count] = ed;
    s->prog->enums = next_enums;
    s->prog->enum_count = new_count;

    CtVal tv;
    memset(&tv, 0, sizeof(tv));
    tv.kind = CTV_TYPE;
    tv.ty = s->ty_type;
    tv.type_val = et;

    if (is_tail) {
        s->ct_cache[ctx->active_cache_idx].state = 2u; /* SHELL_READY */
        s->ct_cache[ctx->active_cache_idx].result = tv;
    }

    ed->layout_state = 3u;
    ed->layout_err = (uint8_t)CEV_LAYOUT_ERR_INVALID;
    bool saved_tail = ctx->in_tail_return;
    ctx->in_tail_return = false;
    if (ed->tag_type == NULL) {
        ed->resolved_tag_type = s->ty_u32;
    } else {
        SemaType *rt = resolve_type(s, ed->tag_type);
        if (rt == NULL) {
            ctx->failed = true;
            ctx->in_tail_return = saved_tail;
            return false;
        }
        if (rt->kind != STY_INT || rt->is_const) {
            cev_diag_errorf(s->diags, ed->tag_type->span,
                            "enum tag type must be a non-const integer type, got '%s'",
                            type_str(s, rt));
            ctx->failed = true;
            ctx->in_tail_return = saved_tail;
            return false;
        }
        ed->resolved_tag_type = rt;
    }

    int64_t min_s = 0, max_s = 0;
    uint64_t max_u = 0u;
    int_type_bounds(ed->resolved_tag_type, &min_s, &max_s, &max_u);
    (void)min_s;
    bool is_signed_tag = ed->resolved_tag_type->as.int_ty.is_signed;
    bool have_prev = false;
    int64_t prev_s = 0;
    uint64_t prev_u = 0u;
    ed->has_payload = false;

    for (size_t j = 0u; j < ed->variant_count; j++) {
        CevEnumVariant *v = &ed->variants[j];
        for (size_t k = 0u; k < j; k++) {
            if (cev_str_eq(ed->variants[k].name, v->name)) {
                cev_diag_errorf_note(s->diags, v->span, ed->variants[k].span,
                                     "previous variant here",
                                     "duplicate variant '%.*s' in enum '%.*s'",
                                     (int)v->name.len, v->name.ptr,
                                     (int)ed->name.len, ed->name.ptr);
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            }
        }
        if (v->payload_type != NULL) {
            SemaType *pt = resolve_type(s, v->payload_type);
            if (pt == NULL) {
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            }
            if (pt->kind == STY_VOID) {
                cev_diag_errorf(s->diags, v->span, "enum variant payload cannot have type 'void'");
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            }
            v->resolved_payload = pt;
            ed->has_payload = true;
        }
        if (v->tag_expr != NULL) {
            if (!int_literal_fits(v->tag_expr->as.num_lit.text,
                                  v->tag_expr->as.num_lit.is_neg,
                                  ed->resolved_tag_type)) {
                cev_diag_errorf(s->diags, v->tag_expr->span,
                                "enum tag value out of range for '%s'",
                                type_str(s, ed->resolved_tag_type));
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            }
            extract_int_pat_value(v->tag_expr, ed->resolved_tag_type,
                                  &v->tag_signed, &v->tag_unsigned);
        } else if (is_signed_tag) {
            if (!have_prev) v->tag_signed = 0;
            else if (prev_s == max_s) {
                cev_diag_errorf(s->diags, v->span, "enum tag value overflows '%s'",
                                type_str(s, ed->resolved_tag_type));
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            } else {
                v->tag_signed = prev_s + 1;
            }
        } else {
            if (!have_prev) v->tag_unsigned = 0u;
            else if (prev_u == max_u) {
                cev_diag_errorf(s->diags, v->span, "enum tag value overflows '%s'",
                                type_str(s, ed->resolved_tag_type));
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            } else {
                v->tag_unsigned = prev_u + 1u;
            }
        }
        prev_s = v->tag_signed;
        prev_u = v->tag_unsigned;
        have_prev = true;
        for (size_t k = 0u; k < j; k++) {
            bool dup = is_signed_tag
                           ? (ed->variants[k].tag_signed == v->tag_signed)
                           : (ed->variants[k].tag_unsigned == v->tag_unsigned);
            if (dup) {
                cev_diag_errorf_note(s->diags, v->span, ed->variants[k].span,
                                     "previous variant with same tag value here",
                                     "duplicate enum tag value for variant '%.*s'",
                                     (int)v->name.len, v->name.ptr);
                ctx->failed = true;
                ctx->in_tail_return = saved_tail;
                return false;
            }
        }
    }
    ed->layout_state = 0u;
    ed->layout_err = 0u;
    ctx->in_tail_return = saved_tail;
    *out = tv;
    return true;
}

static bool ct_eval_expr(Sema *s, CtEvalCtx *ctx, const CevExpr *e, SemaType *hint, CtVal *out) {
    if (e == NULL || (ctx != NULL && ctx->failed)) return false;
    if (!ct_step(s, ctx, e->span)) return false;
    memset(out, 0, sizeof(*out));

    switch (e->kind) {
    case EXPR_INT: {
        uint64_t mag = 0u;
        if (!parse_u64_literal(e->as.num_lit.text, &mag)) {
            cev_diag_errorf(s->diags, e->span, "integer literal out of 64-bit range");
            return false;
        }
        out->kind = CTV_INT;
        out->ty = s->ty_untyped_int;
        if (e->as.num_lit.is_neg) {
            if (mag > (uint64_t)INT64_MAX + 1ULL) {
                cev_diag_errorf(s->diags, e->span, "negative integer literal out of i64 range");
                return false;
            }
            out->is_signed = true;
            out->i64 = (mag == (uint64_t)INT64_MAX + 1ULL) ? INT64_MIN : -(int64_t)mag;
            out->u64 = (uint64_t)out->i64;
        } else {
            out->is_signed = false;
            out->u64 = mag;
            out->i64 = (int64_t)mag;
        }
        return true;
    }
    case EXPR_CHAR:
        out->kind = CTV_INT;
        out->ty = s->ty_untyped_char;
        out->is_signed = false;
        out->u64 = (uint64_t)e->as.char_lit.value;
        out->i64 = (int64_t)e->as.char_lit.value;
        return true;
    case EXPR_BOOL:
        out->kind = CTV_BOOL;
        out->ty = s->ty_bool;
        out->bval = e->as.bool_lit.value;
        return true;
    case EXPR_STR:
        out->kind = CTV_STR;
        out->ty = s->ty_str;
        out->sbytes = e->as.str_lit.bytes;
        out->slen = e->as.str_lit.byte_len;
        return true;
    case EXPR_TYPE_ARG: {
        if (hint != NULL && hint->kind != STY_TYPE) {
            return ct_eval_type_arg_as_val(s, ctx, e->as.type_query.type, hint, out);
        }
        SemaType *rt = resolve_type(s, e->as.type_query.type);
        if (rt == NULL) return false;
        out->kind = CTV_TYPE;
        out->ty = s->ty_type;
        out->type_val = rt;
        return true;
    }
    case EXPR_EMIT_STRUCT:
        return ct_emit_struct(s, ctx, e, out);
    case EXPR_EMIT_ENUM:
        return ct_emit_enum(s, ctx, e, out);
    case EXPR_IDENT: {
        CevStr nm = e->as.ident.name;
        if (ctx != NULL) {
            CtLocal *lv = ct_lookup_var(ctx->scope, nm);
            if (lv != NULL) {
                *out = lv->val;
                return true;
            }
        }
        CevGlobalDecl *gd = lookup_global(s, nm);
        if (gd != NULL) {
            return eval_global_const_ct(s, gd, e->span, out);
        }
        /* Allow builtin/named type identifiers as comptime type expressions. */
        CevType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = TY_NAMED;
        tmp.span = e->span;
        tmp.as.named.name = nm;
        SemaType *rt = resolve_type(s, &tmp);
        if (rt != NULL) {
            out->kind = CTV_TYPE;
            out->ty = s->ty_type;
            out->type_val = rt;
            return true;
        }
        return false;
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.target->kind == EXPR_IDENT) {
            uint32_t tpkg = 0u;
            if (resolve_import_alias(s, e->as.field.target->as.ident.name, &tpkg)) {
                CevGlobalDecl *gd = lookup_global_in_pkg(s, tpkg, e->as.field.field);
                if (gd != NULL) {
                    if (tpkg != s->cur_pkg_id && !gd->is_pub) {
                        CevStr pn = pkg_display_name(s, tpkg);
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot access private global '%.*s' from package '%.*s'",
                                        (int)gd->name.len, gd->name.ptr, (int)pn.len, pn.ptr);
                        return false;
                    }
                    return eval_global_const_ct(s, gd, e->span, out);
                }
                CevType tmp;
                memset(&tmp, 0, sizeof(tmp));
                tmp.kind = TY_NAMED;
                tmp.span = e->span;
                tmp.as.named.pkg_alias = e->as.field.target->as.ident.name;
                tmp.as.named.name = e->as.field.field;
                SemaType *rt = resolve_type(s, &tmp);
                if (rt != NULL) {
                    out->kind = CTV_TYPE;
                    out->ty = s->ty_type;
                    out->type_val = rt;
                    return true;
                }
                return false;
            }
        }
        cev_diag_errorf(s->diags, e->span, "unsupported field expression in comptime evaluation");
        return false;
    }
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN: {
        SemaType *qt = resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return false;
        CevTypeLayout qlo = { 0u, 1u };
        CevLayoutStatus qst = cev_type_layout(qt, &s->arena->allocator, &qlo);
        if (qst == CEV_LAYOUT_ERR_OOM) {
            s->diags->oom = true;
            return false;
        }
        if (qst != CEV_LAYOUT_OK) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot evaluate layout of '%s' in comptime expression (%s)",
                            type_str(s, qt), cev_layout_status_name(qst));
            return false;
        }
        uint64_t val = (e->kind == EXPR_TYPE_SIZE) ? qlo.size : qlo.align;
        out->kind = CTV_INT;
        out->ty = s->ty_usize;
        out->is_signed = false;
        out->u64 = val;
        out->i64 = (int64_t)val;
        return true;
    }
    case EXPR_POSTFIX_CAST: {
        SemaType *dst = resolve_type(s, e->as.cast.type);
        if (dst == NULL) return false;
        CtVal src;
        if (!ct_eval_expr(s, ctx, e->as.cast.target, dst, &src)) return false;
        if (dst->kind != STY_INT || src.kind != CTV_INT) {
            cev_diag_errorf(s->diags, e->span,
                            "comptime '.@cast' only supports integer-to-integer casts");
            return false;
        }
        uint8_t bits = dst->as.int_ty.is_size ? 64u : dst->as.int_ty.bits;
        uint64_t mask = (bits == 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
        uint64_t raw = src.u64 & mask;
        out->kind = CTV_INT;
        out->ty = dst;
        out->is_signed = dst->as.int_ty.is_signed;
        if (out->is_signed && bits < 64u && (raw & (1ULL << (bits - 1u))) != 0u) {
            out->i64 = (int64_t)(raw | ~mask);
            out->u64 = (uint64_t)out->i64;
        } else {
            out->u64 = raw;
            out->i64 = (int64_t)raw;
        }
        return true;
    }
    case EXPR_BUILTIN_CALL: {
        CevStr bn = e->as.builtin.name;
        if (cev_str_eq_cstr(bn, "@compile_error")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@compile_error' expects 1 string argument, got %zu",
                                e->as.builtin.arg_count);
                if (ctx != NULL) ctx->failed = true;
                return false;
            }
            CtVal mv;
            if (!ct_eval_expr(s, ctx, e->as.builtin.args[0], s->ty_str, &mv)) {
                if (ctx != NULL) ctx->failed = true;
                return false;
            }
            if (mv.kind != CTV_STR) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "'@compile_error' argument must be a compile-time 'str'");
                if (ctx != NULL) ctx->failed = true;
                return false;
            }
            cev_diag_errorf(s->diags, e->span, "compile error: %.*s",
                            (int)mv.slen, (const char *)mv.sbytes);
            if (ctx != NULL) ctx->failed = true;
            return false;
        }
        if (cev_str_eq_cstr(bn, "@not")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span, "'@not' expects 1 argument");
                return false;
            }
            CtVal v;
            if (!ct_eval_expr(s, ctx, e->as.builtin.args[0], s->ty_bool, &v)) return false;
            if (v.kind != CTV_BOOL) {
                cev_diag_errorf(s->diags, e->span, "'@not' expects 'bool'");
                return false;
            }
            out->kind = CTV_BOOL;
            out->ty = s->ty_bool;
            out->bval = !v.bval;
            return true;
        }
        if (cev_str_eq_cstr(bn, "@neg")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span, "'@neg' expects 1 argument");
                return false;
            }
            CtVal v;
            if (!ct_eval_expr(s, ctx, e->as.builtin.args[0], hint, &v)) return false;
            if (v.kind != CTV_INT) {
                cev_diag_errorf(s->diags, e->span, "'@neg' expects an integer");
                return false;
            }
            if (v.ty == NULL || v.ty->kind != STY_INT) {
                if (hint != NULL && hint->kind == STY_INT) {
                    if (!ct_coerce_val(s, &v, hint, e->span)) return false;
                } else {
                    if (!ct_coerce_val(s, &v, s->ty_i64, e->span)) return false;
                }
            }
            if (!v.is_signed) {
                cev_diag_errorf(s->diags, e->span, "cannot negate unsigned integer in comptime expression");
                return false;
            }
            int64_t min_s = 0, max_s = 0;
            uint64_t max_u = 0u;
            int_type_bounds(v.ty, &min_s, &max_s, &max_u);
            if (v.i64 == min_s) {
                cev_diag_errorf(s->diags, e->span, "integer overflow in comptime '@neg'");
                return false;
            }
            out->kind = CTV_INT;
            out->ty = v.ty;
            out->is_signed = true;
            out->i64 = -v.i64;
            out->u64 = (uint64_t)out->i64;
            return true;
        }
        if (cev_str_eq_cstr(bn, "@bnot")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span, "'@bnot' expects 1 argument");
                return false;
            }
            CtVal v;
            if (!ct_eval_expr(s, ctx, e->as.builtin.args[0], hint, &v)) return false;
            if (v.kind != CTV_INT) {
                cev_diag_errorf(s->diags, e->span, "'@bnot' expects an integer");
                return false;
            }
            if (v.ty == NULL || v.ty->kind != STY_INT) {
                if (!ct_coerce_val(s, &v, (hint != NULL && hint->kind == STY_INT) ? hint : s->ty_usize, e->span)) {
                    return false;
                }
            }
            uint8_t bits = v.ty->as.int_ty.is_size ? 64u : v.ty->as.int_ty.bits;
            uint64_t mask = (bits == 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
            uint64_t raw = (~v.u64) & mask;
            out->kind = CTV_INT;
            out->ty = v.ty;
            out->is_signed = v.is_signed;
            if (v.is_signed && bits < 64u && (raw & (1ULL << (bits - 1u))) != 0u) {
                out->i64 = (int64_t)(raw | ~mask);
                out->u64 = (uint64_t)out->i64;
            } else {
                out->u64 = raw;
                out->i64 = (int64_t)raw;
            }
            return true;
        }
        cev_diag_errorf(s->diags, e->span,
                        "builtin '%.*s' is not supported in 'comptime fn' evaluation",
                        (int)bn.len, bn.ptr);
        return false;
    }
    case EXPR_BINARY: {
        CevTokenKind op = e->as.binary.op;
        if (op == TOK_AND_AND || op == TOK_OR_OR) {
            CtVal lv;
            if (!ct_eval_expr(s, ctx, e->as.binary.lhs, s->ty_bool, &lv)) return false;
            if (lv.kind != CTV_BOOL) {
                cev_diag_errorf(s->diags, e->as.binary.lhs->span, "expected 'bool' operand");
                return false;
            }
            if (op == TOK_AND_AND && !lv.bval) {
                *out = lv;
                return true;
            }
            if (op == TOK_OR_OR && lv.bval) {
                *out = lv;
                return true;
            }
            CtVal rv;
            if (!ct_eval_expr(s, ctx, e->as.binary.rhs, s->ty_bool, &rv)) return false;
            if (rv.kind != CTV_BOOL) {
                cev_diag_errorf(s->diags, e->as.binary.rhs->span, "expected 'bool' operand");
                return false;
            }
            *out = rv;
            return true;
        }
        CtVal lv, rv;
        SemaType *op_hint = (op == TOK_EQ_EQ || op == TOK_NEQ || op == TOK_LT ||
                             op == TOK_LE || op == TOK_GT || op == TOK_GE)
                                ? NULL
                                : hint;
        if (!ct_eval_expr(s, ctx, e->as.binary.lhs, op_hint, &lv)) return false;
        SemaType *rhs_hint = (lv.kind == CTV_INT && lv.ty != NULL && lv.ty->kind == STY_INT)
                                 ? lv.ty
                                 : op_hint;
        if (!ct_eval_expr(s, ctx, e->as.binary.rhs, rhs_hint, &rv)) return false;
        if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
            (lv.kind == CTV_BOOL || lv.kind == CTV_TYPE || lv.kind == CTV_STR)) {
            if (lv.kind != rv.kind) {
                cev_diag_errorf(s->diags, e->span, "incompatible types in comptime comparison");
                return false;
            }
            bool eq = ct_val_eq(&lv, &rv);
            out->kind = CTV_BOOL;
            out->ty = s->ty_bool;
            out->bval = (op == TOK_EQ_EQ) ? eq : !eq;
            return true;
        }
        if (lv.kind != CTV_INT || rv.kind != CTV_INT) {
            cev_diag_errorf(s->diags, e->span, "expected integer operands in comptime binary expression");
            return false;
        }
        if (lv.ty != NULL && lv.ty->kind == STY_UNTYPED_INT &&
            rv.ty != NULL && rv.ty->kind == STY_UNTYPED_INT &&
            op_hint != NULL && op_hint->kind == STY_INT) {
            if (!ct_coerce_val(s, &lv, op_hint, e->as.binary.lhs->span)) return false;
        }
        return ct_eval_int_binop(s, op, lv, rv, e->span, out);
    }
    case EXPR_IF: {
        CtVal cv;
        if (!ct_eval_expr(s, ctx, e->as.if_expr.cond, s->ty_bool, &cv)) return false;
        if (cv.kind != CTV_BOOL) {
            cev_diag_errorf(s->diags, e->as.if_expr.cond->span, "'if' condition must be 'bool'");
            return false;
        }
        if (cv.bval) {
            return ct_eval_expr(s, ctx, e->as.if_expr.then_branch, hint, out);
        }
        if (e->as.if_expr.else_branch != NULL) {
            return ct_eval_expr(s, ctx, e->as.if_expr.else_branch, hint, out);
        }
        out->kind = CTV_NONE;
        out->ty = s->ty_void;
        return true;
    }
    case EXPR_BLOCK: {
        if (ctx == NULL) {
            cev_diag_errorf(s->diags, e->span, "block expression requires a comptime function context");
            return false;
        }
        if (!ct_push_scope(s, ctx)) return false;
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            if (!ct_eval_stmt(s, ctx, e->as.block.stmts[i])) {
                ct_pop_scope(ctx);
                return false;
            }
            if (ctx->has_return || ctx->has_break || ctx->has_continue) {
                break;
            }
        }
        ct_pop_scope(ctx);
        out->kind = CTV_NONE;
        out->ty = s->ty_void;
        return true;
    }
    case EXPR_SWITCH: {
        CtVal cv;
        if (!ct_eval_expr(s, ctx, e->as.switch_expr.cond, NULL, &cv)) return false;
        const CevSwitchArm *matched = NULL;
        for (size_t ai = 0u; ai < e->as.switch_expr.arm_count && matched == NULL; ai++) {
            const CevSwitchArm *arm = &e->as.switch_expr.arms[ai];
            if (arm->is_else) {
                matched = arm;
                break;
            }
            for (size_t pi = 0u; pi < arm->pat_count; pi++) {
                const CevSwitchPat *pat = &arm->pats[pi];
                if (pat->kind != SPAT_EXPR || pat->lit_expr == NULL) continue;
                CtVal pv;
                if (!ct_eval_expr(s, ctx, pat->lit_expr, cv.ty, &pv)) return false;
                if (cv.kind == CTV_INT && pv.kind == CTV_INT) {
                    SemaType *cty = (cv.ty != NULL && cv.ty->kind == STY_INT) ? cv.ty : s->ty_i64;
                    CtVal c1 = cv, c2 = pv;
                    if (ct_coerce_val(s, &c1, cty, pat->span) && ct_coerce_val(s, &c2, cty, pat->span) &&
                        ct_val_eq(&c1, &c2)) {
                        matched = arm;
                        break;
                    }
                } else if (ct_val_eq(&cv, &pv)) {
                    matched = arm;
                    break;
                }
            }
        }
        if (matched == NULL) {
            cev_diag_errorf(s->diags, e->span, "non-exhaustive 'switch' in comptime evaluation");
            return false;
        }
        return ct_eval_expr(s, ctx, matched->body, hint, out);
    }
    case EXPR_CALL: {
        const CevExpr *callee = e->as.call.callee;
        CevFnDecl *fn = NULL;
        if (callee->kind == EXPR_IDENT) {
            fn = lookup_fn(s, callee->as.ident.name);
        } else if (callee->kind == EXPR_POSTFIX_FIELD && callee->as.field.target->kind == EXPR_IDENT) {
            uint32_t tpkg = 0u;
            if (!resolve_import_alias(s, callee->as.field.target->as.ident.name, &tpkg)) {
                cev_diag_errorf(s->diags, callee->span, "unknown package alias '%.*s'",
                                (int)callee->as.field.target->as.ident.name.len,
                                callee->as.field.target->as.ident.name.ptr);
                return false;
            }
            fn = lookup_fn_in_pkg(s, tpkg, callee->as.field.field);
            if (fn != NULL && tpkg != s->cur_pkg_id && !fn->is_pub) {
                CevStr pn = pkg_display_name(s, tpkg);
                cev_diag_errorf(s->diags, callee->span,
                                "cannot access private comptime function '%.*s' from package '%.*s'",
                                (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
                return false;
            }
        }
        if (fn == NULL || !fn->is_comptime) {
            cev_diag_errorf(s->diags, e->span,
                            "only 'comptime fn' calls are allowed inside compile-time type/length expressions");
            return false;
        }
        return eval_comptime_fn_call(s, fn, e->as.call.args, e->as.call.arg_count, e->span, out);
    }
    default:
        cev_diag_errorf(s->diags, e->span, "unsupported expression in 'comptime fn' evaluation");
        return false;
    }
}

static bool ct_eval_stmt(Sema *s, CtEvalCtx *ctx, const CevStmt *st) {
    if (st == NULL || ctx->failed) return false;
    if (!ct_step(s, ctx, st->span)) return false;

    switch (st->kind) {
    case STMT_VAR: {
        SemaType *ann = NULL;
        if (st->as.var_decl.type != NULL) {
            bool saved_allow = s->allow_type_type;
            s->allow_type_type = true;
            ann = resolve_type(s, st->as.var_decl.type);
            s->allow_type_type = saved_allow;
            if (ann == NULL) {
                ctx->failed = true;
                return false;
            }
            if (!ct_type_is_supported_val(ann)) {
                cev_diag_errorf(s->diags, st->span,
                                "unsupported local type '%s' inside 'comptime fn'",
                                type_str(s, ann));
                ctx->failed = true;
                return false;
            }
        }
        if (st->as.var_decl.init == NULL) {
            cev_diag_errorf(s->diags, st->span,
                            "local variable '%.*s' inside 'comptime fn' requires an initializer",
                            (int)st->as.var_decl.name.len, st->as.var_decl.name.ptr);
            ctx->failed = true;
            return false;
        }
        CtVal val;
        if (!ct_eval_expr(s, ctx, st->as.var_decl.init, ann, &val)) {
            ctx->failed = true;
            return false;
        }
        if (ann != NULL) {
            if (!ct_coerce_val(s, &val, ann, st->as.var_decl.init->span)) {
                ctx->failed = true;
                return false;
            }
        } else if (!ct_finalize_default(s, &val, st->as.var_decl.init->span)) {
            ctx->failed = true;
            return false;
        }
        return ct_declare_var(s, ctx, st->as.var_decl.name, st->as.var_decl.is_const, val, st->span);
    }
    case STMT_ASSIGN: {
        if (st->as.assign.lhs->kind != EXPR_IDENT) {
            cev_diag_errorf(s->diags, st->as.assign.lhs->span,
                            "unsupported assignment target in 'comptime fn'");
            ctx->failed = true;
            return false;
        }
        CtLocal *lv = ct_lookup_var(ctx->scope, st->as.assign.lhs->as.ident.name);
        if (lv == NULL) {
            cev_diag_errorf(s->diags, st->as.assign.lhs->span,
                            "use of undeclared comptime variable '%.*s'",
                            (int)st->as.assign.lhs->as.ident.name.len,
                            st->as.assign.lhs->as.ident.name.ptr);
            ctx->failed = true;
            return false;
        }
        if (lv->is_const) {
            cev_diag_errorf(s->diags, st->span, "cannot assign to 'const' comptime variable '%.*s'",
                            (int)lv->name.len, lv->name.ptr);
            ctx->failed = true;
            return false;
        }
        CtVal rv;
        if (!ct_eval_expr(s, ctx, st->as.assign.rhs, lv->val.ty, &rv)) {
            ctx->failed = true;
            return false;
        }
        if (st->as.assign.op == TOK_ASSIGN) {
            if (!ct_coerce_val(s, &rv, lv->val.ty, st->as.assign.rhs->span)) {
                ctx->failed = true;
                return false;
            }
            lv->val = rv;
            return true;
        }
        CtVal combined;
        if (!ct_eval_int_binop(s, st->as.assign.op, lv->val, rv, st->span, &combined)) {
            ctx->failed = true;
            return false;
        }
        lv->val = combined;
        return true;
    }
    case STMT_RETURN: {
        if (st->as.ret.value == NULL) {
            cev_diag_errorf(s->diags, st->span, "'comptime fn' must return a value");
            ctx->failed = true;
            return false;
        }
        bool saved_tail = ctx->in_tail_return;
        ctx->in_tail_return = true;
        CtVal rv;
        bool ok = ct_eval_expr(s, ctx, st->as.ret.value, ctx->fn->resolved_ret_type, &rv);
        ctx->in_tail_return = saved_tail;
        if (!ok) {
            ctx->failed = true;
            return false;
        }
        if (!ct_coerce_val(s, &rv, ctx->fn->resolved_ret_type, st->as.ret.value->span)) {
            ctx->failed = true;
            return false;
        }
        ctx->has_return = true;
        ctx->ret_val = rv;
        return true;
    }
    case STMT_WHILE: {
        for (;;) {
            if (!ct_step(s, ctx, st->span)) return false;
            CtVal cv;
            if (!ct_eval_expr(s, ctx, st->as.while_stmt.cond, s->ty_bool, &cv)) {
                ctx->failed = true;
                return false;
            }
            if (cv.kind != CTV_BOOL) {
                cev_diag_errorf(s->diags, st->as.while_stmt.cond->span, "'while' condition must be 'bool'");
                ctx->failed = true;
                return false;
            }
            if (!cv.bval) break;
            CtVal dummy;
            if (!ct_eval_expr(s, ctx, st->as.while_stmt.body, NULL, &dummy)) {
                ctx->failed = true;
                return false;
            }
            if (ctx->has_return) break;
            if (ctx->has_break) {
                if (!ctx->has_target_label ||
                    (st->as.while_stmt.has_label && cev_str_eq(st->as.while_stmt.label, ctx->target_label))) {
                    ctx->has_break = false;
                    ctx->has_target_label = false;
                }
                break;
            }
            if (ctx->has_continue) {
                if (!ctx->has_target_label ||
                    (st->as.while_stmt.has_label && cev_str_eq(st->as.while_stmt.label, ctx->target_label))) {
                    ctx->has_continue = false;
                    ctx->has_target_label = false;
                    continue;
                }
                break;
            }
        }
        return true;
    }
    case STMT_FOR: {
        if (!st->as.for_stmt.is_range) {
            cev_diag_errorf(s->diags, st->span,
                            "Step 3C-2 'comptime fn' supports integer range 'for' loops (slice/field unrolling is Step 3C-3)");
            ctx->failed = true;
            return false;
        }
        CtVal lo, hi;
        if (!ct_eval_expr(s, ctx, st->as.for_stmt.range_lo, NULL, &lo) ||
            !ct_eval_expr(s, ctx, st->as.for_stmt.range_hi, lo.ty, &hi)) {
            ctx->failed = true;
            return false;
        }
        SemaType *rty = (lo.ty != NULL && lo.ty->kind == STY_INT)
                            ? lo.ty
                            : ((hi.ty != NULL && hi.ty->kind == STY_INT) ? hi.ty : s->ty_i32);
        if (!ct_coerce_val(s, &lo, rty, st->as.for_stmt.range_lo->span) ||
            !ct_coerce_val(s, &hi, rty, st->as.for_stmt.range_hi->span)) {
            ctx->failed = true;
            return false;
        }
        bool is_s = rty->as.int_ty.is_signed;
        bool inc = st->as.for_stmt.range_inclusive;
        CtVal cur = lo;
        for (;;) {
            bool cond = false;
            if (is_s) cond = inc ? (cur.i64 <= hi.i64) : (cur.i64 < hi.i64);
            else cond = inc ? (cur.u64 <= hi.u64) : (cur.u64 < hi.u64);
            if (!cond) break;
            if (!ct_step(s, ctx, st->span)) return false;
            if (!ct_push_scope(s, ctx)) return false;
            if (!st->as.for_stmt.val_is_discard) {
                if (!ct_declare_var(s, ctx, st->as.for_stmt.val_name, true, cur, st->as.for_stmt.val_span)) {
                    ct_pop_scope(ctx);
                    return false;
                }
            }
            CtVal dummy;
            bool ok = ct_eval_expr(s, ctx, st->as.for_stmt.body, NULL, &dummy);
            ct_pop_scope(ctx);
            if (!ok) {
                ctx->failed = true;
                return false;
            }
            if (ctx->has_return) break;
            if (ctx->has_break) {
                if (!ctx->has_target_label ||
                    (st->as.for_stmt.has_label && cev_str_eq(st->as.for_stmt.label, ctx->target_label))) {
                    ctx->has_break = false;
                    ctx->has_target_label = false;
                }
                break;
            }
            if (ctx->has_continue) {
                if (!ctx->has_target_label ||
                    (st->as.for_stmt.has_label && cev_str_eq(st->as.for_stmt.label, ctx->target_label))) {
                    ctx->has_continue = false;
                    ctx->has_target_label = false;
                } else {
                    break;
                }
            }
            /* Overflow-proof termination at inclusive end (safe at T::MAX). */
            if (inc && (is_s ? (cur.i64 == hi.i64) : (cur.u64 == hi.u64))) {
                break;
            }
            if (is_s) {
                cur.i64 = (int64_t)((uint64_t)cur.i64 + 1ULL);
                cur.u64 = (uint64_t)cur.i64;
            } else {
                cur.u64 += 1ULL;
                cur.i64 = (int64_t)cur.u64;
            }
        }
        return true;
    }
    case STMT_BREAK:
        ctx->has_break = true;
        ctx->has_target_label = st->as.brk.has_label;
        ctx->target_label = st->as.brk.label;
        return true;
    case STMT_CONTINUE:
        ctx->has_continue = true;
        ctx->has_target_label = st->as.cont.has_label;
        ctx->target_label = st->as.cont.label;
        return true;
    case STMT_EXPR: {
        CtVal dummy;
        if (!ct_eval_expr(s, ctx, st->as.expr_stmt.expr, NULL, &dummy)) {
            ctx->failed = true;
            return false;
        }
        return true;
    }
    default:
        cev_diag_errorf(s->diags, st->span, "unsupported statement inside 'comptime fn'");
        ctx->failed = true;
        return false;
    }
}

static bool eval_comptime_fn_call(Sema *s,
                                  CevFnDecl *fn,
                                  CevExpr **args,
                                  size_t arg_count,
                                  CevSpan call_span,
                                  CtVal *out_val) {
    if (fn == NULL || !fn->is_comptime) return false;
    if (s->ct_ctx == NULL) {
        s->ct_steps = 0u;
        s->ct_step_limit_hit = false;
    }
    if (!ct_step(s, s->ct_ctx, call_span)) return false;
    if (arg_count != fn->param_count) {
        cev_diag_errorf(s->diags, call_span,
                        "comptime function '%.*s' expects %zu argument(s), got %zu",
                        (int)fn->name.len, fn->name.ptr, fn->param_count, arg_count);
        return false;
    }
    size_t cur_depth = (s->ct_ctx != NULL) ? s->ct_ctx->depth : 0u;
    if (cur_depth >= CEV_CT_FN_MAX_DEPTH) {
        cev_diag_errorf(s->diags, call_span,
                        "comptime function recursion depth exceeded (%u)",
                        (unsigned)CEV_CT_FN_MAX_DEPTH);
        return false;
    }

    CtVal *eval_args = NULL;
    if (arg_count > 0u) {
        eval_args = cev_arena_alloc(s->arena, arg_count * sizeof(CtVal), sizeof(void *));
        if (eval_args == NULL) {
            s->diags->oom = true;
            return false;
        }
    }
    for (size_t i = 0u; i < arg_count; i++) {
        SemaType *pty = fn->params[i].resolved_type;
        if (pty == NULL) return false;
        memset(&eval_args[i], 0, sizeof(CtVal));
        if (pty->kind == STY_TYPE) {
            SemaType *at = NULL;
            if (!ct_eval_type_arg_as_type(s, args[i], &at)) return false;
            eval_args[i].kind = CTV_TYPE;
            eval_args[i].ty = s->ty_type;
            eval_args[i].type_val = at;
        } else {
            if (!ct_eval_expr(s, s->ct_ctx, args[i], pty, &eval_args[i])) return false;
            if (!ct_coerce_val(s, &eval_args[i], pty, args[i]->span)) return false;
        }
    }

    /* O(1) hash-indexed deduplication cache lookup by (defining fn_decl, canonical args). */
    uint64_t key_hash = ct_hash_key(fn, eval_args, arg_count);
    size_t hit_idx = ct_cache_find(s, fn, eval_args, arg_count, key_hash);
    if (hit_idx != SIZE_MAX) {
        const CtFnCacheEntry *ent = &s->ct_cache[hit_idx];
        if (ent->state == 1u) {
            cev_diag_errorf(s->diags, call_span,
                            "cyclic comptime function evaluation: '%.*s(...)'",
                            (int)fn->name.len, fn->name.ptr);
            return false;
        }
        if (ent->state == 4u) {
            /* Prior evaluation failed with a root-cause diagnostic; suppress bogus cascade. */
            return false;
        }
        *out_val = ent->result;
        return true;
    }

    if (s->ct_cache_count == s->ct_cache_cap) {
        size_t ncap = s->ct_cache_cap == 0u ? 16u : s->ct_cache_cap * 2u;
        CtFnCacheEntry *nc = cev_arena_alloc(s->arena, ncap * sizeof(CtFnCacheEntry), sizeof(void *));
        if (nc == NULL) {
            s->diags->oom = true;
            return false;
        }
        if (s->ct_cache_count > 0u) {
            memcpy(nc, s->ct_cache, s->ct_cache_count * sizeof(CtFnCacheEntry));
        }
        s->ct_cache = nc;
        s->ct_cache_cap = ncap;
    }
    size_t cache_idx = s->ct_cache_count++;
    s->ct_cache[cache_idx].fn = fn;
    s->ct_cache[cache_idx].args = eval_args;
    s->ct_cache[cache_idx].arg_count = arg_count;
    s->ct_cache[cache_idx].hash = key_hash;
    s->ct_cache[cache_idx].state = 1u; /* EVALUATING */
    memset(&s->ct_cache[cache_idx].result, 0, sizeof(CtVal));
    if (!ct_cache_insert_bucket(s, cache_idx, key_hash)) {
        return false;
    }

    /* Switch to defining package/file scope (hygienic evaluation). */
    uint32_t saved_pkg = s->cur_pkg_id;
    uint32_t saved_file = s->cur_file_id;
    CtEvalCtx *saved_ctx = s->ct_ctx;
    bool saved_allow = s->allow_type_type;

    CtEvalCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.fn = fn;
    ctx.depth = cur_depth + 1u;
    ctx.active_cache_idx = cache_idx;
    ctx.has_active_cache = true;

    s->cur_pkg_id = fn->pkg_id;
    s->cur_file_id = fn->file_id;
    s->ct_ctx = &ctx;
    s->allow_type_type = false;

    bool ok = ct_push_scope(s, &ctx);
    for (size_t i = 0u; ok && i < arg_count; i++) {
        ok = ct_declare_var(s, &ctx, fn->params[i].name, true, eval_args[i], fn->params[i].span);
    }
    if (ok && fn->body != NULL) {
        for (size_t i = 0u; i < fn->body->as.block.stmt_count; i++) {
            if (!ct_eval_stmt(s, &ctx, fn->body->as.block.stmts[i])) {
                ok = false;
                break;
            }
            if (ctx.has_return) break;
        }
    }
    ct_pop_scope(&ctx);

    s->cur_pkg_id = saved_pkg;
    s->cur_file_id = saved_file;
    s->ct_ctx = saved_ctx;
    s->allow_type_type = saved_allow;

    if (!ok || ctx.failed) {
        s->ct_cache[cache_idx].state = 4u; /* FAILED */
        memset(&s->ct_cache[cache_idx].result, 0, sizeof(CtVal));
        return false;
    }
    if (!ctx.has_return) {
        cev_diag_errorf(s->diags, fn->span,
                        "comptime function '%.*s' exited without returning a value",
                        (int)fn->name.len, fn->name.ptr);
        s->ct_cache[cache_idx].state = 4u; /* FAILED */
        memset(&s->ct_cache[cache_idx].result, 0, sizeof(CtVal));
        return false;
    }

    s->ct_cache[cache_idx].state = 3u; /* DONE */
    s->ct_cache[cache_idx].result = ctx.ret_val;
    fn->used_in_comptime = true;
    *out_val = ctx.ret_val;
    return true;
}

static bool eval_comptime_usize(Sema *s, const CevExpr *e, uint64_t *out_val) {
    CtEvalCtx local_ctx;
    memset(&local_ctx, 0, sizeof(local_ctx));
    CtEvalCtx *saved_ctx = s->ct_ctx;
    if (saved_ctx == NULL) {
        s->ct_steps = 0u;
        s->ct_step_limit_hit = false;
        s->ct_ctx = &local_ctx;
    }
    CtEvalCtx *ctx = s->ct_ctx;
    CtVal v;
    bool ok = ct_eval_expr(s, ctx, e, s->ty_usize, &v);
    if (ok) ok = ct_coerce_val(s, &v, s->ty_usize, e->span);
    s->ct_ctx = saved_ctx;
    if (!ok) return false;
    *out_val = v.u64;
    return true;
}

static CevComptimeVal *ct_val_to_comptime_val(Sema *s, const CtVal *v) {
    CevComptimeVal *cv = cev_arena_alloc(s->arena, sizeof(CevComptimeVal), sizeof(void *));
    if (cv == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    memset(cv, 0, sizeof(*cv));
    cv->type = v->ty;
    if (v->kind == CTV_BOOL) {
        uint8_t *b = cev_arena_alloc(s->arena, 1u, 1u);
        if (b == NULL) { s->diags->oom = true; return NULL; }
        b[0] = v->bval ? 1u : 0u;
        cv->root.bytes = b;
        cv->root.size = 1u;
        cv->root.align = 1u;
        return cv;
    }
    if (v->kind == CTV_INT) {
        uint64_t nb = (uint64_t)(v->ty->as.int_ty.is_size ? 8u : (v->ty->as.int_ty.bits / 8u));
        uint8_t *b = cev_arena_alloc(s->arena, (size_t)nb, 8u);
        if (b == NULL) { s->diags->oom = true; return NULL; }
        uint64_t raw = v->is_signed ? (uint64_t)v->i64 : v->u64;
        for (uint64_t i = 0u; i < nb; i++) {
            b[i] = (uint8_t)((raw >> (i * 8u)) & 0xFFu);
        }
        cv->root.bytes = b;
        cv->root.size = nb;
        cv->root.align = nb;
        return cv;
    }
    if (v->kind == CTV_STR) {
        uint8_t *rb = cev_arena_alloc(s->arena, 16u, 8u);
        if (rb == NULL) { s->diags->oom = true; return NULL; }
        memset(rb, 0, 16u);
        uint64_t slen = (uint64_t)v->slen;
        for (uint64_t i = 0u; i < 8u; i++) {
            rb[8u + i] = (uint8_t)((slen >> (i * 8u)) & 0xFFu);
        }
        cv->root.bytes = rb;
        cv->root.size = 16u;
        cv->root.align = 8u;
        if (v->slen > 0u) {
            CevComptimeReloc *rel = cev_arena_alloc(s->arena, sizeof(CevComptimeReloc), sizeof(void *));
            if (rel == NULL) { s->diags->oom = true; return NULL; }
            memset(rel, 0, sizeof(*rel));
            rel->offset = 0u;
            rel->kind = CT_RELOC_CSTR;
            rel->str_bytes = v->sbytes;
            rel->str_len = v->slen;
            cv->root.relocs = rel;
            cv->root.reloc_count = 1u;
        }
        return cv;
    }
    return NULL;
}

static bool try_eval_comptime_type_call_expr(Sema *s, const CevExpr *e, SemaType **out_ty) {
    if (e == NULL || e->kind != EXPR_CALL) return false;
    const CevExpr *callee = e->as.call.callee;
    CevFnDecl *fn = NULL;
    if (callee->kind == EXPR_IDENT &&
        lookup_var(s, callee->as.ident.name) == NULL &&
        lookup_global(s, callee->as.ident.name) == NULL) {
        fn = lookup_fn(s, callee->as.ident.name);
    } else if (callee->kind == EXPR_POSTFIX_FIELD &&
               callee->as.field.target->kind == EXPR_IDENT &&
               lookup_var(s, callee->as.field.target->as.ident.name) == NULL &&
               lookup_global(s, callee->as.field.target->as.ident.name) == NULL &&
               lookup_fn(s, callee->as.field.target->as.ident.name) == NULL) {
        uint32_t tpkg = 0u;
        if (resolve_import_alias(s, callee->as.field.target->as.ident.name, &tpkg)) {
            fn = lookup_fn_in_pkg(s, tpkg, callee->as.field.field);
            if (fn != NULL && tpkg != s->cur_pkg_id && !fn->is_pub) {
                CevStr pn = pkg_display_name(s, tpkg);
                cev_diag_errorf(s->diags, callee->span,
                                "cannot access private comptime function '%.*s' from package '%.*s'",
                                (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
                return false;
            }
        }
    }
    if (fn == NULL || !fn->is_comptime) return false;
    if (fn->resolved_ret_type == NULL || fn->resolved_ret_type->kind != STY_TYPE) return false;
    CtVal res;
    if (!eval_comptime_fn_call(s, fn, e->as.call.args, e->as.call.arg_count, e->span, &res)) {
        return false;
    }
    if (res.kind != CTV_TYPE || res.type_val == NULL) return false;
    *out_ty = res.type_val;
    return true;
}

static bool coerce_expr(Sema *s, CevExpr *e, SemaType *target);

static bool coerce_block_values(Sema *s, TargetFrame *tf, SemaType *target) {
    for (size_t i = 0u; i < tf->break_val_count; i++) {
        if (!coerce_expr(s, tf->break_vals[i], target)) {
            return false;
        }
    }
    return true;
}

static bool coerce_block_breaks_in_stmt(Sema *s, CevStmt *st, size_t block_id, SemaType *target);

static bool coerce_block_breaks_in_expr(Sema *s, CevExpr *e, size_t block_id, SemaType *target) {
    if (e == NULL) return true;
    if (e->kind == EXPR_BLOCK) {
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            if (!coerce_block_breaks_in_stmt(s, e->as.block.stmts[i], block_id, target)) {
                return false;
            }
        }
        return true;
    }
    if (e->kind == EXPR_IF) {
        return coerce_block_breaks_in_expr(s, e->as.if_expr.then_branch, block_id, target) &&
               coerce_block_breaks_in_expr(s, e->as.if_expr.else_branch, block_id, target);
    }
    if (e->kind == EXPR_SWITCH) {
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            if (!coerce_block_breaks_in_expr(s, e->as.switch_expr.arms[i].body, block_id, target)) {
                return false;
            }
        }
        return true;
    }
    return true;
}

static bool coerce_block_breaks_in_stmt(Sema *s, CevStmt *st, size_t block_id, SemaType *target) {
    if (st == NULL) return true;
    if (st->kind == STMT_BREAK && st->as.brk.target_id == block_id && st->as.brk.value != NULL) {
        return coerce_expr(s, st->as.brk.value, target);
    }
    if (st->kind == STMT_WHILE) {
        return coerce_block_breaks_in_expr(s, st->as.while_stmt.body, block_id, target);
    }
    if (st->kind == STMT_FOR) {
        return coerce_block_breaks_in_expr(s, st->as.for_stmt.body, block_id, target);
    }
    if (st->kind == STMT_EXPR) {
        return coerce_block_breaks_in_expr(s, st->as.expr_stmt.expr, block_id, target);
    }
    return true;
}

static bool coerce_expr(Sema *s, CevExpr *e, SemaType *target) {
    if (e == NULL || e->sema_type == NULL || target == NULL) {
        return false;
    }

    if (e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@comptime") &&
        e->as.builtin.arg_count == 1u) {
        if (!coerce_expr(s, e->as.builtin.args[0], target)) {
            return false;
        }
        e->sema_type = e->as.builtin.args[0]->sema_type;
        return true;
    }

    if (e->kind == EXPR_ARRAY_LIT && e->sema_type->kind == STY_ARRAY &&
        is_untyped_kind(e->sema_type->as.array.elem->kind)) {
        if (target->kind != STY_ARRAY) {
            cev_diag_errorf(s->diags, e->span, "cannot assign array literal to '%s'",
                            type_str(s, target));
            return false;
        }
        if (e->as.array_lit.elem_count != target->as.array.len) {
            cev_diag_errorf(s->diags, e->span,
                            "array literal length %zu does not match expected length %llu",
                            e->as.array_lit.elem_count,
                            (unsigned long long)target->as.array.len);
            return false;
        }
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            if (!coerce_expr(s, e->as.array_lit.elems[i], target->as.array.elem)) {
                return false;
            }
        }
        e->sema_type = target;
        return true;
    }

    if (e->sema_type->kind == STY_UNTYPED_EMPTY_SLICE) {
        if (target->kind == STY_SLICE) {
            if (e->kind == EXPR_IF) {
                if (!coerce_expr(s, e->as.if_expr.then_branch, target) ||
                    (e->as.if_expr.else_branch != NULL &&
                     !coerce_expr(s, e->as.if_expr.else_branch, target))) {
                    return false;
                }
            } else if (e->kind == EXPR_BLOCK) {
                if (!coerce_block_breaks_in_expr(s, e, e->as.block.codegen_id, target)) {
                    return false;
                }
            } else if (e->kind == EXPR_SWITCH) {
                for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                    CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                    if (!arm->body_is_noreturn && !coerce_expr(s, arm->body, target)) {
                        return false;
                    }
                }
            }
            e->sema_type = target;
            return true;
        }
        cev_diag_errorf(s->diags, e->span,
                        "cannot assign empty slice literal '[]' to non-slice type '%s'",
                        type_str(s, target));
        return false;
    }

    if (e->sema_type->kind == STY_NULL) {
        if (target->kind == STY_OPT) {
            if (e->kind == EXPR_IF) {
                if (!coerce_expr(s, e->as.if_expr.then_branch, target) ||
                    (e->as.if_expr.else_branch != NULL &&
                     !coerce_expr(s, e->as.if_expr.else_branch, target))) {
                    return false;
                }
            } else if (e->kind == EXPR_BLOCK) {
                if (!coerce_block_breaks_in_expr(s, e, e->as.block.codegen_id, target)) {
                    return false;
                }
            } else if (e->kind == EXPR_SWITCH) {
                for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                    CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                    if (!arm->body_is_noreturn && !coerce_expr(s, arm->body, target)) {
                        return false;
                    }
                }
            }
            e->sema_type = target;
            return true;
        }
        if (target->kind == STY_PTR || target->kind == STY_FN || target->kind == STY_REENTRANT) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot assign 'null' to non-null type '%s'; use optional '?%s'",
                            type_str(s, target), type_str(s, target));
            return false;
        }
        cev_diag_errorf(s->diags, e->span, "cannot assign 'null' to non-optional type '%s'",
                        type_str(s, target));
        return false;
    }

    if (e->sema_type->kind == STY_UNTYPED_DOT_VARIANT) {
        if (e->kind == EXPR_POSTFIX_OK_OR) {
            if (target->kind != STY_ENUM || target->as.enm.decl == NULL ||
                !target->as.enm.decl->is_result) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot coerce '.@ok_or(...)' to non-result type '%s'",
                                type_str(s, target));
                return false;
            }
            SemaType *opt_inner = e->as.ok_or.target->sema_type->as.opt.inner;
            SemaType *want_ok = target->as.enm.decl->result_ok_type;
            if (want_ok->kind == STY_PTR && opt_inner->kind == STY_PTR) {
                if (!check_ptr_compat(s, want_ok->as.ptr.inner, opt_inner->as.ptr.inner, true, e->span)) {
                    return false;
                }
            } else if (!same_base_type(want_ok, opt_inner, false)) {
                cev_diag_errorf(s->diags, e->span,
                                "'.@ok_or' payload type '%s' does not match expected ok type '%s'",
                                type_str(s, opt_inner), type_str(s, want_ok));
                return false;
            }
            if (!coerce_expr(s, e->as.ok_or.err_expr, target->as.enm.decl->result_err_type)) {
                return false;
            }
            e->sema_type = target;
            return true;
        }
        if (target->kind == STY_OPT && target->as.opt.inner != NULL &&
            target->as.opt.inner->kind == STY_ENUM) {
            if (!coerce_expr(s, e, target->as.opt.inner)) {
                return false;
            }
            CevExpr *inner_e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
            if (inner_e == NULL) {
                s->diags->oom = true;
                return false;
            }
            *inner_e = *e;
            memset(e, 0, sizeof(CevExpr));
            e->kind = EXPR_OPT_LIFT;
            e->span = inner_e->span;
            e->as.unary.target = inner_e;
            e->sema_type = target;
            return true;
        }
        if (target->kind != STY_ENUM || target->as.enm.decl == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot coerce dot-variant expression to non-enum type '%s'",
                            type_str(s, target));
            return false;
        }
        if (e->kind == EXPR_IF) {
            if (!coerce_expr(s, e->as.if_expr.then_branch, target) ||
                (e->as.if_expr.else_branch != NULL &&
                 !coerce_expr(s, e->as.if_expr.else_branch, target))) {
                return false;
            }
            e->sema_type = target;
            return true;
        }
        if (e->kind == EXPR_BLOCK) {
            if (!coerce_block_breaks_in_expr(s, e, e->as.block.codegen_id, target)) {
                return false;
            }
            e->sema_type = target;
            return true;
        }
        if (e->kind == EXPR_SWITCH) {
            for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                if (!arm->body_is_noreturn && !coerce_expr(s, arm->body, target)) {
                    return false;
                }
            }
            e->sema_type = target;
            return true;
        }
        if (e->kind == EXPR_DOT_VARIANT) {
            CevEnumDecl *ed = target->as.enm.decl;
            size_t vidx = ed->variant_count;
            for (size_t i = 0u; i < ed->variant_count; i++) {
                if (cev_str_eq(ed->variants[i].name, e->as.dot_variant.variant_name)) {
                    vidx = i;
                    break;
                }
            }
            if (vidx == ed->variant_count) {
                cev_diag_errorf(s->diags, e->span,
                                "type '%s' has no variant '.%.*s'",
                                type_str(s, target),
                                (int)e->as.dot_variant.variant_name.len,
                                e->as.dot_variant.variant_name.ptr);
                return false;
            }
            CevEnumVariant *v = &ed->variants[vidx];
            if (v->resolved_payload == NULL) {
                if (e->as.dot_variant.has_arg) {
                    cev_diag_errorf(s->diags, e->span,
                                    "variant '.%.*s' of '%s' takes no payload",
                                    (int)v->name.len, v->name.ptr, type_str(s, target));
                    return false;
                }
            } else {
                if (!e->as.dot_variant.has_arg) {
                    cev_diag_errorf(s->diags, e->span,
                                    "variant '.%.*s' of '%s' requires a payload of type '%s'",
                                    (int)v->name.len, v->name.ptr, type_str(s, target),
                                    type_str(s, v->resolved_payload));
                    return false;
                }
                if (!coerce_expr(s, e->as.dot_variant.arg, v->resolved_payload)) {
                    return false;
                }
            }
            e->as.dot_variant.enum_decl = ed;
            e->as.dot_variant.variant_idx = vidx;
            e->sema_type = target;
            return true;
        }
        return false;
    }

    if (e->sema_type->kind == STY_UNTYPED_INT || e->sema_type->kind == STY_UNTYPED_CHAR) {
        bool is_char = (e->sema_type->kind == STY_UNTYPED_CHAR);
        if (target->kind == STY_INT) {
            if (e->kind == EXPR_INT) {
                if (!int_literal_fits(e->as.num_lit.text, e->as.num_lit.is_neg, target)) {
                    cev_diag_errorf(s->diags, e->span,
                                    "integer literal out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                e->sema_type = target;
                return true;
            }
            if (e->kind == EXPR_CHAR) {
                if (!uint64_fits_int((uint64_t)e->as.char_lit.value, false, target)) {
                    cev_diag_errorf(s->diags, e->span,
                                    "character literal out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                e->sema_type = target;
                return true;
            }
            if (e->kind == EXPR_BINARY) {
                if (!coerce_expr(s, e->as.binary.lhs, target) ||
                    !coerce_expr(s, e->as.binary.rhs, target)) {
                    return false;
                }
                e->sema_type = target;
                return true;
            }
            if (e->kind == EXPR_IF) {
                if (!coerce_expr(s, e->as.if_expr.then_branch, target) ||
                    (e->as.if_expr.else_branch != NULL &&
                     !coerce_expr(s, e->as.if_expr.else_branch, target))) {
                    return false;
                }
                e->sema_type = target;
                return true;
            }
            if (e->kind == EXPR_BUILTIN_CALL &&
                (cev_str_eq_cstr(e->as.builtin.name, "@neg") ||
                 cev_str_eq_cstr(e->as.builtin.name, "@bnot"))) {
                if (cev_str_eq_cstr(e->as.builtin.name, "@neg") && !target->as.int_ty.is_signed) {
                    cev_diag_errorf(s->diags, e->span,
                                    "@neg cannot produce unsigned type '%s'",
                                    type_str(s, target));
                    return false;
                }
                if (!coerce_expr(s, e->as.builtin.args[0], target)) {
                    return false;
                }
                e->sema_type = target;
                return true;
            }
            if (e->kind == EXPR_BLOCK) {
                if (!coerce_block_breaks_in_expr(s, e, e->as.block.codegen_id, target)) {
                    return false;
                }
                e->sema_type = target;
                return true;
            }
            if (e->kind == EXPR_SWITCH) {
                for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                    CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                    if (!arm->body_is_noreturn && !coerce_expr(s, arm->body, target)) {
                        return false;
                    }
                }
                e->sema_type = target;
                return true;
            }
        } else if (!is_char && target->kind == STY_FLOAT) {
            if (e->kind == EXPR_CHAR) {
                cev_diag_errorf(s->diags, e->span, "cannot assign character literal to '%s'",
                                type_str(s, target));
                return false;
            }
            if (e->kind == EXPR_INT) {
                uint64_t mag = 0u;
                if (!parse_u64_literal(e->as.num_lit.text, &mag)) {
                    cev_diag_errorf(s->diags, e->span,
                                    "integer literal out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
            } else if (e->kind == EXPR_BINARY) {
                if (!coerce_expr(s, e->as.binary.lhs, target) ||
                    !coerce_expr(s, e->as.binary.rhs, target)) {
                    return false;
                }
            } else if (e->kind == EXPR_IF) {
                if (!coerce_expr(s, e->as.if_expr.then_branch, target) ||
                    (e->as.if_expr.else_branch != NULL &&
                     !coerce_expr(s, e->as.if_expr.else_branch, target))) {
                    return false;
                }
            } else if (e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@neg")) {
                if (!coerce_expr(s, e->as.builtin.args[0], target)) {
                    return false;
                }
            } else if (e->kind == EXPR_BLOCK) {
                if (!coerce_block_breaks_in_expr(s, e, e->as.block.codegen_id, target)) {
                    return false;
                }
            } else if (e->kind == EXPR_SWITCH) {
                for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                    CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                    if (!arm->body_is_noreturn && !coerce_expr(s, arm->body, target)) {
                        return false;
                    }
                }
            }
            e->sema_type = target;
            return true;
        }
        cev_diag_errorf(s->diags, e->span,
                        is_char ? "cannot assign character literal to '%s'"
                                : "cannot assign integer literal to '%s'",
                        type_str(s, target));
        return false;
    }

    if (e->sema_type->kind == STY_UNTYPED_FLOAT) {
        if (target->kind == STY_FLOAT) {
            if (e->kind == EXPR_FLOAT) {
                double dv = 0.0;
                CevFloatParseStatus st = cev_parse_float_literal(
                    e->as.num_lit.text,
                    e->as.num_lit.is_neg,
                    target->as.float_ty.bits,
                    &s->arena->allocator,
                    &dv);
                if (st == CEV_FLOAT_OOM) {
                    s->diags->oom = true;
                    return false;
                }
                if (st == CEV_FLOAT_OVERFLOW) {
                    cev_diag_errorf(s->diags, e->span,
                                    "float literal out of range for '%s'",
                                    type_str(s, target));
                    return false;
                }
                if (st == CEV_FLOAT_INVALID) {
                    cev_diag_errorf(s->diags, e->span,
                                    "invalid float literal for '%s'",
                                    type_str(s, target));
                    return false;
                }
                if (st == CEV_FLOAT_UNDERFLOW) {
                    cev_diag_warningf(s->diags, e->span,
                                      "float literal underflows to zero for '%s'",
                                      type_str(s, target));
                }
            } else if (e->kind == EXPR_BINARY) {
                if (!coerce_expr(s, e->as.binary.lhs, target) ||
                    !coerce_expr(s, e->as.binary.rhs, target)) {
                    return false;
                }
            } else if (e->kind == EXPR_IF) {
                if (!coerce_expr(s, e->as.if_expr.then_branch, target) ||
                    (e->as.if_expr.else_branch != NULL &&
                     !coerce_expr(s, e->as.if_expr.else_branch, target))) {
                    return false;
                }
            } else if (e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@neg")) {
                if (!coerce_expr(s, e->as.builtin.args[0], target)) {
                    return false;
                }
            } else if (e->kind == EXPR_BLOCK) {
                if (!coerce_block_breaks_in_expr(s, e, e->as.block.codegen_id, target)) {
                    return false;
                }
            } else if (e->kind == EXPR_SWITCH) {
                for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                    CevSwitchArm *arm = &e->as.switch_expr.arms[i];
                    if (!arm->body_is_noreturn && !coerce_expr(s, arm->body, target)) {
                        return false;
                    }
                }
            }
            e->sema_type = target;
            return true;
        }
        cev_diag_errorf(s->diags, e->span, "cannot assign float literal to '%s'",
                        type_str(s, target));
        return false;
    }

    if (target->kind == STY_OPT) {
        SemaType *t_in = target->as.opt.inner;
        if (e->sema_type->kind == STY_OPT) {
            SemaType *s_in = e->sema_type->as.opt.inner;
            if (t_in->kind == STY_PTR && s_in->kind == STY_PTR) {
                return check_ptr_compat(s, t_in->as.ptr.inner, s_in->as.ptr.inner, true, e->span);
            }
            if (!same_base_type(t_in, s_in, false)) {
                cev_diag_errorf(s->diags, e->span,
                                "type mismatch: expected '%s', got '%s' (no implicit conversion)",
                                type_str(s, target), type_str(s, e->sema_type));
                return false;
            }
            return true;
        }
        /* Implicit T -> ?T lifting (including safe pointer const-widening). */
        if (t_in->kind == STY_PTR && e->sema_type->kind == STY_PTR) {
            if (!check_ptr_compat(s, t_in->as.ptr.inner, e->sema_type->as.ptr.inner, true, e->span)) {
                return false;
            }
        } else if (!same_base_type(t_in, e->sema_type, false)) {
            cev_diag_errorf(s->diags, e->span,
                            "type mismatch: expected '%s', got '%s' (no implicit conversion)",
                            type_str(s, target), type_str(s, e->sema_type));
            return false;
        }
        CevExpr *inner = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        if (inner == NULL) {
            s->diags->oom = true;
            return false;
        }
        *inner = *e;
        memset(e, 0, sizeof(CevExpr));
        e->kind = EXPR_OPT_LIFT;
        e->span = inner->span;
        e->as.unary.target = inner;
        e->sema_type = target;
        e->is_lvalue = false;
        e->is_mutable = false;
        return true;
    }

    if (target->kind == STY_PTR && e->sema_type->kind == STY_PTR) {
        return check_ptr_compat(s, target->as.ptr.inner, e->sema_type->as.ptr.inner, true, e->span);
    }

    if (target->kind == STY_SLICE && e->sema_type->kind == STY_STR) {
        const SemaType *te = target->as.slice.elem;
        if (te != NULL && te->is_const && te->kind == STY_INT &&
            !te->as.int_ty.is_signed && te->as.int_ty.bits == 8u) {
            return true;
        }
    }

    if (target->kind == STY_SLICE && e->sema_type->kind == STY_SLICE) {
        const SemaType *te = target->as.slice.elem;
        const SemaType *se = e->sema_type->as.slice.elem;
        if (se->is_const && !te->is_const) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot implicitly drop 'const' from slice '%s' to '%s'",
                            type_str(s, e->sema_type), type_str(s, target));
            return false;
        }
        if (!same_base_type(te, se, false)) {
            cev_diag_errorf(s->diags, e->span,
                            "type mismatch: expected '%s', got '%s' (no implicit conversion)",
                            type_str(s, target), type_str(s, e->sema_type));
            return false;
        }
        return true;
    }

    if (target->kind == STY_ENUM && target->as.enm.decl != NULL && target->as.enm.decl->is_result &&
        same_base_type(target->as.enm.decl->result_err_type, e->sema_type, false)) {
        CevExpr *inner = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        if (inner == NULL) {
            s->diags->oom = true;
            return false;
        }
        *inner = *e;
        memset(e, 0, sizeof(CevExpr));
        e->kind = EXPR_RESULT_LIFT;
        e->span = inner->span;
        e->as.unary.target = inner;
        e->sema_type = target;
        e->is_lvalue = false;
        e->is_mutable = false;
        return true;
    }

    if (e->kind == EXPR_TUPLE_LIT && e->as.tuple_lit.elem_count > 0u) {
        if (target->kind == STY_ARRAY) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot assign tuple literal to array type '%s'; use '[...]' for arrays",
                            type_str(s, target));
            return false;
        }
        if (target->kind == STY_TUPLE) {
            if (e->as.tuple_lit.elem_count != target->as.tuple.elem_count) {
                cev_diag_errorf(s->diags, e->span,
                                "tuple arity mismatch: expected '%s' (%zu elements), got %zu elements",
                                type_str(s, target), target->as.tuple.elem_count,
                                e->as.tuple_lit.elem_count);
                return false;
            }
            for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
                if (!coerce_expr(s, e->as.tuple_lit.elems[i], target->as.tuple.elems[i])) {
                    return false;
                }
            }
            e->sema_type = target;
            return true;
        }
    }

    if (!same_base_type(target, e->sema_type, false)) {
        cev_diag_errorf(s->diags, e->span,
                        "type mismatch: expected '%s', got '%s' (no implicit conversion)",
                        type_str(s, target), type_str(s, e->sema_type));
        return false;
    }
    return true;
}

static bool finalize_default_type(Sema *s, CevExpr *e) {
    if (e == NULL || e->sema_type == NULL) return false;
    if (e->kind == EXPR_BUILTIN_CALL && cev_str_eq_cstr(e->as.builtin.name, "@comptime") &&
        e->as.builtin.arg_count == 1u) {
        if (!finalize_default_type(s, e->as.builtin.args[0])) return false;
        e->sema_type = e->as.builtin.args[0]->sema_type;
        return true;
    }
    if (e->kind == EXPR_ARRAY_LIT && e->sema_type->kind == STY_ARRAY) {
        SemaTypeKind ek = e->sema_type->as.array.elem->kind;
        if (ek == STY_UNTYPED_INT || ek == STY_UNTYPED_CHAR || ek == STY_UNTYPED_FLOAT) {
            SemaType *arr = make_type(s, STY_ARRAY);
            if (arr == NULL) return false;
            arr->as.array.len = e->sema_type->as.array.len;
            arr->as.array.elem = (ek == STY_UNTYPED_CHAR)
                                     ? s->ty_u8
                                     : (ek == STY_UNTYPED_INT ? s->ty_i32 : s->ty_f64);
            return coerce_expr(s, e, arr);
        }
        if (ek == STY_NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot infer optional type for 'null'; add explicit type annotation");
            return false;
        }
        if (ek == STY_UNTYPED_DOT_VARIANT) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot infer enum/result type for dot-variant; add explicit type annotation");
            return false;
        }
    }
    if (e->kind == EXPR_TUPLE_LIT && e->sema_type->kind == STY_TUPLE) {
        size_t n = e->as.tuple_lit.elem_count;
        SemaType **elems = cev_arena_alloc(s->arena, n * sizeof(SemaType *), sizeof(void *));
        if (elems == NULL) {
            s->diags->oom = true;
            return false;
        }
        for (size_t i = 0u; i < n; i++) {
            if (!finalize_default_type(s, e->as.tuple_lit.elems[i])) return false;
            elems[i] = e->as.tuple_lit.elems[i]->sema_type;
        }
        SemaType *tup = make_type(s, STY_TUPLE);
        if (tup == NULL) return false;
        tup->as.tuple.elems = elems;
        tup->as.tuple.elem_count = n;
        e->sema_type = tup;
        return true;
    }
    if (e->sema_type->kind == STY_UNTYPED_INT) {
        return coerce_expr(s, e, s->ty_i32);
    }
    if (e->sema_type->kind == STY_UNTYPED_CHAR) {
        return coerce_expr(s, e, s->ty_u8);
    }
    if (e->sema_type->kind == STY_UNTYPED_FLOAT) {
        return coerce_expr(s, e, s->ty_f64);
    }
    if (e->sema_type->kind == STY_NULL) {
        cev_diag_errorf(s->diags, e->span,
                        "cannot infer optional type for 'null'; add explicit type annotation");
        return false;
    }
    if (e->sema_type->kind == STY_UNTYPED_DOT_VARIANT) {
        cev_diag_errorf(s->diags, e->span,
                        "cannot infer enum/result type for dot-variant; add explicit type annotation");
        return false;
    }
    if (e->sema_type->kind == STY_UNTYPED_EMPTY_SLICE) {
        cev_diag_errorf(s->diags, e->span,
                        "cannot infer element type for empty slice literal '[]'; add explicit slice type annotation");
        return false;
    }
    return true;
}

static SemaType *check_expr(Sema *s, CevExpr *e);
static bool check_stmt(Sema *s, CevStmt *st);

static bool expr_diverges_from_arm(const CevExpr *body);

static bool block_always_exits(const CevExpr *block) {
    if (block == NULL || block->kind != EXPR_BLOCK) return false;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        const CevStmt *st = block->as.block.stmts[i];
        if (st->kind == STMT_RETURN || st->kind == STMT_BREAK || st->kind == STMT_CONTINUE) {
            return true;
        }
        if (st->kind == STMT_EXPR && st->as.expr_stmt.expr->kind == EXPR_IF) {
            const CevExpr *ie = st->as.expr_stmt.expr;
            if (ie->as.if_expr.else_branch != NULL &&
                block_always_exits(ie->as.if_expr.then_branch) &&
                block_always_exits(ie->as.if_expr.else_branch)) {
                return true;
            }
        }
        if (st->kind == STMT_EXPR && st->as.expr_stmt.expr->kind == EXPR_SWITCH) {
            const CevExpr *sw = st->as.expr_stmt.expr;
            bool all_exit = sw->as.switch_expr.arm_count > 0u;
            for (size_t j = 0u; j < sw->as.switch_expr.arm_count; j++) {
                if (!expr_diverges_from_arm(sw->as.switch_expr.arms[j].body)) {
                    all_exit = false;
                    break;
                }
            }
            if (all_exit) return true;
        }
    }
    return false;
}

static bool expr_diverges_from_arm(const CevExpr *body) {
    if (body == NULL) return false;
    if (body->kind == EXPR_BLOCK && !body->as.block.has_label) {
        return block_always_exits(body);
    }
    if (body->kind == EXPR_IF && body->as.if_expr.else_branch != NULL) {
        return expr_diverges_from_arm(body->as.if_expr.then_branch) &&
               expr_diverges_from_arm(body->as.if_expr.else_branch);
    }
    if (body->kind == EXPR_SWITCH && body->as.switch_expr.arm_count > 0u) {
        for (size_t i = 0u; i < body->as.switch_expr.arm_count; i++) {
            if (!body->as.switch_expr.arms[i].body_is_noreturn) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool check_block_expr(Sema *s, CevExpr *block, bool allow_value_breaks) {
    TargetFrame tf;
    memset(&tf, 0, sizeof(tf));
    tf.is_loop = false;
    tf.has_label = block->as.block.has_label;
    tf.label = block->as.block.label;
    tf.label_span = block->as.block.label_span;
    tf.id = s->next_target_id++;

    if (tf.has_label) {
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->has_label && cev_str_eq(p->label, tf.label)) {
                cev_diag_errorf_note(s->diags, tf.label_span, p->label_span,
                                     "previous label here",
                                     "duplicate label '%.*s'",
                                     (int)tf.label.len, tf.label.ptr);
                break;
            }
        }
        block->as.block.codegen_id = tf.id;
    }

    if (allow_value_breaks && tf.has_label) {
        tf.parent = s->targets;
        s->targets = &tf;
    }

    if (!push_scope(s)) {
        if (allow_value_breaks && tf.has_label) s->targets = tf.parent;
        return false;
    }

    bool ok = true;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        if (!check_stmt(s, block->as.block.stmts[i])) {
            ok = false;
        }
    }
    pop_scope(s);

    if (allow_value_breaks && tf.has_label) {
        s->targets = tf.parent;
        if (!tf.used_break && !tf.used_continue) {
            cev_diag_errorf(s->diags, tf.label_span, "unused label '%.*s'",
                            (int)tf.label.len, tf.label.ptr);
            ok = false;
        }
        block->as.block.used_break = tf.used_break;
    }

    if (tf.has_value_break) {
        if (!block_always_exits(block)) {
            cev_diag_errorf(s->diags, block->span,
                            "value-producing block ':%.*s' may exit without 'break :%.*s <val>'",
                            (int)tf.label.len, tf.label.ptr,
                            (int)tf.label.len, tf.label.ptr);
            ok = false;
        }
        block->as.block.is_value_block = true;
        block->sema_type = tf.value_type != NULL ? tf.value_type : s->ty_void;
    } else {
        block->as.block.is_value_block = false;
        block->sema_type = s->ty_void;
    }
    return ok;
}

static bool is_cmp_op(CevTokenKind k) {
    return k == TOK_EQ_EQ || k == TOK_NEQ || k == TOK_LT ||
           k == TOK_LE || k == TOK_GT || k == TOK_GE;
}

static bool is_logic_op(CevTokenKind k) {
    return k == TOK_AND_AND || k == TOK_OR_OR;
}

static bool is_int_only_op(CevTokenKind k) {
    return k == TOK_PERCENT || k == TOK_AMP || k == TOK_PIPE ||
           k == TOK_CARET || k == TOK_SHL || k == TOK_SHR ||
           k == TOK_PLUS_WRAP || k == TOK_MINUS_WRAP || k == TOK_STAR_WRAP ||
           k == TOK_PLUS_SAT || k == TOK_MINUS_SAT || k == TOK_STAR_SAT;
}

static const SemaType *find_non_eq_tuple_elem(const SemaType *lt) {
    const SemaType *work[64];
    size_t wn = 0u;
    work[wn++] = lt;
    while (wn > 0u) {
        const SemaType *et = work[--wn];
        if (et->kind == STY_TUPLE) {
            for (size_t i = 0u; i < et->as.tuple.elem_count; i++) {
                if (wn < 64u) work[wn++] = et->as.tuple.elems[i];
            }
            continue;
        }
        bool elem_ok = (et->kind == STY_VOID || is_numeric(et) ||
                        et->kind == STY_BOOL || et->kind == STY_PTR ||
                        et->kind == STY_FN || et->kind == STY_REENTRANT ||
                        (et->kind == STY_ENUM && !et->as.enm.decl->has_payload) ||
                        (et->kind == STY_OPT && et->as.opt.inner != NULL &&
                         (et->as.opt.inner->kind != STY_ENUM ||
                          !et->as.opt.inner->as.enm.decl->has_payload)));
        if (!elem_ok) {
            return et;
        }
    }
    return NULL;
}

static SemaType *check_binary(Sema *s, CevExpr *e) {
    CevExpr *lhs = e->as.binary.lhs;
    CevExpr *rhs = e->as.binary.rhs;
    SemaType *lt = check_expr(s, lhs);
    SemaType *rt = check_expr(s, rhs);
    if (lt == NULL || rt == NULL) return NULL;

    CevTokenKind op = e->as.binary.op;

    if (is_logic_op(op)) {
        if (lt->kind != STY_BOOL || rt->kind != STY_BOOL) {
            cev_diag_errorf(s->diags, e->span,
                            "logical operator '%s' requires 'bool' operands",
                            cev_token_kind_name(op));
            return NULL;
        }
        return s->ty_bool;
    }

    if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
        (lt->kind == STY_NULL || rt->kind == STY_NULL)) {
        if (lt->kind == STY_NULL && rt->kind == STY_OPT) {
            if (!coerce_expr(s, lhs, rt)) return NULL;
            lt = lhs->sema_type;
        } else if (rt->kind == STY_NULL && lt->kind == STY_OPT) {
            if (!coerce_expr(s, rhs, lt)) return NULL;
            rt = rhs->sema_type;
        } else if ((lt->kind == STY_NULL && (rt->kind == STY_PTR || rt->kind == STY_FN || rt->kind == STY_REENTRANT)) ||
                   (rt->kind == STY_NULL && (lt->kind == STY_PTR || lt->kind == STY_FN || lt->kind == STY_REENTRANT))) {
            const SemaType *nt = (lt->kind == STY_NULL) ? rt : lt;
            cev_diag_errorf(s->diags, e->span,
                            "cannot compare non-null type '%s' with 'null'; use optional '?%s'",
                            type_str(s, nt), type_str(s, nt));
            return NULL;
        } else {
            cev_diag_errorf(s->diags, e->span,
                            "cannot compare '%s' and '%s' with '%s'",
                            type_str(s, lt), type_str(s, rt), cev_token_kind_name(op));
            return NULL;
        }
    }

    if ((op == TOK_EQ_EQ || op == TOK_NEQ) && lt->kind == STY_OPT && rt->kind != STY_OPT &&
        !is_untyped_kind(rt->kind) && same_base_type(lt->as.opt.inner, rt, false)) {
        if (!coerce_expr(s, rhs, lt)) return NULL;
        rt = rhs->sema_type;
    } else if ((op == TOK_EQ_EQ || op == TOK_NEQ) && rt->kind == STY_OPT && lt->kind != STY_OPT &&
               !is_untyped_kind(lt->kind) && same_base_type(rt->as.opt.inner, lt, false)) {
        if (!coerce_expr(s, lhs, rt)) return NULL;
        lt = lhs->sema_type;
    }

    if (is_untyped_kind(lt->kind) && !is_untyped_kind(rt->kind)) {
        if (!coerce_expr(s, lhs, rt)) return NULL;
        lt = lhs->sema_type;
    } else if (is_untyped_kind(rt->kind) && !is_untyped_kind(lt->kind)) {
        if (!coerce_expr(s, rhs, lt)) return NULL;
        rt = rhs->sema_type;
    }

    if (is_cmp_op(op)) {
        if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
            lt->kind == STY_TUPLE && rt->kind == STY_TUPLE &&
            lt->as.tuple.elem_count == rt->as.tuple.elem_count) {
            /* Coerce untyped elements in tuple literals against the peer side, then finalize. */
            if (lhs->kind == EXPR_TUPLE_LIT && rhs->kind != EXPR_TUPLE_LIT) {
                if (!coerce_expr(s, lhs, rt)) return NULL;
                lt = lhs->sema_type;
            } else if (rhs->kind == EXPR_TUPLE_LIT && lhs->kind != EXPR_TUPLE_LIT) {
                if (!coerce_expr(s, rhs, lt)) return NULL;
                rt = rhs->sema_type;
            } else {
                if (!finalize_default_type(s, lhs) || !finalize_default_type(s, rhs)) return NULL;
                lt = lhs->sema_type;
                rt = rhs->sema_type;
            }
        }
        if ((lt->kind == STY_UNTYPED_INT && rt->kind == STY_UNTYPED_CHAR) ||
            (lt->kind == STY_UNTYPED_CHAR && rt->kind == STY_UNTYPED_INT)) {
            if (!coerce_expr(s, lhs, s->ty_i32) || !coerce_expr(s, rhs, s->ty_i32)) return NULL;
            lt = lhs->sema_type;
            rt = rhs->sema_type;
        } else if (is_untyped_kind(lt->kind) && is_untyped_kind(rt->kind) &&
                   lt->kind == rt->kind) {
            if (!finalize_default_type(s, lhs) || !finalize_default_type(s, rhs)) return NULL;
            lt = lhs->sema_type;
            rt = rhs->sema_type;
        }
        if (!same_base_type(lt, rt, false)) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot compare incompatible types '%s' and '%s'",
                            type_str(s, lt), type_str(s, rt));
            return NULL;
        }
        if ((op == TOK_LT || op == TOK_LE || op == TOK_GT || op == TOK_GE) &&
            !is_numeric(lt)) {
            cev_diag_errorf(s->diags, e->span,
                            "ordering comparison '%s' requires numeric operands",
                            cev_token_kind_name(op));
            return NULL;
        }
        if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
            lt->kind == STY_ENUM && lt->as.enm.decl->has_payload) {
            cev_diag_errorf(
                s->diags, e->span,
                "equality comparison is not defined for payload-carrying enum '%s'; compare '.@tag' or use 'switch'",
                type_str(s, lt));
            return NULL;
        }
        if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
            lt->kind == STY_OPT && lt->as.opt.inner->kind == STY_ENUM &&
            lt->as.opt.inner->as.enm.decl->has_payload) {
            bool cmp_null = (lhs->kind == EXPR_NULL || rhs->kind == EXPR_NULL);
            if (!cmp_null) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "equality comparison between two payload-carrying optional enums '%s' is not defined; compare with 'null' or use 'switch'",
                    type_str(s, lt));
                return NULL;
            }
        }
        if ((op == TOK_EQ_EQ || op == TOK_NEQ) && lt->kind == STY_TUPLE) {
            const SemaType *bad_et = find_non_eq_tuple_elem(lt);
            if (bad_et != NULL) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "equality comparison is not supported for tuple '%s' (element type '%s' does not support equality)",
                    type_str(s, lt), type_str(s, bad_et));
                return NULL;
            }
            return s->ty_bool;
        }
        if ((op == TOK_EQ_EQ || op == TOK_NEQ) &&
            !(lt->kind == STY_VOID || is_numeric(lt) || lt->kind == STY_BOOL ||
              lt->kind == STY_PTR || lt->kind == STY_FN ||
              lt->kind == STY_REENTRANT || lt->kind == STY_OPT ||
              (lt->kind == STY_ENUM && !lt->as.enm.decl->has_payload))) {
            cev_diag_errorf(s->diags, e->span,
                            "equality comparison not supported for '%s'",
                            type_str(s, lt));
            return NULL;
        }
        return s->ty_bool;
    }

    if ((lt->kind == STY_UNTYPED_INT && rt->kind == STY_UNTYPED_CHAR) ||
        (lt->kind == STY_UNTYPED_CHAR && rt->kind == STY_UNTYPED_INT)) {
        return s->ty_untyped_int;
    }

    if (!same_base_type(lt, rt, false)) {
        cev_diag_errorf(s->diags, e->span,
                        "binary operator '%s' requires identical operand types (got '%s' and '%s')",
                        cev_token_kind_name(op), type_str(s, lt), type_str(s, rt));
        return NULL;
    }

    if (is_int_only_op(op)) {
        if (!is_integer(lt)) {
            cev_diag_errorf(s->diags, e->span,
                            "operator '%s' requires integer operands",
                            cev_token_kind_name(op));
            return NULL;
        }
        return lt;
    }

    if (!is_numeric(lt)) {
        cev_diag_errorf(s->diags, e->span,
                        "arithmetic operator '%s' requires numeric operands",
                        cev_token_kind_name(op));
        return NULL;
    }
    return lt;
}

static bool extract_int_pat_value(CevExpr *lit,
                                  const SemaType *tag_ty,
                                  int64_t *out_s,
                                  uint64_t *out_u) {
    uint64_t mag = 0u;
    bool is_neg = false;
    if (lit->kind == EXPR_CHAR) {
        mag = (uint64_t)lit->as.char_lit.value;
    } else if (lit->kind == EXPR_INT) {
        if (!parse_u64_literal(lit->as.num_lit.text, &mag)) {
            return false;
        }
        is_neg = lit->as.num_lit.is_neg;
    } else {
        return false;
    }
    if (tag_ty->as.int_ty.is_signed) {
        if (is_neg && mag != 0u) {
            if (mag == (uint64_t)INT64_MAX + 1ULL) {
                *out_s = INT64_MIN;
            } else {
                *out_s = -(int64_t)mag;
            }
        } else {
            *out_s = (int64_t)mag;
        }
        *out_u = 0u;
    } else {
        *out_u = mag;
        *out_s = 0;
    }
    return true;
}

static SemaType *check_switch_expr(Sema *s, CevExpr *e) {
    e->as.switch_expr.codegen_id = s->next_target_id++;
    CevExpr *cond = e->as.switch_expr.cond;
    SemaType *ct = check_expr(s, cond);
    if (ct == NULL) return NULL;
    if (!finalize_default_type(s, cond)) return NULL;
    ct = cond->sema_type;

    bool is_enum_switch = false;
    bool is_opt_switch = false;
    bool cond_is_ptr = false;
    CevEnumDecl *ed = NULL;
    const SemaType *enum_ty = NULL;
    SemaType *opt_inner = NULL;
    const SemaType *opt_ty = NULL;

    if (ct->kind == STY_ENUM) {
        is_enum_switch = true;
        ed = ct->as.enm.decl;
        enum_ty = ct;
    } else if (ct->kind == STY_PTR && ct->as.ptr.inner->kind == STY_ENUM) {
        is_enum_switch = true;
        cond_is_ptr = true;
        enum_ty = ct->as.ptr.inner;
        ed = enum_ty->as.enm.decl;
    } else if (ct->kind == STY_OPT) {
        is_opt_switch = true;
        opt_ty = ct;
        opt_inner = ct->as.opt.inner;
    } else if (ct->kind == STY_PTR && ct->as.ptr.inner->kind == STY_OPT) {
        is_opt_switch = true;
        cond_is_ptr = true;
        opt_ty = ct->as.ptr.inner;
        opt_inner = opt_ty->as.opt.inner;
    } else if (ct->kind != STY_INT) {
        cev_diag_errorf(s->diags, cond->span,
                        "switch target must be an enum, optional '?T', pointer to enum/optional, or integer type, got '%s'",
                        type_str(s, ct));
        return NULL;
    }
    e->as.switch_expr.cond_is_ptr = cond_is_ptr;

    bool *covered = NULL;
    bool opt_covered_null = false;
    bool opt_covered_some = false;
    if (is_enum_switch && ed->variant_count > 0u) {
        covered = cev_arena_alloc(s->arena, ed->variant_count * sizeof(bool), 1u);
        if (covered == NULL) {
            s->diags->oom = true;
            return NULL;
        }
    }

    size_t int_cap = 0u;
    size_t int_count = 0u;
    int64_t *seen_s = NULL;
    uint64_t *seen_u = NULL;
    CevSpan *seen_spans = NULL;
    bool seen_else = false;
    CevSpan else_span = e->span;

    bool ok = true;
    SemaType *res_ty = NULL;
    bool has_value_arm = false;
    bool has_void_arm = false;
    bool has_else_bind = false;
    CevSwitchArm *else_bind_arm = NULL;

    for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
        CevSwitchArm *arm = &e->as.switch_expr.arms[i];
        arm->body_is_noreturn = false;

        if (arm->is_else) {
            if (seen_else) {
                cev_diag_errorf_note(s->diags, arm->span, else_span,
                                     "previous 'else:' branch here",
                                     "duplicate 'else:' branch in switch");
                return NULL;
            }
            seen_else = true;
            else_span = arm->span;
            if (arm->else_has_bind) {
                if (!is_enum_switch || ed == NULL || !ed->is_result) {
                    cev_diag_errorf(s->diags, arm->else_bind_span,
                                    "binding 'else (%.*s)' is only allowed when switching on a result type 'T ! E'",
                                    (int)arm->else_bind_name.len, arm->else_bind_name.ptr);
                    return NULL;
                }
                arm->else_bind_type = with_const(s, ed->result_err_type);
                if (arm->else_bind_type == NULL) return NULL;
                has_else_bind = true;
                else_bind_arm = arm;
            }
        } else if (is_opt_switch) {
            for (size_t j = 0u; j < arm->pat_count; j++) {
                CevSwitchPat *pat = &arm->pats[j];
                if (pat->kind == SPAT_NULL) {
                    if (opt_covered_null) {
                        cev_diag_errorf(s->diags, pat->span,
                                        "duplicate switch case for 'null'");
                        return NULL;
                    }
                    opt_covered_null = true;
                } else if (pat->kind == SPAT_ENUM_VARIANT && !pat->has_type_name &&
                           cev_str_eq_cstr(pat->variant_name, "Some")) {
                    if (arm->pat_count > 1u &&
                        (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR)) {
                        cev_diag_errorf(s->diags, pat->bind_span,
                                        "cannot bind payload variable in multi-pattern case; use '_' or split into separate cases");
                        return NULL;
                    }
                    if (opt_covered_some) {
                        cev_diag_errorf(s->diags, pat->span,
                                        "duplicate switch case for '.Some'");
                        return NULL;
                    }
                    if (pat->bind_kind == SBIND_NONE) {
                        cev_diag_errorf(s->diags, pat->span,
                                        "optional '.Some' pattern requires a binding '.Some(v)' or '.Some(_)'");
                        return NULL;
                    }
                    if (pat->bind_kind == SBIND_PTR && cond_is_ptr) {
                        cev_diag_errorf(s->diags, pat->bind_span,
                                        "switch target is already a pointer; write '.Some(%.*s)' without '.&'",
                                        (int)pat->bind_name.len, pat->bind_name.ptr);
                        return NULL;
                    }
                    opt_covered_some = true;
                    if (pat->bind_kind == SBIND_VAL) {
                        if (cond_is_ptr) {
                            bool mut = !opt_ty->is_const && !opt_inner->is_const;
                            SemaType *ptr_ty = make_type(s, STY_PTR);
                            if (ptr_ty == NULL) return NULL;
                            ptr_ty->as.ptr.inner = mut ? opt_inner : with_const(s, opt_inner);
                            if (ptr_ty->as.ptr.inner == NULL) return NULL;
                            pat->resolved_bind_type = ptr_ty;
                        } else {
                            pat->resolved_bind_type = with_const(s, opt_inner);
                            if (pat->resolved_bind_type == NULL) return NULL;
                        }
                    } else if (pat->bind_kind == SBIND_PTR) {
                        if (!cond->is_lvalue) {
                            cev_diag_errorf(s->diags, pat->bind_span,
                                            "cannot take pointer binding '.&' on non-lvalue switch target");
                            return NULL;
                        }
                        mark_lvalue_root_addr_taken(s, cond);
                        bool mut = cond->is_mutable && !opt_ty->is_const && !opt_inner->is_const;
                        SemaType *ptr_ty = make_type(s, STY_PTR);
                        if (ptr_ty == NULL) return NULL;
                        ptr_ty->as.ptr.inner = mut ? opt_inner : with_const(s, opt_inner);
                        if (ptr_ty->as.ptr.inner == NULL) return NULL;
                        pat->resolved_bind_type = ptr_ty;
                    }
                } else {
                    cev_diag_errorf(s->diags, pat->span,
                                    "expected 'null' or '.Some(v)' pattern in switch on optional '%s'",
                                    type_str(s, opt_ty));
                    return NULL;
                }
            }
        } else if (is_enum_switch) {
            for (size_t j = 0u; j < arm->pat_count; j++) {
                CevSwitchPat *pat = &arm->pats[j];
                if (pat->kind != SPAT_ENUM_VARIANT) {
                    cev_diag_errorf(s->diags, pat->span,
                                    "expected enum variant pattern for '%.*s'",
                                    (int)ed->name.len, ed->name.ptr);
                    return NULL;
                }
                if (arm->pat_count > 1u &&
                    (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR)) {
                    cev_diag_errorf(s->diags, pat->bind_span,
                                    "cannot bind payload variable in multi-pattern case; use '_' or split into separate cases");
                    return NULL;
                }
                if (pat->has_type_name) {
                    CevEnumDecl *pd = NULL;
                    if (pat->pkg_alias.len > 0u) {
                        uint32_t target_pkg = 0u;
                        if (!resolve_import_alias(s, pat->pkg_alias, &target_pkg)) {
                            cev_diag_errorf(s->diags, pat->span, "unknown package alias '%.*s'",
                                            (int)pat->pkg_alias.len, pat->pkg_alias.ptr);
                            return NULL;
                        }
                        bool priv_err = false;
                        pd = resolve_enum_name_in_pkg(s, target_pkg, pat->type_name, true,
                                                      pat->span, &priv_err);
                        if (priv_err) return NULL;
                    } else {
                        pd = resolve_enum_name(s, pat->type_name);
                    }
                    if (pd != ed) {
                        cev_diag_errorf(s->diags, pat->span,
                                        "pattern type '%.*s' does not match switch target enum '%.*s'",
                                        (int)pat->type_name.len, pat->type_name.ptr,
                                        (int)ed->name.len, ed->name.ptr);
                        return NULL;
                    }
                }
                size_t vidx = 0u;
                if (!find_enum_variant(ed, pat->variant_name, &vidx)) {
                    cev_diag_errorf(s->diags, pat->span,
                                    "enum '%.*s' has no variant '%.*s'",
                                    (int)ed->name.len, ed->name.ptr,
                                    (int)pat->variant_name.len, pat->variant_name.ptr);
                    return NULL;
                }
                if (covered[vidx]) {
                    cev_diag_errorf(s->diags, pat->span,
                                    "duplicate switch case for variant '%.*s.%.*s'",
                                    (int)ed->name.len, ed->name.ptr,
                                    (int)pat->variant_name.len, pat->variant_name.ptr);
                    return NULL;
                }
                covered[vidx] = true;
                pat->resolved_variant_idx = vidx;

                SemaType *pay = ed->variants[vidx].resolved_payload;
                if (pay == NULL) {
                    if (pat->bind_kind != SBIND_NONE) {
                        cev_diag_errorf(s->diags, pat->span,
                                        "variant '%.*s.%.*s' has no payload to bind",
                                        (int)ed->name.len, ed->name.ptr,
                                        (int)pat->variant_name.len, pat->variant_name.ptr);
                        return NULL;
                    }
                } else {
                    if (pat->bind_kind == SBIND_NONE) {
                        cev_diag_errorf(s->diags, pat->span,
                                        "payload variant '%.*s.%.*s' requires a binding or '(_)'",
                                        (int)ed->name.len, ed->name.ptr,
                                        (int)pat->variant_name.len, pat->variant_name.ptr);
                        return NULL;
                    }
                    if (pat->bind_kind == SBIND_PTR && cond_is_ptr) {
                        cev_diag_errorf(s->diags, pat->bind_span,
                                        "switch target is already a pointer; write '.%.*s(%.*s)' without '.&'",
                                        (int)pat->variant_name.len, pat->variant_name.ptr,
                                        (int)pat->bind_name.len, pat->bind_name.ptr);
                        return NULL;
                    }
                    if (pat->bind_kind == SBIND_VAL) {
                        if (cond_is_ptr) {
                            bool mut = !enum_ty->is_const && !pay->is_const;
                            SemaType *ptr_ty = make_type(s, STY_PTR);
                            if (ptr_ty == NULL) return NULL;
                            ptr_ty->as.ptr.inner = mut ? pay : with_const(s, pay);
                            if (ptr_ty->as.ptr.inner == NULL) return NULL;
                            pat->resolved_bind_type = ptr_ty;
                        } else {
                            pat->resolved_bind_type = with_const(s, pay);
                            if (pat->resolved_bind_type == NULL) return NULL;
                        }
                    } else if (pat->bind_kind == SBIND_PTR) {
                        if (!cond->is_lvalue) {
                            cev_diag_errorf(s->diags, pat->bind_span,
                                            "cannot take pointer binding '.&' on non-lvalue switch target");
                            return NULL;
                        }
                        mark_lvalue_root_addr_taken(s, cond);
                        bool mut = cond->is_mutable && !enum_ty->is_const && !pay->is_const;
                        SemaType *ptr_ty = make_type(s, STY_PTR);
                        if (ptr_ty == NULL) return NULL;
                        ptr_ty->as.ptr.inner = mut ? pay : with_const(s, pay);
                        if (ptr_ty->as.ptr.inner == NULL) return NULL;
                        pat->resolved_bind_type = ptr_ty;
                    }
                }
            }
        } else {
            for (size_t j = 0u; j < arm->pat_count; j++) {
                CevSwitchPat *pat = &arm->pats[j];
                if (pat->kind != SPAT_EXPR) {
                    cev_diag_errorf(s->diags, pat->span,
                                    "expected integer or character constant in switch on '%s'",
                                    type_str(s, ct));
                    return NULL;
                }
                if (check_expr(s, pat->lit_expr) == NULL) return NULL;
                if (!coerce_expr(s, pat->lit_expr, ct)) return NULL;
                if (!extract_int_pat_value(pat->lit_expr, ct,
                                           &pat->resolved_i64, &pat->resolved_u64)) {
                    cev_diag_errorf(s->diags, pat->span, "invalid integer constant in switch case");
                    return NULL;
                }
                for (size_t k = 0u; k < int_count; k++) {
                    bool dup = ct->as.int_ty.is_signed
                                   ? (seen_s[k] == pat->resolved_i64)
                                   : (seen_u[k] == pat->resolved_u64);
                    if (dup) {
                        cev_diag_errorf_note(s->diags, pat->span, seen_spans[k],
                                             "previous case here",
                                             "duplicate switch case constant");
                        return NULL;
                    }
                }
                if (int_count == int_cap) {
                    size_t new_cap = int_cap == 0u ? 8u : int_cap * 2u;
                    int64_t *ns = cev_arena_alloc(s->arena, new_cap * sizeof(int64_t), sizeof(int64_t));
                    uint64_t *nu = cev_arena_alloc(s->arena, new_cap * sizeof(uint64_t), sizeof(uint64_t));
                    CevSpan *nsp = cev_arena_alloc(s->arena, new_cap * sizeof(CevSpan), sizeof(void *));
                    if (ns == NULL || nu == NULL || nsp == NULL) {
                        s->diags->oom = true;
                        return NULL;
                    }
                    if (int_count > 0u) {
                        memcpy(ns, seen_s, int_count * sizeof(int64_t));
                        memcpy(nu, seen_u, int_count * sizeof(uint64_t));
                        memcpy(nsp, seen_spans, int_count * sizeof(CevSpan));
                    }
                    seen_s = ns;
                    seen_u = nu;
                    seen_spans = nsp;
                    int_cap = new_cap;
                }
                seen_s[int_count] = pat->resolved_i64;
                seen_u[int_count] = pat->resolved_u64;
                seen_spans[int_count] = pat->span;
                int_count++;
            }
        }

        if (!push_scope(s)) return NULL;
        if (arm->is_else && arm->else_has_bind) {
            if (!(arm->else_bind_name.len == 1u && arm->else_bind_name.ptr[0] == '_')) {
                if (!declare_var(s, arm->else_bind_name, arm->else_bind_type, true,
                                 arm->else_bind_span, &arm->else_local_id)) {
                    pop_scope(s);
                    return NULL;
                }
            }
        } else if (!arm->is_else && (is_enum_switch || is_opt_switch) && arm->pat_count == 1u) {
            CevSwitchPat *pat = &arm->pats[0];
            if (pat->bind_kind == SBIND_VAL || pat->bind_kind == SBIND_PTR) {
                if (!declare_var(s, pat->bind_name, pat->resolved_bind_type, true,
                                 pat->bind_span, &pat->local_id)) {
                    pop_scope(s);
                    return NULL;
                }
            }
        }
        SemaType *bt = check_expr(s, arm->body);
        pop_scope(s);
        if (bt == NULL) return NULL;

        if (expr_diverges_from_arm(arm->body)) {
            arm->body_is_noreturn = true;
            continue;
        }
        if (bt->kind == STY_VOID) {
            has_void_arm = true;
            continue;
        }
        if (!has_value_arm) {
            has_value_arm = true;
            res_ty = bt;
        } else if (res_ty->kind == STY_NULL &&
                   (bt->kind == STY_PTR || bt->kind == STY_FN || bt->kind == STY_REENTRANT ||
                    (bt->kind == STY_ENUM && bt->as.enm.decl != NULL && !bt->as.enm.decl->is_result))) {
            SemaType *opt = make_opt_type(s, bt, e->span);
            if (opt == NULL) return NULL;
            for (size_t k = 0u; k <= i; k++) {
                CevSwitchArm *prev = &e->as.switch_expr.arms[k];
                if (!prev->body_is_noreturn && prev->body->sema_type != NULL &&
                    prev->body->sema_type->kind != STY_VOID) {
                    if (!coerce_expr(s, prev->body, opt)) return NULL;
                }
            }
            res_ty = opt;
        } else if (bt->kind == STY_NULL &&
                   (res_ty->kind == STY_PTR || res_ty->kind == STY_FN || res_ty->kind == STY_REENTRANT ||
                    (res_ty->kind == STY_ENUM && res_ty->as.enm.decl != NULL && !res_ty->as.enm.decl->is_result))) {
            SemaType *opt = make_opt_type(s, res_ty, e->span);
            if (opt == NULL) return NULL;
            for (size_t k = 0u; k <= i; k++) {
                CevSwitchArm *prev = &e->as.switch_expr.arms[k];
                if (!prev->body_is_noreturn && prev->body->sema_type != NULL &&
                    prev->body->sema_type->kind != STY_VOID) {
                    if (!coerce_expr(s, prev->body, opt)) return NULL;
                }
            }
            res_ty = opt;
        } else if (is_untyped_kind(res_ty->kind) && !is_untyped_kind(bt->kind)) {
            for (size_t k = 0u; k < i; k++) {
                CevSwitchArm *prev = &e->as.switch_expr.arms[k];
                if (!prev->body_is_noreturn && prev->body->sema_type != NULL &&
                    prev->body->sema_type->kind != STY_VOID) {
                    if (!coerce_expr(s, prev->body, bt)) return NULL;
                }
            }
            res_ty = bt;
        } else if (is_untyped_kind(bt->kind) && !is_untyped_kind(res_ty->kind)) {
            if (!coerce_expr(s, arm->body, res_ty)) return NULL;
        } else if ((res_ty->kind == STY_UNTYPED_INT && bt->kind == STY_UNTYPED_CHAR) ||
                   (res_ty->kind == STY_UNTYPED_CHAR && bt->kind == STY_UNTYPED_INT)) {
            res_ty = s->ty_untyped_int;
        } else if (res_ty->kind == STY_ENUM && res_ty->as.enm.decl != NULL &&
                   res_ty->as.enm.decl->is_result &&
                   same_base_type(res_ty->as.enm.decl->result_err_type, bt, false)) {
            if (!coerce_expr(s, arm->body, res_ty)) return NULL;
        } else if (bt->kind == STY_ENUM && bt->as.enm.decl != NULL &&
                   bt->as.enm.decl->is_result &&
                   same_base_type(bt->as.enm.decl->result_err_type, res_ty, false)) {
            for (size_t k = 0u; k < i; k++) {
                CevSwitchArm *prev = &e->as.switch_expr.arms[k];
                if (!prev->body_is_noreturn && prev->body->sema_type != NULL &&
                    prev->body->sema_type->kind != STY_VOID) {
                    if (!coerce_expr(s, prev->body, bt)) return NULL;
                }
            }
            res_ty = bt;
        } else if (res_ty->kind == STY_OPT && same_base_type(res_ty->as.opt.inner, bt, false)) {
            if (!coerce_expr(s, arm->body, res_ty)) return NULL;
        } else if (bt->kind == STY_OPT && same_base_type(bt->as.opt.inner, res_ty, false)) {
            for (size_t k = 0u; k < i; k++) {
                CevSwitchArm *prev = &e->as.switch_expr.arms[k];
                if (!prev->body_is_noreturn && prev->body->sema_type != NULL &&
                    prev->body->sema_type->kind != STY_VOID) {
                    if (!coerce_expr(s, prev->body, bt)) return NULL;
                }
            }
            res_ty = bt;
        } else if (!same_base_type(res_ty, bt, false)) {
            cev_diag_errorf(s->diags, arm->body->span,
                            "switch branch type '%s' is incompatible with previous branch type '%s'",
                            type_str(s, bt), type_str(s, res_ty));
            return NULL;
        }
    }

    if (has_value_arm && has_void_arm) {
        cev_diag_errorf(s->diags, e->span, "cannot mix value-producing and void branches in switch");
        return NULL;
    }

    if (is_opt_switch) {
        bool all_covered = opt_covered_null && opt_covered_some;
        if (all_covered && seen_else) {
            cev_diag_errorf(s->diags, else_span,
                            "redundant 'else' branch in exhaustive switch over '%s'",
                            type_str(s, opt_ty));
            ok = false;
        } else if (!all_covered && !seen_else) {
            cev_diag_errorf(s->diags, e->span,
                            "non-exhaustive switch over '%s': missing '%s' (or add 'else:')",
                            type_str(s, opt_ty),
                            !opt_covered_null ? "null" : ".Some(v)");
            ok = false;
        }
    } else if (is_enum_switch) {
        if (has_else_bind && !covered[0]) {
            cev_diag_errorf(s->diags, else_bind_arm->else_bind_span,
                            "binding 'else (%.*s)' requires '.Ok' to be handled explicitly in a 'case' arm",
                            (int)else_bind_arm->else_bind_name.len,
                            else_bind_arm->else_bind_name.ptr);
            return NULL;
        }
        bool all_covered = true;
        size_t missing_idx = 0u;
        for (size_t i = 0u; i < ed->variant_count; i++) {
            if (!covered[i]) {
                all_covered = false;
                missing_idx = i;
                break;
            }
        }
        if (all_covered && seen_else) {
            cev_diag_errorf(s->diags, else_span,
                            "redundant 'else' branch in exhaustive switch over '%.*s'",
                            (int)ed->name.len, ed->name.ptr);
            ok = false;
        } else if (!all_covered && !seen_else) {
            cev_diag_errorf(s->diags, e->span,
                            "non-exhaustive switch over '%.*s': missing variant '%.*s' (or add 'else:')",
                            (int)ed->name.len, ed->name.ptr,
                            (int)ed->variants[missing_idx].name.len,
                            ed->variants[missing_idx].name.ptr);
            ok = false;
        }
    } else if (!seen_else) {
        cev_diag_errorf(s->diags, e->span,
                        "switch on integer type '%s' requires an 'else:' branch",
                        type_str(s, ct));
        ok = false;
    }

    if (!ok) return NULL;
    if (has_value_arm) {
        e->as.switch_expr.is_value_switch = true;
        e->sema_type = res_ty;
    } else {
        e->as.switch_expr.is_value_switch = false;
        e->sema_type = s->ty_void;
    }
    return e->sema_type;
}


static CevGlobalDecl *lookup_global(const Sema *s, CevStr name) {
    return lookup_global_in_pkg(s, s->cur_pkg_id, name);
}

static bool is_const_global_init(const CevExpr *e) {
    if (e == NULL) return false;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN:
    case EXPR_TYPE_INFO:
    case EXPR_TYPE_OF:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN:
        return true;
    case EXPR_BUILTIN_CALL:
        return cev_str_eq_cstr(e->as.builtin.name, "@comptime");
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_OPT_UNWRAP:
    case EXPR_POSTFIX_RESULT_TRAP:
    case EXPR_POSTFIX_OK_OR:
    case EXPR_RESULT_LIFT:
        return false;
    case EXPR_OPT_LIFT:
        return is_const_global_init(e->as.unary.target);
    case EXPR_DOT_VARIANT:
        return e->as.dot_variant.enum_decl != NULL &&
               !e->as.dot_variant.enum_decl->has_payload;
    case EXPR_POSTFIX_ADDR: {
        const CevExpr *t = e->as.unary.target;
        return t != NULL &&
               ((t->kind == EXPR_IDENT && t->as.ident.is_global) ||
                (t->kind == EXPR_POSTFIX_FIELD && t->as.field.is_pkg_global));
    }
    case EXPR_POSTFIX_SLICE: {
        const CevExpr *t = e->as.slice.target;
        if (t == NULL || t->sema_type == NULL || t->sema_type->kind != STY_ARRAY) {
            return false;
        }
        bool is_glob = (t->kind == EXPR_IDENT && t->as.ident.is_global) ||
                       (t->kind == EXPR_POSTFIX_FIELD && t->as.field.is_pkg_global);
        if (!is_glob) return false;
        if (e->as.slice.lo != NULL &&
            (e->as.slice.lo->kind != EXPR_INT || e->as.slice.lo->as.num_lit.is_neg)) {
            return false;
        }
        if (e->as.slice.hi != NULL &&
            (e->as.slice.hi->kind != EXPR_INT || e->as.slice.hi->as.num_lit.is_neg)) {
            return false;
        }
        return true;
    }
    case EXPR_IDENT:
        return !e->as.ident.is_local && !e->as.ident.is_global &&
               e->sema_type != NULL && e->sema_type->kind == STY_FN;
    case EXPR_POSTFIX_FIELD:
        if (e->as.field.is_pkg_fn) return true;
        return e->as.field.is_enum_val && e->as.field.enum_decl != NULL &&
               !e->as.field.enum_decl->has_payload;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            if (!is_const_global_init(e->as.array_lit.elems[i])) return false;
        }
        return true;
    case EXPR_TUPLE_LIT:
        for (size_t i = 0u; i < e->as.tuple_lit.elem_count; i++) {
            if (!is_const_global_init(e->as.tuple_lit.elems[i])) return false;
        }
        return true;
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            if (!is_const_global_init(e->as.struct_lit.fields[i].value)) return false;
        }
        return true;
    case EXPR_CALL:
        return e->comptime_val != NULL;
    default:
        return false;
    }
}

static bool is_comptime_alloc_global(const CevProgram *prog, const CevGlobalDecl *gd) {
    if (prog == NULL || gd == NULL || gd->pkg_id >= prog->pkg_count) return false;
    return cev_str_eq_cstr(prog->pkgs[gd->pkg_id].name, "mem") &&
           cev_str_eq_cstr(gd->name, "comptime_alloc");
}

static bool resolve_reflect_types(Sema *s) {
    CevProgram *prog = s->prog;
    if (!prog->has_reflect_pkg) return true;
    uint32_t rpkg = prog->reflect_pkg_id;
    CevReflectTypes *rt = &prog->reflect;
    memset(rt, 0, sizeof(*rt));

    for (size_t i = 0u; i < prog->enum_count; i++) {
        CevEnumDecl *ed = prog->enums[i];
        if (ed->pkg_id != rpkg) continue;
        if (cev_str_eq_cstr(ed->name, "TypeNode")) rt->type_node_enum = ed;
        else if (cev_str_eq_cstr(ed->name, "FnKind")) rt->fn_kind_enum = ed;
    }
    for (size_t i = 0u; i < prog->struct_count; i++) {
        CevStructDecl *sd = prog->structs[i];
        if (sd->pkg_id != rpkg) continue;
        if (cev_str_eq_cstr(sd->name, "IntType")) rt->int_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "PointerType")) rt->pointer_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "SliceType")) rt->slice_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "ArrayType")) rt->array_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "TypeField")) rt->type_field_st = sd;
        else if (cev_str_eq_cstr(sd->name, "StructType")) rt->struct_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "TypeVariant")) rt->type_variant_st = sd;
        else if (cev_str_eq_cstr(sd->name, "EnumType")) rt->enum_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "ResultType")) rt->result_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "FnType")) rt->fn_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "ReentrantType")) rt->reentrant_type_st = sd;
        else if (cev_str_eq_cstr(sd->name, "TupleElem")) rt->tuple_elem_st = sd;
        else if (cev_str_eq_cstr(sd->name, "TupleType")) rt->tuple_type_st = sd;
    }
    if (rt->type_node_enum != NULL && rt->fn_kind_enum != NULL &&
        rt->int_type_st != NULL && rt->pointer_type_st != NULL &&
        rt->slice_type_st != NULL && rt->array_type_st != NULL &&
        rt->type_field_st != NULL && rt->struct_type_st != NULL &&
        rt->type_variant_st != NULL && rt->enum_type_st != NULL &&
        rt->result_type_st != NULL && rt->fn_type_st != NULL &&
        rt->reentrant_type_st != NULL && rt->tuple_elem_st != NULL &&
        rt->tuple_type_st != NULL && rt->type_node_enum->resolved_type != NULL) {
        SemaType *tn_const = with_const(s, rt->type_node_enum->resolved_type);
        SemaType *ptr_ty = make_type(s, STY_PTR);
        if (tn_const == NULL || ptr_ty == NULL) return false;
        ptr_ty->as.ptr.inner = tn_const;
        rt->type_node_ptr_ty = ptr_ty;
        rt->resolved = true;
    }
    return true;
}

static bool is_atomic_scalar_type(const SemaType *t, bool allow_ptr_and_bool) {
    if (t == NULL) return false;
    if (t->kind == STY_INT) return true;
    if (allow_ptr_and_bool &&
        (t->kind == STY_BOOL || t->kind == STY_PTR ||
         (t->kind == STY_OPT && t->as.opt.inner != NULL && t->as.opt.inner->kind == STY_PTR))) {
        return true;
    }
    return false;
}

static SemaType *check_expr(Sema *s, CevExpr *e) {
    if (e == NULL) return NULL;
    e->is_lvalue = false;
    e->is_mutable = false;

    switch (e->kind) {
    case EXPR_INT:
        e->sema_type = s->ty_untyped_int;
        return e->sema_type;
    case EXPR_FLOAT:
        e->sema_type = s->ty_untyped_float;
        return e->sema_type;
    case EXPR_STR:
        e->sema_type = s->ty_str;
        return e->sema_type;
    case EXPR_CHAR:
        e->sema_type = s->ty_untyped_char;
        return e->sema_type;
    case EXPR_BOOL:
        e->sema_type = s->ty_bool;
        return e->sema_type;
    case EXPR_NULL:
        e->sema_type = s->ty_null;
        return e->sema_type;
    case EXPR_DOT_VARIANT:
        if (e->as.dot_variant.has_arg) {
            if (check_expr(s, e->as.dot_variant.arg) == NULL) return NULL;
        }
        e->sema_type = s->ty_untyped_dot_variant;
        return e->sema_type;
    case EXPR_IDENT: {
        SemaVar *v = lookup_var(s, e->as.ident.name);
        if (v != NULL) {
            if (s->in_comptime_depth > 0u && v->comptime_depth < s->in_comptime_depth) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot reference runtime local variable '%.*s' inside '@comptime(...)'",
                                (int)e->as.ident.name.len, e->as.ident.name.ptr);
                return NULL;
            }
            e->as.ident.is_local = true;
            e->as.ident.local_id = v->local_id;
            e->sema_type = v->type;
            e->is_lvalue = true;
            e->is_mutable = !v->is_const && !v->type->is_const;
            return e->sema_type;
        }
        CevGlobalDecl *gd = lookup_global(s, e->as.ident.name);
        if (gd != NULL && gd->resolved_type != NULL) {
            if (is_comptime_alloc_global(s->prog, gd) && s->in_comptime_depth == 0u) {
                cev_diag_errorf(s->diags, e->span,
                                "'std/mem.comptime_alloc' can only be used inside '@comptime(...)'");
                return NULL;
            }
            e->as.ident.is_local = false;
            e->as.ident.is_global = true;
            e->as.ident.global_decl = gd;
            e->sema_type = gd->resolved_type;
            e->is_lvalue = true;
            e->is_mutable = !gd->is_const && !gd->resolved_type->is_const;
            return e->sema_type;
        }
        CevFnDecl *fn = lookup_fn(s, e->as.ident.name);
        if (fn != NULL) {
            bool is_root_hook = (fn->pkg_id == 0u &&
                                 (cev_str_eq_cstr(fn->name, "main") ||
                                  cev_str_eq_cstr(fn->name, "on_exit")));
            if (s->runtime_mode != CEV_RT_NONE &&
                (is_root_hook || is_pkg_lifecycle_name(fn->name))) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot reference %s '%.*s' as a value",
                                cev_str_eq_cstr(fn->name, "main") ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
                return NULL;
            }
            e->as.ident.is_local = false;
            /* Function identifier used as a value: async functions must lower as Track 2 frames. */
            if (fn->is_reentrant) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot take 'reentrant fn' '%.*s' as a function pointer value; call it to obtain a handle",
                                (int)fn->name.len, fn->name.ptr);
                return NULL;
            }
            if (fn->is_inline) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot take 'inline fn' '%.*s' as a function pointer value",
                                (int)fn->name.len, fn->name.ptr);
                return NULL;
            }
            if (fn->is_comptime) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot take 'comptime fn' '%.*s' as a function pointer value",
                                (int)fn->name.len, fn->name.ptr);
                return NULL;
            }
            if (!fn->is_sync && !fn->is_extern) {
                fn->lower_as_frame = true;
            }
            SemaType *ft = make_fn_decl_type(s, fn);
            if (ft == NULL) return NULL;
            e->sema_type = ft;
            return e->sema_type;
        }
        cev_diag_errorf(s->diags, e->span, "use of undeclared identifier '%.*s'",
                        (int)e->as.ident.name.len, e->as.ident.name.ptr);
        return NULL;
    }
    case EXPR_TYPE_ARG:
        cev_diag_errorf(s->diags, e->span, "type expression is only allowed in comptime context");
        return NULL;
    case EXPR_EMIT_STRUCT:
        cev_diag_errorf(s->diags, e->span, "'@emit struct' is only allowed inside 'comptime fn'");
        return NULL;
    case EXPR_EMIT_ENUM:
        cev_diag_errorf(s->diags, e->span, "'@emit enum' is only allowed inside 'comptime fn'");
        return NULL;
    case EXPR_STRUCT_LIT: {
        SemaType *ty = NULL;
        if (e->as.struct_lit.type_expr != NULL) {
            ty = resolve_type(s, e->as.struct_lit.type_expr);
        } else {
            CevType tmp_named;
            tmp_named.kind = TY_NAMED;
            tmp_named.span = e->span;
            tmp_named.as.named.pkg_alias = e->as.struct_lit.pkg_alias;
            tmp_named.as.named.name = e->as.struct_lit.type_name;
            ty = resolve_type(s, &tmp_named);
        }
        if (ty == NULL) return NULL;
        if (ty->kind != STY_STRUCT) {
            cev_diag_errorf(s->diags, e->span, "'%s' is not a struct type",
                            type_str(s, ty));
            return NULL;
        }
        CevStructDecl *sd = ty->as.strct.decl;
        if (sd->pkg_id != s->cur_pkg_id && !sd->is_pub) {
            CevStr pn = pkg_display_name(s, sd->pkg_id);
            cev_diag_errorf(s->diags, e->span,
                            "cannot construct private struct '%.*s' from package '%.*s'",
                            (int)sd->name.len, sd->name.ptr, (int)pn.len, pn.ptr);
            return NULL;
        }
        bool *seen = NULL;
        if (sd->field_count > 0u) {
            seen = cev_arena_alloc(s->arena, sd->field_count * sizeof(bool), 1u);
            if (seen == NULL) {
                s->diags->oom = true;
                return NULL;
            }
        }
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            CevStructInitField *init_f = &e->as.struct_lit.fields[i];
            size_t found_idx = SIZE_MAX;
            for (size_t j = 0u; j < sd->field_count; j++) {
                if (cev_str_eq(sd->fields[j].name, init_f->name)) {
                    found_idx = j;
                    break;
                }
            }
            if (found_idx == SIZE_MAX) {
                cev_diag_errorf(s->diags, init_f->span,
                                "struct '%.*s' has no field '%.*s'",
                                (int)sd->name.len, sd->name.ptr,
                                (int)init_f->name.len, init_f->name.ptr);
                return NULL;
            }
            if (seen[found_idx]) {
                cev_diag_errorf(s->diags, init_f->span,
                                "duplicate field '%.*s' in struct literal",
                                (int)init_f->name.len, init_f->name.ptr);
                return NULL;
            }
            seen[found_idx] = true;
            if (check_expr(s, init_f->value) == NULL) return NULL;
            if (sd->fields[found_idx].resolved_type != NULL) {
                if (!coerce_expr(s, init_f->value, sd->fields[found_idx].resolved_type)) {
                    return NULL;
                }
            }
        }
        for (size_t j = 0u; j < sd->field_count; j++) {
            if (!seen[j]) {
                cev_diag_errorf(s->diags, e->span,
                                "missing field '%.*s' in '%.*s' literal",
                                (int)sd->fields[j].name.len, sd->fields[j].name.ptr,
                                (int)sd->name.len, sd->name.ptr);
                return NULL;
            }
        }
        e->sema_type = ty;
        return e->sema_type;
    }
    case EXPR_ARRAY_LIT: {
        if (e->as.array_lit.elem_count == 0u) {
            e->sema_type = s->ty_untyped_empty_slice;
            return e->sema_type;
        }
        SemaType *elem_ty = NULL;
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            SemaType *et = check_expr(s, e->as.array_lit.elems[i]);
            if (et == NULL) return NULL;
            if (elem_ty == NULL) {
                elem_ty = et;
            } else if (is_untyped_kind(elem_ty->kind) && !is_untyped_kind(et->kind)) {
                elem_ty = et;
            } else if (elem_ty->kind == STY_UNTYPED_CHAR && et->kind == STY_UNTYPED_INT) {
                elem_ty = s->ty_untyped_int;
            }
        }
        if (elem_ty != NULL && !is_untyped_kind(elem_ty->kind)) {
            for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
                if (!coerce_expr(s, e->as.array_lit.elems[i], elem_ty)) return NULL;
            }
        }
        SemaType *arr = make_type(s, STY_ARRAY);
        if (arr == NULL) return NULL;
        arr->as.array.len = (uint64_t)e->as.array_lit.elem_count;
        arr->as.array.elem = elem_ty;
        e->sema_type = arr;
        return e->sema_type;
    }
    case EXPR_TUPLE_LIT: {
        size_t n = e->as.tuple_lit.elem_count;
        if (n == 0u) {
            e->sema_type = s->ty_void;
            return s->ty_void;
        }
        SemaType **elems = cev_arena_alloc(s->arena, n * sizeof(SemaType *), sizeof(void *));
        if (elems == NULL) {
            s->diags->oom = true;
            return NULL;
        }
        for (size_t i = 0u; i < n; i++) {
            SemaType *et = check_expr(s, e->as.tuple_lit.elems[i]);
            if (et == NULL) return NULL;
            elems[i] = et;
        }
        SemaType *tup = make_type(s, STY_TUPLE);
        if (tup == NULL) return NULL;
        tup->as.tuple.elems = elems;
        tup->as.tuple.elem_count = n;
        e->sema_type = tup;
        return tup;
    }
    case EXPR_POSTFIX_TUPLE_INDEX: {
        CevExpr *target = e->as.tuple_index.target;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, target)) return NULL;
        tt = target->sema_type;
        if (tt->kind == STY_VOID) {
            cev_diag_errorf(s->diags, e->span, "cannot index empty tuple '()'");
            return NULL;
        }
        if (tt->kind != STY_TUPLE) {
            cev_diag_errorf(s->diags, e->span,
                            "tuple index '.%zu' requires a tuple type, got '%s'",
                            e->as.tuple_index.index, type_str(s, tt));
            return NULL;
        }
        if (e->as.tuple_index.index >= tt->as.tuple.elem_count) {
            cev_diag_errorf(s->diags, e->span,
                            "tuple index '.%zu' out of bounds for tuple '%s' of length %zu",
                            e->as.tuple_index.index, type_str(s, tt), tt->as.tuple.elem_count);
            return NULL;
        }
        SemaType *et = tt->as.tuple.elems[e->as.tuple_index.index];
        e->sema_type = et;
        e->is_lvalue = target->is_lvalue;
        e->is_mutable = target->is_mutable && !et->is_const;
        return et;
    }
    case EXPR_POSTFIX_DEREF: {
        SemaType *tt = check_expr(s, e->as.unary.target);
        if (tt == NULL) return NULL;
        if (tt->kind == STY_OPT && tt->as.opt.inner != NULL && tt->as.opt.inner->kind == STY_PTR) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot dereference optional pointer '%s'; unwrap with '.?' or 'switch' first",
                            type_str(s, tt));
            return NULL;
        }
        if (tt->kind != STY_PTR) {
            cev_diag_errorf(s->diags, e->span, "cannot dereference non-pointer type '%s'",
                            type_str(s, tt));
            return NULL;
        }
        e->sema_type = tt->as.ptr.inner;
        e->is_lvalue = true;
        e->is_mutable = !tt->as.ptr.inner->is_const;
        return e->sema_type;
    }
    case EXPR_POSTFIX_ADDR: {
        CevExpr *target = e->as.unary.target;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (tt->kind == STY_VOID) {
            cev_diag_errorf(
                s->diags, e->span,
                "cannot take address '.&' of 'void' ('()') value; '.* void' is an opaque pointer type");
            return NULL;
        }
        if (!target->is_lvalue) {
            cev_diag_errorf(s->diags, e->span, "cannot take address '.&' of non-lvalue");
            return NULL;
        }
        mark_lvalue_root_addr_taken(s, target);
        SemaType *ptr = make_type(s, STY_PTR);
        if (ptr == NULL) return NULL;
        ptr->as.ptr.inner = target->is_mutable ? tt : with_const(s, tt);
        if (ptr->as.ptr.inner == NULL) return NULL;
        e->sema_type = ptr;
        return e->sema_type;
    }
    case EXPR_RESULT_LIFT:
    case EXPR_OPT_LIFT:
        return e->sema_type;
    case EXPR_POSTFIX_OPT_UNWRAP: {
        CevExpr *target = e->as.unary.target;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (tt->kind != STY_OPT || tt->as.opt.inner == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "'.?' requires an optional type '?T', got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        e->sema_type = tt->as.opt.inner;
        return e->sema_type;
    }
    case EXPR_POSTFIX_RESULT_TRAP: {
        CevExpr *target = e->as.unary.target;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (tt->kind != STY_ENUM || tt->as.enm.decl == NULL || !tt->as.enm.decl->is_result) {
            cev_diag_errorf(s->diags, e->span,
                            "'.@unwrap()' requires an error union 'T ! E', got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        e->sema_type = tt->as.enm.decl->result_ok_type;
        return e->sema_type;
    }
    case EXPR_POSTFIX_OK_OR: {
        CevExpr *target = e->as.ok_or.target;
        CevExpr *err_expr = e->as.ok_or.err_expr;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (tt->kind != STY_OPT || tt->as.opt.inner == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "'.@ok_or(...)' requires an optional type '?T', got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        SemaType *et = check_expr(s, err_expr);
        if (et == NULL) return NULL;
        if (et->kind == STY_UNTYPED_DOT_VARIANT) {
            e->sema_type = s->ty_untyped_dot_variant;
            return e->sema_type;
        }
        SemaType *res_ty = make_result_type(s, tt->as.opt.inner, et, e->span, target->span, err_expr->span);
        if (res_ty == NULL) return NULL;
        e->sema_type = res_ty;
        return e->sema_type;
    }
    case EXPR_POSTFIX_UNWRAP: {
        CevExpr *target = e->as.unary.target;
        e->as.unary.resolved_handler = NULL;
        if (target->kind == EXPR_POSTFIX_UNWRAP) {
            cev_diag_errorf(s->diags, e->span,
                            "chained '!!' unwrap is not allowed; error unions cannot be nested");
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_handler) {
            cev_diag_errorf(s->diags, e->span,
                            "'!' error propagation is not allowed inside an error handler");
            return NULL;
        }
        for (TargetFrame *tf = s->targets; tf != NULL; tf = tf->parent) {
            if (tf->in_defer) {
                cev_diag_errorf(s->diags, e->span,
                                "'!' error propagation is not allowed inside 'defer'");
                return NULL;
            }
        }
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        bool fn_returns_result = (s->cur_ret_type != NULL &&
                                  s->cur_ret_type->kind == STY_ENUM &&
                                  s->cur_ret_type->as.enm.decl != NULL &&
                                  s->cur_ret_type->as.enm.decl->is_result);
        if (target->kind == EXPR_POSTFIX_OK_OR && tt->kind == STY_UNTYPED_DOT_VARIANT &&
            fn_returns_result) {
            SemaType *fn_err = s->cur_ret_type->as.enm.decl->result_err_type;
            SemaType *opt_in = target->as.ok_or.target->sema_type->as.opt.inner;
            SemaType *res_ty = make_result_type(s, opt_in, fn_err, target->span,
                                                target->as.ok_or.target->span,
                                                target->as.ok_or.err_expr->span);
            if (res_ty == NULL || !coerce_expr(s, target, res_ty)) return NULL;
            tt = target->sema_type;
        }
        if (tt->kind != STY_ENUM || tt->as.enm.decl == NULL || !tt->as.enm.decl->is_result) {
            cev_diag_errorf(s->diags, e->span,
                            "'!' requires an error union 'T ! E', got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        SemaType *expr_err = tt->as.enm.decl->result_err_type;
        if (fn_returns_result) {
            SemaType *fn_err = s->cur_ret_type->as.enm.decl->result_err_type;
            if (!same_base_type(expr_err, fn_err, false)) {
                CevFnDecl *h = lookup_pkg_handler_conv(s, s->cur_pkg_id, expr_err, fn_err);
                if (h == NULL) {
                    h = lookup_pkg_handler_trap(s, s->cur_pkg_id, expr_err);
                }
                if (h == NULL) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "error type mismatch in '!': expression has error '%s', enclosing function returns error '%s' (handle with 'switch' or declare a package 'handler')",
                        type_str(s, expr_err), type_str(s, fn_err));
                    return NULL;
                }
                e->as.unary.resolved_handler = h;
            }
        } else {
            CevFnDecl *h = lookup_pkg_handler_trap(s, s->cur_pkg_id, expr_err);
            if (h == NULL) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "'!' can only be used inside a function returning 'T ! E' or with a package 'handler (%s) trap'",
                    type_str(s, expr_err));
                return NULL;
            }
            e->as.unary.resolved_handler = h;
        }
        e->sema_type = tt->as.enm.decl->result_ok_type;
        return e->sema_type;
    }
    case EXPR_POSTFIX_INDEX: {
        CevExpr *target = e->as.index.target;
        CevExpr *idx = e->as.index.index;
        SemaType *tt = check_expr(s, target);
        SemaType *it = check_expr(s, idx);
        if (tt == NULL || it == NULL) return NULL;
        if (tt->kind != STY_ARRAY && tt->kind != STY_SLICE && tt->kind != STY_STR) {
            cev_diag_errorf(s->diags, e->span, "cannot index non-indexable type '%s'",
                            type_str(s, tt));
            return NULL;
        }
        if (!finalize_default_type(s, target)) return NULL;
        tt = target->sema_type;
        if (it->kind == STY_UNTYPED_INT || it->kind == STY_UNTYPED_CHAR) {
            if (!coerce_expr(s, idx, s->ty_usize)) return NULL;
            it = idx->sema_type;
        } else if (!is_integer(it)) {
            cev_diag_errorf(s->diags, idx->span, "index must be an integer type");
            return NULL;
        }
        if (tt->kind == STY_ARRAY) {
            if (idx->kind == EXPR_INT && !idx->as.num_lit.is_neg) {
                uint64_t val = 0u;
                if (parse_u64_literal(idx->as.num_lit.text, &val) && val >= tt->as.array.len) {
                    cev_diag_errorf(s->diags, idx->span,
                                    "array index %llu out of bounds for length %llu",
                                    (unsigned long long)val, (unsigned long long)tt->as.array.len);
                    return NULL;
                }
            }
            SemaType *elem = tt->as.array.elem;
            bool mut = target->is_lvalue && target->is_mutable && !elem->is_const;
            e->sema_type = mut ? elem : with_const(s, elem);
            e->is_lvalue = target->is_lvalue;
            e->is_mutable = mut;
            return e->sema_type;
        }
        if (tt->kind == STY_SLICE) {
            SemaType *elem = tt->as.slice.elem;
            bool mut = !elem->is_const;
            e->sema_type = elem;
            e->is_lvalue = true;
            e->is_mutable = mut;
            return e->sema_type;
        }
        /* STY_STR: read-only byte u8 */
        e->sema_type = with_const(s, s->ty_u8);
        e->is_lvalue = false;
        e->is_mutable = false;
        return e->sema_type;
    }
    case EXPR_POSTFIX_SLICE: {
        CevExpr *target = e->as.slice.target;
        CevExpr *lo = e->as.slice.lo;
        CevExpr *hi = e->as.slice.hi;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, target)) return NULL;
        tt = target->sema_type;
        uint64_t lo_val = 0u, hi_val = 0u;
        bool has_lo_const = false, has_hi_const = false;
        if (lo != NULL) {
            SemaType *lt = check_expr(s, lo);
            if (lt == NULL) return NULL;
            if (lt->kind == STY_UNTYPED_INT || lt->kind == STY_UNTYPED_CHAR) {
                if (!coerce_expr(s, lo, s->ty_usize)) return NULL;
            } else if (!is_integer(lt)) {
                cev_diag_errorf(s->diags, lo->span, "slice lower bound must be an integer type");
                return NULL;
            }
            if (lo->kind == EXPR_INT && !lo->as.num_lit.is_neg &&
                parse_u64_literal(lo->as.num_lit.text, &lo_val)) {
                has_lo_const = true;
            }
        } else {
            lo_val = 0u;
            has_lo_const = true;
        }
        if (hi != NULL) {
            SemaType *ht = check_expr(s, hi);
            if (ht == NULL) return NULL;
            if (ht->kind == STY_UNTYPED_INT || ht->kind == STY_UNTYPED_CHAR) {
                if (!coerce_expr(s, hi, s->ty_usize)) return NULL;
            } else if (!is_integer(ht)) {
                cev_diag_errorf(s->diags, hi->span, "slice upper bound must be an integer type");
                return NULL;
            }
            if (hi->kind == EXPR_INT && !hi->as.num_lit.is_neg &&
                parse_u64_literal(hi->as.num_lit.text, &hi_val)) {
                has_hi_const = true;
            }
        }
        if (has_lo_const && has_hi_const && lo_val > hi_val) {
            cev_diag_errorf(s->diags, e->span,
                            "slice lower bound %llu exceeds upper bound %llu",
                            (unsigned long long)lo_val, (unsigned long long)hi_val);
            return NULL;
        }
        if (tt->kind == STY_ARRAY) {
            if (!target->is_lvalue) {
                cev_diag_errorf(s->diags, target->span,
                                "cannot slice temporary/non-addressable array value; bind it to a variable first");
                return NULL;
            }
            mark_lvalue_root_addr_taken(s, target);
            uint64_t arr_len = tt->as.array.len;
            if (has_lo_const && lo_val > arr_len) {
                cev_diag_errorf(s->diags, lo ? lo->span : e->span,
                                "slice lower bound %llu out of bounds for array length %llu",
                                (unsigned long long)lo_val, (unsigned long long)arr_len);
                return NULL;
            }
            if (has_hi_const && hi_val > arr_len) {
                cev_diag_errorf(s->diags, hi->span,
                                "slice upper bound %llu out of bounds for array length %llu",
                                (unsigned long long)hi_val, (unsigned long long)arr_len);
                return NULL;
            }
            SemaType *elem = tt->as.array.elem;
            bool mut = target->is_mutable && !elem->is_const;
            SemaType *sl = make_type(s, STY_SLICE);
            if (sl == NULL) return NULL;
            sl->as.slice.elem = mut ? elem : with_const(s, elem);
            if (sl->as.slice.elem == NULL) return NULL;
            e->sema_type = sl;
            return e->sema_type;
        }
        if (tt->kind == STY_SLICE) {
            SemaType *sl = make_type(s, STY_SLICE);
            if (sl == NULL) return NULL;
            sl->as.slice.elem = tt->as.slice.elem;
            e->sema_type = sl;
            return e->sema_type;
        }
        if (tt->kind == STY_STR) {
            e->sema_type = s->ty_str;
            return e->sema_type;
        }
        if (tt->kind == STY_PTR) {
            if (hi == NULL) {
                cev_diag_errorf(s->diags, e->span,
                                "slicing pointer '%s' requires an explicit upper bound 'p[lo..hi]'",
                                type_str(s, tt));
                return NULL;
            }
            if (tt->as.ptr.inner->kind == STY_VOID) {
                cev_diag_errorf(s->diags, e->span, "cannot slice pointer to 'void'");
                return NULL;
            }
            SemaType *sl = make_type(s, STY_SLICE);
            if (sl == NULL) return NULL;
            sl->as.slice.elem = tt->as.ptr.inner;
            e->sema_type = sl;
            return e->sema_type;
        }
        cev_diag_errorf(s->diags, e->span, "cannot slice type '%s'", type_str(s, tt));
        return NULL;
    }
    case EXPR_POSTFIX_FIELD: {
        CevExpr *target = e->as.field.target;
        /* Qualified enum value: pkg.Enum.Variant */
        if (target->kind == EXPR_POSTFIX_FIELD &&
            target->as.field.target->kind == EXPR_IDENT &&
            lookup_var(s, target->as.field.target->as.ident.name) == NULL &&
            lookup_global(s, target->as.field.target->as.ident.name) == NULL &&
            lookup_fn(s, target->as.field.target->as.ident.name) == NULL) {
            uint32_t target_pkg = 0u;
            if (resolve_import_alias(s, target->as.field.target->as.ident.name, &target_pkg)) {
                bool priv_err = false;
                CevEnumDecl *ed = resolve_enum_name_in_pkg(s, target_pkg, target->as.field.field,
                                                           true, target->span, &priv_err);
                if (priv_err) return NULL;
                if (ed != NULL) {
                    size_t vidx = 0u;
                    if (!find_enum_variant(ed, e->as.field.field, &vidx)) {
                        cev_diag_errorf(s->diags, e->span,
                                        "enum '%.*s' has no variant '%.*s'",
                                        (int)ed->name.len, ed->name.ptr,
                                        (int)e->as.field.field.len, e->as.field.field.ptr);
                        return NULL;
                    }
                    if (ed->variants[vidx].resolved_payload != NULL) {
                        cev_diag_errorf(
                            s->diags, e->span,
                            "enum variant '%.*s.%.*s' requires a payload argument of type '%s'",
                            (int)ed->name.len, ed->name.ptr,
                            (int)e->as.field.field.len, e->as.field.field.ptr,
                            type_str(s, ed->variants[vidx].resolved_payload));
                        return NULL;
                    }
                    e->as.field.is_enum_val = true;
                    e->as.field.enum_decl = ed;
                    e->as.field.variant_idx = vidx;
                    e->sema_type = ed->resolved_type;
                    return e->sema_type;
                }
            }
        }
        /* Qualified package symbol: pkg.GLOBAL or pkg.fn (as value) */
        if (target->kind == EXPR_IDENT &&
            lookup_var(s, target->as.ident.name) == NULL &&
            lookup_global(s, target->as.ident.name) == NULL &&
            lookup_fn(s, target->as.ident.name) == NULL) {
            uint32_t target_pkg = 0u;
            if (resolve_import_alias(s, target->as.ident.name, &target_pkg)) {
                CevStr pn = pkg_display_name(s, target_pkg);
                CevGlobalDecl *gd = lookup_global_in_pkg(s, target_pkg, e->as.field.field);
                if (gd != NULL && gd->resolved_type != NULL) {
                    if (target_pkg != s->cur_pkg_id && !gd->is_pub) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot access private global '%.*s' from package '%.*s'",
                                        (int)gd->name.len, gd->name.ptr, (int)pn.len, pn.ptr);
                        return NULL;
                    }
                    if (is_comptime_alloc_global(s->prog, gd) && s->in_comptime_depth == 0u) {
                        cev_diag_errorf(s->diags, e->span,
                                        "'std/mem.comptime_alloc' can only be used inside '@comptime(...)'");
                        return NULL;
                    }
                    e->as.field.is_pkg_global = true;
                    e->as.field.global_decl = gd;
                    e->sema_type = gd->resolved_type;
                    e->is_lvalue = true;
                    e->is_mutable = !gd->is_const && !gd->resolved_type->is_const;
                    return e->sema_type;
                }
                CevFnDecl *fn = lookup_fn_in_pkg(s, target_pkg, e->as.field.field);
                if (fn != NULL) {
                    if (target_pkg != s->cur_pkg_id &&
                        (cev_str_eq_cstr(fn->name, "main") ||
                         cev_str_eq_cstr(fn->name, "on_exit") ||
                         is_pkg_lifecycle_name(fn->name))) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot access %s '%.*s' from package '%.*s'",
                                        cev_str_eq_cstr(fn->name, "main") ? "entry function" : "lifecycle hook",
                                        (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
                        return NULL;
                    }
                    if (target_pkg != s->cur_pkg_id && !fn->is_pub) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot access private function '%.*s' from package '%.*s'",
                                        (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
                        return NULL;
                    }
                    if (!fn->is_sync && !fn->is_extern) {
                        fn->lower_as_frame = true;
                    }
                    if (fn->is_reentrant) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot take 'reentrant fn' '%.*s' as a function pointer value; call it to obtain a handle",
                                        (int)fn->name.len, fn->name.ptr);
                        return NULL;
                    }
                    if (fn->is_inline) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot take 'inline fn' '%.*s' as a function pointer value",
                                        (int)fn->name.len, fn->name.ptr);
                        return NULL;
                    }
                    if (fn->is_comptime) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot take 'comptime fn' '%.*s' as a function pointer value",
                                        (int)fn->name.len, fn->name.ptr);
                        return NULL;
                    }
                    e->as.field.is_pkg_fn = true;
                    e->as.field.fn_decl = fn;
                    SemaType *ft = make_fn_decl_type(s, fn);
                    if (ft == NULL) return NULL;
                    e->sema_type = ft;
                    return e->sema_type;
                }
                cev_diag_errorf(s->diags, e->span, "package '%.*s' has no symbol '%.*s'",
                                (int)target->as.ident.name.len, target->as.ident.name.ptr,
                                (int)e->as.field.field.len, e->as.field.field.ptr);
                return NULL;
            }
            CevEnumDecl *ed = resolve_enum_name(s, target->as.ident.name);
            if (ed != NULL) {
                size_t vidx = 0u;
                if (!find_enum_variant(ed, e->as.field.field, &vidx)) {
                    cev_diag_errorf(s->diags, e->span,
                                    "enum '%.*s' has no variant '%.*s'",
                                    (int)ed->name.len, ed->name.ptr,
                                    (int)e->as.field.field.len, e->as.field.field.ptr);
                    return NULL;
                }
                if (ed->variants[vidx].resolved_payload != NULL) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "enum variant '%.*s.%.*s' requires a payload argument of type '%s'",
                        (int)ed->name.len, ed->name.ptr,
                        (int)e->as.field.field.len, e->as.field.field.ptr,
                        type_str(s, ed->variants[vidx].resolved_payload));
                    return NULL;
                }
                e->as.field.is_enum_val = true;
                e->as.field.enum_decl = ed;
                e->as.field.variant_idx = vidx;
                e->sema_type = ed->resolved_type;
                return e->sema_type;
            }
        }
        if (target->kind == EXPR_CALL) {
            size_t errs_before = s->diags->error_count;
            SemaType *ct_ty = NULL;
            if (try_eval_comptime_type_call_expr(s, target, &ct_ty)) {
                if (ct_ty->kind != STY_ENUM) {
                    cev_diag_errorf(s->diags, e->span,
                                    "cannot access '.%.*s' on non-enum comptime type '%s'",
                                    (int)e->as.field.field.len, e->as.field.field.ptr,
                                    type_str(s, ct_ty));
                    return NULL;
                }
                CevEnumDecl *ed = ct_ty->as.enm.decl;
                size_t vidx = 0u;
                if (!find_enum_variant(ed, e->as.field.field, &vidx)) {
                    cev_diag_errorf(s->diags, e->span,
                                    "enum '%.*s' has no variant '%.*s'",
                                    (int)ed->name.len, ed->name.ptr,
                                    (int)e->as.field.field.len, e->as.field.field.ptr);
                    return NULL;
                }
                if (ed->variants[vidx].resolved_payload != NULL) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "enum variant '%.*s.%.*s' requires a payload argument of type '%s'",
                        (int)ed->name.len, ed->name.ptr,
                        (int)e->as.field.field.len, e->as.field.field.ptr,
                        type_str(s, ed->variants[vidx].resolved_payload));
                    return NULL;
                }
                e->as.field.is_enum_val = true;
                e->as.field.enum_decl = ed;
                e->as.field.variant_idx = vidx;
                e->sema_type = ed->resolved_type;
                return e->sema_type;
            }
            if (s->diags->error_count > errs_before) return NULL;
        }
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (tt->kind == STY_ENUM) {
            cev_diag_errorf(
                s->diags, e->span,
                "cannot access field '.%.*s' directly on enum '%s'; use 'switch' or '.@tag'",
                (int)e->as.field.field.len, e->as.field.field.ptr, type_str(s, tt));
            return NULL;
        }
        if (tt->kind == STY_ARRAY) {
            if (!finalize_default_type(s, target)) return NULL;
            if (cev_str_eq_cstr(e->as.field.field, "len")) {
                e->sema_type = s->ty_usize;
                return e->sema_type;
            }
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                if (!target->is_lvalue) {
                    cev_diag_errorf(s->diags, e->span, "cannot take '.ptr' of non-lvalue array");
                    return NULL;
                }
                mark_lvalue_root_addr_taken(s, target);
                SemaType *elem = tt->as.array.elem;
                bool mut = target->is_mutable && !elem->is_const;
                SemaType *ptr = make_type(s, STY_PTR);
                if (ptr == NULL) return NULL;
                ptr->as.ptr.inner = mut ? elem : with_const(s, elem);
                if (ptr->as.ptr.inner == NULL) return NULL;
                e->sema_type = ptr;
                return e->sema_type;
            }
            cev_diag_errorf(s->diags, e->span, "array has no field '%.*s'",
                            (int)e->as.field.field.len, e->as.field.field.ptr);
            return NULL;
        }
        if (tt->kind == STY_SLICE) {
            if (cev_str_eq_cstr(e->as.field.field, "len")) {
                e->sema_type = s->ty_usize;
                return e->sema_type;
            }
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                SemaType *ptr = make_type(s, STY_PTR);
                if (ptr == NULL) return NULL;
                ptr->as.ptr.inner = tt->as.slice.elem;
                e->sema_type = ptr;
                return e->sema_type;
            }
            cev_diag_errorf(s->diags, e->span, "slice has no field '%.*s'",
                            (int)e->as.field.field.len, e->as.field.field.ptr);
            return NULL;
        }
        if (tt->kind == STY_STR) {
            if (cev_str_eq_cstr(e->as.field.field, "len")) {
                e->sema_type = s->ty_usize;
                return e->sema_type;
            }
            if (cev_str_eq_cstr(e->as.field.field, "ptr")) {
                SemaType *ptr = make_type(s, STY_PTR);
                if (ptr == NULL) return NULL;
                ptr->as.ptr.inner = with_const(s, s->ty_u8);
                if (ptr->as.ptr.inner == NULL) return NULL;
                e->sema_type = ptr;
                return e->sema_type;
            }
            cev_diag_errorf(s->diags, e->span, "string has no field '%.*s'",
                            (int)e->as.field.field.len, e->as.field.field.ptr);
            return NULL;
        }
        if (tt->kind == STY_STRUCT) {
            const CevStructDecl *sd = tt->as.strct.decl;
            if (sd->pkg_id != s->cur_pkg_id && !sd->is_pub) {
                CevStr pn = pkg_display_name(s, sd->pkg_id);
                cev_diag_errorf(s->diags, e->span,
                                "cannot access field '%.*s' of private struct '%.*s' from package '%.*s'",
                                (int)e->as.field.field.len, e->as.field.field.ptr,
                                (int)sd->name.len, sd->name.ptr, (int)pn.len, pn.ptr);
                return NULL;
            }
            for (size_t i = 0u; i < sd->field_count; i++) {
                if (cev_str_eq(sd->fields[i].name, e->as.field.field)) {
                    SemaType *ft = sd->fields[i].resolved_type;
                    if (ft == NULL) return NULL;
                    bool mut = target->is_lvalue && target->is_mutable && !ft->is_const;
                    e->sema_type = mut ? ft : with_const(s, ft);
                    e->is_lvalue = target->is_lvalue;
                    e->is_mutable = mut;
                    return e->sema_type;
                }
            }
            cev_diag_errorf(s->diags, e->span, "struct '%.*s' has no field '%.*s'",
                            (int)sd->name.len, sd->name.ptr,
                            (int)e->as.field.field.len, e->as.field.field.ptr);
            return NULL;
        }
        cev_diag_errorf(s->diags, e->span, "type '%s' has no field '%.*s'",
                        type_str(s, tt), (int)e->as.field.field.len, e->as.field.field.ptr);
        return NULL;
    }
    case EXPR_POSTFIX_CAST: {
        SemaType *src_ty = check_expr(s, e->as.cast.target);
        SemaType *dst_ty = resolve_type(s, e->as.cast.type);
        if (src_ty == NULL || dst_ty == NULL) return NULL;
        if (is_untyped_kind(src_ty->kind)) {
            if (src_ty->kind == STY_NULL && dst_ty->kind == STY_OPT) {
                if (!coerce_expr(s, e->as.cast.target, dst_ty)) return NULL;
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
            if (src_ty->kind == STY_NULL && (dst_ty->kind == STY_PTR || dst_ty->kind == STY_FN)) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot .@cast 'null' to non-null type '%s'; use optional '?%s'",
                                type_str(s, dst_ty), type_str(s, dst_ty));
                return NULL;
            }
            if (src_ty->kind == STY_UNTYPED_EMPTY_SLICE && dst_ty->kind == STY_SLICE) {
                if (!coerce_expr(s, e->as.cast.target, dst_ty)) return NULL;
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
            if ((src_ty->kind == STY_UNTYPED_INT &&
                 (dst_ty->kind == STY_INT || dst_ty->kind == STY_FLOAT)) ||
                (src_ty->kind == STY_UNTYPED_CHAR && dst_ty->kind == STY_INT) ||
                (src_ty->kind == STY_UNTYPED_FLOAT && dst_ty->kind == STY_FLOAT)) {
                if (!coerce_expr(s, e->as.cast.target, dst_ty)) return NULL;
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
            if ((src_ty->kind == STY_UNTYPED_INT || src_ty->kind == STY_UNTYPED_CHAR) &&
                dst_ty->kind == STY_PTR) {
                if (!coerce_expr(s, e->as.cast.target, s->ty_usize)) return NULL;
                if (e->as.cast.target->kind == EXPR_INT) {
                    uint64_t mag = 0u;
                    if (parse_u64_literal(e->as.cast.target->as.num_lit.text, &mag) && mag == 0u) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot .@cast null constant 0 to non-null pointer '%s'; use '?%s'",
                                        type_str(s, dst_ty), type_str(s, dst_ty));
                        return NULL;
                    }
                } else if (e->as.cast.target->kind == EXPR_CHAR && e->as.cast.target->as.char_lit.value == 0u) {
                    cev_diag_errorf(s->diags, e->span,
                                    "cannot .@cast null constant 0 to non-null pointer '%s'; use '?%s'",
                                    type_str(s, dst_ty), type_str(s, dst_ty));
                    return NULL;
                }
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
            if ((src_ty->kind == STY_UNTYPED_INT || src_ty->kind == STY_UNTYPED_CHAR) &&
                dst_ty->kind == STY_OPT && dst_ty->as.opt.inner->kind == STY_PTR) {
                if (!coerce_expr(s, e->as.cast.target, s->ty_usize)) return NULL;
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
            if ((src_ty->kind == STY_UNTYPED_INT || src_ty->kind == STY_UNTYPED_CHAR) &&
                dst_ty->kind == STY_ENUM && !dst_ty->as.enm.decl->has_payload) {
                const CevEnumDecl *ed = dst_ty->as.enm.decl;
                if (!coerce_expr(s, e->as.cast.target, ed->resolved_tag_type)) return NULL;
                int64_t sv = 0;
                uint64_t uv = 0u;
                if (extract_int_pat_value(e->as.cast.target, ed->resolved_tag_type, &sv, &uv)) {
                    bool is_s = ed->resolved_tag_type->as.int_ty.is_signed;
                    bool found = false;
                    for (size_t vi = 0u; vi < ed->variant_count; vi++) {
                        if (is_s ? (ed->variants[vi].tag_signed == sv)
                                 : (ed->variants[vi].tag_unsigned == uv)) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        cev_diag_errorf(s->diags, e->span,
                                        "integer literal is not a valid variant of enum '%s'",
                                        type_str(s, dst_ty));
                        return NULL;
                    }
                }
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
            if ((src_ty->kind == STY_UNTYPED_INT || src_ty->kind == STY_UNTYPED_CHAR) &&
                dst_ty->kind == STY_OPT && dst_ty->as.opt.inner->kind == STY_ENUM &&
                !dst_ty->as.opt.inner->as.enm.decl->has_payload) {
                SemaType *wide_ty = (e->as.cast.target->kind == EXPR_INT &&
                                     e->as.cast.target->as.num_lit.is_neg)
                                        ? s->ty_i64
                                        : s->ty_u64;
                if (!coerce_expr(s, e->as.cast.target, wide_ty)) return NULL;
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
            }
        }
        bool ok = false;
        if (is_numeric(src_ty) && is_numeric(dst_ty)) ok = true;
        else if (src_ty->kind == STY_BOOL && dst_ty->kind == STY_INT) ok = true;
        else if (src_ty->kind == STY_PTR && dst_ty->kind == STY_PTR) ok = true;
        else if (src_ty->kind == STY_INT && dst_ty->kind == STY_PTR) ok = true;
        else if (src_ty->kind == STY_PTR && dst_ty->kind == STY_INT) ok = true;
        else if (src_ty->kind == STY_OPT && src_ty->as.opt.inner->kind == STY_PTR &&
                 dst_ty->kind == STY_OPT && dst_ty->as.opt.inner->kind == STY_PTR) ok = true;
        else if (src_ty->kind == STY_PTR &&
                 dst_ty->kind == STY_OPT && dst_ty->as.opt.inner->kind == STY_PTR) ok = true;
        else if (src_ty->kind == STY_INT &&
                 dst_ty->kind == STY_OPT && dst_ty->as.opt.inner->kind == STY_PTR) ok = true;
        else if (src_ty->kind == STY_OPT && src_ty->as.opt.inner->kind == STY_PTR &&
                 dst_ty->kind == STY_INT) ok = true;
        else if (src_ty->kind == STY_OPT && src_ty->as.opt.inner->kind == STY_PTR &&
                 dst_ty->kind == STY_PTR) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot .@cast optional pointer '%s' directly to non-null '%s'; unwrap with '.?' first",
                            type_str(s, src_ty), type_str(s, dst_ty));
            return NULL;
        }
        else if (src_ty->kind == STY_ENUM && !src_ty->as.enm.decl->has_payload &&
                 dst_ty->kind == STY_INT) ok = true;
        else if (src_ty->kind == STY_INT && dst_ty->kind == STY_ENUM &&
                 !dst_ty->as.enm.decl->has_payload) ok = true;
        else if (src_ty->kind == STY_INT &&
                 dst_ty->kind == STY_OPT && dst_ty->as.opt.inner->kind == STY_ENUM &&
                 !dst_ty->as.opt.inner->as.enm.decl->has_payload) ok = true;
        else if (src_ty->kind == STY_STR && dst_ty->kind == STY_SLICE &&
                 dst_ty->as.slice.elem->is_const && is_u8_type(dst_ty->as.slice.elem)) ok = true;
        else if (src_ty->kind == STY_SLICE && dst_ty->kind == STY_STR &&
                 is_u8_type(src_ty->as.slice.elem)) ok = true;

        if (!ok) {
            cev_diag_errorf(s->diags, e->span, "invalid .@cast from '%s' to '%s'",
                            type_str(s, src_ty), type_str(s, dst_ty));
            return NULL;
        }
        e->as.cast.resolved_type = dst_ty;
        e->sema_type = dst_ty;
        return e->sema_type;
    }
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN: {
        SemaType *tt = check_expr(s, e->as.unary.target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, e->as.unary.target)) return NULL;
        e->sema_type = s->ty_usize;
        return e->sema_type;
    }
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN: {
        SemaType *qt = resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return NULL;
        e->as.type_query.resolved_type = qt;
        if (s->decl_types_ready) {
            CevTypeLayout qlo = { 0u, 1u };
            CevLayoutStatus qst = cev_type_layout(qt, &s->arena->allocator, &qlo);
            if (qst == CEV_LAYOUT_ERR_OOM) {
                s->diags->oom = true;
                return NULL;
            }
            if (qst != CEV_LAYOUT_OK) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot evaluate layout of type '%s' (%s)",
                                type_str(s, qt), cev_layout_status_name(qst));
                return NULL;
            }
        }
        e->sema_type = s->ty_usize;
        return e->sema_type;
    }
    case EXPR_TYPE_INFO: {
        if (!s->prog->reflect.resolved || s->prog->reflect.type_node_ptr_ty == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "'@type(...)' requires the standard library package 'std/reflect'");
            return NULL;
        }
        SemaType *qt = resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return NULL;
        e->as.type_query.resolved_type = qt;
        if (s->decl_types_ready) {
            CevTypeLayout qlo = { 0u, 1u };
            CevLayoutStatus qst = cev_type_layout(qt, &s->arena->allocator, &qlo);
            if (qst == CEV_LAYOUT_ERR_OOM) {
                s->diags->oom = true;
                return NULL;
            }
            if (qst != CEV_LAYOUT_OK) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot reflect type '%s' (%s)",
                                type_str(s, qt), cev_layout_status_name(qst));
                return NULL;
            }
        }
        e->sema_type = s->prog->reflect.type_node_ptr_ty;
        return e->sema_type;
    }
    case EXPR_TYPE_OF: {
        if (!s->prog->reflect.resolved || s->prog->reflect.type_node_ptr_ty == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "'@type_of(...)' requires the standard library package 'std/reflect'");
            return NULL;
        }
        SemaType *tt = check_expr(s, e->as.unary.target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, e->as.unary.target)) return NULL;
        e->sema_type = s->prog->reflect.type_node_ptr_ty;
        return e->sema_type;
    }
    case EXPR_POSTFIX_TAG: {
        SemaType *tt = check_expr(s, e->as.unary.target);
        if (tt == NULL) return NULL;
        if (tt->kind != STY_ENUM) {
            cev_diag_errorf(s->diags, e->span, "'.@tag' requires an enum value, got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        e->sema_type = tt->as.enm.decl->resolved_tag_type;
        return e->sema_type;
    }
    case EXPR_CALL: {
        CevExpr *callee = e->as.call.callee;
        /* Synthesized comptime enum payload constructor: Either(i32, str).Left(42) */
        if (callee->kind == EXPR_POSTFIX_FIELD &&
            callee->as.field.target->kind == EXPR_CALL) {
            size_t errs_before = s->diags->error_count;
            SemaType *ct_ty = NULL;
            if (try_eval_comptime_type_call_expr(s, callee->as.field.target, &ct_ty)) {
                if (ct_ty->kind != STY_ENUM) {
                    cev_diag_errorf(s->diags, callee->span,
                                    "cannot construct variant '.%.*s' on non-enum comptime type '%s'",
                                    (int)callee->as.field.field.len, callee->as.field.field.ptr,
                                    type_str(s, ct_ty));
                    return NULL;
                }
                CevEnumDecl *ed = ct_ty->as.enm.decl;
                size_t vidx = 0u;
                if (!find_enum_variant(ed, callee->as.field.field, &vidx)) {
                    cev_diag_errorf(s->diags, callee->span,
                                    "enum '%.*s' has no variant '%.*s'",
                                    (int)ed->name.len, ed->name.ptr,
                                    (int)callee->as.field.field.len,
                                    callee->as.field.field.ptr);
                    return NULL;
                }
                SemaType *pay = ed->variants[vidx].resolved_payload;
                if (pay == NULL) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "enum variant '%.*s.%.*s' takes no payload; omit '(...)'",
                        (int)ed->name.len, ed->name.ptr,
                        (int)callee->as.field.field.len, callee->as.field.field.ptr);
                    return NULL;
                }
                if (e->as.call.arg_count != 1u) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "enum variant '%.*s.%.*s' expects 1 payload argument, got %zu",
                        (int)ed->name.len, ed->name.ptr,
                        (int)callee->as.field.field.len, callee->as.field.field.ptr,
                        e->as.call.arg_count);
                    return NULL;
                }
                CevExpr *arg = e->as.call.args[0];
                if (check_expr(s, arg) == NULL) return NULL;
                if (!coerce_expr(s, arg, pay)) return NULL;
                e->as.call.is_enum_init = true;
                e->as.call.enum_decl = ed;
                e->as.call.variant_idx = vidx;
                if (pay->kind == STY_ARRAY && arg->kind != EXPR_ARRAY_LIT) {
                    e->as.call.codegen_id = s->next_target_id++;
                }
                e->sema_type = ed->resolved_type;
                return e->sema_type;
            }
            if (s->diags->error_count > errs_before) return NULL;
        }
        /* Qualified enum payload constructor: pkg.Enum.Variant(arg) */
        if (callee->kind == EXPR_POSTFIX_FIELD &&
            callee->as.field.target->kind == EXPR_POSTFIX_FIELD &&
            callee->as.field.target->as.field.target->kind == EXPR_IDENT &&
            lookup_var(s, callee->as.field.target->as.field.target->as.ident.name) == NULL &&
            lookup_global(s, callee->as.field.target->as.field.target->as.ident.name) == NULL &&
            lookup_fn(s, callee->as.field.target->as.field.target->as.ident.name) == NULL) {
            uint32_t target_pkg = 0u;
            CevExpr *pkg_ident = callee->as.field.target->as.field.target;
            if (resolve_import_alias(s, pkg_ident->as.ident.name, &target_pkg)) {
                bool priv_err = false;
                CevEnumDecl *ed = resolve_enum_name_in_pkg(s, target_pkg,
                                                           callee->as.field.target->as.field.field,
                                                           true, callee->as.field.target->span,
                                                           &priv_err);
                if (priv_err) return NULL;
                if (ed != NULL) {
                    size_t vidx = 0u;
                    if (!find_enum_variant(ed, callee->as.field.field, &vidx)) {
                        cev_diag_errorf(s->diags, callee->span,
                                        "enum '%.*s' has no variant '%.*s'",
                                        (int)ed->name.len, ed->name.ptr,
                                        (int)callee->as.field.field.len,
                                        callee->as.field.field.ptr);
                        return NULL;
                    }
                    SemaType *pay = ed->variants[vidx].resolved_payload;
                    if (pay == NULL) {
                        cev_diag_errorf(
                            s->diags, e->span,
                            "enum variant '%.*s.%.*s' takes no payload; omit '(...)'",
                            (int)ed->name.len, ed->name.ptr,
                            (int)callee->as.field.field.len, callee->as.field.field.ptr);
                        return NULL;
                    }
                    if (e->as.call.arg_count != 1u) {
                        cev_diag_errorf(
                            s->diags, e->span,
                            "enum variant '%.*s.%.*s' expects 1 payload argument, got %zu",
                            (int)ed->name.len, ed->name.ptr,
                            (int)callee->as.field.field.len, callee->as.field.field.ptr,
                            e->as.call.arg_count);
                        return NULL;
                    }
                    CevExpr *arg = e->as.call.args[0];
                    if (check_expr(s, arg) == NULL) return NULL;
                    if (!coerce_expr(s, arg, pay)) return NULL;
                    e->as.call.is_enum_init = true;
                    e->as.call.enum_decl = ed;
                    e->as.call.variant_idx = vidx;
                    if (pay->kind == STY_ARRAY && arg->kind != EXPR_ARRAY_LIT) {
                        e->as.call.codegen_id = s->next_target_id++;
                    }
                    e->sema_type = ed->resolved_type;
                    return e->sema_type;
                }
            }
        }
        if (callee->kind == EXPR_POSTFIX_FIELD &&
            callee->as.field.target->kind == EXPR_IDENT &&
            lookup_var(s, callee->as.field.target->as.ident.name) == NULL &&
            lookup_global(s, callee->as.field.target->as.ident.name) == NULL &&
            lookup_fn(s, callee->as.field.target->as.ident.name) == NULL) {
            CevEnumDecl *ed = resolve_enum_name(s, callee->as.field.target->as.ident.name);
            if (ed != NULL) {
                size_t vidx = 0u;
                if (!find_enum_variant(ed, callee->as.field.field, &vidx)) {
                    cev_diag_errorf(s->diags, callee->span,
                                    "enum '%.*s' has no variant '%.*s'",
                                    (int)ed->name.len, ed->name.ptr,
                                    (int)callee->as.field.field.len,
                                    callee->as.field.field.ptr);
                    return NULL;
                }
                SemaType *pay = ed->variants[vidx].resolved_payload;
                if (pay == NULL) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "enum variant '%.*s.%.*s' takes no payload; omit '(...)'",
                        (int)ed->name.len, ed->name.ptr,
                        (int)callee->as.field.field.len, callee->as.field.field.ptr);
                    return NULL;
                }
                if (e->as.call.arg_count != 1u) {
                    cev_diag_errorf(
                        s->diags, e->span,
                        "enum variant '%.*s.%.*s' expects 1 payload argument, got %zu",
                        (int)ed->name.len, ed->name.ptr,
                        (int)callee->as.field.field.len, callee->as.field.field.ptr,
                        e->as.call.arg_count);
                    return NULL;
                }
                CevExpr *arg = e->as.call.args[0];
                if (check_expr(s, arg) == NULL) return NULL;
                if (!coerce_expr(s, arg, pay)) return NULL;
                e->as.call.is_enum_init = true;
                e->as.call.enum_decl = ed;
                e->as.call.variant_idx = vidx;
                if (pay->kind == STY_ARRAY && arg->kind != EXPR_ARRAY_LIT) {
                    e->as.call.codegen_id = s->next_target_id++;
                }
                e->sema_type = ed->resolved_type;
                return e->sema_type;
            }
        }
        SemaType *ct = NULL;
        if (callee->kind == EXPR_POSTFIX_FIELD &&
            callee->as.field.target->kind == EXPR_IDENT &&
            lookup_var(s, callee->as.field.target->as.ident.name) == NULL &&
            lookup_global(s, callee->as.field.target->as.ident.name) == NULL &&
            lookup_fn(s, callee->as.field.target->as.ident.name) == NULL) {
            uint32_t target_pkg = 0u;
            if (resolve_import_alias(s, callee->as.field.target->as.ident.name, &target_pkg)) {
                CevFnDecl *direct = lookup_fn_in_pkg(s, target_pkg, callee->as.field.field);
                if (direct != NULL) {
                    if (target_pkg != s->cur_pkg_id &&
                        (cev_str_eq_cstr(direct->name, "main") ||
                         cev_str_eq_cstr(direct->name, "on_exit") ||
                         is_pkg_lifecycle_name(direct->name))) {
                        CevStr pn = pkg_display_name(s, target_pkg);
                        cev_diag_errorf(s->diags, callee->span,
                                        "cannot call %s '%.*s' from package '%.*s'",
                                        cev_str_eq_cstr(direct->name, "main") ? "entry function" : "lifecycle hook",
                                        (int)direct->name.len, direct->name.ptr,
                                        (int)pn.len, pn.ptr);
                        return NULL;
                    }
                    if (target_pkg != s->cur_pkg_id && !direct->is_pub) {
                        CevStr pn = pkg_display_name(s, target_pkg);
                        cev_diag_errorf(s->diags, callee->span,
                                        "cannot access private function '%.*s' from package '%.*s'",
                                        (int)direct->name.len, direct->name.ptr,
                                        (int)pn.len, pn.ptr);
                        return NULL;
                    }
                    if (direct->is_comptime) {
                        CtVal ct_res;
                        if (!eval_comptime_fn_call(s, direct, e->as.call.args, e->as.call.arg_count,
                                                   e->span, &ct_res)) {
                            return NULL;
                        }
                        if (ct_res.kind == CTV_TYPE) {
                            cev_diag_errorf(
                                s->diags, e->span,
                                "compile-time 'type' returned by '%.*s' cannot be used as a runtime value",
                                (int)direct->name.len, direct->name.ptr);
                            return NULL;
                        }
                        e->comptime_val = ct_val_to_comptime_val(s, &ct_res);
                        e->sema_type = ct_res.ty;
                        return e->sema_type;
                    }
                    callee->as.field.is_pkg_fn = true;
                    callee->as.field.fn_decl = direct;
                    ct = make_fn_decl_type(s, direct);
                    if (ct == NULL) return NULL;
                    callee->sema_type = ct;
                }
            }
        }
        if (ct == NULL && callee->kind == EXPR_IDENT && lookup_var(s, callee->as.ident.name) == NULL) {
            CevFnDecl *direct = lookup_fn(s, callee->as.ident.name);
            if (direct != NULL) {
                if (direct->is_comptime) {
                    CtVal ct_res;
                    if (!eval_comptime_fn_call(s, direct, e->as.call.args, e->as.call.arg_count,
                                               e->span, &ct_res)) {
                        return NULL;
                    }
                    if (ct_res.kind == CTV_TYPE) {
                        cev_diag_errorf(
                            s->diags, e->span,
                            "compile-time 'type' returned by '%.*s' cannot be used as a runtime value",
                            (int)direct->name.len, direct->name.ptr);
                        return NULL;
                    }
                    e->comptime_val = ct_val_to_comptime_val(s, &ct_res);
                    e->sema_type = ct_res.ty;
                    return e->sema_type;
                }
                bool is_root_hook = (direct->pkg_id == 0u &&
                                     (cev_str_eq_cstr(direct->name, "main") ||
                                      cev_str_eq_cstr(direct->name, "on_exit")));
                if (s->runtime_mode != CEV_RT_NONE &&
                    (is_root_hook || is_pkg_lifecycle_name(direct->name))) {
                    cev_diag_errorf(s->diags, e->span,
                                    "cannot call %s '%.*s' explicitly",
                                    cev_str_eq_cstr(direct->name, "main") ? "entry function" : "lifecycle hook",
                                    (int)direct->name.len, direct->name.ptr);
                    return NULL;
                }
                callee->as.ident.is_local = false;
                ct = make_fn_decl_type(s, direct);
                if (ct == NULL) return NULL;
                callee->sema_type = ct;
            }
        }
        if (ct == NULL) {
            ct = check_expr(s, callee);
            if (ct == NULL) return NULL;
        }
        if (ct->kind == STY_REENTRANT) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call reentrant handle with '--runtime=none' / '--freestanding'");
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_sync && e != s->allow_sync_spawn_call) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call reentrant handle from 'sync fn' '%.*s' (use 'spawn' or an async function)",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            size_t want_args = (ct->as.reentrant.qe_type != NULL &&
                                ct->as.reentrant.qe_type->kind != STY_VOID) ? 1u : 0u;
            if (e->as.call.arg_count != want_args) {
                cev_diag_errorf(s->diags, e->span,
                                "reentrant handle expects %zu argument%s, got %zu",
                                want_args, want_args == 1u ? "" : "s", e->as.call.arg_count);
                return NULL;
            }
            if (want_args == 1u) {
                CevExpr *arg = e->as.call.args[0];
                if (check_expr(s, arg) == NULL) return NULL;
                if (!coerce_expr(s, arg, ct->as.reentrant.qe_type)) return NULL;
            }
            e->sema_type = ct->as.reentrant.reply_type;
            return e->sema_type;
        }
        if (ct->kind != STY_FN) {
            cev_diag_errorf(s->diags, e->as.call.callee->span, "called object is not a function");
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_sync && !ct->as.fn.is_sync &&
            !(ct->as.fn.decl != NULL && ct->as.fn.decl->is_inline) &&
            e != s->allow_sync_spawn_call) {
            if (ct->as.fn.decl != NULL) {
                cev_diag_errorf_note(
                    s->diags, e->span, ct->as.fn.decl->span,
                    "callee declared without 'sync' here",
                    "cannot call non-sync function '%.*s' from 'sync fn' '%.*s'",
                    (int)ct->as.fn.decl->name.len, ct->as.fn.decl->name.ptr,
                    (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            } else {
                cev_diag_errorf(
                    s->diags, e->span,
                    "cannot call non-sync function pointer from 'sync fn' '%.*s'",
                    (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            }
            return NULL;
        }
        if (e->as.call.arg_count != ct->as.fn.param_count) {
            if (ct->as.fn.decl != NULL) {
                cev_diag_errorf(s->diags, e->span,
                                "function '%.*s' expects %zu arguments, got %zu",
                                (int)ct->as.fn.decl->name.len, ct->as.fn.decl->name.ptr,
                                ct->as.fn.param_count, e->as.call.arg_count);
            } else {
                cev_diag_errorf(s->diags, e->span,
                                "function pointer expects %zu arguments, got %zu",
                                ct->as.fn.param_count, e->as.call.arg_count);
            }
            return NULL;
        }
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            CevExpr *arg = e->as.call.args[i];
            if (check_expr(s, arg) == NULL) return NULL;
            if (!coerce_expr(s, arg, ct->as.fn.param_types[i])) return NULL;
        }
        e->sema_type = ct->as.fn.ret_type;
        return e->sema_type;
    }
    case EXPR_BUILTIN_CALL: {
        CevStr name = e->as.builtin.name;
        if (cev_str_eq_cstr(name, "@compile_error")) {
            if (e->as.builtin.arg_count != 1u ||
                e->as.builtin.args[0]->kind != EXPR_STR) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@compile_error' expects 1 string literal argument");
                return NULL;
            }
            cev_diag_errorf(s->diags, e->span, "compile error: %.*s",
                            (int)e->as.builtin.args[0]->as.str_lit.byte_len,
                            (const char *)e->as.builtin.args[0]->as.str_lit.bytes);
            return NULL;
        }
        if (cev_str_eq_cstr(name, "@print") || cev_str_eq_cstr(name, "@println")) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "builtin '%.*s' requires hosted runtime (not available with '--runtime=none' / '--freestanding')",
                    (int)name.len, name.ptr);
                return NULL;
            }
            for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
                CevExpr *arg = e->as.builtin.args[i];
                SemaType *at = check_expr(s, arg);
                if (at == NULL) return NULL;
                if (!finalize_default_type(s, arg)) return NULL;
                at = arg->sema_type;
                if (!(is_numeric(at) || at->kind == STY_BOOL ||
                      at->kind == STY_STR || at->kind == STY_PTR ||
                      (at->kind == STY_OPT && at->as.opt.inner != NULL &&
                       at->as.opt.inner->kind == STY_PTR))) {
                    cev_diag_errorf(s->diags, arg->span,
                                    "type '%s' is not printable in %.*s",
                                    type_str(s, at), (int)name.len, name.ptr);
                    return NULL;
                }
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@yield")) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "builtin '@yield' requires hosted runtime (not available with '--runtime=none' / '--freestanding')");
                return NULL;
            }
            if (e->as.builtin.arg_count != 0u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@yield' expects 0 arguments, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_sync) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call '@yield' inside 'sync fn' '%.*s'",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->requires_offload) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call '@yield' inside '@mode_require(offload)' function '%.*s' (would break dedicated thread affinity)",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@atomic_load") ||
            cev_str_eq_cstr(name, "@atomic_store") ||
            cev_str_eq_cstr(name, "@atomic_fetch_add") ||
            cev_str_eq_cstr(name, "@atomic_fetch_sub") ||
            cev_str_eq_cstr(name, "@atomic_swap") ||
            cev_str_eq_cstr(name, "@atomic_cas")) {
            bool is_load = cev_str_eq_cstr(name, "@atomic_load");
            bool is_store = cev_str_eq_cstr(name, "@atomic_store");
            bool is_fadd = cev_str_eq_cstr(name, "@atomic_fetch_add");
            bool is_fsub = cev_str_eq_cstr(name, "@atomic_fetch_sub");
            bool is_cas = cev_str_eq_cstr(name, "@atomic_cas");
            size_t want_args = is_load ? 1u : (is_cas ? 3u : 2u);
            if (e->as.builtin.arg_count != want_args) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '%.*s' expects %zu argument(s), got %zu",
                                (int)name.len, name.ptr, want_args, e->as.builtin.arg_count);
                return NULL;
            }
            SemaType *pt = check_expr(s, e->as.builtin.args[0]);
            if (pt == NULL) return NULL;
            if (pt->kind != STY_PTR) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '%.*s' expects pointer as first argument, got '%s'",
                                (int)name.len, name.ptr, type_str(s, pt));
                return NULL;
            }
            SemaType *elem = pt->as.ptr.inner;
            if (!is_load && elem->is_const) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "cannot perform '%.*s' through pointer to const '%s'",
                                (int)name.len, name.ptr, type_str(s, pt));
                return NULL;
            }
            bool allow_ptr_bool = !(is_fadd || is_fsub);
            if (!is_atomic_scalar_type(elem, allow_ptr_bool)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '%.*s' does not support atomic element type '%s'",
                                (int)name.len, name.ptr, type_str(s, elem));
                return NULL;
            }
            for (size_t ai = 1u; ai < want_args; ai++) {
                if (check_expr(s, e->as.builtin.args[ai]) == NULL) return NULL;
                if (!coerce_expr(s, e->as.builtin.args[ai], elem)) return NULL;
            }
            if (is_store) {
                e->sema_type = s->ty_void;
            } else if (is_cas) {
                e->sema_type = s->ty_bool;
            } else {
                SemaType *ret_ty = elem;
                if (elem->is_const) {
                    ret_ty = make_type(s, elem->kind);
                    if (ret_ty == NULL) return NULL;
                    *ret_ty = *elem;
                    ret_ty->is_const = false;
                }
                e->sema_type = ret_ty;
            }
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@__sleep_ms")) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "builtin '@__sleep_ms' requires hosted runtime (not available with '--runtime=none' / '--freestanding')");
                return NULL;
            }
            if (cev_str_eq_cstr(name, "@comptime")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "'@comptime' expects 1 argument, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            s->in_comptime_depth++;
            SemaType *ct = check_expr(s, e->as.builtin.args[0]);
            s->in_comptime_depth--;
            if (ct == NULL) return NULL;
            e->sema_type = ct;
            return e->sema_type;
        }
        if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@__sleep_ms' expects 1 argument (ms: u64), got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_sync) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call '@__sleep_ms' inside 'sync fn' '%.*s'",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->requires_offload) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call '@__sleep_ms' inside '@mode_require(offload)' function '%.*s' (would break dedicated thread affinity)",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            SemaType *at = check_expr(s, e->as.builtin.args[0]);
            if (at == NULL) return NULL;
            if (!coerce_expr(s, e->as.builtin.args[0], s->ty_u64)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@__sleep_ms' expects 'u64' duration in milliseconds");
                return NULL;
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@__read_cycle_counter")) {
            if (e->as.builtin.arg_count != 0u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@__read_cycle_counter' expects 0 arguments, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            e->sema_type = s->ty_u64;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@__io_submit")) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "builtin '@__io_submit' requires hosted runtime (not available with '--runtime=none' / '--freestanding')");
                return NULL;
            }
            if (e->as.builtin.arg_count != 5u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@__io_submit' expects 5 arguments (op, handle, buf_ptr, buf_len, offset), got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_sync) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call '@__io_submit' inside 'sync fn' '%.*s'",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->requires_offload) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot call '@__io_submit' inside '@mode_require(offload)' function '%.*s' (would break dedicated thread affinity)",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            SemaType *at0 = check_expr(s, e->as.builtin.args[0]);
            SemaType *at1 = check_expr(s, e->as.builtin.args[1]);
            SemaType *at2 = check_expr(s, e->as.builtin.args[2]);
            SemaType *at3 = check_expr(s, e->as.builtin.args[3]);
            SemaType *at4 = check_expr(s, e->as.builtin.args[4]);
            if (at0 == NULL || at1 == NULL || at2 == NULL || at3 == NULL || at4 == NULL) {
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[0], s->ty_u32)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@__io_submit' arg 1 (op) expects 'u32'");
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[1], s->ty_i64)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[1]->span,
                                "builtin '@__io_submit' arg 2 (handle) expects 'i64'");
                return NULL;
            }
            if (at2->kind != STY_PTR) {
                cev_diag_errorf(s->diags, e->as.builtin.args[2]->span,
                                "builtin '@__io_submit' arg 3 (buf_ptr) expects a pointer");
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[3], s->ty_usize)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[3]->span,
                                "builtin '@__io_submit' arg 4 (buf_len) expects 'usize'");
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[4], s->ty_u64)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[4]->span,
                                "builtin '@__io_submit' arg 5 (offset) expects 'u64'");
                return NULL;
            }
            e->sema_type = s->ty_i64;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@memcpy") || cev_str_eq_cstr(name, "@memmove")) {
            if (e->as.builtin.arg_count != 3u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '%.*s' expects 3 arguments (dst, src, len), got %zu",
                                (int)name.len, name.ptr, e->as.builtin.arg_count);
                return NULL;
            }
            SemaType *at0 = check_expr(s, e->as.builtin.args[0]);
            SemaType *at1 = check_expr(s, e->as.builtin.args[1]);
            SemaType *at2 = check_expr(s, e->as.builtin.args[2]);
            if (at0 == NULL || at1 == NULL || at2 == NULL) return NULL;

            if (at0->kind != STY_PTR || at0->as.ptr.inner == NULL) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '%.*s' arg 1 (dst) expects '.* u8' or '.* void', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at0));
                return NULL;
            }
            if (at0->as.ptr.inner->is_const) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '%.*s' arg 1 (dst) must be a mutable pointer, got '%s'",
                                (int)name.len, name.ptr, type_str(s, at0));
                return NULL;
            }
            const SemaType *d_in = at0->as.ptr.inner;
            bool dst_ok = (d_in->kind == STY_VOID) ||
                          (d_in->kind == STY_INT && !d_in->as.int_ty.is_signed &&
                           !d_in->as.int_ty.is_size && d_in->as.int_ty.bits == 8u);
            if (!dst_ok) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '%.*s' arg 1 (dst) expects '.* u8' or '.* void', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at0));
                return NULL;
            }
            if (at1->kind != STY_PTR || at1->as.ptr.inner == NULL) {
                cev_diag_errorf(s->diags, e->as.builtin.args[1]->span,
                                "builtin '%.*s' arg 2 (src) expects '.* u8', '.* const u8', or '.* void', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at1));
                return NULL;
            }
            const SemaType *s_in = at1->as.ptr.inner;
            bool src_ok = (s_in->kind == STY_VOID) ||
                          (s_in->kind == STY_INT && !s_in->as.int_ty.is_signed &&
                           !s_in->as.int_ty.is_size && s_in->as.int_ty.bits == 8u);
            if (!src_ok) {
                cev_diag_errorf(s->diags, e->as.builtin.args[1]->span,
                                "builtin '%.*s' arg 2 (src) expects '.* u8', '.* const u8', or '.* void', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at1));
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[2], s->ty_usize)) {
                cev_diag_errorf(s->diags, e->as.builtin.args[2]->span,
                                "builtin '%.*s' arg 3 (len) expects 'usize'",
                                (int)name.len, name.ptr);
                return NULL;
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@mode_require")) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "builtin '@mode_require' requires hosted runtime (not available with '--runtime=none' / '--freestanding')");
                return NULL;
            }
            if (e != s->allow_mode_require_expr) {
                cev_diag_errorf(s->diags, e->span,
                                "'@mode_require' must be the first statement of a function body");
                return NULL;
            }
            if (cev_str_eq_cstr(name, "@comptime")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "'@comptime' expects 1 argument, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            s->in_comptime_depth++;
            SemaType *ct = check_expr(s, e->as.builtin.args[0]);
            s->in_comptime_depth--;
            if (ct == NULL) return NULL;
            e->sema_type = ct;
            return e->sema_type;
        }
        if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@mode_require' expects 1 argument, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            const CevExpr *marg = e->as.builtin.args[0];
            if (marg->kind != EXPR_IDENT || !cev_str_eq_cstr(marg->as.ident.name, "offload")) {
                cev_diag_errorf(s->diags, marg->span,
                                "unsupported '@mode_require' mode (expected 'offload')");
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_sync) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot use '@mode_require(offload)' inside 'sync fn' '%.*s'",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_inline) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot use '@mode_require(offload)' inside 'inline fn' '%.*s'",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            if (s->cur_fn != NULL) {
                s->cur_fn->requires_offload = true;
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@offload")) {
            if (s->runtime_mode == CEV_RT_NONE) {
                cev_diag_errorf(
                    s->diags, e->span,
                    "builtin '@offload' requires hosted runtime (not available with '--runtime=none' / '--freestanding')");
                return NULL;
            }
            if (cev_str_eq_cstr(name, "@comptime")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "'@comptime' expects 1 argument, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            s->in_comptime_depth++;
            SemaType *ct = check_expr(s, e->as.builtin.args[0]);
            s->in_comptime_depth--;
            if (ct == NULL) return NULL;
            e->sema_type = ct;
            return e->sema_type;
        }
        if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@offload' expects 1 call expression argument, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            if (s->cur_fn != NULL && s->cur_fn->is_sync) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot use '@offload' inside 'sync fn' '%.*s'",
                                (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
                return NULL;
            }
            CevExpr *carg = e->as.builtin.args[0];
            if (carg->kind != EXPR_CALL) {
                cev_diag_errorf(s->diags, carg->span,
                                "'@offload' requires a function call expression");
                return NULL;
            }
            SemaType *rt = check_expr(s, carg);
            if (rt == NULL) return NULL;
            if (carg->as.call.is_enum_init) {
                cev_diag_errorf(s->diags, carg->span,
                                "'@offload' requires a function call, not an enum constructor");
                return NULL;
            }
            if (carg->as.call.callee->sema_type != NULL &&
                carg->as.call.callee->sema_type->kind == STY_FN &&
                carg->as.call.callee->sema_type->as.fn.decl != NULL &&
                carg->as.call.callee->sema_type->as.fn.decl->is_inline) {
                cev_diag_errorf(s->diags, carg->span,
                                "cannot use '@offload' on 'inline fn' '%.*s'; wrap it in a regular 'fn'",
                                (int)carg->as.call.callee->sema_type->as.fn.decl->name.len,
                                carg->as.call.callee->sema_type->as.fn.decl->name.ptr);
                return NULL;
            }
            carg->as.call.is_offloaded = true;
            e->sema_type = rt;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@mbox_empty")) {
            if (s->cur_fn == NULL || !s->cur_fn->is_reentrant) {
                cev_diag_errorf(s->diags, e->span,
                                "'@mbox_empty()' is only allowed inside a 'reentrant fn'");
                return NULL;
            }
            if (e->as.builtin.arg_count != 0u) {
                cev_diag_errorf(s->diags, e->span,
                                "'@mbox_empty()' expects 0 arguments, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            e->sema_type = s->ty_bool;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@comptime")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "'@comptime' expects 1 argument, got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            s->in_comptime_depth++;
            SemaType *ct = check_expr(s, e->as.builtin.args[0]);
            s->in_comptime_depth--;
            if (ct == NULL) return NULL;
            e->sema_type = ct;
            return e->sema_type;
        }
        if (e->as.builtin.arg_count != 1u) {
            cev_diag_errorf(s->diags, e->span, "builtin '%.*s' expects 1 argument, got %zu",
                            (int)name.len, name.ptr, e->as.builtin.arg_count);
            return NULL;
        }
        CevExpr *arg = e->as.builtin.args[0];
        SemaType *at = check_expr(s, arg);
        if (at == NULL) return NULL;

        if (cev_str_eq_cstr(name, "@not")) {
            if (at->kind != STY_BOOL) {
                cev_diag_errorf(s->diags, arg->span, "@not requires 'bool', got '%s'",
                                type_str(s, at));
                return NULL;
            }
            e->sema_type = s->ty_bool;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@neg")) {
            if (at->kind == STY_UNTYPED_INT || at->kind == STY_UNTYPED_FLOAT) {
                e->sema_type = at;
                return e->sema_type;
            }
            if (!((at->kind == STY_INT && at->as.int_ty.is_signed) || at->kind == STY_FLOAT)) {
                cev_diag_errorf(s->diags, arg->span,
                                "@neg requires signed integer or float, got '%s'",
                                type_str(s, at));
                return NULL;
            }
            e->sema_type = at;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@bnot")) {
            if (!is_integer(at)) {
                cev_diag_errorf(s->diags, arg->span, "@bnot requires integer type, got '%s'",
                                type_str(s, at));
                return NULL;
            }
            e->sema_type = at;
            return e->sema_type;
        }
        cev_diag_errorf(s->diags, e->span, "unsupported builtin '%.*s'",
                        (int)name.len, name.ptr);
        return NULL;
    }
    case EXPR_BINARY:
        e->sema_type = check_binary(s, e);
        return e->sema_type;
    case EXPR_IF: {
        CevExpr *cond = e->as.if_expr.cond;
        SemaType *ct = check_expr(s, cond);
        if (ct == NULL) return NULL;
        if (ct->kind != STY_BOOL) {
            cev_diag_errorf(s->diags, cond->span,
                            "'if' condition must be 'bool', got '%s'",
                            type_str(s, ct));
            return NULL;
        }
        CevExpr *tb = e->as.if_expr.then_branch;
        CevExpr *eb = e->as.if_expr.else_branch;
        SemaType *tt = check_expr(s, tb);
        if (tt == NULL) return NULL;
        if (eb == NULL) {
            if (tt->kind != STY_VOID) {
                cev_diag_errorf(s->diags, e->span,
                                "'if' without 'else' must have void branch");
                return NULL;
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        SemaType *et = check_expr(s, eb);
        if (et == NULL) return NULL;
        if (tt->kind == STY_NULL &&
            (et->kind == STY_PTR || et->kind == STY_FN || et->kind == STY_REENTRANT ||
             (et->kind == STY_ENUM && et->as.enm.decl != NULL && !et->as.enm.decl->is_result))) {
            SemaType *opt = make_opt_type(s, et, e->span);
            if (opt == NULL || !coerce_expr(s, tb, opt) || !coerce_expr(s, eb, opt)) return NULL;
            tt = tb->sema_type;
            et = eb->sema_type;
        } else if (et->kind == STY_NULL &&
                   (tt->kind == STY_PTR || tt->kind == STY_FN || tt->kind == STY_REENTRANT ||
                    (tt->kind == STY_ENUM && tt->as.enm.decl != NULL && !tt->as.enm.decl->is_result))) {
            SemaType *opt = make_opt_type(s, tt, e->span);
            if (opt == NULL || !coerce_expr(s, tb, opt) || !coerce_expr(s, eb, opt)) return NULL;
            tt = tb->sema_type;
            et = eb->sema_type;
        } else if (is_untyped_kind(tt->kind) && !is_untyped_kind(et->kind)) {
            if (!coerce_expr(s, tb, et)) return NULL;
            tt = tb->sema_type;
        } else if (is_untyped_kind(et->kind) && !is_untyped_kind(tt->kind)) {
            if (!coerce_expr(s, eb, tt)) return NULL;
            et = eb->sema_type;
        } else if ((tt->kind == STY_UNTYPED_INT && et->kind == STY_UNTYPED_CHAR) ||
                   (tt->kind == STY_UNTYPED_CHAR && et->kind == STY_UNTYPED_INT)) {
            e->sema_type = s->ty_untyped_int;
            return e->sema_type;
        }
        if (tt->kind == STY_OPT && same_base_type(tt->as.opt.inner, et, false)) {
            if (!coerce_expr(s, eb, tt)) return NULL;
            et = eb->sema_type;
        } else if (et->kind == STY_OPT && same_base_type(et->as.opt.inner, tt, false)) {
            if (!coerce_expr(s, tb, et)) return NULL;
            tt = tb->sema_type;
        }
        if (tt->kind == STY_ENUM && tt->as.enm.decl != NULL && tt->as.enm.decl->is_result &&
            same_base_type(tt->as.enm.decl->result_err_type, et, false)) {
            if (!coerce_expr(s, eb, tt)) return NULL;
            et = eb->sema_type;
        } else if (et->kind == STY_ENUM && et->as.enm.decl != NULL && et->as.enm.decl->is_result &&
                   same_base_type(et->as.enm.decl->result_err_type, tt, false)) {
            if (!coerce_expr(s, tb, et)) return NULL;
            tt = tb->sema_type;
        }
        if (!same_base_type(tt, et, false)) {
            cev_diag_errorf(s->diags, e->span,
                            "'if' branches have incompatible types '%s' and '%s'",
                            type_str(s, tt), type_str(s, et));
            return NULL;
        }
        e->sema_type = tt;
        return e->sema_type;
    }
    case EXPR_SWITCH:
        return check_switch_expr(s, e);
    case EXPR_BLOCK:
        if (!check_block_expr(s, e, true)) return NULL;
        return e->sema_type;
    case EXPR_AWAIT_SINGLE: {
        if (s->runtime_mode == CEV_RT_NONE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot use 'await' with '--runtime=none' / '--freestanding'");
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_sync) {
            cev_diag_errorf(s->diags, e->span, "cannot use 'await' inside 'sync' function '%.*s'",
                            (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->requires_offload) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot use 'await' inside '@mode_require(offload)' function '%.*s' (would break dedicated thread affinity)",
                            (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return NULL;
        }
        CevExpr *inner = e->as.await_single.expr;
        if (inner != NULL && inner->kind == EXPR_BUILTIN_CALL &&
            (cev_str_eq_cstr(inner->as.builtin.name, "@__sleep_ms") ||
             cev_str_eq_cstr(inner->as.builtin.name, "@__io_submit"))) {
            SemaType *rt = check_expr(s, inner);
            if (rt == NULL) return NULL;
            e->sema_type = rt;
            return rt;
        }
        if (inner == NULL || inner->kind != EXPR_CALL) {
            cev_diag_errorf(s->diags, e->span, "expected async function call after 'await'");
            return NULL;
        }
        SemaType *rt = check_expr(s, inner);
        if (rt == NULL) return NULL;
        SemaType *ct = inner->as.call.callee->sema_type;
        if (ct == NULL ||
            (ct->kind != STY_REENTRANT && (ct->kind != STY_FN || ct->as.fn.is_sync))) {
            cev_diag_errorf(s->diags, inner->span,
                            "'await' requires an async function, reentrant handle, or 'extern await fn' call");
            return NULL;
        }
        e->sema_type = rt;
        return rt;
    }
    case EXPR_RECEIVE: {
        if (s->cur_fn == NULL || !s->cur_fn->is_reentrant) {
            cev_diag_errorf(s->diags, e->span,
                            "'receive' is only allowed inside a 'reentrant fn'");
            return NULL;
        }
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->in_defer) {
                cev_diag_errorf(s->diags, e->span,
                                "'receive' is not allowed inside 'defer' or 'errdefer'");
                return NULL;
            }
        }
        s->cur_receive_count++;
        if (s->cur_receive_count > 1u) {
            cev_diag_errorf(s->diags, e->span,
                            "reentrant function '%.*s' may contain at most one 'receive' expression",
                            (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return NULL;
        }
        e->sema_type = s->cur_fn->resolved_qe_type != NULL ? s->cur_fn->resolved_qe_type : s->ty_void;
        return e->sema_type;
    }
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY: {
        bool is_any = (e->kind == EXPR_AWAIT_ANY);
        const char *kw = is_any ? "await.any" : "await.all";
        if (s->runtime_mode == CEV_RT_NONE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot use '%s' with '--runtime=none' / '--freestanding'", kw);
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_sync) {
            cev_diag_errorf(s->diags, e->span, "cannot use '%s' inside 'sync' function '%.*s'",
                            kw, (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->requires_offload) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot use '%s' inside '@mode_require(offload)' function '%.*s' (would break dedicated thread affinity)",
                            kw, (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return NULL;
        }
        if (e->as.await_group.call_count > 65535u) {
            cev_diag_errorf(s->diags, e->span,
                            "too many branches in '%s' (%zu; max 65535)",
                            kw, e->as.await_group.call_count);
            return NULL;
        }
        SemaType *first_t = NULL;
        SemaType **all_elems = NULL;
        if (!is_any) {
            all_elems = cev_arena_alloc(
                s->arena, e->as.await_group.call_count * sizeof(SemaType *), sizeof(void *));
            if (all_elems == NULL) {
                s->diags->oom = true;
                return NULL;
            }
        }
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            CevExpr *c = e->as.await_group.calls[i];
            if (c == NULL || c->kind != EXPR_CALL) {
                cev_diag_errorf(s->diags, c != NULL ? c->span : e->span,
                                "'%s' arguments must be async function calls", kw);
                return NULL;
            }
            SemaType *rt = check_expr(s, c);
            if (rt == NULL) return NULL;
            SemaType *ct = c->as.call.callee->sema_type;
            if (ct == NULL ||
                (ct->kind != STY_REENTRANT && (ct->kind != STY_FN || ct->as.fn.is_sync))) {
                cev_diag_errorf(s->diags, c->span,
                                "'%s' requires async, reentrant handle, or 'extern await fn' calls (cannot pass sync function)", kw);
                return NULL;
            }
            if (ct->kind == STY_FN && ct->as.fn.decl != NULL && ct->as.fn.decl->is_inline) {
                cev_diag_errorf(s->diags, c->span,
                                "cannot pass 'inline fn' '%.*s' directly to '%s'; wrap it in a regular 'fn'",
                                (int)ct->as.fn.decl->name.len, ct->as.fn.decl->name.ptr, kw);
                return NULL;
            }
            /* Escape checks for await.any run in post-pass monotone fixpoint. */
            if (is_any) {
                if (i == 0u) {
                    first_t = rt;
                } else if (!same_base_type(first_t, rt, false)) {
                    cev_diag_errorf(s->diags, c->span,
                                    "'await.any' branches must have the same return type (expected '%s', got '%s')",
                                    type_str(s, first_t), type_str(s, rt));
                    return NULL;
                }
            } else {
                all_elems[i] = rt;
            }
        }
        if (is_any) {
            e->sema_type = first_t;
            return first_t;
        }
        /* await.all uniformly returns a tuple (T0, T1, ...) including (void, void, ...). */
        SemaType *tup = make_type(s, STY_TUPLE);
        if (tup == NULL) return NULL;
        tup->as.tuple.elems = all_elems;
        tup->as.tuple.elem_count = e->as.await_group.call_count;
        e->sema_type = tup;
        return tup;
    }
    }
    return NULL;
}

static bool record_break_val(Sema *s, TargetFrame *tf, CevExpr *val) {
    if (tf->break_val_count == tf->break_val_cap) {
        size_t new_cap = tf->break_val_cap == 0u ? 4u : tf->break_val_cap * 2u;
        CevExpr **next = cev_arena_alloc(s->arena, new_cap * sizeof(CevExpr *), sizeof(void *));
        if (next == NULL) {
            s->diags->oom = true;
            return false;
        }
        if (tf->break_val_count > 0u) {
            memcpy(next, tf->break_vals, tf->break_val_count * sizeof(CevExpr *));
        }
        tf->break_vals = next;
        tf->break_val_cap = new_cap;
    }
    tf->break_vals[tf->break_val_count++] = val;
    return true;
}

static bool resolve_destruct_pat_hint(Sema *s,
                                      CevDestructPat *pat,
                                      CevExpr *init_expr,
                                      SemaType **out_ty) {
    if (!pat->is_tuple) {
        if (pat->type != NULL) {
            SemaType *ann = resolve_type(s, pat->type);
            if (ann == NULL) return false;
            pat->resolved_type = ann;
            if (init_expr != NULL) {
                if (!coerce_expr(s, init_expr, ann)) return false;
            }
            *out_ty = ann;
            return true;
        }
        if (init_expr != NULL) {
            if (!finalize_default_type(s, init_expr)) return false;
            *out_ty = init_expr->sema_type;
            return true;
        }
        *out_ty = NULL;
        return true;
    }
    if (pat->elem_count == 0u) {
        if (init_expr != NULL) {
            if (!coerce_expr(s, init_expr, s->ty_void)) return false;
        }
        pat->resolved_tuple_type = s->ty_void;
        *out_ty = s->ty_void;
        return true;
    }
    if (init_expr != NULL && init_expr->kind == EXPR_TUPLE_LIT &&
        init_expr->as.tuple_lit.elem_count == pat->elem_count) {
        SemaType **elems = cev_arena_alloc(s->arena, pat->elem_count * sizeof(SemaType *), sizeof(void *));
        if (elems == NULL) {
            s->diags->oom = true;
            return false;
        }
        for (size_t i = 0u; i < pat->elem_count; i++) {
            SemaType *et = NULL;
            if (!resolve_destruct_pat_hint(s, &pat->elems[i], init_expr->as.tuple_lit.elems[i], &et)) {
                return false;
            }
            elems[i] = et;
        }
        SemaType *tup = make_type(s, STY_TUPLE);
        if (tup == NULL) return false;
        tup->as.tuple.elems = elems;
        tup->as.tuple.elem_count = pat->elem_count;
        init_expr->sema_type = tup;
        pat->resolved_tuple_type = tup;
        *out_ty = tup;
        return true;
    }
    if (init_expr != NULL) {
        if (!finalize_default_type(s, init_expr)) return false;
        *out_ty = init_expr->sema_type;
        return true;
    }
    *out_ty = NULL;
    return true;
}

static bool bind_destruct_pat(Sema *s,
                              CevDestructPat *pat,
                              SemaType *val_ty,
                              bool is_const) {
    if (val_ty == NULL) return false;
    if (!pat->is_tuple) {
        SemaType *ann = val_ty;
        if (pat->type != NULL) {
            ann = pat->resolved_type != NULL ? pat->resolved_type : resolve_type(s, pat->type);
            if (ann == NULL) return false;
            if (!same_base_type(ann, val_ty, false)) {
                if (ann->kind == STY_PTR && val_ty->kind == STY_PTR) {
                    if (!check_ptr_compat(s, ann->as.ptr.inner, val_ty->as.ptr.inner, true, pat->span)) {
                        return false;
                    }
                } else if (ann->kind == STY_SLICE && val_ty->kind == STY_SLICE &&
                           same_base_type(ann->as.slice.elem, val_ty->as.slice.elem, false) &&
                           (!val_ty->as.slice.elem->is_const || ann->as.slice.elem->is_const)) {
                    /* top-level []T -> [] const T covariance allowed */
                } else {
                    cev_diag_errorf(s->diags, pat->span,
                                    "type mismatch in destructuring binding '%.*s': expected '%s', got '%s'",
                                    (int)pat->name.len, pat->name.ptr, type_str(s, ann), type_str(s, val_ty));
                    return false;
                }
            }
        }
        pat->resolved_type = ann;
        if (pat->name.len == 1u && pat->name.ptr[0] == '_') {
            pat->local_id = 0u;
            return true;
        }
        if (!declare_var(s, pat->name, ann, is_const, pat->span, &pat->local_id)) {
            return false;
        }
        s->scope->vars[s->scope->count - 1u].check_unused = true;
        return true;
    }
    if (pat->elem_count == 0u) {
        if (val_ty->kind != STY_VOID) {
            cev_diag_errorf(s->diags, pat->span,
                            "empty tuple destructuring '()' requires 'void'/'()' value, got '%s'",
                            type_str(s, val_ty));
            return false;
        }
        pat->resolved_tuple_type = s->ty_void;
        return true;
    }
    if (val_ty->kind != STY_TUPLE) {
        cev_diag_errorf(s->diags, pat->span,
                        "tuple destructuring requires a tuple value, got '%s'",
                        type_str(s, val_ty));
        return false;
    }
    if (val_ty->as.tuple.elem_count != pat->elem_count) {
        cev_diag_errorf(s->diags, pat->span,
                        "destructuring binding count (%zu) does not match tuple length (%zu)",
                        pat->elem_count, val_ty->as.tuple.elem_count);
        return false;
    }
    pat->resolved_tuple_type = val_ty;
    for (size_t i = 0u; i < pat->elem_count; i++) {
        if (!bind_destruct_pat(s, &pat->elems[i], val_ty->as.tuple.elems[i], is_const)) {
            return false;
        }
    }
    return true;
}

static bool type_contains_result(const SemaType *t) {
    if (t == NULL) return false;
    if (t->kind == STY_ENUM && t->as.enm.decl != NULL && t->as.enm.decl->is_result) {
        return true;
    }
    if (t->kind == STY_ARRAY) {
        return type_contains_result(t->as.array.elem);
    }
    if (t->kind == STY_TUPLE) {
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (type_contains_result(t->as.tuple.elems[i])) return true;
        }
    }
    return false;
}

static bool check_stmt(Sema *s, CevStmt *st) {
    if (st == NULL) return false;
    switch (st->kind) {
    case STMT_DESTRUCT_VAR: {
        CevExpr *init = st->as.destruct_var.init;
        if (init == NULL) return false;
        if (check_expr(s, init) == NULL) return false;
        SemaType *init_ty = NULL;
        if (!resolve_destruct_pat_hint(s, &st->as.destruct_var.pattern, init, &init_ty)) {
            return false;
        }
        if (init_ty == NULL) init_ty = init->sema_type;
        return bind_destruct_pat(s, &st->as.destruct_var.pattern, init_ty, st->as.destruct_var.is_const);
    }
    case STMT_VAR: {
        SemaType *ann = NULL;
        if (st->as.var_decl.type != NULL) {
            ann = resolve_type(s, st->as.var_decl.type);
            if (ann == NULL) return false;
        }
        CevExpr *init = st->as.var_decl.init;
        if (init != NULL) {
            if (check_expr(s, init) == NULL) return false;
            if (ann != NULL) {
                if (!coerce_expr(s, init, ann)) return false;
            } else {
                if (!finalize_default_type(s, init)) return false;
                ann = init->sema_type;
            }
        }
        st->as.var_decl.resolved_type = ann;
        if (!declare_var(s, st->as.var_decl.name, ann, st->as.var_decl.is_const,
                         st->span, &st->as.var_decl.local_id)) {
            return false;
        }
        s->scope->vars[s->scope->count - 1u].check_unused = true;
        return true;
    }
    case STMT_ASSIGN: {
        CevExpr *lhs = st->as.assign.lhs;
        CevExpr *rhs = st->as.assign.rhs;
        if (st->as.assign.op == TOK_ASSIGN &&
            lhs->kind == EXPR_IDENT &&
            lhs->as.ident.name.len == 1u && lhs->as.ident.name.ptr[0] == '_') {
            SemaType *rt = check_expr(s, rhs);
            if (rt == NULL) return false;
            if (!finalize_default_type(s, rhs)) return false;
            lhs->sema_type = rhs->sema_type;
            return true;
        }
        SemaType *lt = check_expr(s, lhs);
        SemaType *rt = check_expr(s, rhs);
        if (lt == NULL || rt == NULL) return false;
        if (!lhs->is_lvalue) {
            cev_diag_errorf(s->diags, lhs->span, "left-hand side of assignment is not an lvalue");
            return false;
        }
        if (!lhs->is_mutable) {
            cev_diag_errorf(s->diags, lhs->span, "cannot assign to immutable const target");
            return false;
        }
        CevTokenKind op = st->as.assign.op;
        if (op != TOK_ASSIGN) {
            if (is_int_only_op(op)) {
                if (lt->kind != STY_INT) {
                    cev_diag_errorf(s->diags, st->span,
                                    "compound assignment '%s=' requires integer target, got '%s'",
                                    cev_token_kind_name(op), type_str(s, lt));
                    return false;
                }
            } else if (lt->kind != STY_INT && lt->kind != STY_FLOAT) {
                cev_diag_errorf(s->diags, st->span,
                                "compound assignment '%s=' requires numeric target, got '%s'",
                                cev_token_kind_name(op), type_str(s, lt));
                return false;
            }
        }
        if (!coerce_expr(s, rhs, lt)) return false;
        return true;
    }
    case STMT_RETURN: {
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->in_defer) {
                cev_diag_errorf(s->diags, st->span,
                                "'return' is not allowed inside 'defer'");
                return false;
            }
        }
        CevExpr *val = st->as.ret.value;
        if (s->cur_fn != NULL && s->cur_fn->is_handler && s->cur_fn->is_handler_trap) {
            cev_diag_errorf(s->diags, st->span,
                            "'return' is not allowed inside a 'trap' error handler");
            return false;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_reentrant) {
            if (s->cur_fn->resolved_init_err == NULL) {
                cev_diag_errorf(
                    s->diags, st->span,
                    "'return' is not allowed in infallible 'reentrant fn' (use 'reply' and exit the loop to terminate)");
                return false;
            }
            if (val == NULL) {
                cev_diag_errorf(
                    s->diags, st->span,
                    "'return' in fallible 'reentrant fn' must return an init error of type '%s'",
                    type_str(s, s->cur_fn->resolved_init_err));
                return false;
            }
            if (val->kind == EXPR_DOT_VARIANT &&
                cev_str_eq_cstr(val->as.dot_variant.variant_name, "Ok")) {
                cev_diag_errorf(
                    s->diags, val->span,
                    "cannot explicitly 'return .Ok' from 'reentrant fn'; handle is returned automatically at first 'receive'");
                return false;
            }
            if (check_expr(s, val) == NULL) return false;
            if (!coerce_expr(s, val, s->cur_fn->resolved_init_err)) return false;
            if (!coerce_expr(s, val, s->cur_ret_type)) return false;
            return true;
        }
        if (s->cur_ret_type->kind == STY_VOID) {
            if (val != NULL) {
                SemaType *vt = check_expr(s, val);
                if (vt == NULL) return false;
                if (vt->kind != STY_VOID) {
                    cev_diag_errorf(s->diags, val->span, "void function cannot return a value");
                    return false;
                }
            }
            return true;
        }
        if (val == NULL) {
            cev_diag_errorf(s->diags, st->span, "non-void function must return a value of type '%s'",
                            type_str(s, s->cur_ret_type));
            return false;
        }
        if (check_expr(s, val) == NULL) return false;
        if (!coerce_expr(s, val, s->cur_ret_type)) return false;
        /* Return escape check runs in post-pass monotone fixpoint. */
        return true;
    }
    case STMT_REPLY: {
        if (s->cur_fn == NULL || !s->cur_fn->is_reentrant) {
            cev_diag_errorf(s->diags, st->span,
                            "'reply' is only allowed inside a 'reentrant fn'");
            return false;
        }
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->in_defer) {
                cev_diag_errorf(s->diags, st->span,
                                "'reply' is not allowed inside 'defer' or 'errdefer'");
                return false;
            }
        }
        SemaType *rty = s->cur_fn->resolved_reply_type != NULL ? s->cur_fn->resolved_reply_type : s->ty_void;
        CevExpr *val = st->as.ret.value;
        if (rty->kind == STY_VOID) {
            if (val != NULL) {
                SemaType *vt = check_expr(s, val);
                if (vt == NULL) return false;
                if (vt->kind != STY_VOID) {
                    cev_diag_errorf(s->diags, val->span,
                                    "void 'reentrant fn' cannot 'reply' with a value");
                    return false;
                }
            }
            return true;
        }
        if (val == NULL) {
            cev_diag_errorf(s->diags, st->span,
                            "'reply' must provide a value of type '%s'",
                            type_str(s, rty));
            return false;
        }
        if (check_expr(s, val) == NULL) return false;
        if (!coerce_expr(s, val, rty)) return false;
        return true;
    }
    case STMT_DEFER: {
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->in_defer) {
                cev_diag_errorf(s->diags, st->span,
                                "nested '%s' is not allowed inside 'defer'",
                                st->as.defer_stmt.is_errdefer ? "errdefer" : "defer");
                return false;
            }
        }
        if (st->as.defer_stmt.is_errdefer) {
            if (s->cur_ret_type == NULL ||
                s->cur_ret_type->kind != STY_ENUM ||
                s->cur_ret_type->as.enm.decl == NULL ||
                !s->cur_ret_type->as.enm.decl->is_result) {
                cev_diag_errorf(s->diags, st->span,
                                "'errdefer' is only allowed in functions returning a Result type ('T ! E')");
                return false;
            }
        }
        if (st->as.defer_stmt.stmt != NULL &&
            (st->as.defer_stmt.stmt->kind == STMT_RETURN ||
             st->as.defer_stmt.stmt->kind == STMT_REPLY)) {
            cev_diag_errorf(s->diags, st->as.defer_stmt.stmt->span,
                            "'%s' is not allowed inside 'defer'",
                            st->as.defer_stmt.stmt->kind == STMT_REPLY ? "reply" : "return");
            return false;
        }
        TargetFrame defer_guard;
        memset(&defer_guard, 0, sizeof(defer_guard));
        defer_guard.in_defer = true;
        defer_guard.parent = s->targets;
        s->targets = &defer_guard;
        bool ok = check_stmt(s, st->as.defer_stmt.stmt);
        s->targets = defer_guard.parent;
        return ok;
    }
    case STMT_SPAWN: {
        if (s->runtime_mode == CEV_RT_NONE) {
            cev_diag_errorf(s->diags, st->span,
                            "cannot use 'spawn' with '--runtime=none' / '--freestanding'");
            return false;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_handler) {
            cev_diag_errorf(s->diags, st->span,
                            "cannot use 'spawn' inside an error handler");
            return false;
        }
        if (s->cur_fn != NULL && s->cur_fn->pkg_id == 0u &&
            cev_str_eq_cstr(s->cur_fn->name, "on_exit")) {
            cev_diag_errorf(s->diags, st->span,
                            "cannot use 'spawn' inside lifecycle hook 'on_exit'");
            return false;
        }
        CevExpr *call = st->as.spawn_stmt.call;
        if (call == NULL || call->kind != EXPR_CALL) {
            cev_diag_errorf(s->diags, st->span, "expected function call after 'spawn'");
            return false;
        }
        const CevExpr *prev_spawn_call = s->allow_sync_spawn_call;
        s->allow_sync_spawn_call = call;
        SemaType *spawn_res_ty = check_expr(s, call);
        s->allow_sync_spawn_call = prev_spawn_call;
        if (spawn_res_ty == NULL) return false;
        SemaType *ct = call->as.call.callee->sema_type;
        if (ct == NULL || (ct->kind != STY_FN && ct->kind != STY_REENTRANT)) {
            cev_diag_errorf(s->diags, call->span,
                            "'spawn' target must be an async, reentrant handle, or 'extern await fn' call");
            return false;
        }
        if (ct->kind == STY_FN && ct->as.fn.is_sync) {
            cev_diag_errorf(s->diags, call->span,
                            "cannot 'spawn' a 'sync' function; 'spawn' requires an async or 'extern await fn' function");
            return false;
        }
        if (ct->kind == STY_FN && ct->as.fn.decl != NULL && ct->as.fn.decl->is_reentrant) {
            cev_diag_errorf(s->diags, call->span,
                            "cannot 'spawn' a 'reentrant fn' constructor (the returned handle would be leaked); call it directly to obtain a handle");
            return false;
        }
        if (ct->kind == STY_FN && ct->as.fn.decl != NULL && ct->as.fn.decl->is_inline) {
            cev_diag_errorf(s->diags, call->span,
                            "cannot 'spawn' an 'inline fn' '%.*s'; wrap it in a regular 'fn'",
                            (int)ct->as.fn.decl->name.len, ct->as.fn.decl->name.ptr);
            return false;
        }
        if (type_contains_result(spawn_res_ty)) {
            cev_diag_errorf(s->diags, call->span,
                            "cannot 'spawn' a function returning Result ('%s'); handle the error inside the task or use 'await'",
                            type_str(s, spawn_res_ty));
            return false;
        }
        /* Spawn escape checks run in post-pass monotone fixpoint. */
        return true;
    }
    case STMT_WHILE: {
        CevExpr *cond = st->as.while_stmt.cond;
        SemaType *ct = check_expr(s, cond);
        if (ct == NULL) return false;
        if (ct->kind != STY_BOOL) {
            cev_diag_errorf(s->diags, cond->span,
                            "'while' condition must be 'bool', got '%s'",
                            type_str(s, ct));
            return false;
        }
        TargetFrame tf;
        memset(&tf, 0, sizeof(tf));
        tf.is_loop = true;
        tf.has_label = st->as.while_stmt.has_label;
        tf.label = st->as.while_stmt.label;
        tf.label_span = st->as.while_stmt.label_span;
        tf.id = s->next_target_id++;
        st->as.while_stmt.codegen_id = tf.id;

        if (tf.has_label) {
            for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
                if (p->has_label && cev_str_eq(p->label, tf.label)) {
                    cev_diag_errorf_note(s->diags, tf.label_span, p->label_span,
                                         "previous label here",
                                         "duplicate label '%.*s'",
                                         (int)tf.label.len, tf.label.ptr);
                    break;
                }
            }
        }
        tf.parent = s->targets;
        s->targets = &tf;
        bool ok = check_block_expr(s, st->as.while_stmt.body, false);
        s->targets = tf.parent;

        st->as.while_stmt.used_break = tf.used_break;
        st->as.while_stmt.used_continue = tf.used_continue;

        if (tf.has_label && !tf.used_break && !tf.used_continue) {
            cev_diag_errorf(s->diags, tf.label_span, "unused label '%.*s'",
                            (int)tf.label.len, tf.label.ptr);
            ok = false;
        }
        return ok;
    }
    case STMT_FOR: {
        SemaType *val_ty = NULL;
        if (st->as.for_stmt.is_range) {
            if (st->as.for_stmt.has_index) {
                cev_diag_errorf(s->diags, st->as.for_stmt.idx_span,
                                "cannot use index binding with integer range 'for' loop; write 'for (i in lo..hi)'");
                return false;
            }
            if (st->as.for_stmt.val_by_ptr) {
                cev_diag_errorf(s->diags, st->as.for_stmt.val_span,
                                "cannot take element pointer '.&' over integer range");
                return false;
            }
            CevExpr *lo = st->as.for_stmt.range_lo;
            CevExpr *hi = st->as.for_stmt.range_hi;
            SemaType *lt = check_expr(s, lo);
            SemaType *ht = check_expr(s, hi);
            if (lt == NULL || ht == NULL) return false;
            if (is_untyped_kind(lt->kind) && is_untyped_kind(ht->kind)) {
                if ((lt->kind != STY_UNTYPED_INT && lt->kind != STY_UNTYPED_CHAR) ||
                    (ht->kind != STY_UNTYPED_INT && ht->kind != STY_UNTYPED_CHAR)) {
                    cev_diag_errorf(s->diags, st->span,
                                    "'for' range bounds must be integer expressions");
                    return false;
                }
                SemaType *def_ty = (lt->kind == STY_UNTYPED_CHAR && ht->kind == STY_UNTYPED_CHAR)
                                       ? s->ty_u8
                                       : s->ty_i32;
                if (!coerce_expr(s, lo, def_ty) || !coerce_expr(s, hi, def_ty)) return false;
                lt = lo->sema_type;
                ht = hi->sema_type;
            } else if (is_untyped_kind(lt->kind) && ht->kind == STY_INT) {
                if (!coerce_expr(s, lo, ht)) return false;
                lt = lo->sema_type;
            } else if (is_untyped_kind(ht->kind) && lt->kind == STY_INT) {
                if (!coerce_expr(s, hi, lt)) return false;
                ht = hi->sema_type;
            }
            if (lt->kind != STY_INT || ht->kind != STY_INT) {
                cev_diag_errorf(s->diags, st->span,
                                "'for' range bounds must be integer types, got '%s' and '%s'",
                                type_str(s, lt), type_str(s, ht));
                return false;
            }
            if (!same_base_type(lt, ht, false)) {
                cev_diag_errorf(s->diags, st->span,
                                "'for' range bounds must have the same integer type, got '%s' and '%s' (no implicit conversion)",
                                type_str(s, lt), type_str(s, ht));
                return false;
            }
            st->as.for_stmt.range_type = lt;
            val_ty = lt;
        } else {
            CevExpr *iter = st->as.for_stmt.iter_expr;
            SemaType *it = check_expr(s, iter);
            if (it == NULL) return false;
            if (!finalize_default_type(s, iter)) return false;
            it = iter->sema_type;
            if (it->kind == STY_ARRAY) {
                SemaType *et = it->as.array.elem;
                if (st->as.for_stmt.val_by_ptr) {
                    if (!iter->is_lvalue) {
                        cev_diag_errorf(s->diags, iter->span,
                                        "cannot take element pointer '.&' over temporary array rvalue");
                        return false;
                    }
                    mark_lvalue_root_addr_taken(s, iter);
                    SemaType *pt = make_type(s, STY_PTR);
                    if (pt == NULL) return false;
                    bool elem_mut = iter->is_mutable && !et->is_const;
                    pt->as.ptr.inner = elem_mut ? et : with_const(s, et);
                    if (pt->as.ptr.inner == NULL) return false;
                    val_ty = pt;
                } else {
                    val_ty = et;
                }
            } else if (it->kind == STY_SLICE) {
                SemaType *et = it->as.slice.elem;
                if (st->as.for_stmt.val_by_ptr) {
                    SemaType *pt = make_type(s, STY_PTR);
                    if (pt == NULL) return false;
                    pt->as.ptr.inner = et;
                    val_ty = pt;
                } else {
                    val_ty = et;
                }
            } else if (it->kind == STY_STR) {
                if (st->as.for_stmt.val_by_ptr) {
                    SemaType *pt = make_type(s, STY_PTR);
                    if (pt == NULL) return false;
                    pt->as.ptr.inner = with_const(s, s->ty_u8);
                    if (pt->as.ptr.inner == NULL) return false;
                    val_ty = pt;
                } else {
                    val_ty = s->ty_u8;
                }
            } else {
                cev_diag_errorf(s->diags, iter->span,
                                "'for' loop requires an array, slice, 'str', or integer range, got '%s'",
                                type_str(s, it));
                return false;
            }
        }
        st->as.for_stmt.val_resolved_type = val_ty;

        TargetFrame tf;
        memset(&tf, 0, sizeof(tf));
        tf.is_loop = true;
        tf.has_label = st->as.for_stmt.has_label;
        tf.label = st->as.for_stmt.label;
        tf.label_span = st->as.for_stmt.label_span;
        tf.id = s->next_target_id++;
        st->as.for_stmt.codegen_id = tf.id;

        if (tf.has_label) {
            for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
                if (p->has_label && cev_str_eq(p->label, tf.label)) {
                    cev_diag_errorf_note(s->diags, tf.label_span, p->label_span,
                                         "previous label here",
                                         "duplicate label '%.*s'",
                                         (int)tf.label.len, tf.label.ptr);
                    break;
                }
            }
        }

        if (!push_scope(s)) return false;
        bool ok = true;
        if (st->as.for_stmt.has_index && !st->as.for_stmt.idx_is_discard) {
            if (!declare_var(s, st->as.for_stmt.idx_name, s->ty_usize, true,
                             st->as.for_stmt.idx_span, &st->as.for_stmt.idx_local_id)) {
                ok = false;
            } else {
                s->scope->vars[s->scope->count - 1u].check_unused = true;
            }
        }
        if (!st->as.for_stmt.val_is_discard) {
            if (!declare_var(s, st->as.for_stmt.val_name, val_ty, true,
                             st->as.for_stmt.val_span, &st->as.for_stmt.val_local_id)) {
                ok = false;
            } else {
                s->scope->vars[s->scope->count - 1u].check_unused = true;
            }
        }

        tf.parent = s->targets;
        s->targets = &tf;
        if (!check_block_expr(s, st->as.for_stmt.body, false)) {
            ok = false;
        }
        s->targets = tf.parent;
        pop_scope(s);

        st->as.for_stmt.used_break = tf.used_break;
        st->as.for_stmt.used_continue = tf.used_continue;

        if (tf.has_label && !tf.used_break && !tf.used_continue) {
            cev_diag_errorf(s->diags, tf.label_span, "unused label '%.*s'",
                            (int)tf.label.len, tf.label.ptr);
            ok = false;
        }
        return ok;
    }
    case STMT_BREAK: {
        TargetFrame *target = NULL;
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->in_defer) {
                cev_diag_errorf(s->diags, st->span, "cannot break out of 'defer'");
                return false;
            }
            if (st->as.brk.has_label) {
                if (p->has_label && cev_str_eq(p->label, st->as.brk.label)) {
                    target = p;
                    break;
                }
            } else if (p->is_loop) {
                target = p;
                break;
            }
        }
        if (target == NULL) {
            if (st->as.brk.has_label) {
                cev_diag_errorf(s->diags, st->as.brk.label_span,
                                "unknown break label ':%.*s'",
                                (int)st->as.brk.label.len, st->as.brk.label.ptr);
            } else {
                cev_diag_errorf(s->diags, st->span, "'break' outside of loop");
            }
            return false;
        }
        if (st->as.brk.value != NULL) {
            if (!st->as.brk.has_label || target->is_loop) {
                cev_diag_errorf(s->diags, st->span,
                                "value break is only allowed for labeled blocks");
                return false;
            }
            SemaType *vt = check_expr(s, st->as.brk.value);
            if (vt == NULL) return false;
            if (!record_break_val(s, target, st->as.brk.value)) return false;
            if (!target->has_value_break) {
                target->has_value_break = true;
                target->value_type = vt;
            } else {
                if (target->value_type->kind == STY_NULL &&
                    (vt->kind == STY_PTR || vt->kind == STY_FN || vt->kind == STY_REENTRANT ||
                     (vt->kind == STY_ENUM && vt->as.enm.decl != NULL && !vt->as.enm.decl->is_result))) {
                    SemaType *opt = make_opt_type(s, vt, st->span);
                    if (opt == NULL || !coerce_block_values(s, target, opt)) return false;
                    target->value_type = opt;
                } else if (vt->kind == STY_NULL &&
                           (target->value_type->kind == STY_PTR || target->value_type->kind == STY_FN ||
                            target->value_type->kind == STY_REENTRANT ||
                            (target->value_type->kind == STY_ENUM &&
                             target->value_type->as.enm.decl != NULL &&
                             !target->value_type->as.enm.decl->is_result))) {
                    SemaType *opt = make_opt_type(s, target->value_type, st->span);
                    if (opt == NULL || !coerce_block_values(s, target, opt)) return false;
                    target->value_type = opt;
                } else if (vt->kind == STY_OPT &&
                           same_base_type(vt->as.opt.inner, target->value_type, false)) {
                    if (!coerce_block_values(s, target, vt)) return false;
                    target->value_type = vt;
                } else if (is_untyped_kind(target->value_type->kind) && !is_untyped_kind(vt->kind)) {
                    if (!coerce_block_values(s, target, vt)) return false;
                    target->value_type = vt;
                } else {
                    if (!coerce_expr(s, st->as.brk.value, target->value_type)) return false;
                }
            }
        } else if (target->has_value_break) {
            cev_diag_errorf(s->diags, st->span,
                            "cannot mix value break and void break for label ':%.*s'",
                            (int)target->label.len, target->label.ptr);
            return false;
        }
        target->used_break = true;
        st->as.brk.target_id = target->id;
        return true;
    }
    case STMT_CONTINUE: {
        TargetFrame *target = NULL;
        for (TargetFrame *p = s->targets; p != NULL; p = p->parent) {
            if (p->in_defer) {
                cev_diag_errorf(s->diags, st->span, "cannot continue out of 'defer'");
                return false;
            }
            if (st->as.cont.has_label) {
                if (p->has_label && cev_str_eq(p->label, st->as.cont.label)) {
                    if (!p->is_loop) {
                        cev_diag_errorf(s->diags, st->as.cont.label_span,
                                        "'continue' target ':%.*s' is not a loop",
                                        (int)st->as.cont.label.len, st->as.cont.label.ptr);
                        return false;
                    }
                    target = p;
                    break;
                }
            } else if (p->is_loop) {
                target = p;
                break;
            }
        }
        if (target == NULL) {
            if (st->as.cont.has_label) {
                cev_diag_errorf(s->diags, st->as.cont.label_span,
                                "unknown continue label ':%.*s'",
                                (int)st->as.cont.label.len, st->as.cont.label.ptr);
            } else {
                cev_diag_errorf(s->diags, st->span, "'continue' outside of loop");
            }
            return false;
        }
        target->used_continue = true;
        st->as.cont.target_id = target->id;
        return true;
    }
    case STMT_EXPR: {
        CevExpr *ex = st->as.expr_stmt.expr;
        if (check_expr(s, ex) == NULL) return false;
        if (!finalize_default_type(s, ex)) return false;
        if (type_contains_result(ex->sema_type)) {
            cev_diag_errorf(s->diags, ex->span,
                            "Result value ('%s') cannot be silently discarded; handle it or explicitly discard with '_ = ...;'",
                            type_str(s, ex->sema_type));
            return false;
        }
        return true;
    }
    }
    return false;
}

static bool block_always_returns(const CevExpr *block);

static bool expr_always_returns(const CevExpr *e) {
    if (e == NULL) return false;
    if (e->kind == EXPR_BLOCK) {
        return block_always_returns(e);
    }
    if (e->kind == EXPR_IF) {
        return e->as.if_expr.else_branch != NULL &&
               expr_always_returns(e->as.if_expr.then_branch) &&
               expr_always_returns(e->as.if_expr.else_branch);
    }
    if (e->kind == EXPR_SWITCH) {
        if (e->as.switch_expr.arm_count == 0u) return false;
        for (size_t j = 0u; j < e->as.switch_expr.arm_count; j++) {
            if (!expr_always_returns(e->as.switch_expr.arms[j].body)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool block_always_returns(const CevExpr *block) {
    if (block == NULL || block->kind != EXPR_BLOCK) return false;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        const CevStmt *st = block->as.block.stmts[i];
        if (st->kind == STMT_RETURN) return true;
        if (st->kind == STMT_EXPR && expr_always_returns(st->as.expr_stmt.expr)) {
            return true;
        }
    }
    return false;
}

static bool int_type_bounds(const SemaType *ty,
                            int64_t *out_min,
                            int64_t *out_max,
                            uint64_t *out_umax) {
    if (ty == NULL || ty->kind != STY_INT) return false;
    uint8_t bits = ty->as.int_ty.bits;
    if (ty->as.int_ty.is_signed) {
        if (bits == 64u) {
            *out_min = INT64_MIN;
            *out_max = INT64_MAX;
        } else {
            int64_t half = (int64_t)(1ULL << (bits - 1u));
            *out_min = -half;
            *out_max = half - 1;
        }
        *out_umax = 0u;
    } else {
        *out_min = 0;
        *out_max = 0;
        if (bits == 64u) {
            *out_umax = UINT64_MAX;
        } else {
            *out_umax = (1ULL << bits) - 1ULL;
        }
    }
    return true;
}

bool cev_sema_check(CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevRuntimeMode runtime_mode,
                    bool whole_program_exe) {
    if (prog == NULL || arena == NULL || diags == NULL) {
        return false;
    }

    Sema s;
    memset(&s, 0, sizeof(s));
    s.arena = arena;
    s.diags = diags;
    s.prog = prog;
    s.runtime_mode = runtime_mode;
    s.next_target_id = 1u;
    init_builtin_types(&s);
    if (diags->oom) return false;

    if (prog->typedef_count > 0u) {
        s.typedef_state = cev_arena_alloc(arena, prog->typedef_count * sizeof(uint8_t), 1u);
        if (s.typedef_state == NULL) {
            diags->oom = true;
            return false;
        }
    }
    if (prog->global_count > 0u) {
        s.global_ct_state = cev_arena_alloc(arena, prog->global_count * sizeof(uint8_t), 1u);
        s.global_ct_vals = cev_arena_alloc(arena, prog->global_count * sizeof(CtVal), sizeof(void *));
        if (s.global_ct_state == NULL || s.global_ct_vals == NULL) {
            diags->oom = true;
            return false;
        }
    }

    /* Pass 0a: register struct & enum placeholders and check duplicate type names */
    for (size_t i = 0u; i < prog->struct_count; i++) {
        CevStructDecl *sd = prog->structs[i];
        if (is_builtin_type_name(sd->name)) {
            cev_diag_errorf(diags, sd->span, "struct cannot shadow builtin type '%.*s'",
                            (int)sd->name.len, sd->name.ptr);
        }
        for (size_t j = 0u; j < i; j++) {
            if (prog->structs[j]->pkg_id == sd->pkg_id &&
                cev_str_eq(prog->structs[j]->name, sd->name)) {
                cev_diag_errorf_note(diags, sd->span, prog->structs[j]->span,
                                     "previous struct declaration here",
                                     "duplicate struct '%.*s'",
                                     (int)sd->name.len, sd->name.ptr);
            }
        }
        SemaType *st = make_type(&s, STY_STRUCT);
        if (st == NULL) return false;
        st->as.strct.decl = sd;
        sd->resolved_type = st;
    }
    for (size_t i = 0u; i < prog->enum_count; i++) {
        CevEnumDecl *ed = prog->enums[i];
        s.cur_pkg_id = ed->pkg_id;
        s.cur_file_id = ed->file_id;
        if (is_builtin_type_name(ed->name)) {
            cev_diag_errorf(diags, ed->span, "enum cannot shadow builtin type '%.*s'",
                            (int)ed->name.len, ed->name.ptr);
        }
        CevStructDecl *dup_s = lookup_struct(&s, ed->name);
        if (dup_s != NULL) {
            cev_diag_errorf_note(diags, ed->span, dup_s->span,
                                 "previous struct declaration here",
                                 "enum '%.*s' conflicts with struct",
                                 (int)ed->name.len, ed->name.ptr);
        }
        for (size_t j = 0u; j < i; j++) {
            if (prog->enums[j]->pkg_id == ed->pkg_id &&
                cev_str_eq(prog->enums[j]->name, ed->name)) {
                cev_diag_errorf_note(diags, ed->span, prog->enums[j]->span,
                                     "previous enum declaration here",
                                     "duplicate enum '%.*s'",
                                     (int)ed->name.len, ed->name.ptr);
            }
        }
        SemaType *et = make_type(&s, STY_ENUM);
        if (et == NULL) return false;
        et->as.enm.decl = ed;
        ed->resolved_type = et;
    }

    /* Pass 0a-comptime: validate & resolve 'comptime fn' signatures before typedefs/fields */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (!fn->is_comptime) continue;
        s.cur_pkg_id = fn->pkg_id;
        s.cur_file_id = fn->file_id;
        if (is_builtin_type_name(fn->name)) {
            cev_diag_errorf(diags, fn->span,
                            "comptime function cannot shadow builtin type '%.*s'",
                            (int)fn->name.len, fn->name.ptr);
        }
        if (cev_str_eq_cstr(fn->name, "main") ||
            cev_str_eq_cstr(fn->name, "on_exit") ||
            is_pkg_lifecycle_name(fn->name)) {
            cev_diag_errorf(diags, fn->span,
                            "entry/lifecycle function '%.*s' cannot be declared 'comptime'",
                            (int)fn->name.len, fn->name.ptr);
        }
        for (size_t k = 0u; k < fn->param_count; k++) {
            s.allow_type_type = true;
            fn->params[k].resolved_type = resolve_type(&s, fn->params[k].type);
            s.allow_type_type = false;
            if (fn->params[k].resolved_type != NULL &&
                !ct_type_is_supported_val(fn->params[k].resolved_type)) {
                cev_diag_errorf(
                    diags, fn->params[k].span,
                    "comptime function parameter '%.*s' has unsupported type '%s' (allowed: type, integer, bool, str)",
                    (int)fn->params[k].name.len, fn->params[k].name.ptr,
                    type_str(&s, fn->params[k].resolved_type));
            }
        }
        if (fn->return_type == NULL) {
            cev_diag_errorf(diags, fn->span,
                            "comptime function '%.*s' must declare a return type (e.g. 'type' or 'usize')",
                            (int)fn->name.len, fn->name.ptr);
            fn->resolved_ret_type = NULL;
        } else {
            s.allow_type_type = true;
            fn->resolved_ret_type = resolve_type(&s, fn->return_type);
            s.allow_type_type = false;
            if (fn->resolved_ret_type != NULL &&
                !ct_type_is_supported_val(fn->resolved_ret_type)) {
                cev_diag_errorf(
                    diags, fn->return_type->span,
                    "comptime function '%.*s' has unsupported return type '%s' (allowed: type, integer, bool, str)",
                    (int)fn->name.len, fn->name.ptr,
                    type_str(&s, fn->resolved_ret_type));
            }
        }
    }

    size_t orig_struct_count = prog->struct_count;
    size_t orig_enum_count = prog->enum_count;

    /* Pass 0b: check duplicate typedef names & resolve typedefs */
    for (size_t i = 0u; i < prog->typedef_count; i++) {
        CevTypedefDecl *td = prog->typedefs[i];
        s.cur_pkg_id = td->pkg_id;
        s.cur_file_id = td->file_id;
        if (is_builtin_type_name(td->name)) {
            cev_diag_errorf(diags, td->span, "typedef cannot shadow builtin type '%.*s'",
                            (int)td->name.len, td->name.ptr);
        }
        CevStructDecl *dup_s = lookup_struct(&s, td->name);
        if (dup_s != NULL) {
            cev_diag_errorf_note(diags, td->span, dup_s->span,
                                 "previous struct declaration here",
                                 "typedef '%.*s' conflicts with struct",
                                 (int)td->name.len, td->name.ptr);
        }
        CevEnumDecl *dup_e = lookup_enum(&s, td->name);
        if (dup_e != NULL) {
            cev_diag_errorf_note(diags, td->span, dup_e->span,
                                 "previous enum declaration here",
                                 "typedef '%.*s' conflicts with enum",
                                 (int)td->name.len, td->name.ptr);
        }
        for (size_t j = 0u; j < i; j++) {
            if (prog->typedefs[j]->pkg_id == td->pkg_id &&
                cev_str_eq(prog->typedefs[j]->name, td->name)) {
                cev_diag_errorf_note(diags, td->span, prog->typedefs[j]->span,
                                     "previous typedef here",
                                     "duplicate typedef '%.*s'",
                                     (int)td->name.len, td->name.ptr);
            }
        }
        resolve_typedef_idx(&s, i);
    }

    /* Pass 0c: resolve source-declared struct fields & enum variants */
    for (size_t i = 0u; i < orig_struct_count; i++) {
        CevStructDecl *sd = prog->structs[i];
        s.cur_pkg_id = sd->pkg_id;
        s.cur_file_id = sd->file_id;
        for (size_t j = 0u; j < sd->field_count; j++) {
            for (size_t k = 0u; k < j; k++) {
                if (cev_str_eq(sd->fields[k].name, sd->fields[j].name)) {
                    cev_diag_errorf_note(diags, sd->fields[j].span, sd->fields[k].span,
                                         "previous field here",
                                         "duplicate field '%.*s' in struct '%.*s'",
                                         (int)sd->fields[j].name.len, sd->fields[j].name.ptr,
                                         (int)sd->name.len, sd->name.ptr);
                }
            }
            SemaType *ft = resolve_type(&s, sd->fields[j].type);
            if (ft != NULL && ft->kind == STY_VOID) {
                cev_diag_errorf(diags, sd->fields[j].span, "struct field cannot have type 'void'");
            }
            sd->fields[j].resolved_type = ft;
        }
    }
    for (size_t i = 0u; i < orig_enum_count; i++) {
        CevEnumDecl *ed = prog->enums[i];
        if (ed->is_result) continue;
        s.cur_pkg_id = ed->pkg_id;
        s.cur_file_id = ed->file_id;
        if (ed->tag_type == NULL) {
            ed->resolved_tag_type = s.ty_u32;
        } else {
            SemaType *rt = resolve_type(&s, ed->tag_type);
            if (rt == NULL) {
                ed->resolved_tag_type = s.ty_u32;
            } else if (rt->kind != STY_INT || rt->is_const) {
                cev_diag_errorf(diags, ed->tag_type->span,
                                "enum tag type must be a non-const integer type, got '%s'",
                                type_str(&s, rt));
                ed->resolved_tag_type = s.ty_u32;
            } else {
                ed->resolved_tag_type = rt;
            }
        }
        int64_t min_s = 0;
        int64_t max_s = 0;
        uint64_t max_u = 0u;
        int_type_bounds(ed->resolved_tag_type, &min_s, &max_s, &max_u);
        (void)min_s;

        bool is_signed_tag = ed->resolved_tag_type->as.int_ty.is_signed;
        bool have_prev = false;
        int64_t prev_s = 0;
        uint64_t prev_u = 0u;
        ed->has_payload = false;

        for (size_t j = 0u; j < ed->variant_count; j++) {
            CevEnumVariant *v = &ed->variants[j];
            for (size_t k = 0u; k < j; k++) {
                if (cev_str_eq(ed->variants[k].name, v->name)) {
                    cev_diag_errorf_note(diags, v->span, ed->variants[k].span,
                                         "previous variant here",
                                         "duplicate variant '%.*s' in enum '%.*s'",
                                         (int)v->name.len, v->name.ptr,
                                         (int)ed->name.len, ed->name.ptr);
                }
            }
            if (v->payload_type != NULL) {
                SemaType *pt = resolve_type(&s, v->payload_type);
                if (pt != NULL && pt->kind == STY_VOID) {
                    cev_diag_errorf(diags, v->span, "enum variant payload cannot have type 'void'");
                }
                v->resolved_payload = pt;
                ed->has_payload = true;
            }

            bool tag_ok = true;
            if (v->tag_expr != NULL) {
                if (!int_literal_fits(v->tag_expr->as.num_lit.text,
                                      v->tag_expr->as.num_lit.is_neg,
                                      ed->resolved_tag_type)) {
                    cev_diag_errorf(diags, v->tag_expr->span,
                                    "enum tag value out of range for '%s'",
                                    type_str(&s, ed->resolved_tag_type));
                    tag_ok = false;
                } else {
                    extract_int_pat_value(v->tag_expr, ed->resolved_tag_type,
                                          &v->tag_signed, &v->tag_unsigned);
                }
            } else if (is_signed_tag) {
                if (!have_prev) {
                    v->tag_signed = 0;
                } else if (prev_s == max_s) {
                    cev_diag_errorf(diags, v->span, "enum tag value overflows '%s'",
                                    type_str(&s, ed->resolved_tag_type));
                    tag_ok = false;
                } else {
                    v->tag_signed = prev_s + 1;
                }
            } else {
                if (!have_prev) {
                    v->tag_unsigned = 0u;
                } else if (prev_u == max_u) {
                    cev_diag_errorf(diags, v->span, "enum tag value overflows '%s'",
                                    type_str(&s, ed->resolved_tag_type));
                    tag_ok = false;
                } else {
                    v->tag_unsigned = prev_u + 1u;
                }
            }

            if (tag_ok) {
                prev_s = v->tag_signed;
                prev_u = v->tag_unsigned;
                have_prev = true;
                for (size_t k = 0u; k < j; k++) {
                    bool dup = is_signed_tag
                                   ? (ed->variants[k].tag_signed == v->tag_signed)
                                   : (ed->variants[k].tag_unsigned == v->tag_unsigned);
                    if (dup) {
                        cev_diag_errorf_note(diags, v->span, ed->variants[k].span,
                                             "previous variant with same tag value here",
                                             "duplicate enum tag value for variant '%.*s'",
                                             (int)v->name.len, v->name.ptr);
                        break;
                    }
                }
            }
        }
    }

    /*
     * Authoritative O(|V| + |E|) layout & value-recursion cycle validation
     * across all structs, enums (including Pass 0 synthesized result enums),
     * and typedefs. On valid acyclic programs this runs in a single linear pass.
     */
    for (size_t i = 0u; i < prog->struct_count && !diags->oom; i++) {
        CevStructDecl *sd = prog->structs[i];
        SemaType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = STY_STRUCT;
        tmp.as.strct.decl = sd;
        CevTypeLayout lo = { 0u, 1u };
        CevLayoutStatus st = cev_type_layout(&tmp, &arena->allocator, &lo);
        if (st == CEV_LAYOUT_ERR_OOM) {
            diags->oom = true;
            break;
        }
        if (st == CEV_LAYOUT_ERR_CYCLE) {
            for (size_t j = 0u; j < sd->field_count && !diags->oom; j++) {
                bool oom = false;
                if (cev_type_contains_by_value(sd->fields[j].resolved_type, STY_STRUCT, sd,
                                               &arena->allocator, &oom)) {
                    cev_diag_errorf(diags, sd->fields[j].span,
                                    "recursive struct '%.*s' by value is not allowed (use '.*')",
                                    (int)sd->name.len, sd->name.ptr);
                }
                if (oom) diags->oom = true;
            }
        } else if (st == CEV_LAYOUT_ERR_OVERFLOW) {
            cev_diag_errorf(diags, sd->span,
                            "struct '%.*s' size overflows maximum object size",
                            (int)sd->name.len, sd->name.ptr);
        } else if (st == CEV_LAYOUT_ERR_INVALID && diags->count == 0u) {
            cev_diag_errorf(diags, sd->span,
                            "struct '%.*s' has an invalid or unresolved field type",
                            (int)sd->name.len, sd->name.ptr);
        }
    }
    for (size_t i = 0u; i < prog->enum_count && !diags->oom; i++) {
        CevEnumDecl *ed = prog->enums[i];
        SemaType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = STY_ENUM;
        tmp.as.enm.decl = ed;
        CevTypeLayout lo = { 0u, 1u };
        CevLayoutStatus st = cev_type_layout(&tmp, &arena->allocator, &lo);
        if (st == CEV_LAYOUT_ERR_OOM) {
            diags->oom = true;
            break;
        }
        if (st == CEV_LAYOUT_ERR_CYCLE) {
            for (size_t j = 0u; j < ed->variant_count && !diags->oom; j++) {
                if (ed->variants[j].resolved_payload == NULL) continue;
                bool oom = false;
                if (cev_type_contains_by_value(ed->variants[j].resolved_payload, STY_ENUM, ed,
                                               &arena->allocator, &oom)) {
                    cev_diag_errorf(diags, ed->variants[j].span,
                                    "recursive enum '%.*s' by value is not allowed (use '.*')",
                                    (int)ed->name.len, ed->name.ptr);
                }
                if (oom) diags->oom = true;
            }
        } else if (st == CEV_LAYOUT_ERR_OVERFLOW) {
            cev_diag_errorf(diags, ed->span,
                            "%s '%.*s' size overflows maximum object size",
                            ed->is_result ? "result type" : "enum",
                            (int)ed->name.len, ed->name.ptr);
        } else if (st == CEV_LAYOUT_ERR_INVALID && diags->count == 0u) {
            cev_diag_errorf(diags, ed->span,
                            "enum '%.*s' has an invalid or unresolved payload/tag type",
                            (int)ed->name.len, ed->name.ptr);
        }
    }
    for (size_t i = 0u; i < prog->typedef_count && !diags->oom; i++) {
        CevTypedefDecl *td = prog->typedefs[i];
        if (td->resolved_type == NULL) continue;
        CevTypeLayout lo = { 0u, 1u };
        CevLayoutStatus st = cev_type_layout(td->resolved_type, &arena->allocator, &lo);
        if (st == CEV_LAYOUT_ERR_OOM) {
            diags->oom = true;
            break;
        }
        if (st == CEV_LAYOUT_ERR_OVERFLOW && diags->count == 0u) {
            cev_diag_errorf(diags, td->span,
                            "typedef '%.*s' size overflows maximum object size",
                            (int)td->name.len, td->name.ptr);
        }
    }
    /* Validate ?Enum all-ones sentinel collisions across forward-referenced decls. */
    for (size_t i = 0u; i < prog->struct_count && !diags->oom; i++) {
        CevStructDecl *sd = prog->structs[i];
        for (size_t j = 0u; j < sd->field_count; j++) {
            (void)validate_type_opt_enums_depth(&s, sd->fields[j].resolved_type, sd->fields[j].span, 0);
        }
    }
    for (size_t i = 0u; i < prog->enum_count && !diags->oom; i++) {
        CevEnumDecl *ed = prog->enums[i];
        for (size_t j = 0u; j < ed->variant_count; j++) {
            (void)validate_type_opt_enums_depth(&s, ed->variants[j].resolved_payload, ed->variants[j].span, 0);
        }
    }
    for (size_t i = 0u; i < prog->typedef_count && !diags->oom; i++) {
        CevTypedefDecl *td = prog->typedefs[i];
        (void)validate_type_opt_enums_depth(&s, td->resolved_type, td->span, 0);
    }
    s.decl_types_ready = true;
    if (!resolve_reflect_types(&s)) {
        return false;
    }

    /* Pass 1: register all function signatures & check duplicate names */
    if (prog->pkg_count == 0u) {
        CevPkgInfo *pi = cev_arena_alloc(arena, sizeof(CevPkgInfo), sizeof(void *));
        if (pi == NULL) {
            diags->oom = true;
            return false;
        }
        pi->pkg_id = 0u;
        pi->name = cev_str_from("main", 4u);
        pi->mangle_prefix = cev_str_from("", 0u);
        prog->pkgs = pi;
        prog->pkg_count = 1u;
    } else {
        for (size_t pi = 0u; pi < prog->pkg_count; pi++) {
            prog->pkgs[pi].globals = NULL;
            prog->pkgs[pi].global_count = 0u;
            prog->pkgs[pi].init_fn = NULL;
            prog->pkgs[pi].fini_fn = NULL;
        }
    }
    const CevFnDecl *main_fn = NULL;
    const CevFnDecl *on_exit_fn = NULL;
    size_t handler_ordinal = 0u;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        s.cur_pkg_id = fn->pkg_id;
        s.cur_file_id = fn->file_id;
        if (fn->is_handler) {
            /* Assign a deterministic, globally unique LLVM link name across files/packages. */
            CevStr pfx = (fn->pkg_id < prog->pkg_count) ? prog->pkgs[fn->pkg_id].mangle_prefix
                                                        : cev_str_from("", 0u);
            char hbuf[96];
            int hlen = snprintf(hbuf, sizeof(hbuf), "%.*s__cev_handler_%zu",
                                (int)pfx.len, pfx.ptr, handler_ordinal++);
            if (hlen > 0) {
                char *copy = cev_arena_alloc(arena, (size_t)hlen + 1u, 1u);
                if (copy == NULL) {
                    diags->oom = true;
                    return false;
                }
                memcpy(copy, hbuf, (size_t)hlen + 1u);
                fn->link_name = cev_str_from(copy, (size_t)hlen);
            }
            if (fn->param_count == 1u) {
                fn->params[0].resolved_type = resolve_type(&s, fn->params[0].type);
            }
            SemaType *in_ty = (fn->param_count == 1u) ? fn->params[0].resolved_type : NULL;
            bool in_ok = validate_handler_err_enum(&s, in_ty, fn->params[0].span, "input");
            bool out_ok = true;
            if (fn->is_handler_trap) {
                fn->resolved_ret_type = s.ty_void;
            } else {
                fn->resolved_ret_type = resolve_type(&s, fn->return_type);
                out_ok = validate_handler_err_enum(
                    &s, fn->resolved_ret_type,
                    fn->return_type != NULL ? fn->return_type->span : fn->span, "output");
                if (in_ok && out_ok && same_base_type(in_ty, fn->resolved_ret_type, false)) {
                    cev_diag_errorf(diags, fn->span,
                                    "handler input and output error types cannot be identical ('%s')",
                                    type_str(&s, in_ty));
                    out_ok = false;
                }
            }
            if (in_ok && out_ok) {
                for (size_t j = 0u; j < i; j++) {
                    const CevFnDecl *prev = prog->fns[j];
                    if (!prev->is_handler || prev->pkg_id != fn->pkg_id ||
                        prev->param_count != 1u || prev->params[0].resolved_type == NULL) {
                        continue;
                    }
                    if (!same_base_type(prev->params[0].resolved_type, in_ty, false)) {
                        continue;
                    }
                    if (prev->is_handler_trap && fn->is_handler_trap) {
                        cev_diag_errorf_note(diags, fn->span, prev->span,
                                             "previous 'trap' handler here",
                                             "duplicate package 'trap' error handler for '%s'",
                                             type_str(&s, in_ty));
                    } else if (prev->is_handler_trap != fn->is_handler_trap) {
                        cev_diag_errorf_note(
                            diags, fn->span, prev->span,
                            "conflicting handler declared here",
                            "package cannot define both a conversion handler and a 'trap' handler for error type '%s'",
                            type_str(&s, in_ty));
                    } else if (prev->resolved_ret_type != NULL &&
                               same_base_type(prev->resolved_ret_type, fn->resolved_ret_type, false)) {
                        cev_diag_errorf_note(diags, fn->span, prev->span,
                                             "previous conversion handler here",
                                             "duplicate package error handler from '%s' to '%s'",
                                             type_str(&s, in_ty),
                                             type_str(&s, fn->resolved_ret_type));
                    }
                }
            }
            continue;
        }
        for (size_t j = 0u; j < i; j++) {
            if (!prog->fns[j]->is_handler &&
                prog->fns[j]->pkg_id == fn->pkg_id &&
                cev_str_eq(prog->fns[j]->name, fn->name)) {
                cev_diag_errorf_note(diags, fn->span, prog->fns[j]->span,
                                     "previous function declaration here",
                                     "duplicate function '%.*s'",
                                     (int)fn->name.len, fn->name.ptr);
            }
        }
        if (fn->is_comptime) {
            continue;
        }
        if (fn->is_reentrant) {
            fn->resolved_qe_type = (fn->qe_type != NULL) ? resolve_type(&s, fn->qe_type) : s.ty_void;
            fn->resolved_reply_type = (fn->reply_type != NULL) ? resolve_type(&s, fn->reply_type) : s.ty_void;
            if (fn->init_err_type != NULL) {
                fn->resolved_init_err = resolve_type(&s, fn->init_err_type);
            }
            if (fn->resolved_qe_type != NULL && fn->resolved_reply_type != NULL) {
                SemaType *hty = make_type(&s, STY_REENTRANT);
                if (hty == NULL) return false;
                hty->as.reentrant.qe_type = fn->resolved_qe_type;
                hty->as.reentrant.reply_type = fn->resolved_reply_type;
                fn->resolved_handle_type = hty;
                if (fn->init_err_type != NULL) {
                    if (fn->resolved_init_err != NULL) {
                        fn->resolved_ret_type = make_result_type(
                            &s, hty, fn->resolved_init_err, fn->span, fn->span, fn->init_err_type->span);
                    }
                } else {
                    fn->resolved_ret_type = hty;
                }
            }
        } else {
            fn->resolved_ret_type = resolve_type(&s, fn->return_type);
        }
        if (fn->is_extern && fn->resolved_ret_type != NULL) {
            check_c_abi_type(&s, fn->resolved_ret_type, true,
                             fn->return_type != NULL ? fn->return_type->span : fn->span);
        } else if (!fn->is_extern && fn->resolved_ret_type != NULL &&
                   fn->resolved_ret_type->kind == STY_OPT &&
                   fn->resolved_ret_type->as.opt.inner != NULL &&
                   fn->resolved_ret_type->as.opt.inner->kind == STY_PTR) {
            cev_diag_warningf(
                diags, fn->return_type != NULL ? fn->return_type->span : fn->span,
                "function '%.*s' returns optional pointer '%s'; prefer 'T ! E' for fallible operations",
                (int)fn->name.len, fn->name.ptr, type_str(&s, fn->resolved_ret_type));
        }
        for (size_t k = 0u; k < fn->param_count; k++) {
            fn->params[k].resolved_type = resolve_type(&s, fn->params[k].type);
            if (fn->is_extern && fn->params[k].resolved_type != NULL) {
                check_c_abi_type(&s, fn->params[k].resolved_type, false, fn->params[k].span);
            }
        }
        if (fn->is_extern) {
            for (size_t j = 0u; j < i; j++) {
                const CevFnDecl *prev = prog->fns[j];
                if (!prev->is_extern || !cev_str_eq(prev->name, fn->name)) continue;
                if (prev->pkg_id == fn->pkg_id) continue; /* same-pkg duplicate already reported */
                if (prev->body != NULL && fn->body != NULL) {
                    cev_diag_errorf_note(diags, fn->span, prev->span,
                                         "previous extern function definition here",
                                         "duplicate extern function definition '%.*s' across packages",
                                         (int)fn->name.len, fn->name.ptr);
                } else {
                    bool sig_ok = (prev->is_sync == fn->is_sync) &&
                                  (prev->param_count == fn->param_count) &&
                                  (prev->resolved_ret_type != NULL && fn->resolved_ret_type != NULL &&
                                   same_base_type(prev->resolved_ret_type, fn->resolved_ret_type, true));
                    for (size_t k = 0u; sig_ok && k < fn->param_count; k++) {
                        if (prev->params[k].resolved_type == NULL ||
                            fn->params[k].resolved_type == NULL ||
                            !same_base_type(prev->params[k].resolved_type,
                                            fn->params[k].resolved_type, true)) {
                            sig_ok = false;
                        }
                    }
                    if (!sig_ok) {
                        cev_diag_errorf_note(diags, fn->span, prev->span,
                                             "previous extern declaration here",
                                             "conflicting extern declaration '%.*s' across packages",
                                             (int)fn->name.len, fn->name.ptr);
                    }
                }
            }
        }
        if (cev_str_eq_cstr(fn->name, "main") ||
            cev_str_eq_cstr(fn->name, "on_exit") ||
            is_pkg_lifecycle_name(fn->name)) {
            bool is_main_name = cev_str_eq_cstr(fn->name, "main");
            bool is_on_exit_name = cev_str_eq_cstr(fn->name, "on_exit");
            if (fn->is_extern) {
                cev_diag_errorf(diags, fn->span,
                                "%s '%.*s' cannot be declared 'extern'",
                                is_main_name ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (fn->is_reentrant) {
                cev_diag_errorf(diags, fn->span,
                                "%s '%.*s' cannot be declared 'reentrant'",
                                is_main_name ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (fn->is_inline) {
                cev_diag_errorf(diags, fn->span,
                                "%s '%.*s' cannot be declared 'inline'",
                                is_main_name ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (fn->is_pub) {
                cev_diag_errorf(diags, fn->span,
                                "%s '%.*s' cannot be declared 'pub'",
                                is_main_name ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (is_on_exit_name && fn->pkg_id != 0u) {
                cev_diag_errorf(diags, fn->span,
                                "lifecycle hook 'on_exit' is only allowed in the root executable package");
            }
        }
        if (s.runtime_mode == CEV_RT_NONE) {
            if (!fn->is_sync && !fn->is_inline) {
                cev_diag_errorf(
                    diags, fn->span,
                    "async function '%.*s' is not allowed with '--runtime=none' / '--freestanding' (declare as 'sync fn' or 'inline fn')",
                    (int)fn->name.len, fn->name.ptr);
            }
            if (cev_str_eq_cstr(fn->name, "on_exit") || is_pkg_lifecycle_name(fn->name)) {
                cev_diag_errorf(
                    diags, fn->span,
                    "lifecycle hook '%.*s' is not allowed with '--runtime=none' / '--freestanding'",
                    (int)fn->name.len, fn->name.ptr);
            }
        } else if (is_pkg_lifecycle_name(fn->name)) {
            bool sig_ok = (fn->param_count == 0u &&
                           (fn->resolved_ret_type == NULL ||
                            fn->resolved_ret_type->kind == STY_VOID));
            if (!sig_ok) {
                cev_diag_errorf(
                    diags, fn->span,
                    "package lifecycle hook '%.*s' must have signature 'fn %.*s()' or 'sync fn %.*s()'",
                    (int)fn->name.len, fn->name.ptr,
                    (int)fn->name.len, fn->name.ptr,
                    (int)fn->name.len, fn->name.ptr);
            }
            if (fn->pkg_id < prog->pkg_count) {
                if (cev_str_eq_cstr(fn->name, "init") && prog->pkgs[fn->pkg_id].init_fn == NULL) {
                    prog->pkgs[fn->pkg_id].init_fn = fn;
                } else if (cev_str_eq_cstr(fn->name, "fini") && prog->pkgs[fn->pkg_id].fini_fn == NULL) {
                    prog->pkgs[fn->pkg_id].fini_fn = fn;
                }
            }
        } else if (fn->pkg_id == 0u && cev_str_eq_cstr(fn->name, "main")) {
            main_fn = fn;
            if (fn->is_sync) {
                cev_diag_errorf(diags, fn->span,
                                "entry function 'main' cannot be declared 'sync'");
            }
            if (fn->param_count > 0u) {
                cev_diag_errorf(diags, fn->span,
                                "v0 'main' cannot take parameters yet");
            }
            if (fn->resolved_ret_type != NULL &&
                fn->resolved_ret_type->kind != STY_VOID &&
                !same_base_type(fn->resolved_ret_type, s.ty_i32, false)) {
                cev_diag_errorf(diags, fn->span,
                                "'main' must return void or i32 in v0");
            }
        } else if (fn->pkg_id == 0u && cev_str_eq_cstr(fn->name, "on_exit")) {
            on_exit_fn = fn;
            if (!fn->is_sync) {
                cev_diag_errorf(diags, fn->span,
                                "lifecycle hook 'on_exit' must be declared 'sync fn'");
            }
            bool sig_ok = (fn->param_count == 1u &&
                           fn->params[0].resolved_type != NULL &&
                           same_base_type(fn->params[0].resolved_type, s.ty_i32, false) &&
                           fn->resolved_ret_type != NULL &&
                           same_base_type(fn->resolved_ret_type, s.ty_i32, false));
            if (!sig_ok) {
                cev_diag_errorf(
                    diags, fn->span,
                    "lifecycle hook 'on_exit' must have exact signature 'sync fn on_exit(code: i32) i32'");
            }
        }
    }
    if (on_exit_fn != NULL && main_fn == NULL) {
        cev_diag_errorf(
            diags, on_exit_fn->span,
            "lifecycle hook 'on_exit' requires an entry function 'main' in the same executable unit");
    }
    if (s.runtime_mode != CEV_RT_NONE) {
        for (size_t pi = 0u; pi < prog->pkg_count; pi++) {
            if (prog->pkgs[pi].fini_fn != NULL && prog->pkgs[pi].init_fn == NULL) {
                CevStr pn = pkg_display_name(&s, (uint32_t)pi);
                cev_diag_warningf(
                    diags, prog->pkgs[pi].fini_fn->span,
                    "package '%.*s' defines 'fini()' without 'init()'; an implicit no-op 'init()' is synthesized",
                    (int)pn.len, pn.ptr);
            }
        }
    }

    /* Pass 1b-i: register top-level global names & explicit type annotations across all packages */
    for (size_t i = 0u; i < prog->global_count; i++) {
        CevGlobalDecl *gd = prog->globals[i];
        s.cur_pkg_id = gd->pkg_id;
        s.cur_file_id = gd->file_id;
        if (is_builtin_type_name(gd->name)) {
            cev_diag_errorf(diags, gd->span, "global cannot shadow builtin type '%.*s'",
                            (int)gd->name.len, gd->name.ptr);
        }
        for (size_t j = 0u; j < i; j++) {
            if (prog->globals[j]->pkg_id == gd->pkg_id &&
                cev_str_eq(prog->globals[j]->name, gd->name)) {
                cev_diag_errorf_note(diags, gd->span, prog->globals[j]->span,
                                     "previous global declaration here",
                                     "duplicate global '%.*s'",
                                     (int)gd->name.len, gd->name.ptr);
            }
        }
        CevFnDecl *dup_fn = lookup_fn(&s, gd->name);
        if (dup_fn != NULL) {
            cev_diag_errorf_note(diags, gd->span, dup_fn->span,
                                 "previous function declaration here",
                                 "global '%.*s' conflicts with function",
                                 (int)gd->name.len, gd->name.ptr);
        }
        SemaType *ann = NULL;
        if (gd->type != NULL) {
            ann = resolve_type(&s, gd->type);
            if (ann != NULL && ann->kind == STY_VOID) {
                cev_diag_errorf(diags, gd->span, "global variable cannot have type 'void'");
                ann = NULL;
            } else if (ann != NULL && cev_type_is_zst(ann)) {
                cev_diag_errorf(diags, gd->span, "global variable cannot have zero-sized type '%s'",
                                type_str(&s, ann));
                ann = NULL;
            }
        }
        gd->resolved_type = ann;
    }
    /* Pass 1b-ii: validate global initializers (imported packages before importers, forward within each pkg) */
    for (size_t pkg_rev = prog->pkg_count; pkg_rev > 0u; pkg_rev--) {
        uint32_t target_pid = (uint32_t)(pkg_rev - 1u);
        for (size_t i = 0u; i < prog->global_count; i++) {
            CevGlobalDecl *gd = prog->globals[i];
            if (gd->pkg_id != target_pid) continue;
            s.cur_pkg_id = gd->pkg_id;
            s.cur_file_id = gd->file_id;
            SemaType *ann = gd->resolved_type;
            if (gd->init != NULL) {
                s.cur_fn = NULL;
                if (check_expr(&s, gd->init) != NULL) {
                    if (!is_const_global_init(gd->init)) {
                        cev_diag_errorf(diags, gd->init->span,
                                        "global initializer must be a compile-time constant expression");
                    } else if (ann != NULL) {
                        (void)coerce_expr(&s, gd->init, ann);
                    } else if (finalize_default_type(&s, gd->init)) {
                        ann = gd->init->sema_type;
                        if (ann->kind == STY_VOID) {
                            cev_diag_errorf(diags, gd->init->span,
                                            "cannot initialize global with 'void' expression");
                            ann = NULL;
                        } else if (cev_type_is_zst(ann)) {
                            cev_diag_errorf(diags, gd->init->span,
                                            "cannot initialize global with zero-sized type '%s'",
                                            type_str(&s, ann));
                            ann = NULL;
                        }
                    }
                }
            }
            if (gd->init == NULL && ann != NULL && type_has_nonzero_opt_sentinel_depth(ann, 0)) {
                cev_diag_errorf(
                    diags, gd->span,
                    "global variable '%.*s' of type '%s' has a non-zero null sentinel and requires an explicit initializer (e.g. '= null')",
                    (int)gd->name.len, gd->name.ptr, type_str(&s, ann));
            }
            gd->resolved_type = ann;
            if (ann != NULL) {
                SemaType *pt = make_type(&s, STY_PTR);
                if (pt == NULL) return false;
                pt->as.ptr.inner = ann;
                gd->ptr_type = pt;
            }
        }
    }

    /* Aggregate per-package global declarations onto CevPkgInfo (Option B). */
    if (prog->global_count > 0u && prog->pkg_count > 0u) {
        for (size_t i = 0u; i < prog->global_count; i++) {
            uint32_t pid = prog->globals[i]->pkg_id;
            if (pid < prog->pkg_count) {
                prog->pkgs[pid].global_count++;
            }
        }
        size_t *pkg_gcur = cev_arena_alloc(arena, prog->pkg_count * sizeof(size_t), sizeof(size_t));
        if (pkg_gcur == NULL) {
            diags->oom = true;
            return false;
        }
        for (size_t pi = 0u; pi < prog->pkg_count; pi++) {
            size_t cnt = prog->pkgs[pi].global_count;
            if (cnt > 0u) {
                prog->pkgs[pi].globals = cev_arena_alloc(
                    arena, cnt * sizeof(CevGlobalDecl *), sizeof(void *));
                if (prog->pkgs[pi].globals == NULL) {
                    diags->oom = true;
                    return false;
                }
            }
        }
        for (size_t i = 0u; i < prog->global_count; i++) {
            uint32_t pid = prog->globals[i]->pkg_id;
            if (pid < prog->pkg_count) {
                prog->pkgs[pid].globals[pkg_gcur[pid]++] = prog->globals[i];
            }
        }
    }

    /* Pass 2: check function bodies */
    bool any_body_type_err = (diags->error_count != 0u);
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (fn->is_comptime || fn->resolved_ret_type == NULL ||
            ((fn->is_extern || fn->is_handler) && fn->body == NULL)) continue;
        s.cur_pkg_id = fn->pkg_id;
        s.cur_file_id = fn->file_id;
        s.cur_fn = fn;
        s.cur_ret_type = fn->resolved_ret_type;
        s.cur_receive_count = 0u;
        size_t errs_before_body = diags->error_count;
        if (!push_scope(&s)) return false;
        for (size_t k = 0u; k < fn->param_count; k++) {
            if (fn->params[k].resolved_type != NULL) {
                declare_var(&s, fn->params[k].name, fn->params[k].resolved_type,
                            fn->is_handler, fn->params[k].span, &fn->params[k].local_id);
            }
        }
        if (fn->body != NULL) {
            for (size_t st_i = 0u; st_i < fn->body->as.block.stmt_count; st_i++) {
                CevStmt *st = fn->body->as.block.stmts[st_i];
                s.allow_mode_require_expr = NULL;
                if (st_i == 0u && st->kind == STMT_EXPR &&
                    st->as.expr_stmt.expr->kind == EXPR_BUILTIN_CALL &&
                    cev_str_eq_cstr(st->as.expr_stmt.expr->as.builtin.name, "@mode_require")) {
                    s.allow_mode_require_expr = st->as.expr_stmt.expr;
                }
                check_stmt(&s, st);
                s.allow_mode_require_expr = NULL;
            }
            if (fn->is_reentrant) {
                if (s.cur_receive_count == 0u) {
                    cev_diag_errorf(diags, fn->span,
                                    "reentrant function '%.*s' must contain exactly one 'receive' expression",
                                    (int)fn->name.len, fn->name.ptr);
                }
            } else if (fn->resolved_ret_type->kind != STY_VOID && !block_always_returns(fn->body)) {
                cev_diag_errorf(diags, fn->span,
                                "non-void function '%.*s' may exit without returning a value",
                                (int)fn->name.len, fn->name.ptr);
            }
        }
        if (diags->error_count > errs_before_body) {
            any_body_type_err = true;
        }
        pop_scope(&s);
        s.cur_fn = NULL;
    }

    if (!any_body_type_err && !diags->oom) {
        /* Pass 2b: Route A escape analysis with inter-procedural shell/content summaries. */
        cev_sema_check_program_escapes(arena, diags, prog);
    }

    if (diags->error_count != 0u || diags->oom) {
        return false;
    }

    /* Final safety check: ensure every synthesized struct/enum/result has a validated layout before MIR/codegen. */
    for (size_t i = 0u; i < prog->struct_count && !diags->oom; i++) {
        CevStructDecl *sd = prog->structs[i];
        if (sd->layout_state == 2u) continue;
        SemaType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = STY_STRUCT;
        tmp.as.strct.decl = sd;
        CevTypeLayout lo = { 0u, 1u };
        CevLayoutStatus st = cev_type_layout(&tmp, &arena->allocator, &lo);
        if (st == CEV_LAYOUT_ERR_OOM) {
            diags->oom = true;
            break;
        }
        if (st == CEV_LAYOUT_ERR_CYCLE) {
            for (size_t j = 0u; j < sd->field_count && !diags->oom; j++) {
                bool oom = false;
                if (cev_type_contains_by_value(sd->fields[j].resolved_type, STY_STRUCT, sd,
                                               &arena->allocator, &oom)) {
                    cev_diag_errorf(diags, sd->fields[j].span,
                                    "recursive struct '%.*s' by value is not allowed (use '.*')",
                                    (int)sd->name.len, sd->name.ptr);
                }
                if (oom) diags->oom = true;
            }
        } else if (st != CEV_LAYOUT_OK) {
            cev_diag_errorf(diags, sd->span,
                            "struct '%.*s' layout failed (%s)",
                            (int)sd->name.len, sd->name.ptr,
                            cev_layout_status_name(st));
        }
        for (size_t j = 0u; j < sd->field_count && !diags->oom; j++) {
            (void)validate_type_opt_enums_depth(&s, sd->fields[j].resolved_type, sd->fields[j].span, 0);
        }
    }
    for (size_t i = 0u; i < prog->enum_count && !diags->oom; i++) {
        CevEnumDecl *ed = prog->enums[i];
        if (ed->layout_state == 2u) continue;
        SemaType tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.kind = STY_ENUM;
        tmp.as.enm.decl = ed;
        CevTypeLayout lo = { 0u, 1u };
        CevLayoutStatus st = cev_type_layout(&tmp, &arena->allocator, &lo);
        if (st == CEV_LAYOUT_ERR_OOM) {
            diags->oom = true;
            break;
        }
        if (st == CEV_LAYOUT_ERR_CYCLE) {
            for (size_t j = 0u; j < ed->variant_count && !diags->oom; j++) {
                if (ed->variants[j].resolved_payload == NULL) continue;
                bool oom = false;
                if (cev_type_contains_by_value(ed->variants[j].resolved_payload, STY_ENUM, ed,
                                               &arena->allocator, &oom)) {
                    cev_diag_errorf(diags, ed->variants[j].span,
                                    "recursive enum '%.*s' by value is not allowed (use '.*')",
                                    (int)ed->name.len, ed->name.ptr);
                }
                if (oom) diags->oom = true;
            }
        } else if (st != CEV_LAYOUT_OK) {
            cev_diag_errorf(diags, ed->span,
                            "%s '%.*s' layout failed (%s)",
                            ed->is_result ? "result type" : "enum",
                            (int)ed->name.len, ed->name.ptr,
                            cev_layout_status_name(st));
        }
        for (size_t j = 0u; j < ed->variant_count && !diags->oom; j++) {
            (void)validate_type_opt_enums_depth(&s, ed->variants[j].resolved_payload, ed->variants[j].span, 0);
        }
    }
    if (diags->error_count != 0u || diags->oom) {
        return false;
    }

    /* Pass 3: bottom-up call-graph coloring & static transitive cost analysis (K = 256) */
    cev_sema_run_coloring_pass(prog, arena, diags);
    /* Pass 3b: static sync-spawn purity propagation for exported C callbacks & on_exit */
    cev_sema_run_sync_spawn_purity_pass(prog, arena, diags);
    if (diags->error_count != 0u || diags->oom) {
        return false;
    }
    /* Pass 3c: evaluate all @comptime(...) expressions via layout-exact CFG-MIR sync interpreter */
    if (!cev_comptime_eval_program(prog, arena, diags)) {
        return false;
    }
    /* Pass 3d: whole-unit function reachability DCE & unused private function warnings */
    cev_sema_run_reachability_pass(prog, arena, diags, whole_program_exe);
    return diags->error_count == 0u && !diags->oom;
}
