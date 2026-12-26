#if defined(_WIN32)
#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include <windows.h>
#else
#define _POSIX_C_SOURCE 200809L
#include <unistd.h>
#endif

#include "cev_version.h"
#include "driver.h"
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

static bool has_runtime_files(const char *dir) {
    char rt_ll[1024];
    char rt_os[1024];
    int n1 = snprintf(rt_ll, sizeof(rt_ll), "%s/cev_rt.ll", dir);
    int n2 = snprintf(rt_os, sizeof(rt_os), "%s/cev_os.c", dir);
    if (n1 < 0 || (size_t)n1 >= sizeof(rt_ll) || n2 < 0 || (size_t)n2 >= sizeof(rt_os)) {
        return false;
    }
    return cev_proc_file_exists_utf8(rt_ll) && cev_proc_file_exists_utf8(rt_os);
}

static bool get_self_exe_path(const char *argv0, char *out, size_t cap) {
#ifdef _WIN32
    (void)argv0;
    wchar_t wbuf[1024];
    DWORD len = GetModuleFileNameW(NULL, wbuf, 1024);
    if (len == 0 || len >= 1024) {
        return false;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, out, (int)cap, NULL, NULL);
    return n > 0;
#else
    ssize_t len = readlink("/proc/self/exe", out, cap - 1u);
    if (len > 0) {
        out[len] = '\0';
        return true;
    }
    if (argv0 != NULL && argv0[0] != '\0') {
        int n = snprintf(out, cap, "%s", argv0);
        return n > 0 && (size_t)n < cap;
    }
    return false;
#endif
}

static bool strip_last_sep(char *path) {
    size_t len = strlen(path);
    while (len > 0u && (path[len - 1u] == '/' || path[len - 1u] == '\\')) {
        path[--len] = '\0';
    }
    while (len > 0u) {
        if (path[len - 1u] == '/' || path[len - 1u] == '\\') {
            path[len - 1u] = '\0';
            return true;
        }
        len--;
    }
    return false;
}

