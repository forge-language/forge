#ifndef FORGE_STAGED_FILE_H
#define FORGE_STAGED_FILE_H

#include <stdbool.h>
#include <limits.h>
#include <sys/types.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#ifndef PATH_MAX
#define PATH_MAX MAX_PATH
#endif
#endif

typedef struct {
    char target[PATH_MAX];
    char dir[PATH_MAX];
    char path[PATH_MAX];
    bool created_dir;
    bool existing;
    bool direct;
#ifndef _WIN32
    mode_t permissions;
#endif
} ForgeStagedFile;

bool forge_stage_prepare(ForgeStagedFile *file, const char *target, const char *stage_name);
int forge_stage_publish(ForgeStagedFile *file, bool executable);
void forge_stage_discard(ForgeStagedFile *file);
bool forge_stage_path(char *out, const char *prefix, const char *tail);
int forge_stage_replace(const char *from, const char *to);

#endif
