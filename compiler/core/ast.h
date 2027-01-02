#ifndef CEV_AST_H
#define CEV_AST_H

#include "arena.h"
#include "buf.h"
#include "diag.h"
#include "lexer.h"

typedef struct CevType CevType;
typedef struct CevExpr CevExpr;
typedef struct CevStmt CevStmt;
typedef struct CevStructField CevStructField;
typedef struct CevStructPadding CevStructPadding;
typedef struct CevEnumVariant CevEnumVariant;
typedef struct CevEnumDecl CevEnumDecl;
typedef struct CevGlobalDecl CevGlobalDecl;
typedef struct CevFnDecl CevFnDecl;
typedef struct SemaType SemaType;
typedef struct CevComptimeVal CevComptimeVal;

typedef enum {
    CEV_OWN_COPYABLE = 0,
    CEV_OWN_NONCOPYABLE = 1,
    CEV_OWN_MUST_CONSUME = 2
} CevOwnership;

typedef enum {
    TY_NAMED = 0,
    TY_CALL,
    TY_PTR,
    TY_ARRAY,
    TY_CONST,
    TY_FN,
    TY_REENTRANT,
    TY_RESULT,
    TY_OPT,
    TY_TUPLE
} CevTypeKind;

struct CevType {
    CevTypeKind kind;
    CevSpan span;
    union {
        struct {
            CevStr pkg_alias; /* empty if unqualified */
            CevStr name;
        } named;
        struct {
            CevStr pkg_alias; /* empty if unqualified */
            CevStr name;
            CevExpr **args;
            size_t arg_count;
        } call;
        struct {
            CevType *inner;
        } ptr;
        struct {
            CevExpr *len_expr; /* NULL means dynamic/unsized [] */
            CevType *elem;
        } array;
        struct {
            CevType *inner;
        } const_qual;
        struct {
            bool is_sync;
            bool is_extern;
            CevType **param_types;
            size_t param_count;
            CevType *ret_type; /* NULL means void */
        } fn_type;
        struct {
            CevType *qe_type;    /* NULL means void / () */
            CevType *reply_type; /* NULL means void */
        } reentrant_type;
        struct {
            CevType *ok_type;
            CevType *err_type;
        } result;
        struct {
            CevType *inner;
        } opt;
        struct {
            CevType **elems;
            size_t elem_count; /* 0 = (), 1 = (T,), N = (T0, ..., T_{N-1}) */
        } tuple;
    } as;
};

typedef struct {
    CevStr name;
    CevExpr *value;
    CevSpan span;
} CevStructInitField;

typedef enum {
    EXPR_INT = 0,
    EXPR_FLOAT,
    EXPR_STR,
    EXPR_CHAR,
    EXPR_BOOL,
    EXPR_NULL,
    EXPR_DOT_VARIANT,    /* .Ok / .Ok(v) / .Err(e) / .Variant[(v)] */
    EXPR_IDENT,
    EXPR_STRUCT_LIT,     /* Name{ field: val, ... } */
    EXPR_ARRAY_LIT,      /* [e0, e1, ...] */
    EXPR_TUPLE_LIT,      /* (), (e0,), (e0, e1, ...) */
    EXPR_POSTFIX_DEREF,       /* expr.* */
    EXPR_POSTFIX_ADDR,        /* expr.& */
    EXPR_POSTFIX_UNWRAP,      /* expr! */
    EXPR_POSTFIX_OPT_UNWRAP,  /* expr.? */
    EXPR_POSTFIX_RESULT_TRAP, /* expr.@unwrap() */
    EXPR_POSTFIX_OK_OR,       /* expr.@ok_or(err) */
    EXPR_RESULT_LIFT,         /* implicit E -> T ! E lifting inserted by sema */
    EXPR_OPT_LIFT,            /* implicit T -> ?T lifting inserted by sema */
    EXPR_POSTFIX_INDEX,  /* expr[index] */
    EXPR_POSTFIX_SLICE,  /* expr[lo..hi] */
    EXPR_POSTFIX_FIELD,  /* expr.field */
    EXPR_POSTFIX_FIELD_BY_NAME, /* expr.@field(name) -> rewritten to EXPR_POSTFIX_FIELD in sema */
    EXPR_POSTFIX_TUPLE_INDEX, /* expr.0, expr.1, ... */
    EXPR_POSTFIX_CAST,   /* expr.@cast(type) */
    EXPR_POSTFIX_SIZE,   /* expr.@size */
    EXPR_POSTFIX_ALIGN,  /* expr.@align */
    EXPR_POSTFIX_TAG,    /* expr.@tag */
    EXPR_POSTFIX_EXPR_TYPE, /* expr.@type (compile-time only) */
    EXPR_TYPE_SIZE,      /* @size(Type) */
    EXPR_TYPE_ALIGN,     /* @align(Type) */
    EXPR_TYPE_INFO,      /* @type_node(Type) -> .* const reflect.TypeNode */
    EXPR_TYPE_OF,        /* expr.@type_node -> .* const reflect.TypeNode */
    EXPR_TYPE_OWNERSHIP, /* @ownership_of(Type) -> builtin Ownership enum */
    EXPR_MOVE,           /* move expr */
    EXPR_TYPE_ARG,       /* type expression used as comptime argument or comptime value */
    EXPR_EMIT_STRUCT,    /* @emit struct { ... } inside comptime fn */
    EXPR_EMIT_ENUM,      /* @emit enum [: Tag] { ... } inside comptime fn */
    EXPR_CALL,           /* callee(args...) */
    EXPR_BUILTIN_CALL,   /* @name(args...) */
    EXPR_BINARY,         /* lhs op rhs */
    EXPR_IF,             /* if (cond) then_expr [else else_expr] */
    EXPR_SWITCH,         /* switch (cond) { case ...: body ... } */
    EXPR_BLOCK,          /* [label:] { stmts... } */
    EXPR_AWAIT_SINGLE,   /* await call(args...) */
    EXPR_AWAIT_ALL,      /* await.all(call1, call2, ...) */
    EXPR_AWAIT_ANY,      /* await.any(call1, call2, ...) */
    EXPR_RECEIVE         /* receive (inside reentrant fn) */
} CevExprKind;

