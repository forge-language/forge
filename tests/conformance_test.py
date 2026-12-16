"""Each .fg has a UTF-8 .expect with one header per line:
    targets: native js fg
    exit: 0
    stdout:
Everything after the stdout: newline is exact stdout, including final newlines.
Omitted targets must reject without writing output. For documented divergences
add skip: fg and skip-reason: explanation before stdout:. In known_failures/
add xfail: target names to require those mismatches and detect unexpected passes.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

TARGETS = ('native', 'js', 'fg')


def expectation(path: Path):
    header, marker, stdout = path.read_bytes().partition(b'stdout:\n')
    fields = {}
    for line in header.decode().splitlines():
        key, sep, value = line.partition(':')
        if not sep or key in fields or key not in ('targets', 'exit', 'skip', 'skip-reason', 'xfail'):
            raise ValueError(f'{path}: invalid header {line!r}')
        fields[key] = value.strip()
    accepted = set(fields['targets'].split())
    skip = set(fields.get('skip', '').split())
    xfail = set(fields.get('xfail', '').split())
    if (not marker or not (accepted | skip | xfail).issubset(TARGETS)
            or skip & (accepted | xfail) or skip == set(TARGETS)
            or bool(skip) != bool(fields.get('skip-reason'))
            or bool(xfail) != (path.parent.name == 'known_failures')):
        raise ValueError(f'{path}: invalid expectation')
    return accepted, skip, xfail, (int(fields['exit']), stdout)


def check(source: Path, target: str, expected, args) -> str:
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / ('out.cjs' if target == 'js' else 'out')
        compiler = args.fg if target == 'fg' else args.forge
        flags = ['--emit-js'] if target == 'js' else [
            '--forge-root', args.root, '--lib-dir', args.lib_dir, '--cc', args.cc]
        build = subprocess.run([compiler, source, '-o', output, *flags], cwd=directory,
                               capture_output=True, timeout=30)
        if build.returncode < 0:
            raise RuntimeError(f'{source.name} {target}: compiler signal {-build.returncode}')
        if expected is None:
            if not build.returncode or output.exists():
                return f'expected rejection; exit={build.returncode}, output={output.exists()}'
            return ''
        if build.returncode or not output.is_file():
            return f'compile failed ({build.returncode}): {build.stderr!r}'
        command = [args.node, output] if target == 'js' else [output]
        result = subprocess.run(command, cwd=directory, capture_output=True, timeout=10)
        actual = result.returncode, result.stdout
        if actual != expected:
            return f'expected {expected!r}, got {actual!r}: {result.stderr!r}'
        return ''


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument('--root', required=True, type=Path)
    parser.add_argument('--cases', type=Path, default=Path(__file__).with_name('conformance'))
    parser.add_argument('--forge', type=Path)
    parser.add_argument('--fg', type=Path)
    parser.add_argument('--lib-dir', type=Path)
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--node', default='node')
    args = parser.parse_args()
    args.root = args.root.resolve()
    args.lib_dir = (args.lib_dir or args.root / 'lib').resolve()
    args.forge = (args.forge or args.root / 'bin/forge').resolve()
    installed = args.root / 'bin/forge-fg'
    args.fg = (args.fg or (installed if installed.exists() else args.root / 'bin/forge-stage2')).resolve()
    cases = sorted(args.cases.resolve().rglob('*.fg'))
    if not cases:
        parser.error(f'no cases in {args.cases}')
    passed = dict.fromkeys(TARGETS, 0)
    failed = False
    for source in cases:
        accepted, skip, xfail, expected = expectation(source.with_suffix('.expect'))
        for target in TARGETS:
            if target in skip:
                continue
            try:
                error = check(source, target, expected if target in accepted else None, args)
            except (OSError, subprocess.TimeoutExpired) as exc:
                raise SystemExit(f'{source.name} {target}: {exc}') from exc
            if target in xfail and error:
                print('XFAIL', source.name, target, error)
            elif error or target in xfail:
                print('FAIL' if error else 'XPASS', source.name, target, error)
                failed = True
            else:
                passed[target] += 1
    for target, count in passed.items():
        print(f'{target}: {count} passed')
    return int(failed)


if __name__ == '__main__':
    raise SystemExit(main())
