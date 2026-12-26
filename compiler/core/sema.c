#include "sema.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    CevStr name;
    SemaType *type;
    bool is_const;
    size_t local_id;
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
    uint8_t *typedef_state; /* 0 = unvisited, 1 = visiting, 2 = done */
    uint8_t *local_ptr_taint;
    size_t local_ptr_taint_cap;
    struct LocalAliasList *local_aliases;
    size_t local_aliases_cap;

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
    }
    if (n > 0) {
        *pos += (size_t)n;
        if (*pos >= cap) *pos = cap - 1u;
    }
}

static const char *type_str(Sema *s, const SemaType *t) {
    char tmp[128];
    size_t pos = 0u;
    tmp[0] = '\0';
    format_type_name(t, tmp, sizeof(tmp), &pos);
    tmp[pos] = '\0';
    char *copy = cev_arena_alloc(s->arena, pos + 1u, 1u);
    if (copy == NULL) {
        s->diags->oom = true;
        return "<type>";
    }
    memcpy(copy, tmp, pos + 1u);
    return copy;
}

static bool same_base_type(const SemaType *a, const SemaType *b, bool check_const) {
    if (a == NULL || b == NULL) return a == b;
    if (check_const && a->is_const != b->is_const) return false;
    if (a->kind != b->kind) return false;
    switch (a->kind) {
    case STY_VOID:
    case STY_BOOL:
    case STY_STR:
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
    }
    return false;
}

static bool parse_u64_literal(CevStr text, uint64_t *out_val) {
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

        if (d >= base || val > (UINT64_MAX - d) / base) {
            return false;
        }
        val = val * base + d;
    }
    *out_val = val;
    return true;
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
        if (s->prog->fns[i]->pkg_id == pkg_id && cev_str_eq(s->prog->fns[i]->name, name)) {
            return s->prog->fns[i];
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
           cev_str_eq_cstr(n, "str");
}

static bool checked_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > (uint64_t)INT64_MAX || b > (uint64_t)INT64_MAX) return false;
    if (a > (uint64_t)INT64_MAX - b) return false;
    *out = a + b;
    return true;
}

static bool checked_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a != 0u && b > (uint64_t)INT64_MAX / a) return false;
    *out = a * b;
    return true;
}

static bool checked_align_up_u64(uint64_t v, uint64_t a, uint64_t *out) {
    if (a <= 1u) {
        if (v > (uint64_t)INT64_MAX) return false;
        *out = v;
        return true;
    }
    uint64_t rem = v % a;
    if (rem == 0u) {
        if (v > (uint64_t)INT64_MAX) return false;
        *out = v;
        return true;
    }
    return checked_add_u64(v, a - rem, out);
}

static bool checked_type_layout_depth(const SemaType *t,
                                      uint64_t *out_size,
                                      uint64_t *out_align,
                                      int depth) {
    if (t == NULL || depth > 64) {
        *out_size = 0u;
        *out_align = 1u;
        return true;
    }
    switch (t->kind) {
    case STY_VOID:
        *out_size = 0u;
        *out_align = 1u;
        return true;
    case STY_BOOL:
        *out_size = 1u;
        *out_align = 1u;
        return true;
    case STY_INT: {
        uint64_t sz = t->as.int_ty.is_size ? 8u : (uint64_t)(t->as.int_ty.bits / 8u);
        if (sz == 0u) sz = 1u;
        *out_size = sz;
        *out_align = sz;
        return true;
    }
    case STY_FLOAT: {
        uint64_t sz = (t->as.float_ty.bits == 32u) ? 4u : 8u;
        *out_size = sz;
        *out_align = sz;
        return true;
    }
    case STY_PTR:
    case STY_FN:
    case STY_NULL:
    case STY_UNTYPED_DOT_VARIANT:
    case STY_UNTYPED_INT:
    case STY_UNTYPED_CHAR:
    case STY_UNTYPED_FLOAT:
        *out_size = 8u;
        *out_align = 8u;
        return true;
    case STY_STR:
    case STY_SLICE:
    case STY_UNTYPED_EMPTY_SLICE:
        *out_size = 16u;
        *out_align = 8u;
        return true;
    case STY_ARRAY: {
        uint64_t esz = 0u, eal = 1u, stride = 0u, total = 0u;
        if (!checked_type_layout_depth(t->as.array.elem, &esz, &eal, depth + 1)) return false;
        if (!checked_align_up_u64(esz, eal, &stride)) return false;
        if (!checked_mul_u64(stride, t->as.array.len, &total)) return false;
        *out_size = total;
        *out_align = eal;
        return true;
    }
    case STY_STRUCT: {
        const CevStructDecl *sd = t->as.strct.decl;
        if (sd == NULL) {
            *out_size = 1u;
            *out_align = 1u;
            return true;
        }
        uint64_t off = 0u;
        uint64_t max_a = 1u;
        for (size_t i = 0u; i < sd->field_count; i++) {
            if (sd->fields[i].resolved_type == NULL) continue;
            uint64_t fsz = 0u, fal = 1u;
            if (!checked_type_layout_depth(sd->fields[i].resolved_type, &fsz, &fal, depth + 1)) {
                return false;
            }
            if (fal > max_a) max_a = fal;
            if (!checked_align_up_u64(off, fal, &off)) return false;
            if (!checked_add_u64(off, fsz, &off)) return false;
        }
        *out_align = max_a;
        if (sd->field_count == 0u) {
            *out_size = 1u;
            return true;
        }
        return checked_align_up_u64(off, max_a, out_size);
    }
    case STY_ENUM: {
        const CevEnumDecl *ed = t->as.enm.decl;
        if (ed == NULL) {
            *out_size = 4u;
            *out_align = 4u;
            return true;
        }
        uint64_t tsz = 4u, tal = 4u;
        if (ed->resolved_tag_type != NULL) {
            if (!checked_type_layout_depth(ed->resolved_tag_type, &tsz, &tal, depth + 1)) {
                return false;
            }
        }
        if (!ed->has_payload) {
            *out_size = tsz;
            *out_align = tal;
            return true;
        }
        uint64_t max_p = 1u;
        uint64_t max_a = tal;
        for (size_t i = 0u; i < ed->variant_count; i++) {
            if (ed->variants[i].resolved_payload == NULL) continue;
            uint64_t psz = 0u, pal = 1u;
            if (!checked_type_layout_depth(ed->variants[i].resolved_payload, &psz, &pal, depth + 1)) {
                return false;
            }
            if (psz > max_p) max_p = psz;
            if (pal > max_a) max_a = pal;
        }
        uint64_t pay_off = 0u, tot = 0u;
        if (!checked_align_up_u64(tsz, max_a, &pay_off)) return false;
        if (!checked_add_u64(pay_off, max_p, &tot)) return false;
        *out_align = max_a;
        return checked_align_up_u64(tot, max_a, out_size);
    }
    }
    *out_size = 0u;
    *out_align = 1u;
    return true;
}

static bool checked_type_layout(const SemaType *t, uint64_t *out_size, uint64_t *out_align) {
    return checked_type_layout_depth(t, out_size, out_align, 0);
}

static SemaType *resolve_type(Sema *s, const CevType *t);
static bool check_c_abi_type(Sema *s, const SemaType *t, bool allow_void, CevSpan span);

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
    case TY_CONST: {
        SemaType *inner = resolve_type(s, t->as.const_qual.inner);
        if (inner == NULL) return NULL;
        if (inner->kind == STY_VOID) {
            cev_diag_errorf(s->diags, t->span, "'const void' is not allowed");
            return NULL;
        }
        return with_const(s, inner);
    }
    case TY_PTR: {
        SemaType *inner = resolve_type(s, t->as.ptr.inner);
        if (inner == NULL) return NULL;
        SemaType *ptr = make_type(s, STY_PTR);
        if (ptr == NULL) return NULL;
        ptr->as.ptr.inner = inner;
        return ptr;
    }
    case TY_ARRAY: {
        if (t->as.array.len_expr == NULL) {
            SemaType *elem = resolve_type(s, t->as.array.elem);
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
        if (t->as.array.len_expr->kind != EXPR_INT ||
            t->as.array.len_expr->as.num_lit.is_neg) {
            cev_diag_errorf(s->diags, t->as.array.len_expr->span,
                            "array length must be a non-negative integer literal in v0");
            return NULL;
        }
        uint64_t len = 0u;
        if (!parse_u64_literal(t->as.array.len_expr->as.num_lit.text, &len) || len == 0u) {
            cev_diag_errorf(s->diags, t->as.array.len_expr->span,
                            "array length must be a positive integer");
            return NULL;
        }
        SemaType *elem = resolve_type(s, t->as.array.elem);
        if (elem == NULL) return NULL;
        if (elem->kind == STY_VOID) {
            cev_diag_errorf(s->diags, t->span, "array element cannot be 'void'");
            return NULL;
        }
        SemaType *arr = make_type(s, STY_ARRAY);
        if (arr == NULL) return NULL;
        arr->as.array.len = len;
        arr->as.array.elem = elem;
        {
            uint64_t arr_sz = 0u, arr_al = 1u;
            if (!checked_type_layout(arr, &arr_sz, &arr_al)) {
                cev_diag_errorf(s->diags, t->span,
                                "array type size overflows maximum object size");
                return NULL;
            }
        }
        return arr;
    }
    case TY_FN: {
        SemaType *ft = make_type(s, STY_FN);
        if (ft == NULL) return NULL;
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
                return NULL;
            }
            for (size_t i = 0u; i < t->as.fn_type.param_count; i++) {
                SemaType *pt = resolve_type(s, t->as.fn_type.param_types[i]);
                if (pt == NULL) return NULL;
                if (pt->kind == STY_VOID) {
                    cev_diag_errorf(s->diags, t->as.fn_type.param_types[i]->span,
                                    "function parameter type cannot be 'void'");
                    return NULL;
                }
                if (ft->as.fn.is_extern &&
                    !check_c_abi_type(s, pt, false, t->as.fn_type.param_types[i]->span)) {
                    return NULL;
                }
                ft->as.fn.param_types[i] = pt;
            }
        }
        ft->as.fn.ret_type = resolve_type(s, t->as.fn_type.ret_type);
        if (ft->as.fn.ret_type == NULL) return NULL;
        if (ft->as.fn.is_extern &&
            !check_c_abi_type(s, ft->as.fn.ret_type, true,
                              t->as.fn_type.ret_type != NULL ? t->as.fn_type.ret_type->span : t->span)) {
            return NULL;
        }
        return ft;
    }
    case TY_RESULT: {
        SemaType *ok_ty = resolve_type(s, t->as.result.ok_type);
        if (ok_ty == NULL) return NULL;
        SemaType *err_ty = resolve_type(s, t->as.result.err_type);
        if (err_ty == NULL) return NULL;
        if (ok_ty->kind == STY_ENUM && ok_ty->as.enm.decl != NULL && ok_ty->as.enm.decl->is_result) {
            cev_diag_errorf(s->diags, t->span,
                            "nested error union '(%s) ! %s' is not allowed",
                            type_str(s, ok_ty), type_str(s, err_ty));
            return NULL;
        }
        if (err_ty->kind == STY_ENUM && err_ty->as.enm.decl != NULL && err_ty->as.enm.decl->is_result) {
            cev_diag_errorf(s->diags, t->as.result.err_type->span,
                            "error type in 'T ! E' cannot be an error union '%s'",
                            type_str(s, err_ty));
            return NULL;
        }
        if (err_ty->kind != STY_ENUM || err_ty->as.enm.decl == NULL) {
            cev_diag_errorf(s->diags, t->as.result.err_type->span,
                            "error type in 'T ! E' must be an enum, got '%s'",
                            type_str(s, err_ty));
            return NULL;
        }
        CevEnumDecl *err_ed = err_ty->as.enm.decl;
        if (err_ed->variant_count == 0u) {
            cev_diag_errorf(s->diags, t->as.result.err_type->span,
                            "error enum '%.*s' in 'T ! E' must declare at least one variant",
                            (int)err_ed->name.len, err_ed->name.ptr);
            return NULL;
        }
        for (size_t k = 0u; k < err_ed->variant_count; k++) {
            if (cev_str_eq_cstr(err_ed->variants[k].name, "Ok")) {
                cev_diag_errorf(s->diags, t->as.result.err_type->span,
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
        ed->span = t->span;

        vars[0].name.ptr = "Ok";
        vars[0].name.len = 2u;
        vars[0].resolved_payload = (ok_ty->kind == STY_VOID) ? NULL : ok_ty;
        vars[0].tag_signed = 0;
        vars[0].tag_unsigned = 0u;
        vars[0].span = t->as.result.ok_type->span;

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
        return rt;
    }
    }
    return NULL;
}

/* =========================================================================
 * Lightweight allocator-backed small buffers (stack inline + heap spill)
 * ========================================================================= */

typedef struct {
    const CevAllocator *alloc;
    const void **items;
    size_t count;
    size_t cap;
    bool oom;
    const void *inline_buf[64];
} SmallPtrVec;

static void small_ptr_vec_init(SmallPtrVec *v, const CevAllocator *alloc) {
    v->alloc = alloc;
    v->items = v->inline_buf;
    v->count = 0u;
    v->cap = 64u;
    v->oom = false;
}

static void small_ptr_vec_free(SmallPtrVec *v) {
    if (v->items != NULL && v->items != v->inline_buf) {
        v->alloc->free(v->alloc->ctx, (void *)v->items);
    }
    v->items = NULL;
    v->count = 0u;
    v->cap = 0u;
}

static bool small_ptr_vec_push(SmallPtrVec *v, const void *ptr) {
    if (v->oom) return false;
    if (v->count == v->cap) {
        if (v->cap > (SIZE_MAX / 2u) / sizeof(const void *)) {
            v->oom = true;
            return false;
        }
        size_t new_cap = v->cap * 2u;
        const void **nb = (const void **)v->alloc->alloc(v->alloc->ctx, new_cap * sizeof(const void *));
        if (nb == NULL) {
            v->oom = true;
            return false;
        }
        memcpy((void *)nb, (const void *)v->items, v->count * sizeof(const void *));
        if (v->items != v->inline_buf) {
            v->alloc->free(v->alloc->ctx, (void *)v->items);
        }
        v->items = nb;
        v->cap = new_cap;
    }
    v->items[v->count++] = ptr;
    return true;
}

typedef struct {
    const CevAllocator *alloc;
    size_t *items;
    size_t count;
    size_t cap;
    bool oom;
    size_t inline_buf[64];
} SmallIdVec;

static void small_id_vec_init(SmallIdVec *v, const CevAllocator *alloc) {
    v->alloc = alloc;
    v->items = v->inline_buf;
    v->count = 0u;
    v->cap = 64u;
    v->oom = false;
}

static void small_id_vec_free(SmallIdVec *v) {
    if (v->items != NULL && v->items != v->inline_buf) {
        v->alloc->free(v->alloc->ctx, v->items);
    }
    v->items = NULL;
    v->count = 0u;
    v->cap = 0u;
}

static bool small_id_vec_push_unique(SmallIdVec *v, size_t id) {
    if (v->oom) return false;
    for (size_t i = 0u; i < v->count; i++) {
        if (v->items[i] == id) return true;
    }
    if (v->count == v->cap) {
        if (v->cap > (SIZE_MAX / 2u) / sizeof(size_t)) {
            v->oom = true;
            return false;
        }
        size_t new_cap = v->cap * 2u;
        size_t *nb = (size_t *)v->alloc->alloc(v->alloc->ctx, new_cap * sizeof(size_t));
        if (nb == NULL) {
            v->oom = true;
            return false;
        }
        memcpy(nb, v->items, v->count * sizeof(size_t));
        if (v->items != v->inline_buf) {
            v->alloc->free(v->alloc->ctx, v->items);
        }
        v->items = nb;
        v->cap = new_cap;
    }
    v->items[v->count++] = id;
    return true;
}

typedef struct {
    const CevAllocator *alloc;
    const void **slots;
    size_t count;
    size_t cap;
    bool oom;
    const void *inline_slots[128];
} PtrHashSet;

static void ptr_hash_set_init(PtrHashSet *hs, const CevAllocator *alloc) {
    hs->alloc = alloc;
    hs->slots = hs->inline_slots;
    hs->count = 0u;
    hs->cap = 128u;
    hs->oom = false;
    memset((void *)hs->inline_slots, 0, sizeof(hs->inline_slots));
}

static void ptr_hash_set_free(PtrHashSet *hs) {
    if (hs->slots != NULL && hs->slots != hs->inline_slots) {
        hs->alloc->free(hs->alloc->ctx, (void *)hs->slots);
    }
    hs->slots = NULL;
    hs->count = 0u;
    hs->cap = 0u;
}

static size_t ptr_hash_slot(const void *p, size_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)p;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return (size_t)(h & (uint64_t)mask);
}

