#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "arena.h"
#include "ast.h"
#include "diag.h"
#include "lexer.h"
#include "parser.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    MODE_NONE = 0,
    MODE_DUMP_TOKENS,
    MODE_DUMP_AST
} CliMode;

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

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage:\n"
            "  cevc --dump-ast <file.cev>\n"
            "  cevc --dump-tokens <file.cev>\n");
}

static void dump_tokens(const CevTokenList *tokens, FILE *out) {
    for (size_t i = 0u; i < tokens->count; i++) {
        const CevToken *t = &tokens->items[i];
        fprintf(out, "%4u:%-3u %-8s ",
                t->span.line, t->span.col, cev_token_kind_name(t->kind));
        fwrite(t->text.ptr, 1u, t->text.len, out);
        fputc('\n', out);
    }
}

int main(int argc, char **argv) {
    CliMode mode = MODE_NONE;
    const char *input_path = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--dump-ast") == 0) {
            mode = MODE_DUMP_AST;
        } else if (strcmp(argv[i], "--dump-tokens") == 0) {
            mode = MODE_DUMP_TOKENS;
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

    if (mode == MODE_NONE || input_path == NULL) {
        print_usage(stderr);
        return 2;
    }

    size_t src_len = 0u;
    char *src = read_entire_file(input_path, &src_len);
    if (src == NULL) {
        fprintf(stderr, "cevc: failed to read '%s'\n", input_path);
        return 1;
    }

    CevArena arena;
    if (!cev_arena_init(&arena, 0u)) {
        free(src);
        fprintf(stderr, "cevc: failed to initialize arena\n");
        return 1;
    }

    CevDiagList diags;
    cev_diag_init(&diags, &arena, input_path);

    CevTokenList tokens;
    if (!cev_lex(src, src_len, &arena, &diags, &tokens)) {
        cev_diag_print_all(&diags, stderr);
        cev_arena_destroy(&arena);
        free(src);
        return 1;
    }

    if (diags.count > 0u || diags.oom) {
        cev_diag_print_all(&diags, stderr);
        cev_arena_destroy(&arena);
        free(src);
        return 1;
    }

    if (mode == MODE_DUMP_TOKENS) {
        dump_tokens(&tokens, stdout);
        cev_arena_destroy(&arena);
        free(src);
        return 0;
    }

    CevProgram prog;
    if (!cev_parse(&tokens, &arena, &diags, &prog) || diags.count > 0u || diags.oom) {
        cev_diag_print_all(&diags, stderr);
        cev_arena_destroy(&arena);
        free(src);
        return 1;
    }

    cev_ast_dump(&prog, stdout);
    cev_arena_destroy(&arena);
    free(src);
    return 0;
}
