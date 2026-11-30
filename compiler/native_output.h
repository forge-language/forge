#ifndef FORGE_NATIVE_OUTPUT_H
#define FORGE_NATIVE_OUTPUT_H

#include <stdbool.h>
#include <string.h>

static inline const char *forge_output_basename(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
#ifdef _WIN32
    const char *backslash = strrchr(name, '\\');
    if (backslash) name = backslash + 1;
#endif
    return name;
}

/* Use the linker's effective filename for alias checks and final publication. */
static inline bool forge_native_output_needs_exe(const char *path) {
#ifdef _WIN32
    const char *name = forge_output_basename(path);
    if (name == path && name[0] && name[1] == ':') name += 2;
    return *name && !strchr(name, '.');
#else
    (void)path;
    return false;
#endif
}

#endif
