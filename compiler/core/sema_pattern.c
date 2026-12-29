#include "sema_pattern.h"

#include "buf.h"
#include "type_layout.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t cev_pat_int_key_signed(int64_t v) {
    return ((uint64_t)v) ^ 0x8000000000000000ULL;
}

uint64_t cev_pat_int_key_unsigned(uint64_t v) {
    return v;
}

static int64_t key_to_signed(uint64_t key) {
    return (int64_t)(key ^ 0x8000000000000000ULL);
}

void cev_pat_int_domain_keys(const SemaType *int_ty, uint64_t *out_lo, uint64_t *out_hi) {
    uint8_t bits = int_ty->as.int_ty.bits;
    if (int_ty->as.int_ty.is_signed) {
        int64_t lo_s = (bits >= 64u) ? INT64_MIN : -(1LL << (bits - 1u));
        int64_t hi_s = (bits >= 64u) ? INT64_MAX : ((1LL << (bits - 1u)) - 1LL);
        *out_lo = cev_pat_int_key_signed(lo_s);
        *out_hi = cev_pat_int_key_signed(hi_s);
    } else {
        uint64_t hi_u = (bits >= 64u) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
        *out_lo = 0u;
        *out_hi = hi_u;
    }
}

typedef enum {
    PM_WILD = 0,
    PM_CTOR,
    PM_INT_RANGE
} PmKind;

typedef struct PmPat PmPat;
struct PmPat {
    PmKind kind;
    size_t ctor_id;      /* PM_CTOR: variant_idx / opt(0=null,1=some) / bool(0=false,1=true) / tuple(0) */
    const PmPat **subs;  /* PM_CTOR sub-patterns */
    size_t sub_count;
    uint64_t lo_key;     /* PM_INT_RANGE closed interval [lo_key, hi_key] */
    uint64_t hi_key;
};

static const PmPat k_pm_wild = {PM_WILD, 0u, NULL, 0u, 0u, 0u};

struct CevPatMatrix {
    CevArena *arena;
    CevDiagList *diags;
    const SemaType *root_ty;
    const PmPat **rows;
    size_t row_count;
    size_t row_cap;
};

static const SemaType *strip_const_ty(const SemaType *t) {
    return t;
}

static size_t type_ctor_count(const SemaType *ty) {
    if (ty == NULL) return 0u;
    switch (ty->kind) {
    case STY_ENUM:
        return (ty->as.enm.decl != NULL) ? ty->as.enm.decl->variant_count : 0u;
    case STY_OPT:
        return 2u; /* 0 = null, 1 = .Some */
    case STY_BOOL:
        return 2u; /* 0 = false, 1 = true */
    case STY_TUPLE:
    case STY_VOID:
        return 1u;
    default:
        return 0u;
    }
}

static size_t type_ctor_arity(const SemaType *ty, size_t ctor_id) {
    if (ty == NULL) return 0u;
    switch (ty->kind) {
    case STY_ENUM: {
        const CevEnumDecl *ed = ty->as.enm.decl;
        if (ed == NULL || ctor_id >= ed->variant_count) return 0u;
        const SemaType *pay = ed->variants[ctor_id].resolved_payload;
        return (pay != NULL && !cev_type_is_zst(pay)) ? 1u : 0u;
    }
    case STY_OPT:
        return (ctor_id == 1u) ? 1u : 0u;
    case STY_BOOL:
    case STY_VOID:
        return 0u;
    case STY_TUPLE:
        return ty->as.tuple.elem_count;
    default:
        return 0u;
    }
}

static void fill_ctor_sub_types(const SemaType *ty, size_t ctor_id, const SemaType **out_subs) {
    switch (ty->kind) {
    case STY_ENUM: {
        const SemaType *pay = ty->as.enm.decl->variants[ctor_id].resolved_payload;
        if (pay != NULL && !cev_type_is_zst(pay)) {
            out_subs[0] = strip_const_ty(pay);
        }
        break;
    }
    case STY_OPT:
        if (ctor_id == 1u) {
            out_subs[0] = strip_const_ty(ty->as.opt.inner);
        }
        break;
    case STY_TUPLE:
        for (size_t i = 0u; i < ty->as.tuple.elem_count; i++) {
            out_subs[i] = strip_const_ty(ty->as.tuple.elems[i]);
        }
        break;
    default:
        break;
    }
}

