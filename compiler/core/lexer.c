#include "lexer.h"

#include <ctype.h>
#include <string.h>

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    uint32_t line;
    uint32_t col;
    uint32_t file_id;
    CevArena *arena;
    CevDiagList *diags;
    CevTokenList *tokens;
} Lexer;

static bool is_ident_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_cont(unsigned char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static bool is_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static bool is_hex_digit(unsigned char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool is_bin_digit(unsigned char c) {
    return c == '0' || c == '1';
}

static bool is_oct_digit(unsigned char c) {
    return c >= '0' && c <= '7';
}

static char peek_at(const Lexer *lx, size_t ahead) {
    if (lx->pos + ahead >= lx->len) {
        return '\0';
    }
    return lx->src[lx->pos + ahead];
}

static void advance_char(Lexer *lx) {
    if (lx->pos >= lx->len) {
        return;
    }
    if (lx->src[lx->pos] == '\n') {
        lx->line++;
        lx->col = 1u;
    } else {
        lx->col++;
    }
    lx->pos++;
}

static bool push_token(Lexer *lx, CevTokenKind kind, size_t start_pos, uint32_t line, uint32_t col) {
    CevTokenList *list = lx->tokens;
    if (list->count == list->cap) {
        size_t new_cap = list->cap == 0u ? 128u : list->cap * 2u;
        CevToken *new_items = cev_arena_alloc(
            lx->arena, new_cap * sizeof(CevToken), sizeof(void *));
        if (new_items == NULL) {
            lx->diags->oom = true;
            return false;
        }
        if (list->count > 0u) {
            memcpy(new_items, list->items, list->count * sizeof(CevToken));
        }
        list->items = new_items;
        list->cap = new_cap;
    }

    size_t tok_len = lx->pos - start_pos;
    CevToken *tok = &list->items[list->count++];
    tok->kind = kind;
    tok->text = cev_str_from(lx->src + start_pos, tok_len);
    tok->span.offset = (uint32_t)start_pos;
    tok->span.len = (uint32_t)tok_len;
    tok->span.line = line;
    tok->span.col = col;
    tok->span.file_id = lx->file_id;
    return true;
}

static void skip_ws_and_comments(Lexer *lx) {
    for (;;) {
        char c = peek_at(lx, 0u);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            advance_char(lx);
            continue;
        }
        if (c == '/' && peek_at(lx, 1u) == '/') {
            advance_char(lx);
            advance_char(lx);
            while (lx->pos < lx->len && peek_at(lx, 0u) != '\n') {
                advance_char(lx);
            }
            continue;
        }
        if (c == '/' && peek_at(lx, 1u) == '*') {
            uint32_t start_line = lx->line;
            uint32_t start_col = lx->col;
            size_t start_pos = lx->pos;
            advance_char(lx);
            advance_char(lx);
            bool closed = false;
            while (lx->pos < lx->len) {
                if (peek_at(lx, 0u) == '*' && peek_at(lx, 1u) == '/') {
                    advance_char(lx);
                    advance_char(lx);
                    closed = true;
                    break;
                }
                advance_char(lx);
            }
            if (!closed) {
                CevSpan sp = {(uint32_t)start_pos, 2u, start_line, start_col, lx->file_id};
                cev_diag_errorf(lx->diags, sp, "unterminated block comment");
                return;
            }
            continue;
        }
        break;
    }
}

static CevTokenKind keyword_or_ident(CevStr text) {
    if (cev_str_eq_cstr(text, "pub")) return TOK_KW_PUB;
    if (cev_str_eq_cstr(text, "import")) return TOK_KW_IMPORT;
    if (cev_str_eq_cstr(text, "fn")) return TOK_KW_FN;
    if (cev_str_eq_cstr(text, "sync")) return TOK_KW_SYNC;
    if (cev_str_eq_cstr(text, "inline")) return TOK_KW_INLINE;
    if (cev_str_eq_cstr(text, "comptime")) return TOK_KW_COMPTIME;
    if (cev_str_eq_cstr(text, "reentrant")) return TOK_KW_REENTRANT;
    if (cev_str_eq_cstr(text, "receive")) return TOK_KW_RECEIVE;
    if (cev_str_eq_cstr(text, "reply")) return TOK_KW_REPLY;
    if (cev_str_eq_cstr(text, "extern")) return TOK_KW_EXTERN;
    if (cev_str_eq_cstr(text, "struct")) return TOK_KW_STRUCT;
    if (cev_str_eq_cstr(text, "enum")) return TOK_KW_ENUM;
    if (cev_str_eq_cstr(text, "typedef")) return TOK_KW_TYPEDEF;
    if (cev_str_eq_cstr(text, "global")) return TOK_KW_GLOBAL;
    if (cev_str_eq_cstr(text, "var")) return TOK_KW_VAR;
    if (cev_str_eq_cstr(text, "const")) return TOK_KW_CONST;
    if (cev_str_eq_cstr(text, "if")) return TOK_KW_IF;
    if (cev_str_eq_cstr(text, "else")) return TOK_KW_ELSE;
    if (cev_str_eq_cstr(text, "switch")) return TOK_KW_SWITCH;
    if (cev_str_eq_cstr(text, "case")) return TOK_KW_CASE;
    if (cev_str_eq_cstr(text, "while")) return TOK_KW_WHILE;
    if (cev_str_eq_cstr(text, "for")) return TOK_KW_FOR;
    if (cev_str_eq_cstr(text, "in")) return TOK_KW_IN;
    if (cev_str_eq_cstr(text, "break")) return TOK_KW_BREAK;
    if (cev_str_eq_cstr(text, "continue")) return TOK_KW_CONTINUE;
    if (cev_str_eq_cstr(text, "return")) return TOK_KW_RETURN;
    if (cev_str_eq_cstr(text, "defer")) return TOK_KW_DEFER;
    if (cev_str_eq_cstr(text, "errdefer")) return TOK_KW_ERRDEFER;
    if (cev_str_eq_cstr(text, "spawn")) return TOK_KW_SPAWN;
    if (cev_str_eq_cstr(text, "await")) return TOK_KW_AWAIT;
    if (cev_str_eq_cstr(text, "move")) return TOK_KW_MOVE;
    if (cev_str_eq_cstr(text, "true")) return TOK_KW_TRUE;
    if (cev_str_eq_cstr(text, "false")) return TOK_KW_FALSE;
    if (cev_str_eq_cstr(text, "null")) return TOK_KW_NULL;
    return TOK_IDENT;
}

static bool lex_prefixed_int(Lexer *lx,
                             size_t start_pos,
                             uint32_t line,
                             uint32_t col,
                             const char *radix_name,
                             bool (*pred)(unsigned char)) {
    advance_char(lx);
    advance_char(lx);
    size_t digits = 0u;
    while (lx->pos < lx->len) {
        unsigned char ch = (unsigned char)peek_at(lx, 0u);
        if (pred(ch) || ch == '_') {
            if (ch != '_') digits++;
            advance_char(lx);
        } else {
            break;
        }
    }
    if (digits == 0u || is_ident_cont((unsigned char)peek_at(lx, 0u))) {
        while (lx->pos < lx->len && is_ident_cont((unsigned char)peek_at(lx, 0u))) {
            advance_char(lx);
        }
        CevSpan sp = {(uint32_t)start_pos, (uint32_t)(lx->pos - start_pos), line, col, lx->file_id};
        cev_diag_errorf(lx->diags, sp, "invalid %s integer literal", radix_name);
        return push_token(lx, TOK_ERROR, start_pos, line, col);
    }
    return push_token(lx, TOK_INT_LIT, start_pos, line, col);
}

static bool lex_number(Lexer *lx, size_t start_pos, uint32_t line, uint32_t col) {
    CevTokenKind kind = TOK_INT_LIT;
    if (peek_at(lx, 0u) == '0') {
        char p1 = peek_at(lx, 1u);
        if (p1 == 'x' || p1 == 'X') {
            return lex_prefixed_int(lx, start_pos, line, col, "hex", is_hex_digit);
        }
        if (p1 == 'b' || p1 == 'B') {
            return lex_prefixed_int(lx, start_pos, line, col, "binary", is_bin_digit);
        }
        if (p1 == 'o' || p1 == 'O') {
            return lex_prefixed_int(lx, start_pos, line, col, "octal", is_oct_digit);
        }
    }

    while (lx->pos < lx->len) {
        unsigned char ch = (unsigned char)peek_at(lx, 0u);
        if (is_digit(ch) || ch == '_') {
            advance_char(lx);
        } else {
            break;
        }
    }

    if (peek_at(lx, 0u) == '.' && is_digit((unsigned char)peek_at(lx, 1u))) {
        kind = TOK_FLOAT_LIT;
        advance_char(lx);
        while (lx->pos < lx->len) {
            unsigned char ch = (unsigned char)peek_at(lx, 0u);
            if (is_digit(ch) || ch == '_') {
                advance_char(lx);
            } else {
                break;
            }
        }
    }

    if (peek_at(lx, 0u) == 'e' || peek_at(lx, 0u) == 'E') {
        kind = TOK_FLOAT_LIT;
        advance_char(lx);
        char sign = peek_at(lx, 0u);
        if (sign == '+' || sign == '-') {
            advance_char(lx);
        }
        size_t exp_digits = 0u;
        while (lx->pos < lx->len) {
            unsigned char ch = (unsigned char)peek_at(lx, 0u);
            if (is_digit(ch) || ch == '_') {
                if (ch != '_') exp_digits++;
                advance_char(lx);
            } else {
                break;
            }
        }
        if (exp_digits == 0u || is_ident_cont((unsigned char)peek_at(lx, 0u))) {
            while (lx->pos < lx->len && is_ident_cont((unsigned char)peek_at(lx, 0u))) {
                advance_char(lx);
            }
            CevSpan sp = {(uint32_t)start_pos, (uint32_t)(lx->pos - start_pos), line, col, lx->file_id};
            cev_diag_errorf(lx->diags, sp, "invalid floating-point exponent");
            return push_token(lx, TOK_ERROR, start_pos, line, col);
        }
    }

    return push_token(lx, kind, start_pos, line, col);
}

static bool lex_string(Lexer *lx, size_t start_pos, uint32_t line, uint32_t col) {
    advance_char(lx);
    while (lx->pos < lx->len) {
        char c = peek_at(lx, 0u);
        if (c == '"') {
            advance_char(lx);
            return push_token(lx, TOK_STR_LIT, start_pos, line, col);
        }
        if (c == '\n') {
            break;
        }
        if (c == '\\') {
            advance_char(lx);
            if (lx->pos < lx->len && peek_at(lx, 0u) != '\n') {
                advance_char(lx);
            }
            continue;
        }
        advance_char(lx);
    }
    CevSpan sp = {(uint32_t)start_pos, (uint32_t)(lx->pos - start_pos), line, col, lx->file_id};
    cev_diag_errorf(lx->diags, sp, "unterminated string literal");
    return push_token(lx, TOK_ERROR, start_pos, line, col);
}

static bool lex_char(Lexer *lx, size_t start_pos, uint32_t line, uint32_t col) {
    advance_char(lx);
    while (lx->pos < lx->len) {
        char c = peek_at(lx, 0u);
        if (c == '\'') {
            advance_char(lx);
            return push_token(lx, TOK_CHAR_LIT, start_pos, line, col);
        }
        if (c == '\n') {
            break;
        }
        if (c == '\\') {
            advance_char(lx);
            if (lx->pos < lx->len && peek_at(lx, 0u) != '\n') {
                advance_char(lx);
            }
            continue;
        }
        advance_char(lx);
    }
    CevSpan sp = {(uint32_t)start_pos, (uint32_t)(lx->pos - start_pos), line, col, lx->file_id};
    cev_diag_errorf(lx->diags, sp, "unterminated character literal");
    return push_token(lx, TOK_ERROR, start_pos, line, col);
}

static bool lex_one(Lexer *lx) {
    size_t start_pos = lx->pos;
    uint32_t line = lx->line;
    uint32_t col = lx->col;
    char c = peek_at(lx, 0u);

    if (is_ident_start((unsigned char)c)) {
        while (lx->pos < lx->len && is_ident_cont((unsigned char)peek_at(lx, 0u))) {
            advance_char(lx);
        }
        CevStr text = cev_str_from(lx->src + start_pos, lx->pos - start_pos);
        return push_token(lx, keyword_or_ident(text), start_pos, line, col);
    }

    if (c == '@') {
        advance_char(lx);
        if (!is_ident_start((unsigned char)peek_at(lx, 0u))) {
            CevSpan sp = {(uint32_t)start_pos, 1u, line, col, lx->file_id};
            cev_diag_errorf(lx->diags, sp, "expected builtin identifier after '@'");
            return push_token(lx, TOK_ERROR, start_pos, line, col);
        }
        while (lx->pos < lx->len && is_ident_cont((unsigned char)peek_at(lx, 0u))) {
            advance_char(lx);
        }
        return push_token(lx, TOK_BUILTIN, start_pos, line, col);
    }

    if (is_digit((unsigned char)c)) {
        return lex_number(lx, start_pos, line, col);
    }

    if (c == '"') {
        return lex_string(lx, start_pos, line, col);
    }

    if (c == '\'') {
        return lex_char(lx, start_pos, line, col);
    }

    advance_char(lx);
    char next = peek_at(lx, 0u);

    switch (c) {
    case '(': return push_token(lx, TOK_LPAREN, start_pos, line, col);
    case ')': return push_token(lx, TOK_RPAREN, start_pos, line, col);
    case '{': return push_token(lx, TOK_LBRACE, start_pos, line, col);
    case '}': return push_token(lx, TOK_RBRACE, start_pos, line, col);
    case '[': return push_token(lx, TOK_LBRACKET, start_pos, line, col);
    case ']': return push_token(lx, TOK_RBRACKET, start_pos, line, col);
    case ',': return push_token(lx, TOK_COMMA, start_pos, line, col);
    case ':': return push_token(lx, TOK_COLON, start_pos, line, col);
    case ';': return push_token(lx, TOK_SEMI, start_pos, line, col);
    case '^':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_CARET_EQ, start_pos, line, col); }
        return push_token(lx, TOK_CARET, start_pos, line, col);
    case '/':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_SLASH_EQ, start_pos, line, col); }
        return push_token(lx, TOK_SLASH, start_pos, line, col);
    case '%':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_PERCENT_EQ, start_pos, line, col); }
        return push_token(lx, TOK_PERCENT, start_pos, line, col);
    case '~': return push_token(lx, TOK_TILDE, start_pos, line, col);

    case '.':
        if (next == '*') { advance_char(lx); return push_token(lx, TOK_DOT_STAR, start_pos, line, col); }
        if (next == '&') { advance_char(lx); return push_token(lx, TOK_DOT_AMP, start_pos, line, col); }
        if (next == '@') { advance_char(lx); return push_token(lx, TOK_DOT_AT, start_pos, line, col); }
        if (next == '.') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '.') {
                advance_char(lx);
                return push_token(lx, TOK_ELLIPSIS, start_pos, line, col);
            }
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_DOT_DOT_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_DOT_DOT, start_pos, line, col);
        }
        if (next == '?') { advance_char(lx); return push_token(lx, TOK_DOT_QUESTION, start_pos, line, col); }
        return push_token(lx, TOK_DOT, start_pos, line, col);

    case '?':
        return push_token(lx, TOK_QUESTION, start_pos, line, col);

    case '+':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_PLUS_EQ, start_pos, line, col); }
        if (next == '%') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_PLUS_WRAP_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_PLUS_WRAP, start_pos, line, col);
        }
        if (next == '|') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_PLUS_SAT_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_PLUS_SAT, start_pos, line, col);
        }
        return push_token(lx, TOK_PLUS, start_pos, line, col);

    case '-':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_MINUS_EQ, start_pos, line, col); }
        if (next == '%') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_MINUS_WRAP_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_MINUS_WRAP, start_pos, line, col);
        }
        if (next == '|') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_MINUS_SAT_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_MINUS_SAT, start_pos, line, col);
        }
        return push_token(lx, TOK_MINUS, start_pos, line, col);

    case '*':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_STAR_EQ, start_pos, line, col); }
        if (next == '%') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_STAR_WRAP_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_STAR_WRAP, start_pos, line, col);
        }
        if (next == '|') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_STAR_SAT_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_STAR_SAT, start_pos, line, col);
        }
        return push_token(lx, TOK_STAR, start_pos, line, col);

    case '&':
        if (next == '&') { advance_char(lx); return push_token(lx, TOK_AND_AND, start_pos, line, col); }
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_AMP_EQ, start_pos, line, col); }
        return push_token(lx, TOK_AMP, start_pos, line, col);

    case '|':
        if (next == '|') { advance_char(lx); return push_token(lx, TOK_OR_OR, start_pos, line, col); }
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_PIPE_EQ, start_pos, line, col); }
        return push_token(lx, TOK_PIPE, start_pos, line, col);

    case '=':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_EQ_EQ, start_pos, line, col); }
        return push_token(lx, TOK_ASSIGN, start_pos, line, col);

    case '!':
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_NEQ, start_pos, line, col); }
        return push_token(lx, TOK_BANG, start_pos, line, col);

    case '<':
        if (next == '<') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_SHL_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_SHL, start_pos, line, col);
        }
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_LE, start_pos, line, col); }
        return push_token(lx, TOK_LT, start_pos, line, col);

    case '>':
        if (next == '>') {
            advance_char(lx);
            if (peek_at(lx, 0u) == '=') {
                advance_char(lx);
                return push_token(lx, TOK_SHR_EQ, start_pos, line, col);
            }
            return push_token(lx, TOK_SHR, start_pos, line, col);
        }
        if (next == '=') { advance_char(lx); return push_token(lx, TOK_GE, start_pos, line, col); }
        return push_token(lx, TOK_GT, start_pos, line, col);

    default: {
        CevSpan sp = {(uint32_t)start_pos, 1u, line, col, lx->file_id};
        cev_diag_errorf(lx->diags, sp, "unexpected character '%c' (0x%02x)",
                        isprint((unsigned char)c) ? c : '?', (unsigned char)c);
        return push_token(lx, TOK_ERROR, start_pos, line, col);
    }
    }
}

