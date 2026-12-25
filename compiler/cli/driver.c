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
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "cev_version.h"
#include "driver.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool run_shell_quiet_probe(const char *cc) {
    char cmd[512];
#ifdef _WIN32
    int n = snprintf(cmd, sizeof(cmd), "%s --version >nul 2>nul", cc);
#else
    int n = snprintf(cmd, sizeof(cmd), "%s --version >/dev/null 2>&1", cc);
#endif
    if (n < 0 || (size_t)n >= sizeof(cmd)) {
        return false;
    }
    return system(cmd) == 0;
}

static const char *next_cc_token(const char *p, const char **out_start, const char **out_end) {
    while (*p == ' ' || *p == '\t') p++;
    if (*p == '\0') {
        *out_start = p;
        *out_end = p;
        return p;
    }
    if (*p == '"' || *p == '\'') {
        char q = *p++;
        *out_start = p;
        while (*p != '\0' && *p != q) p++;
        *out_end = p;
        if (*p == q) p++;
        return p;
    }
    *out_start = p;
    while (*p != '\0' && *p != ' ' && *p != '\t') p++;
    *out_end = p;
    return p;
}

static bool env_cc_supports_llvm_ir(const char *spec) {
    if (spec == NULL) return false;
    const char *cur = spec;
    for (int depth = 0; depth < 3; depth++) {
        const char *tok_start = NULL;
        const char *tok_end = NULL;
        cur = next_cc_token(cur, &tok_start, &tok_end);
        if (tok_start == tok_end) return false;

        const char *base = tok_start;
        for (const char *p = tok_start; p < tok_end; p++) {
            if (*p == '/' || *p == '\\') base = p + 1;
        }
        size_t blen = (size_t)(tok_end - base);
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
            return true;
        }
        if (blen > 6u && memcmp(base, "clang-", 6u) == 0) {
            bool all_digits = true;
            for (size_t i = 6u; i < blen; i++) {
                if (base[i] < '0' || base[i] > '9') {
                    all_digits = false;
                    break;
                }
            }
            if (all_digits) return true;
        }
        if (blen == 3u && memcmp(base, "zig", 3u) == 0) {
            const char *ns = NULL;
            const char *ne = NULL;
            (void)next_cc_token(cur, &ns, &ne);
            if ((size_t)(ne - ns) == 2u && ns[0] == 'c' && ns[1] == 'c') {
                return true;
            }
        }
        return false;
    }
    return false;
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
            if (run_shell_quiet_probe(ll_candidates[i])) {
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
        if (run_shell_quiet_probe(c_candidates[i])) {
            return c_candidates[i];
        }
    }
    return NULL;
}

static bool needs_quoting(const char *s) {
    for (size_t i = 0u; s[i] != '\0'; i++) {
        if (s[i] == ' ' || s[i] == '\t') {
            return true;
        }
    }
    return false;
}

static void append_arg(char *buf, size_t cap, size_t *pos, const char *arg, bool allow_raw_multiword) {
    bool quote = needs_quoting(arg);
    if (allow_raw_multiword && strcmp(arg, "zig cc") == 0) {
        quote = false;
    }
    int n = 0;
    if (quote) {
        n = snprintf(buf + *pos, cap - *pos, "\"%s\"", arg);
    } else {
        n = snprintf(buf + *pos, cap - *pos, "%s", arg);
    }
    if (n > 0 && *pos + (size_t)n < cap) {
        *pos += (size_t)n;
    } else {
        *pos = cap;
    }
}

static void append_raw(char *buf, size_t cap, size_t *pos, const char *s) {
    int n = snprintf(buf + *pos, cap - *pos, "%s", s);
    if (n > 0 && *pos + (size_t)n < cap) {
        *pos += (size_t)n;
    } else {
        *pos = cap;
    }
}

static bool run_cmd_line(const char *inner) {
#ifdef _WIN32
    char cmd[4120];
    if (strchr(inner, '"') != NULL) {
        int n = snprintf(cmd, sizeof(cmd), "\"%s\"", inner);
        if (n < 0 || (size_t)n >= sizeof(cmd)) {
            fprintf(stderr, "cevc: compiler command line too long\n");
            return false;
        }
        return system(cmd) == 0;
    }
#endif
    return system(inner) == 0;
}

