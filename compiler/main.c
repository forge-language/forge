#include "semantic.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "common.h"
#include "lexer.h"
#include "parser.h"
#include "optimize.h"
#include "module_loader.h"
#include "mod_registry.h"
#include "native_output.h"
#include "driver.h"
#include "symbols.h"
#include "source.h"

static void usage(const char *prog) {
    fprintf(stderr, "Forge %s - AOT native compiler\n", FORGE_VERSION);
    fprintf(stderr, "Usage:\n");
    fprintf(stderr, "  %s <input.fg> [-o <binary>]       Compile native output (default: input basename)\n", prog);
    fprintf(stderr, "  %s <input.fg> -o <output.c> --emit-c   Emit C source only\n", prog);
    fprintf(stderr, "  %s --lib <input.fg> -o <lib.a> --header <lib.h>\n", prog);
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  --emit-js          Emit JavaScript for browser/native-JS FFI\n");
    fprintf(stderr, "  --emit-c           Emit C instead of a native binary\n");
    fprintf(stderr, "  --forge-root PATH  Project root (include/, build/lib)\n");
    fprintf(stderr, "  --lib-dir PATH     Directory containing libforge_*.a\n");
    fprintf(stderr, "  -I PATH            Extra include directory (also searches for .fg modules)\n");
    fprintf(stderr, "  -l NAME             Link libforge_NAME.a (repeatable)\n");
    fprintf(stderr, "  --cc PATH          C compiler for native output (default: CC, clang, gcc, or cc)\n");
    fprintf(stderr, "  --check            Parse and check visible types; exit 0 on success (for LSP / CI)\n");
    fprintf(stderr, "  --symbols-json     Print document symbols as JSON to stdout\n");
    fprintf(stderr, "  --diagnostics-json Emit parse/semantic errors as JSON lines on stderr\n");
    fprintf(stderr, "  --keep-temp        Keep intermediate object files\n");
}

static const char *option_value(int argc, char **argv, int *index) {
    if (*index + 1 >= argc || argv[*index + 1][0] == '-') {
        fprintf(stderr, "forge: option '%s' requires a value\n", argv[*index]);
        exit(1);
    }
    return argv[++*index];
}

static int usage_error(const char *message) {
    fprintf(stderr, "forge: fatal: %s\n", message);
    return 1;
}

static char *default_output(const char *input) {
    const char *name = forge_output_basename(input);
    size_t len = strlen(name);
    if (len > 3 && strcmp(name + len - 3, ".fg") == 0) len -= 3;
    if (!len) return NULL;
    char *path = malloc(len + 5);
    if (!path) forge_die("out of memory");
    memcpy(path, name, len);
    path[len] = '\0';
#ifdef _WIN32
    memcpy(path + len, ".exe", 5);
#endif
    return path;
}

