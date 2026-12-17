#define _GNU_SOURCE
#include "driver.h"
#include "compiler_output.h"
#include "codegen.h"
#include "forge/platform.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#if !defined(FORGE_OS_WINDOWS)
#include <sys/wait.h>
#include <unistd.h>
#define FORGE_HAVE_UNISTD 1
#else
#include <process.h>
#ifndef PATH_MAX
#define PATH_MAX MAX_PATH
#endif
#endif

typedef struct {
    char **items;
    unsigned char *owned;
    size_t count;
    size_t cap;
} Argv;

static void argv_init(Argv *a) {
    a->items = NULL;
    a->owned = NULL;
    a->count = 0;
    a->cap = 0;
}

static void argv_push_internal(Argv *a, char *s, int owned) {
    if (a->count == a->cap) {
        size_t owned_cap = a->cap;
        a->items = forge_array_reserve(a->items, a->count, &a->cap, sizeof(*a->items), 32);
        a->owned = forge_array_reserve(a->owned, a->count, &owned_cap, sizeof(*a->owned), 32);
    }
    a->items[a->count] = s;
    a->owned[a->count] = owned ? 1 : 0;
    a->count++;
}

static void argv_push(Argv *a, char *s) {
    argv_push_internal(a, s, 0);
}

static void argv_push_owned(Argv *a, char *s) {
    if (!s) forge_die("out of memory");
    argv_push_internal(a, s, 1);
}

static char *concat(const char *prefix, const char *value) {
    size_t n = strlen(prefix), m = strlen(value);
    if (m > SIZE_MAX - n - 1) forge_die("driver argument too long");
    char *s = malloc(n + m + 1);
    if (!s) forge_die("out of memory");
    memcpy(s, prefix, n);
    memcpy(s + n, value, m + 1);
    return s;
}

static void argv_free(Argv *a) {
    for (size_t i = 0; i < a->count; i++) {
        if (a->owned[i]) free(a->items[i]);
    }
    free(a->items);
    free(a->owned);
    a->items = NULL;
    a->owned = NULL;
    a->count = a->cap = 0;
}

static void argv_add_opt(Argv *a, int opt_level) {
    char opt[8];
    snprintf(opt, sizeof(opt), "-O%d", opt_level < 0 ? 2 : (opt_level > 3 ? 3 : opt_level));
    argv_push_owned(a, strdup(opt));
}

static void argv_add_lto(Argv *a) {
#if !defined(FORGE_OS_WINDOWS)
    argv_push_owned(a, strdup("-flto"));
#else
    (void)a;
#endif
}

static void argv_add_includes(Argv *a, const ForgeDriverConfig *cfg) {
    if (cfg->include_dir) argv_push_owned(a, concat("-I", cfg->include_dir));
    for (size_t i = 0; i < cfg->extra_include_count; i++)
        argv_push_owned(a, concat("-I", cfg->extra_includes[i]));
}

#if defined(FORGE_OS_WINDOWS)
/* _spawnvp joins its arguments with spaces. Protect argv boundaries for the
 * child's CRT, including trailing backslashes before a closing quote. */
static char *quote_windows_arg(const char *arg) {
    size_t length = strlen(arg);
    if (length > (SIZE_MAX - 3) / 2) forge_die("native compiler argument too long");
    char *quoted = malloc(2 * length + 3);
    if (!quoted) forge_die("out of memory");
    char *out = quoted;
    *out++ = '"';
    for (;;) {
        size_t slashes = strspn(arg, "\\");
        arg += slashes;
        size_t copies = (*arg == '"' || !*arg) ? 2 * slashes : slashes;
        memset(out, '\\', copies);
        out += copies;
        if (!*arg) break;
        if (*arg == '"') *out++ = '\\';
        *out++ = *arg++;
    }
    *out++ = '"';
    *out = '\0';
    return quoted;
}
#endif

static int exec_argv(Argv *a) {
    argv_push(a, NULL);
#if defined(FORGE_OS_WINDOWS)
    const char **args = malloc(a->count * sizeof(*args));
    if (!args) forge_die("out of memory");
    for (size_t i = 0; i + 1 < a->count; ++i) {
        const char *arg = a->items[i];
        args[i] = !*arg || strpbrk(arg, " \t\"") ? quote_windows_arg(arg) : arg;
    }
    args[a->count - 1] = NULL;
    int rc = (int)_spawnvp(_P_WAIT, a->items[0], args);
    if (rc < 0) fprintf(stderr, "forge: failed to run '%s': %s\n", a->items[0], strerror(errno));
    for (size_t i = 0; i + 1 < a->count; ++i) {
        if (args[i] != a->items[i]) free((void *)args[i]);
    }
    free(args);
    return rc < 0 ? 1 : rc;
#else
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "forge: fork failed: %s\n", strerror(errno));
        return 1;
    }
    if (pid == 0) {
        execvp(a->items[0], a->items);
        fprintf(stderr, "forge: failed to run '%s': %s\n", a->items[0], strerror(errno));
        _exit(127);
    }
    int status = 0;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    if (waited < 0) {
        fprintf(stderr, "forge: waitpid failed: %s\n", strerror(errno));
        return 1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
    }
    return 0;
