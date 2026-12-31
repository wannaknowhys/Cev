#include <stdint.h>

const void *cev_test_anyopaque_roundtrip(void *dst, const void *src, uint64_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (uint64_t i = 0; i < n; i++) {
        d[i] = (uint8_t)(s[i] + 1u);
    }
    return dst;
}
