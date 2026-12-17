#include "parser.h"

#define FORGE_MAX_EXPR_DEPTH 2000
#define FORGE_MAX_STMT_DEPTH 512
_Static_assert(sizeof(int) == sizeof(int32_t), "Forge message tags require 32-bit int");

typedef struct {
    Lexer *lx;
    int expr_depth;
    int stmt_depth;
    void **pending;
    size_t count, capacity;
} Parser;

/* Until a declaration joins Program, longjmp can strand any of its nodes.
 * Record individual allocations, not trees: children may not be linked yet. */
static void *pending(Parser *p, void *ptr) {
    p->pending = forge_array_reserve(p->pending, p->count, &p->capacity,
                                     sizeof(*p->pending), 32);
    p->pending[p->count++] = ptr;
    return ptr;
}

static void rollback(Parser *p, size_t mark) {
    while (p->count > mark) free(p->pending[--p->count]);
}

static void release_pending(Parser *p, void *ptr) {
    if (!ptr) return;
    for (size_t i = p->count; i; --i) {
        if (p->pending[i - 1] == ptr) {
            p->pending[i - 1] = NULL;
            free(ptr);
            return;
        }
    }
    forge_die("untracked parser allocation");
}

static void *grow_pending(Parser *p, void *items, size_t count, size_t *capacity,
                          size_t size, size_t initial) {
    if (count < *capacity) return items;
    if (!items) return pending(p, forge_array_reserve(NULL, count, capacity, size, initial));
    for (size_t i = p->count; i; --i) {
        if (p->pending[i - 1] == items)
            return p->pending[i - 1] = forge_array_reserve(items, count, capacity, size, initial);
    }
    forge_die("untracked parser array");
}

static SourceSpan token_span(Parser *p, Token t) {
    return (SourceSpan){p->lx->source, t.start, t.end};
}
static SourceSpan parsed_span(Parser *p, Token start) {
    return (SourceSpan){p->lx->source, start.start, p->lx->last.end};
}
static void parser_error(Parser *p, const char *msg) {
    Token t = lexer_peek(p->lx);
    char legacy[512];
    snprintf(legacy, sizeof(legacy), "forge: parse error at %zu:%zu: %s", t.line, t.col, msg);
    forge_source_diagnostic(token_span(p,t), "parse", msg, legacy);
    if (!forge_diagnostic_count()) exit(1);
    longjmp(*p->lx->recovery, 1);
}

static void synchronize(Lexer *lx, bool top) {
    for (;;) {
        TokenKind kind = lexer_peek_kind(lx);
        if (kind == TOK_EOF || (!top && kind == TOK_RBRACE)) return;
        Token skipped = lexer_next(lx);
        if (kind == TOK_STRING) free(skipped.lexeme.data);
        if (kind == TOK_SEMI || kind == TOK_RBRACE) return;
    }
}

/* Parser-local capacities keep the public AST layout unchanged. Geometric
 * growth bounds reallocations and copying as declaration lists get larger. */
static void *reserve_declarations(void *items, size_t count, size_t *capacity,
                                  size_t item_size) {
    return forge_array_reserve(items, count, capacity, item_size, 8);
}

static bool match(Parser *p, TokenKind kind) {
    Lexer *lx = p->lx;
    return (!lx->has_current || lx->current.kind == kind) && lexer_match(lx, kind);
}

static void expect(Parser *p, TokenKind kind) {
    if (!lexer_match(p->lx, kind)) {
        parser_error(p, "unexpected token");
    }
}

static ForgeStr token_str(Token t) {
    return t.lexeme;
}

static ForgeType parse_type(Parser *p) {
    Token t = lexer_peek(p->lx);
    switch (t.kind) {
    case TOK_KW_INT: lexer_next(p->lx); return forge_type_int();
    case TOK_KW_FLOAT: lexer_next(p->lx); return forge_type_float();
    case TOK_KW_BOOL: lexer_next(p->lx); return forge_type_bool();
    case TOK_KW_STRING: lexer_next(p->lx); return forge_type_string();
    case TOK_KW_VOID: lexer_next(p->lx); return forge_type_void();
    case TOK_KW_PTR: lexer_next(p->lx); return forge_type_ptr();
    case TOK_IDENT:
        lexer_next(p->lx);
        return forge_type_struct(token_str(t));
    default:
        parser_error(p, "expected type");
        return forge_type_void();
    }
}

static Expr *parse_expr(Parser *p);
static Expr *parse_primary(Parser *p);
static Expr *parse_unary(Parser *p);
static Expr *parse_mul(Parser *p);
static Expr *parse_add(Parser *p);
static Expr *parse_cmp(Parser *p);
static Expr *parse_and(Parser *p);
static Expr *parse_or(Parser *p);
static Block *parse_block(Parser *p);
static Stmt *parse_stmt(Parser *p);