static const PmPat *convert_ast_pat(CevArena *arena, CevDiagList *diags,
                                    const CevSwitchPat *pat, const SemaType *ty) {
    if (pat == NULL || ty == NULL) return &k_pm_wild;
    switch (pat->kind) {
    case SPAT_WILDCARD:
    case SPAT_BIND:
        return &k_pm_wild;
    case SPAT_NULL: {
        PmPat *p = cev_arena_alloc(arena, sizeof(PmPat), sizeof(void *));
        if (p == NULL) { diags->oom = true; return &k_pm_wild; }
        memset(p, 0, sizeof(*p));
        p->kind = PM_CTOR;
        p->ctor_id = 0u;
        p->sub_count = 0u;
        return p;
    }
    case SPAT_EXPR: {
        PmPat *p = cev_arena_alloc(arena, sizeof(PmPat), sizeof(void *));
        if (p == NULL) { diags->oom = true; return &k_pm_wild; }
        memset(p, 0, sizeof(*p));
        if (ty->kind == STY_BOOL) {
            p->kind = PM_CTOR;
            p->ctor_id = pat->resolved_bool ? 1u : 0u;
            p->sub_count = 0u;
        } else {
            uint64_t k = ty->as.int_ty.is_signed
                             ? cev_pat_int_key_signed(pat->resolved_i64)
                             : cev_pat_int_key_unsigned(pat->resolved_u64);
            p->kind = PM_INT_RANGE;
            p->lo_key = k;
            p->hi_key = k;
        }
        return p;
    }
    case SPAT_RANGE: {
        PmPat *p = cev_arena_alloc(arena, sizeof(PmPat), sizeof(void *));
        if (p == NULL) { diags->oom = true; return &k_pm_wild; }
        memset(p, 0, sizeof(*p));
        p->kind = PM_INT_RANGE;
        p->lo_key = pat->range_lo_key;
        p->hi_key = pat->range_hi_key;
        return p;
    }
    case SPAT_ENUM_VARIANT: {
        PmPat *p = cev_arena_alloc(arena, sizeof(PmPat), sizeof(void *));
        if (p == NULL) { diags->oom = true; return &k_pm_wild; }
        memset(p, 0, sizeof(*p));
        p->kind = PM_CTOR;
        if (ty->kind == STY_OPT) {
            p->ctor_id = 1u; /* .Some */
            p->sub_count = 1u;
            p->subs = cev_arena_alloc(arena, sizeof(const PmPat *), sizeof(void *));
            if (p->subs == NULL) { diags->oom = true; return &k_pm_wild; }
            p->subs[0] = (pat->payload_pat != NULL)
                             ? convert_ast_pat(arena, diags, pat->payload_pat, ty->as.opt.inner)
                             : &k_pm_wild;
        } else {
            p->ctor_id = pat->resolved_variant_idx;
            size_t ar = type_ctor_arity(ty, p->ctor_id);
            p->sub_count = ar;
            if (ar == 1u) {
                const SemaType *pay = ty->as.enm.decl->variants[p->ctor_id].resolved_payload;
                p->subs = cev_arena_alloc(arena, sizeof(const PmPat *), sizeof(void *));
                if (p->subs == NULL) { diags->oom = true; return &k_pm_wild; }
                p->subs[0] = (pat->payload_pat != NULL)
                                 ? convert_ast_pat(arena, diags, pat->payload_pat, pay)
                                 : &k_pm_wild;
            }
        }
        return p;
    }
    case SPAT_TUPLE: {
        PmPat *p = cev_arena_alloc(arena, sizeof(PmPat), sizeof(void *));
        if (p == NULL) { diags->oom = true; return &k_pm_wild; }
        memset(p, 0, sizeof(*p));
        p->kind = PM_CTOR;
        p->ctor_id = 0u;
        if (ty->kind == STY_VOID || pat->elem_count == 0u) {
            p->sub_count = 0u;
        } else {
            p->sub_count = pat->elem_count;
            p->subs = cev_arena_alloc(arena, pat->elem_count * sizeof(const PmPat *), sizeof(void *));
            if (p->subs == NULL) { diags->oom = true; return &k_pm_wild; }
            for (size_t i = 0u; i < pat->elem_count; i++) {
                p->subs[i] = convert_ast_pat(arena, diags, &pat->elems[i], ty->as.tuple.elems[i]);
            }
        }
        return p;
    }
    }
    return &k_pm_wild;
}

