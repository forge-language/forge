#define _GNU_SOURCE
#include "module_loader.h"
#include "lexer.h"
#include "mod_registry.h"
#include "local_index.h"
#include "parser.h"
#include "forge/platform.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#define FORGE_MAX_IMPORT_DEPTH 64

typedef struct {
    ForgeStr name; /* Borrows the basename in path, owned by the resulting FileModule. */
    char *path;
    bool found_by_name;
} LoadedModule;
_Static_assert(offsetof(LoadedModule, name) == 0, "module index key must be first");

typedef struct {
    const ForgeModuleConfig *cfg;
    char entry_dir[PATH_MAX];
    LoadedModule *loaded;
    ForgeLocalIndex names, import_names;
    size_t loaded_capacity, import_depth;
    size_t modules, functions, sources, imports, constants, structs, enums;
} ModuleResolver;

static void dirname_of(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
#if defined(FORGE_OS_WINDOWS)
    const char *bslash = strrchr(path, '\\');
    if (!slash || (bslash && bslash > slash)) slash = bslash;
#endif
    if (!slash) { strcpy(out, "."); return; }
    size_t len = (size_t)(slash - path);
    if (!len) len = 1;
    if (len >= cap) forge_die("entry directory path is too long");
    memcpy(out, path, len);
    out[len] = '\0';
}

static ForgeStr basename_module(ForgeStr path) {
    const char *start = path.data;
    for (size_t i = 0; i < path.len; i++) {
        if (path.data[i] == '/' || path.data[i] == '\\') start = path.data + i + 1;
    }
    size_t len = path.len - (size_t)(start - path.data);
    if (len > 3 && start[len - 3] == '.' && start[len - 2] == 'f' && start[len - 1] == 'g')
        len -= 3;
    ForgeStr r = { (char *)start, len };
    return r;
}

static bool existing_path(const char *path, int written, size_t cap) {
    return written >= 0 && (size_t)written < cap && fr_path_exists(path);
}

static bool is_prebuilt_lib(const char *lib_dir, ForgeStr name) {
    if (!lib_dir || name.len > INT_MAX) return false;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/libforge_%.*s.a", lib_dir, (int)name.len, name.data);
    return existing_path(path, n, sizeof(path));
}

static bool absolute_path(ForgeStr path) {
    if (path.data[0] == '/') return true;
#if defined(FORGE_OS_WINDOWS)
    return path.data[0] == '\\' || (path.len >= 2 && path.data[1] == ':');
#else
    return false;
#endif
}

static bool resolve_module_path(ModuleResolver *r, ForgeStr name, ForgeStr path, char *out, size_t cap) {
    if (name.len > INT_MAX || path.len > INT_MAX) forge_die("module path is too long");
    if (path.data && absolute_path(path)) {
        int n = snprintf(out, cap, "%.*s", (int)path.len, path.data);
        return existing_path(out, n, cap);
    }
    ForgeStr stem = path.data ? path : name;
    const char *nul = memchr(stem.data, '\0', stem.len);
    if (nul) stem.len = (size_t)(nul - stem.data);
    ForgeStr extension = forge_str(path.data ? "" : ".fg");
    size_t flat_len = stem.len + extension.len;
    for (size_t i = 0; i <= r->cfg->include_dir_count; i++) {
        const char *base = i ? r->cfg->include_dirs[i - 1] : r->entry_dir;
        size_t base_len = strlen(base);
        size_t slash = !base_len || base[base_len - 1] != '/';
        if (base_len >= cap || flat_len + slash >= cap - base_len) continue;

        memcpy(out, base, base_len);
        if (slash) out[base_len++] = '/';
        char *tail = out + base_len;
        memcpy(tail, stem.data, stem.len);
        memcpy(tail + stem.len, extension.data, extension.len + 1);
        if (fr_path_exists(out)) return true;

        if (path.data || cap - base_len - flat_len <= stem.len + 1) continue;
        /* Shift the full name.fg suffix, including its terminator, to form name/name.fg. */
        memmove(tail + stem.len + 1, tail, flat_len + 1);
        tail[stem.len] = '/';
        if (fr_path_exists(out)) return true;
    }
    return false;
}