static Stmt *parse_assign(Parser *p, Token name_token) {
    ForgeStr name = token_str(name_token);
    if (lexer_match(p->lx, TOK_EQ)) {
        Stmt *s = pending(p, stmt_assign(name, parse_expr(p)));
        s->span = parsed_span(p,name_token); stmt_set_focus(s, token_span(p,name_token)); return s;
    }
    Token t = lexer_peek(p->lx);
    BinOp op;
    switch (t.kind) {
    case TOK_PLUSEQ: op = BIN_ADD; break;
    case TOK_MINUSEQ: op = BIN_SUB; break;
    case TOK_STAREQ: op = BIN_MUL; break;
    case TOK_SLASHEQ: op = BIN_DIV; break;
    case TOK_PERCENTEQ: op = BIN_MOD; break;
    default:
        parser_error(p, "expected assignment operator");
        return NULL;
    }
    lexer_next(p->lx);
    Expr *rhs = parse_expr(p);
    Expr *left = pending(p, expr_ident(name));
    left->span = token_span(p,name_token);
    expr_set_focus(left, left->span);
    Expr *value = pending(p, expr_binary(op,left,rhs)); expr_set_focus(value, token_span(p,t));
    Stmt *s = pending(p, stmt_assign(name,value));
    s->span = parsed_span(p,name_token); stmt_set_focus(s, token_span(p,name_token)); return s;
}

static Expr *parse_postfix(Parser *p, Expr *e) {
    for (;;) {
        if (match(p, TOK_DOT)) {
            Token field = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            SourceSpan base = e->span;
            e = pending(p, expr_field(e, token_str(field)));
            e->span = (SourceSpan){base.file, base.start, p->lx->last.end};
            expr_set_focus(e, token_span(p,field));
        } else if (match(p, TOK_LBRACKET)) {
            Expr *idx = parse_expr(p);
            expect(p, TOK_RBRACKET);
            SourceSpan base = e->span;
            e = pending(p, expr_index(e, idx));
            e->span = (SourceSpan){base.file, base.start, p->lx->last.end};
            expr_set_focus(e, idx->span);
        } else {
            break;
        }
    }
    return e;
}

/* Parses whatever follows an already-consumed identifier token as the start
 * of an expression: a qualified call/field access (a.b / a.b(...)), a direct
 * call (a(...)), or a bare identifier. Shared by parse_primary and by
 * parse_stmt's expression-statement path so both see identical grammar. */
static Expr *parse_ident_start_inner(Parser *p, ForgeStr name);
static Expr *parse_ident_start(Parser *p, Token token) {
    Expr *e = parse_ident_start_inner(p, token_str(token));
    e->span = parsed_span(p,token);
    if (!e->has_focus) expr_set_focus(e, token_span(p,token));
    if (e->kind == EXPR_FIELD && e->as.field.base) {
        e->as.field.base->span = token_span(p,token);
        expr_set_focus(e->as.field.base, e->as.field.base->span);
    }
    return e;
}
static Expr *parse_ident_start_inner(Parser *p, ForgeStr name) {
    if (match(p, TOK_DOT)) {
        Token fn = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        if (match(p, TOK_LPAREN)) {
            Expr **args = NULL;
            size_t n = 0, cap = 0;
            if (!match(p, TOK_RPAREN)) {
                do {
                    args = grow_pending(p, args, n, &cap, sizeof(*args), 4);
                    args[n++] = parse_expr(p);
                } while (match(p, TOK_COMMA));
                expect(p, TOK_RPAREN);
            }
            Expr *e = pending(p, expr_qual_call(name, token_str(fn), args, n));
            expr_set_focus(e, token_span(p,fn)); return e;
        }
        Expr *e = pending(p, expr_field(pending(p, expr_ident(name)), token_str(fn)));
        expr_set_focus(e, token_span(p,fn)); return e;
    }
    if (match(p, TOK_LPAREN)) {
        Expr **args = NULL;
        size_t n = 0, cap = 0;
        if (!match(p, TOK_RPAREN)) {
            do {
                args = grow_pending(p, args, n, &cap, sizeof(*args), 4);
                args[n++] = parse_expr(p);
            } while (match(p, TOK_COMMA));
            expect(p, TOK_RPAREN);
        }
        return pending(p, expr_call(name, args, n));
    }
    return pending(p, expr_ident(name));
}

static Expr *parse_primary_inner(Parser *p);
static Expr *parse_primary(Parser *p) {
    Token start = lexer_peek(p->lx);
    Expr *e = parse_primary_inner(p);
    if (!e->has_focus) expr_set_focus(e, token_span(p,start));
    e->span = parsed_span(p,start);
    return e;
}
static Expr *parse_primary_inner(Parser *p) {
    Token t = lexer_peek(p->lx);
    switch (t.kind) {
    case TOK_INT:
        lexer_next(p->lx);
        return pending(p, expr_int(t.int_val));
    case TOK_FLOAT:
        lexer_next(p->lx);
        return pending(p, expr_float(t.float_val));
    case TOK_KW_TRUE:
        lexer_next(p->lx);
        return pending(p, expr_bool(true));
    case TOK_KW_FALSE:
        lexer_next(p->lx);
        return pending(p, expr_bool(false));
    case TOK_STRING:
        lexer_next(p->lx);
        pending(p, t.lexeme.data);
        return pending(p, expr_string(token_str(t)));
    case TOK_KW_BOOL: case TOK_KW_INT:
        lexer_next(p->lx);
        if (lexer_peek_kind(p->lx) != TOK_LPAREN) parser_error(p, "expected conversion argument");
        return parse_ident_start(p, t);
    case TOK_IDENT: {
        lexer_next(p->lx);
        return parse_ident_start(p, t);
    }
    case TOK_KW_RECV:
        lexer_next(p->lx);
        expect(p, TOK_LPAREN);
        expect(p, TOK_RPAREN);
        return pending(p, expr_recv());
    case TOK_LPAREN: {
        lexer_next(p->lx);
        Expr *e = parse_expr(p);
        expect(p, TOK_RPAREN);
        return e;
    }
    default:
        parser_error(p, "expected expression");
        return pending(p, expr_int(0));
    }
}

