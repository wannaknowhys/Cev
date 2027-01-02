#include "sema.h"
#include "sema_internal.h"
#include "sema_c_abi.h"
#include "sema_escape.h"
#include "sema_pattern.h"
#include "sema_callgraph.h"
#include "comptime.h"
#include "mir.h"
#include "num_lit.h"
#include "type_layout.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "sema_state.h"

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

static SemaType *without_const(Sema *s, SemaType *t) {
    if (t == NULL || !t->is_const) return t;
    SemaType *copy = cev_arena_alloc(s->arena, sizeof(SemaType), sizeof(void *));
    if (copy == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    *copy = *t;
    copy->is_const = false;
    return copy;
}

CevOwnership cev_type_ownership(const SemaType *t) {
    if (t == NULL) return CEV_OWN_COPYABLE;
    switch (t->kind) {
    case STY_STRUCT: {
        CevStructDecl *sd = t->as.strct.decl;
        if (sd == NULL) return CEV_OWN_COPYABLE;
        if (sd->own_state == 2u) return sd->effective_ownership;
        if (sd->own_state == 1u) return sd->declared_ownership;
        sd->own_state = 1u;
        CevOwnership own = sd->declared_ownership;
        bool all_ready = true;
        for (size_t i = 0u; i < sd->field_count; i++) {
            if (sd->fields[i].resolved_type == NULL) {
                all_ready = false;
                continue;
            }
            CevOwnership fo = cev_type_ownership(sd->fields[i].resolved_type);
            if (fo > own) own = fo;
        }
        if (all_ready) {
            sd->effective_ownership = own;
            sd->own_state = 2u;
        } else {
            sd->own_state = 0u;
        }
        return own;
    }
    case STY_ENUM: {
        CevEnumDecl *ed = t->as.enm.decl;
        if (ed == NULL) return CEV_OWN_COPYABLE;
        if (ed->own_state == 2u) return ed->effective_ownership;
        if (ed->own_state == 1u) return ed->declared_ownership;
        ed->own_state = 1u;
        CevOwnership own = ed->declared_ownership;
        bool all_ready = true;
        if (ed->is_result) {
            CevOwnership oko = cev_type_ownership(ed->result_ok_type);
            CevOwnership ero = cev_type_ownership(ed->result_err_type);
            if (oko > own) own = oko;
            if (ero > own) own = ero;
        } else {
            for (size_t i = 0u; i < ed->variant_count; i++) {
                if (ed->variants[i].payload_type != NULL &&
                    ed->variants[i].resolved_payload == NULL) {
                    all_ready = false;
                    continue;
                }
                if (ed->variants[i].resolved_payload != NULL) {
                    CevOwnership vo = cev_type_ownership(ed->variants[i].resolved_payload);
                    if (vo > own) own = vo;
                }
            }
        }
        if (all_ready) {
            ed->effective_ownership = own;
            ed->own_state = 2u;
        } else {
            ed->own_state = 0u;
        }
        return own;
    }
    case STY_TUPLE: {
        CevOwnership own = CEV_OWN_COPYABLE;
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            CevOwnership eo = cev_type_ownership(t->as.tuple.elems[i]);
            if (eo > own) own = eo;
        }
        return own;
    }
    case STY_ARRAY:
        return cev_type_ownership(t->as.array.elem);
    case STY_OPT:
        return cev_type_ownership(t->as.opt.inner);
    default:
        return CEV_OWN_COPYABLE;
    }
}

static bool sema_check_opaque_struct(Sema *s, const CevStructDecl *sd, CevSpan span, const char *action) {
    if (sd == NULL || !sd->is_opaque || sd->pkg_id == s->cur_pkg_id) {
        return true;
    }
    cev_diag_errorf(s->diags, span,
                    "cannot %s opaque struct '%.*s' outside its defining package",
                    action, (int)sd->name.len, sd->name.ptr);
    return false;
}

static bool sema_check_opaque_enum(Sema *s, const CevEnumDecl *ed, CevSpan span, const char *action) {
    if (ed == NULL || !ed->is_opaque || ed->pkg_id == s->cur_pkg_id) {
        return true;
    }
    cev_diag_errorf(s->diags, span,
                    "cannot %s opaque enum '%.*s' outside its defining package",
                    action, (int)ed->name.len, ed->name.ptr);
    return false;
}

static void init_builtin_ownership_enum(Sema *s) {
    if (s->prog == NULL) return;
    if (s->prog->builtin_ownership_enum != NULL) return;
    CevEnumDecl *ed = cev_arena_alloc(s->arena, sizeof(CevEnumDecl), sizeof(void *));
    CevEnumVariant *vars = cev_arena_alloc(s->arena, 3u * sizeof(CevEnumVariant), sizeof(void *));
    if (ed == NULL || vars == NULL) {
        s->diags->oom = true;
        return;
    }
    memset(ed, 0, sizeof(*ed));
    memset(vars, 0, 3u * sizeof(CevEnumVariant));
    ed->name = cev_str_from("Ownership", 9u);
    ed->link_name = cev_str_from("__cev_builtin_Ownership", 23u);
    ed->is_pub = true;
    ed->resolved_tag_type = s->ty_u8;
    ed->variants = vars;
    ed->variant_count = 3u;
    ed->has_payload = false;
    ed->layout_state = 2u;
    ed->layout_size = 1u;
    ed->layout_align = 1u;

    static const char *const names[3] = { "Copyable", "NonCopyable", "MustConsume" };
    for (size_t i = 0u; i < 3u; i++) {
        vars[i].name = cev_str_from(names[i], strlen(names[i]));
        vars[i].tag_signed = (int64_t)i;
        vars[i].tag_unsigned = (uint64_t)i;
    }
    SemaType *et = make_type(s, STY_ENUM);
    if (et == NULL) return;
    et->as.enm.decl = ed;
    ed->resolved_type = et;
    s->prog->builtin_ownership_enum = ed;
}

static void init_builtin_types(Sema *s) {
    s->ty_void = make_type(s, STY_VOID);
    s->ty_anyopaque = make_type(s, STY_ANYOPAQUE);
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
    s->ty_error = make_type(s, STY_ERROR);
    s->ty_untyped_int = make_type(s, STY_UNTYPED_INT);
    s->ty_untyped_char = make_type(s, STY_UNTYPED_CHAR);
    s->ty_untyped_float = make_type(s, STY_UNTYPED_FLOAT);
    s->ty_null = make_type(s, STY_NULL);
    s->ty_untyped_dot_variant = make_type(s, STY_UNTYPED_DOT_VARIANT);
    s->ty_untyped_empty_slice = make_type(s, STY_UNTYPED_EMPTY_SLICE);
    init_builtin_ownership_enum(s);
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
    case STY_ANYOPAQUE: n = snprintf(buf + *pos, cap - *pos, "anyopaque"); break;
    case STY_BOOL: n = snprintf(buf + *pos, cap - *pos, "bool"); break;
    case STY_STR: n = snprintf(buf + *pos, cap - *pos, "str"); break;
    case STY_TYPE: n = snprintf(buf + *pos, cap - *pos, "type"); break;
    case STY_ERROR: n = snprintf(buf + *pos, cap - *pos, "<error>"); break;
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
    case STY_ANYOPAQUE:
    case STY_BOOL:
    case STY_STR:
    case STY_TYPE:
    case STY_ERROR:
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
    return cev_sema_ct_push_scope_ptr(s, &s->sema_ct_scope);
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
    cev_sema_ct_pop_scope_ptr(&s->sema_ct_scope);
}

