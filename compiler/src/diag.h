#ifndef CEV_DIAG_H
#define CEV_DIAG_H

#include "arena.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint32_t offset;
    uint32_t len;
    uint32_t line;
    uint32_t col;
} CevSpan;

typedef struct {
    CevSpan span;
    const char *msg;
} CevDiag;

typedef struct {
    CevArena *arena;
    const char *filename;
    CevDiag *items;
    size_t count;
    size_t cap;
    bool oom;
} CevDiagList;

void cev_diag_init(CevDiagList *list, CevArena *arena, const char *filename);
void cev_diag_errorf(CevDiagList *list, CevSpan span, const char *fmt, ...);
void cev_diag_print_all(const CevDiagList *list, FILE *out);

#endif /* CEV_DIAG_H */
