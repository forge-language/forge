#define _GNU_SOURCE
#include "driver.h"
#include "codegen.h"
#include "staged_file.h"
#include <errno.h>
#include <sys/stat.h>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

/* The stage0 CLI owns these paths. Backend diagnostics may call exit() before
 * returning to main, so process-exit cleanup also owns the staging directories. */
static ForgeStagedFile primary, header_file;

static void cleanup_outputs(void) {
#ifdef _WIN32
    /* The CRT normally closes these after atexit handlers. A backend may
     * have exited with its staged stream still open, which blocks deletion. */
    _fcloseall();
#endif
    forge_stage_discard(&primary);
    forge_stage_discard(&header_file);
}

static int emit_javascript(Program *prog, const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out) return 1;
    codegen_emit_js(prog, out);
    int error = ferror(out);
    return fclose(out) != 0 || error;
}

static int publish_pair(const char *output, const char *header) {
    /* A failed archive replacement must leave its matching old header usable. */
    char header_backup[PATH_MAX] = "";
    bool moved_header = false;
    struct stat old_header;
    if (!header_file.direct && stat(header_file.target, &old_header) == 0) {
        if (!S_ISREG(old_header.st_mode)) return 1;
        header_file.existing = true;
#ifndef _WIN32
        header_file.permissions = old_header.st_mode & 0777;
#endif
        if (!forge_stage_path(header_backup, header_file.dir, "/old-header")) return 1;
#ifdef _WIN32
        if (!CopyFileA(header_file.target, header_backup, TRUE)) return 1;
#else
        if (link(header_file.target, header_backup) != 0) {
            if (forge_stage_replace(header_file.target, header_backup) != 0) return 1;
            moved_header = true;
        }
#endif
    }
    int rc = forge_stage_publish(&header_file, false);
    bool header_installed = rc == 0;
    /* Two initially absent spellings can resolve to the same name on the
     * destination filesystem. Recheck now that the header has an identity. */
    if (!rc && forge_same_file(output, header)) {
        fprintf(stderr, "forge: library C/archive output and header must use different files\n");
        rc = 1;
    }
    if (!rc) rc = forge_stage_publish(&primary, false);
    if (rc && header_backup[0] && (header_installed || moved_header)) {
        if (forge_stage_replace(header_backup, header_file.target) != 0)
            fprintf(stderr, "forge: previous header kept in '%s'\n", header_backup);
    } else if (rc && header_installed && !header_backup[0] && !header_file.direct) {
        remove(header_file.target);
    } else if (header_backup[0]) {
        remove(header_backup);
    }
    return rc;
}

#ifdef _WIN32
/* A metadata handle can block MoveFileEx even with FILE_SHARE_DELETE. Use the
 * same short lock for probing and replacing library outputs, including paths
 * that resolve through different links. Compilation runs outside the lock. */
static HANDLE lock_library_outputs(void) {
    HANDLE lock = CreateMutexA(NULL, FALSE, "Local\\ForgeCompilerLibraryOutputs");
    if (!lock) return NULL;
    DWORD wait = WaitForSingleObject(lock, INFINITE);
    if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) return lock;
    CloseHandle(lock);
    return NULL;
}

static void unlock_library_outputs(HANDLE lock) {
    ReleaseMutex(lock);
    CloseHandle(lock);
}
#endif

static int publish_library(const char *output, const char *header) {
#ifdef _WIN32
    HANDLE lock = lock_library_outputs();
    if (!lock) return 1;
    int rc = publish_pair(output, header);
    unlock_library_outputs(lock);
#else
    if (header_file.direct) return publish_pair(output, header);
    char parent[PATH_MAX];
    if (!forge_stage_path(parent, header_file.dir, "/..")) return 1;
    int fd = open(parent, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 1;
    int locked;
    do { locked = flock(fd, LOCK_EX); } while (locked < 0 && errno == EINTR);
    int rc = locked < 0 ? 1 : publish_pair(output, header);
    close(fd);
#endif
    return rc;
}

static bool prepare_outputs(Program *prog, const char *output, const char *header, const char *name) {
    for (size_t i = 0; i < prog->source_count; ++i) {
        const char *path = prog->source_files[i]->path;
        if (forge_same_file(path, output) || forge_same_file(path, header)) {
            fprintf(stderr, "forge: fatal: output would overwrite input; use a different filename\n");
            return false;
        }
    }
    if (header && forge_same_file(output, header)) {
        fprintf(stderr, "forge: fatal: library C/archive output and header must use different files\n");
        return false;
    }
    if (!forge_stage_prepare(&primary, output, name) ||
        (header && !forge_stage_prepare(&header_file, header, "/generated.h"))) {
        fprintf(stderr, "forge: cannot prepare output '%s'%s%s\n", output,
                header ? " and header " : "", header ? header : "");
        return false;
    }
    return true;
}

int forge_write_outputs(Program *prog, const char *output, const char *header,
                        bool emit_js, const ForgeDriverConfig *cfg) {
    if (!output) return forge_driver_compile_program(prog, NULL, cfg);
    if (atexit(cleanup_outputs) != 0) forge_die("cannot register output cleanup");
    size_t n = strlen(output);
    bool emit_c = cfg->emit_c_only || (n > 2 && strcmp(output + n - 2, ".c") == 0);
    const char *name = emit_js ? "/program.js" : emit_c ? "/generated.c" :
                       header ? "/library.a" : "/program.exe";
#ifdef _WIN32
    HANDLE lock = header ? lock_library_outputs() : NULL;
    if (header && !lock) return 1;
#endif
    bool ready = prepare_outputs(prog, output, header, name);
#ifdef _WIN32
    if (lock) unlock_library_outputs(lock);
#endif
    if (!ready) return 1;
    int rc;
    if (emit_js) rc = emit_javascript(prog, primary.path);
    else if (header) rc = forge_driver_compile_library(prog, primary.path, header_file.path, cfg);
    else rc = forge_driver_compile_program(prog, primary.path, cfg);
    if (rc) return rc;
    if (!header) return forge_stage_publish(&primary, !emit_c && !emit_js);

    return publish_library(output, header);
}
