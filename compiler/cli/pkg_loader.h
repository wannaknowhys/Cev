#ifndef CEV_CLI_PKG_LOADER_H
#define CEV_CLI_PKG_LOADER_H

#include "cev_core.h"
#include "target.h"

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *filename;
    char *src;
    size_t src_len;
} CevOwnedSourceFile;

typedef struct {
    char *pkg_name;
    char *canonical_dir;
    CevOwnedSourceFile *files;
    size_t file_count;
} CevOwnedPkg;

typedef struct {
    char *author;       /* "" for local unscoped packages */
    char *name;
    char *version;      /* "" when omitted in cev.pkg */
    char *canonical_dir;
} CevDiscoveredPkg;

typedef struct {
    const char *argv0;
    const char *std_dir_override;
    const char *root_dir;
    CevTargetOs target_os;
    /* Lazily populated downward package discovery index rooted at root_dir. */
    bool discovery_built;
    CevDiscoveredPkg *discovered;
    size_t discovered_count;
    size_t discovered_cap;
    /* Scratch storage for last callback invocation (freed on next call or destroy) */
    CevOwnedPkg scratch;
    CevPkgSourceFile *scratch_views;
} CevPkgLoaderCtx;

bool cev_pkg_file_matches_target(const char *path, CevTargetOs target_os);

void cev_pkg_loader_init(CevPkgLoaderCtx *ctx,
                         const char *argv0,
                         const char *std_dir_override,
                         const char *root_dir,
                         CevTargetOs target_os);
void cev_pkg_loader_destroy(CevPkgLoaderCtx *ctx);
void cev_owned_pkg_free(CevOwnedPkg *pkg);

bool cev_pkg_is_dir(const char *path);
bool cev_pkg_file_exists(const char *path);
bool cev_pkg_dirname(const char *path, char *out, size_t out_cap);
bool cev_pkg_canonical_dir(const char *path, char *out, size_t out_cap);

/* Load all target-matching .cev files + cev.pkg metadata from `dir_path`. */
bool cev_pkg_load_dir(const char *dir_path,
                      CevTargetOs target_os,
                      CevOwnedPkg *out_pkg,
                      char *err_buf,
                      size_t err_cap);

/* Callback matching CevPkgLoadFn for cev_unit_set_pkg_loader. */
bool cev_pkg_loader_cb(void *ctx,
                       const char *from_dir,
                       CevStr spec,
                       CevLoadedPkg *out_pkg,
                       char *err_buf,
                       size_t err_cap);

#endif /* CEV_CLI_PKG_LOADER_H */
