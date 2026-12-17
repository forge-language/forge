/* Lexer, parser and semantic checker on arbitrary source. User errors must
 * become collected diagnostics; only internal invariants may exit. */
#include "lexer.h"
#include "parser.h"
#include "semantic.h"
#include <stdint.h>

static void discard(ForgeDiagnostics *diagnostics) {
    for (size_t i = 0; i < diagnostics->count; ++i) {
        free(diagnostics->entries[i].phase);
        free(diagnostics->entries[i].message);
        free(diagnostics->entries[i].legacy);
    }
    diagnostics->count = diagnostics->reports = 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *src = malloc(size + 1);
    if (!src) return 0;
    memcpy(src, data, size);
    src[size] = '\0';
    ForgeDiagnostics diagnostics = {0};
    forge_set_diagnostics(&diagnostics);
    Lexer lx;
    lexer_init(&lx, src, size);
    Program prog = parse_program_named(&lx, "fuzz.fg");
    /* Matches main.c: semantic checking only runs on a clean parse. */
    if (!diagnostics.count) forge_check_program(&prog);
    discard(&diagnostics);
    forge_set_diagnostics(NULL);
    program_free(&prog);
    free(src);
    return 0;
}
