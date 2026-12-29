#include "cev_core.h"

#include "arena.h"
#include "ast.h"
#include "buf.h"
#include "codegen_ll.h"
#include "diag.h"
#include "lexer.h"
#include "mir.h"
#include "parser.h"
#include "sema.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *filename;
    const char *src;
    size_t src_len;
} ExtraRootSrc;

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
    bool lexed_ok;
    bool parsed;
    bool parsed_ok;
    bool checked;
    bool checked_ok;
    CevOptMode opt_mode;
    CevRuntimeMode runtime_mode;
    bool whole_program;
    uint32_t sanitize_flags;

    /* Package loader state */
    const char *root_dir;
    const char *root_pkg_name;
    CevPkgLoadFn pkg_loader;
    void *pkg_loader_ctx;
    ExtraRootSrc *extra_root_srcs;
    size_t extra_root_count;
    size_t extra_root_cap;
    /* All parsed source buffers indexed by CevSpan.file_id (0 = primary file). */
    ExtraRootSrc *all_sources;
    size_t all_source_count;
    size_t all_source_cap;
};

static char *arena_dup_cstr(CevArena *arena, CevDiagList *diags, const char *s) {
    if (s == NULL) s = "";
    size_t len = strlen(s);
    char *copy = cev_arena_alloc(arena, len + 1u, 1u);
    if (copy == NULL) {
        diags->oom = true;
        return NULL;
    }
    memcpy(copy, s, len + 1u);
    return copy;
}

static char *arena_dup_bytes(CevArena *arena, CevDiagList *diags, const char *s, size_t len) {
    char *copy = cev_arena_alloc(arena, len + 1u, 1u);
    if (copy == NULL) {
        diags->oom = true;
        return NULL;
    }
    if (len > 0u && s != NULL) {
        memcpy(copy, s, len);
    }
    copy[len] = '\0';
    return copy;
}

static CevStr make_mangle_prefix(CevArena *arena, CevDiagList *diags, uint32_t pkg_id, const char *pkg_name) {
    if (pkg_id == 0u) {
        return cev_str_from("", 0u);
    }
    CevBuf b;
    cev_buf_init(&b, arena);
    cev_buf_printf(&b, "p%u_", pkg_id);
    if (pkg_name != NULL && pkg_name[0] != '\0') {
        for (const char *p = pkg_name; *p != '\0'; p++) {
            unsigned char c = (unsigned char)*p;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                (c >= '0' && c <= '9') || c == '_') {
                cev_buf_putc(&b, (char)c);
            } else {
                cev_buf_putc(&b, '_');
            }
        }
    } else {
        cev_buf_puts(&b, "pkg");
    }
    cev_buf_puts(&b, "__");
    if (b.oom) {
        diags->oom = true;
        return cev_str_from("", 0u);
    }
    return cev_buf_finish(&b);
}

static CevStr make_link_name(CevArena *arena, CevDiagList *diags, CevStr prefix, CevStr name) {
    if (prefix.len == 0u) {
        return name;
    }
    size_t total = prefix.len + name.len;
    char *buf = cev_arena_alloc(arena, total + 1u, 1u);
    if (buf == NULL) {
        diags->oom = true;
        return name;
    }
    memcpy(buf, prefix.ptr, prefix.len);
    memcpy(buf + prefix.len, name.ptr, name.len);
    buf[total] = '\0';
    return cev_str_from(buf, total);
}

typedef struct {
    uint32_t pkg_id;
    const char *canonical_dir;
    CevStr name;
    CevStr mangle_prefix;
    bool visiting;
    bool done;
} PkgBuildEntry;

typedef struct {
    CevUnit *unit;

    PkgBuildEntry *pkgs;
    size_t pkg_count;
    size_t pkg_cap;

    CevFileInfo *files;
    size_t file_count;
    size_t file_cap;

    CevStructDecl **structs;
    size_t struct_count;
    size_t struct_cap;

    CevEnumDecl **enums;
    size_t enum_count;
    size_t enum_cap;

    CevTypedefDecl **typedefs;
    size_t typedef_count;
    size_t typedef_cap;

    CevGlobalDecl **globals;
    size_t global_count;
    size_t global_cap;

    CevFnDecl **fns;
    size_t fn_count;
    size_t fn_cap;

    bool uses_reflect;
    bool has_reflect_pkg;
    uint32_t reflect_pkg_id;
} PkgMerger;

