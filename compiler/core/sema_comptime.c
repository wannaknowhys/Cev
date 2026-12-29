#include "sema_state.h"
#include "num_lit.h"
#include "type_layout.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

/* Thin local aliases to sema.c helpers declared in sema_state.h */
static const char *type_str(Sema *s, const SemaType *t) {
    return cev_sema_type_str(s->arena, s->diags, t);
}
static bool parse_u64_literal(CevStr text, uint64_t *out_val) {
    return cev_parse_u64_literal(text, out_val);
}
#define make_type cev_sema_make_type
#define same_base_type cev_sema_same_base_type
#define int_literal_fits cev_sema_int_literal_fits
#define int_type_bounds cev_sema_int_type_bounds
#define extract_int_pat_value cev_sema_extract_int_pat_value
#define resolve_type cev_sema_resolve_type
#define resolve_import_alias cev_sema_resolve_import_alias
#define pkg_display_name cev_sema_pkg_display_name
#define lookup_var cev_sema_lookup_var
#define lookup_fn cev_sema_lookup_fn
#define lookup_fn_in_pkg cev_sema_lookup_fn_in_pkg
#define lookup_global cev_sema_lookup_global
#define lookup_global_in_pkg cev_sema_lookup_global_in_pkg

/* =========================================================================
 * Step 3C-2: Compile-Time Function ('comptime fn') & '@emit struct/enum'
 * ========================================================================= */

#define CEV_CT_FN_MAX_STEPS 1000000u
#define CEV_CT_FN_MAX_DEPTH 128u

bool cev_sema_ct_type_is_supported_val(const SemaType *t) {
    if (t == NULL) return false;
    return t->kind == STY_TYPE || t->kind == STY_INT ||
           t->kind == STY_BOOL || t->kind == STY_STR;
}

CtLocal *cev_sema_ct_lookup_var(CtScope *sc, CevStr name) {
    for (CtScope *cur = sc; cur != NULL; cur = cur->parent) {
        for (size_t i = cur->count; i > 0u; i--) {
            if (cev_str_eq(cur->vars[i - 1u].name, name)) {
                return &cur->vars[i - 1u];
            }
        }
    }
    return NULL;
}

bool cev_sema_ct_push_scope_ptr(Sema *s, CtScope **head) {
    CtScope *sc = cev_arena_alloc(s->arena, sizeof(CtScope), sizeof(void *));
    if (sc == NULL) {
        s->diags->oom = true;
        return false;
    }
    memset(sc, 0, sizeof(*sc));
    sc->parent = *head;
    *head = sc;
    return true;
}

void cev_sema_ct_pop_scope_ptr(CtScope **head) {
    if (head != NULL && *head != NULL) {
        *head = (*head)->parent;
    }
}