static SemaType *make_fn_decl_type(Sema *s, CevFnDecl *fn) {
    SemaType *ft = make_type(s, STY_FN);
    if (ft == NULL) return NULL;
    ft->as.fn.is_sync = fn->is_sync;
    ft->as.fn.is_extern = fn->is_extern;
    ft->as.fn.is_c_variadic = fn->is_c_variadic;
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
        if (cev_type_ownership(type) > CEV_OWN_COPYABLE ||
            (type != NULL && type->kind == STY_PTR && cev_type_ownership(type->as.ptr.inner) > CEV_OWN_COPYABLE) ||
            (type != NULL && type->kind == STY_SLICE && cev_type_ownership(type->as.slice.elem) > CEV_OWN_COPYABLE)) {
            s->cur_fn->uses_ownership_check = true;
        }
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
    CevEnumDecl *ed = resolve_enum_name_in_pkg(s, s->cur_pkg_id, name, false, (CevSpan){0, 0, 0, 0, 0}, NULL);
    if (ed == NULL && s->prog->builtin_ownership_enum != NULL &&
        cev_str_eq_cstr(name, "Ownership")) {
        return s->prog->builtin_ownership_enum;
    }
    return ed;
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
    return cev_str_eq_cstr(n, "void") || cev_str_eq_cstr(n, "anyopaque") ||
           cev_str_eq_cstr(n, "bool") ||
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
    if (inner->kind == STY_ANYOPAQUE) {
        cev_diag_errorf(s->diags, span,
                        "optional '?anyopaque' is not allowed; use '?.* anyopaque'");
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
    if (ok_ty->kind == STY_ANYOPAQUE) {
        cev_diag_errorf(s->diags, ok_span,
                        "error union success type cannot be opaque type 'anyopaque'; use '.* anyopaque'");
        return NULL;
    }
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
            CtLocal *lv = cev_sema_ct_lookup_var(s->ct_ctx->scope, n);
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
        if (s->sema_ct_scope != NULL) {
            CtLocal *lv = cev_sema_ct_lookup_var(s->sema_ct_scope, n);
            if (lv != NULL && lv->lit_subst == NULL && lv->val.kind == CTV_TYPE &&
                lv->val.type_val != NULL) {
                return lv->val.type_val;
            }
        }
        if (cev_str_eq_cstr(n, "void")) return s->ty_void;
        if (cev_str_eq_cstr(n, "anyopaque")) return s->ty_anyopaque;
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
        if (s->prog->builtin_ownership_enum != NULL &&
            cev_str_eq_cstr(n, "Ownership")) {
            return s->prog->builtin_ownership_enum->resolved_type;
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
        if (!cev_sema_eval_comptime_fn_call(s, fn, t->as.call.args, t->as.call.arg_count, t->span, &res)) {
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
            if (elem->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(s->diags, t->span,
                                "slice element cannot be opaque type 'anyopaque'; use '.* anyopaque'");
                return NULL;
            }
            SemaType *sl = make_type(s, STY_SLICE);
            if (sl == NULL) return NULL;
            sl->as.slice.elem = elem;
            return sl;
        }
        uint64_t len = 0u;
        if (!cev_sema_eval_comptime_usize(s, t->as.array.len_expr, &len)) {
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
        if (elem->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags, t->span,
                            "array element cannot be opaque type 'anyopaque'; use '.* anyopaque'");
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
                if (pt->kind == STY_ANYOPAQUE) {
                    cev_diag_errorf(s->diags, t->as.fn_type.param_types[i]->span,
                                    "function parameter cannot have opaque type 'anyopaque'; use '.* anyopaque'");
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
        if (ft->as.fn.ret_type->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags,
                            t->as.fn_type.ret_type != NULL ? t->as.fn_type.ret_type->span : t->span,
                            "function return type cannot be opaque type 'anyopaque'; use '.* anyopaque'");
            return NULL;
        }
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
        if (rt->as.reentrant.qe_type->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags, t->as.reentrant_type.qe_type->span,
                            "reentrant queue element cannot have opaque type 'anyopaque'; use '.* anyopaque'");
            s->allow_type_type = saved_allow;
            return NULL;
        }
        rt->as.reentrant.reply_type = (t->as.reentrant_type.reply_type != NULL)
                                          ? resolve_type(s, t->as.reentrant_type.reply_type)
                                          : s->ty_void;
        s->allow_type_type = saved_allow;
        if (rt->as.reentrant.reply_type == NULL) return NULL;
        if (rt->as.reentrant.reply_type->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags, t->as.reentrant_type.reply_type->span,
                            "reentrant reply type cannot have opaque type 'anyopaque'; use '.* anyopaque'");
            return NULL;
        }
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
            if (elems[i]->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(s->diags, t->as.tuple.elems[i]->span,
                                "tuple element cannot have opaque type 'anyopaque'; use '.* anyopaque'");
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
    if (t != NULL && cev_type_ownership(t) > CEV_OWN_COPYABLE) {
        cev_diag_errorf(s->diags, span,
                        "noncopyable type '%s' cannot be passed or returned by value across 'extern' boundary (use '.*')",
                        type_str(s, t));
        return false;
    }
    return cev_sema_check_c_abi_type(s->arena, s->diags, t, allow_void, span);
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

/* Coerce `e` to `target`. On failure, emits a precise diagnostic; callers must not emit a second error. */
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
            if (!sema_check_opaque_enum(s, ed, e->span, "construct variant of")) return false;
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

static bool stmt_always_exits(const CevStmt *st) {
    if (st == NULL) return false;
    if (st->kind == STMT_RETURN || st->kind == STMT_BREAK || st->kind == STMT_CONTINUE) {
        return true;
    }
    if (st->kind == STMT_EXPR && st->as.expr_stmt.expr != NULL) {
        return expr_diverges_from_arm(st->as.expr_stmt.expr);
    }
    return false;
}

static bool block_always_exits(const CevExpr *block) {
    if (block == NULL || block->kind != EXPR_BLOCK) return false;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        if (stmt_always_exits(block->as.block.stmts[i])) {
            return true;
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

static bool check_stmt_seq_item(Sema *s, CevStmt *st, bool *terminated, bool *warned) {
    if (*terminated && !*warned && s->poly_inst_depth == 0u) {
        cev_diag_warningf(s->diags, st->span, "unreachable statement");
        *warned = true;
    }
    bool pre_was_branch = (st->kind == STMT_EXPR && st->as.expr_stmt.expr != NULL &&
                           (st->as.expr_stmt.expr->kind == EXPR_IF ||
                            st->as.expr_stmt.expr->kind == EXPR_SWITCH));
    CevExprKind pre_ek = pre_was_branch ? st->as.expr_stmt.expr->kind : EXPR_BLOCK;
    if (!check_stmt(s, st)) {
        return false;
    }
    if (!*terminated) {
        bool ct_folded = (pre_was_branch && st->kind == STMT_EXPR &&
                          st->as.expr_stmt.expr != NULL &&
                          st->as.expr_stmt.expr->kind != pre_ek);
        if (!ct_folded && stmt_always_exits(st)) {
            *terminated = true;
        }
    }
    return true;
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
    bool terminated = false;
    bool warned_unreachable = false;
    for (size_t i = 0u; i < block->as.block.stmt_count; i++) {
        if (!check_stmt_seq_item(s, block->as.block.stmts[i], &terminated, &warned_unreachable)) {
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

typedef struct {
    CevSwitchPat **leaf_pats;
    size_t count;
    size_t cap;
} PatBindList;

static bool pat_bind_list_push(Sema *s, PatBindList *list, CevSwitchPat *leaf) {
    for (size_t i = 0u; i < list->count; i++) {
        if (cev_str_eq(list->leaf_pats[i]->bind_name, leaf->bind_name)) {
            cev_diag_errorf_note(s->diags, leaf->bind_span, list->leaf_pats[i]->bind_span,
                                 "previous binding here",
                                 "duplicate binding '%.*s' in switch pattern",
                                 (int)leaf->bind_name.len, leaf->bind_name.ptr);
            return false;
        }
    }
    if (list->count == list->cap) {
        size_t ncap = list->cap == 0u ? 4u : list->cap * 2u;
        CevSwitchPat **nl = cev_arena_alloc(s->arena, ncap * sizeof(CevSwitchPat *), sizeof(void *));
        if (nl == NULL) {
            s->diags->oom = true;
            return false;
        }
        if (list->count > 0u) memcpy(nl, list->leaf_pats, list->count * sizeof(CevSwitchPat *));
        list->leaf_pats = nl;
        list->cap = ncap;
    }
    list->leaf_pats[list->count++] = leaf;
    return true;
}

static bool resolve_switch_const_int(Sema *s,
                                     CevExpr *expr,
                                     SemaType *int_ty,
                                     int64_t *out_s,
                                     uint64_t *out_u) {
    if (expr == NULL) return false;
    if (expr->kind == EXPR_INT || expr->kind == EXPR_CHAR) {
        if (check_expr(s, expr) == NULL) return false;
        if (!coerce_expr(s, expr, int_ty)) return false;
        if (!extract_int_pat_value(expr, int_ty, out_s, out_u)) {
            cev_diag_errorf(s->diags, expr->span, "invalid integer constant in switch case");
            return false;
        }
        return true;
    }
    /* Compile-time const identifier or pkg.CONST */
    CtVal cv;
    if (!cev_sema_ct_try_eval_expr(s, expr, &cv) || cv.kind != CTV_INT) {
        /* Reject enum variant ranges or runtime variables with a clear message. */
        if (expr->kind == EXPR_POSTFIX_FIELD && expr->as.field.target != NULL &&
            expr->as.field.target->kind == EXPR_IDENT) {
            CevEnumDecl *ed = resolve_enum_name(s, expr->as.field.target->as.ident.name);
            if (ed != NULL) {
                cev_diag_errorf(s->diags, expr->span,
                                "enum variant ranges are not allowed in switch case patterns");
                return false;
            }
        }
        cev_diag_errorf(s->diags, expr->span,
                        "switch case must be a compile-time integer or character constant");
        return false;
    }
    if (cv.ty != NULL && cv.ty->kind == STY_INT && !same_base_type(cv.ty, int_ty, false)) {
        cev_diag_errorf(s->diags, expr->span,
                        "switch case constant type '%s' does not match target type '%s'",
                        type_str(s, cv.ty), type_str(s, int_ty));
        return false;
    }
    int64_t min_s = 0;
    int64_t max_s = 0;
    uint64_t max_u = 0u;
    int_type_bounds(int_ty, &min_s, &max_s, &max_u);
    if (int_ty->as.int_ty.is_signed) {
        int64_t sv = cv.is_signed ? cv.i64 : (int64_t)cv.u64;
        if ((!cv.is_signed && cv.u64 > (uint64_t)max_s) || sv < min_s || sv > max_s) {
            cev_diag_errorf(s->diags, expr->span,
                            "switch case constant out of range for '%s'", type_str(s, int_ty));
            return false;
        }
        *out_s = sv;
        *out_u = (uint64_t)sv;
    } else {
        if (cv.is_signed && cv.i64 < 0) {
            cev_diag_errorf(s->diags, expr->span,
                            "negative switch case constant out of range for unsigned '%s'",
                            type_str(s, int_ty));
            return false;
        }
        uint64_t uv = cv.is_signed ? (uint64_t)cv.i64 : cv.u64;
        if (uv > max_u) {
            cev_diag_errorf(s->diags, expr->span,
                            "switch case constant out of range for '%s'", type_str(s, int_ty));
            return false;
        }
        *out_s = (int64_t)uv;
        *out_u = uv;
    }
    return true;
}

static bool resolve_switch_const_bool(Sema *s, CevExpr *expr, bool *out_b) {
    if (expr == NULL) return false;
    if (expr->kind == EXPR_BOOL) {
        *out_b = expr->as.bool_lit.value;
        return true;
    }
    CtVal cv;
    if (!cev_sema_ct_try_eval_expr(s, expr, &cv) || cv.kind != CTV_BOOL) {
        cev_diag_errorf(s->diags, expr->span,
                        "switch case on 'bool' must be 'true', 'false', or a compile-time 'bool' constant");
        return false;
    }
    *out_b = cv.bval;
    return true;
}

bool cev_sema_validate_explicit_align(Sema *s, uint64_t val, CevSpan span) {
    if (val == 0u || (val & (val - 1u)) != 0u) {
        cev_diag_errorf(s->diags, span,
                        "struct 'align(%llu)' must be a power of 2",
                        (unsigned long long)val);
        return false;
    }
    if (val > (uint64_t)CEV_MAX_STRUCT_ALIGN) {
        cev_diag_errorf(s->diags, span,
                        "struct 'align(%llu)' exceeds maximum supported alignment (%u)",
                        (unsigned long long)val, (unsigned)CEV_MAX_STRUCT_ALIGN);
        return false;
    }
    return true;
}

static uint64_t sema_type_align(Sema *s, const SemaType *ty) {
    if (ty == NULL) return 1u;
    CevTypeLayout lo = { 0u, 1u };
    if (cev_type_layout(ty, &s->arena->allocator, &lo) != CEV_LAYOUT_OK) {
        return 1u;
    }
    return lo.align > 0u ? lo.align : 1u;
}

static uint64_t combine_guaranteed_align(uint64_t base_align, uint64_t off) {
    if (base_align == 0u) base_align = 1u;
    if (off == 0u) return base_align;
    uint64_t lb = off & (0u - off);
    return lb < base_align ? lb : base_align;
}

static uint64_t compute_lvalue_guaranteed_align(Sema *s, const CevExpr *e) {
    if (e == NULL || e->sema_type == NULL) return 1u;
    switch (e->kind) {
    case EXPR_IDENT:
    case EXPR_POSTFIX_DEREF:
        return sema_type_align(s, e->sema_type);
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.is_pkg_global) {
            return sema_type_align(s, e->sema_type);
        }
        const CevExpr *base = e->as.field.target;
        if (base != NULL && base->sema_type != NULL && base->sema_type->kind == STY_STRUCT) {
            const CevStructDecl *sd = base->sema_type->as.strct.decl;
            if (sd != NULL) {
                uint64_t base_al = compute_lvalue_guaranteed_align(s, base);
                for (size_t fi = 0u; fi < sd->field_count; fi++) {
                    if (cev_str_eq(sd->fields[fi].name, e->as.field.field)) {
                        uint64_t off = cev_struct_field_offset(sd, fi);
                        return combine_guaranteed_align(base_al, off);
                    }
                }
            }
        }
        return sema_type_align(s, e->sema_type);
    }
    case EXPR_POSTFIX_TUPLE_INDEX: {
        const CevExpr *base = e->as.tuple_index.target;
        if (base != NULL && base->sema_type != NULL && base->sema_type->kind == STY_TUPLE) {
            uint64_t base_al = compute_lvalue_guaranteed_align(s, base);
            uint64_t off = cev_tuple_elem_offset(base->sema_type, e->as.tuple_index.index);
            return combine_guaranteed_align(base_al, off);
        }
        return sema_type_align(s, e->sema_type);
    }
    case EXPR_POSTFIX_INDEX: {
        const CevExpr *base = e->as.index.target;
        if (base != NULL && base->sema_type != NULL && base->sema_type->kind == STY_ARRAY) {
            uint64_t base_al = compute_lvalue_guaranteed_align(s, base);
            CevTypeLayout elo = { 0u, 1u };
            if (cev_type_layout(base->sema_type->as.array.elem, &s->arena->allocator, &elo) == CEV_LAYOUT_OK) {
                uint64_t al = elo.align > 0u ? elo.align : 1u;
                uint64_t stride = (elo.size + (al - 1u)) & ~(al - 1u);
                return combine_guaranteed_align(base_al, stride);
            }
            return base_al;
        }
        return sema_type_align(s, e->sema_type);
    }
    default:
        return sema_type_align(s, e->sema_type);
    }
}

static bool check_lvalue_aligned_for_ptr(Sema *s,
                                         const CevExpr *target,
                                         const SemaType *pointee_ty,
                                         CevSpan span,
                                         const char *op_desc) {
    uint64_t req = sema_type_align(s, pointee_ty);
    if (req <= 1u) return true;
    uint64_t guar = compute_lvalue_guaranteed_align(s, target);
    if (guar < req) {
        cev_diag_errorf(s->diags, span,
                        "cannot %s of unaligned packed field of type '%s' "
                        "(guaranteed alignment %llu < required %llu); copy to a local variable first",
                        op_desc, type_str(s, pointee_ty),
                        (unsigned long long)guar, (unsigned long long)req);
        return false;
    }
    return true;
}

static bool check_switch_pat_rec(Sema *s,
                                 CevSwitchPat *pat,
                                 SemaType *target_ty,
                                 CevExpr *root_cond,
                                 bool target_is_ptr,
                                 bool can_take_ptr,
                                 bool root_is_mut,
                                 uint64_t cur_guaranteed_align,
                                 bool is_top_level,
                                 PatBindList *binds,
                                 bool *out_needs_matrix) {
    if (pat == NULL || target_ty == NULL) return false;

    /* Disambiguate 2-segment a.b on int/bool target as package-qualified compile-time const. */
    if (pat->kind == SPAT_ENUM_VARIANT && pat->has_type_name &&
        pat->pkg_alias.len == 0u && pat->payload_pat == NULL &&
        (target_ty->kind == STY_INT || target_ty->kind == STY_BOOL)) {
        CevExpr *base = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        CevExpr *fe = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        if (base == NULL || fe == NULL) { s->diags->oom = true; return false; }
        memset(base, 0, sizeof(*base));
        memset(fe, 0, sizeof(*fe));
        base->kind = EXPR_IDENT;
        base->span = pat->span;
        base->as.ident.name = pat->type_name;
        fe->kind = EXPR_POSTFIX_FIELD;
        fe->span = pat->span;
        fe->as.field.target = base;
        fe->as.field.field = pat->variant_name;
        pat->kind = SPAT_EXPR;
        pat->lit_expr = fe;
    }

    /* Disambiguate bare IDENT inside nested pattern matching a same-pkg global const on int/bool. */
    if (pat->kind == SPAT_BIND && pat->bind_kind == SBIND_VAL &&
        (target_ty->kind == STY_INT || target_ty->kind == STY_BOOL)) {
        CevGlobalDecl *gd = lookup_global(s, pat->bind_name);
        if (gd != NULL && gd->is_const) {
            CevExpr *ie = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
            if (ie == NULL) { s->diags->oom = true; return false; }
            memset(ie, 0, sizeof(*ie));
            ie->kind = EXPR_IDENT;
            ie->span = pat->span;
            ie->as.ident.name = pat->bind_name;
            pat->kind = SPAT_EXPR;
            pat->lit_expr = ie;
            pat->bind_kind = SBIND_NONE;
        }
    }

    if (pat->kind == SPAT_WILDCARD) {
        if (is_top_level) *out_needs_matrix = true;
        return true;
    }

    if (pat->kind == SPAT_BIND) {
        if (is_top_level) *out_needs_matrix = true;
        if (pat->bind_kind == SBIND_PTR && target_is_ptr) {
            cev_diag_errorf(s->diags, pat->bind_span,
                            "switch target is already a pointer; write '%.*s' without '.&'",
                            (int)pat->bind_name.len, pat->bind_name.ptr);
            return false;
        }
        if (pat->bind_kind == SBIND_PTR) {
            if (!can_take_ptr) {
                cev_diag_errorf(s->diags, pat->bind_span,
                                "cannot take pointer binding '.&' on non-lvalue switch target");
                return false;
            }
            uint64_t req = sema_type_align(s, target_ty);
            if (req > 1u && cur_guaranteed_align < req) {
                cev_diag_errorf(s->diags, pat->bind_span,
                                "cannot take pointer binding '.&' of unaligned packed field/payload of type '%s' "
                                "(guaranteed alignment %llu < required %llu); copy to a local variable first",
                                type_str(s, target_ty),
                                (unsigned long long)cur_guaranteed_align,
                                (unsigned long long)req);
                return false;
            }
            mark_lvalue_root_addr_taken(s, root_cond);
            bool mut = root_is_mut && !target_ty->is_const;
            SemaType *ptr_ty = make_type(s, STY_PTR);
            if (ptr_ty == NULL) return false;
            ptr_ty->as.ptr.inner = mut ? target_ty : with_const(s, target_ty);
            if (ptr_ty->as.ptr.inner == NULL) return false;
            pat->resolved_bind_type = ptr_ty;
        } else if (target_is_ptr) {
            bool mut = root_is_mut && !target_ty->is_const;
            SemaType *ptr_ty = make_type(s, STY_PTR);
            if (ptr_ty == NULL) return false;
            ptr_ty->as.ptr.inner = mut ? target_ty : with_const(s, target_ty);
            if (ptr_ty->as.ptr.inner == NULL) return false;
            pat->resolved_bind_type = ptr_ty;
        } else {
            pat->resolved_bind_type = with_const(s, target_ty);
            if (pat->resolved_bind_type == NULL) return false;
        }
        return pat_bind_list_push(s, binds, pat);
    }

    if (pat->kind == SPAT_TUPLE) {
        *out_needs_matrix = true;
        if (target_ty->kind == STY_VOID) {
            if (pat->elem_count != 0u) {
                cev_diag_errorf(s->diags, pat->span,
                                "expected empty tuple pattern '()' for 'void'/'()' target");
                return false;
            }
            return true;
        }
        if (target_ty->kind != STY_TUPLE) {
            cev_diag_errorf(s->diags, pat->span,
                            "tuple pattern cannot match non-tuple type '%s'",
                            type_str(s, target_ty));
            return false;
        }
        if (pat->elem_count != target_ty->as.tuple.elem_count) {
            cev_diag_errorf(s->diags, pat->span,
                            "tuple pattern length (%zu) does not match target tuple length (%zu)",
                            pat->elem_count, target_ty->as.tuple.elem_count);
            return false;
        }
        for (size_t i = 0u; i < pat->elem_count; i++) {
            bool elem_mut = root_is_mut && !target_ty->is_const;
            uint64_t elem_off = cev_tuple_elem_offset(target_ty, i);
            uint64_t elem_al = combine_guaranteed_align(cur_guaranteed_align, elem_off);
            if (!check_switch_pat_rec(s, &pat->elems[i], target_ty->as.tuple.elems[i],
                                      root_cond, target_is_ptr, can_take_ptr, elem_mut,
                                      elem_al, false, binds, out_needs_matrix)) {
                return false;
            }
        }
        return true;
    }

    if (pat->kind == SPAT_NULL) {
        if (target_ty->kind != STY_OPT) {
            cev_diag_errorf(s->diags, pat->span,
                            "'null' pattern is only valid when matching an optional '?T', got '%s'",
                            type_str(s, target_ty));
            return false;
        }
        return true;
    }

    if (pat->kind == SPAT_RANGE) {
        *out_needs_matrix = true;
        if (target_ty->kind == STY_ENUM) {
            cev_diag_errorf(s->diags, pat->span,
                            "enum variant ranges are not allowed in switch case patterns");
            return false;
        }
        if (target_ty->kind != STY_INT) {
            cev_diag_errorf(s->diags, pat->span,
                            "range pattern is only allowed on integer types, got '%s'",
                            type_str(s, target_ty));
            return false;
        }
        uint64_t dom_lo = 0u;
        uint64_t dom_hi = 0u;
        cev_pat_int_domain_keys(target_ty, &dom_lo, &dom_hi);
        bool is_s = target_ty->as.int_ty.is_signed;

        uint64_t lo_key = dom_lo;
        uint64_t hi_key = dom_hi;
        if (pat->range_lo != NULL) {
            int64_t ls = 0;
            uint64_t lu = 0u;
            if (!resolve_switch_const_int(s, pat->range_lo, target_ty, &ls, &lu)) return false;
            lo_key = is_s ? cev_pat_int_key_signed(ls) : cev_pat_int_key_unsigned(lu);
        }
        if (pat->range_hi != NULL) {
            int64_t hs = 0;
            uint64_t hu = 0u;
            if (!resolve_switch_const_int(s, pat->range_hi, target_ty, &hs, &hu)) return false;
            uint64_t raw_hi = is_s ? cev_pat_int_key_signed(hs) : cev_pat_int_key_unsigned(hu);
            if (!pat->range_inclusive) {
                if (raw_hi <= dom_lo) {
                    cev_diag_errorf(s->diags, pat->span,
                                    "empty range in switch case pattern");
                    return false;
                }
                hi_key = raw_hi - 1u;
            } else {
                hi_key = raw_hi;
            }
        }
        if (lo_key > hi_key) {
            cev_diag_errorf(s->diags, pat->span,
                            "empty range in switch case pattern (lower bound exceeds upper bound)");
            return false;
        }
        pat->range_is_signed = is_s;
        pat->range_lo_key = lo_key;
        pat->range_hi_key = hi_key;
        if (is_s) {
            pat->range_lo_s = (int64_t)(lo_key ^ 0x8000000000000000ULL);
            pat->range_hi_s = (int64_t)(hi_key ^ 0x8000000000000000ULL);
            pat->range_lo_u = (uint64_t)pat->range_lo_s;
            pat->range_hi_u = (uint64_t)pat->range_hi_s;
        } else {
            pat->range_lo_u = lo_key;
            pat->range_hi_u = hi_key;
            pat->range_lo_s = (int64_t)lo_key;
            pat->range_hi_s = (int64_t)hi_key;
        }
        pat->is_const_resolved = true;
        return true;
    }

    if (pat->kind == SPAT_EXPR) {
        if (target_ty->kind == STY_BOOL) {
            *out_needs_matrix = true;
            if (!resolve_switch_const_bool(s, pat->lit_expr, &pat->resolved_bool)) return false;
            pat->is_const_resolved = true;
            return true;
        }
        if (target_ty->kind != STY_INT) {
            cev_diag_errorf(s->diags, pat->span,
                            "expected pattern matching '%s', got constant expression",
                            type_str(s, target_ty));
            return false;
        }
        if (pat->lit_expr != NULL && pat->lit_expr->kind != EXPR_INT && pat->lit_expr->kind != EXPR_CHAR) {
            *out_needs_matrix = true;
        }
        if (!resolve_switch_const_int(s, pat->lit_expr, target_ty,
                                      &pat->resolved_i64, &pat->resolved_u64)) {
            return false;
        }
        pat->is_const_resolved = true;
        return true;
    }

    /* SPAT_ENUM_VARIANT: matches optional .Some(...) or enum/Result variant */
    if (target_ty->kind == STY_OPT) {
        if (pat->has_type_name || !cev_str_eq_cstr(pat->variant_name, "Some")) {
            cev_diag_errorf(s->diags, pat->span,
                            "expected 'null' or '.Some(...)' pattern in switch on optional '%s'",
                            type_str(s, target_ty));
            return false;
        }
        if (pat->payload_pat == NULL) {
            cev_diag_errorf(s->diags, pat->span,
                            "optional '.Some' pattern requires a sub-pattern '.Some(v)' or '.Some(_)'");
            return false;
        }
        if (pat->payload_pat->kind != SPAT_WILDCARD && pat->payload_pat->kind != SPAT_BIND) {
            *out_needs_matrix = true;
        }
        bool inner_mut = root_is_mut && !target_ty->is_const;
        if (!check_switch_pat_rec(s, pat->payload_pat, target_ty->as.opt.inner,
                                  root_cond, target_is_ptr, can_take_ptr, inner_mut,
                                  cur_guaranteed_align, false, binds, out_needs_matrix)) {
            return false;
        }
        if (pat->payload_pat->kind == SPAT_BIND) {
            pat->bind_kind = pat->payload_pat->bind_kind;
            pat->bind_name = pat->payload_pat->bind_name;
            pat->bind_span = pat->payload_pat->bind_span;
            pat->resolved_bind_type = pat->payload_pat->resolved_bind_type;
        } else if (pat->payload_pat->kind == SPAT_WILDCARD) {
            pat->bind_kind = SBIND_DISCARD;
        } else {
            pat->bind_kind = SBIND_NONE;
        }
        return true;
    }

    if (target_ty->kind != STY_ENUM || target_ty->as.enm.decl == NULL) {
        cev_diag_errorf(s->diags, pat->span,
                        "enum variant pattern cannot match target type '%s'",
                        type_str(s, target_ty));
        return false;
    }

    CevEnumDecl *ed = target_ty->as.enm.decl;
    if (!sema_check_opaque_enum(s, ed, pat->span, "pattern-match variants of")) {
        return false;
    }
    if (pat->has_type_name) {
        CevEnumDecl *pd = NULL;
        if (pat->pkg_alias.len > 0u) {
            uint32_t target_pkg = 0u;
            if (!resolve_import_alias(s, pat->pkg_alias, &target_pkg)) {
                cev_diag_errorf(s->diags, pat->span, "unknown package alias '%.*s'",
                                (int)pat->pkg_alias.len, pat->pkg_alias.ptr);
                return false;
            }
            bool priv_err = false;
            pd = resolve_enum_name_in_pkg(s, target_pkg, pat->type_name, true,
                                          pat->span, &priv_err);
            if (priv_err) return false;
        } else {
            pd = resolve_enum_name(s, pat->type_name);
        }
        if (pd != ed) {
            cev_diag_errorf(s->diags, pat->span,
                            "pattern type '%.*s' does not match switch target enum '%.*s'",
                            (int)pat->type_name.len, pat->type_name.ptr,
                            (int)ed->name.len, ed->name.ptr);
            return false;
        }
    }

    size_t vidx = 0u;
    if (!find_enum_variant(ed, pat->variant_name, &vidx)) {
        cev_diag_errorf(s->diags, pat->span,
                        "enum '%.*s' has no variant '%.*s'",
                        (int)ed->name.len, ed->name.ptr,
                        (int)pat->variant_name.len, pat->variant_name.ptr);
        return false;
    }
    pat->resolved_variant_idx = vidx;

    SemaType *pay = ed->variants[vidx].resolved_payload;
    if (pay == NULL) {
        if (pat->payload_pat != NULL) {
            cev_diag_errorf(s->diags, pat->span,
                            "variant '%.*s.%.*s' has no payload to bind",
                            (int)ed->name.len, ed->name.ptr,
                            (int)pat->variant_name.len, pat->variant_name.ptr);
            return false;
        }
        pat->bind_kind = SBIND_NONE;
        return true;
    }

    if (pat->payload_pat == NULL) {
        cev_diag_errorf(s->diags, pat->span,
                        "payload variant '%.*s.%.*s' requires a binding or '(_)'",
                        (int)ed->name.len, ed->name.ptr,
                        (int)pat->variant_name.len, pat->variant_name.ptr);
        return false;
    }
    if (pat->payload_pat->kind != SPAT_WILDCARD && pat->payload_pat->kind != SPAT_BIND) {
        *out_needs_matrix = true;
    }
    bool pay_mut = root_is_mut && !target_ty->is_const;
    uint64_t pay_off = cev_enum_payload_offset(ed);
    uint64_t pay_al = combine_guaranteed_align(cur_guaranteed_align, pay_off);
    if (!check_switch_pat_rec(s, pat->payload_pat, pay, root_cond,
                              target_is_ptr, can_take_ptr, pay_mut,
                              pay_al, false, binds, out_needs_matrix)) {
        return false;
    }
    if (pat->payload_pat->kind == SPAT_BIND) {
        pat->bind_kind = pat->payload_pat->bind_kind;
        pat->bind_name = pat->payload_pat->bind_name;
        pat->bind_span = pat->payload_pat->bind_span;
        pat->resolved_bind_type = pat->payload_pat->resolved_bind_type;
    } else if (pat->payload_pat->kind == SPAT_WILDCARD) {
        pat->bind_kind = SBIND_DISCARD;
    } else {
        pat->bind_kind = SBIND_NONE;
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

    bool cond_is_ptr = false;
    SemaType *val_ty = ct;
    if (ct->kind == STY_PTR &&
        (ct->as.ptr.inner->kind == STY_ENUM ||
         ct->as.ptr.inner->kind == STY_OPT ||
         ct->as.ptr.inner->kind == STY_TUPLE)) {
        cond_is_ptr = true;
        val_ty = ct->as.ptr.inner;
    } else if (ct->kind != STY_ENUM && ct->kind != STY_OPT &&
               ct->kind != STY_INT && ct->kind != STY_BOOL &&
               ct->kind != STY_TUPLE && ct->kind != STY_VOID) {
        cev_diag_errorf(s->diags, cond->span,
                        "switch target must be an enum, optional '?T', tuple, bool, integer, or pointer to enum/optional/tuple, got '%s'",
                        type_str(s, ct));
        return NULL;
    }
    e->as.switch_expr.cond_is_ptr = cond_is_ptr;

    bool is_move_sw = e->as.switch_expr.is_move;
    if (is_move_sw) {
        if (s->cur_fn != NULL) s->cur_fn->uses_ownership_check = true;
        if (cond_is_ptr) {
            cev_diag_errorf(s->diags, cond->span,
                            "cannot use 'switch (move ...)' on a pointer '%s'",
                            type_str(s, ct));
            return NULL;
        }
        if ((cond->kind == EXPR_IDENT && cond->as.ident.is_global) ||
            (cond->kind == EXPR_POSTFIX_FIELD && cond->as.field.is_pkg_global)) {
            cev_diag_errorf(s->diags, cond->span,
                            "cannot move out of global variable in 'switch (move ...)' (use '@replace')");
            return NULL;
        }
        if (cond->is_lvalue && cond->kind != EXPR_IDENT &&
            cev_type_ownership(val_ty) > CEV_OWN_COPYABLE) {
            cev_diag_errorf(s->diags, cond->span,
                            "cannot partially move out of field/element/pointer in 'switch (move ...)' (use destructuring or '@replace')");
            return NULL;
        }
    }

    bool needs_matrix = (val_ty->kind == STY_TUPLE || val_ty->kind == STY_BOOL || val_ty->kind == STY_VOID);
    CevPatMatrix *mat = cev_pat_matrix_create(s->arena, s->diags, val_ty);
    if (mat == NULL) return NULL;

    bool seen_else = false;
    CevSpan else_span = e->span;
    bool has_else_bind = false;
    CevSwitchArm *else_bind_arm = NULL;
    bool root_is_mut = cond_is_ptr ? !val_ty->is_const : (cond->is_mutable && !val_ty->is_const);

    bool ok = true;
    SemaType *res_ty = NULL;
    bool has_value_arm = false;
    bool has_void_arm = false;

    for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
        CevSwitchArm *arm = &e->as.switch_expr.arms[i];
        arm->body_is_noreturn = false;
        arm->arm_binds = NULL;
        arm->arm_bind_count = 0u;
        SemaType *bt = NULL;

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
                if (val_ty->kind != STY_ENUM || val_ty->as.enm.decl == NULL || !val_ty->as.enm.decl->is_result) {
                    cev_diag_errorf(s->diags, arm->else_bind_span,
                                    "binding 'else (%.*s)' is only allowed when switching on a result type 'T ! E'",
                                    (int)arm->else_bind_name.len, arm->else_bind_name.ptr);
                    return NULL;
                }
                arm->else_bind_type = with_const(s, val_ty->as.enm.decl->result_err_type);
                if (arm->else_bind_type == NULL) return NULL;
                if (!is_move_sw && cond->is_lvalue && !cond_is_ptr &&
                    cev_type_ownership(arm->else_bind_type) > CEV_OWN_COPYABLE) {
                    cev_diag_errorf(s->diags, arm->else_bind_span,
                                    "cannot bind noncopyable value '%.*s' by value in borrowed 'switch'; use 'switch (move ...)'",
                                    (int)arm->else_bind_name.len, arm->else_bind_name.ptr);
                    return NULL;
                }
                has_else_bind = true;
                else_bind_arm = arm;
            }
            if (!push_scope(s)) return NULL;
            if (arm->else_has_bind) {
                if (!(arm->else_bind_name.len == 1u && arm->else_bind_name.ptr[0] == '_')) {
                    if (!declare_var(s, arm->else_bind_name, arm->else_bind_type, true,
                                     arm->else_bind_span, &arm->else_local_id)) {
                        pop_scope(s);
                        return NULL;
                    }
                }
            }
            bt = check_expr(s, arm->body);
            pop_scope(s);
            if (bt == NULL) return NULL;
        } else {
            PatBindList *alt_binds = cev_arena_alloc(
                s->arena, arm->pat_count * sizeof(PatBindList), sizeof(void *));
            if (alt_binds == NULL) { s->diags->oom = true; return NULL; }
            memset(alt_binds, 0, arm->pat_count * sizeof(PatBindList));

            uint64_t root_guar_al = cond_is_ptr
                                        ? sema_type_align(s, val_ty)
                                        : (cond->is_lvalue ? compute_lvalue_guaranteed_align(s, cond) : 1u);
            for (size_t j = 0u; j < arm->pat_count; j++) {
                CevSwitchPat *pat = &arm->pats[j];
                if (!check_switch_pat_rec(s, pat, val_ty, cond, cond_is_ptr,
                                          cond->is_lvalue, root_is_mut, root_guar_al, true,
                                          &alt_binds[j], &needs_matrix)) {
                    return NULL;
                }
                /* Pattern-level redundancy / duplicate check via Maranget usefulness. */
                if (!cev_pat_matrix_is_useful(mat, pat)) {
                    cev_diag_errorf(s->diags, pat->span,
                                    "duplicate or unreachable switch case pattern (already covered by previous cases)");
                    return NULL;
                }
                if (!cev_pat_matrix_push(mat, pat)) return NULL;
            }

            if (arm->pat_count > 1u && alt_binds[0].count > 0u) {
                needs_matrix = true;
            }

            /* Verify or-pattern binding consistency across all alternatives j = 0..pat_count-1. */
            const PatBindList *b0 = &alt_binds[0];
            for (size_t j = 1u; j < arm->pat_count; j++) {
                const PatBindList *bj = &alt_binds[j];
                if (bj->count != b0->count) {
                    cev_diag_errorf(s->diags, arm->pats[j].span,
                                    "or-pattern alternatives must bind the exact same set of variables");
                    return NULL;
                }
                for (size_t k = 0u; k < b0->count; k++) {
                    const CevSwitchPat *p0 = b0->leaf_pats[k];
                    const CevSwitchPat *found = NULL;
                    for (size_t m = 0u; m < bj->count; m++) {
                        if (cev_str_eq(bj->leaf_pats[m]->bind_name, p0->bind_name)) {
                            found = bj->leaf_pats[m];
                            break;
                        }
                    }
                    if (found == NULL) {
                        cev_diag_errorf(s->diags, arm->pats[j].span,
                                        "or-pattern alternative is missing binding '%.*s'",
                                        (int)p0->bind_name.len, p0->bind_name.ptr);
                        return NULL;
                    }
                    if (found->bind_kind != p0->bind_kind) {
                        cev_diag_errorf(s->diags, found->bind_span,
                                        "or-pattern binding '%.*s' must use consistent value vs '.&' pointer mode across alternatives",
                                        (int)p0->bind_name.len, p0->bind_name.ptr);
                        return NULL;
                    }
                    if (!same_base_type(found->resolved_bind_type, p0->resolved_bind_type, true)) {
                        cev_diag_errorf(s->diags, found->bind_span,
                                        "or-pattern binding '%.*s' has conflicting type '%s' (expected '%s')",
                                        (int)p0->bind_name.len, p0->bind_name.ptr,
                                        type_str(s, found->resolved_bind_type),
                                        type_str(s, p0->resolved_bind_type));
                        return NULL;
                    }
                }
            }

            if (b0->count > 0u) {
                arm->arm_binds = cev_arena_alloc(
                    s->arena, b0->count * sizeof(CevSwitchArmBind), sizeof(void *));
                if (arm->arm_binds == NULL) { s->diags->oom = true; return NULL; }
                arm->arm_bind_count = b0->count;
                for (size_t k = 0u; k < b0->count; k++) {
                    CevSwitchPat *p0 = b0->leaf_pats[k];
                    if (is_move_sw && p0->bind_kind == SBIND_PTR) {
                        cev_diag_errorf(s->diags, p0->bind_span,
                                        "pointer binding '%.*s.&' is not allowed in consuming 'switch (move ...)'",
                                        (int)p0->bind_name.len, p0->bind_name.ptr);
                        return NULL;
                    }
                    if (!is_move_sw && cond->is_lvalue && !cond_is_ptr &&
                        p0->bind_kind == SBIND_VAL &&
                        cev_type_ownership(p0->resolved_bind_type) > CEV_OWN_COPYABLE) {
                        cev_diag_errorf(s->diags, p0->bind_span,
                                        "cannot bind noncopyable value '%.*s' by value in borrowed 'switch'; use pointer binding '%.*s.&' or 'switch (move ...)'",
                                        (int)p0->bind_name.len, p0->bind_name.ptr,
                                        (int)p0->bind_name.len, p0->bind_name.ptr);
                        return NULL;
                    }
                    arm->arm_binds[k].name = p0->bind_name;
                    arm->arm_binds[k].span = p0->bind_span;
                    arm->arm_binds[k].is_ptr = (p0->bind_kind == SBIND_PTR);
                    arm->arm_binds[k].type = p0->resolved_bind_type;
                    arm->arm_binds[k].local_id = 0u;
                }
            }

            if (!push_scope(s)) return NULL;
            for (size_t k = 0u; k < arm->arm_bind_count; k++) {
                if (!declare_var(s, arm->arm_binds[k].name, arm->arm_binds[k].type, true,
                                 arm->arm_binds[k].span, &arm->arm_binds[k].local_id)) {
                    pop_scope(s);
                    return NULL;
                }
                /* Assign unified local_id to every SPAT_BIND leaf across all or-alternatives. */
                for (size_t j = 0u; j < arm->pat_count; j++) {
                    for (size_t m = 0u; m < alt_binds[j].count; m++) {
                        CevSwitchPat *lf = alt_binds[j].leaf_pats[m];
                        if (cev_str_eq(lf->bind_name, arm->arm_binds[k].name)) {
                            lf->local_id = arm->arm_binds[k].local_id;
                        }
                    }
                    /* Mirror flat local_id on top-level SPAT_ENUM_VARIANT for fast-path MIR. */
                    if (arm->pats[j].kind == SPAT_ENUM_VARIANT &&
                        arm->pats[j].payload_pat != NULL &&
                        arm->pats[j].payload_pat->kind == SPAT_BIND &&
                        cev_str_eq(arm->pats[j].payload_pat->bind_name, arm->arm_binds[k].name)) {
                        arm->pats[j].local_id = arm->arm_binds[k].local_id;
                    }
                }
            }
            bt = check_expr(s, arm->body);
            pop_scope(s);
            if (bt == NULL) return NULL;
        }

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

    if (has_else_bind && !cev_pat_matrix_variant_fully_covered(mat, 0u)) {
        cev_diag_errorf(s->diags, else_bind_arm->else_bind_span,
                        "binding 'else (%.*s)' requires '.Ok' to be handled explicitly in a 'case' arm",
                        (int)else_bind_arm->else_bind_name.len,
                        else_bind_arm->else_bind_name.ptr);
        return NULL;
    }

    char witness[256];
    witness[0] = '\0';
    bool all_covered = cev_pat_matrix_check_exhaustive(mat, witness, sizeof(witness));
    if (all_covered && seen_else) {
        cev_diag_errorf(s->diags, else_span,
                        "redundant 'else' branch in exhaustive switch over '%s'",
                        type_str(s, val_ty));
        ok = false;
    } else if (!all_covered && !seen_else) {
        if (val_ty->kind == STY_INT) {
            cev_diag_errorf(s->diags, e->span,
                            "non-exhaustive switch on integer type '%s': missing '%s' (requires an 'else:' branch or full range coverage)",
                            type_str(s, val_ty), witness);
        } else {
            cev_diag_errorf(s->diags, e->span,
                            "non-exhaustive switch over '%s': missing '%s' (or add 'else:')",
                            type_str(s, val_ty), witness);
        }
        ok = false;
    }

    if (!ok) return NULL;
    e->as.switch_expr.use_pattern_matrix = needs_matrix;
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
    case EXPR_TYPE_OWNERSHIP:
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

/* =========================================================================
 * Step 3C-3: Polymorphic inline fn specialization, comptime if/switch/for
 * ========================================================================= */

static bool block_always_returns(const CevExpr *e);
static bool check_stmt(Sema *s, CevStmt *st);
static CevStr ct_make_synth_label(Sema *s, const char *prefix, size_t id1, size_t id2);

SemaType *cev_sema_check_expr_type_only(Sema *s, CevExpr *e) {
    if (e == NULL) return NULL;
    SemaType *t = check_expr(s, e);
    if (t == NULL) return NULL;
    if (!finalize_default_type(s, e)) return NULL;
    return e->sema_type;
}

static CevExpr *ct_make_int_expr(Sema *s, uint64_t uval, int64_t sval, bool is_signed, CevSpan span) {
    CevExpr *e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    if (e == NULL) { s->diags->oom = true; return NULL; }
    memset(e, 0, sizeof(*e));
    e->kind = EXPR_INT;
    e->span = span;
    char buf[32];
    int n = 0;
    if (is_signed && sval < 0) {
        e->as.num_lit.is_neg = true;
        uint64_t mag = 0ULL - (uint64_t)sval;
        n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)mag);
    } else {
        e->as.num_lit.is_neg = false;
        n = snprintf(buf, sizeof(buf), "%llu", (unsigned long long)(is_signed ? (uint64_t)sval : uval));
    }
    char *copy = cev_arena_alloc(s->arena, (size_t)n + 1u, 1u);
    if (copy == NULL) { s->diags->oom = true; return NULL; }
    memcpy(copy, buf, (size_t)n + 1u);
    e->as.num_lit.text = cev_str_from(copy, (size_t)n);
    return e;
}

static CevExpr *ct_make_str_expr(Sema *s, const uint8_t *bytes, size_t len, CevSpan span) {
    CevExpr *e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    if (e == NULL) { s->diags->oom = true; return NULL; }
    memset(e, 0, sizeof(*e));
    e->kind = EXPR_STR;
    e->span = span;
    uint8_t *bc = cev_arena_alloc(s->arena, len + 1u, 1u);
    if (bc == NULL) { s->diags->oom = true; return NULL; }
    if (len > 0u) memcpy(bc, bytes, len);
    bc[len] = 0u;
    e->as.str_lit.bytes = bc;
    e->as.str_lit.byte_len = len;
    e->as.str_lit.text = cev_str_from((const char *)bc, len);
    return e;
}

static CevExpr *ct_make_bool_expr(Sema *s, bool v, CevSpan span) {
    CevExpr *e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    if (e == NULL) { s->diags->oom = true; return NULL; }
    memset(e, 0, sizeof(*e));
    e->kind = EXPR_BOOL;
    e->span = span;
    e->as.bool_lit.value = v;
    return e;
}

static CevExpr *ct_make_type_info_expr(Sema *s, SemaType *target_ty, CevSpan span) {
    CevExpr *e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    if (e == NULL) { s->diags->oom = true; return NULL; }
    memset(e, 0, sizeof(*e));
    e->kind = EXPR_TYPE_INFO;
    e->span = span;
    e->as.type_query.type = NULL;
    e->as.type_query.resolved_type = target_ty;
    return e;
}

static CevExpr *ct_make_const_expr_from_val(Sema *s, const CtVal *v, CevSpan span) {
    if (v->kind == CTV_INT) {
        if (v->ty != NULL && v->ty->kind == STY_ENUM) {
            CevEnumDecl *ed = v->ty->as.enm.decl;
            if (ed != NULL && !ed->has_payload) {
                for (size_t vi = 0u; vi < ed->variant_count; vi++) {
                    bool match = ed->resolved_tag_type->as.int_ty.is_signed
                                     ? (ed->variants[vi].tag_signed == v->i64)
                                     : (ed->variants[vi].tag_unsigned == v->u64);
                    if (match) {
                        CevExpr *ee = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
                        if (ee == NULL) { s->diags->oom = true; return NULL; }
                        memset(ee, 0, sizeof(*ee));
                        ee->kind = EXPR_POSTFIX_FIELD;
                        ee->span = span;
                        ee->as.field.is_enum_val = true;
                        ee->as.field.enum_decl = ed;
                        ee->as.field.variant_idx = vi;
                        ee->as.field.field = ed->variants[vi].name;
                        ee->sema_type = v->ty;
                        return ee;
                    }
                }
            }
        }
        CevExpr *ie = ct_make_int_expr(s, v->u64, v->i64, v->is_signed, span);
        if (ie == NULL) return NULL;
        if (v->ty != NULL && v->ty->kind == STY_INT) {
            ie->sema_type = v->ty;
        }
        return ie;
    }
    if (v->kind == CTV_BOOL) {
        return ct_make_bool_expr(s, v->bval, span);
    }
    if (v->kind == CTV_STR) {
        return ct_make_str_expr(s, v->sbytes, v->slen, span);
    }
    if (v->kind == CTV_TYPE_NODE) {
        if (v->bval) {
            /* Optional ?.* const TypeNode (e.g. TypeVariant.payload) */
            SemaType *opt_ty = make_opt_type(s, s->prog->reflect.type_node_ptr_ty, span);
            if (opt_ty == NULL) return NULL;
            CevExpr *inner = NULL;
            if (v->type_val == NULL) {
                inner = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
                if (inner == NULL) { s->diags->oom = true; return NULL; }
                memset(inner, 0, sizeof(*inner));
                inner->kind = EXPR_NULL;
                inner->span = span;
                inner->sema_type = opt_ty;
                return inner;
            }
            inner = ct_make_type_info_expr(s, v->type_val, span);
            if (inner == NULL) return NULL;
            inner->sema_type = s->prog->reflect.type_node_ptr_ty;
            CevExpr *lift = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
            if (lift == NULL) { s->diags->oom = true; return NULL; }
            memset(lift, 0, sizeof(*lift));
            lift->kind = EXPR_OPT_LIFT;
            lift->span = span;
            lift->as.unary.target = inner;
            lift->sema_type = opt_ty;
            return lift;
        }
        return ct_make_type_info_expr(s, v->type_val, span);
    }
    if (v->kind == CTV_ARRAY) {
        CevComptimeVal *cv = cev_sema_ct_val_to_comptime_val(s, v);
        if (cv == NULL) return NULL;
        CevExpr *e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        if (e == NULL) { s->diags->oom = true; return NULL; }
        memset(e, 0, sizeof(*e));
        e->kind = EXPR_BUILTIN_CALL;
        e->span = span;
        e->as.builtin.name = cev_str_from("@comptime", 9u);
        e->comptime_val = cv;
        e->sema_type = v->ty;
        return e;
    }
    return NULL;
}

static CevExpr *ct_make_empty_block(Sema *s, CevSpan span) {
    CevExpr *blk = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    if (blk == NULL) { s->diags->oom = true; return NULL; }
    memset(blk, 0, sizeof(*blk));
    blk->kind = EXPR_BLOCK;
    blk->span = span;
    blk->sema_type = s->ty_void;
    return blk;
}

const char *cev_sema_type_node_variant_name(const SemaType *t) {
    if (t == NULL) return NULL;
    switch (t->kind) {
    case STY_VOID:      return "Void";
    case STY_ANYOPAQUE: return "AnyOpaque";
    case STY_BOOL:      return "Bool";
    case STY_INT:       return "Int";
    case STY_FLOAT:     return "Float";
    case STY_STR:       return "Str";
    case STY_PTR:       return "Pointer";
    case STY_SLICE:     return "Slice";
    case STY_ARRAY:     return "Array";
    case STY_STRUCT:    return "Struct";
    case STY_ENUM:
        return (t->as.enm.decl != NULL && t->as.enm.decl->is_result) ? "Result" : "Enum";
    case STY_FN:        return "Fn";
    case STY_REENTRANT: return "Reentrant";
    case STY_OPT:       return "Optional";
    case STY_TUPLE:     return "Tuple";
    default:            return NULL;
    }
}

static CevStmt *ct_make_struct_var_stmt(Sema *s,
                                        CevStr var_name,
                                        SemaType *struct_ty,
                                        CevStructInitField *fields,
                                        size_t field_count,
                                        CevSpan span) {
    CevExpr *lit = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    CevStmt *vs = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
    if (lit == NULL || vs == NULL) { s->diags->oom = true; return NULL; }
    memset(lit, 0, sizeof(*lit));
    memset(vs, 0, sizeof(*vs));
    lit->kind = EXPR_STRUCT_LIT;
    lit->span = span;
    lit->as.struct_lit.fields = fields;
    lit->as.struct_lit.field_count = field_count;
    lit->sema_type = struct_ty;

    /* Pre-check each field initializer & coerce to the struct's resolved field types. */
    const CevStructDecl *sd = struct_ty->as.strct.decl;
    for (size_t i = 0u; i < field_count; i++) {
        if (fields[i].value->kind == EXPR_TYPE_INFO &&
            fields[i].value->as.type_query.resolved_type != NULL) {
            fields[i].value->sema_type = s->prog->reflect.type_node_ptr_ty;
        } else if (check_expr(s, fields[i].value) == NULL) {
            return NULL;
        }
        for (size_t j = 0u; j < sd->field_count; j++) {
            if (cev_str_eq(sd->fields[j].name, fields[i].name)) {
                if (!coerce_expr(s, fields[i].value, sd->fields[j].resolved_type)) return NULL;
                break;
            }
        }
    }

    vs->kind = STMT_VAR;
    vs->span = span;
    vs->as.var_decl.is_const = true;
    vs->as.var_decl.name = var_name;
    vs->as.var_decl.init = lit;
    vs->as.var_decl.resolved_type = struct_ty;
    if (!declare_var(s, var_name, struct_ty, true, span, &vs->as.var_decl.local_id)) {
        return NULL;
    }
    return vs;
}

static bool ct_stmt_needs_runtime_refl(const CevStmt *st, CevStr bname, const SemaType *target_ty);

static bool ct_expr_needs_runtime_refl(const CevExpr *e, CevStr bname, const SemaType *target_ty) {
    if (e == NULL) return false;
    switch (e->kind) {
    case EXPR_IDENT:
        return cev_str_eq(e->as.ident.name, bname);
    case EXPR_POSTFIX_FIELD: {
        const CevExpr *t = e->as.field.target;
        if (t->kind == EXPR_IDENT && cev_str_eq(t->as.ident.name, bname)) {
            CevStr f = e->as.field.field;
            if (target_ty->kind == STY_STRUCT) {
                return !(cev_str_eq_cstr(f, "name") || cev_str_eq_cstr(f, "size") ||
                         cev_str_eq_cstr(f, "align") || cev_str_eq_cstr(f, "packed"));
            }
            if (target_ty->kind == STY_ENUM) {
                return !(cev_str_eq_cstr(f, "name") || cev_str_eq_cstr(f, "size") ||
                         cev_str_eq_cstr(f, "align"));
            }
            if (target_ty->kind == STY_TUPLE) {
                return !(cev_str_eq_cstr(f, "size") || cev_str_eq_cstr(f, "align"));
            }
            if (target_ty->kind == STY_FN) {
                return !cev_str_eq_cstr(f, "ret");
            }
            return true;
        }
        if (t->kind == EXPR_POSTFIX_FIELD && t->as.field.target->kind == EXPR_IDENT &&
            cev_str_eq(t->as.field.target->as.ident.name, bname) &&
            cev_str_eq_cstr(e->as.field.field, "len")) {
            return false;
        }
        if (t->kind == EXPR_POSTFIX_INDEX && t->as.index.target->kind == EXPR_POSTFIX_FIELD &&
            t->as.index.target->as.field.target->kind == EXPR_IDENT &&
            cev_str_eq(t->as.index.target->as.field.target->as.ident.name, bname)) {
            return (t->as.index.index->kind != EXPR_INT);
        }
        return ct_expr_needs_runtime_refl(t, bname, target_ty);
    }
    case EXPR_POSTFIX_INDEX:
        if (e->as.index.target->kind == EXPR_POSTFIX_FIELD &&
            e->as.index.target->as.field.target->kind == EXPR_IDENT &&
            cev_str_eq(e->as.index.target->as.field.target->as.ident.name, bname)) {
            return (e->as.index.index->kind != EXPR_INT) ||
                   (target_ty->kind != STY_FN);
        }
        return ct_expr_needs_runtime_refl(e->as.index.target, bname, target_ty) ||
               ct_expr_needs_runtime_refl(e->as.index.index, bname, target_ty);
    case EXPR_BINARY:
        return ct_expr_needs_runtime_refl(e->as.binary.lhs, bname, target_ty) ||
               ct_expr_needs_runtime_refl(e->as.binary.rhs, bname, target_ty);
    case EXPR_IF:
        return ct_expr_needs_runtime_refl(e->as.if_expr.cond, bname, target_ty) ||
               ct_expr_needs_runtime_refl(e->as.if_expr.then_branch, bname, target_ty) ||
               ct_expr_needs_runtime_refl(e->as.if_expr.else_branch, bname, target_ty);
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            if (ct_stmt_needs_runtime_refl(e->as.block.stmts[i], bname, target_ty)) return true;
        }
        return false;
    case EXPR_SWITCH:
        if (ct_expr_needs_runtime_refl(e->as.switch_expr.cond, bname, target_ty)) return true;
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            if (ct_expr_needs_runtime_refl(e->as.switch_expr.arms[i].body, bname, target_ty)) return true;
        }
        return false;
    case EXPR_CALL:
        if (ct_expr_needs_runtime_refl(e->as.call.callee, bname, target_ty)) return true;
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            if (ct_expr_needs_runtime_refl(e->as.call.args[i], bname, target_ty)) return true;
        }
        return false;
    case EXPR_BUILTIN_CALL:
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            if (ct_expr_needs_runtime_refl(e->as.builtin.args[i], bname, target_ty)) return true;
        }
        return false;
    case EXPR_POSTFIX_DEREF:
    case EXPR_POSTFIX_ADDR:
    case EXPR_POSTFIX_UNWRAP:
    case EXPR_POSTFIX_OPT_UNWRAP:
    case EXPR_POSTFIX_RESULT_TRAP:
    case EXPR_POSTFIX_TAG:
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN:
    case EXPR_TYPE_OF:
    case EXPR_POSTFIX_EXPR_TYPE:
        return ct_expr_needs_runtime_refl(e->as.unary.target, bname, target_ty);
    case EXPR_POSTFIX_FIELD_BY_NAME:
        return ct_expr_needs_runtime_refl(e->as.field_by_name.target, bname, target_ty) ||
               ct_expr_needs_runtime_refl(e->as.field_by_name.name_expr, bname, target_ty);
    case EXPR_POSTFIX_CAST:
        return ct_expr_needs_runtime_refl(e->as.cast.target, bname, target_ty);
    case EXPR_POSTFIX_OK_OR:
        return ct_expr_needs_runtime_refl(e->as.ok_or.target, bname, target_ty) ||
               ct_expr_needs_runtime_refl(e->as.ok_or.err_expr, bname, target_ty);
    default:
        return false;
    }
}