typedef enum {
    SPAT_ENUM_VARIANT = 0,
    SPAT_EXPR,
    SPAT_NULL,
    SPAT_WILDCARD,
    SPAT_BIND,
    SPAT_TUPLE,
    SPAT_RANGE
} CevSwitchPatKind;

typedef enum {
    SBIND_NONE = 0,
    SBIND_DISCARD,
    SBIND_VAL,
    SBIND_PTR
} CevSwitchBindKind;

typedef struct CevSwitchPat CevSwitchPat;
struct CevSwitchPat {
    CevSwitchPatKind kind;
    CevSpan span;
    bool has_type_name;
    CevStr pkg_alias; /* empty if unqualified */
    CevStr type_name;
    CevStr variant_name;
    CevSwitchBindKind bind_kind;
    CevStr bind_name;
    CevSpan bind_span;
    size_t resolved_variant_idx;
    SemaType *resolved_bind_type;
    size_t local_id;
    CevExpr *lit_expr;
    int64_t resolved_i64;
    uint64_t resolved_u64;
    bool resolved_bool;
    /* Recursive sub-pattern for SPAT_ENUM_VARIANT (NULL if no parens) */
    CevSwitchPat *payload_pat;
    /* Tuple elements for SPAT_TUPLE */
    CevSwitchPat *elems;
    size_t elem_count;
    /* Integer/char range endpoints for SPAT_RANGE */
    CevExpr *range_lo; /* NULL for open lower bound ..hi / ..=hi */
    CevExpr *range_hi; /* NULL for open upper bound lo.. */
    bool range_inclusive;
    bool range_is_signed;
    int64_t range_lo_s;
    int64_t range_hi_s;
    uint64_t range_lo_u;
    uint64_t range_hi_u;
    uint64_t range_lo_key;
    uint64_t range_hi_key;
    /* Non-NULL when SPAT_EXPR or SPAT_RANGE resolved from a compile-time const */
    bool is_const_resolved;
};

typedef struct {
    CevStr name;
    CevSpan span;
    bool is_ptr;
    SemaType *type;
    size_t local_id;
} CevSwitchArmBind;

typedef struct {
    bool is_else;
    bool else_has_bind;
    CevStr else_bind_name;
    CevSpan else_bind_span;
    size_t else_local_id;
    SemaType *else_bind_type;
    CevSwitchPat *pats;
    size_t pat_count;
    CevSwitchArmBind *arm_binds;
    size_t arm_bind_count;
    CevExpr *body;
    bool body_is_noreturn;
    CevSpan span;
} CevSwitchArm;

