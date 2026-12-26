#ifndef CEV_SEMA_CALLGRAPH_H
#define CEV_SEMA_CALLGRAPH_H

#include "sema.h"

/*
 * Pass 3a: Track 1/2 function coloring (register vs heap-frame lowering),
 * recursion cycle detection, bounded transitive cost check, and static
 * `@mode_require(offload)` call-chain verification.
 */
void cev_sema_run_coloring_pass(CevProgram *prog,
                                CevArena *arena,
                                CevDiagList *diags);

/*
 * Pass 3b: Static sync-spawn purity propagation. Ensures exported
 * `extern sync fn` C callbacks and `on_exit` cannot reach `spawn` directly
 * or transitively through `sync fn` call chains.
 */
void cev_sema_run_sync_spawn_purity_pass(const CevProgram *prog,
                                         CevArena *arena,
                                         CevDiagList *diags);

/*
 * Pass 3c: Whole-unit function reachability DCE and unused private function
 * warnings.
 */
void cev_sema_run_reachability_pass(CevProgram *prog,
                                    CevArena *arena,
                                    CevDiagList *diags,
                                    bool whole_program_exe);

#endif /* CEV_SEMA_CALLGRAPH_H */
