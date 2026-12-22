#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "cev_core.h"
#include "driver.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    MODE_BUILD = 0,
    MODE_DUMP_TOKENS,
    MODE_DUMP_AST,
    MODE_DUMP_MIR,
    MODE_EMIT_C,
    MODE_EMIT_LL,
    MODE_EMIT_OBJ
} CliMode;

typedef enum {
    BACKEND_LL = 0,
    BACKEND_C
} CliBackend;

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *fp = fopen(path, "rb");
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
    FILE *fp = fopen(path, "wb");
    if (fp == NULL) {
        return false;
    }
    size_t written = data.len > 0u ? fwrite(data.ptr, 1u, data.len, fp) : 0u;
    bool ok = (written == data.len) && !ferror(fp);
    if (fclose(fp) != 0) {
        ok = false;
    }
    return ok;
}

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
    fprintf(out, " %4u | %.*s\n", span.line, (int)line_len, src + line_start);
    fputs("      | ", out);

    size_t caret_start = (size_t)span.offset - line_start;
    if (caret_start > line_len) {
        caret_start = line_len;
    }
    for (size_t i = 0u; i < caret_start; i++) {
        fputc(src[line_start + i] == '\t' ? '\t' : ' ', out);
    }

    size_t underline_len = span.len > 0u ? (size_t)span.len : 1u;
    if (caret_start + underline_len > line_len) {
        underline_len = line_len > caret_start ? (line_len - caret_start) : 1u;
    }
    if (underline_len == 0u) {
        underline_len = 1u;
    }
    for (size_t i = 0u; i < underline_len; i++) {
        fputc(marker, out);
    }
    fputc('\n', out);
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
        fprintf(out, "%s:%u:%u: %s: %s\n",
                filename, d->span.line, d->span.col, sev, d->msg);
        render_snippet(src, src_len, d->span, '^', out);
        if (d->has_note && d->note_msg != NULL) {
            fprintf(out, "%s:%u:%u: note: %s\n",
                    filename, d->note_span.line, d->note_span.col, d->note_msg);
            render_snippet(src, src_len, d->note_span, '~', out);
        }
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

static bool parse_runtime_mode(const char *s, CevRuntimeMode *out_mode) {
    if (strcmp(s, "hosted") == 0) {
        *out_mode = CEV_RT_HOSTED;
        return true;
    }
    if (strcmp(s, "none") == 0) {
        *out_mode = CEV_RT_NONE;
        return true;
    }
    return false;
}

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage:\n"
            "  cevc <file.cev> [-o <output>] [-O Debug|ReleaseSafe|ReleaseFast|ReleaseSmall]\n"
            "       [--backend ll|c] [--cc <compiler>] [--runtime-dir <dir>] [--c-src <file.c>]\n"
            "       [--rt-stats | --no-rt-stats] [--link-libc | -lc] [--keep-ll] [--keep-c]\n"
            "  cevc -c | --emit-obj <file.cev> [-o <out.o>] [-O <mode>] [--target <triple>] [--freestanding | --runtime=none|hosted]\n"
            "  cevc --emit-ll <file.cev> [-O <mode>] [--freestanding | --runtime=none|hosted] [-o <out.ll>]\n"
            "  cevc --emit-c <file.cev> [-o <out.c>]\n"
            "  cevc --dump-ast <file.cev>\n"
            "  cevc --dump-mir <file.cev>\n"
            "  cevc --dump-tokens <file.cev>\n");
}

