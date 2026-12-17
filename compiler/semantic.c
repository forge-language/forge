#include "semantic.h"
#include <errno.h>
#include "mod_registry.h"
#include "function_index.h"
#include "const_index.h"
#include "local_index.h"

/* Unknown is deliberately distinct from every language type: imported binary
 * APIs do not expose a typed Forge AST. Never guess signatures from names. */
#define UNKNOWN ((ForgeTypeKind)-1)
#define FUNCTION_REFERENCE ((ForgeTypeKind)-2)
/* Zero means unavailable. A positive rank is one plus the deepest enclosing
 * loop in which every path wrote this binding. Joins take the minimum. */
typedef uint16_t InitRank;
typedef struct {
    ForgeStr name;
    ForgeType type;
    uint32_t decl_id;
    bool owned;
    bool released; /* Selects the diagnostic for an unavailable resource. */
    bool unowned;  /* Inside a branch that proved the allocation failed. */
    ForgeResource resource; /* Kind of an owned handle, RESOURCE_NONE otherwise. */
    uint32_t shared; /* Active loan count for owners, one-based loan index for views. */
} Local;
typedef struct { size_t owner, view; } SharedLoan;
typedef struct {
    ForgeType type;
    uint32_t expansion;
    size_t epoch;
    unsigned height; /* Zero while visiting the initializer. */
} CheckedConstant;
_Static_assert(offsetof(Local, name) == 0, "local index requires a leading name");
_Static_assert(offsetof(StructDecl, name) == 0, "record index requires a leading name");
typedef struct LoopFlow {
    struct LoopFlow *parent;
    size_t locals;
    InitRank *breaks, *continues;
    Expr **entry_reads;
} LoopFlow;
typedef struct {
    Program *program;
    ForgeStr module;
    ProcessDecl *process;
    Local *locals;
    InitRank *initialized;
    size_t count, capacity, init_capacity, scope_start;
    ForgeLocalIndex local_index;
    ForgeLocalIndex record_index;
    enum RecordState { RECORD_UNCHECKED, RECORD_VISITING, RECORD_VALUE } *record_states;
    SharedLoan *loans;
    size_t loan_count, loan_capacity;
    ForgeType result;
    unsigned loops, depth;
    uint32_t coroutine_group;
    bool reachable, library_body;
    uint32_t expansion, last_decl;
    CheckedConstant *checked_constants;
    size_t const_epoch;
    unsigned const_peak;
    LoopFlow *loop;
    ForgeConstIndex constants;
    ForgeFunctionIndex functions, library_functions;
    ForgeFunctionIndex *module_functions;
    ForgeStr last_module;
    ForgeFunctionIndex *last_module_functions;
    ForgeStdLookup program_std, library_std;
} Check;

static void error_at(SourceSpan span, ForgeStr name, const char *reason) {
    size_t reason_len = strlen(reason);
    if (reason_len > SIZE_MAX - 64 || name.len > SIZE_MAX - reason_len - 64)
        forge_die("semantic diagnostic too large");
    size_t cap = name.len + reason_len + 32;
    char *message = malloc(cap), *legacy = malloc(cap + 32);
    if (!message || !legacy) forge_die("out of memory");
    snprintf(message,cap,"%s '%.*s'",reason,(int)name.len,name.data);
    snprintf(legacy,cap+32,"forge: semantic: %s",message);
    forge_source_diagnostic(span,"semantic",message,legacy);
    free(message); free(legacy);
    if (!forge_diagnostic_count()) exit(1);
}
#define TY_ERROR ((ForgeTypeKind)-3)
static ForgeType invalid(void) { return (ForgeType){ .kind = TY_ERROR }; }

/* Report once and leave the current check before using invalid operands. */
#define reject(name, reason, result) do { error(name, reason); return result; } while (0)
#define error(name, reason) error_at(location, name, reason)
static ForgeType unknown(void) { ForgeType t = { .kind = UNKNOWN }; return t; }
static bool numeric(ForgeType t) {
    return t.kind == TY_INT || t.kind == TY_FLOAT;
}
static bool compatible(ForgeType to, ForgeType from) {
    if (to.kind == TY_ERROR || from.kind == TY_ERROR) return false;
    if (to.kind == FUNCTION_REFERENCE || from.kind == FUNCTION_REFERENCE) return false;
    if (to.kind == TY_FLOAT && numeric(from)) return true;
    return to.kind == from.kind &&
        (to.kind != TY_STRUCT || forge_str_eq(to.struct_name, from.struct_name));
}
static void require(ForgeType to, ForgeType from, ForgeStr name, SourceSpan location) {
    if (to.kind == TY_ERROR || from.kind == TY_ERROR) return;
    if (!compatible(to, from)) error(name, "type mismatch for");
}
static Local *local(Check *c, ForgeStr name) {
    /* Borrow only until the next declare(): expression checking never declares
     * bindings. The index itself never retains this reallocatable pointer. */
    size_t i = forge_local_find(&c->local_index, c->locals, c->count, sizeof(*c->locals), name);
    return i == SIZE_MAX ? NULL : &c->locals[i];
}
static const char *unavailable(const Local *l) {
    return l->released ? "use of released resource" : l->owned ? "use of moved owned value" : "uninitialized value";
}
static const ForgeStdFn *std_function(Check *c, Expr *e) {
    if (!e || e->kind != EXPR_CALL) return NULL;
    const ForgeStdFn *f = forge_std_lookup(&c->program_std, e->as.call.name);
    if (!f && c->program->library.present) f = forge_std_lookup(&c->library_std, e->as.call.name);
    return f;
}
/* Allocation provenance comes from the effect manifest, never from `own`. */
static ForgeResource allocation(Check *c, Expr *e) {
    const ForgeStdFn *f = std_function(c, e);
    return f && f->effect == EFFECT_ALLOCATE ? f->resource : RESOURCE_NONE;
}
static void truncate_scope(Check *c, size_t count) {
    while (c->loan_count && c->loans[c->loan_count - 1].view >= count) {
        size_t owner = c->loans[--c->loan_count].owner;
        --c->locals[owner].shared;
    }
    forge_local_truncate(&c->local_index, count);
    c->count = count;
}
static uint32_t declare(Check *c, ForgeStr name, ForgeType t, bool initialized, SourceSpan location) {
    if (forge_local_find_since(&c->local_index, c->locals, c->count, sizeof(*c->locals),
                              name, c->scope_start) != SIZE_MAX)
        error(name, "duplicate declaration of");
    c->locals = forge_array_reserve(c->locals, c->count, &c->capacity, sizeof(*c->locals), 16);
    c->initialized = forge_array_reserve(c->initialized, c->count, &c->init_capacity, sizeof(*c->initialized), 16);
    c->initialized[c->count] = initialized ? c->loops + 1 : 0;
    if (c->last_decl == UINT32_MAX) forge_die("too many declarations");
    c->locals[c->count++] = (Local){.name = name, .type = t, .decl_id = ++c->last_decl};
    forge_local_push(&c->local_index, name);
    return c->last_decl;
}
static ForgeFunctionIndex *module_functions(Check *c, ForgeStr module) {
    Program *p = c->program;
    for (size_t i = 0; i < p->module_count; ++i)
        if (forge_str_eq(p->modules[i].name, module)) return &c->module_functions[i];
    if (p->library.present && forge_str_eq(p->library.name, module))
        return &c->library_functions;
    return NULL;
}
static FnDecl *resolve(Check *c, ForgeStr module, ForgeStr name) {
    if (module.len) {
        if (!forge_str_eq(c->last_module, module)) {
            c->last_module_functions = module_functions(c, module);
            c->last_module = module;
        }
        return c->last_module_functions ? forge_function_index_get(c->last_module_functions, name) : NULL;
    }
    FnDecl *fn = forge_function_index_get(&c->functions, name);
    if (!fn && c->program->library.present)
        fn = forge_function_index_get(&c->library_functions, name);
    return fn;
}
/* Duplicate record declarations are not rejected. Resolve a field as the last
 * matching field of the latest same-named declaration that has one. */