struct CevExpr {
    CevExprKind kind;
    CevSpan span;
    SemaType *sema_type;
    CevComptimeVal *comptime_val; /* populated by comptime evaluator for @comptime(expr) */
    bool is_lvalue;
    bool is_mutable;
    union {
        struct {
            CevStr text;
            bool is_neg;
        } num_lit;
        struct {
            CevStr text;
            const uint8_t *bytes;
            size_t byte_len;
        } str_lit;
        struct {
            CevStr text;
            uint8_t value;
        } char_lit;
        struct {
            bool value;
        } bool_lit;
        struct {
            CevStr name;
            bool is_local;
            size_t local_id;
            bool is_global;
            CevGlobalDecl *global_decl;
        } ident;
        struct {
            CevStr pkg_alias; /* empty if unqualified */
            CevStr type_name;
            CevType *type_expr; /* non-NULL for inline comptime type call e.g. Vec(u32){ ... } */
            CevStructInitField *fields;
            size_t field_count;
        } struct_lit;
        struct {
            CevExpr **elems;
            size_t elem_count;
        } array_lit;
        struct {
            CevExpr **elems;
            size_t elem_count;
        } tuple_lit;
        struct {
            CevExpr *target;
            size_t index;
        } tuple_index;
        struct {
            CevType *type;
            SemaType *resolved_type;
        } type_query;
        struct {
            bool is_packed;
            bool is_opaque;
            CevOwnership declared_ownership;
            CevExpr *align_expr; /* optional 'align(N)', NULL if omitted */
            CevStructField *fields;
            size_t field_count;
            CevStructPadding *paddings;
            size_t padding_count;
        } emit_struct;
        struct {
            bool is_opaque;
            CevOwnership declared_ownership;
            CevType *tag_type; /* optional ': IntType', NULL -> u32 */
            CevEnumVariant *variants;
            size_t variant_count;
        } emit_enum;
        struct {
            CevExpr *target;
            CevFnDecl *resolved_handler; /* populated by sema for EXPR_POSTFIX_UNWRAP */
        } unary;
        struct {
            CevExpr *target;
            CevExpr *index;
        } index;
        struct {
            CevExpr *target;
            CevExpr *lo;
            CevExpr *hi;
        } slice;
        struct {
            CevStr variant_name;
            CevExpr *arg;
            bool has_arg;
            CevEnumDecl *enum_decl;
            size_t variant_idx;
        } dot_variant;
        struct {
            CevExpr *target;
            CevStr field;
            bool is_enum_val;
            CevEnumDecl *enum_decl;
            size_t variant_idx;
            bool is_pkg_fn;
            CevFnDecl *fn_decl;
            bool is_pkg_global;
            CevGlobalDecl *global_decl;
        } field;
        struct {
            CevExpr *target;
            CevExpr *name_expr;
        } field_by_name;
        struct {
            CevExpr *target;
            CevType *type;
            SemaType *resolved_type;
        } cast;
        struct {
            CevExpr *callee;
            CevExpr **args;
            size_t arg_count;
            bool is_enum_init;
            bool is_offloaded;
            CevEnumDecl *enum_decl;
            size_t variant_idx;
            size_t codegen_id;
        } call;
        struct {
            CevStr name; /* includes leading '@' */
            CevExpr **args;
            size_t arg_count;
        } builtin;
        struct {
            CevTokenKind op;
            CevExpr *lhs;
            CevExpr *rhs;
        } binary;
        struct {
            CevExpr *cond;
            CevExpr *then_branch;
            CevExpr *else_branch; /* optional, may be NULL */
        } if_expr;
        struct {
            CevExpr *cond;
            CevSwitchArm *arms;
            size_t arm_count;
            bool is_move;
            bool is_value_switch;
            bool cond_is_ptr;
            bool use_pattern_matrix;
            size_t codegen_id;
        } switch_expr;
        struct {
            CevStmt **stmts;
            size_t stmt_count;
            bool has_label;
            CevStr label;
            CevSpan label_span;
            bool is_value_block;
            bool used_break;
            size_t codegen_id;
        } block;
        struct {
            CevExpr *target;
            CevExpr *err_expr;
        } ok_or;
        struct {
            CevExpr *expr;
        } await_single;
        struct {
            CevExpr **calls;
            size_t call_count;
        } await_group;
    } as;
};

typedef enum {
    DESTRUCT_LEAF = 0,
    DESTRUCT_TUPLE,
    DESTRUCT_STRUCT,
    DESTRUCT_ARRAY
} CevDestructKind;