/* Returns true if newly inserted, false if already present or OOM (check hs->oom). */
static bool ptr_hash_set_insert(PtrHashSet *hs, const void *key) {
    if (key == NULL || hs->oom) return false;
    if ((hs->count + 1u) * 2u > hs->cap) {
        if (hs->cap > (SIZE_MAX / 2u) / sizeof(const void *)) {
            hs->oom = true;
            return false;
        }
        size_t new_cap = hs->cap * 2u;
        const void **ns = (const void **)hs->alloc->alloc(hs->alloc->ctx, new_cap * sizeof(const void *));
        if (ns == NULL) {
            hs->oom = true;
            return false;
        }
        memset((void *)ns, 0, new_cap * sizeof(const void *));
        size_t nmask = new_cap - 1u;
        for (size_t i = 0u; i < hs->cap; i++) {
            const void *k = hs->slots[i];
            if (k == NULL) continue;
            size_t idx = ptr_hash_slot(k, nmask);
            while (ns[idx] != NULL) {
                idx = (idx + 1u) & nmask;
            }
            ns[idx] = k;
        }
        if (hs->slots != hs->inline_slots) {
            hs->alloc->free(hs->alloc->ctx, (void *)hs->slots);
        }
        hs->slots = ns;
        hs->cap = new_cap;
    }
    size_t mask = hs->cap - 1u;
    size_t idx = ptr_hash_slot(key, mask);
    while (hs->slots[idx] != NULL) {
        if (hs->slots[idx] == key) return false;
        idx = (idx + 1u) & mask;
    }
    hs->slots[idx] = key;
    hs->count++;
    return true;
}

static bool check_c_abi_pointee(Sema *s,
                                const SemaType *root,
                                CevSpan span) {
    if (root == NULL) return true;
    SmallPtrVec work;
    PtrHashSet visited;
    small_ptr_vec_init(&work, &s->arena->allocator);
    ptr_hash_set_init(&visited, &s->arena->allocator);

    bool ok = true;
    if (!small_ptr_vec_push(&work, root)) {
        s->diags->oom = true;
        ok = false;
    }

    while (ok && work.count > 0u) {
        const SemaType *t = (const SemaType *)work.items[--work.count];
        if (t == NULL) continue;
        switch (t->kind) {
        case STY_VOID:
        case STY_BOOL:
        case STY_INT:
        case STY_FLOAT:
            break;
        case STY_STR:
        case STY_SLICE:
            cev_diag_errorf(
                s->diags, span,
                "C ABI 'extern' pointer cannot reference Cev fat-pointer type '%s'; pass '.ptr' and '.len' explicitly",
                type_str(s, t));
            ok = false;
            break;
        case STY_PTR:
            if (!small_ptr_vec_push(&work, t->as.ptr.inner)) {
                s->diags->oom = true;
                ok = false;
            }
            break;
        case STY_ARRAY:
            if (!small_ptr_vec_push(&work, t->as.array.elem)) {
                s->diags->oom = true;
                ok = false;
            }
            break;
        case STY_FN:
            if (!t->as.fn.is_extern) {
                cev_diag_errorf(
                    s->diags, span,
                    "C ABI 'extern' pointer cannot reference internal Cev function pointer '%s'; use 'extern sync fn(...)'",
                    type_str(s, t));
                ok = false;
            }
            break;
        case STY_STRUCT: {
            const CevStructDecl *sd = t->as.strct.decl;
            if (sd == NULL) break;
            if (!ptr_hash_set_insert(&visited, sd)) {
                if (visited.oom) {
                    s->diags->oom = true;
                    ok = false;
                }
                break;
            }
            for (size_t i = 0u; i < sd->field_count; i++) {
                const SemaType *ft = sd->fields[i].resolved_type;
                if (ft != NULL && !small_ptr_vec_push(&work, ft)) {
                    s->diags->oom = true;
                    ok = false;
                    break;
                }
            }
            break;
        }
        case STY_ENUM: {
            const CevEnumDecl *ed = t->as.enm.decl;
            if (ed == NULL || !ed->has_payload) break;
            if (!ptr_hash_set_insert(&visited, ed)) {
                if (visited.oom) {
                    s->diags->oom = true;
                    ok = false;
                }
                break;
            }
            for (size_t i = 0u; i < ed->variant_count; i++) {
                const SemaType *pt = ed->variants[i].resolved_payload;
                if (pt != NULL && !small_ptr_vec_push(&work, pt)) {
                    s->diags->oom = true;
                    ok = false;
                    break;
                }
            }
            break;
        }
        default:
            break;
        }
    }

    ptr_hash_set_free(&visited);
    small_ptr_vec_free(&work);
    return ok;
}

static bool check_c_abi_type(Sema *s, const SemaType *t, bool allow_void, CevSpan span) {
    if (t == NULL) return false;
    switch (t->kind) {
    case STY_VOID:
        if (!allow_void) {
            cev_diag_errorf(s->diags, span, "C ABI 'extern' parameter cannot have type 'void'");
            return false;
        }
        return true;
    case STY_BOOL:
    case STY_INT:
    case STY_FLOAT:
        return true;
    case STY_PTR:
        return check_c_abi_pointee(s, t->as.ptr.inner, span);
    case STY_ENUM:
        if (t->as.enm.decl->has_payload) {
            cev_diag_errorf(
                s->diags, span,
                "passing aggregate '%s' by value across C ABI 'extern' boundary is not supported; pass a pointer '.* ...' instead",
                type_str(s, t));
            return false;
        }
        return true;
    case STY_STR:
    case STY_ARRAY:
    case STY_SLICE:
        cev_diag_errorf(
            s->diags, span,
            "cannot pass '%s' by value across C ABI 'extern' boundary; pass '.ptr' and '.len' explicitly",
            type_str(s, t));
        return false;
    case STY_STRUCT:
        cev_diag_errorf(
            s->diags, span,
            "passing aggregate '%s' by value across C ABI 'extern' boundary is not supported; pass a pointer '.* ...' instead",
            type_str(s, t));
        return false;
    case STY_FN:
        if (!t->as.fn.is_extern) {
            cev_diag_errorf(
                s->diags, span,
                "cannot pass internal Cev function pointer '%s' across C ABI 'extern' boundary; use 'extern sync fn(...)'",
                type_str(s, t));
            return false;
        }
        return true;
    default:
        return false;
    }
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
    if (st->kind == STMT_EXPR) {
        return coerce_block_breaks_in_expr(s, st->as.expr_stmt.expr, block_id, target);
    }
    return true;
}

static bool coerce_expr(Sema *s, CevExpr *e, SemaType *target) {
    if (e == NULL || e->sema_type == NULL || target == NULL) {
        return false;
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
        if (target->kind == STY_PTR || target->kind == STY_FN) {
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
        cev_diag_errorf(s->diags, e->span, "cannot assign 'null' to non-pointer type '%s'",
                        type_str(s, target));
        return false;
    }

    if (e->sema_type->kind == STY_UNTYPED_DOT_VARIANT) {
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
            if (e->kind == EXPR_BINARY) {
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
            e->sema_type = target;
            if (e->kind == EXPR_BINARY) {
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
            return true;
        }
        cev_diag_errorf(s->diags, e->span, "cannot assign float literal to '%s'",
                        type_str(s, target));
        return false;
    }

    if (target->kind == STY_PTR && e->sema_type->kind == STY_PTR) {
        return check_ptr_compat(s, target->as.ptr.inner, e->sema_type->as.ptr.inner, true, e->span);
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
                            "cannot infer pointer type for 'null'; add explicit type annotation");
            return false;
        }
        if (ek == STY_UNTYPED_DOT_VARIANT) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot infer enum/result type for dot-variant; add explicit type annotation");
            return false;
        }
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
                        "cannot infer pointer type for 'null'; add explicit type annotation");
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
        if (lt->kind == STY_NULL && (rt->kind == STY_PTR || rt->kind == STY_FN)) {
            if (!coerce_expr(s, lhs, rt)) return NULL;
            lt = lhs->sema_type;
        } else if (rt->kind == STY_NULL && (lt->kind == STY_PTR || lt->kind == STY_FN)) {
            if (!coerce_expr(s, rhs, lt)) return NULL;
            rt = rhs->sema_type;
        } else {
            cev_diag_errorf(s->diags, e->span,
                            "cannot compare '%s' and '%s' with '%s'",
                            type_str(s, lt), type_str(s, rt), cev_token_kind_name(op));
            return NULL;
        }
    }

    if (is_untyped_kind(lt->kind) && !is_untyped_kind(rt->kind)) {
        if (!coerce_expr(s, lhs, rt)) return NULL;
        lt = lhs->sema_type;
    } else if (is_untyped_kind(rt->kind) && !is_untyped_kind(lt->kind)) {
        if (!coerce_expr(s, rhs, lt)) return NULL;
        rt = rhs->sema_type;
    }

    if (is_cmp_op(op)) {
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
            !(is_numeric(lt) || lt->kind == STY_BOOL || lt->kind == STY_PTR || lt->kind == STY_FN ||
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
    bool cond_is_ptr = false;
    CevEnumDecl *ed = NULL;
    const SemaType *enum_ty = NULL;

    if (ct->kind == STY_ENUM) {
        is_enum_switch = true;
        ed = ct->as.enm.decl;
        enum_ty = ct;
    } else if (ct->kind == STY_PTR && ct->as.ptr.inner->kind == STY_ENUM) {
        is_enum_switch = true;
        cond_is_ptr = true;
        enum_ty = ct->as.ptr.inner;
        ed = enum_ty->as.enm.decl;
    } else if (ct->kind != STY_INT) {
        cev_diag_errorf(s->diags, cond->span,
                        "switch target must be an enum, pointer to enum, or integer type, got '%s'",
                        type_str(s, ct));
        return NULL;
    }
    e->as.switch_expr.cond_is_ptr = cond_is_ptr;

    bool *covered = NULL;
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
        } else if (!arm->is_else && is_enum_switch && arm->pat_count == 1u) {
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

    if (is_enum_switch) {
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
        return true;
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
        return false;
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
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            if (!is_const_global_init(e->as.struct_lit.fields[i].value)) return false;
        }
        return true;
    default:
        return false;
    }
}

static bool is_atomic_scalar_type(const SemaType *t, bool allow_ptr_and_bool) {
    if (t == NULL) return false;
    if (t->kind == STY_INT) return true;
    if (allow_ptr_and_bool && (t->kind == STY_BOOL || t->kind == STY_PTR)) return true;
    return false;
}

#define CEV_TAINT_LOCAL 1u
#define CEV_TAINT_PARAM 2u

static bool type_may_contain_ptr_depth(const SemaType *t, int depth) {
    if (t == NULL) return false;
    if (depth > 16) return true;
    switch (t->kind) {
    case STY_PTR:
    case STY_SLICE:
    case STY_STR:
        return true;
    case STY_ARRAY:
        return type_may_contain_ptr_depth(t->as.array.elem, depth + 1);
    case STY_STRUCT:
        if (t->as.strct.decl == NULL) return false;
        for (size_t i = 0u; i < t->as.strct.decl->field_count; i++) {
            if (type_may_contain_ptr_depth(t->as.strct.decl->fields[i].resolved_type, depth + 1)) {
                return true;
            }
        }
        return false;
    case STY_ENUM:
        if (t->as.enm.decl == NULL) return false;
        for (size_t i = 0u; i < t->as.enm.decl->variant_count; i++) {
            if (t->as.enm.decl->variants[i].resolved_payload != NULL &&
                type_may_contain_ptr_depth(t->as.enm.decl->variants[i].resolved_payload, depth + 1)) {
                return true;
            }
        }
        return false;
    default:
        return false;
    }
}

static bool type_may_contain_ptr(const SemaType *t) {
    return type_may_contain_ptr_depth(t, 0);
}

typedef struct LocalAliasList {
    size_t *ids;
    size_t count;
    size_t cap;
} LocalAliasList;

static bool mark_local_ptr_taint_changed(Sema *s, size_t local_id, uint8_t bits) {
    if (bits == 0u) return false;
    if (local_id >= s->local_ptr_taint_cap) {
        size_t new_cap = s->local_ptr_taint_cap == 0u ? 32u : s->local_ptr_taint_cap * 2u;
        while (new_cap <= local_id) new_cap *= 2u;
        uint8_t *nb = cev_arena_alloc(s->arena, new_cap * sizeof(uint8_t), sizeof(uint8_t));
        if (nb == NULL) {
            s->diags->oom = true;
            return false;
        }
        memset(nb, 0, new_cap * sizeof(uint8_t));
        if (s->local_ptr_taint != NULL && s->local_ptr_taint_cap > 0u) {
            memcpy(nb, s->local_ptr_taint, s->local_ptr_taint_cap * sizeof(uint8_t));
        }
        s->local_ptr_taint = nb;
        s->local_ptr_taint_cap = new_cap;
    }
    uint8_t prev = s->local_ptr_taint[local_id];
    uint8_t next = (uint8_t)(prev | bits);
    s->local_ptr_taint[local_id] = next;
    return next != prev;
}

static void mark_local_ptr_taint(Sema *s, size_t local_id, uint8_t bits) {
    (void)mark_local_ptr_taint_changed(s, local_id, bits);
}

static bool add_local_alias_changed(Sema *s, size_t ptr_local_id, size_t target_local_id) {
    if (ptr_local_id >= s->local_aliases_cap) {
        size_t new_cap = s->local_aliases_cap == 0u ? 32u : s->local_aliases_cap * 2u;
        while (new_cap <= ptr_local_id) new_cap *= 2u;
        LocalAliasList *na = cev_arena_alloc(s->arena, new_cap * sizeof(LocalAliasList), sizeof(void *));
        if (na == NULL) {
            s->diags->oom = true;
            return false;
        }
        memset(na, 0, new_cap * sizeof(LocalAliasList));
        if (s->local_aliases != NULL && s->local_aliases_cap > 0u) {
            memcpy(na, s->local_aliases, s->local_aliases_cap * sizeof(LocalAliasList));
        }
        s->local_aliases = na;
        s->local_aliases_cap = new_cap;
    }
    LocalAliasList *al = &s->local_aliases[ptr_local_id];
    for (size_t i = 0u; i < al->count; i++) {
        if (al->ids[i] == target_local_id) return false;
    }
    if (al->count == al->cap) {
        size_t nc = al->cap == 0u ? 4u : al->cap * 2u;
        size_t *ni = cev_arena_alloc(s->arena, nc * sizeof(size_t), sizeof(size_t));
        if (ni == NULL) {
            s->diags->oom = true;
            return false;
        }
        if (al->count > 0u) {
            memcpy(ni, al->ids, al->count * sizeof(size_t));
        }
        al->ids = ni;
        al->cap = nc;
    }
    al->ids[al->count++] = target_local_id;
    return true;
}

static uint8_t get_local_ptr_taint(const Sema *s, size_t local_id) {
    if (local_id >= s->local_ptr_taint_cap || s->local_ptr_taint == NULL) return 0u;
    return s->local_ptr_taint[local_id];
}

typedef struct {
    bool is_stmt;
    const void *node;
} BlockWalkItem;

typedef struct {
    const CevAllocator *alloc;
    BlockWalkItem *items;
    size_t count;
    size_t cap;
    bool oom;
    BlockWalkItem inline_buf[64];
} BlockWalkStack;

static void block_walk_stack_init(BlockWalkStack *st, const CevAllocator *alloc) {
    st->alloc = alloc;
    st->items = st->inline_buf;
    st->count = 0u;
    st->cap = 64u;
    st->oom = false;
}

