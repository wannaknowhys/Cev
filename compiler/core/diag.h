#ifndef CEV_DIAG_H
#define CEV_DIAG_H

#include "arena.h"

#define CEV_DIAG_MAX_STORED 64u

typedef struct {
    CevArena *arena;
    CevDiag *items;
    size_t count;
    size_t error_count;
    size_t omitted_count;
    size_t cap;
    bool oom;
} CevDiagList;

void cev_diag_init(CevDiagList *list, CevArena *arena);
void cev_diag_errorf(CevDiagList *list, CevSpan span, const char *fmt, ...);
void cev_diag_warningf(CevDiagList *list, CevSpan span, const char *fmt, ...);
void cev_diag_errorf_note(CevDiagList *list,
                          CevSpan span,
                          CevSpan note_span,
                          const char *note_msg,
                          const char *fmt,
                          ...);
void cev_diag_attach_note(CevDiagList *list,
                          size_t diag_index,
                          CevSpan note_span,
                          const char *note_msg);

#endif /* CEV_DIAG_H */
