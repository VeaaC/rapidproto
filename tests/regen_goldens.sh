#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Regenerate every checked-in golden after an intentional change to a generator, the AST dumper
# or the wire dumper, then review the diff and run ./check.sh. Covers the streaming, arena, dump,
# coexistence, AST, wire, arena-layout, common and Rust goldens.
#
#   tests/regen_goldens.sh
#
# The streaming, arena and dump goldens come from rapidprotoc directly rather than from
# `RAPIDPROTO_REGEN_GOLDEN=1 ./build/gcc/rapidproto_tests`: the test binary #includes them, so a
# change that stops the old ones compiling (a renamed runtime symbol, say) would keep it from
# building. Once they are fresh, the test binary builds and regenerates the rest.
#
# The AST goldens have no behavioral check behind them (see test_golden.cpp); read their diff.
set -euo pipefail
cd "$(dirname "$0")/.."
# shellcheck source=tests/regen_lib.sh
source tests/regen_lib.sh

JOBS="$(nproc 2>/dev/null || echo 4)"
GOLDEN=tests/streamgen_golden
BIN=build/gcc/rapidprotoc

echo "[1/6] building rapidprotoc ..."
ensure_rapidprotoc

echo "[2/6] regenerating the streaming goldens with rapidprotoc ..."
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT

# Each entry's whole import closure goes into $T; a shared import is regenerated, identically, by
# every entry that uses it. usewkt brings the well-known types, main and weakmain the cross-file
# dependencies. xref_prefixed is xref under a namespace prefix, in its own subdirectory.
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/proto2.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/proto3.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/xref.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/naming.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/usewkt.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/packed.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/editions2023.proto >/dev/null
"$BIN" --stream -Itests/corpus --out-dir="$T" tests/corpus/editions2024.proto >/dev/null
"$BIN" --stream -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/main.proto >/dev/null
"$BIN" --stream -Itests/corpus/imports --out-dir="$T" tests/corpus/imports/weakmain.proto >/dev/null
# Package shapes: the dotted `com.example.deep` becomes `rp::stream::com::example::deep`, and a
# schema with no package puts its types straight into `rp::stream`. xpkg pulls deep, pinning a
# cross-file reference into a dotted package.
"$BIN" --stream -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/nopkg.proto >/dev/null
"$BIN" --stream -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/xpkg.proto >/dev/null
# A package named `std` becomes `std_`. Generated code writes `std::` unrooted, and a
# `rp::stream::std` would capture it, so the header wouldn't compile (src/codegen/naming.cpp).
"$BIN" --stream -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/stdpkg.proto >/dev/null
# A package named `rapidproto` keeps its spelling: it becomes `rp::stream::rapidproto`, which is
# apart from the runtime's `::rapidproto`.
"$BIN" --stream -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/rppkg.proto >/dev/null
# Names shaped like the Rust stream glue (`rp_rt`, `Sized`, `Foo` beside `FooStream`);
# pulls gluenames_sub (package `gluenames.rp_rt`).
"$BIN" --stream -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/gluenames.proto >/dev/null
# Names the Rust output refers to or derives from (`Option`, `u8`, `NodeVisitor`, `type`, ...); pulls
# collide_option / collide_visitor (packages `collide.Option`, `collide.NodeVisitor`).
"$BIN" --stream -Itests/corpus/nsedge --out-dir="$T" tests/corpus/nsedge/collide.proto >/dev/null
"$BIN" --stream -Itests/wire_fixtures --out-dir="$T" tests/wire_fixtures/wire_all.proto >/dev/null
# xref under a namespace prefix, in its own subdirectory so that its prefixed common header
# (enums in pfx::common::xr) doesn't collide with the plain xref's common header of the same
# name (see regen_arenagen_goldens.sh).
"$BIN" --stream -Itests/corpus --namespace-prefix=pfx --out-dir="$T/xref_prefixed" tests/corpus/xref.proto >/dev/null

# See sync_goldens in regen_lib.sh. Each decoder's common header sits beside it, as rapidprotoc
# writes them.
sync_goldens "$GOLDEN" "$T" '*.rp.stream.hpp' '*.rp.common.hpp'
echo "    $(find "$GOLDEN" -name '*.rp.stream.hpp' | wc -l) streaming goldens regenerated"

echo "[3/6] regenerating the arena and dump goldens with rapidprotoc ..."
tests/regen_arenagen_goldens.sh >/dev/null
tests/regen_dumpgen_goldens.sh >/dev/null

# Coexistence goldens: both decoders from one invocation into one directory, as a user would
# generate them, so there is a single shared common header. Generated per decoder, there would be
# two copies of it, and tests/test_coexistence.cpp, which includes both in one file, would fail
# on duplicate enum definitions.
#
# This runs before the test binary is built because test_coexistence.cpp is compiled into it, and
# a change that stops the old coexistence goldens compiling would block the build. The goldens are
# generated in $T and copied over only on success, so a failing schema leaves the checked-in ones
# alone.
echo "[4/6] regenerating the coexistence goldens (both decoders, one out-dir) ..."
# One entry per line rather than a loop over stems: check_fixture_coverage.sh greps this file for
# each fixture's path.
for entry in tests/corpus/nsedge/rootnames.proto \
             tests/corpus/nsedge/rootenum.proto \
             tests/corpus/nsedge/sibparent.proto \
             tests/corpus/nsedge/sibpkg.proto \
             tests/corpus/nsedge/nestenum.proto \
             tests/corpus/nsedge/pkgalias.proto; do
  "$BIN" --arena --stream -Itests/corpus/nsedge --out-dir="$T/coexist" "$entry" >/dev/null
done
rm -rf "$T/coexist/rapidproto"  # the runtime copy; the test file uses the repo's own headers
rm -rf tests/coexist_golden
cp -a "$T/coexist" tests/coexist_golden

echo "[5/6] building the test binary ..."
ensure_gcc_target rapidproto_tests

echo "[6/6] regenerating the AST, wire, arena-layout, common and Rust goldens (test binary) ..."
# The status is kept, so a suite that crashes part-way fails here instead of reporting success
# with the rest of the goldens still at their old contents. `|| regen_rc=$?` because errexit
# aborts at a failing assignment, before a separate `regen_rc=$?` could run.
regen_rc=0
regen_out=$(RAPIDPROTO_REGEN_GOLDEN=1 ./build/gcc/rapidproto_tests \
  "[golden],[wire-golden],[arena-layout],[common],[rustgen-golden]" 2>&1) || regen_rc=$?
grep -i "regenerated" <<<"$regen_out" || true
if [[ $regen_rc -ne 0 ]]; then
  echo "error: the test binary failed while regenerating goldens (exit $regen_rc); some are stale:"
  tail -20 <<<"$regen_out"
  exit 1
fi

# sync_goldens flags a golden that exists but wasn't regenerated; this catches a fixture with no
# golden at all. The fixtures stage runs it too, so it holds when nobody runs this script.
tests/check_fixture_coverage.sh

echo "done; review git diff, then run ./check.sh"