static void block_walk_stack_free(BlockWalkStack *st) {
    if (st->items != NULL && st->items != st->inline_buf) {
        st->alloc->free(st->alloc->ctx, st->items);
    }
    st->items = NULL;
    st->count = 0u;
    st->cap = 0u;
}

static bool block_walk_push(BlockWalkStack *st, bool is_stmt, const void *node) {
    if (node == NULL) return true;
    if (st->oom) return false;
    if (st->count == st->cap) {
        if (st->cap > (SIZE_MAX / 2u) / sizeof(BlockWalkItem)) {
            st->oom = true;
            return false;
        }
        size_t new_cap = st->cap * 2u;
        BlockWalkItem *nb = (BlockWalkItem *)st->alloc->alloc(st->alloc->ctx, new_cap * sizeof(BlockWalkItem));
        if (nb == NULL) {
            st->oom = true;
            return false;
        }
        memcpy(nb, st->items, st->count * sizeof(BlockWalkItem));
        if (st->items != st->inline_buf) {
            st->alloc->free(st->alloc->ctx, st->items);
        }
        st->items = nb;
        st->cap = new_cap;
    }
    st->items[st->count].is_stmt = is_stmt;
    st->items[st->count].node = node;
    st->count++;
    return true;
}

/* Iteratively collect every 'break :blk <val>' expression targeting block_expr across all nested stmts/exprs. */
static bool collect_block_break_values(Sema *s, const CevExpr *block_expr, SmallPtrVec *out_vals) {
    if (block_expr == NULL || block_expr->kind != EXPR_BLOCK) return true;
    size_t target_id = block_expr->as.block.codegen_id;
    BlockWalkStack work;
    block_walk_stack_init(&work, &s->arena->allocator);
    bool ok = true;

    for (size_t i = 0u; ok && i < block_expr->as.block.stmt_count; i++) {
        if (!block_walk_push(&work, true, block_expr->as.block.stmts[i])) {
            ok = false;
        }
    }

    while (ok && work.count > 0u) {
        BlockWalkItem it = work.items[--work.count];
        if (it.is_stmt) {
            const CevStmt *st = (const CevStmt *)it.node;
            switch (st->kind) {
            case STMT_BREAK:
                if (st->as.brk.target_id == target_id && st->as.brk.value != NULL) {
                    if (!small_ptr_vec_push(out_vals, st->as.brk.value)) {
                        ok = false;
                        break;
                    }
                }
                ok = block_walk_push(&work, false, st->as.brk.value);
                break;
            case STMT_VAR:
                ok = block_walk_push(&work, false, st->as.var_decl.init);
                break;
            case STMT_DESTRUCT_VAR:
                ok = block_walk_push(&work, false, st->as.destruct_var.init);
                break;
            case STMT_ASSIGN:
                ok = block_walk_push(&work, false, st->as.assign.lhs) &&
                     block_walk_push(&work, false, st->as.assign.rhs);
                break;
            case STMT_WHILE:
                ok = block_walk_push(&work, false, st->as.while_stmt.cond) &&
                     block_walk_push(&work, false, st->as.while_stmt.body);
                break;
            case STMT_DEFER:
                ok = block_walk_push(&work, true, st->as.defer_stmt.stmt);
                break;
            case STMT_RETURN:
                ok = block_walk_push(&work, false, st->as.ret.value);
                break;
            case STMT_SPAWN:
                ok = block_walk_push(&work, false, st->as.spawn_stmt.call);
                break;
            case STMT_EXPR:
                ok = block_walk_push(&work, false, st->as.expr_stmt.expr);
                break;
            case STMT_CONTINUE:
                break;
            }
        } else {
            const CevExpr *se = (const CevExpr *)it.node;
            switch (se->kind) {
            case EXPR_BLOCK:
                for (size_t i = 0u; ok && i < se->as.block.stmt_count; i++) {
                    ok = block_walk_push(&work, true, se->as.block.stmts[i]);
                }
                break;
            case EXPR_IF:
                ok = block_walk_push(&work, false, se->as.if_expr.cond) &&
                     block_walk_push(&work, false, se->as.if_expr.then_branch) &&
                     block_walk_push(&work, false, se->as.if_expr.else_branch);
                break;
            case EXPR_SWITCH:
                ok = block_walk_push(&work, false, se->as.switch_expr.cond);
                for (size_t i = 0u; ok && i < se->as.switch_expr.arm_count; i++) {
                    ok = block_walk_push(&work, false, se->as.switch_expr.arms[i].body);
                }
                break;
            case EXPR_BINARY:
                ok = block_walk_push(&work, false, se->as.binary.lhs) &&
                     block_walk_push(&work, false, se->as.binary.rhs);
                break;
            case EXPR_CALL:
                ok = block_walk_push(&work, false, se->as.call.callee);
                for (size_t i = 0u; ok && i < se->as.call.arg_count; i++) {
                    ok = block_walk_push(&work, false, se->as.call.args[i]);
                }
                break;
            case EXPR_BUILTIN_CALL:
                for (size_t i = 0u; ok && i < se->as.builtin.arg_count; i++) {
                    ok = block_walk_push(&work, false, se->as.builtin.args[i]);
                }
                break;
            case EXPR_AWAIT_SINGLE:
                ok = block_walk_push(&work, false, se->as.await_single.expr);
                break;
            case EXPR_AWAIT_ALL:
            case EXPR_AWAIT_ANY:
                for (size_t i = 0u; ok && i < se->as.await_group.call_count; i++) {
                    ok = block_walk_push(&work, false, se->as.await_group.calls[i]);
                }
                break;
            case EXPR_POSTFIX_DEREF:
            case EXPR_POSTFIX_ADDR:
            case EXPR_POSTFIX_UNWRAP:
            case EXPR_RESULT_LIFT:
            case EXPR_POSTFIX_SIZE:
            case EXPR_POSTFIX_TAG:
                ok = block_walk_push(&work, false, se->as.unary.target);
                break;
            case EXPR_POSTFIX_CAST:
                ok = block_walk_push(&work, false, se->as.cast.target);
                break;
            case EXPR_POSTFIX_FIELD:
                ok = block_walk_push(&work, false, se->as.field.target);
                break;
            case EXPR_POSTFIX_INDEX:
                ok = block_walk_push(&work, false, se->as.index.target) &&
                     block_walk_push(&work, false, se->as.index.index);
                break;
            case EXPR_POSTFIX_SLICE:
                ok = block_walk_push(&work, false, se->as.slice.target) &&
                     block_walk_push(&work, false, se->as.slice.lo) &&
                     block_walk_push(&work, false, se->as.slice.hi);
                break;
            case EXPR_STRUCT_LIT:
                for (size_t i = 0u; ok && i < se->as.struct_lit.field_count; i++) {
                    ok = block_walk_push(&work, false, se->as.struct_lit.fields[i].value);
                }
                break;
            case EXPR_ARRAY_LIT:
                for (size_t i = 0u; ok && i < se->as.array_lit.elem_count; i++) {
                    ok = block_walk_push(&work, false, se->as.array_lit.elems[i]);
                }
                break;
            case EXPR_DOT_VARIANT:
                if (se->as.dot_variant.has_arg) {
                    ok = block_walk_push(&work, false, se->as.dot_variant.arg);
                }
                break;
            default:
                break;
            }
        }
    }

    if (!ok || work.oom || out_vals->oom) {
        s->diags->oom = true;
        ok = false;
    }
    block_walk_stack_free(&work);
    return ok;
}

static uint8_t expr_ptr_taint(Sema *s, const CevExpr *e);

static uint8_t expr_place_taint(Sema *s, const CevExpr *e) {
    if (e == NULL) return 0u;
    switch (e->kind) {
    case EXPR_IDENT:
        return e->as.ident.is_local ? (uint8_t)CEV_TAINT_LOCAL : 0u;
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
        return expr_place_taint(s, e->as.unary.target);
    case EXPR_POSTFIX_FIELD:
        if (e->as.field.is_pkg_global || e->as.field.is_pkg_fn || e->as.field.is_enum_val) {
            return 0u;
        }
        return expr_place_taint(s, e->as.field.target);
    case EXPR_POSTFIX_INDEX:
        if (e->as.index.target != NULL && e->as.index.target->sema_type != NULL) {
            if (e->as.index.target->sema_type->kind == STY_ARRAY) {
                return expr_place_taint(s, e->as.index.target);
            }
            if (e->as.index.target->sema_type->kind == STY_PTR ||
                e->as.index.target->sema_type->kind == STY_SLICE) {
                return expr_ptr_taint(s, e->as.index.target);
            }
        }
        return 0u;
    case EXPR_POSTFIX_DEREF:
        return expr_ptr_taint(s, e->as.unary.target);
    default:
        return 0u;
    }
}

static uint8_t expr_ptr_taint(Sema *s, const CevExpr *e) {
    if (e == NULL) return 0u;
    switch (e->kind) {
    case EXPR_IDENT:
        return e->as.ident.is_local ? get_local_ptr_taint(s, e->as.ident.local_id) : 0u;
    case EXPR_POSTFIX_ADDR:
        return expr_place_taint(s, e->as.unary.target);
    case EXPR_POSTFIX_FIELD:
        if (e->as.field.is_pkg_global || e->as.field.is_pkg_fn || e->as.field.is_enum_val) {
            return 0u;
        }
        if (e->as.field.target != NULL && e->as.field.target->sema_type != NULL &&
            e->as.field.target->sema_type->kind == STY_ARRAY &&
            cev_str_eq_cstr(e->as.field.field, "ptr")) {
            return expr_place_taint(s, e->as.field.target);
        }
        return expr_ptr_taint(s, e->as.field.target);
    case EXPR_POSTFIX_INDEX:
        if (e->as.index.target != NULL && e->as.index.target->sema_type != NULL &&
            (e->as.index.target->sema_type->kind == STY_ARRAY ||
             e->as.index.target->sema_type->kind == STY_SLICE ||
             e->as.index.target->sema_type->kind == STY_PTR)) {
            return expr_ptr_taint(s, e->as.index.target);
        }
        return 0u;
    case EXPR_POSTFIX_SLICE:
        if (e->as.slice.target != NULL && e->as.slice.target->sema_type != NULL) {
            if (e->as.slice.target->sema_type->kind == STY_ARRAY) {
                return expr_place_taint(s, e->as.slice.target);
            }
            return expr_ptr_taint(s, e->as.slice.target);
        }
        return 0u;
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
        return expr_ptr_taint(s, e->as.unary.target);
    case EXPR_DOT_VARIANT:
        return e->as.dot_variant.has_arg ? expr_ptr_taint(s, e->as.dot_variant.arg) : 0u;
    case EXPR_POSTFIX_CAST:
        return expr_ptr_taint(s, e->as.cast.target);
    case EXPR_STRUCT_LIT: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            t |= expr_ptr_taint(s, e->as.struct_lit.fields[i].value);
        }
        return t;
    }
    case EXPR_ARRAY_LIT: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            t |= expr_ptr_taint(s, e->as.array_lit.elems[i]);
        }
        return t;
    }
    case EXPR_CALL: {
        uint8_t t = 0u;
        if (e->as.call.is_enum_init || type_may_contain_ptr(e->sema_type)) {
            for (size_t i = 0u; i < e->as.call.arg_count; i++) {
                t |= expr_ptr_taint(s, e->as.call.args[i]);
            }
        }
        return t;
    }
    case EXPR_AWAIT_SINGLE:
        return expr_ptr_taint(s, e->as.await_single.expr);
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            t |= expr_ptr_taint(s, e->as.await_group.calls[i]);
        }
        return t;
    }
    case EXPR_BUILTIN_CALL: {
        uint8_t t = 0u;
        if (cev_str_eq_cstr(e->as.builtin.name, "@offload") ||
            type_may_contain_ptr(e->sema_type)) {
            for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
                t |= expr_ptr_taint(s, e->as.builtin.args[i]);
            }
        }
        return t;
    }
    case EXPR_IF:
        return expr_ptr_taint(s, e->as.if_expr.then_branch) |
               expr_ptr_taint(s, e->as.if_expr.else_branch);
    case EXPR_SWITCH: {
        uint8_t t = 0u;
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            t |= expr_ptr_taint(s, e->as.switch_expr.arms[i].body);
        }
        return t;
    }
    case EXPR_BLOCK: {
        uint8_t t = 0u;
        if (e->as.block.stmt_count > 0u) {
            const CevStmt *last = e->as.block.stmts[e->as.block.stmt_count - 1u];
            if (last != NULL && last->kind == STMT_EXPR) {
                t |= expr_ptr_taint(s, last->as.expr_stmt.expr);
            }
        }
        SmallPtrVec bvals;
        small_ptr_vec_init(&bvals, &s->arena->allocator);
        if (!collect_block_break_values(s, e, &bvals)) {
            small_ptr_vec_free(&bvals);
            return (uint8_t)(CEV_TAINT_LOCAL | CEV_TAINT_PARAM);
        }
        for (size_t i = 0u; i < bvals.count; i++) {
            t |= expr_ptr_taint(s, (const CevExpr *)bvals.items[i]);
        }
        small_ptr_vec_free(&bvals);
        return t;
    }
    default:
        return 0u;
    }
}