static bool resolve_runtime_dir(const char *override,
                                const char *argv0,
                                char *out,
                                size_t cap) {
    if (override != NULL && override[0] != '\0') {
        if (has_runtime_files(override)) {
            int n = snprintf(out, cap, "%s", override);
            return n > 0 && (size_t)n < cap;
        }
        fprintf(stderr, "cevc: runtime files (cev_rt.ll, cev_os.c) not found in '%s'\n", override);
        return false;
    }

    const char *env_rt = getenv("CEV_RUNTIME_DIR");
    if (env_rt != NULL && env_rt[0] != '\0' && has_runtime_files(env_rt)) {
        int n = snprintf(out, cap, "%s", env_rt);
        return n > 0 && (size_t)n < cap;
    }

    if (has_runtime_files("runtime")) {
        int n = snprintf(out, cap, "runtime");
        return n > 0 && (size_t)n < cap;
    }

    char probe[1024];
    if (get_self_exe_path(argv0, probe, sizeof(probe))) {
        for (int depth = 0; depth < 5; depth++) {
            if (!strip_last_sep(probe)) {
                break;
            }
            char cand[1024];
            int n = snprintf(cand, sizeof(cand), "%s/runtime", probe);
            if (n > 0 && (size_t)n < sizeof(cand) && has_runtime_files(cand)) {
                int m = snprintf(out, cap, "%s", cand);
                return m > 0 && (size_t)m < cap;
            }
        }
    }

    fprintf(stderr,
            "cevc: failed to locate runtime/ (pass --runtime-dir or set CEV_RUNTIME_DIR)\n");
    return false;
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
    FILE *fp = fopen(hdr_path, "rb");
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
    FILE *fp = fopen(probe_ll, "wb");
    if (fp == NULL) return;
    static const char k_probe_ir[] =
        "define preserve_nonecc void @__cev_llvm_probe(ptr %p) {\n"
        "entry:\n"
        "  ret void\n"
        "}\n";
    bool wrote = fwrite(k_probe_ir, 1u, sizeof(k_probe_ir) - 1u, fp) == sizeof(k_probe_ir) - 1u;
    fclose(fp);
    if (!wrote) {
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

static bool compile_ll_obj(const char *cc,
                           const char *target_triple,
                           const char *ll_path,
                           const char *obj_path,
                           const char *opt_flag,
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

static bool write_rt_ll_nostats(const char *src_path, const char *dst_path) {
    FILE *in = fopen(src_path, "rb");
    if (in == NULL) {
        fprintf(stderr, "cevc: failed to open runtime IR '%s'\n", src_path);
        return false;
    }
    if (fseek(in, 0, SEEK_END) != 0) {
        fclose(in);
        return false;
    }
    long sz = ftell(in);
    if (sz < 0 || fseek(in, 0, SEEK_SET) != 0) {
        fclose(in);
        return false;
    }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (buf == NULL) {
        fclose(in);
        return false;
    }
    size_t rd = fread(buf, 1u, (size_t)sz, in);
    fclose(in);
    buf[rd] = '\0';

    static const char k_needle[] = "@cev_rt_stats_compiled = internal constant i1 true";
    static const char k_repl[] = "@cev_rt_stats_compiled = internal constant i1 false";
    char *hit = strstr(buf, k_needle);
    if (hit == NULL) {
        free(buf);
        fprintf(stderr, "cevc: stats toggle marker not found in '%s'\n", src_path);
        return false;
    }

    FILE *out = fopen(dst_path, "wb");
    if (out == NULL) {
        free(buf);
        fprintf(stderr, "cevc: failed to write temporary runtime IR '%s'\n", dst_path);
        return false;
    }
    size_t prefix = (size_t)(hit - buf);
    size_t suffix_off = prefix + sizeof(k_needle) - 1u;
    size_t suffix_len = rd - suffix_off;
    bool ok = (fwrite(buf, 1u, prefix, out) == prefix) &&
              (fwrite(k_repl, 1u, sizeof(k_repl) - 1u, out) == sizeof(k_repl) - 1u) &&
              (fwrite(buf + suffix_off, 1u, suffix_len, out) == suffix_len);
    fclose(out);
    free(buf);
    return ok;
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

static bool compile_rt_os_obj(const char *cc,
                              const char *target_triple,
                              const char *rt_dir,
                              const char *os_c_path,
                              const char *obj_path,
                              const char *rt_opt_flag,
                              CevRtBackend rt_backend,
                              CevIoEngine io_engine,
                              bool rt_stats_enabled) {
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-std=c11");
    (void)cev_argv_push(&argv, rt_opt_flag);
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
                          const char *extra_flag) {
    CevArgv argv;
    cev_argv_init(&argv);
    (void)cev_argv_push_cc_spec(&argv, cc);
    if (target_triple != NULL && target_triple[0] != '\0') {
        (void)cev_argv_push_join(&argv, "--target=", target_triple);
    }
    (void)cev_argv_push(&argv, "-c");
    (void)cev_argv_push(&argv, "-std=c11");
    (void)cev_argv_push(&argv, opt_flag);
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

bool cev_driver_compile_ll(const char *ll_path,
                           const char *exe_path,
                           const char *cc_override,
                           const char *target_triple,
                           const char *runtime_dir_override,
                           const char *argv0,
                           CevOptMode opt_mode,
                           CevRtBackend rt_backend,
                           CevIoEngine io_engine,
                           bool rt_stats_enabled,
                           bool link_libc,
                           bool disable_lld,
                           bool disable_compiler_rt,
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

    if (extra_c_count > 16u) {
        fprintf(stderr, "cevc: too many '--c-src' inputs (max 16)\n");
        return false;
    }

    const char *cc = resolve_compiler(cc_override, true);
    if (cc == NULL) {
        fprintf(stderr,
                "cevc: no LLVM IR compiler found (set --cc, CC env var, or add clang/zig to PATH)\n");
        return false;
    }

    char rt_dir[1024];
    if (!resolve_runtime_dir(runtime_dir_override, argv0, rt_dir, sizeof(rt_dir))) {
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

    char rt_ll[1088];
    char rt_os[1088];
    char rt_alloc[1088];
    int n1 = snprintf(rt_ll, sizeof(rt_ll), "%s/cev_rt.ll", rt_dir);
    int n2 = snprintf(rt_os, sizeof(rt_os), "%s/cev_os.c", rt_dir);
    int n2b = snprintf(rt_alloc, sizeof(rt_alloc), "%s/cev_alloc.c", rt_dir);
    if (n1 < 0 || (size_t)n1 >= sizeof(rt_ll) ||
        n2 < 0 || (size_t)n2 >= sizeof(rt_os) ||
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
    const char *extra_objs[16];
    size_t built_extras = 0u;

    const char *rt_ll_input = rt_ll;
    if (!rt_stats_enabled) {
        const char *rt_ll_tmp = cev_temp_dir_add_file(td, "rt_nostats.ll");
        if (rt_ll_tmp == NULL || !write_rt_ll_nostats(rt_ll, rt_ll_tmp)) {
            if (owns_td) cev_temp_dir_cleanup(&local_td);
            return false;
        }
        rt_ll_input = rt_ll_tmp;
    }

    bool ok = compile_ll_obj(cc, target_triple, ll_path, obj_prog, opt_flag, td) &&
              compile_ll_obj(cc, target_triple, rt_ll_input, obj_rt, rt_opt_flag, td) &&
              compile_rt_os_obj(cc, target_triple, rt_dir, rt_os, obj_os, rt_opt_flag, rt_backend, io_engine, rt_stats_enabled);

    if (ok) {
#ifdef _WIN32
        const char *alloc_extra = link_libc ? "-D_DLL" : "-fno-builtin";
#else
        const char *alloc_extra = NULL;
#endif
        ok = compile_c_obj(cc, target_triple, rt_alloc, obj_alloc, rt_opt_flag, rt_dir, alloc_extra);
    }

#ifdef _WIN32
    char rt_nostdlib[1088];
    const char *obj_nostdlib = NULL;
    bool has_obj_nostdlib = false;
    if (ok && !link_libc) {
        int nn1 = snprintf(rt_nostdlib, sizeof(rt_nostdlib), "%s/cev_win_nostdlib.c", rt_dir);
        obj_nostdlib = cev_temp_dir_add_file(td, "nostdlib.o");
        if (nn1 < 0 || (size_t)nn1 >= sizeof(rt_nostdlib) || obj_nostdlib == NULL) {
            fprintf(stderr, "cevc: path too long\n");
            ok = false;
        } else {
            ok = compile_c_obj(cc, target_triple, rt_nostdlib, obj_nostdlib, rt_opt_flag, NULL, "-fno-builtin");
            if (ok) {
                has_obj_nostdlib = true;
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
        ok = compile_c_obj(cc, target_triple, extra_c_srcs[i], extra_objs[i], opt_flag, NULL, c_extra_flags);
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
        }
#else
        (void)cev_argv_push(&argv, opt_flag);
#if defined(__linux__)
        append_linux_llvm_link_flags(cc, disable_lld, disable_compiler_rt, &argv);
#else
        (void)disable_lld;
        (void)disable_compiler_rt;
#endif
#endif
        (void)cev_argv_push(&argv, obj_prog);
        (void)cev_argv_push(&argv, obj_rt);
        (void)cev_argv_push(&argv, obj_os);
        (void)cev_argv_push(&argv, obj_alloc);
#ifdef _WIN32
        if (has_obj_nostdlib) {
            (void)cev_argv_push(&argv, obj_nostdlib);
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
