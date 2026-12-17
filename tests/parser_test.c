#include "parser.h"
#include <stdarg.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static char source[100000];
static size_t used;
static void append(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int n = vsnprintf(source + used, sizeof(source) - used, format, args);
    va_end(args);
    CHECK(n >= 0 && (size_t)n < sizeof(source) - used);
    used += (size_t)n;
}
static void check_name(ForgeStr name, const char *prefix, size_t index) {
    char expected[64];
    snprintf(expected, sizeof(expected), "%s%zu", prefix, index);
    CHECK(forge_str_eq(name, forge_str(expected)));
}

static void check_buffered_token_matches(void) {
    const char input[] = "id\n+=42";
    Lexer lx;
    lexer_init(&lx, input, sizeof(input) - 1);
    CHECK(lexer_peek_kind(&lx) == TOK_IDENT);
    CHECK(lexer_match(&lx, TOK_IDENT));
    CHECK(!lexer_match(&lx, TOK_EQ));
    CHECK(lx.last.kind == TOK_IDENT && lx.last.end == 2);
    CHECK(lexer_peek_kind(&lx) == TOK_PLUSEQ && lexer_peek(&lx).start == 3);
    CHECK(lexer_match(&lx, TOK_PLUSEQ) && lx.last.line == 2);
    CHECK(lexer_next(&lx).int_val == 42);
    CHECK(lexer_peek_kind(&lx) == TOK_EOF && lexer_match(&lx, TOK_EOF));
}

static void check_numeric_tokens(void) {
    Lexer lx;
    const char integer[] = {'1', '2', '3', '4'};
    lexer_init(&lx, integer, 3);
    Token number = lexer_next(&lx);
    CHECK(number.kind == TOK_INT && number.int_val == 123);
    CHECK(number.lexeme.data == integer && number.start == 0 && number.end == 3);
    CHECK(lexer_next(&lx).kind == TOK_EOF);

    const char fraction[] = {'1', '.', '2', '5', 'e', '2'};
    lexer_init(&lx, fraction, 4);
    number = lexer_next(&lx);
    CHECK(number.kind == TOK_FLOAT && number.float_val == 1.25);
    CHECK(number.lexeme.len == 4 && lexer_next(&lx).kind == TOK_EOF);

    char padded[96];
    memset(padded, '0', sizeof(padded));
    memcpy(padded + 75, "9223372036854775807", 19);
    lexer_init(&lx, padded, 94);
    number = lexer_next(&lx);
    CHECK(number.kind == TOK_INT && number.int_val == INT64_MAX);
    memcpy(padded + 75, "18446744073709551616.", 21);
    lexer_init(&lx, padded, sizeof(padded));
    number = lexer_next(&lx);
    CHECK(number.kind == TOK_FLOAT && number.float_val == 0x1p64);
}

static void check_string_and_comment_positions(void) {
    const char text[] = "//ignored\r\n \"plain\" \"a\\\nb\\\"\\0\" x//tail\n";
    Lexer lx;
    lexer_init(&lx, text, sizeof(text) - 2);
    Token t = lexer_next(&lx);
    CHECK(t.kind == TOK_STRING && t.line == 2 && t.col == 2);
    CHECK(t.lexeme.len == 5 && memcmp(t.lexeme.data, "plain", 5) == 0);
    free(t.lexeme.data);
    t = lexer_next(&lx);
    CHECK(t.kind == TOK_STRING && t.line == 2 && t.col == 10);
    CHECK(t.lexeme.len == 5 && memcmp(t.lexeme.data, "a\nb\"\0", 5) == 0);
    free(t.lexeme.data);
    t = lexer_next(&lx);
    CHECK(t.kind == TOK_IDENT && t.line == 3 && t.col == 8);
    t = lexer_next(&lx);
    CHECK(t.kind == TOK_EOF && t.line == 3 && t.col == 15 && t.end == sizeof(text) - 2);

    const char quoted[] = {'"', '\\', '\\', '"', ' ', '"', '\\', '"', '\n', 'a', '\n', '"', 'x'};
    lexer_init(&lx, quoted, sizeof(quoted));
    t = lexer_next(&lx);
    CHECK(t.kind == TOK_STRING && t.lexeme.len == 1 && t.lexeme.data[0] == '\\');
    free(t.lexeme.data);
    t = lexer_next(&lx);
    CHECK(t.kind == TOK_STRING && t.lexeme.len == 4 && memcmp(t.lexeme.data, "\"\na\n", 4) == 0);
    free(t.lexeme.data);
    t = lexer_next(&lx);
    CHECK(t.kind == TOK_IDENT && t.line == 3 && t.col == 2 && t.end == sizeof(quoted));
}

