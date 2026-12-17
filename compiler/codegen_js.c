#include "codegen.h"
#include "mod_registry.h"
#include "function_index.h"
#include <inttypes.h>
#include <limits.h>
#include <string.h>

typedef struct {
  FILE *out;
  Program *prog;
  ForgeStr module;
  unsigned indent;
  unsigned match_id;
  uint32_t expansion;
  ForgeTypeKind return_type;
  ForgeFunctionIndex *module_functions;
  ForgeStdLookup std;
} JS;
static void expression(JS *g, Expr *e);
static void statements(JS *g, Stmt *s);
static void pad(JS *g) {
  for (unsigned i = 0; i < g->indent; i++)
    fputs("  ", g->out);
}
static FnDecl *module_fn(JS *g, ForgeStr module, ForgeStr name) {
  Program *p = g->prog;
  for (size_t i = 0; i < p->module_count; i++)
    if (forge_str_eq(p->modules[i].name, module)) {
      FnDecl *function = forge_function_index_get(&g->module_functions[i], name);
      if (function) return function;
    }
  return NULL;
}
static void converted_expression(JS *g, Expr *e, ForgeTypeKind type) {
  if (type == TY_FLOAT)
    fputs("Number(", g->out);
  expression(g, e);
  if (type == TY_FLOAT)
    fputc(')', g->out);
}
static void name(FILE *out, ForgeStr value) {
  fprintf(out, "fr_%.*s", (int)value.len, value.data);
}
static void value_name(JS *g, ForgeStr value, size_t slot) {
  if (!slot) {
    name(g->out, value);
    return;
  }
  static const char prefix[] = "__v";
  char spelling[sizeof(prefix) - 1 + sizeof(slot) * CHAR_BIT];
  char *end = spelling + sizeof(spelling);
  char *start = end;
  do {
    *--start = (char)('0' + slot % 10);
    slot /= 10;
  } while (slot);
  start -= sizeof(prefix) - 1;
  memcpy(start, prefix, sizeof(prefix) - 1);
  fwrite(start, 1, (size_t)(end - start), g->out);
}
static void quote(FILE *out, ForgeStr value) {
  static const char hex[] = "0123456789abcdef";
  char buffer[256];
  size_t used = 0;
  buffer[used++] = '"';
  for (size_t i = 0; i < value.len; i++) {
    if (sizeof(buffer) - used < 7) {
      fwrite(buffer, 1, used, out);
      used = 0;
    }
    unsigned char c = (unsigned char)value.data[i];
    if (c == '"' || c == '\\') {
      buffer[used++] = '\\';
      buffer[used++] = (char)c;
    } else if (c == 0xe2 && value.len - i >= 3 &&
               (unsigned char)value.data[i + 1] == 0x80 &&
               ((unsigned char)value.data[i + 2] == 0xa8 || (unsigned char)value.data[i + 2] == 0xa9)) {
      memcpy(buffer + used, (unsigned char)value.data[i + 2] == 0xa8 ? "\\u2028" : "\\u2029", 6);
      used += 6;
      i += 2;
    } else if (c < 32) {
      memcpy(buffer + used, "\\u00", 4);
      used += 4;
      buffer[used++] = hex[c >> 4];
      buffer[used++] = hex[c & 15];
    } else {
      buffer[used++] = (char)c;
    }
  }
  buffer[used++] = '"';
  fwrite(buffer, 1, used, out);
}
static void arguments(JS *g, Expr **args, size_t count) {
  fputc('(', g->out);
  for (size_t i = 0; i < count; i++) {
    if (i)
      fputc(',', g->out);
    expression(g, args[i]);
  }
  fputc(')', g->out);
}
static int supported_standard(const char *name_) {
  static const char *supported[] = {"fr_str_len",
                                    "fr_str_concat",
                                    "fr_str_eq",
                                    "fr_str_sub",
                                    "fr_str_contains",
                                    "fr_str_trim",
                                    "fr_str_char_at",
                                    "fr_str_append",
                                    "fr_str_append_str",
                                    "fr_str_from_int",
                                    "fr_str_arena_reset",
                                    "fr_str_view",
                                    "fr_str_view_len",
                                    "fr_str_view_at",
                                    "fr_str_view_sub",
                                    "fr_str_view_matches",
                                    "fr_str_view_append_byte",
                                    "fr_str_builder",
                                    "fr_str_builder_with_capacity",
                                    "fr_str_builder_append",
                                    "fr_str_builder_append_view",
                                    "fr_str_builder_char",
                                    "fr_str_builder_finish",
                                    "fr_str_builder_finish_take",
                                    "fr_os_command",
                                    "fr_os_command_free",

                                    "fr_abs_i",
                                    "fr_abs_f",
                                    "fr_min_i",
                                    "fr_max_i",
                                    "fr_clamp_i",
                                    "fr_pow_i",
                                    "fr_time_now_ms",
                                    "fr_json_get_string",
                                    "fr_json_get_int",
                                    "fr_json_stringify_str",
                                    "fr_json_stringify_int",
                                    NULL};
  for (size_t i = 0; supported[i]; i++)
    if (!strcmp(supported[i], name_))
      return 1;
  return 0;
}
static void expression(JS *g, Expr *e) {
  if (!e) {
    fputs("undefined", g->out);
    return;
  }
  switch (e->kind) {
  case EXPR_INT:
    fprintf(g->out, "(%" PRId64 "n)", e->as.int_val);
    break;
  case EXPR_FLOAT:
    fprintf(g->out, "(%.17g)", e->as.float_val);
    break;
  case EXPR_BOOL:
    fputs(e->as.bool_val ? "true" : "false", g->out);
    break;
  case EXPR_STRING:
    quote(g->out, e->as.string_val);
    break;
  case EXPR_IDENT: {
    ExprFacts facts = expr_facts(g->prog, g->expansion, e);
    if (facts.expansion_id) {
      Expr *value = g->prog->consts[facts.decl_id - 1].value;
      if (value->kind <= EXPR_STRING) name(g->out, e->as.ident);
      else {
        uint32_t parent = g->expansion;
        g->expansion = facts.expansion_id;
        expression(g, value);
        g->expansion = parent;
      }
      break;
    }
    size_t slot = facts.decl_id;
    if (!slot && g->module.len &&
        module_fn(g, g->module, e->as.ident))
      forge_emit_module_symbol(g->out, g->module, e->as.ident);
    else
      value_name(g, e->as.ident, slot);
    break;
  }
  case EXPR_BINARY: {
    BinOp op = e->as.binary.op;
    if (op == BIN_AND || op == BIN_OR) {
      fputs("(Boolean(", g->out);
      expression(g, e->as.binary.left);
      fputs(op == BIN_AND ? ") && Boolean(" : ") || Boolean(", g->out);
      expression(g, e->as.binary.right);
      fputs("))", g->out);
    } else {
      static const char *ops[] = {"add", "sub", "mul", "div", "mod", "eq",
                                  "ne",  "lt",  "le",  "gt",  "ge"};
      fprintf(g->out, "__forge.%s(", ops[op]);
      expression(g, e->as.binary.left);
      fputc(',', g->out);
      expression(g, e->as.binary.right);
      fputc(')', g->out);
    }
    break;
  }
  case EXPR_CALL: {
    ForgeStr fn = e->as.call.name;
    const char *standard = e->as.call.implicit_io_target;
    if (!standard) standard = forge_std_lookup_c_name(&g->std, fn);
    if (forge_str_eq(fn, forge_str("int"))) fputs("BigInt", g->out);
    else if (forge_str_eq(fn, forge_str("bool"))) fputs("Boolean", g->out);
    else if (expr_is_builtin_println(e))
      fputs("__forge.println", g->out);
    else if (standard) {
      if (!supported_standard(standard)) {
        fprintf(
            stderr,
            "forge: JavaScript backend does not support native function '%s'\n",
            standard);
        exit(1);
      }
      fprintf(g->out, "__forge.%s", standard);
    } else if (g->module.len && module_fn(g, g->module, fn))
      forge_emit_module_symbol(g->out, g->module, fn);
    else
      name(g->out, fn);
    arguments(g, e->as.call.args, e->as.call.arg_count);
    break;
  }
  case EXPR_QUAL_CALL:
    if (!module_fn(g, e->as.qual_call.module, e->as.qual_call.name)) {
      fprintf(stderr, "forge: JavaScript backend requires a source module for "
                      "qualified calls\n");
      exit(1);
    }
    forge_emit_module_symbol(g->out, e->as.qual_call.module, e->as.qual_call.name);
    arguments(g, e->as.qual_call.args, e->as.qual_call.arg_count);
    break;
  case EXPR_INDEX:
    fputs("__forge.index(", g->out);
    expression(g, e->as.index.base);
    fputc(',', g->out);
    expression(g, e->as.index.index);
    if (expr_facts(g->prog, g->expansion, e).index_base_kind == TY_PTR)
      fputs(",true", g->out);
    fputc(')', g->out);
    break;
  case EXPR_FIELD:
    if (e->as.field.base->kind == EXPR_IDENT &&
        !expr_facts(g->prog, g->expansion, e->as.field.base).decl_id &&
        module_fn(g, e->as.field.base->as.ident, e->as.field.field))
      forge_emit_module_symbol(g->out, e->as.field.base->as.ident, e->as.field.field);
    else {
      expression(g, e->as.field.base);
      fputc('[', g->out);
      quote(g->out, e->as.field.field);
      fputc(']', g->out);
    }
    break;
  case EXPR_MOVE: {
    Expr *source = e->as.move_expr;
    if (!source || source->kind != EXPR_IDENT) forge_die("invalid ownership move");
    size_t slot = source->facts.decl_id;
    fputs("__forge.take(", g->out);
    value_name(g, source->as.ident, slot);
    fputc(',', g->out);
    value_name(g, source->as.ident, slot);
    fputs("=undefined)", g->out);
    break;
  }
  case EXPR_RECV:
    forge_die("coroutine receive is unavailable in JavaScript backend");
  }
}
static void block(JS *g, Block *b) {
  fputs("{\n", g->out);
  g->indent++;
  statements(g, b ? b->first : NULL);
  g->indent--;
  pad(g);
  fputc('}', g->out);
}
static void inline_stmt(JS *g, Stmt *s) {
  if (!s)
    return;
  if (s->kind == STMT_LET) {
    fputs("let ", g->out);
    value_name(g, s->as.let.name, s->decl_id);
    fputc('=', g->out);
    if (s->as.let.init)
      converted_expression(g, s->as.let.init, s->as.let.type.kind);
    else
      fputs(s->as.let.type.kind == TY_STRING  ? "\"\""
            : s->as.let.type.kind == TY_BOOL  ? "false"
            : s->as.let.type.kind == TY_FLOAT ? "0"
                                              : "0n",
            g->out);
  } else if (s->kind == STMT_ASSIGN) {
    size_t slot = s->decl_id;
    value_name(g, s->as.assign.name, slot);
    fputc('=', g->out);
    converted_expression(g, s->as.assign.value,
                         s->as.assign.type.kind);
  } else
    forge_die("unsupported for-loop statement in JavaScript backend");
}
static void statements(JS *g, Stmt *s) {
  for (; s; s = s->next) {
    pad(g);
    switch (s->kind) {
    case STMT_LET:
    case STMT_ASSIGN:
      inline_stmt(g, s);
      fputs(";\n", g->out);
      break;
    case STMT_EXPR:
      expression(g, s->as.expr);
      fputs(";\n", g->out);
      break;
    case STMT_RETURN:
      fputs("return ", g->out);
      converted_expression(g, s->as.ret, g->return_type);
      fputs(";\n", g->out);
      break;
    case STMT_IF:
      fputs("if (", g->out);
      expression(g, s->as.if_stmt.cond);
      fputs(") ", g->out);
      block(g, s->as.if_stmt.then_br);
      if (s->as.if_stmt.else_br) {
        fputs(" else ", g->out);
        block(g, s->as.if_stmt.else_br);
      }
      fputc('\n', g->out);
      break;
    case STMT_WHILE:
      fputs("while (", g->out);
      expression(g, s->as.while_stmt.cond);
      fputs(") ", g->out);
      block(g, s->as.while_stmt.body);
      fputc('\n', g->out);
      break;
    case STMT_FOR: {
      fputs("for (", g->out);
      inline_stmt(g, s->as.for_stmt.init);
      fputc(';', g->out);
      expression(g, s->as.for_stmt.cond);
      fputc(';', g->out);
      inline_stmt(g, s->as.for_stmt.step);
      fputs(") ", g->out);
      block(g, s->as.for_stmt.body);
      fputc('\n', g->out);
      break;
    }
    case STMT_BREAK:
      fputs("break;\n", g->out);
      break;
    case STMT_CONTINUE:
      fputs("continue;\n", g->out);
      break;
    case STMT_BLOCK:
      block(g, s->as.block);
      fputc('\n', g->out);
      break;
    case STMT_MATCH: {
      unsigned id = g->match_id++;
      fprintf(g->out, "{ const __match%u=", id);
      expression(g, s->as.match_stmt.scrutinee);
      fputs(";\n", g->out);
      g->indent++;
      int first = 1;
      for (MatchArm *a = s->as.match_stmt.arms; a; a = a->next) {
        pad(g);
        if (!first)
          fputs("else ", g->out);
        if (!a->wildcard)
          fprintf(g->out, "if (__forge.eq(__match%u,(%" PRId64 "n))) ", id,
                  a->int_pat);
        else if (first)
          fputs("if (true) ", g->out);
        block(g, a->body);
        fputc('\n', g->out);
        first = 0;
        if (a->wildcard)
          break;
      }
      g->indent--;
      pad(g);
      fputs("}\n", g->out);
      break;
    }
    default:
      forge_die("process, coroutine and await statements are unavailable in "
                "JavaScript backend");
    }
  }
}
static void function(JS *g, FnDecl *fn) {
  g->return_type = fn->ret_type.kind;
  fputs("function ", g->out);
  if (g->module.len)
    forge_emit_module_symbol(g->out, g->module, fn->name);
  else
    name(g->out, fn->name);
  fputc('(', g->out);
  for (Param *p = fn->params; p; p = p->next) {
    if (p != fn->params)
      fputc(',', g->out);
    value_name(g, p->name, p->decl_id);
  }
  fputs(") ", g->out);
  if (fn->is_extern) {
    fputs("{ const f=globalThis.ForgeNative?.[", g->out);
    quote(g->out, fn->name);
    fputs("]; if(typeof f!=='function') throw new Error('Missing Forge "
          "JavaScript FFI'); return ",
          g->out);
    if (fn->ret_type.kind == TY_FLOAT)
      fputs("Number(", g->out);
    fputs("f(", g->out);
    for (Param *p = fn->params; p; p = p->next) {
      if (p != fn->params)
        fputc(',', g->out);
      if (p->type.kind == TY_FLOAT)
        fputs("Number(", g->out);
      value_name(g, p->name, p->decl_id);
      if (p->type.kind == TY_FLOAT)
        fputc(')', g->out);
    }
    fputc(')', g->out);
    if (fn->ret_type.kind == TY_FLOAT)
      fputc(')', g->out);
    fputs("; }\n", g->out);
  } else {
    fputs("{\n", g->out);
    g->indent++;
    for (Param *p = fn->params; p; p = p->next)
      if (p->type.kind == TY_FLOAT) {
        pad(g);
        value_name(g, p->name, p->decl_id);
        fputs("=Number(", g->out);
        value_name(g, p->name, p->decl_id);
        fputs(");\n", g->out);
      }
    statements(g, fn->body.first);
    g->indent--;
    pad(g);
    fputs("}\n\n", g->out);
  }
}
static bool imports_module(const Program *prog, const char *module) {
  ForgeStr name = forge_str(module);
  for (size_t i = 0; i < prog->import_count; i++)
    if (forge_str_eq(prog->imports[i], name)) return true;
  return false;
}

