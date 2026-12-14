# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Shared helpers for the three compile-fail scripts (arenagen/streamgen/dumpgen_compile_fail.sh).
# Sourced, not executed; callers set $CXX, $FLAGS[] and $fail.

# expect_fail <name> <expected-message-fragment> <source>: the snippet fails to compile with a
# diagnostic that contains the fragment, so an unrelated error (a broken include path) doesn't
# pass for the guard firing.
expect_fail() {
  local name="$1" want="$2" src="$3" err
  if err=$(printf '%s\n' "$src" | "$CXX" "${FLAGS[@]}" -xc++ - 2>&1); then
    echo "fail [$name]: expected a compile error, but it compiled"
    fail=1
  elif ! grep -qF "$want" <<<"$err"; then
    echo "fail [$name]: rejected, but the error doesn't contain '$want'"
    fail=1
  else
    echo "ok   [$name]"
  fi
}

# expect_pass <name> <source>: a positive control; the snippet compiles. Without one, a harness
# that never compiles anything reports all-clear.
expect_pass() {
  local name="$1" src="$2" err
  if err=$(printf '%s\n' "$src" | "$CXX" "${FLAGS[@]}" -xc++ - 2>&1); then
    echo "ok   [$name]"
  else
    echo "fail [$name]: a correct snippet doesn't compile:"
    echo "$err" | head -3
    fail=1
  fi
}