static void check_focus_offsets(void) {
    SourceFile file = {0};
    Expr e = {0};
    Stmt stmt = {0};
    CHECK(!expr_diagnostic_span(&e).file && !stmt_diagnostic_span(&stmt).file);
    e.span = stmt.span = (SourceSpan){&file, 5, 12};
    CHECK(expr_diagnostic_span(&e).start == 5 && stmt_diagnostic_span(&stmt).end == 12);
    expr_set_focus(&e, (SourceSpan){&file, 0, 0});
    stmt_set_focus(&stmt, (SourceSpan){&file, SIZE_MAX - 1, SIZE_MAX});
    SourceSpan focus = expr_diagnostic_span(&e);
    CHECK(focus.file == &file && focus.start == 0 && focus.end == 0);
    focus = stmt_diagnostic_span(&stmt);
    CHECK(focus.file == &file && focus.start == SIZE_MAX - 1 && focus.end == SIZE_MAX);

    const char text[] = "const RESULT = 123 |> step();";
    Lexer lexer;
    lexer_init(&lexer, text, sizeof(text) - 1);
    Program p = parse_program_named(&lexer, "pipe.fg");
    Expr *call = p.consts[0].value;
    focus = expr_diagnostic_span(call);
    CHECK(call->kind == EXPR_CALL && call->span.start == (size_t)(strstr(text, "123") - text));
    CHECK(focus.file == call->span.file && focus.start == (size_t)(strstr(text, "step") - text));
    CHECK(focus.end == focus.start + 4);
    program_free(&p);
}