#endif
}

static int compile_c_source(Program *prog, const char *obj_path, const ForgeDriverConfig *cfg, const char *cc,
                            void (*emit)(Program *, FILE *, const char *)) {
    char cpath[PATH_MAX];
    if (fr_make_temp_path(cpath, sizeof(cpath), "forge", ".c") != 0) {
        fprintf(stderr, "forge: cannot create temp file\n");
        return 1;
    }
    FILE *out = fopen(cpath, "w");
    if (!out) {
        remove(cpath);
        return 1;
    }
    emit(prog, out, "forge_runtime.h");
    int write_failed = ferror(out);
    if (fclose(out) != 0 || write_failed) { remove(cpath); return 1; }

    Argv args;
    argv_init(&args);
    argv_push(&args, (char *)cc);
    argv_push(&args, "-std=c11");
    argv_add_opt(&args, cfg->opt_level > 0 ? cfg->opt_level : 3);
    if (cfg->opt_level > 0 && getenv("FORGE_ENABLE_LTO")) argv_add_lto(&args);
    argv_add_includes(&args, cfg);
    argv_push(&args, "-c");
    argv_push(&args, cpath);
    argv_push(&args, "-o");
    argv_push(&args, (char *)obj_path);
    int rc = exec_argv(&args);
    argv_free(&args);
    if (!cfg->keep_intermediate) remove(cpath);
    if (rc != 0) fprintf(stderr, "forge: native compilation failed\n");
    return rc;
}

static void emit_program(Program *prog, FILE *out, const char *runtime_include) {
    codegen_emit(prog, out, runtime_include);
}

static bool legacy_link_group(char *line) {
    if (*line == '-') return true;
    /* Also accept old lines listing multiple bare archive paths. If a
     * filename is missing, keep the SDK entry whole for the linker diagnostic. */
    while (*line) {
        char *end = line + strcspn(line, " \t");
        char saved = *end;
        *end = '\0';
        bool known = *line == '-' || fr_path_exists(line);
        *end = saved;
        if (!known) return false;
        line = end + strspn(end, " \t");
    }
    return true;
}

