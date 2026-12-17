#include "mod_registry.h"
#include <stdio.h>
#include <stdint.h>

/* Effect manifest: the effect applies to the result (allocate) or first
 * argument (borrow/release/consume/reset) of the named resource kind. */
#define STD_FN(name, symbol, sig, effect, resource) \
    {{name, sizeof(name) - 1}, symbol, sig, EFFECT_##effect, RESOURCE_##resource}

enum { BUILTIN_PRINT_COUNT = 5 };

static const ForgeStdFn IO_FNS[] = {
    /* The first BUILTIN_PRINT_COUNT calls are also available without import io. */
    STD_FN("print", "fr_print", "vs", NONE, NONE),
    STD_FN("print_int", "fr_print_int", "vi", NONE, NONE),
    STD_FN("print_str", "fr_print_str", "vs", NONE, NONE),
    STD_FN("eprint", "fr_eprint", "vs", NONE, NONE),
    STD_FN("eprintln", "fr_eprintln", "vs", NONE, NONE),
    STD_FN("eprint_int", "fr_io_eprint_int", "vi", NONE, NONE),
    STD_FN("flush", "fr_io_flush", "v", NONE, NONE),
    STD_FN("flush_err", "fr_io_flush_err", "v", NONE, NONE),
    STD_FN("read_line", "fr_io_read_line", "s", NONE, NONE),
    STD_FN("read_char", "fr_io_read_char", "i", NONE, NONE),
    STD_FN("read_stdin", "fr_io_read_stdin", "s", NONE, NONE),
    STD_FN("prompt", "fr_io_prompt", "ss", NONE, NONE),
    STD_FN("write_fd", "fr_io_write_fd", "iis", NONE, NONE),
    STD_FN("read_fd", "fr_io_read_fd", "sii", NONE, NONE),
    STD_FN("stdin_fd", "fr_io_stdin_fd", "i", NONE, NONE),
    STD_FN("stdout_fd", "fr_io_stdout_fd", "i", NONE, NONE),
    STD_FN("stderr_fd", "fr_io_stderr_fd", "i", NONE, NONE),
};

static const ForgeStdFn STRING_FNS[] = {
    STD_FN("str_len", "fr_str_len", "is", NONE, NONE),
    STD_FN("str_concat", "fr_str_concat", "sss", NONE, NONE),
    STD_FN("str_eq", "fr_str_eq", "iss", NONE, NONE),
    STD_FN("str_sub", "fr_str_sub", "ssii", NONE, NONE),
    STD_FN("str_contains", "fr_str_contains", "iss", NONE, NONE),
    STD_FN("str_trim", "fr_str_trim", "ss", NONE, NONE),
    STD_FN("str_char_at", "fr_str_char_at", "isi", NONE, NONE),
    STD_FN("str_append", "fr_str_append", "ssi", NONE, NONE),
    STD_FN("str_append_str", "fr_str_append_str", "sss", NONE, NONE),
    STD_FN("str_from_int", "fr_str_from_int", "si", NONE, NONE),
    STD_FN("str_reset_arena", "fr_str_arena_reset", "v", RESET, ARENA),
    STD_FN("str_view", "fr_str_view", "is", ALLOCATE, VIEW),
    STD_FN("str_view_len", "fr_str_view_len", "ii", BORROW, VIEW),
    STD_FN("str_view_at", "fr_str_view_at", "iii", BORROW, VIEW),
    STD_FN("str_view_sub", "fr_str_view_sub", "siii", BORROW, VIEW),
    STD_FN("str_view_matches", "fr_str_view_matches", "iiis", BORROW, VIEW),
    STD_FN("str_view_append_byte", "fr_str_view_append_byte", "iii", BORROW, VIEW),
    STD_FN("str_builder", "fr_str_builder", "i", ALLOCATE, BUILDER),
    STD_FN("str_builder_with_capacity", "fr_str_builder_with_capacity", "ii", ALLOCATE, BUILDER),
    STD_FN("str_builder_append", "fr_str_builder_append", "iis", BORROW, BUILDER),
    STD_FN("str_builder_append_view", "fr_str_builder_append_view", "iiiii", BORROW, BUILDER),
    STD_FN("str_builder_char", "fr_str_builder_char", "iii", BORROW, BUILDER),
    STD_FN("str_builder_finish", "fr_str_builder_finish", "si", BORROW, BUILDER),
    STD_FN("str_builder_finish_take", "fr_str_builder_finish_take", "si", BORROW, BUILDER),

};

static const ForgeStdFn MATH_FNS[] = {
    STD_FN("abs_i", "fr_abs_i", "ii", NONE, NONE),
    STD_FN("abs_f", "fr_abs_f", "ff", NONE, NONE),
    STD_FN("min_i", "fr_min_i", "iii", NONE, NONE),
    STD_FN("max_i", "fr_max_i", "iii", NONE, NONE),
    STD_FN("clamp_i", "fr_clamp_i", "iiii", NONE, NONE),
    STD_FN("pow_i", "fr_pow_i", "iii", NONE, NONE),
};

static const ForgeStdFn TIME_FNS[] = {
    STD_FN("time_now_ms", "fr_time_now_ms", "i", NONE, NONE),
    STD_FN("time_monotonic_ms", "fr_time_monotonic_ms", "i", NONE, NONE),
    STD_FN("sleep_ms", "fr_sleep_ms", "vi", NONE, NONE),
};

static const ForgeStdFn FS_FNS[] = {
    STD_FN("fs_read", "fr_fs_read", "ss", NONE, NONE),
    STD_FN("fs_write", "fr_fs_write", "iss", NONE, NONE),
    STD_FN("fs_append", "fr_fs_append", "iss", NONE, NONE),
    STD_FN("fs_exists", "fr_fs_exists", "is", NONE, NONE),
    STD_FN("fs_remove", "fr_fs_remove", "is", NONE, NONE),
    STD_FN("fs_size", "fr_fs_size", "is", NONE, NONE),
    STD_FN("fs_is_file", "fr_fs_is_file", "is", NONE, NONE),
    STD_FN("fs_is_dir", "fr_fs_is_dir", "is", NONE, NONE),
    STD_FN("fs_mkdir", "fr_fs_mkdir", "is", NONE, NONE),
    STD_FN("fs_rename", "fr_fs_rename", "iss", NONE, NONE),
    STD_FN("fs_copy", "fr_fs_copy", "iss", NONE, NONE),
    STD_FN("fs_list_dir", "fr_fs_list_dir", "ss", NONE, NONE),
    STD_FN("fs_temp_path", "fr_fs_temp_path", "sss", NONE, NONE),
};

static const ForgeStdFn OS_FNS[] = {
    STD_FN("os_exit", "fr_os_exit", "vi", NONE, NONE),
    STD_FN("os_getenv", "fr_os_getenv", "ss", NONE, NONE),
    STD_FN("os_argc", "fr_os_argc", "i", NONE, NONE),
    STD_FN("os_argv", "fr_os_argv", "si", NONE, NONE),
    STD_FN("os_command", "fr_os_command", "is", ALLOCATE, COMMAND),
    STD_FN("os_command_arg", "fr_os_command_arg", "iis", BORROW, COMMAND),
    STD_FN("os_command_run", "fr_os_command_run", "ii", BORROW, COMMAND),
    STD_FN("os_command_free", "fr_os_command_free", "vi", RELEASE, COMMAND),
    STD_FN("os_temp_file", "fr_os_temp_file", "s", NONE, NONE),
    STD_FN("os_executable_path", "fr_os_executable_path", "s", NONE, NONE),
    STD_FN("os_same_file", "fr_os_same_file", "iss", NONE, NONE),
};

static const ForgeStdFn TCP_FNS[] = {
    STD_FN("tcp_listen", "fr_tcp_listen", "ii", ALLOCATE, TCP),
    STD_FN("tcp_accept", "fr_tcp_accept", "ii", ALLOCATE, TCP),
    STD_FN("tcp_connect", "fr_tcp_connect", "isi", ALLOCATE, TCP),
    STD_FN("tcp_send", "fr_tcp_send", "iis", BORROW, TCP),
    STD_FN("tcp_recv", "fr_tcp_recv", "si", BORROW, TCP),
    STD_FN("tcp_close", "fr_tcp_close", "vi", RELEASE, TCP),
    STD_FN("net_init", "fr_net_init", "v", NONE, NONE),
};

static const ForgeStdFn UDP_FNS[] = {
    STD_FN("udp_bind", "fr_udp_bind", "ii", ALLOCATE, UDP),
    STD_FN("udp_send", "fr_udp_send", "iisis", BORROW, UDP),
    STD_FN("udp_recv", "fr_udp_recv", "si", BORROW, UDP),
    STD_FN("udp_peer", "fr_udp_peer", "si", BORROW, UDP),
    STD_FN("udp_close", "fr_udp_close", "vi", RELEASE, UDP),
};

static const ForgeStdFn HTTP_FNS[] = {
    STD_FN("http_get", "fr_http_get", "ss", NONE, NONE),
    STD_FN("http_post", "fr_http_post", "sss", NONE, NONE),
    STD_FN("http_listen", "fr_http_listen", "ii", ALLOCATE, SERVER),
    STD_FN("http_accept", "fr_http_accept", "ii", ALLOCATE, HTTP),
    STD_FN("http_req_method", "fr_http_req_method", "si", BORROW, HTTP),
    STD_FN("http_req_path", "fr_http_req_path", "si", BORROW, HTTP),
    STD_FN("http_req_body", "fr_http_req_body", "si", BORROW, HTTP),
    STD_FN("http_respond", "fr_http_respond", "viis", BORROW, HTTP),
    STD_FN("http_close", "fr_http_close", "vi", RELEASE, HTTP),
    STD_FN("http_server_close", "fr_http_server_close", "vi", RELEASE, SERVER),
    STD_FN("http_prepare", "fr_http_prepare", "vis", NONE, NONE),
    STD_FN("http_prepare_sendfile", "fr_http_prepare_sendfile", "vis", NONE, NONE),
    STD_FN("http_serve_prepared", "fr_http_serve_prepared", "vi", NONE, NONE),
    STD_FN("http_serve_forever", "fr_http_serve_forever", "vi", NONE, NONE),
    STD_FN("http_serve_ok", "fr_http_serve_ok", "vis", NONE, NONE),
    STD_FN("http_serve_mt", "fr_http_serve_mt", "vii", NONE, NONE),
    STD_FN("http_serve_hybrid", "fr_http_serve_hybrid", "vii", NONE, NONE),
    STD_FN("http_serve_uring", "fr_http_serve_uring", "vii", NONE, NONE),
    STD_FN("http_listen_tls", "fr_http_listen_tls", "iiss", ALLOCATE, SERVER),
    STD_FN("http_serve_tls_mt", "fr_http_serve_tls_mt", "vii", NONE, NONE),
    STD_FN("http_serve_routing_mt", "fr_http_serve_routing_mt", "vii", NONE, NONE),
    STD_FN("http_has_sendfile", "fr_http_has_sendfile", "i", NONE, NONE),
    STD_FN("http_has_uring", "fr_http_has_uring", "i", NONE, NONE),
    STD_FN("http_has_tls", "fr_http_has_tls", "i", NONE, NONE),
};

static const ForgeStdFn EVENT_FNS[] = {
    STD_FN("event_poll", "fr_event_poll", "ipi", NONE, NONE),
    STD_FN("event_add_read", "fr_event_add_read", "ipi", NONE, NONE),
};

static const ForgeStdFn JSON_FNS[] = {
    STD_FN("json_get_string", "fr_json_get_string", "sss", NONE, NONE),
    STD_FN("json_get_int", "fr_json_get_int", "iss", NONE, NONE),
    STD_FN("json_stringify_str", "fr_json_stringify_str", "sss", NONE, NONE),
    STD_FN("json_stringify_int", "fr_json_stringify_int", "ssi", NONE, NONE),
    STD_FN("json_get_path", "fr_json_get_path_raw", "sss", NONE, NONE),
    STD_FN("json_get_path_str", "fr_json_get_path_string", "sss", NONE, NONE),
    STD_FN("json_get_path_int", "fr_json_get_path_int", "iss", NONE, NONE),
    STD_FN("json_array_len", "fr_json_array_len", "is", NONE, NONE),
    STD_FN("json_array_at", "fr_json_array_item", "ssi", NONE, NONE),
};

static const ForgeStdFn PROCESS_FNS[] = {
    STD_FN("proc_run", "fr_proc_run", "is", NONE, NONE),
    STD_FN("proc_run_cmd", "fr_proc_run_cmd", "ii", BORROW, COMMAND),
    STD_FN("proc_run_forge", "fr_proc_run_forge", "issssss", NONE, NONE),
    STD_FN("proc_output", "fr_proc_output", "s", NONE, NONE),
    STD_FN("proc_start_forge", "fr_proc_start_forge", "issssss", ALLOCATE, PROCESS),
    STD_FN("proc_watch_termination", "fr_proc_watch_termination", "i", NONE, NONE),
    STD_FN("proc_termination_requested", "fr_proc_termination_requested", "i", NONE, NONE),
    STD_FN("proc_poll", "fr_proc_poll", "ii", BORROW, PROCESS),
    STD_FN("proc_cancel", "fr_proc_cancel", "ii", BORROW, PROCESS),
    STD_FN("proc_status", "fr_proc_status", "ii", BORROW, PROCESS),
    STD_FN("proc_signal", "fr_proc_signal", "ii", BORROW, PROCESS),
    STD_FN("proc_error_kind", "fr_proc_error_kind", "ii", BORROW, PROCESS),
    STD_FN("proc_stdout", "fr_proc_stdout", "si", BORROW, PROCESS),
    STD_FN("proc_stderr", "fr_proc_stderr", "si", BORROW, PROCESS),
    STD_FN("proc_release", "fr_proc_release", "ii", RELEASE, PROCESS),
};

static const ForgeStdFn DOCSTORE_FNS[] = {
    STD_FN("doc_set", "fr_doc_set", "iss", NONE, NONE),
    STD_FN("doc_get", "fr_doc_get", "ss", NONE, NONE),
    STD_FN("doc_remove", "fr_doc_remove", "is", NONE, NONE),
};

static const ForgeStdFn LSPRPC_FNS[] = {
    STD_FN("lsp_read", "fr_lsp_read_message", "s", NONE, NONE),
    STD_FN("lsp_poll", "fr_lsp_poll", "ii", NONE, NONE),
    STD_FN("lsp_message", "fr_lsp_message", "s", NONE, NONE),
    STD_FN("lsp_write", "fr_lsp_write_message", "vs", NONE, NONE),
};

static const ForgeStdFn THREAD_FNS[] = {
    STD_FN("thread_cpu_count", "fr_threading_cpu_count", "i", NONE, NONE),
    STD_FN("thread_yield", "fr_threading_yield", "v", NONE, NONE),
    STD_FN("thread_pin", "fr_threading_pin", "vi", NONE, NONE),
    STD_FN("thread_self", "fr_threading_self", "i", NONE, NONE),
    STD_FN("thread_worker_id", "fr_threading_worker_id", "i", NONE, NONE),
    STD_FN("thread_mutex_create", "fr_threading_mutex_create", "i", ALLOCATE, MUTEX),
    STD_FN("thread_mutex_lock", "fr_threading_mutex_lock", "vi", BORROW, MUTEX),
    STD_FN("thread_mutex_unlock", "fr_threading_mutex_unlock", "vi", BORROW, MUTEX),
    STD_FN("thread_mutex_destroy", "fr_threading_mutex_destroy", "vi", RELEASE, MUTEX),
    STD_FN("thread_join", "fr_threading_join", "ii", NONE, NONE),
    STD_FN("thread_join_all", "fr_threading_join_all", "v", NONE, NONE),
};

static const ForgeStdFn GPU_FNS[] = {
    STD_FN("gpu_available", "fr_gpu_available", "i", NONE, NONE),
    STD_FN("gpu_backend", "fr_gpu_backend", "s", NONE, NONE),
    STD_FN("gpu_device_count", "fr_gpu_device_count", "i", NONE, NONE),
    STD_FN("gpu_device_name", "fr_gpu_device_name", "si", NONE, NONE),
    STD_FN("gpu_select_device", "fr_gpu_select_device", "ii", NONE, NONE),
    STD_FN("gpu_alloc", "fr_gpu_alloc", "ii", ALLOCATE, GPU),
    STD_FN("gpu_free", "fr_gpu_free", "vi", RELEASE, GPU),
    STD_FN("gpu_copy", "fr_gpu_copy", "iiii", BORROW, GPU),
    STD_FN("gpu_sync", "fr_gpu_sync", "v", NONE, NONE),
    STD_FN("gpu_fill_i32", "fr_gpu_fill_i32", "iiii", BORROW, GPU),
    STD_FN("gpu_write_i32", "fr_gpu_write_i32", "iiii", BORROW, GPU),
    STD_FN("gpu_read_i32", "fr_gpu_read_i32", "iii", BORROW, GPU),
    STD_FN("gpu_add_i32", "fr_gpu_add_i32", "iiiii", BORROW, GPU),
    STD_FN("gpu_mul_i32", "fr_gpu_mul_i32", "iiiii", BORROW, GPU),
    STD_FN("gpu_run_kernel", "fr_gpu_run_kernel", "issiiii", NONE, NONE),
};

static const ForgeStdFn COMPILER_OUTPUT_FNS[] = {
    STD_FN("compiler_output_publish", "forge_publish_compiler_file", "isssi", NONE, NONE),
    STD_FN("compiler_sdk_libdir", "forge_compiler_sdk_libdir", "ss", NONE, NONE),
};

static const ForgeModule MODULES[] = {
    { .name = { "compiler_output", 15 }, .header = "forge/compiler_output.h", .fns = COMPILER_OUTPUT_FNS, .fn_count = sizeof(COMPILER_OUTPUT_FNS) / sizeof(COMPILER_OUTPUT_FNS[0]) },
    { .name = { "io", 2 }, .header = "forge/io.h", .fns = IO_FNS, .fn_count = 17 },
    { .name = { "strings", 7 }, .header = "forge/string.h", .fns = STRING_FNS, .fn_count = sizeof(STRING_FNS) / sizeof(STRING_FNS[0]) },
    { .name = { "math", 4 }, .header = "forge/math.h", .fns = MATH_FNS, .fn_count = 6 },
    { .name = { "time", 4 }, .header = "forge/time.h", .fns = TIME_FNS, .fn_count = sizeof(TIME_FNS) / sizeof(TIME_FNS[0]) },
    { .name = { "fs", 2 }, .header = "forge/fs.h", .fns = FS_FNS, .fn_count = 13 },
    { .name = { "os", 2 }, .header = "forge/os.h", .fns = OS_FNS, .fn_count = 11 },
    { .name = { "tcp", 3 }, .header = "forge/tcp.h", .fns = TCP_FNS, .fn_count = 7 },
    { .name = { "udp", 3 }, .header = "forge/udp.h", .fns = UDP_FNS, .fn_count = 5 },
    { .name = { "http", 4 }, .header = "forge/http.h", .fns = HTTP_FNS, .fn_count = 24 },
    { .name = { "event", 5 }, .header = "forge/event.h", .fns = EVENT_FNS, .fn_count = 2 },
    { .name = { "json", 4 }, .header = "forge/json.h", .fns = JSON_FNS, .fn_count = 9 },
    { .name = { "gpu", 3 }, .header = "forge/gpu.h", .fns = GPU_FNS, .fn_count = 15 },
    { .name = { "thread", 6 }, .header = "forge/threading.h", .fns = THREAD_FNS, .fn_count = 11 },
    { .name = { "proc", 4 }, .header = "forge/process.h", .fns = PROCESS_FNS, .fn_count = sizeof(PROCESS_FNS) / sizeof(PROCESS_FNS[0]) },
    { .name = { "docstore", 8 }, .header = "forge/docstore.h", .fns = DOCSTORE_FNS, .fn_count = 3 },
    { .name = { "lsprpc", 6 }, .header = "forge/lsprpc.h", .fns = LSPRPC_FNS, .fn_count = sizeof(LSPRPC_FNS) / sizeof(LSPRPC_FNS[0]) },
};

const char *forge_resource_cleanup(ForgeResource kind, int64_t *failure) {
    /* Only heap-owned kinds have compiler-inserted cleanup. Sockets, processes
     * and device buffers stay explicit; arena kinds belong to their arena. */
    switch (kind) {
    case RESOURCE_COMMAND: *failure = 0; return "fr_os_command_free";
    case RESOURCE_MUTEX: *failure = -1; return "fr_threading_mutex_destroy";
    default: return NULL;
    }
}

const ForgeStdFn *forge_builtin_print(ForgeStr name) {
    for (size_t i = 0; i < BUILTIN_PRINT_COUNT; ++i)
        if (forge_str_eq(IO_FNS[i].fr_name, name)) return &IO_FNS[i];
    return NULL;
}

const ForgeModule *forge_std_module(ForgeStr name) {
    for (size_t i = 0; i < sizeof(MODULES) / sizeof(MODULES[0]); i++) {
        if (forge_str_eq(MODULES[i].name, name)) return &MODULES[i];
    }
    return NULL;
}

static const ForgeStdFn **std_slot(ForgeStdLookup *lookup, ForgeStr name) {
    size_t hash = (name.len * 33 + (unsigned char)name.data[0]) * 33 +
                  (unsigned char)name.data[name.len - 1];
    size_t i = hash & lookup->mask;
    while (lookup->slots[i] && !forge_str_eq(lookup->slots[i]->fr_name, name))
        i = (i + 1) & lookup->mask;
    return &lookup->slots[i];
}

void forge_std_lookup_init(ForgeStdLookup *lookup, const ForgeStr *imports, size_t import_count) {
    *lookup = (ForgeStdLookup){ .imports = imports, .import_count = import_count };
}

/* Open addressing at load factor <= 1/2. Inserting in import order and
 * skipping present names reproduces the linear scan's first match. */
static void std_lookup_build(ForgeStdLookup *lookup) {
    lookup->built = true;
    enum { MODULE_COUNT = sizeof(MODULES) / sizeof(*MODULES) };
    const ForgeModule *ordered[MODULE_COUNT];
    bool included[MODULE_COUNT] = {false};
    size_t total = 0, count = 0;
    for (size_t i = 0; i < lookup->import_count; ++i) {
        const ForgeModule *mod = forge_std_module(lookup->imports[i]);
        if (!mod || included[mod - MODULES]) continue;
        included[mod - MODULES] = true;
        ordered[count++] = mod;
        total += mod->fn_count;
    }
    if (!total) return;
    size_t capacity = 16;
    while (capacity < total * 2) capacity *= 2;
    lookup->slots = forge_calloc_array(capacity, sizeof(*lookup->slots));
    lookup->mask = capacity - 1;
    for (size_t i = 0; i < count; ++i) {
        const ForgeModule *mod = ordered[i];
        for (size_t j = 0; j < mod->fn_count; ++j) {
            const ForgeStdFn *fn = &mod->fns[j];
            const ForgeStdFn **slot = std_slot(lookup, fn->fr_name);
            if (!*slot) *slot = fn;
        }
    }
}

const ForgeStdFn *forge_std_lookup(ForgeStdLookup *lookup, ForgeStr name) {
    if (!name.len || !lookup->import_count) return NULL;
    enum { PROBE_BUDGET = 128 };
    if (lookup->probes < PROBE_BUDGET) {
        for (size_t i = 0; i < lookup->import_count; i++) {
            const ForgeModule *mod = forge_std_module(lookup->imports[i]);
            size_t count = mod ? mod->fn_count : 0;
            size_t j = 0;
            while (j < count && !forge_str_eq(mod->fns[j].fr_name, name)) j++;
            if (lookup->probes < PROBE_BUDGET) lookup->probes += 1 + j + (j < count);
            if (j < count) return &mod->fns[j];
        }
        return NULL;
    }
    if (!lookup->built) std_lookup_build(lookup);
    return lookup->slots ? *std_slot(lookup, name) : NULL;
}

const char *forge_std_lookup_c_name(ForgeStdLookup *lookup, ForgeStr name) {
    const ForgeStdFn *fn = forge_std_lookup(lookup, name);
    return fn ? fn->c_name : NULL;
}

void forge_std_lookup_free(ForgeStdLookup *lookup) {
    free(lookup->slots);
    *lookup = (ForgeStdLookup){0};
}

const char *forge_std_header(ForgeStr module) {
    const ForgeModule *mod = forge_std_module(module);
    return mod ? mod->header : NULL;
}

int forge_import_is_stdlib(ForgeStr name) {
    return forge_std_module(name) != NULL;
}

/* FNV-1a over the mangled-name components. Used to keep long symbols unique
 * when the caller's buffer cannot hold the whole mangled form: without it two
 * names sharing a long prefix truncate to the very same C identifier, and a
 * call silently binds to the wrong function. */
static uint64_t mangle_hash_bytes(uint64_t h, const char *p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* Hash suffix: '_' + 16 hex digits + NUL. */
#define FORGE_MANGLE_SUFFIX_LEN 18

static void forge_mangle_into(char *out, size_t cap, const char *prefix,
                              ForgeStr a, ForgeStr b) {
    if (!out || cap == 0) return;
    int n = snprintf(out, cap, "%s%.*s_%.*s", prefix,
                     (int)a.len, a.data, (int)b.len, b.data);
    if (n < 0) forge_die("symbol mangling failed");
    if ((size_t)n < cap) return;

    /* snprintf truncated. Replace the tail with a hash of the full name so
     * distinct sources always produce distinct symbols. */
    if (cap < FORGE_MANGLE_SUFFIX_LEN + 4)
        forge_die("symbol buffer too small for mangled name");
    uint64_t h = 1469598103934665603ULL;
    h = mangle_hash_bytes(h, prefix, strlen(prefix));
    h = mangle_hash_bytes(h, a.data, a.len);
    h = mangle_hash_bytes(h, "_", 1);
    h = mangle_hash_bytes(h, b.data, b.len);
    snprintf(out + cap - FORGE_MANGLE_SUFFIX_LEN, FORGE_MANGLE_SUFFIX_LEN,
             "_%016llx", (unsigned long long)h);
}

void forge_lib_mangle(char *out, size_t cap, ForgeStr lib, ForgeStr fn) {
    forge_mangle_into(out, cap, "frlib_", lib, fn);
}

void forge_emit_module_symbol(FILE *out, ForgeStr mod, ForgeStr fn) {
    /* Only alphanumeric modules can share the legacy underscore separator
     * unambiguously. Encode other path basenames in a disjoint namespace. */
    size_t i = 0;
    while (i < mod.len) {
        unsigned char c = (unsigned char)mod.data[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')))
            break;
        ++i;
    }
    if (i == mod.len) {
        fputs("frmod_", out);
        fwrite(mod.data, 1, mod.len, out);
    } else {
        static const char digits[] = "0123456789abcdef";
        fputs("frmodx_", out);
        for (i = 0; i < mod.len; ++i) {
            unsigned char c = (unsigned char)mod.data[i];
            fputc(digits[c >> 4], out);
            fputc(digits[c & 15], out);
        }
    }
    fputc('_', out);
    fwrite(fn.data, 1, fn.len, out);
}

int forge_import_is_file_module(Program *prog, ForgeStr name) {
    for (size_t i = 0; i < prog->module_count; i++) {
        if (forge_str_eq(prog->modules[i].name, name)) return 1;
    }
    return 0;
}
