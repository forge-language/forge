#include "codegen.h"
#include "coro_recv.h"
#include "mod_registry.h"
#include "local_index.h"
#include <limits.h>
#include <stdarg.h>
#include <string.h>

/* Guard against unbounded recursion over deeply nested ASTs: emitting a
 * 60k-deep expression tree overflows the C stack long before it overflows
 * anything else. */
#define CG_MAX_DEPTH 3000
#define CG_LOOP_SCAN_BUDGET 65536

/* One symbol-table slot. `module` is empty for top-level and library symbols,
 * and holds the module name for module-scoped ones. */
typedef struct {
    ForgeStr module;
    ForgeStr name;
    void *value;
} CgSlot;

/* Open-addressed map keyed by (module, name). Replaces the linear scans (and
 * the modules x functions nested loop) that made every identifier lookup
 * proportional to the size of the program. */
typedef struct {
    CgSlot *slots;
    size_t cap; /* power of two, 0 when empty */
} CgMap;

typedef struct { bool visiting, ready; size_t strings; } CaptureShape;

typedef struct {
    const ForgeType *type;
    size_t parent; /* One-based index of the previous visible declaration. */
    bool in_frame;
} CoroSlot;


typedef struct {
    FILE *out;
    int indent;
    Program *prog;
    const char *state_prefix;
    struct ForgeLocal { ForgeStr name; size_t coro_slot; } *locals;
    size_t local_count;
    size_t local_cap;
    ForgeLocalIndex local_index;
    ForgeStdLookup std;
    CgMap fn_map;      /* (module, name) -> FnDecl*  */
    CgMap const_map;   /* ("", name)      -> ConstDecl* */
    CgMap process_map;
    size_t process_probes;
    CgMap capture_structs; /* Built on first aggregate capture. */
    size_t move_temp;
    /* Live compiler-released resources, innermost last. A unique pointer per
     * binding keeps cleanup correct when an inner binding shadows the name. */
    struct CgRelease { uint32_t decl_id; const char *release; int64_t failure; size_t id; } *releases;
    size_t release_count, release_cap, loop_releases;
    char private_prefix[sizeof(size_t) * CHAR_BIT + 24];
    const char *module_prefix;
    CaptureShape *capture_shapes;
    bool capture_helper_emitted;
    ForgeStr current_module;
    int depth;            /* current AST recursion depth */
    int label_seq;        /* generator for unique generated C labels */
    int continue_label;   /* >0: `continue` must jump to __forge_cont_N */
    size_t process_index, next_coro_slot;
    const CoroSlot *coro_slots;
    int resume_step;
    Expr *received;
    bool prove_loop_increments; /* plain native/library functions only */
    size_t loop_scan_left;      /* fail closed when nested scans exhaust it */
    Stmt *safe_increment;       /* one guard-dominated assignment, never ADD globally */
    ForgeStr safe_view_at_view;
    ForgeStr safe_view_at_index;
    struct { ForgeStr parameter; char name[64]; } invariant_mods[8];
    size_t invariant_mod_count;
    uint32_t expansion;
} Codegen;
_Static_assert(offsetof(struct ForgeLocal, name) == 0, "local index requires a leading name");

/* Match x*C[+K] % (2^k-1) with a local integer x and positive constants.
 * The emitted helper guards the fold's nonnegative range and signed-product
 * bound; its fallback keeps the original wrapping arithmetic and signed mod. */
static bool cg_mersenne_modmul(Codegen *cg, Expr *e, Expr **value,
                               int64_t *multiplier, int64_t *modulus,
                               int64_t *addend, unsigned *shift);

static void cg_enter(Codegen *cg) {
    if (++cg->depth > CG_MAX_DEPTH)
        forge_die("expression or statement nesting too deep (max "
                  "3000); simplify the source");
}

static void cg_leave(Codegen *cg) { cg->depth--; }

static void cg_begin_function(Codegen *cg) {
    forge_local_truncate(&cg->local_index, 0);
    cg->local_count = 0;
    cg->release_count = 0;
    cg->loop_releases = 0;
    cg->continue_label = 0;
    cg->next_coro_slot = 0;
    cg->resume_step = 0;
    cg->received = NULL;
    cg->depth = 0;
    cg->prove_loop_increments = false;
    cg->loop_scan_left = CG_LOOP_SCAN_BUDGET;
    cg->safe_increment = NULL;
    cg->safe_view_at_view = (ForgeStr){0};
    cg->safe_view_at_index = (ForgeStr){0};
    cg->invariant_mod_count = 0;
}

