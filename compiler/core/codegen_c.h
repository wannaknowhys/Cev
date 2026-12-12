#ifndef CEV_CODEGEN_C_H
#define CEV_CODEGEN_C_H

#include "ast.h"

bool cev_codegen_c(const CevProgram *prog, CevArena *arena, CevDiagList *diags, CevBuf *out);

#endif /* CEV_CODEGEN_C_H */