typedef struct {
    const PmPat ***rows;
    size_t nrows;
    size_t ncols;
} Matrix;

typedef struct {
    uint64_t lo;
    uint64_t hi;
} KeyInterval;

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a;
    uint64_t y = *(const uint64_t *)b;
    return (x < y) ? -1 : ((x > y) ? 1 : 0);
}

/* Partition [qlo, qhi] into disjoint elementary intervals relative to col 0 of P. */
static KeyInterval *partition_int_intervals(CevArena *arena, CevDiagList *diags,
                                            const Matrix *P, uint64_t qlo, uint64_t qhi,
                                            size_t *out_count) {
    size_t max_pts = 2u * P->nrows + 2u;
    uint64_t *pts = cev_arena_alloc(arena, max_pts * sizeof(uint64_t), sizeof(uint64_t));
    if (pts == NULL) { diags->oom = true; *out_count = 0u; return NULL; }

    size_t npts = 0u;
    pts[npts++] = qlo;
    for (size_t r = 0u; r < P->nrows; r++) {
        const PmPat *cell = P->rows[r][0];
        if (cell->kind != PM_INT_RANGE) continue;
        if (cell->hi_key < qlo || cell->lo_key > qhi) continue;
        uint64_t clo = (cell->lo_key < qlo) ? qlo : cell->lo_key;
        uint64_t chi = (cell->hi_key > qhi) ? qhi : cell->hi_key;
        pts[npts++] = clo;
        if (chi < qhi) {
            pts[npts++] = chi + 1u;
        }
    }
    qsort(pts, npts, sizeof(uint64_t), cmp_u64);

    /* Deduplicate sorted boundary starts. */
    size_t uniq = 0u;
    for (size_t i = 0u; i < npts; i++) {
        if (uniq == 0u || pts[i] != pts[uniq - 1u]) {
            pts[uniq++] = pts[i];
        }
    }

    KeyInterval *ivs = cev_arena_alloc(arena, uniq * sizeof(KeyInterval), sizeof(uint64_t));
    if (ivs == NULL) { diags->oom = true; *out_count = 0u; return NULL; }
    for (size_t i = 0u; i < uniq; i++) {
        ivs[i].lo = pts[i];
        ivs[i].hi = (i + 1u < uniq) ? (pts[i + 1u] - 1u) : qhi;
    }
    *out_count = uniq;
    return ivs;
}