static Expr *parse_unary(Parser *p) {
    if (++p->expr_depth > FORGE_MAX_EXPR_DEPTH) {
        forge_source_diagnostic(token_span(p, lexer_peek(p->lx)), "parse", "expression nesting too deep",
                                "forge: fatal: expression nesting too deep");
        if (!forge_diagnostic_count()) exit(1);
        longjmp(*p->lx->recovery, 1);
    }
    Token start = lexer_peek(p->lx);
    Expr *e;
    if (match(p, TOK_KW_MOVE)) {
        e = parse_postfix(p, pending(p, expr_move(parse_unary(p))));
    } else if (match(p, TOK_MINUS)) {
        e = parse_postfix(p, pending(p, expr_binary(BIN_SUB, pending(p, expr_int(0)), parse_unary(p))));
    } else if (match(p, TOK_BANG)) {
        e = parse_postfix(p, pending(p, expr_binary(BIN_EQ, parse_unary(p), pending(p, expr_bool(false)))));
    } else {
        e = parse_postfix(p, parse_primary(p));
    }
    if (start.kind == TOK_KW_MOVE || start.kind == TOK_MINUS || start.kind == TOK_BANG) {
        e->span = parsed_span(p,start); expr_set_focus(e, token_span(p,start));
    }
    p->expr_depth--;
    return e;
}

static Expr *parse_binary(Parser *p, Token token, BinOp op, Expr *left, Expr *right) {
    Expr *e = pending(p, expr_binary(op,left,right));
    expr_set_focus(e, token_span(p,token));
    return e;
}

static Expr *parse_mul(Parser *p) {
    Expr *left = parse_unary(p);
    for (;;) {
        Token token = lexer_peek(p->lx);
        BinOp op;
        switch (token.kind) {
        case TOK_STAR: op = BIN_MUL; break;
        case TOK_SLASH: op = BIN_DIV; break;
        case TOK_PERCENT: op = BIN_MOD; break;
        default: return left;
        }
        lexer_next(p->lx);
        left = parse_binary(p, token, op, left, parse_unary(p));
    }
}

static Expr *parse_add(Parser *p) {
    Expr *left = parse_mul(p);
    for (;;) {
        Token token = lexer_peek(p->lx);
        BinOp op;
        switch (token.kind) {
        case TOK_PLUS: op = BIN_ADD; break;
        case TOK_MINUS: op = BIN_SUB; break;
        default: return left;
        }
        lexer_next(p->lx);
        left = parse_binary(p, token, op, left, parse_mul(p));
    }
}

static Expr *parse_cmp(Parser *p) {
    Expr *left = parse_add(p);
    for (;;) {
        Token token = lexer_peek(p->lx);
        BinOp op;
        switch (token.kind) {
        case TOK_EQEQ: op = BIN_EQ; break;
        case TOK_NE: op = BIN_NE; break;
        case TOK_LT: op = BIN_LT; break;
        case TOK_LE: op = BIN_LE; break;
        case TOK_GT: op = BIN_GT; break;
        case TOK_GE: op = BIN_GE; break;
        default: return left;
        }
        lexer_next(p->lx);
        left = parse_binary(p, token, op, left, parse_add(p));
    }
}

static Expr *parse_and(Parser *p) {
    Expr *left = parse_cmp(p);
    while (lexer_peek_kind(p->lx) == TOK_ANDAND) {
        Token token = lexer_next(p->lx);
        left = parse_binary(p, token, BIN_AND, left, parse_cmp(p));
    }
    return left;
}

static Expr *parse_or(Parser *p) {
    Expr *left = parse_and(p);
    while (lexer_peek_kind(p->lx) == TOK_OROR) {
        Token token = lexer_next(p->lx);
        left = parse_binary(p, token, BIN_OR, left, parse_and(p));
    }
    return left;
}

static Expr *pipe_rhs_to_call(Expr *left, Expr *right, Parser *p) {
    if (right->kind == EXPR_IDENT) {
        ForgeStr name = right->as.ident;
        right->kind = EXPR_CALL;
        right->as.call.name = name;
        right->as.call.args = NULL;
        right->as.call.arg_count = 0;
    }
    if (right->kind == EXPR_CALL) {
        size_t n = right->as.call.arg_count + 1;
        Expr **args = pending(p, forge_calloc_array(n, sizeof(*args)));
        if (!args) forge_die("out of memory");
        args[0] = left;
        for (size_t i = 1; i < n; i++) args[i] = right->as.call.args[i - 1];
        release_pending(p, right->as.call.args);
        right->as.call.args = args;
        right->as.call.arg_count = n;
        right->span.start = left->span.start;
        return right;
    }
    if (right->kind == EXPR_QUAL_CALL) {
        size_t n = right->as.qual_call.arg_count + 1;
        Expr **args = pending(p, forge_calloc_array(n, sizeof(*args)));
        if (!args) forge_die("out of memory");
        args[0] = left;
        for (size_t i = 1; i < n; i++) args[i] = right->as.qual_call.args[i - 1];
        release_pending(p, right->as.qual_call.args);
        right->as.qual_call.args = args;
        right->as.qual_call.arg_count = n;
        right->span.start = left->span.start;
        return right;
    }
    parser_error(p, "pipe right-hand side must be a function call");
    return left;
}