static uint64_t cg_key_hash(ForgeStr module, ForgeStr name) {
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < module.len; i++) {
        h ^= (unsigned char)module.data[i];
        h *= 1099511628211ULL;
    }
    h ^= 0xff;
    h *= 1099511628211ULL;
    for (size_t i = 0; i < name.len; i++) {
        h ^= (unsigned char)name.data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void cg_map_init(CgMap *m, size_t expected) {
    if (!expected) return;
    size_t maximum = SIZE_MAX / sizeof(CgSlot);
    if (expected > (maximum - 1) / 2) forge_die("too many codegen symbols");
    size_t needed = expected * 2 + 1;
    size_t cap = 16;
    while (cap < needed) {
        if (cap > maximum / 2) forge_die("too many codegen symbols");
        cap *= 2;
    }
    m->slots = (CgSlot *)calloc(cap, sizeof(CgSlot));
    if (!m->slots) forge_die("out of memory");
    m->cap = cap;
}

static void *cg_map_get(const CgMap *m, ForgeStr module, ForgeStr name) {
    if (!m->cap) return NULL;
    size_t mask = m->cap - 1;
    size_t i = (size_t)cg_key_hash(module, name) & mask;
    for (size_t probe = 0; probe < m->cap; probe++) {
        CgSlot *slot = &m->slots[(i + probe) & mask];
        if (!slot->value) return NULL;
        if (forge_str_eq(slot->module, module) && forge_str_eq(slot->name, name))
            return slot->value;
    }
    return NULL;
}

/* First writer wins, matching the "first match in declaration order" behaviour
 * of the linear scans this replaces. */
static void cg_map_put(CgMap *m, ForgeStr module, ForgeStr name, void *value) {
    if (!m->cap || !value) return;
    size_t mask = m->cap - 1;
    size_t i = (size_t)cg_key_hash(module, name) & mask;
    for (size_t probe = 0; probe < m->cap; probe++) {
        CgSlot *slot = &m->slots[(i + probe) & mask];
        if (!slot->value) {
            slot->module = module;
            slot->name = name;
            slot->value = value;
            return;
        }
        if (forge_str_eq(slot->module, module) && forge_str_eq(slot->name, name))
            return;
    }
    forge_die("symbol table full");
}

static void cg_map_free(CgMap *m) {
    free(m->slots);
    m->slots = NULL;
    m->cap = 0;
}

static FnDecl *lookup_module_fn(Codegen *cg, ForgeStr module, ForgeStr name) {
    if (module.len == 0) return NULL;
    return (FnDecl *)cg_map_get(&cg->fn_map, module, name);
}

static FnDecl *cg_lookup_fn(Codegen *cg, ForgeStr name) {
    FnDecl *fn = cg_map_get(&cg->fn_map, forge_str(""), name);
    if (!fn && cg->prog->library.present)
        fn = lookup_module_fn(cg, cg->prog->library.name, name);
    return fn;
}

static size_t fn_param_count(FnDecl *fn) {
    size_t n = 0;
    if (!fn) return 0;
    for (Param *p = fn->params; p; p = p->next) n++;
    return n;
}

static FnDecl *cg_resolve_fn_ref(Codegen *cg, ForgeStr name) {
    FnDecl *fn = cg_lookup_fn(cg, name);
    if (fn) return fn;
    if (cg->current_module.len > 0)
        return lookup_module_fn(cg, cg->current_module, name);
    return NULL;
}

static const char *private_prefix(Codegen *cg);

static void emit_module_symbol(Codegen *cg, ForgeStr module, ForgeStr name) {
    if (!cg->module_prefix) {
        cg->module_prefix = "";
        for (size_t i = 0; i < cg->prog->source_count; ++i) {
            if (strstr(cg->prog->source_files[i]->text, "frmod")) {
                cg->module_prefix = private_prefix(cg);
                break;
            }
        }
    }
    fputs(cg->module_prefix, cg->out);
    forge_emit_module_symbol(cg->out, module, name);
}

static void emit_library_symbol(FILE *out, ForgeStr library, ForgeStr name) {
    char symbol[128];
    forge_lib_mangle(symbol, sizeof(symbol), library, name);
    fputs(symbol, out);
}

static void emit_fn_c_symbol(Codegen *cg, ForgeStr name, FnDecl *fn) {
    if (cg->current_module.len > 0 &&
        lookup_module_fn(cg, cg->current_module, name) == fn) {
        emit_module_symbol(cg, cg->current_module, name);
    } else if (cg->prog->library.present && lookup_module_fn(cg, cg->prog->library.name, name) == fn) {
        emit_library_symbol(cg->out, cg->prog->library.name, name);
    } else {
        fprintf(cg->out, "%.*s", (int)name.len, name.data);
    }
}

static void emit_expr(Codegen *cg, Expr *e);

static int emit_thread_call(Codegen *cg, ForgeStr name, Expr **args, size_t arg_count) {
    if (forge_str_eq(name, forge_str("thread_spawn")) && arg_count == 2) {
        Expr *fn_expr = args[0];
        if (fn_expr->kind != EXPR_IDENT) {
            fprintf(stderr, "forge: thread_spawn requires a function name\n");
            exit(1);
        }
        ForgeStr fn_name = fn_expr->as.ident;
        FnDecl *fn = cg_resolve_fn_ref(cg, fn_name);
        if (!fn || fn_param_count(fn) != 1) {
            fprintf(stderr, "forge: thread_spawn(fn, arg) requires fn(arg: int): int\n");
            exit(1);
        }
        fputs("fr_threading_spawn((fr_threading_fn1_t)", cg->out);
        emit_fn_c_symbol(cg, fn_name, fn);
        fputs(", ", cg->out);
        emit_expr(cg, args[1]);
        fputc(')', cg->out);
        return 1;
    }

    if (forge_str_eq(name, forge_str("thread_spawn_indexed")) && arg_count == 2) {
        Expr *fn_expr = args[0];
        if (fn_expr->kind != EXPR_IDENT) {
            fprintf(stderr, "forge: thread_spawn_indexed requires a function name\n");
            exit(1);
        }
        ForgeStr fn_name = fn_expr->as.ident;
        FnDecl *fn = cg_resolve_fn_ref(cg, fn_name);
        if (!fn || fn_param_count(fn) != 2) {
            fprintf(stderr, "forge: thread_spawn_indexed(fn, n) requires fn(id: int, total: int): int\n");
            exit(1);
        }
        fputs("fr_threading_spawn_indexed((fr_threading_fn2_t)", cg->out);
        emit_fn_c_symbol(cg, fn_name, fn);
        fputs(", ", cg->out);
        emit_expr(cg, args[1]);
        fputc(')', cg->out);
        return 1;
    }

    return 0;
}

static ConstDecl *cg_find_const(Codegen *cg, ForgeStr name) {
    return (ConstDecl *)cg_map_get(&cg->const_map, forge_str(""), name);
}

static ProcessDecl *find_process(Codegen *cg, ForgeStr name) {
    ProcessDecl *processes = cg->prog->processes;
    size_t count = cg->prog->process_count;
    ForgeStr scope = forge_str("");
    if (!cg->process_map.cap) {
        if (count <= 32 || cg->process_probes / 4 < count) {
            size_t i = 0;
            while (i < count && !forge_str_eq(processes[i].name, name)) i++;
            if (count > 32) cg->process_probes += i + (i < count);
            return i < count ? &processes[i] : NULL;
        }
        cg_map_init(&cg->process_map, count);
        for (size_t i = 0; i < count; i++)
            cg_map_put(&cg->process_map, scope, processes[i].name, &processes[i]);
    }
    return cg_map_get(&cg->process_map, scope, name);
}

static int cg_is_local(Codegen *cg, ForgeStr name) {
    return forge_local_find(&cg->local_index, cg->locals, cg->local_count, sizeof(*cg->locals), name) != SIZE_MAX;
}

/* Index every function and const once, up front, so emission never rescans. */
static void cg_build_symbols(Codegen *cg) {
    Program *prog = cg->prog;
    ForgeStr top = forge_str("");
    size_t n = prog->fn_count;
    if (prog->library.present) {
        if (prog->library.fn_count > SIZE_MAX - n) forge_die("too many codegen symbols");
        n += prog->library.fn_count;
    }
    for (size_t i = 0; i < prog->module_count; i++) {
        if (prog->modules[i].fn_count > SIZE_MAX - n) forge_die("too many codegen symbols");
        n += prog->modules[i].fn_count;
    }
    cg_map_init(&cg->fn_map, n);
    cg_map_init(&cg->const_map, prog->const_count);

    /* externs are included too: their declared return type is what tells us
     * how to print/consume their result. */
    for (size_t i = 0; i < prog->fn_count; i++)
        cg_map_put(&cg->fn_map, top, prog->functions[i].name, &prog->functions[i]);
    if (prog->library.present) {
        for (size_t i = 0; i < prog->library.fn_count; i++)
            cg_map_put(&cg->fn_map, prog->library.name, prog->library.functions[i].name,
                       &prog->library.functions[i]);
    }
    for (size_t i = 0; i < prog->module_count; i++) {
        FileModule *mod = &prog->modules[i];
        for (size_t j = 0; j < mod->fn_count; j++)
            cg_map_put(&cg->fn_map, mod->name, mod->functions[j].name, &mod->functions[j]);
    }
    for (size_t i = 0; i < prog->const_count; i++)
        cg_map_put(&cg->const_map, top, prog->consts[i].name, &prog->consts[i]);
}

static void cg_free_symbols(Codegen *cg) {
    free(cg->capture_shapes);
    cg_map_free(&cg->fn_map);
    cg_map_free(&cg->const_map);
    cg_map_free(&cg->process_map);
    cg_map_free(&cg->capture_structs);
    forge_local_free(&cg->local_index);
    forge_std_lookup_free(&cg->std);
}

static const struct CgRelease *cg_release_of(Codegen *cg, uint32_t decl_id) {
    for (size_t i = cg->release_count; i--;)
        if (cg->releases[i].decl_id == decl_id) return &cg->releases[i];
    return NULL;
}

static void cg_push_local(Codegen *cg, ForgeStr name) {
    cg->locals = forge_array_reserve(cg->locals, cg->local_count,
        &cg->local_cap, sizeof(*cg->locals), 8);
    cg->locals[cg->local_count].name = name;
    cg->local_count++;
    forge_local_push(&cg->local_index, name);
}

static void cg_push_params(Codegen *cg, Param *params) {
    for (Param *p = params; p; p = p->next) cg_push_local(cg, p->name);
}

static ForgeTypeKind checked_kind(Codegen *cg, Expr *e) {
    return expr_facts(cg->prog, cg->expansion, e).type.kind;
}

/* Automatic temporaries share C's namespace with callable Forge functions. */
static const char *private_prefix(Codegen *cg) {
    if (!cg->private_prefix[0]) {
        strcpy(cg->private_prefix, "__forge_tmp0_");
        for (;;) {
            size_t len = strlen(cg->private_prefix), zeros = 0, ones = 0;
            bool used = false;
            for (size_t i = 0; i < cg->prog->source_count; ++i) {
                const char *p = cg->prog->source_files[i]->text;
                while ((p = strstr(p, cg->private_prefix)) != NULL) {
                    used = true;
                    zeros += p[len] == '0';
                    ones += p[len] == '1';
                    ++p;
                }
            }
            if (!used) break;
            /* The rarer next digit removes at least half the remaining matches. */
            cg->private_prefix[len] = zeros <= ones ? '0' : '1';
            cg->private_prefix[len + 1] = '\0';
            if (!zeros || !ones) break;
        }
    }
    return cg->private_prefix;
}

static void emit_slot(Codegen *cg, size_t slot) {
    if (cg->coro_slots[slot].in_frame) fprintf(cg->out, "%s_v%zu", cg->state_prefix, slot);
    else fprintf(cg->out, "%sv%zu", private_prefix(cg), slot);
}

static void emit_binding(Codegen *cg, ForgeStr name) {
    if (cg->state_prefix) {
        size_t i = forge_local_find(&cg->local_index, cg->locals, cg->local_count,
                                    sizeof(*cg->locals), name);
        if (i != SIZE_MAX) {
            emit_slot(cg, cg->locals[i].coro_slot);
            return;
        }
    }
    fprintf(cg->out, "%.*s", (int)name.len, name.data);
}

static void emit_qualified_symbol(Codegen *cg, ForgeStr module, ForgeStr name, bool declared) {
    /* fn_map only gives non-empty qualifiers to file modules and this program's library. */
    bool declared_file = declared && (!cg->prog->library.present ||
                                      !forge_str_eq(module, cg->prog->library.name));
    if (declared_file || forge_import_is_file_module(cg->prog, module))
        emit_module_symbol(cg, module, name);
    else
        emit_library_symbol(cg->out, module, name);
}

/* The declared FFI parameter carries either an integer cookie or a pointer.
 * A prebuilt library supplies its own C prototype. */
static bool emit_callback_argument(Codegen *cg, Expr *arg, Param *param) {
    ForgeStr module = {0}, name;
    if (arg->kind == EXPR_IDENT) {
        name = arg->as.ident;
        if (cg_is_local(cg, name) || cg_find_const(cg, name)) return false;
        if (lookup_module_fn(cg, cg->current_module, name)) module = cg->current_module;
        else if (!cg_lookup_fn(cg, name)) return false;
    } else if (arg->kind == EXPR_FIELD && arg->as.field.base->kind == EXPR_IDENT) {
        module = arg->as.field.base->as.ident;
        name = arg->as.field.field;
        if (cg_is_local(cg, module) || !lookup_module_fn(cg, module, name)) return false;
    } else return false;
    if (param && param->type.kind == TY_INT) fputs("(int64_t)(intptr_t)", cg->out);
    if (param && param->type.kind == TY_PTR) fputs("(void *)", cg->out);
    if (module.len) emit_qualified_symbol(cg, module, name, true);
    else emit_fn_c_symbol(cg, name, cg_lookup_fn(cg, name));
    return true;
}

static void emit_call_arguments(Codegen *cg, Expr **args, size_t count, FnDecl *fn) {
    Param *param = fn ? fn->params : NULL;
    for (size_t i = 0; i < count; ++i) {
        if (i) fputc(',', cg->out);
        if (!emit_callback_argument(cg, args[i], param)) emit_expr(cg, args[i]);
        if (param) param = param->next;
    }
}
static void cg_indent(Codegen *cg) {
    for (int i = 0; i < cg->indent; i++) fputs("    ", cg->out);
}

static void cg_line(Codegen *cg, const char *fmt, ...) {
    cg_indent(cg);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(cg->out, fmt, ap);
    va_end(ap);
    fputc('\n', cg->out);
}

static const char *c_type(ForgeType ty) {
    switch (ty.kind) {
    case TY_INT: return "int64_t";
    case TY_FLOAT: return "double";
    case TY_BOOL: return "int";
    case TY_STRING: return "const char*";
    case TY_PTR: return "void*";
    case TY_STRUCT:
        fprintf(stderr, "forge: internal error: use c_type_name for struct types\n");
        return "void*";
    default: return "void";
    }
}

static void c_type_name(FILE *out, ForgeType ty) {
    if (ty.kind == TY_STRUCT) {
        fprintf(out, "%.*s", (int)ty.struct_name.len, ty.struct_name.data);
    } else {
        fputs(c_type(ty), out);
    }
}

/* Emit `s` as a C string literal, escaping everything the C compiler could
 * misread. Shared by expression strings and const declarations so both paths
 * stay in sync. */
static void emit_c_string_literal(FILE *out, ForgeStr s) {
    static const char escapes[128] = {
        ['"'] = '"', ['\\'] = '\\', ['?'] = '?', /* avoid C trigraphs */
        ['\n'] = 'n', ['\t'] = 't', ['\r'] = 'r', ['\a'] = 'a',
        ['\b'] = 'b', ['\f'] = 'f', ['\v'] = 'v'
    };
    char buffer[256];
    size_t used = 0;
    buffer[used++] = '"';
    for (size_t i = 0; i < s.len; ++i) {
        /* Reserve room for a four-byte octal escape and the closing quote. */
        if (used > sizeof(buffer) - 5) {
            fwrite(buffer, 1, used, out);
            used = 0;
        }
        unsigned char c = (unsigned char)s.data[i];
        if (c < sizeof(escapes) && escapes[c]) {
            buffer[used++] = '\\';
            buffer[used++] = escapes[c];
        } else if (c < 0x20 || c >= 0x7f) {
            /* Three octal digits keep a following digit in its own character. */
            buffer[used++] = '\\';
            buffer[used++] = (char)('0' + (c >> 6));
            buffer[used++] = (char)('0' + ((c >> 3) & 7));
            buffer[used++] = (char)('0' + (c & 7));
        } else {
            buffer[used++] = (char)c;
        }
    }
    buffer[used++] = '"';
    fwrite(buffer, 1, used, out);
}

static void emit_stmts(Codegen *cg, Stmt *s, const char *proc_var, bool in_coro);
static void emit_expr_inner(Codegen *cg, Expr *e);

static void emit_expr(Codegen *cg, Expr *e) {
    cg_enter(cg);
    emit_expr_inner(cg, e);
    cg_leave(cg);
}

static void emit_c_int_literal(FILE *out, int64_t value) {
    if (value == INT64_MIN) fputs("INT64_MIN", out);
    else if (value < 0) fprintf(out, "(-INT64_C(%lld))", (long long)-value);
    else fprintf(out, "INT64_C(%lld)", (long long)value);
}

static void emit_c_float_literal(FILE *out, double value) {
    char literal[64];
    snprintf(literal, sizeof(literal), "%.17g", value);
    fputs(literal, out);
    if (!strpbrk(literal, ".eE")) fputs(".0", out);
}

static void emit_expr_inner(Codegen *cg, Expr *e) {
    switch (e->kind) {
    case EXPR_INT:
        emit_c_int_literal(cg->out, e->as.int_val);
        break;
    case EXPR_FLOAT:
        emit_c_float_literal(cg->out, e->as.float_val);
        break;
    case EXPR_BOOL:
        fprintf(cg->out, "%s", e->as.bool_val ? "1" : "0");
        break;
    case EXPR_STRING:
        emit_c_string_literal(cg->out, e->as.string_val);
        break;
    case EXPR_IDENT: {
        ExprFacts facts = expr_facts(cg->prog, cg->expansion, e);
        if (!facts.expansion_id) emit_binding(cg, e->as.ident);
        else {
            Expr *value = cg->prog->consts[facts.decl_id - 1].value;
            if (value->kind <= EXPR_STRING)
                fprintf(cg->out, "forge_const_%.*s", (int)e->as.ident.len, e->as.ident.data);
            else {
                uint32_t parent = cg->expansion;
                cg->expansion = facts.expansion_id;
                emit_expr(cg, value);
                cg->expansion = parent;
            }
        }
        break;
    }
    case EXPR_MOVE:
        if (e->as.move_expr && e->as.move_expr->kind == EXPR_IDENT) {
            ForgeStr name = e->as.move_expr->as.ident;
            const struct CgRelease *handle = cg_release_of(cg,
                expr_facts(cg->prog, cg->expansion, e->as.move_expr).decl_id);
            if (handle) {
                fprintf(cg->out, "%smove_handle(&", private_prefix(cg));
                emit_binding(cg, name);
                fprintf(cg->out, ", INT64_C(%lld))", (long long)handle->failure);
                break;
            }
            if (e->type.kind == TY_STRUCT)
                fprintf(cg->out, "%smove_record_%.*s(&", private_prefix(cg), (int)e->type.struct_name.len,
                        e->type.struct_name.data);
            else
                fprintf(cg->out, "%smove_string(&", private_prefix(cg));
            emit_binding(cg, name);
            fputc(')', cg->out);
        } else {
            emit_expr(cg, e->as.move_expr);
        }
        break;
    case EXPR_BINARY: {
        ExprFacts facts = expr_facts(cg->prog, cg->expansion, e);
        ForgeTypeKind arithmetic = facts.native_generic ? TY_VOID : facts.type.kind;
        Expr *mersenne_value;
        int64_t mersenne_multiplier, mersenne_modulus, mersenne_addend;
        unsigned mersenne_shift;
        if (cg_mersenne_modmul(cg, e, &mersenne_value, &mersenne_multiplier,
                               &mersenne_modulus, &mersenne_addend, &mersenne_shift)) {
            fputs(mersenne_addend ? "__forge_mersenne_modmuladd_i64(" :
                                    "__forge_mersenne_modmul_i64(", cg->out);
            emit_expr(cg, mersenne_value);
            if (mersenne_addend) {
                fprintf(cg->out, ", INT64_C(%lld), INT64_C(%lld), INT64_C(%lld), %u)",
                        (long long)mersenne_multiplier, (long long)mersenne_addend,
                        (long long)mersenne_modulus, mersenne_shift);
            } else
                fprintf(cg->out, ", INT64_C(%lld), INT64_C(%lld), %u)",
                        (long long)mersenne_multiplier, (long long)mersenne_modulus,
                        mersenne_shift);
            break;
        }
        if (e->as.binary.op == BIN_MOD && e->as.binary.right->kind == EXPR_IDENT) {
            bool emitted = false;
            for (size_t i = 0; i < cg->invariant_mod_count; i++) {
                if (!forge_str_eq(e->as.binary.right->as.ident,
                                  cg->invariant_mods[i].parameter)) continue;
                if (arithmetic != TY_INT) break;
                fputs("__forge_mod_invariant(", cg->out);
                emit_expr(cg, e->as.binary.left);
                fprintf(cg->out, ", %s)", cg->invariant_mods[i].name);
                emitted = true;
                break;
            }
            if (emitted) break;
        }
        const char *op = "?";
        switch (e->as.binary.op) {
        case BIN_ADD: op = "+"; break;
        case BIN_SUB: op = "-"; break;
        case BIN_MUL: op = "*"; break;
        case BIN_DIV: op = "/"; break;
        case BIN_MOD: op = "%"; break;
        case BIN_EQ: op = "=="; break;
        case BIN_NE: op = "!="; break;
        case BIN_LT: op = "<"; break;
        case BIN_LE: op = "<="; break;
        case BIN_GT: op = ">"; break;
        case BIN_GE: op = ">="; break;
        case BIN_AND: op = "&&"; break;
        case BIN_OR: op = "||"; break;
        }
        static const struct { const char *generic, *integer, *floating; } helpers[] = {
            [BIN_ADD] = {"FORGE_ADD", "__forge_add_i64", "__forge_add_f64"},
            [BIN_SUB] = {"FORGE_SUB", "__forge_sub_i64", "__forge_sub_f64"},
            [BIN_MUL] = {"FORGE_MUL", "__forge_mul_i64", "__forge_mul_f64"},
            [BIN_DIV] = {"FORGE_DIV", "__forge_div_i64", "__forge_div_f64"},
            [BIN_MOD] = {"FORGE_MOD", "__forge_mod_i64", "FORGE_MOD"},
        };
        BinOp operation = e->as.binary.op;
        if ((unsigned)operation < sizeof(helpers) / sizeof(helpers[0])) {
            Expr *right = e->as.binary.right;
            bool direct_positive_division =
                (e->as.binary.op == BIN_MOD || e->as.binary.op == BIN_DIV) &&
                right->kind == EXPR_INT && right->as.int_val > 0 &&
                arithmetic == TY_INT;
            if (direct_positive_division) {
                /* A positive divisor cannot trigger Forge's zero or
                 * INT64_MIN/-1 division traps. Let C lower this constant
                 * operation while keeping every other case checked. */
                fputc('(', cg->out);
                emit_expr(cg, e->as.binary.left);
                fputs(e->as.binary.op == BIN_MOD ? " % " : " / ", cg->out);
                emit_expr(cg, right);
                fputc(')', cg->out);
            } else {
                ForgeTypeKind kind = arithmetic;
                const char *helper = kind == TY_INT ? helpers[operation].integer :
                                     kind == TY_FLOAT ? helpers[operation].floating : helpers[operation].generic;
                fprintf(cg->out, "%s(", helper);
                emit_expr(cg, e->as.binary.left);
                fputs(", ", cg->out);
                emit_expr(cg, right);
                fputc(')', cg->out);
            }
        } else {
            fputc('(', cg->out);
            emit_expr(cg, e->as.binary.left);
            fprintf(cg->out, " %s ", op);
            emit_expr(cg, e->as.binary.right);
            fputc(')', cg->out);
        }
        break;
    }
    case EXPR_CALL: {
        ForgeStr name = e->as.call.name;
        if (forge_str_eq(name, forge_str("int")) || forge_str_eq(name, forge_str("bool"))) {
            fputs(forge_str_eq(name, forge_str("bool")) ? "((int64_t)!!(" : "((int64_t)(", cg->out);
            emit_expr(cg, e->as.call.args[0]);
            fputs("))", cg->out);
            break;
        }
        if (forge_str_eq(name, forge_str("!print_arg"))) {
            fputs("FORGE_PRINT_AUTO(", cg->out);
            emit_expr(cg, e->as.call.args[0]);
            fputc(')', cg->out);
            break;
        }
        if ((forge_str_eq(name, forge_str("process_self")) ||
             forge_str_eq(name, forge_str("process_id"))) && !cg_resolve_fn_ref(cg, name)) {
            size_t process = cg->process_index;
            if (e->as.call.arg_count == 1) {
                ForgeStr dest = e->as.call.args[0]->as.ident;
                ProcessDecl *target = find_process(cg, dest);
                if (!target) forge_die("unknown process");
                process = (size_t)(target - cg->prog->processes);
            }
            fprintf(cg->out, "fr_process_handle(%sp%zu)", private_prefix(cg), process);
            break;
        }
        if (emit_thread_call(cg, name, e->as.call.args, e->as.call.arg_count)) break;
        const char *mapped_name = forge_std_lookup_c_name(&cg->std, name);
        const ForgeStdFn *effect = forge_std_lookup(&cg->std, name);
        const struct CgRelease *released = effect && effect->effect == EFFECT_RELEASE &&
            e->as.call.arg_count == 1 && e->as.call.args[0]->kind == EXPR_IDENT
            ? cg_release_of(cg, expr_facts(cg->prog, cg->expansion, e->as.call.args[0]).decl_id) : NULL;
        if (released) {
            /* An explicit release leaves the no-owner sentinel for scope exit. */
            fprintf(cg->out, "(%s(", mapped_name);
            emit_binding(cg, e->as.call.args[0]->as.ident);
            fputs("), ", cg->out);
            emit_binding(cg, e->as.call.args[0]->as.ident);
            fprintf(cg->out, " = INT64_C(%lld))", (long long)released->failure);
            break;
        }
        if (mapped_name && strcmp(mapped_name, "fr_str_view_at") == 0 &&
            cg->safe_view_at_view.len && e->as.call.arg_count == 2 &&
            e->as.call.args[0]->kind == EXPR_IDENT &&
            e->as.call.args[1]->kind == EXPR_IDENT &&
            forge_str_eq(e->as.call.args[0]->as.ident, cg->safe_view_at_view) &&
            forge_str_eq(e->as.call.args[1]->as.ident, cg->safe_view_at_index)) {
            fputs("fr_detail_str_view_at_unchecked(", cg->out);
            emit_expr(cg, e->as.call.args[0]);
            fputc(',', cg->out);
            emit_expr(cg, e->as.call.args[1]);
            fputc(')', cg->out);
            break;
        }
        if (expr_is_builtin_println(e)) {
            fputs("({ ", cg->out);
            for (size_t i = 0; i < e->as.call.arg_count; i++) {
                Expr *arg = e->as.call.args[i];
                if (i > 0) fputs(" ", cg->out);
                fputs("FORGE_PRINT_AUTO(", cg->out);
                emit_expr(cg, arg);
                fputs("); ", cg->out);
            }
            fputs("fr_println(); })", cg->out);
            break;
        }
        FnDecl *mod_fn = cg->current_module.len > 0
                             ? lookup_module_fn(cg, cg->current_module, name)
                             : NULL;
        FnDecl *fn = mod_fn ? mod_fn : cg_lookup_fn(cg, name);
        if (!mapped_name && !fn) mapped_name = e->as.call.implicit_io_target;
        if (mapped_name && strcmp(mapped_name, "fr_str_len") == 0) {
            fprintf(cg->out, "%stext_len(", private_prefix(cg));
        } else if (mapped_name && strcmp(mapped_name, "fr_str_char_at") == 0) {
            fprintf(cg->out, "%stext_byte(", private_prefix(cg));
        } else if (mapped_name) {
            fprintf(cg->out, "%s(", mapped_name);
        } else if (fn) {
            emit_fn_c_symbol(cg, name, fn);
            fputc('(', cg->out);
        } else {
            fprintf(cg->out, "%.*s(", (int)name.len, name.data);
        }
        emit_call_arguments(cg, e->as.call.args, e->as.call.arg_count, fn);
        fputc(')', cg->out);
        break;
    }
    case EXPR_RECV:
        if (e != cg->received) forge_die("internal error: missing coroutine receive continuation");
        if (e->type.kind == TY_STRING)
            fprintf(cg->out, "((const char *)%smsg.payload)", private_prefix(cg));
        else fprintf(cg->out, "%smsg.value", private_prefix(cg));
        break;
    case EXPR_QUAL_CALL: {
        FnDecl *qfn = lookup_module_fn(cg, e->as.qual_call.module, e->as.qual_call.name);
        emit_qualified_symbol(cg, e->as.qual_call.module, e->as.qual_call.name, qfn != NULL);
        fputc('(', cg->out);
        emit_call_arguments(cg, e->as.qual_call.args, e->as.qual_call.arg_count, qfn);
        fputc(')', cg->out);
        break;
    }
    case EXPR_INDEX: {
        if (expr_facts(cg->prog, cg->expansion, e).index_base_kind != TY_PTR) {
            if (expr_facts(cg->prog, cg->expansion, e).index_base_kind == TY_STRING) fprintf(cg->out, "%stext_byte(", private_prefix(cg));
            else fprintf(cg->out, "%sindex_opaque(", private_prefix(cg));
            emit_expr(cg, e->as.index.base);
            fputs(", ", cg->out);
            emit_expr(cg, e->as.index.index);
            fputc(')', cg->out);
        } else {
            fputs("((int64_t*)", cg->out);
            emit_expr(cg, e->as.index.base);
            fputs(")[", cg->out);
            emit_expr(cg, e->as.index.index);
            fputs("]", cg->out);
        }
        break;
    }
    case EXPR_FIELD:
        emit_expr(cg, e->as.field.base);
        fprintf(cg->out, ".%.*s", (int)e->as.field.field.len, e->as.field.field.data);
        break;
    }
}

typedef struct {
    CoroSlot *slots;
    size_t count, capacity, before_last_suspend;
    bool awaits, receives;
} CoroLayout;

static size_t layout_slot(CoroLayout *layout, const ForgeType *type, size_t parent) {
    layout->slots = forge_array_reserve(layout->slots, layout->count, &layout->capacity,
                                        sizeof(*layout->slots), 8);
    layout->slots[layout->count++] = (CoroSlot){.type = type, .parent = parent};
    return layout->count;
}

static void layout_suspend(CoroLayout *layout, size_t active) {
    layout->before_last_suspend = layout->count;
    while (active) {
        CoroSlot *slot = &layout->slots[active - 1];
        if (slot->in_frame) break; /* Its ancestors were marked on the same walk. */
        slot->in_frame = true;
        active = slot->parent;
    }
}

static Expr *received_expr(Stmt *s) {
    Expr *e = NULL;
    switch (s->kind) {
    case STMT_LET: e = s->as.let.init; break;
    case STMT_ASSIGN: e = s->as.assign.value; break;
    case STMT_RETURN: e = s->as.ret; break;
    case STMT_EXPR: e = s->as.expr; break;
    default: break;
    }
    return e && e->kind == EXPR_RECV ? e : NULL;
}


static size_t layout_stmts(CoroLayout *layout, Stmt *s, size_t active) {
    for (; s; s = s->next) {
        if (received_expr(s)) {
            layout->receives = true;
            layout_suspend(layout, active);
        }
        switch (s->kind) {
        case STMT_LET: active = layout_slot(layout, &s->as.let.type, active); break;
        case STMT_AWAIT:
            layout->awaits = true;
            layout_suspend(layout, active);
            break;
        case STMT_YIELD: layout_suspend(layout, active); break;
        case STMT_IF:
            layout_stmts(layout, s->as.if_stmt.then_br->first, active);
            if (s->as.if_stmt.else_br) layout_stmts(layout, s->as.if_stmt.else_br->first, active);
            break;
        case STMT_FOR: {
            size_t loop = layout_stmts(layout, s->as.for_stmt.init, active);
            layout_stmts(layout, s->as.for_stmt.body->first, loop);
            layout_stmts(layout, s->as.for_stmt.step, loop);
            break;
        }
        case STMT_WHILE: layout_stmts(layout, s->as.while_stmt.body->first, active); break;
        case STMT_BLOCK: layout_stmts(layout, s->as.block->first, active); break;
        case STMT_MATCH:
            for (MatchArm *a = s->as.match_stmt.arms; a; a = a->next)
                layout_stmts(layout, a->body->first, active);
            break;
        default: break;
        }
    }
    return active;
}

static void bind_coro_slot(Codegen *cg, ForgeStr name) {
    cg_push_local(cg, name);
    cg->locals[cg->local_count - 1].coro_slot = cg->next_coro_slot++;
}

static void emit_coro_let(Codegen *cg, Stmt *s) {
    bool in_frame = cg->coro_slots[cg->next_coro_slot].in_frame;
    if (!s->as.let.init && in_frame) {
        bind_coro_slot(cg, s->as.let.name);
        return;
    }
    cg_indent(cg);
    if (!in_frame) {
        c_type_name(cg->out, s->as.let.type);
        fputc(' ', cg->out);
    }
    emit_slot(cg, cg->next_coro_slot);
    if (s->as.let.init) {
        fputs(" = ", cg->out);
        emit_expr(cg, s->as.let.init);
    } else {
        fputs(" = {0}", cg->out);
    }
    fputs(";\n", cg->out);
    bind_coro_slot(cg, s->as.let.name);
}

static void coro_symbol(Codegen *cg, ForgeStr name, const char *suffix) {
    fprintf(cg->out, "%sc%zu_%.*s_%s", private_prefix(cg), cg->process_index,
            (int)name.len, name.data, suffix);
}

static void coro_spawn_signature(Codegen *cg, CoroDecl *coro) {
    fputs("static void ", cg->out);
    coro_symbol(cg, coro->name, "spawn");
    fprintf(cg->out, "(fr_process_t *%sproc", private_prefix(cg));
    size_t i = 0;
    for (Param *p = coro->params; p; p = p->next, i++) {
        fputs(", ", cg->out);
        c_type_name(cg->out, p->type);
        fprintf(cg->out, " %sarg%zu", private_prefix(cg), i);
    }
    fputc(')', cg->out);
}

/* Once published, a child can outlive the spawning coroutine's arena.
 * Store captured strings in the same allocation the scheduler already owns. */
static void emit_capture_helper(Codegen *cg);

static size_t capture_struct_index(Codegen *cg, ForgeType type) {
    if (!cg->prog->struct_count) return SIZE_MAX;
    ForgeStr scope = forge_str("");
    if (!cg->capture_structs.cap) {
        cg_map_init(&cg->capture_structs, cg->prog->struct_count);
        for (size_t i = 0; i < cg->prog->struct_count; ++i)
            cg_map_put(&cg->capture_structs, scope, cg->prog->structs[i].name, &cg->prog->structs[i]);
    }
    StructDecl *sd = cg_map_get(&cg->capture_structs, scope, type.struct_name);
    return sd ? (size_t)(sd - cg->prog->structs) : SIZE_MAX;
}

static size_t capture_count_add(size_t a, size_t b) {
    if (b > SIZE_MAX - a) forge_die("coroutine capture has too many string fields");
    return a + b;
}

static void emit_capture_field(Codegen *cg, ForgeType type, CaptureShape *shapes) {
    size_t id = type.kind == TY_STRUCT ? capture_struct_index(cg, type) : SIZE_MAX;
    if (id != SIZE_MAX && shapes[id].strings)
        fprintf(cg->out, ", %sf%zu, sizeof(%sf%zu)/sizeof(%sf%zu[0])},\n",
                private_prefix(cg), id, private_prefix(cg), id, private_prefix(cg), id);
    else
        fputs(", NULL, 0},\n", cg->out);
}

/* Emit one descriptor per reachable type, even when the same nested type
 * occurs in many fields. The generated program walks actual fields at spawn. */
static size_t capture_shape(Codegen *cg, ForgeType type) {
    if (type.kind == TY_STRING && !cg->capture_helper_emitted) {
        emit_capture_helper(cg);
        cg->capture_helper_emitted = true;
    }
    if (type.kind != TY_STRUCT) return type.kind == TY_STRING;
    size_t id = capture_struct_index(cg, type);
    if (id == SIZE_MAX) return 0;
    if (!cg->capture_shapes)
        cg->capture_shapes = forge_calloc_array(cg->prog->struct_count, sizeof(*cg->capture_shapes));
    CaptureShape *shape = &cg->capture_shapes[id];
    if (shape->ready) return shape->strings;
    if (shape->visiting) forge_die("recursive by-value coroutine capture");
    cg_enter(cg);
    shape->visiting = true;
    StructDecl *sd = &cg->prog->structs[id];
    for (Field *f = sd->fields; f; f = f->next)
        shape->strings = capture_count_add(shape->strings, capture_shape(cg, f->type));
    if (shape->strings) {
        fprintf(cg->out, "    static const %scapture_field %sf%zu[] = {\n", private_prefix(cg), private_prefix(cg), id);
        for (Field *f = sd->fields; f; f = f->next) {
            if (!capture_shape(cg, f->type)) continue;
            fprintf(cg->out, "        {offsetof(%.*s, %.*s)", (int)sd->name.len, sd->name.data,
                    (int)f->name.len, f->name.data);
            emit_capture_field(cg, f->type, cg->capture_shapes);
        }
        fputs("    };\n", cg->out);
    }
    shape->visiting = false;
    shape->ready = true;
    cg_leave(cg);
    return shape->strings;
}

static void emit_string_captures(Codegen *cg, CoroDecl *coro) {
    size_t count = 0;
    const char *prefix = private_prefix(cg);
    fprintf(cg->out, "    static const %scapture_field %sfields[] = {\n", prefix, prefix);
    for (size_t i = 0; i < cg->local_count; ++i) {
        ForgeType type = *cg->coro_slots[i].type;
        size_t strings = capture_shape(cg, type);
        if (!strings) continue;
        count = capture_count_add(count, strings);
        fputs("        {offsetof(", cg->out);
        coro_symbol(cg, coro->name, "state");
        fprintf(cg->out, ", _v%zu)", i);
        emit_capture_field(cg, type, cg->capture_shapes);
    }
    fprintf(cg->out, "    };\n    size_t %sbytes = sizeof(*%sframe);\n", prefix, prefix);
    fprintf(cg->out, "    %sframe = %scapture_strings(%sframe, &%sbytes, %sfields, sizeof(%sfields)/sizeof(%sfields[0]), %zu);\n",
            prefix, prefix, prefix, prefix, prefix, prefix, prefix, count);
}

static void emit_coro_fn(Codegen *cg, CoroDecl *coro, bool checked_without_receive) {
    CoroLayout layout = {0};
    bool captures = false;
    size_t eager = 0;
    for (Param *p = coro->params; p; p = p->next) {
        captures |= capture_shape(cg, p->type) != 0;
        eager = layout_slot(&layout, &p->type, eager);
    }
    Stmt *body = coro->body.first;
    while (body && body->kind == STMT_LET && body->as.let.name.data[0] != '!' &&
           (checked_without_receive || !forge_expr_receives(body->as.let.init))) {
        if (body->as.let.type.kind == TY_STRUCT ||
            (body->as.let.init && body->as.let.init->kind != EXPR_STRING))
            captures |= capture_shape(cg, body->as.let.type) != 0 && body->as.let.init;
        eager = layout_slot(&layout, &body->as.let.type, eager);
        body = body->next;
    }
    layout_suspend(&layout, eager);
    if (!checked_without_receive)
        body = forge_lower_coro_receives(&coro->body, body);
    layout_stmts(&layout, body, eager);
    cg->coro_slots = layout.slots;

    fputs("typedef struct {\n", cg->out);
    size_t extra_autos = 0;
    bool has_frame = layout.awaits;
    for (size_t i = 0; i < layout.before_last_suspend; ++i) {
        CoroSlot *slot = &layout.slots[i];
        /* Limit additional worker-stack storage to 512 scalars (4 KiB on our
         * native targets). A by-value struct can have arbitrary size. */
        if (!slot->in_frame && slot->type->kind != TY_STRUCT && extra_autos < 512) {
            ++extra_autos;
            continue;
        }
        slot->in_frame = true;
        fputs("    ", cg->out);
        c_type_name(cg->out, *slot->type);
        fprintf(cg->out, " _v%zu;\n", i);
        has_frame = true;
    }
    if (layout.awaits) fputs("    int64_t fd;\n", cg->out);
    if (!has_frame)
        fputs("    char unused;\n", cg->out);
    fputs("} ", cg->out);
    coro_symbol(cg, coro->name, "state");
    fputs(";\n\nstatic fr_coro_status_t ", cg->out);
    coro_symbol(cg, coro->name, "run");
    const char *prefix = private_prefix(cg);
    char frame_access[sizeof(cg->private_prefix) + 16];
    snprintf(frame_access, sizeof(frame_access), "%sframe->", prefix);
    fprintf(cg->out, "(fr_coro_t *%scoro, void *%sdata) {\n    ", prefix, prefix);
    coro_symbol(cg, coro->name, "state");
    fprintf(cg->out, " *%sframe = %sdata;\n", prefix, prefix);
    if (layout.receives) fprintf(cg->out, "    fr_msg_t %smsg;\n", prefix);
    fprintf(cg->out, "    switch (fr_coro_step(%scoro)) {\n    default:;\n", prefix);
    cg_begin_function(cg);
    cg->state_prefix = frame_access;
    for (Param *p = coro->params; p; p = p->next) bind_coro_slot(cg, p->name);
    for (Stmt *s = coro->body.first; s != body; s = s->next)
        bind_coro_slot(cg, s->as.let.name);
    cg->indent = 2;
    char process[sizeof(cg->private_prefix) + 32];
    snprintf(process, sizeof(process), "%sp%zu", prefix, cg->process_index);
    emit_stmts(cg, body, process, true);
    fputs("    }\n    return FR_CORO_DONE;\n}\n\n", cg->out);

    cg_begin_function(cg);
    cg->state_prefix = frame_access;
    coro_spawn_signature(cg, coro);
    fputs(" {\n", cg->out);
    if (has_frame) {
        fputs("    ", cg->out);
        coro_symbol(cg, coro->name, "state");
        fprintf(cg->out, " *%sframe = calloc(1, sizeof(*%sframe));\n", prefix, prefix);
        fprintf(cg->out, "    if (!%sframe) { fprintf(stderr, \"forge: out of memory\\n\"); abort(); }\n", prefix);
        for (Param *p = coro->params; p; p = p->next) {
            fprintf(cg->out, "    %s_v%zu = %sarg%zu;\n", frame_access, cg->next_coro_slot, prefix, cg->next_coro_slot);
            bind_coro_slot(cg, p->name);
        }
        cg->indent = 1;
        for (Stmt *s = coro->body.first; s != body; s = s->next) emit_coro_let(cg, s);
        if (captures) emit_string_captures(cg, coro);
    }
    cg->state_prefix = NULL;
    cg->indent = 0;
    fprintf(cg->out, "    if (!fr_coro_spawn(%sproc, ", prefix);
    coro_symbol(cg, coro->name, "run");
    if (has_frame) {
        fprintf(cg->out, ", %sframe, ", prefix);
        if (captures) fprintf(cg->out, "%sbytes", prefix);
        else fprintf(cg->out, "sizeof(*%sframe)", prefix);
        fprintf(cg->out, ")) {\n        free(%sframe);\n", prefix);
    } else {
        fputs(", NULL, 0)) {\n", cg->out);
    }
    fputs("        fprintf(stderr, \"forge: cannot create coroutine\\n\"); abort();\n    }\n}\n\n", cg->out);
    cg->coro_slots = NULL;
    free(layout.slots);
}

/* Reverse initialization order; moved, released and failed slots hold the
 * allocator's sentinel and are skipped. */
static void emit_releases_from(Codegen *cg, size_t first) {
    for (size_t i = cg->release_count; i-- > first;) {
        const struct CgRelease *r = &cg->releases[i];
        cg_line(cg, "if (*%sr%zu != INT64_C(%lld)) %s(*%sr%zu);", private_prefix(cg), r->id,
                (long long)r->failure, r->release, private_prefix(cg), r->id);
    }
}

/* Local declarations are a stack: exiting a generated C block restores the
 * outer binding and its type rather than overwriting it during shadowing. */
static void emit_block_stmts(Codegen *cg, Stmt *s, const char *proc_var, bool in_coro) {
    size_t saved_locals = cg->local_count, saved_releases = cg->release_count;
    emit_stmts(cg, s, proc_var, in_coro);
    emit_releases_from(cg, saved_releases);
    cg->release_count = saved_releases;
    forge_local_truncate(&cg->local_index, saved_locals); cg->local_count = saved_locals;
}

/* break and continue leave every resource declared inside the loop body. */
static void emit_loop_body(Codegen *cg, Stmt *s, const char *proc_var, bool in_coro) {
    size_t saved = cg->loop_releases;
    cg->loop_releases = cg->release_count;
    emit_block_stmts(cg, s, proc_var, in_coro);
    cg->loop_releases = saved;
}

static void emit_if_stmt(Codegen *cg, Stmt *s, const char *proc_var, bool in_coro) {
    cg_enter(cg);
    cg_indent(cg);
    fputs("if (", cg->out);
    emit_expr(cg, s->as.if_stmt.cond);
    fputs(") {\n", cg->out);
    cg->indent++;
    emit_block_stmts(cg, s->as.if_stmt.then_br->first, proc_var, in_coro);
    cg->indent--;
    cg_indent(cg);
    fputs("}", cg->out);
    if (s->as.if_stmt.else_br) {
        Stmt *es = s->as.if_stmt.else_br->first;
        if (es && !es->next && es->kind == STMT_IF) {
            fputs(" else ", cg->out);
            emit_if_stmt(cg, es, proc_var, in_coro);
            fputc('\n', cg->out);
        } else {
            fputs(" else {\n", cg->out);
            cg->indent++;
            emit_block_stmts(cg, s->as.if_stmt.else_br->first, proc_var, in_coro);
            cg->indent--;
            cg_line(cg, "}");
        }
    } else {
        fputc('\n', cg->out);
    }
    cg_leave(cg);
}

/* A `for` step can live in a real C for-header only if every step statement is
 * a plain assignment or expression. */
static bool for_step_inlinable(Stmt *step) {
    for (Stmt *s = step; s; s = s->next) {
        if (s->kind != STMT_ASSIGN && s->kind != STMT_EXPR) return false;
    }
    return true;
}

typedef struct {
    ForgeStr name;
    size_t *budget;
    bool rejected, name_seen, repeated_mod;
} InvariantModScan;

static bool invariant_mod_visit(InvariantModScan *scan, int depth) {
    if (depth > CG_MAX_DEPTH || !*scan->budget) {
        scan->rejected = true;
        return false;
    }
    --*scan->budget;
    return true;
}

static void invariant_mod_expr(InvariantModScan *scan, Expr *e, bool repeated, int depth) {
    if (!e || scan->rejected || !invariant_mod_visit(scan, depth)) return;
    switch (e->kind) {
    case EXPR_IDENT:
        if (forge_str_eq(e->as.ident, scan->name)) scan->name_seen = true;
        break;
    case EXPR_BINARY:
        if (repeated && e->as.binary.op == BIN_MOD &&
            e->as.binary.right->kind == EXPR_IDENT &&
            forge_str_eq(e->as.binary.right->as.ident, scan->name))
            scan->repeated_mod = true;
        invariant_mod_expr(scan, e->as.binary.left, repeated, depth + 1);
        invariant_mod_expr(scan, e->as.binary.right, repeated, depth + 1);
        break;
    case EXPR_CALL:
    case EXPR_QUAL_CALL: {
        bool qualified = e->kind == EXPR_QUAL_CALL;
        ForgeStr name = qualified ? e->as.qual_call.name : e->as.call.name;
        Expr **args = qualified ? e->as.qual_call.args : e->as.call.args;
        size_t count = qualified ? e->as.qual_call.arg_count : e->as.call.arg_count;
        if (forge_str_eq(name, scan->name)) scan->name_seen = true;
        for (size_t i = 0; i < count && !scan->rejected; i++)
            invariant_mod_expr(scan, args[i], repeated, depth + 1);
        break;
    }
    case EXPR_INDEX:
        invariant_mod_expr(scan, e->as.index.base, repeated, depth + 1);
        invariant_mod_expr(scan, e->as.index.index, repeated, depth + 1);
        break;
    case EXPR_FIELD:
        invariant_mod_expr(scan, e->as.field.base, repeated, depth + 1);
        break;
    case EXPR_MOVE:
    case EXPR_RECV:
        /* Moves can mutate named storage; coroutine/receive paths have a
         * separate lifetime model. Fail closed for this function. */
        scan->rejected = true;
        break;
    default: break;
    }
}

static void invariant_mod_stmts(InvariantModScan *scan, Stmt *s, bool repeated, int depth) {
    for (; s && !scan->rejected; s = s->next) {
        if (!invariant_mod_visit(scan, depth)) return;
        switch (s->kind) {
        case STMT_LET:
            if (forge_str_eq(s->as.let.name, scan->name)) scan->rejected = true;
            invariant_mod_expr(scan, s->as.let.init, repeated, depth + 1);
            break;
        case STMT_ASSIGN:
            if (forge_str_eq(s->as.assign.name, scan->name)) scan->rejected = true;
            invariant_mod_expr(scan, s->as.assign.value, repeated, depth + 1);
            break;
        case STMT_EXPR: invariant_mod_expr(scan, s->as.expr, repeated, depth + 1); break;
        case STMT_RETURN: invariant_mod_expr(scan, s->as.ret, repeated, depth + 1); break;
        case STMT_IF:
            invariant_mod_expr(scan, s->as.if_stmt.cond, repeated, depth + 1);
            invariant_mod_stmts(scan, s->as.if_stmt.then_br->first, repeated, depth + 1);
            if (s->as.if_stmt.else_br)
                invariant_mod_stmts(scan, s->as.if_stmt.else_br->first, repeated, depth + 1);
            break;
        case STMT_WHILE:
            invariant_mod_expr(scan, s->as.while_stmt.cond, true, depth + 1);
            invariant_mod_stmts(scan, s->as.while_stmt.body->first, true, depth + 1);
            break;
        case STMT_FOR:
            invariant_mod_stmts(scan, s->as.for_stmt.init, repeated, depth + 1);
            invariant_mod_expr(scan, s->as.for_stmt.cond, true, depth + 1);
            invariant_mod_stmts(scan, s->as.for_stmt.body->first, true, depth + 1);
            invariant_mod_stmts(scan, s->as.for_stmt.step, true, depth + 1);
            break;
        case STMT_BLOCK:
            invariant_mod_stmts(scan, s->as.block->first, repeated, depth + 1);
            break;
        case STMT_MATCH:
            invariant_mod_expr(scan, s->as.match_stmt.scrutinee, repeated, depth + 1);
            for (MatchArm *arm = s->as.match_stmt.arms; arm && !scan->rejected; arm = arm->next) {
                if (!invariant_mod_visit(scan, depth)) return;
                invariant_mod_stmts(scan, arm->body->first, repeated, depth + 1);
            }
            break;
        case STMT_SPAWN:
            for (size_t i = 0; i < s->as.spawn.arg_count && !scan->rejected; i++)
                invariant_mod_expr(scan, s->as.spawn.args[i], repeated, depth + 1);
            break;
        case STMT_SEND:
            if (s->as.send.move_) scan->rejected = true;
            invariant_mod_expr(scan, s->as.send.target, repeated, depth + 1);
            invariant_mod_expr(scan, s->as.send.value, repeated, depth + 1);
            break;
        case STMT_YIELD:
        case STMT_AWAIT: scan->rejected = true; break;
        case STMT_BREAK:
        case STMT_CONTINUE: break;
        default: scan->rejected = true; break;
        }
    }
}

/* Only immutable integer parameters with loop-repeated remainder qualify.
 * Checking the whole function rejects writes before/after the loop and any
 * shadow binding. Primitive native parameters are otherwise passed by value.
 * This budget is independent of the existing loop-bound proof budget. */
static void emit_invariant_mod_descriptors(Codegen *cg, FnDecl *fn) {
    size_t budget = CG_LOOP_SCAN_BUDGET;
    unsigned name_id = 0;
    for (Param *p = fn->params; p && budget; p = p->next) {
        if (p->type.kind != TY_INT || cg->invariant_mod_count == 8) continue;
        InvariantModScan scan = { .name = p->name, .budget = &budget };
        invariant_mod_stmts(&scan, fn->body.first, false, 0);
        if (scan.rejected || !scan.repeated_mod) continue;
        char name[64];
        bool available = false;
        while (budget && !available) {
            snprintf(name, sizeof(name), "__forge_invariant_mod_%u", name_id++);
            ForgeStr candidate = forge_str(name);
            if (cg_is_local(cg, candidate) || cg_lookup_fn(cg, candidate)) continue;
            InvariantModScan collision = { .name = candidate, .budget = &budget };
            invariant_mod_stmts(&collision, fn->body.first, false, 0);
            available = !collision.rejected && !collision.name_seen;
        }
        if (!available) continue;
        size_t index = cg->invariant_mod_count++;
        cg->invariant_mods[index].parameter = p->name;
        memcpy(cg->invariant_mods[index].name, name, strlen(name) + 1);
        cg_line(cg, "const __forge_mod_descriptor %s = __forge_mod_prepare(%.*s);",
                name, (int)p->name.len, p->name.data);
    }
}

/* Expressions cannot assign primitive locals, and native scalar arguments are
 * passed by value. Scan every statement path for writes and shadow bindings.
 * Reject shadowing conservatively: Expr/Stmt store names, not binding IDs, and
 * coroutine locals have different storage/resume rules from lexical C locals.
 * A per-function visit budget bounds repeated scans of nested loop bodies. */
static bool loop_body_preserves(Codegen *cg, Stmt *s, Stmt *increment,
                                ForgeStr induction, ForgeStr bound, int depth) {
    if (depth > CG_MAX_DEPTH) return false;
    for (; s; s = s->next) {
        if (!cg->loop_scan_left) return false;
        cg->loop_scan_left--;
        switch (s->kind) {
        case STMT_LET:
            if (forge_str_eq(s->as.let.name, induction) ||
                (bound.len && forge_str_eq(s->as.let.name, bound))) return false;
            break;
        case STMT_ASSIGN:
            if (s != increment &&
                (forge_str_eq(s->as.assign.name, induction) ||
                 (bound.len && forge_str_eq(s->as.assign.name, bound)))) return false;
            break;
        case STMT_IF:
            if (!loop_body_preserves(cg, s->as.if_stmt.then_br->first, increment, induction, bound, depth + 1) ||
                (s->as.if_stmt.else_br && !loop_body_preserves(cg, s->as.if_stmt.else_br->first, increment, induction, bound, depth + 1))) return false;
            break;
        case STMT_WHILE:
            if (!loop_body_preserves(cg, s->as.while_stmt.body->first, increment, induction, bound, depth + 1)) return false;
            break;
        case STMT_FOR:
            if (!loop_body_preserves(cg, s->as.for_stmt.init, increment, induction, bound, depth + 1) ||
                !loop_body_preserves(cg, s->as.for_stmt.body->first, increment, induction, bound, depth + 1) ||
                !loop_body_preserves(cg, s->as.for_stmt.step, increment, induction, bound, depth + 1)) return false;
            break;
        case STMT_BLOCK:
            if (!loop_body_preserves(cg, s->as.block->first, increment, induction, bound, depth + 1)) return false;
            break;
        case STMT_MATCH:
            for (MatchArm *arm = s->as.match_stmt.arms; arm; arm = arm->next) {
                if (!cg->loop_scan_left) return false;
                cg->loop_scan_left--;
                if (!loop_body_preserves(cg, arm->body->first, increment, induction, bound, depth + 1)) return false;
            }
            break;
        case STMT_YIELD:
        case STMT_AWAIT:
            return false;
        default:
            break;
        }
    }
    return true;
}

static Stmt *prove_loop_increment(Codegen *cg, Expr *condition, Block *body,
                                  Stmt *increment) {
    if (!cg->prove_loop_increments || cg->state_prefix || !cg->loop_scan_left ||
        !condition || condition->kind != EXPR_BINARY || condition->as.binary.op != BIN_LT ||
        !increment || increment->kind != STMT_ASSIGN || increment->next) return NULL;
    Expr *left = condition->as.binary.left, *right = condition->as.binary.right;
    if (left->kind != EXPR_IDENT || !cg_is_local(cg, left->as.ident) ||
        checked_kind(cg, left) != TY_INT ||
        !forge_str_eq(increment->as.assign.name, left->as.ident)) return NULL;
    ForgeStr bound = {0};
    if (right->kind == EXPR_IDENT) {
        if (!cg_is_local(cg, right->as.ident) || checked_kind(cg, right) != TY_INT) return NULL;
        bound = right->as.ident;
    } else if (right->kind != EXPR_INT) return NULL;
    Expr *value = increment->as.assign.value;
    if (!value || value->kind != EXPR_BINARY || value->as.binary.op != BIN_ADD) return NULL;
    Expr *variable = value->as.binary.left, *one = value->as.binary.right;
    if (variable->kind == EXPR_INT) { Expr *swap = variable; variable = one; one = swap; }
    if (variable->kind != EXPR_IDENT || !forge_str_eq(variable->as.ident, left->as.ident) ||
        one->kind != EXPR_INT || one->as.int_val != 1) return NULL;
    if (!loop_body_preserves(cg, body->first, increment, left->as.ident, bound, 0)) return NULL;
    /* On every path reaching this sole update, the integer guard established
     * i < bound <= INT64_MAX, hence i <= INT64_MAX-1. Adding one cannot
     * overflow or underflow, even when i initially is negative. Native while
     * continue skips a tail update; native for continue executes its step. */
    return increment;
}

static bool cg_view_accessor_call(Codegen *cg, Expr *e, const char *c_name,
                                  size_t arg_count) {
    if (!e || e->kind != EXPR_CALL || e->as.call.arg_count != arg_count) return false;
    const char *mapped = forge_std_lookup_c_name(&cg->std, e->as.call.name);
    return mapped && strcmp(mapped, c_name) == 0;
}

static bool cg_view_pure_expr(Codegen *cg, Expr *e, ForgeStr view, ForgeStr index,
                              bool allow_at, int depth) {
    if (!e || depth > CG_MAX_DEPTH) return false;
    switch (e->kind) {
    case EXPR_INT: case EXPR_FLOAT: case EXPR_BOOL: case EXPR_IDENT:
        return true;
    case EXPR_BINARY:
        return cg_view_pure_expr(cg, e->as.binary.left, view, index, allow_at, depth + 1) &&
               cg_view_pure_expr(cg, e->as.binary.right, view, index, allow_at, depth + 1);
    case EXPR_CALL:
        return allow_at && cg_view_accessor_call(cg, e, "fr_str_view_at", 2) &&
               e->as.call.args[0]->kind == EXPR_IDENT &&
               e->as.call.args[1]->kind == EXPR_IDENT &&
               forge_str_eq(e->as.call.args[0]->as.ident, view) &&
               forge_str_eq(e->as.call.args[1]->as.ident, index);
    default:
        return false;
    }
}

static bool cg_view_loop_body_safe(Codegen *cg, Stmt *s, Stmt *increment,
                                   ForgeStr view, ForgeStr index, ForgeStr bound,
                                   int depth, bool top_level, bool allow_at) {
    if (depth > CG_MAX_DEPTH) return false;
    bool increment_seen = false;
    for (; s; s = s->next) {
        if (!cg->loop_scan_left) return false;
        cg->loop_scan_left--;
        if (s == increment) {
            if (!top_level || increment_seen) return false;
            increment_seen = true;
            continue;
        }
        bool expression_allows_at = allow_at && !increment_seen;
        switch (s->kind) {
        case STMT_LET:
            if (forge_str_eq(s->as.let.name, view) || forge_str_eq(s->as.let.name, index) ||
                forge_str_eq(s->as.let.name, bound)) return false;
            if (s->as.let.init && !cg_view_pure_expr(cg, s->as.let.init,
                    view, index, expression_allows_at, depth + 1)) return false;
            break;
        case STMT_ASSIGN:
            if (forge_str_eq(s->as.assign.name, view) || forge_str_eq(s->as.assign.name, bound) ||
                (forge_str_eq(s->as.assign.name, index) && s != increment) ||
                !cg_view_pure_expr(cg, s->as.assign.value, view, index,
                    expression_allows_at, depth + 1)) return false;
            break;
        case STMT_EXPR:
            if (!cg_view_pure_expr(cg, s->as.expr, view, index,
                    expression_allows_at, depth + 1)) return false;
            break;
        case STMT_IF:
            if (!cg_view_pure_expr(cg, s->as.if_stmt.cond, view, index,
                    expression_allows_at, depth + 1) ||
                !cg_view_loop_body_safe(cg, s->as.if_stmt.then_br->first, increment,
                    view, index, bound, depth + 1, false, expression_allows_at) ||
                (s->as.if_stmt.else_br && !cg_view_loop_body_safe(cg,
                    s->as.if_stmt.else_br->first, increment, view, index, bound,
                    depth + 1, false, expression_allows_at)))
                return false;
            break;
        case STMT_BLOCK:
            if (!cg_view_loop_body_safe(cg, s->as.block->first, increment,
                    view, index, bound, depth + 1, false, expression_allows_at)) return false;
            break;
        case STMT_RETURN:
            /* An early return would bypass the loop's unpin. */
            return false;
        case STMT_BREAK: case STMT_CONTINUE:
            break;
        default:
            /* Calls other than the proven accessor, suspension, nested loops,
             * and sends can invalidate the borrowed view or change its arena. */
            return false;
        }
    }
    return true;
}

static bool cg_view_prefix_stmt_safe(Codegen *cg, Stmt *s, ForgeStr view,
                                     ForgeStr index, ForgeStr bound) {
    switch (s->kind) {
    case STMT_LET:
        return !forge_str_eq(s->as.let.name, view) &&
               !forge_str_eq(s->as.let.name, index) &&
               !forge_str_eq(s->as.let.name, bound) &&
               (!s->as.let.init || cg_view_pure_expr(cg, s->as.let.init,
                    view, index, false, 0));
    case STMT_ASSIGN:
        return !forge_str_eq(s->as.assign.name, view) &&
               !forge_str_eq(s->as.assign.name, index) &&
               !forge_str_eq(s->as.assign.name, bound) &&
               cg_view_pure_expr(cg, s->as.assign.value, view, index, false, 0);
    case STMT_EXPR:
        return cg_view_pure_expr(cg, s->as.expr, view, index, false, 0);
    default:
        /* Keep the pre-loop region straight-line; conditional or nested
         * control flow would need binding-aware alias analysis. */
        return false;
    }
}

static bool prove_view_at_loop(Codegen *cg, Stmt *block_first, Stmt *loop,
                               Stmt *increment) {
    if (!cg->prove_loop_increments || cg->state_prefix ||
        !loop || loop->kind != STMT_WHILE) return false;
    Expr *condition = loop->as.while_stmt.cond;
    if (!condition || condition->kind != EXPR_BINARY || condition->as.binary.op != BIN_LT)
        return false;
    Expr *left = condition->as.binary.left, *right = condition->as.binary.right;
    if (left->kind != EXPR_IDENT || right->kind != EXPR_IDENT) return false;
    ForgeStr index = left->as.ident, bound = right->as.ident, view = {0};
    if (!cg_is_local(cg, index) || !cg_is_local(cg, bound) ||
        checked_kind(cg, left) != TY_INT || checked_kind(cg, right) != TY_INT)
        return false;
    Stmt *index_init = NULL, *bound_init = NULL;
    for (Stmt *s = block_first; s && s != loop; s = s->next) {
        if (s->kind != STMT_LET) continue;
        if (forge_str_eq(s->as.let.name, index)) index_init = s;
        if (forge_str_eq(s->as.let.name, bound)) bound_init = s;
    }
    if (!index_init || !bound_init || index_init == bound_init ||
        !index_init->as.let.init || index_init->as.let.init->kind != EXPR_INT ||
        index_init->as.let.init->as.int_val != 0 ||
        !cg_view_accessor_call(cg, bound_init->as.let.init, "fr_str_view_len", 1) ||
        bound_init->as.let.init->as.call.args[0]->kind != EXPR_IDENT) return false;
    view = bound_init->as.let.init->as.call.args[0]->as.ident;
    if (!cg_is_local(cg, view) || checked_kind(cg, bound_init->as.let.init->as.call.args[0]) != TY_INT) return false;

    bool after_bound = false, after_index_init = false;
    for (Stmt *s = block_first; s && s != loop; s = s->next) {
        if (s == bound_init) {
            after_bound = true;
            continue;
        }
        if (s == index_init) {
            after_index_init = true;
            continue;
        }
        /* The zero initializer must remain the value of index through the
         * loop. Scan from it even when it precedes the captured length; the
         * bound initializer itself is the only statement skipped. Also scan
         * everything after the bound capture, including statements before
         * index_init, so view/bound invalidation cannot slip through. */
        if ((after_index_init || after_bound) &&
            !cg_view_prefix_stmt_safe(cg, s, view, index, bound)) return false;
    }
    if (!increment) {
        for (Stmt *s = loop->as.while_stmt.body->first; s; s = s->next) {
            if (s->kind == STMT_ASSIGN && forge_str_eq(s->as.assign.name, index)) {
                if (increment) return false;
                increment = s;
            }
        }
    }
    if (!increment || increment->kind != STMT_ASSIGN ||
        !forge_str_eq(increment->as.assign.name, index)) return false;
    Expr *step = increment->as.assign.value;
    if (!step || step->kind != EXPR_BINARY || step->as.binary.op != BIN_ADD) return false;
    Expr *variable = step->as.binary.left, *one = step->as.binary.right;
    if (variable->kind == EXPR_INT) { Expr *swap = variable; variable = one; one = swap; }
    if (variable->kind != EXPR_IDENT || !forge_str_eq(variable->as.ident, index) ||
        one->kind != EXPR_INT || one->as.int_val != 1 ||
        !loop_body_preserves(cg, loop->as.while_stmt.body->first, increment,
            index, bound, 0)) return false;
    if (!cg_view_loop_body_safe(cg, loop->as.while_stmt.body->first, increment,
            view, index, bound, 0, true, true)) return false;
    cg->safe_increment = increment;
    cg->safe_view_at_view = view;
    cg->safe_view_at_index = index;
    return true;
}

static void emit_assignment_rhs(Codegen *cg, Stmt *s) {
    if (s == cg->safe_increment) {
        Expr *value = s->as.assign.value;
        fputc('(', cg->out);
        emit_expr(cg, value->as.binary.left);
        fputs(" + ", cg->out);
        emit_expr(cg, value->as.binary.right);
        fputc(')', cg->out);
    } else {
        emit_expr(cg, s->as.assign.value);
    }
}

static void emit_for_step_inline(Codegen *cg, Stmt *step) {
    for (Stmt *s = step; s; s = s->next) {
        if (s != step) fputs(", ", cg->out);
        if (s->kind == STMT_ASSIGN) {
            emit_binding(cg, s->as.assign.name);
            fputs(" = ", cg->out);
            emit_assignment_rhs(cg, s);
        } else {
            emit_expr(cg, s->as.expr);
        }
    }
}


typedef struct { int64_t low, high; } CgIntRange;

static bool cg_range_add(int64_t a, int64_t b, int64_t *out) {
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b)) return false;
    *out = a + b;
    return true;
}

