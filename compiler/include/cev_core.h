#ifndef CEV_CORE_H
#define CEV_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *ptr;
    size_t len;
} CevStr;

typedef struct {
    void *ctx;
    void *(*alloc)(void *ctx, size_t size);
    void (*free)(void *ctx, void *ptr);
} CevAllocator;

typedef struct {
    uint32_t offset;
    uint32_t len;
    uint32_t line;
    uint32_t col;
} CevSpan;

typedef enum {
    CEV_DIAG_ERROR = 0,
    CEV_DIAG_WARNING
} CevDiagSeverity;

typedef struct {
    CevDiagSeverity severity;
    CevSpan span;
    const char *msg;
    bool has_note;
    CevSpan note_span;
    const char *note_msg;
} CevDiag;

typedef enum {
    CEV_OPT_DEBUG = 0,
    CEV_OPT_RELEASE_SAFE = 1,
    CEV_OPT_RELEASE_FAST = 2,
    CEV_OPT_RELEASE_SMALL = 3
} CevOptMode;

typedef enum {
    CEV_RT_HOSTED = 0,
    CEV_RT_NONE = 1
} CevRuntimeMode;

typedef struct CevUnit CevUnit;

/*
 * Create a compilation unit borrowing caller-owned `src` and `filename`.
 * Caller must keep `src` and `filename` alive until `cev_unit_destroy`.
 * Passing NULL for `alloc` falls back to standard malloc/free.
 */
CevUnit *cev_unit_create(const char *filename,
                         const char *src,
                         size_t src_len,
                         const CevAllocator *alloc);

void cev_unit_destroy(CevUnit *unit);

void cev_unit_set_opt_mode(CevUnit *unit, CevOptMode mode);
CevOptMode cev_unit_get_opt_mode(const CevUnit *unit);

void cev_unit_set_runtime_mode(CevUnit *unit, CevRuntimeMode mode);
CevRuntimeMode cev_unit_get_runtime_mode(const CevUnit *unit);

bool cev_unit_lex(CevUnit *unit);
bool cev_unit_parse(CevUnit *unit);
bool cev_unit_check(CevUnit *unit);

/*
 * Serialize tokens, AST, or generated C11 into unit-arena-owned strings.
 * Returned CevStr remains valid until `cev_unit_destroy`.
 */
bool cev_unit_dump_tokens(CevUnit *unit, CevStr *out);
bool cev_unit_dump_ast(CevUnit *unit, CevStr *out);
bool cev_unit_dump_mir(CevUnit *unit, CevStr *out);
bool cev_unit_emit_c(CevUnit *unit, CevStr *out);
bool cev_unit_emit_ll(CevUnit *unit, CevStr *out);

size_t cev_unit_diag_count(const CevUnit *unit);
const CevDiag *cev_unit_diag_get(const CevUnit *unit, size_t index);
bool cev_unit_oom(const CevUnit *unit);

#ifdef __cplusplus
}
#endif

#endif /* CEV_CORE_H */
