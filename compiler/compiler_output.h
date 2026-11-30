#ifndef FORGE_COMPILER_OUTPUT_H
#define FORGE_COMPILER_OUTPUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Publish completed compiler output. The caller retains the produced file. */
int forge_publish_compiler_file(const char *input, const char *produced,
                                const char *target, int64_t executable);

bool forge_find_sdk_libdir(const char *root, char *out, size_t cap);

/* Arena-owned SDK library directory for the self-hosted compiler. */
char *forge_compiler_sdk_libdir(const char *root);

#endif