static bool specialize_ctor(CevArena *arena, CevDiagList *diags,
                            const Matrix *P, size_t ctor_id, size_t arity,
                            Matrix *out_P) {
    size_t new_ncols = arity + (P->ncols - 1u);
    const PmPat ***nrows = (P->nrows > 0u)
                               ? cev_arena_alloc(arena, P->nrows * sizeof(const PmPat **), sizeof(void *))
                               : NULL;
    if (P->nrows > 0u && nrows == NULL) { diags->oom = true; return false; }

    size_t cnt = 0u;
    for (size_t r = 0u; r < P->nrows; r++) {
        const PmPat *p0 = P->rows[r][0];
        if (p0->kind == PM_CTOR) {
            if (p0->ctor_id != ctor_id) continue;
            const PmPat **row = (new_ncols > 0u)
                                    ? cev_arena_alloc(arena, new_ncols * sizeof(const PmPat *), sizeof(void *))
                                    : NULL;
            if (new_ncols > 0u && row == NULL) { diags->oom = true; return false; }
            for (size_t k = 0u; k < arity; k++) {
                row[k] = (k < p0->sub_count) ? p0->subs[k] : &k_pm_wild;
            }
            for (size_t k = 1u; k < P->ncols; k++) {
                row[arity + k - 1u] = P->rows[r][k];
            }
            nrows[cnt++] = row;
        } else if (p0->kind == PM_WILD) {
            const PmPat **row = (new_ncols > 0u)
                                    ? cev_arena_alloc(arena, new_ncols * sizeof(const PmPat *), sizeof(void *))
                                    : NULL;
            if (new_ncols > 0u && row == NULL) { diags->oom = true; return false; }
            for (size_t k = 0u; k < arity; k++) {
                row[k] = &k_pm_wild;
            }
            for (size_t k = 1u; k < P->ncols; k++) {
                row[arity + k - 1u] = P->rows[r][k];
            }
            nrows[cnt++] = row;
        }
    }
    out_P->rows = nrows;
    out_P->nrows = cnt;
    out_P->ncols = new_ncols;
    return true;
}

static bool specialize_default(CevArena *arena, CevDiagList *diags,
                               const Matrix *P, Matrix *out_P) {
    size_t new_ncols = P->ncols - 1u;
    const PmPat ***nrows = (P->nrows > 0u)
                               ? cev_arena_alloc(arena, P->nrows * sizeof(const PmPat **), sizeof(void *))
                               : NULL;
    if (P->nrows > 0u && nrows == NULL) { diags->oom = true; return false; }
    size_t cnt = 0u;
    for (size_t r = 0u; r < P->nrows; r++) {
        if (P->rows[r][0]->kind == PM_WILD) {
            nrows[cnt++] = (new_ncols > 0u) ? &P->rows[r][1] : NULL;
        }
    }
    out_P->rows = nrows;
    out_P->nrows = cnt;
    out_P->ncols = new_ncols;
    return true;
}

static bool specialize_int_iv(CevArena *arena, CevDiagList *diags,
                              const Matrix *P, uint64_t lo, uint64_t hi,
                              Matrix *out_P) {
    size_t new_ncols = P->ncols - 1u;
    const PmPat ***nrows = (P->nrows > 0u)
                               ? cev_arena_alloc(arena, P->nrows * sizeof(const PmPat **), sizeof(void *))
                               : NULL;
    if (P->nrows > 0u && nrows == NULL) { diags->oom = true; return false; }
    size_t cnt = 0u;
    for (size_t r = 0u; r < P->nrows; r++) {
        const PmPat *p0 = P->rows[r][0];
        if (p0->kind == PM_WILD ||
            (p0->kind == PM_INT_RANGE && p0->lo_key <= lo && p0->hi_key >= hi)) {
            nrows[cnt++] = (new_ncols > 0u) ? &P->rows[r][1] : NULL;
        }
    }
    out_P->rows = nrows;
    out_P->nrows = cnt;
    out_P->ncols = new_ncols;
    return true;
}

