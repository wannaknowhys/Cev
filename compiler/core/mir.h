#ifndef CEV_MIR_H
#define CEV_MIR_H

#include "arena.h"
#include "ast.h"
#include "buf.h"
#include "diag.h"
#include "lexer.h"
#include "sema.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint32_t MirLocalId;
typedef uint32_t MirBlockId;

#define MIR_LOCAL_NONE UINT32_MAX
#define MIR_BLOCK_NONE UINT32_MAX

typedef enum {
    MIR_LOCAL_PARAM = 0,
    MIR_LOCAL_USER,
    MIR_LOCAL_TEMP
} MirLocalKind;

enum {
    MIR_LOCAL_FLAG_NONE       = 0u,
    MIR_LOCAL_FLAG_ADDR_TAKEN = 1u << 0,
    MIR_LOCAL_FLAG_MUTABLE    = 1u << 1
};

typedef struct {
    MirLocalId id;
    const SemaType *type;
    MirLocalKind kind;
    uint8_t flags;
    CevStr name; /* empty for compiler-generated temps */
} MirLocal;

typedef enum {
    MIR_PROJ_DEREF = 0,       /* place.* */
    MIR_PROJ_FIELD,           /* struct/str field by index */
    MIR_PROJ_INDEX,           /* array/ptr element by index local */
    MIR_PROJ_ENUM_PAYLOAD     /* enum payload by variant index */
} MirProjKind;

typedef struct {
    MirProjKind kind;
    const SemaType *result_type;
    union {
        uint32_t field_idx;
        MirLocalId index_local;
        uint32_t variant_idx;
    } as;
} MirProj;

typedef struct {
    MirLocalId base;
    MirProj *projs;
    uint32_t proj_count;
    const SemaType *type;
} MirPlace;

typedef enum {
    MIR_OP_LOCAL = 0,
    MIR_OP_CONST_INT,
    MIR_OP_CONST_UINT,
    MIR_OP_CONST_FLOAT,
    MIR_OP_CONST_BOOL,
    MIR_OP_CONST_NULL,
    MIR_OP_CONST_STR,
    MIR_OP_CONST_FN,
    MIR_OP_GLOBAL_ADDR,
    MIR_OP_CONST_UNIT,
    MIR_OP_TYPE_INFO,
    MIR_OP_COMPTIME_VAL
} MirOperandKind;

typedef struct {
    MirOperandKind kind;
    const SemaType *type;
    union {
        MirLocalId local;
        CevStr num_text;      /* raw literal text for exact formatting/parsing */
        bool bool_val;
        struct {
            CevStr raw_text;
            const uint8_t *bytes;
            size_t byte_len;
        } str_val;
        uint8_t char_val;
        uint64_t u64_val;
        int64_t i64_val;
        const CevFnDecl *fn_decl;
        const CevGlobalDecl *global_decl;
        const SemaType *type_info_target;
        const CevComptimeVal *comptime_val;
    } as;
    bool num_is_neg;
} MirOperand;

typedef enum {
    MIR_UNOP_NOT = 0,
    MIR_UNOP_NEG,
    MIR_UNOP_BNOT
} MirUnopKind;

typedef enum {
    MIR_BUILTIN_PRINT = 0,
    MIR_BUILTIN_PRINTLN,
    MIR_BUILTIN_MODE_REQUIRE,
    MIR_BUILTIN_SIZEOF,
    MIR_BUILTIN_ALIGNOF,
    MIR_BUILTIN_ATOMIC_LOAD,
    MIR_BUILTIN_READ_CYCLE_COUNTER,
    MIR_BUILTIN_ATOMIC_STORE,
    MIR_BUILTIN_ATOMIC_FETCH_ADD,
    MIR_BUILTIN_ATOMIC_FETCH_SUB,
    MIR_BUILTIN_ATOMIC_SWAP,
    MIR_BUILTIN_ATOMIC_CAS,
    MIR_BUILTIN_MEMCPY,
    MIR_BUILTIN_MEMMOVE,
    MIR_BUILTIN_MEMSET,
    MIR_BUILTIN_MBOX_EMPTY,
    MIR_BUILTIN_REPLACE,
    MIR_BUILTIN_FORGET
} MirBuiltinKind;

