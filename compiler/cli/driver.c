#if defined(_WIN32)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#else
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#include <unistd.h>
#endif

#include "cache.h"
#include "cev_version.h"
#include "driver.h"
#include "paths.h"
#include "proc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool run_cc_quiet_probe(const char *cc) {
    CevArgv argv;
    cev_argv_init(&argv);
    if (!cev_argv_push_cc_spec(&argv, cc) || !cev_argv_push(&argv, "--version")) {
        cev_argv_free(&argv);
        return false;
    }
    CevProcOpts opts = { .quiet = true };
    bool ok = cev_proc_run(&argv, &opts);
    cev_argv_free(&argv);
    return ok;
}

static bool env_cc_supports_llvm_ir(const char *spec) {
    if (spec == NULL) return false;
    CevArgv toks;
    cev_argv_init(&toks);
    if (!cev_argv_push_cc_spec(&toks, spec)) {
        cev_argv_free(&toks);
        return false;
    }
    bool supported = false;
    for (size_t idx = 0u; idx < toks.count && idx < 3u; idx++) {
        const char *tok = toks.items[idx];
        const char *base = tok;
        for (const char *p = tok; *p != '\0'; p++) {
            if (*p == '/' || *p == '\\') base = p + 1;
        }
        size_t blen = strlen(base);
        if (blen >= 4u &&
            base[blen - 4u] == '.' &&
            (base[blen - 3u] == 'e' || base[blen - 3u] == 'E') &&
            (base[blen - 2u] == 'x' || base[blen - 2u] == 'X') &&
            (base[blen - 1u] == 'e' || base[blen - 1u] == 'E')) {
            blen -= 4u;
        }
        /* Unwrap common compiler launcher wrappers. */
        if ((blen == 6u && memcmp(base, "ccache", 6u) == 0) ||
            (blen == 7u && memcmp(base, "sccache", 7u) == 0) ||
            (blen == 6u && memcmp(base, "distcc", 6u) == 0)) {
            continue;
        }
        if (blen == 5u && memcmp(base, "clang", 5u) == 0) {
            supported = true;
            break;
        }
        if (blen > 6u && memcmp(base, "clang-", 6u) == 0) {
            bool all_digits = true;
            for (size_t i = 6u; i < blen; i++) {
                if (base[i] < '0' || base[i] > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) {
                supported = true;
                break;
            }
        }
        if (blen == 3u && memcmp(base, "zig", 3u) == 0) {
            if (idx + 1u < toks.count && strcmp(toks.items[idx + 1u], "cc") == 0) {
                supported = true;
            }
            break;
        }
        break;
    }
    cev_argv_free(&toks);
    return supported;
}

static const char *resolve_compiler(const char *cc_override, bool prefer_clang) {
    if (cc_override != NULL && cc_override[0] != '\0') {
        return cc_override;
    }
    const char *env_cc = getenv("CC");
    if (env_cc != NULL && env_cc[0] != '\0') {
        if (!prefer_clang || env_cc_supports_llvm_ir(env_cc)) {
            return env_cc;
        }
    }
    if (prefer_clang) {
        static const char *const ll_candidates[] = {
            "clang",
            "zig cc"
        };
        for (size_t i = 0u; i < sizeof(ll_candidates) / sizeof(ll_candidates[0]); i++) {
            if (run_cc_quiet_probe(ll_candidates[i])) {
                return ll_candidates[i];
            }
        }
        return NULL;
    }
    static const char *const c_candidates[] = {
        "clang",
        "cc",
        "gcc",
        "zig cc"
    };
    for (size_t i = 0u; i < sizeof(c_candidates) / sizeof(c_candidates[0]); i++) {
        if (run_cc_quiet_probe(c_candidates[i])) {
            return c_candidates[i];
        }
    }
    return NULL;
}

static const char *opt_mode_cc_flag(CevOptMode mode) {
    switch (mode) {
    case CEV_OPT_DEBUG: return "-O0";
    case CEV_OPT_RELEASE_SAFE: return "-O2";
    case CEV_OPT_RELEASE_FAST: return "-O3";
    case CEV_OPT_RELEASE_SMALL: return "-Os";
    }
    return "-O0";
}

static bool check_runtime_abi_version(const char *rt_dir) {
    char hdr_path[1088];
    int n = snprintf(hdr_path, sizeof(hdr_path), "%s/cev_rt.h", rt_dir);
    if (n < 0 || (size_t)n >= sizeof(hdr_path)) {
        fprintf(stderr, "cevc: runtime header path too long\n");
        return false;
    }
    FILE *fp = cev_proc_fopen_utf8(hdr_path, "rb");
    if (fp == NULL) {
        fprintf(stderr,
                "cevc: failed to open '%s' for runtime ABI handshake (expected ABI v%u)\n",
                hdr_path, (unsigned)CEV_RT_ABI_VERSION);
        return false;
    }
    char line[512];
    bool found = false;
    unsigned long parsed_ver = 0ul;
    while (fgets(line, sizeof(line), fp) != NULL) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p != '#') continue;
        p++;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "define", 6u) != 0) continue;
        p += 6u;
        if (*p != ' ' && *p != '\t') continue;
        while (*p == ' ' || *p == '\t') p++;
        static const char k_sym[] = "CEV_RT_ABI_VERSION";
        size_t slen = sizeof(k_sym) - 1u;
        if (strncmp(p, k_sym, slen) != 0) continue;
        p += slen;
        if (*p != ' ' && *p != '\t') continue;
        while (*p == ' ' || *p == '\t') p++;
        if (*p < '0' || *p > '9') continue;
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        if (end != p) {
            if (*end == 'u' || *end == 'U') end++;
            if (*end == '\0' || *end == ' ' || *end == '\t' ||
                *end == '\r' || *end == '\n' || *end == '/') {
                parsed_ver = v;
                found = true;
                break;
            }
        }
    }
    fclose(fp);
    if (!found) {
        fprintf(stderr,
                "cevc: runtime ABI version marker 'CEV_RT_ABI_VERSION' not found in '%s' (expected ABI v%u)\n",
                hdr_path, (unsigned)CEV_RT_ABI_VERSION);
        return false;
    }
    if (parsed_ver != (unsigned long)CEV_RT_ABI_VERSION) {
        fprintf(stderr,
                "cevc: runtime ABI mismatch: cevc %s expects runtime ABI v%u, but '%s' provides ABI v%lu\n",
                CEV_VERSION_STR, (unsigned)CEV_RT_ABI_VERSION, hdr_path, parsed_ver);
        return false;
    }
    return true;
}

