#ifndef FORGE_MOD_REGISTRY_H
#define FORGE_MOD_REGISTRY_H

#include "common.h"
#include "ast.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef enum { EFFECT_NONE, EFFECT_ALLOCATE, EFFECT_BORROW, EFFECT_RELEASE,
               EFFECT_CONSUME, EFFECT_RESET } ForgeEffect;
typedef enum { RESOURCE_NONE, RESOURCE_COMMAND, RESOURCE_MUTEX, RESOURCE_GPU,
               RESOURCE_VIEW, RESOURCE_BUILDER, RESOURCE_ARENA, RESOURCE_PROCESS,
               RESOURCE_TCP, RESOURCE_UDP, RESOURCE_HTTP, RESOURCE_SERVER,
               RESOURCE_THREAD } ForgeResource;

/* Release symbol for compiler-managed owners; *failure is the allocator's
 * no-owner sentinel. NULL means the kind cannot be an `own` binding. */
const char *forge_resource_cleanup(ForgeResource kind, int64_t *failure);

typedef struct {
    ForgeStr fr_name;
    const char *c_name;
    /* Result followed by arguments: v=void, i=int, f=float, s=string,
     * p=pointer. Integer runtime handles remain integers. */
    const char *signature;
    ForgeEffect effect;
    ForgeResource resource;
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
