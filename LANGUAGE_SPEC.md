# Forge language specification — current preview

This is an implementation-oriented preview specification, not a stability or memory-safety guarantee. Source files use .fg and statements generally end with semicolons. The strategy document's fn main(), spawn blocks, range loops and simplified CLI examples describe possible future UX, not the current syntax.

## First program

~~~forge
fn square(value: int): int {
    return value * value;
}
native main {
    println("Hello, Forge!");
    println(square(12));
    return 0;
}
~~~

Compile with forge main.fg -o hello; execute ./hello. Native compilation emits C internally and invokes a C compiler. --emit-c preserves C; --emit-js -o main.js selects experimental JavaScript output.

## Declarations and control flow

Functions use fn name(argument: type): return_type. The compiler supports top-level functions, recursion and forward declarations. Bindings use let name: type = expression; constants use const NAME = expression;. Supported runtime values include int, float, bool and string, with additional composite declarations in the native compiler.

Control flow includes if / else, while, C-style for, return, break, continue and integer match with a wildcard _ arm. Pipe syntax value |> function() passes value as the first argument. Check examples/ for authoritative executable examples.

int is a signed 64-bit integer in native output. Native signed overflow follows the generated C/toolchain behavior and must not be treated as a safety guarantee. JavaScript output uses BigInt and explicit 64-bit wrapping; division guards are implemented in its runtime. Do not assume identical overflow behavior between backends.

## Modules and libraries

import strings; exposes standard string functions such as str_len and str_concat. Source modules can define exports; library declarations generate native libraries. -I supplies source import paths and -l selects archives. Standard module names and available functions are listed in README.md.

## Processes and coroutines

~~~forge
process main {
    coroutine worker(id: int) {
        println("start", id);
        yield;
        println("done", id);
    }
    spawn worker(1);
    spawn worker(2);
}
~~~

A process owns local state and coroutine execution. Processes execute on a multithreaded scheduler; coroutines yield cooperatively. send / recv provide mailbox operations. await waits for descriptor readiness from a coroutine. Scheduling order is not an API promise. Blocking native operations can block workers.

In native process code, `process_self()` returns the running process's mailbox
handle. `process_id(echo)` resolves the declaration named `echo`, including a
process declared later in the same program. The scheduler owns both handles.
For example, the following program prints `42`. The request carries the
sender's return address as its integer message value.

~~~forge
process main {
    coroutine inbox() { let answer:int = recv(); println(answer); }
    spawn inbox();
    send process_id(echo), ReplyTo, process_self();
}
process echo {
    coroutine inbox() { let reply_to:int = recv(); send reply_to, Answer, 42; }
    spawn inbox();
}
~~~

`recv()` consumes the next FIFO message and produces its integer value.
`recv_string()` consumes the next message as a string. It copies a valid
NUL-terminated mailbox payload into the receiving coroutine's arena and frees
the mailbox allocation. The string remains valid until that arena resets or the
process is destroyed. A scalar or malformed payload ends the receiving coroutine
with an error. Both receive operations use the same FIFO.
A coroutine waiting for a message gives its worker to other runnable tasks,
including when the receive appears inside an expression or a loop condition.
The native state machine preserves lexical bindings across suspension inside
`for`, `while`, and `match`. Locals declared after the last possible
suspension can use automatic storage. Scalar locals in a block that ends
before a suspension can also stay on the worker stack. A suspension in one
match arm does not keep another arm's scalar locals alive. A coroutine with
no persistent fields or pending descriptor requests zero bytes of application
state from the runtime. Leading local initializers run at spawn time until
an initializer needs to receive from the mailbox. A spawned
coroutine evaluates its return expression once and discards its value.

Before publishing a spawned coroutine, stage0 snapshots dynamic string
parameters, eager string locals, and string fields in their declared by-value
structs, including nested structs, into storage owned by its frame. A later
arena reset by the parent therefore cannot change the child's strings.
Fields pointing at the same source string share one snapshot. A frame with
only statically known string literals can use those literals directly.
Integer handles, opaque native aggregates and raw pointers still follow the
underlying API's lifetime. Local runtime overrides must support the pinned
`fr_coro_spawn` contract that adopts a nonempty state allocation without
relocating it. The generated frame contains pointers into that allocation.

The local runtime also supports `on receive(value:int) { ... }` inside a
process. A handler dispatches queued messages in FIFO order, one callback at
a time for that process. An empty handler mailbox allows the scheduler to
finish when all other work is done. A handler can send replies and spawn
coroutines. A string handler borrows the incoming payload for the duration of
the callback. A spawned child's string snapshot survives the callback's return.
Explicit receivers in the same process compete for that mailbox.

