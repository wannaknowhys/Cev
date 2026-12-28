/*
 * Minimal zero-CRT entry point and compiler-rt primitives for pure Cev
 * executables on Windows (x86-64, -nostdlib -lkernel32).
 *
 * Linked ONLY when --link-libc is not passed. Provides:
 *   - cev_win_entry(): PE console entry calling main() and ExitProcess()
 *   - _fltused: MSVC ABI floating-point marker
 *   - __chkstk: Win64 stack-probe helper (preserves rax, rcx, and all GPRs)
 *   - memcpy, memset, memmove, memcmp, strlen: freestanding memory primitives
 */
#if defined(_WIN32)

#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stddef.h>
#include <stdint.h>

int _fltused = 1;

extern int main(int argc, char **argv);

void cev_win_entry(void) {
    int rc = main(0, NULL);
    ExitProcess((UINT)rc);
}

#if defined(__x86_64__) || defined(_M_X64)
__attribute__((naked)) void __chkstk(void) {
    __asm__ __volatile__(
        "pushq %%rcx\n\t"
        "pushq %%rax\n\t"
        "cmpq $4096, %%rax\n\t"
        "leaq 24(%%rsp), %%rcx\n\t"
        "jb 2f\n\t"
        "1:\n\t"
        "subq $4096, %%rcx\n\t"
        "testb $0, (%%rcx)\n\t"
        "subq $4096, %%rax\n\t"
        "cmpq $4096, %%rax\n\t"
        "ja 1b\n\t"
        "2:\n\t"
        "subq %%rax, %%rcx\n\t"
        "testb $0, (%%rcx)\n\t"
        "popq %%rax\n\t"
        "popq %%rcx\n\t"
        "retq\n\t"
        ::: "memory"
    );
}
#endif

void *memcpy(void *restrict dst, const void *restrict src, size_t n) {
    unsigned char *restrict d = (unsigned char *restrict)dst;
    const unsigned char *restrict s = (const unsigned char *restrict)src;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = s[i];
    }
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d == s || n == 0u) {
        return dst;
    }
    if (d < s) {
        for (size_t i = 0u; i < n; ++i) {
            d[i] = s[i];
        }
    } else {
        for (size_t i = n; i > 0u; --i) {
            d[i - 1u] = s[i - 1u];
        }
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    unsigned char v = (unsigned char)c;
    for (size_t i = 0u; i < n; ++i) {
        d[i] = v;
    }
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (size_t i = 0u; i < n; ++i) {
        if (pa[i] != pb[i]) {
            return (int)pa[i] - (int)pb[i];
        }
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

size_t wcslen(const wchar_t *s) {
    size_t n = 0u;
    while (s[n] != L'\0') {
        n++;
    }
    return n;
}

#endif /* _WIN32 */