static bool is_useful_rec(CevArena *arena, CevDiagList *diags,
                          const Matrix *P, const PmPat *const *q,
                          const SemaType *const *col_tys, size_t depth) {
    if (diags->oom) return true;
    if (P->ncols == 0u) {
        return P->nrows == 0u;
    }
    if (depth > 64u) {
        return true;
    }

    const SemaType *ty0 = col_tys[0];
    const PmPat *q0 = q[0];

    if (ty0->kind == STY_INT) {
        uint64_t qlo = 0u;
        uint64_t qhi = 0u;
        if (q0->kind == PM_INT_RANGE) {
            qlo = q0->lo_key;
            qhi = q0->hi_key;
        } else {
            cev_pat_int_domain_keys(ty0, &qlo, &qhi);
        }
        size_t iv_cnt = 0u;
        KeyInterval *ivs = partition_int_intervals(arena, diags, P, qlo, qhi, &iv_cnt);
        if (ivs == NULL) return true;
        for (size_t i = 0u; i < iv_cnt; i++) {
            Matrix subP;
            if (!specialize_int_iv(arena, diags, P, ivs[i].lo, ivs[i].hi, &subP)) return true;
            if (is_useful_rec(arena, diags, &subP, q + 1, col_tys + 1, depth + 1u)) {
                return true;
            }
        }
        return false;
    }

    if (q0->kind == PM_CTOR) {
        size_t c = q0->ctor_id;
        size_t ar = type_ctor_arity(ty0, c);
        Matrix subP;
        if (!specialize_ctor(arena, diags, P, c, ar, &subP)) return true;
        size_t new_ncols = ar + (P->ncols - 1u);
        const PmPat **nq = (new_ncols > 0u)
                               ? cev_arena_alloc(arena, new_ncols * sizeof(const PmPat *), sizeof(void *))
                               : NULL;
        const SemaType **ntys = (new_ncols > 0u)
                                    ? cev_arena_alloc(arena, new_ncols * sizeof(const SemaType *), sizeof(void *))
                                    : NULL;
        if (new_ncols > 0u && (nq == NULL || ntys == NULL)) { diags->oom = true; return true; }
        for (size_t k = 0u; k < ar; k++) {
            nq[k] = (k < q0->sub_count) ? q0->subs[k] : &k_pm_wild;
        }
        fill_ctor_sub_types(ty0, c, ntys);
        for (size_t k = 1u; k < P->ncols; k++) {
            nq[ar + k - 1u] = q[k];
            ntys[ar + k - 1u] = col_tys[k];
        }
        return is_useful_rec(arena, diags, &subP, nq, ntys, depth + 1u);
    }

    /* q0 is PM_WILD on a finite-constructor type. */
    size_t nctors = type_ctor_count(ty0);
    if (nctors == 0u) {
        Matrix defP;
        if (!specialize_default(arena, diags, P, &defP)) return true;
        return is_useful_rec(arena, diags, &defP, q + 1, col_tys + 1, depth + 1u);
    }

    bool *seen = cev_arena_alloc(arena, nctors * sizeof(bool), 1u);
    if (seen == NULL) { diags->oom = true; return true; }
    memset(seen, 0, nctors * sizeof(bool));
    size_t seen_cnt = 0u;
    for (size_t r = 0u; r < P->nrows; r++) {
        if (P->rows[r][0]->kind == PM_CTOR && P->rows[r][0]->ctor_id < nctors) {
            if (!seen[P->rows[r][0]->ctor_id]) {
                seen[P->rows[r][0]->ctor_id] = true;
                seen_cnt++;
            }
        }
    }

    if (seen_cnt == nctors) {
        /* Complete signature: useful iff useful for at least one constructor. */
        for (size_t c = 0u; c < nctors; c++) {
            size_t ar = type_ctor_arity(ty0, c);
            Matrix subP;
            if (!specialize_ctor(arena, diags, P, c, ar, &subP)) return true;
            size_t new_ncols = ar + (P->ncols - 1u);
            const PmPat **nq = (new_ncols > 0u)
                                   ? cev_arena_alloc(arena, new_ncols * sizeof(const PmPat *), sizeof(void *))
                                   : NULL;
            const SemaType **ntys = (new_ncols > 0u)
                                        ? cev_arena_alloc(arena, new_ncols * sizeof(const SemaType *), sizeof(void *))
                                        : NULL;
            if (new_ncols > 0u && (nq == NULL || ntys == NULL)) { diags->oom = true; return true; }
            for (size_t k = 0u; k < ar; k++) nq[k] = &k_pm_wild;
            fill_ctor_sub_types(ty0, c, ntys);
            for (size_t k = 1u; k < P->ncols; k++) {
                nq[ar + k - 1u] = q[k];
                ntys[ar + k - 1u] = col_tys[k];
            }
            if (is_useful_rec(arena, diags, &subP, nq, ntys, depth + 1u)) {
                return true;
            }
        }
        return false;
    }

    Matrix defP;
    if (!specialize_default(arena, diags, P, &defP)) return true;
    return is_useful_rec(arena, diags, &defP, q + 1, col_tys + 1, depth + 1u);
}

