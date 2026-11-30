#include "coro_recv.h"
#include <stdio.h>

static Block lower_expr(Expr **value, size_t *sequence);

/* The identifiers borrow bytes from their declaring AST node. '!' cannot be
 * spelled in a Forge binding. Native codegen assigns its normal numeric slot. */
static Expr *save(Block *out, Expr *value, ForgeType type, size_t *sequence) {
    struct { Stmt decl; char name[48]; } *tmp = forge_calloc_array(1, sizeof(*tmp));
    snprintf(tmp->name, sizeof(tmp->name), "!recv%zu", (*sequence)++);
    ForgeStr name = forge_str(tmp->name);
    tmp->decl.kind = STMT_LET;
    tmp->decl.as.let.name = name;
    tmp->decl.as.let.type = type;
    tmp->decl.as.let.init = value;
    block_append(out, &tmp->decl);
    Expr *ref = expr_ident(name);
    ref->type = type;
    return ref;
}

static void append_block(Block *out, Block items) {
    if (items.first) {
        block_append(out, items.first);
        out->last = items.last;
    }
}

static Block *new_block(Block items) {
    Block *block = forge_calloc_array(1, sizeof(*block));
    *block = items;
    return block;
}

static bool simple_value(Expr *e) {
    return e->kind == EXPR_INT || e->kind == EXPR_FLOAT || e->kind == EXPR_BOOL ||
           e->kind == EXPR_STRING || e->kind == EXPR_IDENT;
}

/* Native ordinary operands are unsequenced. Evaluate visible typed effects
 * before a later wait. Opaque binary-library results retain C's actual type
 * and are consumed directly by the surrounding expression. */
static void before_wait(Block *out, Expr **value, size_t *sequence) {
    Expr *e = *value;
    if (!simple_value(e) && e->type.kind >= TY_INT && e->type.kind <= TY_STRUCT)
        *value = save(out, e, e->type, sequence);
}

static Block lower_args(Expr **args, size_t count, size_t *sequence) {
    Block suffix = {0};
    for (size_t i = count; i-- > 0;) {
        Block prefix = lower_expr(&args[i], sequence);
        if (suffix.first) before_wait(&prefix, &args[i], sequence);
        append_block(&prefix, suffix);
        suffix = prefix;
    }
    return suffix;
}

static Block lower_pair(Expr **left, Expr **right, size_t *sequence) {
    Block out = lower_expr(left, sequence);
    Block rhs = lower_expr(right, sequence);
    if (rhs.first) before_wait(&out, left, sequence);
    append_block(&out, rhs);
    return out;
}

static Block lower_expr(Expr **value, size_t *sequence) {
    Block out = {0};
    Expr *e = *value;
    if (!e) return out;
    switch (e->kind) {
    case EXPR_RECV:
        *value = save(&out, e, e->type, sequence);
        break;
    case EXPR_BINARY: {
        BinOp op = e->as.binary.op;
        if (op != BIN_AND && op != BIN_OR)
            return lower_pair(&e->as.binary.left, &e->as.binary.right, sequence);
        out = lower_expr(&e->as.binary.left, sequence);
        Block rhs = lower_expr(&e->as.binary.right, sequence);
        if (rhs.first) {
            /* The skipped operand contributes false to && or true to ||. */
            Expr *result = save(&out, expr_bool(op == BIN_OR), forge_type_bool(), sequence);
            block_append(&rhs, stmt_assign(result->as.ident,
                expr_binary(BIN_NE, e->as.binary.right, expr_int(0))));
            Block *branch = new_block(rhs);
            block_append(&out, stmt_if(e->as.binary.left,
                op == BIN_AND ? branch : new_block((Block){0}), op == BIN_OR ? branch : NULL));
            free(e);
            *value = result;
        }
        break;
    }
    case EXPR_CALL:
        return lower_args(e->as.call.args, e->as.call.arg_count, sequence);
    case EXPR_QUAL_CALL:
        return lower_args(e->as.qual_call.args, e->as.qual_call.arg_count, sequence);
    case EXPR_INDEX:
        return lower_pair(&e->as.index.base, &e->as.index.index, sequence);
    case EXPR_FIELD:
        return lower_expr(&e->as.field.base, sequence);
    case EXPR_MOVE:
        return lower_expr(&e->as.move_expr, sequence);
    default: break;
    }
    return out;
}