typedef enum {
    MIR_INST_ASSIGN = 0,      /* dst_place = src_op */
    MIR_INST_MOVE,            /* dst_local = move src_local */
    MIR_INST_LOAD,            /* dst_local = load src_place */
    MIR_INST_ADDR_OF,         /* dst_local = &src_place */
    MIR_INST_UNARY,           /* dst_local = unop(op, a) */
    MIR_INST_BINARY,          /* dst_local = binop(op, a, b) */
    MIR_INST_CAST,            /* dst_local = cast(src -> to_type) */
    MIR_INST_STRUCT_INIT,     /* dst_local = Struct{ field_ops... } */
    MIR_INST_ARRAY_INIT,      /* dst_local = [elem_ops...] */
    MIR_INST_TUPLE_INIT,      /* dst_local = (elem_ops...) */
    MIR_INST_SLICE,           /* dst_local = slice(base, lo, hi) */
    MIR_INST_ENUM_INIT,       /* dst_local = Enum::Variant([payload]) */
    MIR_INST_ENUM_TAG,        /* dst_local = tag(src_place_or_op) */
    MIR_INST_RESULT_CONV,     /* dst_local = convert between E and T ! E, or T1 ! E -> T2 ! E */
    MIR_INST_OPT_IS_NULL,     /* dst_local(bool) = is_null(src: ?T) (with dirty-tag check on ?Enum) */
    MIR_INST_OPT_UNWRAP,      /* dst_local(T) = unwrap(src: ?T) (4-mode trap on null/dirty tag) */
    MIR_INST_CALL_SYNC,       /* [dst_local =] call_sync callee(args...) */
    MIR_INST_SPAWN,           /* spawn callee(args...) (fire-and-forget async task) */
    MIR_INST_REENTRANT_REPLY, /* reply [val] inside reentrant fn */
    MIR_INST_BUILTIN          /* [dst_local =] builtin(kind, args...) */
} MirInstKind;

typedef struct {
    MirInstKind kind;
    CevSpan span;
    union {
        struct {
            MirPlace dst;
            MirOperand src;
        } assign;
        struct {
            MirLocalId dst;
            MirLocalId src;
        } move_op;
        struct {
            MirLocalId dst;
            MirPlace src;
            bool is_borrow;
        } load;
        struct {
            MirLocalId dst;
            MirPlace src;
        } addr_of;
        struct {
            MirLocalId dst;
            MirUnopKind op;
            MirOperand src;
        } unary;
        struct {
            MirLocalId dst;
            CevTokenKind op;
            MirOperand lhs;
            MirOperand rhs;
        } binary;
        struct {
            MirLocalId dst;
            const SemaType *from_type;
            const SemaType *to_type;
            MirOperand src;
        } cast;
        struct {
            MirLocalId dst;
            const CevStructDecl *decl;
            MirOperand *fields;
            uint32_t field_count;
        } struct_init;
        struct {
            MirLocalId dst;
            MirOperand *elems;
            uint32_t elem_count;
        } array_init;
        struct {
            MirLocalId dst;
            uint8_t base_kind; /* 0=array_ptr, 1=fat_slice_or_str, 2=raw_ptr */
            MirOperand base;
            uint64_t arr_len;
            bool has_lo;
            bool has_hi;
            MirOperand lo;
            MirOperand hi;
            const SemaType *lo_type;
            const SemaType *hi_type;
            const SemaType *elem_type; /* NULL means u8 (for str) */
        } slice;
        struct {
            MirLocalId dst;
            const CevEnumDecl *decl;
            uint32_t variant_idx;
            bool has_payload;
            MirOperand payload;
        } enum_init;
        struct {
            MirLocalId dst;
            const CevEnumDecl *decl;
            MirOperand src;
        } enum_tag;
        struct {
            MirLocalId dst;
            MirOperand src;
            const SemaType *src_type;
            const SemaType *dst_type;
        } result_conv;
        struct {
            MirLocalId dst;
            MirOperand src;
            const SemaType *opt_type;
        } opt_op;
        struct {
            MirLocalId dst; /* MIR_LOCAL_NONE if void */
            const SemaType *fn_type;
            MirOperand callee;
            MirOperand *args;
            uint32_t arg_count;
            bool is_extern;
            bool is_direct;
        } call_sync;
        struct {
            const SemaType *fn_type;
            MirOperand callee;
            MirOperand *args;
            uint32_t arg_count;
            bool is_direct;
        } spawn;
        struct {
            bool has_val;
            MirOperand val;
        } reply;
        struct {
            MirLocalId dst; /* MIR_LOCAL_NONE if void */
            MirBuiltinKind kind;
            const SemaType *target_type; /* used by MIR_BUILTIN_SIZEOF */
            MirOperand *args;
            uint32_t arg_count;
        } builtin;
    } as;
} MirInst;

typedef enum {
    MIR_SUSP_FRAME_CALL = 0,
    MIR_SUSP_OFFLOAD_FRAME,
    MIR_SUSP_OFFLOAD_THUNK
} MirSuspendKind;