static bool file_exists_utf8(const char *path) {
#ifdef _WIN32
    wchar_t wpath[1024];
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024);
    if (n <= 0) {
        return false;
    }
    DWORD attr = GetFileAttributesW(wpath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

static bool has_runtime_files(const char *dir) {
    char rt_ll[1024];
    char rt_os[1024];
    int n1 = snprintf(rt_ll, sizeof(rt_ll), "%s/cev_rt.ll", dir);
    int n2 = snprintf(rt_os, sizeof(rt_os), "%s/cev_os.c", dir);
    if (n1 < 0 || (size_t)n1 >= sizeof(rt_ll) || n2 < 0 || (size_t)n2 >= sizeof(rt_os)) {
        return false;
    }
    return file_exists_utf8(rt_ll) && file_exists_utf8(rt_os);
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
                                                const char *tmp_base) {
    if (cc == NULL || tmp_base == NULL) return;
    char probe_ll[1120];
    char probe_obj[1120];
    int n1 = snprintf(probe_ll, sizeof(probe_ll), "%s.cev_probe.ll", tmp_base);
    int n2 = snprintf(probe_obj, sizeof(probe_obj), "%s.cev_probe.o", tmp_base);
    if (n1 < 0 || (size_t)n1 >= sizeof(probe_ll) ||
        n2 < 0 || (size_t)n2 >= sizeof(probe_obj)) {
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
        remove(probe_ll);
        return;
    }

    char inner[4096];
    size_t pos = 0u;
    inner[0] = '\0';
    append_arg(inner, sizeof(inner), &pos, cc, true);
    if (target_triple != NULL && target_triple[0] != '\0') {
        append_raw(inner, sizeof(inner), &pos, " --target=");
        append_arg(inner, sizeof(inner), &pos, target_triple, false);
    }
    append_raw(inner, sizeof(inner), &pos, " -c -Wno-override-module ");
    append_arg(inner, sizeof(inner), &pos, probe_ll, false);
    append_raw(inner, sizeof(inner), &pos, " -o ");
    append_arg(inner, sizeof(inner), &pos, probe_obj, false);
#ifdef _WIN32
    append_raw(inner, sizeof(inner), &pos, " >nul 2>nul");
#else
    append_raw(inner, sizeof(inner), &pos, " >/dev/null 2>&1");
#endif
    bool supported = (pos < sizeof(inner)) && run_cmd_line(inner);
    remove(probe_ll);
    remove(probe_obj);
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
                           const char *opt_flag) {
    char inner[4096];
    size_t pos = 0u;
    inner[0] = '\0';
    append_arg(inner, sizeof(inner), &pos, cc, true);
    if (target_triple != NULL && target_triple[0] != '\0') {
        append_raw(inner, sizeof(inner), &pos, " --target=");
        append_arg(inner, sizeof(inner), &pos, target_triple, false);
    }
    append_raw(inner, sizeof(inner), &pos, " -c -Wno-override-module ");
    append_raw(inner, sizeof(inner), &pos, opt_flag);
    append_raw(inner, sizeof(inner), &pos, " ");
    append_arg(inner, sizeof(inner), &pos, ll_path, false);
    append_raw(inner, sizeof(inner), &pos, " -o ");
    append_arg(inner, sizeof(inner), &pos, obj_path, false);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    if (!run_cmd_line(inner)) {
        diagnose_llvm_capability_on_failure(cc, target_triple, obj_path);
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
        case CEV_RT_BACKEND_POSIX: return " -DCEV_RT_BACKEND=CEV_RT_BACKEND_POSIX ";
        case CEV_RT_BACKEND_WIN32: return " -DCEV_RT_BACKEND=CEV_RT_BACKEND_WIN32 ";
        case CEV_RT_BACKEND_AUTO:
        default: return " -DCEV_RT_BACKEND=CEV_RT_BACKEND_AUTO ";
    }
}

static const char *io_engine_define_flag(CevIoEngine io_engine) {
    switch (io_engine) {
        case CEV_IO_ENGINE_IO_URING: return " -DCEV_IO_ENGINE=CEV_IO_ENGINE_IO_URING ";
        case CEV_IO_ENGINE_IOCP: return " -DCEV_IO_ENGINE=CEV_IO_ENGINE_IOCP ";
        case CEV_IO_ENGINE_OFFLOAD: return " -DCEV_IO_ENGINE=CEV_IO_ENGINE_OFFLOAD ";
        case CEV_IO_ENGINE_AUTO:
        default: return " -DCEV_IO_ENGINE=CEV_IO_ENGINE_AUTO ";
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
    char inner[4096];
    char inc_flag[1056];
    int inc_n = snprintf(inc_flag, sizeof(inc_flag), "-I%s", rt_dir);
    if (inc_n < 0 || (size_t)inc_n >= sizeof(inc_flag)) {
        fprintf(stderr, "cevc: runtime include path too long\n");
        return false;
    }

    size_t pos = 0u;
    inner[0] = '\0';
    append_arg(inner, sizeof(inner), &pos, cc, true);
    if (target_triple != NULL && target_triple[0] != '\0') {
        append_raw(inner, sizeof(inner), &pos, " --target=");
        append_arg(inner, sizeof(inner), &pos, target_triple, false);
    }
    append_raw(inner, sizeof(inner), &pos, " -c -std=c11 ");
    append_raw(inner, sizeof(inner), &pos, rt_opt_flag);
    append_raw(inner, sizeof(inner), &pos, rt_stats_enabled ? " -DCEV_RT_STATS=1 " : " -DCEV_RT_STATS=0 ");
    append_raw(inner, sizeof(inner), &pos, rt_backend_define_flag(rt_backend));
    append_raw(inner, sizeof(inner), &pos, io_engine_define_flag(io_engine));
    append_arg(inner, sizeof(inner), &pos, inc_flag, false);
    append_raw(inner, sizeof(inner), &pos, " ");
    append_arg(inner, sizeof(inner), &pos, os_c_path, false);
    append_raw(inner, sizeof(inner), &pos, " -o ");
    append_arg(inner, sizeof(inner), &pos, obj_path, false);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    return run_cmd_line(inner);
}

static bool compile_c_obj(const char *cc,
                          const char *target_triple,
                          const char *c_path,
                          const char *obj_path,
                          const char *opt_flag,
                          const char *extra_flags) {
    char inner[4096];
    size_t pos = 0u;
    inner[0] = '\0';
    append_arg(inner, sizeof(inner), &pos, cc, true);
    if (target_triple != NULL && target_triple[0] != '\0') {
        append_raw(inner, sizeof(inner), &pos, " --target=");
        append_arg(inner, sizeof(inner), &pos, target_triple, false);
    }
    append_raw(inner, sizeof(inner), &pos, " -c -std=c11 ");
    append_raw(inner, sizeof(inner), &pos, opt_flag);
    if (extra_flags != NULL && extra_flags[0] != '\0') {
        append_raw(inner, sizeof(inner), &pos, " ");
        append_raw(inner, sizeof(inner), &pos, extra_flags);
    }
    append_raw(inner, sizeof(inner), &pos, " ");
    append_arg(inner, sizeof(inner), &pos, c_path, false);
    append_raw(inner, sizeof(inner), &pos, " -o ");
    append_arg(inner, sizeof(inner), &pos, obj_path, false);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    return run_cmd_line(inner);
}

#if defined(__linux__)
static bool linux_is_zig_cc(const char *cc) {
    if (cc == NULL) return false;
    const char *tok_start = NULL;
    const char *tok_end = NULL;
    const char *rest = next_cc_token(cc, &tok_start, &tok_end);
    const char *base = tok_start;
    for (const char *q = tok_start; q < tok_end; q++) {
        if (*q == '/') base = q + 1;
    }
    if ((size_t)(tok_end - base) == 3u && memcmp(base, "zig", 3u) == 0) {
        const char *ns = NULL;
        const char *ne = NULL;
        (void)next_cc_token(rest, &ns, &ne);
        if ((size_t)(ne - ns) == 2u && ns[0] == 'c' && ns[1] == 'c') {
            return true;
        }
    }
    return false;
}

static bool linux_has_lld(const char *cc) {
    if (cc != NULL) {
        const char *tok_start = NULL;
        const char *tok_end = NULL;
        (void)next_cc_token(cc, &tok_start, &tok_end);
        const char *slash = NULL;
        for (const char *q = tok_start; q < tok_end; q++) {
            if (*q == '/') slash = q;
        }
        if (slash != NULL) {
            size_t dir_len = (size_t)(slash - tok_start);
            char cand[1024];
            if (dir_len + 8u < sizeof(cand)) {
                memcpy(cand, tok_start, dir_len);
                memcpy(cand + dir_len, "/ld.lld", 8u);
                if (access(cand, X_OK) == 0) {
                    return true;
                }
            }
        }
    }
    return system("command -v ld.lld >/dev/null 2>&1") == 0;
}

static bool linux_has_compiler_rt(const char *cc) {
    if (cc == NULL) return false;
    char cmd[512];
    int n = snprintf(cmd, sizeof(cmd), "%s --rtlib=compiler-rt --print-libgcc-file-name 2>/dev/null", cc);
    if (n < 0 || (size_t)n >= sizeof(cmd)) {
        return false;
    }
    FILE *fp = popen(cmd, "r");
    if (fp == NULL) {
        return false;
    }
    char path[1024];
    bool ok = false;
    if (fgets(path, sizeof(path), fp) != NULL) {
        size_t len = strlen(path);
        while (len > 0u && (path[len - 1u] == '\n' || path[len - 1u] == '\r')) {
            path[--len] = '\0';
        }
        if (len > 0u && strstr(path, "clang_rt") != NULL && access(path, R_OK) == 0) {
            ok = true;
        }
    }
    (void)pclose(fp);
    return ok;
}

static void append_linux_llvm_link_flags(const char *cc,
                                         bool disable_lld,
                                         bool disable_compiler_rt,
                                         char *buf,
                                         size_t cap,
                                         size_t *pos) {
    if (linux_is_zig_cc(cc)) {
        return;
    }
    if (!disable_lld && linux_has_lld(cc)) {
        append_raw(buf, cap, pos, " -fuse-ld=lld ");
    }
    if (!disable_compiler_rt && linux_has_compiler_rt(cc)) {
        append_raw(buf, cap, pos, " --rtlib=compiler-rt --unwindlib=none ");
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
                           size_t extra_c_count) {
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
        fprintf(stderr, "cevc: '--runtime=win32' is only supported on Windows targets\n");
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
    if (!resolve_runtime_dir(runtime_dir_override, argv0, rt_dir, sizeof(rt_dir))) {
        return false;
    }
    if (!check_runtime_abi_version(rt_dir)) {
        return false;
    }

    char rt_ll[1088];
    char rt_os[1088];
    char rt_alloc[1088];
    char obj_prog[1088];
    char obj_rt[1088];
    char obj_os[1088];
    char obj_alloc[1088];

    int n1 = snprintf(rt_ll, sizeof(rt_ll), "%s/cev_rt.ll", rt_dir);
    int n2 = snprintf(rt_os, sizeof(rt_os), "%s/cev_os.c", rt_dir);
    int n2b = snprintf(rt_alloc, sizeof(rt_alloc), "%s/cev_alloc.c", rt_dir);
    int n3 = snprintf(obj_prog, sizeof(obj_prog), "%s.prog.tmp.o", exe_path);
    int n4 = snprintf(obj_rt, sizeof(obj_rt), "%s.rt.tmp.o", exe_path);
    int n5 = snprintf(obj_os, sizeof(obj_os), "%s.os.tmp.o", exe_path);
    int n5b = snprintf(obj_alloc, sizeof(obj_alloc), "%s.alloc.tmp.o", exe_path);
    if (n1 < 0 || (size_t)n1 >= sizeof(rt_ll) ||
        n2 < 0 || (size_t)n2 >= sizeof(rt_os) ||
        n2b < 0 || (size_t)n2b >= sizeof(rt_alloc) ||
        n3 < 0 || (size_t)n3 >= sizeof(obj_prog) ||
        n4 < 0 || (size_t)n4 >= sizeof(obj_rt) ||
        n5 < 0 || (size_t)n5 >= sizeof(obj_os) ||
        n5b < 0 || (size_t)n5b >= sizeof(obj_alloc)) {
        fprintf(stderr, "cevc: path too long\n");
        return false;
    }

    const char *opt_flag = opt_mode_cc_flag(opt_mode);
    const char *rt_opt_flag = rt_opt_cc_flag(opt_mode);
    char extra_objs[16][1088];
    if (extra_c_count > 16u) {
        fprintf(stderr, "cevc: too many '--c-src' inputs (max 16)\n");
        return false;
    }
    size_t built_extras = 0u;

    char rt_ll_tmp[1088];
    const char *rt_ll_input = rt_ll;
    bool has_rt_ll_tmp = false;
    if (!rt_stats_enabled) {
        int nt = snprintf(rt_ll_tmp, sizeof(rt_ll_tmp), "%s.rt.tmp.ll", exe_path);
        if (nt < 0 || (size_t)nt >= sizeof(rt_ll_tmp)) {
            fprintf(stderr, "cevc: path too long\n");
            return false;
        }
        if (!write_rt_ll_nostats(rt_ll, rt_ll_tmp)) {
            return false;
        }
        rt_ll_input = rt_ll_tmp;
        has_rt_ll_tmp = true;
    }

    bool ok = compile_ll_obj(cc, target_triple, ll_path, obj_prog, opt_flag) &&
              compile_ll_obj(cc, target_triple, rt_ll_input, obj_rt, rt_opt_flag) &&
              compile_rt_os_obj(cc, target_triple, rt_dir, rt_os, obj_os, rt_opt_flag, rt_backend, io_engine, rt_stats_enabled);
    if (has_rt_ll_tmp) {
        remove(rt_ll_tmp);
    }

    if (ok) {
        char alloc_flags[1100];
#ifdef _WIN32
        int afn = snprintf(alloc_flags, sizeof(alloc_flags), "-I%s %s", rt_dir, link_libc ? "-D_DLL" : "-fno-builtin");
#else
        int afn = snprintf(alloc_flags, sizeof(alloc_flags), "-I%s", rt_dir);
#endif
        if (afn < 0 || (size_t)afn >= sizeof(alloc_flags)) {
            fprintf(stderr, "cevc: runtime include path too long\n");
            ok = false;
        } else {
            ok = compile_c_obj(cc, target_triple, rt_alloc, obj_alloc, rt_opt_flag, alloc_flags);
        }
    }

#ifdef _WIN32
    char rt_nostdlib[1088];
    char obj_nostdlib[1088];
    bool has_obj_nostdlib = false;
    if (ok && !link_libc) {
        int nn1 = snprintf(rt_nostdlib, sizeof(rt_nostdlib), "%s/cev_win_nostdlib.c", rt_dir);
        int nn2 = snprintf(obj_nostdlib, sizeof(obj_nostdlib), "%s.nostdlib.tmp.o", exe_path);
        if (nn1 < 0 || (size_t)nn1 >= sizeof(rt_nostdlib) ||
            nn2 < 0 || (size_t)nn2 >= sizeof(obj_nostdlib)) {
            fprintf(stderr, "cevc: path too long\n");
            ok = false;
        } else {
            ok = compile_c_obj(cc, target_triple, rt_nostdlib, obj_nostdlib, rt_opt_flag, "-fno-builtin");
            if (ok) {
                has_obj_nostdlib = true;
            } else {
                remove(obj_nostdlib);
            }
        }
    }
    const char *c_extra_flags = link_libc ? "-D_DLL" : "-fno-builtin";
#else
    (void)link_libc;
    const char *c_extra_flags = "";
#endif

    for (size_t i = 0u; ok && i < extra_c_count; i++) {
        int ne = snprintf(extra_objs[i], sizeof(extra_objs[i]),
                          "%s.csrc.%zu.tmp.o", exe_path, i);
        if (ne < 0 || (size_t)ne >= sizeof(extra_objs[i])) {
            fprintf(stderr, "cevc: path too long\n");
            ok = false;
            break;
        }
        ok = compile_c_obj(cc, target_triple, extra_c_srcs[i], extra_objs[i], opt_flag, c_extra_flags);
        if (ok) {
            built_extras = i + 1u;
        } else {
            remove(extra_objs[i]);
        }
    }

    if (ok) {
        char inner[4096];
        size_t pos = 0u;
        inner[0] = '\0';
        append_arg(inner, sizeof(inner), &pos, cc, true);
        if (target_triple != NULL && target_triple[0] != '\0') {
            append_raw(inner, sizeof(inner), &pos, " --target=");
            append_arg(inner, sizeof(inner), &pos, target_triple, false);
        }
#ifdef _WIN32
        (void)disable_lld;
        (void)disable_compiler_rt;
        if (!link_libc) {
            append_raw(inner, sizeof(inner), &pos,
                       " -nostdlib -Wl,/entry:cev_win_entry -Wl,/subsystem:console ");
        } else {
            append_raw(inner, sizeof(inner), &pos, " ");
            append_raw(inner, sizeof(inner), &pos, opt_flag);
            append_raw(inner, sizeof(inner), &pos, " ");
        }
#else
        append_raw(inner, sizeof(inner), &pos, " ");
        append_raw(inner, sizeof(inner), &pos, opt_flag);
        append_raw(inner, sizeof(inner), &pos, " ");
#if defined(__linux__)
        append_linux_llvm_link_flags(cc, disable_lld, disable_compiler_rt, inner, sizeof(inner), &pos);
#else
        (void)disable_lld;
        (void)disable_compiler_rt;
#endif
#endif
        append_arg(inner, sizeof(inner), &pos, obj_prog, false);
        append_raw(inner, sizeof(inner), &pos, " ");
        append_arg(inner, sizeof(inner), &pos, obj_rt, false);
        append_raw(inner, sizeof(inner), &pos, " ");
        append_arg(inner, sizeof(inner), &pos, obj_os, false);
        append_raw(inner, sizeof(inner), &pos, " ");
        append_arg(inner, sizeof(inner), &pos, obj_alloc, false);
#ifdef _WIN32
        if (has_obj_nostdlib) {
            append_raw(inner, sizeof(inner), &pos, " ");
            append_arg(inner, sizeof(inner), &pos, obj_nostdlib, false);
        }
#endif
        for (size_t i = 0u; i < built_extras; i++) {
            append_raw(inner, sizeof(inner), &pos, " ");
            append_arg(inner, sizeof(inner), &pos, extra_objs[i], false);
        }
#ifdef _WIN32
        if (!link_libc) {
            append_raw(inner, sizeof(inner), &pos, " -lkernel32");
        } else {
            /* Hybrid CRT: dynamic system UCRT (ucrtbase.dll) + static libvcruntime (zero vcruntime140.dll). */
            append_raw(inner, sizeof(inner), &pos, " -Wl,/nodefaultlib:libucrt.lib -lucrt");
        }
#else
        append_raw(inner, sizeof(inner), &pos, " -pthread");
#endif
        append_raw(inner, sizeof(inner), &pos, " -o ");
        append_arg(inner, sizeof(inner), &pos, exe_path, false);
        if (pos >= sizeof(inner)) {
            fprintf(stderr, "cevc: linker command line too long\n");
            ok = false;
        } else {
            ok = run_cmd_line(inner);
#ifdef _WIN32
            if (!ok && !link_libc) {
                fprintf(stderr,
                        "cevc: hint: pass --link-libc if C code uses the C standard library\n");
            }
#endif
        }
    }

    for (size_t i = 0u; i < built_extras; i++) {
        remove(extra_objs[i]);
    }
#ifdef _WIN32
    if (has_obj_nostdlib) {
        remove(obj_nostdlib);
    }
#endif
    remove(obj_prog);
    remove(obj_rt);
    remove(obj_os);
    remove(obj_alloc);
    return ok;
}

bool cev_driver_compile_ll_obj(const char *ll_path,
                               const char *obj_path,
                               const char *cc_override,
                               const char *target_triple,
                               CevOptMode opt_mode,
                               bool freestanding) {
    if (ll_path == NULL || obj_path == NULL) {
        return false;
    }
    const char *cc = resolve_compiler(cc_override, true);
    if (cc == NULL) {
        fprintf(stderr, "cevc: no Clang compiler found for LLVM IR backend (pass --cc clang)\n");
        return false;
    }
    const char *opt_flag = opt_mode_cc_flag(opt_mode);
    char inner[4096];
    size_t pos = 0u;
    inner[0] = '\0';
    append_arg(inner, sizeof(inner), &pos, cc, true);
    append_raw(inner, sizeof(inner), &pos, " -c -Wno-override-module ");
    if (target_triple != NULL && target_triple[0] != '\0') {
        append_raw(inner, sizeof(inner), &pos, "--target=");
        append_arg(inner, sizeof(inner), &pos, target_triple, false);
        append_raw(inner, sizeof(inner), &pos, " ");
    }
    if (freestanding) {
        append_raw(inner, sizeof(inner), &pos, "-ffreestanding -fno-builtin ");
    }
    append_raw(inner, sizeof(inner), &pos, opt_flag);
    append_raw(inner, sizeof(inner), &pos, " ");
    append_arg(inner, sizeof(inner), &pos, ll_path, false);
    append_raw(inner, sizeof(inner), &pos, " -o ");
    append_arg(inner, sizeof(inner), &pos, obj_path, false);
    if (pos >= sizeof(inner)) {
        fprintf(stderr, "cevc: compiler command line too long\n");
        return false;
    }
    if (!run_cmd_line(inner)) {
        diagnose_llvm_capability_on_failure(cc, target_triple, obj_path);
        return false;
    }
    return true;
}
