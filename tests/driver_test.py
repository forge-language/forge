"""Verify the native compiler's default output and relocatable install layout."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

parser = argparse.ArgumentParser()
parser.add_argument('--forge', type=Path, required=True)
parser.add_argument('--root', type=Path, required=True)
parser.add_argument('--lib-dir', type=Path, required=True)
parser.add_argument('--cc', required=True)
config, remaining = parser.parse_known_args()
sys.argv = [sys.argv[0], *remaining]


class DriverTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='forge driver ')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / 'hello world.fg'
        self.source.write_text('native main { println("native"); return 0; }')

    def compile(self, *extra, env=None, cwd=None):
        return subprocess.run([str(config.forge.resolve()), str(self.source), '--cc', config.cc,
                               '--forge-root', str(config.root.resolve()),
                               '--lib-dir', str(config.lib_dir.resolve()), *extra],
                              cwd=cwd or self.root, env=env, capture_output=True, text=True, timeout=30)

    def test_default_basename_in_working_directory(self):
        result = self.compile()
        self.assertEqual(result.returncode, 0, result.stderr)
        binary = self.root / ('hello world.exe' if os.name == 'nt' else 'hello world')
        self.assertEqual(subprocess.check_output([str(binary)], text=True), 'native\n')
        self.assertIn('native main', self.source.read_text())

    def test_explicit_root_overrides_environment(self):
        result = self.compile(env={**os.environ, 'FORGE_ROOT': str(self.root / 'missing')})
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_symbols_json_reports_output_errors_without_affecting_check(self):
        result = self.compile('--symbols-json')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(json.loads(result.stdout), [{'kind': 'native', 'name': 'main'}])

        checked = self.compile('--check')
        self.assertEqual((checked.returncode, checked.stdout), (0, ''), checked.stderr)

        blocked = self.root / 'read only stdout'
        blocked.write_bytes(b'')
        with blocked.open('rb') as stdout:
            failed = subprocess.run([config.forge, self.source, '--symbols-json'], stdout=stdout,
                                    stderr=subprocess.PIPE, text=True, timeout=30)
        self.assertNotEqual(failed.returncode, 0)
        self.assertIn('failed to write document symbols', failed.stderr)

    def sdk_libraries(self):
        directory = self.root / 'installed libraries'
        directory.mkdir()
        for name in ('libforge_runtime.a', 'libforge_std.a'):
            shutil.copy2(config.lib_dir / name, directory / name)
        return directory

    def test_sdk_link_manifest_preserves_complete_paths_and_lines(self):
        libs = self.sdk_libraries()
        dependencies = self.root / 'optional toolchain libraries'
        if os.name != 'nt':
            while len(str(dependencies)) < 520:
                dependencies /= 'nested dependency directory'
        dependencies.mkdir(parents=True)
        implementation = self.root / 'sdk.c'
        implementation.write_text('#include <stdint.h>\nint64_t sdk_value(void) { return 42; }\n')
        obj, archive = self.root / 'sdk.o', dependencies / 'sdk helper.a'
        subprocess.run([config.cc, '-c', implementation, '-o', obj], check=True, capture_output=True)
        subprocess.run(['ar', 'rcs', archive, obj], check=True, capture_output=True)
        comment = '# ' + 'optional system library ' * 35
        (libs / 'forge.link').write_bytes((comment + '\r\n-lm -lm\r\n' + str(archive)).encode())
        self.source.write_text('extern fn sdk_value(): int; native main { println(sdk_value()); return 0; }')
        exe = self.root / ('linked.exe' if os.name == 'nt' else 'linked')
        result = self.compile('--lib-dir', str(libs), '--forge-root', str(config.root.resolve()),
                              '-o', str(exe))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(subprocess.check_output([str(exe)], text=True), '42\n')
        archive.unlink()
        result = self.compile('--lib-dir', str(libs), '-o', str(exe))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(archive.name, result.stderr)
        self.assertEqual(subprocess.check_output([str(exe)], text=True), '42\n')

    def test_unreadable_link_manifest_reports_path_and_keeps_output(self):
        libs = self.sdk_libraries()
        (libs / 'forge.link').mkdir()
        exe = self.root / ('linked.exe' if os.name == 'nt' else 'linked')
        exe.write_bytes(b'previous build')
        # A child can briefly retain its working directory on Windows after exit.
        result = self.compile('--lib-dir', str(libs), '-o', str(exe), cwd=self.root.parent)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('forge.link', result.stderr)
        self.assertEqual(exe.read_bytes(), b'previous build')

    def test_native_compiler_exit_status_is_preserved(self):
        source = self.root / 'compiler_status.c'
        source.write_text('int main(void) { return 23; }\n')
        cc = self.root / ('compiler_status.exe' if os.name == 'nt' else 'compiler_status')
        subprocess.run([config.cc, source, '-o', cc], check=True, capture_output=True)
        output = self.root / ('app.exe' if os.name == 'nt' else 'app')
        self.assertEqual(self.compile('--cc', str(cc), '-o', str(output)).returncode, 23)
        self.source.write_text('library example { export fn value(): int { return 1; } }')
        result = self.compile('--cc', str(cc), '--lib', '-o', str(self.root / 'example.a'),
                              '--header', str(self.root / 'example.h'))
        self.assertEqual(result.returncode, 23)

    def test_coroutine_mailbox_and_local_move_from_spaced_paths(self):
        self.source.write_text('''process main {
            coroutine reader() {
                let number: int = recv();
                spawn finish(number);
            }
            coroutine finish(number: int) {
                own let payload: string = "before yield";
                own let held: string = move payload;
                for (let i: int = 0; i < 3; i = i + 1) {
                    match i {
                        1 => { continue; }
                        2 => { break; }
                        _ => {
                            let k: int = 0;
                            while (k < 2400) { yield; k = k + 1; }
                            println(held);
                            println(number);
                        }
                    }
                }
                send 0, Drop, move held;
            }
            coroutine sender(dst: int) { send dst, Number, 42; }
            spawn reader();
            spawn sender(process_self());
        }''')
        binary = self.root / ('actor task.exe' if os.name == 'nt' else 'actor task')
        result = self.compile('-o', str(binary))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(subprocess.check_output([str(binary)], text=True, timeout=10),
                         'before yield\n42\n')

    def test_native_thread_module_resolves_runtime_archive(self):
        self.source.write_text('import thread; native main { println(thread_cpu_count()); return 0; }')
        # The stdlib thread object calls back into runtime. Also rebuild an
        # existing output to ensure its identity differs from the input file.
        for _ in range(2):
            result = self.compile()
            self.assertEqual(result.returncode, 0, result.stderr)
        binary = self.root / ('hello world.exe' if os.name == 'nt' else 'hello world')
        self.assertGreater(int(subprocess.check_output([str(binary)], text=True)), 0)

    @unittest.skipIf(os.name == 'nt', 'uses POSIX printf')
    def test_proc_run_cmd_captures_output_without_a_shell(self):
        marker = self.root / 'shell-ran'
        self.source.write_text(
            'import os; import proc; native main {\n'
            '    let cmd: int = os_command("printf");\n'
            '    os_command_arg(cmd, "%s|");\n'
            '    os_command_arg(cmd, "a b;$(x)");\n'
            '    let rc: int = proc_run_cmd(cmd);\n'
            '    os_command_free(cmd);\n'
            '    println(rc);\n'
            '    println(proc_output());\n'
            f'    let bad: int = os_command("echo hi; touch {marker}");\n'
            '    println(proc_run_cmd(bad));\n'
            '    os_command_free(bad);\n'
            '    return 0;\n'
            '}\n')
        result = self.compile()
        self.assertEqual(result.returncode, 0, result.stderr)
        run = subprocess.run([str(self.root / 'hello world')], capture_output=True,
                             text=True, timeout=10)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual(run.stdout, '0\na b;$(x)|\n127\n')
        self.assertEqual(run.stderr, '')
        self.assertFalse(marker.exists())

    def test_input_alias_cannot_be_overwritten(self):
        original = self.source.read_bytes()
        alias = self.root / 'alias.c'
        os.link(self.source, alias)
        for path in [self.source, alias]:
            result = self.compile('--emit-c', '-o', str(path))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('overwrite input', result.stderr)
            self.assertEqual(self.source.read_bytes(), original)

    def test_imported_input_cannot_be_overwritten(self):
        imported = self.root / 'helper.fg'
        imported.write_text('fn answer(): int { return 42; }')
        self.source.write_text('import helper; native main { println(helper.answer()); return 0; }')
        original = imported.read_bytes()
        result = self.compile('--emit-c', '-o', str(imported))
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('overwrite input', result.stderr)
        self.assertEqual(imported.read_bytes(), original)

    def test_library_output_and_header_alias_cannot_be_overwritten(self):
        self.source.write_text('library example { export fn value(): int { return 1; } }')
        output = self.root / 'result.c'
        output.write_text('existing artifact')
        alias = self.root / 'result.h'
        os.link(output, alias)
        for header in (output, alias):
            result = self.compile('--lib', '--emit-c', '-o', str(output), '--header', str(header))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(output.read_text(), 'existing artifact')
            self.assertEqual(alias.read_text(), 'existing artifact')

    def test_failed_link_preserves_executable(self):
        exe = self.root / ('app.exe' if os.name == 'nt' else 'app')
        built = self.compile('-o', str(exe))
        self.assertEqual(built.returncode, 0, built.stderr)
        original = exe.read_bytes()
        failed = self.compile('-o', str(exe), '-l', 'forge_driver_absent_library')
        self.assertNotEqual(failed.returncode, 0, failed.stderr)
        self.assertEqual(exe.read_bytes(), original)
        self.assertEqual(subprocess.check_output([str(exe)], text=True), 'native\n')
        self.assertEqual(list(self.root.glob('.forge-*')), [])

    def test_library_rebuild_replaces_members_and_keeps_last_good_pair(self):
        archive, header = self.root / 'example.a', self.root / 'example.h'
        args = ('--lib', '-o', str(archive), '--header', str(header))
        for function in ('first', 'second'):
            self.source.write_text(f'library example {{ export fn {function}(): int {{ return 1; }} }}')
            built = self.compile(*args)
            self.assertEqual(built.returncode, 0, built.stderr)
            members = [m for m in subprocess.check_output(['ar', 't', str(archive)], text=True).splitlines()
                       if not m.startswith('__.SYMDEF')]  # BSD ar lists its symbol table as a member
            self.assertEqual(len(members), 1, members)
            self.assertIn(function, header.read_text())

        original = archive.read_bytes(), header.read_bytes()
        self.source.write_text('library example { export fn third(): int { return 3; } }')
        failed = self.compile(*args, '--cc', str(self.root / 'absent compiler'))
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual((archive.read_bytes(), header.read_bytes()), original)
        self.assertEqual(list(self.root.glob('.forge-*')), [])

    def test_emit_library_peer_failure_preserves_existing_file(self):
        self.source.write_text('library example { export fn value(): int { return 1; } }')
        output = self.root / 'result.c'
        output.write_text('last good')
        missing = self.root / 'absent' / 'result.h'
        failed = self.compile('--lib', '--emit-c', '-o', str(output), '--header', str(missing))
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(output.read_text(), 'last good')
        self.assertEqual(list(self.root.glob('.forge-*')), [])

    def test_new_library_outputs_must_be_distinct(self):
        self.source.write_text('library example { export fn value(): int { return 1; } }')
        output = self.root / 'result.c'
        alternate = str(self.root) + os.sep + '.' + os.sep + 'result.c'
        failed = self.compile('--lib', '--emit-c', '-o', str(output), '--header', alternate)
        self.assertNotEqual(failed.returncode, 0)
        self.assertIn('different files', failed.stderr)
        self.assertFalse(output.exists())

    def test_concurrent_library_rebuilds_keep_matching_header_and_archive(self):
        archive, header = self.root / 'version.a', self.root / 'version.h'
        def build(i):
            src = self.root / f'version_{i}.fg'
            src.write_text(f'library v {{ export fn version{i}(): int {{ return {i}; }} }}')
            return subprocess.run([config.forge, src, '--lib', '-o', archive, '--header', header,
                                   '--cc', config.cc, '--forge-root', config.root,
                                   '--lib-dir', config.lib_dir], capture_output=True, text=True, timeout=30)

        with ThreadPoolExecutor(max_workers=4) as workers:
            for result in workers.map(build, range(8)):
                self.assertEqual(result.returncode, 0, result.stderr)
        declarations = header.read_text()
        version, = [i for i in range(8) if f'frlib_v_version{i}(' in declarations]
        caller = self.root / 'caller.c'
        caller.write_text(f'#include "version.h"\nint main(void) {{ return frlib_v_version{version}() != {version}; }}')
        exe = self.root / ('caller.exe' if os.name == 'nt' else 'caller')
        subprocess.run([config.cc, caller, archive, '-o', exe], check=True, capture_output=True)
        subprocess.run([exe], check=True)
        self.assertEqual(list(self.root.glob('.forge-*')), [])

    def test_failed_js_backend_preserves_output(self):
        self.source.write_text('import tcp; native main { tcp_listen(8080); return 0; }')
        output = self.root / 'result.js'
        output.write_text('last good')
        failed = self.compile('--emit-js', '-o', str(output))
        self.assertNotEqual(failed.returncode, 0)
        self.assertEqual(output.read_text(), 'last good')
        self.assertEqual(list(self.root.glob('.forge-*')), [])

    def test_installed_layout_resolves_from_path_without_env(self):
        prefix = self.root / 'installed'
        (prefix / 'bin').mkdir(parents=True)
        (prefix / 'build/lib').mkdir(parents=True)
        shutil.copytree(config.root / 'include', prefix / 'include')
        name = 'forge.exe' if os.name == 'nt' else 'forge'
        shutil.copy2(config.forge, prefix / 'bin' / name)
        env = {**os.environ, 'PATH': str(prefix / 'bin') + os.pathsep + os.environ['PATH']}
        env.pop('FORGE_ROOT', None)
        binary = self.root / ('hello world.exe' if os.name == 'nt' else 'hello world')
        for libdir in ('lib', 'lib64'):
            with self.subTest(libdir=libdir):
                libs = prefix / libdir
                libs.mkdir()
                for archive in ['libforge_runtime.a', 'libforge_std.a']:
                    shutil.copy2(config.lib_dir / archive, libs / archive)
                metadata = config.lib_dir / 'forge.link'
                if metadata.exists():
                    shutil.copy2(metadata, libs / metadata.name)
                # Windows searches the launching process's PATH for the executable.
                with patch.dict(os.environ, env, clear=True):
                    result = subprocess.run([name, str(self.source), '--cc', config.cc], cwd=self.root,
                                            capture_output=True, text=True, timeout=30)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(subprocess.check_output([str(binary)], text=True), 'native\n')
                binary.unlink()
                shutil.rmtree(libs)


if __name__ == '__main__':
    unittest.main()
