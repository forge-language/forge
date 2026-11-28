#!/bin/sh
set -eu

cd "$(dirname "$0")/.."
out=$(mktemp -d)
trap 'rm -rf -- "$out"' EXIT
trap 'exit 1' HUP INT TERM
lean() {
    elan run leanprover/lean4:v4.14.0 lean -DwarningAsError=true "$@"
}

lean -o "$out/JsSubstring.olean" proofs/JsSubstring.lean
LEAN_PATH="$out" lean proofs/JsSubstringPrefix.lean