int main(int argc, char **argv) {
    CliMode mode = MODE_BUILD;
    CliBackend backend = BACKEND_LL;
    CevOptMode opt_mode = CEV_OPT_DEBUG;
    CevRuntimeMode runtime_mode = CEV_RT_HOSTED;
    const char *input_path = NULL;
    const char *output_path = NULL;
    const char *cc_override = NULL;
    const char *target_triple = NULL;
    const char *runtime_dir_override = NULL;
    const char *extra_c_srcs[16];
    size_t extra_c_count = 0u;
    bool keep_c = false;
    bool keep_ll = false;
    int rt_stats_override = -1; /* -1: auto by opt_mode, 0: force off, 1: force on */
    bool link_libc = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dump-ast") == 0) {
            mode = MODE_DUMP_AST;
        } else if (strcmp(argv[i], "--dump-mir") == 0) {
            mode = MODE_DUMP_MIR;
        } else if (strcmp(argv[i], "--dump-tokens") == 0) {
            mode = MODE_DUMP_TOKENS;
        } else if (strcmp(argv[i], "--emit-c") == 0) {
            mode = MODE_EMIT_C;
        } else if (strcmp(argv[i], "--emit-ll") == 0) {
            mode = MODE_EMIT_LL;
        } else if (strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--emit-obj") == 0) {
            mode = MODE_EMIT_OBJ;
        } else if (strcmp(argv[i], "--freestanding") == 0) {
            runtime_mode = CEV_RT_NONE;
        } else if (strncmp(argv[i], "--runtime=", 10) == 0) {
            const char *rm = argv[i] + 10;
            if (!parse_runtime_mode(rm, &runtime_mode)) {
                fprintf(stderr,
                        "cevc: unknown runtime mode '%s' (expected 'hosted' or 'none')\n",
                        rm);
                return 2;
            }
        } else if (strcmp(argv[i], "--runtime") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--runtime'\n");
                return 2;
            }
            const char *rm = argv[++i];
            if (!parse_runtime_mode(rm, &runtime_mode)) {
                fprintf(stderr,
                        "cevc: unknown runtime mode '%s' (expected 'hosted' or 'none')\n",
                        rm);
                return 2;
            }
        } else if (strcmp(argv[i], "--keep-c") == 0) {
            keep_c = true;
        } else if (strcmp(argv[i], "--keep-ll") == 0) {
            keep_ll = true;
        } else if (strcmp(argv[i], "--rt-stats") == 0) {
            rt_stats_override = 1;
        } else if (strcmp(argv[i], "--no-rt-stats") == 0) {
            rt_stats_override = 0;
        } else if (strcmp(argv[i], "--link-libc") == 0 || strcmp(argv[i], "-lc") == 0) {
            link_libc = true;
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
            if (extra_c_count >= 16u) {
                fprintf(stderr, "cevc: too many '--c-src' inputs (max 16)\n");
                return 2;
            }
            extra_c_srcs[extra_c_count++] = argv[++i];
        } else if (strcmp(argv[i], "--backend") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--backend'\n");
                return 2;
            }
            const char *b = argv[++i];
            if (strcmp(b, "ll") == 0) {
                backend = BACKEND_LL;
            } else if (strcmp(b, "c") == 0) {
                backend = BACKEND_C;
            } else {
                fprintf(stderr, "cevc: unknown backend '%s' (expected 'll' or 'c')\n", b);
                return 2;
            }
        } else if (strcmp(argv[i], "--runtime-dir") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "cevc: missing argument after '--runtime-dir'\n");
                return 2;
            }
            runtime_dir_override = argv[++i];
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

    if (input_path == NULL) {
        print_usage(stderr);
        return 2;
    }

    size_t src_len = 0u;
    char *src = read_entire_file(input_path, &src_len);
    if (src == NULL) {
        fprintf(stderr, "cevc: failed to read '%s'\n", input_path);
        return 1;
    }

    CevUnit *unit = cev_unit_create(input_path, src, src_len, NULL);
    if (unit == NULL) {
        free(src);
        fprintf(stderr, "cevc: failed to initialize compilation unit\n");
        return 1;
    }
    cev_unit_set_opt_mode(unit, opt_mode);
    cev_unit_set_runtime_mode(unit, runtime_mode);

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
            fwrite(out.ptr, 1u, out.len, stdout);
        }
    } else if (mode == MODE_EMIT_LL) {
        CevStr ll_src = {NULL, 0u};
        if (!cev_unit_emit_ll(unit, &ll_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else if (output_path != NULL) {
            if (!write_entire_file(output_path, ll_src)) {
                fprintf(stderr, "cevc: failed to write '%s'\n", output_path);
                exit_code = 1;
            }
        } else {
            fwrite(ll_src.ptr, 1u, ll_src.len, stdout);
        }
    } else if (mode == MODE_EMIT_OBJ) {
        CevStr ll_src = {NULL, 0u};
        if (!cev_unit_emit_ll(unit, &ll_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
            const char *obj_out = output_path != NULL ? output_path : "a.o";
            size_t tmp_len = strlen(obj_out) + 10u;
            char *tmp_ll = malloc(tmp_len);
            if (tmp_ll == NULL) {
                fprintf(stderr, "cevc: out of memory\n");
                exit_code = 1;
            } else {
                snprintf(tmp_ll, tmp_len, "%s.tmp.ll", obj_out);
                if (!write_entire_file(tmp_ll, ll_src)) {
                    fprintf(stderr, "cevc: failed to write temporary LLVM IR file '%s'\n", tmp_ll);
                    exit_code = 1;
                } else {
                    if (!cev_driver_compile_ll_obj(tmp_ll, obj_out, cc_override,
                                                   target_triple, opt_mode,
                                                   runtime_mode == CEV_RT_NONE)) {
                        fprintf(stderr, "cevc: object compilation failed\n");
                        exit_code = 1;
                    }
                    if (!keep_ll) {
                        remove(tmp_ll);
                    }
                }
                free(tmp_ll);
            }
        }
    } else if (mode == MODE_EMIT_C) {
        CevStr c_src = {NULL, 0u};
        if (!cev_unit_emit_c(unit, &c_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else if (output_path != NULL) {
            if (!write_entire_file(output_path, c_src)) {
                fprintf(stderr, "cevc: failed to write '%s'\n", output_path);
                exit_code = 1;
            }
        } else {
            fwrite(c_src.ptr, 1u, c_src.len, stdout);
        }
    } else if (runtime_mode == CEV_RT_NONE) {
        fprintf(stderr,
                "cevc: '--freestanding' / '--runtime=none' cannot link a hosted executable; use '-c' / '--emit-obj' or '--emit-ll'\n");
        exit_code = 2;
    } else if (backend == BACKEND_LL) {
        CevStr ll_src = {NULL, 0u};
        if (!cev_unit_emit_ll(unit, &ll_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
#ifdef _WIN32
            const char *exe_out = output_path != NULL ? output_path : "a.exe";
#else
            const char *exe_out = output_path != NULL ? output_path : "a.out";
#endif
            size_t tmp_len = strlen(exe_out) + 10u;
            char *tmp_ll = malloc(tmp_len);
            if (tmp_ll == NULL) {
                fprintf(stderr, "cevc: out of memory\n");
                exit_code = 1;
            } else {
                snprintf(tmp_ll, tmp_len, "%s.tmp.ll", exe_out);
                if (!write_entire_file(tmp_ll, ll_src)) {
                    fprintf(stderr, "cevc: failed to write temporary LLVM IR file '%s'\n", tmp_ll);
                    exit_code = 1;
                } else {
                    bool rt_stats_enabled =
                        (rt_stats_override >= 0)
                            ? (rt_stats_override != 0)
                            : (opt_mode == CEV_OPT_DEBUG || opt_mode == CEV_OPT_RELEASE_SAFE);
                    if (!cev_driver_compile_ll(tmp_ll, exe_out, cc_override,
                                               runtime_dir_override, argv[0],
                                               opt_mode, rt_stats_enabled, link_libc,
                                               extra_c_srcs, extra_c_count)) {
                        fprintf(stderr, "cevc: LLVM IR backend compilation failed\n");
                        exit_code = 1;
                    }
                    if (!keep_ll) {
                        remove(tmp_ll);
                    }
                }
                free(tmp_ll);
            }
        }
    } else {
        CevStr c_src = {NULL, 0u};
        if (!cev_unit_emit_c(unit, &c_src)) {
            print_diagnostics(unit, input_path, src, src_len, stderr);
            exit_code = 1;
        } else {
#ifdef _WIN32
            const char *exe_out = output_path != NULL ? output_path : "a.exe";
#else
            const char *exe_out = output_path != NULL ? output_path : "a.out";
#endif
            size_t tmp_len = strlen(exe_out) + 8u;
            char *tmp_c = malloc(tmp_len);
            if (tmp_c == NULL) {
                fprintf(stderr, "cevc: out of memory\n");
                exit_code = 1;
            } else {
                snprintf(tmp_c, tmp_len, "%s.tmp.c", exe_out);
                if (!write_entire_file(tmp_c, c_src)) {
                    fprintf(stderr, "cevc: failed to write temporary C file '%s'\n", tmp_c);
                    exit_code = 1;
                } else {
                    if (!cev_driver_compile_c(tmp_c, exe_out, cc_override,
                                              opt_mode, extra_c_srcs, extra_c_count)) {
                        fprintf(stderr, "cevc: C backend compilation failed\n");
                        exit_code = 1;
                    }
                    if (!keep_c) {
                        remove(tmp_c);
                    }
                }
                free(tmp_c);
            }
        }
    }

    cev_unit_destroy(unit);
    free(src);
    return exit_code;
}