static bool ct_stmt_needs_runtime_refl(const CevStmt *st, CevStr bname, const SemaType *target_ty) {
    if (st == NULL) return false;
    switch (st->kind) {
    case STMT_VAR:
        return ct_expr_needs_runtime_refl(st->as.var_decl.init, bname, target_ty);
    case STMT_DESTRUCT_VAR:
        return ct_expr_needs_runtime_refl(st->as.destruct_var.init, bname, target_ty);
    case STMT_ASSIGN:
        return ct_expr_needs_runtime_refl(st->as.assign.lhs, bname, target_ty) ||
               ct_expr_needs_runtime_refl(st->as.assign.rhs, bname, target_ty);
    case STMT_RETURN:
    case STMT_REPLY:
        return ct_expr_needs_runtime_refl(st->as.ret.value, bname, target_ty);
    case STMT_EXPR:
        return ct_expr_needs_runtime_refl(st->as.expr_stmt.expr, bname, target_ty);
    case STMT_DEFER:
        return ct_stmt_needs_runtime_refl(st->as.defer_stmt.stmt, bname, target_ty);
    case STMT_WHILE:
        return ct_expr_needs_runtime_refl(st->as.while_stmt.cond, bname, target_ty) ||
               ct_expr_needs_runtime_refl(st->as.while_stmt.body, bname, target_ty);
    case STMT_FOR: {
        bool iter_is_refl_slice =
            (!st->as.for_stmt.is_range && st->as.for_stmt.iter_expr != NULL &&
             st->as.for_stmt.iter_expr->kind == EXPR_POSTFIX_FIELD &&
             st->as.for_stmt.iter_expr->as.field.target->kind == EXPR_IDENT &&
             cev_str_eq(st->as.for_stmt.iter_expr->as.field.target->as.ident.name, bname));
        if (!iter_is_refl_slice) {
            if (ct_expr_needs_runtime_refl(st->as.for_stmt.iter_expr, bname, target_ty) ||
                ct_expr_needs_runtime_refl(st->as.for_stmt.range_lo, bname, target_ty) ||
                ct_expr_needs_runtime_refl(st->as.for_stmt.range_hi, bname, target_ty)) {
                return true;
            }
        }
        return ct_expr_needs_runtime_refl(st->as.for_stmt.body, bname, target_ty);
    }
    case STMT_BREAK:
        return ct_expr_needs_runtime_refl(st->as.brk.value, bname, target_ty);
    case STMT_SPAWN:
        return ct_expr_needs_runtime_refl(st->as.spawn_stmt.call, bname, target_ty);
    default:
        return false;
    }
}

