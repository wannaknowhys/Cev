#ifndef CEV_CODEGEN_LL_H
#define CEV_CODEGEN_LL_H

#include "ast.h"

/*
 * Emit platform-independent textual LLVM IR targeting runtime/cev_rt.ll.
 * - Track 1 (!fn->lower_as_frame): sync fn & bounded cost<=K promoted fn ->
 *   preserve_nonecc direct register/scratch-stack call/ret.
 * - Track 2 (fn->lower_as_frame): main, loops, recursion, @yield(), async fn ptrs ->
 *   heap Slab Frame + per-worker scratch_sqe/scratch_cqe musttail hops.
 */
bool cev_codegen_ll(const CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevBuf *out);

#endif /* CEV_CODEGEN_LL_H */
