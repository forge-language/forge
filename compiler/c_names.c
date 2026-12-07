/* Native C identifier escaping.
 *
 * Forge identifiers are emitted into C mostly verbatim so generated code stays
 * readable. A Forge name can still be a C keyword (`double`), a predefined or
 * header macro (`NULL`, `linux`), a type name (`int64_t`), a libc function the
 * generated translation unit already declares (`div`, `abs`, `exit`) or part of
 * the runtime's reserved namespace (`fr_*`, `__*`). Such programs used to fail
 * in the C compiler with diagnostics pointing at generated code.
 *
 * Rust and Go solve this by mangling every symbol; the JavaScript backend here
 * prefixes every name. The native backend keeps ordinary names unchanged (tests,
 * debuggers and users read them) and rewrites only reserved names by prefixing
 * `fgu_`. Names that already start with `fgu_` are reserved too, so the mapping
 * is injective: an escaped name can never equal an unescaped Forge name.
 *
 * ABI-visible names are not rewritten: extern functions, library exports and
 * file-module functions (whose C symbols are already mangled), plus enum names
 * whose constants are derived from them. */
#include "c_names.h"
#include "mod_registry.h"

static const char *const reserved_names[] = {
    /* Sorted (strcmp order) for bsearch. */
    "BUFSIZ", "CHAR_BIT", "EOF", "EXIT_FAILURE", "EXIT_SUCCESS", "FILE",
    "INT16_MAX", "INT16_MIN", "INT32_MAX", "INT32_MIN", "INT64_C", "INT64_MAX",
    "INT64_MIN", "INT8_MAX", "INT8_MIN", "INTPTR_MAX", "INTPTR_MIN", "INT_MAX",
    "INT_MIN", "LLONG_MAX", "LLONG_MIN", "LONG_MAX", "LONG_MIN", "NULL", "PATH_MAX",
    "RAND_MAX", "SEEK_CUR", "SEEK_END", "SEEK_SET", "SIZE_MAX", "UINT16_MAX",
    "UINT32_MAX", "UINT64_C", "UINT64_MAX", "UINT8_MAX", "UINTPTR_MAX", "UINT_MAX",
    "abort", "abs", "accept", "access", "alignas", "alignof", "asm", "assert",
    "atexit", "atof", "atoi", "atol", "atoll", "auto", "bind", "bool", "break",
    "bsearch", "calloc", "case", "char", "chdir", "clearerr", "clock", "close",
    "complex", "connect", "const", "constexpr", "continue", "default", "div",
    "do", "double", "dup", "dup2", "else", "enum", "errno", "execv", "execvp",
    "exit", "extern", "false", "fclose", "fdopen", "feof", "ferror", "fflush",
    "fgetc", "fgets", "fileno", "float", "fopen", "for", "fork", "fprintf",
    "fputc", "fputs", "fread", "free", "freopen", "fscanf", "fseek", "ftell",
    "fwrite", "getc", "getchar", "getcwd", "getenv", "getpid", "gets", "goto",
    "i386", "if", "imaxabs", "imaxdiv", "index", "inline", "int", "int16_t",
    "int32_t", "int64_t", "int8_t", "intmax_t", "intptr_t", "isalnum", "isalpha",
    "isatty", "isdigit", "isspace", "kill", "labs", "ldiv", "linux", "listen",
    "llabs", "lldiv", "long", "lseek", "main", "malloc", "memchr", "memcmp",
    "memcpy", "memmove", "memset", "noreturn", "nullptr", "offsetof", "open",
    "perror", "pipe", "poll", "printf", "ptrdiff_t", "putc", "putchar", "puts",
    "qsort", "raise", "rand", "read", "realloc", "recv", "register", "remove",
    "rename", "restrict", "return", "rewind", "rindex", "rmdir", "scanf", "select",
    "send", "setenv", "short", "signal", "signed", "size_t", "sizeof", "sleep",
    "snprintf", "socket", "sprintf", "srand", "sscanf", "ssize_t", "static",
    "static_assert", "stderr", "stdin", "stdout", "strcat", "strchr", "strcmp",
    "strcpy", "strdup", "strerror", "strlen", "strncat", "strncmp", "strncpy",
    "strndup", "strrchr", "strstr", "strtod", "strtok", "strtol", "strtoll",
    "strtoul", "strtoull", "struct", "switch", "system", "thread_local", "time",
    "tmpfile", "tolower", "toupper", "true", "typedef", "typeof", "typeof_unqual",
    "uint16_t", "uint32_t", "uint64_t", "uint8_t", "uintmax_t", "uintptr_t",
    "ungetc", "union", "unix", "unlink", "unsigned", "usleep", "va_arg", "va_end",
    "va_list", "va_start", "void", "volatile", "wait", "waitpid", "while", "write",
};