static void emit_runtime(const Program *prog, FILE *out) {
  bool strings = imports_module(prog, "strings");
  bool utf8 = strings || !prog->checked_without_index;
  fputs(
      "\"use strict\";\nconst __forge=(()=>{\n"
      "const wrap=v=>BigInt.asIntN(64,v),numeric=v=>typeof "
      "v==='boolean'?BigInt(v):v;\n"
      "const arithmetic=(a,b,op)=>{a=numeric(a);b=numeric(b);if(typeof "
      "a==='bigint'&&typeof "
      "b==='bigint'){if((op==='div'||op==='mod')&&(b===0n||(a===-"
      "9223372036854775808n&&b===-1n)))throw new RangeError('Forge integer "
      "division');return "
      "wrap(op==='add'?a+b:op==='sub'?a-b:op==='mul'?a*b:op==='div'?a/"
      "b:a%b);}a=Number(a);b=Number(b);return "
      "op==='add'?a+b:op==='sub'?a-b:op==='mul'?a*b:op==='div'?a/b:a%b;};\n"
      "const eq=(a,b)=>{a=numeric(a);b=numeric(b);return typeof "
      "a==='number'&&typeof b==='bigint'||typeof a==='bigint'&&typeof "
      "b==='number'?Number(a)===Number(b):a===b;},i=v=>BigInt(v);\n", out);
  if (utf8) fputs(
      "let utf8Enc=null,utf8Ref;\n"
      "const bytes=s=>(utf8Enc||(utf8Enc=new TextEncoder())).encode(s);\n"
      "const readBytes=s=>{if(typeof s!=='string'||s.length>65536||typeof WeakRef!=='function')return bytes(s);\n"
      "let cell=utf8Ref&&utf8Ref.deref();if(!cell){cell={};utf8Ref=new WeakRef(cell);}\n"
      "if(s===cell.key)return cell.value;if(s===cell.previousKey)return cell.previousValue;\n"
      "let storage=cell.previousStorage,value;if(storage&&cell.previousKey?.length===s.length&&typeof utf8Enc.encodeInto==='function'){\n"
      "cell.previousKey=undefined;const result=utf8Enc.encodeInto(s,storage);\n"
      "if(result.read===s.length)value=result.written===storage.length?storage:storage.subarray(0,result.written);}\n"
      "if(!value)value=storage=bytes(s);cell.previousKey=cell.key;cell.previousValue=cell.value;cell.previousStorage=cell.storage;\n"
      "cell.key=s;cell.value=value;cell.storage=storage;return value;};\n"
      "const charAt=(s,n)=>{if(s==null)return -1n;const b=readBytes(s),j=Number(n);"
      "return j<0||j>=b.length?-1n:BigInt(b[j]);};\n"
      "const index=(s,n,ptr)=>typeof s==='string'||(s==null&&!ptr)?charAt(s,n):s[Number(n)];\n", out);
  if (strings) fputs(
      "const decode=b=>new TextDecoder('utf-8',{fatal:true}).decode(b),cbytes=s=>{s=s==null?'':s;const end=s.indexOf(String.fromCharCode(0));return bytes(end<0?s:s.slice(0,end));};\n"
      "const handles=new Map();let next=1n;const store=v=>{const h=next++;handles.set(h,v);return h;};\n"
      "const view=h=>handles.get(h),builder=h=>{const b=handles.get(h);return b&&b.kind==='builder'?b:null;};\n"
      "const reserve=(b,n)=>{if(n<=b.data.length)return;let cap=Math.max(64,b.data.length);while(cap<n)cap*=2;const d=new Uint8Array(cap);d.set(b.data.subarray(0,b.len));b.data=d;};\n"
      "const range=(v,a,n)=>{if(!v||v.kind!=='view'||a<0n||n<0n)return null;const size=BigInt(v.data.length),from=a<size?a:size,left=size-from;return [Number(from),Number(n<left?n:left)];};\n"
      "const appendBytes=(h,d)=>{const b=builder(h);if(!b)return 0n;reserve(b,b.len+d.length);b.data.set(d,b.len);b.len+=d.length;return h;};\n", out);
  fputs(
      "return {take:value=>value,add:(a,b)=>typeof a==='string'&&typeof "
      "b==='string'?a+b:arithmetic(a,b,'add'),sub:(a,b)=>arithmetic(a,b,'sub'),"
      "mul:(a,b)=>arithmetic(a,b,'mul'),div:(a,b)=>arithmetic(a,b,'div'),mod:("
      "a,b)=>arithmetic(a,b,'mod'),eq,ne:(a,b)=>!eq(a,b),lt:(a,b)=>a<b,le:(a,b)"
      "=>a<=b,gt:(a,b)=>a>b,ge:(a,b)=>a>=b,", out);
  if (utf8) fputs("index,", out);
  fputs("println:(...v)=>console.log(v."
      "map(x=>typeof x==='boolean'?(x?'1':'0'):String(x)).join('')),\n", out);
  /* Commands only carry ownership state here; release is a no-op. */
  if (imports_module(prog, "os"))
    fputs("fr_os_command:s=>s?1n:0n,fr_os_command_free:()=>{},\n", out);
  if (strings) fputs(
      "fr_str_len:s=>i(readBytes(s).length),fr_str_concat:(a,b)=>a+b,fr_str_eq:(a,"
      "b)=>i(a===b),fr_str_sub:(s,a,n)=>{if(a<0n||n<0n)return null;return "
      "decode(readBytes(s).slice(Number(a),Number(a+n)));},fr_str_contains:(s,x)=>"
      "i(s.includes(x)),fr_str_trim:s=>s.trim(),fr_str_char_at:charAt,fr_str_"
      "append:(s,c)=>{if(c<0n||c>127n)throw new RangeError('JavaScript strings "
      "require valid UTF-8');return "
      "s+String.fromCharCode(Number(c));},fr_str_append_str:(s,t)=>s+t,fr_str_"
      "from_int:String,fr_str_arena_reset:()=>{handles.clear();const c=utf8Ref&&utf8Ref.deref();if(c)c.key=c.value=c.storage=c.previousKey=c.previousValue=c.previousStorage=null;return 0n;},\n"
      "fr_str_view:s=>store({kind:'view',data:cbytes(s)}),fr_str_view_len:h=>{const v=view(h);return i(v&&v.kind==='view'?v.data.length:0);},\n"
      "fr_str_view_at:(h,n)=>{const v=view(h);return !v||v.kind!=='view'||n<0n||n>=BigInt(v.data.length)?-1n:BigInt(v.data[Number(n)]);},\n"
      "fr_str_view_sub:(h,a,n)=>{const v=view(h),r=range(v,a,n);return r?decode(v.data.subarray(r[0],r[0]+r[1])):null;},\n"
      "fr_str_view_matches:(h,a,s)=>{const v=view(h);if(!v||v.kind!=='view'||s==null||a<0n||a>BigInt(v.data.length))return 0n;const d=cbytes(s),from=Number(a);if(d.length>v.data.length-from)return 0n;for(let j=0;j<d.length;j++)if(v.data[from+j]!==d[j])return 0n;return 1n;},\n"
      "fr_str_view_append_byte:(h,c)=>{const v=view(h);if(!v||v.kind!=='view')return 0n;return store({kind:'view',data:cbytes(decode(v.data)+String.fromCharCode(Number(c)))});},\n"
      "fr_str_builder:()=>store({kind:'builder',data:new Uint8Array(0),len:0}),"
      "fr_str_builder_with_capacity:n=>{if(n<0n||n>BigInt(Number.MAX_SAFE_INTEGER))return 0n;"
      "try{return store({kind:'builder',data:new Uint8Array(Number(n)),len:0});}catch{return 0n;}},"
      "fr_str_builder_append:(h,s)=>appendBytes(h,cbytes(s)),\n"
      "fr_str_builder_append_view:(h,vh,a,n)=>{const v=view(vh),r=range(v,a,n);return r?appendBytes(h,v.data.subarray(r[0],r[0]+r[1])):0n;},\n"
      "fr_str_builder_char:(h,c)=>{const b=builder(h);if(!b||c<=0n||c>255n)return 0n;reserve(b,b.len+1);b.data[b.len++]=Number(c);return h;},\n"
      "fr_str_builder_finish:h=>{const b=builder(h);return b?decode(b.data.subarray(0,b.len)):null;},"
      "fr_str_builder_finish_take:h=>{const b=builder(h);if(!b)return null;const s=decode(b.data.subarray(0,b.len));b.data=new Uint8Array(0);b.len=0;return s;},\n", out);
  if (imports_module(prog, "math")) fputs(
      "fr_abs_i:x=>{x=numeric(x);return x<0n?wrap(-x):x;},fr_abs_f:x=>Math.abs(Number(x)),fr_min_i:(a,b)=>a<b?a:b,fr_max_"
      "i:(a,b)=>a>b?a:b,fr_clamp_i:(x,a,b)=>x<a?a:x>b?b:x,fr_pow_i:(a,b)=>{a=numeric(a);b=numeric(b);if("
      "b<0n)return 0n;let "
      "r=1n;while(b>0n){if(b&1n)r=wrap(r*a);a=wrap(a*a);b>>=1n;}return "
      "r;},", out);
  if (imports_module(prog, "time")) fputs("fr_time_now_ms:()=>i(Date.now()),\n", out);
  if (imports_module(prog, "json")) fputs(
      "fr_json_get_string:(s,k)=>{const v=JSON.parse(s)[k];return typeof "
      "v==='string'?v:'';},fr_json_get_int:(s,k)=>{const "
      "v=JSON.parse(s)[k];if(!Number.isSafeInteger(v))throw new "
      "RangeError('Use the lossless browser JSON module');return "
      "i(v);},fr_json_stringify_str:(k,v)=>JSON.stringify({[k]:v}),fr_json_"
      "stringify_int:(k,v)=>'{'+JSON.stringify(k)+':'+String(v)+'}'", out);
  fputs("};})();\n", out);
}

