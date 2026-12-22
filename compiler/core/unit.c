#include "cev_core.h"

#include "arena.h"
#include "ast.h"
#include "buf.h"
#include "codegen_c.h"
#include "codegen_ll.h"
#include "diag.h"
#include "lexer.h"
#include "mir.h"
#include "parser.h"
#include "sema.h"

#include <stdlib.h>

struct CevUnit {
    CevAllocator allocator;
    CevArena arena;
    const char *filename;
    const char *src;
    size_t src_len;
    CevDiagList diags;
    CevTokenList tokens;
    CevProgram prog;
    bool lexed;
    bool parsed;
    bool checked;
    CevOptMode opt_mode;
    CevRuntimeMode runtime_mode;
};

CevUnit *cev_unit_create(const char *filename,
                         const char *src,
                         size_t src_len,
                         const CevAllocator *alloc) {
    if (src == NULL && src_len > 0u) {
        return NULL;
    }

    void *(*alloc_fn)(void *, size_t) = (alloc != NULL && alloc->alloc != NULL)
        ? alloc->alloc
        : NULL;
    void (*free_fn)(void *, void *) = (alloc != NULL && alloc->free != NULL)
        ? alloc->free
        : NULL;
    void *ctx = alloc != NULL ? alloc->ctx : NULL;

    CevUnit *unit = (alloc_fn != NULL)
        ? alloc_fn(ctx, sizeof(CevUnit))
        : malloc(sizeof(CevUnit));
    if (unit == NULL) {
        return NULL;
    }

    unit->allocator.ctx = ctx;
    unit->allocator.alloc = alloc_fn;
    unit->allocator.free = free_fn;
    unit->filename = filename != NULL ? filename : "<input>";
    unit->src = src != NULL ? src : "";
    unit->src_len = src_len;
    unit->lexed = false;
    unit->parsed = false;
    unit->checked = false;
    unit->opt_mode = CEV_OPT_DEBUG;
    unit->runtime_mode = CEV_RT_HOSTED;

    if (!cev_arena_init(&unit->arena, 0u, alloc)) {
        if (free_fn != NULL) free_fn(ctx, unit);
        else free(unit);
        return NULL;
    }
    cev_diag_init(&unit->diags, &unit->arena);
    unit->tokens.items = NULL;
    unit->tokens.count = 0u;
    unit->tokens.cap = 0u;
    unit->prog.structs = NULL;
    unit->prog.struct_count = 0u;
    unit->prog.enums = NULL;
    unit->prog.enum_count = 0u;
    unit->prog.typedefs = NULL;
    unit->prog.typedef_count = 0u;
    unit->prog.fns = NULL;
    unit->prog.fn_count = 0u;
    return unit;
}

void cev_unit_destroy(CevUnit *unit) {
    if (unit == NULL) {
        return;
    }
    CevAllocator alloc = unit->allocator;
    cev_arena_destroy(&unit->arena);
    if (alloc.free != NULL) {
        alloc.free(alloc.ctx, unit);
    } else {
        free(unit);
    }
}

void cev_unit_set_opt_mode(CevUnit *unit, CevOptMode mode) {
    if (unit == NULL) {
        return;
    }
    unit->opt_mode = mode;
}

CevOptMode cev_unit_get_opt_mode(const CevUnit *unit) {
    if (unit == NULL) {
        return CEV_OPT_DEBUG;
    }
    return unit->opt_mode;
}

void cev_unit_set_runtime_mode(CevUnit *unit, CevRuntimeMode mode) {
    if (unit == NULL) {
        return;
    }
    unit->runtime_mode = mode;
}

CevRuntimeMode cev_unit_get_runtime_mode(const CevUnit *unit) {
    if (unit == NULL) {
        return CEV_RT_HOSTED;
    }
    return unit->runtime_mode;
}

bool cev_unit_lex(CevUnit *unit) {
    if (unit == NULL) {
        return false;
    }
    if (unit->lexed) {
        return unit->diags.count == 0u && !unit->diags.oom;
    }
    unit->lexed = true;
    bool ok = cev_lex(unit->src, unit->src_len, &unit->arena, &unit->diags, &unit->tokens);
    return ok && unit->diags.count == 0u && !unit->diags.oom;
}