/* On-failure capability probe: zero overhead on the happy path, no version-string guessing. */
static void diagnose_llvm_capability_on_failure(const char *cc,
                                                const char *target_triple,
                                                CevTempDir *td) {
    if (cc == NULL || td == NULL || !td->active) return;
    const char *probe_ll = cev_temp_dir_add_file(td, "llvm_probe.ll");
    const char *probe_obj = cev_temp_dir_add_file(td, "llvm_probe.o");
    if (probe_ll == NULL || probe_obj == NULL) {
        return;
    }
    static const char k_probe_ir[] =
        "define preserve_nonecc void @__cev_llvm_probe(ptr %p) {\n"
        "entry:\n"
        "  ret void\n"
        "}\n";
    if (!cev_proc_write_file_utf8(probe_ll, k_probe_ir, sizeof(k_probe_ir) - 1u)) {
        return;
    }

    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-Wno-override-module");
    (void)cev_argv_push(&argv, probe_ll);
    (void)cev_argv_push(&argv, "-o");
    (void)cev_argv_push(&argv, probe_obj);

    CevProcOpts opts = { .quiet = true };
    bool supported = !argv.oom && cev_proc_run(&argv, &opts);
    cev_argv_free(&argv);
    if (!supported) {
        fprintf(stderr,
                "cevc: backend compiler '%s' failed the minimal LLVM %u+ IR probe (preserve_nonecc + opaque ptr)\n"
                "cevc: verify '%s' is usable and provides LLVM/Clang %u+ (on macOS: 'brew install llvm' and pass --cc)\n",
                cc, (unsigned)CEV_LLVM_MIN_MAJOR, cc, (unsigned)CEV_LLVM_MIN_MAJOR);
    }
}

static void append_sanitize_flags(CevArgv *argv, const char *sanitize_spec, bool for_compile);

static bool compile_ll_obj(const char *cc,
                           const char *target_triple,
                           const char *ll_path,
                           const char *obj_path,
                           const char *opt_flag,
                           const char *sanitize_spec,
                           CevTempDir *td) {
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-Wno-override-module");
    (void)cev_argv_push(&argv, opt_flag);
    append_sanitize_flags(&argv, sanitize_spec, true);
    (void)cev_argv_push(&argv, ll_path);
    (void)cev_argv_push(&argv, "-o");
    (void)cev_argv_push(&argv, obj_path);
    if (argv.oom) {
        cev_argv_free(&argv);
        fprintf(stderr, "cevc: out of memory building compiler argv\n");
        return false;
    }
    bool ok = cev_proc_run(&argv, NULL);
    cev_argv_free(&argv);
    if (!ok) {
        diagnose_llvm_capability_on_failure(cc, target_triple, td);
        return false;
    }
    return true;
}

static const char *rt_opt_cc_flag(CevOptMode opt_mode) {
    switch (opt_mode) {
        case CEV_OPT_RELEASE_FAST:
            return "-O3";
        case CEV_OPT_RELEASE_SMALL:
            return "-Os";
        case CEV_OPT_DEBUG:
        case CEV_OPT_RELEASE_SAFE:
        default:
            return "-O2";
    }
}

static const char *rt_backend_define_flag(CevRtBackend rt_backend) {
    switch (rt_backend) {
        case CEV_RT_BACKEND_POSIX: return "-DCEV_RT_BACKEND=CEV_RT_BACKEND_POSIX";
        case CEV_RT_BACKEND_WIN32: return "-DCEV_RT_BACKEND=CEV_RT_BACKEND_WIN32";
        case CEV_RT_BACKEND_AUTO:
        default: return "-DCEV_RT_BACKEND=CEV_RT_BACKEND_AUTO";
    }
}

static const char *io_engine_define_flag(CevIoEngine io_engine) {
    switch (io_engine) {
        case CEV_IO_ENGINE_IO_URING: return "-DCEV_IO_ENGINE=CEV_IO_ENGINE_IO_URING";
        case CEV_IO_ENGINE_IOCP: return "-DCEV_IO_ENGINE=CEV_IO_ENGINE_IOCP";
        case CEV_IO_ENGINE_OFFLOAD: return "-DCEV_IO_ENGINE=CEV_IO_ENGINE_OFFLOAD";
        case CEV_IO_ENGINE_AUTO:
        default: return "-DCEV_IO_ENGINE=CEV_IO_ENGINE_AUTO";
    }
}

