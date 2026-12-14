#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Build and test with the system compiler: what a platform without the pinned toolchain runs.
# ci.yml's and release.yml's macOS jobs call it. It is a script rather than a check.sh tier
# because check.sh needs bash 4.4 or newer (namerefs, globstar, mapfile -d) and macOS ships bash
# 3.2; everything here runs on 3.2.
#
#   tests/system_build_test.sh
#
# Configures and builds the `default` preset (system compiler, Debug, so asserts are on), runs the
# test suite, then the three compile-fail scripts with `c++`. There is no warnings gate: the system
# compiler is whatever the image ships (AppleClang on macOS), and its new warnings mustn't fail CI
# or block a release. The pinned gcc-13 and clang-20 stages check warnings.
set -uo pipefail
cd "$(dirname "$0")/.." || exit 1
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

echo "=== configure + build (preset: default, system compiler) ==="
cmake --preset default -DRAPIDPROTO_BUILD_TESTS=ON || exit 1
cmake --build --preset default -j"$JOBS" || exit 1

echo "=== tests (ctest) ==="
out=$(ctest --preset default 2>&1)
rc=$?
if [ "$rc" -eq 0 ]; then printf '%s\n' "$out" | tail -3; else printf '%s\n' "$out"; exit 1; fi
# A dropped or renamed test target shrinks the ctest list and stays green, so require the three
# tests every build registers: the unit suite and the two consumer-example decodes (the osmstat
# fixture test adds a fourth when zlib and Python are found). ctest's summary reads "100% tests
# passed, 0 tests failed out of 3" or, in newer versions, "100% tests passed out of 3".
total=$(printf '%s\n' "$out" | sed -n 's/.*tests passed.* out of \([0-9][0-9]*\).*/\1/p')
if [ -z "$total" ] || [ "$total" -lt 3 ]; then
  echo "error: ctest's summary shows ${total:-no} tests, expected at least 3"
  exit 1
fi

echo "=== compile-fail (generated decoders reject misuse) ==="
# This build's generator: without the export, the dumper script falls back to
# build/gcc/rapidprotoc, which is absent on macOS and may be stale on Linux.
RAPIDPROTOC="$PWD/build/default/rapidprotoc"
export RAPIDPROTOC
[ -x "$RAPIDPROTOC" ] || { echo "error: $RAPIDPROTOC is not executable"; exit 1; }
rc=0
for script in streamgen_compile_fail arenagen_compile_fail dumpgen_compile_fail; do
  # One summary line on success, the whole output on failure, as check.sh's compile-fail stage.
  if out=$("tests/$script.sh" c++ 2>&1); then
    printf '%s\n' "$out" | tail -1
  else
    printf '%s\n' "$out"
    rc=1
  fi
done
[ "$rc" -eq 0 ] && echo "system-compiler build and tests passed"
exit "$rc"
