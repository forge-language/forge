#include "lexer.h"
#include <errno.h>
#include <math.h>

static bool is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static bool is_ident(char c) {
    return is_ident_start(c) || isdigit((unsigned char)c);
}

static Token make_token(Lexer *lx, TokenKind kind, ForgeStr lexeme) {
  Token t = { .kind=kind, .lexeme=lexeme, .line=lx->line, .col=lx->col,
              .start=lx->token_start, .end=lx->pos };
  return t;
}

[[noreturn]] static void lexer_error(Lexer *lx, const char *message, const char *legacy) {
    SourceSpan span = {lx->source, lx->token_start, lx->pos};
    forge_source_diagnostic(span, "lex", message, legacy);
    exit(1);
}

static void skip_ws(Lexer *lx) {
    while (lx->pos < lx->len) {
        char c = lx->src[lx->pos];
        if (c == ' ' || c == '\t' || c == '\r') {
            lx->pos++;
            lx->col++;
        } else if (c == '\n') {
            lx->pos++;
            lx->line++;
            lx->col = 1;
        } else if (c == '/' && lx->pos + 1 < lx->len && lx->src[lx->pos + 1] == '/') {
            lx->pos += 2;
            lx->col += 2;
            while (lx->pos < lx->len && lx->src[lx->pos] != '\n') {
                lx->pos++;
                lx->col++;
            }
        } else {
            break;
        }
    }
}

static TokenKind keyword_kind(ForgeStr s) {
    switch (s.len) {
    case 2:
        if (forge_str_eq(s, forge_str("on"))) return TOK_KW_ON;
        if (forge_str_eq(s, forge_str("fn"))) return TOK_KW_FN;
        if (forge_str_eq(s, forge_str("if"))) return TOK_KW_IF;
        break;
    case 3:
        if (forge_str_eq(s, forge_str("let"))) return TOK_KW_LET;
        if (forge_str_eq(s, forge_str("mut"))) return TOK_KW_MUT;
        if (forge_str_eq(s, forge_str("for"))) return TOK_KW_FOR;
        if (forge_str_eq(s, forge_str("int"))) return TOK_KW_INT;
        if (forge_str_eq(s, forge_str("ptr"))) return TOK_KW_PTR;
        if (forge_str_eq(s, forge_str("own"))) return TOK_KW_OWN;
        break;
    case 4:
        if (forge_str_eq(s, forge_str("send"))) return TOK_KW_SEND;
        if (forge_str_eq(s, forge_str("recv"))) return TOK_KW_RECV;
        if (forge_str_eq(s, forge_str("else"))) return TOK_KW_ELSE;
        if (forge_str_eq(s, forge_str("enum"))) return TOK_KW_ENUM;
        if (forge_str_eq(s, forge_str("true"))) return TOK_KW_TRUE;
        if (forge_str_eq(s, forge_str("bool"))) return TOK_KW_BOOL;
        if (forge_str_eq(s, forge_str("void"))) return TOK_KW_VOID;
        if (forge_str_eq(s, forge_str("move"))) return TOK_KW_MOVE;
        break;
    case 5:
        if (forge_str_eq(s, forge_str("spawn"))) return TOK_KW_SPAWN;
        if (forge_str_eq(s, forge_str("yield"))) return TOK_KW_YIELD;
        if (forge_str_eq(s, forge_str("while"))) return TOK_KW_WHILE;
        if (forge_str_eq(s, forge_str("break"))) return TOK_KW_BREAK;
        if (forge_str_eq(s, forge_str("false"))) return TOK_KW_FALSE;
        if (forge_str_eq(s, forge_str("float"))) return TOK_KW_FLOAT;
        if (forge_str_eq(s, forge_str("await"))) return TOK_KW_AWAIT;
        if (forge_str_eq(s, forge_str("match"))) return TOK_KW_MATCH;
        if (forge_str_eq(s, forge_str("const"))) return TOK_KW_CONST;
        break;
    case 6:
        if (forge_str_eq(s, forge_str("return"))) return TOK_KW_RETURN;
        if (forge_str_eq(s, forge_str("struct"))) return TOK_KW_STRUCT;
        if (forge_str_eq(s, forge_str("native"))) return TOK_KW_NATIVE;
        if (forge_str_eq(s, forge_str("extern"))) return TOK_KW_EXTERN;
        if (forge_str_eq(s, forge_str("string"))) return TOK_KW_STRING;
        if (forge_str_eq(s, forge_str("import"))) return TOK_KW_IMPORT;
        if (forge_str_eq(s, forge_str("export"))) return TOK_KW_EXPORT;
        break;
    case 7:
        if (forge_str_eq(s, forge_str("process"))) return TOK_KW_PROCESS;
        if (forge_str_eq(s, forge_str("receive"))) return TOK_KW_RECEIVE;
        if (forge_str_eq(s, forge_str("restart"))) return TOK_KW_RESTART;
        if (forge_str_eq(s, forge_str("library"))) return TOK_KW_LIBRARY;
        break;
    case 8:
        if (forge_str_eq(s, forge_str("continue"))) return TOK_KW_CONTINUE;
        break;
    case 9:
        if (forge_str_eq(s, forge_str("coroutine"))) return TOK_KW_COROUTINE;
        break;
    case 10:
        if (forge_str_eq(s, forge_str("supervisor"))) return TOK_KW_SUPERVISOR;
        break;
    }
    return TOK_IDENT;
}