static Field *record_field(Check *c, ForgeStr record, ForgeStr name) {
    StructDecl *structs = c->program->structs;
    size_t index = forge_local_find(&c->record_index, structs, c->program->struct_count,
                                    sizeof(StructDecl), record);
    for (size_t i = index; i != SIZE_MAX; --i) {
        if (i != index && !forge_str_eq(structs[i].name, record)) continue;
        Field *match = NULL;
        for (Field *f = structs[i].fields; f; f = f->next)
            if (forge_str_eq(f->name, name)) match = f;
        if (match) return match;
    }
    return NULL;
}
static StructDecl *owned_record(Check *c, ForgeType type, SourceSpan location, unsigned depth) {
    size_t count = c->program->struct_count;
    size_t index = forge_local_find(&c->record_index, c->program->structs, count, sizeof(StructDecl), type.struct_name);
    if (index == SIZE_MAX) reject(type.struct_name, "owned record requires a declared layout for", NULL);
    StructDecl *record = &c->program->structs[index];
    if (!c->record_states) c->record_states = forge_calloc_array(count, sizeof(*c->record_states));
    if (c->record_states[index] == RECORD_VALUE) return record;
    if (c->record_states[index] == RECORD_VISITING || depth >= 2000)
        reject(type.struct_name, "recursive or excessively nested owned record", NULL);
    c->record_states[index] = RECORD_VISITING;
    for (Field *f = record->fields; f; f = f->next) {
        switch (f->type.kind) {
        case TY_INT: case TY_BOOL: case TY_FLOAT: case TY_STRING: break;
        case TY_STRUCT: {
            StructDecl *child = owned_record(c, f->type, location, depth + 1);
            if (!child) return NULL;
            if (child >= record) reject(f->name, "owned record field requires a previously defined layout for", NULL);
            break;
        }
        default: reject(f->name, "owned record cannot contain pointer, void or opaque field", NULL);
        }
    }
    c->record_states[index] = RECORD_VALUE;
    return record;
}
typedef enum { USE_VALUE, USE_SHARED_READ, USE_FIELD_BASE, USE_MOVE, USE_ANNOTATED, USE_ASSIGN, USE_DISCARD } ExprUse;
static ForgeType expression_mode(Check *, Expr *, ExprUse);
static ForgeType expression(Check *c, Expr *e) { return expression_mode(c, e, USE_VALUE); }

/* Each source use gets a fresh context. Within one initializer expansion,
 * lexical bindings, move state, loans and loop-entry read tracking stay fixed.
 * Repeated dependencies in that context share immutable node rows, not use IDs. */
static ForgeType constant_value(Check *c, ConstDecl *constant, ExprFacts *use) {
    Program *p = c->program;
    uint32_t parent = c->expansion;
    if (p->expansion_count == UINT32_MAX) forge_die("too many constant expansions");
    p->expansions = forge_array_reserve(p->expansions, p->expansion_count,
        &p->expansion_capacity, sizeof(*p->expansions), 16);
    p->expansions[p->expansion_count++] = (ConstExpansion){0};
    use->expansion_id = c->expansion = (uint32_t)p->expansion_count;
    use->decl_id = (uint32_t)(constant - p->consts) + 1;
    ForgeType type;
    if (constant->value->kind <= EXPR_STRING) {
        type = expression(c, constant->value);
    } else {
        size_t count = c->program->const_count;
        if (!c->checked_constants)
            c->checked_constants = forge_calloc_array(count, sizeof(*c->checked_constants));
        if (!parent && ++c->const_epoch == 0) {
            memset(c->checked_constants, 0, count * sizeof(*c->checked_constants));
            c->const_epoch = 1;
        }
        CheckedConstant *entry = &c->checked_constants[constant - c->program->consts];
        if (entry->epoch == c->const_epoch) {
            if (!entry->height || entry->height > 2000 - c->depth) {
                c->expansion = parent;
                forge_source_diagnostic(constant->value->span, "semantic", "semantic expression nesting limit exceeded",
                                        "forge: fatal: semantic expression nesting limit exceeded");
                if (!forge_diagnostic_count()) exit(1);
                return invalid();
            }
            unsigned peak = c->depth + entry->height;
            if (c->const_peak < peak) c->const_peak = peak;
            p->expansions[c->expansion - 1].canonical = entry->expansion;
            type = entry->type;
        } else {
            entry->expansion = c->expansion;
            entry->epoch = c->const_epoch;
            entry->height = 0;
            unsigned saved_peak = c->const_peak;
            c->const_peak = c->depth;
            type = expression(c, constant->value);
            entry->type = type;
            entry->height = c->const_peak - c->depth;
            if (c->const_peak < saved_peak) c->const_peak = saved_peak;
        }
    }
    if (type.kind != TY_ERROR)
        use->native_generic = expr_facts(p, c->expansion, constant->value).native_generic;
    c->expansion = parent;
    return type;
}
/* <module>.fgsig: one name and return-first STD_FN signature per line. */
static bool binary_signature(const char *dir, ForgeStr module, ForgeStr name,
                             char *signature, SourceSpan location) {
    if (!dir) return false;
    char path[4096], line[1024];
    int n = snprintf(path, sizeof path, "%s/%.*s.fgsig", dir, (int)module.len, module.data);
    if (n < 0 || (size_t)n >= sizeof path) reject(module, "signature path too long for", false);
    FILE *file = fopen(path, "r");
    if (!file) {
        if (errno == ENOENT) return false;
        reject(module, "cannot read signatures for", false);
    }
    bool found = false;
    while (fgets(line, sizeof line, file)) {
        if (!strchr(line, '\n') && !feof(file)) {
            fclose(file);
            reject(module, "invalid signature for", false);
        }
        char *key = strtok(line, " \t:\r\n");
        if (!key || *key == '#') continue;
        char *sig = strtok(NULL, " \t:\r\n");
        if (!sig || !strchr("vibfsp", *sig) || sig[1 + strspn(sig + 1, "ibfsp")] ||
            strtok(NULL, " \t\r\n")) {
            fclose(file);
            reject(module, "invalid signature for", false);
        }
        if (forge_str_eq(name, forge_str(key))) {
            if (found) error(name, "duplicate signature for");
            strcpy(signature, sig);
            found = true;
        }
    }
    bool failed = ferror(file);
    if (fclose(file) || failed) reject(module, "cannot read signatures for", false);
    if (!found) reject(name, "unknown function", false);
    return true;
}

