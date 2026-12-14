#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Compile-time stress test for the streaming decoder's dispatch guards. The guards cost compile
# time on the order of fields times handlers (a fold of static_asserts per field over the whole
# handler pack), and decode() is instantiated per call site, so a message decoded with many
# specific handlers is the worst case. This builds a message with N int32 fields and a file that
# decodes it with N specific handlers, then times the compile, or with --check only compiles it.
#
#   tests/streamgen_compile_bench.sh [compiler]          # compile and report wall-clock time
#   tests/streamgen_compile_bench.sh --check [compiler]  # compile only, for the gate
#   N=128 tests/streamgen_compile_bench.sh               # scale the field and handler count
#
# The fields are all int32 because the cost measured is fields times handlers; the
# proto2/proto3/wire_all goldens cover value-type variety.
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$ROOT/build/gcc/rapidprotoc"
N="${N:-48}"
# A small N would let the gate pass with the guards doing next to nothing.
if [[ ! $N =~ ^[0-9]+$ ]] || [[ $((10#$N)) -lt 8 ]]; then
  echo "stress-bench: error: N must be an integer of at least 8, not '$N'" >&2
  exit 1
fi
N=$((10#$N))

mode="time"
CXX=""
for arg in "$@"; do
  case "$arg" in
    --check) mode="check" ;;
    *)
      # An unknown option or a second compiler is refused rather than taken as the compiler,
      # which falls back to c++ when it isn't found.
      if [[ "$arg" == -* || -n "$CXX" ]]; then
        echo "stress-bench: error: unexpected argument '$arg'" >&2
        echo "usage: tests/streamgen_compile_bench.sh [--check] [compiler]" >&2
        exit 2
      fi
      CXX="$arg" ;;
  esac
done
CXX="${CXX:-c++}"
command -v "$CXX" >/dev/null 2>&1 || CXX="c++"

if [[ ! -x "$BIN" ]]; then
  echo "stress-bench: error: $BIN is not built" >&2
  echo "note: build the gcc preset first" >&2
  exit 1
fi

# Checked because the script runs without -e: an unusable TMPDIR would otherwise turn every later
# step into its own error against a path of `/`.
if ! tmp="$(mktemp -d)"; then
  echo "stress-bench: error: cannot create a temporary directory" >&2
  exit 1
fi
trap 'rm -rf "$tmp"' EXIT

# A message with N int32 fields.
{
  echo 'syntax = "proto3";'
  echo 'package stress;'
  echo 'message Stress {'
  for i in $(seq 1 "$N"); do echo "  int32 f$i = $i;"; done
  echo '}'
} >"$tmp/stress.proto"

if ! "$BIN" --stream -I"$tmp" --out-dir="$tmp/out" "$tmp/stress.proto" >/dev/null 2>"$tmp/gen_err"; then
  echo "stress-bench: error: rapidprotoc failed on the stress schema:" >&2
  cat "$tmp/gen_err" >&2
  exit 1
fi

# A file that decodes Stress with one specific handler per field.
{
  echo '#include "stress.rp.stream.hpp"'
  echo '#include <cstdint>'
  echo 'long consume(rapidproto::ByteView b) {'
  echo '    long sum = 0;'
  echo '    (void)rp::stream::stress::Stress{b}.decode('
  for i in $(seq 1 "$N"); do
    printf '        [&](rp::stream::stress::Stress::f%d, std::int32_t v) { sum += v; }' "$i"
    if [[ "$i" -lt "$N" ]]; then echo ','; else echo ');'; fi
  done
  echo '    return sum;'
  echo '}'
} >"$tmp/consumer.cpp"

FLAGS=(-std=c++17 -fsyntax-only -I"$ROOT/include" -I"$tmp/out")

compile_failed() {
  echo "stress-bench: error: the ${N}-field, ${N}-handler decoder doesn't compile:"
  head -20 "$tmp/err"
  exit 1
}

if [[ "$mode" == "check" ]]; then
  "$CXX" "${FLAGS[@]}" "$tmp/consumer.cpp" 2>"$tmp/err" || compile_failed
  echo "stress-bench: ${N}-field, ${N}-handler decoder compiles"
else
  echo "compiling a ${N}-field, ${N}-handler stress decoder with $CXX ..."
  # GNU time's -v report adds the peak memory. BSD time (macOS) has no -v and would fail before
  # the compiler ran, so there the shell's `time` measures the compile.
  if /usr/bin/time -v true >/dev/null 2>&1; then
    # The report shares stderr with the compiler's errors, so it is filtered out only after the
    # status says the compile succeeded.
    /usr/bin/time -v "$CXX" "${FLAGS[@]}" "$tmp/consumer.cpp" 2>"$tmp/err" || compile_failed
    grep -E "Elapsed \(wall clock\)|Maximum resident set size" "$tmp/err"
  else
    time "$CXX" "${FLAGS[@]}" "$tmp/consumer.cpp" 2>"$tmp/err" || compile_failed
  fi
  echo "note: set N=<count> to change the number of fields and handlers"
fi