typedef struct CevDestructPat CevDestructPat;
struct CevDestructPat {
    CevDestructKind kind;
    CevSpan span;
    /* struct field selector (populated on direct children of DESTRUCT_STRUCT): */
    CevStr field_name;
    size_t resolved_field_idx;
    /* leaf fields (when kind == DESTRUCT_LEAF): */
    CevStr name;
    CevType *type;           /* optional, may be NULL */
    SemaType *resolved_type; /* populated by sema */
    size_t local_id;
    /* aggregate children (when kind != DESTRUCT_LEAF): */
    CevDestructPat *elems;
    size_t elem_count;
    SemaType *resolved_agg_type; /* populated by sema */
};

typedef enum {
    STMT_VAR = 0,
    STMT_DESTRUCT_VAR,
    STMT_ASSIGN,
    STMT_RETURN,
    STMT_REPLY,
    STMT_DEFER,
    STMT_SPAWN,
    STMT_WHILE,
    STMT_FOR,
    STMT_BREAK,
    STMT_CONTINUE,
    STMT_EXPR
} CevStmtKind;

struct CevStmt {
    CevStmtKind kind;
    CevSpan span;
    union {
        struct {
            bool is_const;
            CevStr name;
            CevType *type;           /* optional, may be NULL */
            CevExpr *init;           /* optional, may be NULL */
            SemaType *resolved_type; /* populated by sema */
            size_t local_id;
        } var_decl;
        struct {
            bool is_const;
            CevDestructPat pattern; /* always is_tuple == true */
            CevExpr *init;
        } destruct_var;
        struct {
            CevTokenKind op; /* TOK_ASSIGN or binary op for compound assignment */
            CevExpr *lhs;
            CevExpr *rhs;
        } assign;
        struct {
            CevExpr *value; /* optional, may be NULL */
        } ret;
        struct {
            CevStmt *stmt;
            bool is_errdefer;
        } defer_stmt;
        struct {
            CevExpr *call; /* EXPR_CALL */
        } spawn_stmt;
        struct {
            CevExpr *cond;
            CevExpr *body; /* EXPR_BLOCK */
            bool has_label;
            CevStr label;
            CevSpan label_span;
            bool used_break;
            bool used_continue;
            size_t codegen_id;
        } while_stmt;
        struct {
            bool has_index;
            CevStr idx_name;
            CevSpan idx_span;
            size_t idx_local_id;
            bool idx_is_discard;

            CevStr val_name;
            CevSpan val_span;
            size_t val_local_id;
            bool val_is_discard;
            bool val_by_ptr;
            SemaType *val_resolved_type;

            bool is_range;
            bool range_inclusive;
            CevExpr *iter_expr; /* non-NULL when !is_range */
            CevExpr *range_lo;  /* non-NULL when is_range */
            CevExpr *range_hi;  /* non-NULL when is_range */
            SemaType *range_type;

            CevExpr *body; /* EXPR_BLOCK */
            bool has_label;
            CevStr label;
            CevSpan label_span;
            bool used_break;
            bool used_continue;
            size_t codegen_id;
        } for_stmt;
        struct {
            bool has_label;
            CevStr label;
            CevSpan label_span;
            CevExpr *value; /* optional, may be NULL */
            size_t target_id;
        } brk;
        struct {
            bool has_label;
            CevStr label;
            CevSpan label_span;
            size_t target_id;
        } cont;
        struct {
            CevExpr *expr;
        } expr_stmt;
    } as;
};

typedef struct {
    CevStr name;
    CevType *type;           /* NULL allowed for untyped polymorphic / variadic inline fn params */
    SemaType *resolved_type; /* populated by sema */
    size_t local_id;
    bool is_comptime;        /* 'comptime T: type' or 'comptime n: usize' on inline fn */
    bool is_variadic;        /* 'args...' heterogeneous tuple pack on inline fn */
    bool has_dependent_type; /* true when comptime fn param type references an earlier param */
    CevSpan span;
} CevParam;

enum {
    CEV_LOCAL_ADDR_TAKEN = 1u << 0
};

