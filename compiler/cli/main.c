#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "cev_core.h"
#include "cev_version.h"
#include "driver.h"
#include "paths.h"
#include "pkg_loader.h"

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    MODE_BUILD = 0,
    MODE_DUMP_TOKENS,
    MODE_DUMP_AST,
    MODE_DUMP_MIR,
    MODE_EMIT_LL,
    MODE_EMIT_OBJ,
    MODE_PRINT_RUNTIME_DIR,
    MODE_PRINT_STD_DIR
} CliMode;

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *fp = cev_proc_fopen_utf8(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    if (fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }

    size_t len = (size_t)sz;
    char *buf = malloc(len + 1u);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    size_t read_n = len > 0u ? fread(buf, 1u, len, fp) : 0u;
    if (read_n != len || ferror(fp)) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    buf[len] = '\0';
    fclose(fp);
    *out_len = len;
    return buf;
}

static bool write_entire_file(const char *path, CevStr data) {
    return cev_proc_write_file_utf8(path, data.ptr, data.len);
}

#define CEV_SNIPPET_MAX_COLS 200u

static void render_snippet(const char *src,
                           size_t src_len,
                           CevSpan span,
                           char marker,
                           FILE *out) {
    if (src == NULL || span.offset > src_len) {
        return;
    }
    size_t line_start = span.offset;
    while (line_start > 0u && src[line_start - 1u] != '\n') {
        line_start--;
    }
    size_t line_end = span.offset;
    while (line_end < src_len && src[line_end] != '\n' && src[line_end] != '\r') {
        line_end++;
    }

    size_t line_len = line_end - line_start;
    size_t caret_start = (size_t)span.offset - line_start;
    if (caret_start > line_len) {
        caret_start = line_len;
    }

    size_t win_start = 0u;
    size_t win_end = line_len;
    if (line_len > CEV_SNIPPET_MAX_COLS) {
        win_start = (caret_start > 80u) ? (caret_start - 80u) : 0u;
        win_end = win_start + CEV_SNIPPET_MAX_COLS;
        if (win_end > line_len) {
            win_end = line_len;
            win_start = (win_end > CEV_SNIPPET_MAX_COLS) ? (win_end - CEV_SNIPPET_MAX_COLS) : 0u;
        }
        /* Avoid slicing inside a multi-byte UTF-8 sequence. */
        while (win_start > 0u && win_start < caret_start &&
               (((unsigned char)src[line_start + win_start]) & 0xC0u) == 0x80u) {
            win_start++;
        }
        while (win_end < line_len && win_end > caret_start &&
               (((unsigned char)src[line_start + win_end]) & 0xC0u) == 0x80u) {
            win_end--;
        }
    }

    bool trunc_left = (win_start > 0u);
    bool trunc_right = (win_end < line_len);
    size_t win_len = win_end - win_start;

    fprintf(out, " %4u | %s%.*s%s\n",
            span.line,
            trunc_left ? "..." : "",
            (int)win_len, src + line_start + win_start,
            trunc_right ? "..." : "");
    fputs("      | ", out);
    if (trunc_left) {
        fputs("   ", out);
    }

    size_t caret_rel = (caret_start > win_start) ? (caret_start - win_start) : 0u;
    if (caret_rel > win_len) {
        caret_rel = win_len;
    }
    for (size_t i = 0u; i < caret_rel; i++) {
        fputc(src[line_start + win_start + i] == '\t' ? '\t' : ' ', out);
    }

    size_t underline_len = span.len > 0u ? (size_t)span.len : 1u;
    if (caret_rel + underline_len > win_len) {
        underline_len = win_len > caret_rel ? (win_len - caret_rel) : 1u;
    }
    if (underline_len == 0u) {
        underline_len = 1u;
    }
    for (size_t i = 0u; i < underline_len; i++) {
        fputc(marker, out);
    }
    fputc('\n', out);
}

static void print_diag_note(const CevUnit *unit,
                            const char *filename,
                            const char *src,
                            size_t src_len,
                            CevSpan note_span,
                            const char *note_msg,
                            FILE *out) {
    if (note_msg == NULL) {
        return;
    }
    if (note_span.line == 0u) {
        fprintf(out, "note: %s\n", note_msg);
        return;
    }
    const char *n_file = filename;
    const char *n_src = src;
    size_t n_len = src_len;
    (void)cev_unit_get_source(unit, note_span.file_id, &n_file, &n_src, &n_len);
    fprintf(out, "%s:%u:%u: note: %s\n",
            n_file, note_span.line, note_span.col, note_msg);
    render_snippet(n_src, n_len, note_span, '~', out);
}