bool cev_lex_file(const char *src,
                  size_t src_len,
                  uint32_t file_id,
                  CevArena *arena,
                  CevDiagList *diags,
                  CevTokenList *out_tokens) {
    if (src == NULL || arena == NULL || diags == NULL || out_tokens == NULL) {
        return false;
    }

    out_tokens->items = NULL;
    out_tokens->count = 0u;
    out_tokens->cap = 0u;

    Lexer lx;
    lx.src = src;
    lx.len = src_len;
    lx.pos = 0u;
    lx.line = 1u;
    lx.col = 1u;
    lx.file_id = file_id;
    lx.arena = arena;
    lx.diags = diags;
    lx.tokens = out_tokens;

    while (lx.pos < lx.len) {
        skip_ws_and_comments(&lx);
        if (lx.pos >= lx.len) {
            break;
        }
        if (!lex_one(&lx)) {
            return false;
        }
    }

    return push_token(&lx, TOK_EOF, lx.pos, lx.line, lx.col);
}

const char *cev_token_kind_name(CevTokenKind kind) {
    switch (kind) {
    case TOK_EOF: return "EOF";
    case TOK_ERROR: return "ERROR";
    case TOK_IDENT: return "IDENT";
    case TOK_INT_LIT: return "INT";
    case TOK_FLOAT_LIT: return "FLOAT";
    case TOK_STR_LIT: return "STR";
    case TOK_CHAR_LIT: return "CHAR";
    case TOK_BUILTIN: return "BUILTIN";
    case TOK_KW_PUB: return "pub";
    case TOK_KW_IMPORT: return "import";
    case TOK_KW_FN: return "fn";
    case TOK_KW_SYNC: return "sync";
    case TOK_KW_INLINE: return "inline";
    case TOK_KW_COMPTIME: return "comptime";
    case TOK_KW_REENTRANT: return "reentrant";
    case TOK_KW_RECEIVE: return "receive";
    case TOK_KW_REPLY: return "reply";
    case TOK_KW_EXTERN: return "extern";
    case TOK_KW_STRUCT: return "struct";
    case TOK_KW_ENUM: return "enum";
    case TOK_KW_TYPEDEF: return "typedef";
    case TOK_KW_GLOBAL: return "global";
    case TOK_KW_VAR: return "var";
    case TOK_KW_CONST: return "const";
    case TOK_KW_IF: return "if";
    case TOK_KW_ELSE: return "else";
    case TOK_KW_SWITCH: return "switch";
    case TOK_KW_CASE: return "case";
    case TOK_KW_WHILE: return "while";
    case TOK_KW_FOR: return "for";
    case TOK_KW_IN: return "in";
    case TOK_KW_BREAK: return "break";
    case TOK_KW_CONTINUE: return "continue";
    case TOK_KW_RETURN: return "return";
    case TOK_KW_DEFER: return "defer";
    case TOK_KW_ERRDEFER: return "errdefer";
    case TOK_KW_SPAWN: return "spawn";
    case TOK_KW_AWAIT: return "await";
    case TOK_KW_MOVE: return "move";
    case TOK_KW_TRUE: return "true";
    case TOK_KW_FALSE: return "false";
    case TOK_KW_NULL: return "null";
    case TOK_LPAREN: return "(";
    case TOK_RPAREN: return ")";
    case TOK_LBRACE: return "{";
    case TOK_RBRACE: return "}";
    case TOK_LBRACKET: return "[";
    case TOK_RBRACKET: return "]";
    case TOK_COMMA: return ",";
    case TOK_COLON: return ":";
    case TOK_SEMI: return ";";
    case TOK_ASSIGN: return "=";
    case TOK_DOT_STAR: return ".*";
    case TOK_DOT_AMP: return ".&";
    case TOK_DOT_AT: return ".@";
    case TOK_ELLIPSIS: return "...";
    case TOK_DOT_DOT_EQ: return "..=";
    case TOK_DOT_DOT: return "..";
    case TOK_DOT_QUESTION: return ".?";
    case TOK_DOT: return ".";
    case TOK_BANG: return "!";
    case TOK_QUESTION: return "?";
    case TOK_PLUS: return "+";
    case TOK_MINUS: return "-";
    case TOK_STAR: return "*";
    case TOK_SLASH: return "/";
    case TOK_PERCENT: return "%";
    case TOK_PLUS_WRAP: return "+%";
    case TOK_MINUS_WRAP: return "-%";
    case TOK_STAR_WRAP: return "*%";
    case TOK_PLUS_SAT: return "+|";
    case TOK_MINUS_SAT: return "-|";
    case TOK_STAR_SAT: return "*|";
    case TOK_AMP: return "&";
    case TOK_PIPE: return "|";
    case TOK_CARET: return "^";
    case TOK_SHL: return "<<";
    case TOK_SHR: return ">>";
    case TOK_EQ_EQ: return "==";
    case TOK_NEQ: return "!=";
    case TOK_LT: return "<";
    case TOK_LE: return "<=";
    case TOK_GT: return ">";
    case TOK_GE: return ">=";
    case TOK_AND_AND: return "&&";
    case TOK_OR_OR: return "||";
    case TOK_PLUS_EQ: return "+=";
    case TOK_MINUS_EQ: return "-=";
    case TOK_STAR_EQ: return "*=";
    case TOK_SLASH_EQ: return "/=";
    case TOK_PERCENT_EQ: return "%=";
    case TOK_PLUS_WRAP_EQ: return "+%=";
    case TOK_MINUS_WRAP_EQ: return "-%=";
    case TOK_STAR_WRAP_EQ: return "*%=";
    case TOK_PLUS_SAT_EQ: return "+|=";
    case TOK_MINUS_SAT_EQ: return "-|=";
    case TOK_STAR_SAT_EQ: return "*|=";
    case TOK_AMP_EQ: return "&=";
    case TOK_PIPE_EQ: return "|=";
    case TOK_CARET_EQ: return "^=";
    case TOK_SHL_EQ: return "<<=";
    case TOK_SHR_EQ: return ">>=";
    case TOK_TILDE: return "~";
    }
    return "<unknown>";
}

bool cev_lex(const char *src,
             size_t src_len,
             CevArena *arena,
             CevDiagList *diags,
             CevTokenList *out_tokens) {
    return cev_lex_file(src, src_len, 0u, arena, diags, out_tokens);
}