struct CevFnDecl {
    CevStr name;
    CevStr link_name; /* mangled LLVM symbol name; empty falls back to name */
    uint32_t pkg_id;
    uint32_t file_id;
    bool is_pub;
    bool is_sync;
    bool is_extern;
    bool is_c_variadic;   /* true for bodyless 'extern sync fn foo(fixed..., ...)' */
    bool is_reentrant;
    bool is_inline;       /* true for frontend-expanded 'inline fn' (adaptive sync/async) */
    bool is_inline_thunk; /* true for compiler-synthesized async thunk wrapping an 'inline fn' */
    bool is_poly_template;/* true for polymorphic 'inline fn' template (specialized at call sites) */
    bool has_inferred_ret;/* true when poly 'inline fn' omits explicit return type */
    bool is_comptime;     /* true for compile-time-only 'comptime fn' */
    bool has_dependent_ct_ret; /* true when comptime fn return type references params */
    bool inline_is_async; /* populated by sema_callgraph: transitive async effect of inline fn */
    bool is_handler;      /* true for package-local 'handler (e: E_in) E_out / trap' */
    bool is_handler_trap; /* true when target is 'trap' */
    bool requires_offload;
    bool lower_as_frame; /* false = Track 1 register preserve_nonecc, true = Track 2 Heap Frame */
    bool is_reachable;   /* populated by sema Pass 3c reachability DCE */
    bool used_in_comptime; /* populated by Pass 3c comptime eval to suppress unused-fn warning */
    bool uses_ownership_check; /* true if fn touches noncopyable/must_consume or move/@replace/@forget */
    size_t fn_index;     /* 0-based index in prog->fns, populated by Pass 3c */
    CevParam *params;
    size_t param_count;
    CevType *return_type;          /* NULL means void (unused for is_reentrant) */
    CevType *init_err_type;        /* optional '! InitErr' on reentrant fn */
    CevType *qe_type;              /* '(QeType)' on reentrant fn; NULL means void */
    CevType *reply_type;           /* 'ReplyType' on reentrant fn; NULL means void */
    SemaType *resolved_ret_type;   /* Handle or Handle ! InitErr for is_reentrant */
    SemaType *resolved_init_err;   /* non-NULL if reentrant fn has '! InitErr' */
    SemaType *resolved_qe_type;    /* STY_VOID if empty () */
    SemaType *resolved_reply_type; /* STY_VOID if omitted */
    SemaType *resolved_handle_type;/* STY_REENTRANT handle type */
    size_t local_count;
    SemaType **local_types;       /* [local_count] resolved types populated by sema */
    uint8_t *local_flags;         /* [local_count] CEV_LOCAL_* bitmask populated by sema */
    CevExpr *body;                /* EXPR_BLOCK, or NULL for bodyless extern declarations */
    CevFnDecl *inline_thunk;      /* cached synthesized async thunk for spawn/await.all/await.any/@offload */
    CevSpan span;
};

struct CevStructField {
    CevStr name;
    CevType *type;
    SemaType *resolved_type;
    uint64_t layout_offset; /* authoritative byte offset populated by cev_type_layout */
    uint32_t ll_field_idx;  /* LLVM IR struct element index populated by codegen */
    CevSpan span;
};

struct CevStructPadding {
    size_t before_field;    /* 0..field_count (field_count = trailing padding) */
    CevExpr *bytes_expr;
    uint64_t resolved_bytes;
    CevSpan span;
};

typedef struct {
    CevStr name;
    CevStr link_name;
    uint32_t pkg_id;
    uint32_t file_id;
    bool is_pub;
    bool is_packed;
    bool is_opaque;
    CevOwnership declared_ownership;
    uint8_t own_state; /* 0 = unvisited, 1 = visiting, 2 = done */
    CevOwnership effective_ownership;
    CevExpr *align_expr;    /* optional 'align(N)', NULL if omitted */
    uint64_t explicit_align;/* 0 if omitted, else validated power of 2 in [1, 4096] */
    CevStructField *fields;
    size_t field_count;
    CevStructPadding *paddings;
    size_t padding_count;
    SemaType *resolved_type;
    uint8_t layout_state; /* 0 = unvisited, 1 = visiting, 2 = done, 3 = failed */
    uint8_t layout_err;
    bool ll_is_packed_repr; /* true when LLVM IR uses explicit <{ ... }> layout */
    uint64_t layout_size;
    uint64_t layout_align;
    CevSpan span;
} CevStructDecl;

typedef struct {
    CevStr name;
    uint32_t pkg_id;
    uint32_t file_id;
    bool is_pub;
    CevType *type;
    SemaType *resolved_type;
    CevSpan span;
} CevTypedefDecl;

struct CevEnumVariant {
    CevStr name;
    CevType *payload_type;       /* NULL if no payload */
    SemaType *resolved_payload;  /* populated by sema */
    CevExpr *tag_expr;           /* optional explicit '= [-]INT_LIT' */
    int64_t tag_signed;
    uint64_t tag_unsigned;
    CevSpan span;
};

