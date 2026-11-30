#ifndef FORGE_CORO_RECV_H
#define FORGE_CORO_RECV_H

#include "ast.h"

/* Split expression receives in the worker-executed suffix of a coroutine.
 * Returns the first worker statement after inserting its receive preludes. */
Stmt *forge_lower_coro_receives(Block *body, Stmt *first);
bool forge_expr_receives(Expr *expr);

#endif
