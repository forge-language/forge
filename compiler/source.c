#define _POSIX_C_SOURCE 200809L
#include "common.h"
#include <sys/stat.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

/* Check the opened file. O_NONBLOCK also lets us reject a FIFO without waiting
 * for a producer. A size change during the read must not compile a prefix. */
char *forge_read_source(const char *path, size_t *length) {
#ifdef _WIN32
    struct _stat64 info;
    if (_stat64(path, &info) != 0 || (info.st_mode & _S_IFMT) != _S_IFREG) return NULL;
    FILE *file = fopen(path, "rb");
    if (!file) return NULL;
    bool regular = _fstat64(_fileno(file), &info) == 0 && (info.st_mode & _S_IFMT) == _S_IFREG;
#else
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return NULL;
    struct stat info;
    FILE *file = fdopen(fd, "rb");
    if (!file) { close(fd); return NULL; }
    bool regular = fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
#endif
    if (!regular || info.st_size < 0 || (uintmax_t)info.st_size >= SIZE_MAX) {
        fclose(file);
        return NULL;
    }
    size_t size = (size_t)info.st_size;
    char *text = malloc(size + 1);
    if (!text) forge_die("out of memory");
    bool complete = fread(text, 1, size, file) == size && fgetc(file) == EOF && !ferror(file);
    if (fclose(file) != 0 || !complete) {
        free(text);
        return NULL;
    }
    text[size] = '\0';
    *length = size;
    return text;
}

bool forge_same_file(const char *input, const char *output) {
    if (!output) return false;
    if (strcmp(input, output) == 0) return true;
#ifdef _WIN32
    DWORD shared = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    HANDLE left = CreateFileA(input, FILE_READ_ATTRIBUTES, shared, NULL,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    HANDLE right = CreateFileA(output, FILE_READ_ATTRIBUTES, shared, NULL,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    BY_HANDLE_FILE_INFORMATION a, b;
    bool same = left != INVALID_HANDLE_VALUE && right != INVALID_HANDLE_VALUE &&
        GetFileInformationByHandle(left, &a) && GetFileInformationByHandle(right, &b) &&
        a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
    if (left != INVALID_HANDLE_VALUE) CloseHandle(left);
    if (right != INVALID_HANDLE_VALUE) CloseHandle(right);
    return same;
#else
    struct stat a, b;
    return stat(input, &a) == 0 && stat(output, &b) == 0 &&
        a.st_dev == b.st_dev && a.st_ino == b.st_ino;
#endif
}

static bool diagnostics_json;
void forge_set_diagnostics_json(bool enabled) { diagnostics_json = enabled; }

size_t forge_utf8_width(const char *text, size_t available) {
    if (!available) return 0;
    const unsigned char *s = (const unsigned char *)text;
    size_t n = s[0] >= 0xc2 && s[0] <= 0xdf ? 2 :
               s[0] >= 0xe0 && s[0] <= 0xef ? 3 :
               s[0] >= 0xf0 && s[0] <= 0xf4 ? 4 : 1;
    if (n == 1 || n > available) return 1;
    for (size_t i = 1; i < n; i++)
        if ((s[i] & 0xc0) != 0x80) return 1;
    if ((s[0] == 0xe0 && s[1] < 0xa0) || (s[0] == 0xed && s[1] >= 0xa0) ||
        (s[0] == 0xf0 && s[1] < 0x90) || (s[0] == 0xf4 && s[1] >= 0x90)) return 1;
    return n;
}

SourcePosition forge_source_position(const SourceFile *file, size_t offset) {
    SourcePosition p = {0};
    if (!file) return p;
    if (offset > file->length) offset = file->length;
    for (size_t i = 0; i < offset;) {
        unsigned char c = (unsigned char)file->text[i];
        if (c == '\n') { p.line++; p.character = 0; i++; continue; }
        if (c == '\r' && i + 1 < file->length && file->text[i + 1] == '\n') {
            i++; continue;
        }
        size_t n = forge_utf8_width(file->text + i, offset - i);
        p.character += n == 4 ? 2 : 1;
        i += n;
    }
    return p;
}
static void json_string(FILE *out, const char *text) {
    fputc('"', out);
    size_t len = strlen(text);
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)text[i];
        size_t n = forge_utf8_width(text + i, len - i);
        if (c == '"' || c == '\\') { fputc('\\', out); fputc(c, out); }
        else if (c < 32) fprintf(out, "\\u%04x", (unsigned)c);
        else if (n == 1 && c >= 0x80) fputs("\\ufffd", out);
        else fwrite(text + i, 1, n, out);
        i += n;
    }
    fputc('"', out);
}
void forge_source_diagnostic(SourceSpan span, const char *phase,
                             const char *message, const char *legacy) {
    bool valid = span.file && span.start <= span.end && span.end <= span.file->length;
    SourcePosition start = {0}, end = {0};
    if (valid) {
        start = forge_source_position(span.file, span.start);
        end = forge_source_position(span.file, span.end);
    }
    if (diagnostics_json) {
        fputs("{\"source\":\"forge\",\"severity\":\"error\",\"phase\":", stderr);
        json_string(stderr, phase);
        fputs(",\"message\":", stderr); json_string(stderr, message);
        fputs(",\"file\":", stderr);
        if (valid) json_string(stderr, span.file->path); else fputs("null", stderr);
        fputs(",\"range\":", stderr);
        if (valid) fprintf(stderr, "{\"start\":{\"line\":%zu,\"character\":%zu},\"end\":{\"line\":%zu,\"character\":%zu}}", start.line, start.character, end.line, end.character);
        else fputs("null", stderr);
        fputs("}\n", stderr);
    } else {
        fprintf(stderr, "%s\n", legacy);
        if (valid) fprintf(stderr, "forge: location: %s:%zu:%zu-%zu:%zu\n", span.file->path,
                           start.line+1, start.character+1, end.line+1, end.character+1);
    }
}