#define MERGER_PUSH(m, arr, cnt, cap, elem_t, val) \
    do { \
        if ((m)->cnt == (m)->cap) { \
            size_t _nc = (m)->cap == 0u ? 8u : (m)->cap * 2u; \
            elem_t *_na = cev_arena_alloc(&(m)->unit->arena, _nc * sizeof(elem_t), sizeof(void *)); \
            if (_na == NULL) { \
                (m)->unit->diags.oom = true; \
                return false; \
            } \
            if ((m)->cnt > 0u) { \
                memcpy(_na, (m)->arr, (m)->cnt * sizeof(elem_t)); \
            } \
            (m)->arr = _na; \
            (m)->cap = _nc; \
        } \
        (m)->arr[(m)->cnt++] = (val); \
    } while (0)

static bool check_file_duplicate_imports(CevDiagList *diags, const CevImportDecl *imps, size_t count) {
    bool ok = true;
    for (size_t i = 0u; i < count; i++) {
        for (size_t j = 0u; j < i; j++) {
            if (cev_str_eq(imps[i].alias, imps[j].alias)) {
                cev_diag_errorf_note(diags, imps[i].span, imps[j].span,
                                     "previous import alias here",
                                     "duplicate import alias '%.*s'",
                                     (int)imps[i].alias.len, imps[i].alias.ptr);
                ok = false;
            }
        }
    }
    return ok;
}

static bool merge_parsed_file(PkgMerger *m,
                              uint32_t pkg_id,
                              const char *filename,
                              CevProgram *file_prog,
                              uint32_t *out_file_id) {
    CevArena *arena = &m->unit->arena;
    CevDiagList *diags = &m->unit->diags;
    uint32_t file_id = (uint32_t)m->file_count;
    CevStr prefix = m->pkgs[pkg_id].mangle_prefix;

    (void)check_file_duplicate_imports(diags, file_prog->imports, file_prog->import_count);

    CevFileInfo fi;
    memset(&fi, 0, sizeof(fi));
    fi.file_id = file_id;
    fi.pkg_id = pkg_id;
    fi.filename = cev_str_from(filename != NULL ? filename : "<input>",
                               filename != NULL ? strlen(filename) : 7u);
    fi.imports = file_prog->imports;
    fi.import_count = file_prog->import_count;
    MERGER_PUSH(m, files, file_count, file_cap, CevFileInfo, fi);

    for (size_t i = 0u; i < file_prog->struct_count; i++) {
        CevStructDecl *sd = file_prog->structs[i];
        sd->pkg_id = pkg_id;
        sd->file_id = file_id;
        sd->link_name = make_link_name(arena, diags, prefix, sd->name);
        MERGER_PUSH(m, structs, struct_count, struct_cap, CevStructDecl *, sd);
    }
    for (size_t i = 0u; i < file_prog->enum_count; i++) {
        CevEnumDecl *ed = file_prog->enums[i];
        ed->pkg_id = pkg_id;
        ed->file_id = file_id;
        ed->link_name = make_link_name(arena, diags, prefix, ed->name);
        MERGER_PUSH(m, enums, enum_count, enum_cap, CevEnumDecl *, ed);
    }
    for (size_t i = 0u; i < file_prog->typedef_count; i++) {
        CevTypedefDecl *td = file_prog->typedefs[i];
        td->pkg_id = pkg_id;
        td->file_id = file_id;
        MERGER_PUSH(m, typedefs, typedef_count, typedef_cap, CevTypedefDecl *, td);
    }
    for (size_t i = 0u; i < file_prog->global_count; i++) {
        CevGlobalDecl *gd = file_prog->globals[i];
        gd->pkg_id = pkg_id;
        gd->file_id = file_id;
        gd->link_name = make_link_name(arena, diags, prefix, gd->name);
        MERGER_PUSH(m, globals, global_count, global_cap, CevGlobalDecl *, gd);
    }
    for (size_t i = 0u; i < file_prog->fn_count; i++) {
        CevFnDecl *fn = file_prog->fns[i];
        fn->pkg_id = pkg_id;
        fn->file_id = file_id;
        fn->link_name = fn->is_extern ? fn->name : make_link_name(arena, diags, prefix, fn->name);
        MERGER_PUSH(m, fns, fn_count, fn_cap, CevFnDecl *, fn);
    }
    if (file_prog->uses_reflect) {
        m->uses_reflect = true;
    }
    if (out_file_id != NULL) {
        *out_file_id = file_id;
    }
    return !diags->oom;
}