static bool needs_module_search(const Program *prog) {
    if (prog->path_import_count) return true;
    for (size_t i = 0; i < prog->import_count; i++)
        if (!forge_import_is_stdlib(prog->imports[i])) return true;
    return false;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }

    bool emit_js = false;
    bool lib_mode = false;
    bool check_only = false;
    bool symbols_json = false;
    bool diagnostics_json = false;
    const char *input = NULL;
    const char *output = NULL;
    const char *header = NULL;

    ForgeDriverConfig cfg;
    forge_driver_config_init(&cfg);

    const char *includes[256];
    const char *link_libs[32];
    const char *lib_dirs[32];
    size_t include_count = 0;
    size_t link_lib_count = 0;
    size_t lib_dir_count = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("forge %s\n", FORGE_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--lib") == 0) {
            lib_mode = true;
        } else if (strcmp(argv[i], "-o") == 0) {
            output = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--header") == 0) {
            header = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--emit-js") == 0) {
            emit_js = true;
        } else if (strcmp(argv[i], "--emit-c") == 0) {
            cfg.emit_c_only = true;
        } else if (strcmp(argv[i], "--forge-root") == 0) {
            cfg.forge_root = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--lib-dir") == 0) {
            cfg.lib_dir = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--cc") == 0) {
            cfg.cc = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "--check") == 0) {
            check_only = true;
        } else if (strcmp(argv[i], "--symbols-json") == 0) {
            symbols_json = true;
        } else if (strcmp(argv[i], "--diagnostics-json") == 0) {
            diagnostics_json = true;
        } else if (strcmp(argv[i], "--keep-temp") == 0) {
            cfg.keep_intermediate = true;
        } else if (strcmp(argv[i], "-I") == 0) {
            if (include_count == sizeof(includes) / sizeof(includes[0]))
                return usage_error("too many include directories (maximum 256)");
            includes[include_count++] = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "-l") == 0) {
            if (link_lib_count == sizeof(link_libs) / sizeof(link_libs[0]))
                return usage_error("too many link libraries (maximum 32)");
            link_libs[link_lib_count++] = option_value(argc, argv, &i);
        } else if (strcmp(argv[i], "-L") == 0) {
            if (lib_dir_count == sizeof(lib_dirs) / sizeof(lib_dirs[0]))
                return usage_error("too many library directories (maximum 32)");
            lib_dirs[lib_dir_count++] = option_value(argc, argv, &i);
        } else if (argv[i][0] != '-') {
            if (input) return usage_error("multiple input files are not supported");
            input = argv[i];
        } else {
            fprintf(stderr, "forge: unknown option '%s'\n", argv[i]);
            return 1;
        }
    }

    cfg.extra_includes = includes;
    cfg.extra_include_count = include_count;
    cfg.link_libs = link_libs;
    cfg.link_lib_count = link_lib_count;
    cfg.extra_lib_dirs = lib_dirs;
    cfg.extra_lib_dir_count = lib_dir_count;

    if (!input) {
        usage(argv[0]);
        return 1;
    }
    if (lib_mode && !header) {
        fprintf(stderr, "forge: library mode requires --header\n");
        return 1;
    }

    size_t len = 0;
    forge_set_diagnostics_json(diagnostics_json);
    char *src = forge_read_source(input, &len);
    if (!src) {
        fprintf(stderr, "forge: cannot read input file '%s'\n", input);
        return 1;
    }

    ForgeDiagnostics diagnostics = {0};
    forge_set_diagnostics(&diagnostics);
    Lexer lx;
    lexer_init(&lx, src, len);
    int rc = 1;
    char *inferred_output = NULL;
    Program prog = parse_program_named(&lx, input);
    if (diagnostics.count) goto cleanup;

    bool uses_toolchain = !(symbols_json || check_only || cfg.emit_c_only || emit_js);
    if (uses_toolchain || (!cfg.lib_dir && needs_module_search(&prog)))
        forge_driver_detect_paths(&cfg, argv[0]);
    ForgeModuleConfig mcfg = {
        .entry_path = input,
        .lib_dir = cfg.lib_dir,
        .include_dirs = includes,
        .include_dir_count = include_count,
    };
    forge_load_modules(&prog, &mcfg);
    if (diagnostics.count) goto cleanup;
    forge_check_program(&prog);
    if (diagnostics.count) goto cleanup;
    forge_set_diagnostics(NULL);
    rc = 0;
    if (symbols_json) {
        forge_emit_symbols_json(&prog, stdout);
        if (fflush(stdout) == EOF || ferror(stdout)) {
            fprintf(stderr, "forge: failed to write document symbols\n");
            rc = 1;
        }
    } else {
        optimize_program(&prog);
    }

    if (symbols_json || check_only) goto cleanup;

    if (!output && !lib_mode && !emit_js && !cfg.emit_c_only) {
        inferred_output = default_output(input);
        if (!inferred_output) {
            rc = usage_error("cannot infer output filename; use -o");
            goto cleanup;
        }
        output = inferred_output;
    }
    if (output && !lib_mode && !emit_js && !cfg.emit_c_only &&
        forge_native_output_needs_exe(output)) {
        size_t len = strlen(output);
        inferred_output = malloc(len + sizeof(".exe"));
        if (!inferred_output) forge_die("out of memory");
        memcpy(inferred_output, output, len);
        memcpy(inferred_output + len, ".exe", sizeof(".exe"));
        output = inferred_output;
    }
    if (emit_js && (lib_mode || cfg.emit_c_only || !output || link_lib_count))
        rc = usage_error("--emit-js requires -o and cannot be combined with native library options");
    else if (lib_mode && !output)
        rc = usage_error("library mode requires -o");
    else
        rc = forge_write_outputs(&prog, output, lib_mode ? header : NULL, emit_js, &cfg);

cleanup:
    if (diagnostics.count) forge_diagnostics_emit(&diagnostics);
    forge_set_diagnostics(NULL);
    program_free(&prog);
    free(src);
    free(inferred_output);
    return rc;
}