static int cmp_name(const void *key, const void *item) {
    const ForgeStr *name = (const ForgeStr *)key;
    const char *candidate = *(const char *const *)item;
    size_t clen = strlen(candidate);
    size_t n = name->len < clen ? name->len : clen;
    int c = memcmp(name->data, candidate, n);
    if (c) return c;
    return name->len < clen ? -1 : name->len > clen;
}

static bool has_prefix(ForgeStr name, const char *prefix) {
    size_t n = strlen(prefix);
    return name.len >= n && memcmp(name.data, prefix, n) == 0;
}

bool forge_c_name_reserved(ForgeStr name) {
    if (!name.data || name.len == 0) return false;
    if (name.data[0] == '_' || has_prefix(name, "fgu_") || has_prefix(name, "fr_") ||
        has_prefix(name, "FR_") || has_prefix(name, "forge_") || has_prefix(name, "FORGE_"))
        return true;
    return bsearch(&name, reserved_names, sizeof(reserved_names) / sizeof(reserved_names[0]),
                   sizeof(reserved_names[0]), cmp_name) != NULL;
}

typedef struct {
    Program *prog;
    char **owned;
    size_t owned_count, owned_cap;
} Escaper;

static bool name_in_fns(ForgeStr name, FnDecl *fns, size_t count, bool externs_only) {
    for (size_t i = 0; i < count; i++)
        if ((!externs_only || fns[i].is_extern) && forge_str_eq(fns[i].name, name)) return true;
    return false;
}

/* Names whose C spelling is part of an ABI or derived elsewhere. */
static bool abi_name(Escaper *es, ForgeStr name) {
    Program *p = es->prog;
    if (name_in_fns(name, p->functions, p->fn_count, true)) return true;
    if (p->library.present && name_in_fns(name, p->library.functions, p->library.fn_count, false))
        return true;
    for (size_t i = 0; i < p->module_count; i++)
        if (name_in_fns(name, p->modules[i].functions, p->modules[i].fn_count, false)) return true;
    for (size_t i = 0; i < p->enum_count; i++)
        if (forge_str_eq(p->enums[i].name, name)) return true;
    return false;
}

static void escape(Escaper *es, ForgeStr *name) {
    if (!forge_c_name_reserved(*name) || abi_name(es, *name)) return;
    if (name->len > SIZE_MAX - 5) forge_die("identifier too long");
    char *data = (char *)malloc(name->len + 5);
    if (!data) forge_die("out of memory");
    memcpy(data, "fgu_", 4);
    memcpy(data + 4, name->data, name->len);
    data[name->len + 4] = '\0';
    es->owned = (char **)forge_array_reserve(es->owned, es->owned_count, &es->owned_cap,
                                             sizeof(*es->owned), 16);
    es->owned[es->owned_count++] = data;
    name->data = data;
    name->len += 4;
}

static bool user_fn(Escaper *es, ForgeStr name) {
    Program *p = es->prog;
    for (size_t i = 0; i < p->fn_count; i++)
        if (!p->functions[i].is_extern && forge_str_eq(p->functions[i].name, name)) return true;
    return false;
}

static void escape_type(Escaper *es, ForgeType *ty) {
    if (ty->kind == TY_STRUCT) escape(es, &ty->struct_name);
}

static bool enum_name(Escaper *es, ForgeStr name) {
    for (size_t i = 0; i < es->prog->enum_count; i++)
        if (forge_str_eq(es->prog->enums[i].name, name)) return true;
    return false;
}

static void escape_expr(Escaper *es, Expr *e);
static void escape_block(Escaper *es, Block *b);