void lexer_init(Lexer *lx, const char *src, size_t len) {
    lx->src = src;
    lx->source = NULL;
    lx->pos = 0;
    lx->len = len;
    lx->line = 1;
    lx->col = 1;
    lx->has_current = false;
    lx->token_start = 0;
    lx->last = (Token){0};
}

static Token read_number(Lexer *lx) {
    size_t start = lx->pos;
    size_t col = lx->col;
    bool is_float = false;
    while (lx->pos < lx->len && isdigit((unsigned char)lx->src[lx->pos])) {
        lx->pos++;
        lx->col++;
    }
    if (lx->pos < lx->len && lx->src[lx->pos] == '.') {
        is_float = true;
        lx->pos++;
        lx->col++;
        while (lx->pos < lx->len && isdigit((unsigned char)lx->src[lx->pos])) {
            lx->pos++;
            lx->col++;
        }
    }
    ForgeStr lex = { (char *)lx->src + start, lx->pos - start };
    char *buf = forge_strdup(lex);
    if (!buf) forge_die("out of memory");
    Token t = make_token(lx, is_float ? TOK_FLOAT : TOK_INT, lex);
    t.line = lx->line;
    t.col = col;
    errno = 0;
    if (is_float) t.float_val = strtod(buf, NULL);
    else t.int_val = strtoll(buf, NULL, 10);
    bool out_of_range = errno == ERANGE || (is_float && !isfinite(t.float_val));
    free(buf);
    if (out_of_range) {
        char legacy[128];
        snprintf(legacy, sizeof(legacy), "forge:%zu:%zu: numeric literal out of range", t.line, t.col);
        lexer_error(lx, "numeric literal out of range", legacy);
    }
    return t;
}

/* Decode one escape sequence character into its byte value. Unknown escapes
 * keep the escaped character itself (so "\q" is a plain 'q'). */
static char decode_escape(char c) {
    switch (c) {
    case 'n': return '\n';
    case 't': return '\t';
    case 'r': return '\r';
    case '0': return '\0';
    case 'a': return '\a';
    case 'b': return '\b';
    case 'f': return '\f';
    case 'v': return '\v';
    case 'e': return 27;
    default: return c; /* covers '\\', '"', '\'' and anything unrecognised */
    }
}

static Token read_string(Lexer *lx) {
    size_t line = lx->line, col = lx->col;
    lx->pos++;
    lx->col++;
    size_t start = lx->pos;
    while (lx->pos < lx->len && lx->src[lx->pos] != '"') {
        if (lx->src[lx->pos] == '\\' && lx->pos + 1 < lx->len) {
            lx->pos++;
            lx->col++;
        }
        if (lx->src[lx->pos] == '\n') {
            lx->line++;
            lx->col = 1;
        } else {
            lx->col++;
        }
        lx->pos++;
    }
    if (lx->pos >= lx->len) lexer_error(lx, "unterminated string", "forge: fatal: unterminated string");
    size_t raw_len = lx->pos - start;
    /* Always copy the decoded bytes into memory owned by the AST. Consumers
     * (codegen) re-escape on emit, so keeping "\n" verbatim here would produce
     * a literal backslash-n in the output instead of a newline. A stable heap
     * buffer also lets program_free release every string literal without
     * guessing whether its bytes point into the source text. */
    char *buf = (char *)malloc(raw_len + 1);
    if (!buf) forge_die("out of memory");
    size_t out_len = 0;
    for (size_t i = 0; i < raw_len; i++) {
        char c = lx->src[start + i];
        if (c == '\\' && i + 1 < raw_len) {
            i++;
            buf[out_len++] = decode_escape(lx->src[start + i]);
        } else {
            buf[out_len++] = c;
        }
    }
    buf[out_len] = '\0';
    ForgeStr lex = { buf, out_len };
    lx->pos++;
    lx->col++;
    Token t = make_token(lx, TOK_STRING, lex);
    t.line = line;
    t.col = col;
    return t;
}

