#ifndef CEV_CLI_DRIVER_H
#define CEV_CLI_DRIVER_H

#include "cev_core.h"

#include <stdbool.h>
#include <stddef.h>

/*
 * Compile a C11 source file `c_path` into an executable `exe_path`.
 * If `cc_override` is non-NULL, uses that compiler; otherwise checks `CC`
 * environment variable and PATH candidates (`clang`, `cc`, `gcc`, `zig cc`).
 */
bool cev_driver_compile_c(const char *c_path,
                          const char *exe_path,
                          const char *cc_override,
                          CevOptMode opt_mode,
                          const char *const *extra_c_srcs,
                          size_t extra_c_count);

/*
 * Compile a textual LLVM IR file `ll_path` and link it with the Cev baseline
 * runtime (`runtime/cev_rt.ll` and `runtime/cev_os.c`) and optional C sources
 * into `exe_path`.
 */
bool cev_driver_compile_ll(const char *ll_path,
                           const char *exe_path,
                           const char *cc_override,
                           const char *runtime_dir_override,
                           const char *argv0,
                           CevOptMode opt_mode,
                           bool rt_stats_enabled,
                           bool link_libc,
                           const char *const *extra_c_srcs,
                           size_t extra_c_count);

/*
 * Compile a textual LLVM IR file `ll_path` into a relocatable object file
 * `obj_path` without linking any runtime or CRT (used by `-c` / `--emit-obj`).
 */
bool cev_driver_compile_ll_obj(const char *ll_path,
                               const char *obj_path,
                               const char *cc_override,
                               const char *target_triple,
                               CevOptMode opt_mode,
                               bool freestanding);

#endif /* CEV_CLI_DRIVER_H */