static bool find_root_local_id(const CevExpr *e, size_t *out_id) {
    while (e != NULL) {
        if (e->kind == EXPR_IDENT) {
            if (e->as.ident.is_local) {
                *out_id = e->as.ident.local_id;
                return true;
            }
            return false;
        } else if (e->kind == EXPR_POSTFIX_FIELD) {
            e = e->as.field.target;
        } else if (e->kind == EXPR_POSTFIX_INDEX) {
            if (e->as.index.target != NULL && e->as.index.target->sema_type != NULL &&
                e->as.index.target->sema_type->kind == STY_ARRAY) {
                e = e->as.index.target;
            } else {
                return false;
            }
        } else if (e->kind == EXPR_POSTFIX_UNWRAP || e->kind == EXPR_RESULT_LIFT) {
            e = e->as.unary.target;
        } else {
            return false;
        }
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
            e->as.ident.is_local = true;
            e->as.ident.local_id = v->local_id;
            e->sema_type = v->type;
            e->is_lvalue = true;
            e->is_mutable = !v->is_const && !v->type->is_const;
            return e->sema_type;
        }
        CevGlobalDecl *gd = lookup_global(s, e->as.ident.name);
        if (gd != NULL && gd->resolved_type != NULL) {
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
            if (s->runtime_mode != CEV_RT_NONE && fn->pkg_id == 0u &&
                (cev_str_eq_cstr(fn->name, "main") || cev_str_eq_cstr(fn->name, "on_exit"))) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot reference %s '%.*s' as a value",
                                cev_str_eq_cstr(fn->name, "main") ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
                return NULL;
            }
            e->as.ident.is_local = false;
            /* Function identifier used as a value: async functions must lower as Track 2 frames. */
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
    case EXPR_STRUCT_LIT: {
        CevType tmp_named;
        tmp_named.kind = TY_NAMED;
        tmp_named.span = e->span;
        tmp_named.as.named.pkg_alias = e->as.struct_lit.pkg_alias;
        tmp_named.as.named.name = e->as.struct_lit.type_name;
        SemaType *ty = resolve_type(s, &tmp_named);
        if (ty == NULL) return NULL;
        if (ty->kind != STY_STRUCT) {
            cev_diag_errorf(s->diags, e->span, "'%.*s' is not a struct type",
                            (int)e->as.struct_lit.type_name.len,
                            e->as.struct_lit.type_name.ptr);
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
    case EXPR_POSTFIX_DEREF: {
        SemaType *tt = check_expr(s, e->as.unary.target);
        if (tt == NULL) return NULL;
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
        return e->sema_type;
    case EXPR_POSTFIX_UNWRAP: {
        CevExpr *target = e->as.unary.target;
        if (target->kind == EXPR_POSTFIX_UNWRAP) {
            cev_diag_errorf(s->diags, e->span,
                            "chained '!!' unwrap is not allowed; error unions cannot be nested");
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
        if (tt->kind != STY_ENUM || tt->as.enm.decl == NULL || !tt->as.enm.decl->is_result) {
            cev_diag_errorf(s->diags, e->span,
                            "'!' requires an error union 'T ! E', got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        if (s->cur_ret_type == NULL || s->cur_ret_type->kind != STY_ENUM ||
            s->cur_ret_type->as.enm.decl == NULL || !s->cur_ret_type->as.enm.decl->is_result) {
            cev_diag_errorf(s->diags, e->span,
                            "'!' can only be used inside a function returning 'T ! E'");
            return NULL;
        }
        SemaType *expr_err = tt->as.enm.decl->result_err_type;
        SemaType *fn_err = s->cur_ret_type->as.enm.decl->result_err_type;
        if (!same_base_type(expr_err, fn_err, false)) {
            cev_diag_errorf(s->diags, e->span,
                            "error type mismatch in '!': expression has error '%s', enclosing function returns error '%s'",
                            type_str(s, expr_err), type_str(s, fn_err));
            return NULL;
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
                        (cev_str_eq_cstr(fn->name, "main") || cev_str_eq_cstr(fn->name, "on_exit"))) {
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
            if (src_ty->kind == STY_NULL && (dst_ty->kind == STY_PTR || dst_ty->kind == STY_FN)) {
                if (!coerce_expr(s, e->as.cast.target, dst_ty)) return NULL;
                e->as.cast.resolved_type = dst_ty;
                e->sema_type = dst_ty;
                return e->sema_type;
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
        else if (src_ty->kind == STY_ENUM && !src_ty->as.enm.decl->has_payload &&
                 dst_ty->kind == STY_INT) ok = true;
        else if (src_ty->kind == STY_INT && dst_ty->kind == STY_ENUM &&
                 !dst_ty->as.enm.decl->has_payload) ok = true;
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
    case EXPR_POSTFIX_SIZE: {
        SemaType *tt = check_expr(s, e->as.unary.target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, e->as.unary.target)) return NULL;
        if (tt->kind == STY_VOID) {
            cev_diag_errorf(s->diags, e->span, "cannot take .@size of 'void'");
            return NULL;
        }
        e->sema_type = s->ty_usize;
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
                        (cev_str_eq_cstr(direct->name, "main") || cev_str_eq_cstr(direct->name, "on_exit"))) {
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
                if (s->runtime_mode != CEV_RT_NONE && direct->pkg_id == 0u &&
                    (cev_str_eq_cstr(direct->name, "main") ||
                     cev_str_eq_cstr(direct->name, "on_exit"))) {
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
        if (ct->kind != STY_FN) {
            cev_diag_errorf(s->diags, e->as.call.callee->span, "called object is not a function");
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_sync && !ct->as.fn.is_sync && e != s->allow_sync_spawn_call) {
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
                      at->kind == STY_STR || at->kind == STY_PTR)) {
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
            carg->as.call.is_offloaded = true;
            e->sema_type = rt;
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
        if (is_untyped_kind(tt->kind) && !is_untyped_kind(et->kind)) {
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
        if (ct == NULL || ct->kind != STY_FN || ct->as.fn.is_sync) {
            cev_diag_errorf(s->diags, inner->span, "'await' requires an async function or 'extern await fn' call");
            return NULL;
        }
        e->sema_type = rt;
        return rt;
    }
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY: {
        bool is_any = (e->kind == EXPR_AWAIT_ANY);
        const char *kw = is_any ? "await.any" : "await.all";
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
            if (ct == NULL || ct->kind != STY_FN || ct->as.fn.is_sync) {
                cev_diag_errorf(s->diags, c->span,
                                "'%s' requires async or 'extern await fn' calls (cannot pass sync function)", kw);
                return NULL;
            }
            /* Escape checks for await.any run in post-pass monotone fixpoint. */
            if (i == 0u) {
                first_t = rt;
            } else if (!same_base_type(first_t, rt, false)) {
                if (is_any) {
                    cev_diag_errorf(s->diags, c->span,
                                    "'await.any' branches must have the same return type (expected '%s', got '%s')",
                                    type_str(s, first_t), type_str(s, rt));
                } else {
                    cev_diag_errorf(s->diags, e->span,
                                    "heterogeneous 'await.all' requires destructuring binding: const (a, b) = await.all(...)");
                }
                return NULL;
            }
        }
        if (is_any) {
            e->sema_type = first_t;
            return first_t;
        }
        if (first_t->kind == STY_VOID) {
            e->sema_type = s->ty_void;
            return s->ty_void;
        }
        SemaType *arr = make_type(s, STY_ARRAY);
        if (arr == NULL) return NULL;
        arr->as.array.len = (uint64_t)e->as.await_group.call_count;
        arr->as.array.elem = first_t;
        e->sema_type = arr;
        return arr;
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

static bool check_stmt(Sema *s, CevStmt *st) {
    if (st == NULL) return false;
    switch (st->kind) {
    case STMT_DESTRUCT_VAR: {
        CevExpr *init = st->as.destruct_var.init;
        if (init == NULL || init->kind != EXPR_AWAIT_ALL) {
            cev_diag_errorf(s->diags, st->span,
                            "destructuring declaration requires 'await.all(...)' initializer");
            return false;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_sync) {
            cev_diag_errorf(s->diags, init->span,
                            "cannot use 'await.all' inside 'sync' function '%.*s'",
                            (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return false;
        }
        if (s->cur_fn != NULL && s->cur_fn->requires_offload) {
            cev_diag_errorf(s->diags, init->span,
                            "cannot use 'await.all' inside '@mode_require(offload)' function '%.*s' (would break dedicated thread affinity)",
                            (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return false;
        }
        if (init->as.await_group.call_count > 65535u) {
            cev_diag_errorf(s->diags, init->span,
                            "too many branches in 'await.all' (%zu; max 65535)",
                            init->as.await_group.call_count);
            return false;
        }
        if (st->as.destruct_var.binding_count != init->as.await_group.call_count) {
            cev_diag_errorf(s->diags, st->span,
                            "destructuring binding count (%zu) does not match 'await.all' argument count (%zu)",
                            st->as.destruct_var.binding_count, init->as.await_group.call_count);
            return false;
        }
        for (size_t i = 0u; i < init->as.await_group.call_count; i++) {
            CevExpr *c = init->as.await_group.calls[i];
            if (c == NULL || c->kind != EXPR_CALL) {
                cev_diag_errorf(s->diags, c != NULL ? c->span : init->span,
                                "'await.all' arguments must be async function calls");
                return false;
            }
            SemaType *rt = check_expr(s, c);
            if (rt == NULL) return false;
            SemaType *ct = c->as.call.callee->sema_type;
            if (ct == NULL || ct->kind != STY_FN || ct->as.fn.is_sync) {
                cev_diag_errorf(s->diags, c->span,
                                "'await.all' requires async or 'extern await fn' calls (cannot pass sync function)");
                return false;
            }
            if (rt->kind == STY_VOID) {
                cev_diag_errorf(s->diags, c->span,
                                "cannot destructure 'void' result in 'await.all'");
                return false;
            }
            CevDestructBinding *b = &st->as.destruct_var.bindings[i];
            SemaType *ann = rt;
            if (b->type != NULL) {
                ann = resolve_type(s, b->type);
                if (ann == NULL) return false;
                if (!same_base_type(ann, rt, false)) {
                    cev_diag_errorf(s->diags, b->span,
                                    "type mismatch in destructuring binding '%.*s': expected '%s', got '%s'",
                                    (int)b->name.len, b->name.ptr, type_str(s, ann), type_str(s, rt));
                    return false;
                }
            }
            b->resolved_type = ann;
            if (!declare_var(s, b->name, ann, st->as.destruct_var.is_const, b->span, &b->local_id)) {
                return false;
            }
            s->scope->vars[s->scope->count - 1u].check_unused = true;
            if (false) {
                return false;
            }
        }
        init->sema_type = s->ty_void;
        return true;
    }
    case STMT_VAR: {
        SemaType *ann = NULL;
        if (st->as.var_decl.type != NULL) {
            ann = resolve_type(s, st->as.var_decl.type);
            if (ann == NULL) return false;
            if (ann->kind == STY_VOID) {
                cev_diag_errorf(s->diags, st->span, "variable cannot have type 'void'");
                return false;
            }
        }
        CevExpr *init = st->as.var_decl.init;
        if (init != NULL) {
            if (check_expr(s, init) == NULL) return false;
            if (ann != NULL) {
                if (!coerce_expr(s, init, ann)) return false;
            } else {
                if (!finalize_default_type(s, init)) return false;
                ann = init->sema_type;
                if (ann->kind == STY_VOID) {
                    cev_diag_errorf(s->diags, init->span,
                                    "cannot initialize variable with 'void' expression");
                    return false;
                }
            }
        }
        st->as.var_decl.resolved_type = ann;
        if (!declare_var(s, st->as.var_decl.name, ann, st->as.var_decl.is_const,
                         st->span, &st->as.var_decl.local_id)) {
            return false;
        }
        s->scope->vars[s->scope->count - 1u].check_unused = true;
        if (init != NULL) {
            uint8_t taint = expr_ptr_taint(s, init);
            if (taint != 0u) {
                mark_local_ptr_taint(s, st->as.var_decl.local_id, taint);
            }
        }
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
        if (op == TOK_ASSIGN) {
            uint8_t taint = expr_ptr_taint(s, rhs);
            if (taint != 0u) {
                size_t root_id = 0u;
                if (find_root_local_id(lhs, &root_id)) {
                    mark_local_ptr_taint(s, root_id, taint);
                }
            }
        }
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
        if (s->cur_ret_type->kind == STY_VOID) {
            if (val != NULL) {
                cev_diag_errorf(s->diags, val->span, "void function cannot return a value");
                return false;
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
        if (st->as.defer_stmt.stmt != NULL && st->as.defer_stmt.stmt->kind == STMT_RETURN) {
            cev_diag_errorf(s->diags, st->as.defer_stmt.stmt->span,
                            "'return' is not allowed inside 'defer'");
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
        if (ct == NULL || ct->kind != STY_FN) {
            cev_diag_errorf(s->diags, call->span,
                            "'spawn' target must be an async or 'extern await fn' call");
            return false;
        }
        if (ct->as.fn.is_sync) {
            cev_diag_errorf(s->diags, call->span,
                            "cannot 'spawn' a 'sync' function; 'spawn' requires an async or 'extern await fn' function");
            return false;
        }
        if (spawn_res_ty->kind == STY_ENUM &&
            spawn_res_ty->as.enm.decl != NULL &&
            spawn_res_ty->as.enm.decl->is_result) {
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
                if (is_untyped_kind(target->value_type->kind) && !is_untyped_kind(vt->kind)) {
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
        if (ex->sema_type != NULL &&
            ((ex->sema_type->kind == STY_ENUM &&
              ex->sema_type->as.enm.decl != NULL &&
              ex->sema_type->as.enm.decl->is_result) ||
             (ex->sema_type->kind == STY_ARRAY &&
              ex->sema_type->as.array.elem != NULL &&
              ex->sema_type->as.array.elem->kind == STY_ENUM &&
              ex->sema_type->as.array.elem->as.enm.decl != NULL &&
              ex->sema_type->as.array.elem->as.enm.decl->is_result))) {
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

static bool contains_type_by_value(const SemaType *t,
                                   SemaTypeKind target_kind,
                                   const void *target_decl,
                                   const void **stack,
                                   size_t depth) {
    if (t == NULL) return false;
    if (t->kind == STY_ARRAY) {
        return contains_type_by_value(t->as.array.elem, target_kind, target_decl, stack, depth);
    }
    if (t->kind == STY_STRUCT) {
        const CevStructDecl *sd = t->as.strct.decl;
        if (target_kind == STY_STRUCT && sd == target_decl) return true;
        for (size_t i = 0u; i < depth; i++) {
            if (stack[i] == sd) return false;
        }
        if (depth >= 64u) return false;
        stack[depth] = sd;
        for (size_t i = 0u; i < sd->field_count; i++) {
            if (contains_type_by_value(sd->fields[i].resolved_type, target_kind, target_decl,
                                       stack, depth + 1u)) {
                return true;
            }
        }
        return false;
    }
    if (t->kind == STY_ENUM) {
        const CevEnumDecl *ed = t->as.enm.decl;
        if (target_kind == STY_ENUM && ed == target_decl) return true;
        for (size_t i = 0u; i < depth; i++) {
            if (stack[i] == ed) return false;
        }
        if (depth >= 64u) return false;
        stack[depth] = ed;
        for (size_t i = 0u; i < ed->variant_count; i++) {
            if (ed->variants[i].resolved_payload != NULL &&
                contains_type_by_value(ed->variants[i].resolved_payload, target_kind, target_decl,
                                       stack, depth + 1u)) {
                return true;
            }
        }
        return false;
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

enum { CEV_COLOR_COST_LIMIT = 256 };

typedef struct {
    size_t callee_idx;
    CevSpan call_span;
} NonOffloadEdge;

typedef struct {
    size_t own_ops;
    bool has_loop;
    bool has_async_op;
    size_t *callees;
    size_t callee_count;
    size_t callee_cap;
    NonOffloadEdge *non_offload_edges;
    size_t non_offload_count;
    size_t non_offload_cap;
    NonOffloadEdge *async_roots;
    size_t async_root_count;
    size_t async_root_cap;
} FnColorInfo;

static void color_add_async_root(FnColorInfo *info,
                                 size_t idx,
                                 CevSpan span,
                                 CevArena *arena,
                                 CevDiagList *diags) {
    if (info->async_root_count == info->async_root_cap) {
        size_t new_cap = info->async_root_cap == 0u ? 4u : info->async_root_cap * 2u;
        NonOffloadEdge *next = cev_arena_alloc(
            arena, new_cap * sizeof(NonOffloadEdge), sizeof(void *));
        if (next == NULL) {
            diags->oom = true;
            return;
        }
        if (info->async_root_count > 0u) {
            memcpy(next, info->async_roots,
                   info->async_root_count * sizeof(NonOffloadEdge));
        }
        info->async_roots = next;
        info->async_root_cap = new_cap;
    }
    info->async_roots[info->async_root_count].callee_idx = idx;
    info->async_roots[info->async_root_count].call_span = span;
    info->async_root_count++;
}

static void color_add_non_offload_edge(FnColorInfo *info,
                                       size_t idx,
                                       CevSpan span,
                                       CevArena *arena,
                                       CevDiagList *diags) {
    if (info->non_offload_count == info->non_offload_cap) {
        size_t new_cap = info->non_offload_cap == 0u ? 8u : info->non_offload_cap * 2u;
        NonOffloadEdge *next = cev_arena_alloc(
            arena, new_cap * sizeof(NonOffloadEdge), sizeof(void *));
        if (next == NULL) {
            diags->oom = true;
            return;
        }
        if (info->non_offload_count > 0u) {
            memcpy(next, info->non_offload_edges,
                   info->non_offload_count * sizeof(NonOffloadEdge));
        }
        info->non_offload_edges = next;
        info->non_offload_cap = new_cap;
    }
    info->non_offload_edges[info->non_offload_count].callee_idx = idx;
    info->non_offload_edges[info->non_offload_count].call_span = span;
    info->non_offload_count++;
}

static size_t find_fn_index(const CevProgram *prog, const CevFnDecl *fn) {
    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (prog->fns[i] == fn) return i;
    }
    return prog->fn_count;
}

static void color_add_callee(FnColorInfo *info, size_t idx, CevArena *arena, CevDiagList *diags) {
    if (info->callee_count == info->callee_cap) {
        size_t new_cap = info->callee_cap == 0u ? 8u : info->callee_cap * 2u;
        size_t *next = cev_arena_alloc(arena, new_cap * sizeof(size_t), sizeof(void *));
        if (next == NULL) {
            diags->oom = true;
            return;
        }
        if (info->callee_count > 0u) {
            memcpy(next, info->callees, info->callee_count * sizeof(size_t));
        }
        info->callees = next;
        info->callee_cap = new_cap;
    }
    info->callees[info->callee_count++] = idx;
}

static void color_walk_stmt(const CevProgram *prog,
                            FnColorInfo *info,
                            const CevStmt *st,
                            CevArena *arena,
                            CevDiagList *diags);

static void color_walk_expr(const CevProgram *prog,
                            FnColorInfo *info,
                            const CevExpr *e,
                            CevArena *arena,
                            CevDiagList *diags) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
    case EXPR_IDENT:
        break;
    case EXPR_DOT_VARIANT:
        info->own_ops++;
        if (e->as.dot_variant.has_arg) {
            color_walk_expr(prog, info, e->as.dot_variant.arg, arena, diags);
        }
        break;
    case EXPR_STRUCT_LIT:
        info->own_ops++;
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            color_walk_expr(prog, info, e->as.struct_lit.fields[i].value, arena, diags);
        }
        break;
    case EXPR_ARRAY_LIT:
        info->own_ops++;
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            color_walk_expr(prog, info, e->as.array_lit.elems[i], arena, diags);
        }
        break;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_TAG:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.unary.target, arena, diags);
        break;
    case EXPR_POSTFIX_INDEX:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.index.target, arena, diags);
        color_walk_expr(prog, info, e->as.index.index, arena, diags);
        break;
    case EXPR_POSTFIX_SLICE:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.slice.target, arena, diags);
        if (e->as.slice.lo != NULL) color_walk_expr(prog, info, e->as.slice.lo, arena, diags);
        if (e->as.slice.hi != NULL) color_walk_expr(prog, info, e->as.slice.hi, arena, diags);
        break;
    case EXPR_POSTFIX_FIELD:
        info->own_ops++;
        if (!e->as.field.is_pkg_fn && !e->as.field.is_pkg_global && !e->as.field.is_enum_val) {
            color_walk_expr(prog, info, e->as.field.target, arena, diags);
        }
        break;
    case EXPR_POSTFIX_CAST:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.cast.target, arena, diags);
        break;
    case EXPR_CALL:
        info->own_ops++;
        if (e->as.call.is_enum_init) {
            for (size_t i = 0u; i < e->as.call.arg_count; i++) {
                color_walk_expr(prog, info, e->as.call.args[i], arena, diags);
            }
            break;
        }
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            color_walk_expr(prog, info, e->as.call.args[i], arena, diags);
        }
        color_walk_expr(prog, info, e->as.call.callee, arena, diags);
        if (e->as.call.is_offloaded) {
            info->has_async_op = true;
        }
        if (e->as.call.callee->sema_type != NULL &&
            e->as.call.callee->sema_type->kind == STY_FN) {
            const CevFnDecl *callee = e->as.call.callee->sema_type->as.fn.decl;
            if (callee != NULL) {
                if (callee->is_extern) {
                    if (!callee->is_sync) {
                        info->has_async_op = true;
                    }
                } else {
                    size_t cidx = find_fn_index(prog, callee);
                    if (cidx < prog->fn_count) {
                        color_add_callee(info, cidx, arena, diags);
                        if (!e->as.call.is_offloaded) {
                            color_add_non_offload_edge(info, cidx, e->span, arena, diags);
                        }
                    }
                }
            } else if (!e->as.call.callee->sema_type->as.fn.is_sync) {
                info->has_async_op = true;
            }
        }
        break;
    case EXPR_BUILTIN_CALL:
        info->own_ops++;
        if (cev_str_eq_cstr(e->as.builtin.name, "@yield") ||
            cev_str_eq_cstr(e->as.builtin.name, "@__sleep_ms") ||
            cev_str_eq_cstr(e->as.builtin.name, "@__io_submit") ||
            cev_str_eq_cstr(e->as.builtin.name, "@offload")) {
            info->has_async_op = true;
        }
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            color_walk_expr(prog, info, e->as.builtin.args[i], arena, diags);
        }
        break;
    case EXPR_BINARY:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.binary.lhs, arena, diags);
        color_walk_expr(prog, info, e->as.binary.rhs, arena, diags);
        break;
    case EXPR_IF:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.if_expr.cond, arena, diags);
        color_walk_expr(prog, info, e->as.if_expr.then_branch, arena, diags);
        color_walk_expr(prog, info, e->as.if_expr.else_branch, arena, diags);
        break;
    case EXPR_SWITCH:
        info->own_ops++;
        color_walk_expr(prog, info, e->as.switch_expr.cond, arena, diags);
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            color_walk_expr(prog, info, e->as.switch_expr.arms[i].body, arena, diags);
        }
        break;
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            color_walk_stmt(prog, info, e->as.block.stmts[i], arena, diags);
        }
        break;
    case EXPR_AWAIT_SINGLE:
        color_walk_expr(prog, info, e->as.await_single.expr, arena, diags);
        break;
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        info->own_ops++;
        info->has_async_op = true;
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            const CevExpr *c = e->as.await_group.calls[i];
            color_walk_expr(prog, info, c, arena, diags);
            if (c != NULL && c->kind == EXPR_CALL &&
                c->as.call.callee != NULL &&
                c->as.call.callee->sema_type != NULL &&
                c->as.call.callee->sema_type->kind == STY_FN) {
                const CevFnDecl *callee = c->as.call.callee->sema_type->as.fn.decl;
                if (callee != NULL && !callee->is_extern && !callee->is_sync) {
                    size_t cidx = find_fn_index(prog, callee);
                    if (cidx < prog->fn_count) {
                        prog->fns[cidx]->lower_as_frame = true;
                        color_add_async_root(info, cidx, c->span, arena, diags);
                    }
                }
            }
        }
        break;
    }
}

static void color_walk_stmt(const CevProgram *prog,
                            FnColorInfo *info,
                            const CevStmt *st,
                            CevArena *arena,
                            CevDiagList *diags) {
    if (st == NULL) return;
    switch (st->kind) {
    case STMT_VAR:
        info->own_ops++;
        color_walk_expr(prog, info, st->as.var_decl.init, arena, diags);
        break;
    case STMT_DESTRUCT_VAR:
        info->own_ops++;
        color_walk_expr(prog, info, st->as.destruct_var.init, arena, diags);
        break;
    case STMT_ASSIGN:
        info->own_ops++;
        color_walk_expr(prog, info, st->as.assign.lhs, arena, diags);
        color_walk_expr(prog, info, st->as.assign.rhs, arena, diags);
        break;
    case STMT_RETURN:
        info->own_ops++;
        color_walk_expr(prog, info, st->as.ret.value, arena, diags);
        break;
    case STMT_DEFER:
        info->own_ops++;
        color_walk_stmt(prog, info, st->as.defer_stmt.stmt, arena, diags);
        break;
    case STMT_SPAWN:
        info->own_ops++;
        info->has_async_op = true;
        color_walk_expr(prog, info, st->as.spawn_stmt.call, arena, diags);
        if (st->as.spawn_stmt.call != NULL &&
            st->as.spawn_stmt.call->as.call.callee != NULL &&
            st->as.spawn_stmt.call->as.call.callee->sema_type != NULL &&
            st->as.spawn_stmt.call->as.call.callee->sema_type->kind == STY_FN) {
            const CevFnDecl *callee = st->as.spawn_stmt.call->as.call.callee->sema_type->as.fn.decl;
            if (callee != NULL && !callee->is_extern && !callee->is_sync) {
                size_t cidx = find_fn_index(prog, callee);
                if (cidx < prog->fn_count) {
                    prog->fns[cidx]->lower_as_frame = true;
                    color_add_async_root(info, cidx, st->as.spawn_stmt.call->span, arena, diags);
                }
            }
        }
        break;
    case STMT_WHILE:
        info->own_ops++;
        info->has_loop = true;
        color_walk_expr(prog, info, st->as.while_stmt.cond, arena, diags);
        color_walk_expr(prog, info, st->as.while_stmt.body, arena, diags);
        break;
    case STMT_BREAK:
        info->own_ops++;
        color_walk_expr(prog, info, st->as.brk.value, arena, diags);
        break;
    case STMT_CONTINUE:
        info->own_ops++;
        break;
    case STMT_EXPR:
        color_walk_expr(prog, info, st->as.expr_stmt.expr, arena, diags);
        break;
    }
}

static bool color_detect_cycle(const CevProgram *prog,
                               const FnColorInfo *infos,
                               uint8_t *state,
                               size_t idx) {
    const CevFnDecl *fn = prog->fns[idx];
    if (fn->is_sync || fn->lower_as_frame) {
        return false;
    }
    if (state[idx] == 1u) {
        return true;
    }
    if (state[idx] == 2u) {
        return false;
    }
    state[idx] = 1u;
    bool in_cycle = false;
    for (size_t i = 0u; i < infos[idx].callee_count; i++) {
        size_t c = infos[idx].callees[i];
        if (color_detect_cycle(prog, infos, state, c)) {
            in_cycle = true;
        }
    }
    state[idx] = 2u;
    if (in_cycle) {
        prog->fns[idx]->lower_as_frame = true;
    }
    return in_cycle;
}

static size_t color_compute_cost(const CevProgram *prog,
                                 const FnColorInfo *infos,
                                 size_t *memo,
                                 uint8_t *vis,
                                 size_t idx) {
    const CevFnDecl *fn = prog->fns[idx];
    if (fn->is_sync) return 1u;
    if (fn->lower_as_frame) return (size_t)CEV_COLOR_COST_LIMIT + 1u;
    if (vis[idx] == 2u) return memo[idx];
    if (vis[idx] == 1u) return (size_t)CEV_COLOR_COST_LIMIT + 1u;

    vis[idx] = 1u;
    size_t cost = infos[idx].own_ops;
    for (size_t i = 0u; i < infos[idx].callee_count; i++) {
        size_t c = infos[idx].callees[i];
        size_t sub = color_compute_cost(prog, infos, memo, vis, c);
        if (cost > (size_t)CEV_COLOR_COST_LIMIT || sub > (size_t)CEV_COLOR_COST_LIMIT - cost) {
            cost = (size_t)CEV_COLOR_COST_LIMIT + 1u;
            break;
        }
        cost += sub;
    }
    vis[idx] = 2u;
    memo[idx] = cost;
    return cost;
}

static void run_coloring_pass(CevProgram *prog, CevArena *arena, CevDiagList *diags) {
    if (prog->fn_count == 0u) return;

    FnColorInfo *infos = cev_arena_alloc(arena, prog->fn_count * sizeof(FnColorInfo), sizeof(void *));
    uint8_t *state = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
    size_t *memo = cev_arena_alloc(arena, prog->fn_count * sizeof(size_t), sizeof(void *));
    if (infos == NULL || state == NULL || memo == NULL) {
        diags->oom = true;
        return;
    }
    memset(infos, 0, prog->fn_count * sizeof(FnColorInfo));

    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (fn->is_extern || fn->is_sync) {
            fn->lower_as_frame = false;
            continue;
        }
        if (cev_str_eq_cstr(fn->name, "main")) {
            fn->lower_as_frame = true;
            if (fn->requires_offload) {
                cev_diag_errorf(diags, fn->span,
                                "entry function 'main' cannot require '@offload' mode");
                return;
            }
            color_walk_expr(prog, &infos[i], fn->body, arena, diags);
            if (diags->oom) return;
            continue;
        }
        color_walk_expr(prog, &infos[i], fn->body, arena, diags);
        if (diags->oom) return;
        if (infos[i].has_loop || infos[i].has_async_op ||
            infos[i].own_ops > (size_t)CEV_COLOR_COST_LIMIT) {
            fn->lower_as_frame = true;
        }
    }

    /*
     * Static verification: reject direct non-offloaded call chains to @mode_require(offload)
     * from all non-offloaded roots:
     *   1) main (when present),
     *   2) all spawn / await.all / await.any target functions (which always execute on
     *      regular async workers even when launched from inside an @offload block),
     *   3) in library units without main, all non-extern, non-sync, non-requires_offload fns.
     */
    if (prog->fn_count > 0u) {
        size_t main_idx = prog->fn_count;
        for (size_t i = 0u; i < prog->fn_count; i++) {
            if (cev_str_eq_cstr(prog->fns[i]->name, "main")) {
                main_idx = i;
                break;
            }
        }
        uint8_t *visited = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
        uint8_t *reported = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
        size_t *queue = cev_arena_alloc(arena, prog->fn_count * sizeof(size_t), sizeof(void *));
        if (visited == NULL || reported == NULL || queue == NULL) {
            diags->oom = true;
            return;
        }
        memset(visited, 0, prog->fn_count * sizeof(uint8_t));
        memset(reported, 0, prog->fn_count * sizeof(uint8_t));
        size_t qh = 0u, qt = 0u;
        if (main_idx < prog->fn_count) {
            visited[main_idx] = 1u;
            queue[qt++] = main_idx;
        } else {
            for (size_t i = 0u; i < prog->fn_count; i++) {
                const CevFnDecl *fn = prog->fns[i];
                if (!fn->is_extern && !fn->is_sync && !fn->requires_offload) {
                    visited[i] = 1u;
                    queue[qt++] = i;
                }
            }
        }
        for (int pass = 0; pass < 2; pass++) {
            if (pass == 1) {
                for (size_t i = 0u; i < prog->fn_count; i++) {
                    const FnColorInfo *fi = &infos[i];
                    for (size_t r_i = 0u; r_i < fi->async_root_count; r_i++) {
                        size_t r = fi->async_roots[r_i].callee_idx;
                        CevFnDecl *target = prog->fns[r];
                        if (target->requires_offload) {
                            if (!reported[r]) {
                                reported[r] = 1u;
                                cev_diag_errorf_note(
                                    diags,
                                    fi->async_roots[r_i].call_span,
                                    target->span,
                                    "function declares '@mode_require(offload)' here",
                                    "function '%.*s' requires '@offload' mode; cannot launch directly on async worker",
                                    (int)target->name.len, target->name.ptr);
                            }
                            continue;
                        }
                        if (!visited[r]) {
                            visited[r] = 1u;
                            queue[qt++] = r;
                        }
                    }
                }
            }
            while (qh < qt) {
                size_t u = queue[qh++];
                const FnColorInfo *ui = &infos[u];
                for (size_t e_i = 0u; e_i < ui->non_offload_count; e_i++) {
                    size_t v = ui->non_offload_edges[e_i].callee_idx;
                    CevFnDecl *target = prog->fns[v];
                    if (target->requires_offload) {
                        reported[v] = 1u;
                        cev_diag_errorf_note(
                            diags,
                            ui->non_offload_edges[e_i].call_span,
                            target->span,
                            "function declares '@mode_require(offload)' here",
                            "function '%.*s' requires '@offload' mode; wrap call in '@offload(...)'",
                            (int)target->name.len, target->name.ptr);
                        continue;
                    }
                    if (!visited[v]) {
                        visited[v] = 1u;
                        queue[qt++] = v;
                    }
                }
            }
        }
    }

    /* Detect recursion cycles among unmarked functions (mark all participants as frame). */
    for (size_t start = 0u; start < prog->fn_count; start++) {
        CevFnDecl *fn = prog->fns[start];
        if (fn->is_sync || fn->lower_as_frame) continue;
        memset(state, 0, prog->fn_count * sizeof(uint8_t));
        (void)color_detect_cycle(prog, infos, state, start);
    }

    /* Fixpoint upward propagation of frame requirement and static transitive cost > K. */
    bool changed = true;
    while (changed) {
        changed = false;
        memset(state, 0, prog->fn_count * sizeof(uint8_t));
        memset(memo, 0, prog->fn_count * sizeof(size_t));
        for (size_t i = 0u; i < prog->fn_count; i++) {
            CevFnDecl *fn = prog->fns[i];
            if (fn->is_sync || fn->lower_as_frame) continue;
            for (size_t k = 0u; k < infos[i].callee_count; k++) {
                size_t c = infos[i].callees[k];
                if (prog->fns[c]->lower_as_frame) {
                    fn->lower_as_frame = true;
                    changed = true;
                    break;
                }
            }
            if (fn->lower_as_frame) continue;
            size_t cost = color_compute_cost(prog, infos, memo, state, i);
            if (cost > (size_t)CEV_COLOR_COST_LIMIT) {
                fn->lower_as_frame = true;
                changed = true;
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * Pass 3b: Static sync-spawn purity propagation (Scheme A)
 *
 * Exported 'extern sync fn' definitions (C-ABI callbacks) and 'on_exit' must
 * remain pure C-safe: they cannot reach 'spawn' directly or transitively
 * through internal 'sync fn' call chains.
 * -------------------------------------------------------------------------- */

typedef struct {
    bool has_direct_spawn;
    CevSpan direct_spawn_span;
    size_t *callees;
    CevSpan *call_spans;
    size_t callee_count;
    size_t callee_cap;
} SyncSpawnInfo;

static void sync_spawn_add_callee(SyncSpawnInfo *info,
                                  size_t idx,
                                  CevSpan call_span,
                                  CevArena *arena,
                                  CevDiagList *diags) {
    if (info->callee_count == info->callee_cap) {
        size_t new_cap = info->callee_cap == 0u ? 8u : info->callee_cap * 2u;
        size_t *next_idx = cev_arena_alloc(arena, new_cap * sizeof(size_t), sizeof(void *));
        CevSpan *next_sp = cev_arena_alloc(arena, new_cap * sizeof(CevSpan), sizeof(void *));
        if (next_idx == NULL || next_sp == NULL) {
            diags->oom = true;
            return;
        }
        if (info->callee_count > 0u) {
            memcpy(next_idx, info->callees, info->callee_count * sizeof(size_t));
            memcpy(next_sp, info->call_spans, info->callee_count * sizeof(CevSpan));
        }
        info->callees = next_idx;
        info->call_spans = next_sp;
        info->callee_cap = new_cap;
    }
    info->callees[info->callee_count] = idx;
    info->call_spans[info->callee_count] = call_span;
    info->callee_count++;
}

static void sync_spawn_walk_stmt(const CevProgram *prog,
                                 SyncSpawnInfo *info,
                                 const CevStmt *st,
                                 CevArena *arena,
                                 CevDiagList *diags);

static void sync_spawn_walk_expr(const CevProgram *prog,
                                 SyncSpawnInfo *info,
                                 const CevExpr *e,
                                 CevArena *arena,
                                 CevDiagList *diags) {
    if (e == NULL || diags->oom) return;
    switch (e->kind) {
    case EXPR_INT:
    case EXPR_FLOAT:
    case EXPR_STR:
    case EXPR_CHAR:
    case EXPR_BOOL:
    case EXPR_NULL:
    case EXPR_IDENT:
        break;
    case EXPR_DOT_VARIANT:
        if (e->as.dot_variant.has_arg) {
            sync_spawn_walk_expr(prog, info, e->as.dot_variant.arg, arena, diags);
        }
        break;
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            sync_spawn_walk_expr(prog, info, e->as.struct_lit.fields[i].value, arena, diags);
        }
        break;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            sync_spawn_walk_expr(prog, info, e->as.array_lit.elems[i], arena, diags);
        }
        break;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_TAG:
        sync_spawn_walk_expr(prog, info, e->as.unary.target, arena, diags);
        break;
    case EXPR_POSTFIX_INDEX:
        sync_spawn_walk_expr(prog, info, e->as.index.target, arena, diags);
        sync_spawn_walk_expr(prog, info, e->as.index.index, arena, diags);
        break;
    case EXPR_POSTFIX_SLICE:
        sync_spawn_walk_expr(prog, info, e->as.slice.target, arena, diags);
        if (e->as.slice.lo != NULL) sync_spawn_walk_expr(prog, info, e->as.slice.lo, arena, diags);
        if (e->as.slice.hi != NULL) sync_spawn_walk_expr(prog, info, e->as.slice.hi, arena, diags);
        break;
    case EXPR_POSTFIX_FIELD:
        if (!e->as.field.is_pkg_fn && !e->as.field.is_pkg_global && !e->as.field.is_enum_val) {
            sync_spawn_walk_expr(prog, info, e->as.field.target, arena, diags);
        }
        break;
    case EXPR_POSTFIX_CAST:
        sync_spawn_walk_expr(prog, info, e->as.cast.target, arena, diags);
        break;
    case EXPR_CALL:
        if (e->as.call.is_enum_init) {
            for (size_t i = 0u; i < e->as.call.arg_count; i++) {
                sync_spawn_walk_expr(prog, info, e->as.call.args[i], arena, diags);
            }
            break;
        }
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            sync_spawn_walk_expr(prog, info, e->as.call.args[i], arena, diags);
        }
        sync_spawn_walk_expr(prog, info, e->as.call.callee, arena, diags);
        if (e->as.call.callee->sema_type != NULL &&
            e->as.call.callee->sema_type->kind == STY_FN) {
            const CevFnDecl *callee = e->as.call.callee->sema_type->as.fn.decl;
            if (callee != NULL && callee->is_sync && callee->body != NULL) {
                size_t cidx = find_fn_index(prog, callee);
                if (cidx < prog->fn_count) {
                    sync_spawn_add_callee(info, cidx, e->span, arena, diags);
                }
            }
        }
        break;
    case EXPR_BUILTIN_CALL:
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            sync_spawn_walk_expr(prog, info, e->as.builtin.args[i], arena, diags);
        }
        break;
    case EXPR_BINARY:
        sync_spawn_walk_expr(prog, info, e->as.binary.lhs, arena, diags);
        sync_spawn_walk_expr(prog, info, e->as.binary.rhs, arena, diags);
        break;
    case EXPR_IF:
        sync_spawn_walk_expr(prog, info, e->as.if_expr.cond, arena, diags);
        sync_spawn_walk_expr(prog, info, e->as.if_expr.then_branch, arena, diags);
        sync_spawn_walk_expr(prog, info, e->as.if_expr.else_branch, arena, diags);
        break;
    case EXPR_SWITCH:
        sync_spawn_walk_expr(prog, info, e->as.switch_expr.cond, arena, diags);
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            sync_spawn_walk_expr(prog, info, e->as.switch_expr.arms[i].body, arena, diags);
        }
        break;
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            sync_spawn_walk_stmt(prog, info, e->as.block.stmts[i], arena, diags);
        }
        break;
    case EXPR_AWAIT_SINGLE:
        sync_spawn_walk_expr(prog, info, e->as.await_single.expr, arena, diags);
        break;
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            sync_spawn_walk_expr(prog, info, e->as.await_group.calls[i], arena, diags);
        }
        break;
    }
}

static void sync_spawn_walk_stmt(const CevProgram *prog,
                                 SyncSpawnInfo *info,
                                 const CevStmt *st,
                                 CevArena *arena,
                                 CevDiagList *diags) {
    if (st == NULL || diags->oom) return;
    switch (st->kind) {
    case STMT_VAR:
        sync_spawn_walk_expr(prog, info, st->as.var_decl.init, arena, diags);
        break;
    case STMT_DESTRUCT_VAR:
        sync_spawn_walk_expr(prog, info, st->as.destruct_var.init, arena, diags);
        break;
    case STMT_ASSIGN:
        sync_spawn_walk_expr(prog, info, st->as.assign.lhs, arena, diags);
        sync_spawn_walk_expr(prog, info, st->as.assign.rhs, arena, diags);
        break;
    case STMT_RETURN:
        sync_spawn_walk_expr(prog, info, st->as.ret.value, arena, diags);
        break;
    case STMT_DEFER:
        sync_spawn_walk_stmt(prog, info, st->as.defer_stmt.stmt, arena, diags);
        break;
    case STMT_SPAWN:
        if (!info->has_direct_spawn) {
            info->has_direct_spawn = true;
            info->direct_spawn_span = st->span;
        }
        sync_spawn_walk_expr(prog, info, st->as.spawn_stmt.call, arena, diags);
        break;
    case STMT_WHILE:
        sync_spawn_walk_expr(prog, info, st->as.while_stmt.cond, arena, diags);
        sync_spawn_walk_expr(prog, info, st->as.while_stmt.body, arena, diags);
        break;
    case STMT_BREAK:
        sync_spawn_walk_expr(prog, info, st->as.brk.value, arena, diags);
        break;
    case STMT_CONTINUE:
        break;
    case STMT_EXPR:
        sync_spawn_walk_expr(prog, info, st->as.expr_stmt.expr, arena, diags);
        break;
    }
}

static void run_sync_spawn_purity_pass(const CevProgram *prog,
                                       CevArena *arena,
                                       CevDiagList *diags) {
    if (prog->fn_count == 0u) return;

    SyncSpawnInfo *infos = cev_arena_alloc(arena, prog->fn_count * sizeof(SyncSpawnInfo), sizeof(void *));
    bool *uses_spawn = cev_arena_alloc(arena, prog->fn_count * sizeof(bool), 1u);
    bool *is_direct = cev_arena_alloc(arena, prog->fn_count * sizeof(bool), 1u);
    CevSpan *origin_span = cev_arena_alloc(arena, prog->fn_count * sizeof(CevSpan), sizeof(void *));
    CevSpan *entry_call_span = cev_arena_alloc(arena, prog->fn_count * sizeof(CevSpan), sizeof(void *));
    if (infos == NULL || uses_spawn == NULL || is_direct == NULL ||
        origin_span == NULL || entry_call_span == NULL) {
        diags->oom = true;
        return;
    }
    memset(infos, 0, prog->fn_count * sizeof(SyncSpawnInfo));
    memset(uses_spawn, 0, prog->fn_count * sizeof(bool));
    memset(is_direct, 0, prog->fn_count * sizeof(bool));

    bool any_spawn = false;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        if (!fn->is_sync || fn->body == NULL) {
            continue;
        }
        sync_spawn_walk_expr(prog, &infos[i], fn->body, arena, diags);
        if (diags->oom) return;
        if (infos[i].has_direct_spawn) {
            uses_spawn[i] = true;
            is_direct[i] = true;
            origin_span[i] = infos[i].direct_spawn_span;
            any_spawn = true;
        }
    }

    if (!any_spawn) return;

    /* Fixed-point transitive propagation across direct sync-to-sync call edges */
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t i = 0u; i < prog->fn_count; i++) {
            if (uses_spawn[i]) continue;
            const SyncSpawnInfo *fi = &infos[i];
            for (size_t e_i = 0u; e_i < fi->callee_count; e_i++) {
                size_t cidx = fi->callees[e_i];
                if (uses_spawn[cidx]) {
                    uses_spawn[i] = true;
                    is_direct[i] = false;
                    origin_span[i] = origin_span[cidx];
                    entry_call_span[i] = fi->call_spans[e_i];
                    changed = true;
                    break;
                }
            }
        }
    }

    for (size_t i = 0u; i < prog->fn_count; i++) {
        if (!uses_spawn[i]) continue;
        const CevFnDecl *fn = prog->fns[i];
        if (fn->is_extern && fn->body != NULL) {
            if (is_direct[i]) {
                cev_diag_errorf_note(
                    diags,
                    origin_span[i],
                    fn->span,
                    "exported 'extern sync fn' declared here",
                    "exported 'extern sync fn' '%.*s' cannot use 'spawn' (C callbacks may run outside Cev runtime worker threads)",
                    (int)fn->name.len, fn->name.ptr);
            } else {
                cev_diag_errorf_note(
                    diags,
                    entry_call_span[i],
                    origin_span[i],
                    "'spawn' occurs here",
                    "exported 'extern sync fn' '%.*s' cannot transitively call 'spawn' (C callbacks may run outside Cev runtime worker threads)",
                    (int)fn->name.len, fn->name.ptr);
            }
        } else if (fn->pkg_id == 0u && cev_str_eq_cstr(fn->name, "on_exit")) {
            /* Direct spawn in on_exit is already rejected during Pass 2 */
            if (!is_direct[i]) {
                cev_diag_errorf_note(
                    diags,
                    entry_call_span[i],
                    origin_span[i],
                    "'spawn' occurs here",
                    "lifecycle hook 'on_exit' cannot transitively call 'spawn'");
            }
        }
    }
}


static bool collect_expr_alias_targets(Sema *s,
                                       const CevExpr *root,
                                       SmallIdVec *out) {
    if (root == NULL) return true;
    SmallPtrVec work;
    small_ptr_vec_init(&work, &s->arena->allocator);
    bool ok = true;

    if (!small_ptr_vec_push(&work, root)) {
        ok = false;
    }

    while (ok && work.count > 0u) {
        const CevExpr *e = (const CevExpr *)work.items[--work.count];
        if (e == NULL) continue;
        switch (e->kind) {
        case EXPR_POSTFIX_ADDR: {
            size_t rid = 0u;
            if (find_root_local_id(e->as.unary.target, &rid)) {
                if (!small_id_vec_push_unique(out, rid)) {
                    ok = false;
                }
            }
            break;
        }
        case EXPR_IDENT:
            if (e->as.ident.is_local &&
                e->as.ident.local_id < s->local_aliases_cap &&
                s->local_aliases != NULL) {
                const LocalAliasList *al = &s->local_aliases[e->as.ident.local_id];
                for (size_t i = 0u; i < al->count; i++) {
                    if (!small_id_vec_push_unique(out, al->ids[i])) {
                        ok = false;
                        break;
                    }
                }
            }
            break;
        case EXPR_POSTFIX_CAST:
            ok = small_ptr_vec_push(&work, e->as.cast.target);
            break;
        case EXPR_POSTFIX_UNWRAP:
        case EXPR_RESULT_LIFT:
            ok = small_ptr_vec_push(&work, e->as.unary.target);
            break;
        case EXPR_DOT_VARIANT:
            if (e->as.dot_variant.has_arg) {
                ok = small_ptr_vec_push(&work, e->as.dot_variant.arg);
            }
            break;
        case EXPR_IF:
            ok = small_ptr_vec_push(&work, e->as.if_expr.then_branch) &&
                 small_ptr_vec_push(&work, e->as.if_expr.else_branch);
            break;
        case EXPR_SWITCH:
            for (size_t i = 0u; ok && i < e->as.switch_expr.arm_count; i++) {
                ok = small_ptr_vec_push(&work, e->as.switch_expr.arms[i].body);
            }
            break;
        case EXPR_BLOCK: {
            if (e->as.block.stmt_count > 0u) {
                const CevStmt *last = e->as.block.stmts[e->as.block.stmt_count - 1u];
                if (last != NULL && last->kind == STMT_EXPR) {
                    ok = small_ptr_vec_push(&work, last->as.expr_stmt.expr);
                }
            }
            if (ok) {
                SmallPtrVec bvals;
                small_ptr_vec_init(&bvals, &s->arena->allocator);
                if (!collect_block_break_values(s, e, &bvals)) {
                    ok = false;
                } else {
                    for (size_t i = 0u; ok && i < bvals.count; i++) {
                        ok = small_ptr_vec_push(&work, bvals.items[i]);
                    }
                }
                small_ptr_vec_free(&bvals);
            }
            break;
        }
        default:
            break;
        }
    }

    if (!ok || work.oom || out->oom) {
        s->diags->oom = true;
        ok = false;
    }
    small_ptr_vec_free(&work);
    return ok;
}

static const CevExpr *find_deref_base_ptr(const CevExpr *lhs) {
    while (lhs != NULL) {
        if (lhs->kind == EXPR_POSTFIX_DEREF) {
            return lhs->as.unary.target;
        }
        if (lhs->kind == EXPR_POSTFIX_FIELD) {
            if (lhs->as.field.target != NULL &&
                lhs->as.field.target->sema_type != NULL &&
                lhs->as.field.target->sema_type->kind == STY_PTR) {
                return lhs->as.field.target;
            }
            lhs = lhs->as.field.target;
            continue;
        }
        if (lhs->kind == EXPR_POSTFIX_INDEX) {
            if (lhs->as.index.target != NULL &&
                lhs->as.index.target->sema_type != NULL &&
                lhs->as.index.target->sema_type->kind == STY_PTR) {
                return lhs->as.index.target;
            }
            lhs = lhs->as.index.target;
            continue;
        }
        break;
    }
    return NULL;
}

static void propagate_stmt_escapes(Sema *s, const CevStmt *st, bool *changed);

static void propagate_expr_escapes(Sema *s, const CevExpr *e, bool *changed) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            propagate_stmt_escapes(s, e->as.block.stmts[i], changed);
        }
        return;
    case EXPR_IF:
        propagate_expr_escapes(s, e->as.if_expr.cond, changed);
        propagate_expr_escapes(s, e->as.if_expr.then_branch, changed);
        propagate_expr_escapes(s, e->as.if_expr.else_branch, changed);
        return;
    case EXPR_SWITCH: {
        const CevExpr *cond = e->as.switch_expr.cond;
        propagate_expr_escapes(s, cond, changed);
        if (s->diags->oom) return;
        uint8_t cond_taint = expr_ptr_taint(s, cond);
        uint8_t cond_addr_taint = expr_place_taint(s, cond);
        SmallIdVec cond_aliases;
        small_id_vec_init(&cond_aliases, &s->arena->allocator);
        if (!collect_expr_alias_targets(s, cond, &cond_aliases)) {
            small_id_vec_free(&cond_aliases);
            return;
        }
        size_t cond_root = 0u;
        bool cond_has_root = find_root_local_id(cond, &cond_root);

        for (size_t i = 0u; i < e->as.switch_expr.arm_count && !s->diags->oom; i++) {
            const CevSwitchArm *arm = &e->as.switch_expr.arms[i];
            if (arm->is_else && arm->else_has_bind &&
                !(arm->else_bind_name.len == 1u && arm->else_bind_name.ptr[0] == '_')) {
                if (mark_local_ptr_taint_changed(s, arm->else_local_id, cond_taint)) {
                    *changed = true;
                }
                for (size_t ai = 0u; ai < cond_aliases.count && !s->diags->oom; ai++) {
                    if (add_local_alias_changed(s, arm->else_local_id, cond_aliases.items[ai])) {
                        *changed = true;
                    }
                }
            } else if (!arm->is_else && arm->pat_count == 1u) {
                const CevSwitchPat *pat = &arm->pats[0];
                if (pat->bind_kind == SBIND_VAL) {
                    if (mark_local_ptr_taint_changed(s, pat->local_id, cond_taint)) {
                        *changed = true;
                    }
                    for (size_t ai = 0u; ai < cond_aliases.count && !s->diags->oom; ai++) {
                        if (add_local_alias_changed(s, pat->local_id, cond_aliases.items[ai])) {
                            *changed = true;
                        }
                    }
                } else if (pat->bind_kind == SBIND_PTR) {
                    if (mark_local_ptr_taint_changed(s, pat->local_id, cond_addr_taint)) {
                        *changed = true;
                    }
                    if (cond_has_root && add_local_alias_changed(s, pat->local_id, cond_root)) {
                        *changed = true;
                    }
                }
            }
            propagate_expr_escapes(s, arm->body, changed);
        }
        small_id_vec_free(&cond_aliases);
        return;
    }
    case EXPR_CALL:
        propagate_expr_escapes(s, e->as.call.callee, changed);
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            propagate_expr_escapes(s, e->as.call.args[i], changed);
        }
        return;
    case EXPR_BUILTIN_CALL:
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            propagate_expr_escapes(s, e->as.builtin.args[i], changed);
        }
        return;
    case EXPR_AWAIT_SINGLE:
        propagate_expr_escapes(s, e->as.await_single.expr, changed);
        return;
    case EXPR_AWAIT_ALL:
    case EXPR_AWAIT_ANY:
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            propagate_expr_escapes(s, e->as.await_group.calls[i], changed);
        }
        return;
    case EXPR_BINARY:
        propagate_expr_escapes(s, e->as.binary.lhs, changed);
        propagate_expr_escapes(s, e->as.binary.rhs, changed);
        return;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_TAG:
        propagate_expr_escapes(s, e->as.unary.target, changed);
        return;
    case EXPR_POSTFIX_CAST:
        propagate_expr_escapes(s, e->as.cast.target, changed);
        return;
    case EXPR_POSTFIX_FIELD:
        propagate_expr_escapes(s, e->as.field.target, changed);
        return;
    case EXPR_POSTFIX_INDEX:
        propagate_expr_escapes(s, e->as.index.target, changed);
        propagate_expr_escapes(s, e->as.index.index, changed);
        return;
    case EXPR_POSTFIX_SLICE:
        propagate_expr_escapes(s, e->as.slice.target, changed);
        propagate_expr_escapes(s, e->as.slice.lo, changed);
        propagate_expr_escapes(s, e->as.slice.hi, changed);
        return;
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            propagate_expr_escapes(s, e->as.struct_lit.fields[i].value, changed);
        }
        return;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            propagate_expr_escapes(s, e->as.array_lit.elems[i], changed);
        }
        return;
    case EXPR_DOT_VARIANT:
        if (e->as.dot_variant.has_arg) {
            propagate_expr_escapes(s, e->as.dot_variant.arg, changed);
        }
        return;
    default:
        return;
    }
}

