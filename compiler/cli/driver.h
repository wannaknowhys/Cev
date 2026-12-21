#ifndef CEV_CLI_DRIVER_H
#define CEV_CLI_DRIVER_H

#include <stdbool.h>

/*
 * Compile a C11 source file `c_path` into an executable `exe_path`.
 * If `cc_override` is non-NULL, uses that compiler; otherwise checks `CC`
 * environment variable and PATH candidates (`clang`, `cc`, `gcc`, `zig cc`).
 */
bool cev_driver_compile_c(const char *c_path,
                          const char *exe_path,
                          const char *cc_override);

/*
 * Compile a textual LLVM IR file `ll_path` and link it with the Cev baseline
 * runtime (`runtime/cev_rt.ll` and `runtime/cev_os.c`) into `exe_path`.
 */
bool cev_driver_compile_ll(const char *ll_path,
                           const char *exe_path,
                           const char *cc_override,
                           const char *runtime_dir_override,
                           const char *argv0);

#endif /* CEV_CLI_DRIVER_H */
