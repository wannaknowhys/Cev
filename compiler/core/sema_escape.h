#ifndef CEV_SEMA_ESCAPE_H
#define CEV_SEMA_ESCAPE_H

#include "sema.h"

/*
 * Route A local/parameter pointer escape analysis across all type-checked
 * functions in a program:
 *  1) Computes a lightweight inter-procedural 2-bit parameter return-flow
 *     summary per function (DIRECT shell/pointer flow vs DEREF content flow).
 *  2) Runs intra-procedural taint + alias fixpoint propagation and verifies
 *     escape points at `return`, `spawn`, and `await.any`.
 */
void cev_sema_check_program_escapes(CevArena *arena,
                                    CevDiagList *diags,
                                    const CevProgram *prog);

#endif /* CEV_SEMA_ESCAPE_H */