static void merge_import(ModuleResolver *r, Program *prog, ForgeStr name) {
    if (forge_local_find(&r->import_names, prog->imports, prog->import_count,
                         sizeof(*prog->imports), name) != SIZE_MAX) return;
    prog->imports = forge_array_reserve(prog->imports, prog->import_count, &r->imports,
                                        sizeof(*prog->imports), 8);
    prog->imports[prog->import_count++] = name;
    forge_local_push(&r->import_names, name);
}

static void *append_decls(void *items, size_t *count, size_t *capacity,
                          const void *added, size_t extra, size_t size) {
    if (!extra) return items;
    if (extra > SIZE_MAX - *count) forge_die("too many module declarations");
    items = forge_array_reserve(items, *count + extra - 1, capacity, size, 8);
    memcpy((char *)items + *count * size, added, extra * size);
    *count += extra;
    return items;
}

static void merge_program_decls(ModuleResolver *r, Program *p, Program *mod) {
    p->source_files = append_decls(p->source_files, &p->source_count, &r->sources,
                                   mod->source_files, mod->source_count, sizeof(*p->source_files));
    p->consts = append_decls(p->consts, &p->const_count, &r->constants,
                             mod->consts, mod->const_count, sizeof(*p->consts));
    p->structs = append_decls(p->structs, &p->struct_count, &r->structs,
                              mod->structs, mod->struct_count, sizeof(*p->structs));
    p->enums = append_decls(p->enums, &p->enum_count, &r->enums,
                            mod->enums, mod->enum_count, sizeof(*p->enums));
    /* program_free still owns the source arrays, but the destination now owns their elements. */
    mod->source_count = mod->const_count = mod->struct_count = mod->enum_count = 0;
}

static void load_module(ModuleResolver *r, Program *p, ForgeStr name, ForgeStr path, bool required);

static void load_import_path(ModuleResolver *r, Program *p, ForgeStr path) {
    if (!path.len || memchr(path.data, '\0', path.len))
        forge_die("import path must be nonempty and contain no NUL byte");
    load_module(r, p, basename_module(path), path, true);
}

static void load_parsed_module(ModuleResolver *r, Program *p, LoadedModule module,
                               Program *mod, char *text) {
    const char *invalid = mod->library.present ? "a library block" :
                          mod->process_count ? "a process" : mod->native_count ? "native blocks" : NULL;
    if (invalid) {
        fprintf(stderr, "forge: module '%.*s' cannot contain %s\n",
                (int)module.name.len, module.name.data, invalid);
        exit(1);
    }
    for (size_t i = 0; i < mod->import_count; i++) {
        ForgeStr imp = mod->imports[i];
        if (forge_import_is_stdlib(imp))
            merge_import(r, p, imp);
        else
            load_module(r, p, imp, (ForgeStr){0}, true);
    }
    for (size_t i = 0; i < mod->path_import_count; i++)
        load_import_path(r, p, mod->path_imports[i]);

    FileModule fm = {.name = module.name, .path = module.path, .source = text,
                     .functions = mod->functions};
    for (size_t i = 0; i < mod->fn_count; i++) {
        FnDecl fn = mod->functions[i];
        if (fn.is_extern) {
            p->functions = forge_array_reserve(p->functions, p->fn_count, &r->functions,
                                               sizeof(*p->functions), 8);
            p->functions[p->fn_count++] = fn;
        } else {
            fm.functions[fm.fn_count++] = fn;
        }
    }
    mod->functions = NULL;
    mod->fn_count = 0;
    if (!fm.fn_count) { free(fm.functions); fm.functions = NULL; }
    p->modules = forge_array_reserve(p->modules, p->module_count, &r->modules,
                                     sizeof(*p->modules), 8);
    p->modules[p->module_count++] = fm;
    merge_program_decls(r, p, mod);
}