static ForgeType signature_type(char code) {
    if (code == 'b') return forge_type_bool();
    switch (code) {
    case 'v': return forge_type_void();
    case 'i': return forge_type_int();
    case 'f': return forge_type_float();
    case 's': return forge_type_string();
    case 'p': return forge_type_ptr();
    default: forge_die("invalid standard library signature"); return unknown();
    }
}
/* Callback ABIs currently use int/ptr handles. Keep their compatibility scoped
 * to argument positions; a function reference is never a scalar value. A source
 * wrapper is eligible only when its parameter is forwarded directly to an
 * opaque extern/binary slot. This is not a substitute for function types. */
static bool callback_forwarded(Check *, Block *, ForgeStr, unsigned);
static bool references_parameter(Expr *e,ForgeStr name,unsigned depth) {
    if (!e || depth>32) return depth>32;
    switch (e->kind) {
    case EXPR_IDENT: return forge_str_eq(e->as.ident,name);
    case EXPR_BINARY: return references_parameter(e->as.binary.left,name,depth+1) ||
        references_parameter(e->as.binary.right,name,depth+1);
    case EXPR_CALL:
        for (size_t i=0;i<e->as.call.arg_count;++i)
            if (references_parameter(e->as.call.args[i],name,depth+1)) return true;
        return false;
    case EXPR_QUAL_CALL:
        for (size_t i=0;i<e->as.qual_call.arg_count;++i)
            if (references_parameter(e->as.qual_call.args[i],name,depth+1)) return true;
        return false;
    case EXPR_INDEX: return references_parameter(e->as.index.base,name,depth+1) ||
        references_parameter(e->as.index.index,name,depth+1);
    case EXPR_FIELD: return references_parameter(e->as.field.base,name,depth+1);
    case EXPR_MOVE: return references_parameter(e->as.move_expr,name,depth+1);
    default: return false;
    }
}
static bool callback_expression(Check *c, Expr *e, ForgeStr parameter, unsigned depth) {
    if (!e || depth > 32) return false;
    ForgeStr module=forge_str(""), name=forge_str("");
    Expr **args=NULL; size_t count=0;
    if (e->kind==EXPR_CALL) { name=e->as.call.name; args=e->as.call.args; count=e->as.call.arg_count; }
    else if (e->kind==EXPR_QUAL_CALL) { module=e->as.qual_call.module; name=e->as.qual_call.name; args=e->as.qual_call.args; count=e->as.qual_call.arg_count; }
    else return false;
    FnDecl *callee=resolve(c,module.len ? module : c->module,name);
    if (!callee && !module.len) callee=resolve(c,forge_str(""),name);
    Param *slot=callee ? callee->params : NULL;
    bool binary=false,forwarded=false;
    if (module.len && !forge_import_is_file_module(c->program,module))
        for (size_t i=0;i<c->program->import_count;++i)
            if (forge_str_eq(module,c->program->imports[i]) && !forge_import_is_stdlib(module)) binary=true;
    for (size_t i=0;i<count;++i) {
        if (args[i]->kind==EXPR_IDENT && forge_str_eq(args[i]->as.ident,parameter)) {
            bool accepted=binary;
            if (slot && (slot->type.kind==TY_INT || slot->type.kind==TY_PTR)) {
                if (callee->is_extern) accepted=true;
                else {
                    ForgeStr saved=c->module; if (module.len) c->module=module;
                    accepted=callback_forwarded(c,&callee->body,slot->name,depth+1);
                    c->module=saved;
                }
            }
            if (!accepted) return false;
            forwarded=true;
        } else if (references_parameter(args[i],parameter,depth+1)) return false;
        if (slot) slot=slot->next;
    }
    return forwarded;
}
static bool callback_forwarded(Check *c, Block *body, ForgeStr parameter, unsigned depth) {
    if (!body || depth>32 || !body->first || body->first->next) return false;
    /* Only a transparent forwarding wrapper can preserve an opaque callback:
     * no local shadowing, arithmetic, additional statements or hidden uses. */
    Stmt *s=body->first;
    if (s->kind==STMT_RETURN) return callback_expression(c,s->as.ret,parameter,depth);
    if (s->kind==STMT_EXPR) return callback_expression(c,s->as.expr,parameter,depth);
    return false;
}
static void arguments(Check *c, ForgeStr name, Param *params, Expr **args, size_t count,
                      FnDecl *callee, ForgeStr module, SourceSpan location) {
    size_t expected = 0;
    for (Param *p = params; p; p = p->next) ++expected;
    if (count != expected) {
        error(name, "wrong argument count for");
        return;
    }
    for (size_t i = 0; params; params = params->next, ++i) {
        ForgeType value=expression(c,args[i]);
        if (value.kind==FUNCTION_REFERENCE && callee &&
            (params->type.kind==TY_INT || params->type.kind==TY_PTR)) {
            ForgeStr saved=c->module; if (module.len) c->module=module;
            bool callback=callee->is_extern || callback_forwarded(c,&callee->body,params->name,0);
            c->module=saved;
            if (callback) continue;
        }
        require(params->type,value,name,args[i]->span);
    }
}
static ForgeType call(Check *c, Expr *site, ForgeStr module, ForgeStr name, Expr **args, size_t count, SourceSpan location) {
    if (!module.len && (forge_str_eq(name, forge_str("int")) || forge_str_eq(name, forge_str("bool")))) {
        if (count != 1) reject(name, "wrong argument count for", invalid());
        ForgeType arg = expression(c, args[0]);
        if (arg.kind == TY_ERROR) return arg;
        if (arg.kind != TY_INT && arg.kind != TY_BOOL)
            error_at(args[0]->span, name, "expected int or bool for");
        return forge_str_eq(name, forge_str("int")) ? forge_type_int() : forge_type_bool();
    }
    if (!module.len && (forge_str_eq(name, forge_str("thread_spawn")) ||
                        forge_str_eq(name, forge_str("thread_spawn_indexed")))) {
        if (c->loan_count) reject(name, "cannot start threads during a shared borrow with", invalid());
        if (count != 2) reject(name, "wrong argument count for", invalid());
        if (args[0]->kind != EXPR_IDENT || local(c, args[0]->as.ident))
            reject(name, "requires a function identifier for", invalid());
        FnDecl *callback = resolve(c, forge_str(""), args[0]->as.ident);
        if (!callback) callback = resolve(c, c->module, args[0]->as.ident);
        if (!callback || callback->ret_type.kind != TY_INT)
            reject(name, "requires an integer callback for", invalid());
        size_t arity = 0;
        for (Param *p = callback->params; p; p = p->next) {
            if (p->type.kind != TY_INT) reject(name, "requires integer callback parameters for", invalid());
            ++arity;
        }
        size_t required = forge_str_eq(name, forge_str("thread_spawn")) ? 1 : 2;
        if (arity != required) reject(name, "wrong callback argument count for", invalid());
        require(forge_type_int(), expression(c, args[1]), name, args[1]->span);
        return required == 1 ? forge_type_int() : forge_type_void();
    }
    FnDecl *fn = NULL;
    const ForgeStdFn *standard = module.len ? NULL : forge_std_lookup(&c->program_std, name);
    if (!standard && !module.len && c->program->library.present)
        standard = forge_std_lookup(&c->library_std, name);
    if (!standard) {
        fn = resolve(c, module.len ? module : c->module, name);
        if (!fn && !module.len) fn = resolve(c, forge_str(""), name);
    }
    if (fn) {
        if (site->kind == EXPR_CALL) site->as.call.calls_declaration = true;
        if (c->loan_count) reject(name, "unknown effects during shared borrow in call to", invalid());
        arguments(c, name, fn->params, args, count, fn, module, location);
        return fn->ret_type;
    }
    if (!module.len && forge_str_eq(name, forge_str("recv_string"))) {
        if (!c->coroutine_group) reject(name, "requires coroutine context for", invalid());
        if (c->loan_count) reject(name, "cannot receive during a shared borrow with", invalid());
        if (count) reject(name, "wrong argument count for", invalid());
        free(args);
        c->process->receive_free_groups &= ~c->coroutine_group;
        site->kind = EXPR_RECV;
        return site->type = forge_type_string();
    }
    if (!module.len && forge_str_eq(name, forge_str("process_self"))) {
        if (!c->process) reject(name, "requires a process context for", invalid());
        if (count != 0) reject(name, "wrong argument count for", invalid());
        return forge_type_int();
    }
    if (!module.len && forge_str_eq(name, forge_str("process_id"))) {
        if (!c->process) reject(name, "requires a process context for", invalid());
        if (count != 1 || args[0]->kind != EXPR_IDENT)
            reject(name, "requires a declared process name for", invalid());
        for (size_t i = 0; i < c->program->process_count; i++)
            if (forge_str_eq(c->program->processes[i].name, args[0]->as.ident))
                return forge_type_int();
        error_at(args[0]->span, args[0]->as.ident, "unknown process");
        return invalid();
    }
    bool binary = false;
    if (module.len && !forge_import_is_file_module(c->program, module)) {
        for (size_t i = 0; i < c->program->import_count; ++i)
            if (forge_str_eq(module, c->program->imports[i]) && !forge_import_is_stdlib(module)) binary = true;
    }
    char signature[1024];
    ForgeStdFn imported = {.signature = signature};
    if (binary && binary_signature(c->program->binary_lib_dir, module, name, signature, location))
        standard = &imported;
    bool println = expr_is_builtin_println(site);
    const ForgeStdFn *print = module.len || println ? NULL : forge_builtin_print(name);
    if (c->loan_count && !println) {
        /* Approve the actual SDK target in the emitting unit. An unqualified
         * name alone could resolve to a linked native function. */
        const char *target = !module.len ? forge_std_lookup_c_name(
            c->library_body ? &c->library_std : &c->program_std, name) : NULL;
        if (!target || (!print && strcmp(target, "fr_str_len") && strcmp(target, "fr_str_char_at") &&
                        strcmp(target, "fr_str_eq") && strcmp(target, "fr_str_contains")))
            reject(name, "unknown or invalidating effects during shared borrow in call to", invalid());
    }
    if (print) {
        if (!standard) standard = print;
        site->as.call.implicit_io_target = print->c_name;
    }
    if (standard || println) {
        if (!println && count != strlen(standard->signature) - 1) reject(name, "wrong argument count for", invalid());
        for (size_t i=0; i<count; ++i) {
            ForgeType value=expression_mode(c,args[i],USE_SHARED_READ);
            if (value.kind == TY_ERROR) continue;
            if (value.kind==TY_VOID) error_at(args[i]->span,name,"void argument for");
            if (value.kind==FUNCTION_REFERENCE)
                error_at(args[i]->span,name,"function reference is not a scalar argument for");
            if (println) {
                if (value.kind!=UNKNOWN && value.kind!=TY_INT && value.kind!=TY_BOOL &&
                    value.kind!=TY_FLOAT && value.kind!=TY_STRING)
                    error_at(args[i]->span,name,"invalid print argument for");
            } else {
                require(signature_type(standard->signature[i+1]),value,name,args[i]->span);
            }
        }
        Local *held = !println && count && args[0]->kind == EXPR_IDENT ? local(c, args[0]->as.ident) : NULL;
        if (held && held->resource && standard->effect != EFFECT_NONE) {
            if (held->resource != standard->resource)
                error_at(args[0]->span, name, "wrong resource kind for");
            else if (standard->effect == EFFECT_RELEASE || standard->effect == EFFECT_CONSUME) {
                if (held->unowned) error_at(args[0]->span, args[0]->as.ident, "cannot release unowned resource");
                c->initialized[held - c->locals] = 0;
                held->released = true;
            }
        }
        return println ? forge_type_void() : signature_type(standard->signature[0]);
    }
    if (!binary) reject(name, "unknown function", invalid());
    for (size_t i = 0; i < count; ++i) {
        ForgeType t = expression(c, args[i]);
        if (t.kind == TY_VOID) error(name, "void argument for");
    }
    return unknown();
}
static ForgeType expression_mode(Check *c, Expr *e, ExprUse use) {
    SourceSpan location = e ? expr_diagnostic_span(e) : (SourceSpan){0};
    if (!e) return forge_type_void();
    size_t before = forge_diagnostic_reports();
    if (c->depth >= 2000) {
        forge_source_diagnostic(location, "semantic", "semantic expression nesting limit exceeded",
                                "forge: fatal: semantic expression nesting limit exceeded");
        if (!forge_diagnostic_count()) exit(1);
        return invalid();
    }
    ++c->depth;
    if (c->expansion && c->const_peak < c->depth) c->const_peak = c->depth;
    ExprFacts facts = {0};
    ForgeType t = unknown();
    switch (e->kind) {
    case EXPR_INT: t = forge_type_int(); break;
    case EXPR_FLOAT: t = forge_type_float(); break;
    case EXPR_BOOL: t = forge_type_bool(); break;
    case EXPR_STRING: t = forge_type_string(); break;
    case EXPR_IDENT: {
        Local *l = local(c, e->as.ident);
        if (l) {
            if (use != USE_SHARED_READ && l->shared)
                error(e->as.ident, "shared borrow only permits reading");
            size_t index = (size_t)(l - c->locals);
            if (c->reachable && !c->initialized[index])
                error(e->as.ident, unavailable(l));
            if (l->owned && l->type.kind == TY_STRUCT && use != USE_FIELD_BASE && use != USE_MOVE)
                error(e->as.ident, "implicit copy of owned record");
            if (c->reachable && l->owned) {
                unsigned depth = c->loops;
                for (LoopFlow *loop = c->loop; loop && c->initialized[index] <= depth; loop = loop->parent, --depth) {
                    if (!loop->entry_reads)
                        loop->entry_reads = forge_calloc_array(loop->locals, sizeof(*loop->entry_reads));
                    if (!loop->entry_reads[index]) loop->entry_reads[index] = e;
                }
            }
            facts.decl_id = l->decl_id;
            t = l->type; break;
        }
        ConstDecl *constant = forge_const_index_get(&c->constants, e->as.ident);
        if (constant) {
            t = constant_value(c, constant, &facts);
            goto done;
        }
        /* Function identifiers are accepted as callback references. */
        if (resolve(c, c->module, e->as.ident) || resolve(c, forge_str(""), e->as.ident)) { t.kind=FUNCTION_REFERENCE; break; }
        error(e->as.ident, "unknown value"); break;
    }
    case EXPR_CALL:
        e->as.call.calls_declaration = false;
        e->as.call.implicit_io_target = NULL;
        t = call(c, e, forge_str(""), e->as.call.name, e->as.call.args, e->as.call.arg_count, location); break;
    case EXPR_QUAL_CALL:
        t = call(c, e, e->as.qual_call.module, e->as.qual_call.name, e->as.qual_call.args, e->as.qual_call.arg_count, location); break;
    case EXPR_BINARY: {
        ForgeType a = expression(c, e->as.binary.left), b = expression(c, e->as.binary.right);
        if (a.kind == TY_ERROR || b.kind == TY_ERROR) { t = invalid(); break; }
        BinOp op = e->as.binary.op;
        bool logical = op == BIN_AND || op == BIN_OR;
        bool equality = (op == BIN_EQ || op == BIN_NE) && a.kind == TY_BOOL && b.kind == TY_BOOL;
        if (!equality && ((!numeric(a) && !(logical && a.kind == TY_BOOL)) ||
                          (!numeric(b) && !(logical && b.kind == TY_BOOL))))
            error(forge_str("operator"), "non-numeric operand for");
        if (e->as.binary.op == BIN_MOD && (a.kind == TY_FLOAT || b.kind == TY_FLOAT))
            error(forge_str("%"), "non-integer operand for");
        if (e->as.binary.op < BIN_EQ)
            facts.native_generic = expr_facts(c->program, c->expansion, e->as.binary.left).native_generic ||
                                   expr_facts(c->program, c->expansion, e->as.binary.right).native_generic;
        t = e->as.binary.op >= BIN_EQ ? forge_type_bool() :
            a.kind == TY_FLOAT || b.kind == TY_FLOAT ? forge_type_float() : forge_type_int();
        break;
    }
    case EXPR_RECV:
        if (c->loan_count) { error(forge_str("recv"), "cannot receive during a shared borrow with"); break; }
        if (!c->coroutine_group) { error(forge_str("recv"), "requires coroutine context for"); break; }
        c->process->receive_free_groups &= ~c->coroutine_group;
        t = e->type; break;
    case EXPR_INDEX: {
        c->program->checked_without_index = false;
        ForgeType base = expression_mode(c, e->as.index.base, USE_SHARED_READ);
        require(forge_type_int(), expression(c, e->as.index.index), forge_str("index"), e->as.index.index->span);
        if (base.kind == TY_ERROR) { t = invalid(); break; }
        if (base.kind != TY_STRING && base.kind != TY_PTR && base.kind != UNKNOWN)
            error(forge_str("index"), "invalid base for");
        facts.index_base_kind = base.kind;
        facts.native_generic = base.kind != TY_PTR;
        if (base.kind == TY_STRING) c->program->needs_string_index = true;
        if (base.kind == UNKNOWN) c->program->needs_opaque_index = true;
        t = forge_type_int(); break;
    }
    case EXPR_FIELD: {
        /* JS callbacks use module.function field syntax in expression position. */
        if (e->as.field.base->kind == EXPR_IDENT &&
            !local(c, e->as.field.base->as.ident) &&
            resolve(c, e->as.field.base->as.ident, e->as.field.field)) { t.kind=FUNCTION_REFERENCE; break; }
        ForgeType base = expression_mode(c, e->as.field.base, USE_FIELD_BASE);
        if (base.kind == UNKNOWN || base.kind == TY_ERROR) { t = base; break; }
        if (base.kind != TY_STRUCT) { error(e->as.field.field, "field access on non-struct"); break; }
        Field *field = record_field(c, base.struct_name, e->as.field.field);
        if (!field) error(e->as.field.field, "unknown field");
        else t = field->type;
        if (t.kind == TY_STRUCT && use != USE_FIELD_BASE) {
            Expr *root = e->as.field.base;
            while (root->kind == EXPR_FIELD) root = root->as.field.base;
            Local *owner = root->kind == EXPR_IDENT ? local(c, root->as.ident) : NULL;
            if (owner && owner->owned) error(e->as.field.field, "cannot extract subrecord from owned record");
        }
        break;
    }
    case EXPR_MOVE:
        error(forge_str("move"), "unsupported ownership move outside an owned declaration or string send for"); break;
    }
done:
    if (before != forge_diagnostic_reports()) t = invalid();
    if (t.kind == UNKNOWN && use != USE_ANNOTATED && use != USE_ASSIGN && use != USE_DISCARD)
        error_at(e->span, forge_str("binary call"), "explicit type annotation required for");
    if (before != forge_diagnostic_reports()) t = invalid();
    facts.type = t;
    if (!c->expansion) e->facts = facts;
    else {
        ConstExpansion *table = &c->program->expansions[c->expansion - 1];
        table->nodes = forge_array_reserve(table->nodes, table->count, &table->capacity,
                                           sizeof(*table->nodes), 4);
        e->fact_slot = table->count;
        table->nodes[table->count++] = facts;
    }
    --c->depth;
    return t;
}
static void block(Check *, Block *);
enum { FLOW_NEXT=1, FLOW_RETURN=2, FLOW_BREAK=4, FLOW_CONTINUE=8 };
static ForgeType consume_owned(Check *c, Expr *source, ForgeType target, ForgeStr operation, SourceSpan location) {
    ForgeType value = expression_mode(c, source, USE_MOVE);
    Local *binding = source->kind == EXPR_IDENT ? local(c, source->as.ident) : NULL;
    if (value.kind == TY_ERROR) return value;
    if (!binding || !binding->owned || !compatible(target, value))
        reject(operation, target.kind == TY_STRING ? "move requires a named owned string for"
                                                  : "move requires a named owned record of matching type for", invalid());
    c->initialized[binding - c->locals] = 0;
    binding->released = false;
    return value;
}
static InitRank *snapshot(Check *c, size_t count) {
    InitRank *state = malloc((count ? count : 1) * sizeof(*state));
    if (!state) forge_die("out of memory");
    if (count) memcpy(state, c->initialized, count * sizeof(*state));
    return state;
}
/* The null snapshot is an unreachable edge, including in a scope with no bindings. */
static void collect_edge(Check *c, InitRank **joined, size_t count) {
    if (!c->reachable) return;
    if (!*joined) { *joined = snapshot(c, count); return; }
    InitRank *state = *joined;
    for (size_t i = 0; i < count; ++i)
        state[i] = c->initialized[i] < state[i] ? c->initialized[i] : state[i];
}
static void enter_edge(Check *c, const InitRank *state, size_t count) {
    c->reachable = state != NULL;
    if (state && count) memcpy(c->initialized, state, count * sizeof(*state));
}
static void condition(Check *c, Expr *e) {
    SourceSpan location = e ? e->span : (SourceSpan){0};
    if (!e) return;
    ForgeType t = expression(c, e);
    if (t.kind != TY_ERROR && !numeric(t) && t.kind != TY_BOOL) error(forge_str("condition"), "non-numeric");
}
static int literal_truth(Expr *);
static void statement(Check *, Stmt *);
/* `owner == sentinel` or `owner != sentinel` for an owned resource names the
 * branch in which allocation failed; no owner exists there (RFC decision 2). */
