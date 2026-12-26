#ifndef CEV_NUM_LIT_H
#define CEV_NUM_LIT_H

#include "cev_core.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    CEV_FLOAT_OK = 0,
    CEV_FLOAT_UNDERFLOW, /* Non-zero literal rounded to +/-0.0 in target precision. */
    CEV_FLOAT_OVERFLOW,  /* Magnitude overflows target precision to +/-inf. */
    CEV_FLOAT_INVALID,   /* Malformed or partially consumed literal. */
    CEV_FLOAT_OOM        /* Allocator or C-locale initialization failed. */
} CevFloatParseStatus;

/* Parse an integer literal (decimal, 0x, 0b, 0o with '_' separators) into uint64_t.
 * Returns false on invalid digit or overflow past UINT64_MAX. */
bool cev_parse_u64_literal(CevStr text, uint64_t *out_val);

/* Parse a floating-point literal (with optional '_' separators) in the C locale
 * without any fixed-length truncation. Validates full consumption and target range
 * for IEEE-754 f32 (bits == 32) or f64 (bits == 64). */
CevFloatParseStatus cev_parse_float_literal(CevStr text,
                                            bool is_neg,
                                            uint8_t bits,
                                            const CevAllocator *alloc,
                                            double *out_val);

#endif /* CEV_NUM_LIT_H */