static void append_sanitize_flags(CevArgv *argv, const char *sanitize_spec, bool for_compile) {
    if (sanitize_spec == NULL || sanitize_spec[0] == '\0') {
        return;
    }
    (void)cev_argv_push_join(argv, "-fsanitize=", sanitize_spec);
    if (for_compile) {
        (void)cev_argv_push(argv, "-fno-omit-frame-pointer");
        (void)cev_argv_push(argv, "-fno-sanitize-recover=all");
    }
}

static bool compile_rt_core_obj(const char *cc,
                                const char *target_triple,
                                const char *rt_dir,
                                const char *rt_c_path,
                                const char *obj_path,
                                const char *rt_opt_flag,
                                bool rt_stats_enabled,
                                bool rt_debug_checks,
                                const char *extra_flag,
                                const char *sanitize_spec) {
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-std=c11");
    (void)cev_argv_push(&argv, rt_opt_flag);
    append_sanitize_flags(&argv, sanitize_spec, true);
    (void)cev_argv_push(&argv, rt_stats_enabled ? "-DCEV_RT_STATS=1" : "-DCEV_RT_STATS=0");
    (void)cev_argv_push(&argv, rt_debug_checks ? "-DCEV_RT_DEBUG_CHECKS=1" : "-DCEV_RT_DEBUG_CHECKS=0");
    (void)cev_argv_push_join(&argv, "-I", rt_dir);
    if (extra_flag != NULL && extra_flag[0] != '\0') {
        (void)cev_argv_push(&argv, extra_flag);
    }
    (void)cev_argv_push(&argv, rt_c_path);
    (void)cev_argv_push(&argv, "-o");
    (void)cev_argv_push(&argv, obj_path);
    if (argv.oom) {
        cev_argv_free(&argv);
        fprintf(stderr, "cevc: out of memory building compiler argv\n");
        return false;
    }
    bool ok = cev_proc_run(&argv, NULL);
    cev_argv_free(&argv);
    return ok;
}

static bool compile_rt_os_obj(const char *cc,
                              const char *target_triple,
                              const char *rt_dir,
                              const char *os_c_path,
                              const char *obj_path,
                              const char *rt_opt_flag,
                              CevRtBackend rt_backend,
                              CevIoEngine io_engine,
                              bool rt_stats_enabled,
                              const char *sanitize_spec) {
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-std=c11");
    (void)cev_argv_push(&argv, rt_opt_flag);
    append_sanitize_flags(&argv, sanitize_spec, true);
    (void)cev_argv_push(&argv, rt_stats_enabled ? "-DCEV_RT_STATS=1" : "-DCEV_RT_STATS=0");
    (void)cev_argv_push(&argv, rt_backend_define_flag(rt_backend));
    (void)cev_argv_push(&argv, io_engine_define_flag(io_engine));
    (void)cev_argv_push_join(&argv, "-I", rt_dir);
    (void)cev_argv_push(&argv, os_c_path);
    (void)cev_argv_push(&argv, "-o");
    (void)cev_argv_push(&argv, obj_path);
    if (argv.oom) {
        cev_argv_free(&argv);
        fprintf(stderr, "cevc: out of memory building compiler argv\n");
        return false;
    }
    bool ok = cev_proc_run(&argv, NULL);
    cev_argv_free(&argv);
    return ok;
}

static bool compile_c_obj(const char *cc,
                          const char *target_triple,
                          const char *c_path,
                          const char *obj_path,
                          const char *opt_flag,
                          const char *include_dir,
                          const char *extra_flag,
                          const char *sanitize_spec) {
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-std=c11");
    (void)cev_argv_push(&argv, opt_flag);
    append_sanitize_flags(&argv, sanitize_spec, true);
    if (include_dir != NULL && include_dir[0] != '\0') {
        (void)cev_argv_push_join(&argv, "-I", include_dir);
    }
    if (extra_flag != NULL && extra_flag[0] != '\0') {
        (void)cev_argv_push(&argv, extra_flag);
    }
    (void)cev_argv_push(&argv, c_path);
    (void)cev_argv_push(&argv, "-o");
    (void)cev_argv_push(&argv, obj_path);
    if (argv.oom) {
        cev_argv_free(&argv);
        fprintf(stderr, "cevc: out of memory building compiler argv\n");
        return false;
    }
    bool ok = cev_proc_run(&argv, NULL);
    cev_argv_free(&argv);
    return ok;
}

#if defined(__linux__)
static bool linux_is_zig_cc(const char *cc) {
    if (cc == NULL) return false;
    CevArgv toks;
    cev_argv_init(&toks);
    if (!cev_argv_push_cc_spec(&toks, cc) || toks.count < 2u) {
        cev_argv_free(&toks);
        return false;
    }
    const char *base = toks.items[0];
    for (const char *q = toks.items[0]; *q != '\0'; q++) {
        if (*q == '/') base = q + 1;
    }
    bool ok = (strcmp(base, "zig") == 0 && strcmp(toks.items[1], "cc") == 0);
    cev_argv_free(&toks);
    return ok;
}

