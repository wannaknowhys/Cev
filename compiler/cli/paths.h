#ifndef CEV_CLI_PATHS_H
#define CEV_CLI_PATHS_H

#include <stdbool.h>
#include <stddef.h>

/* Resolve the canonical path of the currently executing cevc binary.
 * Returns a heap-allocated UTF-8 string (caller frees) or NULL on failure. */
char *cev_paths_get_self_exe_alloc(const char *argv0);

/* Resolve the Cev runtime directory (`cev_rt.ll` + `cev_os.c`).
 * Resolution order:
 *   1. Explicit CLI `--runtime-dir` override (fail-closed; never falls back).
 *   2. Executable-relative install locations (walking ancestors of self_exe,
 *      checking `<dir>/runtime` and `<dir>/share/cev/runtime`).
 *   3. Current working directory fallback (`./runtime`).
 * On success writes canonical UTF-8 path to `out` and returns true.
 * On failure writes diagnostic message to `err_buf` and returns false. */
bool cev_paths_resolve_runtime_dir(const char *override,
                                   const char *argv0,
                                   char *out,
                                   size_t out_cap,
                                   char *err_buf,
                                   size_t err_cap);

/* Resolve the Cev standard library directory (`std/`).
 * Resolution order:
 *   1. Explicit CLI `--std-dir` override (fail-closed; never falls back).
 *   2. Executable-relative install locations (walking ancestors of self_exe,
 *      checking `<dir>/std` and `<dir>/share/cev/std`).
 *   3. Current working directory fallback (`./std`).
 * On success writes canonical UTF-8 path to `out` and returns true.
 * On failure writes diagnostic message to `err_buf` and returns false. */
bool cev_paths_resolve_std_dir(const char *override,
                               const char *argv0,
                               char *out,
                               size_t out_cap,
                               char *err_buf,
                               size_t err_cap);

#endif /* CEV_CLI_PATHS_H */