static void print_diagnostics(const CevUnit *unit,
                              const char *filename,
                              const char *src,
                              size_t src_len,
                              FILE *out) {
    size_t n = cev_unit_diag_count(unit);
    for (size_t i = 0u; i < n; i++) {
        const CevDiag *d = cev_unit_diag_get(unit, i);
        const char *sev = (d->severity == CEV_DIAG_WARNING) ? "warning" : "error";
        const char *d_file = filename;
        const char *d_src = src;
        size_t d_len = src_len;
        (void)cev_unit_get_source(unit, d->span.file_id, &d_file, &d_src, &d_len);
        fprintf(out, "%s:%u:%u: %s: %s\n",
                d_file, d->span.line, d->span.col, sev, d->msg);
        render_snippet(d_src, d_len, d->span, '^', out);
        if (d->has_note && d->note_msg != NULL) {
            print_diag_note(unit, filename, src, src_len, d->note_span, d->note_msg, out);
        }
        for (size_t k = 0u; k < d->extra_note_count; k++) {
            print_diag_note(unit, filename, src, src_len,
                            d->extra_notes[k].span, d->extra_notes[k].msg, out);
        }
    }
    size_t omitted = cev_unit_diag_omitted(unit);
    if (omitted > 0u) {
        fprintf(out, "%s:0:0: note: %zu additional diagnostic(s) omitted (limit %zu)\n",
                filename, omitted, n);
    }
    if (cev_unit_oom(unit)) {
        fprintf(out, "%s:0:0: error: out of memory\n", filename);
    }
}

static bool parse_opt_mode(const char *s, CevOptMode *out_mode) {
    if (strcmp(s, "Debug") == 0 || strcmp(s, "debug") == 0) {
        *out_mode = CEV_OPT_DEBUG;
        return true;
    }
    if (strcmp(s, "ReleaseSafe") == 0 || strcmp(s, "release-safe") == 0) {
        *out_mode = CEV_OPT_RELEASE_SAFE;
        return true;
    }
    if (strcmp(s, "ReleaseFast") == 0 || strcmp(s, "release-fast") == 0) {
        *out_mode = CEV_OPT_RELEASE_FAST;
        return true;
    }
    if (strcmp(s, "ReleaseSmall") == 0 || strcmp(s, "release-small") == 0) {
        *out_mode = CEV_OPT_RELEASE_SMALL;
        return true;
    }
    return false;
}

static bool parse_runtime_arg(const char *s,
                              CevRuntimeMode *out_mode,
                              CevRtBackend *out_backend) {
    if (strcmp(s, "auto") == 0 || strcmp(s, "hosted") == 0) {
        *out_mode = CEV_RT_HOSTED;
        *out_backend = CEV_RT_BACKEND_AUTO;
        return true;
    }
    if (strcmp(s, "posix") == 0) {
        *out_mode = CEV_RT_HOSTED;
        *out_backend = CEV_RT_BACKEND_POSIX;
        return true;
    }
    if (strcmp(s, "win32") == 0) {
        *out_mode = CEV_RT_HOSTED;
        *out_backend = CEV_RT_BACKEND_WIN32;
        return true;
    }
    if (strcmp(s, "none") == 0) {
        *out_mode = CEV_RT_NONE;
        *out_backend = CEV_RT_BACKEND_AUTO;
        return true;
    }
    return false;
}

static bool parse_io_arg(const char *s, CevIoEngine *out_engine) {
    if (strcmp(s, "auto") == 0) {
        *out_engine = CEV_IO_ENGINE_AUTO;
        return true;
    }
    if (strcmp(s, "io_uring") == 0) {
        *out_engine = CEV_IO_ENGINE_IO_URING;
        return true;
    }
    if (strcmp(s, "iocp") == 0) {
        *out_engine = CEV_IO_ENGINE_IOCP;
        return true;
    }
    if (strcmp(s, "offload") == 0) {
        *out_engine = CEV_IO_ENGINE_OFFLOAD;
        return true;
    }
    return false;
}

static bool validate_sanitize_arg(const char *s) {
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    const char *p = s;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = (comma != NULL) ? (size_t)(comma - p) : strlen(p);
        if (len == 0u) {
            return false;
        }
        bool known =
            (len == 7u && memcmp(p, "address", 7u) == 0) ||
            (len == 9u && memcmp(p, "undefined", 9u) == 0) ||
            (len == 6u && memcmp(p, "thread", 6u) == 0) ||
            (len == 6u && memcmp(p, "memory", 6u) == 0) ||
            (len == 4u && memcmp(p, "leak", 4u) == 0);
        if (!known) {
            return false;
        }
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
        if (*p == '\0') {
            return false;
        }
    }
    return true;
}

static uint32_t parse_sanitize_flags(const char *s) {
    if (s == NULL || s[0] == '\0') {
        return 0u;
    }
    uint32_t flags = 0u;
    const char *p = s;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = (comma != NULL) ? (size_t)(comma - p) : strlen(p);
        if (len == 7u && memcmp(p, "address", 7u) == 0) {
            flags |= (uint32_t)CEV_SANITIZE_ADDRESS;
        } else if (len == 6u && memcmp(p, "thread", 6u) == 0) {
            flags |= (uint32_t)CEV_SANITIZE_THREAD;
        } else if (len == 6u && memcmp(p, "memory", 6u) == 0) {
            flags |= (uint32_t)CEV_SANITIZE_MEMORY;
        }
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
    }
    return flags;
}