static bool parse_and_merge_source(PkgMerger *m,
                                   uint32_t pkg_id,
                                   const char *filename,
                                   const char *src,
                                   size_t src_len) {
    CevArena *arena = &m->unit->arena;
    CevDiagList *diags = &m->unit->diags;
    char *fn_copy = arena_dup_cstr(arena, diags, filename);
    char *src_copy = arena_dup_bytes(arena, diags, src, src_len);
    if (fn_copy == NULL || src_copy == NULL) {
        return false;
    }
    uint32_t file_id = 0u;
    {
        CevUnit *u = m->unit;
        if (u->all_source_count == u->all_source_cap) {
            size_t nc = (u->all_source_cap == 0u) ? 8u : u->all_source_cap * 2u;
            ExtraRootSrc *ns = (ExtraRootSrc *)cev_arena_alloc(&u->arena, nc * sizeof(ExtraRootSrc), 8u);
            if (ns == NULL) {
                diags->oom = true;
                return false;
            }
            if (u->all_source_count > 0u) {
                memcpy(ns, u->all_sources, u->all_source_count * sizeof(ExtraRootSrc));
            }
            u->all_sources = ns;
            u->all_source_cap = nc;
        }
        file_id = (uint32_t)u->all_source_count;
        u->all_sources[u->all_source_count].filename = fn_copy;
        u->all_sources[u->all_source_count].src = src_copy;
        u->all_sources[u->all_source_count].src_len = src_len;
        u->all_source_count++;
    }
    CevTokenList toks;
    memset(&toks, 0, sizeof(toks));
    if (!cev_lex_file(src_copy, src_len, file_id, arena, diags, &toks)) {
        return false;
    }
    CevProgram sub_prog;
    if (!cev_parse(&toks, arena, diags, &sub_prog)) {
        return false;
    }
    return merge_parsed_file(m, pkg_id, fn_copy, &sub_prog, NULL);
}