static void propagate_stmt_escapes(Sema *s, const CevStmt *st, bool *changed) {
    if (st == NULL) return;
    switch (st->kind) {
    case STMT_VAR:
        if (st->as.var_decl.init != NULL) {
            const CevExpr *init = st->as.var_decl.init;
            propagate_expr_escapes(s, init, changed);
            if (s->diags->oom) return;
            uint8_t taint = expr_ptr_taint(s, init);
            if (mark_local_ptr_taint_changed(s, st->as.var_decl.local_id, taint)) {
                *changed = true;
            }
            SmallIdVec aliases;
            small_id_vec_init(&aliases, &s->arena->allocator);
            if (!collect_expr_alias_targets(s, init, &aliases)) {
                small_id_vec_free(&aliases);
                return;
            }
            for (size_t i = 0u; i < aliases.count && !s->diags->oom; i++) {
                if (add_local_alias_changed(s, st->as.var_decl.local_id, aliases.items[i])) {
                    *changed = true;
                }
            }
            small_id_vec_free(&aliases);
        }
        return;
    case STMT_DESTRUCT_VAR:
        if (st->as.destruct_var.init != NULL &&
            st->as.destruct_var.init->kind == EXPR_AWAIT_ALL) {
            const CevExpr *init = st->as.destruct_var.init;
            propagate_expr_escapes(s, init, changed);
            if (s->diags->oom) return;
            for (size_t i = 0u; i < st->as.destruct_var.binding_count &&
                                i < init->as.await_group.call_count && !s->diags->oom; i++) {
                const CevExpr *call = init->as.await_group.calls[i];
                size_t lid = st->as.destruct_var.bindings[i].local_id;
                uint8_t taint = expr_ptr_taint(s, call);
                if (mark_local_ptr_taint_changed(s, lid, taint)) {
                    *changed = true;
                }
            }
        }
        return;
    case STMT_ASSIGN: {
        const CevExpr *lhs = st->as.assign.lhs;
        const CevExpr *rhs = st->as.assign.rhs;
        propagate_expr_escapes(s, lhs, changed);
        propagate_expr_escapes(s, rhs, changed);
        if (s->diags->oom) return;
        if (st->as.assign.op == TOK_ASSIGN) {
            uint8_t taint = expr_ptr_taint(s, rhs);
            SmallIdVec rhs_aliases;
            small_id_vec_init(&rhs_aliases, &s->arena->allocator);
            if (!collect_expr_alias_targets(s, rhs, &rhs_aliases)) {
                small_id_vec_free(&rhs_aliases);
                return;
            }

            size_t root_id = 0u;
            if (find_root_local_id(lhs, &root_id)) {
                if (mark_local_ptr_taint_changed(s, root_id, taint)) {
                    *changed = true;
                }
                for (size_t i = 0u; i < rhs_aliases.count && !s->diags->oom; i++) {
                    if (add_local_alias_changed(s, root_id, rhs_aliases.items[i])) {
                        *changed = true;
                    }
                }
            } else {
                const CevExpr *base_ptr = find_deref_base_ptr(lhs);
                if (base_ptr != NULL && (taint != 0u || rhs_aliases.count > 0u)) {
                    SmallIdVec dst_targets;
                    small_id_vec_init(&dst_targets, &s->arena->allocator);
                    if (!collect_expr_alias_targets(s, base_ptr, &dst_targets)) {
                        small_id_vec_free(&dst_targets);
                        small_id_vec_free(&rhs_aliases);
                        return;
                    }
                    for (size_t i = 0u; i < dst_targets.count && !s->diags->oom; i++) {
                        if (taint != 0u && mark_local_ptr_taint_changed(s, dst_targets.items[i], taint)) {
                            *changed = true;
                        }
                        for (size_t j = 0u; j < rhs_aliases.count && !s->diags->oom; j++) {
                            if (add_local_alias_changed(s, dst_targets.items[i], rhs_aliases.items[j])) {
                                *changed = true;
                            }
                        }
                    }
                    small_id_vec_free(&dst_targets);
                }
            }
            small_id_vec_free(&rhs_aliases);
        }
        return;
    }
    case STMT_WHILE:
        propagate_expr_escapes(s, st->as.while_stmt.cond, changed);
        propagate_expr_escapes(s, st->as.while_stmt.body, changed);
        return;
    case STMT_DEFER:
        propagate_stmt_escapes(s, st->as.defer_stmt.stmt, changed);
        return;
    case STMT_RETURN:
        propagate_expr_escapes(s, st->as.ret.value, changed);
        return;
    case STMT_BREAK:
        propagate_expr_escapes(s, st->as.brk.value, changed);
        return;
    case STMT_SPAWN:
        propagate_expr_escapes(s, st->as.spawn_stmt.call, changed);
        return;
    case STMT_EXPR:
        propagate_expr_escapes(s, st->as.expr_stmt.expr, changed);
        return;
    case STMT_CONTINUE:
        return;
    }
}

