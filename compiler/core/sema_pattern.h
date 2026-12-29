#ifndef CEV_SEMA_PATTERN_H
#define CEV_SEMA_PATTERN_H

#include "arena.h"
#include "ast.h"
#include "diag.h"
#include "sema.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Maranget pattern-matrix usefulness and exhaustiveness analysis.
 * Supports nested enum/Result/optional/tuple/bool/integer-range patterns,
 * pattern-level redundancy checks, full-domain integer interval exhaustiveness,
 * and concrete counterexample witness formatting.
 */

/* Order-preserving uint64_t key encoding for signed/unsigned integer domains. */
uint64_t cev_pat_int_key_signed(int64_t v);
uint64_t cev_pat_int_key_unsigned(uint64_t v);
void cev_pat_int_domain_keys(const SemaType *int_ty, uint64_t *out_lo, uint64_t *out_hi);

typedef struct CevPatMatrix CevPatMatrix;

CevPatMatrix *cev_pat_matrix_create(CevArena *arena, CevDiagList *diags, const SemaType *root_ty);

/* Return true iff `pat` matches at least one value not yet covered by previous rows. */
bool cev_pat_matrix_is_useful(CevPatMatrix *mat, const CevSwitchPat *pat);

/* Append a type-checked pattern row to the matrix. */
bool cev_pat_matrix_push(CevPatMatrix *mat, const CevSwitchPat *pat);

/*
 * Check whether the matrix covers all values of root_ty.
 * Returns true if exhaustive; returns false and writes a concrete witness into
 * `witness_buf` (NUL-terminated) if at least one uncovered value exists.
 */
bool cev_pat_matrix_check_exhaustive(CevPatMatrix *mat, char *witness_buf, size_t witness_cap);

/* Return true iff a specific top-level enum variant (e.g. Result .Ok at idx 0) is fully covered. */
bool cev_pat_matrix_variant_fully_covered(CevPatMatrix *mat, size_t variant_idx);

#endif /* CEV_SEMA_PATTERN_H */
