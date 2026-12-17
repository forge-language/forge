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
#else
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY);
    if (fd < 0) return NULL;
    struct stat info;
    FILE *file = fdopen(fd, "rb");
    if (!file) { close(fd); return NULL; }
#endif
    /* Read the complete source directly into its final buffer. */
    setvbuf(file, NULL, _IONBF, 0);
#ifdef _WIN32
    bool regular = _fstat64(_fileno(file), &info) == 0 && (info.st_mode & _S_IFMT) == _S_IFREG;
#else
    bool regular = fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
#endif
    if (!regular || info.st_size < 0 || (uintmax_t)info.st_size >= SIZE_MAX) {
        fclose(file);
        return NULL;
    }
    size_t size = (size_t)info.st_size;
    char *text = malloc(size + 1);
    if (!text) forge_die("out of memory");
    bool complete = fread(text, 1, size + 1, file) == size && !ferror(file);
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
    HANDLE right = CreateFileA(output, FILE_READ_ATTRIBUTES, shared, NULL,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (right == INVALID_HANDLE_VALUE) return false;
    HANDLE left = CreateFileA(input, FILE_READ_ATTRIBUTES, shared, NULL,
                              OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    BY_HANDLE_FILE_INFORMATION a, b;
    bool same = left != INVALID_HANDLE_VALUE &&
        GetFileInformationByHandle(left, &a) && GetFileInformationByHandle(right, &b) &&
        a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow;
    if (left != INVALID_HANDLE_VALUE) CloseHandle(left);
    CloseHandle(right);
    return same;
#else
    struct stat a, b;
    return stat(output, &b) == 0 && stat(input, &a) == 0 &&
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

static SourcePosition advance_position(const SourceFile *file, size_t start,
                                       size_t offset, SourcePosition p) {
    const size_t byte_ones = SIZE_MAX / 0xff;
    const size_t byte_high_bits = byte_ones * 0x80;
    /* An offset between CR and LF is still at the end of the preceding line. */
    if (offset > start && offset < file->length &&
        file->text[offset - 1] == '\r' && file->text[offset] == '\n') --offset;
    size_t line_start = start;
    if (offset > start && memchr(file->text + start, '\n', offset - start)) {
        line_start = offset;
        while (line_start - start >= sizeof(size_t)) {
            size_t word;
            memcpy(&word, file->text + line_start - sizeof(word), sizeof(word));
            word ^= byte_ones * '\n';
            if ((word - byte_ones) & ~word & byte_high_bits) break;
            line_start -= sizeof(word);
        }
        while (line_start > start && file->text[line_start - 1] != '\n') --line_start;
        for (size_t i = start; i < line_start; ++i) p.line += file->text[i] == '\n';
        p.character = 0;
    }
    for (size_t i = line_start; i < offset;) {
        size_t ascii = i;
        while (offset - i >= sizeof(size_t)) {
            size_t word;
            memcpy(&word, file->text + i, sizeof(word));
            if (word & byte_high_bits) break;
            i += sizeof(word);
        }
        while (i < offset && (unsigned char)file->text[i] < 0x80) ++i;
        p.character += i - ascii;
        if (i == offset) break;
        size_t n = forge_utf8_width(file->text + i, offset - i);
        p.character += n == 4 ? 2 : 1;
        i += n;
    }
    return p;
}
SourcePosition forge_source_position(const SourceFile *file, size_t offset) {
    SourcePosition p = {0};
    if (!file) return p;
    if (offset > file->length) offset = file->length;
    return advance_position(file, 0, offset, p);
}

static void json_string(FILE *out, const char *text) {
    static const char hex[] = "0123456789abcdef";
    char buffer[256];
    size_t used = 0, len = strlen(text);
    buffer[used++] = '"';
    for (size_t i = 0; i < len;) {
        /* Leave room for a six-byte escape and the closing quote. */
        if (sizeof(buffer) - used < 7) {
            fwrite(buffer, 1, used, out);
            used = 0;
        }
        unsigned char c = (unsigned char)text[i];
        size_t n = 1;
        if (c == '"' || c == '\\') {
            buffer[used++] = '\\';
            buffer[used++] = (char)c;
        } else if (c < 32) {
            memcpy(buffer + used, "\\u00", 4);
            used += 4;
            buffer[used++] = hex[c >> 4];
            buffer[used++] = hex[c & 15];
        } else if (c < 0x80) {
            buffer[used++] = (char)c;
        } else {
            n = forge_utf8_width(text + i, len - i);
            if (n == 1) {
                memcpy(buffer + used, "\\ufffd", 6);
                used += 6;
            } else {
                memcpy(buffer + used, text + i, n);
                used += n;
            }
        }
        i += n;
    }
    buffer[used++] = '"';
    fwrite(buffer, 1, used, out);
}
static _Thread_local ForgeDiagnostics *active;
void forge_set_diagnostics(ForgeDiagnostics *collector) { active = collector; }
size_t forge_diagnostic_count(void) { return active ? active->count : 0; }
size_t forge_diagnostic_reports(void) { return active ? active->reports : 0; }

static void emit(SourceSpan span, const char *phase,
                             const char *message, const char *legacy) {
    bool valid = span.file && span.start <= span.end && span.end <= span.file->length;
    SourcePosition start = {0}, end = {0};
    if (valid) {
        start = forge_source_position(span.file, span.start);
        if (span.start == span.end)
            end = start;
        /* A partial UTF-8 scalar at start may decode as a whole scalar at end. */
        else if (((unsigned char)span.file->text[span.start] & 0xc0) == 0x80)
            end = forge_source_position(span.file, span.end);
        else
            end = advance_position(span.file, span.start, span.end, start);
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

void forge_source_diagnostic(SourceSpan span, const char *phase,
                             const char *message, const char *legacy) {
    if (!active) {
        emit(span, phase, message, legacy);
        return;
    }
    ++active->reports;
    if (active->count == FORGE_MAX_DIAGNOSTICS) return;
    /* Constant expansions can revisit the same source occurrence. */
    for (size_t i = 0; span.file && i < active->count; ++i) {
        const struct ForgeDiagnostic *prev = &active->entries[i];
        if (span.file == prev->span.file && span.start == prev->span.start &&
            span.end == prev->span.end && !strcmp(phase, prev->phase) &&
            !strcmp(message, prev->message)) return;
    }
    struct ForgeDiagnostic *d = &active->entries[active->count++];
    d->span = span;
    d->phase = forge_strdup(forge_str(phase));
    d->message = forge_strdup(forge_str(message));
    d->legacy = forge_strdup(forge_str(legacy));
    if (!d->phase || !d->message || !d->legacy) forge_die("out of memory");
}

void forge_diagnostics_emit(ForgeDiagnostics *collector) {
    for (size_t i = 0; i < collector->count; ++i) {
        struct ForgeDiagnostic *d = &collector->entries[i];
        emit(d->span, d->phase, d->message, d->legacy);
        free(d->phase);
        free(d->message);
        free(d->legacy);
    }
    collector->count = collector->reports = 0;
}