static Expr *parse_pipe(Parser *p) {
    Expr *left = parse_or(p);
    while (match(p, TOK_PIPE)) {
        left = pipe_rhs_to_call(left, parse_or(p), p);
    }
    return left;
}

static Expr *parse_expr(Parser *p) {
    if (++p->expr_depth > FORGE_MAX_EXPR_DEPTH) {
        forge_source_diagnostic(token_span(p, lexer_peek(p->lx)), "parse", "expression nesting too deep",
                                "forge: fatal: expression nesting too deep");
        if (!forge_diagnostic_count()) exit(1);
        longjmp(*p->lx->recovery, 1);
    }
    Expr *e = parse_pipe(p);
    p->expr_depth--;
    return e;
}

static void parse_block_item(Parser *p, Block *b) {
    Lexer *lx = p->lx;
    jmp_buf recovery;
    jmp_buf *outer = lx->recovery;
    int depth = p->stmt_depth;
    size_t mark = p->count;
    lx->recovery = &recovery;
    if (setjmp(recovery) == 0) {
        block_append(b, parse_stmt(p));
    } else {
        rollback(p, mark);
        p->stmt_depth = depth;
        p->expr_depth = 0;
        synchronize(lx, false);
        if (lexer_peek_kind(lx) == TOK_EOF) {
            lx->recovery = outer;
            longjmp(*outer, 1);
        }
    }
    lx->recovery = outer;
}

static Block *parse_block(Parser *p) {
    Token start = lexer_peek(p->lx);
    expect(p, TOK_LBRACE);
    Block *b = pending(p, forge_calloc_array(1, sizeof(*b)));
    while (!lexer_match(p->lx, TOK_RBRACE)) {
        parse_block_item(p, b);
    }
    b->span = parsed_span(p,start);
    b->closing = token_span(p,p->lx->last);
    return b;
}

static Stmt *parsed_let(Parser *p, Token name, bool mut, bool owned, ForgeType ty, Expr *init) {
    Stmt *s = pending(p, stmt_let(mut,owned,token_str(name),ty,init));
    stmt_set_focus(s, token_span(p,name)); s->span = parsed_span(p,name); return s;
}

/* "borrow" remains an identifier in calls, declarations and assignments. */
static Stmt *parse_borrow_let(Parser *p, Token prefix) {
    if (!forge_str_eq(token_str(prefix), forge_str("borrow")) || !lexer_match(p->lx, TOK_KW_LET))
        return NULL;
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    ForgeType ty = forge_type_string();
    if (lexer_match(p->lx, TOK_COLON)) ty = parse_type(p);
    expect(p, TOK_EQ);
    Expr *init = parse_expr(p);
    Stmt *s = parsed_let(p, name, false, false, ty, init);
    s->let_flags.borrowed_ = true;
    return s;
}