/* Witness vector element formatted as a string for diagnostics. */
static const char *fmt_ctor_witness(CevArena *arena, CevDiagList *diags,
                                    const SemaType *ty, size_t ctor_id,
                                    const char *const *sub_strs, size_t arity) {
    CevBuf b;
    cev_buf_init(&b, arena);
    switch (ty->kind) {
    case STY_ENUM: {
        const CevEnumVariant *v = &ty->as.enm.decl->variants[ctor_id];
        cev_buf_putc(&b, '.');
        cev_buf_put_str(&b, v->name);
        if (arity == 1u) {
            cev_buf_putc(&b, '(');
            cev_buf_puts(&b, sub_strs[0]);
            cev_buf_putc(&b, ')');
        }
        break;
    }
    case STY_OPT:
        if (ctor_id == 0u) {
            cev_buf_puts(&b, "null");
        } else {
            cev_buf_puts(&b, ".Some(");
            cev_buf_puts(&b, sub_strs[0]);
            cev_buf_putc(&b, ')');
        }
        break;
    case STY_BOOL:
        cev_buf_puts(&b, ctor_id == 0u ? "false" : "true");
        break;
    case STY_VOID:
        cev_buf_puts(&b, "()");
        break;
    case STY_TUPLE:
        cev_buf_putc(&b, '(');
        for (size_t i = 0u; i < arity; i++) {
            if (i > 0u) cev_buf_puts(&b, ", ");
            cev_buf_puts(&b, sub_strs[i]);
        }
        if (arity == 1u) cev_buf_putc(&b, ',');
        cev_buf_putc(&b, ')');
        break;
    default:
        cev_buf_putc(&b, '_');
        break;
    }
    if (b.oom) { diags->oom = true; return "_"; }
    CevStr s = cev_buf_finish(&b);
    char *copy = cev_arena_alloc(arena, s.len + 1u, 1u);
    if (copy == NULL) { diags->oom = true; return "_"; }
    memcpy(copy, s.ptr, s.len);
    copy[s.len] = '\0';
    return copy;
}

static const char *fmt_int_witness(CevArena *arena, CevDiagList *diags,
                                   const SemaType *ty, uint64_t sample_key) {
    char tmp[32];
    if (ty->as.int_ty.is_signed) {
        snprintf(tmp, sizeof(tmp), "%lld", (long long)key_to_signed(sample_key));
    } else {
        snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)sample_key);
    }
    size_t len = strlen(tmp);
    char *copy = cev_arena_alloc(arena, len + 1u, 1u);
    if (copy == NULL) { diags->oom = true; return "_"; }
    memcpy(copy, tmp, len + 1u);
    return copy;
}

/*
 * Find a concrete uncovered witness tuple of length P->ncols.
 * Returns true if an uncovered value exists, populating out_w[0..P->ncols-1].
 */
