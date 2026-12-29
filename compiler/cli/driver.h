#ifndef CEV_CLI_DRIVER_H
#define CEV_CLI_DRIVER_H

#include "cev_core.h"
#include "proc.h"

#include <stdbool.h>
#include <stddef.h>

/* Axis 1: OS platform runtime backend (--runtime=auto|win32|posix|none). */
typedef enum {
    CEV_RT_BACKEND_AUTO = 0,
    CEV_RT_BACKEND_POSIX,
    CEV_RT_BACKEND_WIN32
} CevRtBackend;

/* Axis 2: Async IO completion engine (--io=auto|io_uring|iocp|offload). */
typedef enum {
    CEV_IO_ENGINE_AUTO = 0,
    CEV_IO_ENGINE_IO_URING,
    CEV_IO_ENGINE_IOCP,
    CEV_IO_ENGINE_OFFLOAD
} CevIoEngine;

/*
 * Compile a textual LLVM IR file `ll_path` and link it with the Cev baseline
 * runtime (`runtime/cev_rt.c`, `runtime/cev_os.c`, and `runtime/cev_alloc.c`)
 * and optional C sources into `exe_path`. Intermediate objects and probe files
 * are placed inside `td` (or a local temporary directory if `td == NULL`).
 */
bool cev_driver_compile_ll(const char *ll_path,
                           const char *exe_path,
                           const char *cc_override,
                           const char *target_triple,
                           const char *runtime_dir_override,
                           const char *cache_dir_override,
                           bool disable_cache,
                           const char *argv0,
                           CevOptMode opt_mode,
                           CevRtBackend rt_backend,
                           CevIoEngine io_engine,
                           bool rt_stats_enabled,
                           bool link_libc,
                           bool disable_lld,
                           bool disable_compiler_rt,
                           const char *sanitize_spec,
                           const char *const *extra_c_srcs,
                           size_t extra_c_count,
                           CevTempDir *td);

/*
 * Compile a textual LLVM IR file `ll_path` into a relocatable object file
 * `obj_path` without linking any runtime or CRT (used by `-c` / `--emit-obj`).
 */
bool cev_driver_compile_ll_obj(const char *ll_path,
                               const char *obj_path,
                               const char *cc_override,
                               const char *target_triple,
                               CevOptMode opt_mode,
                               bool freestanding,
                               const char *sanitize_spec,
                               CevTempDir *td);

#endif /* CEV_CLI_DRIVER_H */
