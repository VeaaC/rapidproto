#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Compile-fail test for the debug dumper's misuse guard. `rapidproto::dump` dispatches through a
# `dump_detail::dumper<T>` specialization the generated header supplies. The primary template is
# defined with a static_assert, so a type without one gets a sentence rather than "incomplete type
# ... used in nested name specifier". The test fails if the assert stops firing, or if the primary
# goes back to being a declaration.
#
# Headers are generated fresh: a streaming type and a dump header from tests/*_golden/ would put
# two golden directories on one include path, and clang rejects their byte-identical
# `*.rp.common.hpp` as a redefinition (see tests/check_fixture_coverage.sh).
#
#   tests/dumpgen_compile_fail.sh [compiler]   # default compiler: c++
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CXX="${1:-c++}"
# expect_fail and expect_pass: tests/compile_fail_lib.sh.
source "$(dirname "$0")/compile_fail_lib.sh"
# Overridable so a caller that built elsewhere tests its own binary; tests/system_build_test.sh
# points it at build/default. An environment variable because $1 is the compiler. check.sh pins
# it, so an ambient value can't redirect the gate.
BIN="${RAPIDPROTOC:-$ROOT/build/gcc/rapidprotoc}"

if [[ ! -x "$BIN" ]]; then
  echo "error: $BIN is not executable"; echo "note: build rapidprotoc first"; exit 1
fi
# mktemp gets a template because BSD and macOS mktemp require one, and this script runs in the
# macOS CI job.
TMP_BASE="${TMPDIR:-/tmp}"
WORK="$(mktemp -d "${TMP_BASE%/}/rp-dumpgen.XXXXXX")" || {
  echo "error: cannot create a work directory under $TMP_BASE"; exit 1; }
trap 'rm -rf "$WORK"' EXIT

cat > "$WORK/d.proto" <<'PROTO'
syntax = "proto3";
package df;
message M { int32 x = 1; }
PROTO
"$BIN" --arena --stream --dump -I "$WORK" --out-dir "$WORK/gen" "$WORK/d.proto" >/dev/null || {
  echo "error: rapidprotoc failed on d.proto"; exit 1; }

# Only the out-dir: rapidprotoc writes a complete runtime beside the generated headers, so the
# repo's include/ as well would put two copies of every runtime header on the path. `#pragma once`
# treats them as separate files, and the compiler rejects the second as a redefinition. The
# out-dir alone is what a user compiles against.
FLAGS=(-std=c++17 -fsyntax-only -I"$WORK/gen")
fail=0

# A streaming type has no dumper: the models are one root segment apart, so this is easy to reach.
expect_fail streaming-type "rapidproto::dump takes an arena message by reference and needs its .rp.dump.hpp" '
#include "d.rp.hpp"
#include "d.rp.stream.hpp"
#include "d.rp.dump.hpp"
void f(rp::stream::df::M m) { (void)rapidproto::dump(m); }
'

# The likelier slip: arena decode() returns a pointer, and dump takes the message.
expect_fail pointer-not-reference "rapidproto::dump takes an arena message by reference and needs its .rp.dump.hpp" '
#include "d.rp.hpp"
#include "d.rp.dump.hpp"
void f(const rp::arena::df::M* p) { (void)rapidproto::dump(p); }
'

expect_pass control-correct '
#include "d.rp.hpp"
#include "d.rp.dump.hpp"
void f(const rp::arena::df::M& m) { (void)rapidproto::dump(m); }'

[[ $fail -eq 0 ]] || exit 1
echo "dumper compile-fail: every misuse rejected, the control compiles"