static bool find_witness_rec(CevArena *arena, CevDiagList *diags,
                             const Matrix *P, const SemaType *const *col_tys,
                             const char **out_w, size_t depth) {
    if (diags->oom || depth > 64u) return false;
    if (P->ncols == 0u) {
        return P->nrows == 0u;
    }

    const SemaType *ty0 = col_tys[0];

    if (ty0->kind == STY_INT) {
        uint64_t dom_lo = 0u;
        uint64_t dom_hi = 0u;
        cev_pat_int_domain_keys(ty0, &dom_lo, &dom_hi);
        size_t iv_cnt = 0u;
        KeyInterval *ivs = partition_int_intervals(arena, diags, P, dom_lo, dom_hi, &iv_cnt);
        if (ivs == NULL) return false;
        for (size_t i = 0u; i < iv_cnt; i++) {
            Matrix subP;
            if (!specialize_int_iv(arena, diags, P, ivs[i].lo, ivs[i].hi, &subP)) return false;
            if (find_witness_rec(arena, diags, &subP, col_tys + 1, out_w + 1, depth + 1u)) {
                /* Pick 0 if in interval (friendliest diagnostic), else ivs[i].lo. */
                uint64_t zero_key = ty0->as.int_ty.is_signed ? cev_pat_int_key_signed(0) : 0u;
                uint64_t sample = (ivs[i].lo <= zero_key && zero_key <= ivs[i].hi) ? zero_key : ivs[i].lo;
                out_w[0] = fmt_int_witness(arena, diags, ty0, sample);
                return true;
            }
        }
        return false;
    }

    size_t nctors = type_ctor_count(ty0);
    if (nctors == 0u) {
        Matrix defP;
        if (!specialize_default(arena, diags, P, &defP)) return false;
        if (find_witness_rec(arena, diags, &defP, col_tys + 1, out_w + 1, depth + 1u)) {
            out_w[0] = "_";
            return true;
        }
        return false;
    }

    bool *seen = cev_arena_alloc(arena, nctors * sizeof(bool), 1u);
    if (seen == NULL) { diags->oom = true; return false; }
    memset(seen, 0, nctors * sizeof(bool));
    size_t seen_cnt = 0u;
    for (size_t r = 0u; r < P->nrows; r++) {
        if (P->rows[r][0]->kind == PM_CTOR && P->rows[r][0]->ctor_id < nctors) {
            if (!seen[P->rows[r][0]->ctor_id]) {
                seen[P->rows[r][0]->ctor_id] = true;
                seen_cnt++;
            }
        }
    }

    if (seen_cnt == nctors) {
        for (size_t c = 0u; c < nctors; c++) {
            size_t ar = type_ctor_arity(ty0, c);
            Matrix subP;
            if (!specialize_ctor(arena, diags, P, c, ar, &subP)) return false;
            size_t new_ncols = ar + (P->ncols - 1u);
            const SemaType **ntys = (new_ncols > 0u)
                                        ? cev_arena_alloc(arena, new_ncols * sizeof(const SemaType *), sizeof(void *))
                                        : NULL;
            const char **sub_w = (new_ncols > 0u)
                                     ? cev_arena_alloc(arena, new_ncols * sizeof(const char *), sizeof(void *))
                                     : NULL;
            if (new_ncols > 0u && (ntys == NULL || sub_w == NULL)) { diags->oom = true; return false; }
            fill_ctor_sub_types(ty0, c, ntys);
            for (size_t k = 1u; k < P->ncols; k++) {
                ntys[ar + k - 1u] = col_tys[k];
            }
            if (find_witness_rec(arena, diags, &subP, ntys, sub_w, depth + 1u)) {
                out_w[0] = fmt_ctor_witness(arena, diags, ty0, c, sub_w, ar);
                for (size_t k = 1u; k < P->ncols; k++) {
                    out_w[k] = sub_w[ar + k - 1u];
                }
                return true;
            }
        }
        return false;
    }

    Matrix defP;
    if (!specialize_default(arena, diags, P, &defP)) return false;
    if (!find_witness_rec(arena, diags, &defP, col_tys + 1, out_w + 1, depth + 1u)) {
        return false;
    }
    if (seen_cnt == 0u) {
        out_w[0] = "_";
        return true;
    }
    /* Pick the first missing constructor to give an actionable witness! */
    size_t miss = 0u;
    for (size_t c = 0u; c < nctors; c++) {
        if (!seen[c]) {
            miss = c;
            break;
        }
    }
    size_t ar = type_ctor_arity(ty0, miss);
    const char **wilds = (ar > 0u)
                             ? cev_arena_alloc(arena, ar * sizeof(const char *), sizeof(void *))
                             : NULL;
    if (ar > 0u && wilds == NULL) { diags->oom = true; return false; }
    for (size_t k = 0u; k < ar; k++) wilds[k] = "_";
    out_w[0] = fmt_ctor_witness(arena, diags, ty0, miss, wilds, ar);
    return true;
}

