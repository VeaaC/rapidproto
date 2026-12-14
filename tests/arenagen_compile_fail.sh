#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
#
# Compile-fail tests for the generated arena decoder: each expect_fail snippet must be rejected
# and each expect_pass control must compile. A decoded message is read-only (accessors return
# values or const references, there are no setters, storage is private), and a removed field
# doesn't exist. Run by check.sh and tests/system_build_test.sh.
#
#   tests/arenagen_compile_fail.sh [compiler]   # default compiler: c++
#
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CXX="${1:-c++}"
# expect_fail and expect_pass: tests/compile_fail_lib.sh.
source "$(dirname "$0")/compile_fail_lib.sh"
FLAGS=(-std=c++17 -fsyntax-only -I"${ROOT}/include" -I"${ROOT}/tests/arenagen_golden")
fail=0

expect_pass control-correct '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); (void)m->implicit_i(); }'

# A value accessor returns a prvalue, which can't be assigned to.
expect_fail assign-scalar "assign" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); m->implicit_i() = 5; }'

# A repeated element is a const reference into the arena.
expect_fail mutate-repeated "assign" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); m->nums()[0] = 9; }'

# There are no setters.
expect_fail no-setter "set_implicit_i" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  rp::arena::p3::Msg* m = const_cast<rp::arena::p3::Msg*>(rp::arena::p3::Msg::decode(b, a)); m->set_implicit_i(5); }'

# A removed or renamed field doesn't exist.
expect_fail removed-field "no_such_field" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); (void)m->no_such_field(); }'

# Storage is private; only the accessors read it.
expect_fail private-storage "m_implicit_i" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); (void)m->m_implicit_i; }'

# Oneof reader misuse (mirrors the streaming decoder's dispatch guards)

# Positive control: a typed member handler and the unset handler, with the other member omitted.
expect_pass oneof-correct '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, std::int32_t){}, [](std::monostate){}); }'

# A handler whose value type does not match the member (int32 member, float handler) is rejected.
expect_fail oneof-wrong-type "a handler for oneof member 'Msg::Pick::a' has the wrong value type (expected Msg::Pick::a::Value)" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, float){}); }'

# Two handlers for the same member are rejected.
expect_fail oneof-double "oneof member 'Msg::Pick::a' has more than one handler" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, std::int32_t){}, [](rp::arena::p3::Msg::Pick::a, std::int32_t){}); }'

# A partially generic handler (concrete tag, `auto` value) is rejected; a handler takes a concrete
# (Tag, Value) or is a full catch-all.
expect_fail oneof-partial-generic "is partially generic; take (Msg::Pick::a, Msg::Pick::a::Value), or write a catch-all (auto, auto) -> void" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, auto){}); }'

# A handler for another oneof's member can never fire here, so it is rejected.
expect_fail oneof-cross-handler "a handler matches no member of oneof 'Msg::pick'" '
#include "proto2.rp.hpp"
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p2::Container::Choice::ci, std::int32_t){}); }'

# A handler that names std::monostate but takes extra parameters can never fire; a handler that
# names the unset case must handle it, as for a value member.
expect_fail oneof-monostate-wrong-shape "a handler for the unset case of oneof 'Msg::pick' must take exactly (std::monostate)" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](std::monostate, int){}); }'

# Positive control: a catch-all-only handler set is valid (members it does not name are ignored).
expect_pass oneof-catchall-only '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](auto, auto){}); }'

# The oneof storage union is private.
expect_fail oneof-union-private "private" '
#include "proto3.rp.hpp"
void f() { rp::arena::p3::Msg::rp_pick_union u; (void)u; }'

# A oneof handler returns void. One returning DecodeStatus, as a streaming handler does, would
# have its status discarded.
expect_fail oneof-handler-returns-status "a oneof handler must return void" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, std::int32_t) { return rapidproto::DecodeStatus::success(); }); }'

# The runtime's own static_asserts in arena_runtime.hpp, not generated code.
expect_fail arena-create-non-trivial "Arena::create takes only trivially destructible types" '
#include "proto3.rp.hpp"
#include <string>
void f(rapidproto::Arena& a) { (void)a.create<std::string>(); }'

expect_fail arena-allocate-array-non-trivial "Arena::allocate_array takes only trivially destructible types" '
#include "proto3.rp.hpp"
#include <string>
void f(rapidproto::Arena& a) { (void)a.allocate_array<std::string>(2); }'

# A field the decode profile drops has no accessor, so reading it is a compile error.
expect_fail dropped-field-no-accessor "debug" '
#include "arena_modes.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::fm::Holder* h = rp::arena::fm::Holder::decode(b, a);
  (void)h->debug(); }'

# Positive control: a raw message field reads back as payload views that the field type's own
# decoder accepts.
expect_pass raw-field-payload-views '
#include "arena_modes.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::fm::Holder* h = rp::arena::fm::Holder::decode(b, a);
  if (h->blob()) { (void)rp::arena::fm::Blob::decode(*h->blob(), a); }
  for (rapidproto::ByteView v : h->blobs()) { (void)rp::arena::fm::Blob::decode(v, a); } }'

if [[ "$fail" == "0" ]]; then
  echo "arena compile-fail: every misuse rejected, every control compiles"
fi
exit "$fail"