void codegen_emit_js(Program *prog, FILE *out) {
  if (prog->process_count || prog->supervisor_count || prog->library.present ||
      prog->struct_count)
    forge_die(
        "JavaScript backend supports functions, enums, source modules and "
        "native main; native process/struct declarations are unavailable");
  JS g = {.out = out, .prog = prog};
  forge_std_lookup_init(&g.std, prog->imports, prog->import_count);
  if (prog->module_count)
    g.module_functions = forge_calloc_array(prog->module_count, sizeof(*g.module_functions));
  for (size_t i = 0; i < prog->module_count; i++)
    g.module_functions[i] = forge_function_index_build(prog->modules[i].functions, prog->modules[i].fn_count);
  emit_runtime(prog, out);
  for (size_t i = 0; i < prog->const_count; i++) {
    if (prog->consts[i].value->kind > EXPR_STRING) continue;
    fputs("const ", out);
    name(out, prog->consts[i].name);
    fputc('=', out);
    expression(&g, prog->consts[i].value);
    fputs(";\n", out);
  }
  for (size_t i = 0; i < prog->enum_count; i++) {
    fputs("const ", out);
    name(out, prog->enums[i].name);
    fputs("=Object.freeze({", out);
    for (EnumVariant *v = prog->enums[i].variants; v; v = v->next) {
      if (v != prog->enums[i].variants)
        fputc(',', out);
      quote(out, v->name);
      fprintf(out, ":(%" PRId64 "n)", v->value);
    }
    fputs("});\n", out);
  }
  for (size_t i = 0; i < prog->fn_count; i++)
    function(&g, &prog->functions[i]);
  for (size_t i = 0; i < prog->module_count; i++) {
    g.module = prog->modules[i].name;
    for (size_t j = 0; j < prog->modules[i].fn_count; j++)
      function(&g, &prog->modules[i].functions[j]);
  }
  g.module = forge_str("");
  g.return_type=TY_INT;
  for (size_t i = 0; i < prog->native_count; i++)
    if (forge_str_eq(prog->natives[i].name, forge_str("main"))) {
      fputs("function __forge_main() ", out);
      block(&g, &prog->natives[i].body);
      fputs("\n__forge_main();\n", out);
    }
  for (size_t i = 0; i < prog->module_count; i++)
    forge_function_index_free(&g.module_functions[i]);
  free(g.module_functions);
  forge_std_lookup_free(&g.std);
}