int main(void) {
    const char mixed[] = "x\r\n\xf0\x9f\x98\x80\r";
    SourceFile file = {.text = mixed, .length = sizeof(mixed) - 1};
    const SourcePosition expected_positions[] = {
        {0,0}, {0,1}, {0,1}, {1,0}, {1,1}, {1,2}, {1,3}, {1,2}, {1,3}, {1,3}
    };
    for (size_t i = 0; i < sizeof(expected_positions) / sizeof(*expected_positions); i++) {
        SourcePosition p = forge_source_position(&file, i);
        CHECK(p.line == expected_positions[i].line && p.character == expected_positions[i].character);
    }
    check_focus_offsets();
    check_buffered_token_matches();
    check_numeric_tokens();
    check_string_and_comment_positions();
    const char keyword_edges[] = "i if ifx If continu continue continues supervisor supervisors";
    const TokenKind expected[] = {
        TOK_IDENT, TOK_KW_IF, TOK_IDENT, TOK_IDENT, TOK_IDENT, TOK_KW_CONTINUE,
        TOK_IDENT, TOK_KW_SUPERVISOR, TOK_IDENT, TOK_EOF
    };
    Lexer lx;
    lexer_init(&lx, keyword_edges, sizeof(keyword_edges) - 1);
    for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
        CHECK(lexer_next(&lx).kind == expected[i]);

    /* Cross every geometric capacity boundary up to 64, using independent
     * lists and interleaved external and normal functions in one list. */
    const size_t count = 65;
    for (size_t i = 0; i < count; ++i) {
        append("import module%zu; import \"path%zu.fg\";\n", i, i);
        append("struct S%zu { value: int; } enum E%zu { One; }\n", i, i);
        append("native N%zu {} extern fn ext%zu(); fn fn%zu() {}\n", i, i, i);
        append("process P%zu {} supervisor Sup%zu { P%zu; }\n", i, i, i);
        append("const c%zu = %zu;\n", i, i);
    }
    append("supervisor Group { restart: all; ");
    for (size_t i = 0; i < count; ++i) append("P%zu; ", i);
    append("}\nlibrary L {\n");
    for (size_t i = 0; i < count; ++i)
        append("import module%zu; export fn exported%zu() {}\n", i, i);
    append("}\n");
    lexer_init(&lx, source, used);
    Program p = parse_program(&lx);
    CHECK(p.import_count == count && p.path_import_count == count);
    CHECK(p.struct_count == count && p.enum_count == count);
    CHECK(p.native_count == count && p.fn_count == count * 2);
    CHECK(p.process_count == count && p.supervisor_count == count + 1);
    CHECK(p.const_count == count);
    CHECK(p.library.present && p.library.import_count == count && p.library.fn_count == count);
    CHECK(p.supervisors[count].child_count == count);
    for (size_t i = 0; i < count; ++i) {
        check_name(p.imports[i], "module", i);
        char path[64]; snprintf(path, sizeof(path), "path%zu.fg", i);
        CHECK(forge_str_eq(p.path_imports[i], forge_str(path)));
        check_name(p.structs[i].name, "S", i);
        CHECK(p.structs[i].fields && p.structs[i].fields->type.kind == TY_INT);
        check_name(p.enums[i].name, "E", i);
        CHECK(p.enums[i].variants && p.enums[i].variants->value == 0);
        check_name(p.natives[i].name, "N", i);
        check_name(p.functions[i * 2].name, "ext", i);
        check_name(p.functions[i * 2 + 1].name, "fn", i);
        CHECK(p.functions[i * 2].is_extern && !p.functions[i * 2 + 1].is_extern);
        check_name(p.processes[i].name, "P", i);
        check_name(p.supervisors[i].name, "Sup", i);
        CHECK(p.supervisors[i].child_count == 1);
        check_name(p.supervisors[i].children[0], "P", i);
        check_name(p.consts[i].name, "c", i);
        CHECK(p.consts[i].value->kind == EXPR_INT && p.consts[i].value->as.int_val == (int64_t)i);
        check_name(p.library.imports[i], "module", i);
        check_name(p.library.functions[i].name, "exported", i);
        check_name(p.supervisors[count].children[i], "P", i);
    }
    CHECK(p.supervisors[count].policy == SUP_RESTART_ALL);
    program_free(&p);
    lexer_init(&lx, "", 0);
    p = parse_program(&lx);
    CHECK(p.fn_count == 0 && p.functions == NULL && p.consts == NULL);
    program_free(&p);
    used = 0;
    append("native main { send 0, MessageIdentifierThatOverflowsThirtyTwoBits, 1; call(");
    for (size_t i = 0; i < count; ++i) append("%s%zu", i ? "," : "", i);
    append("); pkg.call(");
    for (size_t i = 0; i < count; ++i) append("%s%zu", i ? "," : "", i);
    append("); } process P {");
    for (size_t i = 0; i < count; ++i) append("coroutine c%zu() {}", i);
    append("spawn c0(");
    for (size_t i = 0; i < count; ++i) append("%s%zu", i ? "," : "", i);
    append("); } enum Boundary { Last = 9223372036854775807; Next; }\n");
    lexer_init(&lx, source, used);
    p = parse_program(&lx);
    Stmt *send = p.natives[0].body.first;
    uint32_t hash = 0;
    const char *tag = "MessageIdentifierThatOverflowsThirtyTwoBits";
    for (const unsigned char *s = (const unsigned char *)tag; *s; s++) hash = hash * UINT32_C(31) + *s;
    CHECK((uint32_t)send->as.send.tag == hash);
    CHECK(send->next->as.expr->as.call.arg_count == count);
    CHECK(send->next->next->as.expr->as.qual_call.arg_count == count);
    CHECK(p.processes[0].coro_count == count);
    CHECK(p.processes[0].body.first->as.spawn.arg_count == count);
    CHECK(p.enums[0].variants->value == INT64_MAX);
    CHECK(p.enums[0].variants->next->value == INT64_MIN);
    program_free(&p);
    puts("parser declaration growth tests passed");
    return 0;
}