static Stmt *parse_stmt_inner(Parser *p, TokenKind kind);
static Stmt *parse_stmt(Parser *p) {
    if (++p->stmt_depth > FORGE_MAX_STMT_DEPTH)
        parser_error(p, "statement nesting too deep (maximum 512)");
    Token start = lexer_peek(p->lx);
    Stmt *s = parse_stmt_inner(p, start.kind);
    s->span = parsed_span(p,start);
    if (!s->has_focus) stmt_set_focus(s, token_span(p,start));
    p->stmt_depth--;
    return s;
}
static Stmt *parse_stmt_inner(Parser *p, TokenKind kind) {
    switch (kind) {
    case TOK_KW_BREAK: {
        lexer_next(p->lx);
        expect(p, TOK_SEMI);
        return pending(p, stmt_break());
    }
    case TOK_KW_CONTINUE: {
        lexer_next(p->lx);
        expect(p, TOK_SEMI);
        return pending(p, stmt_continue());
    }
    case TOK_KW_OWN: {
        lexer_next(p->lx);
        expect(p, TOK_KW_LET);
        Token name = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        ForgeType ty = forge_type_string();
        bool annotated = lexer_match(p->lx, TOK_COLON);
        if (annotated) ty = parse_type(p);
        Expr *init = NULL;
        if (lexer_match(p->lx, TOK_EQ)) init = parse_expr(p);
        expect(p, TOK_SEMI);
        Stmt *binding = parsed_let(p,name,false,true,ty,init);
        binding->let_flags.annotated = annotated;
        return binding;
    }
    case TOK_KW_LET: case TOK_KW_MUT: {
        lexer_next(p->lx);
        bool mut = false;
        if (lexer_peek_kind(p->lx) == TOK_KW_MUT) {
            mut = true;
            lexer_next(p->lx);
        }
        Token name = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        ForgeType ty = forge_type_int();
        bool annotated = lexer_match(p->lx, TOK_COLON);
        if (annotated) ty = parse_type(p);
        Expr *init = NULL;
        if (lexer_match(p->lx, TOK_EQ)) init = parse_expr(p);
        expect(p, TOK_SEMI);
        Stmt *binding = parsed_let(p,name,mut,false,ty,init);
        binding->let_flags.annotated = annotated;
        return binding;
    }
    case TOK_KW_RETURN: {
        lexer_next(p->lx);
        Expr *e = NULL;
        if (lexer_peek_kind(p->lx) != TOK_SEMI) e = parse_expr(p);
        expect(p, TOK_SEMI);
        return pending(p, stmt_return(e));
    }
    case TOK_KW_MATCH: {
        lexer_next(p->lx);
        Expr *scrutinee = parse_expr(p);
        expect(p, TOK_LBRACE);
        MatchArm *arms = NULL, *tail = NULL;
        while (!lexer_match(p->lx, TOK_RBRACE)) {
            MatchArm *arm = pending(p, forge_calloc_array(1, sizeof(*arm)));
            if (lexer_peek_kind(p->lx) == TOK_INT) {
                Token t = lexer_next(p->lx);
                arm->int_pat = t.int_val;
            } else {
                Token t = lexer_peek(p->lx);
                expect(p, TOK_IDENT);
                if (!forge_str_eq(token_str(t), forge_str("_"))) {
                    parser_error(p, "match pattern must be integer or _");
                }
                arm->wildcard = true;
            }
            expect(p, TOK_FAT_ARROW);
            Block *body;
            if (lexer_peek_kind(p->lx) == TOK_LBRACE) {
                body = parse_block(p);
            } else {
                body = pending(p, forge_calloc_array(1, sizeof(*body)));
                block_append(body, parse_stmt(p));
            }
            arm->body = body;
            if (!arms) arms = tail = arm;
            else { tail->next = arm; tail = arm; }
        }
        return pending(p, stmt_match(scrutinee, arms));
    }
    case TOK_KW_IF: {
        lexer_next(p->lx);
        expect(p, TOK_LPAREN);
        Expr *cond = parse_expr(p);
        expect(p, TOK_RPAREN);
        Block *then_br = parse_block(p);
        Block *else_br = NULL;
        if (lexer_match(p->lx, TOK_KW_ELSE)) {
            if (lexer_peek_kind(p->lx) == TOK_KW_IF) {
                else_br = pending(p, forge_calloc_array(1, sizeof(*else_br)));
                block_append(else_br, parse_stmt(p));
            } else {
                else_br = parse_block(p);
            }
        }
        return pending(p, stmt_if(cond, then_br, else_br));
    }
    case TOK_KW_WHILE: {
        lexer_next(p->lx);
        expect(p, TOK_LPAREN);
        Expr *cond = parse_expr(p);
        expect(p, TOK_RPAREN);
        Block *body = parse_block(p);
        return pending(p, stmt_while(cond, body));
    }
    case TOK_KW_FOR: {
        lexer_next(p->lx);
        expect(p, TOK_LPAREN);
        Stmt *init = NULL;
        TokenKind init_kind = lexer_peek_kind(p->lx);
        if (init_kind == TOK_KW_LET || init_kind == TOK_KW_MUT || init_kind == TOK_KW_OWN) {
            bool owned = lexer_match(p->lx, TOK_KW_OWN);
            bool mut = false;
            if (!owned) mut = lexer_match(p->lx, TOK_KW_MUT);
            if (!owned && !mut) expect(p, TOK_KW_LET);
            else if (owned) expect(p, TOK_KW_LET);
            Token name = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            ForgeType ty = owned ? forge_type_string() : forge_type_int();
            bool annotated = lexer_match(p->lx, TOK_COLON);
            if (annotated) ty = parse_type(p);
            Expr *init_expr = NULL;
            if (lexer_match(p->lx, TOK_EQ)) init_expr = parse_expr(p);
            Stmt *binding = parsed_let(p,name,mut,owned,ty,init_expr);
            binding->let_flags.annotated = annotated;
            init = binding;
        } else if (init_kind == TOK_IDENT) {
            Token name = lexer_peek(p->lx);
            lexer_next(p->lx);
            init = parse_borrow_let(p, name);
            if (!init) init = parse_assign(p, name);
        }
        expect(p, TOK_SEMI);
        Expr *cond = parse_expr(p);
        expect(p, TOK_SEMI);
        Stmt *step = NULL;
        if (lexer_peek_kind(p->lx) == TOK_IDENT) {
            Token name = lexer_peek(p->lx);
            lexer_next(p->lx);
            step = parse_assign(p, name);
        }
        expect(p, TOK_RPAREN);
        Block *body = parse_block(p);
        return pending(p, stmt_for(init, cond, step, body));
    }
    case TOK_KW_SPAWN: {
        lexer_next(p->lx);
        Token name = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        expect(p, TOK_LPAREN);
        Expr **args = NULL;
        size_t n = 0, cap = 0;
        if (!lexer_match(p->lx, TOK_RPAREN)) {
            do {
                args = grow_pending(p, args, n, &cap, sizeof(*args), 4);
                args[n++] = parse_expr(p);
            } while (lexer_match(p->lx, TOK_COMMA));
            expect(p, TOK_RPAREN);
        }
        expect(p, TOK_SEMI);
        Stmt *s = pending(p, stmt_spawn(token_str(name),args,n));
        stmt_set_focus(s, token_span(p,name)); return s;
    }
    case TOK_KW_SEND: {
        lexer_next(p->lx);
        Expr *target = parse_expr(p);
        expect(p, TOK_COMMA);
        Token tag_tok = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        expect(p, TOK_COMMA);
        bool move_val = lexer_match(p->lx, TOK_KW_MOVE);
        Expr *value = parse_expr(p);
        expect(p, TOK_SEMI);
        uint32_t tag_bits = 0;
        for (size_t i = 0; i < tag_tok.lexeme.len; i++) {
            tag_bits = tag_bits * UINT32_C(31) + (unsigned char)tag_tok.lexeme.data[i];
        }
        int32_t tag;
        memcpy(&tag, &tag_bits, sizeof(tag));
        return pending(p, stmt_send(target, tag, value, move_val));
    }
    case TOK_KW_YIELD: {
        lexer_next(p->lx);
        expect(p, TOK_SEMI);
        return pending(p, stmt_yield());
    }
    case TOK_KW_AWAIT: {
        lexer_next(p->lx);
        Expr *e = parse_expr(p);
        expect(p, TOK_SEMI);
        return pending(p, stmt_await(e));
    }
    case TOK_LBRACE: {
        Block *b = parse_block(p);
        return pending(p, stmt_block(b));
    }
    case TOK_IDENT: {
        Lexer saved = *p->lx;
        Token name = lexer_next(p->lx);
        Stmt *loan = parse_borrow_let(p, name);
        if (loan) {
            expect(p, TOK_SEMI);
            return loan;
        }
        TokenKind next = lexer_peek_kind(p->lx);
        if (next == TOK_EQ || next == TOK_PLUSEQ || next == TOK_MINUSEQ ||
            next == TOK_STAREQ || next == TOK_SLASHEQ || next == TOK_PERCENTEQ) {
            Stmt *s = parse_assign(p, name);
            expect(p, TOK_SEMI);
            return s;
        }
        if (next == TOK_STRING) free(p->lx->current.lexeme.data);
        *p->lx = saved;
        break;
    }
    default: break;
    }
    Expr *e = parse_expr(p);
    expect(p, TOK_SEMI);
    return pending(p, stmt_expr(e));
}

