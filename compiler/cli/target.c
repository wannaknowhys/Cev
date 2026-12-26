#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "target.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static bool streq_ci_n(const char *s, size_t len, const char *lit) {
    size_t l = strlen(lit);
    if (len != l) return false;
    for (size_t i = 0u; i < len; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) {
            return false;
        }
    }
    return true;
}

static bool starts_with_ci_n(const char *s, size_t len, const char *prefix) {
    size_t plen = strlen(prefix);
    if (len < plen) return false;
    for (size_t i = 0u; i < plen; i++) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

const char *cev_target_os_name(CevTargetOs os) {
    switch (os) {
        case CEV_TARGET_OS_WIN32:   return "win32";
        case CEV_TARGET_OS_LINUX:   return "linux";
        case CEV_TARGET_OS_MACOS:   return "macos";
        case CEV_TARGET_OS_NONE:    return "none";
        case CEV_TARGET_OS_UNKNOWN: return "unknown";
    }
    return "unknown";
}

const char *cev_target_arch_name(CevTargetArch arch) {
    switch (arch) {
        case CEV_TARGET_ARCH_X86_64:                 return "x86_64";
        case CEV_TARGET_ARCH_AARCH64:                return "aarch64";
        case CEV_TARGET_ARCH_RISCV64:                return "riscv64";
        case CEV_TARGET_ARCH_LOONGARCH64:            return "loongarch64";
        case CEV_TARGET_ARCH_PPC64LE:                return "powerpc64le";
        case CEV_TARGET_ARCH_WASM64:                 return "wasm64";
        case CEV_TARGET_ARCH_UNSUPPORTED_32BIT:      return "32-bit";
        case CEV_TARGET_ARCH_UNSUPPORTED_BIG_ENDIAN: return "big-endian";
        case CEV_TARGET_ARCH_UNKNOWN:                return "unknown";
    }
    return "unknown";
}

CevTargetInfo cev_target_host_info(void) {
    CevTargetInfo info;
    memset(&info, 0, sizeof(info));

#if defined(_WIN32)
    info.os = CEV_TARGET_OS_WIN32;
#if defined(__MINGW32__) || defined(__MINGW64__)
    info.abi = CEV_TARGET_ABI_MINGW;
#else
    info.abi = CEV_TARGET_ABI_MSVC;
#endif
#elif defined(__linux__)
    info.os = CEV_TARGET_OS_LINUX;
    info.abi = CEV_TARGET_ABI_GNU;
#elif defined(__APPLE__)
    info.os = CEV_TARGET_OS_MACOS;
    info.abi = CEV_TARGET_ABI_MACHO;
#else
    info.os = CEV_TARGET_OS_NONE;
    info.abi = CEV_TARGET_ABI_NONE;
#endif

#if defined(__x86_64__) || defined(_M_X64) || defined(__amd64__)
    info.arch = CEV_TARGET_ARCH_X86_64;
    info.ptr_bits = (uint8_t)(sizeof(void *) * 8u);
    info.is_little_endian = true;
#elif defined(__aarch64__) || defined(_M_ARM64)
    info.arch = CEV_TARGET_ARCH_AARCH64;
    info.ptr_bits = (uint8_t)(sizeof(void *) * 8u);
#if defined(__AARCH64EB__) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    info.is_little_endian = false;
#else
    info.is_little_endian = true;
#endif
#elif defined(__riscv) && defined(__riscv_xlen) && (__riscv_xlen == 64)
    info.arch = CEV_TARGET_ARCH_RISCV64;
    info.ptr_bits = (uint8_t)(sizeof(void *) * 8u);
    info.is_little_endian = true;
#elif defined(__loongarch_lp64)
    info.arch = CEV_TARGET_ARCH_LOONGARCH64;
    info.ptr_bits = (uint8_t)(sizeof(void *) * 8u);
    info.is_little_endian = true;
#elif (defined(__powerpc64__) || defined(__ppc64__)) && defined(__LITTLE_ENDIAN__)
    info.arch = CEV_TARGET_ARCH_PPC64LE;
    info.ptr_bits = (uint8_t)(sizeof(void *) * 8u);
    info.is_little_endian = true;
#else
    info.arch = (sizeof(void *) == 4u) ? CEV_TARGET_ARCH_UNSUPPORTED_32BIT : CEV_TARGET_ARCH_UNKNOWN;
    info.ptr_bits = (uint8_t)(sizeof(void *) * 8u);
    info.is_little_endian = true;
#endif
    return info;
}

static void classify_arch_token(const char *tok, size_t len, CevTargetInfo *info) {
    /* Supported 64-bit little-endian architectures (allowlist). */
    if (streq_ci_n(tok, len, "x86_64") ||
        streq_ci_n(tok, len, "x86_64h") ||
        streq_ci_n(tok, len, "amd64")) {
        info->arch = CEV_TARGET_ARCH_X86_64;
        info->ptr_bits = 64u;
        info->is_little_endian = true;
        return;
    }
    if (streq_ci_n(tok, len, "aarch64") ||
        streq_ci_n(tok, len, "arm64") ||
        streq_ci_n(tok, len, "arm64e")) {
        info->arch = CEV_TARGET_ARCH_AARCH64;
        info->ptr_bits = 64u;
        info->is_little_endian = true;
        return;
    }
    if (streq_ci_n(tok, len, "riscv64")) {
        info->arch = CEV_TARGET_ARCH_RISCV64;
        info->ptr_bits = 64u;
        info->is_little_endian = true;
        return;
    }
    if (streq_ci_n(tok, len, "loongarch64")) {
        info->arch = CEV_TARGET_ARCH_LOONGARCH64;
        info->ptr_bits = 64u;
        info->is_little_endian = true;
        return;
    }
    if (streq_ci_n(tok, len, "powerpc64le") || streq_ci_n(tok, len, "ppc64le")) {
        info->arch = CEV_TARGET_ARCH_PPC64LE;
        info->ptr_bits = 64u;
        info->is_little_endian = true;
        return;
    }
    if (streq_ci_n(tok, len, "wasm64")) {
        info->arch = CEV_TARGET_ARCH_WASM64;
        info->ptr_bits = 64u;
        info->is_little_endian = true;
        return;
    }

    /* Explicitly recognized 32-bit architectures (rejected with targeted error). */
    if (streq_ci_n(tok, len, "x86") ||
        streq_ci_n(tok, len, "i386") ||
        streq_ci_n(tok, len, "i486") ||
        streq_ci_n(tok, len, "i586") ||
        streq_ci_n(tok, len, "i686") ||
        streq_ci_n(tok, len, "i786") ||
        streq_ci_n(tok, len, "i886") ||
        streq_ci_n(tok, len, "i986") ||
        streq_ci_n(tok, len, "arm") ||
        streq_ci_n(tok, len, "armeb") ||
        starts_with_ci_n(tok, len, "armv") ||
        streq_ci_n(tok, len, "thumb") ||
        streq_ci_n(tok, len, "thumbeb") ||
        starts_with_ci_n(tok, len, "thumbv") ||
        streq_ci_n(tok, len, "arm64_32") ||
        streq_ci_n(tok, len, "riscv32") ||
        streq_ci_n(tok, len, "wasm32") ||
        streq_ci_n(tok, len, "loongarch32") ||
        streq_ci_n(tok, len, "mips") ||
        streq_ci_n(tok, len, "mipsel") ||
        streq_ci_n(tok, len, "ppc") ||
        streq_ci_n(tok, len, "ppc32") ||
        streq_ci_n(tok, len, "powerpc") ||
        streq_ci_n(tok, len, "powerpcle") ||
        streq_ci_n(tok, len, "sparc") ||
        streq_ci_n(tok, len, "m68k") ||
        streq_ci_n(tok, len, "avr") ||
        streq_ci_n(tok, len, "msp430") ||
        streq_ci_n(tok, len, "xtensa") ||
        streq_ci_n(tok, len, "hexagon") ||
        streq_ci_n(tok, len, "csky")) {
        info->arch = CEV_TARGET_ARCH_UNSUPPORTED_32BIT;
        info->ptr_bits = 32u;
        info->is_little_endian = true;
        return;
    }

    /* Explicitly recognized 64-bit big-endian architectures (rejected with targeted error). */
    if (streq_ci_n(tok, len, "aarch64_be") ||
        streq_ci_n(tok, len, "arm64_be") ||
        streq_ci_n(tok, len, "powerpc64") ||
        streq_ci_n(tok, len, "ppc64") ||
        streq_ci_n(tok, len, "s390x") ||
        streq_ci_n(tok, len, "mips64") ||
        streq_ci_n(tok, len, "sparc64") ||
        streq_ci_n(tok, len, "sparcv9")) {
        info->arch = CEV_TARGET_ARCH_UNSUPPORTED_BIG_ENDIAN;
        info->ptr_bits = 64u;
        info->is_little_endian = false;
        return;
    }

    info->arch = CEV_TARGET_ARCH_UNKNOWN;
    info->ptr_bits = 0u;
    info->is_little_endian = false;
}

static bool match_os_token(const char *tok, size_t len, CevTargetArch arch, CevTargetOs *out_os) {
    if (starts_with_ci_n(tok, len, "windows") ||
        streq_ci_n(tok, len, "win32") ||
        streq_ci_n(tok, len, "win64")) {
        *out_os = CEV_TARGET_OS_WIN32;
        return true;
    }
    if (streq_ci_n(tok, len, "linux") || starts_with_ci_n(tok, len, "linux")) {
        if (len == 5u || isdigit((unsigned char)tok[5])) {
            *out_os = CEV_TARGET_OS_LINUX;
            return true;
        }
    }
    if (starts_with_ci_n(tok, len, "darwin") || starts_with_ci_n(tok, len, "macos")) {
        *out_os = CEV_TARGET_OS_MACOS;
        return true;
    }
    if (streq_ci_n(tok, len, "none") ||
        streq_ci_n(tok, len, "freestanding") ||
        streq_ci_n(tok, len, "uefi") ||
        streq_ci_n(tok, len, "elf") ||
        streq_ci_n(tok, len, "eabi") ||
        streq_ci_n(tok, len, "eabihf")) {
        *out_os = CEV_TARGET_OS_NONE;
        return true;
    }
    if (arch == CEV_TARGET_ARCH_WASM64 && streq_ci_n(tok, len, "unknown")) {
        *out_os = CEV_TARGET_OS_NONE;
        return true;
    }
    return false;
}

static bool match_abi_token(const char *tok,
                            size_t len,
                            CevTargetAbi *out_abi,
                            bool *out_is_ilp32_abi) {
    *out_is_ilp32_abi = false;
    if (streq_ci_n(tok, len, "msvc")) {
        *out_abi = CEV_TARGET_ABI_MSVC;
        return true;
    }
    if (streq_ci_n(tok, len, "gnux32") ||
        streq_ci_n(tok, len, "muslx32") ||
        streq_ci_n(tok, len, "x32") ||
        streq_ci_n(tok, len, "gnu_ilp32") ||
        streq_ci_n(tok, len, "ilp32")) {
        *out_abi = CEV_TARGET_ABI_GNU;
        *out_is_ilp32_abi = true;
        return true;
    }
    if (starts_with_ci_n(tok, len, "gnu")) {
        *out_abi = CEV_TARGET_ABI_GNU;
        return true;
    }
    if (starts_with_ci_n(tok, len, "musl")) {
        *out_abi = CEV_TARGET_ABI_MUSL;
        return true;
    }
    if (starts_with_ci_n(tok, len, "mingw")) {
        *out_abi = CEV_TARGET_ABI_MINGW;
        return true;
    }
    if (streq_ci_n(tok, len, "macho")) {
        *out_abi = CEV_TARGET_ABI_MACHO;
        return true;
    }
    if (streq_ci_n(tok, len, "elf")) {
        *out_abi = CEV_TARGET_ABI_ELF;
        return true;
    }
    if (starts_with_ci_n(tok, len, "eabi")) {
        *out_abi = CEV_TARGET_ABI_EABI;
        return true;
    }
    if (streq_ci_n(tok, len, "none")) {
        *out_abi = CEV_TARGET_ABI_NONE;
        return true;
    }
    return false;
}

bool cev_target_resolve(const char *target_triple,
                        CevRuntimeMode runtime_mode,
                        CevTargetInfo *out_info,
                        char *err_buf,
                        size_t err_cap) {
    if (out_info == NULL) {
        return false;
    }
    memset(out_info, 0, sizeof(*out_info));

    if (target_triple == NULL || target_triple[0] == '\0') {
        CevTargetInfo host = cev_target_host_info();
        if (runtime_mode == CEV_RT_NONE) {
            host.os = CEV_TARGET_OS_NONE;
            host.abi = CEV_TARGET_ABI_NONE;
        }
        if (host.ptr_bits != 64u || !host.is_little_endian ||
            host.arch == CEV_TARGET_ARCH_UNKNOWN ||
            host.arch == CEV_TARGET_ARCH_UNSUPPORTED_32BIT ||
            host.arch == CEV_TARGET_ARCH_UNSUPPORTED_BIG_ENDIAN) {
            snprintf(err_buf, err_cap,
                     "unsupported host architecture (%u-bit, %s); Cev currently requires a 64-bit little-endian target",
                     (unsigned)host.ptr_bits,
                     host.is_little_endian ? "little-endian" : "big-endian");
            return false;
        }
        *out_info = host;
        return true;
    }

    /* Split triple into 2..4 non-empty '-' separated components. */
    const char *parts[5];
    size_t lens[5];
    size_t nparts = 0u;
    const char *p = target_triple;
    for (;;) {
        const char *dash = strchr(p, '-');
        size_t len = (dash != NULL) ? (size_t)(dash - p) : strlen(p);
        if (len == 0u || nparts >= 5u) {
            snprintf(err_buf, err_cap,
                     "unsupported or unrecognized target triple '%s' "
                     "(expected '<arch>-<os>[-<abi>]' or '<arch>-<vendor>-<os>[-<abi>]')",
                     target_triple);
            return false;
        }
        parts[nparts] = p;
        lens[nparts] = len;
        nparts++;
        if (dash == NULL) {
            break;
        }
        p = dash + 1;
    }

    if (nparts < 2u || nparts > 4u) {
        snprintf(err_buf, err_cap,
                 "unsupported or unrecognized target triple '%s' "
                 "(expected '<arch>-<os>[-<abi>]' or '<arch>-<vendor>-<os>[-<abi>]')",
                 target_triple);
        return false;
    }

    CevTargetInfo info;
    memset(&info, 0, sizeof(info));
    info.os = CEV_TARGET_OS_UNKNOWN;
    info.abi = CEV_TARGET_ABI_UNKNOWN;

    classify_arch_token(parts[0], lens[0], &info);

    /* Reject unsupported architectures before OS/ABI checks so 32-bit/big-endian
     * triples always receive the exact architecture/width diagnostic. */
    if (info.arch == CEV_TARGET_ARCH_UNSUPPORTED_32BIT || info.ptr_bits == 32u) {
        snprintf(err_buf, err_cap,
                 "32-bit target '%s' is not supported (Cev currently requires a 64-bit little-endian target)",
                 target_triple);
        return false;
    }
    if (info.arch == CEV_TARGET_ARCH_UNSUPPORTED_BIG_ENDIAN || !info.is_little_endian) {
        if (info.arch == CEV_TARGET_ARCH_UNSUPPORTED_BIG_ENDIAN) {
            snprintf(err_buf, err_cap,
                     "big-endian target '%s' is not supported (Cev currently requires a 64-bit little-endian target)",
                     target_triple);
            return false;
        }
        snprintf(err_buf, err_cap,
                 "unsupported or unrecognized target architecture in triple '%s' "
                 "(supported 64-bit little-endian architectures: x86_64, aarch64/arm64, riscv64, loongarch64, powerpc64le, wasm64)",
                 target_triple);
        return false;
    }

    bool ilp32_abi = false;
    if (nparts == 2u) {
        /* <arch>-<os> (or shorthand like x86_64-mingw32) */
        if (!match_os_token(parts[1], lens[1], info.arch, &info.os)) {
            if (starts_with_ci_n(parts[1], lens[1], "mingw")) {
                info.os = CEV_TARGET_OS_WIN32;
                info.abi = CEV_TARGET_ABI_MINGW;
            }
        }
    } else if (nparts == 3u) {
        /* Either <arch>-<os>-<abi> or <arch>-<vendor>-<os>. */
        CevTargetOs os1 = CEV_TARGET_OS_UNKNOWN;
        CevTargetAbi abi2 = CEV_TARGET_ABI_UNKNOWN;
        bool abi2_ilp32 = false;
        bool p1_is_os = match_os_token(parts[1], lens[1], info.arch, &os1);
        bool p2_is_abi = match_abi_token(parts[2], lens[2], &abi2, &abi2_ilp32);

        if (p1_is_os && p2_is_abi) {
            info.os = os1;
            info.abi = abi2;
            ilp32_abi = abi2_ilp32;
        } else if (match_os_token(parts[2], lens[2], info.arch, &info.os)) {
            /* <arch>-<vendor>-<os> (e.g. aarch64-apple-darwin, x86_64-unknown-none) */
        } else if (starts_with_ci_n(parts[2], lens[2], "mingw")) {
            /* <arch>-w64-mingw32 */
            info.os = CEV_TARGET_OS_WIN32;
            info.abi = CEV_TARGET_ABI_MINGW;
        } else if (p1_is_os) {
            /* Recognized OS with unknown ABI token -> reject via OS/ABI error below. */
            info.os = CEV_TARGET_OS_UNKNOWN;
        }
    } else {
        /* nparts == 4: <arch>-<vendor>-<os>-<abi> */
        CevTargetOs os2 = CEV_TARGET_OS_UNKNOWN;
        CevTargetAbi abi3 = CEV_TARGET_ABI_UNKNOWN;
        bool abi3_ilp32 = false;
        if (match_os_token(parts[2], lens[2], info.arch, &os2) &&
            match_abi_token(parts[3], lens[3], &abi3, &abi3_ilp32)) {
            info.os = os2;
            info.abi = abi3;
            ilp32_abi = abi3_ilp32;
        }
    }

    if (ilp32_abi) {
        snprintf(err_buf, err_cap,
                 "32-bit target '%s' is not supported (Cev currently requires a 64-bit little-endian target)",
                 target_triple);
        return false;
    }

    if (info.os == CEV_TARGET_OS_UNKNOWN) {
        snprintf(err_buf, err_cap,
                 "unsupported or unrecognized target triple '%s' "
                 "(supported OSes: windows/win32/msvc/mingw, linux, macos/darwin, or bare-metal 'none')",
                 target_triple);
        return false;
    }

    if (info.abi == CEV_TARGET_ABI_UNKNOWN) {
        switch (info.os) {
            case CEV_TARGET_OS_WIN32: info.abi = CEV_TARGET_ABI_MSVC; break;
            case CEV_TARGET_OS_LINUX: info.abi = CEV_TARGET_ABI_GNU; break;
            case CEV_TARGET_OS_MACOS: info.abi = CEV_TARGET_ABI_MACHO; break;
            case CEV_TARGET_OS_NONE:  info.abi = CEV_TARGET_ABI_NONE; break;
            case CEV_TARGET_OS_UNKNOWN: break;
        }
    }

    *out_info = info;
    return true;
}