static void escape_args(Escaper *es, Expr **args, size_t count) {
    for (size_t i = 0; i < count; i++) escape_expr(es, args[i]);
}

static void escape_expr(Escaper *es, Expr *e) {
    if (!e) return;
    escape_type(es, &e->type);
    switch (e->kind) {
    case EXPR_IDENT:
        escape(es, &e->as.ident);
        break;
    case EXPR_BINARY:
        escape_expr(es, e->as.binary.left);
        escape_expr(es, e->as.binary.right);
        break;
    case EXPR_CALL:
        /* Only calls bound to a user function are renamed; standard builtins
         * and externs keep their spelling. */
        if (user_fn(es, e->as.call.name) &&
            !forge_std_c_name(e->as.call.name, es->prog->imports, es->prog->import_count))
            escape(es, &e->as.call.name);
        escape_args(es, e->as.call.args, e->as.call.arg_count);
        break;
    case EXPR_QUAL_CALL:
        escape_args(es, e->as.qual_call.args, e->as.qual_call.arg_count);
        break;
    case EXPR_INDEX:
        escape_expr(es, e->as.index.base);
        escape_expr(es, e->as.index.index);
        break;
    case EXPR_FIELD: {
        Expr *base = e->as.field.base;
        bool enum_access = base && base->kind == EXPR_IDENT && enum_name(es, base->as.ident);
        escape_expr(es, base);
        if (!enum_access) escape(es, &e->as.field.field);
        break;
    }
    case EXPR_MOVE:
        escape_expr(es, e->as.move_expr);
        break;
    default:
        break;
    }
}

static void escape_stmt(Escaper *es, Stmt *s) {
    switch (s->kind) {
    case STMT_LET:
        escape(es, &s->as.let.name);
        escape_type(es, &s->as.let.type);
        escape_expr(es, s->as.let.init);
        break;
    case STMT_EXPR: escape_expr(es, s->as.expr); break;
    case STMT_RETURN: escape_expr(es, s->as.ret); break;
    case STMT_IF:
        escape_expr(es, s->as.if_stmt.cond);
        escape_block(es, s->as.if_stmt.then_br);
        escape_block(es, s->as.if_stmt.else_br);
        break;
    case STMT_WHILE:
        escape_expr(es, s->as.while_stmt.cond);
        escape_block(es, s->as.while_stmt.body);
        break;
    case STMT_FOR:
        if (s->as.for_stmt.init) escape_stmt(es, s->as.for_stmt.init);
        escape_expr(es, s->as.for_stmt.cond);
        if (s->as.for_stmt.step) escape_stmt(es, s->as.for_stmt.step);
        escape_block(es, s->as.for_stmt.body);
        break;
    case STMT_SPAWN: escape_args(es, s->as.spawn.args, s->as.spawn.arg_count); break;
    case STMT_SEND:
        escape_expr(es, s->as.send.target);
        escape_expr(es, s->as.send.value);
        break;
    case STMT_ASSIGN:
        escape(es, &s->as.assign.name);
        escape_expr(es, s->as.assign.value);
        break;
    case STMT_BLOCK: escape_block(es, s->as.block); break;
    case STMT_AWAIT: escape_expr(es, s->as.await_expr); break;
    case STMT_MATCH:
        escape_expr(es, s->as.match_stmt.scrutinee);
        for (MatchArm *arm = s->as.match_stmt.arms; arm; arm = arm->next)
            escape_block(es, arm->body);
        break;
    default:
        break;
    }
}

static void escape_block(Escaper *es, Block *b) {
    if (!b) return;
    for (Stmt *s = b->first; s; s = s->next) escape_stmt(es, s);
}

static void escape_params(Escaper *es, Param *p) {
    for (; p; p = p->next) {
        escape(es, &p->name);
        escape_type(es, &p->type);
    }
}

static void escape_fn_body(Escaper *es, FnDecl *fn) {
    escape_params(es, fn->params);
    escape_type(es, &fn->ret_type);
    escape_block(es, &fn->body);
}

/* Coroutine locals live in one flat state struct, so a nested `let` that
 * reuses a name would alias the outer binding's member (or clash in type with
 * a sibling block's). Give every repeated declaration in a coroutine its own
 * member, resolving uses lexically: `fgu_s<N>_<name>` cannot be produced by
 * escape(), whose reserved inputs never start with `s<digit>`. */
