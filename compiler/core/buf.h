#ifndef CEV_BUF_H
#define CEV_BUF_H

#include "arena.h"

typedef struct {
    CevArena *arena;
    char *data;
    size_t len;
    size_t cap;
    bool oom;
} CevBuf;

void cev_buf_init(CevBuf *buf, CevArena *arena);
bool cev_buf_putc(CevBuf *buf, char ch);
bool cev_buf_puts(CevBuf *buf, const char *cstr);
bool cev_buf_put_str(CevBuf *buf, CevStr s);
bool cev_buf_printf(CevBuf *buf, const char *fmt, ...);
CevStr cev_buf_finish(CevBuf *buf);

#endif /* CEV_BUF_H */