static bool cg_range_sub(int64_t a, int64_t b, int64_t *out) {
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b)) return false;
    *out = a - b;
    return true;
}

/* Only accept pure integer syntax. Besides preserving single evaluation, this
 * excludes calls that could alias the string or reset its arena. */
static bool cg_pure_int_expr(const Expr *e) {
    if (!e) return false;
    switch (e->kind) {
    case EXPR_INT: case EXPR_IDENT: return true;
    case EXPR_BINARY:
        if (e->as.binary.op != BIN_ADD && e->as.binary.op != BIN_SUB &&
            e->as.binary.op != BIN_MUL && e->as.binary.op != BIN_DIV &&
            e->as.binary.op != BIN_MOD) return false;
        return cg_pure_int_expr(e->as.binary.left) && cg_pure_int_expr(e->as.binary.right);
    default: return false;
    }
}

/* Member names and qualified callees are emitted in separate namespaces. */
static bool cg_expr_mentions(const Expr *e, ForgeStr name, unsigned depth) {
    if (!e) return false;
    /* Let the regular emitter report excessive depth without an unbounded prepass. */
    if (depth >= CG_MAX_DEPTH) return true;
    switch (e->kind) {
    case EXPR_IDENT:
        return forge_str_eq(e->as.ident, name);
    case EXPR_BINARY:
        return cg_expr_mentions(e->as.binary.left, name, depth + 1) ||
               cg_expr_mentions(e->as.binary.right, name, depth + 1);
    case EXPR_CALL:
    case EXPR_QUAL_CALL: {
        bool qualified = e->kind == EXPR_QUAL_CALL;
        if (!qualified && forge_str_eq(e->as.call.name, name)) return true;
        Expr **args = qualified ? e->as.qual_call.args : e->as.call.args;
        size_t count = qualified ? e->as.qual_call.arg_count : e->as.call.arg_count;
        for (size_t i = 0; i < count; ++i)
            if (cg_expr_mentions(args[i], name, depth + 1)) return true;
        return false;
    }
    case EXPR_INDEX:
        return cg_expr_mentions(e->as.index.base, name, depth + 1) ||
               cg_expr_mentions(e->as.index.index, name, depth + 1);
    case EXPR_FIELD:
        return cg_expr_mentions(e->as.field.base, name, depth + 1);
    case EXPR_MOVE:
        return cg_expr_mentions(e->as.move_expr, name, depth + 1);
    case EXPR_INT: case EXPR_FLOAT: case EXPR_BOOL: case EXPR_STRING: case EXPR_RECV:
        return false;
    }
    return true;
}