static void verify_stmt_escapes(Sema *s, const CevStmt *st);

static void verify_expr_escapes(Sema *s, const CevExpr *e) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            verify_stmt_escapes(s, e->as.block.stmts[i]);
        }
        return;
    case EXPR_IF:
        verify_expr_escapes(s, e->as.if_expr.cond);
        verify_expr_escapes(s, e->as.if_expr.then_branch);
        verify_expr_escapes(s, e->as.if_expr.else_branch);
        return;
    case EXPR_SWITCH:
        verify_expr_escapes(s, e->as.switch_expr.cond);
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            verify_expr_escapes(s, e->as.switch_expr.arms[i].body);
        }
        return;
    case EXPR_AWAIT_ANY:
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            const CevExpr *c = e->as.await_group.calls[i];
            if (c != NULL && c->kind == EXPR_CALL) {
                for (size_t ai = 0u; ai < c->as.call.arg_count; ai++) {
                    uint8_t taint = expr_ptr_taint(s, c->as.call.args[ai]);
                    if ((taint & CEV_TAINT_LOCAL) != 0u) {
                        cev_diag_errorf(
                            s->diags, c->as.call.args[ai]->span,
                            "cannot pass pointer to local variable into 'await.any' (losing branches may outlive the current frame; use 'global' or heap storage)");
                    } else if ((taint & CEV_TAINT_PARAM) != 0u) {
                        cev_diag_errorf(
                            s->diags, c->as.call.args[ai]->span,
                            "cannot pass parameter-derived pointer or slice into 'await.any' (losing branches detach and may outlive the caller's borrow; pass by value or heap-owned handle)");
                    }
                }
            }
            verify_expr_escapes(s, c);
        }
        return;
    case EXPR_AWAIT_ALL:
        for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
            verify_expr_escapes(s, e->as.await_group.calls[i]);
        }
        return;
    case EXPR_AWAIT_SINGLE:
        verify_expr_escapes(s, e->as.await_single.expr);
        return;
    case EXPR_CALL:
        verify_expr_escapes(s, e->as.call.callee);
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            verify_expr_escapes(s, e->as.call.args[i]);
        }
        return;
    case EXPR_BUILTIN_CALL:
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            verify_expr_escapes(s, e->as.builtin.args[i]);
        }
        return;
    case EXPR_BINARY:
        verify_expr_escapes(s, e->as.binary.lhs);
        verify_expr_escapes(s, e->as.binary.rhs);
        return;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_RESULT_LIFT:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_TAG:
        verify_expr_escapes(s, e->as.unary.target);
        return;
    case EXPR_POSTFIX_CAST:
        verify_expr_escapes(s, e->as.cast.target);
        return;
    case EXPR_POSTFIX_FIELD:
        verify_expr_escapes(s, e->as.field.target);
        return;
    case EXPR_POSTFIX_INDEX:
        verify_expr_escapes(s, e->as.index.target);
        verify_expr_escapes(s, e->as.index.index);
        return;
    case EXPR_POSTFIX_SLICE:
        verify_expr_escapes(s, e->as.slice.target);
        verify_expr_escapes(s, e->as.slice.lo);
        verify_expr_escapes(s, e->as.slice.hi);
        return;
    case EXPR_STRUCT_LIT:
        for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
            verify_expr_escapes(s, e->as.struct_lit.fields[i].value);
        }
        return;
    case EXPR_ARRAY_LIT:
        for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
            verify_expr_escapes(s, e->as.array_lit.elems[i]);
        }
        return;
    case EXPR_DOT_VARIANT:
        if (e->as.dot_variant.has_arg) {
            verify_expr_escapes(s, e->as.dot_variant.arg);
        }
        return;
    default:
        return;
    }
}