static bool ct_try_prune_switch(Sema *s, CevExpr *e, SemaType **out_ty) {
    CevExpr *cond = e->as.switch_expr.cond;
    /* Case 1: switch (x.@type_node.*) or switch (@type_node(T).*) */
    if (cond->kind == EXPR_POSTFIX_DEREF) {
        CtVal cv;
        if (cev_sema_ct_try_eval_expr(s, cond->as.unary.target, &cv) &&
            cv.kind == CTV_TYPE_NODE && cv.type_val != NULL) {
            SemaType *target_ty = cv.type_val;
            const char *vname = cev_sema_type_node_variant_name(target_ty);
            if (vname == NULL) return false;

            const CevSwitchArm *matched_arm = NULL;
            const CevSwitchPat *matched_pat = NULL;
            const CevSwitchArm *else_arm = NULL;
            for (size_t ai = 0u; ai < e->as.switch_expr.arm_count; ai++) {
                const CevSwitchArm *arm = &e->as.switch_expr.arms[ai];
                if (arm->is_else) {
                    else_arm = arm;
                    continue;
                }
                for (size_t pi = 0u; pi < arm->pat_count; pi++) {
                    const CevSwitchPat *pat = &arm->pats[pi];
                    if (pat->kind == SPAT_ENUM_VARIANT &&
                        cev_str_eq_cstr(pat->variant_name, vname)) {
                        matched_arm = arm;
                        matched_pat = pat;
                        break;
                    }
                }
                if (matched_arm != NULL) break;
            }
            if (matched_arm == NULL) matched_arm = else_arm;
            if (matched_arm == NULL) {
                cev_diag_errorf(s->diags, e->span,
                                "non-exhaustive compile-time 'switch' on TypeNode variant '%s'",
                                vname);
                *out_ty = NULL;
                return true;
            }

            bool has_bind = (matched_pat != NULL && matched_pat->bind_kind == SBIND_VAL);
            CevStr bname = has_bind ? matched_pat->bind_name : cev_str_from("", 0u);
            CevSpan bspan = has_bind ? matched_pat->bind_span : e->span;

            /* If the live arm uses a compound TypeNode payload (Struct/Enum/Tuple/Fn)
               as a runtime DOM value (e.g. ft.kind, en.tag, or passing st to a fn),
               fall back to runtime DOM switch checking cleanly. */
            if (has_bind &&
                (target_ty->kind == STY_STRUCT || target_ty->kind == STY_TUPLE ||
                 target_ty->kind == STY_FN ||
                 (target_ty->kind == STY_ENUM &&
                  (target_ty->as.enm.decl == NULL || !target_ty->as.enm.decl->is_result)))) {
                if (ct_expr_needs_runtime_refl(matched_arm->body, bname, target_ty)) {
                    return false;
                }
            }

            /* Build a block wrapping any runtime payload init + the matched arm body. */
            if (!push_scope(s)) { *out_ty = NULL; return true; }

            CevStmt *init_stmt = NULL;
            const CevReflectTypes *rt = &s->prog->reflect;
            if (has_bind && rt->resolved) {
                if (target_ty->kind == STY_STRUCT) {
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_STRUCT_INFO;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_ENUM &&
                           (target_ty->as.enm.decl == NULL || !target_ty->as.enm.decl->is_result)) {
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_ENUM_INFO;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_TUPLE) {
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_TUPLE_INFO;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_FN) {
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_FN_INFO;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_INT && rt->int_type_st != NULL) {
                    CevStructInitField *fs = cev_arena_alloc(s->arena, 3u * sizeof(CevStructInitField), sizeof(void *));
                    if (fs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    uint8_t bits = target_ty->as.int_ty.is_size ? 64u : target_ty->as.int_ty.bits;
                    fs[0].name = cev_str_from("bits", 4u);
                    fs[0].value = ct_make_int_expr(s, bits, bits, false, bspan);
                    fs[0].span = bspan;
                    fs[1].name = cev_str_from("signed", 6u);
                    fs[1].value = ct_make_bool_expr(s, target_ty->as.int_ty.is_signed, bspan);
                    fs[1].span = bspan;
                    fs[2].name = cev_str_from("is_size", 7u);
                    fs[2].value = ct_make_bool_expr(s, target_ty->as.int_ty.is_size, bspan);
                    fs[2].span = bspan;
                    init_stmt = ct_make_struct_var_stmt(s, bname, rt->int_type_st->resolved_type, fs, 3u, bspan);
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_REFL_PAYLOAD;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_FLOAT) {
                    CevStmt *vs = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
                    if (vs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    memset(vs, 0, sizeof(*vs));
                    vs->kind = STMT_VAR;
                    vs->span = bspan;
                    vs->as.var_decl.is_const = true;
                    vs->as.var_decl.name = bname;
                    vs->as.var_decl.init = ct_make_int_expr(s, target_ty->as.float_ty.bits,
                                                            target_ty->as.float_ty.bits, false, bspan);
                    vs->as.var_decl.init->sema_type = s->ty_u16;
                    vs->as.var_decl.resolved_type = s->ty_u16;
                    declare_var(s, bname, s->ty_u16, true, bspan, &vs->as.var_decl.local_id);
                    init_stmt = vs;
                    CtVal fv;
                    memset(&fv, 0, sizeof(fv));
                    fv.kind = CTV_INT;
                    fv.ty = s->ty_u16;
                    fv.is_signed = false;
                    fv.u64 = target_ty->as.float_ty.bits;
                    fv.i64 = target_ty->as.float_ty.bits;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, fv, NULL);
                } else if (target_ty->kind == STY_OPT) {
                    CevStmt *vs = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
                    if (vs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    memset(vs, 0, sizeof(*vs));
                    vs->kind = STMT_VAR;
                    vs->span = bspan;
                    vs->as.var_decl.is_const = true;
                    vs->as.var_decl.name = bname;
                    vs->as.var_decl.init = ct_make_type_info_expr(s, target_ty->as.opt.inner, bspan);
                    vs->as.var_decl.init->sema_type = rt->type_node_ptr_ty;
                    vs->as.var_decl.resolved_type = rt->type_node_ptr_ty;
                    declare_var(s, bname, rt->type_node_ptr_ty, true, bspan, &vs->as.var_decl.local_id);
                    init_stmt = vs;
                    CtVal tv;
                    memset(&tv, 0, sizeof(tv));
                    tv.kind = CTV_TYPE_NODE;
                    tv.ty = rt->type_node_ptr_ty;
                    tv.type_val = target_ty->as.opt.inner;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, tv, NULL);
                } else if (target_ty->kind == STY_PTR && rt->pointer_type_st != NULL) {
                    CevStructInitField *fs = cev_arena_alloc(s->arena, 2u * sizeof(CevStructInitField), sizeof(void *));
                    if (fs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    fs[0].name = cev_str_from("pointee", 7u);
                    fs[0].value = ct_make_type_info_expr(s, target_ty->as.ptr.inner, bspan);
                    fs[0].span = bspan;
                    fs[1].name = cev_str_from("pointee_const", 13u);
                    fs[1].value = ct_make_bool_expr(s, target_ty->as.ptr.inner->is_const, bspan);
                    fs[1].span = bspan;
                    init_stmt = ct_make_struct_var_stmt(s, bname, rt->pointer_type_st->resolved_type, fs, 2u, bspan);
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_REFL_PAYLOAD;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_SLICE && rt->slice_type_st != NULL) {
                    CevStructInitField *fs = cev_arena_alloc(s->arena, 2u * sizeof(CevStructInitField), sizeof(void *));
                    if (fs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    fs[0].name = cev_str_from("elem", 4u);
                    fs[0].value = ct_make_type_info_expr(s, target_ty->as.slice.elem, bspan);
                    fs[0].span = bspan;
                    fs[1].name = cev_str_from("elem_const", 10u);
                    fs[1].value = ct_make_bool_expr(s, target_ty->as.slice.elem->is_const, bspan);
                    fs[1].span = bspan;
                    init_stmt = ct_make_struct_var_stmt(s, bname, rt->slice_type_st->resolved_type, fs, 2u, bspan);
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_REFL_PAYLOAD;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_ARRAY && rt->array_type_st != NULL) {
                    CevStructInitField *fs = cev_arena_alloc(s->arena, 3u * sizeof(CevStructInitField), sizeof(void *));
                    if (fs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    fs[0].name = cev_str_from("elem", 4u);
                    fs[0].value = ct_make_type_info_expr(s, target_ty->as.array.elem, bspan);
                    fs[0].span = bspan;
                    fs[1].name = cev_str_from("len", 3u);
                    fs[1].value = ct_make_int_expr(s, target_ty->as.array.len, (int64_t)target_ty->as.array.len, false, bspan);
                    fs[1].span = bspan;
                    fs[2].name = cev_str_from("elem_const", 10u);
                    fs[2].value = ct_make_bool_expr(s, target_ty->as.array.elem->is_const, bspan);
                    fs[2].span = bspan;
                    init_stmt = ct_make_struct_var_stmt(s, bname, rt->array_type_st->resolved_type, fs, 3u, bspan);
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_REFL_PAYLOAD;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_ENUM && target_ty->as.enm.decl != NULL &&
                           target_ty->as.enm.decl->is_result && rt->result_type_st != NULL) {
                    CevTypeLayout rlo = { 0u, 1u };
                    (void)cev_type_layout(target_ty, &s->arena->allocator, &rlo);
                    CevStructInitField *fs = cev_arena_alloc(s->arena, 4u * sizeof(CevStructInitField), sizeof(void *));
                    if (fs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    fs[0].name = cev_str_from("ok", 2u);
                    fs[0].value = ct_make_type_info_expr(s, target_ty->as.enm.decl->result_ok_type, bspan);
                    fs[0].span = bspan;
                    fs[1].name = cev_str_from("err", 3u);
                    fs[1].value = ct_make_type_info_expr(s, target_ty->as.enm.decl->result_err_type, bspan);
                    fs[1].span = bspan;
                    fs[2].name = cev_str_from("size", 4u);
                    fs[2].value = ct_make_int_expr(s, rlo.size, (int64_t)rlo.size, false, bspan);
                    fs[2].span = bspan;
                    fs[3].name = cev_str_from("align", 5u);
                    fs[3].value = ct_make_int_expr(s, rlo.align, (int64_t)rlo.align, false, bspan);
                    fs[3].span = bspan;
                    init_stmt = ct_make_struct_var_stmt(s, bname, rt->result_type_st->resolved_type, fs, 4u, bspan);
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_REFL_PAYLOAD;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                } else if (target_ty->kind == STY_REENTRANT && rt->reentrant_type_st != NULL) {
                    CevStructInitField *fs = cev_arena_alloc(s->arena, 2u * sizeof(CevStructInitField), sizeof(void *));
                    if (fs == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    fs[0].name = cev_str_from("qe_type", 7u);
                    fs[0].value = ct_make_type_info_expr(s, target_ty->as.reentrant.qe_type, bspan);
                    fs[0].span = bspan;
                    fs[1].name = cev_str_from("reply_type", 10u);
                    fs[1].value = ct_make_type_info_expr(s, target_ty->as.reentrant.reply_type, bspan);
                    fs[1].span = bspan;
                    init_stmt = ct_make_struct_var_stmt(s, bname, rt->reentrant_type_st->resolved_type, fs, 2u, bspan);
                    CtVal iv;
                    memset(&iv, 0, sizeof(iv));
                    iv.kind = CTV_REFL_PAYLOAD;
                    iv.type_val = target_ty;
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, bname, true, iv, NULL);
                }
            }

            CevExpr *arm_body = matched_arm->body;
            if (init_stmt != NULL) {
                if (arm_body->kind == EXPR_BLOCK) {
                    size_t scnt = arm_body->as.block.stmt_count;
                    CevStmt **nstmts = cev_arena_alloc(s->arena, (scnt + 1u) * sizeof(CevStmt *), sizeof(void *));
                    if (nstmts == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    nstmts[0] = init_stmt;
                    for (size_t i = 0u; i < scnt; i++) nstmts[i + 1u] = arm_body->as.block.stmts[i];
                    CevSpan sp = e->span;
                    *e = *arm_body;
                    e->span = sp;
                    e->as.block.stmts = nstmts;
                    e->as.block.stmt_count = scnt + 1u;
                    bool ok = true;
                    for (size_t i = 1u; i < e->as.block.stmt_count; i++) {
                        if (!check_stmt(s, e->as.block.stmts[i])) ok = false;
                    }
                    e->sema_type = s->ty_void;
                    pop_scope(s);
                    *out_ty = ok ? s->ty_void : NULL;
                    return true;
                } else {
                    SemaType *abt = check_expr(s, arm_body);
                    if (abt == NULL) { pop_scope(s); *out_ty = NULL; return true; }
                    CevStmt **nstmts = cev_arena_alloc(s->arena, 2u * sizeof(CevStmt *), sizeof(void *));
                    CevStmt *s2 = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
                    if (nstmts == NULL || s2 == NULL) { s->diags->oom = true; pop_scope(s); *out_ty = NULL; return true; }
                    memset(s2, 0, sizeof(*s2));
                    nstmts[0] = init_stmt;
                    nstmts[1] = s2;
                    CevSpan sp = e->span;
                    memset(e, 0, sizeof(*e));
                    e->kind = EXPR_BLOCK;
                    e->span = sp;
                    e->as.block.stmts = nstmts;
                    e->as.block.stmt_count = 2u;
                    if (abt->kind == STY_VOID) {
                        s2->kind = STMT_EXPR;
                        s2->span = arm_body->span;
                        s2->as.expr_stmt.expr = arm_body;
                        e->sema_type = s->ty_void;
                    } else {
                        size_t bid = s->next_target_id++;
                        CevStr lbl = ct_make_synth_label(s, "__cev_ctsw", bid, 0u);
                        s2->kind = STMT_BREAK;
                        s2->span = arm_body->span;
                        s2->as.brk.has_label = true;
                        s2->as.brk.label = lbl;
                        s2->as.brk.label_span = arm_body->span;
                        s2->as.brk.value = arm_body;
                        s2->as.brk.target_id = bid;
                        e->as.block.has_label = true;
                        e->as.block.label = lbl;
                        e->as.block.label_span = sp;
                        e->as.block.codegen_id = bid;
                        e->as.block.used_break = true;
                        e->sema_type = abt;
                    }
                    pop_scope(s);
                    *out_ty = e->sema_type;
                    return true;
                }
            }

            CevSpan sp = e->span;
            *e = *arm_body;
            e->span = sp;
            SemaType *bt = check_expr(s, e);
            pop_scope(s);
            *out_ty = bt;
            return true;
        }
    }

    /* Case 2: compile-time scalar switch (int / bool / str) */
    CtVal scv;
    if (cev_sema_ct_try_eval_expr(s, cond, &scv) &&
        (scv.kind == CTV_INT || scv.kind == CTV_BOOL || scv.kind == CTV_STR)) {
        const CevSwitchArm *matched_arm = NULL;
        const CevSwitchArm *else_arm = NULL;
        for (size_t ai = 0u; ai < e->as.switch_expr.arm_count; ai++) {
            const CevSwitchArm *arm = &e->as.switch_expr.arms[ai];
            if (arm->is_else) {
                else_arm = arm;
                continue;
            }
            for (size_t pi = 0u; pi < arm->pat_count; pi++) {
                const CevSwitchPat *pat = &arm->pats[pi];
                if (pat->kind != SPAT_EXPR || pat->lit_expr == NULL) continue;
                CtVal pv;
                if (!cev_sema_ct_try_eval_expr(s, pat->lit_expr, &pv)) continue;
                bool eq = false;
                if (scv.kind == CTV_INT && pv.kind == CTV_INT) {
                    if (scv.is_signed && pv.is_signed) eq = (scv.i64 == pv.i64);
                    else if (!scv.is_signed && !pv.is_signed) eq = (scv.u64 == pv.u64);
                    else if (scv.is_signed) eq = (scv.i64 >= 0 && (uint64_t)scv.i64 == pv.u64);
                    else eq = (pv.i64 >= 0 && scv.u64 == (uint64_t)pv.i64);
                } else {
                    eq = cev_sema_ct_val_eq(&scv, &pv);
                }
                if (eq) {
                    matched_arm = arm;
                    break;
                }
            }
            if (matched_arm != NULL) break;
        }
        if (scv.kind == CTV_INT && else_arm == NULL) {
            return false;
        }
        if (matched_arm == NULL) matched_arm = else_arm;
        if (matched_arm != NULL) {
            CevSpan sp = e->span;
            *e = *matched_arm->body;
            e->span = sp;
            *out_ty = check_expr(s, e);
            return true;
        }
    }
    return false;
}

static void ct_rewrite_unrolled_jumps_expr(CevExpr *e,
                                           bool has_orig_label,
                                           CevStr orig_label,
                                           CevStr outer_label,
                                           CevStr inner_label,
                                           int loop_depth);

static void ct_rewrite_unrolled_jumps_stmt(CevStmt *st,
                                           bool has_orig_label,
                                           CevStr orig_label,
                                           CevStr outer_label,
                                           CevStr inner_label,
                                           int loop_depth) {
    if (st == NULL) return;
    switch (st->kind) {
    case STMT_BREAK:
        if (st->as.brk.value == NULL) {
            if (!st->as.brk.has_label && loop_depth == 0) {
                st->as.brk.has_label = true;
                st->as.brk.label = outer_label;
            } else if (st->as.brk.has_label && has_orig_label &&
                       cev_str_eq(st->as.brk.label, orig_label)) {
                st->as.brk.label = outer_label;
            }
        }
        break;
    case STMT_CONTINUE:
        if (!st->as.cont.has_label && loop_depth == 0) {
            st->kind = STMT_BREAK;
            st->as.brk.has_label = true;
            st->as.brk.label = inner_label;
            st->as.brk.label_span = st->span;
            st->as.brk.value = NULL;
            st->as.brk.target_id = 0u;
        } else if (st->as.cont.has_label && has_orig_label &&
                   cev_str_eq(st->as.cont.label, orig_label)) {
            st->kind = STMT_BREAK;
            st->as.brk.has_label = true;
            st->as.brk.label = inner_label;
            st->as.brk.label_span = st->span;
            st->as.brk.value = NULL;
            st->as.brk.target_id = 0u;
        }
        break;
    case STMT_WHILE:
        ct_rewrite_unrolled_jumps_expr(st->as.while_stmt.body, has_orig_label, orig_label,
                                       outer_label, inner_label, loop_depth + 1);
        break;
    case STMT_FOR:
        ct_rewrite_unrolled_jumps_expr(st->as.for_stmt.body, has_orig_label, orig_label,
                                       outer_label, inner_label, loop_depth + 1);
        break;
    case STMT_EXPR:
        ct_rewrite_unrolled_jumps_expr(st->as.expr_stmt.expr, has_orig_label, orig_label,
                                       outer_label, inner_label, loop_depth);
        break;
    case STMT_DEFER:
        ct_rewrite_unrolled_jumps_stmt(st->as.defer_stmt.stmt, has_orig_label, orig_label,
                                       outer_label, inner_label, loop_depth);
        break;
    default:
        break;
    }
}

static void ct_rewrite_unrolled_jumps_expr(CevExpr *e,
                                           bool has_orig_label,
                                           CevStr orig_label,
                                           CevStr outer_label,
                                           CevStr inner_label,
                                           int loop_depth) {
    if (e == NULL) return;
    switch (e->kind) {
    case EXPR_BLOCK:
        for (size_t i = 0u; i < e->as.block.stmt_count; i++) {
            ct_rewrite_unrolled_jumps_stmt(e->as.block.stmts[i], has_orig_label, orig_label,
                                           outer_label, inner_label, loop_depth);
        }
        break;
    case EXPR_IF:
        ct_rewrite_unrolled_jumps_expr(e->as.if_expr.then_branch, has_orig_label, orig_label,
                                       outer_label, inner_label, loop_depth);
        ct_rewrite_unrolled_jumps_expr(e->as.if_expr.else_branch, has_orig_label, orig_label,
                                       outer_label, inner_label, loop_depth);
        break;
    case EXPR_SWITCH:
        for (size_t i = 0u; i < e->as.switch_expr.arm_count; i++) {
            ct_rewrite_unrolled_jumps_expr(e->as.switch_expr.arms[i].body, has_orig_label,
                                           orig_label, outer_label, inner_label, loop_depth);
        }
        break;
    default:
        break;
    }
}

static CevStr ct_make_synth_label(Sema *s, const char *prefix, size_t id1, size_t id2) {
    char buf[48];
    int n = snprintf(buf, sizeof(buf), "%s_%zu_%zu", prefix, id1, id2);
    char *copy = cev_arena_alloc(s->arena, (size_t)n + 1u, 1u);
    if (copy == NULL) { s->diags->oom = true; return cev_str_from("__ct", 4u); }
    memcpy(copy, buf, (size_t)n + 1u);
    return cev_str_from(copy, (size_t)n);
}

static bool ct_try_unroll_for(Sema *s, CevStmt *st, bool *out_ok) {
    if (st->as.for_stmt.is_range) return false;
    CevExpr *iter = st->as.for_stmt.iter_expr;
    if (iter == NULL) return false;

    /* Case A: compile-time reflection slice (st.fields, en.variants, tup.elems, ft.params) */
    int refl_kind = 0; /* 1=struct.fields, 2=enum.variants, 3=tuple.elems, 4=fn.params */
    SemaType *refl_ty = NULL;
    size_t refl_count = 0u;
    if (iter->kind == EXPR_POSTFIX_FIELD && iter->as.field.target->kind == EXPR_IDENT &&
        s->sema_ct_scope != NULL) {
        CtLocal *lv = cev_sema_ct_lookup_var(s->sema_ct_scope, iter->as.field.target->as.ident.name);
        if (lv != NULL) {
            if (lv->val.kind == CTV_STRUCT_INFO && cev_str_eq_cstr(iter->as.field.field, "fields")) {
                refl_kind = 1;
                refl_ty = lv->val.type_val;
                refl_count = refl_ty->as.strct.decl->field_count;
            } else if (lv->val.kind == CTV_ENUM_INFO && cev_str_eq_cstr(iter->as.field.field, "variants")) {
                refl_kind = 2;
                refl_ty = lv->val.type_val;
                refl_count = refl_ty->as.enm.decl->variant_count;
            } else if (lv->val.kind == CTV_TUPLE_INFO && cev_str_eq_cstr(iter->as.field.field, "elems")) {
                refl_kind = 3;
                refl_ty = lv->val.type_val;
                refl_count = refl_ty->as.tuple.elem_count;
            } else if (lv->val.kind == CTV_FN_INFO && cev_str_eq_cstr(iter->as.field.field, "params")) {
                refl_kind = 4;
                refl_ty = lv->val.type_val;
                refl_count = refl_ty->as.fn.param_count;
            }
        }
    }

    if (refl_kind != 0) {
        if (st->as.for_stmt.val_by_ptr) {
            cev_diag_errorf(s->diags, st->as.for_stmt.val_span,
                            "cannot take pointer '.&' while unrolling compile-time reflection slice");
            *out_ok = false;
            return true;
        }
        size_t uid = s->next_target_id++;
        CevStr outer_lbl = ct_make_synth_label(s, "__cev_ctf", uid, 0u);
        CevExpr *outer = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        CevStmt **ostmts = (refl_count > 0u)
                               ? cev_arena_alloc(s->arena, refl_count * sizeof(CevStmt *), sizeof(void *))
                               : NULL;
        if (outer == NULL || (refl_count > 0u && ostmts == NULL)) {
            s->diags->oom = true; *out_ok = false; return true;
        }
        memset(outer, 0, sizeof(*outer));
        outer->kind = EXPR_BLOCK;
        outer->span = st->span;
        outer->as.block.has_label = true;
        outer->as.block.label = outer_lbl;
        outer->as.block.label_span = st->span;
        outer->as.block.stmts = ostmts;
        outer->as.block.stmt_count = refl_count;
        outer->as.block.codegen_id = uid;

        TargetFrame outer_tf;
        memset(&outer_tf, 0, sizeof(outer_tf));
        outer_tf.is_loop = false;
        outer_tf.has_label = true;
        outer_tf.label = outer_lbl;
        outer_tf.label_span = st->span;
        outer_tf.id = uid;
        outer_tf.parent = s->targets;
        s->targets = &outer_tf;

        bool ok = true;
        for (size_t k = 0u; k < refl_count && ok; k++) {
            uint64_t cur_off = 0u;
            if (refl_kind == 1) {
                cur_off = cev_struct_field_offset(refl_ty->as.strct.decl, k);
            } else if (refl_kind == 3) {
                cur_off = cev_tuple_elem_offset(refl_ty, k);
            }

            size_t iid = s->next_target_id++;
            CevStr inner_lbl = ct_make_synth_label(s, "__cev_cti", uid, k);
            CevExpr *body_clone = cev_ast_clone_expr(st->as.for_stmt.body, s->arena, s->diags);
            if (body_clone == NULL) { ok = false; break; }
            ct_rewrite_unrolled_jumps_expr(body_clone, st->as.for_stmt.has_label,
                                           st->as.for_stmt.label, outer_lbl, inner_lbl, 0);

            body_clone->as.block.has_label = true;
            body_clone->as.block.label = inner_lbl;
            body_clone->as.block.label_span = st->span;
            body_clone->as.block.codegen_id = iid;

            TargetFrame inner_tf;
            memset(&inner_tf, 0, sizeof(inner_tf));
            inner_tf.is_loop = false;
            inner_tf.has_label = true;
            inner_tf.label = inner_lbl;
            inner_tf.label_span = st->span;
            inner_tf.id = iid;
            inner_tf.parent = s->targets;
            s->targets = &inner_tf;

            if (!push_scope(s)) { s->targets = inner_tf.parent; ok = false; break; }

            if (st->as.for_stmt.has_index && !st->as.for_stmt.idx_is_discard) {
                CtVal iv;
                memset(&iv, 0, sizeof(iv));
                iv.kind = CTV_INT;
                iv.ty = s->ty_usize;
                iv.is_signed = false;
                iv.u64 = (uint64_t)k;
                iv.i64 = (int64_t)k;
                cev_sema_ct_bind_var(s, s->sema_ct_scope, st->as.for_stmt.idx_name, true, iv, NULL);
            }
            if (!st->as.for_stmt.val_is_discard) {
                CtVal fv;
                memset(&fv, 0, sizeof(fv));
                if (refl_kind == 1) {
                    fv.kind = CTV_FIELD_INFO;
                    fv.type_val = refl_ty;
                    fv.u64 = (uint64_t)k;
                    fv.i64 = (int64_t)cur_off;
                } else if (refl_kind == 2) {
                    fv.kind = CTV_VARIANT_INFO;
                    fv.type_val = refl_ty;
                    fv.u64 = (uint64_t)k;
                } else if (refl_kind == 3) {
                    fv.kind = CTV_TUPLE_ELEM_INFO;
                    fv.type_val = refl_ty;
                    fv.u64 = (uint64_t)k;
                    fv.i64 = (int64_t)cur_off;
                } else {
                    fv.kind = CTV_TYPE_NODE;
                    fv.ty = s->prog->reflect.type_node_ptr_ty;
                    fv.type_val = refl_ty->as.fn.param_types[k];
                }
                cev_sema_ct_bind_var(s, s->sema_ct_scope, st->as.for_stmt.val_name, true, fv, NULL);
            }

            for (size_t si = 0u; si < body_clone->as.block.stmt_count; si++) {
                if (!check_stmt(s, body_clone->as.block.stmts[si])) ok = false;
            }
            body_clone->sema_type = s->ty_void;
            body_clone->as.block.used_break = inner_tf.used_break;
            if (!inner_tf.used_break) body_clone->as.block.has_label = false;

            pop_scope(s);
            s->targets = inner_tf.parent;

            CevStmt *wrap = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
            if (wrap == NULL) { s->diags->oom = true; ok = false; break; }
            memset(wrap, 0, sizeof(*wrap));
            wrap->kind = STMT_EXPR;
            wrap->span = st->span;
            wrap->as.expr_stmt.expr = body_clone;
            ostmts[k] = wrap;
        }

        s->targets = outer_tf.parent;
        outer->sema_type = s->ty_void;
        outer->as.block.used_break = outer_tf.used_break;
        if (!outer_tf.used_break) outer->as.block.has_label = false;

        st->kind = STMT_EXPR;
        st->as.expr_stmt.expr = outer;
        *out_ok = ok;
        return true;
    }

    /* Case B: Heterogeneous tuple or empty 0-tuple (args...) */
    CevExpr *iter_probe = cev_ast_clone_expr(iter, s->arena, s->diags);
    if (iter_probe == NULL) { *out_ok = false; return true; }
    SemaDiagCheckpoint cp;
    sema_diag_checkpoint_begin(s, &cp);
    SemaType *probe_ty = check_expr(s, iter_probe);
    if (probe_ty == NULL || (probe_ty->kind != STY_TUPLE && probe_ty->kind != STY_VOID)) {
        sema_diag_checkpoint_rollback(s, &cp);
        return false;
    }
    sema_diag_checkpoint_commit(s, &cp);
    /* Now actually check the real iter expression once. */
    SemaType *it = check_expr(s, iter);
    if (it == NULL) { *out_ok = false; return true; }
    if (!finalize_default_type(s, iter)) { *out_ok = false; return true; }
    it = iter->sema_type;

    if (it->kind == STY_VOID) {
        /* 0-element tuple (e.g. empty args...): 0 iterations. */
        st->kind = STMT_EXPR;
        st->as.expr_stmt.expr = ct_make_empty_block(s, st->span);
        *out_ok = (st->as.expr_stmt.expr != NULL);
        return true;
    }

    bool by_ptr = st->as.for_stmt.val_by_ptr;
    if (by_ptr && !iter->is_lvalue) {
        cev_diag_errorf(s->diags, iter->span,
                        "cannot take element pointer '.&' over temporary tuple rvalue");
        *out_ok = false;
        return true;
    }
    if (by_ptr) {
        mark_lvalue_root_addr_taken(s, iter);
    }

    size_t elem_count = it->as.tuple.elem_count;
    size_t uid = s->next_target_id++;
    CevStr outer_lbl = ct_make_synth_label(s, "__cev_ctf", uid, 0u);
    CevStr holder_name = ct_make_synth_label(s, "__cev_tup", uid, 0u);

    CevExpr *outer = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    CevStmt **ostmts = cev_arena_alloc(s->arena, (elem_count + 1u) * sizeof(CevStmt *), sizeof(void *));
    if (outer == NULL || ostmts == NULL) { s->diags->oom = true; *out_ok = false; return true; }
    memset(outer, 0, sizeof(*outer));
    outer->kind = EXPR_BLOCK;
    outer->span = st->span;
    outer->as.block.has_label = true;
    outer->as.block.label = outer_lbl;
    outer->as.block.label_span = st->span;
    outer->as.block.stmts = ostmts;
    outer->as.block.stmt_count = elem_count + 1u;
    outer->as.block.codegen_id = uid;

    TargetFrame outer_tf;
    memset(&outer_tf, 0, sizeof(outer_tf));
    outer_tf.is_loop = false;
    outer_tf.has_label = true;
    outer_tf.label = outer_lbl;
    outer_tf.label_span = st->span;
    outer_tf.id = uid;
    outer_tf.parent = s->targets;
    s->targets = &outer_tf;

    if (!push_scope(s)) { s->targets = outer_tf.parent; *out_ok = false; return true; }

    /* Bind holder: pointer to tuple if by_ptr, else value copy of tuple (single eval). */
    CevStmt *holder_stmt = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
    if (holder_stmt == NULL) { pop_scope(s); s->targets = outer_tf.parent; s->diags->oom = true; *out_ok = false; return true; }
    memset(holder_stmt, 0, sizeof(*holder_stmt));
    holder_stmt->kind = STMT_VAR;
    holder_stmt->span = iter->span;
    holder_stmt->as.var_decl.is_const = true;
    holder_stmt->as.var_decl.name = holder_name;
    SemaType *holder_ty = it;
    if (by_ptr) {
        CevExpr *addr_e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        if (addr_e == NULL) { pop_scope(s); s->targets = outer_tf.parent; s->diags->oom = true; *out_ok = false; return true; }
        memset(addr_e, 0, sizeof(*addr_e));
        addr_e->kind = EXPR_POSTFIX_ADDR;
        addr_e->span = iter->span;
        addr_e->as.unary.target = iter;
        holder_ty = make_type(s, STY_PTR);
        if (holder_ty == NULL) { pop_scope(s); s->targets = outer_tf.parent; *out_ok = false; return true; }
        holder_ty->as.ptr.inner = iter->is_mutable ? it : with_const(s, it);
        addr_e->sema_type = holder_ty;
        holder_stmt->as.var_decl.init = addr_e;
    } else {
        holder_stmt->as.var_decl.init = iter;
    }
    holder_stmt->as.var_decl.resolved_type = holder_ty;
    declare_var(s, holder_name, holder_ty, true, iter->span, &holder_stmt->as.var_decl.local_id);
    ostmts[0] = holder_stmt;

    bool ok = true;
    for (size_t k = 0u; k < elem_count && ok; k++) {
        size_t iid = s->next_target_id++;
        CevStr inner_lbl = ct_make_synth_label(s, "__cev_cti", uid, k);
        CevExpr *body_clone = cev_ast_clone_expr(st->as.for_stmt.body, s->arena, s->diags);
        if (body_clone == NULL) { ok = false; break; }
        ct_rewrite_unrolled_jumps_expr(body_clone, st->as.for_stmt.has_label,
                                       st->as.for_stmt.label, outer_lbl, inner_lbl, 0);

        size_t orig_sc = body_clone->as.block.stmt_count;
        size_t extra = (!st->as.for_stmt.val_is_discard) ? 1u : 0u;
        CevStmt **istmts = cev_arena_alloc(s->arena, (orig_sc + extra) * sizeof(CevStmt *), sizeof(void *));
        if (istmts == NULL) { s->diags->oom = true; ok = false; break; }

        TargetFrame inner_tf;
        memset(&inner_tf, 0, sizeof(inner_tf));
        inner_tf.is_loop = false;
        inner_tf.has_label = true;
        inner_tf.label = inner_lbl;
        inner_tf.label_span = st->span;
        inner_tf.id = iid;
        inner_tf.parent = s->targets;
        s->targets = &inner_tf;

        if (!push_scope(s)) { s->targets = inner_tf.parent; ok = false; break; }

        if (st->as.for_stmt.has_index && !st->as.for_stmt.idx_is_discard) {
            CtVal iv;
            memset(&iv, 0, sizeof(iv));
            iv.kind = CTV_INT;
            iv.ty = s->ty_usize;
            iv.is_signed = false;
            iv.u64 = (uint64_t)k;
            iv.i64 = (int64_t)k;
            cev_sema_ct_bind_var(s, s->sema_ct_scope, st->as.for_stmt.idx_name, true, iv, NULL);
        }

        size_t pos = 0u;
        if (!st->as.for_stmt.val_is_discard) {
            CevExpr *hid = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
            CevExpr *tidx = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
            CevStmt *vdecl = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
            if (hid == NULL || tidx == NULL || vdecl == NULL) {
                s->diags->oom = true; pop_scope(s); s->targets = inner_tf.parent; ok = false; break;
            }
            memset(hid, 0, sizeof(*hid));
            memset(tidx, 0, sizeof(*tidx));
            memset(vdecl, 0, sizeof(*vdecl));
            hid->kind = EXPR_IDENT;
            hid->span = st->as.for_stmt.val_span;
            hid->as.ident.name = holder_name;

            CevExpr *base_tup = hid;
            if (by_ptr) {
                CevExpr *deref = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
                if (deref == NULL) { s->diags->oom = true; pop_scope(s); s->targets = inner_tf.parent; ok = false; break; }
                memset(deref, 0, sizeof(*deref));
                deref->kind = EXPR_POSTFIX_DEREF;
                deref->span = st->as.for_stmt.val_span;
                deref->as.unary.target = hid;
                base_tup = deref;
            }
            tidx->kind = EXPR_POSTFIX_TUPLE_INDEX;
            tidx->span = st->as.for_stmt.val_span;
            tidx->as.tuple_index.target = base_tup;
            tidx->as.tuple_index.index = k;

            CevExpr *init_e = tidx;
            if (by_ptr) {
                CevExpr *ae = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
                if (ae == NULL) { s->diags->oom = true; pop_scope(s); s->targets = inner_tf.parent; ok = false; break; }
                memset(ae, 0, sizeof(*ae));
                ae->kind = EXPR_POSTFIX_ADDR;
                ae->span = st->as.for_stmt.val_span;
                ae->as.unary.target = tidx;
                init_e = ae;
            }
            vdecl->kind = STMT_VAR;
            vdecl->span = st->as.for_stmt.val_span;
            vdecl->as.var_decl.is_const = true;
            vdecl->as.var_decl.name = st->as.for_stmt.val_name;
            vdecl->as.var_decl.init = init_e;
            if (!check_stmt(s, vdecl)) ok = false;
            if (s->scope->count > 0u) {
                s->scope->vars[s->scope->count - 1u].check_unused = false;
            }
            istmts[pos++] = vdecl;
        }
        for (size_t si = 0u; si < orig_sc; si++) {
            istmts[pos] = body_clone->as.block.stmts[si];
            if (!check_stmt(s, istmts[pos])) ok = false;
            pos++;
        }

        body_clone->as.block.stmts = istmts;
        body_clone->as.block.stmt_count = pos;
        body_clone->as.block.has_label = inner_tf.used_break;
        body_clone->as.block.label = inner_lbl;
        body_clone->as.block.label_span = st->span;
        body_clone->as.block.codegen_id = iid;
        body_clone->as.block.used_break = inner_tf.used_break;
        body_clone->sema_type = s->ty_void;

        pop_scope(s);
        s->targets = inner_tf.parent;

        CevStmt *wrap = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
        if (wrap == NULL) { s->diags->oom = true; ok = false; break; }
        memset(wrap, 0, sizeof(*wrap));
        wrap->kind = STMT_EXPR;
        wrap->span = st->span;
        wrap->as.expr_stmt.expr = body_clone;
        ostmts[1u + k] = wrap;
    }

    pop_scope(s);
    s->targets = outer_tf.parent;
    outer->sema_type = s->ty_void;
    outer->as.block.used_break = outer_tf.used_break;
    if (!outer_tf.used_break) outer->as.block.has_label = false;

    st->kind = STMT_EXPR;
    st->as.expr_stmt.expr = outer;
    *out_ok = ok;
    return true;
}

static bool is_pure_untyped_literal(const CevExpr *e) {
    if (e == NULL || e->sema_type == NULL) return false;
    if (!is_untyped_kind(e->sema_type->kind)) return false;
    return e->kind == EXPR_INT || e->kind == EXPR_CHAR || e->kind == EXPR_FLOAT ||
           e->kind == EXPR_NULL ||
           (e->kind == EXPR_DOT_VARIANT && !e->as.dot_variant.has_arg);
}

static bool ct_try_resolve_fn_arg(Sema *s, const CevExpr *arg, CevFnDecl **out_fn, bool *out_hard_err) {
    *out_fn = NULL;
    *out_hard_err = false;
    if (arg == NULL) return false;
    CevFnDecl *fn = NULL;
    if (arg->kind == EXPR_IDENT) {
        if (s->sema_ct_scope != NULL) {
            CtLocal *lv = cev_sema_ct_lookup_var(s->sema_ct_scope, arg->as.ident.name);
            if (lv != NULL && lv->val.kind == CTV_FN && lv->val.fn_decl != NULL) {
                *out_fn = lv->val.fn_decl;
                return true;
            }
        }
        if (lookup_var(s, arg->as.ident.name) != NULL || lookup_global(s, arg->as.ident.name) != NULL) {
            return false;
        }
        fn = lookup_fn(s, arg->as.ident.name);
        if (fn == NULL) return false;
    } else if (arg->kind == EXPR_POSTFIX_FIELD && arg->as.field.target->kind == EXPR_IDENT) {
        CevStr alias = arg->as.field.target->as.ident.name;
        if (lookup_var(s, alias) != NULL || lookup_global(s, alias) != NULL || lookup_fn(s, alias) != NULL) {
            return false;
        }
        uint32_t tpkg = 0u;
        if (!resolve_import_alias(s, alias, &tpkg)) return false;
        fn = lookup_fn_in_pkg(s, tpkg, arg->as.field.field);
        if (fn == NULL) return false;
        if (tpkg != s->cur_pkg_id && !fn->is_pub) {
            CevStr pn = pkg_display_name(s, tpkg);
            cev_diag_errorf(s->diags, arg->span,
                            "cannot access private function '%.*s' from package '%.*s'",
                            (int)fn->name.len, fn->name.ptr, (int)pn.len, pn.ptr);
            *out_hard_err = true;
            return false;
        }
    } else {
        return false;
    }

    if (fn->is_comptime) {
        cev_diag_errorf(s->diags, arg->span,
                        "cannot pass 'comptime fn' '%.*s' as a callable 'comptime' argument",
                        (int)fn->name.len, fn->name.ptr);
        *out_hard_err = true;
        return false;
    }
    if (fn->is_reentrant) {
        cev_diag_errorf(s->diags, arg->span,
                        "cannot pass 'reentrant fn' '%.*s' as a callable 'comptime' argument",
                        (int)fn->name.len, fn->name.ptr);
        *out_hard_err = true;
        return false;
    }
    bool is_root_hook = (fn->pkg_id == 0u &&
                         (cev_str_eq_cstr(fn->name, "main") || cev_str_eq_cstr(fn->name, "on_exit")));
    if (s->runtime_mode != CEV_RT_NONE && (is_root_hook || is_pkg_lifecycle_name(fn->name))) {
        cev_diag_errorf(s->diags, arg->span,
                        "cannot pass %s '%.*s' as a callable 'comptime' argument",
                        cev_str_eq_cstr(fn->name, "main") ? "entry function" : "lifecycle hook",
                        (int)fn->name.len, fn->name.ptr);
        *out_hard_err = true;
        return false;
    }
    *out_fn = fn;
    return true;
}

static const char *format_poly_inst_desc(Sema *s,
                                         const CevFnDecl *tmpl,
                                         SemaType *const *rt_types,
                                         size_t rt_count,
                                         const CtVal *ct_vals,
                                         size_t ct_count) {
    char buf[256];
    size_t pos = 0u;
    int n = snprintf(buf, sizeof(buf), "%.*s(", (int)tmpl->name.len, tmpl->name.ptr);
    if (n > 0) pos = ((size_t)n < sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1u);
    bool first = true;
    for (size_t i = 0u; i < rt_count && pos + 2u < sizeof(buf); i++) {
        if (!first) {
            n = snprintf(buf + pos, sizeof(buf) - pos, ", ");
            if (n > 0) pos += ((size_t)n < sizeof(buf) - pos) ? (size_t)n : (sizeof(buf) - pos - 1u);
        }
        first = false;
        const char *ts = (rt_types[i] != NULL) ? type_str(s, rt_types[i]) : "?";
        n = snprintf(buf + pos, sizeof(buf) - pos, "%s", ts);
        if (n > 0) pos += ((size_t)n < sizeof(buf) - pos) ? (size_t)n : (sizeof(buf) - pos - 1u);
    }
    for (size_t i = 0u; i < ct_count && pos + 2u < sizeof(buf); i++) {
        if (!first) {
            n = snprintf(buf + pos, sizeof(buf) - pos, ", ");
            if (n > 0) pos += ((size_t)n < sizeof(buf) - pos) ? (size_t)n : (sizeof(buf) - pos - 1u);
        }
        first = false;
        const CtVal *cv = &ct_vals[i];
        if (cv->kind == CTV_TYPE && cv->type_val != NULL) {
            n = snprintf(buf + pos, sizeof(buf) - pos, "%s", type_str(s, cv->type_val));
        } else if (cv->kind == CTV_INT) {
            if (cv->is_signed) n = snprintf(buf + pos, sizeof(buf) - pos, "%lld", (long long)cv->i64);
            else n = snprintf(buf + pos, sizeof(buf) - pos, "%llu", (unsigned long long)cv->u64);
        } else if (cv->kind == CTV_BOOL) {
            n = snprintf(buf + pos, sizeof(buf) - pos, "%s", cv->bval ? "true" : "false");
        } else if (cv->kind == CTV_STR) {
            size_t show = cv->slen > 16u ? 16u : cv->slen;
            n = snprintf(buf + pos, sizeof(buf) - pos, "\"%.*s%s\"",
                         (int)show, (const char *)cv->sbytes, cv->slen > 16u ? "..." : "");
        } else if (cv->kind == CTV_FN && cv->fn_decl != NULL) {
            n = snprintf(buf + pos, sizeof(buf) - pos, "%.*s",
                         (int)cv->fn_decl->name.len, cv->fn_decl->name.ptr);
        } else {
            n = snprintf(buf + pos, sizeof(buf) - pos, "comptime");
        }
        if (n > 0) pos += ((size_t)n < sizeof(buf) - pos) ? (size_t)n : (sizeof(buf) - pos - 1u);
    }
    if (pos + 1u < sizeof(buf)) {
        buf[pos++] = ')';
        buf[pos] = '\0';
    }
    char *copy = cev_arena_alloc(s->arena, pos + 1u, 1u);
    if (copy == NULL) {
        s->diags->oom = true;
        return "";
    }
    memcpy(copy, buf, pos + 1u);
    return copy;
}

static void attach_poly_inst_notes(Sema *s, size_t diag_start) {
    if (s->poly_inst_depth == 0u || s->diags->count <= diag_start) {
        return;
    }
    size_t target = SIZE_MAX;
    size_t scan_from = (diag_start > s->poly_noted_diag_end) ? diag_start : s->poly_noted_diag_end;
    for (size_t i = scan_from; i < s->diags->count; i++) {
        if (s->diags->items[i].severity == CEV_DIAG_ERROR) {
            target = i;
            break;
        }
    }
    if (target == SIZE_MAX) {
        return;
    }
    /* Emit innermost-to-outermost instantiation stack; fold middle frames when depth > 6. */
    const size_t max_unfolded = 6u;
    const size_t head_keep = 3u;
    const size_t tail_keep = 2u;
    size_t depth = s->poly_inst_depth;
    char msg[320];
    if (depth <= max_unfolded) {
        for (size_t rev = 0u; rev < depth; rev++) {
            const PolyInstFrame *fr = &s->poly_inst_stack[depth - 1u - rev];
            snprintf(msg, sizeof(msg), "in instantiation of '%s' called here", fr->desc);
            cev_diag_attach_note(s->diags, target, fr->call_span, msg);
        }
    } else {
        for (size_t rev = 0u; rev < head_keep; rev++) {
            const PolyInstFrame *fr = &s->poly_inst_stack[depth - 1u - rev];
            snprintf(msg, sizeof(msg), "in instantiation of '%s' called here", fr->desc);
            cev_diag_attach_note(s->diags, target, fr->call_span, msg);
        }
        size_t omitted = depth - head_keep - tail_keep;
        snprintf(msg, sizeof(msg), "... %zu instantiation frame(s) omitted", omitted);
        CevSpan zero_span = {0u, 0u, 0u, 0u, 0u};
        cev_diag_attach_note(s->diags, target, zero_span, msg);
        for (size_t rev = depth - tail_keep; rev < depth; rev++) {
            const PolyInstFrame *fr = &s->poly_inst_stack[depth - 1u - rev];
            snprintf(msg, sizeof(msg), "in instantiation of '%s' called here", fr->desc);
            cev_diag_attach_note(s->diags, target, fr->call_span, msg);
        }
    }
    s->poly_noted_diag_end = s->diags->count;
}

static SemaType *specialize_poly_inline_call(Sema *s, CevExpr *e, CevFnDecl *tmpl) {
    const char *kind_label = tmpl->is_reentrant ? "reentrant fn" : "inline fn";
    if (tmpl->is_reentrant) {
        if (s->runtime_mode == CEV_RT_NONE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot call 'reentrant fn' '%.*s' with '--runtime=none' / '--freestanding'",
                            (int)tmpl->name.len, tmpl->name.ptr);
            return NULL;
        }
        if (s->cur_fn != NULL && s->cur_fn->is_sync) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot call 'reentrant fn' '%.*s' from 'sync fn' '%.*s'",
                            (int)tmpl->name.len, tmpl->name.ptr,
                            (int)s->cur_fn->name.len, s->cur_fn->name.ptr);
            return NULL;
        }
    }
    if (s->poly_spec_depth >= 128u) {
        cev_diag_errorf(s->diags, e->span,
                        "polymorphic '%s' specialization depth exceeded (128) for '%.*s'",
                        kind_label, (int)tmpl->name.len, tmpl->name.ptr);
        return NULL;
    }
    bool has_variadic = (tmpl->param_count > 0u && tmpl->params[tmpl->param_count - 1u].is_variadic);
    size_t fixed_params = has_variadic ? (tmpl->param_count - 1u) : tmpl->param_count;
    if (has_variadic) {
        if (e->as.call.arg_count < fixed_params) {
            cev_diag_errorf(s->diags, e->span,
                            "%s '%.*s' expects at least %zu argument(s), got %zu",
                            kind_label, (int)tmpl->name.len, tmpl->name.ptr, fixed_params, e->as.call.arg_count);
            return NULL;
        }
    } else if (e->as.call.arg_count != tmpl->param_count) {
        cev_diag_errorf(s->diags, e->span,
                        "%s '%.*s' expects %zu argument(s), got %zu",
                        kind_label, (int)tmpl->name.len, tmpl->name.ptr, tmpl->param_count, e->as.call.arg_count);
        return NULL;
    }

    /* Evaluate call-site arguments in caller context. */
    size_t max_rt = tmpl->param_count;
    CevExpr **rt_args = (max_rt > 0u)
                            ? cev_arena_alloc(s->arena, max_rt * sizeof(CevExpr *), sizeof(void *))
                            : NULL;
    SemaType **rt_types = (max_rt > 0u)
                              ? cev_arena_alloc(s->arena, max_rt * sizeof(SemaType *), sizeof(void *))
                              : NULL;
    CevParam *rt_params = (max_rt > 0u)
                              ? cev_arena_alloc(s->arena, max_rt * sizeof(CevParam), sizeof(void *))
                              : NULL;
    CtVal *ct_vals = (max_rt > 0u)
                         ? cev_arena_alloc(s->arena, max_rt * sizeof(CtVal), sizeof(void *))
                         : NULL;
    CevStr *ct_names = (max_rt > 0u)
                           ? cev_arena_alloc(s->arena, max_rt * sizeof(CevStr), sizeof(void *))
                           : NULL;
    const CevExpr **ct_lits = (max_rt > 0u)
                                  ? cev_arena_alloc(s->arena, max_rt * sizeof(const CevExpr *), sizeof(void *))
                                  : NULL;
    if (max_rt > 0u && (rt_args == NULL || rt_types == NULL || rt_params == NULL ||
                        ct_vals == NULL || ct_names == NULL || ct_lits == NULL)) {
        s->diags->oom = true;
        return NULL;
    }

    size_t rt_count = 0u;
    size_t ct_count = 0u;
    bool has_lit_subst = false;

    /* Maintain a small temporary comptime scope for dependent param types (e.g. x: Vec(T)). */
    CtScope *dep_ct_scope = NULL;
    if (!cev_sema_ct_push_scope_ptr(s, &dep_ct_scope)) return NULL;

    for (size_t i = 0u; i < fixed_params; i++) {
        const CevParam *p = &tmpl->params[i];
        CevExpr *arg = e->as.call.args[i];
        if (p->is_comptime) {
            SemaType *pty = NULL;
            if (p->type != NULL) {
                uint32_t spkg = s->cur_pkg_id, sfile = s->cur_file_id;
                CtScope *ssct = s->sema_ct_scope;
                bool sallow = s->allow_type_type;
                s->cur_pkg_id = tmpl->pkg_id;
                s->cur_file_id = tmpl->file_id;
                s->sema_ct_scope = dep_ct_scope;
                s->allow_type_type = true;
                pty = resolve_type(s, p->type);
                s->cur_pkg_id = spkg;
                s->cur_file_id = sfile;
                s->sema_ct_scope = ssct;
                s->allow_type_type = sallow;
                if (pty == NULL) return NULL;
                if (!cev_sema_ct_type_is_supported_val(s, pty)) {
                    cev_diag_errorf(s->diags, p->span,
                                    "unsupported 'comptime' parameter type '%s'", type_str(s, pty));
                    return NULL;
                }
            }
            CtVal cv;
            memset(&cv, 0, sizeof(cv));
            if (pty != NULL && pty->kind == STY_TYPE) {
                SemaType *at = NULL;
                if (!cev_sema_ct_eval_type_arg(s, arg, &at)) return NULL;
                cv.kind = CTV_TYPE;
                cv.ty = s->ty_type;
                cv.type_val = at;
            } else {
                CevFnDecl *fn_arg = NULL;
                bool hard_err = false;
                if (pty == NULL && ct_try_resolve_fn_arg(s, arg, &fn_arg, &hard_err)) {
                    cv.kind = CTV_FN;
                    cv.fn_decl = fn_arg;
                } else {
                    if (hard_err) return NULL;
                    if (!cev_sema_ct_eval_scalar_arg(s, arg, pty, &cv)) return NULL;
                }
            }
            ct_names[ct_count] = p->name;
            ct_vals[ct_count] = cv;
            ct_lits[ct_count] = NULL;
            ct_count++;
            cev_sema_ct_bind_var(s, dep_ct_scope, p->name, true, cv, NULL);
        } else if (p->type == NULL) {
            SemaType *at = check_expr(s, arg);
            if (at == NULL) return NULL;
            if (is_pure_untyped_literal(arg)) {
                CtVal dummy;
                memset(&dummy, 0, sizeof(dummy));
                ct_names[ct_count] = p->name;
                ct_vals[ct_count] = dummy;
                ct_lits[ct_count] = arg;
                ct_count++;
                has_lit_subst = true;
            } else {
                if (!finalize_default_type(s, arg)) return NULL;
                rt_args[rt_count] = arg;
                rt_types[rt_count] = arg->sema_type;
                rt_params[rt_count] = *p;
                rt_params[rt_count].resolved_type = arg->sema_type;
                rt_count++;
            }
        } else {
            uint32_t spkg = s->cur_pkg_id, sfile = s->cur_file_id;
            CtScope *ssct = s->sema_ct_scope;
            s->cur_pkg_id = tmpl->pkg_id;
            s->cur_file_id = tmpl->file_id;
            s->sema_ct_scope = dep_ct_scope;
            SemaType *pty = resolve_type(s, p->type);
            s->cur_pkg_id = spkg;
            s->cur_file_id = sfile;
            s->sema_ct_scope = ssct;
            if (pty == NULL) return NULL;
            if (check_expr(s, arg) == NULL) return NULL;
            if (!coerce_expr(s, arg, pty)) return NULL;
            rt_args[rt_count] = arg;
            rt_types[rt_count] = pty;
            rt_params[rt_count] = *p;
            rt_params[rt_count].resolved_type = pty;
            rt_count++;
        }
    }

    if (has_variadic) {
        const CevParam *vp = &tmpl->params[fixed_params];
        size_t rem = e->as.call.arg_count - fixed_params;
        CevExpr *pack_expr = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
        if (pack_expr == NULL) { s->diags->oom = true; return NULL; }
        memset(pack_expr, 0, sizeof(*pack_expr));
        pack_expr->kind = EXPR_TUPLE_LIT;
        pack_expr->span = e->span;
        SemaType *pack_ty = s->ty_void;
        if (rem > 0u) {
            CevExpr **pe = cev_arena_alloc(s->arena, rem * sizeof(CevExpr *), sizeof(void *));
            SemaType **pt = cev_arena_alloc(s->arena, rem * sizeof(SemaType *), sizeof(void *));
            if (pe == NULL || pt == NULL) { s->diags->oom = true; return NULL; }
            for (size_t i = 0u; i < rem; i++) {
                CevExpr *a = e->as.call.args[fixed_params + i];
                if (check_expr(s, a) == NULL) return NULL;
                if (!finalize_default_type(s, a)) return NULL;
                pe[i] = a;
                pt[i] = a->sema_type;
            }
            pack_expr->as.tuple_lit.elems = pe;
            pack_expr->as.tuple_lit.elem_count = rem;
            pack_ty = make_type(s, STY_TUPLE);
            if (pack_ty == NULL) return NULL;
            pack_ty->as.tuple.elems = pt;
            pack_ty->as.tuple.elem_count = rem;
        }
        pack_expr->sema_type = pack_ty;
        rt_args[rt_count] = pack_expr;
        rt_types[rt_count] = pack_ty;
        rt_params[rt_count] = *vp;
        rt_params[rt_count].is_variadic = false;
        rt_params[rt_count].resolved_type = pack_ty;
        rt_count++;
    }

    /* Check specialization cache when no untyped literal substitution is active. */
    uint64_t shash = 14695981039346656037ULL;
    shash ^= (uint64_t)(uintptr_t)tmpl;
    shash *= 1099511628211ULL;
    for (size_t i = 0u; i < rt_count; i++) {
        shash ^= cev_sema_ct_hash_type(rt_types[i]);
        shash *= 1099511628211ULL;
    }
    for (size_t i = 0u; i < ct_count; i++) {
        shash ^= cev_sema_ct_hash_val(&ct_vals[i]);
        shash *= 1099511628211ULL;
    }

    size_t cache_idx = SIZE_MAX;
    if (!has_lit_subst) {
        for (size_t ci = 0u; ci < s->poly_spec_count; ci++) {
            const PolyInlineSpecEntry *ent = &s->poly_specs[ci];
            if (ent->state == 0u || ent->hash != shash || ent->tmpl != tmpl ||
                ent->rt_arg_count != rt_count || ent->ct_arg_count != ct_count) {
                continue;
            }
            bool match = true;
            for (size_t k = 0u; k < rt_count && match; k++) {
                if (!same_base_type(ent->rt_arg_types[k], rt_types[k], true)) match = false;
            }
            for (size_t k = 0u; k < ct_count && match; k++) {
                if (!cev_sema_ct_val_eq(&ent->ct_args[k], &ct_vals[k])) match = false;
            }
            if (!match) continue;
            if (ent->state == 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "recursive polymorphic 'inline fn' '%.*s' with identical argument types is not allowed",
                                (int)tmpl->name.len, tmpl->name.ptr);
                return NULL;
            }
            if (ent->state == 3u) {
                const char *fdesc = format_poly_inst_desc(s, tmpl, rt_types, rt_count, ct_vals, ct_count);
                cev_diag_errorf_note(s->diags, e->span, tmpl->span,
                                     "template defined here",
                                     "instantiation of '%s' failed", fdesc);
                return NULL;
            }
            CevFnDecl *spec = ent->spec_fn;
            if (e->as.call.callee->kind == EXPR_POSTFIX_FIELD) {
                e->as.call.callee->as.field.is_pkg_fn = true;
                e->as.call.callee->as.field.fn_decl = spec;
            } else if (e->as.call.callee->kind == EXPR_IDENT) {
                e->as.call.callee->as.ident.is_local = false;
                e->as.call.callee->as.ident.name = spec->name;
            }
            e->as.call.callee->sema_type = make_fn_decl_type(s, spec);
            e->as.call.args = rt_args;
            e->as.call.arg_count = rt_count;
            e->sema_type = spec->resolved_ret_type;
            return e->sema_type;
        }
        if (s->poly_spec_count == s->poly_spec_cap) {
            size_t ncap = s->poly_spec_cap == 0u ? 16u : s->poly_spec_cap * 2u;
            PolyInlineSpecEntry *ns = cev_arena_alloc(s->arena, ncap * sizeof(PolyInlineSpecEntry), sizeof(void *));
            if (ns == NULL) { s->diags->oom = true; return NULL; }
            if (s->poly_spec_count > 0u) memcpy(ns, s->poly_specs, s->poly_spec_count * sizeof(PolyInlineSpecEntry));
            s->poly_specs = ns;
            s->poly_spec_cap = ncap;
        }
        cache_idx = s->poly_spec_count++;
        s->poly_specs[cache_idx].tmpl = tmpl;
        s->poly_specs[cache_idx].rt_arg_types = rt_types;
        s->poly_specs[cache_idx].rt_arg_count = rt_count;
        s->poly_specs[cache_idx].ct_args = ct_vals;
        s->poly_specs[cache_idx].ct_arg_count = ct_count;
        s->poly_specs[cache_idx].hash = shash;
        s->poly_specs[cache_idx].state = 1u; /* SPECIALIZING */
        s->poly_specs[cache_idx].spec_fn = NULL;
    }

    /* Build specialized concrete inline CevFnDecl. */
    CevFnDecl *spec = cev_arena_alloc(s->arena, sizeof(CevFnDecl), sizeof(void *));
    if (spec == NULL) { s->diags->oom = true; return NULL; }
    memset(spec, 0, sizeof(*spec));
    char sname[96];
    int snlen = snprintf(sname, sizeof(sname), "%.*s__poly_%zu",
                         (int)tmpl->name.len, tmpl->name.ptr, s->next_poly_id++);
    char *sncopy = cev_arena_alloc(s->arena, (size_t)snlen + 1u, 1u);
    if (sncopy == NULL) { s->diags->oom = true; return NULL; }
    memcpy(sncopy, sname, (size_t)snlen + 1u);
    spec->name = cev_str_from(sncopy, (size_t)snlen);
    spec->pkg_id = tmpl->pkg_id;
    spec->file_id = tmpl->file_id;
    spec->is_pub = tmpl->is_pub;
    spec->is_inline = tmpl->is_inline;
    spec->is_reentrant = tmpl->is_reentrant;
    spec->is_poly_template = false;
    spec->params = rt_params;
    spec->param_count = rt_count;
    spec->span = tmpl->span;
    spec->body = cev_ast_clone_expr(tmpl->body, s->arena, s->diags);
    if (spec->body == NULL) return NULL;

    /* Save caller Sema state and type-check specialized body in defining package scope. */
    uint32_t saved_pkg = s->cur_pkg_id;
    uint32_t saved_file = s->cur_file_id;
    uint32_t saved_poly_caller_pkg = s->poly_caller_pkg_id;
    bool saved_has_poly_caller = s->has_poly_caller_pkg;
    CevFnDecl *saved_fn = s->cur_fn;
    SemaType *saved_ret = s->cur_ret_type;
    size_t saved_receive_count = s->cur_receive_count;
    SemaScope *saved_scope = s->scope;
    CtScope *saved_ct_scope = s->sema_ct_scope;
    TargetFrame *saved_targets = s->targets;
    bool saved_infer = s->inferring_ret_type;
    SemaType *saved_infer_ty = s->inferred_ret_type;
    bool saved_infer_seen = s->inferred_ret_seen;
    CevExpr **saved_infer_exprs = s->inferred_ret_exprs;
    size_t saved_infer_cnt = s->inferred_ret_expr_count;
    size_t saved_infer_cap = s->inferred_ret_expr_cap;

    const char *inst_desc = format_poly_inst_desc(s, tmpl, rt_types, rt_count, ct_vals, ct_count);
    bool pushed_inst = false;
    if (s->poly_inst_depth < 64u) {
        s->poly_inst_stack[s->poly_inst_depth].call_span = e->span;
        s->poly_inst_stack[s->poly_inst_depth].desc = inst_desc;
        s->poly_inst_depth++;
        pushed_inst = true;
    }
    size_t diag_start = s->diags->count;

    s->poly_spec_depth++;
    s->cur_pkg_id = tmpl->pkg_id;
    s->cur_file_id = tmpl->file_id;
    if (!saved_has_poly_caller) {
        s->poly_caller_pkg_id = saved_pkg;
        s->has_poly_caller_pkg = true;
    }
    s->cur_fn = spec;
    s->cur_receive_count = 0u;
    s->scope = NULL;
    s->sema_ct_scope = NULL;
    s->targets = NULL;

    bool ok = push_scope(s);
    if (ok) {
        for (size_t i = 0u; i < ct_count; i++) {
            cev_sema_ct_bind_var(s, s->sema_ct_scope, ct_names[i], true, ct_vals[i], ct_lits[i]);
        }
        if (tmpl->is_reentrant) {
            s->inferring_ret_type = false;
            spec->resolved_qe_type = (tmpl->qe_type != NULL) ? resolve_type(s, tmpl->qe_type) : s->ty_void;
            spec->resolved_reply_type = (tmpl->reply_type != NULL) ? resolve_type(s, tmpl->reply_type) : s->ty_void;
            if (tmpl->init_err_type != NULL) {
                spec->resolved_init_err = resolve_type(s, tmpl->init_err_type);
                if (spec->resolved_init_err == NULL) ok = false;
            }
            if (spec->resolved_qe_type == NULL || spec->resolved_reply_type == NULL) {
                ok = false;
            } else if (ok) {
                SemaType *hty = make_type(s, STY_REENTRANT);
                if (hty == NULL) {
                    ok = false;
                } else {
                    hty->as.reentrant.qe_type = spec->resolved_qe_type;
                    hty->as.reentrant.reply_type = spec->resolved_reply_type;
                    spec->resolved_handle_type = hty;
                    if (tmpl->init_err_type != NULL) {
                        spec->resolved_ret_type = make_result_type(
                            s, hty, spec->resolved_init_err, tmpl->span, tmpl->span, tmpl->init_err_type->span);
                        if (spec->resolved_ret_type == NULL) ok = false;
                    } else {
                        spec->resolved_ret_type = hty;
                    }
                }
            }
            s->cur_ret_type = spec->resolved_ret_type;
        } else if (tmpl->has_inferred_ret) {
            s->inferring_ret_type = true;
            s->inferred_ret_type = NULL;
            s->inferred_ret_seen = false;
            s->inferred_ret_exprs = NULL;
            s->inferred_ret_expr_count = 0u;
            s->inferred_ret_expr_cap = 0u;
            s->cur_ret_type = s->ty_void;
        } else {
            s->inferring_ret_type = false;
            spec->resolved_ret_type = resolve_type(s, tmpl->return_type);
            if (spec->resolved_ret_type == NULL) ok = false;
            s->cur_ret_type = spec->resolved_ret_type;
        }
    }

    for (size_t i = 0u; ok && i < rt_count; i++) {
        if (!declare_var(s, spec->params[i].name, spec->params[i].resolved_type,
                         false, spec->params[i].span, &spec->params[i].local_id)) {
            ok = false;
        }
    }

    size_t errs_before = s->diags->error_count;
    if (ok) {
        for (size_t si = 0u; si < spec->body->as.block.stmt_count; si++) {
            if (!check_stmt(s, spec->body->as.block.stmts[si])) {
                ok = false;
            }
        }
        spec->body->sema_type = s->ty_void;
    }

    if (ok && tmpl->has_inferred_ret) {
        if (s->inferred_ret_type == NULL) {
            if (s->inferred_ret_expr_count > 0u) {
                if (!finalize_default_type(s, s->inferred_ret_exprs[0])) ok = false;
                s->inferred_ret_type = s->inferred_ret_exprs[0]->sema_type;
                for (size_t ri = 1u; ok && ri < s->inferred_ret_expr_count; ri++) {
                    if (!coerce_expr(s, s->inferred_ret_exprs[ri], s->inferred_ret_type)) ok = false;
                }
            } else {
                s->inferred_ret_type = s->ty_void;
            }
        }
        spec->resolved_ret_type = s->inferred_ret_type;
    }

    if (ok && tmpl->is_reentrant) {
        if (s->cur_receive_count == 0u) {
            cev_diag_errorf(s->diags, tmpl->span,
                            "reentrant function '%.*s' must contain exactly one 'receive' expression",
                            (int)tmpl->name.len, tmpl->name.ptr);
            ok = false;
        }
    } else if (ok && spec->resolved_ret_type != NULL &&
               spec->resolved_ret_type->kind != STY_VOID &&
               !block_always_returns(spec->body)) {
        cev_diag_errorf(s->diags, tmpl->span,
                        "non-void inline function '%.*s' may exit without returning a value",
                        (int)tmpl->name.len, tmpl->name.ptr);
        ok = false;
    }

    if (s->diags->error_count > errs_before) ok = false;
    if (!ok || spec->resolved_ret_type == NULL) {
        attach_poly_inst_notes(s, diag_start);
    }
    if (pushed_inst) {
        s->poly_inst_depth--;
    }
    pop_scope(s);

    s->poly_spec_depth--;
    s->cur_pkg_id = saved_pkg;
    s->cur_file_id = saved_file;
    s->poly_caller_pkg_id = saved_poly_caller_pkg;
    s->has_poly_caller_pkg = saved_has_poly_caller;
    s->cur_fn = saved_fn;
    s->cur_ret_type = saved_ret;
    s->cur_receive_count = saved_receive_count;
    s->scope = saved_scope;
    s->sema_ct_scope = saved_ct_scope;
    s->targets = saved_targets;
    s->inferring_ret_type = saved_infer;
    s->inferred_ret_type = saved_infer_ty;
    s->inferred_ret_seen = saved_infer_seen;
    s->inferred_ret_exprs = saved_infer_exprs;
    s->inferred_ret_expr_count = saved_infer_cnt;
    s->inferred_ret_expr_cap = saved_infer_cap;

    if (!ok || spec->resolved_ret_type == NULL) {
        /* Never poison poly_specs with FAILED during a speculative probe that rolls back diagnostics. */
        if (cache_idx != SIZE_MAX) {
            s->poly_specs[cache_idx].state = (s->speculative_diag_depth > 0u) ? 0u : 3u;
        }
        return NULL;
    }

    /* Append specialized concrete inline fn to prog->fns for callgraph/escape/MIR. */
    size_t new_fn_count = s->prog->fn_count + 1u;
    CevFnDecl **nfns = cev_arena_alloc(s->arena, new_fn_count * sizeof(CevFnDecl *), sizeof(void *));
    if (nfns == NULL) { s->diags->oom = true; return NULL; }
    if (s->prog->fn_count > 0u) memcpy(nfns, s->prog->fns, s->prog->fn_count * sizeof(CevFnDecl *));
    nfns[s->prog->fn_count] = spec;
    s->prog->fns = nfns;
    s->prog->fn_count = new_fn_count;

    if (cache_idx != SIZE_MAX) {
        s->poly_specs[cache_idx].state = 2u;
        s->poly_specs[cache_idx].spec_fn = spec;
    }

    if (e->as.call.callee->kind == EXPR_POSTFIX_FIELD) {
        e->as.call.callee->as.field.is_pkg_fn = true;
        e->as.call.callee->as.field.fn_decl = spec;
    } else if (e->as.call.callee->kind == EXPR_IDENT) {
        e->as.call.callee->as.ident.is_local = false;
        e->as.call.callee->as.ident.name = spec->name;
    }
    e->as.call.callee->sema_type = make_fn_decl_type(s, spec);
    e->as.call.args = rt_args;
    e->as.call.arg_count = rt_count;
    e->sema_type = spec->resolved_ret_type;
    return e->sema_type;
}

/*
 * Synthesize (or reuse) a single-frame async wrapper thunk for a concrete
 * 'inline fn' so it can be launched directly via spawn / await.all / await.any
 * or executed via @offload without exposing 'inline' as a caller-visible
 * concurrency barrier. The thunk body simply invokes 'inl_decl' directly, so
 * MIR lowering expands 'inl_decl' in-place into the thunk's single frame.
 */
static CevFnDecl *get_or_create_inline_thunk(Sema *s, CevFnDecl *inl_decl) {
    if (inl_decl == NULL) return NULL;
    if (inl_decl->inline_thunk != NULL) {
        return inl_decl->inline_thunk;
    }

    CevFnDecl *thunk = cev_arena_alloc(s->arena, sizeof(CevFnDecl), sizeof(void *));
    if (thunk == NULL) { s->diags->oom = true; return NULL; }
    memset(thunk, 0, sizeof(*thunk));

    size_t tid = s->next_poly_id++;
    int nlen = snprintf(NULL, 0, "%.*s__inline_thunk_%zu",
                        (int)inl_decl->name.len, inl_decl->name.ptr, tid);
    if (nlen <= 0) { s->diags->oom = true; return NULL; }
    char *ncopy = cev_arena_alloc(s->arena, (size_t)nlen + 1u, 1u);
    if (ncopy == NULL) { s->diags->oom = true; return NULL; }
    (void)snprintf(ncopy, (size_t)nlen + 1u, "%.*s__inline_thunk_%zu",
                   (int)inl_decl->name.len, inl_decl->name.ptr, tid);
    thunk->name = cev_str_from(ncopy, (size_t)nlen);

    CevStr pfx = (inl_decl->pkg_id < s->prog->pkg_count)
                     ? s->prog->pkgs[inl_decl->pkg_id].mangle_prefix
                     : cev_str_from("", 0u);
    if (pfx.len > 0u) {
        size_t llen = pfx.len + (size_t)nlen;
        char *lcopy = cev_arena_alloc(s->arena, llen + 1u, 1u);
        if (lcopy == NULL) { s->diags->oom = true; return NULL; }
        memcpy(lcopy, pfx.ptr, pfx.len);
        memcpy(lcopy + pfx.len, ncopy, (size_t)nlen + 1u);
        thunk->link_name = cev_str_from(lcopy, llen);
    } else {
        thunk->link_name = thunk->name;
    }

    thunk->pkg_id = inl_decl->pkg_id;
    thunk->file_id = inl_decl->file_id;
    thunk->is_pub = false;
    thunk->is_sync = false;
    thunk->is_inline = false;
    thunk->is_inline_thunk = true;
    thunk->is_poly_template = false;
    thunk->resolved_ret_type = inl_decl->resolved_ret_type;
    thunk->span = inl_decl->span;

    size_t pc = inl_decl->param_count;
    thunk->param_count = pc;
    thunk->local_count = pc;
    CevExpr **call_args = NULL;
    if (pc > 0u) {
        thunk->params = cev_arena_alloc(s->arena, pc * sizeof(CevParam), sizeof(void *));
        thunk->local_types = cev_arena_alloc(s->arena, pc * sizeof(SemaType *), sizeof(void *));
        thunk->local_flags = cev_arena_alloc(s->arena, pc * sizeof(uint8_t), 1u);
        call_args = cev_arena_alloc(s->arena, pc * sizeof(CevExpr *), sizeof(void *));
        if (thunk->params == NULL || thunk->local_types == NULL ||
            thunk->local_flags == NULL || call_args == NULL) {
            s->diags->oom = true;
            return NULL;
        }
        memset(thunk->params, 0, pc * sizeof(CevParam));
        memset(thunk->local_flags, 0, pc * sizeof(uint8_t));
        for (size_t k = 0u; k < pc; k++) {
            thunk->params[k].name = inl_decl->params[k].name;
            thunk->params[k].resolved_type = inl_decl->params[k].resolved_type;
            thunk->params[k].local_id = k;
            thunk->params[k].span = inl_decl->params[k].span;
            thunk->local_types[k] = inl_decl->params[k].resolved_type;

            CevExpr *arg_e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
            if (arg_e == NULL) { s->diags->oom = true; return NULL; }
            memset(arg_e, 0, sizeof(*arg_e));
            arg_e->kind = EXPR_IDENT;
            arg_e->span = inl_decl->params[k].span;
            arg_e->as.ident.name = inl_decl->params[k].name;
            arg_e->as.ident.is_local = true;
            arg_e->as.ident.local_id = k;
            arg_e->sema_type = inl_decl->params[k].resolved_type;
            arg_e->is_lvalue = true;
            arg_e->is_mutable = false;
            call_args[k] = arg_e;
        }
    }

    SemaType *inl_ft = make_fn_decl_type(s, inl_decl);
    if (inl_ft == NULL) return NULL;

    CevExpr *callee_e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    CevExpr *call_e = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    CevStmt *stmt = cev_arena_alloc(s->arena, sizeof(CevStmt), sizeof(void *));
    CevStmt **stmts = cev_arena_alloc(s->arena, sizeof(CevStmt *), sizeof(void *));
    CevExpr *body = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
    if (callee_e == NULL || call_e == NULL || stmt == NULL || stmts == NULL || body == NULL) {
        s->diags->oom = true;
        return NULL;
    }
    memset(callee_e, 0, sizeof(*callee_e));
    callee_e->kind = EXPR_IDENT;
    callee_e->span = inl_decl->span;
    callee_e->as.ident.name = inl_decl->name;
    callee_e->as.ident.is_local = false;
    callee_e->sema_type = inl_ft;

    memset(call_e, 0, sizeof(*call_e));
    call_e->kind = EXPR_CALL;
    call_e->span = inl_decl->span;
    call_e->as.call.callee = callee_e;
    call_e->as.call.args = call_args;
    call_e->as.call.arg_count = pc;
    call_e->sema_type = inl_decl->resolved_ret_type;

    memset(stmt, 0, sizeof(*stmt));
    stmt->span = inl_decl->span;
    if (inl_decl->resolved_ret_type == NULL || inl_decl->resolved_ret_type->kind == STY_VOID) {
        stmt->kind = STMT_EXPR;
        stmt->as.expr_stmt.expr = call_e;
    } else {
        stmt->kind = STMT_RETURN;
        stmt->as.ret.value = call_e;
    }
    stmts[0] = stmt;

    memset(body, 0, sizeof(*body));
    body->kind = EXPR_BLOCK;
    body->span = inl_decl->span;
    body->as.block.stmts = stmts;
    body->as.block.stmt_count = 1u;
    body->sema_type = s->ty_void;
    thunk->body = body;

    size_t new_fn_count = s->prog->fn_count + 1u;
    CevFnDecl **nfns = cev_arena_alloc(s->arena, new_fn_count * sizeof(CevFnDecl *), sizeof(void *));
    if (nfns == NULL) { s->diags->oom = true; return NULL; }
    if (s->prog->fn_count > 0u) {
        memcpy(nfns, s->prog->fns, s->prog->fn_count * sizeof(CevFnDecl *));
    }
    nfns[s->prog->fn_count] = thunk;
    s->prog->fns = nfns;
    s->prog->fn_count = new_fn_count;

    inl_decl->inline_thunk = thunk;
    return thunk;
}

static bool rewrite_inline_call_to_thunk(Sema *s, CevExpr *call, CevFnDecl *inl_decl) {
    CevFnDecl *thunk = get_or_create_inline_thunk(s, inl_decl);
    if (thunk == NULL) return false;
    if (call->as.call.callee->kind == EXPR_POSTFIX_FIELD) {
        call->as.call.callee->as.field.is_pkg_fn = true;
        call->as.call.callee->as.field.fn_decl = thunk;
    } else if (call->as.call.callee->kind == EXPR_IDENT) {
        call->as.call.callee->as.ident.is_local = false;
        call->as.call.callee->as.ident.name = thunk->name;
    }
    SemaType *ft = make_fn_decl_type(s, thunk);
    if (ft == NULL) return false;
    call->as.call.callee->sema_type = ft;
    return true;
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
        if (s->sema_ct_scope != NULL) {
            CtLocal *ctv = cev_sema_ct_lookup_var(s->sema_ct_scope, e->as.ident.name);
            if (ctv != NULL) {
                if (ctv->lit_subst != NULL) {
                    CevExpr *cl = cev_ast_clone_expr(ctv->lit_subst, s->arena, s->diags);
                    if (cl == NULL) return NULL;
                    CevSpan sp = e->span;
                    *e = *cl;
                    e->span = sp;
                    return check_expr(s, e);
                }
                if (ctv->val.kind == CTV_TYPE) {
                    cev_diag_errorf(s->diags, e->span,
                                    "compile-time 'type' '%.*s' cannot be used as a runtime value",
                                    (int)e->as.ident.name.len, e->as.ident.name.ptr);
                    return NULL;
                }
                if (ctv->val.kind == CTV_FN) {
                    cev_diag_errorf(s->diags, e->span,
                                    "compile-time function '%.*s' can only be called or passed to a 'comptime' parameter",
                                    (int)e->as.ident.name.len, e->as.ident.name.ptr);
                    return NULL;
                }
                if (lookup_var(s, e->as.ident.name) == NULL &&
                    (ctv->val.kind == CTV_INT || ctv->val.kind == CTV_BOOL ||
                     ctv->val.kind == CTV_STR || ctv->val.kind == CTV_TYPE_NODE ||
                     ctv->val.kind == CTV_ARRAY)) {
                    CevExpr *ce = ct_make_const_expr_from_val(s, &ctv->val, e->span);
                    if (ce == NULL) return NULL;
                    *e = *ce;
                    if (ctv->val.kind == CTV_ARRAY ||
                        (ctv->val.kind == CTV_TYPE_NODE && ctv->val.bval) ||
                        (e->kind == EXPR_POSTFIX_FIELD && e->as.field.is_enum_val)) {
                        return e->sema_type;
                    }
                    SemaType *rt = check_expr(s, e);
                    if (rt != NULL && ctv->val.kind == CTV_INT &&
                        ctv->val.ty != NULL && ctv->val.ty->kind == STY_INT) {
                        if (!coerce_expr(s, e, ctv->val.ty)) return NULL;
                        rt = e->sema_type;
                    }
                    return rt;
                }
            }
        }
        SemaVar *v = lookup_var(s, e->as.ident.name);
        if (v != NULL) {
            if (v->type != NULL && v->type->kind == STY_ERROR) {
                return NULL;
            }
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
            if (fn->is_c_variadic) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot take C variadic extern function '%.*s' as a function pointer value",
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
        if (!sema_check_opaque_struct(s, sd, e->span, "construct")) return NULL;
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
        if (tt->as.ptr.inner->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot dereference pointer to opaque type '%s'; .@cast to a concrete pointer first",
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
        if (!check_lvalue_aligned_for_ptr(s, target, tt, e->span, "take address '.&'")) {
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
        if (s->sema_ct_scope != NULL) {
            CtVal icv;
            if (cev_sema_ct_try_eval_expr(s, e, &icv) &&
                (icv.kind == CTV_INT || icv.kind == CTV_BOOL || icv.kind == CTV_STR ||
                 icv.kind == CTV_TYPE_NODE || icv.kind == CTV_ARRAY)) {
                CevExpr *ce = ct_make_const_expr_from_val(s, &icv, e->span);
                if (ce == NULL) return NULL;
                *e = *ce;
                if (icv.kind == CTV_ARRAY ||
                    (icv.kind == CTV_TYPE_NODE && icv.bval) ||
                    (e->kind == EXPR_POSTFIX_FIELD && e->as.field.is_enum_val)) {
                    return e->sema_type;
                }
                SemaType *rt = check_expr(s, e);
                if (rt != NULL && icv.kind == CTV_INT &&
                    icv.ty != NULL && icv.ty->kind == STY_INT) {
                    if (!coerce_expr(s, e, icv.ty)) return NULL;
                    rt = e->sema_type;
                }
                return rt;
            }
        }
        CevExpr *target = e->as.index.target;
        CevExpr *idx = e->as.index.index;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (tt->kind == STY_VOID) {
            cev_diag_errorf(s->diags, e->span, "cannot index empty tuple '()'");
            return NULL;
        }
        if (tt->kind == STY_TUPLE) {
            if (!finalize_default_type(s, target)) return NULL;
            tt = target->sema_type;
            CtVal icv;
            if (!cev_sema_ct_try_eval_expr(s, idx, &icv)) {
                size_t errs_before = s->diags->error_count;
                (void)check_expr(s, idx);
                if (s->diags->error_count == errs_before) {
                    cev_diag_errorf(s->diags, idx->span,
                                    "tuple index must be a compile-time integer constant");
                }
                return NULL;
            }
            if (icv.kind != CTV_INT) {
                cev_diag_errorf(s->diags, idx->span,
                                "tuple index must be a compile-time integer constant");
                return NULL;
            }
            if (icv.is_signed && icv.i64 < 0) {
                cev_diag_errorf(s->diags, idx->span, "tuple index cannot be negative");
                return NULL;
            }
            if (icv.u64 >= (uint64_t)tt->as.tuple.elem_count) {
                cev_diag_errorf(s->diags, idx->span,
                                "tuple index %llu out of bounds for tuple '%s' of length %zu",
                                (unsigned long long)icv.u64, type_str(s, tt), tt->as.tuple.elem_count);
                return NULL;
            }
            size_t ti = (size_t)icv.u64;
            e->kind = EXPR_POSTFIX_TUPLE_INDEX;
            e->as.tuple_index.target = target;
            e->as.tuple_index.index = ti;
            SemaType *et = tt->as.tuple.elems[ti];
            e->sema_type = et;
            e->is_lvalue = target->is_lvalue;
            e->is_mutable = target->is_mutable && !et->is_const;
            return et;
        }
        SemaType *it = check_expr(s, idx);
        if (it == NULL) return NULL;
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
        if (s->sema_ct_scope != NULL) {
            CtVal scv;
            if (cev_sema_ct_try_eval_expr(s, e, &scv) && scv.kind == CTV_STR) {
                CevExpr *ce = ct_make_const_expr_from_val(s, &scv, e->span);
                if (ce == NULL) return NULL;
                *e = *ce;
                return check_expr(s, e);
            }
        }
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
            if (!check_lvalue_aligned_for_ptr(s, target, tt->as.array.elem, e->span, "slice array")) {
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
            if (tt->as.ptr.inner->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(s->diags, e->span,
                                "cannot slice pointer to opaque type '%s'; .@cast to a concrete pointer first",
                                type_str(s, tt));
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
    case EXPR_POSTFIX_EXPR_TYPE:
        cev_diag_errorf(s->diags, e->span,
                        "compile-time 'type' from '.@type' cannot be used as a runtime value");
        return NULL;
    case EXPR_POSTFIX_FIELD_BY_NAME: {
        CevExpr *target = e->as.field_by_name.target;
        CevExpr *name_e = e->as.field_by_name.name_expr;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, target)) return NULL;
        tt = target->sema_type;
        if (tt->kind == STY_PTR) {
            cev_diag_errorf(
                s->diags, e->span,
                "cannot apply '.@field' to pointer '%s'; dereference explicitly with 'p.*.@field(...)'",
                type_str(s, tt));
            return NULL;
        }
        if (tt->kind != STY_STRUCT) {
            cev_diag_errorf(s->diags, e->span,
                            "'.@field(...)' requires a struct value, got '%s'",
                            type_str(s, tt));
            return NULL;
        }
        CtVal nv;
        if (!cev_sema_ct_try_eval_expr(s, name_e, &nv) || nv.kind != CTV_STR) {
            cev_diag_errorf(s->diags, name_e->span,
                            "'.@field(...)' argument must be a compile-time known 'str'");
            return NULL;
        }
        CevStr fname = cev_str_from((const char *)nv.sbytes, nv.slen);
        const CevStructDecl *sd = tt->as.strct.decl;
        if (sd->pkg_id != s->cur_pkg_id && !sd->is_pub &&
            !(s->has_poly_caller_pkg && sd->pkg_id == s->poly_caller_pkg_id)) {
            CevStr pn = pkg_display_name(s, sd->pkg_id);
            cev_diag_errorf(s->diags, e->span,
                            "cannot access field '%.*s' of private struct '%.*s' from package '%.*s'",
                            (int)fname.len, fname.ptr,
                            (int)sd->name.len, sd->name.ptr, (int)pn.len, pn.ptr);
            return NULL;
        }
        if (!sema_check_opaque_struct(s, sd, e->span, "access field of")) return NULL;
        size_t found_idx = SIZE_MAX;
        for (size_t fi = 0u; fi < sd->field_count; fi++) {
            if (cev_str_eq(sd->fields[fi].name, fname)) {
                found_idx = fi;
                break;
            }
        }
        if (found_idx == SIZE_MAX) {
            cev_diag_errorf(s->diags, e->span, "struct '%.*s' has no field '%.*s'",
                            (int)sd->name.len, sd->name.ptr,
                            (int)fname.len, fname.ptr);
            return NULL;
        }
        SemaType *ft = sd->fields[found_idx].resolved_type;
        if (ft == NULL) return NULL;
        bool mut = target->is_lvalue && target->is_mutable && !ft->is_const;
        /* Rewrite in-place to EXPR_POSTFIX_FIELD so lvalue, assignment, .&, and Route A escape work identically. */
        CevSpan sp = e->span;
        memset(e, 0, sizeof(*e));
        e->kind = EXPR_POSTFIX_FIELD;
        e->span = sp;
        e->as.field.target = target;
        e->as.field.field = sd->fields[found_idx].name;
        e->sema_type = mut ? ft : with_const(s, ft);
        e->is_lvalue = target->is_lvalue;
        e->is_mutable = mut;
        return e->sema_type;
    }
    case EXPR_POSTFIX_FIELD: {
        if (s->sema_ct_scope != NULL) {
            CtVal fcv;
            if (cev_sema_ct_try_eval_expr(s, e, &fcv) &&
                (fcv.kind == CTV_INT || fcv.kind == CTV_BOOL ||
                 fcv.kind == CTV_STR || fcv.kind == CTV_TYPE_NODE)) {
                CevExpr *ce = ct_make_const_expr_from_val(s, &fcv, e->span);
                if (ce == NULL) return NULL;
                *e = *ce;
                if ((fcv.kind == CTV_TYPE_NODE && fcv.bval) ||
                    (e->kind == EXPR_POSTFIX_FIELD && e->as.field.is_enum_val)) {
                    return e->sema_type;
                }
                SemaType *rt = check_expr(s, e);
                if (rt != NULL && fcv.kind == CTV_INT &&
                    fcv.ty != NULL && fcv.ty->kind == STY_INT) {
                    if (!coerce_expr(s, e, fcv.ty)) return NULL;
                    rt = e->sema_type;
                }
                return rt;
            }
        }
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
                    if (!sema_check_opaque_enum(s, ed, e->span, "construct variant of")) return NULL;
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
                    if (fn->is_c_variadic) {
                        cev_diag_errorf(s->diags, e->span,
                                        "cannot take C variadic extern function '%.*s' as a function pointer value",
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
                if (!sema_check_opaque_enum(s, ed, e->span, "construct variant of")) return NULL;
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
            if (cev_sema_try_eval_comptime_type_call_expr(s, target, &ct_ty)) {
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
        if (tt->kind == STY_TUPLE || tt->kind == STY_VOID) {
            if (!finalize_default_type(s, target)) return NULL;
            if (cev_str_eq_cstr(e->as.field.field, "len")) {
                e->sema_type = s->ty_usize;
                return e->sema_type;
            }
            cev_diag_errorf(s->diags, e->span, "tuple has no field '%.*s'",
                            (int)e->as.field.field.len, e->as.field.field.ptr);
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
                if (!check_lvalue_aligned_for_ptr(s, target, tt->as.array.elem, e->span, "take '.ptr'")) {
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
            if (!sema_check_opaque_struct(s, sd, e->span, "access field of")) return NULL;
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
        if (e->as.unary.target->sema_type->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot evaluate '%s' on opaque type 'anyopaque'",
                            e->kind == EXPR_POSTFIX_SIZE ? ".@size" : ".@align");
            return NULL;
        }
        e->sema_type = s->ty_usize;
        return e->sema_type;
    }
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN: {
        SemaType *qt = resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return NULL;
        e->as.type_query.resolved_type = qt;
        if (qt->kind == STY_ANYOPAQUE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot evaluate '%s(anyopaque)': 'anyopaque' is an incomplete opaque type",
                            e->kind == EXPR_TYPE_SIZE ? "@size" : "@align");
            return NULL;
        }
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
    case EXPR_TYPE_OWNERSHIP: {
        SemaType *qt = e->as.type_query.resolved_type != NULL
                           ? e->as.type_query.resolved_type
                           : resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return NULL;
        e->as.type_query.resolved_type = qt;
        if (s->prog->builtin_ownership_enum == NULL ||
            s->prog->builtin_ownership_enum->resolved_type == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "internal error: builtin 'Ownership' enum not initialized");
            return NULL;
        }
        e->sema_type = s->prog->builtin_ownership_enum->resolved_type;
        return e->sema_type;
    }
    case EXPR_MOVE: {
        CevExpr *target = e->as.unary.target;
        SemaType *tt = check_expr(s, target);
        if (tt == NULL) return NULL;
        if (!finalize_default_type(s, target)) return NULL;
        tt = target->sema_type;
        if (!target->is_lvalue) {
            cev_diag_errorf(s->diags, e->span,
                            "'move' requires a local variable lvalue, got a non-lvalue expression");
            return NULL;
        }
        if ((target->kind == EXPR_IDENT && target->as.ident.is_global) ||
            (target->kind == EXPR_POSTFIX_FIELD && target->as.field.is_pkg_global)) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot 'move' from a global variable; use '@replace' with a mutable pointer");
            return NULL;
        }
        if (target->kind != EXPR_IDENT && cev_type_ownership(tt) > CEV_OWN_COPYABLE) {
            cev_diag_errorf(s->diags, e->span,
                            "cannot partially 'move' noncopyable value out of a field, element, or pointer; use '@replace' or whole-aggregate destructuring");
            return NULL;
        }
        if (s->cur_fn != NULL) s->cur_fn->uses_ownership_check = true;
        e->sema_type = without_const(s, tt);
        e->is_lvalue = false;
        e->is_mutable = false;
        return e->sema_type;
    }
    case EXPR_TYPE_INFO: {
        if (!s->prog->reflect.resolved || s->prog->reflect.type_node_ptr_ty == NULL) {
            cev_diag_errorf(s->diags, e->span,
                            "'@type_node(...)' requires the standard library package 'std/reflect'");
            return NULL;
        }
        SemaType *qt = e->as.type_query.resolved_type != NULL
                           ? e->as.type_query.resolved_type
                           : resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return NULL;
        e->as.type_query.resolved_type = qt;
        if (s->decl_types_ready && qt->kind != STY_ANYOPAQUE) {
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
                            "'.@type_node' requires the standard library package 'std/reflect'");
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
            if (cev_sema_try_eval_comptime_type_call_expr(s, callee->as.field.target, &ct_ty)) {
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
                    if (!sema_check_opaque_enum(s, ed, e->span, "construct variant of")) return NULL;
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
                        if (!cev_sema_eval_comptime_fn_call(s, direct, e->as.call.args, e->as.call.arg_count,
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
                        e->comptime_val = cev_sema_ct_val_to_comptime_val(s, &ct_res);
                        if (e->comptime_val == NULL) {
                            if (!s->diags->oom) {
                                cev_diag_errorf(
                                    s->diags, e->span,
                                    "compile-time value returned by '%.*s' cannot be lowered to a runtime constant",
                                    (int)direct->name.len, direct->name.ptr);
                            }
                            return NULL;
                        }
                        e->sema_type = ct_res.ty;
                        return e->sema_type;
                    }
                    if (direct->is_poly_template) {
                        return specialize_poly_inline_call(s, e, direct);
                    }
                    callee->as.field.is_pkg_fn = true;
                    callee->as.field.fn_decl = direct;
                    ct = make_fn_decl_type(s, direct);
                    if (ct == NULL) return NULL;
                    callee->sema_type = ct;
                }
            }
        }
        if (ct == NULL && callee->kind == EXPR_IDENT && s->sema_ct_scope != NULL) {
            CtLocal *ctv = cev_sema_ct_lookup_var(s->sema_ct_scope, callee->as.ident.name);
            if (ctv != NULL && ctv->val.kind == CTV_FN && ctv->val.fn_decl != NULL) {
                CevFnDecl *direct = ctv->val.fn_decl;
                if (direct->is_poly_template) {
                    return specialize_poly_inline_call(s, e, direct);
                }
                callee->as.ident.is_local = false;
                callee->as.ident.name = direct->name;
                ct = make_fn_decl_type(s, direct);
                if (ct == NULL) return NULL;
                callee->sema_type = ct;
            }
        }
        if (ct == NULL && callee->kind == EXPR_IDENT && lookup_var(s, callee->as.ident.name) == NULL) {
            CevFnDecl *direct = lookup_fn(s, callee->as.ident.name);
            if (direct != NULL) {
                if (direct->is_comptime) {
                    CtVal ct_res;
                    if (!cev_sema_eval_comptime_fn_call(s, direct, e->as.call.args, e->as.call.arg_count,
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
                    e->comptime_val = cev_sema_ct_val_to_comptime_val(s, &ct_res);
                    if (e->comptime_val == NULL) {
                        if (!s->diags->oom) {
                            cev_diag_errorf(
                                s->diags, e->span,
                                "compile-time value returned by '%.*s' cannot be lowered to a runtime constant",
                                (int)direct->name.len, direct->name.ptr);
                        }
                        return NULL;
                    }
                    e->sema_type = ct_res.ty;
                    return e->sema_type;
                }
                if (direct->is_poly_template) {
                    return specialize_poly_inline_call(s, e, direct);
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
        if (ct->as.fn.is_c_variadic) {
            if (e->as.call.arg_count < ct->as.fn.param_count) {
                cev_diag_errorf(s->diags, e->span,
                                "variadic extern function '%.*s' expects at least %zu argument(s), got %zu",
                                ct->as.fn.decl != NULL ? (int)ct->as.fn.decl->name.len : 1,
                                ct->as.fn.decl != NULL ? ct->as.fn.decl->name.ptr : "?",
                                ct->as.fn.param_count, e->as.call.arg_count);
                return NULL;
            }
            for (size_t i = 0u; i < ct->as.fn.param_count; i++) {
                CevExpr *arg = e->as.call.args[i];
                if (check_expr(s, arg) == NULL) return NULL;
                if (!coerce_expr(s, arg, ct->as.fn.param_types[i])) return NULL;
            }
            for (size_t i = ct->as.fn.param_count; i < e->as.call.arg_count; i++) {
                CevExpr *arg = e->as.call.args[i];
                SemaType *at = check_expr(s, arg);
                if (at == NULL) return NULL;
                if (at->kind == STY_NULL) {
                    cev_diag_errorf(s->diags, arg->span,
                                    "cannot pass untyped 'null' to C variadic argument; cast to a typed pointer");
                    return NULL;
                }
                if (at->kind == STY_UNTYPED_DOT_VARIANT || at->kind == STY_UNTYPED_EMPTY_SLICE) {
                    cev_diag_errorf(s->diags, arg->span,
                                    "cannot pass untyped literal to C variadic argument");
                    return NULL;
                }
                if (!finalize_default_type(s, arg)) return NULL;
                at = arg->sema_type;
                if (!check_c_abi_type(s, at, false, arg->span)) return NULL;
                /* C11 default argument promotions: bool/i8/i16 -> i32, u8/u16 -> u32, f32 -> f64. */
                SemaType *promo = NULL;
                if (at->kind == STY_BOOL) {
                    promo = s->ty_i32;
                } else if (at->kind == STY_INT && !at->as.int_ty.is_size && at->as.int_ty.bits < 32u) {
                    promo = at->as.int_ty.is_signed ? s->ty_i32 : s->ty_u32;
                } else if (at->kind == STY_FLOAT && at->as.float_ty.bits == 32u) {
                    promo = s->ty_f64;
                } else if (at->kind == STY_ENUM && at->as.enm.decl != NULL &&
                           !at->as.enm.decl->has_payload &&
                           at->as.enm.decl->resolved_tag_type != NULL &&
                           !at->as.enm.decl->resolved_tag_type->as.int_ty.is_size &&
                           at->as.enm.decl->resolved_tag_type->as.int_ty.bits < 32u) {
                    promo = at->as.enm.decl->resolved_tag_type->as.int_ty.is_signed ? s->ty_i32 : s->ty_u32;
                }
                if (promo != NULL) {
                    CevExpr *wrap = cev_arena_alloc(s->arena, sizeof(CevExpr), sizeof(void *));
                    if (wrap == NULL) {
                        s->diags->oom = true;
                        return NULL;
                    }
                    memset(wrap, 0, sizeof(*wrap));
                    wrap->kind = EXPR_POSTFIX_CAST;
                    wrap->span = arg->span;
                    wrap->as.cast.target = arg;
                    wrap->as.cast.resolved_type = promo;
                    wrap->sema_type = promo;
                    e->as.call.args[i] = wrap;
                }
            }
            e->sema_type = ct->as.fn.ret_type;
            return e->sema_type;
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
        if (cev_str_eq_cstr(name, "@replace")) {
            if (e->as.builtin.arg_count != 2u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@replace' expects 2 arguments (ptr, new_val), got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            SemaType *at0 = check_expr(s, e->as.builtin.args[0]);
            if (at0 == NULL) return NULL;
            if (at0->kind != STY_PTR || at0->as.ptr.inner == NULL) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@replace' arg 1 expects a mutable pointer '.* T', got '%s'",
                                type_str(s, at0));
                return NULL;
            }
            if (at0->as.ptr.inner->is_const) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@replace' arg 1 must be a mutable pointer, got '%s'",
                                type_str(s, at0));
                return NULL;
            }
            if (at0->as.ptr.inner->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "cannot '@replace' opaque pointee 'anyopaque'");
                return NULL;
            }
            SemaType *elem = without_const(s, at0->as.ptr.inner);
            if (elem == NULL) return NULL;
            if (check_expr(s, e->as.builtin.args[1]) == NULL) return NULL;
            if (!coerce_expr(s, e->as.builtin.args[1], elem)) return NULL;
            if (s->cur_fn != NULL) s->cur_fn->uses_ownership_check = true;
            e->sema_type = elem;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@forget")) {
            if (e->as.builtin.arg_count != 1u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@forget' expects 1 argument (val), got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            SemaType *at0 = check_expr(s, e->as.builtin.args[0]);
            if (at0 == NULL) return NULL;
            if (!finalize_default_type(s, e->as.builtin.args[0])) return NULL;
            if (e->as.builtin.args[0]->sema_type->kind == STY_VOID) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@forget' cannot take a 'void' value");
                return NULL;
            }
            if (s->cur_fn != NULL) s->cur_fn->uses_ownership_check = true;
            e->sema_type = s->ty_void;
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
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[1], s->ty_i64)) {
                return NULL;
            }
            if (at2->kind != STY_PTR) {
                cev_diag_errorf(s->diags, e->as.builtin.args[2]->span,
                                "builtin '@__io_submit' arg 3 (buf_ptr) expects a pointer, got '%s'",
                                type_str(s, at2));
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[3], s->ty_usize)) {
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[4], s->ty_u64)) {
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
                                "builtin '%.*s' arg 1 (dst) expects '.* u8' or '.* anyopaque', got '%s'",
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
            bool dst_ok = (d_in->kind == STY_ANYOPAQUE) ||
                          (d_in->kind == STY_INT && !d_in->as.int_ty.is_signed &&
                           !d_in->as.int_ty.is_size && d_in->as.int_ty.bits == 8u);
            if (!dst_ok) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '%.*s' arg 1 (dst) expects '.* u8' or '.* anyopaque', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at0));
                return NULL;
            }
            if (at1->kind != STY_PTR || at1->as.ptr.inner == NULL) {
                cev_diag_errorf(s->diags, e->as.builtin.args[1]->span,
                                "builtin '%.*s' arg 2 (src) expects '.* u8', '.* const u8', '.* anyopaque', or '.* const anyopaque', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at1));
                return NULL;
            }
            const SemaType *s_in = at1->as.ptr.inner;
            bool src_ok = (s_in->kind == STY_ANYOPAQUE) ||
                          (s_in->kind == STY_INT && !s_in->as.int_ty.is_signed &&
                           !s_in->as.int_ty.is_size && s_in->as.int_ty.bits == 8u);
            if (!src_ok) {
                cev_diag_errorf(s->diags, e->as.builtin.args[1]->span,
                                "builtin '%.*s' arg 2 (src) expects '.* u8', '.* const u8', '.* anyopaque', or '.* const anyopaque', got '%s'",
                                (int)name.len, name.ptr, type_str(s, at1));
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[2], s->ty_usize)) {
                return NULL;
            }
            e->sema_type = s->ty_void;
            return e->sema_type;
        }
        if (cev_str_eq_cstr(name, "@memset")) {
            if (e->as.builtin.arg_count != 3u) {
                cev_diag_errorf(s->diags, e->span,
                                "builtin '@memset' expects 3 arguments (dst, val, len), got %zu",
                                e->as.builtin.arg_count);
                return NULL;
            }
            SemaType *at0 = check_expr(s, e->as.builtin.args[0]);
            SemaType *at1 = check_expr(s, e->as.builtin.args[1]);
            SemaType *at2 = check_expr(s, e->as.builtin.args[2]);
            if (at0 == NULL || at1 == NULL || at2 == NULL) return NULL;

            if (at0->kind != STY_PTR || at0->as.ptr.inner == NULL) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@memset' arg 1 (dst) expects '.* u8' or '.* anyopaque', got '%s'",
                                type_str(s, at0));
                return NULL;
            }
            if (at0->as.ptr.inner->is_const) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@memset' arg 1 (dst) must be a mutable pointer, got '%s'",
                                type_str(s, at0));
                return NULL;
            }
            const SemaType *d_in = at0->as.ptr.inner;
            bool dst_ok = (d_in->kind == STY_ANYOPAQUE) ||
                          (d_in->kind == STY_INT && !d_in->as.int_ty.is_signed &&
                           !d_in->as.int_ty.is_size && d_in->as.int_ty.bits == 8u);
            if (!dst_ok) {
                cev_diag_errorf(s->diags, e->as.builtin.args[0]->span,
                                "builtin '@memset' arg 1 (dst) expects '.* u8' or '.* anyopaque', got '%s'",
                                type_str(s, at0));
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[1], s->ty_u8)) {
                return NULL;
            }
            if (!coerce_expr(s, e->as.builtin.args[2], s->ty_usize)) {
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
                if (!rewrite_inline_call_to_thunk(s, carg, carg->as.call.callee->sema_type->as.fn.decl)) {
                    return NULL;
                }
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
        CtVal cv;
        if (cev_sema_ct_try_eval_expr(s, cond, &cv) && cv.kind == CTV_BOOL) {
            CevExpr *live = cv.bval ? e->as.if_expr.then_branch : e->as.if_expr.else_branch;
            CevSpan sp = e->span;
            if (live == NULL) {
                CevExpr *eb = ct_make_empty_block(s, sp);
                if (eb == NULL) return NULL;
                *e = *eb;
                return s->ty_void;
            }
            *e = *live;
            e->span = sp;
            return check_expr(s, e);
        }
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
    case EXPR_SWITCH: {
        SemaType *ct_sw = NULL;
        if (ct_try_prune_switch(s, e, &ct_sw)) {
            return ct_sw;
        }
        return check_switch_expr(s, e);
    }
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
                if (!rewrite_inline_call_to_thunk(s, c, ct->as.fn.decl)) {
                    return NULL;
                }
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
            if (cev_type_ownership(first_t) > CEV_OWN_COPYABLE) {
                cev_diag_errorf(s->diags, e->span,
                                "'await.any' cannot race branches returning noncopyable type '%s' (losing branch results would be discarded)",
                                type_str(s, first_t));
                return NULL;
            }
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
    if (pat->kind == DESTRUCT_LEAF) {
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
    if (pat->kind == DESTRUCT_STRUCT || pat->kind == DESTRUCT_ARRAY) {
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
        pat->resolved_agg_type = s->ty_void;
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
        pat->resolved_agg_type = tup;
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
    if (pat->kind == DESTRUCT_LEAF) {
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
    if (pat->kind == DESTRUCT_STRUCT) {
        if (val_ty->kind != STY_STRUCT) {
            cev_diag_errorf(s->diags, pat->span,
                            "struct destructuring requires a struct value, got '%s'",
                            type_str(s, val_ty));
            return false;
        }
        const CevStructDecl *sd = val_ty->as.strct.decl;
        if (sd->pkg_id != s->cur_pkg_id && !sd->is_pub) {
            CevStr pn = pkg_display_name(s, sd->pkg_id);
            cev_diag_errorf(s->diags, pat->span,
                            "cannot destructure private struct '%.*s' from package '%.*s'",
                            (int)sd->name.len, sd->name.ptr, (int)pn.len, pn.ptr);
            return false;
        }
        if (!sema_check_opaque_struct(s, sd, pat->span, "destructure")) return false;
        bool *seen = NULL;
        if (sd->field_count > 0u) {
            seen = cev_arena_alloc(s->arena, sd->field_count * sizeof(bool), 1u);
            if (seen == NULL) {
                s->diags->oom = true;
                return false;
            }
        }
        pat->resolved_agg_type = val_ty;
        for (size_t i = 0u; i < pat->elem_count; i++) {
            CevDestructPat *fp = &pat->elems[i];
            size_t found_idx = SIZE_MAX;
            for (size_t j = 0u; j < sd->field_count; j++) {
                if (cev_str_eq(sd->fields[j].name, fp->field_name)) {
                    found_idx = j;
                    break;
                }
            }
            if (found_idx == SIZE_MAX) {
                cev_diag_errorf(s->diags, fp->span,
                                "struct '%.*s' has no field '%.*s'",
                                (int)sd->name.len, sd->name.ptr,
                                (int)fp->field_name.len, fp->field_name.ptr);
                return false;
            }
            if (seen[found_idx]) {
                cev_diag_errorf(s->diags, fp->span,
                                "duplicate field '%.*s' in struct destructuring",
                                (int)fp->field_name.len, fp->field_name.ptr);
                return false;
            }
            seen[found_idx] = true;
            fp->resolved_field_idx = found_idx;
            if (!bind_destruct_pat(s, fp, sd->fields[found_idx].resolved_type, is_const)) {
                return false;
            }
        }
        for (size_t j = 0u; j < sd->field_count; j++) {
            if (!seen[j]) {
                cev_diag_errorf(s->diags, pat->span,
                                "missing field '%.*s' in struct destructuring of '%.*s' (all fields must be listed; use '%.*s: _' to ignore)",
                                (int)sd->fields[j].name.len, sd->fields[j].name.ptr,
                                (int)sd->name.len, sd->name.ptr,
                                (int)sd->fields[j].name.len, sd->fields[j].name.ptr);
                return false;
            }
        }
        return true;
    }
    if (pat->kind == DESTRUCT_ARRAY) {
        if (val_ty->kind != STY_ARRAY) {
            cev_diag_errorf(s->diags, pat->span,
                            "array destructuring requires a fixed-size array value, got '%s'",
                            type_str(s, val_ty));
            return false;
        }
        if ((uint64_t)pat->elem_count != val_ty->as.array.len) {
            cev_diag_errorf(s->diags, pat->span,
                            "array destructuring binding count (%zu) does not match array length (%llu)",
                            pat->elem_count, (unsigned long long)val_ty->as.array.len);
            return false;
        }
        pat->resolved_agg_type = val_ty;
        for (size_t i = 0u; i < pat->elem_count; i++) {
            if (!bind_destruct_pat(s, &pat->elems[i], val_ty->as.array.elem, is_const)) {
                return false;
            }
        }
        return true;
    }
    if (pat->elem_count == 0u) {
        if (val_ty->kind != STY_VOID) {
            cev_diag_errorf(s->diags, pat->span,
                            "empty tuple destructuring '()' requires 'void'/'()' value, got '%s'",
                            type_str(s, val_ty));
            return false;
        }
        pat->resolved_agg_type = s->ty_void;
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
    pat->resolved_agg_type = val_ty;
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

static void bind_destruct_pat_poison(Sema *s, CevDestructPat *pat, bool is_const) {
    if (pat == NULL) return;
    if (pat->kind == DESTRUCT_LEAF) {
        if (pat->name.len == 1u && pat->name.ptr[0] == '_') return;
        size_t dummy_id = 0u;
        if (declare_var(s, pat->name, s->ty_error, is_const, pat->span, &dummy_id)) {
            s->scope->vars[s->scope->count - 1u].check_unused = false;
        }
        return;
    }
    for (size_t i = 0u; i < pat->elem_count; i++) {
        bind_destruct_pat_poison(s, &pat->elems[i], is_const);
    }
}

static bool check_stmt(Sema *s, CevStmt *st) {
    if (st == NULL) return false;
    switch (st->kind) {
    case STMT_DESTRUCT_VAR: {
        CevExpr *init = st->as.destruct_var.init;
        if (init == NULL) return false;
        if (check_expr(s, init) == NULL) {
            bind_destruct_pat_poison(s, &st->as.destruct_var.pattern, st->as.destruct_var.is_const);
            return false;
        }
        SemaType *init_ty = NULL;
        if (!resolve_destruct_pat_hint(s, &st->as.destruct_var.pattern, init, &init_ty)) {
            bind_destruct_pat_poison(s, &st->as.destruct_var.pattern, st->as.destruct_var.is_const);
            return false;
        }
        if (init_ty == NULL) init_ty = init->sema_type;
        return bind_destruct_pat(s, &st->as.destruct_var.pattern, init_ty, st->as.destruct_var.is_const);
    }
    case STMT_VAR: {
        CevExpr *init = st->as.var_decl.init;
        bool is_ct_type_var = false;
        if (st->as.var_decl.type != NULL &&
            st->as.var_decl.type->kind == TY_NAMED &&
            st->as.var_decl.type->as.named.pkg_alias.len == 0u &&
            cev_str_eq_cstr(st->as.var_decl.type->as.named.name, "type")) {
            is_ct_type_var = true;
        } else if (st->as.var_decl.type == NULL && init != NULL) {
            if (init->kind == EXPR_POSTFIX_EXPR_TYPE) {
                is_ct_type_var = true;
            } else if (init->kind == EXPR_IDENT && s->sema_ct_scope != NULL) {
                CtLocal *lv = cev_sema_ct_lookup_var(s->sema_ct_scope, init->as.ident.name);
                if (lv != NULL && lv->val.kind == CTV_TYPE) is_ct_type_var = true;
            }
        }
        if (is_ct_type_var) {
            if (!st->as.var_decl.is_const) {
                cev_diag_errorf(s->diags, st->span,
                                "compile-time 'type' binding must be declared 'const'");
                return false;
            }
            if (init == NULL) {
                cev_diag_errorf(s->diags, st->span,
                                "compile-time 'type' binding requires an initializer");
                return false;
            }
            SemaType *bound_ty = NULL;
            if (!cev_sema_ct_eval_type_arg(s, init, &bound_ty)) {
                return false;
            }
            CtVal tv;
            memset(&tv, 0, sizeof(tv));
            tv.kind = CTV_TYPE;
            tv.ty = s->ty_type;
            tv.type_val = bound_ty;
            if (s->sema_ct_scope == NULL) {
                if (!cev_sema_ct_push_scope_ptr(s, &s->sema_ct_scope)) return false;
            }
            cev_sema_ct_bind_var(s, s->sema_ct_scope, st->as.var_decl.name, true, tv, NULL);
            st->kind = STMT_EXPR;
            st->as.expr_stmt.expr = ct_make_empty_block(s, st->span);
            return st->as.expr_stmt.expr != NULL;
        }
        SemaType *ann = NULL;
        if (st->as.var_decl.type != NULL) {
            ann = resolve_type(s, st->as.var_decl.type);
            if (ann == NULL) return false;
            if (ann->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(s->diags, st->as.var_decl.type->span,
                                "variable cannot have opaque type 'anyopaque'; use '.* anyopaque'");
                return false;
            }
        }
        if (init != NULL) {
            if (check_expr(s, init) == NULL) {
                SemaType *poison_ty = (ann != NULL) ? ann : s->ty_error;
                size_t dummy_id = 0u;
                if (declare_var(s, st->as.var_decl.name, poison_ty, st->as.var_decl.is_const,
                                st->span, &dummy_id)) {
                    s->scope->vars[s->scope->count - 1u].check_unused = false;
                }
                return false;
            }
            if (ann != NULL) {
                if (!coerce_expr(s, init, ann)) {
                    size_t dummy_id = 0u;
                    if (declare_var(s, st->as.var_decl.name, ann, st->as.var_decl.is_const,
                                    st->span, &dummy_id)) {
                        s->scope->vars[s->scope->count - 1u].check_unused = false;
                    }
                    return false;
                }
            } else {
                if (!finalize_default_type(s, init)) {
                    size_t dummy_id = 0u;
                    if (declare_var(s, st->as.var_decl.name, s->ty_error, st->as.var_decl.is_const,
                                    st->span, &dummy_id)) {
                        s->scope->vars[s->scope->count - 1u].check_unused = false;
                    }
                    return false;
                }
                ann = init->sema_type;
            }
        }
        st->as.var_decl.resolved_type = ann;
        if (!declare_var(s, st->as.var_decl.name, ann, st->as.var_decl.is_const,
                         st->span, &st->as.var_decl.local_id)) {
            return false;
        }
        s->scope->vars[s->scope->count - 1u].check_unused = true;
        if (st->as.var_decl.is_const && init != NULL && s->sema_ct_scope != NULL && ann != NULL) {
            CtVal ctv;
            if (cev_sema_ct_try_eval_expr(s, init, &ctv)) {
                bool kind_matches =
                    (ctv.kind == CTV_TYPE_NODE && s->prog->reflect.resolved &&
                     same_base_type(ann, s->prog->reflect.type_node_ptr_ty, false)) ||
                    (ctv.kind == CTV_INT && ann->kind == STY_INT) ||
                    (ctv.kind == CTV_BOOL && ann->kind == STY_BOOL) ||
                    (ctv.kind == CTV_STR && ann->kind == STY_STR) ||
                    (ctv.kind == CTV_ARRAY && ann->kind == STY_ARRAY);
                if (kind_matches) {
                    if (ctv.kind == CTV_INT) {
                        ctv.ty = ann;
                        ctv.is_signed = ann->as.int_ty.is_signed;
                    }
                    cev_sema_ct_bind_var(s, s->sema_ct_scope, st->as.var_decl.name, true, ctv, NULL);
                }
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
        if (s->inferring_ret_type) {
            if (val == NULL) {
                if (s->inferred_ret_type != NULL && s->inferred_ret_type->kind != STY_VOID) {
                    cev_diag_errorf(s->diags, st->span,
                                    "inconsistent return in polymorphic 'inline fn': expected '%s', got 'void'",
                                    type_str(s, s->inferred_ret_type));
                    return false;
                }
                if (s->inferred_ret_expr_count > 0u) {
                    cev_diag_errorf(s->diags, st->span,
                                    "inconsistent return in polymorphic 'inline fn': cannot mix value and 'void' returns");
                    return false;
                }
                s->inferred_ret_type = s->ty_void;
                s->inferred_ret_seen = true;
                return true;
            }
            SemaType *vt = check_expr(s, val);
            if (vt == NULL) return false;
            s->inferred_ret_seen = true;
            if (s->inferred_ret_type == NULL) {
                if (is_untyped_kind(vt->kind)) {
                    if (s->inferred_ret_expr_count == s->inferred_ret_expr_cap) {
                        size_t ncap = s->inferred_ret_expr_cap == 0u ? 4u : s->inferred_ret_expr_cap * 2u;
                        CevExpr **ne = cev_arena_alloc(s->arena, ncap * sizeof(CevExpr *), sizeof(void *));
                        if (ne == NULL) { s->diags->oom = true; return false; }
                        if (s->inferred_ret_expr_count > 0u) {
                            memcpy(ne, s->inferred_ret_exprs, s->inferred_ret_expr_count * sizeof(CevExpr *));
                        }
                        s->inferred_ret_exprs = ne;
                        s->inferred_ret_expr_cap = ncap;
                    }
                    s->inferred_ret_exprs[s->inferred_ret_expr_count++] = val;
                } else {
                    s->inferred_ret_type = vt;
                    for (size_t ri = 0u; ri < s->inferred_ret_expr_count; ri++) {
                        if (!coerce_expr(s, s->inferred_ret_exprs[ri], vt)) return false;
                    }
                }
                return true;
            }
            if (s->inferred_ret_type->kind == STY_VOID) {
                if (vt->kind != STY_VOID) {
                    cev_diag_errorf(s->diags, val->span,
                                    "inconsistent return in polymorphic 'inline fn': expected 'void', got '%s'",
                                    type_str(s, vt));
                    return false;
                }
                return true;
            }
            return coerce_expr(s, val, s->inferred_ret_type);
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
            if (!rewrite_inline_call_to_thunk(s, call, ct->as.fn.decl)) {
                return false;
            }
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
        bool ct_unroll_ok = false;
        if (ct_try_unroll_for(s, st, &ct_unroll_ok)) {
            return ct_unroll_ok;
        }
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
                    if (!check_lvalue_aligned_for_ptr(s, iter, et, st->as.for_stmt.val_span,
                                                      "take element pointer '.&'")) {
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
                    if (!(st->as.for_stmt.val_name.len == 1u && st->as.for_stmt.val_name.ptr[0] == '_') &&
                        cev_type_ownership(et) > CEV_OWN_COPYABLE) {
                        cev_diag_errorf(s->diags, st->as.for_stmt.val_span,
                                        "cannot iterate by value over noncopyable element type '%s'; use '.&' to borrow elements",
                                        type_str(s, et));
                        return false;
                    }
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
                    if (!(st->as.for_stmt.val_name.len == 1u && st->as.for_stmt.val_name.ptr[0] == '_') &&
                        cev_type_ownership(et) > CEV_OWN_COPYABLE) {
                        cev_diag_errorf(s->diags, st->as.for_stmt.val_span,
                                        "cannot iterate by value over noncopyable element type '%s'; use '.&' to borrow elements",
                                        type_str(s, et));
                        return false;
                    }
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
        if (ex->kind == EXPR_BUILTIN_CALL &&
            cev_str_eq_cstr(ex->as.builtin.name, "@replace") &&
            cev_type_ownership(ex->sema_type) > CEV_OWN_COPYABLE) {
            cev_diag_errorf(s->diags, ex->span,
                            "noncopyable value ('%s') returned by '@replace' cannot be silently discarded; bind it or explicitly discard with '_ = @replace(...);'",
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

static bool ct_type_uses_param(const CevType *t, const CevParam *params, size_t count);

static bool ct_expr_uses_param(const CevExpr *e, const CevParam *params, size_t count) {
    if (e == NULL || count == 0u) return false;
    switch (e->kind) {
    case EXPR_IDENT:
        for (size_t i = 0u; i < count; i++) {
            if (cev_str_eq(e->as.ident.name, params[i].name)) return true;
        }
        return false;
    case EXPR_BINARY:
        return ct_expr_uses_param(e->as.binary.lhs, params, count) ||
               ct_expr_uses_param(e->as.binary.rhs, params, count);
    case EXPR_POSTFIX_FIELD:
        return ct_expr_uses_param(e->as.field.target, params, count);
    case EXPR_POSTFIX_INDEX:
        return ct_expr_uses_param(e->as.index.target, params, count) ||
               ct_expr_uses_param(e->as.index.index, params, count);
    case EXPR_POSTFIX_CAST:
        return ct_expr_uses_param(e->as.cast.target, params, count) ||
               ct_type_uses_param(e->as.cast.type, params, count);
    case EXPR_CALL:
        if (ct_expr_uses_param(e->as.call.callee, params, count)) return true;
        for (size_t i = 0u; i < e->as.call.arg_count; i++) {
            if (ct_expr_uses_param(e->as.call.args[i], params, count)) return true;
        }
        return false;
    case EXPR_BUILTIN_CALL:
        for (size_t i = 0u; i < e->as.builtin.arg_count; i++) {
            if (ct_expr_uses_param(e->as.builtin.args[i], params, count)) return true;
        }
        return false;
    case EXPR_IF:
        return ct_expr_uses_param(e->as.if_expr.cond, params, count) ||
               ct_expr_uses_param(e->as.if_expr.then_branch, params, count) ||
               ct_expr_uses_param(e->as.if_expr.else_branch, params, count);
    case EXPR_TYPE_ARG:
    case EXPR_TYPE_SIZE:
    case EXPR_TYPE_ALIGN:
    case EXPR_TYPE_OWNERSHIP:
    case EXPR_TYPE_INFO:
        return ct_type_uses_param(e->as.type_query.type, params, count);
    default:
        return false;
    }
}

static bool ct_type_uses_param(const CevType *t, const CevParam *params, size_t count) {
    if (t == NULL || count == 0u) return false;
    switch (t->kind) {
    case TY_NAMED:
        if (t->as.named.pkg_alias.len == 0u) {
            for (size_t i = 0u; i < count; i++) {
                if (cev_str_eq(t->as.named.name, params[i].name)) return true;
            }
        }
        return false;
    case TY_ARRAY:
        return ct_expr_uses_param(t->as.array.len_expr, params, count) ||
               ct_type_uses_param(t->as.array.elem, params, count);
    case TY_PTR:
        return ct_type_uses_param(t->as.ptr.inner, params, count);
    case TY_OPT:
        return ct_type_uses_param(t->as.opt.inner, params, count);
    case TY_CONST:
        return ct_type_uses_param(t->as.const_qual.inner, params, count);
    case TY_RESULT:
        return ct_type_uses_param(t->as.result.ok_type, params, count) ||
               ct_type_uses_param(t->as.result.err_type, params, count);
    case TY_TUPLE:
        for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
            if (ct_type_uses_param(t->as.tuple.elems[i], params, count)) return true;
        }
        return false;
    case TY_CALL:
        for (size_t i = 0u; i < t->as.call.arg_count; i++) {
            if (ct_expr_uses_param(t->as.call.args[i], params, count)) return true;
        }
        return false;
    default:
        return false;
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

    /* Resolve std/reflect TypeNode handle before Pass 0a-comptime so comptime fn can accept .* const reflect.TypeNode. */
    if (!resolve_reflect_types(&s)) {
        return false;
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
            if (ct_type_uses_param(fn->params[k].type, fn->params, k)) {
                fn->params[k].has_dependent_type = true;
                fn->params[k].resolved_type = NULL;
                continue;
            }
            s.allow_type_type = true;
            fn->params[k].resolved_type = resolve_type(&s, fn->params[k].type);
            s.allow_type_type = false;
            if (fn->params[k].resolved_type != NULL &&
                !cev_sema_ct_type_is_supported_val(&s, fn->params[k].resolved_type)) {
                cev_diag_errorf(
                    diags, fn->params[k].span,
                    "comptime function parameter '%.*s' has unsupported type '%s' (allowed: type, integer, bool, str, .* const reflect.TypeNode, [N] T)",
                    (int)fn->params[k].name.len, fn->params[k].name.ptr,
                    type_str(&s, fn->params[k].resolved_type));
            }
        }
        if (fn->return_type == NULL) {
            cev_diag_errorf(diags, fn->span,
                            "comptime function '%.*s' must declare a return type (e.g. 'type' or 'usize')",
                            (int)fn->name.len, fn->name.ptr);
            fn->resolved_ret_type = NULL;
        } else if (ct_type_uses_param(fn->return_type, fn->params, fn->param_count)) {
            fn->has_dependent_ct_ret = true;
            fn->resolved_ret_type = NULL;
        } else {
            s.allow_type_type = true;
            fn->resolved_ret_type = resolve_type(&s, fn->return_type);
            s.allow_type_type = false;
            if (fn->resolved_ret_type != NULL &&
                !cev_sema_ct_type_is_supported_val(&s, fn->resolved_ret_type)) {
                cev_diag_errorf(
                    diags, fn->return_type->span,
                    "comptime function '%.*s' has unsupported return type '%s' (allowed: type, integer, bool, str, .* const reflect.TypeNode, [N] T)",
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
            if (ft != NULL && ft->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(diags, sd->fields[j].span,
                                "struct field cannot have opaque type 'anyopaque'; use '.* anyopaque'");
                ft = NULL;
            }
            sd->fields[j].resolved_type = ft;
        }
        if (sd->padding_count > 0u) {
            if (!sd->is_packed) {
                cev_diag_errorf(diags, sd->paddings[0].span,
                                "'padding(...)' is only allowed inside a 'packed' struct");
            } else {
                for (size_t pi = 0u; pi < sd->padding_count; pi++) {
                    uint64_t pb = 0u;
                    if (!cev_sema_eval_comptime_usize(&s, sd->paddings[pi].bytes_expr, &pb)) {
                        continue;
                    }
                    sd->paddings[pi].resolved_bytes = pb;
                }
            }
        }
        if (sd->align_expr != NULL) {
            uint64_t al = 0u;
            if (cev_sema_eval_comptime_usize(&s, sd->align_expr, &al)) {
                if (cev_sema_validate_explicit_align(&s, al, sd->align_expr->span)) {
                    sd->explicit_align = al;
                }
            }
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
                if (pt != NULL && pt->kind == STY_ANYOPAQUE) {
                    cev_diag_errorf(diags, v->span,
                                    "enum variant payload cannot have opaque type 'anyopaque'; use '.* anyopaque'");
                    pt = NULL;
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
        if (st == CEV_LAYOUT_ERR_ALIGN_TOO_SMALL) {
            if (sd->explicit_align > 0u && sd->explicit_align < sd->layout_align) {
                cev_diag_errorf(diags, sd->align_expr != NULL ? sd->align_expr->span : sd->span,
                                "struct '%.*s' explicit align(%llu) cannot be smaller than natural alignment %llu",
                                (int)sd->name.len, sd->name.ptr,
                                (unsigned long long)sd->explicit_align,
                                (unsigned long long)sd->layout_align);
            }
        } else if (st == CEV_LAYOUT_ERR_CYCLE) {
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
        } else if (st == CEV_LAYOUT_ERR_ALIGN_TOO_SMALL) {
            if (sd->explicit_align > 0u && sd->explicit_align < sd->layout_align) {
                cev_diag_errorf(diags, sd->align_expr != NULL ? sd->align_expr->span : sd->span,
                                "struct '%.*s' explicit align(%llu) cannot be smaller than natural alignment %llu",
                                (int)sd->name.len, sd->name.ptr,
                                (unsigned long long)sd->explicit_align,
                                (unsigned long long)sd->layout_align);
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
        if (st == CEV_LAYOUT_ERR_ALIGN_TOO_SMALL) {
            /* Already diagnosed on the offending struct declaration. */
        } else if (st == CEV_LAYOUT_ERR_CYCLE) {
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
        if (fn->is_poly_template) {
            if (cev_str_eq_cstr(fn->name, "main") ||
                cev_str_eq_cstr(fn->name, "on_exit") ||
                is_pkg_lifecycle_name(fn->name)) {
                cev_diag_errorf(diags, fn->span,
                                "entry/lifecycle function '%.*s' cannot be a polymorphic 'inline fn'",
                                (int)fn->name.len, fn->name.ptr);
            }
            continue;
        }
        if (fn->is_reentrant) {
            fn->resolved_qe_type = (fn->qe_type != NULL) ? resolve_type(&s, fn->qe_type) : s.ty_void;
            fn->resolved_reply_type = (fn->reply_type != NULL) ? resolve_type(&s, fn->reply_type) : s.ty_void;
            if (fn->resolved_qe_type != NULL && fn->resolved_qe_type->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(diags, fn->qe_type->span,
                                "reentrant queue element cannot have opaque type 'anyopaque'; use '.* anyopaque'");
                fn->resolved_qe_type = NULL;
            }
            if (fn->resolved_reply_type != NULL && fn->resolved_reply_type->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(diags, fn->reply_type->span,
                                "reentrant reply type cannot have opaque type 'anyopaque'; use '.* anyopaque'");
                fn->resolved_reply_type = NULL;
            }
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
            if (!fn->is_extern && fn->resolved_ret_type != NULL &&
                fn->resolved_ret_type->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(diags,
                                fn->return_type != NULL ? fn->return_type->span : fn->span,
                                "function return type cannot be opaque type 'anyopaque'; use '.* anyopaque'");
                fn->resolved_ret_type = NULL;
            }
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
            if (!fn->is_extern && fn->params[k].resolved_type != NULL &&
                fn->params[k].resolved_type->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(diags, fn->params[k].span,
                                "function parameter cannot have opaque type 'anyopaque'; use '.* anyopaque'");
                fn->params[k].resolved_type = NULL;
            }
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
                                  (prev->is_c_variadic == fn->is_c_variadic) &&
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
            if (ann != NULL && ann->kind == STY_ANYOPAQUE) {
                cev_diag_errorf(diags, gd->span,
                                "global variable cannot have opaque type 'anyopaque'; use '.* anyopaque'");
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
                        if (ann->kind == STY_ANYOPAQUE) {
                            cev_diag_errorf(diags, gd->init->span,
                                            "cannot initialize global with opaque type 'anyopaque'");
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

    /* Pass 2: check function bodies (capture orig_fn_count so newly specialized poly inline fns are not re-checked) */
    bool any_body_type_err = (diags->error_count != 0u);
    size_t orig_fn_count = prog->fn_count;
    for (size_t i = 0u; i < orig_fn_count; i++) {
        CevFnDecl *fn = prog->fns[i];
        if (fn->is_comptime || fn->is_poly_template || fn->resolved_ret_type == NULL ||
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
            bool fn_terminated = false;
            bool fn_warned_unreachable = false;
            for (size_t st_i = 0u; st_i < fn->body->as.block.stmt_count; st_i++) {
                CevStmt *st = fn->body->as.block.stmts[st_i];
                s.allow_mode_require_expr = NULL;
                if (st_i == 0u && st->kind == STMT_EXPR &&
                    st->as.expr_stmt.expr->kind == EXPR_BUILTIN_CALL &&
                    cev_str_eq_cstr(st->as.expr_stmt.expr->as.builtin.name, "@mode_require")) {
                    s.allow_mode_require_expr = st->as.expr_stmt.expr;
                }
                (void)check_stmt_seq_item(&s, st, &fn_terminated, &fn_warned_unreachable);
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
        if (st == CEV_LAYOUT_ERR_ALIGN_TOO_SMALL) {
            if (sd->explicit_align > 0u && sd->explicit_align < sd->layout_align) {
                cev_diag_errorf(diags, sd->align_expr != NULL ? sd->align_expr->span : sd->span,
                                "struct '%.*s' explicit align(%llu) cannot be smaller than natural alignment %llu",
                                (int)sd->name.len, sd->name.ptr,
                                (unsigned long long)sd->explicit_align,
                                (unsigned long long)sd->layout_align);
            }
        } else if (st == CEV_LAYOUT_ERR_CYCLE) {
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
        if (st == CEV_LAYOUT_ERR_ALIGN_TOO_SMALL) {
            /* Already diagnosed on the offending struct declaration. */
        } else if (st == CEV_LAYOUT_ERR_CYCLE) {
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
    /* Pass 3c2: 4-state MIR move / ownership verification on functions using affine/linear types */
    if (!cev_mir_check_program_moves(prog, arena, diags)) {
        return false;
    }
    /* Pass 3d: whole-unit function reachability DCE & unused private function warnings */
    cev_sema_run_reachability_pass(prog, arena, diags, whole_program_exe);
    return diags->error_count == 0u && !diags->oom;
}

/* =========================================================================
 * Seam helpers exported to sema_comptime.c (declared in sema_state.h)
 * ========================================================================= */

SemaType *cev_sema_make_type(Sema *s, SemaTypeKind kind) {
    return make_type(s, kind);
}
bool cev_sema_same_base_type(const SemaType *a, const SemaType *b, bool check_const) {
    return same_base_type(a, b, check_const);
}
bool cev_sema_int_literal_fits(CevStr text, bool is_neg, const SemaType *target) {
    return int_literal_fits(text, is_neg, target);
}
bool cev_sema_int_type_bounds(const SemaType *t, int64_t *out_min, int64_t *out_max, uint64_t *out_umax) {
    return int_type_bounds(t, out_min, out_max, out_umax);
}
bool cev_sema_extract_int_pat_value(CevExpr *lit, const SemaType *ty, int64_t *out_s, uint64_t *out_u) {
    return extract_int_pat_value(lit, ty, out_s, out_u);
}
SemaType *cev_sema_resolve_type(Sema *s, const CevType *t) {
    return resolve_type(s, t);
}
bool cev_sema_resolve_import_alias(const Sema *s, CevStr alias, uint32_t *out_pkg_id) {
    return resolve_import_alias(s, alias, out_pkg_id);
}
CevStr cev_sema_pkg_display_name(const Sema *s, uint32_t pkg_id) {
    return pkg_display_name(s, pkg_id);
}
SemaVar *cev_sema_lookup_var(Sema *s, CevStr name) {
    return lookup_var(s, name);
}
CevFnDecl *cev_sema_lookup_fn(Sema *s, CevStr name) {
    return lookup_fn(s, name);
}
CevFnDecl *cev_sema_lookup_fn_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name) {
    return lookup_fn_in_pkg(s, pkg_id, name);
}
CevGlobalDecl *cev_sema_lookup_global(const Sema *s, CevStr name) {
    return lookup_global(s, name);
}
CevGlobalDecl *cev_sema_lookup_global_in_pkg(const Sema *s, uint32_t pkg_id, CevStr name) {
    return lookup_global_in_pkg(s, pkg_id, name);
}