bool forge_expr_receives(Expr *e) {
    if (!e) return false;
    Expr **args;
    size_t count;
    switch (e->kind) {
    case EXPR_RECV: return true;
    case EXPR_BINARY: return forge_expr_receives(e->as.binary.left) || forge_expr_receives(e->as.binary.right);
    case EXPR_INDEX: return forge_expr_receives(e->as.index.base) || forge_expr_receives(e->as.index.index);
    case EXPR_FIELD: return forge_expr_receives(e->as.field.base);
    case EXPR_MOVE: return forge_expr_receives(e->as.move_expr);
    case EXPR_CALL: args = e->as.call.args; count = e->as.call.arg_count; break;
    case EXPR_QUAL_CALL: args = e->as.qual_call.args; count = e->as.qual_call.arg_count; break;
    default: return false;
    }
    for (size_t i = 0; i < count; i++) if (forge_expr_receives(args[i])) return true;
    return false;
}

static Block lower_statements(Stmt *s, size_t *sequence);

static void lower_block(Block *b, size_t *sequence) {
    if (!b) return;
    Block result = lower_statements(b->first, sequence);
    b->first = result.first;
    b->last = result.last;
}

static void lower_condition(Expr **condition, Block *body, size_t *sequence) {
    Block before = lower_expr(condition, sequence);
    if (!before.first) return;
    Block leave = {0};
    block_append(&leave, stmt_break());
    block_append(&before, stmt_if(*condition, new_block((Block){0}), new_block(leave)));
    append_block(&before, *body);
    body->first = before.first;
    body->last = before.last;
    *condition = expr_bool(true);
}

static Block lower_statement(Stmt *s, size_t *sequence) {
    Block out = {0};
    Expr **value = NULL;
    switch (s->kind) {
    case STMT_LET: value = &s->as.let.init; break;
    case STMT_ASSIGN: value = &s->as.assign.value; break;
    case STMT_RETURN: value = &s->as.ret; break;
    case STMT_EXPR: {
        Expr *e = s->as.expr;
        if (e && e->kind == EXPR_CALL && forge_str_eq(e->as.call.name, forge_str("println"))
            && forge_expr_receives(e)) {
            /* println publishes each argument before evaluating the next. */
            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                Expr **arg = forge_calloc_array(1, sizeof(*arg));
                *arg = e->as.call.args[i];
                append_block(&out, lower_expr(arg, sequence));
                block_append(&out, stmt_expr(expr_call(forge_str("!print_arg"), arg, 1)));
            }
            free(e->as.call.args);
            e->as.call.args = NULL;
            e->as.call.arg_count = 0;
        } else value = &s->as.expr;
        break;
    }
    case STMT_IF:
        out = lower_expr(&s->as.if_stmt.cond, sequence);
        lower_block(s->as.if_stmt.then_br, sequence);
        lower_block(s->as.if_stmt.else_br, sequence);
        break;
    case STMT_WHILE:
        lower_block(s->as.while_stmt.body, sequence);
        lower_condition(&s->as.while_stmt.cond, s->as.while_stmt.body, sequence);
        break;
    case STMT_FOR:
        s->as.for_stmt.init = lower_statements(s->as.for_stmt.init, sequence).first;
        lower_block(s->as.for_stmt.body, sequence);
        lower_condition(&s->as.for_stmt.cond, s->as.for_stmt.body, sequence);
        s->as.for_stmt.step = lower_statements(s->as.for_stmt.step, sequence).first;
        break;
    case STMT_BLOCK: lower_block(s->as.block, sequence); break;
    case STMT_MATCH:
        out = lower_expr(&s->as.match_stmt.scrutinee, sequence);
        for (MatchArm *a = s->as.match_stmt.arms; a; a = a->next) lower_block(a->body, sequence);
        break;
    case STMT_AWAIT: out = lower_expr(&s->as.await_expr, sequence); break;
    case STMT_SEND: out = lower_pair(&s->as.send.target, &s->as.send.value, sequence); break;
    case STMT_SPAWN: out = lower_args(s->as.spawn.args, s->as.spawn.arg_count, sequence); break;
    default: break;
    }
    if (value && *value && (*value)->kind != EXPR_RECV) out = lower_expr(value, sequence);
    return out;
}

static Block lower_statements(Stmt *s, size_t *sequence) {
    Block result = {0};
    while (s) {
        Stmt *next = s->next;
        s->next = NULL;
        append_block(&result, lower_statement(s, sequence));
        block_append(&result, s);
        s = next;
    }
    return result;
}

Stmt *forge_lower_coro_receives(Block *body, Stmt *first) {
    if (!first) return NULL;
    Stmt **tail = &body->first;
    while (*tail != first) tail = &(*tail)->next;
    size_t sequence = 0;
    Block lowered = lower_statements(first, &sequence);
    *tail = lowered.first;
    body->last = lowered.last;
    return lowered.first;
}
