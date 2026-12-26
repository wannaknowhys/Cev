#ifndef CEV_CLI_TARGET_H
#define CEV_CLI_TARGET_H

#include "cev_core.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    CEV_TARGET_ARCH_UNKNOWN = 0,
    CEV_TARGET_ARCH_X86_64,
    CEV_TARGET_ARCH_AARCH64,
    CEV_TARGET_ARCH_RISCV64,
    CEV_TARGET_ARCH_LOONGARCH64,
    CEV_TARGET_ARCH_PPC64LE,
    CEV_TARGET_ARCH_WASM64,
    CEV_TARGET_ARCH_UNSUPPORTED_32BIT,
    CEV_TARGET_ARCH_UNSUPPORTED_BIG_ENDIAN
} CevTargetArch;

typedef enum {
    CEV_TARGET_OS_NONE = 0,
    CEV_TARGET_OS_WIN32,
    CEV_TARGET_OS_LINUX,
    CEV_TARGET_OS_MACOS,
    CEV_TARGET_OS_UNKNOWN
} CevTargetOs;

typedef enum {
    CEV_TARGET_ABI_UNKNOWN = 0,
    CEV_TARGET_ABI_MSVC,
    CEV_TARGET_ABI_GNU,
    CEV_TARGET_ABI_MUSL,
    CEV_TARGET_ABI_MINGW,
    CEV_TARGET_ABI_MACHO,
    CEV_TARGET_ABI_ELF,
    CEV_TARGET_ABI_EABI,
    CEV_TARGET_ABI_NONE
} CevTargetAbi;

typedef struct {
    CevTargetArch arch;
    CevTargetOs os;
    CevTargetAbi abi;
    uint8_t ptr_bits;      /* 64 for supported targets, 32 for 32-bit, 0 if unknown. */
    bool is_little_endian; /* true for supported 64-bit little-endian targets. */
} CevTargetInfo;

CevTargetInfo cev_target_host_info(void);
const char *cev_target_os_name(CevTargetOs os);
const char *cev_target_arch_name(CevTargetArch arch);

/* Parse and validate an optional LLVM target triple for the given runtime mode.
 * Enforces the current compiler's 64-bit little-endian data model across all modes,
 * including --freestanding / --runtime=none. On failure writes a diagnostic message
 * to `err_buf` and returns false. */
bool cev_target_resolve(const char *target_triple,
                        CevRuntimeMode runtime_mode,
                        CevTargetInfo *out_info,
                        char *err_buf,
                        size_t err_cap);

#endif /* CEV_CLI_TARGET_H */