static bool resolve_pkg_imports(PkgMerger *m, uint32_t pkg_id, size_t file_start, size_t file_end) {
    CevUnit *unit = m->unit;
    CevArena *arena = &unit->arena;
    CevDiagList *diags = &unit->diags;

    for (size_t fi = file_start; fi < file_end; fi++) {
        size_t imp_count = m->files[fi].import_count;
        for (size_t ii = 0u; ii < imp_count; ii++) {
            CevImportDecl *imp = &m->files[fi].imports[ii];
            if (unit->pkg_loader == NULL) {
                cev_diag_errorf(diags, imp->span,
                                "cannot import '%.*s': no package loader configured",
                                (int)imp->spec.len, imp->spec.ptr);
                return false;
            }
            const char *from_dir = m->pkgs[pkg_id].canonical_dir;
            CevLoadedPkg loaded;
            memset(&loaded, 0, sizeof(loaded));
            char err_buf[512];
            err_buf[0] = '\0';
            if (!unit->pkg_loader(unit->pkg_loader_ctx, from_dir, imp->spec,
                                  &loaded, err_buf, sizeof(err_buf))) {
                cev_diag_errorf(diags, imp->span,
                                "failed to import '%.*s': %s",
                                (int)imp->spec.len, imp->spec.ptr,
                                err_buf[0] != '\0' ? err_buf : "package not found");
                return false;
            }
            if (loaded.canonical_dir == NULL || loaded.canonical_dir[0] == '\0') {
                cev_diag_errorf(diags, imp->span,
                                "package loader returned empty directory for '%.*s'",
                                (int)imp->spec.len, imp->spec.ptr);
                return false;
            }

            /* Check if already loaded or currently on DFS stack (cycle) */
            bool found = false;
            uint32_t existing_id = 0u;
            for (size_t pi = 0u; pi < m->pkg_count; pi++) {
                if (m->pkgs[pi].canonical_dir != NULL &&
                    strcmp(m->pkgs[pi].canonical_dir, loaded.canonical_dir) == 0) {
                    found = true;
                    existing_id = (uint32_t)pi;
                    break;
                }
            }
            if (found) {
                if (m->pkgs[existing_id].visiting) {
                    cev_diag_errorf(diags, imp->span,
                                    "cyclic package import involving '%.*s'",
                                    (int)imp->spec.len, imp->spec.ptr);
                    return false;
                }
                imp->target_pkg_id = existing_id;
                imp->resolved = true;
                if (cev_str_eq_cstr(imp->spec, "std/reflect")) {
                    m->has_reflect_pkg = true;
                    m->reflect_pkg_id = existing_id;
                }
                continue;
            }

            if (loaded.file_count == 0u) {
                cev_diag_errorf(diags, imp->span,
                                "imported package '%.*s' contains no .cev source files for this platform",
                                (int)imp->spec.len, imp->spec.ptr);
                return false;
            }

            uint32_t new_pkg_id = (uint32_t)m->pkg_count;
            char *dir_copy = arena_dup_cstr(arena, diags, loaded.canonical_dir);
            char *name_copy = arena_dup_cstr(arena, diags,
                                             loaded.pkg_name != NULL ? loaded.pkg_name : "pkg");
            if (dir_copy == NULL || name_copy == NULL) {
                return false;
            }
            PkgBuildEntry pe;
            memset(&pe, 0, sizeof(pe));
            pe.pkg_id = new_pkg_id;
            pe.canonical_dir = dir_copy;
            pe.name = cev_str_from(name_copy, strlen(name_copy));
            pe.mangle_prefix = make_mangle_prefix(arena, diags, new_pkg_id, name_copy);
            pe.visiting = true;
            pe.done = false;
            MERGER_PUSH(m, pkgs, pkg_count, pkg_cap, PkgBuildEntry, pe);

            size_t sub_fstart = m->file_count;
            for (size_t sf = 0u; sf < loaded.file_count; sf++) {
                if (!parse_and_merge_source(m, new_pkg_id,
                                            loaded.files[sf].filename,
                                            loaded.files[sf].src,
                                            loaded.files[sf].src_len)) {
                    return false;
                }
            }
            size_t sub_fend = m->file_count;

            if (!resolve_pkg_imports(m, new_pkg_id, sub_fstart, sub_fend)) {
                return false;
            }

            m->pkgs[new_pkg_id].visiting = false;
            m->pkgs[new_pkg_id].done = true;

            /* Re-fetch imp pointer because m->files may have reallocated during recursion */
            m->files[fi].imports[ii].target_pkg_id = new_pkg_id;
            m->files[fi].imports[ii].resolved = true;
            if (cev_str_eq_cstr(m->files[fi].imports[ii].spec, "std/reflect")) {
                m->has_reflect_pkg = true;
                m->reflect_pkg_id = new_pkg_id;
            }
        }
    }
    return diags->count == 0u && !diags->oom;
}

