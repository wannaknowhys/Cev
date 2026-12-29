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
    uint32_t file_id;
} CevSpan;

typedef enum {
    CEV_DIAG_ERROR = 0,
    CEV_DIAG_WARNING
} CevDiagSeverity;

typedef struct {
    CevSpan span;
    const char *msg;
} CevDiagNote;

typedef struct {
    CevDiagSeverity severity;
    CevSpan span;
    const char *msg;
    bool has_note;
    CevSpan note_span;
    const char *note_msg;
    const CevDiagNote *extra_notes;
    size_t extra_note_count;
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

/* Bitmask for LLVM IR function sanitizer attributes emitted by codegen. */
enum {
    CEV_SANITIZE_NONE = 0u,
    CEV_SANITIZE_ADDRESS = 1u << 0,
    CEV_SANITIZE_THREAD = 1u << 1,
    CEV_SANITIZE_MEMORY = 1u << 2
};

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

void cev_unit_set_whole_program(CevUnit *unit, bool whole_program);
bool cev_unit_get_whole_program(const CevUnit *unit);

void cev_unit_set_sanitize_flags(CevUnit *unit, uint32_t sanitize_flags);
uint32_t cev_unit_get_sanitize_flags(const CevUnit *unit);

typedef struct {
    const char *filename;
    const char *src;
    size_t src_len;
} CevPkgSourceFile;

typedef struct {
    const char *pkg_name;
    const char *canonical_dir;
    const CevPkgSourceFile *files;
    size_t file_count;
} CevLoadedPkg;

typedef bool (*CevPkgLoadFn)(void *ctx,
                             const char *from_dir,
                             CevStr spec,
                             CevLoadedPkg *out_pkg,
                             char *err_buf,
                             size_t err_cap);

void cev_unit_set_pkg_loader(CevUnit *unit,
                             const char *root_dir,
                             const char *root_pkg_name,
                             CevPkgLoadFn loader_fn,
                             void *loader_ctx);

bool cev_unit_add_root_source(CevUnit *unit,
                              const char *filename,
                              const char *src,
                              size_t src_len);

bool cev_unit_lex(CevUnit *unit);
bool cev_unit_parse(CevUnit *unit);
bool cev_unit_check(CevUnit *unit);

/*
 * Serialize tokens, AST, MIR, or generated LLVM IR into unit-arena-owned strings.
 * Returned CevStr remains valid until `cev_unit_destroy`.
 */
bool cev_unit_dump_tokens(CevUnit *unit, CevStr *out);
bool cev_unit_dump_ast(CevUnit *unit, CevStr *out);
bool cev_unit_dump_mir(CevUnit *unit, CevStr *out);
bool cev_unit_emit_ll(CevUnit *unit, CevStr *out);
bool cev_unit_has_entry_main(const CevUnit *unit);

size_t cev_unit_diag_count(const CevUnit *unit);
size_t cev_unit_diag_omitted(const CevUnit *unit);
const CevDiag *cev_unit_diag_get(const CevUnit *unit, size_t index);
bool cev_unit_oom(const CevUnit *unit);

/* Retrieve filename and source buffer for a diagnostic span's file_id (0 = primary file). */
bool cev_unit_get_source(const CevUnit *unit,
                         uint32_t file_id,
                         const char **out_filename,
                         const char **out_src,
                         size_t *out_len);

#ifdef __cplusplus
}
#endif

#endif /* CEV_CORE_H */