struct CevEnumDecl {
    CevStr name;
    CevStr link_name;
    uint32_t pkg_id;
    uint32_t file_id;
    bool is_pub;
    bool is_opaque;
    CevOwnership declared_ownership;
    uint8_t own_state; /* 0 = unvisited, 1 = visiting, 2 = done */
    CevOwnership effective_ownership;
    CevType *tag_type;           /* optional ': IntType', NULL -> u32 */
    SemaType *resolved_tag_type; /* populated by sema */
    CevEnumVariant *variants;
    size_t variant_count;
    bool has_payload;            /* true if >= 1 variant has payload */
    bool is_result;              /* true for synthesized T ! E error union */
    SemaType *result_ok_type;    /* T (may be STY_VOID) */
    SemaType *result_err_type;   /* E (never STY_VOID) */
    SemaType *resolved_type;
    uint8_t layout_state;        /* 0 = unvisited, 1 = visiting, 2 = done, 3 = failed */
    uint8_t layout_err;
    bool ll_is_packed_repr;      /* true when LLVM IR uses explicit <{ ... }> layout */
    uint64_t layout_size;
    uint64_t layout_align;
    uint64_t payload_offset;     /* authoritative byte offset of payload when has_payload */
    CevSpan span;
};

struct CevGlobalDecl {
    CevStr name;
    CevStr link_name;
    uint32_t pkg_id;
    uint32_t file_id;
    bool is_pub;
    bool is_const;
    CevType *type;
    CevExpr *init;
    SemaType *resolved_type;
    SemaType *ptr_type;
    CevSpan span;
};

typedef struct {
    CevStr alias;
    CevStr spec; /* unquoted import path */
    uint32_t target_pkg_id;
    bool resolved;
    CevSpan span;
} CevImportDecl;

typedef struct {
    uint32_t file_id;
    uint32_t pkg_id;
    CevStr filename;
    CevImportDecl *imports;
    size_t import_count;
} CevFileInfo;

typedef struct {
    uint32_t pkg_id;
    CevStr name;
    CevStr mangle_prefix;
    CevGlobalDecl **globals;
    size_t global_count;
    CevFnDecl *init_fn;
    CevFnDecl *fini_fn;
} CevPkgInfo;

typedef struct {
    bool resolved;
    CevEnumDecl *type_node_enum;
    CevEnumDecl *fn_kind_enum;
    CevStructDecl *int_type_st;
    CevStructDecl *pointer_type_st;
    CevStructDecl *slice_type_st;
    CevStructDecl *array_type_st;
    CevStructDecl *type_field_st;
    CevStructDecl *struct_type_st;
    CevStructDecl *type_variant_st;
    CevStructDecl *enum_type_st;
    CevStructDecl *result_type_st;
    CevStructDecl *fn_type_st;
    CevStructDecl *reentrant_type_st;
    CevStructDecl *tuple_elem_st;
    CevStructDecl *tuple_type_st;
    SemaType *type_node_ptr_ty; /* .* const reflect.TypeNode */
} CevReflectTypes;

typedef struct {
    CevImportDecl *imports; /* single-file parse output */
    size_t import_count;
    bool uses_reflect;      /* true if @type_node(...) or .@type_node appears in AST */
    bool has_reflect_pkg;
    uint32_t reflect_pkg_id;
    CevReflectTypes reflect;
    CevEnumDecl *builtin_ownership_enum; /* synthesized compiler-builtin Ownership : u8 enum */
    CevFileInfo *files;
    size_t file_count;
    CevPkgInfo *pkgs;
    size_t pkg_count;
    CevStructDecl **structs;
    size_t struct_count;
    CevEnumDecl **enums;
    size_t enum_count;
    CevTypedefDecl **typedefs;
    size_t typedef_count;
    CevGlobalDecl **globals;
    size_t global_count;
    CevFnDecl **fns;
    size_t fn_count;
} CevProgram;

void cev_ast_dump_buf(const CevProgram *prog, CevBuf *out);
CevType *cev_ast_clone_type(const CevType *t, CevArena *arena, CevDiagList *diags);
CevExpr *cev_ast_clone_expr(const CevExpr *e, CevArena *arena, CevDiagList *diags);
CevStmt *cev_ast_clone_stmt(const CevStmt *st, CevArena *arena, CevDiagList *diags);

#endif /* CEV_AST_H */