CevPatMatrix *cev_pat_matrix_create(CevArena *arena, CevDiagList *diags, const SemaType *root_ty) {
    CevPatMatrix *m = cev_arena_alloc(arena, sizeof(CevPatMatrix), sizeof(void *));
    if (m == NULL) { diags->oom = true; return NULL; }
    memset(m, 0, sizeof(*m));
    m->arena = arena;
    m->diags = diags;
    m->root_ty = root_ty;
    return m;
}

static bool build_root_matrix(CevPatMatrix *mat, Matrix *out) {
    const PmPat ***rows = (mat->row_count > 0u)
                              ? cev_arena_alloc(mat->arena, mat->row_count * sizeof(const PmPat **), sizeof(void *))
                              : NULL;
    if (mat->row_count > 0u && rows == NULL) { mat->diags->oom = true; return false; }
    for (size_t i = 0u; i < mat->row_count; i++) {
        rows[i] = &mat->rows[i];
    }
    out->rows = rows;
    out->nrows = mat->row_count;
    out->ncols = 1u;
    return true;
}

bool cev_pat_matrix_is_useful(CevPatMatrix *mat, const CevSwitchPat *pat) {
    if (mat == NULL || pat == NULL) return true;
    const PmPat *q0 = convert_ast_pat(mat->arena, mat->diags, pat, mat->root_ty);
    Matrix P;
    if (!build_root_matrix(mat, &P)) return true;
    const PmPat *q[1] = {q0};
    const SemaType *tys[1] = {mat->root_ty};
    return is_useful_rec(mat->arena, mat->diags, &P, q, tys, 0u);
}

bool cev_pat_matrix_push(CevPatMatrix *mat, const CevSwitchPat *pat) {
    if (mat == NULL || pat == NULL) return false;
    const PmPat *row = convert_ast_pat(mat->arena, mat->diags, pat, mat->root_ty);
    if (mat->diags->oom) return false;
    if (mat->row_count == mat->row_cap) {
        size_t ncap = mat->row_cap == 0u ? 16u : mat->row_cap * 2u;
        const PmPat **nr = cev_arena_alloc(mat->arena, ncap * sizeof(const PmPat *), sizeof(void *));
        if (nr == NULL) { mat->diags->oom = true; return false; }
        for (size_t i = 0u; i < mat->row_count; i++) {
            nr[i] = mat->rows[i];
        }
        mat->rows = nr;
        mat->row_cap = ncap;
    }
    mat->rows[mat->row_count++] = row;
    return true;
}

bool cev_pat_matrix_check_exhaustive(CevPatMatrix *mat, char *witness_buf, size_t witness_cap) {
    if (mat == NULL) return true;
    Matrix P;
    if (!build_root_matrix(mat, &P)) return true;
    const SemaType *tys[1] = {mat->root_ty};
    const char *w[1] = {"_"};
    if (!find_witness_rec(mat->arena, mat->diags, &P, tys, w, 0u)) {
        return true;
    }
    if (witness_buf != NULL && witness_cap > 0u) {
        snprintf(witness_buf, witness_cap, "%s", w[0] != NULL ? w[0] : "_");
    }
    return false;
}

bool cev_pat_matrix_variant_fully_covered(CevPatMatrix *mat, size_t variant_idx) {
    if (mat == NULL || mat->root_ty == NULL || mat->root_ty->kind != STY_ENUM) return false;
    PmPat q0;
    memset(&q0, 0, sizeof(q0));
    q0.kind = PM_CTOR;
    q0.ctor_id = variant_idx;
    size_t ar = type_ctor_arity(mat->root_ty, variant_idx);
    const PmPat *wild_arr[1] = {&k_pm_wild};
    q0.sub_count = ar;
    q0.subs = (ar == 1u) ? wild_arr : NULL;

    Matrix P;
    if (!build_root_matrix(mat, &P)) return false;
    const PmPat *q[1] = {&q0};
    const SemaType *tys[1] = {mat->root_ty};
    return !is_useful_rec(mat->arena, mat->diags, &P, q, tys, 0u);
}