static bool cg_int_range(const Expr *e, CgIntRange *range) {
    if (!e) return false;
    if (e->kind == EXPR_INT) {
        range->low = range->high = e->as.int_val;
        return true;
    }
    if (e->kind != EXPR_BINARY) return false;
    Expr *left = e->as.binary.left, *right = e->as.binary.right;
    if (e->as.binary.op == BIN_MOD && right->kind == EXPR_INT && right->as.int_val != 0) {
        int64_t divisor = right->as.int_val;
        uint64_t magnitude = divisor < 0 ? (uint64_t)(-(divisor + 1)) + 1 : (uint64_t)divisor;
        uint64_t bound = magnitude - 1;
        if (bound > INT64_MAX) bound = INT64_MAX;
        range->low = -(int64_t)bound;
        range->high = (int64_t)bound;
        return true;
    }
    CgIntRange a, b;
    if (!cg_int_range(left, &a) || !cg_int_range(right, &b)) return false;
    if (e->as.binary.op == BIN_ADD)
        return cg_range_add(a.low, b.low, &range->low) &&
               cg_range_add(a.high, b.high, &range->high);
    if (e->as.binary.op == BIN_SUB)
        return cg_range_sub(a.low, b.high, &range->low) &&
               cg_range_sub(a.high, b.low, &range->high);
    return false;
}

static bool cg_is_empty_string_let(const Stmt *s) {
    return s && s->kind == STMT_LET && s->as.let.type.kind == TY_STRING &&
           s->as.let.init && s->as.let.init->kind == EXPR_STRING &&
           s->as.let.init->as.string_val.len == 0;
}

typedef struct {
    Stmt *guard, *index, *loop;
    Expr *byte;
} CgReservedBuilderLoop;

/* Fresh, unescaped builders only. Resolve every scalar binding and bound the
 * proof walk; calls, dynamic division and references to the builder fail closed. */
static bool cg_reserved_scalar(Codegen *cg, Expr *e, ForgeStr builder,
                               ForgeStr index, unsigned depth) {
    if (!e || depth > 64 || !cg->loop_scan_left) return false;
    cg->loop_scan_left--;
    if (e->kind == EXPR_INT) return true;
    if (e->kind == EXPR_IDENT)
        return !forge_str_eq(e->as.ident, builder) &&
               (forge_str_eq(e->as.ident, index) ||
                (cg_is_local(cg, e->as.ident) && checked_kind(cg, e) == TY_INT));
    if (e->kind != EXPR_BINARY || e->as.binary.op > BIN_MOD) return false;
    if ((e->as.binary.op == BIN_DIV || e->as.binary.op == BIN_MOD) &&
        (e->as.binary.right->kind != EXPR_INT || e->as.binary.right->as.int_val <= 0)) return false;
    return cg_reserved_scalar(cg, e->as.binary.left, builder, index, depth + 1) &&
           cg_reserved_scalar(cg, e->as.binary.right, builder, index, depth + 1);
}

static bool cg_zero_test(Expr *e, ForgeStr name) {
    if (!e || e->kind != EXPR_BINARY || e->as.binary.op != BIN_EQ) return false;
    Expr *a = e->as.binary.left, *b = e->as.binary.right;
    if (a->kind == EXPR_INT) { Expr *swap = a; a = b; b = swap; }
    return a->kind == EXPR_IDENT && forge_str_eq(a->as.ident, name) &&
           b->kind == EXPR_INT && b->as.int_val == 0;
}

static bool cg_failure_return(Stmt *s) {
    Stmt *ret = s && s->kind == STMT_IF && s->as.if_stmt.then_br ?
                s->as.if_stmt.then_br->first : NULL;
    return ret && ret->kind == STMT_RETURN && !ret->next && !s->as.if_stmt.else_br &&
           ret->as.ret && ret->as.ret->kind == EXPR_STRING;
}

static CgReservedBuilderLoop cg_reserved_builder_loop(Codegen *cg, Stmt *binding) {
    CgReservedBuilderLoop none = {0}, plan = {0};
    ForgeStr builder = binding->as.let.name;
    Expr *ctor = binding->as.let.init;
    if (!cg->prove_loop_increments || cg->state_prefix || binding->as.let.type.kind != TY_INT ||
        !cg_view_accessor_call(cg, ctor, "fr_str_builder_with_capacity", 1) ||
        cg_is_local(cg, builder) ||
        cg_lookup_fn(cg, ctor->as.call.name)) return none;
    Expr *capacity = ctor->as.call.args[0];
    if (capacity->kind != EXPR_IDENT || forge_str_eq(capacity->as.ident, builder) ||
        !cg_is_local(cg, capacity->as.ident) || checked_kind(cg, capacity) != TY_INT)
        return none;
    Stmt *s = binding->next;
    if (s && s->kind == STMT_IF) {
        if (!cg_zero_test(s->as.if_stmt.cond, builder) || !cg_failure_return(s)) return none;
        plan.guard = s;
        s = s->next;
    }
    if (!s || s->kind != STMT_LET || s->as.let.type.kind != TY_INT ||
        !s->as.let.init || s->as.let.init->kind != EXPR_INT || s->as.let.init->as.int_val != 0 ||
        cg_is_local(cg, s->as.let.name) || forge_str_eq(s->as.let.name, builder) ||
        forge_str_eq(s->as.let.name, capacity->as.ident)) return none;
    plan.index = s;
    ForgeStr index = s->as.let.name;
    Stmt *loop = s->next;
    if (!loop || loop->kind != STMT_WHILE || !loop->as.while_stmt.body) return none;
    Expr *cond = loop->as.while_stmt.cond;
    if (!cond || cond->kind != EXPR_BINARY || cond->as.binary.op != BIN_LT ||
        cond->as.binary.left->kind != EXPR_IDENT || cond->as.binary.right->kind != EXPR_IDENT ||
        !forge_str_eq(cond->as.binary.left->as.ident, index) ||
        !forge_str_eq(cond->as.binary.right->as.ident, capacity->as.ident)) return none;
    Stmt *append = loop->as.while_stmt.body->first, *step = append ? append->next : NULL;
    if (!cg_failure_return(append) || !step || step->kind != STMT_ASSIGN || step->next ||
        !forge_str_eq(step->as.assign.name, index)) return none;
    Expr *test = append->as.if_stmt.cond;
    if (!test || test->kind != EXPR_BINARY || test->as.binary.op != BIN_EQ) return none;
    Expr *call = test->as.binary.left, *zero = test->as.binary.right;
    if (call->kind == EXPR_INT) { Expr *swap = call; call = zero; zero = swap; }
    if (zero->kind != EXPR_INT || zero->as.int_val != 0 ||
        !cg_view_accessor_call(cg, call, "fr_str_builder_char", 2) ||
        cg_lookup_fn(cg, call->as.call.name) || call->as.call.args[0]->kind != EXPR_IDENT ||
        !forge_str_eq(call->as.call.args[0]->as.ident, builder)) return none;
    Expr *increment = step->as.assign.value;
    if (!increment || increment->kind != EXPR_BINARY || increment->as.binary.op != BIN_ADD) return none;
    Expr *a = increment->as.binary.left, *b = increment->as.binary.right;
    if (a->kind == EXPR_INT) { Expr *swap = a; a = b; b = swap; }
    if (a->kind != EXPR_IDENT || !forge_str_eq(a->as.ident, index) ||
        b->kind != EXPR_INT || b->as.int_val != 1) return none;
    CgIntRange range;
    plan.byte = call->as.call.args[1];
    if (!cg_reserved_scalar(cg, plan.byte, builder, index, 0) ||
        !cg_int_range(plan.byte, &range) || range.low < 1 || range.high > 127) return none;
    plan.loop = loop;
    return plan;
}
static bool cg_append_loop_matches(Codegen *cg, ForgeStr text, Stmt *loop,
                                   const char *append_name) {
    if (!loop || loop->kind != STMT_WHILE || !loop->as.while_stmt.body ||
        !loop->as.while_stmt.cond || loop->as.while_stmt.cond->kind != EXPR_BINARY ||
        loop->as.while_stmt.cond->as.binary.op != BIN_LT) return false;
    Expr *cond = loop->as.while_stmt.cond;
    Expr *index = cond->as.binary.left;
    if (index->kind != EXPR_IDENT ||
        forge_str_eq(index->as.ident, text) || !cg_pure_int_expr(cond->as.binary.right)) return false;

    Stmt *append = loop->as.while_stmt.body->first;
    Stmt *step = append ? append->next : NULL;
    if (!append || append->kind != STMT_ASSIGN || !step || step->kind != STMT_ASSIGN || step->next ||
        !forge_str_eq(append->as.assign.name, text) ||
        !forge_str_eq(step->as.assign.name, index->as.ident)) return false;
    Expr *call = append->as.assign.value;
    if (!call || call->kind != EXPR_CALL || call->as.call.arg_count != 2 ||
        !forge_str_eq(call->as.call.args[0]->kind == EXPR_IDENT ?
                      call->as.call.args[0]->as.ident : (ForgeStr){0}, text)) return false;
    const char *mapped = forge_std_lookup_c_name(&cg->std, call->as.call.name);
    if (!mapped || strcmp(mapped, append_name) != 0) return false;
    Expr *byte = call->as.call.args[1];
    CgIntRange byte_range;
    if (!cg_pure_int_expr(byte) || cg_expr_mentions(byte, text, 0) ||
        !cg_int_range(byte, &byte_range) || byte_range.low < 1 || byte_range.high > 127) return false;

    Expr *increment = step->as.assign.value;
    if (!increment || increment->kind != EXPR_BINARY || increment->as.binary.op != BIN_ADD)
        return false;
    Expr *a = increment->as.binary.left, *b = increment->as.binary.right;
    bool forward = a->kind == EXPR_IDENT && forge_str_eq(a->as.ident, index->as.ident) &&
                   b->kind == EXPR_INT && b->as.int_val == 1;
    bool reverse = b->kind == EXPR_IDENT && forge_str_eq(b->as.ident, index->as.ident) &&
                   a->kind == EXPR_INT && a->as.int_val == 1;
    return (forward || reverse) && cg_pure_int_expr(increment);
}

static Stmt *cg_find_append_loop(Codegen *cg, Stmt *after_let, ForgeStr text) {
    Stmt *s = after_let;
    for (size_t count = 0; s && count < 8; count++) {
        if (s->kind == STMT_WHILE)
            return cg_append_loop_matches(cg, text, s, "fr_str_append") ? s : NULL;
        if (s->kind != STMT_LET || s->as.let.type.kind != TY_INT ||
            !cg_pure_int_expr(s->as.let.init) || cg_expr_mentions(s->as.let.init, text, 0) ||
            forge_str_eq(s->as.let.name, text)) return NULL;
        s = s->next;
    }
    return NULL;
}

/* The view handle remains the original empty view until materialization. It
 * must never be read during construction, including in the guard or prelude.
 * Only explicit integer locals and literals participate in this proof. Prelude
 * lets have not yet been emitted, so resolve their names separately. Reject
 * shadowing rather than guessing binding identity from name-only AST nodes. */
static bool cg_view_append_int_expr(Codegen *cg, Expr *e, Stmt *first,
                                    Stmt *end, ForgeStr view, unsigned depth) {
    if (!e || depth > 64 || !cg->loop_scan_left) return false;
    cg->loop_scan_left--;
    if (e->kind == EXPR_INT) return true;
    if (e->kind == EXPR_IDENT) {
        if (forge_str_eq(e->as.ident, view)) return false;
        for (Stmt *s = first; s != end; s = s->next)
            if (forge_str_eq(s->as.let.name, e->as.ident)) return true;
        return cg_is_local(cg, e->as.ident) &&
               checked_kind(cg, e) == TY_INT;
    }
    if (e->kind != EXPR_BINARY || e->as.binary.op > BIN_MOD) return false;
    return cg_view_append_int_expr(cg, e->as.binary.left, first, end, view, depth + 1) &&
           cg_view_append_int_expr(cg, e->as.binary.right, first, end, view, depth + 1);
}

static Stmt *cg_find_view_append_loop(Codegen *cg, Stmt *binding) {
    Expr *init = binding->as.let.init;
    ForgeStr view = binding->as.let.name;
    if (!cg->prove_loop_increments || cg->state_prefix ||
        binding->as.let.type.kind != TY_INT ||
        !cg_view_accessor_call(cg, init, "fr_str_view", 1) ||
        init->as.call.args[0]->kind != EXPR_STRING ||
        init->as.call.args[0]->as.string_val.len != 0 || cg_is_local(cg, view)) return NULL;

    Stmt *first = binding->next, *loop = first;
    for (unsigned count = 0; loop && count < 8; count++, loop = loop->next) {
        if (loop->kind == STMT_WHILE) break;
        if (loop->kind != STMT_LET || loop->as.let.type.kind != TY_INT ||
            forge_str_eq(loop->as.let.name, view) || cg_is_local(cg, loop->as.let.name) ||
            !cg_view_append_int_expr(cg, loop->as.let.init, first, loop, view, 0) ||
            cg_expr_mentions(loop->as.let.init, loop->as.let.name, 0)) return NULL;
        for (Stmt *pre = first; pre != loop; pre = pre->next)
            if (forge_str_eq(pre->as.let.name, loop->as.let.name)) return NULL;
    }
    if (!loop || loop->kind != STMT_WHILE) return NULL;
    Expr *cond = loop->as.while_stmt.cond;
    if (!cond || cond->kind != EXPR_BINARY || cond->as.binary.op != BIN_LT ||
        cond->as.binary.left->kind != EXPR_IDENT ||
        (cond->as.binary.right->kind != EXPR_IDENT &&
         cond->as.binary.right->kind != EXPR_INT) ||
        !cg_view_append_int_expr(cg, cond->as.binary.right, first, loop, view, 0) ||
        forge_str_eq(cond->as.binary.left->as.ident,
                     cond->as.binary.right->kind == EXPR_IDENT ?
                     cond->as.binary.right->as.ident : (ForgeStr){0})) return NULL;
    ForgeStr index = cond->as.binary.left->as.ident;
    bool zero_based = false;
    for (Stmt *pre = first; pre != loop; pre = pre->next)
        if (forge_str_eq(pre->as.let.name, index))
            zero_based = pre->as.let.init->kind == EXPR_INT &&
                         pre->as.let.init->as.int_val == 0;
    Stmt *append = loop->as.while_stmt.body ? loop->as.while_stmt.body->first : NULL;
    if (!zero_based || !append || append->kind != STMT_ASSIGN) return NULL;
    Expr *call = append->as.assign.value;
    if (!cg_view_accessor_call(cg, call, "fr_str_view_append_byte", 2) ||
        !cg_view_append_int_expr(cg, call->as.call.args[1], first, loop, view, 0)) return NULL;
    /* Bound depth before the shared syntax/range matcher recurses. */
    return cg_append_loop_matches(cg, view, loop, "fr_str_view_append_byte") ? loop : NULL;
}