static Param *parse_params(Parser *p) {
    Param *head = NULL, *tail = NULL;
    if (lexer_match(p->lx, TOK_RPAREN)) return NULL;
    do {
        Token name = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        expect(p, TOK_COLON);
        ForgeType ty = parse_type(p);
        Param *param = pending(p, forge_calloc_array(1, sizeof(*param)));
        param->span = token_span(p,name);
        param->name = token_str(name);
        param->type = ty;
        if (!head) head = tail = param;
        else { tail->next = param; tail = param; }
    } while (lexer_match(p->lx, TOK_COMMA));
    expect(p, TOK_RPAREN);
    return head;
}

static FnDecl parse_fn_body(Parser *p, bool is_extern) {
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LPAREN);
    Param *params = parse_params(p);
    ForgeType ret = forge_type_void();
    if (lexer_match(p->lx, TOK_COLON)) ret = parse_type(p);
    FnDecl fn = { .name=token_str(name), .params=params, .ret_type=ret, .body=block_new(), .is_extern=is_extern, .span=token_span(p,name) };
    if (is_extern) {
        expect(p, TOK_SEMI);
    } else {
        Block *body = parse_block(p);
        fn.body = *body;
        release_pending(p, body);
    }
    return fn;
}

static FnDecl parse_fn(Parser *p) {
    expect(p, TOK_KW_FN);
    return parse_fn_body(p, false);
}

static FnDecl parse_extern_fn(Parser *p) {
    expect(p, TOK_KW_EXTERN);
    expect(p, TOK_KW_FN);
    return parse_fn_body(p, true);
}

static CoroDecl parse_coroutine(Parser *p) {
    expect(p, TOK_KW_COROUTINE);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LPAREN);
    Param *params = parse_params(p);
    Block *body = parse_block(p);
    CoroDecl coro = { token_str(name), params, *body };
    release_pending(p, body);
    (void)params;
    return coro;
}

static ProcessDecl parse_process(Parser *p) {
    expect(p, TOK_KW_PROCESS);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LBRACE);

    ProcessDecl proc = {0};
    proc.name = token_str(name);
    proc.body = block_new();

    CoroDecl *coros = NULL;
    size_t coro_count = 0, coro_cap = 0;

    while (lexer_peek_kind(p->lx) != TOK_RBRACE) {
        if (lexer_peek_kind(p->lx) == TOK_KW_COROUTINE) {
            coros = grow_pending(p, coros, coro_count, &coro_cap, sizeof(*coros), 4);
            coros[coro_count++] = parse_coroutine(p);
        } else if (lexer_match(p->lx, TOK_KW_ON)) {
            if (proc.has_receive) parser_error(p, "duplicate receive handler");
            expect(p, TOK_KW_RECEIVE);
            expect(p, TOK_LPAREN);
            Token param = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            expect(p, TOK_COLON);
            ForgeType ty = parse_type(p);
            expect(p, TOK_RPAREN);
            proc.has_receive = true;
            proc.receive_param.name = token_str(param);
            proc.receive_param.span = token_span(p, param);
            proc.receive_param.type = ty;
            proc.on_receive = parse_block(p);
        } else {
            parse_block_item(p, &proc.body);
        }
    }
    expect(p, TOK_RBRACE);
    proc.coros = coros;
    proc.coro_count = coro_count;
    return proc;
}