bool cev_unit_parse(CevUnit *unit) {
    if (unit == NULL) {
        return false;
    }
    if (!unit->lexed && !cev_unit_lex(unit)) {
        return false;
    }
    if (unit->parsed) {
        return unit->diags.count == 0u && !unit->diags.oom;
    }
    unit->parsed = true;
    return cev_parse(&unit->tokens, &unit->arena, &unit->diags, &unit->prog);
}

bool cev_unit_check(CevUnit *unit) {
    if (unit == NULL) {
        return false;
    }
    if (!unit->parsed && !cev_unit_parse(unit)) {
        return false;
    }
    if (unit->checked) {
        return unit->diags.count == 0u && !unit->diags.oom;
    }
    unit->checked = true;
    return cev_sema_check(&unit->prog, &unit->arena, &unit->diags, unit->runtime_mode);
}

bool cev_unit_dump_tokens(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!unit->lexed && !cev_unit_lex(unit)) {
        return false;
    }
    CevBuf buf;
    cev_buf_init(&buf, &unit->arena);
    for (size_t i = 0u; i < unit->tokens.count; i++) {
        const CevToken *t = &unit->tokens.items[i];
        cev_buf_printf(&buf, "%4u:%-3u %-8s ",
                       t->span.line, t->span.col, cev_token_kind_name(t->kind));
        cev_buf_put_str(&buf, t->text);
        cev_buf_putc(&buf, '\n');
    }
    if (buf.oom) {
        unit->diags.oom = true;
        return false;
    }
    *out = cev_buf_finish(&buf);
    return true;
}

bool cev_unit_dump_ast(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!unit->parsed && !cev_unit_parse(unit)) {
        return false;
    }
    CevBuf buf;
    cev_buf_init(&buf, &unit->arena);
    cev_ast_dump_buf(&unit->prog, &buf);
    if (buf.oom) {
        unit->diags.oom = true;
        return false;
    }
    *out = cev_buf_finish(&buf);
    return true;
}

bool cev_unit_dump_mir(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!unit->checked && !cev_unit_check(unit)) {
        return false;
    }
    MirProgram mir;
    if (!cev_mir_lower_program(&unit->prog, &unit->arena, &unit->diags, &mir)) {
        return false;
    }
    CevBuf buf;
    cev_buf_init(&buf, &unit->arena);
    cev_mir_dump_buf(&mir, &buf);
    if (buf.oom) {
        unit->diags.oom = true;
        return false;
    }
    *out = cev_buf_finish(&buf);
    return true;
}

bool cev_unit_emit_c(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!unit->checked && !cev_unit_check(unit)) {
        return false;
    }
    CevBuf buf;
    cev_buf_init(&buf, &unit->arena);
    if (!cev_codegen_c(&unit->prog, &unit->arena, &unit->diags, &buf)) {
        return false;
    }
    *out = cev_buf_finish(&buf);
    return true;
}

bool cev_unit_emit_ll(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!unit->checked && !cev_unit_check(unit)) {
        return false;
    }
    CevBuf buf;
    cev_buf_init(&buf, &unit->arena);
    if (!cev_codegen_ll(&unit->prog, &unit->arena, &unit->diags, unit->opt_mode,
                        unit->runtime_mode, &buf)) {
        return false;
    }
    *out = cev_buf_finish(&buf);
    return true;
}

size_t cev_unit_diag_count(const CevUnit *unit) {
    if (unit == NULL) {
        return 0u;
    }
    return unit->diags.count;
}

const CevDiag *cev_unit_diag_get(const CevUnit *unit, size_t index) {
    if (unit == NULL || index >= unit->diags.count) {
        return NULL;
    }
    return &unit->diags.items[index];
}

bool cev_unit_oom(const CevUnit *unit) {
    if (unit == NULL) {
        return true;
    }
    return unit->diags.oom;
}