static bool same_source_file(const char *a, const char *b) {
    if (a == NULL || b == NULL) return false;
#ifdef _WIN32
    char ca[4096];
    char cb[4096];
    const char *pa = (_fullpath(ca, a, sizeof(ca)) != NULL) ? ca : a;
    const char *pb = (_fullpath(cb, b, sizeof(cb)) != NULL) ? cb : b;
    while (*pa != '\0' && *pb != '\0') {
        char xa = (*pa == '/') ? '\\' : (char)tolower((unsigned char)*pa);
        char xb = (*pb == '/') ? '\\' : (char)tolower((unsigned char)*pb);
        if (xa != xb) {
            return false;
        }
        pa++;
        pb++;
    }
    return *pa == '\0' && *pb == '\0';
#else
    char ca[4096];
    char cb[4096];
    const char *pa = (realpath(a, ca) != NULL) ? ca : a;
    const char *pb = (realpath(b, cb) != NULL) ? cb : b;
    return strcmp(pa, pb) == 0;
#endif
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage:\n"
            "  cevc <file.cev|pkg_dir> [-o <output>] [-O Debug|ReleaseSafe|ReleaseFast|ReleaseSmall]\n"
            "       [--runtime=auto|posix|win32|none] [--io=auto|io_uring|iocp|offload]\n"
            "       [--runtime-dir <dir>] [--std-dir <dir>] [--cache-dir <dir>] [--no-cache]\n"
            "       [--cc <compiler>] [--c-src <file.c>] [--sanitize=<list>]\n"
            "       [--rt-stats | --no-rt-stats] [--link-libc | -lc] [--no-lld] [--no-compiler-rt] [--keep-ll]\n"
            "  cevc -c | --emit-obj <file.cev|pkg_dir> [-o <out.o>] [-O <mode>] [--target <triple>] [--freestanding | --runtime=...]\n"
            "  cevc --emit-ll <file.cev|pkg_dir> [-O <mode>] [--freestanding | --runtime=...] [-o <out.ll>]\n"
            "  cevc --dump-ast <file.cev|pkg_dir>\n"
            "  cevc --dump-mir <file.cev|pkg_dir>\n"
            "  cevc --dump-tokens <file.cev|pkg_dir>\n"
            "  cevc --print-runtime-dir [--runtime-dir <dir>]\n"
            "  cevc --print-std-dir [--std-dir <dir>]\n"
            "  cevc --version | -V\n");
}

typedef struct {
    const char **items;
    size_t count;
    size_t cap;
} ExtraCSrcList;

static bool extra_c_src_push(ExtraCSrcList *list, const char *path) {
    if (list->count == list->cap) {
        size_t next_cap = (list->cap == 0u) ? 16u : (list->cap * 2u);
        if (next_cap <= list->cap || next_cap > ((size_t)-1) / sizeof(const char *)) {
            return false;
        }
        const char **grown = (const char **)realloc((void *)list->items, next_cap * sizeof(const char *));
        if (grown == NULL) {
            return false;
        }
        list->items = grown;
        list->cap = next_cap;
    }
    list->items[list->count++] = path;
    return true;
}

