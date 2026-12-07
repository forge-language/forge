#ifndef FORGE_C_NAMES_H
#define FORGE_C_NAMES_H

#include "ast.h"

typedef struct {
    char **data;
    size_t count;
} ForgeCNames;

/* True when a Forge identifier cannot be emitted verbatim into generated C. */
bool forge_c_name_reserved(ForgeStr name);

/* Rewrite reserved, non-ABI identifiers in place to an injective `fgu_` form.
 * Run once, after semantic checks and before native C emission. The returned
 * allocations back the rewritten names and must outlive the Program's use. */
ForgeCNames forge_escape_c_names(Program *prog);
void forge_c_names_free(ForgeCNames *names);

#endif