static bool load_packages_and_merge(CevUnit *unit) {
    CevArena *arena = &unit->arena;
    CevDiagList *diags = &unit->diags;

    PkgMerger m;
    memset(&m, 0, sizeof(m));
    m.unit = unit;

    const char *root_dir = unit->root_dir != NULL ? unit->root_dir : "";
    const char *root_name = unit->root_pkg_name != NULL ? unit->root_pkg_name : "main";
    char *root_dir_copy = arena_dup_cstr(arena, diags, root_dir);
    char *root_name_copy = arena_dup_cstr(arena, diags, root_name);
    if (root_dir_copy == NULL || root_name_copy == NULL) {
        return false;
    }

    PkgBuildEntry root_pe;
    memset(&root_pe, 0, sizeof(root_pe));
    root_pe.pkg_id = 0u;
    root_pe.canonical_dir = root_dir_copy;
    root_pe.name = cev_str_from(root_name_copy, strlen(root_name_copy));
    root_pe.mangle_prefix = cev_str_from("", 0u);
    root_pe.visiting = true;
    root_pe.done = false;
    MERGER_PUSH(&m, pkgs, pkg_count, pkg_cap, PkgBuildEntry, root_pe);

    /* Merge primary file (file_id = 0) */
    if (!merge_parsed_file(&m, 0u, unit->filename, &unit->prog, NULL)) {
        return false;
    }

    /* Merge extra root package source files (if compiling a multi-file root package) */
    for (size_t i = 0u; i < unit->extra_root_count; i++) {
        if (!parse_and_merge_source(&m, 0u,
                                    unit->extra_root_srcs[i].filename,
                                    unit->extra_root_srcs[i].src,
                                    unit->extra_root_srcs[i].src_len)) {
            return false;
        }
    }
    size_t root_fend = m.file_count;

    if (!resolve_pkg_imports(&m, 0u, 0u, root_fend)) {
        return false;
    }
    m.pkgs[0].visiting = false;
    m.pkgs[0].done = true;

    if (!m.has_reflect_pkg && cev_str_eq_cstr(m.pkgs[0].name, "reflect")) {
        m.has_reflect_pkg = true;
        m.reflect_pkg_id = 0u;
    }
    if (m.uses_reflect && !m.has_reflect_pkg && unit->pkg_loader != NULL) {
        CevLoadedPkg loaded;
        memset(&loaded, 0, sizeof(loaded));
        char err_buf[512];
        err_buf[0] = '\0';
        CevStr spec = cev_str_from("std/reflect", 11u);
        if (unit->pkg_loader(unit->pkg_loader_ctx, m.pkgs[0].canonical_dir, spec,
                             &loaded, err_buf, sizeof(err_buf)) &&
            loaded.canonical_dir != NULL && loaded.canonical_dir[0] != '\0' &&
            loaded.file_count > 0u) {
            bool found = false;
            uint32_t existing_id = 0u;
            for (size_t pi = 0u; pi < m.pkg_count; pi++) {
                if (m.pkgs[pi].canonical_dir != NULL &&
                    strcmp(m.pkgs[pi].canonical_dir, loaded.canonical_dir) == 0) {
                    found = true;
                    existing_id = (uint32_t)pi;
                    break;
                }
            }
            if (found) {
                m.has_reflect_pkg = true;
                m.reflect_pkg_id = existing_id;
            } else {
                uint32_t new_pkg_id = (uint32_t)m.pkg_count;
                char *dir_copy = arena_dup_cstr(arena, diags, loaded.canonical_dir);
                char *name_copy = arena_dup_cstr(arena, diags,
                                                 loaded.pkg_name != NULL ? loaded.pkg_name : "reflect");
                if (dir_copy == NULL || name_copy == NULL) {
                    return false;
                }
                PkgBuildEntry pe;
                memset(&pe, 0, sizeof(pe));
                pe.pkg_id = new_pkg_id;
                pe.canonical_dir = dir_copy;
                pe.name = cev_str_from(name_copy, strlen(name_copy));
                pe.mangle_prefix = make_mangle_prefix(arena, diags, new_pkg_id, name_copy);
                pe.visiting = true;
                pe.done = false;
                MERGER_PUSH(&m, pkgs, pkg_count, pkg_cap, PkgBuildEntry, pe);
                size_t sub_fstart = m.file_count;
                for (size_t sf = 0u; sf < loaded.file_count; sf++) {
                    if (!parse_and_merge_source(&m, new_pkg_id,
                                                loaded.files[sf].filename,
                                                loaded.files[sf].src,
                                                loaded.files[sf].src_len)) {
                        return false;
                    }
                }
                size_t sub_fend = m.file_count;
                if (!resolve_pkg_imports(&m, new_pkg_id, sub_fstart, sub_fend)) {
                    return false;
                }
                m.pkgs[new_pkg_id].visiting = false;
                m.pkgs[new_pkg_id].done = true;
                m.has_reflect_pkg = true;
                m.reflect_pkg_id = new_pkg_id;
            }
        }
    }

    /* Copy PkgInfo array */
    CevPkgInfo *pkg_infos = cev_arena_alloc(arena, m.pkg_count * sizeof(CevPkgInfo), sizeof(void *));
    if (pkg_infos == NULL) {
        diags->oom = true;
        return false;
    }
    for (size_t i = 0u; i < m.pkg_count; i++) {
        pkg_infos[i].pkg_id = m.pkgs[i].pkg_id;
        pkg_infos[i].name = m.pkgs[i].name;
        pkg_infos[i].mangle_prefix = m.pkgs[i].mangle_prefix;
    }

    unit->prog.uses_reflect = m.uses_reflect;
    unit->prog.has_reflect_pkg = m.has_reflect_pkg;
    unit->prog.reflect_pkg_id = m.reflect_pkg_id;
    unit->prog.files = m.files;
    unit->prog.file_count = m.file_count;
    unit->prog.pkgs = pkg_infos;
    unit->prog.pkg_count = m.pkg_count;
    unit->prog.structs = m.structs;
    unit->prog.struct_count = m.struct_count;
    unit->prog.enums = m.enums;
    unit->prog.enum_count = m.enum_count;
    unit->prog.typedefs = m.typedefs;
    unit->prog.typedef_count = m.typedef_count;
    unit->prog.globals = m.globals;
    unit->prog.global_count = m.global_count;
    unit->prog.fns = m.fns;
    unit->prog.fn_count = m.fn_count;
    return diags->count == 0u && !diags->oom;
}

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

    memset(unit, 0, sizeof(*unit));
    unit->allocator.ctx = ctx;
    unit->allocator.alloc = alloc_fn;
    unit->allocator.free = free_fn;
    unit->filename = filename != NULL ? filename : "<input>";
    unit->src = src != NULL ? src : "";
    unit->src_len = src_len;
    unit->opt_mode = CEV_OPT_DEBUG;
    unit->runtime_mode = CEV_RT_HOSTED;

    if (!cev_arena_init(&unit->arena, 0u, alloc)) {
        if (free_fn != NULL) free_fn(ctx, unit);
        else free(unit);
        return NULL;
    }
    cev_diag_init(&unit->diags, &unit->arena);
    unit->all_sources = (ExtraRootSrc *)cev_arena_alloc(&unit->arena, 8u * sizeof(ExtraRootSrc), 8u);
    if (unit->all_sources != NULL) {
        unit->all_source_cap = 8u;
        unit->all_sources[0].filename = unit->filename;
        unit->all_sources[0].src = unit->src;
        unit->all_sources[0].src_len = unit->src_len;
        unit->all_source_count = 1u;
    }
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
    if (unit == NULL || unit->checked) {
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

void cev_unit_set_whole_program(CevUnit *unit, bool whole_program) {
    if (unit != NULL && !unit->checked) {
        unit->whole_program = whole_program;
    }
}

bool cev_unit_get_whole_program(const CevUnit *unit) {
    return unit != NULL && unit->whole_program;
}

void cev_unit_set_sanitize_flags(CevUnit *unit, uint32_t sanitize_flags) {
    if (unit != NULL) {
        unit->sanitize_flags = sanitize_flags;
    }
}

uint32_t cev_unit_get_sanitize_flags(const CevUnit *unit) {
    return unit != NULL ? unit->sanitize_flags : 0u;
}

void cev_unit_set_pkg_loader(CevUnit *unit,
                             const char *root_dir,
                             const char *root_pkg_name,
                             CevPkgLoadFn loader_fn,
                             void *loader_ctx) {
    if (unit == NULL || unit->checked) {
        return;
    }
    unit->root_dir = root_dir;
    unit->root_pkg_name = root_pkg_name;
    unit->pkg_loader = loader_fn;
    unit->pkg_loader_ctx = loader_ctx;
}

bool cev_unit_add_root_source(CevUnit *unit,
                              const char *filename,
                              const char *src,
                              size_t src_len) {
    if (unit == NULL || unit->checked || (src == NULL && src_len > 0u)) {
        return false;
    }
    if (unit->extra_root_count == unit->extra_root_cap) {
        size_t nc = unit->extra_root_cap == 0u ? 4u : unit->extra_root_cap * 2u;
        ExtraRootSrc *na = cev_arena_alloc(&unit->arena, nc * sizeof(ExtraRootSrc), sizeof(void *));
        if (na == NULL) {
            unit->diags.oom = true;
            return false;
        }
        if (unit->extra_root_count > 0u) {
            memcpy(na, unit->extra_root_srcs, unit->extra_root_count * sizeof(ExtraRootSrc));
        }
        unit->extra_root_srcs = na;
        unit->extra_root_cap = nc;
    }
    char *fn_copy = arena_dup_cstr(&unit->arena, &unit->diags, filename);
    char *src_copy = arena_dup_bytes(&unit->arena, &unit->diags, src, src_len);
    if (fn_copy == NULL || src_copy == NULL) {
        return false;
    }
    unit->extra_root_srcs[unit->extra_root_count].filename = fn_copy;
    unit->extra_root_srcs[unit->extra_root_count].src = src_copy;
    unit->extra_root_srcs[unit->extra_root_count].src_len = src_len;
    unit->extra_root_count++;
    return true;
}

bool cev_unit_lex(CevUnit *unit) {
    if (unit == NULL) {
        return false;
    }
    if (unit->lexed) {
        return unit->lexed_ok;
    }
    unit->lexed = true;
    bool ok = cev_lex(unit->src, unit->src_len, &unit->arena, &unit->diags, &unit->tokens);
    unit->lexed_ok = ok && unit->diags.error_count == 0u && !unit->diags.oom;
    return unit->lexed_ok;
}

bool cev_unit_parse(CevUnit *unit) {
    if (unit == NULL) {
        return false;
    }
    if (!cev_unit_lex(unit)) {
        return false;
    }
    if (unit->parsed) {
        return unit->parsed_ok;
    }
    unit->parsed = true;
    bool ok = cev_parse(&unit->tokens, &unit->arena, &unit->diags, &unit->prog);
    unit->parsed_ok = ok && unit->diags.error_count == 0u && !unit->diags.oom;
    return unit->parsed_ok;
}

bool cev_unit_check(CevUnit *unit) {
    if (unit == NULL) {
        return false;
    }
    if (!cev_unit_parse(unit)) {
        return false;
    }
    if (unit->checked) {
        return unit->checked_ok;
    }
    unit->checked = true;
    if (!load_packages_and_merge(unit)) {
        unit->checked_ok = false;
        return false;
    }
    bool ok = cev_sema_check(&unit->prog, &unit->arena, &unit->diags, unit->runtime_mode, unit->whole_program);
    unit->checked_ok = ok && unit->diags.error_count == 0u && !unit->diags.oom;
    return unit->checked_ok;
}

bool cev_unit_dump_tokens(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!cev_unit_lex(unit)) {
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
    if (!cev_unit_parse(unit)) {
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
    if (!cev_unit_check(unit)) {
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

bool cev_unit_emit_ll(CevUnit *unit, CevStr *out) {
    if (unit == NULL || out == NULL) {
        return false;
    }
    if (!cev_unit_check(unit)) {
        return false;
    }
    CevBuf buf;
    cev_buf_init(&buf, &unit->arena);
    if (!cev_codegen_ll(&unit->prog, &unit->arena, &unit->diags, unit->opt_mode,
                        unit->runtime_mode, unit->sanitize_flags, &buf)) {
        return false;
    }
    *out = cev_buf_finish(&buf);
    return true;
}

bool cev_unit_has_entry_main(const CevUnit *unit) {
    if (unit == NULL || !unit->checked_ok) {
        return false;
    }
    for (size_t i = 0u; i < unit->prog.fn_count; i++) {
        const CevFnDecl *fn = unit->prog.fns[i];
        if (fn != NULL && fn->pkg_id == 0u && !fn->is_extern &&
            cev_str_eq_cstr(fn->name, "main")) {
            return true;
        }
    }
    return false;
}

size_t cev_unit_diag_count(const CevUnit *unit) {
    if (unit == NULL) {
        return 0u;
    }
    return unit->diags.count;
}

size_t cev_unit_diag_omitted(const CevUnit *unit) {
    if (unit == NULL) {
        return 0u;
    }
    return unit->diags.omitted_count;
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

bool cev_unit_get_source(const CevUnit *unit,
                         uint32_t file_id,
                         const char **out_filename,
                         const char **out_src,
                         size_t *out_len) {
    if (unit == NULL) {
        return false;
    }
    if ((size_t)file_id < unit->all_source_count && unit->all_sources != NULL) {
        const ExtraRootSrc *e = &unit->all_sources[file_id];
        if (out_filename != NULL) *out_filename = e->filename;
        if (out_src != NULL) *out_src = e->src;
        if (out_len != NULL) *out_len = e->src_len;
        return true;
    }
    if (file_id == 0u) {
        if (out_filename != NULL) *out_filename = unit->filename;
        if (out_src != NULL) *out_src = unit->src;
        if (out_len != NULL) *out_len = unit->src_len;
        return true;
    }
    return false;
}