static void emit_local_type(Codegen *cg, Stmt *s) {
    ForgeType type = s->as.let.type;
    if (s->let_flags.owned_ && type.kind == TY_STRUCT)
        fprintf(cg->out, "%srecord_%.*s", private_prefix(cg), (int)type.struct_name.len, type.struct_name.data);
    else
        c_type_name(cg->out, type);
}

static void emit_local_let(Codegen *cg, Stmt *s) {
    Expr *init = s->as.let.init;
    bool needs_temporary = cg_expr_mentions(init, s->as.let.name, 0);
    char temporary[sizeof(cg->private_prefix) + 32];
    if (needs_temporary) {
        /* C brings the new name into scope before evaluating its initializer. */
        snprintf(temporary, sizeof(temporary), "%sm%zu", private_prefix(cg), cg->move_temp++);
        cg_indent(cg);
        emit_local_type(cg, s);
        fprintf(cg->out, " %s = ", temporary);
        emit_expr(cg, init);
        fputs(";\n", cg->out);
    }
    cg_indent(cg);
    emit_local_type(cg, s);
    fprintf(cg->out, " %.*s", (int)s->as.let.name.len, s->as.let.name.data);
    if (s->as.let.init) {
        fputs(" = ", cg->out);
        if (needs_temporary) fputs(temporary, cg->out);
        else emit_expr(cg, s->as.let.init);
    }
    fputs(";\n", cg->out);
    cg_push_local(cg, s->as.let.name);
    int64_t failure;
    const char *release = forge_resource_cleanup((ForgeResource)s->as.let.resource, &failure);
    if (!release) return;
    cg->releases = forge_array_reserve(cg->releases, cg->release_count, &cg->release_cap,
                                       sizeof(*cg->releases), 8);
    size_t id = cg->move_temp++;
    cg->releases[cg->release_count++] = (struct CgRelease){s->decl_id, release, failure, id};
    cg_line(cg, "int64_t *%sr%zu = &%.*s;", private_prefix(cg), id,
            (int)s->as.let.name.len, s->as.let.name.data);
}

static void emit_append_loop_legacy(Codegen *cg, Stmt *loop,
                                    const char *proc_var, bool in_coro) {
    cg_line(cg, "while (");
    emit_expr(cg, loop->as.while_stmt.cond);
    fputs(") {\n", cg->out);
    cg->indent++;
    emit_loop_body(cg, loop->as.while_stmt.body->first, proc_var, in_coro);
    cg->indent--;
    cg_line(cg, "}");
}

static void emit_append_loop_builder(Codegen *cg, Stmt *loop, ForgeStr text,
                                     const char *proc_var, bool in_coro) {
    Stmt *append = loop->as.while_stmt.body->first;
    Stmt *step = append->next;
    int id = ++cg->label_seq;
    char builder[64], byte[64], has_work[64], did_append[64];
    do {
        snprintf(builder, sizeof(builder), "__forge_append_builder_%d", id++);
        snprintf(byte, sizeof(byte), "__forge_append_byte_%d", id);
        snprintf(has_work, sizeof(has_work), "__forge_append_work_%d", id);
        snprintf(did_append, sizeof(did_append), "__forge_append_did_%d", id);
    } while (cg_is_local(cg, forge_str(builder)) || cg_is_local(cg, forge_str(byte)) ||
             cg_is_local(cg, forge_str(has_work)) || cg_is_local(cg, forge_str(did_append)));

    Stmt *saved_increment = cg->safe_increment;
    cg->safe_increment = prove_loop_increment(cg, loop->as.while_stmt.cond,
                                               loop->as.while_stmt.body, step);
    cg_line(cg, "{");
    cg->indent++;
    cg_line(cg, "int %s = (", has_work);
    emit_expr(cg, loop->as.while_stmt.cond);
    fputs(") != 0;\n", cg->out);
    cg_line(cg, "int64_t %s = %s ? fr_str_builder() : 0;", builder, has_work);
    cg_line(cg, "if (%s) {", builder);
    cg->indent++;
    cg_line(cg, "int %s = 0;", did_append);
    cg_line(cg, "while (");
    emit_expr(cg, loop->as.while_stmt.cond);
    fputs(") {\n", cg->out);
    cg->indent++;
    cg_line(cg, "int64_t %s = ", byte);
    emit_expr(cg, append->as.assign.value->as.call.args[1]);
    fputs(";\n", cg->out);
    cg_line(cg, "if (fr_str_builder_char(%s, %s) == 0) {", builder, byte);
    cg->indent++;
    cg_line(cg, "if (%s) %.*s = fr_str_append(fr_detail_str_builder_current(%s), %s);",
            did_append, (int)text.len, text.data, builder, byte);
    cg_line(cg, "else %.*s = fr_str_append(%.*s, %s);",
            (int)text.len, text.data, (int)text.len, text.data, byte);
    cg_indent(cg);
    fprintf(cg->out, "%.*s = ", (int)step->as.assign.name.len, step->as.assign.name.data);
    emit_assignment_rhs(cg, step);
    fputs(";\n", cg->out);
    cg_line(cg, "%s = 0;", builder);
    cg_line(cg, "break;");
    cg->indent--;
    cg_line(cg, "}");
    cg_line(cg, "%s = 1;", did_append);
    cg_indent(cg);
    fprintf(cg->out, "%.*s = ", (int)step->as.assign.name.len, step->as.assign.name.data);
    emit_assignment_rhs(cg, step);
    fputs(";\n", cg->out);
    cg->indent--;
    cg_line(cg, "}");
    cg_line(cg, "if (%s && %s) %.*s = fr_str_builder_finish_take(%s);",
            builder, did_append, (int)text.len, text.data, builder);
    cg_line(cg, "if (!%s) {", builder);
    cg->indent++;
    emit_append_loop_legacy(cg, loop, proc_var, in_coro);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "} else {");
    cg->indent++;
    emit_append_loop_legacy(cg, loop, proc_var, in_coro);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "}");
    cg->safe_increment = saved_increment;
}

static void emit_view_append_loop_builder(Codegen *cg, Stmt *loop, ForgeStr view) {
    Stmt *append = loop->as.while_stmt.body->first, *step = append->next;
    ForgeStr index = step->as.assign.name;
    char builder[64], byte[64], snapshot[64];
    do {
        int id = ++cg->label_seq;
        snprintf(builder, sizeof(builder), "__forge_view_builder_%d", id);
        snprintf(byte, sizeof(byte), "__forge_view_byte_%d", id);
        snprintf(snapshot, sizeof(snapshot), "__forge_view_snapshot_%d", id);
    } while (cg_is_local(cg, forge_str(builder)) || cg_is_local(cg, forge_str(byte)) ||
             cg_is_local(cg, forge_str(snapshot)));
    Stmt *saved_increment = cg->safe_increment;
    cg->safe_increment = prove_loop_increment(cg, loop->as.while_stmt.cond,
                                               loop->as.while_stmt.body, step);
    cg_line(cg, "{");
    cg->indent++;
    cg_line(cg, "int64_t %s = 0;", builder);
    cg_line(cg, "while (");
    emit_expr(cg, loop->as.while_stmt.cond);
    fputs(") {\n", cg->out);
    cg->indent++;
    /* Even a zero source view evaluates its byte argument, including traps.
     * Lazily allocate only after that evaluation and the first true guard. */
    cg_line(cg, "int64_t %s = ", byte);
    emit_expr(cg, append->as.assign.value->as.call.args[1]);
    fputs(";\n", cg->out);
    cg_line(cg, "if (%.*s) {", (int)view.len, view.data);
    cg->indent++;
    cg_line(cg, "if (!%s) %s = fr_str_builder();", builder, builder);
    /* Here the original prefix length equals the zero-based index. Match the
     * immutable operation's size limit, including its view metadata, on 32-bit
     * platforms too. Allocation failure is sticky; never use string recovery. */
    cg_line(cg, "if (!%s || (uint64_t)%.*s > SIZE_MAX - sizeof(fr_detail_str_view) - 2 ||",
            builder, (int)index.len, index.data);
    cg_line(cg, "    !fr_str_builder_char(%s, %s)) {", builder, byte);
    cg->indent++;
    cg_line(cg, "%.*s = 0;", (int)view.len, view.data);
    cg_line(cg, "%s = 0;", builder);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "}");
    cg_indent(cg);
    fprintf(cg->out, "%.*s = ", (int)index.len, index.data);
    emit_assignment_rhs(cg, step);
    fputs(";\n", cg->out);
    cg->indent--;
    cg_line(cg, "}");
    /* No iteration means no builder and leaves the exact initial view intact.
     * Detach before publishing: later consumers cannot see mutable storage. */
    cg_line(cg, "if (%s) {", builder);
    cg->indent++;
    cg_line(cg, "const char *%s = fr_str_builder_finish_take(%s);", snapshot, builder);
    cg_line(cg, "%.*s = %s ? fr_str_view(%s) : 0;",
            (int)view.len, view.data, snapshot, snapshot);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "}");
    cg->safe_increment = saved_increment;
}

static void emit_reserved_builder_loop(Codegen *cg, CgReservedBuilderLoop plan,
                                       ForgeStr builder, const char *proc_var) {
    Stmt *loop = plan.loop, *step = loop->as.while_stmt.body->first->next;
    ForgeStr index = plan.index->as.let.name;
    ForgeStr bound = loop->as.while_stmt.cond->as.binary.right->as.ident;
    char descriptor[64], data[64];
    int id = ++cg->label_seq;
    do {
        snprintf(descriptor, sizeof(descriptor), "__forge_reserved_builder_%d", id);
        snprintf(data, sizeof(data), "__forge_reserved_data_%d", id++);
    } while (cg_is_local(cg, forge_str(descriptor)) || cg_is_local(cg, forge_str(data)) ||
             cg_lookup_fn(cg, forge_str(descriptor)) || cg_lookup_fn(cg, forge_str(data)));
    Stmt *saved_increment = cg->safe_increment;
    cg->safe_increment = step;
    cg_line(cg, "{");
    cg->indent++;
    cg_line(cg, "fr_detail_str_builder *%s = fr_handle_pin(%.*s, FR_HANDLE_BUILDER);",
            descriptor, (int)builder.len, builder.data);
    cg_line(cg, "if (%s && %.*s > 0 && %s->data && %s->len == 0 && %s->cap > (uint64_t)%.*s) {",
            descriptor, (int)bound.len, bound.data, descriptor, descriptor, descriptor,
            (int)bound.len, bound.data);
    cg->indent++;
    cg_line(cg, "char *%s = %s->data;", data, descriptor);
    cg_line(cg, "while (%.*s < %.*s) {", (int)index.len, index.data, (int)bound.len, bound.data);
    cg->indent++;
    cg_indent(cg);
    fprintf(cg->out, "%s[%.*s] = (char)(", data, (int)index.len, index.data);
    emit_expr(cg, plan.byte);
    fputs(");\n", cg->out);
    cg_line(cg, "%.*s = %.*s + INT64_C(1);", (int)index.len, index.data, (int)index.len, index.data);
    cg->indent--;
    cg_line(cg, "}");
    cg_line(cg, "%s->len = (size_t)%.*s;", descriptor, (int)bound.len, bound.data);
    cg_line(cg, "fr_handle_unpin(%.*s);", (int)builder.len, builder.data);
    cg->indent--;
    cg_line(cg, "} else {");
    cg_line(cg, "if (%s) fr_handle_unpin(%.*s);", descriptor, (int)builder.len, builder.data);
    cg->indent++;
    cg_line(cg, "while (%.*s < %.*s) {", (int)index.len, index.data, (int)bound.len, bound.data);
    cg->indent++;
    emit_loop_body(cg, loop->as.while_stmt.body->first, proc_var, false);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "}");
    cg->safe_increment = saved_increment;
}

/* A pure two-assignment recurrence closes the nonnegative Mersenne range.
 * Version the whole loop instead of testing that range for every update. */
static bool emit_mersenne_loop_version(Codegen *cg, Stmt *loop,
                                       const char *proc_var) {
    if (!cg->prove_loop_increments || cg->state_prefix || !cg->safe_increment) return false;
    Stmt *update = loop->as.while_stmt.body->first;
    Stmt *step = update ? update->next : NULL;
    if (!update || update->kind != STMT_ASSIGN || !step || step->next ||
        step != cg->safe_increment) return false;
    Expr *value = NULL;
    int64_t multiplier, modulus, addend;
    unsigned shift;
    if (!cg_mersenne_modmul(cg, update->as.assign.value, &value,
                            &multiplier, &modulus, &addend, &shift) ||
        !forge_str_eq(update->as.assign.name, value->as.ident) ||
        forge_str_eq(update->as.assign.name, step->as.assign.name) ||
        (uint64_t)(modulus - 1) > ((uint64_t)INT64_MAX - (uint64_t)addend) / (uint64_t)multiplier)
        return false;
    char product[64], folded[64];
    int id = ++cg->label_seq;
    do {
        snprintf(product, sizeof(product), "__forge_mersenne_product_%d", id);
        snprintf(folded, sizeof(folded), "__forge_mersenne_folded_%d", id++);
    } while (cg_is_local(cg, forge_str(product)) || cg_is_local(cg, forge_str(folded)) ||
             cg_lookup_fn(cg, forge_str(product)) || cg_lookup_fn(cg, forge_str(folded)));
    ForgeStr name = value->as.ident;
    cg_line(cg, "if ((");
    emit_expr(cg, loop->as.while_stmt.cond);
    fprintf(cg->out, ") && %.*s >= 0 && %.*s < INT64_C(%lld)) {\n",
            (int)name.len, name.data, (int)name.len, name.data, (long long)modulus);
    cg->indent++;
    cg_line(cg, "while (");
    emit_expr(cg, loop->as.while_stmt.cond);
    fputs(") {\n", cg->out);
    cg->indent++;
    cg_line(cg, "uint64_t %s = (uint64_t)%.*s * UINT64_C(%lld);",
            product, (int)name.len, name.data, (long long)multiplier);
    if (addend)
        cg_line(cg, "%s += UINT64_C(%lld);", product, (long long)addend);
    cg_line(cg, "uint64_t %s = (%s >> %u) + (%s & UINT64_C(%lld));",
            folded, product, shift, product, (long long)modulus);
    cg_line(cg, "if (%s >= UINT64_C(%lld)) %s -= UINT64_C(%lld);",
            folded, (long long)modulus, folded, (long long)modulus);
    cg_line(cg, "%.*s = (int64_t)%s;", (int)name.len, name.data, folded);
    cg_indent(cg);
    fprintf(cg->out, "%.*s = ", (int)step->as.assign.name.len, step->as.assign.name.data);
    emit_assignment_rhs(cg, step);
    fputs(";\n", cg->out);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "} else {");
    cg->indent++;
    cg_line(cg, "while (");
    emit_expr(cg, loop->as.while_stmt.cond);
    fputs(") {\n", cg->out);
    cg->indent++;
    emit_loop_body(cg, loop->as.while_stmt.body->first, proc_var, false);
    cg->indent--;
    cg_line(cg, "}");
    cg->indent--;
    cg_line(cg, "}");
    return true;
}

static bool cg_ident_named(const Expr *e, ForgeStr name) {
    return e && e->kind == EXPR_IDENT && forge_str_eq(e->as.ident, name);
}

static bool cg_unit_assignment(const Stmt *s, ForgeStr name) {
    if (!s || s->kind != STMT_ASSIGN || !forge_str_eq(s->as.assign.name, name)) return false;
    Expr *e = s->as.assign.value;
    if (!e || e->kind != EXPR_BINARY || e->as.binary.op != BIN_ADD) return false;
    Expr *a = e->as.binary.left, *b = e->as.binary.right;
    if (a->kind == EXPR_INT) { Expr *swap = a; a = b; b = swap; }
    return cg_ident_named(a, name) && b->kind == EXPR_INT && b->as.int_val == 1;
}

static bool cg_integer_is(const Expr *e, int64_t value) {
    return e && e->kind == EXPR_INT && e->as.int_val == value;
}

static bool cg_power_mod_product(const Expr *e, ForgeStr a, ForgeStr b, ForgeStr modulus) {
    if (!e || e->kind != EXPR_BINARY || e->as.binary.op != BIN_MOD ||
        !cg_ident_named(e->as.binary.right, modulus)) return false;
    Expr *product = e->as.binary.left;
    return product && product->kind == EXPR_BINARY && product->as.binary.op == BIN_MUL &&
        ((cg_ident_named(product->as.binary.left, a) && cg_ident_named(product->as.binary.right, b)) ||
         (cg_ident_named(product->as.binary.left, b) && cg_ident_named(product->as.binary.right, a)));
}

/* Complete pure binary exponentiation, independent of function/parameter names.
 * Powers of two permit a signed wrapping mask; small positive moduli also permit
 * bounded reciprocal reduction. Other inputs keep the original checked, wrapping
 * body, including its initial remainder trap. */
static bool emit_bounded_mod_pow(Codegen *cg, FnDecl *fn) {
    if (!cg->prove_loop_increments || cg->state_prefix || fn->ret_type.kind != TY_INT) return false;
    for (Param *p = fn->params; p; p = p->next) {
        if (!cg->loop_scan_left) return false;
        cg->loop_scan_left--;
        if (p->type.kind != TY_INT) return false;
    }
    Stmt *lets[3], *s = fn->body.first;
    for (unsigned i = 0; i < 3; i++) {
        if (!s || s->kind != STMT_LET || s->as.let.type.kind != TY_INT ||
            !s->as.let.init || cg_is_local(cg, s->as.let.name)) return false;
        for (unsigned j = 0; j < i; j++)
            if (forge_str_eq(lets[j]->as.let.name, s->as.let.name)) return false;
        lets[i] = s; s = s->next;
    }
    Stmt *loop = s, *ret = s ? s->next : NULL;
    ForgeStr result = lets[0]->as.let.name, factor = lets[1]->as.let.name;
    ForgeStr power = lets[2]->as.let.name;
    if (!cg_integer_is(lets[0]->as.let.init, 1) || !loop || loop->kind != STMT_WHILE ||
        !loop->as.while_stmt.body || !ret || ret->kind != STMT_RETURN || ret->next ||
        !cg_ident_named(ret->as.ret, result)) return false;
    Expr *initial = lets[1]->as.let.init, *exponent = lets[2]->as.let.init;
    if (initial->kind != EXPR_BINARY || initial->as.binary.op != BIN_MOD ||
        !initial->as.binary.left || !initial->as.binary.right ||
        initial->as.binary.left->kind != EXPR_IDENT || initial->as.binary.right->kind != EXPR_IDENT ||
        exponent->kind != EXPR_IDENT) return false;
    ForgeStr base = initial->as.binary.left->as.ident, modulus = initial->as.binary.right->as.ident;
    ForgeStr exp = exponent->as.ident;
    if (!cg_is_local(cg, base) || !cg_is_local(cg, modulus) || !cg_is_local(cg, exp) ||
        checked_kind(cg, initial->as.binary.left) != TY_INT || checked_kind(cg, initial->as.binary.right) != TY_INT ||
        checked_kind(cg, exponent) != TY_INT) return false;
    Expr *cond = loop->as.while_stmt.cond;
    if (!cond || cond->kind != EXPR_BINARY || cond->as.binary.op != BIN_GT ||
        !cg_ident_named(cond->as.binary.left, power) || !cg_integer_is(cond->as.binary.right, 0)) return false;
    Stmt *bit = loop->as.while_stmt.body->first;
    Stmt *square = bit ? bit->next : NULL, *halve = square ? square->next : NULL;
    if (!bit || bit->kind != STMT_IF || bit->as.if_stmt.else_br || !bit->as.if_stmt.then_br ||
        !square || square->kind != STMT_ASSIGN || !forge_str_eq(square->as.assign.name, factor) ||
        !cg_power_mod_product(square->as.assign.value, factor, factor, modulus) ||
        !halve || halve->kind != STMT_ASSIGN || !forge_str_eq(halve->as.assign.name, power) || halve->next) return false;
    Expr *odd = bit->as.if_stmt.cond, *half = halve->as.assign.value;
    if (!odd || odd->kind != EXPR_BINARY || odd->as.binary.op != BIN_EQ ||
        !half || half->kind != EXPR_BINARY || half->as.binary.op != BIN_DIV ||
        !cg_ident_named(half->as.binary.left, power) || !cg_integer_is(half->as.binary.right, 2)) return false;
    Expr *remainder = odd->as.binary.left, *one = odd->as.binary.right;
    if (cg_integer_is(remainder, 1)) { Expr *swap = remainder; remainder = one; one = swap; }
    if (!cg_integer_is(one, 1) || !remainder || remainder->kind != EXPR_BINARY || remainder->as.binary.op != BIN_MOD ||
        !cg_ident_named(remainder->as.binary.left, power) || !cg_integer_is(remainder->as.binary.right, 2)) return false;
    Stmt *multiply = bit->as.if_stmt.then_br->first;
    if (!multiply || multiply->kind != STMT_ASSIGN || multiply->next ||
        !forge_str_eq(multiply->as.assign.name, result) ||
        !cg_power_mod_product(multiply->as.assign.value, result, factor, modulus)) return false;

    if (cg->loop_scan_left < 64) return false;
    cg->loop_scan_left -= 64;
    char names[8][64];
    const char *roles[] = {"divisor", "reciprocal", "factor", "result", "power", "product", "quotient", "mask"};
    if (cg->label_seq > INT_MAX - 65) return false;
    int id = ++cg->label_seq;
    unsigned attempts = 0;
    bool collision;
    do {
        if (attempts++ == 64 || !cg->loop_scan_left) return false;
        cg->loop_scan_left--;
        collision = false;
        for (unsigned i = 0; i < 8; i++) {
            snprintf(names[i], sizeof(names[i]), "__forge_pow_%s_%d", roles[i], id);
            if (cg_is_local(cg, forge_str(names[i])) || cg_resolve_fn_ref(cg, forge_str(names[i]))) collision = true;
        }
        id++;
    } while (collision);
    /* A power-of-two divisor also admits a full-width wrapping reduction.
     * For signed n with bits u, its truncating remainder is u&mask when n>=0
     * or the masked value is zero, and (u&mask)-d otherwise. Products are
     * unsigned so their low 64 bits exactly match Forge wrapping multiplication.
     * Unlike the bounded reciprocal path, this works for negative bases and
     * all positive int64 powers of two, without int128. */
    cg_line(cg, "if (%.*s > 1 && (%.*s & (%.*s - 1)) == 0 && %.*s > 0) {",
            (int)modulus.len, modulus.data, (int)modulus.len, modulus.data,
            (int)modulus.len, modulus.data, (int)exp.len, exp.data);
    cg->indent++;
    cg_line(cg, "uint64_t %s = (uint64_t)%.*s;", names[0], (int)modulus.len, modulus.data);
    cg_line(cg, "uint64_t %s = %s - UINT64_C(1);", names[7], names[0]);
    cg_line(cg, "uint64_t %s = (uint64_t)%.*s & %s;", names[2], (int)base.len, base.data, names[7]);
    cg_line(cg, "if (%.*s < 0 && %s) %s -= %s;", (int)base.len, base.data, names[2], names[2], names[0]);
    cg_line(cg, "uint64_t %s = 1, %s = (uint64_t)%.*s;", names[3], names[4], (int)exp.len, exp.data);
    cg_line(cg, "if (%s & 1) %s = %s;", names[4], names[3], names[2]);
    cg_line(cg, "%s >>= 1;", names[4]);
    cg_line(cg, "while (%s) {", names[4]); cg->indent++;
    cg_line(cg, "uint64_t %s = %s * %s;", names[5], names[2], names[2]);
    cg_line(cg, "%s = %s & %s;", names[2], names[5], names[7]);
    cg_line(cg, "if ((%s >> 63) && %s) %s -= %s;", names[5], names[2], names[2], names[0]);
    cg_line(cg, "if (%s & 1) {", names[4]); cg->indent++;
    cg_line(cg, "%s = %s * %s;", names[5], names[3], names[2]);
    cg_line(cg, "%s = %s & %s;", names[3], names[5], names[7]);
    cg_line(cg, "if ((%s >> 63) && %s) %s -= %s;", names[5], names[3], names[3], names[0]);
    cg->indent--; cg_line(cg, "}");
    cg_line(cg, "%s >>= 1;", names[4]);
    cg->indent--; cg_line(cg, "}");
    cg_line(cg, "return __forge_i64_bits(%s);", names[3]);
    cg->indent--; cg_line(cg, "}");
    cg_line(cg, "#if defined(__SIZEOF_INT128__)");
    cg_line(cg, "if (%.*s >= 0 && %.*s >= 0 && %.*s > 1 && %.*s <= INT64_C(2097152)) {",
            (int)base.len, base.data, (int)exp.len, exp.data,
            (int)modulus.len, modulus.data, (int)modulus.len, modulus.data);
    cg->indent++;
    cg_line(cg, "uint64_t %s = (uint64_t)%.*s;", names[0], (int)modulus.len, modulus.data);
    cg_line(cg, "uint64_t %s = UINT64_MAX / %s + UINT64_C(1);", names[1], names[0]);
    cg_line(cg, "uint64_t %s = (uint64_t)%.*s %% %s;", names[2], (int)base.len, base.data, names[0]);
    cg_line(cg, "uint64_t %s = 1, %s = (uint64_t)%.*s;", names[3], names[4], (int)exp.len, exp.data);
    cg_line(cg, "if (%s) {", names[4]); cg->indent++;
    cg_line(cg, "if (%s & 1) %s = %s;", names[4], names[3], names[2]);
    cg_line(cg, "%s >>= 1;", names[4]);
    cg_line(cg, "while (%s) {", names[4]); cg->indent++;
    cg_line(cg, "uint64_t %s = %s * %s;", names[5], names[2], names[2]);
    /* For B=2^64, R=ceil(B/d), e=d*R-B<d, n<d^2 and d<=2^21:
     * n*e < B <= (d-n%d)*B (n=0 is immediate), so floor(n*R/B)
     * is exactly floor(n/d). No quotient correction or signed wrap occurs. */
    cg_line(cg, "uint64_t %s = (uint64_t)(((unsigned __int128)%s * %s) >> 64);", names[6], names[5], names[1]);
    cg_line(cg, "%s = %s - %s * %s;", names[2], names[5], names[6], names[0]);
    cg_line(cg, "if (%s & 1) {", names[4]); cg->indent++;
    cg_line(cg, "%s = %s * %s;", names[5], names[3], names[2]);
    cg_line(cg, "%s = (uint64_t)(((unsigned __int128)%s * %s) >> 64);", names[6], names[5], names[1]);
    cg_line(cg, "%s = %s - %s * %s;", names[3], names[5], names[6], names[0]);
    cg->indent--; cg_line(cg, "}");
    cg_line(cg, "%s >>= 1;", names[4]);
    cg->indent--; cg_line(cg, "}"); cg->indent--; cg_line(cg, "}");
    cg_line(cg, "return (int64_t)%s;", names[3]);
    cg->indent--; cg_line(cg, "}"); cg_line(cg, "#endif");
    return true;
}

