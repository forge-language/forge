#!/usr/bin/env python3
"""Seeded mutation smoke test for the stage0 front end.

Mutates the example programs and runs `forge --check` and `--emit-js` on each
variant. Rejecting a variant is fine; a crash, a hang or a sanitizer report is
not. Intended for a FORGE_SANITIZE=ON build, where ASan/UBSan turn silent
memory errors into reports. Deterministic for a given --seed and --cases.
"""
import argparse
import pathlib
import random
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument('--forge', required=True)
parser.add_argument('--seed', type=int, default=1)
parser.add_argument('--cases', type=int, default=400)
args = parser.parse_args()

ROOT = pathlib.Path(__file__).resolve().parent.parent
SEEDS = [p.read_bytes() for p in sorted((ROOT / 'examples').glob('*.fg'))]
TOKENS = [b'(', b')', b'{', b'}', b';', b',', b'.', b'"', b'\\', b'-', b'!', b'move ',
          b'0', b'-0.0', b'9223372036854775807', b'99999999999999999999', b'1.5',
          b'let x: int = ', b'fn f(): int { return 1; }', b'match x { 1 => {} }',
          b'\xff', b'\xe2\x82', b'\x00', b'\n', b'//', b'/*']


def mutate(rng, data):
    data = bytearray(data)
    for _ in range(rng.randint(1, 8)):
        choice = rng.randrange(5)
        at = rng.randint(0, len(data))
        if choice == 0 and data:
            del data[at:at + rng.randint(1, 16)]
        elif choice == 1:
            data[at:at] = rng.choice(TOKENS)
        elif choice == 2 and data:
            start = rng.randrange(len(data))
            data[at:at] = data[start:start + rng.randint(1, 64)]
        elif choice == 3 and data:
            data[min(at, len(data) - 1)] = rng.randrange(256)
        else:
            data[at:at] = rng.choice(TOKENS) * rng.randint(1, 300)
    return bytes(data)


def main():
    rng = random.Random(args.seed)
    failures = 0
    with tempfile.TemporaryDirectory() as directory:
        work = pathlib.Path(directory)
        source = work / 'case.fg'
        for case in range(args.cases):
            data = mutate(rng, rng.choice(SEEDS))
            source.write_bytes(data)
            for mode in (['--check'], ['--emit-js', '-o', str(work / 'out.js')]):
                try:
                    result = subprocess.run([args.forge, str(source), *mode], cwd=work,
                                            capture_output=True, timeout=20)
                except subprocess.TimeoutExpired:
                    verdict = 'timeout'
                else:
                    stderr = result.stderr.decode('utf-8', 'replace')
                    verdict = None
                    if result.returncode < 0:
                        verdict = f'signal {-result.returncode}'
                    elif 'Sanitizer' in stderr or 'runtime error:' in stderr:
                        verdict = 'sanitizer report'
                    elif result.returncode not in (0, 1):
                        verdict = f'exit {result.returncode}'
                if verdict:
                    failures += 1
                    keep = pathlib.Path.cwd() / f'fuzz-failure-{args.seed}-{case}.fg'
                    keep.write_bytes(data)
                    print(f'case {case} {mode[0]}: {verdict}; input saved to {keep}', file=sys.stderr)
                    if verdict not in ('timeout',) and result.stderr:
                        sys.stderr.write(result.stderr.decode('utf-8', 'replace')[-4000:])
    print(f'{args.cases} cases, {failures} failures (seed {args.seed})')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
