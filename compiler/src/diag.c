#include "diag.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

void cev_diag_init(CevDiagList *list, CevArena *arena, const char *filename) {
    if (list == NULL) {
        return;
    }
    list->arena = arena;
    list->filename = filename != NULL ? filename : "<input>";
    list->items = NULL;
    list->count = 0u;
    list->cap = 0u;
    list->oom = false;
}

void cev_diag_errorf(CevDiagList *list, CevSpan span, const char *fmt, ...) {
    if (list == NULL || fmt == NULL) {
        return;
    }

    char buf[512];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (n < 0) {
        snprintf(buf, sizeof(buf), "diagnostic formatting error");
    }

    size_t msg_len = strlen(buf);
    char *msg_copy = cev_arena_alloc(list->arena, msg_len + 1u, 1u);
    if (msg_copy == NULL) {
        list->oom = true;
        return;
    }
    memcpy(msg_copy, buf, msg_len + 1u);

    if (list->count == list->cap) {
        size_t new_cap = list->cap == 0u ? 16u : list->cap * 2u;
        CevDiag *new_items = cev_arena_alloc(
            list->arena, new_cap * sizeof(CevDiag), sizeof(void *));
        if (new_items == NULL) {
            list->oom = true;
            return;
        }
        if (list->count > 0u) {
            memcpy(new_items, list->items, list->count * sizeof(CevDiag));
        }
        list->items = new_items;
        list->cap = new_cap;
    }

    list->items[list->count].span = span;
    list->items[list->count].msg = msg_copy;
    list->count++;
}

void cev_diag_print_all(const CevDiagList *list, FILE *out) {
    if (list == NULL || out == NULL) {
        return;
    }
    for (size_t i = 0u; i < list->count; i++) {
        const CevDiag *d = &list->items[i];
        fprintf(out, "%s:%u:%u: error: %s\n",
                list->filename, d->span.line, d->span.col, d->msg);
    }
    if (list->oom) {
        fprintf(out, "%s:0:0: error: out of memory\n", list->filename);
    }
}