static bool linux_has_lld(const char *cc) {
    if (cc != NULL) {
        CevArgv toks;
        cev_argv_init(&toks);
        if (cev_argv_push_cc_spec(&toks, cc) && toks.count > 0u) {
            const char *exe = toks.items[0];
            const char *slash = strrchr(exe, '/');
            if (slash != NULL) {
                size_t dir_len = (size_t)(slash - exe);
                char *cand = (char *)malloc(dir_len + 8u);
                if (cand != NULL) {
                    memcpy(cand, exe, dir_len);
                    memcpy(cand + dir_len, "/ld.lld", 8u);
                    bool found = (access(cand, X_OK) == 0);
                    free(cand);
                    if (found) {
                        cev_argv_free(&toks);
                        return true;
                    }
                }
            }
        }
        cev_argv_free(&toks);
    }
    CevArgv probe;
    cev_argv_init(&probe);
    (void)cev_argv_push(&probe, "ld.lld");
    (void)cev_argv_push(&probe, "--version");
    CevProcOpts opts = { .quiet = true };
    bool ok = !probe.oom && cev_proc_run(&probe, &opts);
    cev_argv_free(&probe);
    return ok;
}

static bool linux_has_compiler_rt(const char *cc) {
    if (cc == NULL) return false;
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    (void)cev_argv_push(&argv, "--rtlib=compiler-rt");
    (void)cev_argv_push(&argv, "--print-libgcc-file-name");
    char path[1024];
    bool ran = !argv.oom && cev_proc_capture_stdout(&argv, path, sizeof(path));
    cev_argv_free(&argv);
    if (!ran) {
        return false;
    }
    /* Keep only the first line of output. */
    char *nl = strpbrk(path, "\r\n");
    if (nl != NULL) {
        *nl = '\0';
    }
    return path[0] != '\0' && strstr(path, "clang_rt") != NULL && access(path, R_OK) == 0;
}

static void append_linux_llvm_link_flags(const char *cc,
                                         bool disable_lld,
                                         bool disable_compiler_rt,
                                         CevArgv *argv) {
    if (linux_is_zig_cc(cc)) {
        return;
    }
    if (!disable_lld && linux_has_lld(cc)) {
        (void)cev_argv_push(argv, "-fuse-ld=lld");
    }
    if (!disable_compiler_rt && linux_has_compiler_rt(cc)) {
        (void)cev_argv_push(argv, "--rtlib=compiler-rt");
        (void)cev_argv_push(argv, "--unwindlib=none");
    }
}
#endif

static char *resolve_cc_exe_canonical_alloc(const char *cc_spec) {
    if (cc_spec == NULL || cc_spec[0] == '\0') return NULL;
    CevArgv toks;
    cev_argv_init(&toks);
    if (!cev_argv_push_cc_spec(&toks, cc_spec) || toks.count == 0u) {
        cev_argv_free(&toks);
        return NULL;
    }

    const char *exe_tok = toks.items[0];
    for (size_t i = 0u; i < toks.count && i < 3u; i++) {
        const char *t = toks.items[i];
        const char *base = t;
        for (const char *p = t; *p != '\0'; p++) {
            if (*p == '/' || *p == '\\') base = p + 1;
        }
        size_t blen = strlen(base);
        if (blen >= 4u && base[blen - 4u] == '.' &&
            (base[blen - 3u] == 'e' || base[blen - 3u] == 'E') &&
            (base[blen - 2u] == 'x' || base[blen - 2u] == 'X') &&
            (base[blen - 1u] == 'e' || base[blen - 1u] == 'E')) {
            blen -= 4u;
        }
        if ((blen == 6u && memcmp(base, "ccache", 6u) == 0) ||
            (blen == 7u && memcmp(base, "sccache", 7u) == 0) ||
            (blen == 6u && memcmp(base, "distcc", 6u) == 0)) {
            continue;
        }
        exe_tok = t;
        break;
    }

    char *resolved = NULL;
#if defined(_WIN32)
    int wlen = MultiByteToWideChar(CP_UTF8, 0, exe_tok, -1, NULL, 0);
    if (wlen > 0) {
        wchar_t *wexe = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
        if (wexe != NULL) {
            if (MultiByteToWideChar(CP_UTF8, 0, exe_tok, -1, wexe, wlen) > 0) {
                wchar_t wfound[4096];
                DWORD got = SearchPathW(NULL, wexe, L".exe", 4096u, wfound, NULL);
                const wchar_t *src_w = (got > 0u && got < 4096u) ? wfound : wexe;
                wchar_t wfull[4096];
                DWORD flen = GetFullPathNameW(src_w, 4096u, wfull, NULL);
                if (flen > 0u && flen < 4096u) {
                    int ulen = WideCharToMultiByte(CP_UTF8, 0, wfull, -1, NULL, 0, NULL, NULL);
                    if (ulen > 0) {
                        resolved = (char *)malloc((size_t)ulen);
                        if (resolved != NULL &&
                            WideCharToMultiByte(CP_UTF8, 0, wfull, -1, resolved, ulen, NULL, NULL) <= 0) {
                            free(resolved);
                            resolved = NULL;
                        }
                    }
                }
            }
            free(wexe);
        }
    }
#else
    if (strchr(exe_tok, '/') != NULL) {
        resolved = realpath(exe_tok, NULL);
    } else {
        const char *path_env = getenv("PATH");
        if (path_env != NULL) {
            const char *p = path_env;
            size_t elen = strlen(exe_tok);
            while (*p != '\0' && resolved == NULL) {
                const char *colon = strchr(p, ':');
                size_t dlen = (colon != NULL) ? (size_t)(colon - p) : strlen(p);
                size_t need = (dlen == 0u ? 1u : dlen) + 1u + elen + 1u;
                char *cand = (char *)malloc(need);
                if (cand != NULL) {
                    if (dlen == 0u) {
                        cand[0] = '.';
                        cand[1] = '/';
                        memcpy(cand + 2u, exe_tok, elen + 1u);
                    } else {
                        memcpy(cand, p, dlen);
                        cand[dlen] = '/';
                        memcpy(cand + dlen + 1u, exe_tok, elen + 1u);
                    }
                    if (access(cand, X_OK) == 0) {
                        resolved = realpath(cand, NULL);
                    }
                    free(cand);
                }
                if (colon == NULL) break;
                p = colon + 1;
            }
        }
    }
#endif
    if (resolved == NULL) {
        size_t n = strlen(exe_tok);
        resolved = (char *)malloc(n + 1u);
        if (resolved != NULL) {
            memcpy(resolved, exe_tok, n + 1u);
        }
    }
    cev_argv_free(&toks);
    return resolved;
}