/* Recognize a complete, pure periodic byte sum by syntax/binding, never by
 * function name. Only its sum escapes; index/weight state is dead on return. */
static bool emit_periodic_view_sum(Codegen *cg, FnDecl *fn) {
    if (!cg->prove_loop_increments || cg->state_prefix || fn->ret_type.kind != TY_INT) return false;
    for (Param *p = fn->params; p; p = p->next) {
        if (!cg->loop_scan_left) return false;
        cg->loop_scan_left--;
        if (p->type.kind != TY_INT) return false;
    }
    Stmt *lets[4];
    Stmt *s = fn->body.first;
    for (unsigned i = 0; i < 4; i++) {
        if (!s || s->kind != STMT_LET || s->as.let.type.kind != TY_INT ||
            !s->as.let.init || cg_is_local(cg, s->as.let.name)) return false;
        for (unsigned j = 0; j < i; j++)
            if (forge_str_eq(lets[j]->as.let.name, s->as.let.name)) return false;
        lets[i] = s; s = s->next;
    }
    Stmt *loop = s, *ret = s ? s->next : NULL;
    if (!loop || loop->kind != STMT_WHILE || !loop->as.while_stmt.body ||
        !ret || ret->kind != STMT_RETURN || ret->next) return false;
    ForgeStr n = lets[0]->as.let.name, index = lets[1]->as.let.name;
    ForgeStr sum = lets[2]->as.let.name, weight = lets[3]->as.let.name;
    Expr *length = lets[0]->as.let.init;
    if (!cg_view_accessor_call(cg, length, "fr_str_view_len", 1) ||
        cg_resolve_fn_ref(cg, length->as.call.name) ||
        length->as.call.args[0]->kind != EXPR_IDENT) return false;
    ForgeStr view = length->as.call.args[0]->as.ident;
    if (!cg_is_local(cg, view) || checked_kind(cg, length->as.call.args[0]) != TY_INT ||
        lets[1]->as.let.init->kind != EXPR_INT || lets[1]->as.let.init->as.int_val != 0 ||
        lets[2]->as.let.init->kind != EXPR_INT || lets[2]->as.let.init->as.int_val != 0 ||
        !cg_ident_named(ret->as.ret, sum)) return false;
    Expr *initial = lets[3]->as.let.init;
    if (initial->kind != EXPR_BINARY || initial->as.binary.op != BIN_ADD) return false;
    Expr *mod = initial->as.binary.left, *one = initial->as.binary.right;
    if (mod->kind == EXPR_INT) { Expr *swap = mod; mod = one; one = swap; }
    if (one->kind != EXPR_INT || one->as.int_val != 1 || mod->kind != EXPR_BINARY ||
        mod->as.binary.op != BIN_MOD || mod->as.binary.left->kind != EXPR_IDENT ||
        mod->as.binary.right->kind != EXPR_INT) return false;
    ForgeStr offset = mod->as.binary.left->as.ident;
    int64_t period = mod->as.binary.right->as.int_val;
    if (period < 1 || period > 32 || !cg_is_local(cg, offset) ||
        checked_kind(cg, mod->as.binary.left) != TY_INT) return false;
    Expr *cond = loop->as.while_stmt.cond;
    if (!cond || cond->kind != EXPR_BINARY || cond->as.binary.op != BIN_LT ||
        !cg_ident_named(cond->as.binary.left, index) || !cg_ident_named(cond->as.binary.right, n)) return false;
    Stmt *add = loop->as.while_stmt.body->first;
    Stmt *step = add ? add->next : NULL, *advance = step ? step->next : NULL;
    Stmt *reset = advance ? advance->next : NULL;
    if (!add || add->kind != STMT_ASSIGN || !forge_str_eq(add->as.assign.name, sum) ||
        !cg_unit_assignment(step, index) || !cg_unit_assignment(advance, weight) ||
        !reset || reset->kind != STMT_IF || reset->next || reset->as.if_stmt.else_br) return false;
    Expr *addition = add->as.assign.value;
    if (!addition || addition->kind != EXPR_BINARY || addition->as.binary.op != BIN_ADD) return false;
    Expr *acc = addition->as.binary.left, *product = addition->as.binary.right;
    if (!cg_ident_named(acc, sum)) { Expr *swap = acc; acc = product; product = swap; }
    if (!cg_ident_named(acc, sum) || product->kind != EXPR_BINARY || product->as.binary.op != BIN_MUL) return false;
    Expr *at = product->as.binary.left, *factor = product->as.binary.right;
    if (cg_ident_named(at, weight)) { Expr *swap = at; at = factor; factor = swap; }
    if (!cg_ident_named(factor, weight) || !cg_view_accessor_call(cg, at, "fr_str_view_at", 2) ||
        cg_resolve_fn_ref(cg, at->as.call.name) ||
        !cg_ident_named(at->as.call.args[0], view) || !cg_ident_named(at->as.call.args[1], index)) return false;
    Expr *test = reset->as.if_stmt.cond;
    Stmt *assign = reset->as.if_stmt.then_br ? reset->as.if_stmt.then_br->first : NULL;
    if (!test || test->kind != EXPR_BINARY || test->as.binary.op != BIN_GT ||
        !cg_ident_named(test->as.binary.left, weight) || test->as.binary.right->kind != EXPR_INT ||
        test->as.binary.right->as.int_val != period || !assign || assign->kind != STMT_ASSIGN ||
        assign->next || !forge_str_eq(assign->as.assign.name, weight) ||
        !assign->as.assign.value || assign->as.assign.value->kind != EXPR_INT ||
        assign->as.assign.value->as.int_val != 1) return false;

    /* All syntax walks above are fixed-size. Bound the coefficient array and
     * the matching work independently of input size. */
    if (cg->loop_scan_left < 64) return false;
    cg->loop_scan_left -= 64;
    char names[8][64];
    const char *roles[] = {"view", "weight", "data", "count", "index", "sum", "weights", "j"};
    int id = ++cg->label_seq;
    bool collision;
    unsigned attempts = 0;
    do {
        if (attempts++ == 64 || !cg->loop_scan_left) return false;
        cg->loop_scan_left--;
        collision = false;
        for (unsigned i = 0; i < 8; i++) {
            snprintf(names[i], sizeof(names[i]), "__forge_periodic_%s_%d", roles[i], id);
            if (cg_is_local(cg, forge_str(names[i])) || cg_resolve_fn_ref(cg, forge_str(names[i]))) collision = true;
        }
        id++;
    } while (collision);
    cg_line(cg, "{"); cg->indent++;
    cg_line(cg, "const fr_detail_str_view *%s = fr_handle_pin(%.*s, FR_HANDLE_VIEW);",
            names[0], (int)view.len, view.data);
    cg_line(cg, "int64_t %s = %.*s %% INT64_C(%lld) + INT64_C(1);",
            names[1], (int)offset.len, offset.data, (long long)period);
    cg_line(cg, "if (%s && %s->data && %s->len <= (uint64_t)INT64_MAX && %s > 0) {",
            names[0], names[0], names[0], names[1]); cg->indent++;
    cg_line(cg, "const unsigned char *%s = (const unsigned char *)%s->data;", names[2], names[0]);
    cg_line(cg, "uint64_t %s = (uint64_t)%s->len, %s = 0, %s = 0;", names[3], names[0], names[4], names[5]);
    cg_line(cg, "unsigned %s[%lld];", names[6], (long long)period);
    cg_line(cg, "for (unsigned %s = 0; %s < %lld; %s++) {", names[7], names[7], (long long)period, names[7]);
    cg->indent++;
    cg_line(cg, "%s[%s] = (unsigned)%s + %s;", names[6], names[7], names[1], names[7]);
    cg_line(cg, "if (%s[%s] > %lld) %s[%s] -= %lld;", names[6], names[7], (long long)period,
            names[6], names[7], (long long)period);
    cg->indent--; cg_line(cg, "}");
    cg_line(cg, "while (%s - %s >= %lld) {", names[3], names[4], (long long)period); cg->indent++;
    cg_line(cg, "for (unsigned %s = 0; %s < %lld; %s++)", names[7], names[7], (long long)period, names[7]);
    cg_line(cg, "    %s += (uint64_t)(%s[%s + %s] * %s[%s]);", names[5], names[2], names[4], names[7], names[6], names[7]);
    cg_line(cg, "%s += %lld;", names[4], (long long)period); cg->indent--; cg_line(cg, "}");
    cg_line(cg, "unsigned %s = 0;", names[7]);
    cg_line(cg, "while (%s < %s) {", names[4], names[3]); cg->indent++;
    cg_line(cg, "%s += (uint64_t)(%s[%s] * %s[%s]);", names[5], names[2], names[4], names[6], names[7]);
    cg_line(cg, "%s++; %s++;", names[4], names[7]); cg->indent--; cg_line(cg, "}");
    cg_line(cg, "fr_handle_unpin(%.*s);", (int)view.len, view.data);
    cg_line(cg, "return __forge_i64_bits(%s);", names[5]);
    cg->indent--; cg_line(cg, "}");
    cg_line(cg, "if (%s) fr_handle_unpin(%.*s);", names[0], (int)view.len, view.data);
    cg->indent--; cg_line(cg, "}");
    return true;
}

static bool emit_return_match_switch(Codegen *cg, Stmt *match, const char *proc_var) {
    MatchArm *previous = NULL;
    for (MatchArm *arm = match->as.match_stmt.arms; arm; arm = arm->next) {
        const Stmt *body = arm->body->first;
        if (!body || body->kind != STMT_RETURN || body->next) return false;
        if (arm->wildcard) {
            if (arm->next) return false;
        } else {
            if (previous && arm->int_pat <= previous->int_pat) return false;
            previous = arm;
        }
    }
    if (!previous) return false;
    cg_indent(cg);
    fputs("switch ((int64_t)(", cg->out);
    emit_expr(cg, match->as.match_stmt.scrutinee);
    fputs(")) {\n", cg->out);
    for (MatchArm *arm = match->as.match_stmt.arms; arm; arm = arm->next) {
        if (arm->wildcard) cg_line(cg, "default:");
        else {
            cg_indent(cg);
            fputs("case ", cg->out);
            emit_c_int_literal(cg->out, arm->int_pat);
            fputs(":\n", cg->out);
        }
        cg->indent++;
        emit_block_stmts(cg, arm->body->first, proc_var, false);
        cg->indent--;
    }
    cg_line(cg, "}");
    return true;
}

static void emit_stmts(Codegen *cg, Stmt *s, const char *proc_var, bool in_coro) {
    cg_enter(cg);
    Stmt *block_first = s;
    while (s) {
        cg->received = in_coro ? received_expr(s) : NULL;
        if (cg->received) {
            int resume = ++cg->resume_step;
            cg_line(cg, "case %d:;", resume);
            const char *prefix = private_prefix(cg);
            cg_line(cg, "if (!fr_try_recv(fr_coro_process(%scoro), &%smsg)) {", prefix, prefix);
            cg_line(cg, "    fr_coro_set_step(%scoro, %d);", prefix, resume);
            cg_line(cg, "    return FR_CORO_WAITING_RECV;");
            cg_line(cg, "}");
            if (cg->received->type.kind == TY_STRING)
                cg_line(cg, "if (!%sreceive_string(%scoro, &%smsg)) return FR_CORO_ERROR;", prefix, prefix, prefix);
            else cg_line(cg, "fr_msg_free_payload(&%smsg);", prefix);
        }
        switch (s->kind) {
        case STMT_LET: {
            if (in_coro) {
                emit_coro_let(cg, s);
                break;
            }
            Stmt *append_loop = NULL;
            CgReservedBuilderLoop reserved = !in_coro ? cg_reserved_builder_loop(cg, s) : (CgReservedBuilderLoop){0};
            Stmt *view_append_loop = !in_coro ? cg_find_view_append_loop(cg, s) : NULL;
            if (!in_coro && !cg->state_prefix && cg_is_empty_string_let(s))
                append_loop = cg_find_append_loop(cg, s->next, s->as.let.name);
            emit_local_let(cg, s);
            if (reserved.loop) {
                if (reserved.guard) emit_if_stmt(cg, reserved.guard, proc_var, false);
                emit_local_let(cg, reserved.index);
                emit_reserved_builder_loop(cg, reserved, s->as.let.name, proc_var);
                s = reserved.loop;
            } else if (view_append_loop) {
                for (Stmt *pre = s->next; pre != view_append_loop; pre = pre->next)
                    emit_local_let(cg, pre);
                emit_view_append_loop_builder(cg, view_append_loop, s->as.let.name);
                s = view_append_loop;
            } else if (append_loop) {
                for (Stmt *pre = s->next; pre != append_loop; pre = pre->next)
                    emit_local_let(cg, pre);
                emit_append_loop_builder(cg, append_loop, s->as.let.name, proc_var, in_coro);
                s = append_loop;
            }
            break;
        }
        case STMT_EXPR:
            cg_indent(cg);
            emit_expr(cg, s->as.expr);
            fputs(";\n", cg->out);
            break;
        case STMT_RETURN:
            cg_indent(cg);
            if (in_coro) {
                if (s->as.ret) {
                    fputs("(void)(", cg->out);
                    emit_expr(cg, s->as.ret);
                    fputs("); ", cg->out);
                }
                fputs("return FR_CORO_DONE;\n", cg->out);
                break;
            }
            if (cg->release_count) {
                /* Evaluate the result while every owner is still live. */
                fputs("{\n", cg->out);
                cg->indent++;
                if (s->as.ret) {
                    cg_indent(cg);
                    c_type_name(cg->out, expr_facts(cg->prog, cg->expansion, s->as.ret).type);
                    fprintf(cg->out, " %sresult = ", private_prefix(cg));
                    emit_expr(cg, s->as.ret);
                    fputs(";\n", cg->out);
                }
                emit_releases_from(cg, 0);
                if (s->as.ret) cg_line(cg, "return %sresult;", private_prefix(cg));
                else cg_line(cg, "return;");
                cg->indent--;
                cg_line(cg, "}");
                break;
            }
            fputs("return ", cg->out);
            if (s->as.ret) emit_expr(cg, s->as.ret);
            fputs(";\n", cg->out);
            break;
        case STMT_IF:
            emit_if_stmt(cg, s, proc_var, in_coro);
            break;
        case STMT_WHILE: {
            Stmt *saved_increment = cg->safe_increment;
            ForgeStr saved_view_at_view = cg->safe_view_at_view;
            ForgeStr saved_view_at_index = cg->safe_view_at_index;
            cg->safe_increment = prove_loop_increment(cg, s->as.while_stmt.cond,
                s->as.while_stmt.body, s->as.while_stmt.body->last);
            cg->safe_view_at_view = (ForgeStr){0};
            cg->safe_view_at_index = (ForgeStr){0};
            if (!in_coro) prove_view_at_loop(cg, block_first, s, cg->safe_increment);
            if (!in_coro && emit_mersenne_loop_version(cg, s, proc_var)) {
                cg->safe_increment = saved_increment;
                cg->safe_view_at_view = saved_view_at_view;
                cg->safe_view_at_index = saved_view_at_index;
                break;
            }
            ForgeStr pinned = cg->safe_view_at_view;
            if (pinned.len) {
                cg_line(cg, "{");
                cg->indent++;
                cg_line(cg, "void *%sview_pin = fr_handle_pin(%.*s, FR_HANDLE_VIEW);",
                        private_prefix(cg), (int)pinned.len, pinned.data);
                cg_line(cg, "if (%sview_pin) {", private_prefix(cg));
                cg->indent++;
            }
            cg_line(cg, "while (");
            emit_expr(cg, s->as.while_stmt.cond);
            fputs(") {\n", cg->out);
            cg->indent++;
            /* C's own `continue` is correct for a while loop. */
            int saved_cont = cg->continue_label;
            cg->continue_label = 0;
            emit_loop_body(cg, s->as.while_stmt.body->first, proc_var, in_coro);
            cg->continue_label = saved_cont;
            cg->safe_increment = saved_increment;
            cg->safe_view_at_view = saved_view_at_view;
            cg->safe_view_at_index = saved_view_at_index;
            cg->indent--;
            cg_indent(cg);
            fputs("}\n", cg->out);
            if (pinned.len) {
                cg_line(cg, "fr_handle_unpin(%.*s);", (int)pinned.len, pinned.data);
                cg->indent--;
                cg_line(cg, "} else {");
                cg->indent++;
                cg_line(cg, "while (");
                emit_expr(cg, s->as.while_stmt.cond);
                fputs(") {\n", cg->out);
                cg->indent++;
                cg->continue_label = 0;
                emit_loop_body(cg, s->as.while_stmt.body->first, proc_var, false);
                cg->continue_label = saved_cont;
                cg->indent--;
                cg_line(cg, "}");
                cg->indent--;
                cg_line(cg, "}");
                cg->indent--;
                cg_line(cg, "}");
            }
            break;
        }
        case STMT_FOR: {
            Stmt *saved_increment = cg->safe_increment;
            size_t saved_locals = cg->local_count;
            size_t saved_releases = cg->release_count;
            bool inline_step = for_step_inlinable(s->as.for_stmt.step) &&
                !(in_coro && s->as.for_stmt.step && received_expr(s->as.for_stmt.step));
            int saved_cont = cg->continue_label;
            cg_indent(cg);
            fputs("{\n", cg->out);
            cg->indent++;
            if (s->as.for_stmt.init) emit_stmts(cg, s->as.for_stmt.init, proc_var, in_coro);
            cg->safe_increment = prove_loop_increment(cg, s->as.for_stmt.cond,
                s->as.for_stmt.body, s->as.for_stmt.step);
            if (inline_step) {
                /* Real C for-loop: `continue` then runs the step, as it must.
                 * The while-desugaring below skips it and spins forever. */
                cg_indent(cg);
                fputs("for (; ", cg->out);
                emit_expr(cg, s->as.for_stmt.cond);
                fputs("; ", cg->out);
                if (s->as.for_stmt.step) emit_for_step_inline(cg, s->as.for_stmt.step);
                fputs(") {\n", cg->out);
                cg->indent++;
                cg->continue_label = 0;
                emit_loop_body(cg, s->as.for_stmt.body->first, proc_var, in_coro);
                cg->continue_label = saved_cont;
                cg->indent--;
                cg_indent(cg);
                fputs("}\n", cg->out);
            } else {
                /* For a step we cannot inline, desugar to a
                 * while loop, and route `continue` to a label placed just
                 * before the step so the step still runs. */
                int label = ++cg->label_seq;
                cg_indent(cg);
                fputs("while (", cg->out);
                emit_expr(cg, s->as.for_stmt.cond);
                fputs(") {\n", cg->out);
                cg->indent++;
                cg->continue_label = s->as.for_stmt.step ? label : 0;
                emit_loop_body(cg, s->as.for_stmt.body->first, proc_var, in_coro);
                cg->continue_label = saved_cont;
                if (s->as.for_stmt.step) {
                    cg_line(cg, "__forge_cont_%d: ;", label);
                    emit_stmts(cg, s->as.for_stmt.step, proc_var, in_coro);
                }
                cg->indent--;
                cg_indent(cg);
                fputs("}\n", cg->out);
            }
            emit_releases_from(cg, saved_releases);
            cg->release_count = saved_releases;
            cg->indent--;
            cg_indent(cg);
            fputs("}\n", cg->out);
            forge_local_truncate(&cg->local_index, saved_locals); cg->local_count = saved_locals;
            cg->safe_increment = saved_increment;
            break;
        }
        case STMT_BREAK:
            emit_releases_from(cg, cg->loop_releases);
            cg_line(cg, "break;");
            break;
        case STMT_CONTINUE:
            emit_releases_from(cg, cg->loop_releases);
            if (cg->continue_label) cg_line(cg, "goto __forge_cont_%d;", cg->continue_label);
            else cg_line(cg, "continue;");
            break;
        case STMT_SPAWN:
            cg_indent(cg);
            coro_symbol(cg, s->as.spawn.coro_name, "spawn");
            fprintf(cg->out, "(%s", proc_var);
            for (size_t i = 0; i < s->as.spawn.arg_count; i++) {
                fputs(", ", cg->out);
                emit_expr(cg, s->as.spawn.args[i]);
            }
            fputs(");\n", cg->out);
            break;
        case STMT_SEND:
            cg_indent(cg);
            if (s->as.send.move_) {
                fprintf(cg->out, "%ssend_owned_string((", private_prefix(cg));
                emit_expr(cg, s->as.send.target);
                fprintf(cg->out, "), %d, &", s->as.send.tag);
                if (!s->as.send.value || s->as.send.value->kind != EXPR_IDENT)
                    forge_die("owned send requires a named string binding");
                emit_binding(cg, s->as.send.value->as.ident);
                fputs(");\n", cg->out);
            } else {
                fputs("fr_send_handle((", cg->out);
                emit_expr(cg, s->as.send.target);
                fprintf(cg->out, "), %d, ", s->as.send.tag);
                emit_expr(cg, s->as.send.value);
                fputs(", NULL, 0);\n", cg->out);
            }
            break;
        case STMT_YIELD: {
            int resume = ++cg->resume_step;
            cg_line(cg, "if (fr_coro_inline_yield(%scoro, %d)) return FR_CORO_YIELDED;", private_prefix(cg), resume);
            cg_line(cg, "case %d:;", resume);
            break;
        }
        case STMT_AWAIT: {
            int resume = ++cg->resume_step;
            cg_indent(cg);
            fprintf(cg->out, "%sfd = ", cg->state_prefix);
            emit_expr(cg, s->as.await_expr);
            fputs(";\n", cg->out);
            cg_line(cg, "fr_coro_set_step(%scoro, %d);", private_prefix(cg), resume);
            cg_line(cg, "case %d:;", resume);
            cg_line(cg, "{ int ready = fr_await_fd(%scoro, %sfd, FR_EVENT_READ);", private_prefix(cg), cg->state_prefix);
            cg_line(cg, "  if (!ready) return FR_CORO_WAITING_IO;");
            cg_line(cg, "  if (ready < 0) return FR_CORO_ERROR; }");
            break;
        }
        case STMT_ASSIGN: {
            const struct CgRelease *owner = cg_release_of(cg, s->decl_id);
            if (owner) {
                /* Overwrite releases the previous owner after the new value exists. */
                cg_line(cg, "{");
                cg->indent++;
                cg_indent(cg);
                fprintf(cg->out, "int64_t %snext = ", private_prefix(cg));
                emit_expr(cg, s->as.assign.value);
                fputs(";\n", cg->out);
                cg_line(cg, "if (*%sr%zu != INT64_C(%lld)) %s(*%sr%zu);", private_prefix(cg), owner->id,
                        (long long)owner->failure, owner->release, private_prefix(cg), owner->id);
                cg_line(cg, "*%sr%zu = %snext;", private_prefix(cg), owner->id, private_prefix(cg));
                cg->indent--;
                cg_line(cg, "}");
                break;
            }
            cg_indent(cg);
            emit_binding(cg, s->as.assign.name);
            fputs(" = ", cg->out);
            emit_assignment_rhs(cg, s);
            fputs(";\n", cg->out);
            break;
        }
        case STMT_MATCH: {
            if (!in_coro && emit_return_match_switch(cg, s, proc_var)) break;
            cg_indent(cg);
            fputs("{\n", cg->out);
            cg->indent++;
            cg_indent(cg);
            fprintf(cg->out, "int64_t %smatch = ", private_prefix(cg));
            emit_expr(cg, s->as.match_stmt.scrutinee);
            fputs(";\n", cg->out);
            MatchArm *arm = s->as.match_stmt.arms;
            int first = 1;
            while (arm) {
                /* A wildcard matches everything, so anything after it is
                 * unreachable - and a second wildcard would emit `else else`. */
                if (arm->wildcard && arm->next) {
                    fprintf(stderr, "forge: match arm '_' must be last; "
                                    "arms after it are unreachable\n");
                    exit(1);
                }
                cg_indent(cg);
                if (arm->wildcard) {
                    fputs(first ? "if (1)" : "else", cg->out);
                } else {
                    fprintf(cg->out, "%s (%smatch == %lld)", first ? "if" : "else if", private_prefix(cg),
                            (long long)arm->int_pat);
                }
                fputs(" {\n", cg->out);
                cg->indent++;
                emit_block_stmts(cg, arm->body->first, proc_var, in_coro);
                cg->indent--;
                cg_line(cg, "}");
                first = 0;
                arm = arm->next;
            }
            cg->indent--;
            cg_line(cg, "}");
            break;
        }
        case STMT_BLOCK:
            cg_line(cg, "{");
            cg->indent++;
            emit_block_stmts(cg, s->as.block->first, proc_var, in_coro);
            cg->indent--;
            cg_line(cg, "}");
            break;
        }
        s = s->next;
    }
    cg_leave(cg);
}

