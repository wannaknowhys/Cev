#ifndef CEV_SEMA_C_ABI_H
#define CEV_SEMA_C_ABI_H

#include "sema.h"

/*
 * Validate that a resolved Cev type is permitted across a C ABI `extern`
 * boundary (parameter or return type, including iterative DAG-safe inspection
 * of pointer/array/struct/enum pointee graphs).
 */
bool cev_sema_check_c_abi_type(CevArena *arena,
                               CevDiagList *diags,
                               const SemaType *t,
                               bool allow_void,
                               CevSpan span);

#endif /* CEV_SEMA_C_ABI_H */