This form requires an SDK whose `forge_runtime.h` defines
`FR_HAS_MESSAGE_HANDLERS`. The current dependency pin predates that API.

## Ownership

`own let payload: string = value;` creates a consumable string binding.
`own let next = move payload;` transfers the existing string pointer to
`next` and clears `payload`. This local transfer allocates no storage.
Existing aliases still refer to the original bytes and depend on the lifetime
of their backing storage. The source must be a named, initialized owned string.

Native stage0 also supports a whole-record local move with an explicit
destination type, for example `own let next: Packet = move packet;`.
`Packet` must be a declared by-value struct composed of `int`, `bool`,
`float`, `string`, or previously defined eligible structs. A fresh binding
can be initialized from any ordinary value of the exact known record type.
A move copies the record fields, clears the old slot, and makes the source
unavailable until assigned another record of that type. It has no allocation
or destructor. Legacy by-value structs and C signatures keep their existing ABI.

Owned records support nested leaf reads such as `next.header.text`. A string
field read aliases its existing bytes. A numeric field read copies its scalar
value, including any legacy handle bits. Neither operation changes resource
cleanup responsibility. A subrecord can be projected further, while extracting
it as a standalone value or moving an individual field is rejected. Passing,
spawning with, returning, or storing a whole owned record would implicitly copy
it and is rejected. The local declaration move is the supported consuming
operation. Raw pointer fields, opaque record layouts, and mailbox record moves
are outside this subset.

`send target, Tag, move payload;` copies the string into a
mailbox-owned allocation and clears the source binding, including when delivery
is rejected. An owned binding can be assigned a fresh
string before its next read or send.

`borrow let text = payload;` binds a read-only string alias to an initialized
owned string or another checked alias. Multiple aliases may coexist. Each loan
ends at the closing brace of its declaring scope, or at the end of a `for`
whose initializer declares it. During the loan the checker rejects overwriting
or moving the owner, assigning to the alias, and returning or storing either
string through a different binding.

```forge
own let message = "hello";
{ borrow let text = message; println(text); }
own let next = move message;
```

Both strings support indexing, `println`, and non-retaining print operations
resolved from `io`. With
`import strings;`, `str_len`, `str_char_at`, `str_eq`, and `str_contains`
can read them. A scalar result can leave the scope. Calls to user functions,
externs and other SDK operations are rejected while a loan is in scope,
including calls that take no borrowed argument. Their effects could invalidate
the backing bytes. A checked loan also cannot cross `yield`, `await`, `recv`,
or `spawn`. These rules require the source bytes to be valid when borrowed.
External storage and legacy aliases still obey their original lifetime rules.
`own let a = b;` without an explicit move retains the legacy aliasing
behavior for ordinary strings. Creating that alias from a checked owner or
view during a loan is rejected. Earlier aliases keep their original backing.

Stage0 checks availability across branch and match joins, loop back edges,
`break`, and `continue`. A `for` loop runs its step on `continue` and skips it
on `break`. Unconditional `return` ends the path. The JavaScript backend supports
local owned strings, declaration moves, and lexical shared loans. Mailbox sends
require the native runtime. General move expressions, mutable references,
interprocedural lifetime inference, and automatic destruction of arbitrary resources
remain outside this model.

## Browser subset

Supported: functions, enums, source modules, native main, basic control flow and supported standard builtins. Unsupported: processes, coroutines, structs and native archive linking. Externs require a ForgeNative bridge. String length/index are UTF-8 bytes; slices must stay on UTF-8 boundaries.

The website Playground supplies a single source file and built-in JS APIs only. It does not supply arbitrary modules, networking or filesystem bridges.

## Self-hosted subset

bootstrap/compiler.fg supports integer/boolean/string/void functions, typed initialized bindings, integer match, loops, standalone blocks and selected io/strings/fs/os builtins. Boolean values use stage0's C int representation; true/false become 1/0, and logical operators retain short-circuit evaluation. println accepts string variables, function results, constants and multiple arguments; arguments are evaluated once from left to right without inserted separators. It accepts native main and sequential process main. Unsupported modules, coroutines, floats, arrays and malformed delimiters are rejected. See docs/compiler-and-selfhosting.md for exact commands and boundaries.

## Compatibility

This preview may change syntax, ABI and module APIs. Pin exact module versions and Git commits in forge.lock. A grammar/type-system stabilization RFC is a roadmap task; the parser and regression examples are authoritative when prose is incomplete.