static void argv_add_link_line(Argv *a, char *line) {
    size_t len = strlen(line);
    if (len && line[len - 1] == '\r') line[--len] = '\0';
    char *p = line + strspn(line, " \t");
    if (!*p || *p == '#') return;
    /* The SDK writes one library path per line. Keep grouped flag lines
     * accepted by older SDKs, without tokenizing spaces inside a path. */
    if (fr_path_exists(line)) {
        argv_push_owned(a, strdup(line));
        return;
    }
    char *end = line + len;
    while (end > p && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
    if (!strpbrk(p, " \t") || fr_path_exists(p) || !legacy_link_group(p)) {
        argv_push_owned(a, strdup(p));
        return;
    }
    char *save = NULL;
    for (char *tok = strtok_r(p, " \t", &save); tok; tok = strtok_r(NULL, " \t", &save))
        argv_push_owned(a, strdup(tok));
}

static int argv_add_link_extras(Argv *a, const char *lib_dir) {
    if (!lib_dir) return 0;
    char *path = concat(lib_dir, "/forge.link");
    FILE *f = fopen(path, "r");
    if (!f) {
        int error = errno;
        if (error != ENOENT)
            fprintf(stderr, "forge: cannot open SDK link metadata '%s': %s\n", path, strerror(error));
        free(path);
        return error != ENOENT;
    }
    char *line = NULL;
    size_t length = 0, capacity = 0;
    int ch;
    while ((ch = fgetc(f)) != EOF) {
        if (ch == '\0') break;
        line = forge_array_reserve(line, length, &capacity, sizeof(*line), 256);
        if (ch == '\n') {
            line[length] = '\0';
            argv_add_link_line(a, line);
            length = 0;
        } else {
            line[length++] = (char)ch;
        }
    }
    int error = ferror(f) || ch == '\0';
    if (!error && length) {
        line = forge_array_reserve(line, length, &capacity, sizeof(*line), 256);
        line[length] = '\0';
        argv_add_link_line(a, line);
    }
    if (fclose(f) != 0) error = 1;
    if (error) fprintf(stderr, "forge: cannot read SDK link metadata '%s' as text\n", path);
    free(line);
    free(path);
    return error;
}

static int link_object(const Program *prog, const char *obj_path, const char *output_path,
                       const ForgeDriverConfig *cfg, const char *cc) {
    Argv args;
    argv_init(&args);
    argv_push(&args, (char *)cc);
    argv_push(&args, (char *)obj_path);
    argv_push(&args, "-o");
    argv_push(&args, (char *)output_path);
    if (cfg->lib_dir) argv_push_owned(&args, concat("-L", cfg->lib_dir));
    for (size_t i = 0; i < cfg->extra_lib_dir_count; i++)
        argv_push_owned(&args, concat("-L", cfg->extra_lib_dirs[i]));
    for (size_t i = 0; i < cfg->link_lib_count; i++)
        argv_push_owned(&args, concat("-l", cfg->link_libs[i]));
    for (size_t i = 0; i < prog->import_count; i++) {
        if (forge_str_eq(prog->imports[i], forge_str("compiler_output"))) {
            argv_push(&args, "-lforge_compiler_output");
            break;
        }
    }
    argv_push(&args, "-lforge_runtime");
    argv_push(&args, "-lforge_std");
    /* threading in forge_std calls back into runtime; repeat the archive pair
     * for linkers that resolve static archives in one left-to-right pass. */
    argv_push(&args, "-lforge_runtime");
    argv_push(&args, "-lforge_std");
    if (argv_add_link_extras(&args, cfg->lib_dir) != 0) {
        argv_free(&args);
        return 1;
    }
#if defined(FORGE_OS_WINDOWS)
    argv_push(&args, "-lws2_32");
#else
    argv_push(&args, "-pthread");
#endif
    argv_push(&args, "-lm");
    int rc = exec_argv(&args);
    argv_free(&args);
    return rc;
}

#if defined(FORGE_HAVE_UNISTD)
static bool command_in_path(const char *cmd) {
    const char *path = getenv("PATH");
    if (!path || !cmd || !cmd[0]) return false;

    char *path_copy = strdup(path);
    if (!path_copy) return false;

    bool found = false;
    char *save = NULL;
    for (char *dir = strtok_r(path_copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        size_t len = strlen(dir) + strlen(cmd) + 2;
        char *full = (char *)malloc(len);
        if (!full) continue;
        snprintf(full, len, "%s/%s", dir, cmd);
        if (access(full, X_OK) == 0) found = true;
        free(full);
        if (found) break;
    }
    free(path_copy);
    return found;
}
#endif

static const char *detect_default_cc(void) {
    const char *cc = getenv("CC");
    if (cc && cc[0]) return cc;

#if defined(FORGE_HAVE_UNISTD)
    static const char *candidates[] = {"clang", "gcc", "cc", NULL};
    for (size_t i = 0; candidates[i]; i++) {
        if (command_in_path(candidates[i])) return candidates[i];
    }
#endif
    return "cc";
}

static const char *driver_cc(const ForgeDriverConfig *cfg) {
    return cfg->cc ? cfg->cc : detect_default_cc();
}

void forge_driver_config_init(ForgeDriverConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->opt_level = 3;
}

static int join_path(char *out, size_t cap, const char *root, const char *suffix) {
    size_t a = strlen(root), b = strlen(suffix);
    if (a >= cap || b >= cap - a) return 0;
    memcpy(out, root, a);
    memcpy(out + a, suffix, b + 1);
    return 1;
}

static int executable_path(const char *argv0, char *out, size_t cap) {
#if defined(FORGE_OS_WINDOWS)
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)cap);
    if (!n || n >= cap) return 0;
    fr_path_normalize(out);
    return 1;
#elif defined(__linux__)
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    if (n > 0 && (size_t)n < cap - 1) { out[n] = '\0'; return 1; }
#elif defined(__APPLE__)
    uint32_t size = (uint32_t)cap;
    char unresolved[PATH_MAX];
    if (_NSGetExecutablePath(unresolved, &size) == 0 && realpath(unresolved, out)) return 1;
#endif
#if defined(FORGE_OS_WINDOWS)
    (void)argv0;
    return 0;
#else
    return argv0 && realpath(argv0, out) != NULL;
#endif
}

