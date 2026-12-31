#include "sema_c_abi.h"
#include "sema_internal.h"

static bool check_c_abi_pointee(CevArena *arena,
                                CevDiagList *diags,
                                const SemaType *root,
                                CevSpan span) {
    if (root == NULL) return true;
    CevSmallPtrVec work;
    CevPtrHashSet visited;
    cev_small_ptr_vec_init(&work, &arena->allocator);
    cev_ptr_hash_set_init(&visited, &arena->allocator);

    bool ok = true;
    if (!cev_small_ptr_vec_push(&work, root)) {
        diags->oom = true;
        ok = false;
    }

    while (ok && work.count > 0u) {
        const SemaType *t = (const SemaType *)work.items[--work.count];
        if (t == NULL) continue;
        switch (t->kind) {
        case STY_VOID:
        case STY_ANYOPAQUE:
        case STY_BOOL:
        case STY_INT:
        case STY_FLOAT:
            break;
        case STY_STR:
        case STY_SLICE:
            cev_diag_errorf(
                diags, span,
                "C ABI 'extern' pointer cannot reference Cev fat-pointer type '%s'; pass '.ptr' and '.len' explicitly",
                cev_sema_type_str(arena, diags, t));
            ok = false;
            break;
        case STY_PTR:
            if (!cev_small_ptr_vec_push(&work, t->as.ptr.inner)) {
                diags->oom = true;
                ok = false;
            }
            break;
        case STY_OPT:
            if (!cev_small_ptr_vec_push(&work, t->as.opt.inner)) {
                diags->oom = true;
                ok = false;
            }
            break;
        case STY_ARRAY:
            if (!cev_small_ptr_vec_push(&work, t->as.array.elem)) {
                diags->oom = true;
                ok = false;
            }
            break;
        case STY_TUPLE:
            for (size_t i = 0u; i < t->as.tuple.elem_count; i++) {
                if (t->as.tuple.elems[i] != NULL &&
                    !cev_small_ptr_vec_push(&work, t->as.tuple.elems[i])) {
                    diags->oom = true;
                    ok = false;
                    break;
                }
            }
            break;
        case STY_FN:
            if (!t->as.fn.is_extern) {
                cev_diag_errorf(
                    diags, span,
                    "C ABI 'extern' pointer cannot reference internal Cev function pointer '%s'; use 'extern sync fn(...)'",
                    cev_sema_type_str(arena, diags, t));
                ok = false;
            }
            break;
        case STY_REENTRANT:
            cev_diag_errorf(
                diags, span,
                "C ABI 'extern' pointer cannot reference Cev reentrant frame handle '%s'",
                cev_sema_type_str(arena, diags, t));
            ok = false;
            break;
        case STY_STRUCT: {
            const CevStructDecl *sd = t->as.strct.decl;
            if (sd == NULL) break;
            if (!cev_ptr_hash_set_insert(&visited, sd)) {
                if (visited.oom) {
                    diags->oom = true;
                    ok = false;
                }
                break;
            }
            for (size_t i = 0u; i < sd->field_count; i++) {
                const SemaType *ft = sd->fields[i].resolved_type;
                if (ft != NULL && !cev_small_ptr_vec_push(&work, ft)) {
                    diags->oom = true;
                    ok = false;
                    break;
                }
            }
            break;
        }
        case STY_ENUM: {
            const CevEnumDecl *ed = t->as.enm.decl;
            if (ed == NULL || !ed->has_payload) break;
            if (!cev_ptr_hash_set_insert(&visited, ed)) {
                if (visited.oom) {
                    diags->oom = true;
                    ok = false;
                }
                break;
            }
            for (size_t i = 0u; i < ed->variant_count; i++) {
                const SemaType *pt = ed->variants[i].resolved_payload;
                if (pt != NULL && !cev_small_ptr_vec_push(&work, pt)) {
                    diags->oom = true;
                    ok = false;
                    break;
                }
            }
            break;
        }
        default:
            break;
        }
    }

    cev_ptr_hash_set_free(&visited);
    cev_small_ptr_vec_free(&work);
    return ok;
}

bool cev_sema_check_c_abi_type(CevArena *arena,
                               CevDiagList *diags,
                               const SemaType *t,
                               bool allow_void,
                               CevSpan span) {
    if (t == NULL) return false;
    switch (t->kind) {
    case STY_VOID:
        if (!allow_void) {
            cev_diag_errorf(diags, span, "C ABI 'extern' parameter cannot have type 'void'");
            return false;
        }
        return true;
    case STY_ANYOPAQUE:
        cev_diag_errorf(diags, span,
                        "C ABI 'extern' cannot pass or return opaque type 'anyopaque' by value; use '.* anyopaque'");
        return false;
    case STY_BOOL:
    case STY_INT:
    case STY_FLOAT:
        return true;
    case STY_PTR:
        return check_c_abi_pointee(arena, diags, t->as.ptr.inner, span);
    case STY_OPT:
        return cev_sema_check_c_abi_type(arena, diags, t->as.opt.inner, false, span);
    case STY_ENUM:
        if (t->as.enm.decl->has_payload) {
            cev_diag_errorf(
                diags, span,
                "passing aggregate '%s' by value across C ABI 'extern' boundary is not supported; pass a pointer '.* ...' instead",
                cev_sema_type_str(arena, diags, t));
            return false;
        }
        return true;
    case STY_STR:
    case STY_ARRAY:
    case STY_SLICE:
        cev_diag_errorf(
            diags, span,
            "cannot pass '%s' by value across C ABI 'extern' boundary; pass '.ptr' and '.len' explicitly",
            cev_sema_type_str(arena, diags, t));
        return false;
    case STY_STRUCT:
    case STY_TUPLE:
        cev_diag_errorf(
            diags, span,
            "passing aggregate '%s' by value across C ABI 'extern' boundary is not supported; pass a pointer '.* ...' instead",
            cev_sema_type_str(arena, diags, t));
        return false;
    case STY_FN:
        if (!t->as.fn.is_extern) {
            cev_diag_errorf(
                diags, span,
                "cannot pass internal Cev function pointer '%s' across C ABI 'extern' boundary; use 'extern sync fn(...)'",
                cev_sema_type_str(arena, diags, t));
            return false;
        }
        return true;
    case STY_REENTRANT:
        cev_diag_errorf(
            diags, span,
            "cannot pass Cev reentrant frame handle '%s' across C ABI 'extern' boundary",
            cev_sema_type_str(arena, diags, t));
        return false;
    case STY_TYPE:
        cev_diag_errorf(
            diags, span,
            "compile-time 'type' cannot cross C ABI 'extern' boundary");
        return false;
    case STY_ERROR:
        return false;
    default:
        return false;
    }
}