static size_t failure_probe(Check *c, Expr *cond) {
    if (cond->kind != EXPR_BINARY || (cond->as.binary.op != BIN_EQ && cond->as.binary.op != BIN_NE) ||
        cond->as.binary.left->kind != EXPR_IDENT || cond->as.binary.right->kind != EXPR_INT) return SIZE_MAX;
    Local *l = local(c, cond->as.binary.left->as.ident);
    int64_t failure;
    if (!l || !l->resource || !forge_resource_cleanup(l->resource, &failure) ||
        cond->as.binary.right->as.int_val != failure) return SIZE_MAX;
    return (size_t)(l - c->locals);
}
static void check_loop(Check *c, Expr *cond, Block *body, Stmt *step) {
    LoopFlow loop = {.parent = c->loop, .locals = c->count};
    size_t count = loop.locals;
    int truth = literal_truth(cond);
    c->loop = &loop;
    ++c->loops;
    condition(c, cond);
    if (truth != 1) collect_edge(c, &loop.breaks, count); /* zero iterations */
    if (!truth) c->reachable = false;
    block(c, body);
    collect_edge(c, &loop.continues, count);
    enter_edge(c, loop.continues, count);
    if (step) statement(c, step);
    if (c->reachable) {
        for (size_t i = 0; i < count; ++i) {
            if (c->initialized[i]) continue;
            Expr *use = loop.entry_reads ? loop.entry_reads[i] : NULL;
            if (use)
                error_at(expr_diagnostic_span(use), use->as.ident, unavailable(&c->locals[i]));
            /* A break which inherits the entry value may run on a later iteration. */
            if (loop.breaks && loop.breaks[i] <= c->loops) loop.breaks[i] = 0;
        }
        if (truth != 1) collect_edge(c, &loop.breaks, count); /* condition becomes false */
    }
    enter_edge(c, loop.breaks, count);
    for (size_t i = 0; i < count; ++i)
        if (c->initialized[i] > c->loops) c->initialized[i] = c->loops;
    --c->loops;
    c->loop = loop.parent;
    free(loop.entry_reads);
    free(loop.continues);
    free(loop.breaks);
}
static void statement(Check *c, Stmt *s) {
    SourceSpan location = stmt_diagnostic_span(s);
    switch (s->kind) {
    case STMT_LET: {
        Expr *init = s->as.let.init;
        ForgeResource resource = RESOURCE_NONE;
        if (s->let_flags.owned_ && init) {
            Local *source = init->kind == EXPR_MOVE && init->as.move_expr->kind == EXPR_IDENT
                ? local(c, init->as.move_expr->as.ident) : NULL;
            resource = source ? source->resource : allocation(c, init);
            int64_t failure;
            if (resource && !forge_resource_cleanup(resource, &failure))
                error(s->as.let.name, "owned binding requires a compiler-released resource kind for");
            if (resource && c->coroutine_group)
                error(s->as.let.name, "owned resource unsupported in coroutine for");
            if (resource && !s->let_flags.annotated) s->as.let.type = forge_type_int();
        }
        s->as.let.resource = (int)resource;
        bool owned_struct = s->let_flags.owned_ && s->as.let.type.kind == TY_STRUCT;
        if (s->let_flags.owned_ && !resource && (!init || (s->as.let.type.kind != TY_STRING && !owned_struct)))
            error(s->as.let.name,"owned bindings require initialized strings or declared value records for");
        if (owned_struct) {
            StructDecl *record = owned_record(c, s->as.let.type, location, 0);
            if (record) record->owned_value = true;
        }
        size_t owner = SIZE_MAX;
        if (s->let_flags.borrowed_) {
            Local *source = init && init->kind == EXPR_IDENT ? local(c, init->as.ident) : NULL;
            if (!source || source->type.kind != TY_STRING || (!source->owned && !source->shared) ||
                s->as.let.type.kind != TY_STRING)
                { error(s->as.let.name, "shared borrow requires a named owned or borrowed string for"); return; }
            expression_mode(c, init, USE_SHARED_READ);
            owner = source->owned ? (size_t)(source - c->locals) : c->loans[source->shared - 1].owner;
        } else if (init) {
            ForgeType value = s->let_flags.owned_ && init->kind == EXPR_MOVE
                ? consume_owned(c, init->as.move_expr, s->as.let.type, s->as.let.name, init->span)
                : expression_mode(c, init, s->let_flags.annotated ? USE_ANNOTATED : USE_VALUE);
            if (owned_struct && value.kind == UNKNOWN)
                error(s->as.let.name, "owned record requires an initializer with a known record type for");
            if (value.kind == UNKNOWN && init->kind == EXPR_QUAL_CALL && s->let_flags.annotated)
                init->facts.type = value = s->as.let.type;
            if (init->kind == EXPR_MOVE) init->type = value;
            require(s->as.let.type, value, s->as.let.name, init->span);
        }
        s->decl_id = declare(c, s->as.let.name, s->as.let.type, s->as.let.init != NULL, location);
        c->locals[c->count-1].owned=s->let_flags.owned_;
        c->locals[c->count-1].resource=resource;
        if (owner != SIZE_MAX) {
            if (c->loan_count == UINT32_MAX) forge_die("too many simultaneous shared loans");
            c->loans = forge_array_reserve(c->loans, c->loan_count, &c->loan_capacity, sizeof(*c->loans), 4);
            c->loans[c->loan_count++] = (SharedLoan){owner, c->count - 1};
            ++c->locals[owner].shared;
            c->locals[c->count - 1].shared = (uint32_t)c->loan_count;
        }
        break;
    }
    case STMT_ASSIGN: {
        Local *l = local(c, s->as.assign.name);
        if (!l) { error(s->as.assign.name, "assignment to unknown value"); return; }
        if (l->shared) error(s->as.assign.name, "cannot overwrite during shared borrow of");
        s->decl_id = l->decl_id;
        s->as.assign.type = l->type;
        ForgeType value = expression_mode(c, s->as.assign.value, USE_ASSIGN);
        if (l->owned && l->type.kind == TY_STRUCT && value.kind == UNKNOWN)
            error(s->as.assign.name, "owned record requires a value with a known record type for");
        if (l->resource && allocation(c, s->as.assign.value) != l->resource)
            error(s->as.assign.name, "owned resource assignment requires a matching allocation for");
        l->released = false;
        require(l->type, value, s->as.assign.name, s->as.assign.value->span);
        c->initialized[l - c->locals] = c->loops + 1; break;
    }
    case STMT_EXPR: expression_mode(c, s->as.expr, USE_DISCARD); break;
    case STMT_RETURN:
        /* Coroutines evaluate and discard their return expression. */
        if (s->as.ret && s->as.ret->kind == EXPR_IDENT) {
            Local *l = local(c, s->as.ret->as.ident);
            if (l && l->resource && c->initialized[l - c->locals])
                error(s->as.ret->as.ident, "owned resource cannot escape by return");
        }
        if (c->result.kind == UNKNOWN) {
            if (expression(c, s->as.ret).kind == FUNCTION_REFERENCE)
                error(forge_str("return"), "type mismatch for");
        } else require(c->result, expression(c, s->as.ret), forge_str("return"), s->as.ret ? s->as.ret->span : location);
        c->reachable = false; break;
    case STMT_IF: {
        condition(c, s->as.if_stmt.cond);
        size_t n = c->count;
        size_t probe = failure_probe(c, s->as.if_stmt.cond);
        bool failed_then = probe != SIZE_MAX && s->as.if_stmt.cond->as.binary.op == BIN_EQ;
        InitRank *before = NULL;
        collect_edge(c, &before, n);
        if (probe != SIZE_MAX) c->locals[probe].unowned = failed_then;
        block(c, s->as.if_stmt.then_br);
        if (probe != SIZE_MAX) c->locals[probe].unowned = !failed_then;
        bool then_next = c->reachable;
        bool else_next = before != NULL;
        InitRank *joined = before;
        if (s->as.if_stmt.else_br) {
            joined = NULL;
            collect_edge(c, &joined, n);
            enter_edge(c, before, n);
            block(c, s->as.if_stmt.else_br);
            else_next = c->reachable;
            free(before);
        }
        if (probe != SIZE_MAX) c->locals[probe].unowned = false;
        collect_edge(c, &joined, n);
        enter_edge(c, joined, n);
        /* Definite initialization requires both arms, but a known exiting
         * arm still makes subsequent statements unreachable. */
        int truth = literal_truth(s->as.if_stmt.cond);
        if (truth >= 0) c->reachable = truth ? then_next : else_next;
        free(joined); break;
    }
    case STMT_WHILE: {
        check_loop(c, s->as.while_stmt.cond, s->as.while_stmt.body, NULL); break;
    }
    case STMT_FOR: {
        size_t outer = c->count;
        size_t saved_scope = c->scope_start; c->scope_start = outer;
        if (s->as.for_stmt.init) statement(c, s->as.for_stmt.init);
        check_loop(c, s->as.for_stmt.cond, s->as.for_stmt.body, s->as.for_stmt.step);
        truncate_scope(c, outer);
        c->scope_start = saved_scope; break;
    }
    case STMT_BREAK: case STMT_CONTINUE:
        if (!c->loops) { error(forge_str("loop control"), "outside loop"); return; }
        collect_edge(c, s->kind == STMT_BREAK ? &c->loop->breaks : &c->loop->continues, c->loop->locals);
        c->reachable = false;
        break;
    case STMT_BLOCK: block(c, s->as.block); break;
    case STMT_SPAWN: {
        if (c->loan_count) error(s->as.spawn.coro_name, "cannot spawn during a shared borrow with");
        CoroDecl *coro = NULL;
        if (c->process) for (size_t i = 0; i < c->process->coro_count; ++i)
            if (forge_str_eq(c->process->coros[i].name, s->as.spawn.coro_name)) coro = &c->process->coros[i];
        if (!coro) { error(s->as.spawn.coro_name, "unknown coroutine"); return; }
        arguments(c, s->as.spawn.coro_name, coro->params, s->as.spawn.args, s->as.spawn.arg_count, NULL, forge_str(""), location); break;
    }
    case STMT_SEND: {
        ForgeType target=expression(c,s->as.send.target);
        if (target.kind!=TY_ERROR && target.kind!=TY_INT && target.kind!=TY_PTR && target.kind!=UNKNOWN)
            error_at(s->as.send.target->span,forge_str("send"),"send target requires an integer or pointer process handle for");
        if (s->as.send.move_) {
            consume_owned(c, s->as.send.value, forge_type_string(), forge_str("send"), location);
        } else {
            ForgeType value = expression(c, s->as.send.value);
            if (value.kind!=TY_ERROR && value.kind!=TY_INT)
                error_at(s->as.send.value->span,forge_str("send"),"ordinary send requires an integer value for");
        }
        break;
    }
    case STMT_YIELD: case STMT_AWAIT:
        if (!c->coroutine_group) error(forge_str("suspension"), "requires coroutine context for");
        if (c->loan_count) error(forge_str("suspension"), "shared borrow cannot cross");
        if (s->kind == STMT_AWAIT) expression(c, s->as.await_expr);
        break;
    case STMT_MATCH: {
        require(forge_type_int(), expression(c, s->as.match_stmt.scrutinee), forge_str("match"), s->as.match_stmt.scrutinee->span);
        size_t n = c->count;
        InitRank *before = NULL, *joined = NULL;
        collect_edge(c, &before, n);
        bool exhaustive = false;
        for (MatchArm *a = s->as.match_stmt.arms; a; a = a->next) {
            enter_edge(c, before, n);
            block(c, a->body);
            collect_edge(c, &joined, n);
            exhaustive|=a->wildcard;
            if (a->wildcard && a->next) error(forge_str("match"), "wildcard must be final in");
        }
        if (!exhaustive) {
            enter_edge(c, before, n);
            collect_edge(c, &joined, n);
        }
        enter_edge(c, joined, n);
        free(joined); free(before); break;
    }
    }
}
static void block(Check *c, Block *b) {
    if (!b) return;
    if (++c->depth > 2000) forge_die("semantic block nesting limit exceeded");
    size_t count = c->count;
    size_t saved_scope = c->scope_start; c->scope_start = count;
    for (Stmt *s = b->first; s; s = s->next) statement(c, s);
    truncate_scope(c, count);
    c->scope_start = saved_scope;
    --c->depth;
}
static void body(Check *c, Param *params, Block *b, ForgeType result) {
    truncate_scope(c, 0); c->scope_start = 0;
    c->loops = 0; c->reachable = true; c->result = result;
    for (Param *p = params; p; p = p->next) p->decl_id = declare(c, p->name, p->type, true, p->span);
    if (b) for (Stmt *s=b->first; s; s=s->next) statement(c,s);
}
/* Reachability summarizes exits rather than searching for a return token.
 * Only literal true loops establish nontermination; arbitrary conditions remain
 * conservative. Breaks from nested loops are consumed by their own loop. */
