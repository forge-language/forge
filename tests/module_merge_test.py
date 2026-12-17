import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

FORGE = pathlib.Path(sys.argv.pop(1)).resolve()


class ModuleMergeTest(unittest.TestCase):
    def test_qualified_library_calls_preserve_same_named_source_precedence(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            entry = root / 'library.fg'
            generated = root / 'library.c'
            (root / 'named.fg').write_text('fn value():int{return 31;}')
            library = ('library named {export fn value():int{return 73;}'
                       'export fn self():int{return named.value();}}')
            for imports, call in [('', 'frlib_named_value'), ('import "named.fg";', 'frmod_named_value')]:
                with self.subTest(imports=imports):
                    entry.write_text(imports + library)
                    subprocess.run([FORGE, '--lib', entry, '--emit-c', '-o', generated,
                                    '--header', root / 'library.h'], check=True, timeout=10)
                    self.assertIn('return ' + call + '();', generated.read_text())

    def test_symbols_mode_checks_bodies_and_takes_precedence_over_output(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            source = root / 'main.fg'
            (root / 'helper.fg').write_text('fn twice(n:int):int{return n*2;}')
            source.write_text('import helper;const N=3*4;native main{println(helper.twice(N));}')
            output = root / 'unused.c'
            command = [FORGE, source, '--symbols-json', '--check', '--emit-c', '-o', output,
                       '--diagnostics-json']
            result = subprocess.run(command, check=True, capture_output=True, timeout=10)
            self.assertEqual(json.loads(result.stdout), [
                {'kind': 'const', 'name': 'N'}, {'kind': 'native', 'name': 'main'},
                {'kind': 'function', 'name': 'twice', 'container': 'helper'},
            ])
            (root / 'helper.fg').write_text('fn twice(n:int):int{return missing;}')
            result = subprocess.run(command, capture_output=True, timeout=10)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(result.stdout, b'')
            self.assertEqual(json.loads(result.stderr)['phase'], 'semantic')
            self.assertFalse(output.exists())

    def test_transitive_imports_keep_first_merge_order(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / 'libforge_opaque.a').write_bytes(b'!<arch>\n')
            modules = [f'unit{i}' for i in range(64)]
            for module in modules:
                (root / f'{module}.fg').write_text('import time;import strings;import opaque;import fs;')
            source = root / 'main.fg'
            source.write_text('import time;import time;' + ''.join(f'import {m};' for m in modules)
                              + 'native main{}')
            out = root / 'main.c'
            subprocess.run([FORGE, source, '--lib-dir', root, '--emit-c', '-o', out],
                           check=True, timeout=20)
            headers = ['#include "forge/time.h"', '#include "forge/string.h"',
                       '#include "opaque.h"', '#include "forge/fs.h"']
            self.assertEqual([line for line in out.read_text().splitlines() if line in headers],
                             [headers[0], *headers])

    def test_alternating_namespaces_keep_their_signatures(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / 'left.fg').write_text('fn value():int{return 1;}')
            (root / 'right.fg').write_text('fn value():string{return "two";}')
            source = root / 'main.fg'
            source.write_text('import left;import right;native main{let a:int=left.value();'
                              'let b:string=right.value();a=left.value();b=right.value();}')
            subprocess.run([FORGE, source, '--check'], check=True, timeout=10)

    def test_ordinary_import_after_explicit_source_still_checks_for_archive(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / 'vendor').mkdir()
            (root / 'vendor/leaf.fg').write_text('fn chosen():int{return 3;}')
            (root / 'leaf.fg').write_text('fn other():int{return 8;}')
            (root / 'first.fg').write_text('import "vendor/leaf.fg";')
            (root / 'second.fg').write_text('import leaf;import leaf;')
            entry = root / 'main.fg'
            entry.write_text('import first;import second;native main{return leaf.chosen();}')
            archive = root / 'libforge_leaf.a'
            archive.write_bytes(b'!<arch>\n')
            out = root / 'main.c'
            command = [FORGE, entry, '--lib-dir', root, '--emit-c', '-o', out]
            subprocess.run(command, check=True, timeout=10)
            generated = out.read_text()
            self.assertIn('frmod_leaf_chosen()', generated)
            self.assertNotIn('#include "leaf.h"', generated)

            archive.unlink()
            result = subprocess.run(command, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 1)
            self.assertIn("conflicting paths for module 'leaf'", result.stderr)

    def test_transitive_quoted_module_keeps_its_namespace(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / 'pieces').mkdir()
            (root / 'pieces' / 'leaf.fg').write_text('fn answer():int{return 42;}')
            (root / 'left.fg').write_text('import "pieces/leaf.fg";fn get():int{return leaf.answer();}')
            (root / 'right.fg').write_text('import "pieces/./leaf.fg";fn get():int{return leaf.answer();}')
            source = root / 'main.fg'
            source.write_text('import left;import right;native main{println(left.get()+right.get());}')
            symbols = subprocess.run([FORGE, source, '--symbols-json'], capture_output=True,
                                     text=True, check=True, timeout=20)
            leaves = [s['name'] for s in json.loads(symbols.stdout) if s.get('container') == 'leaf']
            self.assertEqual(leaves, ['answer'])
            binary = root / 'main'
            subprocess.run([FORGE, source, '-o', binary, '--forge-root', FORGE.parent.parent],
                           check=True, timeout=30)
            self.assertEqual(subprocess.check_output([binary], timeout=10), b'84\n')

    def test_nested_name_precedes_flat_name_in_a_later_include_directory(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            first, second = root / 'first', root / 'second'
            (first / 'packet').mkdir(parents=True)
            second.mkdir()
            (first / 'packet' / 'packet.fg').write_text('fn early_nested():int{return 1;}')
            (second / 'packet.fg').write_text('fn late_flat():int{return 2;}')
            source = root / 'main.fg'
            source.write_text('import packet;native main{}')
            for expected in ('early_nested', 'early_flat'):
                if expected == 'early_flat':
                    (first / 'packet.fg').write_text('fn early_flat():int{return 3;}')
                result = subprocess.run([FORGE, source, '-I', str(first) + '/', '-I', second,
                                         '--symbols-json'], capture_output=True, text=True,
                                        check=True, timeout=20)
                names = [s['name'] for s in json.loads(result.stdout) if s.get('container') == 'packet']
                self.assertEqual(names, [expected])

    def test_conflicting_module_paths_are_reported_even_during_loading(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            for part in ('first', 'second'):
                (root / part).mkdir()
                (root / part / 'common.fg').write_text('fn value():int{return 1;}')
            entry = root / 'main.fg'
            for nested in (False, True):
                with self.subTest(nested=nested):
                    second = 'import "second/common.fg";'
                    entry.write_text('import "first/common.fg";' + ('' if nested else second) + 'native main{}')
                    if nested:
                        (root / 'first/common.fg').write_text(second)
                    result = subprocess.run([FORGE, entry, '--check'], capture_output=True,
                                            text=True, timeout=10)
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertIn("conflicting paths for module 'common'", result.stderr)
                    self.assertIn('first/common.fg', result.stderr)
                    self.assertIn('second/common.fg', result.stderr)

    def test_absolute_import_selects_the_named_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            leaf = root / 'leaf.fg'
            leaf.write_text('fn value():int{return 1;}')
            source = root / 'main.fg'
            source.write_text(f'import "{leaf.as_posix()}";native main{{return leaf.value()-1;}}')
            result = subprocess.run([FORGE, source, '--check'], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)

    def test_failed_imported_read_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            (root / 'unreadable.fg').mkdir()
            source = root / 'main.fg'
            source.write_text('import "unreadable.fg"; native main {}')
            result = subprocess.run([str(FORGE), str(source), '--check'],
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn('cannot read module', result.stderr)
            self.assertNotIn('out of memory', result.stderr)

    def test_deep_import_chain_is_rejected_before_stack_exhaustion(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            for index in range(66):
                (root / f'm{index}.fg').write_text(f'import m{index+1};' if index < 65 else '')
            source = root / 'main.fg'
            source.write_text('import m0; native main {}')
            result = subprocess.run([str(FORGE), str(source), '--check'],
                                    capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn('module import nesting too deep', result.stderr)

    def test_many_declarations_and_mixed_forward_functions(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            parts = []
            for i in range(600):
                parts += [f'extern fn external_{i}(value: int): int;',
                          f'fn value_{i}(): int {{ return {i}; }}',
                          f'const CONST_{i} = {i};']
            parts += ['struct Item { value: int; }',
                      'enum Choice { First; Second; }',
                      'fn first(): int { return last() + value_0() + value_123() + CONST_123; }',
                      'fn last(): int { return value_599() + CONST_599; }']
            (root / 'large.fg').write_text('\n'.join(parts))
            (root / 'main.fg').write_text('import large; native main { println(large.first()); return 0; }')
            result = subprocess.run([str(FORGE), str(root / 'main.fg'),
                                     '-o', str(root / 'main'), '--forge-root',
                                     str(FORGE.parent.parent),
                                     '--lib-dir', str(FORGE.parent.parent / 'lib')],
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = subprocess.run([str(root / 'main')], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, '1444\n')


if __name__ == '__main__':
    unittest.main()
