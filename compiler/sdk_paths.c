#define _GNU_SOURCE
#include "compiler_output.h"
#include "staged_file.h"
#include "forge/arena.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifndef FORGE_INSTALL_LIBDIR
#define FORGE_INSTALL_LIBDIR "lib"
#endif

static bool separator(char c) {
#ifdef _WIN32
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

static bool absolute_path(const char *path) {
#ifdef _WIN32
    if (path[0] && path[1] == ':' && separator(path[2])) return true;
#endif
    return separator(path[0]);
}

static bool has_archive(const char *dir, const char *suffix) {
    char path[PATH_MAX];
    struct stat st;
    return forge_stage_path(path, dir, suffix) && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool forge_find_sdk_libdir(const char *root, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = '\0';
    if (!root || !*root) return false;
    const char *candidates[] = {"build/lib", FORGE_INSTALL_LIBDIR, "lib", "lib64"};
    const char *slash = separator(root[strlen(root) - 1]) ? "" : "/";
    for (size_t i = 0; i < sizeof(candidates) / sizeof(*candidates); i++) {
        const char *part = candidates[i];
        if (!*part) continue;
        char dir[PATH_MAX];
        int n = absolute_path(part) ? snprintf(dir, sizeof(dir), "%s", part) :
                                      snprintf(dir, sizeof(dir), "%s%s%s", root, slash, part);
        if (n < 0 || (size_t)n >= sizeof(dir) || (size_t)n >= cap) continue;
        struct stat st;
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        bool complete = has_archive(dir, "/libforge_std.a") && has_archive(dir, "/libforge_runtime.a");
        /* Stage0 can also pass a directory to a separately configured toolchain. */
        if (complete || !*out) memcpy(out, dir, (size_t)n + 1);
        if (complete) return true;
    }
    return *out != '\0';
}

char *forge_compiler_sdk_libdir(const char *root) {
    char path[PATH_MAX];
    return forge_find_sdk_libdir(root, path, sizeof(path)) ? fr_arena_strdup(fr_arena_tls(), path) : NULL;
}