typedef struct { ForgeStr from, to; } Binding;
typedef struct {
    Escaper *es;
    Binding *bindings;
    size_t count, capacity;
    ForgeStr *seen;
    size_t seen_count, seen_capacity;
    unsigned serial;
} Alpha;

static ForgeStr *alpha_lookup(Alpha *a, ForgeStr name) {
    for (size_t i = a->count; i-- > 0;)
        if (forge_str_eq(a->bindings[i].from, name)) return &a->bindings[i].to;
    return NULL;
}

static void alpha_use(Alpha *a, ForgeStr *name) {
    ForgeStr *to = alpha_lookup(a, *name);
    if (to) *name = *to;
}

static void alpha_bind(Alpha *a, ForgeStr *name) {
    bool repeated = false;
    for (size_t i = 0; i < a->seen_count; i++)
        if (forge_str_eq(a->seen[i], *name)) repeated = true;
    ForgeStr from = *name;
    if (repeated) {
        char prefix[32];
        int n = snprintf(prefix, sizeof(prefix), "fgu_s%u_", ++a->serial);
        if (n < 0 || name->len > SIZE_MAX - (size_t)n - 1) forge_die("identifier too long");
        char *data = (char *)malloc((size_t)n + name->len + 1);
        if (!data) forge_die("out of memory");
        memcpy(data, prefix, (size_t)n);
        memcpy(data + n, name->data, name->len);
        data[(size_t)n + name->len] = '\0';
        Escaper *es = a->es;
        es->owned = (char **)forge_array_reserve(es->owned, es->owned_count, &es->owned_cap,
                                                 sizeof(*es->owned), 16);
        es->owned[es->owned_count++] = data;
        name->data = data;
        name->len += (size_t)n;
    } else {
        a->seen = (ForgeStr *)forge_array_reserve(a->seen, a->seen_count, &a->seen_capacity,
                                                  sizeof(*a->seen), 16);
        a->seen[a->seen_count++] = from;
    }
    a->bindings = (Binding *)forge_array_reserve(a->bindings, a->count, &a->capacity,
                                                 sizeof(*a->bindings), 16);
    a->bindings[a->count++] = (Binding){ from, *name };
}

static void alpha_expr(Alpha *a, Expr *e) {
    if (!e) return;
    switch (e->kind) {
    case EXPR_IDENT: alpha_use(a, &e->as.ident); break;
    case EXPR_BINARY: alpha_expr(a, e->as.binary.left); alpha_expr(a, e->as.binary.right); break;
    case EXPR_CALL:
        for (size_t i = 0; i < e->as.call.arg_count; i++) alpha_expr(a, e->as.call.args[i]);
        break;
    case EXPR_QUAL_CALL:
        for (size_t i = 0; i < e->as.qual_call.arg_count; i++) alpha_expr(a, e->as.qual_call.args[i]);
        break;
    case EXPR_INDEX: alpha_expr(a, e->as.index.base); alpha_expr(a, e->as.index.index); break;
    case EXPR_FIELD: alpha_expr(a, e->as.field.base); break;
    case EXPR_MOVE: alpha_expr(a, e->as.move_expr); break;
    default: break;
    }
}

static void alpha_block(Alpha *a, Block *b);

