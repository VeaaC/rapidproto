#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Link test for decode profile identity: two source files that exchange a generated type link
# when both use the same profile and fail to link when they don't. The profile id is an inline
# `rp_modes_<id>` namespace, so it reaches the mangled name of any function that takes the type.
# `--unknown-present` and `--unknown=<msg>` change the identity too.
#
#   tests/arena_modes_link.sh <rapidprotoc> [compiler]   # default compiler: c++
#
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="$1"
CXX="${2:-c++}"
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
fail=0

# The same schema under two profiles: the checked-in `lean` profile, which is named, and a
# smaller inline one, whose id is a hash, so the two ids can't collide.
"$BIN" --arena --field-modes="$ROOT/tests/corpus/arena_modes.modes" \
  -I"$ROOT/tests/corpus" --out-dir="$T/lean" "$ROOT/tests/corpus/arena_modes.proto" >/dev/null
"$BIN" --arena '--drop=fm.Holder.debug' '--raw=fm.Blob' \
  -I"$ROOT/tests/corpus" --out-dir="$T/other" "$ROOT/tests/corpus/arena_modes.proto" >/dev/null

# provider.cpp defines holder_must(const rp::arena::fm::Holder*); consumer.cpp decodes (the
# decoder is header-inline, so each file has its own) and passes the message across. The Holder
# must be a parameter: mangling ignores an ordinary function's return type. The shared prototype
# spells rp::arena::fm::Holder, which each file resolves through its own header's inline namespace.
cat >"$T/provider.cpp" <<'EOF'
#include "arena_modes.rp.hpp"
int holder_must(const rp::arena::fm::Holder* h) { return h != nullptr ? h->must() : -1; }
EOF
cat >"$T/consumer.cpp" <<'EOF'
#include "arena_modes.rp.hpp"
int holder_must(const rp::arena::fm::Holder* h);
int main() {
    rapidproto::Arena arena;
    // must=1 and a req_blob record: the minimal wire bytes a Holder decode accepts.
    const char wire[] = {0x28, 0x01, 0x6A, 0x00};
    const rp::arena::fm::Holder* h = rp::arena::fm::Holder::decode(rapidproto::ByteView(wire, sizeof wire), arena);
    return holder_must(h) == 1 ? 0 : 1;
}
EOF

FLAGS=(-std=c++17 -I"$ROOT/include")
# `set -e` would abort on a failed compile anyway; this names the file and profile, so a broken
# compile isn't mistaken for one of the link checks below. Arguments are relative to $T.
compile() {  # <include-dir> <source> <object>
  if ! "$CXX" "${FLAGS[@]}" -I"$T/$1" -c "$T/$2" -o "$T/$3"; then
    echo "error: $2 does not compile against the $1 headers"
    exit 1
  fi
}
compile lean  provider.cpp  provider.o
compile lean  consumer.cpp  consumer_lean.o
compile other consumer.cpp  consumer_other.o

# Same profile: links and decodes.
if "$CXX" "$T/provider.o" "$T/consumer_lean.o" -o "$T/same" 2>"$T/same.err" && "$T/same"; then
  echo "ok   [same-profile links and decodes]"
else
  echo "fail [same-profile]: expected link and decode to succeed"
  head -3 "$T/same.err"
  fail=1
fi

# Mixed profiles: the link fails on the exchanged symbol, whose mangled name carries the
# rp_modes id.
if "$CXX" "$T/provider.o" "$T/consumer_other.o" -o "$T/mixed" 2>"$T/mixed.err"; then
  echo "fail [mixed-profile]: expected a link error, but it linked"
  fail=1
elif ! grep -q 'holder_must' "$T/mixed.err"; then
  echo "fail [mixed-profile]: link failed but not on the exchanged symbol"
  head -3 "$T/mixed.err"
  fail=1
else
  echo "ok   [mixed-profile link fails on the exchanged symbol]"
fi

# --unknown-present is part of the profile identity: files generated with and without it hold
# distinct rp::arena::au::Holder types (the flag changes the struct), so exchanging one fails to
# link.
"$BIN" --arena --unknown-present \
  -I"$ROOT/tests/corpus" --out-dir="$T/uk_on" "$ROOT/tests/corpus/arena_unknown.proto" >/dev/null
"$BIN" --arena \
  -I"$ROOT/tests/corpus" --out-dir="$T/uk_off" "$ROOT/tests/corpus/arena_unknown.proto" >/dev/null
cat >"$T/uk_provider.cpp" <<'EOF'
#include "arena_unknown.rp.hpp"
int holder_n(const rp::arena::au::Holder* h) { return h != nullptr ? h->n() : -1; }
EOF
cat >"$T/uk_consumer.cpp" <<'EOF'
#include "arena_unknown.rp.hpp"
int holder_n(const rp::arena::au::Holder* h);
int main() { return holder_n(nullptr) == -1 ? 0 : 1; }
EOF
compile uk_on  uk_provider.cpp uk_provider.o
compile uk_off uk_consumer.cpp uk_consumer.o
if "$CXX" "$T/uk_provider.o" "$T/uk_consumer.o" -o "$T/uk_mixed" 2>"$T/uk.err"; then
  echo "fail [--unknown-present]: expected a link error, but it linked"
  fail=1
elif ! grep -q 'holder_n' "$T/uk.err"; then
  echo "fail [--unknown-present]: link failed but not on the exchanged symbol"
  head -3 "$T/uk.err"
  fail=1
else
  echo "ok   [--unknown-present is part of the type identity]"
fi

# --unknown=<msg> gives its own identity: exchanging rp::arena::au::Holder between a
# --unknown=au.Holder file and the plain one fails to link. No other test drives the CLI's
# --unknown= path.
"$BIN" --arena '--unknown=au.Holder' \
  -I"$ROOT/tests/corpus" --out-dir="$T/uk_one" "$ROOT/tests/corpus/arena_unknown.proto" >/dev/null
compile uk_one uk_provider.cpp uk_one_provider.o
if "$CXX" "$T/uk_one_provider.o" "$T/uk_consumer.o" -o "$T/uk_one_mixed" 2>"$T/uk_one.err"; then
  echo "fail [--unknown=]: expected a link error, but it linked"
  fail=1
elif ! grep -q 'holder_n' "$T/uk_one.err"; then
  echo "fail [--unknown=]: link failed but not on the exchanged symbol"
  head -3 "$T/uk_one.err"
  fail=1
else
  echo "ok   [--unknown=<msg> gives its own type identity]"
fi

if [[ "$fail" == "0" ]]; then
  echo "arena modes link: profile identity enforced at link time"
fi
exit "$fail"
