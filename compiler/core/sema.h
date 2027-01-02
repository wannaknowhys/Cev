#ifndef CEV_SEMA_H
#define CEV_SEMA_H

#include "ast.h"

typedef enum {
    STY_VOID = 0,
    STY_ANYOPAQUE,
    STY_BOOL,
    STY_INT,
    STY_FLOAT,
    STY_STR,
    STY_UNTYPED_INT,
    STY_UNTYPED_CHAR,
    STY_UNTYPED_FLOAT,
    STY_NULL,
    STY_UNTYPED_DOT_VARIANT,
    STY_UNTYPED_EMPTY_SLICE,
    STY_PTR,
    STY_ARRAY,
    STY_SLICE,
    STY_STRUCT,
    STY_ENUM,
    STY_FN,
    STY_REENTRANT,
    STY_OPT,
    STY_TUPLE,
    STY_TYPE,
    STY_ERROR
} SemaTypeKind;

struct SemaType {
    SemaTypeKind kind;
    bool is_const;
    union {
        struct {
            uint8_t bits; /* 8, 16, 32, 64 */
            bool is_signed;
            bool is_size; /* isize / usize */
        } int_ty;
        struct {
            uint8_t bits; /* 32, 64 */
        } float_ty;
        struct {
            SemaType *inner;
        } ptr;
        struct {
            uint64_t len;
            SemaType *elem;
        } array;
        struct {
            SemaType *elem;
        } slice;
        struct {
            CevStructDecl *decl;
        } strct;
        struct {
            CevEnumDecl *decl;
        } enm;
        struct {
            bool is_sync;
            bool is_extern;
            bool is_c_variadic;
            SemaType **param_types;
            size_t param_count;
            SemaType *ret_type;
            CevFnDecl *decl; /* non-NULL for direct fn symbol, NULL for fn pointer type */
        } fn;
        struct {
            SemaType *qe_type;    /* STY_VOID for () */
            SemaType *reply_type; /* STY_VOID for void */
        } reentrant;
        struct {
            SemaType *inner;
        } opt;
        struct {
            SemaType **elems;
            size_t elem_count; /* >= 1; 0-tuple canonicalizes to STY_VOID */
        } tuple;
    } as;
};

CevOwnership cev_type_ownership(const SemaType *t);

bool cev_sema_check(CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevRuntimeMode runtime_mode,
                    bool whole_program_exe);

#endif /* CEV_SEMA_H */
