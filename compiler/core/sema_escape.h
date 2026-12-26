#ifndef CEV_SEMA_ESCAPE_H
#define CEV_SEMA_ESCAPE_H

#include "sema.h"

/*
 * Route A local/parameter pointer escape analysis for a single type-checked
 * function body (taint + alias fixpoint propagation and escape-point checks
 * at `return`, `spawn`, and `await.any`).
 */
void cev_sema_check_fn_escapes(CevArena *arena,
                               CevDiagList *diags,
                               const CevFnDecl *fn);

#endif /* CEV_SEMA_ESCAPE_H */