static bool capture_cc_flag_output(const char *cc, const char *flag, char *out, size_t out_cap) {
    CevArgv argv;
    cev_argv_init(&argv);
    if (!cev_argv_push_cc_spec(&argv, cc) || !cev_argv_push(&argv, flag)) {
        cev_argv_free(&argv);
        return false;
    }
    bool ok = cev_proc_capture_stdout(&argv, out, out_cap);
    cev_argv_free(&argv);
    return ok;
}

static bool init_rt_cache_base_hash(CevSha256 *base_sha,
                                    const char *cc,
                                    const char *target_triple,
                                    const char *rt_dir,
                                    const char *rt_opt_flag,
                                    const char *sanitize_spec) {
    char cc_ver[2048];
    if (!capture_cc_flag_output(cc, "--version", cc_ver, sizeof(cc_ver)) || cc_ver[0] == '\0') {
        return false;
    }
    char cc_machine[256];
    if (!capture_cc_flag_output(cc, "-dumpmachine", cc_machine, sizeof(cc_machine))) {
        cc_machine[0] = '\0';
    }
    char *cc_canon = resolve_cc_exe_canonical_alloc(cc);

    cev_sha256_init(base_sha);
    cev_sha256_update_str(base_sha, "cev-rt-obj-v1");
    cev_sha256_update_str(base_sha, CEV_VERSION_STR);
    cev_sha256_update_u64(base_sha, (uint64_t)CEV_RT_ABI_VERSION);
    cev_sha256_update_str(base_sha, cc);
    cev_sha256_update_str(base_sha, cc_canon != NULL ? cc_canon : "");
    cev_sha256_update_str(base_sha, cc_ver);
    cev_sha256_update_str(base_sha, cc_machine);
    cev_sha256_update_str(base_sha, target_triple != NULL ? target_triple : "");
    cev_sha256_update_str(base_sha, rt_opt_flag);
    cev_sha256_update_str(base_sha, sanitize_spec != NULL ? sanitize_spec : "");
    cev_sha256_update_u64(base_sha, (uint64_t)sizeof(void *));
#if defined(_WIN32)
    cev_sha256_update_str(base_sha, "host-win32");
#elif defined(__APPLE__)
    cev_sha256_update_str(base_sha, "host-macos");
#elif defined(__linux__)
    cev_sha256_update_str(base_sha, "host-linux");
#else
    cev_sha256_update_str(base_sha, "host-other");
#endif
    free(cc_canon);

    return cev_sha256_update_dir_headers(base_sha, rt_dir);
}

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
                           CevTempDir *td_in) {
    if (ll_path == NULL || exe_path == NULL) {
        return false;
    }

#if defined(_WIN32)
    if (rt_backend == CEV_RT_BACKEND_POSIX) {
        fprintf(stderr, "cevc: '--runtime=posix' is not supported on Windows targets\n");
        return false;
    }
    if (io_engine == CEV_IO_ENGINE_IO_URING) {
        fprintf(stderr, "cevc: '--io=io_uring' is only supported on Linux targets\n");
        return false;
    }
#else
    if (rt_backend == CEV_RT_BACKEND_WIN32) {
        fprintf(stderr, "cevc: '--runtime=win32' is not supported on Windows targets\n");
        return false;
    }
    if (io_engine == CEV_IO_ENGINE_IOCP) {
        fprintf(stderr, "cevc: '--io=iocp' is only supported on Windows targets\n");
        return false;
    }
#if !defined(__linux__)
    if (io_engine == CEV_IO_ENGINE_IO_URING) {
        fprintf(stderr, "cevc: '--io=io_uring' is only supported on Linux targets\n");
        return false;
    }
#endif
#endif

    const char *cc = resolve_compiler(cc_override, true);
    if (cc == NULL) {
        fprintf(stderr,
                "cevc: no LLVM IR compiler found (set --cc, CC env var, or add clang/zig to PATH)\n");
        return false;
    }

    char rt_dir[1024];
    char rt_err[512];
    if (!cev_paths_resolve_runtime_dir(runtime_dir_override, argv0,
                                       rt_dir, sizeof(rt_dir),
                                       rt_err, sizeof(rt_err))) {
        fprintf(stderr, "cevc: %s\n", rt_err);
        return false;
    }
    if (!check_runtime_abi_version(rt_dir)) {
        return false;
    }

    CevTempDir local_td;
    cev_temp_dir_init(&local_td);
    CevTempDir *td = td_in;
    bool owns_td = false;
    if (td == NULL || !td->active) {
        if (!cev_temp_dir_create(&local_td, "cevc")) {
            fprintf(stderr, "cevc: failed to create temporary build directory\n");
            return false;
        }
        td = &local_td;
        owns_td = true;
    }

    char rt_c[1088];
    char rt_os[1088];
    char rt_os_dir[1088];
    char rt_alloc[1088];
    int n1 = snprintf(rt_c, sizeof(rt_c), "%s/cev_rt.c", rt_dir);
    int n2 = snprintf(rt_os, sizeof(rt_os), "%s/cev_os.c", rt_dir);
    int n2a = snprintf(rt_os_dir, sizeof(rt_os_dir), "%s/os", rt_dir);
    int n2b = snprintf(rt_alloc, sizeof(rt_alloc), "%s/cev_alloc.c", rt_dir);
    if (n1 < 0 || (size_t)n1 >= sizeof(rt_c) ||
        n2 < 0 || (size_t)n2 >= sizeof(rt_os) ||
        n2a < 0 || (size_t)n2a >= sizeof(rt_os_dir) ||
        n2b < 0 || (size_t)n2b >= sizeof(rt_alloc)) {
        fprintf(stderr, "cevc: path too long\n");
        if (owns_td) cev_temp_dir_cleanup(&local_td);
        return false;
    }

    const char *obj_prog = cev_temp_dir_add_file(td, "prog.o");
    const char *obj_rt = cev_temp_dir_add_file(td, "rt.o");
    const char *obj_os = cev_temp_dir_add_file(td, "os.o");
    const char *obj_alloc = cev_temp_dir_add_file(td, "alloc.o");
    if (obj_prog == NULL || obj_rt == NULL || obj_os == NULL || obj_alloc == NULL) {
        fprintf(stderr, "cevc: out of memory allocating temporary paths\n");
        if (owns_td) cev_temp_dir_cleanup(&local_td);
        return false;
    }

    const char *opt_flag = opt_mode_cc_flag(opt_mode);
    const char *rt_opt_flag = rt_opt_cc_flag(opt_mode);
    const char **extra_objs = NULL;
    size_t built_extras = 0u;
    if (extra_c_count > 0u) {
        if (extra_c_srcs == NULL) {
            fprintf(stderr, "cevc: invalid '--c-src' list\n");
            if (owns_td) cev_temp_dir_cleanup(&local_td);
            return false;
        }
        extra_objs = (const char **)calloc(extra_c_count, sizeof(const char *));
        if (extra_objs == NULL) {
            fprintf(stderr, "cevc: out of memory allocating '--c-src' object list\n");
            if (owns_td) cev_temp_dir_cleanup(&local_td);
            return false;
        }
    }

    CevArtifactCache cache;
    cev_cache_init(&cache, cache_dir_override, disable_cache);
    CevSha256 rt_base_sha;
    memset(&rt_base_sha, 0, sizeof(rt_base_sha));
    bool cache_ready = cache.enabled &&
                       init_rt_cache_base_hash(&rt_base_sha, cc, target_triple, rt_dir,
                                               rt_opt_flag, sanitize_spec);

    char cached_rt_path[2200];
    char cached_os_path[2200];
    char cached_alloc_path[2200];
    const char *link_obj_rt = obj_rt;
    const char *link_obj_os = obj_os;
    const char *link_obj_alloc = obj_alloc;

    bool ok = compile_ll_obj(cc, target_triple, ll_path, obj_prog, opt_flag, sanitize_spec, td);

    /* 1. runtime/cev_rt.c -> rt.o (cached under rt-v1) */
    if (ok) {
        bool rt_debug_checks = (opt_mode == CEV_OPT_DEBUG || opt_mode == CEV_OPT_RELEASE_SAFE);
#ifdef _WIN32
        const char *rt_extra = link_libc ? "-D_DLL" : "-fno-builtin";
#else
        const char *rt_extra = NULL;
#endif
        char key_rt[65];
        bool have_key = false;
        bool hit = false;
        if (cache_ready) {
            CevSha256 s = rt_base_sha;
            cev_sha256_update_str(&s, "rt.c");
            cev_sha256_update_str(&s, rt_stats_enabled ? "-DCEV_RT_STATS=1" : "-DCEV_RT_STATS=0");
            cev_sha256_update_str(&s, rt_debug_checks ? "-DCEV_RT_DEBUG_CHECKS=1" : "-DCEV_RT_DEBUG_CHECKS=0");
            cev_sha256_update_str(&s, rt_extra != NULL ? rt_extra : "");
            if (cev_sha256_update_file(&s, rt_c)) {
                cev_sha256_final_hex(&s, key_rt);
                have_key = true;
                if (cev_cache_lookup(&cache, "rt-v1", key_rt, ".o",
                                     cached_rt_path, sizeof(cached_rt_path))) {
                    link_obj_rt = cached_rt_path;
                    hit = true;
                }
            }
        }
        if (!hit) {
            ok = compile_rt_core_obj(cc, target_triple, rt_dir, rt_c, obj_rt,
                                     rt_opt_flag, rt_stats_enabled, rt_debug_checks,
                                     rt_extra, sanitize_spec);
            if (ok && have_key) {
                (void)cev_cache_publish(&cache, "rt-v1", key_rt, ".o", obj_rt);
            }
        }
    }

    /* 2. runtime/cev_os.c -> os.o (cached under rt-v1) */
    if (ok) {
        char key_os[65];
        bool have_key = false;
        bool hit = false;
        if (cache_ready) {
            CevSha256 s = rt_base_sha;
            cev_sha256_update_str(&s, "os.c");
            cev_sha256_update_str(&s, rt_stats_enabled ? "-DCEV_RT_STATS=1" : "-DCEV_RT_STATS=0");
            cev_sha256_update_str(&s, rt_backend_define_flag(rt_backend));
            cev_sha256_update_str(&s, io_engine_define_flag(io_engine));
            if (cev_sha256_update_file(&s, rt_os) &&
                cev_sha256_update_dir_sources(&s, rt_os_dir)) {
                cev_sha256_final_hex(&s, key_os);
                have_key = true;
                if (cev_cache_lookup(&cache, "rt-v1", key_os, ".o",
                                     cached_os_path, sizeof(cached_os_path))) {
                    link_obj_os = cached_os_path;
                    hit = true;
                }
            }
        }
        if (!hit) {
            ok = compile_rt_os_obj(cc, target_triple, rt_dir, rt_os, obj_os,
                                   rt_opt_flag, rt_backend, io_engine, rt_stats_enabled,
                                   sanitize_spec);
            if (ok && have_key) {
                (void)cev_cache_publish(&cache, "rt-v1", key_os, ".o", obj_os);
            }
        }
    }

    /* 3. runtime/cev_alloc.c -> alloc.o (cached under rt-v1) */
    if (ok) {
#ifdef _WIN32
        const char *alloc_extra = link_libc ? "-D_DLL" : "-fno-builtin";
#else
        const char *alloc_extra = NULL;
#endif
        char key_alloc[65];
        bool have_key = false;
        bool hit = false;
        if (cache_ready) {
            CevSha256 s = rt_base_sha;
            cev_sha256_update_str(&s, "alloc.c");
            cev_sha256_update_str(&s, alloc_extra != NULL ? alloc_extra : "");
            if (cev_sha256_update_file(&s, rt_alloc)) {
                cev_sha256_final_hex(&s, key_alloc);
                have_key = true;
                if (cev_cache_lookup(&cache, "rt-v1", key_alloc, ".o",
                                     cached_alloc_path, sizeof(cached_alloc_path))) {
                    link_obj_alloc = cached_alloc_path;
                    hit = true;
                }
            }
        }
        if (!hit) {
            ok = compile_c_obj(cc, target_triple, rt_alloc, obj_alloc, rt_opt_flag, rt_dir,
                               alloc_extra, sanitize_spec);
            if (ok && have_key) {
                (void)cev_cache_publish(&cache, "rt-v1", key_alloc, ".o", obj_alloc);
            }
        }
    }

#ifdef _WIN32
    char rt_nostdlib[1088];
    char cached_nostdlib_path[2200];
    const char *obj_nostdlib = NULL;
    const char *link_obj_nostdlib = NULL;
    bool has_obj_nostdlib = false;
    if (ok && !link_libc) {
        int nn1 = snprintf(rt_nostdlib, sizeof(rt_nostdlib), "%s/cev_win_nostdlib.c", rt_dir);
        obj_nostdlib = cev_temp_dir_add_file(td, "nostdlib.o");
        if (nn1 < 0 || (size_t)nn1 >= sizeof(rt_nostdlib) || obj_nostdlib == NULL) {
            fprintf(stderr, "cevc: path too long\n");
            ok = false;
        } else {
            /*
             * Floor Windows zero-CRT memory primitives to -O2 under ReleaseSmall:
             * -Os degrades memcpy/memmove/memset into 1-byte scalar loops (~20x slower)
             * for ~870 B of .text savings.
             */
            const char *nostdlib_opt_flag =
                (opt_mode == CEV_OPT_RELEASE_SMALL) ? "-O2" : rt_opt_flag;
            char key_ns[65];
            bool have_key = false;
            bool hit = false;
            if (cache_ready) {
                CevSha256 s = rt_base_sha;
                cev_sha256_update_str(&s, "win_nostdlib.c");
                cev_sha256_update_str(&s, nostdlib_opt_flag);
                cev_sha256_update_str(&s, "-fno-builtin");
                if (cev_sha256_update_file(&s, rt_nostdlib)) {
                    cev_sha256_final_hex(&s, key_ns);
                    have_key = true;
                    if (cev_cache_lookup(&cache, "rt-v1", key_ns, ".o",
                                         cached_nostdlib_path, sizeof(cached_nostdlib_path))) {
                        link_obj_nostdlib = cached_nostdlib_path;
                        has_obj_nostdlib = true;
                        hit = true;
                    }
                }
            }
            if (!hit) {
                ok = compile_c_obj(cc, target_triple, rt_nostdlib, obj_nostdlib,
                                   nostdlib_opt_flag, NULL, "-fno-builtin", NULL);
                if (ok) {
                    link_obj_nostdlib = obj_nostdlib;
                    has_obj_nostdlib = true;
                    if (have_key) {
                        (void)cev_cache_publish(&cache, "rt-v1", key_ns, ".o", obj_nostdlib);
                    }
                }
            }
        }
    }
    const char *c_extra_flags = link_libc ? "-D_DLL" : "-fno-builtin";
#else
    (void)link_libc;
    const char *c_extra_flags = NULL;
#endif

    for (size_t i = 0u; ok && i < extra_c_count; i++) {
        char ename[32];
        snprintf(ename, sizeof(ename), "csrc_%zu.o", i);
        extra_objs[i] = cev_temp_dir_add_file(td, ename);
        if (extra_objs[i] == NULL) {
            fprintf(stderr, "cevc: out of memory allocating temporary paths\n");
            ok = false;
            break;
        }
        ok = compile_c_obj(cc, target_triple, extra_c_srcs[i], extra_objs[i], opt_flag, NULL,
                           c_extra_flags, sanitize_spec);
        if (ok) {
            built_extras = i + 1u;
        }
    }

    if (ok) {
        CevArgv argv;
        cev_argv_init(&argv);
        (void)cev_argv_push_cc_spec(&argv, cc);
        if (target_triple != NULL && target_triple[0] != '\0') {
            (void)cev_argv_push_join(&argv, "--target=", target_triple);
        }
#ifdef _WIN32
        (void)disable_lld;
        (void)disable_compiler_rt;
        if (!link_libc) {
            (void)cev_argv_push(&argv, "-nostdlib");
            (void)cev_argv_push(&argv, "-Wl,/entry:cev_win_entry");
            (void)cev_argv_push(&argv, "-Wl,/subsystem:console");
        } else {
            (void)cev_argv_push(&argv, opt_flag);
            append_sanitize_flags(&argv, sanitize_spec, false);
        }
#else
        (void)cev_argv_push(&argv, opt_flag);
        append_sanitize_flags(&argv, sanitize_spec, false);
#if defined(__linux__)
        /* Sanitizer runtimes require _Unwind_Backtrace and cannot be paired with --unwindlib=none. */
        bool skip_compiler_rt = disable_compiler_rt ||
                                (sanitize_spec != NULL && sanitize_spec[0] != '\0');
        append_linux_llvm_link_flags(cc, disable_lld, skip_compiler_rt, &argv);
#else
        (void)disable_lld;
        (void)disable_compiler_rt;
#endif
#endif
        (void)cev_argv_push(&argv, obj_prog);
        (void)cev_argv_push(&argv, link_obj_rt);
        (void)cev_argv_push(&argv, link_obj_os);
        (void)cev_argv_push(&argv, link_obj_alloc);
#ifdef _WIN32
        if (has_obj_nostdlib) {
            (void)cev_argv_push(&argv, link_obj_nostdlib);
        }
#endif
        for (size_t i = 0u; i < built_extras; i++) {
            (void)cev_argv_push(&argv, extra_objs[i]);
        }
#ifdef _WIN32
        if (!link_libc) {
            (void)cev_argv_push(&argv, "-lkernel32");
        } else {
            /* Hybrid CRT: dynamic system UCRT (ucrtbase.dll) + static libvcruntime (zero vcruntime140.dll). */
            (void)cev_argv_push(&argv, "-Wl,/nodefaultlib:libucrt.lib");
            (void)cev_argv_push(&argv, "-lucrt");
        }
#else
        (void)cev_argv_push(&argv, "-pthread");
#endif
        (void)cev_argv_push(&argv, "-o");
        (void)cev_argv_push(&argv, exe_path);
        if (argv.oom) {
            fprintf(stderr, "cevc: out of memory building linker argv\n");
            ok = false;
        } else {
            ok = cev_proc_run(&argv, NULL);
#ifdef _WIN32
            if (!ok && !link_libc) {
                fprintf(stderr,
                        "cevc: hint: pass --link-libc if C code uses the C standard library\n");
            }
#endif
        }
        cev_argv_free(&argv);
    }

    cev_cache_destroy(&cache);
    free((void *)extra_objs);
    if (owns_td) {
        cev_temp_dir_cleanup(&local_td);
    }
    return ok;
}

