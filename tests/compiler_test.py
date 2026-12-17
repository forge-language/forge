"""Exercise the public compiler CLI and execute the generated native programs."""
import argparse
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import unittest

parser = argparse.ArgumentParser()
parser.add_argument('--forge', required=True)
parser.add_argument('--root', required=True)
parser.add_argument('--lib-dir', required=True)
parser.add_argument('--cc', required=True)
config, remaining = parser.parse_known_args()
sys.argv = [sys.argv[0], *remaining]


class CompilerRegressionTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform == 'linux', 'requires GNU linker wrapping')
    def test_generated_process_construction_failures_release_owned_resources(self):
        import resource
        import signal
        wrapper = Path(self.temp.name) / 'cc-factory-faults'
        stub = Path(__file__).with_name('factory_faults.c').resolve()
        symbols = ('fr_scheduler_create', 'fr_process_create', 'fr_supervisor_create',
                   'fr_scheduler_destroy', 'fr_coro_spawn', 'calloc', 'free')
        flags = [f'-Wl,--wrap={name}' for name in symbols]
        wrapper.write_text('#!/usr/bin/env python3\nimport os, sys\n'
                           f'cc = {config.cc!r}\n'
                           f'extra = [] if "-c" in sys.argv else [{str(stub)!r}, "-I", {str(Path(config.root) / "include")!r}, *{flags!r}]\n'
                           'os.execv(cc, [cc, *extra, *sys.argv[1:]])\n')
        wrapper.chmod(0o755)
        binary = self.compile_program('''
            process helper {}
            process main { coroutine task(n:int) { println(n); } spawn task(7); }
            supervisor app { restart: all; helper; main; }
        ''', str(wrapper))

        def no_core():
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

        for mode, destroys in (('none', 1), ('scheduler', 0),
                               ('process', 1), ('supervisor', 1), ('coroutine', 0),
                               ('coroutine-real', 0)):
            with self.subTest(mode=mode):
                result = subprocess.run([str(binary)], text=True, capture_output=True,
                                        timeout=10, env={**os.environ, 'FORGE_TEST_FAIL': mode},
                                        preexec_fn=no_core)
                coro_failure = mode.startswith('coroutine')
                expected = -signal.SIGABRT if coro_failure else int(mode != 'none')
                self.assertEqual(result.returncode, expected, result.stderr)
                self.assertEqual(result.stdout, '7\n' if mode == 'none' else '')
                if coro_failure:
                    self.assertIn('forge: cannot create coroutine', result.stderr)
                    self.assertEqual(result.stderr.count('factory: rejected state freed'), 1)
                    if mode == 'coroutine-real':
                        self.assertIn('factory: coroutine allocation failed', result.stderr)
                else:
                    self.assertIn(f'factory: live=0 destroys={destroys}', result.stderr)
                    if mode != 'none':
                        self.assertIn(f'forge: cannot create {mode}', result.stderr)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.source = Path(self.temp.name) / 'test.fg'

    def invoke(self, *args):
        return subprocess.run([config.forge, *map(str, args)], text=True,
                              capture_output=True, timeout=20)

    def test_excessive_statement_nesting_has_controlled_diagnostic(self):
        # A bounded input exceeds the parser's guard by only a small margin;
        # exercise both block and else-if recursion without a giant payload.
        for source in ('native main {' + '{' * 600 + '}' * 600 + '}',
                       'native main {' + 'if(0){}else ' * 600 + '{} }'):
            with self.subTest(source_prefix=source[:40]):
                self.source.write_text(source)
                result = self.invoke(self.source, '--check')
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn('statement nesting too deep', result.stderr)

    def compile_program(self, source, cc=config.cc):
        self.source.write_text(source)
        binary = Path(self.temp.name) / 'test'
        result = self.invoke(self.source, '-o', binary, '--cc', cc,
                             '--forge-root', config.root, '--lib-dir', config.lib_dir)
        self.assertEqual(result.returncode, 0, result.stderr)
        return binary

    def test_match_return_arms_evaluate_once_and_keep_first_duplicate(self):
        self.run_program('''fn observe(n:int):int { println(n); return n; }
            fn ordered(n:int):int {
                match observe(n) { 0001 => { return 7; } 9223372036854775807 => return 8; }
                return 11;
            }
            fn duplicate(n:int):int { match n { 02 => return 4; 2 => return 5; _ => return 6; } }
            native main {
                println(ordered(9223372036854775807));
                println(ordered(-1));
                println(duplicate(2));
            }''', '9223372036854775807\n8\n-1\n11\n4\n')

    def test_pipe_chains_bare_and_parenthesized_calls(self):
        self.run_program(
            'fn twice(n: int): int { return n * 2; }\n'
            'fn add(a: int, b: int): int { return a + b; }\n'
            'native main { println(3 |> twice |> add(4) |> twice); }',
            '20\n')

    def test_string_reads_observe_native_mutation_and_header_overrides(self):
        source = '''import strings;
            extern fn text():string; extern fn shorten():int;
            native main {
                let s:string=text();let i:int=0;let sum:int=0;
                println(s[3]);println(str_char_at(s,7));println(s[8]);
                while(i<str_len(s)){sum=sum+s[i];if(i==0){shorten();}i=i+1;}
                println(sum);println(str_char_at(s,1));println(s[-1]);println(s[7]);
            }'''
        bridge = Path(self.temp.name) / 'read_bridge.h'
        wrapper = Path(self.temp.name) / 'cc-read-bridge'
        wrapper.write_text('#!/usr/bin/env python3\nimport os,sys\n'
                           f'cc={config.cc!r}\n'
                           f'os.execv(cc,[cc,"-include",{str(bridge)!r},*sys.argv[1:]])\n')
        wrapper.chmod(0o755)
        declarations = '''#include "forge/string.h"
            static char buffer[]="abcdefg\\377";
            const char *text(void){return buffer;}
            int64_t shorten(void){buffer[1]=0;return 0;}
        '''
        for overrides, expected in [
            ('', '100\n255\n-1\n97\n-1\n-1\n-1\n'),
            ('#define fr_str_len(s) 1\n#define fr_str_char_at(s,i) (10+(i))\n',
             '13\n17\n18\n10\n11\n9\n17\n'),
        ]:
            with self.subTest(overrides=bool(overrides)):
                bridge.write_text(declarations + overrides)
                binary = self.compile_program(source, str(wrapper))
                result = subprocess.run([binary], text=True, capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, expected)

    def test_append_loop_lowering_builds_with_abi_only_string_header(self):
        wrapper = Path(self.temp.name) / 'cc-no-inline'
        wrapper.write_text(
            '#!/usr/bin/env python3\n'
            'import os, sys\n'
            f'cc = {config.cc!r}\n'
            'os.execv(cc, [cc, "-DFORGE_STRING_NO_INLINE", *sys.argv[1:]])\n')
        wrapper.chmod(0o755)
        binary = self.compile_program('''import strings;
            native main {
                let text: string = "";
                let i: int = 0;
                while (i < 3) { text = str_append(text, 65 + i); i = i + 1; }
                println(text);
            }''', str(wrapper))
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, 'ABC\n')

    def test_view_index_bounds_elided_only_for_guarded_zero_based_loop(self):
        optimized = '''import strings;
fn weighted(view:int):int {
    let n:int=str_view_len(view); let i:int=0; let sum:int=0;
    while(i<n){sum=sum+str_view_at(view,i);i=i+1;}
    return sum;
}
native main {let view:int=str_view("ABC");println(weighted(view));return 0;}'''
        self.source.write_text(optimized)
        generated_c = Path(self.temp.name) / 'optimized.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())
        self.assertIn('fr_handle_pin(view, FR_HANDLE_VIEW)', generated_c.read_text())
        self.assertIn('fr_handle_unpin(view)', generated_c.read_text())
        self.run_program(optimized, '198\n')
        unknown = optimized.replace('fn weighted', 'fn effect():int{str_reset_arena();return 0;} fn weighted').replace(
            'sum=sum+str_view_at', 'effect();sum=sum+str_view_at')
        self.source.write_text(unknown)
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())

        non_tail_increment = optimized.replace(
            'while(i<n){sum=sum+str_view_at(view,i);i=i+1;}',
            'while(i<n){sum=sum+str_view_at(view,i);i=i+1;sum=sum+1;}')
        self.source.write_text(non_tail_increment)
        generated_c = Path(self.temp.name) / 'non-tail-increment.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())
        self.run_program(non_tail_increment, '201\n')

        access_after_increment = optimized.replace(
            'while(i<n){sum=sum+str_view_at(view,i);i=i+1;}',
            'while(i<n){i=i+1;sum=sum+str_view_at(view,i);}')
        self.source.write_text(access_after_increment)
        generated_c = Path(self.temp.name) / 'access-after-increment.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_str_view_at(view,i)', generated_c.read_text())
        self.assertNotIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())

        negative_start = '''import strings;
fn weighted(view:int):int {
    let n:int=str_view_len(view); let i:int=-1; let sum:int=0;
    while(i<n){sum=sum+str_view_at(view,i);i=i+1;}
    return sum;
}
native main {let view:int=str_view("ABC");println(weighted(view));return 0;}'''
        self.source.write_text(negative_start)
        generated_c = Path(self.temp.name) / 'checked.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_str_view_at(view,i)', generated_c.read_text())
        self.assertNotIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())
        self.run_program(negative_start, '197\n')

        negative_before_bound = optimized.replace(
            'let n:int=str_view_len(view); let i:int=0; let sum:int=0;',
            'let i:int=0; i=-1; let n:int=str_view_len(view); let sum:int=0;')
        self.source.write_text(negative_before_bound)
        generated_c = Path(self.temp.name) / 'negative-before-bound.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_str_view_at(view,i)', generated_c.read_text())
        self.assertNotIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())
        self.run_program(negative_before_bound, '197\n')

        invalidated_before_loop = optimized.replace(
            'let n:int=str_view_len(view); let i:int=0; let sum:int=0;',
            'let n:int=str_view_len(view); str_reset_arena(); let i:int=0; let sum:int=0;')
        self.source.write_text(invalidated_before_loop)
        generated_c = Path(self.temp.name) / 'invalidated.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_str_view_at(view,i)', generated_c.read_text())
        self.assertNotIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())

        invalidated_in_loop = optimized.replace(
            'while(i<n){sum=sum+str_view_at(view,i);i=i+1;}',
            'while(i<n){str_reset_arena();sum=sum+str_view_at(view,i);i=i+1;}')
        self.source.write_text(invalidated_in_loop)
        generated_c = Path(self.temp.name) / 'invalidated-body.c'
        result = self.invoke(self.source, '--emit-c', '-o', generated_c)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('fr_str_view_at(view,i)', generated_c.read_text())
        self.assertNotIn('fr_detail_str_view_at_unchecked(view,i)', generated_c.read_text())

    def run_program(self, source, expected):
        binary = self.compile_program(source)
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, expected)

    def test_semantic_errors_are_rejected_before_every_backend(self):
        cases = [
            ('native main { println(missing_name); }', 'unknown value'),
            ('native main { let value: int = "wrong"; }', 'type mismatch'),
            ('fn add(a: int, b: int): int { return a + b; } native main { add(1); }', 'argument count'),
            ('fn f(a: int): int { return a; } native main { f("wrong"); }', 'type mismatch'),
            ('fn f(): int { return "wrong"; } native main { return 0; }', 'type mismatch'),
            ('fn f(): void { return 1; } native main { return 0; }', 'type mismatch'),
            ('native main { let x: int; println(x); }', 'uninitialized'),
            ('native main { let x: int; if (1) { x = 3; } println(x); }', 'uninitialized'),
            ('native main { let x: int; while (0) { x = 3; } println(x); }', 'uninitialized'),
            ('native main { { let x: int = 1; } println(x); }', 'unknown value'),
            ('native main { if (0) { missing_function(); } }', 'unknown function'),
            ('native main { let x: int = missing_function() * 0; }', 'unknown function'),
            ('native main { break; }', 'outside loop'),
            ('native main { yield; }', 'coroutine context'),
            ('native main { process_self(); }', 'process context'),
            ('process main { process_self(1); }', 'argument count'),
            ('process main { process_id(missing); }', 'unknown process'),
            ('process main { process_id(1); }', 'process name'),
            ('process main { on receive(a:float){} }', 'requires int, bool or string'),
            ('process main { on receive(a:int){} on receive(b:int){} }', 'duplicate receive handler'),
            ('process main { coroutine worker(n: int) {} spawn worker(); }', 'argument count'),
            ('native main { let x: int = x; }', 'unknown value'),
            ('import thread; fn wrong(n: string): int { return 0; } native main { thread_spawn(wrong, 1); }', 'callback parameters'),
        ]
        for source, diagnostic in cases:
            for mode in ['--check', '--emit-c', '--emit-js']:
                with self.subTest(source=source, mode=mode):
                    self.source.write_text(source)
                    output = self.source.parent / 'rejected.out'
                    output.write_text('preserve existing output')
                    result = self.invoke(self.source, mode, '-o', output)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(diagnostic, result.stderr)
                    self.assertEqual(output.read_text(), 'preserve existing output')

    def test_native_service_string_results_print_as_strings(self):
        self.run_program('''import proc; import lsprpc; import docstore; import json;
        native main {
            doc_set("key", "stored");
            println(doc_get("key"));
            println(json_get_path_str("{\\"value\\":\\"decoded\\"}", "value"));
            println(json_get_path("{\\"value\\":42}", "value"));
            println(json_array_at("[\\"item\\"]", 0));
            println(proc_stdout(-1)); println(proc_stderr(-1));
            println(proc_output()); println(lsp_message());
        }''', 'stored\ndecoded\n42\n"item"\n\n\n\n\n')

    def test_scalar_function_references_and_fallthrough_are_rejected(self):
        cases = [
            ('fn f(): int { return 1; } native main { let n: int = f; }', 'type mismatch'),
            ('fn f(): int { return 1; } native main { println(f); }', 'function reference'),
            ('fn f(): int { return 1; } native main { println(f * 2); }', 'non-numeric'),
            ('fn f(): int { return 1; } native main { if (f) {} }', 'non-numeric'),
            ('fn f(): int { return 1; } fn consume(n: int): int { return n; } native main { consume(f); }', 'type mismatch'),
            ('extern fn opaque(cb: int): int; fn f(): int { return 1; } fn wrapper(cb: int): int { println(cb * 2); return opaque(cb); } native main { wrapper(f); }', 'type mismatch'),
            ('extern fn opaque(cb: int, n: int): int; fn f(): int { return 1; } fn wrapper(cb: int): int { return opaque(cb, cb * 2); } native main { wrapper(f); }', 'type mismatch'),
            ('fn f(): int { return 1; } fn g(): int { return f; } native main {}', 'type mismatch'),
            ('fn choose(flag: int): int { if (flag) { return 7; } } native main {}', 'reachable end'),
            ('fn f(n: int): int { match n { 1 => { return 7; } } } native main {}', 'reachable end'),
            ('fn f(): int { while (1) { break; } } native main {}', 'reachable end'),
            ('fn f(n: int): int { while (n) { return 1; } } native main {}', 'reachable end'),
        ]
        for source, diagnostic in cases:
            for mode in ['--check', '--emit-c', '--emit-js']:
                with self.subTest(source=source, mode=mode):
                    self.source.write_text(source)
                    output = self.source.parent / 'preserved.out'
                    output.write_text('existing output')
                    result = self.invoke(self.source, mode, '-o', output)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(diagnostic, result.stderr)
                    self.assertEqual(output.read_text(), 'existing output')

    def test_reachable_returns_match_and_initialization(self):
        self.run_program('''fn choose(flag: int): int {
            if (flag) { return 7; } else { return 9; }
        }
        fn selected(n: int): int {
            match n { 1 => { return 11; } _ => { return 13; } }
        }
        fn initialized(flag: int): int {
            let value: int;
            if (flag) { return 17; } else { value = 19; }
            return value;
        }
        fn matched(n: int): int {
            let value: int;
            match n { 1 => { value = 23; } _ => { value = 29; } }
            return value;
        }
        native main { println(choose(0)); println(selected(1));
            println(initialized(0)); println(matched(0)); }
        ''', '9\n11\n19\n29\n')
        for source in ['fn forever(): int { while (1) { continue; } } native main {}',
                       'fn forever(): int { while (1) { while (1) { break; } } } native main {}',
                       'fn loop(): int { for (let i: int = 0; 1; i = i + 1) { return i; } } native main {}']:
            for mode in ['--check', '--emit-c', '--emit-js']:
                self.source.write_text(source)
                result = self.invoke(self.source, mode, '-o', self.source.parent / 'accepted.out')
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_contextual_function_callbacks_remain_supported(self):
        self.source.write_text('import thread; fn worker(n: int): int { return n; } native main { thread_spawn(worker, 1); }')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 0, result.stderr)
        (self.source.parent / 'helper.fg').write_text('extern fn js_start(callback: int): int; fn start(callback: int): int { return js_start(callback); } fn callback(value: int): int { return value; }')
        self.source.write_text('import helper; native main { helper.start(helper.callback); }')
        result = self.invoke(self.source, '--emit-js', '-o', self.source.parent / 'callback.js')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_owned_transfer_state_and_unsupported_moves_are_rejected(self):
        cases = [
            ('native main { let n: int = 7; let result: int = move n; }', 'unsupported ownership'),
            ('native main { let a:string="text"; own let b=move a; }', 'named owned string'),
            ('native main { own let b=move "literal"; }', 'named owned string'),
            ('native main { own let a="x"; let b:string=move a; }', 'unsupported ownership'),
            ('native main { own let a="x"; println(move a); }', 'unsupported ownership'),
            ('native main { own let a="x"; own let b="y"; b=move a; }', 'unsupported ownership'),
            ('native main { own let a="x"; own let b=move a; own let c=move a; }', 'moved owned value'),
            ('native main { own let a="x"; { own let a=move a; } println(a); }', 'moved owned value'),
            ('fn f(n:int):void{own let a="x"; if(n){own let b=move a;}println(a);}native main{}', 'moved owned value'),
            ('fn f(n:int):void{own let a="x"; while(n){own let b=move a;}}native main{}', 'moved owned value'),
            ('native main { own let n: int = 7; }', 'initialized strings'),
            ('native main { own let s: string; }', 'initialized strings'),
            ('native main { let s: string = "borrowed"; send 0, Drop, move s; }', 'named owned string'),
            ('native main { send 0, Drop, move "literal"; }', 'named owned string'),
            ('native main { send 0, Drop, "literal"; }', 'integer value'),
            ('native main { send "invalid", Drop, 1; }', 'process handle'),
            ('native main { own let s: string = "literal"; send s, Drop, move s; }', 'process handle'),
            ('fn target(): int { return 0; } native main { send target, Drop, 1; }', 'process handle'),
            ('native main { send 1.5, Drop, 1; }', 'process handle'),
            ('native main { send true, Drop, 1; }', 'process handle'),
            ('native main { own let s: string = "literal"; send 0, Drop, move s; println(s); }', 'moved owned value'),
            ('native main { own let s: string = "literal"; if (1) { send 0, Drop, move s; } println(s); }', 'moved owned value'),
            ('native main { own let s: string = "literal"; match 1 { 1 => { send 0, Drop, move s; } _ => {} } println(s); }', 'moved owned value'),
            ('native main { own let s: string = "literal"; while (1) { send 0, Drop, move s; } }', 'moved owned value'),
            ('native main { own let s: string = "literal"; while (1) { if (1) { send 0, Drop, move s; break; } } println(s); }', 'moved owned value'),
            ('native main { own let s: string = "literal"; while (1) { match 1 { 1 => { send 0, Drop, move s; break; } _ => { break; } } } println(s); }', 'moved owned value'),
            ('native main { own let s: string = "literal"; while (1) { if (1) { send 0, Drop, move s; continue; } } }', 'moved owned value'),
            ('native main { own let s: string = "literal"; for (let i: int = 0; i < 2; i = i + 1) { send 0, Drop, move s; } }', 'moved owned value'),
        ]
        for source, diagnostic in cases:
            for mode in ['--check', '--emit-c', '--emit-js']:
                with self.subTest(source=source, mode=mode):
                    self.source.write_text(source)
                    output = self.source.parent / 'preserved.out'
                    output.write_text('existing output')
                    result = self.invoke(self.source, mode, '-o', output)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(diagnostic, result.stderr)
                    self.assertEqual(output.read_text(), 'existing output')
        # Each iteration constructs a fresh owned handle. A consumed outer handle
        # is also reusable after an explicit reinitialization at the loop head.
        for source in ['native main { let destination: int = 0; send destination, Drop, 1; }',
                       'extern fn destination(): ptr; native main { send destination(), Drop, 1; }',
                       'native main { while (1) { own let s: string = "fresh"; send 0, Drop, move s; break; } }',
                       'fn f(n:int):void{own let s="x";if(n){send 0,Drop,move s;if(1){return;}}println(s);}native main{}',
                       'native main { own let s: string = "first"; while (1) { s = "fresh"; send 0, Drop, move s; } }']:
            self.source.write_text(source)
            result = self.invoke(self.source, '--check')
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_unsupported_javascript_preserves_existing_output(self):
        cases = [
            'native main { own let value: string = "literal"; send 0, Drop, move value; }',
            'native main { send 0, Drop, 7; }',
            'process main { coroutine worker() { yield; } spawn worker(); }',
        ]
        for source in cases:
            with self.subTest(source=source):
                self.source.write_text(source)
                checked = self.invoke(self.source, '--check')
                self.assertEqual(checked.returncode, 0, checked.stderr)
                output = self.source.parent / 'existing.js'
                output.write_bytes(b'const priorOutput = "keep me";\n')
                result = self.invoke(self.source, '--emit-js', '-o', output)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn('JavaScript backend', result.stderr)
                self.assertEqual(output.read_bytes(), b'const priorOutput = "keep me";\n')

    def test_ownership_on_loop_exits(self):
        prefix = 'fn work(flag:int):void{own let s:string="first";'
        suffix = '} native main{work(1);}'
        cases = [
            'while(flag){if(flag){send 0,Drop,move s;break;}s="fresh";}println(s);',
            'while(flag){match flag{1=>{send 0,Drop,move s;continue;}_=>{}}s="fresh";}',
            'while(flag){send 0,Drop,move s;break;s="dead";}println(s);',
            'for(let i:int=0;i<2;s="step"){send 0,Drop,move s;break;}println(s);',
            'for(let i:int=0;i<2;i=s[0]){if(flag){send 0,Drop,move s;continue;}s="fresh";}',
            'while(s[0]){s="new";send 0,Drop,move s;continue;}',
            # A later iteration can take the unmodified break before refreshing s.
            'while(1){if(flag){break;}s="new";send 0,Drop,move s;}println(s);',
            'while(flag){while(1){if(flag){break;}s="new";send 0,Drop,move s;}println(s);}',
        ]
        for body in cases:
            for mode in ('--check', '--emit-c', '--emit-js'):
                with self.subTest(body=body, mode=mode):
                    self.source.write_text(prefix + body + suffix)
                    result = self.invoke(self.source, mode, '-o', self.source.parent / 'out')
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("use of moved owned value 's'", result.stderr)

        self.run_program('''fn work(flag:int):void {
            own let s:string="first";
            while(1) {
                if(flag){send 0,Drop,move s;break;}
                println(s); break;
            }
            s="before for";
            for(let i:int=0;i<2;s="fresh"){
                s="iteration";
                i=i+1;
                send 0,Drop,move s;
                continue;
            }
            println(s);
        }
        native main{work(0);work(1);}''', 'first\nfresh\nfresh\n')

    def test_shared_borrow_rejections(self):
        prefix = ('import strings;extern fn observe(s:string):int;extern fn opaque():int;'
                  'fn hidden():int{str_reset_arena();return 0;}'
                  'fn work():string{own let owner="bytes";borrow let view=owner;')
        bad = [
            'owner="new";', 'view="other";', 'own let dst=move owner;',
            'send 0,Text,move owner;', 'let saved:string=view;', 'own let dst=view;',
            'return view;', 'observe(view);', 'str_reset_arena();', 'print(view);',
            'println(opaque());', 'println(hidden());', 'own let alias=owner;',
            '{borrow let nested=view;return nested;}',
            'for(borrow let nested=view;str_len(nested);){owner="x";break;}',
            'let escaped:int=str_view(view);', 'while(1){owner="other";break;}',
            'if(1){own let dst=move owner;}', 'owner=view;',
        ]
        for stmt in bad:
            for mode in ('--check', '--emit-c', '--emit-js'):
                with self.subTest(stmt=stmt, mode=mode):
                    self.source.write_text(prefix + stmt + 'return "";}native main{}')
                    result = self.invoke(self.source, mode, '-o', self.source.parent / 'out')
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn('shared borrow', result.stderr)
        for body in ['borrow let view="unowned";',
                     'let owner:string="x";borrow let view=owner;',
                     'own let owner="x";send 0,Text,move owner;borrow let view=owner;',
                     'own let owner="x";borrow let view:int=owner;']:
            self.source.write_text('native main{' + body + '}')
            self.assertNotEqual(self.invoke(self.source, '--check').returncode, 0, body)
        for stmt in ['yield;', 'await 1;', 'let x:int=recv();', 'spawn other();']:
            self.source.write_text('process main{coroutine other(){}coroutine task(){'
                                   'own let s="x";borrow let v=s;' + stmt + '}spawn task();}')
            result = self.invoke(self.source, '--check')
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn('shared borrow', result.stderr)

        self.source.write_text('const OWNER="global";const COPY=OWNER;native main{'
                               'own let s="local";borrow let OWNER=s;let escape:string=COPY;}')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('shared borrow', result.stderr)

    def test_shared_borrow_indices_survive_scope_growth(self):
        owners = ''.join(f'own let s{i}="x";' for i in range(96))
        views = ''.join(f'borrow let v{i}=s{i};' for i in range(96))
        inner = ''.join(f'borrow let r{i}=v{i};' for i in range(96))
        program = 'native main{' + owners + '{' + views + '{' + inner + '}'
        self.source.write_text(program + 's31="bad";}}')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("cannot overwrite during shared borrow of 's31'", result.stderr)
        self.source.write_text(program + 'println(v31);}s31="released";}')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_owned_record_moves_reject_copies_and_unsupported_layouts(self):
        types = ('struct Item{text:string;}struct Pair{left:Item;right:Item;}'
                 'extern fn make():Pair;extern fn inspect(p:Pair):int;')
        prefix = types + 'fn f(flag:int):Pair{own let p:Pair=make();'
        cases = [
            ('let q:Pair=p;', 'implicit copy'), ('own let q:Pair=p;', 'implicit copy'),
            ('return p;', 'implicit copy'), ('inspect(p);', 'implicit copy'),
            ('let item:Item=p.left;', 'extract subrecord'),
            ('own let item:Item=move p.left;', 'extract subrecord'),
            ('own let item:Item=move p;', 'matching type'),
            ('borrow let v=p;', 'shared borrow'), ('send 0,Msg,move p;', 'named owned string'),
            ('own let q:Pair=move p;println(p.left.text);', 'moved owned value'),
            ('if(flag){own let q:Pair=move p;}println(p.left.text);', 'moved owned value'),
            ('while(flag){own let q:Pair=move p;}', 'moved owned value'),
            ('while(flag){if(flag){own let q:Pair=move p;break;}p=make();}println(p.left.text);', 'moved owned value'),
        ]
        for stmt, error in cases:
            with self.subTest(stmt=stmt):
                self.source.write_text(prefix + stmt + 'return make();}native main{}')
                for mode in ('--check', '--emit-c', '--emit-js'):
                    result = self.invoke(self.source, mode, '-o', self.source.parent / 'out')
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn(error, result.stderr)
        for layout, error in [('struct Box{raw:ptr;}', 'pointer'),
                              ('struct Box{item:Missing;}', 'declared layout'),
                              ('struct Box{item:Box;}', 'recursive'),
                              ('struct Raw{p:ptr;}struct Box{item:Raw;}', 'pointer')]:
            self.source.write_text(layout + 'extern fn make():Box;native main{own let x:Box=make();}')
            result = self.invoke(self.source, '--check')
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn(error, result.stderr)
        # Legacy by-value records can still be passed and returned.
        self.source.write_text(types + 'fn copy(p:Pair):Pair{return p;}native main{'
                               'let q:Pair=make();inspect(copy(q));own let x:Pair=q;'
                               'own let y:Pair=move x;println(y.left.text);}')
        self.assertEqual(self.invoke(self.source, '--check').returncode, 0)
        result = self.invoke(self.source, '--emit-js', '-o', self.source.parent / 'out')
        self.assertEqual(result.returncode, 1)
        self.assertIn('JavaScript backend', result.stderr)
        for body in ['own let x:Pair=foreign.make();',
                     'own let x:Pair=make();x=foreign.make();']:
            self.source.write_text('import foreign;' + types + 'native main{' + body + '}')
            result = self.invoke(self.source, '--check')
            self.assertEqual(result.returncode, 1)
            self.assertIn('known record type', result.stderr)
        self.source.write_text(types + 'process main{coroutine task(p:Pair){}'
                               'own let p:Pair=make();spawn task(p);}')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1)
        self.assertIn('implicit copy', result.stderr)

    def test_owned_record_library_keeps_c_value_abi(self):
        work = self.source.parent
        self.source.write_text('''struct Count{value:int;}struct Box{count:Count;note:string;}
            library record {export fn take(input:Box):int {
                own let a:Box=input;own let b:Box=move a;return b.count.value;
            }}''')
        archive, header = work / 'librecord.a', work / 'record.h'
        result = self.invoke('--lib', self.source, '-o', archive, '--header', header,
                             '--forge-root', config.root, '--cc', config.cc)
        self.assertEqual(result.returncode, 0, result.stderr)
        bridge, binary = work / 'consumer.c', work / 'consumer'
        bridge.write_text('#include "record.h"\n'
                          'int main(void){Box b={{41},"text"};return frlib_record_take(b)!=41;}')
        subprocess.run([config.cc, str(bridge), str(archive), '-o', str(binary)], check=True, timeout=20)
        subprocess.run([str(binary)], check=True, timeout=10)

    def test_private_owned_record_names_stay_out_of_library_headers(self):
        work = self.source.parent
        objects = []
        for name, field, initial in [('first', 'a', 2), ('second', 'b', 3)]:
            self.source.write_text(f'''struct Count{{{field}:int;}}struct Box{{count:Count;}}
                extern fn make_{name}():Box;
                library {name}{{export fn get():int{{
                    own let a:Box=make_{name}();own let b:Box=move a;return b.count.{field};
                }}}}''')
            archive, header = work / f'lib{name}.a', work / f'{name}.h'
            result = self.invoke('--lib', self.source, '-o', archive, '--header', header,
                                 '--forge-root', config.root, '--cc', config.cc)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertNotIn('typedef struct', header.read_text())
            factory = work / f'{name}.c'
            factory.write_text(f'#include <stdint.h>\ntypedef struct {{int64_t {field};}} Count;\n'
                               f'typedef struct {{Count count;}} Box;\n'
                               f'Box make_{name}(void){{return (Box){{{{{initial}}}}};}}')
            objects.extend([str(factory), str(archive)])
        consumer, binary = work / 'client.c', work / 'client'
        consumer.write_text('#include "first.h"\n#include "second.h"\n'
                            'int main(void){return frlib_first_get()+frlib_second_get()!=5;}')
        subprocess.run([config.cc, str(consumer), *objects, '-o', str(binary)], check=True, timeout=20)
        subprocess.run([str(binary)], check=True, timeout=10)

    def test_semantic_initialization_and_shadowing(self):
        self.run_program('''native main {
            let x: int;
            if (1) { x = 7; } else { x = 9; }
            { let x: string = "inner"; println(x); }
            println(x);
            let y: int;
            y = 3;
            println(y);
            return 0;
        }''', 'inner\n7\n3\n')

    def test_shadow_initializers_see_outer_bindings(self):
        self.run_program('''const LIMIT=40;
            fn next(n:int):int { println(n); return n+1; }
            fn answer():int { return 42; }
            fn work(x:int):int {
                { let x:int=next(x); println(x); }
                { let x:bool=(x==0) && (next(x)==0); println(x); }
                for(let x:int=x+1; x<43; x=x+1) { println(x); }
                return x;
            }
            native main {
                let LIMIT:int=LIMIT+1; println(work(LIMIT));
                let answer:int=answer(); println(answer);
            }''', '41\n42\n0\n42\n41\n42\n')

    def test_promoted_local_index_shadow_types_and_for_scope(self):
        padding = ''.join(f'let p{i}:int=seed+{i};' for i in range(80))
        self.run_program('fn work():int{let outer:int=41;let seed:int=7;' + padding + '''
{let outer:string="inner";println(outer);}println(outer);
for(let outer:int=0;outer<2;outer=outer+1){println(outer);}
println(outer);return 0;}
fn next():string{let outer:string="next";return outer;}
native main{work();println(next());return 0;}
''', 'inner\n41\n0\n1\n41\nnext\n')

    def test_imported_function_signatures_are_checked(self):
        (self.source.parent / 'helper.fg').write_text('fn value(n: int): string { return "ok"; }')
        self.source.write_text('import helper; native main { helper.value("wrong"); }')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('type mismatch', result.stderr)
        self.source.write_text('import helper; native main { helper.missing(); }')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('unknown function', result.stderr)

    def test_indexed_function_lookup_preserves_owner_precedence(self):
        # Each owner exceeds the small-owner threshold. Matching names in other
        # owners must neither hide the right signature nor satisfy a missing one.
        padding = ''.join(f'fn padding_{i}():int{{return {i};}}' for i in range(20))
        (self.source.parent / 'helper.fg').write_text(padding + '''
fn target(value:string):string{return value;}
fn module_call():string{return target("module");}
fn global_call():int{return global_only(41);}
''')
        self.run_program('import helper;' + padding + '''
fn target(value:int):int{return value+1;}
fn global_only(value:int):int{return value+1;}
native main {println(target(41));println(helper.module_call());println(helper.global_call());return 0;}
''', '42\nmodule\n42\n')

        # Empty file modules still block a same-named library namespace.
        (self.source.parent / 'empty.fg').write_text('')
        library_padding = padding.replace('fn ', 'export fn ')
        self.source.write_text('import empty;library empty {' + library_padding + '''
export fn target(value:int):int{return value;}}
native main {return empty.target(1);}
''')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('unknown function', result.stderr)

        self.source.write_text('library values {' + library_padding + '''
export fn target(value:string):string{return value;}}
fn target(value:int):int{return value;}
native main {println(target(42));println(values.target("library"));return 0;}
''')
        self.assertEqual(self.invoke(self.source, '--check').returncode, 0)

        self.source.write_text('library values {' + library_padding + '''
export fn target(value:string):string{return value;}
export fn call_global():int{return target(42);}}
fn target(value:int):int{return value;}
native main {return values.call_global();}
''')
        self.assertEqual(self.invoke(self.source, '--check').returncode, 0)
        self.source.write_text('import helper;const CALLBACK=helper.module_call;'
                               'fn global_only(x:int):int{return x;}native main{return 0;}')
        self.assertEqual(self.invoke(self.source, '--check').returncode, 0)

    def test_indexed_duplicate_names_retain_first_signature(self):
        # --check historically resolves the first declaration. This does not
        # promise duplicate definitions can be emitted by either backend.
        padding = ''.join(f'fn padding_{i}():int{{return {i};}}' for i in range(20))
        for first, second, argument, accepted in (
                ('int','string','1',True), ('string','int','1',False),
                ('string','int','"text"',True), ('int','string','"text"',False)):
            self.source.write_text(f'fn pick(x:{first}):int{{return 1;}}' + padding +
                                   f'fn pick(x:{second}):int{{return 2;}}' +
                                   f'native main {{return pick({argument});}}')
            result = self.invoke(self.source, '--check')
            self.assertEqual(result.returncode, 0 if accepted else 1, result.stderr)
            if not accepted:
                self.assertIn('type mismatch', result.stderr)

    def test_string_views_and_builder_snapshots(self):
        self.run_program('import strings;native main{let v: int=str_view("한글");println(str_view_len(v));println(str_view_at(v,0));println(str_view_at(v,9));let b: int=str_builder();str_builder_append(b,"one");let first: string=str_builder_finish(b);str_builder_char(b,65);println(first);println(str_builder_finish(b));println(str_builder_char(b,0));return 0;}', '6\n237\n-1\none\noneA\n0\n')

    def test_builder_finish_take_preserves_snapshot_and_allows_reuse(self):
        self.run_program('''import strings; native main {
            let b: int = str_builder_with_capacity(3);
            str_builder_append(b, "one");
            let first: string = str_builder_finish_take(b);
            str_builder_char(b, 65);
            println(first);
            println(str_builder_finish(b));
            println(str_builder_finish_take(b));
            return 0;
        }''', 'one\nA\nA\n')

    def test_cached_length_immutable_view_append(self):
        self.run_program('''import strings; native main {
            let old: int = str_view("A");
            let high: int = str_view_append_byte(old, 255);
            let nul: int = str_view_append_byte(high, 0);
            let next: int = str_view_append_byte(nul, 66);
            println(str_view_len(old)); println(str_view_len(high));
            println(str_view_at(high, 1)); println(str_view_len(nul));
            println(str_view_len(next)); println(str_view_at(next, 2));
            println(str_view_append_byte(0, 65)); return 0;
        }''', '1\n2\n255\n2\n3\n66\n0\n')

    def view_append_c(self, source):
        self.source.write_text(source)
        output = Path(self.temp.name) / 'view.c'
        result = self.invoke(self.source, '--emit-c', '-o', output)
        self.assertEqual(result.returncode, 0, result.stderr)
        return output.read_text()

    def test_reserved_builder_loop_requires_private_pure_construction(self):
        source = '''import strings;
fn make(n:int,seed:int):string {
 let b:int=str_builder_with_capacity(n);if(b==0){return "";}let i:int=0;
 while(i<n){if(str_builder_char(b,65+(i+seed)%26)==0){return "";}i=i+1;}
 return str_builder_finish_take(b);
}
native main {println(make(3,0));return 0;}'''
        generated = self.view_append_c(source)
        self.assertIn('__forge_reserved_builder_', generated)
        self.assertIn('fr_str_builder_char(', generated)  # checked fallback
        self.run_program(source, 'ABC\n')
        cases = {
            'escaped builder': source.replace('let i:int=0;', 'let alias:int=b;let i:int=0;'),
            'observer': source.replace('let i:int=0;', 'println(b);let i:int=0;'),
            'nonzero index': source.replace('let i:int=0;', 'let i:int=1;'),
            'dynamic divisor': source.replace('(i+seed)%26', '(i+seed)%n'),
            'NUL': source.replace('65+(i+seed)%26', 'i%26'),
            'high byte': source.replace('65+(i+seed)%26', '255+(i+seed)%26'),
            'extra loop call': source.replace('i=i+1;', 'println(i);i=i+1;'),
            'extra control flow': source.replace('i=i+1;', 'if(i==1){break;}i=i+1;'),
            'different bound': source.replace('while(i<n)', 'while(i<3)'),
            'capacity mutation': source.replace('let i:int=0;', 'n=n+1;let i:int=0;'),
            'builder in byte': source.replace('(i+seed)%26', '(i+b)%26'),
            'nonunit increment': source.replace('i=i+1;', 'i=i+2;'),
        }
        for label, candidate in cases.items():
            with self.subTest(label=label):
                self.assertNotIn('__forge_reserved_builder_', self.view_append_c(candidate))
        collision = source.replace('let b:int=', 'let __forge_reserved_builder_1:int=seed;let b:int=')
        self.assertNotIn('fr_detail_str_builder *__forge_reserved_builder_1 =', self.view_append_c(collision))

    def test_mersenne_loop_version_rejects_unproven_recurrences(self):
        source = '''fn run(seed:int,n:int):int {
 let v:int=seed;let i:int=0;
 while(i<n){v=(v*48271)%2147483647;i=i+1;}return v;
}
native main {println(run(1,3));return 0;}'''
        self.assertIn('__forge_mersenne_product_', self.view_append_c(source))
        cases = {
            'observer': source.replace('i=i+1;', 'println(v);i=i+1;'),
            'changing bound': source.replace('while(i<n)', 'while(i<v)'),
            'different value': source.replace('(v*48271)', '(seed*48271)'),
            'overflowing closed range': source.replace('2147483647', '9223372036854775807'),
            'non-Mersenne': source.replace('2147483647', '2147483646'),
            'nonunit step': source.replace('i=i+1;', 'i=i+2;'),
            'dynamic coefficient': source.replace('(v*48271)', '(v*seed)'),
            'call in condition': source.replace('fn run', 'fn tick(n:int):int{println(n);return n;}fn run').replace('i<n', 'i<tick(n)'),
        }
        for label, candidate in cases.items():
            with self.subTest(label=label):
                self.assertNotIn('__forge_mersenne_product_', self.view_append_c(candidate))
        collision=source.replace('let v:int=', 'let __forge_mersenne_product_1:int=seed;let v:int=')
        self.assertNotIn('uint64_t __forge_mersenne_product_1 =', self.view_append_c(collision))
        # The original loop predicate is evaluated before the recurrence guard.
        empty = source.replace('run(1,3)', 'run(0,0)')
        generated = self.view_append_c(empty)
        self.assertIn('if ((\n(i < n)) && v >= 0', generated)
        self.run_program(empty, '0\n')

    def test_modular_power_matches_structure_and_rejects_observable_variants(self):
        source='''fn compute_residue(base:int,exponent:int,modulus:int):int {
 let result:int=1;let factor:int=base%modulus;let power:int=exponent;
 while(power>0){if(power%2==1){result=(result*factor)%modulus;}
 factor=(factor*factor)%modulus;power=power/2;}return result;
}
native main {println(compute_residue(7,31,1000003));return 0;}'''
        self.assertIn('__forge_pow_', self.view_append_c(source))
        self.run_program(source, str(pow(7,31,1000003))+'\n')
        reversed_bit=source.replace('power%2==1','1==power%2')
        self.assertIn('__forge_pow_', self.view_append_c(reversed_bit))
        self.run_program(reversed_bit, str(pow(7,31,1000003))+'\n')
        variants={
            'observer':source.replace('power=power/2;', 'println(result);power=power/2;'),
            'live factor':source.replace('return result;', 'return factor;'),
            'live power':source.replace('return result;', 'return result+power;'),
            'changed initial result':source.replace('result:int=1', 'result:int=0'),
            'changed factor':source.replace('base%modulus', '(base+1)%modulus'),
            'different modulus':source.replace('result*factor)%modulus', 'result*factor)%base'),
            'different bit':source.replace('power%2==1', 'power%2==0'),
            'different halving':source.replace('power=power/2', 'power=power/3'),
            'extra local':source.replace('let power:int=', 'let alias:int=factor;let power:int='),
            'observed final square':source.replace('factor=(factor*factor)%modulus;', 'factor=(factor*factor)%modulus;println(factor);'),
            'extra return work':source.replace('return result;', 'println(power);return result;'),
            'else observer':source.replace('result=(result*factor)%modulus;}', 'result=(result*factor)%modulus;}else{println(result);}'),
        }
        for label,candidate in variants.items():
            with self.subTest(label=label):
                self.assertNotIn('__forge_pow_', self.view_append_c(candidate))
        collision=source.replace('base:int,','__forge_pow_divisor_1:int,base:int,').replace(
            'compute_residue(7,31,1000003)', 'compute_residue(0,7,31,1000003)')
        self.assertNotIn('uint64_t __forge_pow_divisor_1 =', self.view_append_c(collision))
        self.run_program(collision, str(pow(7,31,1000003))+'\n')
        live_collision=source.replace('base','__forge_pow_divisor_1')
        self.assertNotIn('uint64_t __forge_pow_divisor_1 =', self.view_append_c(live_collision))
        self.run_program(live_collision, str(pow(7,31,1000003))+'\n')
        mask_collision=source.replace('base','__forge_pow_mask_1').replace('1000003','4194304')
        self.assertNotIn('uint64_t __forge_pow_mask_1 =', self.view_append_c(mask_collision))
        self.run_program(mask_collision, str(pow(7,31,4194304))+'\n')
        crowded=source.replace('base:int,',','.join(f'__forge_pow_divisor_{i}:int' for i in range(1,65))+',base:int,').replace(
            'compute_residue(7,31,1000003)', 'compute_residue('+','.join(['0']*64)+',7,31,1000003)')
        self.assertNotIn('uint64_t __forge_pow_divisor_', self.view_append_c(crowded))
        self.run_program(crowded, str(pow(7,31,1000003))+'\n')

    def test_modular_power_in_suspended_coroutine_keeps_checked_body(self):
        source='''process main {coroutine work(){
 let a:int=7;let bits:int=31;let d:int=1000003;
 let answer:int=1;let x:int=a%d;let k:int=bits;
 while(k>0){yield;if(k%2==1){answer=(answer*x)%d;}x=(x*x)%d;k=k/2;}
 println(answer);}spawn work();}'''
        self.assertNotIn('__forge_pow_', self.view_append_c(source))
        self.run_program(source, str(pow(7,31,1000003))+'\n')

    def test_periodic_view_sum_matches_by_structure_and_rejects_observers(self):
        source='''import strings;
fn rotate_checksum(view:int,offset:int):int {
 let n:int=str_view_len(view);let i:int=0;let sum:int=0;let weight:int=offset%13+1;
 while(i<n){sum=sum+str_view_at(view,i)*weight;i=i+1;weight=weight+1;
 if(weight>13){weight=1;}}return sum;
}
native main {println(rotate_checksum(str_view("ABC"),0));return 0;}'''
        self.assertIn('__forge_periodic_', self.view_append_c(source))
        self.run_program(source, '398\n')
        variants={
            'observer':source.replace('i=i+1;', 'println(sum);i=i+1;'),
            'live index':source.replace('return sum;', 'return sum+i;'),
            'live weight':source.replace('return sum;', 'return sum+weight;'),
            'different view':source.replace('str_view_at(view,i)', 'str_view_at(offset,i)'),
            'different index':source.replace('str_view_at(view,i)', 'str_view_at(view,i+1)'),
            'dynamic period':source.replace('offset%13+1', 'offset%n+1'),
            'large period':source.replace('13', '33'),
            'different reset':source.replace('weight=1;', 'weight=2;'),
            'nonunit step':source.replace('i=i+1;', 'i=i+2;'),
            'callback':source.replace('return sum;', 'println(sum);return sum;'),
            'alias':source.replace('let i:int=0;', 'let alias:int=view;let i:int=0;'),
        }
        for label,candidate in variants.items():
            with self.subTest(label=label):
                self.assertNotIn('__forge_periodic_', self.view_append_c(candidate))
        collision=source.replace('view:int,', '__forge_periodic_view_1:int,view:int,').replace(
            'rotate_checksum(str_view("ABC"),0)', 'rotate_checksum(0,str_view("ABC"),0)')
        self.assertNotIn('fr_detail_str_view *__forge_periodic_view_1 =', self.view_append_c(collision))
        crowded=source.replace('view:int,', ','.join(
            f'__forge_periodic_view_{i}:int' for i in range(1,65))+',view:int,').replace(
            'rotate_checksum(str_view("ABC"),0)', 'rotate_checksum('+','.join(['0']*64)+',str_view("ABC"),0)')
        self.assertNotIn('const fr_detail_str_view *__forge_periodic_', self.view_append_c(crowded))
        self.run_program(crowded, '398\n')

    def test_private_view_append_loop_lowering(self):
        # Runtime dimensions and signed wrapping byte arithmetic mirror the
        # construction shape, without timing or modifying benchmark fixtures.
        source = '''import strings;
fn make(n:int,seed:int):string {
    let view:int=str_view("");let i:int=0;
    while(i<n){view=str_view_append_byte(view,65+(i+seed)%26);i=1+i;}
    return str_view_sub(view,0,str_view_len(view));
}
native main {
    println(make(-1,0));println(make(0,0));println(make(3,0));
    println(make(3,-2));println(make(3,9223372036854775807));
    let view:int=str_view("");let i:int=0;
    while(i<200){view=str_view_append_byte(view,65);i=i+1;}
    println(str_view_len(view));println(str_view_at(view,199));
    let saved:int=view;str_builder_char(str_builder(),66);
    println(str_view_len(saved));return 0;
}'''
        generated = self.view_append_c(source)
        self.assertIn('__forge_view_builder_', generated)
        self.assertNotIn('fr_str_view_append_byte(', generated)
        self.assertIn('fr_str_builder_finish_take(', generated)
        # Signed remainder: 2**63-1 % 26 = 7, then wrapping gives -8, -7.
        self.run_program(source, '\n\nABC\n?@A\nH9:\n200\n65\n200\n')
        collision = '''import strings;native main {
            let __forge_view_builder_1:int=3;let view:int=str_view("");
            let i:int=0;while(i<__forge_view_builder_1){
                view=str_view_append_byte(view,65);i=i+1;}
            println(str_view_sub(view,0,3));return 0;}'''
        self.assertNotIn('int64_t __forge_view_builder_1 = 0;', self.view_append_c(collision))
        self.run_program(collision, 'AAA\n')

    def test_private_view_append_rejects_unproven_construction(self):
        base = '''import strings;extern fn opaque(value:int):int;
native main {let view:int=str_view("");let i:int=0;
while(i<3){view=str_view_append_byte(view,65);i=i+1;}
println(str_view_len(view));return 0;}'''
        cases = {
            'nonempty': base.replace('str_view("")', 'str_view("A")'),
            'null': base.replace('str_view("")', '0'),
            'nul': base.replace('view,65)', 'view,0)'),
            'high byte': base.replace('view,65)', 'view,255)'),
            'narrowed nul': base.replace('view,65)', 'view,256)'),
            'unknown byte': base.replace('view,65)', 'view,i)'),
            'handle byte': base.replace('view,65)', 'view,65+view%26)'),
            'handle bound': base.replace('i<3', 'i<view'),
            'alias': base.replace('let i:int=0;', 'let alias:int=view;let i:int=0;'),
            'escape before loop': base.replace('let i:int=0;', 'opaque(view);let i:int=0;'),
            'escape in loop': base.replace('i=i+1;', 'opaque(view);i=i+1;'),
            'observed prefix': base.replace('i=i+1;', 'println(str_view_len(view));i=i+1;'),
            'reset before loop': base.replace('let i:int=0;', 'str_reset_arena();let i:int=0;'),
            'reset in loop': base.replace('i=i+1;', 'str_reset_arena();i=i+1;'),
            'effectful byte': base.replace('view,65)', 'view,65+opaque(i)%26)'),
            'nonzero index': base.replace('let i:int=0;', 'let i:int=-1;'),
            'computed bound': base.replace('i<3', 'i<i+1'),
            'continue': base.replace('i=i+1;', 'i=i+1;continue;'),
            'shadowed view': base.replace('i=i+1;', '{let view:int=0;}i=i+1;'),
            'outer view binding': base.replace('native main {',
                'native main {let view:int=0;{').replace('return 0;}', 'return 0;}}'),
            'outer index binding': base.replace('native main {',
                'native main {let i:int=2;{').replace('return 0;}', 'return 0;}}'),
            'float bound': base.replace('native main {',
                'native main {let n:float=3.0;').replace('i<3', 'i<n'),
            'deep byte': base.replace('view,65)', 'view,65+(' + 'i+' * 70 + '0)%26)'),
            'process': base.replace('native main', 'process main').replace('return 0;', ''),
            'coroutine': base.replace('native main {', 'process main {coroutine work(){')
                .replace('return 0;}', '}spawn work();}'),
            'suspension': base.replace('native main {', 'process main {coroutine work(){')
                .replace('i=i+1;', 'yield;i=i+1;').replace('return 0;}', '}spawn work();}'),
        }
        for label, source in cases.items():
            with self.subTest(case=label):
                generated = self.view_append_c(source)
                self.assertNotIn('__forge_view_builder_', generated)
                self.assertIn('fr_str_view_append_byte(', generated)
        self.run_program(cases['nul'].replace('extern fn opaque(value:int):int;', ''), '0\n')
        self.run_program(cases['high byte'].replace('extern fn opaque(value:int):int;', ''), '3\n')
        self.run_program(cases['nonzero index'].replace('extern fn opaque(value:int):int;', ''), '4\n')

    def test_private_view_append_failure_and_trap_contract_with_external_abi(self):
        header = Path(self.temp.name) / 'faults.h'
        header.write_text('''#define FORGE_STRING_NO_INLINE
#include "forge/string.h"
static int64_t fault_mode, view_calls, builder_calls, byte_calls, finish_calls;
void test_mode(int64_t mode) {
    fault_mode=mode;view_calls=builder_calls=byte_calls=finish_calls=0;
}
static int64_t test_view(const char *s) {
    ++view_calls;
    if ((fault_mode==1 && view_calls==1) || (fault_mode==5 && view_calls==2)) return 0;
    return fr_str_view(s);
}
static int64_t test_builder(void) {
    ++builder_calls;
    return fault_mode==2 ? 0 : fr_str_builder();
}
static int64_t test_byte(int64_t b,int64_t ch) {
    ++byte_calls;
    if ((fault_mode==3 && byte_calls==3) || (fault_mode==6 && byte_calls==64)) return 0;
    return fr_str_builder_char(b,ch);
}
static char *test_finish(int64_t b) {
    ++finish_calls;
    return fault_mode==4 ? 0 : fr_str_builder_finish_take(b);
}
int64_t test_counts(void) {return builder_calls*10000+byte_calls*100+finish_calls*10+view_calls;}
#define fr_str_view(s) test_view(s)
#define fr_str_builder() test_builder()
#define fr_str_builder_char(b,ch) test_byte((b),(ch))
#define fr_str_builder_finish_take(b) test_finish(b)
''')
        wrapper = Path(self.temp.name) / 'fault-cc'
        wrapper.write_text('#!/usr/bin/env python3\nimport os,sys\n'
                           f'cc={config.cc!r}\n'
                           f'os.execv(cc,[cc,"-include",{str(header)!r},*sys.argv[1:]])\n')
        wrapper.chmod(0o755)
        source = '''import strings;
extern fn test_mode(mode:int):void;extern fn test_counts():int;
fn run(mode:int,n:int):void {
    test_mode(mode);let view:int=str_view("");let i:int=0;
    while(i<n){view=str_view_append_byte(view,65+i%26);i=i+1;}
    println(str_view_len(view));println(i);println(test_counts());
}
native main {run(0,8);run(1,8);run(2,8);run(3,8);run(4,8);run(5,8);
    run(0,0);run(1,0);run(0,200);run(6,200);return 0;}'''
        self.assertIn('__forge_view_builder_', self.view_append_c(source))
        binary = self.compile_program(source, str(wrapper))
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout,
                         '8\n8\n10812\n0\n8\n1\n0\n8\n10001\n'
                         '0\n8\n10301\n0\n8\n10811\n0\n8\n10812\n'
                         '0\n0\n1\n0\n0\n1\n200\n200\n30012\n0\n200\n16401\n')
        # Null and failed-growth paths must still evaluate subsequent pure
        # arguments, so a later division by zero remains an observable trap.
        expressions = ('65+(1/(3-i))%26',
                       '65+((-9223372036854775807-1)/(i-3))%26',
                       '65+((-9223372036854775807-1)%(i-3))%26')
        for expression, mode in ((expr, mode) for expr in expressions for mode in (0, 1, 2, 3)):
            trap = source[:source.index('native main')] + f'''native main {{
                test_mode({mode});let view:int=str_view("");let i:int=0;
                while(i<4){{view=str_view_append_byte(view,{expression});i=i+1;}}
                println(str_view_len(view));return 0;}}'''
            with self.subTest(expression=expression, mode=mode):
                self.assertIn('__forge_view_builder_', self.view_append_c(trap))
                binary = self.compile_program(trap, str(wrapper))
                result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('Forge integer', result.stderr)

    def test_indexed_constants_keep_local_and_call_precedence(self):
        constants = ''.join(f'const K_{i}={i};' for i in range(64))
        warm = ''.join(f'fn warm_{i}():int{{return K_63;}}' for i in range(20))
        self.run_program(constants + warm + '''const TEXT="constant";
fn K_63(value:int):int{return value+1;}
fn show(TEXT:string):string{return TEXT;}
native main{println(warm_19());println(K_63);println(K_63(4));
println(show("parameter"));{let TEXT:int=9;println(TEXT);}println(TEXT);return 0;}
''', '63\n63\n5\nparameter\n9\nconstant\n')

    def test_indexed_forward_and_cyclic_constants_keep_existing_check_rules(self):
        padding = ''.join(f'const K_{i}={i};' for i in range(64))
        self.source.write_text('const FIRST=LAST;' + padding + 'const LAST=42;native main{return FIRST;}')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.source.write_text('const FIRST=LAST;const LAST=FIRST;' + padding + 'native main{return 0;}')
        result = self.invoke(self.source, '--check')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('semantic expression nesting limit exceeded', result.stderr)

    def test_local_type_and_constant_resolution_follow_lexical_scopes(self):
        self.run_program('''const LABEL = "constant";
fn show(value: string): void {
    if (1) { let value: int = 11; println(value); }
    println(value);
}
native main {
    show("parameter");
    { let LABEL: int = 12; println(LABEL); }
    println(LABEL);
    if (0) { let LABEL: int = 13; println(LABEL); }
    else if (1) { println(LABEL); }
    for (let LABEL: int = 0; LABEL < 1; LABEL = LABEL + 1) {
        let LABEL: string = "body";
        println(LABEL);
    }
    println(LABEL);
    return 0;
}
''', '11\nparameter\n12\nconstant\nconstant\nbody\nconstant\n')

    def test_native_os_path_calls_print_strings_and_clean_temp_files(self):
        binary = self.compile_program('''import os; import fs;
native main {
    println(os_executable_path());
    let executable: string = os_executable_path();
    println(executable);
    println(os_temp_file());
    let temporary: string = os_temp_file();
    println(temporary);
    println(fs_exists(temporary));
    println(fs_remove(temporary));
    println(fs_exists(temporary));
    return 0;
}''')
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
        lines = result.stdout.splitlines()
        if len(lines) >= 3:
            # The direct temporary-file call hands its path to the caller.
            direct_temp = Path(lines[2])
            for path_text in lines[2:4]:
                path = Path(path_text)
                if path.is_absolute() and path.name.startswith(('forge-', 'frg')):
                    self.addCleanup(path.unlink, missing_ok=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(len(lines), 7, result.stdout)
        self.assertEqual(lines[:2], [str(binary.resolve()), str(binary.resolve())])
        self.assertTrue(direct_temp.is_file(), result.stdout)
        self.assertEqual(direct_temp.stat().st_size, 0)
        self.assertNotEqual(lines[2], lines[3])
        self.assertFalse(Path(lines[3]).exists())
        self.assertEqual(lines[4:], ['1', '1', '0'])

    def test_string_view_ranges_and_matches(self):
        self.run_program('''import strings;
native main {
    let v: int = str_view("한글😀");
    println(str_view_sub(v, 3, 3));
    println(str_view_sub(v, 6, 9223372036854775807));
    println(str_view_sub(v, 9223372036854775807, 1));
    println(str_view_matches(v, 3, "글"));
    println(str_view_matches(v, 6, "😀!"));
    println(str_view_matches(v, 10, ""));
    println(str_view_matches(v, 11, ""));
    println(str_view_matches(v, -1, ""));
    let b: int = str_builder();
    str_builder_append_view(b, v, 3, 3);
    let snapshot: string = str_builder_finish(b);
    let saved: int = str_view(snapshot);
    str_builder_append_view(b, v, 6, 1);
    str_builder_append_view(b, v, 7, 9223372036854775807);
    println(str_builder_append_view(b, v, -1, 1));
    println(str_builder_append_view(b, v, 0, -1));
    println(str_builder_append_view(b, 0, 0, 1));
    println(str_builder_finish(b));
    let i: int = 0;
    while (i < 1000) { str_builder_append_view(b, saved, 0, 3); i = i + 1; }
    println(str_len(str_builder_finish(b)));
    println(snapshot);
    return 0;
}''', '글\n😀\n\n1\n0\n1\n0\n0\n0\n0\n0\n글😀\n3007\n글\n')

    def test_imported_extern_and_forward_module_calls(self):
        (Path(self.temp.name) / 'bridge.fg').write_text('extern fn fr_os_getenv(name: string): string;\nfn later(): string { return earlier(); }\nfn earlier(): string { return fr_os_getenv("FORGE_MODULE_TEST"); }\nfn number(): int { return 42; }\n')
        binary = self.compile_program('import bridge;\nnative main { println(bridge.later()); println(bridge.number()); bridge.number(); return 0; }')
        import os
        env = dict(os.environ, FORGE_MODULE_TEST='module ffi')
        result = subprocess.run([str(binary)], text=True, capture_output=True, env=env, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, 'module ffi\n42\n')

    def test_distinct_module_symbols_and_quoted_path_basename(self):
        folder = self.source.parent
        (folder / 'user.fg').write_text('fn profile_total():int{return 11;}')
        long_name = 'quarterly_' * 30 + 'result'
        (folder / 'user_profile.fg').write_text(
            'fn total():int{return 27;}'
            f'fn {long_name}(total:int):int{{return total()+total;}}')
        (folder / 'month-end notes.fg').write_text(
            'const PERIOD=2;fn score():int{return PERIOD;}fn read():int{return score();}')
        self.run_program('import user;import user_profile;import "month-end notes.fg";'
                         'native main{let frmod_user_profile_total:int=7;'
                         f'println(user.profile_total()+user_profile.{long_name}(2)+PERIOD);'
                         'println(frmod_user_profile_total);return 0;}', '42\n7\n')

    def test_c_literals_preserve_utf8_bytes_and_line_separators(self):
        text = 'café\u2028끝\u2029'
        self.source.write_text(f'const LABEL="{text}";native main{{println(LABEL);return 0;}}')
        generated = self.source.with_suffix('.c')
        result = self.invoke(self.source, '--emit-c', '-o', generated)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(generated.read_bytes().isascii())
        self.run_program(self.source.read_text(), text + '\n')

    def test_native_module_callbacks_use_declared_ffi_parameter(self):
        work = self.source.parent
        (work / 'quarterly_totals.fg').write_text(
            'extern fn invoke_int(callback:int):int;'
            'fn read(n:int):int{return n+2;}'
            'fn run():int{return invoke_int(read);}')
        bridge = work / 'callback.c'
        bridge.write_text('#include <stdint.h>\n'
                          'typedef int64_t (*Reader)(int64_t);\n'
                          'int64_t invoke_int(int64_t cb){return ((Reader)(intptr_t)cb)(40);}\n'
                          'int64_t invoke_ptr(void *cb){return ((Reader)cb)(19);}\n')
        wrapper = work / 'cc-bridge'
        wrapper.write_text('#!/usr/bin/env python3\nimport os,sys\n'
                           f'cc={config.cc!r}\n'
                           f'extra=["-Werror=int-conversion"] if "-c" in sys.argv else [{str(bridge)!r}]\n'
                           'os.execv(cc,[cc,*extra,*sys.argv[1:]])\n')
        wrapper.chmod(0o755)
        binary = self.compile_program(
            'import quarterly_totals;extern fn invoke_ptr(callback:ptr):int;'
            'native main{println(quarterly_totals.run());'
            'println(invoke_ptr(quarterly_totals.read));}', str(wrapper))
        result = subprocess.run([binary], capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, '42\n21\n')

    def test_distinct_library_header_guards_preserve_source_case(self):
        work = self.source.parent
        archives = []
        for index, name in enumerate(('ledger', 'Ledger')):
            self.source.write_text(f'library {name}{{export fn value():int{{return next_value();}}'
                                   f'export fn next_value():int{{return {index};}}}}')
            archive, header = work / f'lib{index}.a', work / f'library{index}.h'
            result = self.invoke('--lib', self.source, '-o', archive, '--header', header,
                                 '--forge-root', config.root, '--cc', config.cc)
            self.assertEqual(result.returncode, 0, result.stderr)
            archives.append(archive)
        client = work / 'client.c'
        client.write_text('#include "library0.h"\n#include "library1.h"\n'
                          'int main(void){return frlib_Ledger_value()-frlib_ledger_value()!=1;}')
        binary = work / 'client'
        subprocess.run([config.cc, '-Werror=implicit-function-declaration', client, *archives,
                        '-o', binary], check=True, timeout=20)
        subprocess.run([binary], check=True, timeout=10)

    def test_string_escapes_and_multiline_literals(self):
        self.run_program(r'''native main {
            println("{\"status\":\"ok\"}");
            println("a\nb\tc\\d");
            println("first
second");
            return 0;
        }''', '{"status":"ok"}\na\nb\tc\\d\nfirst\nsecond\n')

    def test_library_literal_bytes_across_output_chunks(self):
        work = self.source.parent
        prefix = 'x' * 250
        self.source.write_text('library data {export fn value():string{return "' +
                               prefix + r'??=\0' + '7é' + r'\"\\\n' + '";}}')
        archive, header = work / 'libdata.a', work / 'data.h'
        result = self.invoke('--lib', self.source, '-o', archive, '--header', header,
                             '--forge-root', config.root, '--cc', config.cc)
        self.assertEqual(result.returncode, 0, result.stderr)
        client = work / 'client.c'
        client.write_text('''#include "data.h"
#include <string.h>
int main(void) {
    const unsigned char suffix[] = {63, 63, 61, 0, 55, 195, 169, 34, 92, 10, 0};
    const char *value = frlib_data_value();
    for (int i = 0; i < 250; i++) if (value[i] != 'x') return 1;
    return memcmp(value + 250, suffix, sizeof(suffix)) != 0;
}
''')
        binary = work / 'client'
        subprocess.run([config.cc, client, archive, '-o', binary], check=True, timeout=20)
        subprocess.run([binary], check=True, timeout=10)

    def test_multiply_zero_preserves_value_and_side_effects(self):
        self.run_program('''
fn zero(x: int): int { return x * 0; }
fn effect(): int { println(91); return 7; }
native main {
    println(zero(7));
    println(0 * effect());
    println(effect() * 0);
    return 0;
}
''', '0\n91\n0\n91\n0\n')

    def test_coroutine_multiple_and_nested_yields(self):
        self.run_program('''process main {
    coroutine task() {
        let x: int = 0;
        println(1); yield;
        if (x == 0) { println(2); yield; println(3); }
        while (x < 2) { x = x + 1; yield; println(x + 3); }
        yield; println(6);
    }
    spawn task();
}
''', '1\n2\n3\n4\n5\n6\n')

    def test_coroutine_initializers_run_once(self):
        for pause in ['', 'yield;']:
            with self.subTest(pause=pause):
                self.run_program('''
fn effect(): int { println(91); return 7; }
process main {
    coroutine task() { let x: int = effect(); ''' + pause + ''' println(x); }
    spawn task();
}
''', '91\n7\n')

    def test_mailbox_receive_and_forward_spawn(self):
        source = '''process main {
    coroutine reader() {
        let n:int = recv();
        println(n);
        spawn finish();
    }
    coroutine finish() { println("done"); }
    coroutine sender(dst:int) { send dst, Number, 42; }
    spawn reader();
    spawn sender(process_self());
}'''
        generated = self.view_append_c(source)
        self.assertIn('return FR_CORO_WAITING_RECV;', generated)
        self.run_program(source, '42\ndone\n')

    def test_implicit_io_prints_in_a_receiving_coroutine(self):
        source = """process main {
            coroutine read() {
                print("value"); print_str("="); print_int(recv()+1); println();
                eprint("done"); eprintln("!");
            }
            spawn read(); send process_self(), Number, 41;
        }"""
        binary = self.compile_program(source)
        result = subprocess.run([binary], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "value=42\n")
        self.assertEqual(result.stderr, "done!\n")

    def test_declared_println_receives_arguments_before_call(self):
        self.run_program("""import io;
            fn tick(n:int):int { print("t"); print_int(n); print(";"); return n; }
            fn println(a:int,b:int):int {
                print("r"); print_int(a); print(","); print_int(b); print(";");
                return a+b;
            }
            process main {
                coroutine read() {
                    println(tick(10)+recv(),tick(20)+recv());
                    let n:int=println(tick(30)+recv(),tick(40)+recv()); print_int(n);
                }
                spawn read();
                send process_self(), Number, 1; send process_self(), Number, 2;
                send process_self(), Number, 3; send process_self(), Number, 4;
            }""", "t10;t20;r11,22;t30;t40;r33,44;77")

    def test_nested_receives_across_coroutine_group_boundary(self):
        padding = ''.join(f'coroutine empty{i}() {{}}\n' for i in range(31))
        self.run_program('fn report(value:int):void { if(value==42){println();} }\n'
                         'process main {' + padding + """
            coroutine before() { report(recv() + 1); }
            coroutine after() { report(recv() + 1); }
            spawn before();
            spawn after();
            send process_self(), Number, 41;
            send process_self(), Number, 41;
        }""", '\n\n')

    def test_nested_receives_preserve_effects_and_resume_control_flow(self):
        # Force scheduler turns between messages, including after loop continue.
        values = [3, 7, 1, 8, 0, 1, 4, 1, 7, 0, 10, 13]
        sends = '\n'.join(f'send dst, Number, {n}; k=0; '
                          'while(k<2400){yield;k=k+1;}' for n in values)
        source = '''
fn effect(n:int):int {println(n);return n;}
process main {
    coroutine reader() {
        println("p",effect(2)+recv(),recv());
        if ((false && recv()>0) || (true || recv()>0)) { println("s"); }
        let sum:int=0;
        while(recv()>0) { sum=sum+recv(); }
        println(sum);
        for(let i:int=0;recv()>0;i=recv()+1){println(i);continue;}
        match recv()+1 { 11=>{println(11);} _=>{println("wrong");} }
        spawn finish(effect(9),recv()+1);
    }
    coroutine finish(a:int,b:int){println(a+b);}
    coroutine sender(dst:int){let k:int=0;''' + sends + '''}
    spawn reader();
    spawn sender(process_self());
}'''
        binary = self.compile_program(source)
        options = {}
        if hasattr(os, 'sched_getaffinity'):
            cpu = min(os.sched_getaffinity(0))
            options['preexec_fn'] = lambda: os.sched_setaffinity(0, {cpu})
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10, **options)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, 'p2\n57\ns\n8\n0\n5\n11\n9\n23\n')

    def test_process_lookup_preserves_first_duplicate_and_skips_missing_children(self):
        declarations = ''.join(f'process P{i} {{}}\n' for i in range(48))
        self.source.write_text(declarations + 'process repeat {} process repeat {}\n'
                               + 'process main {' + 'process_id(P47);' * 8
                               + 'process_id(repeat);}\n'
                               + 'supervisor team { repeat; absent; P47; }')
        output = self.source.with_suffix('.c')
        result = self.invoke('--emit-c', '-o', output, self.source)
        self.assertEqual(result.returncode, 0, result.stderr)
        generated = output.read_text()
        self.assertRegex(generated, r'\(\(int64_t\)\(intptr_t\)\w+p48\);')
        links = [line.strip() for line in generated.splitlines() if 'fr_supervisor_add_child(' in line]
        self.assertEqual(links, ['fr_supervisor_add_child(sup_team, proc_repeat);',
                                 'fr_supervisor_add_child(sup_team, proc_P47);'])

    def test_receive_owned_string_between_processes(self):
        self.run_program('''import strings;
process main {
    coroutine ask() {
        own let text:string=str_concat("mail","box");
        send process_id(echo), Text, move text;
        println("reply ",recv_string());
    }
    spawn ask();
}
process echo {
    coroutine reply() {
        own let text:string=recv_string();
        send process_id(main), Text, move text;
    }
    spawn reply();
}''', 'reply mailbox\n')

    def test_receive_string_rejects_scalar_and_respects_function_resolution(self):
        binary = self.compile_program('''process main {
            coroutine inbox(){println(recv_string());println("unreachable");}
            send process_self(),Number,7; spawn inbox();
        }''')
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
        self.assertEqual(result.stdout, '')
        self.assertIn('recv_string expected a string message', result.stderr)
        self.run_program('fn recv_string(n:int):int{return n;} native main{println(recv_string(7));}',
                         '7\n')
        for source, reason in (
            ('native main {recv_string();}', 'requires coroutine context'),
            ('process main {coroutine f(){recv_string(1);}}', 'wrong argument count'),
        ):
            self.source.write_text(source)
            result = self.invoke(self.source, '--check')
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(reason, result.stderr)

    def test_scoped_coroutine_loop_and_match_across_real_suspensions(self):
        self.run_program('''process main {
    coroutine work(x:int) {
        for(let i:int=0;i<4;i=i+1) {
            match i {
                1 => { continue; }
                3 => { break; }
                _ => {
                    let x:int=x+i;
                    let k:int=0;
                    while(k<2400) { yield; k=k+1; }
                    println(x);
                }
            }
        }
        println(x);
    }
    spawn work(8);
}''', '8\n10\n8\n')

    def test_coroutine_frame_respects_block_arm_and_loop_scopes(self):
        source = '''process main { coroutine job(seed:int) {
            { let retired:int=seed+20; println(retired); }
            let keep:int=seed+1;
            match seed {
                0 => { let scratch:int=keep+30; println(scratch); }
                _ => { let keep:int=keep+40; let t:int=0;
                       while(t<2400){yield;t=t+1;} println(keep); }
            }
            for(let i:int=0;i<2;i=i+1) {
                { let dead:int=i+10; println(dead); }
                let t:int=0; while(t<2400){yield;t=t+1;} println(i);
            }
            println(keep);
        } spawn job(1); }'''
        self.run_program(source, '21\n42\n10\n0\n11\n1\n2\n')
        generated = self.view_append_c(source)
        for slot in (0, 2, 4, 5, 6, 8):
            self.assertIn(f'    int64_t _v{slot};\n', generated)
        for slot in (1, 3, 7):
            self.assertNotIn(f'    int64_t _v{slot};\n', generated)

    def test_coroutine_frame_bounds_additional_stack_storage(self):
        scalars = ''.join(f'let n{i}:int={i};' for i in range(513))
        source = ('struct Packet{value:int;}process main{coroutine job(){'
                  '{let p:Packet;' + scalars + '}yield;}}')
        generated = self.view_append_c(source)
        self.assertIn('    Packet _v0;\n', generated)
        self.assertNotIn('    int64_t _v512;\n', generated)
        self.assertIn('    int64_t _v513;\n', generated)

    def test_stateless_coroutine_spawns_without_a_frame_allocation(self):
        source = '''process main { coroutine job() { yield; println(recv()); }
            spawn job(); send process_self(), Number, 42; }'''
        self.run_program(source, '42\n')
        self.assertIn('_run, NULL, 0))', self.view_append_c(source))

    def test_two_processes_exchange_handles_and_values(self):
        self.run_program('''process main {
            coroutine inbox() { let n:int=recv(); println(n); }
            spawn inbox();
            send process_id(echo), ReplyTo, process_self();
        }
        process echo {
            coroutine inbox() { let dst:int=recv(); send dst, Answer, 42; }
            spawn inbox();
        }''', '42\n')

    def test_on_receive_drains_fifo_and_snapshots_child_strings(self):
        source = '''process main {
            coroutine answer() { let n:int=recv(); println(n); }
            spawn answer();
            send process_id(echo), Number, 10;
            send process_id(echo), Number, 20;
        }
        process echo {
            on receive(n:int) {
                if(n==10){println(10);}
                if(n==20){println(20); own let text="message";send process_id(next),Text,move text;}
            }
        }
        process next {
            coroutine finish(text:string){ yield; println(text); send process_id(main),Number,42; }
            on receive(text:string){spawn finish(text);}
        }'''
        header = (Path(config.root) / 'include' / 'forge_runtime.h').read_text()
        if 'FR_HAS_MESSAGE_HANDLERS' in header:
            self.run_program(source, '10\n20\nmessage\n42\n')
            self.run_program('''process main { send process_id(flag), Yes, 4294967296; }
                process flag { on receive(value:bool) { println(value); } }''', '1\n')
        else:
            self.source.write_text(source)
            result = self.invoke(self.source, '-o', self.source.with_suffix('.exe'), '--cc', config.cc,
                                 '--forge-root', config.root, '--lib-dir', config.lib_dir)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('on receive requires a Forge runtime with message handler support', result.stderr)

    def test_coroutine_stack_temporaries_allow_same_named_functions(self):
        self.run_program('''fn _v0():int { return 20; }
            fn __forge_tmp0_v1():int { return 22; }
            fn arg0():int { return 0; } fn init():int { return arg0(); }
            fn __forge_move_string():int { return 0; }
            fn st():int { return __forge_move_string(); } fn __msg():int { return st(); }
            process main{coroutine task(v:int){let z:int=init()+arg0();
                yield; let x:int=_v0(); let y:int=__forge_tmp0_v1(); println(x+y+st()+__msg()+z+v);
            } spawn task(0);}''', '42\n')

    def test_coroutine_return_evaluates_expression_once(self):
        self.run_program('''process main { coroutine job() {
            yield; return println(7);
        } spawn job(); }''', '7\n')
        source = '''fn finish():int { println(9); return 42; }
            process main { coroutine job(){ yield; return finish(); } spawn job(); }'''
        self.run_program(source, '9\n')
        self.assertNotIn('int64_t result;', self.view_append_c(source))

    def test_capture_layout_is_emitted_once_per_needed_struct(self):
        numeric = self.view_append_c('process main{coroutine job(n:int){yield;println(n);}spawn job(1);}')
        self.assertNotIn('qsort(captures', numeric)
        records = self.view_append_c('''struct Box { text:string; }
            process main {
                coroutine one(p:Box){println(p.text);}
                coroutine two(p:Box){yield;println(p.text);}
            }''')
        self.assertEqual(records.count('offsetof(Box, text)'), 1)

    def test_await_suspends_until_socket_is_readable(self):
        with socket.socket() as server:
            server.bind(('127.0.0.1', 0))
            server.listen(1)
            server.settimeout(8)
            port = server.getsockname()[1]
            binary = self.compile_program('''
import tcp;
process main {
    coroutine wait(port: int) {
        let client: int = tcp_connect("127.0.0.1", port);
        await client;
        println("ready");
        tcp_close(client);
    }
    spawn wait(''' + str(port) + ''');
}
''')
            child = subprocess.Popen([str(binary)], stdout=subprocess.PIPE,
                                     stderr=subprocess.PIPE, text=True)
            try:
                connection, _ = server.accept()
                with connection:
                    with self.assertRaises(subprocess.TimeoutExpired):
                        child.communicate(timeout=0.2)
                    connection.sendall(b'wake')
                    stdout, stderr = child.communicate(timeout=8)
                self.assertEqual(child.returncode, 0, stderr)
                self.assertEqual(stdout, 'ready\n')
            finally:
                if child.poll() is None:
                    child.kill()
                child.communicate()

    def test_float_literals_keep_precision_and_floating_type(self):
        self.run_program('''
fn two(): int { return 2; }
fn precise(): float { return 1.2345678901234567; }
native main {
    if (5.0 / two() != 2.5) { return 1; }
    if (precise() < 1.234567890123456) { return 2; }
    if (precise() > 1.234567890123457) { return 3; }
    return 0;
}
''', '')

    def test_wide_integer_literals_and_minimum(self):
        self.run_program('''
fn two(): int { return 2; }
native main {
    println(2147483647 * two());
    println(-9223372036854775807 - 1);
    println(-7 / 3);
    println(-7 % 3);
    return 0;
}
''', '4294967294\n-9223372036854775808\n-2\n-1\n')

    def test_unsafe_constant_arithmetic_does_not_crash_compiler(self):
        for expression in ['9223372036854775807 + 1', '-9223372036854775807 - 2',
                           '9223372036854775807 * 2',
                           '(-9223372036854775807 - 1) / -1',
                           '(-9223372036854775807 - 1) % -1', '1 / 0', '1 % 0']:
            with self.subTest(expression=expression):
                self.source.write_text('native main { let x: int = ' + expression + '; return 0; }')
                result = self.invoke(self.source, '--check')
                self.assertEqual(result.returncode, 0, result.stderr)

    def test_out_of_range_literal_is_rejected(self):
        for literal in ['9223372036854775808', '9' * 100, '1' + '0' * 310 + '.0']:
            with self.subTest(literal=literal):
                self.source.write_text('native main { let x: int = ' + literal + '; }')
                result = self.invoke(self.source, '--check')
                self.assertEqual(result.returncode, 1)
                self.assertIn('numeric literal out of range', result.stderr)

    def test_long_valid_literal_is_not_truncated(self):
        self.run_program('native main { println(' + '0' * 100 + '7); return 0; }', '7\n')

    def test_cli_rejects_unknown_and_incomplete_options(self):
        self.source.write_text('native main { return 0; }')
        for option in ['--unknown', '-o', '--cc', '--header', '--forge-root', '--lib-dir', '-I', '-l']:
            with self.subTest(option=option):
                result = self.invoke(self.source, option)
                self.assertEqual(result.returncode, 1)
                self.assertIn('option', result.stderr)
        result = self.invoke(self.source, '--check', self.source)
        self.assertEqual(result.returncode, 1)
        self.assertIn('multiple input', result.stderr)
        self.assertEqual(self.invoke('--help').returncode, 0)

    def test_module_search_after_many_dependencies(self):
        directories = []
        for number in range(65):
            directory = self.source.parent / f"dependency_{number}"
            directory.mkdir()
            directories.extend(['-I', str(directory)])
        (self.source.parent / 'dependency_64' / 'tail.fg').write_text('fn value(): int { return 42; }')
        self.source.write_text('import tail; native main { println(tail.value()); return 0; }')
        binary = self.source.parent / 'many_dependencies'
        result = self.invoke(self.source, '-o', binary, *directories,
                             '--cc', config.cc, '--forge-root', config.root,
                             '--lib-dir', config.lib_dir)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(subprocess.check_output([str(binary)], text=True), '42\n')

    def test_cli_bounds_repeated_include_and_library_options(self):
        self.source.write_text('native main { return 0; }')
        for option, value, limit in [('-I', config.root, 256), ('-l', 'test', 32)]:
            with self.subTest(option=option):
                accepted = self.invoke(self.source, '--check', *([option, value] * limit))
                self.assertEqual(accepted.returncode, 0, accepted.stderr)
                rejected = self.invoke(self.source, '--check', *([option, value] * (limit + 1)))
                self.assertEqual(rejected.returncode, 1)
                self.assertIn(f'maximum {limit}', rejected.stderr)


if __name__ == '__main__':
    unittest.main()
