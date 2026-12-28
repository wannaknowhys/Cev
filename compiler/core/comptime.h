#ifndef CEV_COMPTIME_H
#define CEV_COMPTIME_H

#include "arena.h"
#include "ast.h"
#include "diag.h"
#include "sema.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CT_RELOC_BLOB = 0,
    CT_RELOC_TYPE_NODE,
    CT_RELOC_GLOBAL,
    CT_RELOC_CSTR
} CevComptimeRelocKind;

typedef struct {
    uint64_t offset;
    CevComptimeRelocKind kind;
    uint32_t blob_idx;
    uint64_t addend;
    const SemaType *type_target;
    const CevGlobalDecl *global_target;
    const uint8_t *str_bytes;
    size_t str_len;
} CevComptimeReloc;

typedef struct {
    const uint8_t *bytes;
    uint64_t size;
    uint64_t align;
    CevComptimeReloc *relocs;
    size_t reloc_count;
} CevComptimeBlob;

struct CevComptimeVal {
    const SemaType *type;
    CevComptimeBlob root;
    CevComptimeBlob *blobs;
    size_t blob_count;
};

/*
 * Canonical type identity comparison for TypeNode deduplication
 * (structural equality ignoring outer binding constness; inner constness
 * inside Pointer/Slice/Array IS distinguished).
 */
bool cev_type_canonical_eq(const SemaType *a, const SemaType *b);

/*
 * Build a layout-exact TypeNode blob (and any referenced sub-blobs such as
 * field/variant/param/tuple-elem slices) for `target_ty` using `prog->reflect`.
 * Sub-pointers to other TypeNodes are recorded as CT_RELOC_TYPE_NODE relocations
 * so recursive types (e.g. linked lists) terminate in O(1) without infinite descent.
 */
bool cev_reflect_build_type_node_val(const CevProgram *prog,
                                     const SemaType *target_ty,
                                     CevArena *arena,
                                     CevDiagList *diags,
                                     CevComptimeVal *out_val);

/*
 * Pass 3c: Evaluate all @comptime(expr) nodes across global initializers and
 * function bodies using the layout-exact CFG-MIR sync interpreter.
 * Populates `expr->comptime_val` on each evaluated @comptime expression.
 */
bool cev_comptime_eval_program(CevProgram *prog,
                               CevArena *arena,
                               CevDiagList *diags);

#endif /* CEV_COMPTIME_H */
