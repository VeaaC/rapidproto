#!/usr/bin/env bash
#
# Compile-fail harness for the generated arena decoder: each snippet below MUST fail to compile. The
# generated tree is READ-ONLY -- accessors return by value / const, there are no setters, storage is
# private, and a removed/renamed field simply does not exist. Run by check.sh.
#
#   tests/arenagen_compile_fail.sh [compiler]   # default compiler: c++
#
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CXX="${1:-c++}"
# Shared expect_fail / expect_pass (and the CXX convention): tests/compile_fail_lib.sh.
source "$(dirname "$0")/compile_fail_lib.sh"
FLAGS=(-std=c++17 -fsyntax-only -I"${ROOT}/include" -I"${ROOT}/tests/arenagen_golden")
fail=0

# expect_fail <name> <expected-substring> <source> -- MUST fail to compile, and the diagnostic MUST
# contain <want> (so a snippet that fails for an unrelated reason is not mistaken for the rejection).
expect_pass control-correct '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); (void)m->implicit_i(); }'

# A value accessor returns a prvalue -- it cannot be assigned to (the tree is read-only).
expect_fail assign-scalar "assign" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); m->implicit_i() = 5; }'

# A repeated element is a const reference into the arena -- it cannot be mutated.
expect_fail mutate-repeated "assign" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); m->nums()[0] = 9; }'

# There are no setters.
expect_fail no-setter "set_implicit_i" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  rp::arena::p3::Msg* m = const_cast<rp::arena::p3::Msg*>(rp::arena::p3::Msg::decode(b, a)); m->set_implicit_i(5); }'

# A removed/renamed field does not exist.
expect_fail removed-field "no_such_field" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); (void)m->no_such_field(); }'

# Storage is private -- it cannot be read directly (forces use of the accessor API).
expect_fail private-storage "m_implicit_i" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a); (void)m->m_implicit_i; }'

# --- oneof reader misuse (mirrors the streaming decoder's dispatch guards) ---

# A correct oneof reader compiles (positive control): a typed member handler + the unset handler,
# with the other member simply omitted (ignored).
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

# Two handlers for the same member is rejected.
expect_fail oneof-double "oneof member 'Msg::Pick::a' has more than one handler" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, std::int32_t){}, [](rp::arena::p3::Msg::Pick::a, std::int32_t){}); }'

# A partially-generic handler (concrete tag, `auto` value) is rejected -- use a concrete (Tag, Value)
# handler or a fully generic catch-all.
expect_fail oneof-partial-generic "is partially generic; take (Msg::Pick::a, Msg::Pick::a::Value), or write a catch-all (auto, auto) -> void" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, auto){}); }'

# A handler for ANOTHER oneof's member can never fire here; rejected instead of silently ignored.
expect_fail oneof-cross-handler "a handler matches no member of oneof 'Msg::pick'" '
#include "proto2.rp.hpp"
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p2::Container::Choice::ci, std::int32_t){}); }'

# A handler NAMING std::monostate with extra parameters can never fire; same names-it-must-handle-it
# rule as a value member.
expect_fail oneof-monostate-wrong-shape "a handler for the unset state of oneof 'Msg::pick' must take exactly (std::monostate)" '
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

# The oneof storage union is an implementation detail: private, not constructible user API.
expect_fail oneof-union-private "private" '
#include "proto3.rp.hpp"
void f() { rp::arena::p3::Msg::rp_pick_union u; (void)u; }'

# A oneof handler returning DecodeStatus (streaming-style) would have its status silently
# discarded -- handlers must return void, per the reader's documented contract.
expect_fail oneof-handler-returns-status "a oneof handler must return void" '
#include "proto3.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::p3::Msg* m = rp::arena::p3::Msg::decode(b, a);
  m->pick([](rp::arena::p3::Msg::Pick::a, std::int32_t) { return rapidproto::DecodeStatus::success(); }); }'

expect_fail arena-create-non-trivial "Arena::create takes only trivially destructible types" '
#include "proto3.rp.hpp"
#include <string>
void f(rapidproto::Arena& a) { (void)a.create<std::string>(); }'

expect_fail arena-allocate-array-non-trivial "Arena::allocate_array takes only trivially destructible types" '
#include "proto3.rp.hpp"
#include <string>
void f(rapidproto::Arena& a) { (void)a.allocate_array<std::string>(2); }'

# A field DROPPED by the field-modes profile has no accessor at all: touching it is a loud
# compile error, not a silent default value.
expect_fail dropped-field-no-accessor "debug" '
#include "arena_modes.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::fm::Holder* h = rp::arena::fm::Holder::decode(b, a);
  (void)h->debug(); }'

# Positive control: a RAW message field reads back as payload views the field type's own
# decoder accepts directly.
expect_pass raw-field-payload-views '
#include "arena_modes.rp.hpp"
void f(rapidproto::ByteView b, rapidproto::Arena& a) {
  const rp::arena::fm::Holder* h = rp::arena::fm::Holder::decode(b, a);
  if (h->blob()) { (void)rp::arena::fm::Blob::decode(*h->blob(), a); }
  for (rapidproto::ByteView v : h->blobs()) { (void)rp::arena::fm::Blob::decode(v, a); } }'

if [[ "$fail" == "0" ]]; then
  echo "arenagen compile-fail: all snippets correctly rejected"
fi
exit "$fail"
