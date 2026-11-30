#define _GNU_SOURCE
#include "staged_file.h"
#include "compiler_output.h"
#include "native_output.h"
#include "source.h"
#include "forge/platform.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

void forge_stage_discard(ForgeStagedFile *f) {
    if (!f->created_dir) return;
    if (f->path[0]) remove(f->path);
#ifdef _WIN32
    _rmdir(f->dir);
#else
    rmdir(f->dir);
#endif
}

int forge_stage_replace(const char *from, const char *to) {
#ifdef _WIN32
    if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING)) return 0;
    fprintf(stderr, "forge: cannot replace '%s' (Windows error %lu)\n", to, GetLastError());
#else
    if (rename(from, to) == 0) return 0;
    fprintf(stderr, "forge: cannot replace '%s': %s\n", to, strerror(errno));
#endif
    return 1;
}

bool forge_stage_path(char *out, const char *prefix, const char *tail) {
    int n = snprintf(out, PATH_MAX, "%s%s", prefix, tail);
    return n >= 0 && n < PATH_MAX;
}

static bool resolve_target(char *out, const char *target, bool exists) {
#ifdef _WIN32
    if (!_fullpath(out, target, PATH_MAX)) return false;
    DWORD attr = GetFileAttributesA(out);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        HANDLE h = CreateFileA(out, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE) return false;
        char resolved[PATH_MAX + 8];
        DWORD n = GetFinalPathNameByHandleA(h, resolved, sizeof(resolved), FILE_NAME_NORMALIZED);
        CloseHandle(h);
        if (!n || n >= sizeof(resolved) || strncmp(resolved, "\\\\?\\", 4) != 0) return false;
        if (strncmp(resolved + 4, "UNC\\", 4) == 0) {
            if (!forge_stage_path(out, "//", resolved + 8)) return false;
        } else if (!forge_stage_path(out, "", resolved + 4)) return false;
    }
    fr_path_normalize(out);
    return !exists || _access(target, 2) == 0;
#else
    if (exists) return access(target, W_OK) == 0 && realpath(target, out) != NULL;
    if (!forge_stage_path(out, "", target)) return false;
    /* Preserve a dangling output symlink as well as one with a live target. */
    for (unsigned i = 0; i < 40; ++i) {
        char link[PATH_MAX];
        ssize_t n = readlink(out, link, sizeof(link));
        if (n < 0) return errno == ENOENT;
        if ((size_t)n >= sizeof(link)) return false;
        link[n] = '\0';
        char *slash = strrchr(out, '/');
        size_t prefix = link[0] != '/' && slash ? (size_t)(slash + 1 - out) : 0;
        if (prefix + (size_t)n >= PATH_MAX) return false;
        memcpy(out + prefix, link, (size_t)n + 1);
    }
    return false;
#endif
}

bool forge_stage_prepare(ForgeStagedFile *f, const char *target, const char *stage_name) {
    struct stat st;
    f->existing = stat(target, &st) == 0;
    if (f->existing && S_ISDIR(st.st_mode)) return false;
    if (!f->existing && errno != ENOENT) return false;
    if (f->existing && !S_ISREG(st.st_mode)) {
        /* A named stream or device must remain the same endpoint. */
        f->direct = true;
        return forge_stage_path(f->path, "", target);
    }

    if (!resolve_target(f->target, target, f->existing)) return false;
#ifndef _WIN32
    if (f->existing) f->permissions = st.st_mode & 0777;
#endif
    const char *name = strrchr(f->target, '/');
    size_t parent_len = name ? (size_t)(name - f->target + 1) : 0;
    char parent[PATH_MAX];
    memcpy(parent, f->target, parent_len);
    parent[parent_len] = '\0';
#ifdef _WIN32
    for (unsigned i = 0; i < 128; i++) {
        char leaf[64];
        snprintf(leaf, sizeof(leaf), ".forge-%lu-%u", GetCurrentProcessId(), i);
        if (!forge_stage_path(f->dir, parent, leaf)) return false;
        if (_mkdir(f->dir) == 0) { f->created_dir = true; break; }
        if (errno != EEXIST) return false;
    }
    if (!f->created_dir) return false;
#else
    if (!forge_stage_path(f->dir, parent, ".forge-XXXXXX") || !mkdtemp(f->dir)) return false;
    f->created_dir = true;
#endif
    return forge_stage_path(f->path, f->dir, stage_name);
}

