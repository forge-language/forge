#ifndef FORGE_MOD_REGISTRY_H
#define FORGE_MOD_REGISTRY_H

#include "common.h"
#include "ast.h"
#include <stddef.h>
#include <stdio.h>

typedef struct {
    ForgeStr fr_name;
    const char *c_name;
    /* Result followed by arguments: v=void, i=int, f=float, s=string,
     * p=pointer. Integer runtime handles remain integers. */
    const char *signature;
} ForgeStdFn;

typedef struct {
    ForgeStr name;
    const char *header;
    const ForgeStdFn *fns;
    size_t fn_count;
} ForgeModule;

/* Borrows one immutable import list. Earlier imports and entries take precedence. */
typedef struct {
    const ForgeStr *imports;
    size_t import_count;
    const ForgeStdFn **slots;
    size_t probes;
    size_t mask;
    bool built;
} ForgeStdLookup;

void forge_std_lookup_init(ForgeStdLookup *lookup, const ForgeStr *imports, size_t import_count);
const ForgeStdFn *forge_std_lookup(ForgeStdLookup *lookup, ForgeStr name);
const char *forge_std_lookup_c_name(ForgeStdLookup *lookup, ForgeStr name);
void forge_std_lookup_free(ForgeStdLookup *lookup);

const ForgeStdFn *forge_builtin_print(ForgeStr name);
const ForgeModule *forge_std_module(ForgeStr name);
const char *forge_std_header(ForgeStr module);
int forge_import_is_stdlib(ForgeStr name);
void forge_lib_mangle(char *out, size_t cap, ForgeStr lib, ForgeStr fn);
void forge_emit_module_symbol(FILE *out, ForgeStr mod, ForgeStr fn);
int forge_import_is_file_module(Program *prog, ForgeStr name);

#endif