bool cev_driver_compile_ll_obj(const char *ll_path,
                               const char *obj_path,
                               const char *cc_override,
                               const char *target_triple,
                               CevOptMode opt_mode,
                               bool freestanding,
                               const char *sanitize_spec,
                               CevTempDir *td_in) {
    if (ll_path == NULL || obj_path == NULL) {
        return false;
    }
    const char *cc = resolve_compiler(cc_override, true);
    if (cc == NULL) {
        fprintf(stderr, "cevc: no Clang compiler found for LLVM IR backend (pass --cc clang)\n");
        return false;
    }
    CevTempDir local_td;
    cev_temp_dir_init(&local_td);
    CevTempDir *td = td_in;
    bool owns_td = false;
    if (td == NULL || !td->active) {
        if (cev_temp_dir_create(&local_td, "cevc")) {
            td = &local_td;
            owns_td = true;
        }
    }

    const char *opt_flag = opt_mode_cc_flag(opt_mode);
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-Wno-override-module");
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    if (freestanding) {
        (void)cev_argv_push(&argv, "-ffreestanding");
        (void)cev_argv_push(&argv, "-fno-builtin");
    }
    (void)cev_argv_push(&argv, opt_flag);
    append_sanitize_flags(&argv, sanitize_spec, true);
    (void)cev_argv_push(&argv, ll_path);
    (void)cev_argv_push(&argv, "-o");
    (void)cev_argv_push(&argv, obj_path);
    if (argv.oom) {
        cev_argv_free(&argv);
        fprintf(stderr, "cevc: out of memory building compiler argv\n");
        if (owns_td) cev_temp_dir_cleanup(&local_td);
        return false;
    }
    bool ok = cev_proc_run(&argv, NULL);
    cev_argv_free(&argv);
    if (!ok) {
        diagnose_llvm_capability_on_failure(cc, target_triple, td);
        if (owns_td) cev_temp_dir_cleanup(&local_td);
        return false;
    }
    if (owns_td) {
        cev_temp_dir_cleanup(&local_td);
    }
    return true;
}