int forge_stage_publish(ForgeStagedFile *f, bool executable) {
    if (f->direct) return 0;
#ifndef _WIN32
    if (f->existing) {
        mode_t mode = f->permissions;
        if (executable) mode |= (mode & 0444) >> 2;
        if (chmod(f->path, mode) != 0) return 1;
    }
#else
    (void)executable;
#endif
    return forge_stage_replace(f->path, f->target);
}

/* Compiler products are complete, nonempty regular files. Validate the open
 * descriptor before opening a destination stream or device. */
static FILE *open_product(const char *path, uintmax_t *size) {
#ifdef _WIN32
    struct _stat64 info;
    if (_stat64(path, &info) || (info.st_mode & _S_IFMT) != _S_IFREG) return NULL;
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    bool regular = _fstat64(_fileno(file), &info) == 0 && (info.st_mode & _S_IFMT) == _S_IFREG;
#else
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return NULL;
    FILE *file = fdopen(fd, "rb");
    if (!file) { close(fd); return NULL; }
    struct stat info;
    bool regular = fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
#endif
    if (!regular || info.st_size <= 0) { fclose(file); return NULL; }
    *size = (uintmax_t)info.st_size;
    return file;
}

static FILE *open_product_destination(const ForgeStagedFile *stage, bool executable) {
#ifdef _WIN32
    (void)executable;
    return fopen(stage->path, "wb");
#else
    int fd;
    if (stage->direct) {
        fd = open(stage->path, O_WRONLY | O_NOCTTY);
        if (fd < 0) return NULL;
        struct stat info;
        if (fstat(fd, &info) || S_ISREG(info.st_mode)) { close(fd); return NULL; }
    } else {
        fd = open(stage->path, O_WRONLY | O_CREAT | O_EXCL, executable ? 0777 : 0666);
        if (fd < 0) return NULL;
    }
    FILE *out = fdopen(fd, "wb");
    if (!out) close(fd);
    return out;
#endif
}

static bool copy_product(FILE *in, FILE *out, uintmax_t remaining) {
    unsigned char buffer[32768];
    while (remaining) {
        size_t want = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        size_t count = fread(buffer, 1, want, in);
        if (!count || fwrite(buffer, 1, count, out) != count) return false;
        remaining -= count;
    }
    return fgetc(in) == EOF && !ferror(in);
}

int forge_publish_compiler_file(const char *input, const char *produced,
                                const char *target, int64_t executable) {
    if (!input || !*input || !produced || !*produced || !target || !*target) return 0;
    const char *effective = target;
    char name[PATH_MAX];
    if (executable && forge_native_output_needs_exe(target)) {
        if (!forge_stage_path(name, target, ".exe")) return 0;
        effective = name;
    }
    if (forge_same_file(input, target) || (effective != target && forge_same_file(input, effective))) {
        fprintf(stderr, "forge-fg: output must differ from the input source\n");
        return 0;
    }
    if (forge_same_file(produced, effective)) {
        fprintf(stderr, "forge-fg: temporary output must differ from the destination\n");
        return 0;
    }
    uintmax_t size;
    FILE *in = open_product(produced, &size);
    if (!in) {
        fprintf(stderr, "forge-fg: missing, unreadable or empty compiler output '%s'\n", produced);
        return 0;
    }
    ForgeStagedFile stage = {0};
    bool ok = forge_stage_prepare(&stage, effective, executable ? "/program.exe" : "/generated.c");
    if (ok && !stage.direct && forge_same_file(input, stage.target)) {
        fprintf(stderr, "forge-fg: output must differ from the input source\n");
        ok = false;
    }
    FILE *out = ok ? open_product_destination(&stage, executable != 0) : NULL;
    ok = out && copy_product(in, out, size);
    if (out && fclose(out)) ok = false;
    if (fclose(in)) ok = false;
    if (ok) ok = forge_stage_publish(&stage, executable != 0) == 0;
    forge_stage_discard(&stage);
    return ok;
}
