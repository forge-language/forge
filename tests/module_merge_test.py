import json
import pathlib
import subprocess
import sys
import tempfile
import unittest

FORGE = pathlib.Path(sys.argv.pop(1)).resolve()


class ModuleMergeTest(unittest.TestCase):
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
