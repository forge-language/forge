"""Compile emitted C with sanitizers and exercise real owned mailbox payloads."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

parser = argparse.ArgumentParser()
for name in ('forge', 'root', 'lib-dir', 'cc'):
    parser.add_argument('--' + name, required=True)
config, remaining = parser.parse_known_args()
sys.argv = [sys.argv[0], *remaining]

BRIDGE = r'''
#include "forge_runtime.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef TRACE_COMMANDS
#include <stdio.h>
static int64_t tokens[16];
static int count;
int64_t __real_fr_os_command(const char *);
void __real_fr_os_command_free(int64_t);
int64_t __wrap_fr_os_command(const char *name) {
    return tokens[++count] = __real_fr_os_command(name);
}
void __wrap_fr_os_command_free(int64_t token) {
    if (!token) abort();
    for (int i = count; i; --i) {
        if (tokens[i] != token) continue;
        tokens[i] = 0;
        printf("drop %d\n", i);
        __real_fr_os_command_free(token);
        return;
    }
    abort();
}
#endif
int64_t same_address(const char *a, const char *b) { return a == b; }
typedef struct { const char *text; int64_t tag; } TextItem;
typedef struct { TextItem left, right; } TextPair;
TextPair make_pair(const char *a, const char *b) {
    return (TextPair){{a, 11}, {b, 22}};
}
int64_t deliver_bytes(int64_t handle, int64_t terminated) {
    char *bytes = malloc(4);
    if (!bytes) abort();
    memcpy(bytes, terminated ? "abc" : "abcd", 4);
    return fr_send_handle(handle, 7, 0, bytes, 4);
}
#ifdef FAIL_RECV_ALLOCATION
void *__wrap_fr_arena_alloc(fr_arena_t *arena, size_t bytes, size_t align) {
    (void)arena; (void)bytes; (void)align;
    return NULL;
}
#endif
int64_t receiver(void) {
    return fr_process_handle(fr_process_create("ownership-test"));
}
int64_t verify_receiver(int64_t handle, const char *expected) {
    fr_process_t *process = fr_process_pin(handle);
    if (!process) return 1;
    fr_msg_t message = {0};
    int result = fr_try_recv(process, &message) && message.owns_payload &&
        message.payload && message.payload_size == strlen(expected) + 1 &&
        strcmp(message.payload, expected) == 0;
    if (message.owns_payload) free(message.payload);
    fr_process_unpin(handle);
    fr_process_destroy(process);
    return result ? 0 : 1;
}
'''


class OwnershipExecutionTests(unittest.TestCase):
    def run_source(self, source, expected='', expected_diagnostic=None, flags=(), binary_header=None):
        with tempfile.TemporaryDirectory() as directory:
            work = Path(directory)
            fg, emitted, bridge, binary = [work / name for name in
                                          ('test.fg', 'test.c', 'bridge.c', 'test')]
            fg.write_text(source)
            extra = []
            if binary_header:
                (work / 'indexapi.h').write_text(binary_header)
                (work / 'libforge_indexapi.a').write_bytes(b'!<arch>\n')
                (work / 'indexapi.fgsig').write_text('text s\nmutable s\nwords p\naddress p\nposition i\ncalls i\n')
                extra = ['--lib-dir', str(work)]
            result = subprocess.run([config.forge, str(fg), '--emit-c', '-o', str(emitted), *extra],
                                    text=True, capture_output=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            bridge.write_text(BRIDGE)
            # Instrument the generated boundary and bridge; runtime has its own
            # complete sanitizer suite. Intercepted free catches the old crash.
            link_flags = ['-fno-pie', '-no-pie'] if sys.platform.startswith('linux') else []
            result = subprocess.run([
                config.cc, '-O1', '-g', '-fsanitize=address,undefined',
                '-fno-omit-frame-pointer', *link_flags, *flags,
                '-Werror=incompatible-pointer-types', '-I', str(Path(config.root) / 'include'),
                str(emitted), str(bridge), '-L', config.lib_dir,
                '-lforge_std', '-lforge_runtime', '-lpthread', '-lm', '-o', str(binary)
            ], text=True, capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                       UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
            result = subprocess.run([str(binary)], env=env, text=True,
                                    capture_output=True, timeout=20)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, expected)
            if expected_diagnostic:
                self.assertIn(expected_diagnostic, result.stderr)

    @unittest.skipUnless(sys.platform.startswith('linux'), 'GNU linker wrapping')
    def test_resource_cleanup(self):
        cases = {
            'scope': ('{own let a=os_command("a");own let b=move a;own let c=os_command("c");}', [2, 1]),
            'early_return': ('own let a=os_command("a");{own let a=os_command("b");return 1-os_command_arg(a,"x");}', [2, 1]),
            'assignment': ('own let a=os_command("a");own let b=os_command("b");a=os_command("c");', [1, 2, 3]),
            'allocation_failure': ('own let a=os_command("");if(a!=0){return 1;}a=os_command("ok");', [2]),
            'explicit': ('own let a=os_command("a");os_command_free(a);', [1]),
            'loop': ('for(let i:int=0;i<2;i=i+1){own let a=os_command("a");if(i){break;}continue;}', [1, 2]),
        }
        for event, (body, order) in cases.items():
            with self.subTest(event=event):
                self.run_source('import os;native main{' + body + '}',
                                ''.join(f'drop {i}\n' for i in order),
                                flags=['-DTRACE_COMMANDS', '-Wl,--wrap=fr_os_command,--wrap=fr_os_command_free'])

    def test_resource_rejections(self):
        cases = {
            'scope': ('{own let b=move a;}println(a);', 'moved'),
            'early_return': ('os_command_free(a);return a;', 'released'),
            'assignment': ('a=0;', 'resource'),
            'allocation_failure': ('if(a==0){os_command_free(a);}', 'unowned'),
            'double_release': ('os_command_free(a);os_command_free(a);', 'released'),
            'join': ('if(a){os_command_free(a);}println(a);', 'released'),
            'loop': ('while(1){os_command_free(a);}', 'released'),
        }
        with tempfile.TemporaryDirectory() as directory:
            fg = Path(directory) / 'test.fg'
            for event, (body, diagnostic) in cases.items():
                fg.write_text('import os;native main{own let a:int=os_command("");' + body + '}')
                for mode in ('--emit-c', '--emit-js'):
                    with self.subTest(event=event, mode=mode):
                        result = subprocess.run([config.forge, str(fg), mode, '-o', str(fg.with_suffix('.out'))],
                                                text=True, capture_output=True, timeout=20)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn(diagnostic, result.stderr)

    def test_string_index_uses_resolved_field_and_function_types(self):
        self.run_source('''const TEXT="global";
struct TextItem {text:string;tag:int;}
struct TextPair {left:TextItem;right:TextItem;}
extern fn make_pair(a:string,b:string):TextPair;
fn first():int{return later()[1];}
fn later():string{return "forward";}
native main{
    let plain:TextPair=make_pair("AZ","y");
    own let p:TextPair=plain;
    println(p.left.text[1],plain.right.text[0],first());
    println(make_pair("x","").right.text[0],p.left.text[-1],p.left.text[2]);
    println(TEXT[0]);{let TEXT:string="local";println(TEXT[0]);}
}''', '90121111\n-1-1-1\n103\n108\n')

    def test_binary_header_selects_byte_or_legacy_word_index_once(self):
        header = '''#include <stdint.h>
static int calls;
static int64_t words[] = {11, 37};
static char mutable[] = "AB";
static inline const char *frlib_indexapi_text(void) { ++calls; return "YZ"; }
static inline char *frlib_indexapi_mutable(void) { ++calls; return mutable; }
static inline void *frlib_indexapi_words(void) { ++calls; return words; }
static inline intptr_t frlib_indexapi_address(void) { ++calls; return (intptr_t)words; }
static inline int64_t frlib_indexapi_position(void) { ++calls; return 1; }
static inline int64_t frlib_indexapi_calls(void) { return calls; }
'''
        self.run_source('''import indexapi;native main{
    println(indexapi.text()[indexapi.position()]);println(indexapi.mutable()[2]);
    println(indexapi.words()[1]);println(indexapi.address()[0]);println(indexapi.calls());
}''', '90\n-1\n37\n11\n5\n', binary_header=header)

    def test_received_payload_lifetime(self):
        source = '''extern fn deliver_bytes(p:int,terminated:int):int;
            process main {coroutine read_bytes(){println(recv_string());}
                deliver_bytes(process_self(),TERMINATED);spawn read_bytes();}'''
        self.run_source(source.replace('TERMINATED', '0'),
                        expected_diagnostic='recv_string expected a string message')
        self.run_source(source.replace('TERMINATED', '1'), 'abc\n')
        if sys.platform.startswith('linux'):
            self.run_source(source.replace('TERMINATED', '1'),
                            expected_diagnostic='recv_string out of memory',
                            flags=['-DFAIL_RECV_ALLOCATION', '-Wl,--wrap=fr_arena_alloc'])

    def test_rejected_literal_and_arena_payloads(self):
        self.run_source('''import strings;
native main {
    let i: int = 0;
    while (i < 1000) {
        own let literal: string = "literal";
        send 0, Drop, move literal;
        own let arena: string = str_concat("arena", " payload");
        send 0, Drop, move arena;
        i = i + 1;
    }
    return 0;
}''')

    def test_local_move_preserves_storage_and_transfers_send_capability(self):
        self.run_source('''import strings;
extern fn same_address(a:string,b:string):int;
extern fn receiver():int;
extern fn verify_receiver(handle:int,expected:string):int;
native main{
    own let payload = str_concat("arena", " text");
    let alias:string = payload;
    {
        own let payload = move(payload);
        own let forwarded = move payload;
        if(!bool(same_address(alias, forwarded))){return 1;}
        let dest:int=receiver();
        send dest,Text,move forwarded;
        if(verify_receiver(dest,alias)!=0){return 2;}
    }
    payload = "again";
    println(alias); println(payload);
    return 0;
}''', 'arena text\nagain\n')

    def test_coroutine_moves_before_and_after_suspension(self):
        self.run_source('''process main{coroutine task(){
            own let s="first";own let head=move s;
            yield;
            {own let head=move head;println(head);send 0,Drop,move head;}
            s="again";own let tail=move s;println(tail);
        }spawn task();}''', 'first\nagain\n')

    def test_spawn_snapshots_strings_before_parent_reuses_arena(self):
        params = ','.join(f's{i}:string' for i in range(10))
        args = ','.join(['original'] * 10)
        self.run_source('''import strings;
extern fn same_address(a:string,b:string):int;
process main {
    coroutine reader(''' + params + ''') {
        let full:string=str_concat(s0,"!");
        yield;
        println(s9); println(full); println(same_address(s0,s9));
    }
    let original:string=str_concat("before"," reset");
    spawn reader(''' + args + ''');
    str_reset_arena();
    println(str_concat("replacement"," bytes that overwrite the captured strings"));
}''', 'replacement bytes that overwrite the captured strings\nbefore reset\nbefore reset!\n1\n')

    def test_nested_string_fields_snapshot_with_scalar_captures(self):
        self.run_source('''import strings;
struct TextItem { text:string;tag:int; }
struct TextPair { left:TextItem;right:TextItem; }
extern fn make_pair(a:string,b:string):TextPair;
extern fn same_address(a:string,b:string):int;
process main {
    coroutine reader(p:TextPair, alias:string) {
        let local:TextPair=make_pair(p.right.text,p.left.text);
        yield;
        println(p.left.text,p.right.text,local.left.text,local.right.text);
        println(p.left.tag,p.right.tag);
        println(same_address(alias,p.left.text),same_address(local.left.text,p.right.text));
    }
    let a:string=str_concat("a","a");
    let b:string=str_concat("b","b");
    spawn reader(make_pair(a,b),a);
    str_reset_arena();
    println(str_concat("overwriting"," parent arena"));
}''', 'overwriting parent arena\naabbbbaa\n1122\n11\n')

    def test_declared_record_moves_preserve_fields_and_reinitialize(self):
        records = '''struct TextItem {text:string;tag:int;}
struct TextPair {left:TextItem;right:TextItem;}
extern fn make_pair(a:string,b:string):TextPair;
'''
        self.run_source(records + '''fn show(flag:int):void{
    own let p:TextPair=make_pair("a","b");
    let alias:string=p.left.text;
    if(flag){own let p:TextPair=move p;println(p.left.text,p.right.tag);}
    p=make_pair("c","d");
    for(let i:int=0;i<2;i=i+1){
        own let next:TextPair=move p;println(next.right.text);p=make_pair("e","f");
    }
    own let TextPair:TextPair=move p;
    {own let TextPair:TextPair=move TextPair;println(alias,TextPair.left.tag);}
}
native main{show(1);}''', 'a22\nd\nf\na11\n')
        self.run_source(records + '''process main{coroutine worker(arg:TextPair){
    own let p:TextPair=arg;own let eager:TextPair=move p;yield;
    {own let eager:TextPair=move eager;println(eager.left.text,eager.right.text);}
    p=make_pair("c","d");own let late:TextPair=move p;println(late.left.text);
}spawn worker(make_pair("a","b"));}''', 'ab\nc\n')

    def test_receiver_owns_independent_payload(self):
        self.run_source('''import strings;
extern fn receiver(): int;
extern fn verify_receiver(handle: int, expected: string): int;
native main {
    let destination: int = receiver();
    own let literal: string = "literal";
    send destination, Text, move literal;
    if (verify_receiver(destination, "literal") != 0) { return 1; }
    let second: int = receiver();
    own let arena: string = str_concat("arena", " payload");
    let alias: string = arena;
    send second, Text, move arena;
    if (verify_receiver(second, "arena payload") != 0) { return 2; }
    println(alias);
    return 0;
}''', 'arena payload\n')

    def test_suspended_coroutine_transfer(self):
        padding = ''.join(f'let p{i}:int=seed+{i};' for i in range(80))
        self.run_source('''process main {
    coroutine sender() {
        own let payload: string = "suspended";
        let seed:int=7;''' + padding + '''
        yield;
        send 0, Drop, move payload;
        println("sent");
    }
    spawn sender();
}''', 'sent\n')

    def test_shared_borrows_release_at_their_lexical_boundary(self):
        self.run_source('''import strings;
fn borrow(x:int):int{return x+1;}
native main{
    own let s=str_concat("hel","lo");
    own let independent=s;
    {
        borrow let v=s;
        borrow let again=s;
        {borrow let v=v;println(str_len(v),str_char_at(again,1));}
        {own let s="inner";s="shadow";println(s);}
        println(v);
    }
    s="for";
    for(borrow let s=s;str_len(s)>0;){println(s);break;}
    own let next=move s;println(next);println(borrow(2));println(independent);
}''', '5101\nshadow\nhello\nfor\nfor\n3\nhello\n')

    def test_promoted_scope_restores_owned_outer_binding(self):
        padding = ''.join(f'let p{i}:int=seed+{i};' for i in range(80))
        self.run_source('native main{own let payload:string="outer";let seed:int=7;' + padding + '''
{own let payload:string="inner";send 0,Drop,move payload;}
println(payload);send 0,Drop,move payload;
payload="again";println(payload);send 0,Drop,move payload;return 0;}
''', 'outer\nagain\n')


if __name__ == '__main__':
    unittest.main()