static unsigned flow_block(Block *, unsigned);
static int literal_truth(Expr *e) {
    if (!e) return 1;
    if (e->kind==EXPR_INT) return e->as.int_val!=0;
    if (e->kind==EXPR_BOOL) return e->as.bool_val!=0;
    if (e->kind==EXPR_FLOAT) return e->as.float_val!=0;
    return -1;
}
static unsigned flow_statement(Stmt *s,unsigned depth) {
    if (depth>2000) forge_die("control flow nesting limit exceeded");
    switch (s->kind) {
    case STMT_RETURN: return FLOW_RETURN;
    case STMT_BREAK: return FLOW_BREAK;
    case STMT_CONTINUE: return FLOW_CONTINUE;
    case STMT_BLOCK: return flow_block(s->as.block,depth+1);
    case STMT_IF: {
        unsigned a=flow_block(s->as.if_stmt.then_br,depth+1);
        unsigned b=s->as.if_stmt.else_br ? flow_block(s->as.if_stmt.else_br,depth+1) : FLOW_NEXT;
        int truth=literal_truth(s->as.if_stmt.cond);
        return truth==1 ? a : truth==0 ? b : a|b;
    }
    case STMT_WHILE: case STMT_FOR: {
        Expr *cond=s->kind==STMT_WHILE ? s->as.while_stmt.cond : s->as.for_stmt.cond;
        Block *body=s->kind==STMT_WHILE ? s->as.while_stmt.body : s->as.for_stmt.body;
        int truth=literal_truth(cond); if (truth==0) return FLOW_NEXT;
        unsigned exits=flow_block(body,depth+1);
        return (exits & FLOW_RETURN) | ((truth!=1 || (exits&FLOW_BREAK)) ? FLOW_NEXT : 0);
    }
    case STMT_MATCH: {
        unsigned exits=0; bool exhaustive=false;
        for (MatchArm *a=s->as.match_stmt.arms;a;a=a->next) {
            exits|=flow_block(a->body,depth+1); exhaustive|=a->wildcard;
        }
        return exits | (exhaustive ? 0 : FLOW_NEXT);
    }
    default: return FLOW_NEXT;
    }
}
static unsigned flow_block(Block *b,unsigned depth) {
    unsigned exits=FLOW_NEXT;
    if (b) for (Stmt *s=b->first;s;s=s->next)
        if (exits&FLOW_NEXT) exits=(exits&~FLOW_NEXT)|flow_statement(s,depth+1);
    return exits;
}
static void functions(Check *c, FnDecl *fns, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        body(c, fns[i].params, fns[i].is_extern ? NULL : &fns[i].body, fns[i].ret_type);
        if (!fns[i].is_extern) {
            if (fns[i].ret_type.kind!=TY_VOID && (flow_block(&fns[i].body,0)&FLOW_NEXT))
                error_at(fns[i].body.closing,fns[i].name,"reachable end of non-void function");
        }
    }
}
void forge_check_program(Program *p) {
    Check c = {.program = p, .const_epoch = 1};
    p->checked_without_index = true;
    c.record_index.count = p->struct_count;
    forge_std_lookup_init(&c.program_std, p->imports, p->import_count);
    forge_std_lookup_init(&c.library_std, p->library.imports, p->library.import_count);
    c.constants = forge_const_index_build(p->consts, p->const_count);
    c.functions = forge_function_index_build(p->functions, p->fn_count);
    if (p->library.present)
        c.library_functions = forge_function_index_build(p->library.functions, p->library.fn_count);
    if (p->module_count)
        c.module_functions = forge_calloc_array(p->module_count, sizeof(*c.module_functions));
    /* Keep one owner per module, in original order. A matching empty module
     * must still block later modules and a same-named library in resolve(). */
    for (size_t i = 0; i < p->module_count; i++)
        c.module_functions[i] = forge_function_index_build(p->modules[i].functions, p->modules[i].fn_count);
    if (p->const_count > UINT32_MAX) forge_die("too many constants");
    c.last_decl = (uint32_t)p->const_count;
    /* Bare aliases must name a global declaration, even when shadowed at use. */
    for (size_t i = 0; i < p->const_count; ++i) {
        Expr *value = p->consts[i].value;
        if (value->kind == EXPR_IDENT && !forge_const_index_get(&c.constants, value->as.ident) &&
            !resolve(&c, forge_str(""), value->as.ident))
            error_at(expr_diagnostic_span(value), value->as.ident, "unknown value");
    }
    functions(&c, p->functions, p->fn_count);
    if (p->library.present) {
        c.library_body = true;
        functions(&c, p->library.functions, p->library.fn_count);
        c.library_body = false;
    }
    for (size_t i = 0; i < p->module_count; ++i) {
        c.module = p->modules[i].name;
        functions(&c, p->modules[i].functions, p->modules[i].fn_count);
    }
    c.module = forge_str("");
    for (size_t i = 0; i < p->native_count; ++i)
        body(&c, NULL, &p->natives[i].body, forge_type_int());
    for (size_t i = 0; i < p->process_count; ++i) {
        c.process = &p->processes[i];
        body(&c, NULL, &c.process->body, forge_type_void());
        if (c.process->has_receive) {
            Param *param = &c.process->receive_param;
            if (param->type.kind != TY_INT && param->type.kind != TY_BOOL && param->type.kind != TY_STRING)
                error_at(param->span, param->name, "receive handler requires int, bool or string for");
            body(&c, param, c.process->on_receive, forge_type_void());
        }
        c.process->receive_free_groups = UINT32_MAX;
        for (size_t j = 0; j < c.process->coro_count; ++j) {
            c.coroutine_group = forge_coro_group_bit(j);
            CoroDecl *coro = &c.process->coros[j];
            body(&c, coro->params, &coro->body, unknown());
        }
        c.coroutine_group = 0;
    }
    /* Used initializers were checked in lexical context. Still diagnose invalid
     * unused declarations, without inventing a global binding for free names. */
    truncate_scope(&c, 0);
    c.process = NULL;
    c.reachable = false;
    for (size_t i = 0; i < p->const_count; ++i) {
        if (p->consts[i].value->kind <= EXPR_STRING ||
            (c.checked_constants && c.checked_constants[i].expansion)) continue;
        ExprFacts unused = {0};
        constant_value(&c, &p->consts[i], &unused);
    }
    free(c.locals);
    free(c.initialized);
    free(c.loans);
    free(c.record_states);
    free(c.checked_constants);
    forge_local_free(&c.record_index);
    forge_local_free(&c.local_index);
    forge_const_index_free(&c.constants);
    forge_function_index_free(&c.functions);
    forge_function_index_free(&c.library_functions);
    for (size_t i = 0; i < p->module_count; i++)
        forge_function_index_free(&c.module_functions[i]);
    free(c.module_functions);
    forge_std_lookup_free(&c.program_std);
    forge_std_lookup_free(&c.library_std);
}