static SupervisorDecl parse_supervisor(Parser *p) {
    expect(p, TOK_KW_SUPERVISOR);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LBRACE);

    SupervisorDecl sup = {0};
    sup.name = token_str(name);
    sup.policy = SUP_RESTART_PROCESS;
    size_t child_capacity = 0;

    while (lexer_peek_kind(p->lx) != TOK_RBRACE) {
        if (lexer_match(p->lx, TOK_KW_RESTART)) {
            expect(p, TOK_COLON);
            Token pol = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            if (forge_str_eq(token_str(pol), forge_str("coro"))) sup.policy = SUP_RESTART_CORO;
            else if (forge_str_eq(token_str(pol), forge_str("all"))) sup.policy = SUP_RESTART_ALL;
            else sup.policy = SUP_RESTART_PROCESS;
            expect(p, TOK_SEMI);
        } else {
            Token child_tok = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            ForgeStr child = token_str(child_tok);
            sup.children = grow_pending(p, sup.children, sup.child_count,
                &child_capacity, sizeof(*sup.children), 8);
            sup.children[sup.child_count++] = child;
            expect(p, TOK_SEMI);
        }
    }
    expect(p, TOK_RBRACE);
    return sup;
}

static LibraryDecl parse_library(Parser *p) {
    expect(p, TOK_KW_LIBRARY);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LBRACE);

    LibraryDecl lib = {0};
    lib.name = token_str(name);
    lib.present = true;
    size_t import_capacity = 0, fn_capacity = 0;

    while (lexer_peek_kind(p->lx) != TOK_RBRACE) {
        if (lexer_match(p->lx, TOK_KW_IMPORT)) {
            Token mod = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            expect(p, TOK_SEMI);
            lib.imports = grow_pending(p, lib.imports, lib.import_count,
                &import_capacity, sizeof(*lib.imports), 8);
            lib.imports[lib.import_count++] = token_str(mod);
        } else if (lexer_match(p->lx, TOK_KW_EXPORT)) {
            expect(p, TOK_KW_FN);
            FnDecl fn = parse_fn_body(p, false);
            lib.functions = grow_pending(p, lib.functions, lib.fn_count,
                &fn_capacity, sizeof(*lib.functions), 8);
            lib.functions[lib.fn_count++] = fn;
        } else {
            parser_error(p, "expected import or export in library");
        }
    }
    expect(p, TOK_RBRACE);
    return lib;
}

static StructDecl parse_struct(Parser *p) {
    expect(p, TOK_KW_STRUCT);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LBRACE);

    StructDecl sd = { .name = token_str(name) };
    Field *tail = NULL;
    while (lexer_peek_kind(p->lx) != TOK_RBRACE) {
        Token field_name = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        expect(p, TOK_COLON);
        ForgeType ty = parse_type(p);
        expect(p, TOK_SEMI);
        Field *f = pending(p, forge_calloc_array(1, sizeof(*f)));
        f->name = token_str(field_name);
        f->type = ty;
        if (!sd.fields) sd.fields = tail = f;
        else { tail->next = f; tail = f; }
    }
    expect(p, TOK_RBRACE);
    return sd;
}

static EnumDecl parse_enum(Parser *p) {
    expect(p, TOK_KW_ENUM);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    expect(p, TOK_LBRACE);

    EnumDecl ed = { token_str(name), NULL };
    EnumVariant *tail = NULL;
    int64_t next_val = 0;
    while (lexer_peek_kind(p->lx) != TOK_RBRACE) {
        Token variant = lexer_peek(p->lx);
        expect(p, TOK_IDENT);
        int64_t val = next_val;
        if (lexer_match(p->lx, TOK_EQ)) {
            Token v = lexer_peek(p->lx);
            expect(p, TOK_INT);
            val = v.int_val;
        }
        uint64_t next_bits = (uint64_t)val + UINT64_C(1);
        memcpy(&next_val, &next_bits, sizeof(next_val));
        expect(p, TOK_SEMI);
        EnumVariant *ev = pending(p, forge_calloc_array(1, sizeof(*ev)));
        ev->name = token_str(variant);
        ev->value = val;
        if (!ed.variants) ed.variants = tail = ev;
        else { tail->next = ev; tail = ev; }
    }
    expect(p, TOK_RBRACE);
    return ed;
}

static NativeDecl parse_native(Parser *p) {
    expect(p, TOK_KW_NATIVE);
    Token name = lexer_peek(p->lx);
    expect(p, TOK_IDENT);
    Block *body = parse_block(p);
    NativeDecl nd = { token_str(name), *body };
    release_pending(p, body);
    return nd;
}

static void parse_declarations(Parser *p, Program *prog);