static void alpha_stmt(Alpha *a, Stmt *s) {
    switch (s->kind) {
    case STMT_LET:
        alpha_expr(a, s->as.let.init);
        alpha_bind(a, &s->as.let.name);
        break;
    case STMT_EXPR: alpha_expr(a, s->as.expr); break;
    case STMT_RETURN: alpha_expr(a, s->as.ret); break;
    case STMT_IF:
        alpha_expr(a, s->as.if_stmt.cond);
        alpha_block(a, s->as.if_stmt.then_br);
        alpha_block(a, s->as.if_stmt.else_br);
        break;
    case STMT_WHILE:
        alpha_expr(a, s->as.while_stmt.cond);
        alpha_block(a, s->as.while_stmt.body);
        break;
    case STMT_FOR: {
        size_t mark = a->count;
        if (s->as.for_stmt.init) alpha_stmt(a, s->as.for_stmt.init);
        alpha_expr(a, s->as.for_stmt.cond);
        alpha_block(a, s->as.for_stmt.body);
        if (s->as.for_stmt.step) alpha_stmt(a, s->as.for_stmt.step);
        a->count = mark;
        break;
    }
    case STMT_SPAWN:
        for (size_t i = 0; i < s->as.spawn.arg_count; i++) alpha_expr(a, s->as.spawn.args[i]);
        break;
    case STMT_SEND: alpha_expr(a, s->as.send.target); alpha_expr(a, s->as.send.value); break;
    case STMT_ASSIGN:
        alpha_expr(a, s->as.assign.value);
        alpha_use(a, &s->as.assign.name);
        break;
    case STMT_BLOCK: alpha_block(a, s->as.block); break;
    case STMT_AWAIT: alpha_expr(a, s->as.await_expr); break;
    case STMT_MATCH:
        alpha_expr(a, s->as.match_stmt.scrutinee);
        for (MatchArm *arm = s->as.match_stmt.arms; arm; arm = arm->next) alpha_block(a, arm->body);
        break;
    default: break;
    }
}

static void alpha_block(Alpha *a, Block *b) {
    if (!b) return;
    size_t mark = a->count;
    for (Stmt *s = b->first; s; s = s->next) alpha_stmt(a, s);
    a->count = mark;
}

static void alpha_coroutine(Escaper *es, CoroDecl *coro) {
    Alpha a = { .es = es };
    for (Param *p = coro->params; p; p = p->next) alpha_bind(&a, &p->name);
    alpha_block(&a, &coro->body);
    free(a.bindings);
    free(a.seen);
}

ForgeCNames forge_escape_c_names(Program *prog) {
    Escaper es = { .prog = prog };
    /* Bodies first: call/ident rewriting consults the original decl names. */
    for (size_t i = 0; i < prog->fn_count; i++) escape_fn_body(&es, &prog->functions[i]);
    if (prog->library.present)
        for (size_t i = 0; i < prog->library.fn_count; i++)
            escape_fn_body(&es, &prog->library.functions[i]);
    for (size_t i = 0; i < prog->module_count; i++)
        for (size_t j = 0; j < prog->modules[i].fn_count; j++)
            escape_fn_body(&es, &prog->modules[i].functions[j]);
    for (size_t i = 0; i < prog->native_count; i++) escape_block(&es, &prog->natives[i].body);
    for (size_t i = 0; i < prog->process_count; i++) {
        ProcessDecl *pd = &prog->processes[i];
        escape_block(&es, &pd->body);
        for (size_t j = 0; j < pd->coro_count; j++) {
            escape_params(&es, pd->coros[j].params);
            escape_block(&es, &pd->coros[j].body);
        }
        if (pd->has_receive) {
            escape(&es, &pd->receive_param.name);
            escape_type(&es, &pd->receive_param.type);
            escape_block(&es, pd->on_receive);
        }
    }
    for (size_t i = 0; i < prog->struct_count; i++) {
        for (Field *f = prog->structs[i].fields; f; f = f->next) {
            escape(&es, &f->name);
            escape_type(&es, &f->type);
        }
    }
    for (size_t i = 0; i < prog->const_count; i++) {
        escape(&es, &prog->consts[i].name);
        escape_expr(&es, prog->consts[i].value);
    }
    /* Declaration names last, once every use has been matched. */
    for (size_t i = 0; i < prog->process_count; i++)
        for (size_t j = 0; j < prog->processes[i].coro_count; j++)
            alpha_coroutine(&es, &prog->processes[i].coros[j]);
    for (size_t i = 0; i < prog->struct_count; i++) escape(&es, &prog->structs[i].name);
    for (size_t i = 0; i < prog->fn_count; i++)
        if (!prog->functions[i].is_extern) escape(&es, &prog->functions[i].name);
    ForgeCNames names = { es.owned, es.owned_count };
    return names;
}

void forge_c_names_free(ForgeCNames *names) {
    for (size_t i = 0; i < names->count; i++) free(names->data[i]);
    free(names->data);
    names->data = NULL;
    names->count = 0;
}
