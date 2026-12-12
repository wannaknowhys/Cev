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

#endif /* CEV_CLI_DRIVER_H */
