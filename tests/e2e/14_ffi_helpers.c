#if defined(_WIN32)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <time.h>
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static _Thread_local uint64_t g_tls_acc = 0u;

void cev_test_tls_reset(void) {
    g_tls_acc = 0u;
}

uint64_t cev_test_tls_add(uint64_t x) {
    g_tls_acc += x;
    return g_tls_acc;
}

uint64_t cev_test_thread_id(void) {
#if defined(_WIN32)
    return (uint64_t)GetCurrentThreadId();
#else
    return (uint64_t)(uintptr_t)pthread_self();
#endif
}

int32_t cev_test_blocking_add(int32_t a, int32_t b) {
#if defined(_WIN32)
    Sleep(1);
#else
    struct timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 1000000L;
    nanosleep(&ts, NULL);
#endif
    return a + b;
}

void cev_test_qsort_i32(int32_t *base,
                        size_t n,
                        int (*cmp)(const void *, const void *)) {
    qsort(base, n, sizeof(int32_t), cmp);
}
