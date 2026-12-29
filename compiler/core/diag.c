#include "diag.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void cev_diag_init(CevDiagList *list, CevArena *arena) {
    if (list == NULL) {
        return;
    }
    list->arena = arena;
    list->items = NULL;
    list->count = 0u;
    list->error_count = 0u;
    list->omitted_count = 0u;
    list->cap = 0u;
    list->oom = false;
}

static const char *copy_fmt(CevDiagList *list, const char *fmt, va_list args) {
    char buf[512];
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    if (n < 0) {
        snprintf(buf, sizeof(buf), "diagnostic formatting error");
    }
    size_t len = strlen(buf);
    char *copy = cev_arena_alloc(list->arena, len + 1u, 1u);
    if (copy == NULL) {
        list->oom = true;
        return NULL;
    }
    memcpy(copy, buf, len + 1u);
    return copy;
}

static const char *copy_cstr(CevDiagList *list, const char *s) {
    if (s == NULL) {
        return NULL;
    }
    size_t len = strlen(s);
    char *copy = cev_arena_alloc(list->arena, len + 1u, 1u);
    if (copy == NULL) {
        list->oom = true;
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

static void push_diag(CevDiagList *list,
                      CevDiagSeverity severity,
                      CevSpan span,
                      const char *msg,
                      bool has_note,
                      CevSpan note_span,
                      const char *note_msg) {
    if (msg == NULL) {
        return;
    }
    if (list->count == list->cap) {
        size_t new_cap = list->cap == 0u ? 16u : list->cap * 2u;
        CevDiag *next = cev_arena_alloc(
            list->arena, new_cap * sizeof(CevDiag), sizeof(void *));
        if (next == NULL) {
            list->oom = true;
            return;
        }
        if (list->count > 0u) {
            memcpy(next, list->items, list->count * sizeof(CevDiag));
        }
        list->items = next;
        list->cap = new_cap;
    }

    CevDiag *d = &list->items[list->count++];
    d->severity = severity;
    if (severity == CEV_DIAG_ERROR) {
        list->error_count++;
    }
    d->span = span;
    d->msg = msg;
    d->has_note = has_note;
    d->note_span = note_span;
    d->note_msg = note_msg;
    d->extra_notes = NULL;
    d->extra_note_count = 0u;
}

void cev_diag_errorf(CevDiagList *list, CevSpan span, const char *fmt, ...) {
    if (list == NULL || fmt == NULL) {
        return;
    }
    if (list->count >= CEV_DIAG_MAX_STORED) {
        list->error_count++;
        list->omitted_count++;
        return;
    }
    va_list args;
    va_start(args, fmt);
    const char *msg = copy_fmt(list, fmt, args);
    va_end(args);

    CevSpan empty = {0u, 0u, 0u, 0u, 0u};
    push_diag(list, CEV_DIAG_ERROR, span, msg, false, empty, NULL);
}

void cev_diag_warningf(CevDiagList *list, CevSpan span, const char *fmt, ...) {
    if (list == NULL || fmt == NULL) {
        return;
    }
    if (list->count >= CEV_DIAG_MAX_STORED) {
        list->omitted_count++;
        return;
    }
    va_list args;
    va_start(args, fmt);
    const char *msg = copy_fmt(list, fmt, args);
    va_end(args);

    CevSpan empty = {0u, 0u, 0u, 0u, 0u};
    push_diag(list, CEV_DIAG_WARNING, span, msg, false, empty, NULL);
}

void cev_diag_errorf_note(CevDiagList *list,
                          CevSpan span,
                          CevSpan note_span,
                          const char *note_msg,
                          const char *fmt,
                          ...) {
    if (list == NULL || fmt == NULL) {
        return;
    }
    if (list->count >= CEV_DIAG_MAX_STORED) {
        list->error_count++;
        list->omitted_count++;
        return;
    }
    va_list args;
    va_start(args, fmt);
    const char *msg = copy_fmt(list, fmt, args);
    va_end(args);

    const char *note_copy = copy_cstr(list, note_msg);
    push_diag(list, CEV_DIAG_ERROR, span, msg, note_copy != NULL, note_span, note_copy);
}

void cev_diag_attach_note(CevDiagList *list,
                          size_t diag_index,
                          CevSpan note_span,
                          const char *note_msg) {
    if (list == NULL || note_msg == NULL || diag_index >= list->count) {
        return;
    }
    const char *copy = copy_cstr(list, note_msg);
    if (copy == NULL) {
        return;
    }
    CevDiag *d = &list->items[diag_index];
    if (!d->has_note) {
        d->has_note = true;
        d->note_span = note_span;
        d->note_msg = copy;
        return;
    }
    size_t nc = d->extra_note_count + 1u;
    CevDiagNote *arr = cev_arena_alloc(list->arena, nc * sizeof(CevDiagNote), sizeof(void *));
    if (arr == NULL) {
        list->oom = true;
        return;
    }
    if (d->extra_note_count > 0u && d->extra_notes != NULL) {
        memcpy(arr, d->extra_notes, d->extra_note_count * sizeof(CevDiagNote));
    }
    arr[d->extra_note_count].span = note_span;
    arr[d->extra_note_count].msg = copy;
    d->extra_notes = arr;
    d->extra_note_count = nc;
}
