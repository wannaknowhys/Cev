#include <stdarg.h>
#include <stdint.h>

int64_t cev_test_sum_varargs(int32_t count, ...) {
    va_list ap;
    va_start(ap, count);
    int64_t acc = 0;
    for (int32_t i = 0; i < count; i++) {
        acc += (int64_t)va_arg(ap, int32_t);
    }
    va_end(ap);
    return acc;
}

double cev_test_promo_varargs(int32_t fixed, ...) {
    va_list ap;
    va_start(ap, fixed);
    int32_t b = va_arg(ap, int32_t);       /* bool -> i32 (zext) */
    int32_t s8 = va_arg(ap, int32_t);      /* i8 -> i32 (sext) */
    uint32_t u8v = va_arg(ap, uint32_t);   /* u8 -> u32 (zext) */
    int32_t s16 = va_arg(ap, int32_t);     /* i16 -> i32 (sext) */
    uint32_t u16v = va_arg(ap, uint32_t);  /* u16 -> u32 (zext) */
    double f = va_arg(ap, double);         /* f32 -> f64 (fpext) */
    int64_t big = va_arg(ap, int64_t);     /* i64 passthrough */
    const uint8_t *p = va_arg(ap, const uint8_t *); /* ptr passthrough */
    va_end(ap);
    return (double)fixed + (double)b + (double)s8 + (double)u8v +
           (double)s16 + (double)u16v + f + (double)big + (double)p[0];
}