void forge_driver_detect_paths(ForgeDriverConfig *cfg, const char *argv0) {
    static char rootbuf[PATH_MAX];
    static char libbuf[PATH_MAX];
    static char incbuf[PATH_MAX];

    if (!cfg->forge_root) {
        const char *root = getenv("FORGE_ROOT");
        if (root && root[0]) cfg->forge_root = root;
    }
    if (!cfg->forge_root) {
        char resolved[PATH_MAX];
        if (executable_path(argv0, resolved, sizeof(resolved))) {
            char *slash = strrchr(resolved, '/');
            if (slash) *slash = '\0';
            for (int parent = 0; parent < 2; parent++) {
                slash = strrchr(resolved, '/');
                if (!slash) break;
                *slash = '\0';
                char header[PATH_MAX];
                if (join_path(header, sizeof(header), resolved, "/include/forge_runtime.h") &&
                    fr_path_exists(header)) {
                    memcpy(rootbuf, resolved, strlen(resolved) + 1);
                    cfg->forge_root = rootbuf;
                    break;
                }
            }
        }
    }
    if (!cfg->forge_root) cfg->forge_root = ".";

    if (!cfg->lib_dir && forge_find_sdk_libdir(cfg->forge_root, libbuf, sizeof(libbuf)))
        cfg->lib_dir = libbuf;
    if (!cfg->include_dir) {
        if (join_path(incbuf, sizeof(incbuf), cfg->forge_root, "/include") &&
            fr_path_exists(incbuf)) cfg->include_dir = incbuf;
    }
}

static bool output_is_c(const char *path) {
    if (!path) return false;
    size_t n = strlen(path);
    return n > 2 && strcmp(path + n - 2, ".c") == 0;
}

int forge_driver_compile_program(Program *prog, const char *output_path, const ForgeDriverConfig *cfg) {
    if (cfg->emit_c_only || output_is_c(output_path)) {
        FILE *out = stdout;
        if (output_path) {
            out = fopen(output_path, "w");
            if (!out) {
                fprintf(stderr, "forge: cannot write '%s'\n", output_path);
                return 1;
            }
        }
        codegen_emit(prog, out, "forge_runtime.h");
        int write_failed = ferror(out);
        return (output_path ? fclose(out) : fflush(out)) != 0 || write_failed;
    }

    if (!output_path) {
        fprintf(stderr, "forge: native output requires -o <binary>\n");
        return 1;
    }
    if (!cfg->lib_dir) {
        fprintf(stderr, "forge: cannot find runtime libraries; set FORGE_ROOT or pass --lib-dir\n");
        return 1;
    }

    char obj_path[PATH_MAX];
    if (fr_make_temp_path(obj_path, sizeof(obj_path), "forge", ".o") != 0) return 1;

    const char *cc = driver_cc(cfg);
    int rc = compile_c_source(prog, obj_path, cfg, cc, emit_program);
    if (rc) {
        remove(obj_path);
        return rc;
    }
    rc = link_object(prog, obj_path, output_path, cfg, cc);
    if (!cfg->keep_intermediate) remove(obj_path);
    return rc;
}

static void emit_library_c(Program *prog, FILE *out, const char *runtime_include) {
    codegen_emit_library(prog, out, NULL, runtime_include);
}

int forge_driver_compile_library(Program *prog, const char *output_a, const char *output_h,
                                 const ForgeDriverConfig *cfg) {
    if (cfg->emit_c_only || (output_a && output_is_c(output_a))) {
        FILE *out_c = fopen(output_a, "w");
        FILE *out_h = fopen(output_h, "w");
        if (!out_c || !out_h) {
            if (out_c) fclose(out_c);
            if (out_h) fclose(out_h);
            fprintf(stderr, "forge: cannot write library output\n");
            return 1;
        }
        codegen_emit_library(prog, out_c, out_h, "forge_runtime.h");
        int c_error = ferror(out_c), h_error = ferror(out_h);
        c_error |= fclose(out_c) != 0;
        h_error |= fclose(out_h) != 0;
        return c_error || h_error;
    }

    if (!output_a || !output_h) {
        fprintf(stderr, "forge: library mode requires -o <archive.a> and --header <file.h>\n");
        return 1;
    }

    FILE *out_h = fopen(output_h, "w");
    if (!out_h) return 1;
    codegen_emit_library(prog, NULL, out_h, "forge_runtime.h");
    int write_failed = ferror(out_h);
    if (fclose(out_h) != 0 || write_failed) return 1;

    char obj_path[PATH_MAX];
    if (fr_make_temp_path(obj_path, sizeof(obj_path), "forge-lib", ".o") != 0) return 1;

    int rc = compile_c_source(prog, obj_path, cfg, driver_cc(cfg), emit_library_c);
    if (rc) {
        remove(obj_path);
        return rc;
    }

    Argv args;
    argv_init(&args);
    argv_push(&args, "ar");
    argv_push(&args, "rcs");
    argv_push(&args, (char *)output_a);
    argv_push(&args, obj_path);
    rc = exec_argv(&args);
    argv_free(&args);
    if (!cfg->keep_intermediate) remove(obj_path);
    return rc;
}