static void emit_consts(Program *prog, FILE *out) {
    for (size_t i = 0; i < prog->const_count; i++) {
        ConstDecl *c = &prog->consts[i];
        ExprKind k = c->value ? c->value->kind : EXPR_IDENT;
        switch (k) {
        case EXPR_INT:
            fprintf(out, "static const int64_t forge_const_%.*s = ",
                    (int)c->name.len, c->name.data);
            emit_c_int_literal(out, c->value->as.int_val);
            fputs(";\n", out);
            break;
        case EXPR_FLOAT:
            fprintf(out, "static const double forge_const_%.*s = ", (int)c->name.len, c->name.data);
            emit_c_float_literal(out, c->value->as.float_val);
            fputs(";\n", out);
            break;
        case EXPR_BOOL:
            fprintf(out, "static const int forge_const_%.*s = %d;\n",
                    (int)c->name.len, c->name.data, c->value->as.bool_val ? 1 : 0);
            break;
        case EXPR_STRING:
            fprintf(out, "static const char *forge_const_%.*s = ",
                    (int)c->name.len, c->name.data);
            emit_c_string_literal(out, c->value->as.string_val);
            fputs(";\n", out);
            break;
        default:
            break; /* Nonliteral initializers expand at their checked use sites. */
        }
    }
    if (prog->const_count > 0) fputs("\n", out);
}

static void emit_import_headers(Program *prog, FILE *out) {
    for (size_t i = 0; i < prog->import_count; i++) {
        if (forge_import_is_file_module(prog, prog->imports[i])) continue;
        const char *hdr = forge_std_header(prog->imports[i]);
        if (hdr) fprintf(out, "#include \"%s\"\n", hdr);
        else fprintf(out, "#include \"%.*s.h\"\n", (int)prog->imports[i].len, prog->imports[i].data);
    }
}

static void emit_parameters(FILE *out, Param *p) {
    fputc('(', out);
    bool first = true;
    while (p) {
        if (!first) fputs(", ", out);
        c_type_name(out, p->type);
        fprintf(out, " %.*s", (int)p->name.len, p->name.data);
        first = false;
        p = p->next;
    }
    fputs(")", out);
}

static void emit_fn_signature(FILE *out, ForgeStr name, FnDecl *fn) {
    c_type_name(out, fn->ret_type);
    fputc(' ', out);
    fwrite(name.data, 1, name.len, out);
    emit_parameters(out, fn->params);
}

static void emit_module_signature(Codegen *cg, ForgeStr module, FnDecl *fn) {
    c_type_name(cg->out, fn->ret_type);
    fputc(' ', cg->out);
    emit_module_symbol(cg, module, fn->name);
    emit_parameters(cg->out, fn->params);
}

static void emit_extern_signatures(Program *prog, FILE *out) {
    for (size_t i = 0; i < prog->fn_count; ++i) {
        FnDecl *fn = &prog->functions[i];
        if (!fn->is_extern) continue;
        fputs("extern ", out);
        emit_fn_signature(out, fn->name, fn);
        fputs(";\n", out);
    }
}

static void emit_structs(Program *prog, FILE *out, const bool *included) {
    for (size_t i = 0; i < prog->struct_count; i++) {
        if (included && !included[i]) continue;
        StructDecl *sd = &prog->structs[i];
        fprintf(out, "typedef struct {\n");
        for (Field *f = sd->fields; f; f = f->next) {
            fputs("    ", out);
            c_type_name(out, f->type);
            fprintf(out, " %.*s;\n", (int)f->name.len, f->name.data);
        }
        fprintf(out, "} %.*s;\n\n", (int)sd->name.len, sd->name.data);
    }
}

static void mark_public_record(Program *p, ForgeLocalIndex *index, ForgeType type, bool **included) {
    if (type.kind != TY_STRUCT) return;
    size_t pos = forge_local_find(index, p->structs, p->struct_count, sizeof(StructDecl), type.struct_name);
    if (pos == SIZE_MAX) return;
    if (!*included) *included = forge_calloc_array(p->struct_count, sizeof(**included));
    (*included)[pos] = true;
}

static void emit_public_records(Program *p, FILE *out) {
    ForgeLocalIndex index = {.count = p->struct_count};
    bool *included = NULL;
    for (size_t i = 0; i < p->library.fn_count; ++i) {
        FnDecl *fn = &p->library.functions[i];
        mark_public_record(p, &index, fn->ret_type, &included);
        for (Param *param = fn->params; param; param = param->next)
            mark_public_record(p, &index, param->type, &included);
    }
    if (included) {
        /* By-value field layouts precede their enclosing struct in generated C. */
        for (size_t i = p->struct_count; i-- > 0;)
            if (included[i])
                for (Field *f = p->structs[i].fields; f; f = f->next)
                    mark_public_record(p, &index, f->type, &included);
        emit_structs(p, out, included);
    }
    free(included);
    forge_local_free(&index);
}

static void emit_enums(Program *prog, FILE *out) {
    for (size_t i = 0; i < prog->enum_count; i++) {
        EnumDecl *ed = &prog->enums[i];
        fprintf(out, "typedef enum {\n");
        for (EnumVariant *v = ed->variants; v; v = v->next) {
            fprintf(out, "    %.*s_%.*s = ",
                    (int)ed->name.len, ed->name.data,
                    (int)v->name.len, v->name.data);
            emit_c_int_literal(out, v->value);
            fputs(",\n", out);
        }
        fprintf(out, "} %.*s;\n\n", (int)ed->name.len, ed->name.data);
    }
}

static bool has_owned_records(Program *prog) {
    for (size_t i = 0; i < prog->struct_count; ++i)
        if (prog->structs[i].owned_value) return true;
    return false;
}

static void emit_record_moves(Codegen *cg) {
    for (size_t i = 0; i < cg->prog->struct_count; ++i) {
        StructDecl *sd = &cg->prog->structs[i];
        if (!sd->owned_value) continue;
        const char *p = private_prefix(cg);
        int n = (int)sd->name.len;
        const char *name = sd->name.data;
        fprintf(cg->out, "typedef %.*s %srecord_%.*s;\n", n, name, p, n, name);
        fprintf(cg->out, "static inline %srecord_%.*s %smove_record_%.*s(%srecord_%.*s *source) {\n",
                p, n, name, p, n, name, p, n, name);
        fprintf(cg->out, "    %srecord_%.*s value = *source;\n    *source = (%srecord_%.*s){0};\n",
                p, n, name, p, n, name);
        fputs("    return value;\n}\n\n", cg->out);
    }
}

/* Select from the actual C type, including declarations supplied by binary
 * library headers. _Generic's controlling expression is not evaluated. */
static void emit_print_auto_macro(FILE *out) {
    fputs("static inline void __forge_print_float(double value) { printf(\"%.17g\", value); }\n"
          "#define FORGE_PRINT_AUTO(x) _Generic((x), \\\n"
          "    char*: fr_print_str, const char*: fr_print_str, \\\n"
          "    float: __forge_print_float, double: __forge_print_float, \\\n"
          "    default: fr_print_int)(x)\n", out);
}

static NativeDecl *find_native(Program *prog, ForgeStr name) {
    for (size_t i = 0; i < prog->native_count; i++) {
        if (forge_str_eq(prog->natives[i].name, name)) return &prog->natives[i];
    }
    return NULL;
}

/* Dispatch from actual C operand types: imported calls and identifiers need
 * not have resolved AST types here. _Generic does not evaluate its controlling
 * expressions; each operand is evaluated once, as a function argument. */
static void emit_arithmetic_helpers(FILE *out) {
    fputs("static inline int64_t __forge_i64_bits(uint64_t bits) {\n"
          "    int64_t value; memcpy(&value, &bits, sizeof(value)); return value;\n"
          "}\n"
          "static inline int64_t __forge_add_i64(int64_t a, int64_t b) { return __forge_i64_bits((uint64_t)a + (uint64_t)b); }\n"
          "static inline int64_t __forge_sub_i64(int64_t a, int64_t b) { return __forge_i64_bits((uint64_t)a - (uint64_t)b); }\n"
          "static inline int64_t __forge_mul_i64(int64_t a, int64_t b) { return __forge_i64_bits((uint64_t)a * (uint64_t)b); }\n"
          "static inline void __forge_check_div_i64(int64_t a, int64_t b) {\n"
          "    if (b == 0 || (a == INT64_MIN && b == -1)) { fputs(\"Forge integer division\\n\", stderr); exit(EXIT_FAILURE); }\n"
          "}\n"
          "static inline int64_t __forge_div_i64(int64_t a, int64_t b) { __forge_check_div_i64(a, b); return a / b; }\n"
          "static inline int64_t __forge_mod_i64(int64_t a, int64_t b) { __forge_check_div_i64(a, b); return a % b; }\n"
          "static inline int64_t __forge_mersenne_modmul_i64(int64_t value, int64_t multiplier, int64_t modulus, unsigned shift) {\n"
          "    if (value >= 0 && value < modulus && multiplier > 0 && multiplier < modulus &&\n"
          "        (uint64_t)(modulus - 1) <= (uint64_t)INT64_MAX / (uint64_t)multiplier) {\n"
          "        uint64_t product = (uint64_t)value * (uint64_t)multiplier;\n"
          "        uint64_t folded = (product >> shift) + (product & (uint64_t)modulus);\n"
          "        if (folded >= (uint64_t)modulus) folded -= (uint64_t)modulus;\n"
          "        return (int64_t)folded;\n"
          "    }\n"
          "    return __forge_mod_i64(__forge_mul_i64(value, multiplier), modulus);\n"
          "}\n\n", out);
    fputs("static inline int64_t __forge_mersenne_modmuladd_i64(int64_t value, int64_t multiplier, int64_t addend, int64_t modulus, unsigned shift) {\n"
          "    if (value >= 0 && value < modulus && multiplier > 0 && multiplier < modulus &&\n"
          "        addend > 0 && addend < modulus &&\n"
          "        (uint64_t)(modulus - 1) <= (uint64_t)INT64_MAX / (uint64_t)multiplier) {\n"
          "        uint64_t product = (uint64_t)value * (uint64_t)multiplier;\n"
          "        if (product <= (uint64_t)INT64_MAX - (uint64_t)addend) {\n"
          "            uint64_t folded = (product >> shift) + (product & (uint64_t)modulus);\n"
          "            if (folded >= (uint64_t)modulus) folded -= (uint64_t)modulus;\n"
          "            folded += (uint64_t)addend;\n"
          "            if (folded >= (uint64_t)modulus) folded -= (uint64_t)modulus;\n"
          "            return (int64_t)folded;\n"
          "        }\n"
          "    }\n"
          "    return __forge_mod_i64(__forge_add_i64(__forge_mul_i64(value, multiplier), addend), modulus);\n"
          "}\n\n", out);
    fputs("typedef struct { int64_t divisor; uint64_t reciprocal; } __forge_mod_descriptor;\n"
          "static inline __forge_mod_descriptor __forge_mod_prepare(int64_t divisor) {\n"
          "    __forge_mod_descriptor result = {divisor, 0};\n"
          "#if defined(__SIZEOF_INT128__) && !defined(__aarch64__) && !defined(_M_ARM64)\n"
          "    if (divisor > 1) result.reciprocal = UINT64_MAX / (uint64_t)divisor + UINT64_C(1);\n"
          "#endif\n"
          "    return result;\n"
          "}\n"
          "static inline int64_t __forge_mod_invariant(int64_t value, __forge_mod_descriptor descriptor) {\n"
          "#if defined(__SIZEOF_INT128__) && !defined(__aarch64__) && !defined(_M_ARM64)\n"
          "    if (value >= 0 && descriptor.divisor > 1) {\n"
          "        uint64_t n = (uint64_t)value, d = (uint64_t)descriptor.divisor;\n"
          "        uint64_t q = (uint64_t)(((unsigned __int128)n * descriptor.reciprocal) >> 64);\n"
          "        /* ceil(2^64/d) gives the exact quotient or one larger.\n"
          "         * q*d <= n+d <= 2^64-2, so the product cannot wrap. */\n"
          "        uint64_t product = q * d;\n"
          "        if (product > n) product -= d;\n"
          "        return (int64_t)(n - product);\n"
          "    }\n"
          "#endif\n"
          "    return __forge_mod_i64(value, descriptor.divisor);\n"
          "}\n\n", out);
    const char *names[] = { "ADD", "SUB", "MUL", "DIV" };
    const char *lower[] = { "add", "sub", "mul", "div" };
    const char *ops[] = { "+", "-", "*", "/" };
    for (size_t i = 0; i < 4; i++) {
        fprintf(out, "static inline double __forge_%s_f64(double a, double b) { return a %s b; }\n", lower[i], ops[i]);
        fprintf(out, "#define FORGE_%s(a, b) _Generic((a), float: __forge_%s_f64, double: __forge_%s_f64, default: _Generic((b), float: __forge_%s_f64, double: __forge_%s_f64, default: __forge_%s_i64))((a), (b))\n", names[i], lower[i], lower[i], lower[i], lower[i], lower[i]);
    }
    /* An external header can reveal a float return type that the semantic
     * checker could not resolve. Preserve C's rejection of float remainder. */
    fputs("#define FORGE_MOD(a, b) ({ _Static_assert(_Generic((a), float: 0, double: 0, default: _Generic((b), float: 0, double: 0, default: 1)), \"Forge remainder requires integer operands\"); __forge_mod_i64((a), (b)); })\n\n", out);
}

static bool cg_mersenne_modmul(Codegen *cg, Expr *e, Expr **value,
                               int64_t *multiplier, int64_t *modulus,
                               int64_t *addend, unsigned *shift) {
    if (!e || e->kind != EXPR_BINARY || e->as.binary.op != BIN_MOD) return false;
    Expr *product = e->as.binary.left;
    Expr *mod = e->as.binary.right;
    Expr *increment = NULL;
    if (!product || !mod || mod->kind != EXPR_INT || mod->as.int_val <= 1) return false;
    if (product->kind == EXPR_BINARY && product->as.binary.op == BIN_ADD) {
        Expr *left = product->as.binary.left;
        Expr *right = product->as.binary.right;
        if (left && left->kind == EXPR_BINARY && left->as.binary.op == BIN_MUL &&
            right && right->kind == EXPR_INT) {
            product = left;
            increment = right;
        } else if (right && right->kind == EXPR_BINARY && right->as.binary.op == BIN_MUL &&
                   left && left->kind == EXPR_INT) {
            product = right;
            increment = left;
        } else {
            return false;
        }
    }
    if (product->kind != EXPR_BINARY || product->as.binary.op != BIN_MUL) return false;
    Expr *var = product->as.binary.left;
    Expr *factor = product->as.binary.right;
    if (var->kind == EXPR_INT) { Expr *swap = var; var = factor; factor = swap; }
    if (var->kind != EXPR_IDENT || !cg_is_local(cg, var->as.ident) ||
        checked_kind(cg, var) != TY_INT ||
        factor->kind != EXPR_INT || factor->as.int_val <= 0) return false;

    uint64_t m = (uint64_t)mod->as.int_val;
    uint64_t power = m + UINT64_C(1);
    if ((m & power) != 0 || (power & (power - 1)) != 0) return false;
    unsigned k = 0;
    while ((power >> k) > 1) k++;
    if (k < 2 || k > 63 || (uint64_t)factor->as.int_val >= m) return false;
    int64_t constant_addend = increment ? increment->as.int_val : 0;
    if (constant_addend < 0 || (increment && (uint64_t)constant_addend >= m)) return false;

    *value = var;
    *multiplier = factor->as.int_val;
    *modulus = mod->as.int_val;
    *addend = constant_addend;
    *shift = k;
    return true;
}