static int run_cli(int argc, char **argv, ExtraCSrcList *extra_c_list) {
    CliMode mode = MODE_BUILD;
    CevOptMode opt_mode = CEV_OPT_DEBUG;
    CevRuntimeMode runtime_mode = CEV_RT_HOSTED;
    CevRtBackend rt_backend = CEV_RT_BACKEND_AUTO;
    CevIoEngine io_engine = CEV_IO_ENGINE_AUTO;
    bool io_explicit = false;
    const char *input_path = NULL;
    const char *output_path = NULL;
    const char *cc_override = NULL;
    const char *target_triple = NULL;
    const char *runtime_dir_override = NULL;
    const char *std_dir_override = NULL;
    const char *cache_dir_override = NULL;
    bool disable_cache = false;
    bool keep_ll = false;
    int rt_stats_override = -1; /* -1: auto by opt_mode, 0: force off, 1: force on */
    bool link_libc = false;
    bool disable_lld = false;
    bool disable_compiler_rt = false;
    const char *sanitize_spec = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-V") == 0) {
            if (CEV_GIT_SHA[0] != '\0') {
                printf("cevc %s+%s (rt-abi %u, llvm-min %u)\n",
                       CEV_VERSION_STR, CEV_GIT_SHA,
                       (unsigned)CEV_RT_ABI_VERSION, (unsigned)CEV_LLVM_MIN_MAJOR);
            } else {
                printf("cevc %s (rt-abi %u, llvm-min %u)\n",
                       CEV_VERSION_STR,
                       (unsigned)CEV_RT_ABI_VERSION, (unsigned)CEV_LLVM_MIN_MAJOR);
            }
            return 0;
        }
        if (strcmp(argv[i], "--dump-ast") == 0) {
            mode = MODE_DUMP_AST;
        } else if (strcmp(argv[i], "--dump-mir") == 0) {
            mode = MODE_DUMP_MIR;
        } else if (strcmp(argv[i], "--dump-tokens") == 0) {
            mode = MODE_DUMP_TOKENS;
        } else if (strcmp(argv[i], "--emit-ll") == 0) {
            mode = MODE_EMIT_LL;
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--emit-obj") == 0) {
            mode = MODE_EMIT_OBJ;
        } else if (strcmp(argv[i], "--freestanding") == 0) {
            runtime_mode = CEV_RT_NONE;
            rt_backend = CEV_RT_BACKEND_AUTO;
        } else if (strncmp(argv[i], "--runtime=", 10) == 0) {
            const char *rm = argv[i] + 10;
            if (!parse_runtime_arg(rm, &runtime_mode, &rt_backend)) {
                if (strcmp(rm, "io_uring") == 0) {
                    fprintf(stderr,
                            "cevc: unknown runtime 'io_uring' (did you mean '--io=io_uring'?)\n");
                } else {
                    fprintf(stderr,
                            "cevc: unknown runtime '%s' (expected 'auto', 'posix', 'win32', or 'none'; use '--io=...' for IO engine)\n",
                            rm);
                }
                return 2;
            }
        } else if (strcmp(argv[i], "--runtime") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--runtime'\n");
                return 2;
            }
            const char *rm = argv[++i];
            if (!parse_runtime_arg(rm, &runtime_mode, &rt_backend)) {
                if (strcmp(rm, "io_uring") == 0) {
                    fprintf(stderr,
                            "cevc: unknown runtime 'io_uring' (did you mean '--io=io_uring'?)\n");
                } else {
                    fprintf(stderr,
                            "cevc: unknown runtime '%s' (expected 'auto', 'posix', 'win32', or 'none'; use '--io=...' for IO engine)\n",
                            rm);
                }
                return 2;
            }
        } else if (strncmp(argv[i], "--io=", 5) == 0) {
            const char *ie = argv[i] + 5;
            if (!parse_io_arg(ie, &io_engine)) {
                fprintf(stderr,
                        "cevc: unknown IO engine '%s' (expected 'auto', 'io_uring', 'iocp', or 'offload')\n",
                        ie);
                return 2;
            }
            io_explicit = true;
        } else if (strcmp(argv[i], "--io") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--io'\n");
                return 2;
            }
            const char *ie = argv[++i];
            if (!parse_io_arg(ie, &io_engine)) {
                fprintf(stderr,
                        "cevc: unknown IO engine '%s' (expected 'auto', 'io_uring', 'iocp', or 'offload')\n",
                        ie);
                return 2;
            }
            io_explicit = true;
        } else if (strcmp(argv[i], "--keep-ll") == 0) {
            keep_ll = true;
        } else if (strcmp(argv[i], "--rt-stats") == 0) {
            rt_stats_override = 1;
        } else if (strcmp(argv[i], "--no-rt-stats") == 0) {
            rt_stats_override = 0;
        } else if (strcmp(argv[i], "--link-libc") == 0 || strcmp(argv[i], "-lc") == 0) {
            link_libc = true;
        } else if (strcmp(argv[i], "--no-lld") == 0) {
            disable_lld = true;
        } else if (strcmp(argv[i], "--no-compiler-rt") == 0) {
            disable_compiler_rt = true;
        } else if (strncmp(argv[i], "--sanitize=", 11) == 0) {
            const char *spec = argv[i] + 11;
            if (!validate_sanitize_arg(spec)) {
                fprintf(stderr,
                        "cevc: invalid '--sanitize=%s' (expected comma-separated list of address,undefined,thread,memory,leak)\n",
                        spec);
                return 2;
            }
            sanitize_spec = spec;
        } else if (strcmp(argv[i], "--sanitize") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--sanitize'\n");
                return 2;
            }
            const char *spec = argv[++i];
            if (!validate_sanitize_arg(spec)) {
                fprintf(stderr,
                        "cevc: invalid '--sanitize %s' (expected comma-separated list of address,undefined,thread,memory,leak)\n",
                        spec);
                return 2;
            }
            sanitize_spec = spec;
        } else if (strcmp(argv[i], "--no-cache") == 0) {
            disable_cache = true;
        } else if (strncmp(argv[i], "--cache-dir=", 12) == 0) {
            cache_dir_override = argv[i] + 12;
        } else if (strcmp(argv[i], "--cache-dir") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--cache-dir'\n");
                return 2;
            }
            cache_dir_override = argv[++i];
        } else if (strcmp(argv[i], "--release") == 0) {
            fprintf(stderr,
                    "cevc: ambiguous '--release' is not supported; use '-O ReleaseSafe', '-O ReleaseFast', or '-O ReleaseSmall'\n");
            return 2;
        } else if (strcmp(argv[i], "-O") == 0 || strcmp(argv[i], "--optimize") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '%s'\n", argv[i]);
                return 2;
            }
            const char *m = argv[++i];
            if (!parse_opt_mode(m, &opt_mode)) {
                fprintf(stderr,
                        "cevc: unknown optimize mode '%s' (expected Debug, ReleaseSafe, ReleaseFast, or ReleaseSmall)\n",
                        m);
                return 2;
            }
        } else if (strncmp(argv[i], "-O", 2) == 0 && argv[i][2] != '\0') {
            const char *m = argv[i] + 2;
            if (!parse_opt_mode(m, &opt_mode)) {
                fprintf(stderr,
                        "cevc: unknown optimize mode '%s' (expected Debug, ReleaseSafe, ReleaseFast, or ReleaseSmall)\n",
                        m);
                return 2;
            }
        } else if (strcmp(argv[i], "--c-src") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--c-src'\n");
                return 2;
            }
            if (!extra_c_src_push(extra_c_list, argv[++i])) {
                fprintf(stderr, "cevc: out of memory recording '--c-src' input\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--print-runtime-dir") == 0) {
            mode = MODE_PRINT_RUNTIME_DIR;
        } else if (strcmp(argv[i], "--print-std-dir") == 0) {
            mode = MODE_PRINT_STD_DIR;
        } else if (strncmp(argv[i], "--runtime-dir=", 14) == 0) {
            runtime_dir_override = argv[i] + 14;
        } else if (strcmp(argv[i], "--runtime-dir") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--runtime-dir'\n");
                return 2;
            }
            runtime_dir_override = argv[++i];
        } else if (strncmp(argv[i], "--std-dir=", 10) == 0) {
            std_dir_override = argv[i] + 10;
        } else if (strcmp(argv[i], "--std-dir") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--std-dir'\n");
                return 2;
            }
            std_dir_override = argv[++i];
        } else if (strcmp(argv[i], "-o") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '-o'\n");
                return 2;
            }
            output_path = argv[++i];
        } else if (strcmp(argv[i], "--cc") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--cc'\n");
                return 2;
            }
            cc_override = argv[++i];
        } else if (strncmp(argv[i], "--target=", 9) == 0) {
            target_triple = argv[i] + 9;
        } else if (strcmp(argv[i], "--target") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--target'\n");
                return 2;
            }
            target_triple = argv[++i];
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(stdout);
            return 0;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "cevc: unknown option '%s'\n", argv[i]);
            print_usage(stderr);
            return 2;
        } else if (input_path == NULL) {
            input_path = argv[i];
        } else {
            fprintf(stderr, "cevc: unexpected extra argument '%s'\n", argv[i]);
            return 2;
        }
    }

    if (mode == MODE_PRINT_RUNTIME_DIR) {
        char dir_buf[4096];
        char err_buf[512];
        if (!cev_paths_resolve_runtime_dir(runtime_dir_override, argv[0],
                                           dir_buf, sizeof(dir_buf),
                                           err_buf, sizeof(err_buf))) {
            fprintf(stderr, "cevc: %s\n", err_buf);
            return 1;
        }
        printf("%s\n", dir_buf);
        return 0;
    }
    if (mode == MODE_PRINT_STD_DIR) {
        char dir_buf[4096];
        char err_buf[512];
        if (!cev_paths_resolve_std_dir(std_dir_override, argv[0],
                                       dir_buf, sizeof(dir_buf),
                                       err_buf, sizeof(err_buf))) {
            fprintf(stderr, "cevc: %s\n", err_buf);
            return 1;
        }
        printf("%s\n", dir_buf);
        return 0;
    }

    if (input_path == NULL) {
        print_usage(stderr);
        return 2;
    }

    if (io_explicit && (runtime_mode == CEV_RT_NONE || mode != MODE_BUILD)) {
        fprintf(stderr,
                "cevc: '--io' cannot be used with '--runtime=none' / '--freestanding' or non-linking modes (no hosted runtime linked)\n");
        return 2;
    }

    if (sanitize_spec != NULL &&
        (runtime_mode == CEV_RT_NONE ||
         (mode != MODE_BUILD && mode != MODE_EMIT_LL && mode != MODE_EMIT_OBJ))) {
        fprintf(stderr,
                "cevc: '--sanitize' cannot be used with '--runtime=none' / '--freestanding' or dump/query modes\n");
        return 2;
    }

    CevTargetInfo target_info;
    char target_err[512];
    if (!cev_target_resolve(target_triple, runtime_mode, &target_info, target_err, sizeof(target_err))) {
        fprintf(stderr, "cevc: %s\n", target_err);
        return 2;
    }
    CevTargetOs target_os = target_info.os;
    const char *os_name = cev_target_os_name(target_os);

    /* Bare-metal / none targets cannot use hosted runtimes; auto resolves to --runtime=none. */
    if (target_os == CEV_TARGET_OS_NONE) {
        if (rt_backend == CEV_RT_BACKEND_WIN32) {
            fprintf(stderr,
                    "cevc: target OS is 'none' but '--runtime=win32' was requested; "
                    "for Windows targets pass '--target x86_64-pc-windows-msvc' or use '--runtime=none'\n");
            return 2;
        }
        if (rt_backend == CEV_RT_BACKEND_POSIX) {
            fprintf(stderr,
                    "cevc: target OS is 'none' but '--runtime=posix' was requested; "
                    "for Linux targets pass '--target x86_64-unknown-linux-gnu' or use '--runtime=none'\n");
            return 2;
        }
        runtime_mode = CEV_RT_NONE;
        if (io_explicit) {
            fprintf(stderr,
                    "cevc: '--io' cannot be used with bare-metal/none target '%s' (no hosted runtime linked)\n",
                    target_triple != NULL ? target_triple : "none");
            return 2;
        }
        if (mode == MODE_BUILD) {
            fprintf(stderr,
                    "cevc: bare-metal/none target '%s' cannot link a hosted executable; "
                    "use '-c' to emit an object file or '--emit-ll' for LLVM IR\n",
                    target_triple != NULL ? target_triple : "none");
            return 2;
        }
    }

    /* Cross-validate --runtime, --io, and cross-linking against resolved target OS & arch. */
    if (runtime_mode != CEV_RT_NONE) {
        if (sanitize_spec != NULL && mode == MODE_BUILD && target_os == CEV_TARGET_OS_WIN32 && !link_libc) {
            fprintf(stderr,
                    "cevc: '--sanitize' on Windows requires '--link-libc' (default zero-CRT -nostdlib cannot link sanitizer runtimes)\n");
            return 2;
        }
        if (rt_backend == CEV_RT_BACKEND_WIN32 && target_os != CEV_TARGET_OS_WIN32) {
            fprintf(stderr,
                    "cevc: target OS is '%s' but '--runtime=win32' was requested; "
                    "for Windows targets pass '--target x86_64-pc-windows-msvc'\n",
                    os_name);
            return 2;
        }
        if (rt_backend == CEV_RT_BACKEND_POSIX && target_os == CEV_TARGET_OS_WIN32) {
            fprintf(stderr,
                    "cevc: target OS is '%s' but '--runtime=posix' was requested; "
                    "for Linux targets pass '--target x86_64-unknown-linux-gnu'\n",
                    os_name);
            return 2;
        }
        if (mode == MODE_BUILD) {
            CevTargetInfo host_info = cev_target_host_info();
            if (target_triple != NULL && target_triple[0] != '\0') {
                if (target_os != host_info.os) {
                    fprintf(stderr,
                            "cevc: cross-linking executable for '--target %s' (%s) on host OS '%s' is not yet supported; "
                            "use '-c' to emit an object file or '--emit-ll' for LLVM IR\n",
                            target_triple, os_name, cev_target_os_name(host_info.os));
                    return 2;
                }
                if (target_info.arch != host_info.arch) {
                    fprintf(stderr,
                            "cevc: cross-linking executable for '--target %s' (%s) on host architecture '%s' is not yet supported; "
                            "use '-c' to emit an object file or '--emit-ll' for LLVM IR\n",
                            target_triple,
                            cev_target_arch_name(target_info.arch),
                            cev_target_arch_name(host_info.arch));
                    return 2;
                }
            }
            if (io_engine == CEV_IO_ENGINE_IO_URING) {
                if (target_os != CEV_TARGET_OS_LINUX) {
                    fprintf(stderr, "cevc: '--io=io_uring' is only supported on Linux targets (target OS is '%s')\n", os_name);
                    return 2;
                }
            }
            if (io_engine == CEV_IO_ENGINE_IOCP) {
                if (target_os != CEV_TARGET_OS_WIN32) {
                    fprintf(stderr, "cevc: '--io=iocp' is only supported on Windows targets (target OS is '%s')\n", os_name);
                    return 2;
                }
            }
        }
    }

    CevOwnedPkg root_pkg;
    memset(&root_pkg, 0, sizeof(root_pkg));
    bool has_root_pkg = false;
    bool input_is_dir = cev_pkg_is_dir(input_path);

    char *single_src = NULL;
    size_t single_src_len = 0u;
    const char *primary_filename = input_path;
    const char *src = NULL;
    size_t src_len = 0u;

    char root_dir_buf[4096];
    char canon_dir_buf[4096];
    const char *root_dir = ".";
    const char *root_pkg_name = "main";
    char pkg_err[512];

    CevTargetOs pkg_target_os = (runtime_mode == CEV_RT_NONE) ? CEV_TARGET_OS_NONE : target_os;

    if (input_is_dir) {
        if (!cev_pkg_load_dir(input_path, pkg_target_os, &root_pkg, pkg_err, sizeof(pkg_err))) {
            fprintf(stderr, "cevc: %s\n", pkg_err);
            return 1;
        }
        has_root_pkg = true;
        if (root_pkg.file_count == 0u || root_pkg.files == NULL) {
            fprintf(stderr, "cevc: package '%s' has no '.cev' source files\n", input_path);
            cev_owned_pkg_free(&root_pkg);
            return 1;
        }
        primary_filename = root_pkg.files[0].filename;
        src = root_pkg.files[0].src;
        src_len = root_pkg.files[0].src_len;
        root_dir = root_pkg.canonical_dir;
        root_pkg_name = root_pkg.pkg_name;
    } else {
        if (!cev_pkg_file_matches_target(input_path, pkg_target_os)) {
            fprintf(stderr, "cevc: source file '%s' has a platform suffix incompatible with the selected target\n",
                    input_path);
            return 1;
        }
        single_src = read_entire_file(input_path, &single_src_len);
        if (single_src == NULL) {
            fprintf(stderr, "cevc: failed to read '%s'\n", input_path);
            return 1;
        }
        primary_filename = input_path;
        src = single_src;
        src_len = single_src_len;

        if (cev_pkg_dirname(input_path, root_dir_buf, sizeof(root_dir_buf))) {
            char manifest_path[4096];
            int mn = snprintf(manifest_path, sizeof(manifest_path), "%s/cev.pkg", root_dir_buf);
            if (mn > 0 && (size_t)mn < sizeof(manifest_path) &&
                cev_pkg_file_exists(manifest_path)) {
                if (!cev_pkg_load_dir(root_dir_buf, pkg_target_os, &root_pkg, pkg_err, sizeof(pkg_err))) {
                    fprintf(stderr, "cevc: %s\n", pkg_err);
                    free(single_src);
                    return 1;
                }
                has_root_pkg = true;
                root_dir = root_pkg.canonical_dir;
                root_pkg_name = root_pkg.pkg_name;
            } else if (cev_pkg_canonical_dir(root_dir_buf, canon_dir_buf, sizeof(canon_dir_buf))) {
                root_dir = canon_dir_buf;
            } else {
                root_dir = root_dir_buf;
            }
        }
    }

    CevUnit *unit = cev_unit_create(primary_filename, src, src_len, NULL);
    if (unit == NULL) {
        if (has_root_pkg) {
            cev_owned_pkg_free(&root_pkg);
        }
        free(single_src);
        fprintf(stderr, "cevc: failed to initialize compilation unit\n");
        return 1;
    }
    cev_unit_set_opt_mode(unit, opt_mode);
    cev_unit_set_runtime_mode(unit, runtime_mode);
    cev_unit_set_whole_program(unit, mode == MODE_BUILD && runtime_mode != CEV_RT_NONE);
    if (sanitize_spec != NULL) {
        cev_unit_set_sanitize_flags(unit, parse_sanitize_flags(sanitize_spec));
    }

    if (has_root_pkg) {
        size_t start_i = input_is_dir ? 1u : 0u;
        for (size_t fi = start_i; fi < root_pkg.file_count; fi++) {
            if (!input_is_dir &&
                same_source_file(input_path, root_pkg.files[fi].filename)) {
                continue;
            }
            if (!cev_unit_add_root_source(unit,
                                          root_pkg.files[fi].filename,
                                          root_pkg.files[fi].src,
                                          root_pkg.files[fi].src_len)) {
                cev_unit_destroy(unit);
                cev_owned_pkg_free(&root_pkg);
                free(single_src);
                fprintf(stderr, "cevc: out of memory adding package source file\n");
                return 1;
            }
        }
    }

    CevPkgLoaderCtx pkg_loader_ctx;
    cev_pkg_loader_init(&pkg_loader_ctx, argv[0], std_dir_override, root_dir, pkg_target_os);
    cev_unit_set_pkg_loader(unit, root_dir, root_pkg_name,
                            cev_pkg_loader_cb, &pkg_loader_ctx);

    int exit_code = 0;

    if (mode == MODE_DUMP_TOKENS) {
        CevStr out = {NULL, 0u};
        if (!cev_unit_dump_tokens(unit, &out)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            fwrite(out.ptr, 1u, out.len, stdout);
        }
    } else if (mode == MODE_DUMP_AST) {
        CevStr out = {NULL, 0u};
        if (!cev_unit_dump_ast(unit, &out)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            fwrite(out.ptr, 1u, out.len, stdout);
        }
    } else if (mode == MODE_DUMP_MIR) {
        CevStr out = {NULL, 0u};
        if (!cev_unit_dump_mir(unit, &out)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            if (cev_unit_diag_count(unit) > 0u) {
                print_diagnostics(unit, input_path, src, src_len, stderr);
            }
            fwrite(out.ptr, 1u, out.len, stdout);
        }
    } else if (mode == MODE_EMIT_LL) {
        CevStr ll_src = {NULL, 0u};
        if (!cev_unit_emit_ll(unit, &ll_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            if (cev_unit_diag_count(unit) > 0u) {
                print_diagnostics(unit, input_path, src, src_len, stderr);
            }
            if (output_path != NULL) {
            if (!write_entire_file(output_path, ll_src)) {
                fprintf(stderr, "cevc: failed to write '%s'\n", output_path);
                exit_code = 1;
            }
            } else {
                fwrite(ll_src.ptr, 1u, ll_src.len, stdout);
            }
        }
    } else if (mode == MODE_EMIT_OBJ) {
        CevStr ll_src = {NULL, 0u};
        if (!cev_unit_emit_ll(unit, &ll_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            if (cev_unit_diag_count(unit) > 0u) {
                print_diagnostics(unit, input_path, src, src_len, stderr);
            }
            const char *obj_out = output_path != NULL ? output_path : "a.o";
            CevTempDir td;
            cev_temp_dir_init(&td);
            if (!cev_temp_dir_create(&td, "cevc")) {
                fprintf(stderr, "cevc: failed to create temporary build directory\n");
                exit_code = 1;
            } else {
                const char *tmp_ll = cev_temp_dir_add_file(&td, "prog.ll");
                if (tmp_ll == NULL || !write_entire_file(tmp_ll, ll_src)) {
                    fprintf(stderr, "cevc: failed to write temporary LLVM IR file\n");
                    exit_code = 1;
                } else {
                    if (keep_ll) {
                        size_t klen = strlen(obj_out) + 10u;
                        char *keep_path = (char *)malloc(klen);
                        if (keep_path == NULL) {
                            fprintf(stderr, "cevc: out of memory\n");
                            exit_code = 1;
                        } else {
                            snprintf(keep_path, klen, "%s.tmp.ll", obj_out);
                            if (!cev_proc_copy_file_utf8(tmp_ll, keep_path)) {
                                fprintf(stderr, "cevc: failed to copy kept LLVM IR to '%s'\n", keep_path);
                                exit_code = 1;
                            }
                            free(keep_path);
                        }
                    }
                    if (exit_code == 0 &&
                        !cev_driver_compile_ll_obj(tmp_ll, obj_out, cc_override,
                                                   target_triple, opt_mode,
                                                   runtime_mode == CEV_RT_NONE,
                                                   sanitize_spec,
                                                   &td)) {
                        fprintf(stderr, "cevc: object compilation failed\n");
                        exit_code = 1;
                    }
                }
                cev_temp_dir_cleanup(&td);
            }
        }
    } else if (runtime_mode == CEV_RT_NONE) {
        fprintf(stderr,
                "cevc: '--freestanding' / '--runtime=none' cannot link a hosted executable; use '-c' / '--emit-obj' or '--emit-ll'\n");
        exit_code = 2;
    } else {
        CevStr ll_src = {NULL, 0u};
        if (!cev_unit_emit_ll(unit, &ll_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            if (cev_unit_diag_count(unit) > 0u) {
                print_diagnostics(unit, input_path, src, src_len, stderr);
            }
#ifdef _WIN32
            const char *exe_out = output_path != NULL ? output_path : "a.exe";
#else
            const char *exe_out = output_path != NULL ? output_path : "a.out";
#endif
            if (runtime_mode != CEV_RT_NONE && !cev_unit_has_entry_main(unit)) {
                fprintf(stderr,
                        "cevc: cannot build executable: no 'main' entry function found (use '-c' or '--emit-ll' for library packages)\n");
                exit_code = 1;
            } else {
                CevTempDir td;
                cev_temp_dir_init(&td);
                if (!cev_temp_dir_create(&td, "cevc")) {
                    fprintf(stderr, "cevc: failed to create temporary build directory\n");
                    exit_code = 1;
                } else {
                    const char *tmp_ll = cev_temp_dir_add_file(&td, "prog.ll");
                    if (tmp_ll == NULL || !write_entire_file(tmp_ll, ll_src)) {
                        fprintf(stderr, "cevc: failed to write temporary LLVM IR file\n");
                        exit_code = 1;
                    } else {
                        if (keep_ll) {
                            size_t klen = strlen(exe_out) + 10u;
                            char *keep_path = (char *)malloc(klen);
                            if (keep_path == NULL) {
                                fprintf(stderr, "cevc: out of memory\n");
                                exit_code = 1;
                            } else {
                                snprintf(keep_path, klen, "%s.tmp.ll", exe_out);
                                if (!cev_proc_copy_file_utf8(tmp_ll, keep_path)) {
                                    fprintf(stderr, "cevc: failed to copy kept LLVM IR to '%s'\n", keep_path);
                                    exit_code = 1;
                                }
                                free(keep_path);
                            }
                        }
                        if (exit_code == 0) {
                            bool rt_stats_enabled =
                                (rt_stats_override >= 0)
                                    ? (rt_stats_override != 0)
                                    : (opt_mode == CEV_OPT_DEBUG || opt_mode == CEV_OPT_RELEASE_SAFE);
                            if (!cev_driver_compile_ll(tmp_ll, exe_out, cc_override, target_triple,
                                                       runtime_dir_override, cache_dir_override,
                                                       disable_cache, argv[0],
                                                       opt_mode, rt_backend, io_engine,
                                                       rt_stats_enabled, link_libc,
                                                       disable_lld, disable_compiler_rt,
                                                       sanitize_spec,
                                                       extra_c_list->items, extra_c_list->count,
                                                       &td)) {
                                fprintf(stderr, "cevc: LLVM IR backend compilation failed\n");
                                exit_code = 1;
                            }
                        }
                    }
                    cev_temp_dir_cleanup(&td);
                }
            }
        }
    }

    cev_unit_destroy(unit);
    cev_pkg_loader_destroy(&pkg_loader_ctx);
    if (has_root_pkg) {
        cev_owned_pkg_free(&root_pkg);
    }
    free(single_src);
    return exit_code;
}

int main(int argc, char **argv) {
    ExtraCSrcList extra_c_list;
    memset(&extra_c_list, 0, sizeof(extra_c_list));
    int rc = run_cli(argc, argv, &extra_c_list);
    free((void *)extra_c_list.items);
    return rc;
}