static Token read_ident(Lexer *lx) {
    size_t start = lx->pos;
    size_t line = lx->line, col = lx->col;
    while (lx->pos < lx->len && is_ident(lx->src[lx->pos])) {
        lx->pos++;
        lx->col++;
    }
    ForgeStr lex = { (char *)lx->src + start, lx->pos - start };
    TokenKind kind = keyword_kind(lex);
    Token t = make_token(lx, kind, lex);
    t.line = line;
    t.col = col;
    return t;
}

static Token lexer_next_raw(Lexer *lx) {
    skip_ws(lx);
    lx->token_start = lx->pos;
    if (lx->pos >= lx->len) return make_token(lx, TOK_EOF, forge_str(""));

    char c = lx->src[lx->pos];
    size_t line = lx->line, col = lx->col;

    if (isdigit((unsigned char)c)) return read_number(lx);
    if (is_ident_start(c)) return read_ident(lx);
    if (c == '"') return read_string(lx);

    lx->pos++;
    lx->col++;

    switch (c) {
    case '(': return make_token(lx, TOK_LPAREN, forge_str("("));
    case ')': return make_token(lx, TOK_RPAREN, forge_str(")"));
    case '{': return make_token(lx, TOK_LBRACE, forge_str("{"));
    case '}': return make_token(lx, TOK_RBRACE, forge_str("}"));
    case '[': return make_token(lx, TOK_LBRACKET, forge_str("["));
    case ']': return make_token(lx, TOK_RBRACKET, forge_str("]"));
    case ',': return make_token(lx, TOK_COMMA, forge_str(","));
    case ':': return make_token(lx, TOK_COLON, forge_str(":"));
    case ';': return make_token(lx, TOK_SEMI, forge_str(";"));
    case '.': return make_token(lx, TOK_DOT, forge_str("."));
    case '+':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_PLUSEQ, forge_str("+="));
        }
        return make_token(lx, TOK_PLUS, forge_str("+"));
    case '-':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_MINUSEQ, forge_str("-="));
        }
        return make_token(lx, TOK_MINUS, forge_str("-"));
    case '*':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_STAREQ, forge_str("*="));
        }
        return make_token(lx, TOK_STAR, forge_str("*"));
    case '/':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_SLASHEQ, forge_str("/="));
        }
        return make_token(lx, TOK_SLASH, forge_str("/"));
    case '%':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_PERCENTEQ, forge_str("%="));
        }
        return make_token(lx, TOK_PERCENT, forge_str("%"));
    case '!':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_NE, forge_str("!="));
        }
        return make_token(lx, TOK_BANG, forge_str("!"));
    case '=':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_EQEQ, forge_str("=="));
        }
        if (lx->pos < lx->len && lx->src[lx->pos] == '>') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_FAT_ARROW, forge_str("=>"));
        }
        return make_token(lx, TOK_EQ, forge_str("="));
    case '<':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_LE, forge_str("<="));
        }
        return make_token(lx, TOK_LT, forge_str("<"));
    case '>':
        if (lx->pos < lx->len && lx->src[lx->pos] == '=') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_GE, forge_str(">="));
        }
        return make_token(lx, TOK_GT, forge_str(">"));
    case '&':
        if (lx->pos < lx->len && lx->src[lx->pos] == '&') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_ANDAND, forge_str("&&"));
        }
        break;
    case '|':
        if (lx->pos < lx->len && lx->src[lx->pos] == '|') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_OROR, forge_str("||"));
        }
        if (lx->pos < lx->len && lx->src[lx->pos] == '>') {
            lx->pos++; lx->col++;
            return make_token(lx, TOK_PIPE, forge_str("|>"));
        }
        break;
    default:
        break;
    }
    const char *start = lx->src + lx->token_start;
    size_t width = forge_utf8_width(start, lx->len - lx->token_start);
    lx->pos = lx->token_start + width;
    char message[64], legacy[160];
    if (width > 1 || ((unsigned char)c >= 32 && (unsigned char)c < 127))
        snprintf(message, sizeof(message), "unexpected character '%.*s'", (int)width, start);
    else
        snprintf(message, sizeof(message), "unexpected byte 0x%02X", (unsigned)(unsigned char)c);
    snprintf(legacy, sizeof(legacy), "forge: %s at %zu:%zu", message, line, col);
    lexer_error(lx, message, legacy);
}

Token lexer_next(Lexer *lx) {
    Token t;
    if (lx->has_current) { lx->has_current = false; t = lx->current; }
    else t = lexer_next_raw(lx);
    lx->last = t;
    return t;
}

Token lexer_peek(Lexer *lx) {
    if (!lx->has_current) {
        lx->current = lexer_next_raw(lx);
        lx->has_current = true;
    }
    return lx->current;
}

bool lexer_match(Lexer *lx, TokenKind kind) {
    Token t = lexer_peek(lx);
    if (t.kind == kind) {
        lexer_next(lx);
        return true;
    }
    return false;
}
