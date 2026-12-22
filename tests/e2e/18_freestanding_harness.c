#include <stdint.h>
#include <stdio.h>

typedef struct MmioReg {
    uint64_t addr;
    uint32_t mask;
    uint32_t val;
} MmioReg;

extern uint32_t kmain(uint32_t seed, MmioReg *out_reg);

int main(void) {
    MmioReg reg = { 0xFEE00000ULL, 0xFFFFu, 0u };
    uint32_t rc = kmain(0x12345678u, &reg);
    const uint32_t expected_ret = 1080005003u;
    const uint32_t expected_val = 1080005031u;
    if (rc != expected_ret || reg.val != expected_val) {
        fprintf(stderr, "mismatch: rc=%u (want %u), reg.val=%u (want %u)\n",
                rc, expected_ret, reg.val, expected_val);
        return 1;
    }
    if (kmain(0x12345678u, NULL) != expected_ret) {
        fprintf(stderr, "null-ptr call mismatch\n");
        return 2;
    }
    printf("bare_ok: %u %u\n", rc, reg.val);
    return 0;
}
