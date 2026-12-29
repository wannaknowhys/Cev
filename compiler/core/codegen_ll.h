#ifndef CEV_CODEGEN_LL_H
#define CEV_CODEGEN_LL_H

#include "ast.h"
#include "cev_core.h"

/*
 * Emit platform-independent textual LLVM IR targeting runtime/cev_rt.c.
 * - Track 1 (!fn->lower_as_frame): sync fn & bounded cost<=K promoted fn ->
 *   preserve_nonecc direct register/scratch-stack call/ret.
 * - Track 2 (fn->lower_as_frame): main, loops, recursion, @yield(), @offload(),
 *   blocking extern fn, async fn ptrs -> heap Slab Frame + scratch_sqe/cqe musttail hops.
 */
bool cev_codegen_ll(const CevProgram *prog,
                    CevArena *arena,
                    CevDiagList *diags,
                    CevOptMode opt_mode,
                    CevRuntimeMode runtime_mode,
                    uint32_t sanitize_flags,
                    CevBuf *out);

#endif /* CEV_CODEGEN_LL_H */
