#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Compile-fail tests for the generated streaming decoder: each expect_fail snippet must be
# rejected and each expect_pass control must compile. The dispatch guards reject a wrong-typed or
# duplicate handler, and a removed or renamed field tag type doesn't exist. Run by check.sh and
# tests/system_build_test.sh.
#
#   tests/streamgen_compile_fail.sh [compiler]   # default compiler: c++
#
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CXX="${1:-c++}"
# expect_fail and expect_pass: tests/compile_fail_lib.sh.
source "$(dirname "$0")/compile_fail_lib.sh"
FLAGS=(-std=c++17 -fsyntax-only -I"${ROOT}/include" -I"${ROOT}/tests/streamgen_golden")
fail=0

expect_pass control-correct '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](rp::stream::p3::Msg::a, std::int32_t) {}); }'

expect_fail wrong-value-type "a handler for field 'Msg::a' has the wrong value type (expected Msg::a::Value)" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](rp::stream::p3::Msg::a, double) {}); }'

expect_fail widening-value-type "wrong value type" '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Scalars s{rapidproto::ByteView{}}; (void)s.decode([](rp::stream::p2::Scalars::u32, std::uint64_t) {}); }'

expect_fail enum-as-int "wrong value type" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](rp::stream::p3::Msg::state, int) {}); }'

expect_fail wrapper-of-value "wrong value type" '
#include "proto3.rp.stream.hpp"
#include <optional>
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rp::stream::p3::Msg::a, std::optional<std::int32_t>) {}); }'

expect_fail duplicate-callback "field 'Msg::a' has more than one handler" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rp::stream::p3::Msg::a, std::int32_t) {}, [](rp::stream::p3::Msg::a, std::int32_t) {}); }'

expect_fail map-wrong-value-type "a handler for map field 'Container::by_id' has the wrong value type (expected Container::by_id::Key, Container::by_id::Value)" '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Container c{rapidproto::ByteView{}};
           (void)c.decode([](rp::stream::p2::Container::by_id, std::int32_t, int) {}); }'

expect_fail map-missing-value "wrong value type" '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Container c{rapidproto::ByteView{}};
           (void)c.decode([](rp::stream::p2::Container::by_id, std::int32_t) {}); }'  # forgot the value param

# A partially generic handler (auto in one of the two positions) is rejected either way round.
expect_fail partial-generic-value "a handler for field 'Msg::a' is partially generic; take (Msg::a, Msg::a::Value), or write a catch-all (auto, const auto&...) -> void" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](rp::stream::p3::Msg::a, auto) {}); }'

expect_fail partial-generic-tag "partially generic" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](auto, std::int32_t) {}); }'

expect_fail map-partial-generic "a handler for map field 'Container::by_id' is partially generic; take (Container::by_id, Container::by_id::Key, Container::by_id::Value), or write a catch-all (auto, const auto&...) -> void" '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Container c{rapidproto::ByteView{}};
           (void)c.decode([](rp::stream::p2::Container::by_id, auto, auto) {}); }'

# Positive control: the catch-all the partially-generic error suggests compiles on a message with
# map fields, even with a body that reads the tag.
expect_pass hinted-catchall '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Container c{rapidproto::ByteView{}};
           (void)c.decode([](auto tag, const auto&...) -> void { (void)tag.kName; }); }'

# A catch-all beside a mistyped concrete handler doesn't hide it; the wrong-type guard is per
# handler.
expect_fail catchall-masks-wrong-type "wrong value type" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rp::stream::p3::Msg::a, double) {}, [](auto, auto) {}); }'

# Positive control: a variadic catch-all, which takes both the field and the map arity.
expect_pass variadic-catchall '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Container c{rapidproto::ByteView{}};
           (void)c.decode([](auto, auto&&...) {}); }'

# Positive control: a fixed-arity catch-all may introspect the tag (read kName/kNumber) in C++17.
expect_pass introspecting-catchall '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](auto tag, auto&&) { (void)tag.kNumber; (void)tag.kName; }); }'

# A generic handler whose value is a non-const lvalue reference can't take the decoded prvalue,
# and is reported rather than skipped.
expect_fail lvalue-ref-value "partially generic" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](auto, auto&) {}); }'

# Two catch-alls both match every field, so the dispatch is ambiguous.
expect_fail two-catch-alls "is matched by more than one catch-all handler" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](auto, auto) {}, [](auto, auto) {}); }'

expect_fail scalar-wrong-arity "wrong value type" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rp::stream::p3::Msg::implicit_i, std::int32_t, std::int32_t) {}); }'

expect_fail removed-field "no_such_field" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}}; (void)m.decode([](rp::stream::p3::Msg::no_such_field, int) {}); }'

# A handler for another message's field can never fire here, so it is rejected.
expect_fail cross-message-callback "a handler matches no field of 'Msg'" '
#include "proto2.rp.stream.hpp"
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rp::stream::p2::Scalars::u32, std::uint32_t) {}); }'

expect_fail nested-cross-message-callback "a handler matches no field of 'Container::Nested'" '
#include "proto2.rp.stream.hpp"
void f() { rp::stream::p2::Container::Nested n{rapidproto::ByteView{}};
           (void)n.decode([](rp::stream::p2::Scalars::u32, std::uint32_t) {}); }'

# Positive control: an UnknownField handler alone is a valid handler set.
expect_pass unknown-only '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rapidproto::UnknownField) {}); }'

expect_fail handler-returns-int "a field handler must return void or rapidproto::DecodeStatus" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rp::stream::p3::Msg::a, std::int32_t) { return 1; }); }'

expect_fail unknown-handler-returns-int "an unknown-field handler must return void or rapidproto::DecodeStatus" '
#include "proto3.rp.stream.hpp"
void f() { rp::stream::p3::Msg m{rapidproto::ByteView{}};
           (void)m.decode([](rapidproto::UnknownField) { return 1; }); }'

if [[ "$fail" == "0" ]]; then
  echo "streaming compile-fail: every misuse rejected, every control compiles"
fi
exit "$fail"