static void verify_stmt_escapes(Sema *s, const CevStmt *st) {
    if (st == NULL) return;
    switch (st->kind) {
    case STMT_VAR:
        verify_expr_escapes(s, st->as.var_decl.init);
        return;
    case STMT_DESTRUCT_VAR:
        verify_expr_escapes(s, st->as.destruct_var.init);
        return;
    case STMT_ASSIGN:
        verify_expr_escapes(s, st->as.assign.lhs);
        verify_expr_escapes(s, st->as.assign.rhs);
        return;
    case STMT_RETURN:
        if (st->as.ret.value != NULL) {
            verify_expr_escapes(s, st->as.ret.value);
            if (s->cur_ret_type != NULL &&
                type_may_contain_ptr(s->cur_ret_type) &&
                (expr_ptr_taint(s, st->as.ret.value) & CEV_TAINT_LOCAL) != 0u) {
                cev_diag_errorf(
                    s->diags, st->as.ret.value->span,
                    "cannot return pointer or slice referencing a local variable (dangling reference after frame exit)");
            }
        }
        return;
    case STMT_DEFER:
        verify_stmt_escapes(s, st->as.defer_stmt.stmt);
        return;
    case STMT_SPAWN:
        if (st->as.spawn_stmt.call != NULL && st->as.spawn_stmt.call->kind == EXPR_CALL) {
            const CevExpr *call = st->as.spawn_stmt.call;
            for (size_t ai = 0u; ai < call->as.call.arg_count; ai++) {
                if ((expr_ptr_taint(s, call->as.call.args[ai]) & CEV_TAINT_LOCAL) != 0u) {
                    cev_diag_errorf(
                        s->diags, call->as.call.args[ai]->span,
                        "cannot pass pointer to local variable into 'spawn' (local frame may not outlive spawned task; use 'global' or heap storage)");
                }
            }
        }
        verify_expr_escapes(s, st->as.spawn_stmt.call);
        return;
    case STMT_WHILE:
        verify_expr_escapes(s, st->as.while_stmt.cond);
        verify_expr_escapes(s, st->as.while_stmt.body);
        return;
    case STMT_BREAK:
        verify_expr_escapes(s, st->as.brk.value);
        return;
    case STMT_EXPR:
        verify_expr_escapes(s, st->as.expr_stmt.expr);
        return;
    case STMT_CONTINUE:
        return;
    }
}

static void run_fn_escape_fixpoint(Sema *s, const CevFnDecl *fn) {
    if (fn == NULL || fn->body == NULL) return;
    bool changed = false;
    do {
        changed = false;
        propagate_expr_escapes(s, fn->body, &changed);
    } while (changed && !s->diags->oom);
    if (!s->diags->oom) {
        verify_expr_escapes(s, fn->body);
    }
}

/* =========================================================================
 * Pass 3c: Generic function-reference collector & reachability DCE
 * ========================================================================= */

typedef struct {
    size_t fn_count;
    uint8_t *visited;
    size_t *queue;
    size_t *q_tail;
} FnRefCollector;

