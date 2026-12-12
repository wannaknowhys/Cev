#ifndef CEV_PARSER_H
#define CEV_PARSER_H

#include "ast.h"

bool cev_parse(const CevTokenList *tokens,
               CevArena *arena,
               CevDiagList *diags,
               CevProgram *out_prog);

#endif /* CEV_PARSER_H */
