#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "num_lit.h"

#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__)
#include <xlocale.h>
#endif

bool cev_parse_u64_literal(CevStr text, uint64_t *out_val) {
    if (text.ptr == NULL || text.len == 0u || out_val == NULL) {
        return false;
    }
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
    bool has_digit = false;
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
        has_digit = true;
    }
    if (!has_digit) {
        return false;
    }
    *out_val = val;
    return true;
}

static bool parse_double_c_locale(const char *buf,
                                  size_t len,
                                  double *out_val,
                                  int *out_errno,
                                  bool *out_oom) {
    *out_oom = false;
    *out_errno = 0;
    char *end = NULL;

#if defined(_WIN32)
    _locale_t c_loc = _create_locale(LC_NUMERIC, "C");
    if (c_loc == NULL) {
        *out_oom = true;
        return false;
    }
    errno = 0;
    double dv = _strtod_l(buf, &end, c_loc);
    int saved_err = errno;
    _free_locale(c_loc);
#else
    locale_t c_loc = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (c_loc == (locale_t)0) {
        *out_oom = true;
        return false;
    }
    errno = 0;
    double dv = strtod_l(buf, &end, c_loc);
    int saved_err = errno;
    freelocale(c_loc);
#endif

    if (end != buf + len) {
        return false;
    }
    *out_val = dv;
    *out_errno = saved_err;
    return true;
}

CevFloatParseStatus cev_parse_float_literal(CevStr text,
                                            bool is_neg,
                                            uint8_t bits,
                                            const CevAllocator *alloc,
                                            double *out_val) {
    if (text.ptr == NULL || text.len == 0u || out_val == NULL ||
        (bits != 32u && bits != 64u)) {
        return CEV_FLOAT_INVALID;
    }

    size_t clean_len = 0u;
    bool has_nonzero_sig = false;
    bool in_exponent = false;
    for (size_t i = 0u; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '_') continue;
        if (c == 'e' || c == 'E') {
            in_exponent = true;
        } else if (!in_exponent && c >= '1' && c <= '9') {
            has_nonzero_sig = true;
        }
        clean_len++;
    }
    if (clean_len == 0u) {
        return CEV_FLOAT_INVALID;
    }

    size_t total_len = (is_neg ? 1u : 0u) + clean_len;
    if (total_len < clean_len || total_len == (size_t)-1) {
        return CEV_FLOAT_OOM;
    }

    char stack_buf[128];
    char *buf = stack_buf;
    bool heap_allocated = false;
    if (total_len + 1u > sizeof(stack_buf)) {
        if (alloc != NULL && alloc->alloc != NULL) {
            buf = (char *)alloc->alloc(alloc->ctx, total_len + 1u);
        } else {
            buf = (char *)malloc(total_len + 1u);
        }
        if (buf == NULL) {
            return CEV_FLOAT_OOM;
        }
        heap_allocated = true;
    }

    size_t pos = 0u;
    if (is_neg) {
        buf[pos++] = '-';
    }
    for (size_t i = 0u; i < text.len; i++) {
        if (text.ptr[i] != '_') {
            buf[pos++] = text.ptr[i];
        }
    }
    buf[pos] = '\0';

    double dv = 0.0;
    int parse_err = 0;
    bool loc_oom = false;
    bool consumed = parse_double_c_locale(buf, pos, &dv, &parse_err, &loc_oom);

    if (heap_allocated) {
        if (alloc != NULL && alloc->free != NULL) {
            alloc->free(alloc->ctx, buf);
        } else {
            free(buf);
        }
    }

    if (loc_oom) {
        return CEV_FLOAT_OOM;
    }
    if (!consumed || isnan(dv)) {
        return CEV_FLOAT_INVALID;
    }
    if (isinf(dv) || (parse_err == ERANGE && fabs(dv) >= HUGE_VAL)) {
        return CEV_FLOAT_OVERFLOW;
    }

    if (bits == 32u) {
        float fv = (float)dv;
        if (isinf(fv) || isnan(fv)) {
            return CEV_FLOAT_OVERFLOW;
        }
        double rounded = (double)fv;
        *out_val = rounded;
        if (has_nonzero_sig && fv == 0.0f) {
            return CEV_FLOAT_UNDERFLOW;
        }
        return CEV_FLOAT_OK;
    }

    *out_val = dv;
    if (has_nonzero_sig && dv == 0.0) {
        return CEV_FLOAT_UNDERFLOW;
    }
    return CEV_FLOAT_OK;
}