static void ref_collector_add(FnRefCollector *rc, const CevFnDecl *fn) {
    if (fn == NULL) return;
    size_t idx = fn->fn_index;
    if (idx >= rc->fn_count) return;
    if (!rc->visited[idx]) {
        rc->visited[idx] = 1u;
        rc->queue[(*rc->q_tail)++] = idx;
    }
}

static void collect_fn_refs_stmt(FnRefCollector *rc, const CevStmt *st);

static void collect_fn_refs_expr(FnRefCollector *rc, const CevExpr *e) {
    if (e == NULL) return;
    if (e->sema_type != NULL &&
        e->sema_type->kind == STY_FN &&
        e->sema_type->as.fn.decl != NULL) {
        ref_collector_add(rc, e->sema_type->as.fn.decl);
    }
    switch (e->kind) {
        case EXPR_INT:
        case EXPR_FLOAT:
        case EXPR_STR:
        case EXPR_CHAR:
        case EXPR_BOOL:
        case EXPR_NULL:
        case EXPR_IDENT:
            break;
        case EXPR_DOT_VARIANT:
            if (e->as.dot_variant.has_arg) {
                collect_fn_refs_expr(rc, e->as.dot_variant.arg);
            }
            break;
        case EXPR_STRUCT_LIT:
            for (size_t i = 0u; i < e->as.struct_lit.field_count; i++) {
                collect_fn_refs_expr(rc, e->as.struct_lit.fields[i].value);
            }
            break;
        case EXPR_ARRAY_LIT:
            for (size_t i = 0u; i < e->as.array_lit.elem_count; i++) {
                collect_fn_refs_expr(rc, e->as.array_lit.elems[i]);
            }
            break;
        case EXPR_POSTFIX_DEREF:
        case EXPR_POSTFIX_ADDR:
        case EXPR_POSTFIX_UNWRAP:
        case EXPR_RESULT_LIFT:
        case EXPR_POSTFIX_SIZE:
        case EXPR_POSTFIX_TAG:
            collect_fn_refs_expr(rc, e->as.unary.target);
            break;
        case EXPR_POSTFIX_INDEX:
            collect_fn_refs_expr(rc, e->as.index.target);
            collect_fn_refs_expr(rc, e->as.index.index);
            break;
        case EXPR_POSTFIX_SLICE:
            collect_fn_refs_expr(rc, e->as.slice.target);
            collect_fn_refs_expr(rc, e->as.slice.lo);
            collect_fn_refs_expr(rc, e->as.slice.hi);
            break;
        case EXPR_POSTFIX_FIELD:
            if (e->as.field.is_pkg_fn && e->as.field.fn_decl != NULL) {
                ref_collector_add(rc, e->as.field.fn_decl);
            }
            collect_fn_refs_expr(rc, e->as.field.target);
            break;
        case EXPR_POSTFIX_CAST:
            collect_fn_refs_expr(rc, e->as.cast.target);
            break;
        case EXPR_CALL:
            collect_fn_refs_expr(rc, e->as.call.callee);
            for (size_t i = 0u; i < e->as.call.arg_count; i++) {
                collect_fn_refs_expr(rc, e->as.call.args[i]);
            }
            break;
        case EXPR_BUILTIN_CALL:
            for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
                collect_fn_refs_expr(rc, e->as.builtin.args[i]);
            }
            break;
        case EXPR_BINARY:
            collect_fn_refs_expr(rc, e->as.binary.lhs);
            collect_fn_refs_expr(rc, e->as.binary.rhs);
            break;
        case EXPR_IF:
            collect_fn_refs_expr(rc, e->as.if_expr.cond);
            collect_fn_refs_expr(rc, e->as.if_expr.then_branch);
            collect_fn_refs_expr(rc, e->as.if_expr.else_branch);
            break;
        case EXPR_SWITCH:
            collect_fn_refs_expr(rc, e->as.switch_expr.cond);
            for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
                collect_fn_refs_expr(rc, e->as.switch_expr.arms[i].body);
            }
            break;
        case EXPR_BLOCK:
            for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
                collect_fn_refs_stmt(rc, e->as.block.stmts[i]);
            }
            break;
        case EXPR_AWAIT_SINGLE:
            collect_fn_refs_expr(rc, e->as.await_single.expr);
            break;
        case EXPR_AWAIT_ALL:
        case EXPR_AWAIT_ANY:
            for (size_t i = 0u; i < e->as.await_group.call_count; i++) {
                collect_fn_refs_expr(rc, e->as.await_group.calls[i]);
            }
            break;
    }
}

static void collect_fn_refs_stmt(FnRefCollector *rc, const CevStmt *st) {
    if (st == NULL) return;
    switch (st->kind) {
        case STMT_VAR:
            collect_fn_refs_expr(rc, st->as.var_decl.init);
            break;
        case STMT_DESTRUCT_VAR:
            collect_fn_refs_expr(rc, st->as.destruct_var.init);
            break;
        case STMT_ASSIGN:
            collect_fn_refs_expr(rc, st->as.assign.lhs);
            collect_fn_refs_expr(rc, st->as.assign.rhs);
            break;
        case STMT_RETURN:
            collect_fn_refs_expr(rc, st->as.ret.value);
            break;
        case STMT_DEFER:
            collect_fn_refs_stmt(rc, st->as.defer_stmt.stmt);
            break;
        case STMT_SPAWN:
            collect_fn_refs_expr(rc, st->as.spawn_stmt.call);
            break;
        case STMT_WHILE:
            collect_fn_refs_expr(rc, st->as.while_stmt.cond);
            collect_fn_refs_expr(rc, st->as.while_stmt.body);
            break;
        case STMT_BREAK:
            collect_fn_refs_expr(rc, st->as.brk.value);
            break;
        case STMT_CONTINUE:
            break;
        case STMT_EXPR:
            collect_fn_refs_expr(rc, st->as.expr_stmt.expr);
            break;
    }
}

static void run_reachability_pass(CevProgram *prog,
                                  CevArena *arena,
                                  CevDiagList *diags,
                                  bool whole_program_exe) {
    if (prog->fn_count == 0u) return;

    uint8_t *visited = cev_arena_alloc(arena, prog->fn_count * sizeof(uint8_t), 1u);
    size_t *queue = cev_arena_alloc(arena, prog->fn_count * sizeof(size_t), sizeof(void *));
    if (visited == NULL || queue == NULL) {
        diags->oom = true;
        return;
    }
    memset(visited, 0, prog->fn_count * sizeof(uint8_t));

    bool has_main = false;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        fn->fn_index = i;
        if (fn->pkg_id == 0u && cev_str_eq_cstr(fn->name, "main")) {
            has_main = true;
        }
    }
    bool prune_pub = whole_program_exe && has_main;

    size_t q_head = 0u;
    size_t q_tail = 0u;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        const CevFnDecl *fn = prog->fns[i];
        bool is_root = false;
        if (fn->pkg_id == 0u &&
            (cev_str_eq_cstr(fn->name, "main") || cev_str_eq_cstr(fn->name, "on_exit"))) {
            is_root = true;
        } else if (fn->is_extern && fn->body != NULL) {
            is_root = true;
        } else if (!prune_pub && fn->is_pub && fn->body != NULL) {
            is_root = true;
        }
        if (is_root && !visited[i]) {
            visited[i] = 1u;
            queue[q_tail++] = i;
        }
    }

    /* Seed functions referenced from global variable/constant initializers, then BFS. */
    FnRefCollector rc;
    rc.fn_count = prog->fn_count;
    rc.visited = visited;
    rc.queue = queue;
    rc.q_tail = &q_tail;
    for (size_t g = 0u; g < prog->global_count; g++) {
        if (prog->globals[g]->init != NULL) {
            collect_fn_refs_expr(&rc, prog->globals[g]->init);
        }
    }

    while (q_head < q_tail) {
        size_t cur = queue[q_head++];
        const CevFnDecl *fn = prog->fns[cur];
        if (fn->body == NULL) continue;
        collect_fn_refs_expr(&rc, fn->body);
    }

    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        fn->is_reachable = (visited[i] != 0u);
        if (fn->body != NULL && !fn->is_reachable &&
            fn->pkg_id == 0u && !fn->is_pub && !fn->is_extern) {
            if (fn->name.len == 0u || fn->name.ptr[0] != '_') {
                cev_diag_warningf(diags, fn->span,
                                  "unused private function '%.*s' (prefix with '_' to ignore)",
                                  (int)fn->name.len, fn->name.ptr);
            }
        }
    }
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

    /* Pass 0c: resolve struct fields & enum variants */
    for (size_t i = 0u; i < prog->struct_count; i++) {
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
    for (size_t i = 0u; i < prog->enum_count; i++) {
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

    /* Check recursive value cycles across structs and enums */
    for (size_t i = 0u; i < prog->struct_count; i++) {
        CevStructDecl *sd = prog->structs[i];
        const void *stack[64];
        for (size_t j = 0u; j < sd->field_count; j++) {
            if (contains_type_by_value(sd->fields[j].resolved_type, STY_STRUCT, sd, stack, 0u)) {
                cev_diag_errorf(diags, sd->fields[j].span,
                                "recursive struct '%.*s' by value is not allowed (use '.*')",
                                (int)sd->name.len, sd->name.ptr);
            }
        }
    }
    for (size_t i = 0u; i < prog->enum_count; i++) {
        CevEnumDecl *ed = prog->enums[i];
        const void *stack[64];
        for (size_t j = 0u; j < ed->variant_count; j++) {
            if (ed->variants[j].resolved_payload != NULL &&
                contains_type_by_value(ed->variants[j].resolved_payload, STY_ENUM, ed, stack, 0u)) {
                cev_diag_errorf(diags, ed->variants[j].span,
                                "recursive enum '%.*s' by value is not allowed (use '.*')",
                                (int)ed->name.len, ed->name.ptr);
            }
        }
    }

    /* Validate cumulative byte-size layouts for all acyclic structs and enums (P1-6) */
    if (diags->count == 0u) {
        for (size_t i = 0u; i < prog->struct_count; i++) {
            CevStructDecl *sd = prog->structs[i];
            SemaType tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.kind = STY_STRUCT;
            tmp.as.strct.decl = sd;
            uint64_t sz = 0u, al = 1u;
            if (!checked_type_layout(&tmp, &sz, &al)) {
                cev_diag_errorf(diags, sd->span,
                                "struct '%.*s' size overflows maximum object size",
                                (int)sd->name.len, sd->name.ptr);
            }
        }
        for (size_t i = 0u; i < prog->enum_count; i++) {
            CevEnumDecl *ed = prog->enums[i];
            if (ed->is_result) continue;
            SemaType tmp;
            memset(&tmp, 0, sizeof(tmp));
            tmp.kind = STY_ENUM;
            tmp.as.enm.decl = ed;
            uint64_t sz = 0u, al = 1u;
            if (!checked_type_layout(&tmp, &sz, &al)) {
                cev_diag_errorf(diags, ed->span,
                                "enum '%.*s' size overflows maximum object size",
                                (int)ed->name.len, ed->name.ptr);
            }
        }
    }

    /* Pass 1: register all function signatures & check duplicate names */
    const CevFnDecl *main_fn = NULL;
    const CevFnDecl *on_exit_fn = NULL;
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        s.cur_pkg_id = fn->pkg_id;
        s.cur_file_id = fn->file_id;
        for (size_t j = 0u; j < i; j++) {
            if (prog->fns[j]->pkg_id == fn->pkg_id &&
                cev_str_eq(prog->fns[j]->name, fn->name)) {
                cev_diag_errorf_note(diags, fn->span, prog->fns[j]->span,
                                     "previous function declaration here",
                                     "duplicate function '%.*s'",
                                     (int)fn->name.len, fn->name.ptr);
            }
        }
        fn->resolved_ret_type = resolve_type(&s, fn->return_type);
        if (fn->is_extern && fn->resolved_ret_type != NULL) {
            check_c_abi_type(&s, fn->resolved_ret_type, true,
                             fn->return_type != NULL ? fn->return_type->span : fn->span);
        }
        for (size_t k = 0u; k < fn->param_count; k++) {
            fn->params[k].resolved_type = resolve_type(&s, fn->params[k].type);
            if (fn->params[k].resolved_type != NULL &&
                fn->params[k].resolved_type->kind == STY_VOID) {
                cev_diag_errorf(diags, fn->params[k].span, "parameter cannot have type 'void'");
            } else if (fn->is_extern && fn->params[k].resolved_type != NULL) {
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
        if (cev_str_eq_cstr(fn->name, "main") || cev_str_eq_cstr(fn->name, "on_exit")) {
            bool is_main_name = cev_str_eq_cstr(fn->name, "main");
            if (fn->is_extern) {
                cev_diag_errorf(diags, fn->span,
                                "%s '%.*s' cannot be declared 'extern'",
                                is_main_name ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (fn->is_pub) {
                cev_diag_errorf(diags, fn->span,
                                "%s '%.*s' cannot be declared 'pub'",
                                is_main_name ? "entry function" : "lifecycle hook",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (!is_main_name && fn->pkg_id != 0u) {
                cev_diag_errorf(diags, fn->span,
                                "lifecycle hook 'on_exit' is only allowed in the root executable package");
            }
        }
        if (s.runtime_mode == CEV_RT_NONE) {
            if (!fn->is_sync) {
                cev_diag_errorf(
                    diags, fn->span,
                    "async function '%.*s' is not allowed with '--runtime=none' / '--freestanding' (declare as 'sync fn')",
                    (int)fn->name.len, fn->name.ptr);
            }
            if (cev_str_eq_cstr(fn->name, "on_exit")) {
                cev_diag_errorf(
                    diags, fn->span,
                    "lifecycle hook 'on_exit' is not allowed with '--runtime=none' / '--freestanding'");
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

    /* Pass 1b: register and validate top-level global declarations */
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
            }
        }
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
                    }
                }
            }
        }
        gd->resolved_type = ann;
        if (ann != NULL) {
            SemaType *pt = make_type(&s, STY_PTR);
            if (pt == NULL) return false;
            pt->as.ptr.inner = ann;
            gd->ptr_type = pt;
        }
    }

    /* Pass 2: check function bodies */
    for (size_t i = 0u; i < prog->fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (fn->resolved_ret_type == NULL || (fn->is_extern && fn->body == NULL)) continue;
        s.cur_pkg_id = fn->pkg_id;
        s.cur_file_id = fn->file_id;
        s.cur_fn = fn;
        s.cur_ret_type = fn->resolved_ret_type;
        s.local_ptr_taint = NULL;
        s.local_ptr_taint_cap = 0u;
        s.local_aliases = NULL;
        s.local_aliases_cap = 0u;
        size_t fn_diags_before = diags->count;
        if (!push_scope(&s)) return false;
        for (size_t k = 0u; k < fn->param_count; k++) {
            if (fn->params[k].resolved_type != NULL) {
                declare_var(&s, fn->params[k].name, fn->params[k].resolved_type,
                            false, fn->params[k].span, &fn->params[k].local_id);
                if (type_may_contain_ptr(fn->params[k].resolved_type)) {
                    mark_local_ptr_taint(&s, fn->params[k].local_id, CEV_TAINT_PARAM);
                }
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
            if (fn->resolved_ret_type->kind != STY_VOID && !block_always_returns(fn->body)) {
                cev_diag_errorf(diags, fn->span,
                                "non-void function '%.*s' may exit without returning a value",
                                (int)fn->name.len, fn->name.ptr);
            }
            if (diags->count == fn_diags_before && !diags->oom) {
                run_fn_escape_fixpoint(&s, fn);
            }
        }
        pop_scope(&s);
        s.cur_fn = NULL;
    }

    if (diags->error_count != 0u || diags->oom) {
        return false;
    }

    /* Pass 3: bottom-up call-graph coloring & static transitive cost analysis (K = 256) */
    run_coloring_pass(prog, arena, diags);
    /* Pass 3b: static sync-spawn purity propagation for exported C callbacks & on_exit */
    run_sync_spawn_purity_pass(prog, arena, diags);
    if (diags->error_count != 0u || diags->oom) {
        return false;
    }
    /* Pass 3c: whole-unit function reachability DCE & unused private function warnings */
    run_reachability_pass(prog, arena, diags, whole_program_exe);
    return diags->error_count == 0u && !diags->oom;
}