Program parse_program_named(Lexer *lx, const char *path) {
    SourceFile *source = forge_calloc_array(1,sizeof(*source));
    if (!source) forge_die("out of memory");
    source->path = forge_strdup(forge_str(path ? path : "<input>"));
    if (!source->path) forge_die("out of memory");
    source->text = lx->src; source->length = lx->len;
    lx->source = source;
    Program prog = {0};
    prog.source_files = malloc(sizeof(*prog.source_files));
    if (!prog.source_files) forge_die("out of memory");
    prog.source_files[0] = source; prog.source_count = 1;
    Parser parser = { .lx = lx };
    parse_declarations(&parser, &prog);
    free(parser.pending);
    lx->source = NULL;
    lx->recovery = NULL;
    return prog;
}

static void parse_declarations(Parser *p, Program *prog) {
    Lexer *lx = p->lx;
    jmp_buf recovery;
    lx->recovery = &recovery;
    if (setjmp(recovery)) {
        rollback(p, 0);
        p->expr_depth = p->stmt_depth = 0;
        synchronize(lx, true);
    }
    size_t path_import_capacity = prog->path_import_count, import_capacity = prog->import_count;
    size_t struct_capacity = prog->struct_count, enum_capacity = prog->enum_count, native_capacity = prog->native_count;
    size_t fn_capacity = prog->fn_count, process_capacity = prog->process_count, const_capacity = prog->const_count;
    size_t supervisor_capacity = prog->supervisor_count;

    for (;;) {
        p->count = 0; /* Program now owns the previous declaration. */
        Token t = lexer_peek(lx);
        if (t.kind == TOK_EOF) break;
        if (t.kind == TOK_KW_IMPORT) {
            lexer_next(p->lx);
            Token import_token = lexer_peek(p->lx);
            if (import_token.kind == TOK_STRING) {
                lexer_next(lx);
                pending(p, import_token.lexeme.data);
                expect(p, TOK_SEMI);
                prog->path_imports = reserve_declarations(prog->path_imports, prog->path_import_count,
                    &path_import_capacity, sizeof(*prog->path_imports));
                prog->path_imports[prog->path_import_count++] = token_str(import_token);
            } else {
                expect(p, TOK_IDENT);
                expect(p, TOK_SEMI);
                prog->imports = reserve_declarations(prog->imports, prog->import_count,
                    &import_capacity, sizeof(*prog->imports));
                prog->imports[prog->import_count++] = token_str(import_token);
            }
        } else if (t.kind == TOK_KW_LIBRARY) {
            if (prog->library.present) parser_error(p, "only one library per file");
            prog->library = parse_library(p);
        } else if (t.kind == TOK_KW_STRUCT) {
            prog->structs = reserve_declarations(prog->structs, prog->struct_count,
                &struct_capacity, sizeof(*prog->structs));
            prog->structs[prog->struct_count] = parse_struct(p);
            prog->struct_count++;
        } else if (t.kind == TOK_KW_ENUM) {
            prog->enums = reserve_declarations(prog->enums, prog->enum_count,
                &enum_capacity, sizeof(*prog->enums));
            prog->enums[prog->enum_count] = parse_enum(p);
            prog->enum_count++;
        } else if (t.kind == TOK_KW_NATIVE) {
            prog->natives = reserve_declarations(prog->natives, prog->native_count,
                &native_capacity, sizeof(*prog->natives));
            prog->natives[prog->native_count] = parse_native(p);
            prog->native_count++;
        } else if (t.kind == TOK_KW_EXTERN) {
            prog->functions = reserve_declarations(prog->functions, prog->fn_count,
                &fn_capacity, sizeof(*prog->functions));
            prog->functions[prog->fn_count] = parse_extern_fn(p);
            prog->fn_count++;
        } else if (t.kind == TOK_KW_PROCESS) {
            prog->processes = reserve_declarations(prog->processes, prog->process_count,
                &process_capacity, sizeof(*prog->processes));
            prog->processes[prog->process_count] = parse_process(p);
            prog->process_count++;
        } else if (t.kind == TOK_KW_CONST) {
            lexer_next(p->lx);
            Token name = lexer_peek(p->lx);
            expect(p, TOK_IDENT);
            expect(p, TOK_EQ);
            Expr *val = parse_expr(p);
            expect(p, TOK_SEMI);
            prog->consts = reserve_declarations(prog->consts, prog->const_count,
                &const_capacity, sizeof(*prog->consts));
            prog->consts[prog->const_count++] = (ConstDecl){ token_str(name), val };
        } else if (t.kind == TOK_KW_FN) {
            prog->functions = reserve_declarations(prog->functions, prog->fn_count,
                &fn_capacity, sizeof(*prog->functions));
            prog->functions[prog->fn_count] = parse_fn(p);
            prog->fn_count++;
        } else if (t.kind == TOK_KW_SUPERVISOR) {
            prog->supervisors = reserve_declarations(prog->supervisors, prog->supervisor_count,
                &supervisor_capacity, sizeof(*prog->supervisors));
            prog->supervisors[prog->supervisor_count] = parse_supervisor(p);
            prog->supervisor_count++;
        } else {
            parser_error(p, "expected top-level declaration");
        }
    }
    lx->recovery = NULL;
}

Program parse_program(Lexer *lx) { return parse_program_named(lx,"<input>"); }
