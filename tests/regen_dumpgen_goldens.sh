#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Regenerate the debug dumper goldens (tests/dumpgen_golden/*.rp.dump.hpp) after an intentional
# change to the dump generator, then review the diff and run ./check.sh. tests/regen_goldens.sh
# runs this and says why the goldens come from rapidprotoc rather than the test binary.
#
#   tests/regen_dumpgen_goldens.sh
#
# --dump implies --arena and writes three files per schema: the dumper (.rp.dump.hpp), the arena
# decoder it #includes (.rp.hpp) and their common header (.rp.common.hpp), plus the runtime under
# rapidproto/, which the sync ignores. All three live in tests/dumpgen_golden/, so the compile
# smoke test's `#include "<stem>.rp.hpp"` (relative to the dump header) and
# `#include "<stem>.rp.common.hpp"` (relative to the arena header) both resolve there.
set -euo pipefail
cd "$(dirname "$0")/.."
# shellcheck source=tests/regen_lib.sh
source tests/regen_lib.sh

JOBS="$(nproc 2>/dev/null || echo 4)"
GOLDEN=tests/dumpgen_golden
BIN=build/gcc/rapidprotoc

echo "[1/3] building rapidprotoc ..."
ensure_rapidprotoc

echo "[2/3] regenerating the dump goldens with rapidprotoc ..."
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT

# None of these schemas imports another, so each writes only its own <stem>.rp.dump.hpp (and the
# arena and common headers beside it).
for entry in arena_layout arena_manyreq arena_naming naming proto2 proto3 editions2023 editions2024 xref; do
  "$BIN" --dump -Itests/corpus --out-dir="$T" "tests/corpus/$entry.proto" >/dev/null
done
"$BIN" --dump -Itests/wire_fixtures --out-dir="$T" tests/wire_fixtures/wire_all.proto >/dev/null
# --unknown-present: every message has has_unknown_fields(), so the dumper writes the
# "has_unknown_fields": true marker. The only golden built with the flag; decoded in test_dumpgen.
"$BIN" --dump --unknown-present -Itests/corpus --out-dir="$T" tests/corpus/arena_unknown.proto >/dev/null
# Decode profile: tests/corpus/arena_modes.modes, which mirrors tests/arena_modes_profile.hpp, as
# for the arena golden. The dumper walks the resulting accessors, so dropped fields are gone and
# raw payloads print as bytes.
"$BIN" --dump --field-modes=tests/corpus/arena_modes.modes -Itests/corpus --out-dir="$T" tests/corpus/arena_modes.proto >/dev/null
# Cross-file imports: main.proto pulls dep, pub and forward (distinct packages) into the closure,
# and each gets its own dumper. A dump header #includes only its own arena header, which pulls in
# the dependencies' arena headers.
"$BIN" --dump -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/main.proto >/dev/null
# Same package, two files: the dumper must not be one entity per package (an ODR trap).
"$BIN" --dump -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/samepkg_a.proto >/dev/null
# Weak import: filtered like a standard import.
"$BIN" --dump -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/weakmain.proto >/dev/null
# Package names: `std` becomes `std_` (see regen_goldens.sh), and `rapidproto` keeps its spelling
# under the root namespace, apart from the runtime's.
"$BIN" --dump -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/stdpkg.proto >/dev/null
"$BIN" --dump -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/rppkg.proto >/dev/null
# --namespace-prefix with imports: the prefixed closure goes into a subdirectory, so its relative
# #includes resolve to the prefixed siblings rather than the plain ones of the same name.
"$BIN" --dump --namespace-prefix=pfx -Itests/corpus/imports --out-dir="$T/prefixed" tests/corpus/imports/main.proto >/dev/null
# xref under a namespace prefix, in its own subdirectory so its prefixed common header doesn't
# collide with the plain xref's (see regen_arenagen_goldens.sh).
"$BIN" --dump -Itests/corpus --namespace-prefix=pfx --out-dir="$T/xref_prefixed" tests/corpus/xref.proto >/dev/null

# See sync_goldens in regen_lib.sh. Each dump header's arena decoder and common header sit beside
# it, as rapidprotoc writes them.
sync_goldens "$GOLDEN" "$T" '*.rp.dump.hpp' '*.rp.hpp' '*.rp.common.hpp'

echo "[3/3] done, $(find "$GOLDEN" -name '*.rp.dump.hpp' | wc -l) dump goldens regenerated"
echo "review git diff, then run ./check.sh"