static void emit_private_source(Codegen *cg, const char *source) {
    const char *marker;
    while ((marker = strstr(source, "__forge_")) != NULL) {
        fwrite(source, 1, (size_t)(marker - source), cg->out);
        fputs(private_prefix(cg), cg->out);
        source = marker + strlen("__forge_");
    }
    fputs(source, cg->out);
}

static void emit_text_read_helpers(Codegen *cg) {
    bool strings = forge_std_lookup_c_name(&cg->std, forge_str("str_len")) != NULL;
    if (strings) {
        emit_private_source(cg,
            "#if defined(FORGE_STRING_NO_INLINE) || defined(fr_str_len)\n"
            "#define __forge_text_len(s) fr_str_len((s))\n"
            "#else\n"
            "static inline int64_t __forge_text_len(const char *s) {\n"
            "    return s ? (int64_t)strlen(s) : 0;\n"
            "}\n#endif\n");
    }
    if (strings || cg->prog->needs_string_index) {
        emit_private_source(cg,
            "#if defined(FORGE_STRING_NO_INLINE) || defined(fr_str_char_at)\n"
            "#define __forge_text_byte(s,i) fr_str_char_at((s),(i))\n"
            "#else\n"
            "static inline int64_t __forge_text_byte(const char *s, int64_t i) {\n"
            "    if (!s || i < 0) return -1;\n"
            "#if defined(__GNUC__) || defined(__clang__)\n"
            "    if (__builtin_constant_p(i) && i <= 7) {\n"
            "        for (int64_t j = 0; j <= i; ++j) if (s[j] == 0) return -1;\n"
            "        return (unsigned char)s[i];\n"
            "    }\n#endif\n"
            "    return (uint64_t)i < strlen(s) ? (unsigned char)s[i] : -1;\n"
            "}\n#endif\n");
    }
}

static void emit_index_helpers(Codegen *cg) {
    if (cg->prog->needs_string_index || cg->prog->needs_opaque_index)
        fputs("#include \"forge/string.h\"\n", cg->out);
    if (cg->prog->needs_opaque_index)
        emit_private_source(cg,
            "static inline int64_t __forge_index_words(const void *p, int64_t i) {\n"
            "    return ((const int64_t *)p)[i];\n"
            "}\n"
            "#define __forge_index_opaque(p,i) _Generic((p), "
            "char *: fr_str_char_at, const char *: fr_str_char_at, default: __forge_index_words)"
            "((const void *)(uintptr_t)(p), (i))\n");
}

static void emit_capture_helper(Codegen *cg) {
    const char *source = "#include <stddef.h>\n"
          "typedef struct {\n"
          "    const char *text;\n"
          "    size_t field, length;\n"
          "} __forge_capture;\n"
          "typedef struct __forge_capture_field {\n"
          "    size_t offset; const struct __forge_capture_field *children; size_t count;\n"
          "} __forge_capture_field;\n"
          "static void __forge_collect_strings(const char *frame, size_t base, const __forge_capture_field *fields,\n"
          "                                    size_t count, __forge_capture *captures, size_t *used) {\n"
          "    for (size_t i = 0; i < count; ++i) {\n"
          "        size_t offset = base + fields[i].offset;\n"
          "        if (fields[i].children) __forge_collect_strings(frame, offset, fields[i].children, fields[i].count, captures, used);\n"
          "        else captures[(*used)++] = (__forge_capture){*(const char *const *)(frame + offset), offset, 0};\n"
          "    }\n"
          "}\n"
          "static int __forge_capture_cmp(const void *a, const void *b) {\n"
          "    uintptr_t x = (uintptr_t)((const __forge_capture *)a)->text;\n"
          "    uintptr_t y = (uintptr_t)((const __forge_capture *)b)->text;\n"
          "    return (x > y) - (x < y);\n"
          "}\n"
          "static inline void *__forge_capture_strings(void *frame, size_t *bytes,\n"
          "                                           const __forge_capture_field *fields, size_t roots, size_t count) {\n"
          "    __forge_capture local[8], *captures = local;\n"
          "    if (count > sizeof(local) / sizeof(local[0])) {\n"
          "        if (count > SIZE_MAX / sizeof(*captures)) abort();\n"
          "        captures = malloc(count * sizeof(*captures));\n"
          "        if (!captures) abort();\n"
          "    }\n"
          "    size_t used = 0;\n"
          "    __forge_collect_strings(frame, 0, fields, roots, captures, &used);\n"
          "    if (count > 1) qsort(captures, count, sizeof(*captures), __forge_capture_cmp);\n"
          "    size_t total = *bytes;\n"
          "    for (size_t i = 0; i < count; i++) {\n"
          "        if (!captures[i].text || (i && captures[i].text == captures[i-1].text)) continue;\n"
          "        size_t length = strlen(captures[i].text) + 1;\n"
          "        if (length > SIZE_MAX - total) abort();\n"
          "        total += length;\n"
          "        captures[i].length = length;\n"
          "    }\n"
          "    if (total > *bytes) {\n"
          "        frame = realloc(frame, total);\n"
          "        if (!frame) abort();\n"
          "        char *next = (char *)frame + *bytes;\n"
          "        const char *copy = NULL;\n"
          "        for (size_t i = 0; i < count; i++) {\n"
          "            if (!captures[i].text) continue;\n"
          "            if (captures[i].length) {\n"
          "                copy = memcpy(next, captures[i].text, captures[i].length);\n"
          "                next += captures[i].length;\n"
          "            }\n"
          "            *(const char **)((char *)frame + captures[i].field) = copy;\n"
          "        }\n"
          "        *bytes = total;\n"
          "    }\n"
          "    if (captures != local) free(captures);\n"
          "    return frame;\n"
          "}\n";
    emit_private_source(cg, source);
}

static void emit_ownership_helpers(Codegen *cg) {
    if (cg->prog->process_count)
        emit_private_source(cg, "static inline const char *__forge_message_text(const fr_msg_t *msg) {\n"
          "    size_t n = msg->payload_size;\n"
          "    const char *payload = msg->payload;\n"
          "    return payload && n && n <= PTRDIFF_MAX && memchr(payload, 0, n) == payload + n - 1 ? payload : NULL;\n"
          "}\n"
          "static inline int __forge_receive_string(fr_coro_t *coro, fr_msg_t *msg) {\n"
          "    size_t n = msg->payload_size;\n"
          "    const char *payload = __forge_message_text(msg);\n"
          "    if (!payload) {\n"
          "        fr_msg_free_payload(msg);\n"
          "        fputs(\"forge: recv_string expected a string message\\n\", stderr);\n"
          "        return 0;\n"
          "    }\n"
          "    char *copy = fr_arena_alloc(fr_coro_get_arena(coro), n, 1);\n"
          "    if (copy) memcpy(copy, payload, n);\n"
          "    fr_msg_free_payload(msg);\n"
          "    if (!copy) { fputs(\"forge: recv_string out of memory\\n\", stderr); return 0; }\n"
          "    msg->payload = copy;\n"
          "    return 1;\n"
          "}\n\n");
    emit_private_source(cg, "static inline int64_t __forge_move_handle(int64_t *source, int64_t empty) {\n"
          "    int64_t value = *source;\n"
          "    *source = empty;\n"
          "    return value;\n"
          "}\n\n");
    emit_private_source(cg, "static inline const char *__forge_move_string(const char **source) {\n"
          "    const char *value = *source;\n"
          "    *source = NULL;\n"
          "    return value;\n"
          "}\n\n"
          "static inline void __forge_send_owned_string(int64_t dst, int tag, const char **source) {\n"
          "    char *payload = fr_own_clone(*source);\n"
          "    if (*source && !payload) { fputs(\"forge: owned message allocation failed\\n\", stderr); abort(); }\n"
          "    *source = NULL;\n"
          "    fr_send_handle(dst, tag, 0, payload, payload ? strlen(payload) + 1 : 0);\n"
          "}\n\n");
}

static void emit_receive_handler(Codegen *cg, ProcessDecl *proc) {
    const char *prefix = private_prefix(cg);
    Param *param = &proc->receive_param;
    char handle[sizeof(cg->private_prefix) + 8];
    snprintf(handle, sizeof(handle), "%sproc", prefix);
    fputs("#ifndef FR_HAS_MESSAGE_HANDLERS\n"
          "#error \"on receive requires a Forge runtime with message handler support\"\n"
          "#endif\n", cg->out);
    fprintf(cg->out, "static void %shandler%zu(fr_process_t *%s, const fr_msg_t *%smsg) {\n",
            prefix, cg->process_index, handle, prefix);
    cg_begin_function(cg);
    cg_push_params(cg, param);
    cg->indent = 1;
    if (param->type.kind == TY_STRING) {
        cg_line(cg, "const char *%.*s = %smessage_text(%smsg);", (int)param->name.len, param->name.data, prefix, prefix);
        cg_line(cg, "if (!%.*s) { fputs(\"forge: handler expected a string message\\n\", stderr); return; }",
                (int)param->name.len, param->name.data);
    } else {
        cg_indent(cg);
        c_type_name(cg->out, param->type);
        fprintf(cg->out, " %.*s = %smsg->value%s;\n", (int)param->name.len, param->name.data, prefix,
                param->type.kind == TY_BOOL ? " != 0" : "");
    }
    emit_block_stmts(cg, proc->on_receive->first, handle, false);
    cg->indent = 0;
    fputs("}\n\n", cg->out);
}

static void emit_library_guard(FILE *out, ForgeStr lib) {
    /* Preserve the existing guard for lowercase library names. */
    for (size_t i = 0; i < lib.len; ++i) {
        if (lib.data[i] >= 'A' && lib.data[i] <= 'Z') {
            fputs("FRLIBX_", out);
            fwrite(lib.data, 1, lib.len, out);
            fputs("_H", out);
            return;
        }
    }
    fputs("FRLIB_", out);
    for (size_t i = 0; i < lib.len; ++i) {
        char c = lib.data[i];
        fputc(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c, out);
    }
    fputs("_H", out);
}

static void emit_library_declarations(FILE *out, LibraryDecl *lib) {
    for (size_t i = 0; i < lib->fn_count; ++i) {
        FnDecl *fn = &lib->functions[i];
        c_type_name(out, fn->ret_type);
        fputc(' ', out);
        emit_library_symbol(out, lib->name, fn->name);
        emit_parameters(out, fn->params);
        fputs(";\n", out);
    }
}

void codegen_emit_library(Program *prog, FILE *out_c, FILE *out_h, const char *runtime_include) {
    if (!prog->library.present) {
        fprintf(stderr, "forge: no library block found\n");
        exit(1);
    }
    LibraryDecl *lib = &prog->library;
    if (!out_h && !out_c) {
        fprintf(stderr, "forge: library mode requires header or C output\n");
        exit(1);
    }

    if (out_h) {
        fputs("#ifndef ", out_h);
        emit_library_guard(out_h, lib->name);
        fputs("\n#define ", out_h);
        emit_library_guard(out_h, lib->name);
        fputs("\n\n", out_h);
        fprintf(out_h, "#include <stdint.h>\n\n");
        if (has_owned_records(prog)) emit_public_records(prog, out_h);
        emit_library_declarations(out_h, lib);
        fprintf(out_h, "\n#endif\n");
    }

    if (!out_c) return;

    fprintf(out_c, "// Generated by Forge compiler (library mode)\n");
    fprintf(out_c, "#include \"%s\"\n", runtime_include);
    fputs("#include \"forge/io.h\"\n#include <stdint.h>\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n", out_c);
    fputs("#include \"forge/ownership.h\"\n", out_c);
    Codegen cg = { .out = out_c, .prog = prog };
    forge_std_lookup_init(&cg.std, lib->imports, lib->import_count);
    emit_index_helpers(&cg);
    emit_ownership_helpers(&cg);
    emit_arithmetic_helpers(out_c);
    for (size_t i = 0; i < lib->import_count; i++) {
        const char *hdr = forge_std_header(lib->imports[i]);
        if (hdr) fprintf(out_c, "#include \"%s\"\n", hdr);
        else fprintf(out_c, "#include \"%.*s.h\"\n", (int)lib->imports[i].len, lib->imports[i].data);
    }
    emit_text_read_helpers(&cg);
    emit_print_auto_macro(out_c);
    fputs("\n", out_c);
    if (has_owned_records(prog)) {
        emit_structs(prog, out_c, NULL);
        emit_record_moves(&cg);
        emit_extern_signatures(prog, out_c);
    }

    cg_build_symbols(&cg);
    emit_library_declarations(out_c, lib);
    for (size_t i = 0; i < lib->fn_count; i++) {
        FnDecl *fn = &lib->functions[i];
        char sym[128];
        forge_lib_mangle(sym, sizeof(sym), lib->name, fn->name);
        emit_fn_signature(out_c, forge_str(sym), fn);
        fputs(" {\n", out_c);
        cg.indent = 1;
        cg_begin_function(&cg);
        cg.prove_loop_increments = true;
        cg_push_params(&cg, fn->params);
        emit_bounded_mod_pow(&cg, fn);
        emit_invariant_mod_descriptors(&cg, fn);
        emit_periodic_view_sum(&cg, fn);
        emit_block_stmts(&cg, fn->body.first, NULL, false);
        cg.indent = 0;
        fputs("}\n\n", out_c);
    }
    free(cg.locals); free(cg.releases);
    cg_free_symbols(&cg);
}

void codegen_emit(Program *prog, FILE *out, const char *runtime_include) {
    Codegen cg = { .out = out, .prog = prog };
    forge_std_lookup_init(&cg.std, prog->imports, prog->import_count);
    cg_build_symbols(&cg);

    fputs("// Generated by Forge compiler (native backend)\n", out);
    fprintf(out, "#include \"%s\"\n", runtime_include);
    fputs("#include \"forge/io.h\"\n#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n", out);
    fputs("#include \"forge/os.h\"\n", out);
    fputs("#include \"forge/ownership.h\"\n", out);
    emit_index_helpers(&cg);
    emit_ownership_helpers(&cg);
    emit_arithmetic_helpers(out);
    fputs("#include \"forge/event.h\"\n", out);
    emit_import_headers(prog, out);
    emit_text_read_helpers(&cg);
    emit_print_auto_macro(out);
    fputs("\n", out);

    emit_consts(prog, out);

    emit_structs(prog, out, NULL);
    emit_record_moves(&cg);
    emit_enums(prog, out);

    emit_extern_signatures(prog, out);
    fputs("\n", out);

    for (size_t i = 0; i < prog->fn_count; i++) {
        FnDecl *fn = &prog->functions[i];
        if (fn->is_extern) continue;
        fputs("static ", out);
        emit_fn_signature(out, fn->name, fn);
        fputs(";\n", out);
    }
    fputs("\n", out);

    for (size_t i = 0; i < prog->module_count; i++) {
        FileModule *mod = &prog->modules[i];
        for (size_t j = 0; j < mod->fn_count; j++) {
            fputs("static ", out);
            emit_module_signature(&cg, mod->name, &mod->functions[j]);
            fputs(";\n", out);
        }
    }
    fputs("\n", out);

    for (size_t i = 0; i < prog->process_count; i++)
        fprintf(out, "static fr_process_t *%sp%zu;\n", private_prefix(&cg), i);
    for (size_t i = 0; i < prog->process_count; i++) {
        ProcessDecl *proc = &prog->processes[i];
        cg.process_index = i;
        for (size_t j = 0; j < proc->coro_count; j++) {
            coro_spawn_signature(&cg, &proc->coros[j]);
            fputs(";\n", out);
        }
        for (size_t j = 0; j < proc->coro_count; j++) {
            emit_coro_fn(&cg, &proc->coros[j], (proc->receive_free_groups & forge_coro_group_bit(j)) != 0);
        }
        if (proc->has_receive) emit_receive_handler(&cg, proc);
    }

    for (size_t i = 0; i < prog->fn_count; i++) {
        FnDecl *fn = &prog->functions[i];
        if (fn->is_extern) continue;
        fputs("static ", out);
        emit_fn_signature(out, fn->name, fn);
        fputs(" {\n", out);
        cg.indent = 1;
        cg_begin_function(&cg);
        cg.current_module = forge_str("");
        cg.prove_loop_increments = true;
        cg_push_params(&cg, fn->params);
        emit_bounded_mod_pow(&cg, fn);
        emit_invariant_mod_descriptors(&cg, fn);
        emit_periodic_view_sum(&cg, fn);
        emit_block_stmts(&cg, fn->body.first, NULL, false);
        cg.indent = 0;
        fputs("}\n\n", out);
    }

    for (size_t i = 0; i < prog->module_count; i++) {
        FileModule *mod = &prog->modules[i];
        for (size_t j = 0; j < mod->fn_count; j++) {
            FnDecl *fn = &mod->functions[j];
            fputs("static ", out);
            emit_module_signature(&cg, mod->name, fn);
            fputs(" {\n", out);
            cg.indent = 1;
            cg_begin_function(&cg);
            cg.current_module = mod->name;
            cg.prove_loop_increments = true;
            cg_push_params(&cg, fn->params);
            emit_bounded_mod_pow(&cg, fn);
            emit_invariant_mod_descriptors(&cg, fn);
            emit_periodic_view_sum(&cg, fn);
            emit_block_stmts(&cg, fn->body.first, NULL, false);
            cg.indent = 0;
            fputs("}\n\n", out);
        }
        cg.current_module = forge_str("");
    }

    for (size_t i = 0; i < prog->process_count; i++) {
        ProcessDecl *pd = &prog->processes[i];
        if (!pd->body.first) continue;
        char proc_arg[sizeof(cg.private_prefix) + 8];
        snprintf(proc_arg, sizeof(proc_arg), "%sproc", private_prefix(&cg));
        fprintf(out, "static void %.*s_init(fr_process_t *%s) {\n", (int)pd->name.len, pd->name.data, proc_arg);
        cg.indent = 1;
        cg_begin_function(&cg);
        cg.process_index = i;
        emit_block_stmts(&cg, pd->body.first, proc_arg, false);
        cg.indent = 0;
        fputs("}\n\n", out);
    }

    ForgeStr entry_name = forge_str("main");
    NativeDecl *native_main = find_native(prog, entry_name);

    if (native_main) {
        fputs("int main(int argc, char **argv) {\n", out);
        cg.indent = 1;
        cg_begin_function(&cg);
        cg.prove_loop_increments = true;
        cg_line(&cg, "fr_os_set_args(argc, argv);");
        emit_block_stmts(&cg, native_main->body.first, NULL, false);
        cg_line(&cg, "return 0;");
        cg.indent = 0;
        fputs("}\n", out);
        free(cg.locals); free(cg.releases);
        cg_free_symbols(&cg);
        return;
    }

    ProcessDecl *entry = find_process(&cg, entry_name);
    if (!entry && prog->process_count > 0) entry = &prog->processes[0];

    if (!entry) {
        fputs("int main(void) { return 0; }\n", out);
        free(cg.locals); free(cg.releases);
        cg_free_symbols(&cg);
        return;
    }

    fputs("int main(int argc, char **argv) {\n", out);
    cg.indent = 1;
    cg_begin_function(&cg);
    cg_line(&cg, "fr_os_set_args(argc, argv);");
    cg_line(&cg, "fr_scheduler_t *sched = fr_scheduler_create(0);");
    cg_line(&cg, "if (!sched) { fprintf(stderr, \"forge: cannot create scheduler\\n\"); return 1; }");

    for (size_t i = 0; i < prog->process_count; i++) {
        ProcessDecl *pd = &prog->processes[i];
        fprintf(out, "    fr_process_t *proc_%.*s = fr_process_create(\"%.*s\");\n",
                (int)pd->name.len, pd->name.data, (int)pd->name.len, pd->name.data);
        cg_line(&cg, "if (!proc_%.*s) { fprintf(stderr, \"forge: cannot create process\\n\"); fr_scheduler_destroy(sched); return 1; }",
                (int)pd->name.len, pd->name.data);
        if (pd->has_receive)
            cg_line(&cg, "fr_process_set_message_handler(proc_%.*s, %shandler%zu);",
                    (int)pd->name.len, pd->name.data, private_prefix(&cg), i);
        cg_line(&cg, "fr_scheduler_add_process(sched, proc_%.*s);", (int)pd->name.len, pd->name.data);
        cg_line(&cg, "%sp%zu = proc_%.*s;", private_prefix(&cg), i, (int)pd->name.len, pd->name.data);
    }

    for (size_t i = 0; i < prog->supervisor_count; i++) {
        SupervisorDecl *sup = &prog->supervisors[i];
        const char *pol = "FR_RESTART_PROCESS";
        if (sup->policy == SUP_RESTART_CORO) pol = "FR_RESTART_CORO";
        else if (sup->policy == SUP_RESTART_ALL) pol = "FR_RESTART_ALL";
        fprintf(out, "    fr_process_t *sup_%.*s = fr_supervisor_create(\"%.*s\", %s);\n",
                (int)sup->name.len, sup->name.data, (int)sup->name.len, sup->name.data, pol);
        cg_line(&cg, "if (!sup_%.*s) { fprintf(stderr, \"forge: cannot create supervisor\\n\"); fr_scheduler_destroy(sched); return 1; }",
                (int)sup->name.len, sup->name.data);
        for (size_t j = 0; j < sup->child_count; j++) {
            ProcessDecl *child = find_process(&cg, sup->children[j]);
            if (child) {
                fprintf(out, "    fr_supervisor_add_child(sup_%.*s, proc_%.*s);\n",
                        (int)sup->name.len, sup->name.data,
                        (int)child->name.len, child->name.data);
            }
        }
        cg_line(&cg, "fr_scheduler_add_process(sched, sup_%.*s);", (int)sup->name.len, sup->name.data);
    }

    for (size_t i = 0; i < prog->process_count; i++) {
        ProcessDecl *pd = &prog->processes[i];
        if (pd->body.first) {
            fprintf(out, "    %.*s_init(proc_%.*s);\n",
                    (int)pd->name.len, pd->name.data,
                    (int)pd->name.len, pd->name.data);
        }
    }

    cg_line(&cg, "fr_scheduler_run(sched);");
    cg_line(&cg, "fr_scheduler_destroy(sched);");
    cg_line(&cg, "return 0;");
    cg.indent = 0;
    fputs("}\n", out);
    free(cg.locals); free(cg.releases);
    cg_free_symbols(&cg);
}