typedef struct {
    bool is_signed;
    int64_t s_val;
    uint64_t u_val;
    MirBlockId target_bb;
} MirSwitchCase;

typedef enum {
    MIR_TERM_NONE = 0,
    MIR_TERM_BR,
    MIR_TERM_COND_BR,
    MIR_TERM_SWITCH_INT,
    MIR_TERM_RETURN,
    MIR_TERM_TRAP,
    MIR_TERM_YIELD,
    MIR_TERM_SLEEP_MS,
    MIR_TERM_IO_SUBMIT,
    MIR_TERM_CALL_SUSPEND,
    MIR_TERM_AWAIT_GROUP,
    MIR_TERM_REENTRANT_RECV,
    MIR_TERM_REENTRANT_EXIT
} MirTermKind;

typedef struct {
    const SemaType *fn_type;
    MirOperand callee;
    MirOperand *args;
    uint32_t arg_count;
    bool is_direct;
} MirAwaitBranch;

typedef struct {
    MirTermKind kind;
    CevSpan span;
    union {
        struct {
            MirBlockId target;
        } br;
        struct {
            MirOperand cond;
            MirBlockId true_bb;
            MirBlockId false_bb;
        } cond_br;
        struct {
            MirOperand discr;
            MirSwitchCase *cases;
            uint32_t case_count;
            MirBlockId default_bb;
        } switch_int;
        struct {
            bool has_val;
            MirOperand val;
        } ret;
        struct {
            const char *trap_sym; /* NULL means unreachable; non-NULL emits unconditional trap */
        } trap;
        struct {
            uint32_t cut_id;
            MirBlockId resume_bb;
        } yield_term;
        struct {
            MirOperand ms;
            uint32_t cut_id;
            MirBlockId resume_bb;
        } sleep_ms;
        struct {
            MirOperand op;
            MirOperand handle;
            MirOperand buf;
            MirOperand len;
            MirOperand offset;
            MirLocalId dst;
            uint32_t cut_id;
            MirBlockId resume_bb;
        } io_submit;
        struct {
            uint32_t cut_id;
            MirSuspendKind susp_kind;
            MirLocalId dst; /* MIR_LOCAL_NONE if void */
            const SemaType *fn_type;
            MirOperand callee;
            MirOperand *args;
            uint32_t arg_count;
            bool is_extern;
            bool is_direct;
            MirBlockId resume_bb;
        } call_suspend;
        struct {
            uint32_t cut_id;
            bool is_any;
            bool is_destruct;
            MirLocalId dst; /* MIR_LOCAL_NONE if void or is_destruct */
            MirLocalId *destruct_dsts; /* count == branch_count when is_destruct */
            MirLocalId results_buf_local; /* [2*N]u64 in frame for await.all <=16B returns */
            MirAwaitBranch *branches;
            uint32_t branch_count;
            MirBlockId resume_bb;
        } await_group;
        struct {
            uint32_t cut_id;
            MirLocalId dst; /* MIR_LOCAL_NONE if void QE */
            MirBlockId resume_bb;
        } reentrant_recv;
    } as;
} MirTerm;

typedef struct {
    MirBlockId id;
    MirInst *insts;
    uint32_t inst_count;
    uint32_t inst_cap;
    MirTerm term;
} MirBlock;

typedef struct {
    const CevFnDecl *decl;
    MirLocal *locals;
    uint32_t local_count;
    uint32_t local_cap;
    uint32_t user_local_count; /* matches decl->local_count */
    MirBlock *blocks;
    uint32_t block_count;
    uint32_t block_cap;
    uint32_t cut_count;
    bool is_frame_fn;
    bool is_extern_ccc;
} MirFn;

typedef struct {
    const CevProgram *ast_prog;
    MirFn *fns;
    uint32_t fn_count;
} MirProgram;

bool cev_mir_lower_fn(const CevFnDecl *decl,
                      CevArena *arena,
                      CevDiagList *diags,
                      MirFn *out_fn);

bool cev_mir_lower_expr_as_fn(const CevExpr *expr,
                              const CevFnDecl *enclosing_fn,
                              CevArena *arena,
                              CevDiagList *diags,
                              MirFn *out_fn);

bool cev_mir_lower_program(const CevProgram *prog,
                           CevArena *arena,
                           CevDiagList *diags,
                           MirProgram *out_mir);

void cev_mir_dump_buf(const MirProgram *mir, CevBuf *out);

bool cev_mir_check_fn_moves(const MirFn *fn,
                            CevArena *arena,
                            CevDiagList *diags);

bool cev_mir_check_program_moves(const CevProgram *prog,
                                 CevArena *arena,
                                 CevDiagList *diags);

#endif /* CEV_MIR_H */
