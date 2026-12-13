#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Regenerate the arena goldens (tests/arenagen_golden/*.rp.hpp) after an intentional change to
# the arena generator, then review the diff and run ./check.sh. tests/regen_goldens.sh runs this
# and says why the goldens come from rapidprotoc rather than the test binary.
#
#   tests/regen_arenagen_goldens.sh
set -euo pipefail
cd "$(dirname "$0")/.."
# shellcheck source=tests/regen_lib.sh
source tests/regen_lib.sh

JOBS="$(nproc 2>/dev/null || echo 4)"
GOLDEN=tests/arenagen_golden
BIN=build/gcc/rapidprotoc

echo "[1/3] building rapidprotoc ..."
ensure_rapidprotoc

echo "[2/3] regenerating the arena goldens with rapidprotoc ..."
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT

# None of these schemas imports another, so each writes only its own <stem>.rp.hpp and
# <stem>.rp.common.hpp (and the runtime headers).
for entry in arena_layout arena_manyreq arena_naming naming messageset proto2 proto3 editions2023 editions2024 xref; do
  "$BIN" --arena -Itests/corpus --out-dir="$T" "tests/corpus/$entry.proto" >/dev/null
done
"$BIN" --arena -Itests/wire_fixtures --out-dir="$T" tests/wire_fixtures/wire_all.proto >/dev/null
# Built with --unknown-present, so it gets its own line: a single-bool wrapper field is an
# ordinary inlined sub-message with its own has_unknown_fields(). Decoded in test_arena_decode.
"$BIN" --arena --unknown-present -Itests/corpus --out-dir="$T" tests/corpus/arena_unknown.proto >/dev/null
# The MessageSet fixture again under --unknown-present, in its own subdirectory: a MessageSet
# decodes as unknown fields, so has_unknown_fields() is the only sign its contents arrived. The
# prefix keeps its types apart from the plain messageset golden when a test includes both (same
# package, and the profile's inline namespace would make `ms::Outer` ambiguous).
"$BIN" --arena --unknown-present --namespace-prefix=unk -Itests/corpus --out-dir="$T/unknown" tests/corpus/messageset.proto >/dev/null
# Decode profile: generated through tests/corpus/arena_modes.modes, which mirrors
# tests/arena_modes_profile.hpp. The golden test regenerates the same pair through the header, so
# the two spellings of the profile can't drift apart without a byte diff.
"$BIN" --arena --field-modes=tests/corpus/arena_modes.modes -Itests/corpus --out-dir="$T" tests/corpus/arena_modes.proto >/dev/null
# Cross-file imports: main.proto pulls dep, pub and forward (distinct packages) into the closure,
# so decoding a message field has to reach an imported type's decoder.
"$BIN" --arena -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/main.proto >/dev/null
# Same package, two files: the decoder must not be one entity per package (an ODR trap).
"$BIN" --arena -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/samepkg_a.proto >/dev/null
# Same package, two files, where one file's reserved-name escape lands on a name the other uses
# (`enum decode` becomes `decode_` beside `message decode_`). The compile smoke test that
# #includes this catches a clash.
"$BIN" --arena -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/escdedup_a.proto >/dev/null
# Weak import: filtered like a standard import (the field type stays usable), as for streaming.
"$BIN" --arena -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/weakmain.proto >/dev/null
# Package shapes: the dotted `com.example.deep` becomes `rp::arena::com::example::deep`, and a
# schema with no package puts its types straight into `rp::arena`. xpkg pulls deep, pinning a
# cross-file reference into a dotted package.
"$BIN" --arena -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/nopkg.proto >/dev/null
"$BIN" --arena -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/xpkg.proto >/dev/null
# A package named `std` becomes `std_` (see regen_goldens.sh).
"$BIN" --arena -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/stdpkg.proto >/dev/null
# A package named `rapidproto` keeps its spelling; under the root namespace its types can't merge
# into the runtime's.
"$BIN" --arena -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/rppkg.proto >/dev/null
# Names shaped like the Rust stream glue (`rp_rt`, `Sized`, `Foo` beside `FooStream`);
# pulls gluenames_sub (package `gluenames.rp_rt`).
"$BIN" --arena -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/gluenames.proto >/dev/null
# Names the Rust output refers to or derives from (`Option`, `u8`, `NodeVisitor`, `type`, ...); pulls
# collide_option / collide_visitor (packages `collide.Option`, `collide.NodeVisitor`).
"$BIN" --arena -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/collide.proto >/dev/null
# --namespace-prefix with imports: the prefixed closure goes into a subdirectory, so its relative
# #includes resolve to the prefixed siblings rather than the plain ones of the same name.
"$BIN" --arena --namespace-prefix=pfx -Itests/corpus/imports --out-dir="$T/prefixed" tests/corpus/imports/main.proto >/dev/null
# xref under a namespace prefix, in a subdirectory rather than as a flat xref_prefixed.rp.hpp:
# the decoder includes its common header by stem (`xref.rp.common.hpp`), and in a flat layout
# the prefixed one (enums in pfx::common::xr) would collide with the plain xref's.
"$BIN" --arena -Itests/corpus --namespace-prefix=pfx --out-dir="$T/xref_prefixed" tests/corpus/xref.proto >/dev/null

# See sync_goldens in regen_lib.sh. Each decoder's common header sits beside it, as rapidprotoc
# writes them.
sync_goldens "$GOLDEN" "$T" '*.rp.hpp' '*.rp.common.hpp'

echo "[3/3] done, $(find "$GOLDEN" -name '*.rp.hpp' | wc -l) arena goldens regenerated"
echo "review git diff, then run ./check.sh"