static void load_module(ModuleResolver *r, Program *p, ForgeStr name, ForgeStr path, bool required) {
    size_t index = forge_local_find(&r->names, r->loaded, r->names.count, sizeof(*r->loaded), name);
    if (!path.data) {
        if (index != SIZE_MAX && r->loaded[index].found_by_name) return;
        if (is_prebuilt_lib(r->cfg->lib_dir, name)) {
            if (required) merge_import(r, p, name); /* The entry already lists its imports. */
            return;
        }
    }
    char resolved[PATH_MAX];
    if (!resolve_module_path(r, name, path, resolved, sizeof(resolved))) {
        if (!path.data && index != SIZE_MAX) {
            r->loaded[index].found_by_name = true;
            return;
        }
        if (!required) return;
        fprintf(stderr, "forge: cannot find module '%.*s'", (int)name.len, name.data);
        if (path.data) fprintf(stderr, " (%.*s)", (int)path.len, path.data);
        fputc('\n', stderr);
        exit(1);
    }
    if (index != SIZE_MAX) {
        LoadedModule *existing = &r->loaded[index];
        if (!forge_same_file(existing->path, resolved)) {
            fprintf(stderr, "forge: conflicting paths for module '%.*s': '%s' and '%s'\n",
                    (int)name.len, name.data, existing->path, resolved);
            exit(1);
        }
        if (!path.data) existing->found_by_name = true;
        return;
    }
    if (r->import_depth >= FORGE_MAX_IMPORT_DEPTH) forge_die("module import nesting too deep (maximum 64)");
    size_t length;
    char *text = forge_read_source(resolved, &length);
    if (!text) {
        fprintf(stderr, "forge: cannot read module '%s'\n", resolved);
        exit(1);
    }
    LoadedModule module = {.path = strdup(resolved), .found_by_name = !path.data};
    if (!module.path) forge_die("out of memory");
    module.name = basename_module(forge_str(module.path));
    r->loaded = forge_array_reserve(r->loaded, r->names.count, &r->loaded_capacity, sizeof(*r->loaded), 8);
    r->loaded[r->names.count] = module;
    forge_local_push(&r->names, module.name);

    Lexer lx;
    lexer_init(&lx, text, length);
    Program mod = parse_program_named(&lx, resolved);
    r->import_depth++;
    load_parsed_module(r, p, module, &mod, text);
    r->import_depth--;
    program_free(&mod);
}

void forge_load_modules(Program *p, const ForgeModuleConfig *cfg) {
    p->binary_lib_dir = cfg->lib_dir;
    if (!p->import_count && !p->path_import_count) return;
    ModuleResolver r = {.cfg = cfg, .imports = p->import_count, .import_names = {.count = p->import_count},
                        .sources = p->source_count,
                        .functions = p->fn_count, .constants = p->const_count,
                        .structs = p->struct_count, .enums = p->enum_count};
    dirname_of(cfg->entry_path, r.entry_dir, sizeof(r.entry_dir));
    size_t entry_imports = p->import_count;
    for (size_t i = 0; i < entry_imports; i++) {
        ForgeStr imp = p->imports[i];
        if (!forge_import_is_stdlib(imp))
            load_module(&r, p, imp, (ForgeStr){0}, false);
    }
    for (size_t i = 0; i < p->path_import_count; i++)
        load_import_path(&r, p, p->path_imports[i]);

    forge_local_free(&r.import_names);
    size_t kept = 0;
    for (size_t i = 0; i < p->import_count; i++) {
        ForgeStr name = p->imports[i];
        size_t index = forge_local_find(&r.names, r.loaded, r.names.count, sizeof(*r.loaded), name);
        if (index != SIZE_MAX && (r.loaded[index].found_by_name ||
            (!forge_import_is_stdlib(name) && !is_prebuilt_lib(cfg->lib_dir, name)))) continue;
        p->imports[kept++] = name;
    }
    p->import_count = kept;
    forge_local_free(&r.names);
    free(r.loaded);
}
