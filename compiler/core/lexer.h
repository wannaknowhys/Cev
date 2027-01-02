#ifndef CEV_LEXER_H
#define CEV_LEXER_H

#include "arena.h"
#include "diag.h"

typedef enum {
    TOK_EOF = 0,
    TOK_ERROR,

    /* Identifiers, literals, builtins */
    TOK_IDENT,
    TOK_INT_LIT,
    TOK_FLOAT_LIT,
    TOK_STR_LIT,
    TOK_CHAR_LIT,
    TOK_BUILTIN, /* @ident */

    /* Keywords */
    TOK_KW_PUB,
    TOK_KW_IMPORT,
    TOK_KW_FN,
    TOK_KW_SYNC,
    TOK_KW_INLINE,
    TOK_KW_COMPTIME,
    TOK_KW_REENTRANT,
    TOK_KW_RECEIVE,
    TOK_KW_REPLY,
    TOK_KW_EXTERN,
    TOK_KW_STRUCT,
    TOK_KW_ENUM,
    TOK_KW_TYPEDEF,
    TOK_KW_GLOBAL,
    TOK_KW_VAR,
    TOK_KW_CONST,
    TOK_KW_IF,
    TOK_KW_ELSE,
    TOK_KW_SWITCH,
    TOK_KW_CASE,
    TOK_KW_WHILE,
    TOK_KW_FOR,
    TOK_KW_IN,
    TOK_KW_BREAK,
    TOK_KW_CONTINUE,
    TOK_KW_RETURN,
    TOK_KW_DEFER,
    TOK_KW_ERRDEFER,
    TOK_KW_SPAWN,
    TOK_KW_AWAIT,
    TOK_KW_MOVE,
    TOK_KW_TRUE,
    TOK_KW_FALSE,
    TOK_KW_NULL,

    /* Punctuation */
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LBRACKET,
    TOK_RBRACKET,
    TOK_COMMA,
    TOK_COLON,
    TOK_SEMI,
    TOK_ASSIGN,

    /* Postfix / member operators */
    TOK_DOT_STAR,     /* .* */
    TOK_DOT_AMP,      /* .& */
    TOK_DOT_AT,       /* .@ */
    TOK_ELLIPSIS,     /* ... */
    TOK_DOT_DOT_EQ,   /* ..= */
    TOK_DOT_DOT,      /* .. */
    TOK_DOT_QUESTION, /* .? */
    TOK_DOT,          /* . */
    TOK_BANG,         /* ! */
    TOK_QUESTION,     /* ? */

    /* Binary operators */
    TOK_PLUS,     /* + */
    TOK_MINUS,    /* - */
    TOK_STAR,     /* * */
    TOK_SLASH,    /* / */
    TOK_PERCENT,  /* % */

    TOK_PLUS_WRAP,  /* +% */
    TOK_MINUS_WRAP, /* -% */
    TOK_STAR_WRAP,  /* *% */

    TOK_PLUS_SAT,  /* +| */
    TOK_MINUS_SAT, /* -| */
    TOK_STAR_SAT,  /* *| */

    TOK_AMP,   /* & */
    TOK_PIPE,  /* | */
    TOK_CARET, /* ^ */
    TOK_SHL,   /* << */
    TOK_SHR,   /* >> */

    TOK_EQ_EQ, /* == */
    TOK_NEQ,   /* != */
    TOK_LT,    /* < */
    TOK_LE,    /* <= */
    TOK_GT,    /* > */
    TOK_GE,    /* >= */

    TOK_AND_AND, /* && */
    TOK_OR_OR,   /* || */

    /* Compound assignments */
    TOK_PLUS_EQ,       /* += */
    TOK_MINUS_EQ,      /* -= */
    TOK_STAR_EQ,       /* *= */
    TOK_SLASH_EQ,      /* /= */
    TOK_PERCENT_EQ,    /* %= */
    TOK_PLUS_WRAP_EQ,  /* +%= */
    TOK_MINUS_WRAP_EQ, /* -%= */
    TOK_STAR_WRAP_EQ,  /* *%= */
    TOK_PLUS_SAT_EQ,   /* +|= */
    TOK_MINUS_SAT_EQ,  /* -|= */
    TOK_STAR_SAT_EQ,   /* *|= */
    TOK_AMP_EQ,        /* &= */
    TOK_PIPE_EQ,       /* |= */
    TOK_CARET_EQ,      /* ^= */
    TOK_SHL_EQ,        /* <<= */
    TOK_SHR_EQ,        /* >>= */

    TOK_TILDE /* ~ (reserved to report helpful error -> @bnot) */
} CevTokenKind;

typedef struct {
    CevTokenKind kind;
    CevStr text;
    CevSpan span;
} CevToken;

typedef struct {
    CevToken *items;
    size_t count;
    size_t cap;
} CevTokenList;

bool cev_lex(const char *src,
             size_t src_len,
             CevArena *arena,
             CevDiagList *diags,
             CevTokenList *out_tokens);

bool cev_lex_file(const char *src,
                  size_t src_len,
                  uint32_t file_id,
                  CevArena *arena,
                  CevDiagList *diags,
                  CevTokenList *out_tokens);

const char *cev_token_kind_name(CevTokenKind kind);

#endif /* CEV_LEXER_H */