bool cev_sema_ct_bind_var(Sema *s,
                          CtScope *sc,
                          CevStr name,
                          bool is_const,
                          CtVal val,
                          const CevExpr *lit_subst) {
    if (sc == NULL) return false;
    for (size_t i = 0u; i < sc->count; i++) {
        if (cev_str_eq(sc->vars[i].name, name)) {
            sc->vars[i].is_const = is_const;
            sc->vars[i].val = val;
            sc->vars[i].lit_subst = lit_subst;
            return true;
        }
    }
    if (sc->count == sc->cap) {
        size_t ncap = sc->cap == 0u ? 8u : sc->cap * 2u;
        CtLocal *nv = cev_arena_alloc(s->arena, ncap * sizeof(CtLocal), sizeof(void *));
        if (nv == NULL) {
            s->diags->oom = true;
            return false;
        }
        if (sc->count > 0u) memcpy(nv, sc->vars, sc->count * sizeof(CtLocal));
        sc->vars = nv;
        sc->cap = ncap;
    }
    sc->vars[sc->count].name = name;
    sc->vars[sc->count].is_const = is_const;
    sc->vars[sc->count].val = val;
    sc->vars[sc->count].lit_subst = lit_subst;
    sc->count++;
    return true;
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
    sc->vars[sc->count].lit_subst = NULL;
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

uint64_t cev_sema_ct_hash_type(const SemaType *t) {
    return ct_hash_type(14695981039346656037ULL, t, 0);
}

uint64_t cev_sema_ct_hash_val(const CtVal *a) {
    uint64_t h = 14695981039346656037ULL;
    h = ct_hash_mix(h, (uint64_t)a->kind);
    switch (a->kind) {
    case CTV_TYPE:
    case CTV_TYPE_NODE:
    case CTV_STRUCT_INFO:
    case CTV_ENUM_INFO:
    case CTV_TUPLE_INFO:
    case CTV_FN_INFO:
        h = ct_hash_type(h, a->type_val, 0);
        break;
    case CTV_FIELD_INFO:
    case CTV_VARIANT_INFO:
    case CTV_TUPLE_ELEM_INFO:
        h = ct_hash_type(h, a->type_val, 0);
        h = ct_hash_mix(h, a->u64);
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
    case CTV_FN:
        h = ct_hash_mix(h, (uint64_t)(uintptr_t)a->fn_decl);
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
    case CTV_TYPE_NODE:
        return cev_type_canonical_eq(a->type_val, b->type_val);
    case CTV_STRUCT_INFO:
    case CTV_ENUM_INFO:
    case CTV_TUPLE_INFO:
    case CTV_FN_INFO:
    case CTV_REFL_PAYLOAD:
        return same_base_type(a->type_val, b->type_val, true);
    case CTV_FIELD_INFO:
    case CTV_VARIANT_INFO:
    case CTV_TUPLE_ELEM_INFO:
        return same_base_type(a->type_val, b->type_val, true) && a->u64 == b->u64;
    case CTV_FN:
        return a->fn_decl == b->fn_decl;
    }
    return false;
}

bool cev_sema_ct_val_eq(const CtVal *a, const CtVal *b) {
    return ct_val_eq(a, b);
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
    if (arg->kind == EXPR_POSTFIX_EXPR_TYPE) {
        CevExpr *inner_clone = cev_ast_clone_expr(arg->as.unary.target, s->arena, s->diags);
        if (inner_clone == NULL) return false;
        SemaType *rt = cev_sema_check_expr_type_only(s, inner_clone);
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
                CtLocal *lv = cev_sema_ct_lookup_var(ctx->scope, ty->as.named.name);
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
        return cev_sema_eval_comptime_fn_call(s, fn, ty->as.call.args, ty->as.call.arg_count, ty->span, out);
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

static bool ct_eval_refl_member(Sema *s, const CtVal *base, CevStr fld, CtVal *out) {
    if (base->kind == CTV_STRUCT_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_STRUCT) {
        const CevStructDecl *sd = base->type_val->as.strct.decl;
        if (cev_str_eq_cstr(fld, "name")) {
            out->kind = CTV_STR;
            out->ty = s->ty_str;
            out->sbytes = (const uint8_t *)sd->name.ptr;
            out->slen = sd->name.len;
            return true;
        }
        if (cev_str_eq_cstr(fld, "size") || cev_str_eq_cstr(fld, "align")) {
            CevTypeLayout lo = { 0u, 1u };
            if (cev_type_layout(base->type_val, &s->arena->allocator, &lo) == CEV_LAYOUT_OK) {
                uint64_t v = cev_str_eq_cstr(fld, "size") ? lo.size : lo.align;
                out->kind = CTV_INT;
                out->ty = s->ty_usize;
                out->is_signed = false;
                out->u64 = v;
                out->i64 = (int64_t)v;
                return true;
            }
        }
        return false;
    }
    if (base->kind == CTV_ENUM_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_ENUM) {
        const CevEnumDecl *ed = base->type_val->as.enm.decl;
        if (cev_str_eq_cstr(fld, "name")) {
            out->kind = CTV_STR;
            out->ty = s->ty_str;
            out->sbytes = (const uint8_t *)ed->name.ptr;
            out->slen = ed->name.len;
            return true;
        }
        if (cev_str_eq_cstr(fld, "size") || cev_str_eq_cstr(fld, "align")) {
            CevTypeLayout lo = { 0u, 1u };
            if (cev_type_layout(base->type_val, &s->arena->allocator, &lo) == CEV_LAYOUT_OK) {
                uint64_t v = cev_str_eq_cstr(fld, "size") ? lo.size : lo.align;
                out->kind = CTV_INT;
                out->ty = s->ty_usize;
                out->is_signed = false;
                out->u64 = v;
                out->i64 = (int64_t)v;
                return true;
            }
        }
        return false;
    }
    if (base->kind == CTV_FIELD_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_STRUCT) {
        const CevStructDecl *sd = base->type_val->as.strct.decl;
        size_t fidx = (size_t)base->u64;
        if (fidx < sd->field_count) {
            if (cev_str_eq_cstr(fld, "name")) {
                out->kind = CTV_STR;
                out->ty = s->ty_str;
                out->sbytes = (const uint8_t *)sd->fields[fidx].name.ptr;
                out->slen = sd->fields[fidx].name.len;
                return true;
            }
            if (cev_str_eq_cstr(fld, "offset")) {
                out->kind = CTV_INT;
                out->ty = s->ty_usize;
                out->is_signed = false;
                out->u64 = (uint64_t)base->i64;
                out->i64 = base->i64;
                return true;
            }
            if (cev_str_eq_cstr(fld, "field_type")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = sd->fields[fidx].resolved_type;
                return true;
            }
        }
        return false;
    }
    if (base->kind == CTV_VARIANT_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_ENUM) {
        const CevEnumDecl *ed = base->type_val->as.enm.decl;
        size_t vidx = (size_t)base->u64;
        if (vidx < ed->variant_count) {
            if (cev_str_eq_cstr(fld, "name")) {
                out->kind = CTV_STR;
                out->ty = s->ty_str;
                out->sbytes = (const uint8_t *)ed->variants[vidx].name.ptr;
                out->slen = ed->variants[vidx].name.len;
                return true;
            }
            if (cev_str_eq_cstr(fld, "tag_value")) {
                bool is_s = ed->resolved_tag_type != NULL && ed->resolved_tag_type->as.int_ty.is_signed;
                int64_t tv = is_s ? ed->variants[vidx].tag_signed : (int64_t)ed->variants[vidx].tag_unsigned;
                out->kind = CTV_INT;
                out->ty = s->ty_i64;
                out->is_signed = true;
                out->i64 = tv;
                out->u64 = (uint64_t)tv;
                return true;
            }
            if (cev_str_eq_cstr(fld, "payload")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = ed->variants[vidx].resolved_payload;
                out->bval = true; /* marks optional ?.* const TypeNode */
                return true;
            }
        }
        return false;
    }
    if (base->kind == CTV_TUPLE_ELEM_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_TUPLE) {
        size_t eidx = (size_t)base->u64;
        if (eidx < base->type_val->as.tuple.elem_count) {
            if (cev_str_eq_cstr(fld, "offset")) {
                out->kind = CTV_INT;
                out->ty = s->ty_usize;
                out->is_signed = false;
                out->u64 = (uint64_t)base->i64;
                out->i64 = base->i64;
                return true;
            }
            if (cev_str_eq_cstr(fld, "elem_type")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = base->type_val->as.tuple.elems[eidx];
                return true;
            }
        }
        return false;
    }
    if (base->kind == CTV_TUPLE_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_TUPLE &&
        (cev_str_eq_cstr(fld, "size") || cev_str_eq_cstr(fld, "align"))) {
        CevTypeLayout lo = { 0u, 1u };
        if (cev_type_layout(base->type_val, &s->arena->allocator, &lo) == CEV_LAYOUT_OK) {
            uint64_t v = cev_str_eq_cstr(fld, "size") ? lo.size : lo.align;
            out->kind = CTV_INT;
            out->ty = s->ty_usize;
            out->is_signed = false;
            out->u64 = v;
            out->i64 = (int64_t)v;
            return true;
        }
        return false;
    }
    if (base->kind == CTV_FN_INFO && base->type_val != NULL &&
        base->type_val->kind == STY_FN && cev_str_eq_cstr(fld, "ret")) {
        out->kind = CTV_TYPE_NODE;
        out->ty = s->prog->reflect.type_node_ptr_ty;
        out->type_val = base->type_val->as.fn.ret_type;
        return true;
    }
    if (base->kind == CTV_STR && cev_str_eq_cstr(fld, "len")) {
        out->kind = CTV_INT;
        out->ty = s->ty_usize;
        out->is_signed = false;
        out->u64 = (uint64_t)base->slen;
        out->i64 = (int64_t)base->slen;
        return true;
    }
    if (base->kind == CTV_REFL_PAYLOAD && base->type_val != NULL) {
        const SemaType *rt = base->type_val;
        if (rt->kind == STY_INT) {
            if (cev_str_eq_cstr(fld, "bits")) {
                uint8_t bits = rt->as.int_ty.is_size ? 64u : rt->as.int_ty.bits;
                out->kind = CTV_INT;
                out->ty = s->ty_u16;
                out->is_signed = false;
                out->u64 = bits;
                out->i64 = bits;
                return true;
            }
            if (cev_str_eq_cstr(fld, "signed")) {
                out->kind = CTV_BOOL;
                out->ty = s->ty_bool;
                out->bval = rt->as.int_ty.is_signed;
                return true;
            }
            if (cev_str_eq_cstr(fld, "is_size")) {
                out->kind = CTV_BOOL;
                out->ty = s->ty_bool;
                out->bval = rt->as.int_ty.is_size;
                return true;
            }
        } else if (rt->kind == STY_PTR) {
            if (cev_str_eq_cstr(fld, "pointee")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.ptr.inner;
                return true;
            }
            if (cev_str_eq_cstr(fld, "pointee_const")) {
                out->kind = CTV_BOOL;
                out->ty = s->ty_bool;
                out->bval = rt->as.ptr.inner->is_const;
                return true;
            }
        } else if (rt->kind == STY_SLICE) {
            if (cev_str_eq_cstr(fld, "elem")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.slice.elem;
                return true;
            }
            if (cev_str_eq_cstr(fld, "elem_const")) {
                out->kind = CTV_BOOL;
                out->ty = s->ty_bool;
                out->bval = rt->as.slice.elem->is_const;
                return true;
            }
        } else if (rt->kind == STY_ARRAY) {
            if (cev_str_eq_cstr(fld, "elem")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.array.elem;
                return true;
            }
            if (cev_str_eq_cstr(fld, "len")) {
                out->kind = CTV_INT;
                out->ty = s->ty_usize;
                out->is_signed = false;
                out->u64 = rt->as.array.len;
                out->i64 = (int64_t)rt->as.array.len;
                return true;
            }
            if (cev_str_eq_cstr(fld, "elem_const")) {
                out->kind = CTV_BOOL;
                out->ty = s->ty_bool;
                out->bval = rt->as.array.elem->is_const;
                return true;
            }
        } else if (rt->kind == STY_ENUM && rt->as.enm.decl != NULL &&
                   rt->as.enm.decl->is_result) {
            if (cev_str_eq_cstr(fld, "ok")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.enm.decl->result_ok_type;
                return true;
            }
            if (cev_str_eq_cstr(fld, "err")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.enm.decl->result_err_type;
                return true;
            }
            if (cev_str_eq_cstr(fld, "size") || cev_str_eq_cstr(fld, "align")) {
                CevTypeLayout lo = { 0u, 1u };
                if (cev_type_layout(base->type_val, &s->arena->allocator, &lo) == CEV_LAYOUT_OK) {
                    uint64_t v = cev_str_eq_cstr(fld, "size") ? lo.size : lo.align;
                    out->kind = CTV_INT;
                    out->ty = s->ty_usize;
                    out->is_signed = false;
                    out->u64 = v;
                    out->i64 = (int64_t)v;
                    return true;
                }
            }
        } else if (rt->kind == STY_REENTRANT) {
            if (cev_str_eq_cstr(fld, "qe_type")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.reentrant.qe_type;
                return true;
            }
            if (cev_str_eq_cstr(fld, "reply_type")) {
                out->kind = CTV_TYPE_NODE;
                out->ty = s->prog->reflect.type_node_ptr_ty;
                out->type_val = rt->as.reentrant.reply_type;
                return true;
            }
        }
    }
    return false;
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
            CtLocal *lv = cev_sema_ct_lookup_var(ctx->scope, nm);
            if (lv != NULL) {
                *out = lv->val;
                return true;
            }
        }
        if (s->sema_ct_scope != NULL) {
            CtLocal *lv = cev_sema_ct_lookup_var(s->sema_ct_scope, nm);
            if (lv != NULL && lv->lit_subst == NULL) {
                (void)lookup_var(s, nm);
                *out = lv->val;
                return true;
            }
            if (lv != NULL && lv->lit_subst != NULL) {
                return ct_eval_expr(s, ctx, lv->lit_subst, hint, out);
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
    case EXPR_POSTFIX_INDEX: {
        const CevExpr *tgt = e->as.index.target;
        if (tgt->kind == EXPR_POSTFIX_FIELD && tgt->as.field.target->kind == EXPR_IDENT) {
            CtLocal *lv = NULL;
            CevStr rname = tgt->as.field.target->as.ident.name;
            if (ctx != NULL) lv = cev_sema_ct_lookup_var(ctx->scope, rname);
            if (lv == NULL && s->sema_ct_scope != NULL) {
                lv = cev_sema_ct_lookup_var(s->sema_ct_scope, rname);
            }
            if (lv != NULL && lv->val.type_val != NULL) {
                CtVal idxv;
                if (!ct_eval_expr(s, ctx, e->as.index.index, s->ty_usize, &idxv) ||
                    idxv.kind != CTV_INT || (idxv.is_signed && idxv.i64 < 0)) {
                    return false;
                }
                size_t k = (size_t)idxv.u64;
                CevStr sub = tgt->as.field.field;
                if (lv->val.kind == CTV_STRUCT_INFO && cev_str_eq_cstr(sub, "fields")) {
                    const CevStructDecl *sd = lv->val.type_val->as.strct.decl;
                    if (k >= sd->field_count) return false;
                    uint64_t running = 0u, cur_off = 0u;
                    for (size_t fi = 0u; fi <= k; fi++) {
                        CevTypeLayout flo = { 0u, 1u };
                        (void)cev_type_layout(sd->fields[fi].resolved_type, &s->arena->allocator, &flo);
                        uint64_t al = flo.align == 0u ? 1u : flo.align;
                        cur_off = (running + (al - 1u)) & ~(al - 1u);
                        running = cur_off + flo.size;
                    }
                    (void)lookup_var(s, rname);
                    out->kind = CTV_FIELD_INFO;
                    out->type_val = lv->val.type_val;
                    out->u64 = (uint64_t)k;
                    out->i64 = (int64_t)cur_off;
                    return true;
                }
                if (lv->val.kind == CTV_ENUM_INFO && cev_str_eq_cstr(sub, "variants")) {
                    const CevEnumDecl *ed = lv->val.type_val->as.enm.decl;
                    if (k >= ed->variant_count) return false;
                    (void)lookup_var(s, rname);
                    out->kind = CTV_VARIANT_INFO;
                    out->type_val = lv->val.type_val;
                    out->u64 = (uint64_t)k;
                    return true;
                }
                if (lv->val.kind == CTV_TUPLE_INFO && cev_str_eq_cstr(sub, "elems")) {
                    const SemaType *tt = lv->val.type_val;
                    if (k >= tt->as.tuple.elem_count) return false;
                    uint64_t running = 0u, cur_off = 0u;
                    for (size_t ei = 0u; ei <= k; ei++) {
                        CevTypeLayout elo = { 0u, 1u };
                        (void)cev_type_layout(tt->as.tuple.elems[ei], &s->arena->allocator, &elo);
                        uint64_t al = elo.align == 0u ? 1u : elo.align;
                        cur_off = (running + (al - 1u)) & ~(al - 1u);
                        running = cur_off + elo.size;
                    }
                    (void)lookup_var(s, rname);
                    out->kind = CTV_TUPLE_ELEM_INFO;
                    out->type_val = lv->val.type_val;
                    out->u64 = (uint64_t)k;
                    out->i64 = (int64_t)cur_off;
                    return true;
                }
                if (lv->val.kind == CTV_FN_INFO && cev_str_eq_cstr(sub, "params")) {
                    const SemaType *ft = lv->val.type_val;
                    if (k >= ft->as.fn.param_count) return false;
                    (void)lookup_var(s, rname);
                    out->kind = CTV_TYPE_NODE;
                    out->ty = s->prog->reflect.type_node_ptr_ty;
                    out->type_val = ft->as.fn.param_types[k];
                    return true;
                }
            }
        }
        return false;
    }
    case EXPR_POSTFIX_FIELD: {
        if (e->as.field.target->kind == EXPR_POSTFIX_INDEX) {
            CtVal base;
            if (ct_eval_expr(s, ctx, e->as.field.target, NULL, &base)) {
                if (ct_eval_refl_member(s, &base, e->as.field.field, out)) {
                    return true;
                }
            }
            return false;
        }
        if (e->as.field.target->kind == EXPR_POSTFIX_FIELD &&
            e->as.field.target->as.field.target->kind == EXPR_IDENT &&
            cev_str_eq_cstr(e->as.field.field, "len")) {
            CtLocal *lv = NULL;
            CevStr rname = e->as.field.target->as.field.target->as.ident.name;
            if (ctx != NULL) lv = cev_sema_ct_lookup_var(ctx->scope, rname);
            if (lv == NULL && s->sema_ct_scope != NULL) {
                lv = cev_sema_ct_lookup_var(s->sema_ct_scope, rname);
            }
            if (lv != NULL && lv->val.type_val != NULL) {
                (void)lookup_var(s, rname);
                CevStr sub = e->as.field.target->as.field.field;
                size_t cnt = SIZE_MAX;
                if (lv->val.kind == CTV_STRUCT_INFO && cev_str_eq_cstr(sub, "fields")) {
                    cnt = lv->val.type_val->as.strct.decl->field_count;
                } else if (lv->val.kind == CTV_ENUM_INFO && cev_str_eq_cstr(sub, "variants")) {
                    cnt = lv->val.type_val->as.enm.decl->variant_count;
                } else if (lv->val.kind == CTV_TUPLE_INFO && cev_str_eq_cstr(sub, "elems")) {
                    cnt = lv->val.type_val->as.tuple.elem_count;
                } else if (lv->val.kind == CTV_FN_INFO && cev_str_eq_cstr(sub, "params")) {
                    cnt = lv->val.type_val->as.fn.param_count;
                }
                if (cnt != SIZE_MAX) {
                    out->kind = CTV_INT;
                    out->ty = s->ty_usize;
                    out->is_signed = false;
                    out->u64 = (uint64_t)cnt;
                    out->i64 = (int64_t)cnt;
                    return true;
                }
            }
        }
        if (e->as.field.target->kind == EXPR_IDENT) {
            CtLocal *lv = NULL;
            if (ctx != NULL) lv = cev_sema_ct_lookup_var(ctx->scope, e->as.field.target->as.ident.name);
            if (lv == NULL && s->sema_ct_scope != NULL) {
                lv = cev_sema_ct_lookup_var(s->sema_ct_scope, e->as.field.target->as.ident.name);
            }
            if (lv != NULL) {
                (void)lookup_var(s, e->as.field.target->as.ident.name);
                if (ct_eval_refl_member(s, &lv->val, e->as.field.field, out)) {
                    return true;
                }
            }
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
    case EXPR_TYPE_INFO: {
        SemaType *qt = e->as.type_query.resolved_type != NULL
                           ? e->as.type_query.resolved_type
                           : resolve_type(s, e->as.type_query.type);
        if (qt == NULL) return false;
        out->kind = CTV_TYPE_NODE;
        out->ty = s->prog->reflect.type_node_ptr_ty;
        out->type_val = qt;
        return true;
    }
    case EXPR_TYPE_OF: {
        CevExpr *clone = cev_ast_clone_expr(e->as.unary.target, s->arena, s->diags);
        if (clone == NULL) return false;
        SemaType *tt = cev_sema_check_expr_type_only(s, clone);
        if (tt == NULL) return false;
        out->kind = CTV_TYPE_NODE;
        out->ty = s->prog->reflect.type_node_ptr_ty;
        out->type_val = tt;
        return true;
    }
    case EXPR_POSTFIX_EXPR_TYPE: {
        CevExpr *clone = cev_ast_clone_expr(e->as.unary.target, s->arena, s->diags);
        if (clone == NULL) return false;
        SemaType *tt = cev_sema_check_expr_type_only(s, clone);
        if (tt == NULL) return false;
        out->kind = CTV_TYPE;
        out->ty = s->ty_type;
        out->type_val = tt;
        return true;
    }
    case EXPR_POSTFIX_SIZE:
    case EXPR_POSTFIX_ALIGN: {
        CevExpr *clone = cev_ast_clone_expr(e->as.unary.target, s->arena, s->diags);
        if (clone == NULL) return false;
        SemaType *qt = cev_sema_check_expr_type_only(s, clone);
        if (qt == NULL) return false;
        CevTypeLayout qlo = { 0u, 1u };
        if (cev_type_layout(qt, &s->arena->allocator, &qlo) != CEV_LAYOUT_OK) return false;
        uint64_t val = (e->kind == EXPR_POSTFIX_SIZE) ? qlo.size : qlo.align;
        out->kind = CTV_INT;
        out->ty = s->ty_usize;
        out->is_signed = false;
        out->u64 = val;
        out->i64 = (int64_t)val;
        return true;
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
            (lv.kind == CTV_BOOL || lv.kind == CTV_TYPE || lv.kind == CTV_STR ||
             lv.kind == CTV_TYPE_NODE)) {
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
        return cev_sema_eval_comptime_fn_call(s, fn, e->as.call.args, e->as.call.arg_count, e->span, out);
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
            if (!cev_sema_ct_type_is_supported_val(ann)) {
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
        CtLocal *lv = cev_sema_ct_lookup_var(ctx->scope, st->as.assign.lhs->as.ident.name);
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

bool cev_sema_eval_comptime_fn_call(Sema *s,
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

bool cev_sema_eval_comptime_usize(Sema *s, const CevExpr *e, uint64_t *out_val) {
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

CevComptimeVal *cev_sema_ct_val_to_comptime_val(Sema *s, const CtVal *v) {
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

bool cev_sema_ct_eval_type_arg(Sema *s, const CevExpr *arg, SemaType **out_ty) {
    return ct_eval_type_arg_as_type(s, arg, out_ty);
}

bool cev_sema_ct_eval_scalar_arg(Sema *s, const CevExpr *arg, SemaType *target_ty, CtVal *out_val) {
    CtEvalCtx local_ctx;
    memset(&local_ctx, 0, sizeof(local_ctx));
    CtEvalCtx *saved_ctx = s->ct_ctx;
    if (saved_ctx == NULL) {
        s->ct_steps = 0u;
        s->ct_step_limit_hit = false;
        s->ct_ctx = &local_ctx;
    }
    CtVal res;
    bool ok = ct_eval_expr(s, s->ct_ctx, arg, target_ty, &res);
    if (ok && target_ty != NULL) {
        ok = ct_coerce_val(s, &res, target_ty, arg->span);
    } else if (ok) {
        ok = ct_finalize_default(s, &res, arg->span);
    }
    s->ct_ctx = saved_ctx;
    if (!ok) return false;
    *out_val = res;
    return true;
}

bool cev_sema_ct_try_eval_expr(Sema *s, const CevExpr *e, CtVal *out_val) {
    if (e == NULL || s->diags->oom) return false;
    size_t saved_count = s->diags->count;
    size_t saved_errs = s->diags->error_count;
    size_t saved_steps = s->ct_steps;
    bool saved_hit = s->ct_step_limit_hit;

    CtEvalCtx local_ctx;
    memset(&local_ctx, 0, sizeof(local_ctx));
    CtEvalCtx *saved_ctx = s->ct_ctx;
    if (saved_ctx == NULL) {
        s->ct_steps = 0u;
        s->ct_step_limit_hit = false;
        s->ct_ctx = &local_ctx;
    }
    CtVal res;
    memset(&res, 0, sizeof(res));
    bool ok = ct_eval_expr(s, s->ct_ctx, e, NULL, &res);
    s->ct_ctx = saved_ctx;

    if (!ok || s->diags->error_count > saved_errs) {
        s->diags->count = saved_count;
        s->diags->error_count = saved_errs;
        s->ct_steps = saved_steps;
        s->ct_step_limit_hit = saved_hit;
        return false;
    }
    *out_val = res;
    return true;
}

bool cev_sema_try_eval_comptime_type_call_expr(Sema *s, const CevExpr *e, SemaType **out_ty) {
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
    if (!cev_sema_eval_comptime_fn_call(s, fn, e->as.call.args, e->as.call.arg_count, e->span, &res)) {
        return false;
    }
    if (res.kind != CTV_TYPE || res.type_val == NULL) return false;
    *out_ty = res.type_val;
    return true;
}

