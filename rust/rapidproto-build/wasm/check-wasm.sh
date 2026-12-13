#!/usr/bin/env bash
# Checks that the generator rapidproto-build ships is current: rebuilds the wasm blob and the C++
# copy (build-wasm.sh) in a scratch directory and compares them with the committed ones. A
# difference means the C++ generator changed without them being rebuilt, and the fix is to run
# build-wasm.sh and commit the result.
#
# The blob build is byte-reproducible, so the comparison is exact. Needs wasi-sdk (WASI_SDK, or
# /opt/wasi-sdk).
set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
crate="$(dirname "$here")"

fresh="$(mktemp -d)"
trap 'rm -rf "$fresh"' EXIT
"$here/build-wasm.sh" "$fresh" >/dev/null

stale=()
cmp -s "$crate/wasm/rustgen.wasm" "$fresh/wasm/rustgen.wasm" || stale+=(wasm/rustgen.wasm)
diff -rq "$crate/cpp" "$fresh/cpp" >&2 || stale+=(cpp/)
if [[ ${#stale[@]} -eq 0 ]]; then
    echo "wasm blob and C++ copy are up to date"
    exit 0
fi

echo "error: rust/rapidproto-build's copies of the C++ generator are out of date: ${stale[*]}" >&2
echo "note: run rust/rapidproto-build/wasm/build-wasm.sh and commit the result" >&2
exit 1
