#include "buf.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void cev_buf_init(CevBuf *buf, CevArena *arena) {
    if (buf == NULL) {
        return;
    }
    buf->arena = arena;
    buf->data = NULL;
    buf->len = 0u;
    buf->cap = 0u;
    buf->oom = false;
}

static bool ensure_cap(CevBuf *buf, size_t extra) {
    if (buf == NULL || buf->oom) {
        return false;
    }
    size_t needed = buf->len + extra + 1u;
    if (needed <= buf->cap) {
        return true;
    }
    size_t new_cap = buf->cap == 0u ? 256u : buf->cap * 2u;
    while (new_cap < needed) {
        if (new_cap > (size_t)-1 / 2u) {
            new_cap = needed;
            break;
        }
        new_cap *= 2u;
    }
    char *next = cev_arena_alloc(buf->arena, new_cap, 1u);
    if (next == NULL) {
        buf->oom = true;
        return false;
    }
    if (buf->len > 0u) {
        memcpy(next, buf->data, buf->len);
    }
    buf->data = next;
    buf->cap = new_cap;
    return true;
}

bool cev_buf_putc(CevBuf *buf, char ch) {
    if (!ensure_cap(buf, 1u)) {
        return false;
    }
    buf->data[buf->len++] = ch;
    buf->data[buf->len] = '\0';
    return true;
}

bool cev_buf_puts(CevBuf *buf, const char *cstr) {
    if (cstr == NULL) {
        return true;
    }
    size_t n = strlen(cstr);
    if (!ensure_cap(buf, n)) {
        return false;
    }
    if (n > 0u) {
        memcpy(buf->data + buf->len, cstr, n);
        buf->len += n;
    }
    buf->data[buf->len] = '\0';
    return true;
}

bool cev_buf_put_str(CevBuf *buf, CevStr s) {
    if (s.len == 0u || s.ptr == NULL) {
        return true;
    }
    if (!ensure_cap(buf, s.len)) {
        return false;
    }
    memcpy(buf->data + buf->len, s.ptr, s.len);
    buf->len += s.len;
    buf->data[buf->len] = '\0';
    return true;
}

bool cev_buf_printf(CevBuf *buf, const char *fmt, ...) {
    if (buf == NULL || buf->oom || fmt == NULL) {
        return false;
    }
    char stack_tmp[512];
    va_list args;
    va_start(args, fmt);
    int needed = vsnprintf(stack_tmp, sizeof(stack_tmp), fmt, args);
    va_end(args);

    if (needed < 0) {
        return false;
    }
    size_t n = (size_t)needed;
    if (!ensure_cap(buf, n)) {
        return false;
    }
    if (n < sizeof(stack_tmp)) {
        memcpy(buf->data + buf->len, stack_tmp, n);
        buf->len += n;
        buf->data[buf->len] = '\0';
        return true;
    }
    va_start(args, fmt);
    vsnprintf(buf->data + buf->len, n + 1u, fmt, args);
    va_end(args);
    buf->len += n;
    return true;
}

CevStr cev_buf_finish(CevBuf *buf) {
    if (buf == NULL || buf->data == NULL) {
        return cev_str_from("", 0u);
    }
    return cev_str_from(buf->data, buf->len);
}
