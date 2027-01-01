// Decode tests for the generated arena decoders, with two kinds of oracle: (1) protoc-encoded
// wire fixtures (tests/wire_fixtures/*.bin) decoded through the generated decoder, checking
// accessor values; (2) hand-built buffers for everything the fixtures don't cover.

#include <catch_amalgamated.hpp>

#include "golden_file.hpp"

#include <cstdint>
#include <cstring>           // std::memcpy: the bit patterns of doubles
#include <initializer_list>  // packed({...}) test-vector helper
#include <memory>            // std::shared_ptr: decode_owned's self-contained handle
#include <optional>          // std::nullopt: absent explicit-presence reads
#include <string>
#include <string_view>
#include <type_traits>  // is_same_v: the inline-namespace transparency pin
#include <utility>
#include <variant>  // std::monostate: a oneof reader's unset handler

#include "arenagen_golden/arena_manyreq.rp.hpp"
#include "arenagen_golden/arena_modes.rp.hpp"    // decode profile: raw payloads, dropped fields
#include "arenagen_golden/arena_naming.rp.hpp"   // same-typed oneof members (letters { a; A; })
#include "arenagen_golden/arena_unknown.rp.hpp"  // --unknown-present + a bool-wrapper field
#include "arenagen_golden/editions2023.rp.hpp"   // editions presence and DELIMITED, decoded
#include "arenagen_golden/editions2024.rp.hpp"   // 2024: decode-relevant defaults match 2023
#include "arenagen_golden/main.rp.hpp"        // cross-file imports (pulls dep/forward/pub), decoded
#include "arenagen_golden/messageset.rp.hpp"  // MessageSet: accepted, decodes as unknown
#include "arenagen_golden/proto2.rp.hpp"
#include "arenagen_golden/proto3.rp.hpp"
#include "arenagen_golden/unknown/messageset.rp.hpp"  // ... seen through has_unknown_fields()
#include "arenagen_golden/wire_all.rp.hpp"
#include "arenagen_golden/xref.rp.hpp"  // oneof member stored as a pointer (Def -> const-ref deref)
#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"  // ByteView, WireError

// One alias per package under `rp::arena`; this file decodes with the arena model only.
namespace an = rp::arena::an;
namespace au = rp::arena::au;
namespace dep = rp::arena::dep;
namespace ed23 = rp::arena::ed23;
namespace ed24 = rp::arena::ed24;
namespace fm = rp::arena::fm;
namespace main = rp::arena::main;
namespace mr = rp::arena::mr;
namespace ms = rp::arena::ms;
namespace p2 = rp::arena::p2;
namespace p3 = rp::arena::p3;
namespace xr = rp::arena::xr;

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

// The schema's enum bounds live in the shared common header (one type for both models):
// rp_known_min and rp_known_max span the declared values, negatives included and aliases collapsed.
// The bounds leave out the rp_non_exhaustive sentinels at INT32_MIN and INT32_MAX.
static_assert(p2::Color::rp_known_min == static_cast<p2::Color>(-2));
static_assert(p2::Color::rp_known_max == p2::Color::RED);  // CRIMSON aliases 1; max is still 1
static_assert(p3::State::rp_known_min == p3::State::UNKNOWN);
static_assert(p3::State::rp_known_max == p3::State::ON);

// A profiled header's inline namespace is transparent for qualified use (fm::Holder works) and
// makes the profile part of the type identity, so translation units with different profiles hold
// distinct types. When the profile's hash in the namespace name changes, tests/regen_goldens.sh
// stops at its test-binary build until this line matches the new golden; update it and rerun.
static_assert(std::is_same_v<fm::Holder, fm::rp_modes_lean_4ba94f51::Holder>);

namespace {

using rapidproto::test::read_file;

std::string fixture(const std::string& name) {
    return read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/" + name);
}

void put_varint(std::string& b, std::uint64_t v) {
    while (v >= 0x80U) {
        b.push_back(static_cast<char>(0x80U | (v & 0x7FU)));
        v >>= 7U;
    }
    b.push_back(static_cast<char>(v));
}
void put_tag(std::string& b, std::uint32_t field, std::uint32_t wire) {
    put_varint(b, (static_cast<std::uint64_t>(field) << 3U) | wire);
}

// Appends the low `width` bytes of `value`, little-endian (fixed32 and fixed64 test payloads).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): value bits vs byte count, distinct roles
void put_le(std::string& b, std::uint64_t value, int width) {
    for (int i = 0; i < width; ++i) {
        b.push_back(static_cast<char>((value >> (8U * static_cast<unsigned>(i))) & 0xFFU));
    }
}
void put_len(std::string& b, std::uint32_t field, std::string_view bytes) {
    put_tag(b, field, 2);
    put_varint(b, bytes.size());
    b.append(bytes);
}

// p3.Msg.self (field 5) wrapped `depth` times around an empty innermost Msg.
std::string nest_self(int depth) {
    std::string buf;
    for (int i = 0; i < depth; ++i) {
        std::string outer;
        put_len(outer, 5, buf);
        buf = std::move(outer);
    }
    return buf;
}

}  // namespace

TEST_CASE("arena-decode: protoc scalar fixture", "[arena-decode]") {
    const std::string bin = fixture("scalars.bin");
    Arena arena;
    ArenaDecodeError err;
    const p2::Scalars* m = p2::Scalars::decode(ByteView(bin), arena, &err);
    REQUIRE(m != nullptr);
    CHECK(m->i32() == -7);
    CHECK(m->i64() == 42);
    CHECK(m->u32() == 300);
    CHECK(m->u64() == 1000000);
    CHECK(m->s32() == -5);
    CHECK(m->s64() == -2);
    CHECK(m->f32() == 0x01020304U);
    CHECK(m->f64() == 0x0102030405060708ULL);
    CHECK(m->sf32() == -2);
    CHECK(m->sf64() == -3);
    CHECK(m->b() == true);
    CHECK(m->s() == "hi");
    CHECK(m->by() == std::string("\x00\x01\xff", 3));
    CHECK(m->fl() == Catch::Approx(1.5F));
    CHECK(m->db() == Catch::Approx(-2.25));
    CHECK(m->i64().has_value());  // present in the fixture
}

TEST_CASE("arena-decode: strings borrow the input buffer (no copy)", "[arena-decode]") {
    std::string buf;
    put_len(buf, 3, "a borrowed name");  // p3.Msg.name (field 3, string)
    Arena arena;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    REQUIRE(m->name() == "a borrowed name");
    // The accessor aliases the input bytes, so the value was borrowed rather than copied.
    const std::string_view sv = m->name();
    CHECK(sv.data() >= buf.data());
    CHECK(sv.data() + sv.size() <= buf.data() + buf.size());
}

TEST_CASE("arena-decode: decode_owned returns a self-contained handle", "[arena-decode]") {
    std::string original;
    put_len(original, 3, "owned name");  // p3.Msg.name

    SECTION("the tree outlives the source buffer (move-in)") {
        std::shared_ptr<const p3::Msg> msg;
        {
            std::string input = original;  // a buffer destroyed at scope end
            msg = decode_owned<p3::Msg>(std::move(input));
        }  // `input` is gone here; a message borrowing it would dangle
        REQUIRE(msg != nullptr);
        CHECK(msg->name() == "owned name");  // still valid: the handle owns the moved-in bytes
    }

    SECTION("a copy of the handle keeps the tree alive") {
        std::shared_ptr<const p3::Msg> a = decode_owned<p3::Msg>(std::string(original));
        REQUIRE(a != nullptr);
        const std::shared_ptr<const p3::Msg> b = a;
        a.reset();
        CHECK(b->name() == "owned name");  // b still owns the input and the arena
    }

    SECTION("a decode failure yields an empty handle") {
        ArenaDecodeError err;
        std::string bad;  // a truncated LEN field (claims 5 bytes, provides 1)
        put_tag(bad, 3, 2);
        put_varint(bad, 5);
        bad.push_back('x');
        const std::shared_ptr<const p3::Msg> msg = decode_owned<p3::Msg>(std::move(bad), &err);
        CHECK(msg == nullptr);
        CHECK(err.code != ArenaDecodeError::Code::None);
    }
}

// The one-byte tag fast path (fields 1..15) must behave as the general path (16 and up) does, at
// the boundary and on malformed input. Scalars spans it: i64 = 2 (fast), color = 16 and
// packed_nums = 17 (general).
// NOLINTNEXTLINE(readability-function-cognitive-complexity): five independent buffers in one case
TEST_CASE("arena-decode: raw-byte fast path matches the general path across the 15/16 boundary",
          "[arena-decode]") {
    const auto with_req = [&](const std::string& extra) {  // valid required i32 (field 1) prefix
        std::string b;
        put_tag(b, 1, 0);
        put_varint(b, 7);
        b += extra;
        return b;
    };

    // (1) Boundary: i64 (field 2, <=15, fast) and packed_nums (field 17, >=16, general) both
    //     decode.
    {
        std::string e;
        put_tag(e, 2, 0);
        put_varint(e, 99);
        put_tag(e, 17, 2);
        put_varint(e, 2);
        put_varint(e, 5);
        put_varint(e, 6);  // packed_nums = [5, 6]
        const std::string buf = with_req(e);
        Arena arena;
        const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        CHECK(m->i32() == 7);
        CHECK(m->i64() == 99);  // optional == value: present and equal (no deref)
        REQUIRE(m->packed_nums().size() == 2);
        CHECK(m->packed_nums()[0] == 5);
        CHECK(m->packed_nums()[1] == 6);
    }

    // (2) A known field with the wrong wire type is skipped, for the fast field (i64) and the
    //     general field (color) alike, and isn't an error (the required i32 is still satisfied).
    {
        std::string e;
        put_tag(e, 2, 2);  // i64 (fast) as LEN, the wrong wire type
        put_varint(e, 1);
        e += "x";
        put_tag(e, 16, 2);  // color (general) as LEN, the wrong wire type
        put_varint(e, 1);
        e += "y";
        const std::string buf = with_req(e);
        Arena arena;
        const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        CHECK_FALSE(m->i64().has_value());
        CHECK_FALSE(m->color().has_value());
    }

    // (3) A reserved wire type (6) is rejected the same way in a one-byte (<=15) or a two-byte
    //     (>=16) tag: both miss the fast path and fail in the validating general read. The valid
    //     required-i32 prefix, a control that decodes on its own, makes sure the nullptr comes from
    //     the wire rejection rather than from a missing required field.
    {
        Arena ctrl;
        REQUIRE(p2::Scalars::decode(ByteView(with_req("")), ctrl) != nullptr);  // baseline succeeds
        std::string one_e;
        put_tag(one_e, 2, 6);  // 1-byte reserved-wire tag
        std::string two_e;
        put_tag(two_e, 16, 6);  // 2-byte reserved-wire tag
        const std::string one = with_req(one_e);
        const std::string two = with_req(two_e);
        Arena a1;
        Arena a2;
        CHECK(p2::Scalars::decode(ByteView(one), a1) == nullptr);
        CHECK(p2::Scalars::decode(ByteView(two), a2) == nullptr);
    }

    // (4) A non-minimal (over-long) tag of a low field decodes as its canonical form does: the wire
    //     format doesn't require minimal varints, and the reference parsers accept them. Field 2
    //     (i64, Varint) has the canonical tag 0x10, here over-long as 0x90 0x00 (both the varint
    //     16). It misses the one-byte peek switch and decodes on the general path.
    {
        std::string over;
        over.push_back('\x90');
        over.push_back('\x00');  // over-long tag: field 2, Varint
        put_varint(over, 123);
        std::string canon;
        put_tag(canon, 2, 0);  // canonical 1-byte tag
        put_varint(canon, 123);
        Arena a_over;
        Arena a_canon;
        const p2::Scalars* m_over = p2::Scalars::decode(ByteView(with_req(over)), a_over);
        const p2::Scalars* m_canon = p2::Scalars::decode(ByteView(with_req(canon)), a_canon);
        REQUIRE(m_over != nullptr);
        REQUIRE(m_canon != nullptr);
        REQUIRE(m_canon->i64().has_value());
        CHECK(m_over->i64() == m_canon->i64());  // non-minimal tag decodes identically to canonical
    }

    // (5) A non-minimal tag of a required field satisfies the required check: a required field
    //     carried by an over-long tag counts as present. Only the required i32 (field 1), tagged
    //     over-long as 0x88 0x00 (the tag 8).
    {
        std::string buf;
        buf.push_back('\x88');
        buf.push_back('\x00');  // over-long tag: field 1 (required i32), Varint
        put_varint(buf, 42);
        Arena arena;
        const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);  // required i32 satisfied by the non-minimal tag
        CHECK(m->i32() == 42);
    }
}

// A non-minimal (over-long) tag must decode as the canonical one-byte tag does for each fast field
// kind below, not just the varint scalar above: the general-path arm that catches an over-long tag
// runs the same reader as the fast peek arm. over2() re-encodes the tag of a field numbered up to
// 15 (a single byte under 128) as a 2-byte non-minimal varint: continuation bit set on byte 0,
// zero high byte. The first blocks decode the same field both ways and compare the values.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one independent block per kind
TEST_CASE("arena-decode: non-minimal tags decode identically across fast field kinds",
          "[arena-decode]") {
    const auto tag = [](std::uint32_t f, std::uint32_t w) {
        return (static_cast<std::uint64_t>(f) << 3U) | w;
    };
    const auto over2 = [&](std::string& b, std::uint32_t f, std::uint32_t w) {
        const std::uint64_t t = tag(f, w);  // a <=15 field's canonical tag is one byte (< 128)
        b.push_back(static_cast<char>(0x80U | (t & 0x7FU)));
        b.push_back(static_cast<char>(t >> 7U));  // 0x00 for t < 128
    };
    const auto req = [&](std::string& b) {  // valid required i32 (field 1) prefix
        put_tag(b, 1, 0);
        put_varint(b, 7);
    };

    // string s (field 12, wire LEN): the BorrowString reader (length read and borrowed view).
    {
        std::string over;
        req(over);
        over2(over, 12, 2);
        put_varint(over, 5);
        over += "hello";
        std::string canon;
        req(canon);
        put_tag(canon, 12, 2);
        put_varint(canon, 5);
        canon += "hello";
        Arena ao;
        Arena ac;
        const p2::Scalars* mo = p2::Scalars::decode(ByteView(over), ao);
        const p2::Scalars* mc = p2::Scalars::decode(ByteView(canon), ac);
        REQUIRE(mo != nullptr);
        REQUIRE(mc != nullptr);
        REQUIRE(mc->s().has_value());
        CHECK(mo->s() == mc->s());
        CHECK(mo->s() == "hello");
    }

    // fixed64 f64 (field 8, wire I64): the read_fixed64 reader.
    {
        const std::uint64_t bits = 0x0102030405060708ULL;
        std::string over;
        req(over);
        over2(over, 8, 1);
        put_le(over, bits, 8);
        std::string canon;
        req(canon);
        put_tag(canon, 8, 1);
        put_le(canon, bits, 8);
        Arena ao;
        Arena ac;
        const p2::Scalars* mo = p2::Scalars::decode(ByteView(over), ao);
        const p2::Scalars* mc = p2::Scalars::decode(ByteView(canon), ac);
        REQUIRE(mo != nullptr);
        REQUIRE(mc != nullptr);
        REQUIRE(mc->f64().has_value());
        CHECK(mo->f64() == mc->f64());
        CHECK(mo->f64() == bits);
    }

    // bool b (field 11, wire Varint): the bool-mask set/clear codegen.
    {
        std::string over;
        req(over);
        over2(over, 11, 0);
        put_varint(over, 1);
        std::string canon;
        req(canon);
        put_tag(canon, 11, 0);
        put_varint(canon, 1);
        Arena ao;
        Arena ac;
        const p2::Scalars* mo = p2::Scalars::decode(ByteView(over), ao);
        const p2::Scalars* mc = p2::Scalars::decode(ByteView(canon), ac);
        REQUIRE(mo != nullptr);
        REQUIRE(mc != nullptr);
        REQUIRE(mc->b().has_value());
        CHECK(mo->b() == mc->b());
        CHECK(mo->b() == true);
    }

    // singular enum state (p3 field 4, wire Varint): the InlineEnum reader.
    {
        std::string over;
        over2(over, 4, 0);
        put_varint(over, 1);  // STATE_ON
        std::string canon;
        put_tag(canon, 4, 0);
        put_varint(canon, 1);
        Arena ao;
        Arena ac;
        const p3::Msg* mo = p3::Msg::decode(ByteView(over), ao);
        const p3::Msg* mc = p3::Msg::decode(ByteView(canon), ac);
        REQUIRE(mo != nullptr);
        REQUIRE(mc != nullptr);
        CHECK(mo->state() == mc->state());
        CHECK(mo->state() == p3::State::ON);
    }

    // repeated packed nums (p3 field 6, wire LEN packed): the packed bulk-fill path.
    {
        std::string over;
        over2(over, 6, 2);
        put_varint(over, 3);
        put_varint(over, 5);
        put_varint(over, 6);
        put_varint(over, 7);  // packed [5, 6, 7]
        std::string canon;
        put_tag(canon, 6, 2);
        put_varint(canon, 3);
        put_varint(canon, 5);
        put_varint(canon, 6);
        put_varint(canon, 7);
        Arena ao;
        Arena ac;
        const p3::Msg* mo = p3::Msg::decode(ByteView(over), ao);
        const p3::Msg* mc = p3::Msg::decode(ByteView(canon), ac);
        REQUIRE(mo != nullptr);
        REQUIRE(mc != nullptr);
        REQUIRE(mo->nums().size() == mc->nums().size());
        REQUIRE(mo->nums().size() == 3);
        CHECK(mo->nums()[0] == 5);
        CHECK(mo->nums()[2] == 7);
    }

    // repeated unpacked (p3 field 7, wire Varint element): the append-per-element path. An
    // over-long and a canonical element tag in the same message both append.
    {
        std::string buf;
        over2(buf, 7, 0);
        put_varint(buf, 8);
        put_tag(buf, 7, 0);  // canonical element tag
        put_varint(buf, 9);
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->unpacked().size() == 2);
        CHECK(m->unpacked()[0] == 8);
        CHECK(m->unpacked()[1] == 9);
    }

    // The kinds below are checked against the value they carry. `over` appends field `f`'s tag
    // (wire type `w`), over-long, then `value`.
    const auto over = [&](std::string& b, std::uint32_t f, std::uint32_t w,
                          std::string_view value) {
        over2(b, f, w);
        b += value;
    };
    Arena arena;

    // fixed32 f32 (field 7, wire I32).
    {
        std::string value;
        put_le(value, 0x01020304U, 4);
        std::string buf;
        req(buf);
        over(buf, 7, 5, value);
        const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        CHECK(m->f32() == 0x01020304U);
    }

    // singular sub-message self (p3 field 5), stored by pointer.
    {
        std::string value;
        put_varint(value, 2);  // length
        put_tag(value, 1, 0);  // implicit_i = 99
        put_varint(value, 99);
        std::string buf;
        over(buf, 5, 2, value);
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->self() != nullptr);
        CHECK(m->self()->implicit_i() == 99);
    }

    // singular sub-message d (main.Main field 1), stored inline.
    {
        std::string value;
        put_varint(value, 2);  // length
        put_tag(value, 1, 0);  // v = 42
        put_varint(value, 42);
        std::string buf;
        over(buf, 1, 2, value);
        const main::Main* m = main::Main::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->d() != nullptr);
        CHECK(m->d()->v() == 42);
    }

    // oneof members: the scalar a (p3 field 10) and the sub-message cn (p2.Container field 4).
    {
        std::string value;
        put_varint(value, 7);
        std::string buf;
        over(buf, 10, 0, value);
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        std::int32_t a = 0;
        m->pick([&](p3::Msg::Pick::a, std::int32_t v) { a = v; },
                [](auto, auto) { FAIL("unexpected oneof member"); });
        CHECK(a == 7);
    }
    {
        std::string value;
        put_varint(value, 2);  // length
        put_tag(value, 1, 0);  // x = 7
        put_varint(value, 7);
        std::string buf;
        over(buf, 4, 2, value);
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena);
        REQUIRE(c != nullptr);
        std::optional<std::int32_t> x;
        c->choice([&](p2::Container::Choice::cn, const p2::Container::Nested& n) { x = n.x(); },
                  [](auto, auto) { FAIL("unexpected oneof member"); });
        CHECK(x == std::optional<std::int32_t>(7));
    }

    // repeated sub-message items (p2.Container field 5): an over-long and a canonical element tag.
    {
        std::string buf;
        over(buf, 5, 2, std::string_view("\x02\x08\x01", 3));  // Nested { x = 1 }
        put_len(buf, 5, std::string_view("\x08\x02", 2));      // Nested { x = 2 }
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena);
        REQUIRE(c != nullptr);
        REQUIRE(c->items().size() == 2);
        CHECK(c->items()[0].x() == std::optional<std::int32_t>(1));
        CHECK(c->items()[1].x() == std::optional<std::int32_t>(2));
    }

    // repeated packed fixed32 codes (p3 field 13, wire LEN packed): the fixed-width fill.
    {
        std::string value;
        put_varint(value, 8);  // length
        put_le(value, 10, 4);
        put_le(value, 20, 4);
        std::string buf;
        over(buf, 13, 2, value);
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->codes().size() == 2);
        CHECK(m->codes()[0] == 10);
        CHECK(m->codes()[1] == 20);
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of accessor assertions
TEST_CASE("arena-decode: submessage, repeated, map, oneof fixture", "[arena-decode]") {
    const std::string bin = fixture("msg.bin");
    Arena arena;
    const p3::Msg* m = p3::Msg::decode(ByteView(bin), arena);
    REQUIRE(m != nullptr);
    CHECK(m->implicit_i() == 10);
    CHECK(m->state() == p3::State::ON);
    REQUIRE(m->self());  // sub-message via arena pointer
    CHECK(m->self()->implicit_i() == 99);
    REQUIRE(m->nums().size() == 3);  // packed repeated
    CHECK(m->nums()[0] == 1);
    CHECK(m->nums()[2] == 3);
    REQUIRE(m->unpacked().size() == 2);  // expanded repeated
    CHECK(m->unpacked()[0] == 4);
    REQUIRE(m->states().size() == 2);  // repeated enum
    bool picked_a = false;  // oneof reader: the active member dispatches to its typed handler
    m->pick(
        [&](p3::Msg::Pick::a, std::int32_t v) {
            picked_a = true;
            CHECK(v == 7);
        },
        [](auto, auto) { FAIL("unexpected oneof member"); });
    CHECK(picked_a);
    REQUIRE(m->counts().size() == 2);  // map<string,int32>
    REQUIRE(m->counts().find(std::string_view("x")) != m->counts().end());
    CHECK(m->counts().find(std::string_view("x"))->value() == 1);
    CHECK(m->counts().find(std::string_view("y"))->value() == 2);
}

// Packed fixed-width scalars (double = I64, fixed32 = I32) take the decoder's bulk-copy path (the
// wire span is the array's little-endian byte image, filled in one memcpy) and its rejection of a
// malformed span whose length isn't a whole multiple of the element width.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of accessor assertions
TEST_CASE("arena-decode: packed fixed-width scalars (bulk-copy path)", "[arena-decode]") {
    std::string reals;  // three doubles
    for (const double d : {1.5, -2.0, 3.25}) {
        std::uint64_t bitpat = 0;
        std::memcpy(&bitpat, &d, sizeof bitpat);
        put_le(reals, bitpat, 8);
    }
    std::string codes;  // four fixed32
    for (const std::uint32_t c : {10U, 20U, 30U, 40U}) {
        put_le(codes, c, 4);
    }
    std::string buf;
    put_len(buf, 12, reals);  // Msg.reals (packed double)
    put_len(buf, 13, codes);  // Msg.codes (packed fixed32)
    Arena arena;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    const auto bits = [](double d) {
        std::uint64_t b = 0;
        std::memcpy(&b, &d, sizeof b);
        return b;
    };
    REQUIRE(m->reals().size() == 3);
    CHECK(bits(m->reals()[0]) == bits(1.5));  // exact byte image (avoids -Wfloat-equal)
    CHECK(bits(m->reals()[1]) == bits(-2.0));
    CHECK(bits(m->reals()[2]) == bits(3.25));
    REQUIRE(m->codes().size() == 4);
    CHECK(m->codes()[0] == 10);
    CHECK(m->codes()[3] == 40);

    // A packed fixed span whose length isn't a multiple of the element width is malformed.
    std::string bad;
    put_len(bad, 13, std::string_view("\x0a\x00\x00\x00\x63", 5));  // 5 bytes, not a multiple of 4
    Arena bad_arena;
    CHECK(p3::Msg::decode(ByteView(bad), bad_arena) == nullptr);
}

// Packed varint arrays take the path that pre-sizes from the wire length and then trims
// (shrink_last), an upper-bound reserve because a varint element is 1..10 bytes. These pin its
// values across the trim, a re-grow on a second occurrence of the field, and the two wire forms a
// proto3 packed field accepts. Field 6 (Msg.nums) is packed int32.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of accessor assertions
TEST_CASE("arena-decode: packed-varint fill (pre-size / trim / re-grow / mixed forms)",
          "[arena-decode]") {
    const auto packed = [](std::initializer_list<std::uint64_t> vs) {
        std::string p;
        for (const std::uint64_t v : vs) {
            put_varint(p, v);
        }
        return p;
    };

    SECTION("empty packed span decodes to an empty array") {
        std::string buf;
        put_len(buf, 6, std::string_view{});  // nums: a zero-length LEN payload
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        CHECK(m->nums().empty());
    }

    SECTION("two packed occurrences re-grow the array after the first trim") {
        std::string buf;
        put_len(buf, 6, packed({1, 2}));
        put_len(buf, 6, packed({3, 4, 5}));
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->nums().size() == 5);
        CHECK(m->nums()[0] == 1);
        CHECK(m->nums()[4] == 5);
    }

    SECTION("packed then expanded elements of the same field accumulate") {
        std::string buf;
        put_len(buf, 6, packed({7, 8}));  // packed form (LEN)
        put_tag(buf, 6, 0);               // then an expanded element (wire type varint)
        put_varint(buf, 9);
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->nums().size() == 3);
        CHECK(m->nums()[0] == 7);
        CHECK(m->nums()[2] == 9);
    }
}

// A repeated field's array grows where it lies while it is the arena's latest allocation. The first
// three sections, one per grow site (the expanded element, the packed varint fill and the packed
// fixed-width fill), allocate only the message and the array, so the arena's bytes in use show
// whether a grow moved the array: a moved array leaves its old copy behind.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of accessor assertions
TEST_CASE("arena-decode: a repeated field's array grows in place", "[arena-decode]") {
    SECTION("expanded elements double the array where it lies") {
        std::string buf;
        for (std::uint64_t i = 0; i < 100; ++i) {
            put_tag(buf, 7, 0);  // unpacked: repeated int32, [packed = false]
            put_varint(buf, i);
        }
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->unpacked().size() == 100);
        CHECK(m->unpacked()[0] == 0);
        CHECK(m->unpacked()[99] == 99);
        // Capacity 4 doubled to 128 in place; moving would have left 4 + 8 + ... + 64 behind.
        CHECK(arena.bytes_used() == sizeof(p3::Msg) + (128 * sizeof(std::int32_t)));
    }

    SECTION("a second packed varint occurrence extends the trimmed array") {
        std::string buf;
        put_len(buf, 6, std::string_view("\x01\x02", 2));  // nums: packed int32
        put_len(buf, 6, std::string_view("\x03\x04\x05", 3));
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->nums().size() == 5);
        CHECK(m->nums()[0] == 1);
        CHECK(m->nums()[4] == 5);
        CHECK(arena.bytes_used() == sizeof(p3::Msg) + (5 * sizeof(std::int32_t)));
    }

    SECTION("a second packed fixed-width occurrence extends the array") {
        std::string buf;
        put_len(buf, 13, std::string_view("\x01\x00\x00\x00\x02\x00\x00\x00", 8));  // codes
        put_len(buf, 13, std::string_view("\x03\x00\x00\x00", 4));
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->codes().size() == 3);
        CHECK(m->codes()[0] == 1);
        CHECK(m->codes()[2] == 3);
        CHECK(arena.bytes_used() == sizeof(p3::Msg) + (3 * sizeof(std::uint32_t)));
    }

    SECTION("a packed occurrence extends an array of expanded elements from its capacity") {
        std::string buf;
        for (std::uint64_t i = 0; i < 5; ++i) {  // capacity 8, 5 used
            put_tag(buf, 7, 0);
            put_varint(buf, i);
        }
        put_len(buf, 7, std::string_view("\x05\x06\x07\x08\x09\x0a\x0b\x0c\x0d\x0e", 10));
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->unpacked().size() == 15);
        CHECK(m->unpacked()[4] == 4);
        CHECK(m->unpacked()[14] == 14);
        CHECK(arena.bytes_used() == sizeof(p3::Msg) + (15 * sizeof(std::int32_t)));
    }

    SECTION("a trimmed packed array records its trimmed size, so it moves past a later array") {
        std::string buf;
        put_len(buf, 6, std::string_view("\xac\x02", 2));  // nums: 300, room for 2, trimmed to 1
        for (std::uint64_t i = 100; i < 104; ++i) {        // unpacked: right after the trim
            put_tag(buf, 7, 0);
            put_varint(buf, i);
        }
        put_len(buf, 6, std::string_view("\x07", 1));
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->nums().size() == 2);
        CHECK(m->nums()[0] == 300);
        CHECK(m->nums()[1] == 7);
        REQUIRE(m->unpacked().size() == 4);
        CHECK(m->unpacked()[0] == 100);
        CHECK(m->unpacked()[3] == 103);
    }

    SECTION("an array with a sub-message after it moves, and the sub-message stays intact") {
        std::string sub;
        put_tag(sub, 1, 0);  // implicit_i
        put_varint(sub, 77);
        put_tag(sub, 2, 0);  // explicit_i
        put_varint(sub, 88);
        put_len(sub, 3, std::string_view("sub"));  // name
        std::string buf;
        for (std::uint64_t i = 0; i < 4; ++i) {  // fills the first capacity of 4
            put_tag(buf, 7, 0);
            put_varint(buf, 1000 + i);
        }
        put_len(buf, 5, sub);  // self: allocated right after the array
        for (std::uint64_t i = 4; i < 40; ++i) {
            put_tag(buf, 7, 0);
            put_varint(buf, 1000 + i);
        }
        Arena arena;
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->unpacked().size() == 40);
        CHECK(m->unpacked()[0] == 1000);
        CHECK(m->unpacked()[39] == 1039);
        REQUIRE(m->self() != nullptr);
        CHECK(m->self()->implicit_i() == 77);
        CHECK(m->self()->explicit_i() == std::optional<std::int32_t>(88));
        CHECK(m->self()->name() == "sub");
    }
}

TEST_CASE("arena-decode: message-value and enum-value maps fixture", "[arena-decode]") {
    const std::string bin = fixture("container.bin");
    Arena arena;
    const p2::Container* c = p2::Container::decode(ByteView(bin), arena);
    REQUIRE(c != nullptr);
    REQUIRE(c->by_name().size() == 2);
    const auto alpha = c->by_name().find(std::string_view("alpha"));
    REQUIRE(alpha != c->by_name().end());
    REQUIRE(alpha->value());  // map value is a sub-message
    CHECK(alpha->value()->x() == 11);
    CHECK(c->by_name().find(std::string_view("beta"))->value()->x() == 22);
    REQUIRE(c->by_id().size() == 2);
    CHECK(c->by_id().find(1)->value() == p2::Color::RED);
    CHECK(c->by_id().find(2)->value() == p2::Color::NEG);  // negative enum
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of accessor assertions
TEST_CASE("arena-decode: group (delimited) fixture", "[arena-decode]") {
    const std::string bin = fixture("all_wire.bin");
    Arena arena;
    const ::rp::arena::wire::AllWire* m = ::rp::arena::wire::AllWire::decode(ByteView(bin), arena);
    REQUIRE(m != nullptr);
    CHECK(m->zz() == -1234567890123LL);
    CHECK(m->fx() == 305419896U);
    CHECK(m->s() == "wire");
    REQUIRE(m->nested());
    CHECK(m->nested()->zz() == 7);
    REQUIRE(m->packed().size() == 3);
    REQUIRE(m->g());  // a group sub-message
    CHECK(m->g()->a() == 99);
    bool got_oi = false;
    m->pick(
        [&](::rp::arena::wire::AllWire::Pick::oi, std::int32_t v) {
            got_oi = true;
            CHECK(v == 5);
        },
        [](auto, auto) { FAIL("unexpected oneof member"); });
    CHECK(got_oi);
}

// A probe into a oneof member: `mid` (4) precedes the oneof's int member (5), so rp_do_4's probe
// jumps straight to rp_do_5, and the store and discriminant on that route must match the general
// path's. The golden pins the probe; this runs its destination.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of accessor assertions
TEST_CASE("arena-decode: a probe past a straddling oneof stores the member", "[arena-decode]") {
    Arena arena;
    std::string wire;  // mid=7, tail=9 (conformant ascending order)
    put_tag(wire, 4, 0);
    put_varint(wire, 7);
    put_tag(wire, 5, 0);
    put_varint(wire, 9);
    const p2::OneofGroupStraddle* m = p2::OneofGroupStraddle::decode(ByteView(wire), arena);
    REQUIRE(m != nullptr);
    CHECK(m->mid() == std::optional<std::int32_t>(7));
    bool tailed = false;
    m->pick(
        [&](p2::OneofGroupStraddle::Pick::tail, std::int32_t v) {
            tailed = true;
            CHECK(v == 9);
        },
        [](auto, auto) { FAIL("unexpected oneof member"); });
    CHECK(tailed);

    // With the group present instead, its arm in the general switch stores it; no probe targets a
    // group.
    std::string wire2;
    put_tag(wire2, 2, 3);  // head: start group
    put_tag(wire2, 3, 0);
    put_varint(wire2, 1);  // x = 1
    put_tag(wire2, 2, 4);  // end group
    put_tag(wire2, 4, 0);
    put_varint(wire2, 8);
    const p2::OneofGroupStraddle* g = p2::OneofGroupStraddle::decode(ByteView(wire2), arena);
    REQUIRE(g != nullptr);
    CHECK(g->mid() == std::optional<std::int32_t>(8));
    bool headed = false;
    g->pick(
        [&](p2::OneofGroupStraddle::Pick::head, const p2::OneofGroupStraddle::Head& h) {
            headed = true;
            CHECK(h.x() == std::optional<std::int32_t>(1));
        },
        [](auto, auto) { FAIL("unexpected oneof member"); });
    CHECK(headed);
}

// Group framing edge cases through the arena decode path (test_wire.cpp pins the runtime's own
// scan): each block hand-builds one wire shape the end-of-group scan must decide and checks the
// decode outcome.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of framing cases
TEST_CASE("arena-decode: group framing -- terminator recognition and errors", "[arena-decode]") {
    Arena arena;

    // A LEN value whose payload happens to contain EGROUP bytes: the string keeps those bytes and
    // the group ends at the next real EGROUP tag.
    {
        std::string w;
        put_tag(w, 2, 3);  // pick.g: SGROUP
        put_tag(w, 4, 2);  // s: LEN, length 2
        put_varint(w, 2);
        put_tag(w, 2, 4);  // payload byte 1: 0x14, the encoding of EGROUP(2)
        w += 'x';          // payload byte 2
        put_tag(w, 2, 4);  // the real EGROUP
        const p2::OneofGroup* m = p2::OneofGroup::decode(ByteView(w), arena);
        REQUIRE(m != nullptr);
        bool got = false;
        m->pick(
            [&](p2::OneofGroup::Pick::g, const p2::OneofGroup::G& g) {
                got = true;
                CHECK(g.s() == std::string_view("\x14x", 2));
            },
            [](auto, auto) { FAIL("unexpected member"); });
        CHECK(got);
    }

    // An EGROUP with the wrong field number is a mismatched close, at any nesting.
    {
        std::string w;
        put_tag(w, 2, 3);  // SGROUP(2)
        put_tag(w, 3, 4);  // EGROUP(3)
        ArenaDecodeError err{};
        CHECK(p2::OneofGroup::decode(ByteView(w), arena, &err) == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::Wire);
        CHECK(err.wire == WireError::EndGroupMismatch);
    }

    // The outer group's EGROUP seen inside the inner group closes nothing: the inner frame
    // reports the mismatch rather than letting the outer terminator leak through.
    {
        std::string w;
        put_tag(w, 1, 3);  // WithGroup.mygroup: SGROUP(1)
        put_tag(w, 3, 3);  // inner: SGROUP(3)
        put_tag(w, 1, 4);  // EGROUP(1), the outer terminator, inside the inner frame
        ArenaDecodeError err{};
        CHECK(p2::WithGroup::decode(ByteView(w), arena, &err) == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::Wire);
        CHECK(err.wire == WireError::EndGroupMismatch);
    }

    // A non-minimally-encoded EGROUP tag still terminates (the tag reader normalizes it).
    {
        std::string w;
        put_tag(w, 2, 3);              // SGROUP(2)
        w += static_cast<char>(0x94);  // EGROUP(2)'s tag value 20, over-long: 0x94 0x00
        w += static_cast<char>(0x00);
        const p2::OneofGroup* m = p2::OneofGroup::decode(ByteView(w), arena);
        REQUIRE(m != nullptr);
        bool got = false;
        m->pick([&](p2::OneofGroup::Pick::g, const p2::OneofGroup::G&) { got = true; },
                [](auto, auto) { FAIL("unexpected member"); });
        CHECK(got);
    }

    // A group whose own number recurs as a field inside it: EGROUP(2) must end the group, not be
    // read as another occurrence of field 2; the inner field still decodes normally.
    {
        std::string w;
        put_tag(w, 2, 3);  // G: SGROUP(2)
        put_tag(w, 2, 0);  // two = 7 (same number as the group)
        put_varint(w, 7);
        put_tag(w, 2, 4);  // EGROUP(2)
        const p2::GroupNumberReuse* m = p2::GroupNumberReuse::decode(ByteView(w), arena);
        REQUIRE(m != nullptr);
        REQUIRE(m->g() != nullptr);
        CHECK(m->g()->two() == std::optional<std::int32_t>(7));
    }

    // Input ending before the EGROUP is an unterminated group, at depth too.
    {
        std::string w;
        put_tag(w, 2, 3);  // SGROUP(2), then nothing
        ArenaDecodeError err{};
        CHECK(p2::OneofGroup::decode(ByteView(w), arena, &err) == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::Wire);
        CHECK(err.wire == WireError::UnterminatedGroup);

        std::string w2;
        put_tag(w2, 1, 3);  // SGROUP(1)
        put_tag(w2, 3, 3);  // inner SGROUP(3), then nothing
        ArenaDecodeError err2{};
        CHECK(p2::WithGroup::decode(ByteView(w2), arena, &err2) == nullptr);
        CHECK(err2.code == ArenaDecodeError::Code::Wire);
        CHECK(err2.wire == WireError::UnterminatedGroup);
    }

    // A stray EGROUP outside any group.
    {
        std::string w;
        put_tag(w, 5, 0);
        put_varint(w, 1);
        put_tag(w, 2, 4);  // EGROUP(2) with no open group
        ArenaDecodeError err{};
        CHECK(p2::OneofGroup::decode(ByteView(w), arena, &err) == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::Wire);
        CHECK(err.wire == WireError::UnexpectedEndGroup);
    }

    // A wire error inside a group body in a sub-message, caught by the extent scan.
    {
        std::string sub;
        put_tag(sub, 1, 0);  // zz = 1
        put_varint(sub, 2);
        put_tag(sub, 8, 3);              // SGROUP(8)
        sub += static_cast<char>(0x98);  // a truncated tag varint (continuation bit, then end)
        std::string w;
        put_tag(w, 1, 0);  // zz = 1
        put_varint(w, 2);
        put_tag(w, 6, 2);  // nested
        put_varint(w, sub.size());
        w += sub;
        ArenaDecodeError err{};
        CHECK(::rp::arena::wire::AllWire::decode(ByteView(w), arena, &err) == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::Wire);
        CHECK(err.wire == WireError::TruncatedVarint);
    }
}

// Repeated groups, google_message2's shape: each element is scanned to its EGROUP and decoded into
// the arena array.
TEST_CASE("arena-decode: repeated group elements decode per element", "[arena-decode]") {
    Arena arena;
    std::string w;
    put_tag(w, 1, 3);  // Item[0]: SGROUP
    put_tag(w, 2, 0);
    put_varint(w, 10);  // v = 10
    put_tag(w, 1, 4);   // EGROUP
    put_tag(w, 1, 3);   // Item[1]: SGROUP, empty
    put_tag(w, 1, 4);   // EGROUP
    put_tag(w, 3, 0);   // tail = 7
    put_varint(w, 7);
    const p2::RepeatedGroup* m = p2::RepeatedGroup::decode(ByteView(w), arena);
    REQUIRE(m != nullptr);
    REQUIRE(m->item().size() == 2);
    CHECK(m->item()[0].v() == std::optional<std::int32_t>(10));
    CHECK(!m->item()[1].v().has_value());
    CHECK(m->tail() == std::optional<std::int32_t>(7));

    // A malformed second element fails the whole decode.
    std::string bad;
    put_tag(bad, 1, 3);
    put_tag(bad, 1, 4);  // Item[0]: empty, fine
    put_tag(bad, 1, 3);  // Item[1]: SGROUP, then wrong close
    put_tag(bad, 5, 4);  // EGROUP(5)
    ArenaDecodeError err{};
    CHECK(p2::RepeatedGroup::decode(ByteView(bad), arena, &err) == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::Wire);
    CHECK(err.wire == WireError::EndGroupMismatch);
}

// An absent explicit-presence field reads as std::nullopt: the optional accessor doesn't apply the
// schema default (proto2 `[default=...]`); a caller applies it with value_or(...). Only field 1
// (required i32) is set here, so every optional field is absent.
TEST_CASE("arena-decode: absent explicit fields read as nullopt", "[arena-decode]") {
    std::string buf;
    put_tag(buf, 1, 0);  // i32 (required) = 5
    put_varint(buf, 5);
    Arena arena;
    const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    CHECK(m->i32() == 5);                 // required, present
    CHECK_FALSE(m->i64().has_value());    // absent -> nullopt (schema had [default = 42])
    CHECK_FALSE(m->b().has_value());      // absent -> nullopt ([default = true])
    CHECK_FALSE(m->fl().has_value());     // absent -> nullopt ([default = 1.5])
    CHECK_FALSE(m->color().has_value());  // absent -> nullopt ([default = COLOR_RED])
    CHECK_FALSE(m->s().has_value());      // absent -> nullopt
    CHECK_FALSE(m->u32().has_value());    // absent -> nullopt
}

// Implicit-presence fields (proto3 without `optional`) have no presence bit: absent, they read
// back the zero default (0, "", the first enum value) as a bare value, not an optional. An absent
// explicit field reads as std::nullopt instead.
TEST_CASE("arena-decode: absent implicit fields read their zero default", "[arena-decode]") {
    Arena arena;
    const p3::Msg* m =
        p3::Msg::decode(ByteView(std::string()), arena);  // empty message: all absent
    REQUIRE(m != nullptr);
    CHECK(m->implicit_i() == 0);               // implicit int32 -> 0
    CHECK(m->name().empty());                  // implicit string -> ""
    CHECK(m->state() == p3::State::UNKNOWN);   // implicit enum  -> first (zero) value
    CHECK(m->nums().empty());                  // absent repeated -> empty view
    CHECK_FALSE(m->explicit_i().has_value());  // explicit int32 -> nullopt (no zero read-through)
}

// A present explicit enum field is an engaged std::optional carrying the decoded value (the
// engaged arm of the optional-enum accessor; the test above covers the nullopt arm).
TEST_CASE("arena-decode: present explicit enum is an engaged optional", "[arena-decode]") {
    std::string buf;
    put_tag(buf, 1, 0);  // i32 (required) = 1
    put_varint(buf, 1);
    put_tag(buf, 16, 0);  // color (optional enum) = RED (1)
    put_varint(buf, 1);
    Arena arena;
    const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    REQUIRE(m->color().has_value());      // engaged
    CHECK(m->color() == p2::Color::RED);  // ...with the decoded value
}

TEST_CASE("arena-decode: a missing required field fails the parse", "[arena-decode]") {
    std::string buf;
    put_tag(buf, 2, 0);  // i64 only; field 1 (required i32) is absent
    put_varint(buf, 1);
    Arena arena;
    ArenaDecodeError err;
    const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena, &err);
    CHECK(m == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::MissingRequired);
    CHECK(err.field_number == 1);
    CHECK(to_string(err) == "missing required field 1");
}

TEST_CASE("arena-decode: malformed input fails with a wire error", "[arena-decode]") {
    const std::string buf("\x08\x80", 2);  // field 1 varint, continuation bit set then truncated
    Arena arena;
    ArenaDecodeError err;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena, &err);
    CHECK(m == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::Wire);
    CHECK(err.wire == WireError::TruncatedVarint);
    CHECK(to_string(err) == "truncated varint");
}

TEST_CASE("arena-decode: to_string names the wire error for a wire error only", "[arena-decode]") {
    // A reused error keeps the wire error of an earlier failure; other codes must not print it.
    using Code = ArenaDecodeError::Code;
    struct Case {
        Code code;
        std::uint32_t field_number;
        std::string_view text;
    };
    const Case cases[] = {
        {Code::None, 0, "no error"},
        {Code::Wire, 0, "truncated varint"},
        {Code::OutOfMemory, 0, "arena exhausted"},
        {Code::RecursionTooDeep, 0, "depth limit exceeded"},
        {Code::MissingRequired, 3, "missing required field 3"},
        {Code::RepeatedSingularMessage, 4, "sub-message in field 4 occurs twice"},
        {Code::StringTooLong, 0, "string too long"},
        {Code::InputTooLarge, 0, "input of 4 GiB or more"},
    };
    for (const Case& c : cases) {
        CHECK(to_string(ArenaDecodeError{c.code, WireError::TruncatedVarint, c.field_number}) ==
              c.text);
    }
}

TEST_CASE("arena-decode: excessive nesting hits the recursion guard", "[arena-decode]") {
    // p3.Msg.self is a Msg; nest it well past kMaxDecodeDepth (100).
    std::string buf;  // innermost empty Msg
    for (int i = 0; i < 150; ++i) {
        std::string outer;
        put_len(outer, 5, buf);  // field 5 (self) = the inner message
        buf = std::move(outer);
    }
    Arena arena;
    ArenaDecodeError err;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena, &err);
    CHECK(m == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::RecursionTooDeep);
}

TEST_CASE("arena-decode: nesting exactly at the depth limit is accepted, one past is rejected",
          "[arena-decode]") {
    SECTION("exactly at kMaxDecodeDepth parses") {
        Arena arena;
        ArenaDecodeError err;
        const p3::Msg* m = p3::Msg::decode(ByteView(nest_self(100)), arena, &err);
        CHECK(m != nullptr);
        CHECK(err.code == ArenaDecodeError::Code::None);
    }
    SECTION("one past kMaxDecodeDepth is rejected") {
        Arena arena;
        ArenaDecodeError err;
        const p3::Msg* m = p3::Msg::decode(ByteView(nest_self(101)), arena, &err);
        CHECK(m == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::RecursionTooDeep);
    }
}

TEST_CASE("arena-decode: a capacity-limited arena surfaces OutOfMemory", "[arena-decode]") {
    // A capacity limit below the root message's storage makes the first arena allocation fail, and
    // the decode returns nullptr with OutOfMemory: the path a failed heap allocation takes too,
    // which a test can't reach otherwise.
    Arena arena;
    arena.set_capacity_limit(8);
    ArenaDecodeError err;
    const p3::Msg* m = p3::Msg::decode(ByteView(""), arena, &err);
    CHECK(m == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::OutOfMemory);
}

TEST_CASE("arena-decode: an unknown field is dropped", "[arena-decode]") {
    std::string buf;
    put_tag(buf, 1, 0);  // i32 (required) = 9
    put_varint(buf, 9);
    put_tag(buf, 999, 0);  // unknown field number
    put_varint(buf, 12345);
    Arena arena;
    const p2::Scalars* m = p2::Scalars::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);  // unknown field skipped, not an error
    CHECK(m->i32() == 9);
}

// Decodes a message whose sub-message, repeated, map-value and oneof fields have types imported
// from other files (other namespaces): the cross-file path the
// `::rapidproto::arena_detail::decode_into` forwarder handles.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of cross-file assertions
TEST_CASE("arena-decode: imported (cross-file) sub-messages decode through the forwarder",
          "[arena-decode]") {
    const auto dep = [](int v) {
        std::string d;
        put_tag(d, 1, 0);  // dep.Dep field 1 (v), varint
        put_varint(d, static_cast<std::uint64_t>(v));
        return d;
    };
    std::string buf;
    put_len(buf, 1, dep(42));  // Main.d    : singular imported dep.Dep
    put_len(buf, 5, dep(7));   // Main.ds[0]: repeated imported message
    put_len(buf, 5, dep(8));   // Main.ds[1]
    std::string entry;         // Main.dm[3] = dep.Dep{99} : map<int32, imported message>
    put_tag(entry, 1, 0);
    put_varint(entry, 3);
    put_len(entry, 2, dep(99));
    put_len(buf, 6, entry);
    put_len(buf, 7, dep(5));  // Main.choice.od: oneof imported message member

    Arena arena;
    ArenaDecodeError err;
    const main::Main* m = main::Main::decode(ByteView(buf), arena, &err);
    REQUIRE(m != nullptr);
    CHECK(err.code == ArenaDecodeError::Code::None);
    REQUIRE(m->d());
    CHECK(m->d()->v() == 42);  // singular cross-file
    REQUIRE(m->ds().size() == 2);
    CHECK(m->ds()[0].v() == 7);  // repeated cross-file
    CHECK(m->ds()[1].v() == 8);
    REQUIRE(m->dm().find(3) != m->dm().end());
    CHECK(m->dm().find(3)->value()->v() == 99);  // map-value cross-file
    bool chose_od =
        false;  // oneof reader: a sub-message member arrives by const-ref (no null-check)
    m->choice(
        [&](main::Main::Choice::od, const dep::Dep& d) {
            chose_od = true;
            CHECK(d.v() == 5);
        },
        [](auto, auto) { FAIL("unexpected choice member"); });
    CHECK(chose_od);
}

// A nested group whose message type is a single-bool wrapper: decoded as a group, the wrapper
// inlined, reached through its const T* accessor (null when absent, the bool through ->).
TEST_CASE("arena-decode: single-bool-wrapper group field", "[arena-decode]") {
    std::string inner;  // Inner { flag (field 4, varint) = true }
    put_tag(inner, 4, 0);
    put_varint(inner, 1);
    std::string group;  // MyGroup { a (field 2) = 7; Inner (field 3, group) { ... } }
    put_tag(group, 2, 0);
    put_varint(group, 7);
    put_tag(group, 3, 3);  // SGROUP for Inner
    group += inner;
    put_tag(group, 3, 4);  // EGROUP for Inner
    std::string buf;       // WithGroup { MyGroup (field 1, group) { ... } }
    put_tag(buf, 1, 3);    // SGROUP for MyGroup
    buf += group;
    put_tag(buf, 1, 4);  // EGROUP for MyGroup

    Arena arena;
    const p2::WithGroup* w = p2::WithGroup::decode(ByteView(buf), arena);
    REQUIRE(w != nullptr);
    REQUIRE(w->mygroup());
    CHECK(w->mygroup()->a() == 7);
    CHECK(w->mygroup()->inner());          // the wrapper was present
    CHECK(w->mygroup()->inner()->flag());  // ...and its bool decoded to true
}

// More than 64 required fields take the multi-word transient required-presence mask: all present
// decodes, and a single omission (field 65, in the second mask word) fails.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): a builder lambda + two sections
TEST_CASE("arena-decode: more than 64 required fields validate correctly", "[arena-decode]") {
    const auto build = [](int omit) {
        std::string buf;
        for (int f = 1; f <= 65; ++f) {
            if (f == omit) {
                continue;
            }
            put_tag(buf, static_cast<std::uint32_t>(f), 0);
            put_varint(buf, static_cast<std::uint64_t>(f));
        }
        return buf;
    };
    Arena arena;
    SECTION("all present") {
        const mr::ManyRequired* m = mr::ManyRequired::decode(ByteView(build(0)), arena);
        REQUIRE(m != nullptr);
        CHECK(m->f1() == 1);
        CHECK(m->f65() == 65);  // last field, second mask word
    }
    SECTION("field 65 missing") {
        ArenaDecodeError err;
        const mr::ManyRequired* m = mr::ManyRequired::decode(ByteView(build(65)), arena, &err);
        CHECK(m == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::MissingRequired);
        CHECK(err.field_number == 65);
    }
}

// A singular sub-message occurring more than once is rejected (a read-only message can't merge).
TEST_CASE("arena-decode: a repeated singular sub-message is rejected", "[arena-decode]") {
    std::string buf;
    put_len(buf, 5, std::string());  // p3.Msg.self (singular message) ...
    put_len(buf, 5, std::string());  // ...occurring twice
    Arena arena;
    ArenaDecodeError err;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena, &err);
    CHECK(m == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::RepeatedSingularMessage);
    CHECK(err.field_number == 5);
}

// A singular scalar or string occurring more than once takes the last value, and string values
// are never joined: the usual source of such input, two concatenated messages, joins message
// bytes, not field values. docs/semantics.md#fields-that-appear-more-than-once states the rule.
TEST_CASE("arena-decode: a repeated singular scalar or string takes the last value",
          "[arena-decode]") {
    std::string buf;
    put_tag(buf, 1, 0);  // implicit_i = 1
    put_varint(buf, 1);
    put_len(buf, 3, "AAA");  // name = "AAA"
    put_tag(buf, 1, 0);      // implicit_i = 2, the value kept
    put_varint(buf, 2);
    put_len(buf, 3, "BBB");  // name = "BBB", the value kept, not "AAABBB"
    Arena arena;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    CHECK(m->implicit_i() == 2);
    CHECK(m->name() == "BBB");
}

// A sub-message oneof member repeating while the oneof still holds it is rejected, as a singular
// sub-message field outside a oneof is: protobuf would merge the two (x=7 here), and a read-only
// message can't (docs/semantics.md#fields-that-appear-more-than-once). The rejection keys on the
// oneof's current case, since a different member in between clears the oneof, and protobuf then
// starts the later occurrence fresh, as plain last-wins does.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): two independent wire inputs
TEST_CASE("arena-decode: a repeated sub-message oneof member is rejected", "[arena-decode]") {
    std::string inner;  // p2.Container.Nested { x = 7 }
    put_tag(inner, 1, 0);
    put_varint(inner, 7);

    SECTION("same member twice -- protobuf would merge, so reject") {
        std::string buf;
        put_len(buf, 4, inner);          // choice.cn = Nested{x=7}
        put_len(buf, 4, std::string());  // ...again, while the oneof still holds cn
        Arena arena;
        ArenaDecodeError err;
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena, &err);
        CHECK(c == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::RepeatedSingularMessage);
        CHECK(err.field_number == 4);
    }
    SECTION("another member in between clears it, so the later occurrence is fresh") {
        std::string buf;
        put_len(buf, 4, inner);  // choice.cn = Nested{x=7}
        put_tag(buf, 3, 0);      // choice.ci = 5, which clears cn
        put_varint(buf, 5);
        put_len(buf, 4, std::string());  // cn again, now starting fresh
        Arena arena;
        ArenaDecodeError err;
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena, &err);
        REQUIRE(c != nullptr);  // matches protobuf, which also yields an empty cn here
        CHECK(err.ok());
        bool saw = false;
        c->choice(
            [&](p2::Container::Choice::cn, const p2::Container::Nested& n) {
                saw = true;
                CHECK(!n.x().has_value());
            },
            [](auto, auto) { FAIL("unexpected oneof member"); });
        CHECK(saw);
    }
}

// A map entry repeating its message-typed `value` is rejected for the same reason: protobuf merges
// the two within an entry, so overwriting would hand back a different sub-message. This applies
// within one entry: two entries sharing a key are the ordinary duplicate-key case and still decode
// (the last wins on lookup), as does an entry repeating its scalar `key`.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): three independent wire inputs
TEST_CASE("arena-decode: a map entry repeating its message value is rejected", "[arena-decode]") {
    const std::string v1 = [] {  // Nested{x=7}
        std::string v;
        put_tag(v, 1, 0);
        put_varint(v, 7);
        return v;
    }();

    SECTION("one entry, value twice -- protobuf would merge, so reject") {
        // The second value is empty, so merging and last-wins disagree: protobuf keeps x=7 from
        // the first, while overwriting would drop it. Two identical values would also be rejected,
        // but merging them changes nothing, so they wouldn't show why.
        std::string entry;
        put_len(entry, 1, "a");            // key
        put_len(entry, 2, v1);             // value = Nested{x=7}
        put_len(entry, 2, std::string());  // value again, empty, inside the same entry
        std::string buf;
        put_len(buf, 1, entry);  // p2.Container.by_name
        Arena arena;
        ArenaDecodeError err;
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena, &err);
        CHECK(c == nullptr);
        CHECK(err.code == ArenaDecodeError::Code::RepeatedSingularMessage);
        CHECK(err.field_number == 1);  // the map's field number, not the entry's `value`
    }
    SECTION("two entries sharing a key still decode") {
        std::string e1;
        put_len(e1, 1, "a");
        put_len(e1, 2, v1);
        std::string buf;
        put_len(buf, 1, e1);
        put_len(buf, 1, e1);  // a second entry, not a second value
        Arena arena;
        ArenaDecodeError err;
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena, &err);
        REQUIRE(c != nullptr);
        CHECK(err.ok());
        CHECK(c->by_name().size() == 2);  // both retained; find() takes the last
    }
    SECTION("one entry repeating its scalar key still decodes") {
        std::string entry;
        put_len(entry, 1, "a");
        put_len(entry, 1, "b");  // key again; the last wins, as in protobuf
        put_len(entry, 2, v1);
        std::string buf;
        put_len(buf, 1, entry);
        Arena arena;
        ArenaDecodeError err;
        const p2::Container* c = p2::Container::decode(ByteView(buf), arena, &err);
        REQUIRE(c != nullptr);
        CHECK(err.ok());
        REQUIRE(c->by_name().find(std::string_view("b")) != c->by_name().end());
    }
}

TEST_CASE("arena-decode: oneof keeps the last member set", "[arena-decode]") {
    std::string buf;      // p3.Msg oneof pick { a=10 (int32); b=11 (string) }
    put_tag(buf, 10, 0);  // a = 1
    put_varint(buf, 1);
    put_len(buf, 11, "hi");  // b = "hi"
    put_tag(buf, 10, 0);     // a = 2  (last wins)
    put_varint(buf, 2);
    Arena arena;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    bool picked_a = false;  // last set member wins
    m->pick(
        [&](p3::Msg::Pick::a, std::int32_t v) {
            picked_a = true;
            CHECK(v == 2);
        },
        [](auto, auto) { FAIL("unexpected oneof member"); });
    CHECK(picked_a);
}

TEST_CASE("arena-decode: oneof reader hands a pointer-stored sub-message over by const-ref",
          "[arena-decode]") {
    // xr.Nested.User.pick.chosen is a Def. Def has a string, so it isn't fixed-size and lands in
    // the union as a pointer; the reader dereferences it to a const-ref (unlike inline storage).
    std::string def;
    put_len(def, 1, "x");  // Def.s = "x"
    put_tag(def, 2, 0);    // Def.n = 7
    put_varint(def, 7);
    std::string buf;
    put_len(buf, 4, def);  // User.pick.chosen = Def
    Arena arena;
    const xr::Nested::User* m = xr::Nested::User::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    bool chose = false;
    m->pick(
        [&](xr::Nested::User::Pick::chosen, const xr::Nested::Def& d) {
            chose = true;
            CHECK(d.s() == "x");
            CHECK(d.n() == 7);
        },
        [](auto, auto) { FAIL("unexpected oneof member"); });
    CHECK(chose);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): three decode cases, flat assertions
TEST_CASE("arena-decode: oneof reader -- unset, ignore-unhandled, catch-all", "[arena-decode]") {
    Arena arena;

    // Unset: no oneof member on the wire -> the std::monostate handler fires.
    {
        const p3::Msg* m = p3::Msg::decode(ByteView{}, arena);
        REQUIRE(m != nullptr);
        bool unset = false;
        m->pick([](p3::Msg::Pick::a, std::int32_t) { FAIL("no member was set"); },
                [&](std::monostate) { unset = true; });
        CHECK(unset);
    }

    // Ignore-unhandled: member `a` is set but only a `b` handler is given, so nothing fires and
    // there is no error.
    {
        std::string buf;
        put_tag(buf, 10, 0);  // pick.a = 5
        put_varint(buf, 5);
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        bool fired = false;
        m->pick(
            [&](p3::Msg::Pick::b, std::string_view) { fired = true; });  // `a` omitted -> ignored
        CHECK_FALSE(fired);
    }

    // Catch-all: an unnamed member routes to the (auto, auto) handler.
    {
        std::string buf;
        put_tag(buf, 10, 0);  // pick.a = 9
        put_varint(buf, 9);
        const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
        REQUIRE(m != nullptr);
        bool caught = false;
        m->pick([&](auto, auto) { caught = true; });  // `a` not named -> catch-all
        CHECK(caught);
    }
}

TEST_CASE("arena-decode: oneof reader routes same-typed members by tag", "[arena-decode]") {
    // an.Collide.letters { int32 a = 7; int32 A = 8; }: the same value type, distinct tags.
    std::string buf;
    put_tag(buf, 8, 0);  // letters.A = 42
    put_varint(buf, 42);
    Arena arena;
    const an::Collide* m = an::Collide::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    bool got_upper_a = false;
    m->letters([](an::Collide::Letters::a, std::int32_t) { FAIL("routed to lowercase a"); },
               [&](an::Collide::Letters::A, std::int32_t v) {
                   got_upper_a = true;
                   CHECK(v == 42);
               });
    CHECK(got_upper_a);
}

// A single-bool wrapper field is an ordinary inlined sub-message, so under --unknown-present it
// has its own has_unknown_fields() bit in its own inlined mask. A wrapper sub-message holding an
// unknown field must report it.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): four decode cases, flat assertions
TEST_CASE("arena-decode: a bool-wrapper field reports has_unknown_fields (--unknown-present)",
          "[arena-decode]") {
    const auto build_holder = [](bool wrapper_has_unknown) {
        std::string flag;
        put_tag(flag, 1, 0);  // Flag.value = true
        put_varint(flag, 1);
        if (wrapper_has_unknown) {  // a field the wrapper's schema doesn't know
            put_tag(flag, 5, 0);
            put_varint(flag, 99);
        }
        std::string buf;
        put_len(buf, 1, flag);  // Holder.flag = <wrapper bytes>
        put_tag(buf, 2, 0);     // Holder.n = 7
        put_varint(buf, 7);
        return buf;
    };
    Arena arena;

    // (1) the wrapper carried an unknown field: the wrapper reports it; Holder itself,
    // whose own fields were all known, does not.
    const std::string with = build_holder(/*wrapper_has_unknown=*/true);
    const au::Holder* m = au::Holder::decode(ByteView(with), arena);
    REQUIRE(m != nullptr);
    CHECK(m->flag());
    CHECK(m->flag()->value());
    CHECK(m->flag()->has_unknown_fields());  // carried by the inlined wrapper's own mask
    CHECK_FALSE(m->has_unknown_fields());    // the unknown was inside the wrapper, not Holder
    CHECK(m->n() == 7);

    // (2) a clean wrapper reports no unknown fields.
    const std::string without = build_holder(/*wrapper_has_unknown=*/false);
    const au::Holder* c = au::Holder::decode(ByteView(without), arena);
    REQUIRE(c != nullptr);
    CHECK(c->flag()->value());
    CHECK_FALSE(c->flag()->has_unknown_fields());

    // (3) an unknown field at the Holder level sets Holder's own flag (not the wrapper's).
    std::string top;
    put_tag(top, 9, 0);  // field 9: unknown to Holder
    put_varint(top, 1);
    const au::Holder* h = au::Holder::decode(ByteView(top), arena);
    REQUIRE(h != nullptr);
    CHECK(h->has_unknown_fields());
    CHECK_FALSE(h->flag());

    // (4) The wrapper's own field number with the wrong wire type is a known number, not an unknown
    // field: its `case` arm skips it (not `default:`), so has_unknown_fields() stays false.
    std::string wrong;
    put_len(wrong, 1, std::string("\x01", 1));  // field 1 as length-delimited (bool expects varint)
    std::string buf;
    put_len(buf, 1, wrong);  // Holder.flag = <wrapper with field 1 mistyped>
    const au::Holder* w = au::Holder::decode(ByteView(buf), arena);
    REQUIRE(w != nullptr);
    CHECK(w->flag());
    CHECK_FALSE(w->flag()->value());
    CHECK_FALSE(w->flag()->has_unknown_fields());
}

TEST_CASE("arena-decode: editions 2023 presence features and DELIMITED encoding, from real bytes",
          "[arena-decode]") {
    // ed23::M: file-level IMPLICIT presence, a per-field EXPLICIT override on explicit_scalar, and
    // a DELIMITED (group-framed) message field. The compile smoke alone can't show that these
    // editions constructs decode correctly.
    std::string buf;
    put_tag(buf, 1, 0);  // implicit_scalar = 7
    put_varint(buf, 7);
    put_tag(buf, 6, 3);  // delim: DELIMITED framing = SGROUP body EGROUP, not LEN
    put_tag(buf, 1, 0);  //   delim.implicit_scalar = 42
    put_varint(buf, 42);
    put_tag(buf, 6, 4);  // EGROUP
    Arena arena;
    const ed23::M* m = ed23::M::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    CHECK(m->implicit_scalar() == 7);
    CHECK_FALSE(m->explicit_scalar().has_value());  // EXPLICIT override: absent reads nullopt
    CHECK(m->child() == nullptr);
    REQUIRE(m->delim() != nullptr);
    CHECK(m->delim()->implicit_scalar() == 42);

    std::string buf2;
    put_tag(buf2, 2, 0);  // explicit_scalar = 0: present-and-zero must differ from absent
    put_varint(buf2, 0);
    const ed23::M* m2 = ed23::M::decode(ByteView(buf2), arena);
    REQUIRE(m2 != nullptr);
    CHECK(m2->implicit_scalar() == 0);
    REQUIRE(m2->explicit_scalar().has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(*m2->explicit_scalar() == 0);
}

TEST_CASE("arena-decode: editions 2024 defaults (EXPLICIT presence, PACKED repeated)",
          "[arena-decode]") {
    std::string buf;
    put_tag(buf, 1, 0);  // a = 7 (no features written: presence comes from the 2024 defaults)
    put_varint(buf, 7);
    std::string packed;
    put_varint(packed, 1);
    put_varint(packed, 2);
    put_varint(packed, 3);
    put_len(buf, 2, packed);  // b, packed by default
    Arena arena;
    const ed24::M* m = ed24::M::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    REQUIRE(m->a().has_value());  // 2024 default presence is EXPLICIT, like 2023
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(*m->a() == 7);
    REQUIRE(m->b().size() == 3);
    CHECK(m->b()[0] == 1);
    CHECK(m->b()[2] == 3);
    const ed24::M* empty = ed24::M::decode(ByteView(""), arena);
    REQUIRE(empty != nullptr);
    CHECK_FALSE(empty->a().has_value());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of entry cases
TEST_CASE("arena-decode: map entry edge cases on the wire", "[arena-decode]") {
    // p3::Msg.counts (field 9): map<string, int32>, entry = { key = 1 (LEN), value = 2 (varint) }.
    std::string entry_dup1;
    put_len(entry_dup1, 1, "k");
    put_tag(entry_dup1, 2, 0);
    put_varint(entry_dup1, 1);
    std::string entry_dup2;
    put_len(entry_dup2, 1, "k");
    put_tag(entry_dup2, 2, 0);
    put_varint(entry_dup2, 2);
    std::string entry_no_value;  // value absent -> zero default
    put_len(entry_no_value, 1, "empty");
    std::string entry_no_key;  // key absent -> "" default
    put_tag(entry_no_key, 2, 0);
    put_varint(entry_no_key, 9);
    std::string entry_unknown;  // an unknown field inside the entry is skipped, entry still lands
    put_len(entry_unknown, 1, "u");
    put_tag(entry_unknown, 99, 0);
    put_varint(entry_unknown, 1);
    put_tag(entry_unknown, 2, 0);
    put_varint(entry_unknown, 5);

    std::string buf;
    for (const std::string* e :
         {&entry_dup1, &entry_dup2, &entry_no_value, &entry_no_key, &entry_unknown}) {
        put_len(buf, 9, *e);
    }
    Arena arena;
    const p3::Msg* m = p3::Msg::decode(ByteView(buf), arena);
    REQUIRE(m != nullptr);
    REQUIRE(m->counts().size() == 5);  // insertion order, duplicates kept
    REQUIRE(m->counts().find(std::string_view("k")) != m->counts().end());
    CHECK(m->counts().find(std::string_view("k"))->value() == 2);  // last wins
    REQUIRE(m->counts().find(std::string_view("empty")) != m->counts().end());
    CHECK(m->counts().find(std::string_view("empty"))->value() == 0);
    REQUIRE(m->counts().find(std::string_view("")) != m->counts().end());
    CHECK(m->counts().find(std::string_view(""))->value() == 9);
    REQUIRE(m->counts().find(std::string_view("u")) != m->counts().end());
    CHECK(m->counts().find(std::string_view("u"))->value() == 5);
}

// Decode profiles (the arena_modes golden, generated under the shared `lean` profile)
//
// tests/corpus/arena_modes.proto lists fm::Holder's fields and what the profile does with each.

namespace {

// The minimal records every successful Holder decode needs: must=1 and one req_blob record.
// Returns req_blob's payload (the Blob message bytes) so tests can check the stored view.
std::string holder_base(std::string& buf) {
    put_tag(buf, 5, 0);  // must = 1
    put_varint(buf, 1);
    std::string inner;  // Blob{ payload: "r" }
    put_len(inner, 1, "r");
    put_len(buf, 13, inner);
    return inner;
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of payload checks
TEST_CASE("arena-decode: raw fields hold their exact payloads, decodable directly",
          "[arena-decode]") {
    std::string buf;
    const std::string req_blob_payload = holder_base(buf);
    // blob: the singular raw message; its stored view is the Blob payload, tag/length gone.
    std::string blob_payload;  // Blob{ payload: "bb" }
    put_len(blob_payload, 1, "bb");
    put_len(buf, 7, blob_payload);
    // blobs: two elements, one with content and one empty (a present zero-length payload).
    std::string b0;  // Blob{ payload: "x" }
    put_len(b0, 1, "x");
    put_len(buf, 8, b0);
    put_len(buf, 8, "");
    // grp: the raw group; the stored view is the bare body, without the SGROUP and EGROUP tags.
    std::string grp_body;
    put_tag(grp_body, 1, 0);  // g = 5
    put_varint(grp_body, 5);
    put_tag(buf, 14, 3);
    buf += grp_body;
    put_tag(buf, 14, 4);
    put_tag(buf, 2, 0);  // debug = 9: dropped, so skipped without effect
    put_varint(buf, 9);
    std::string entry;  // by_name["k"] = Blob{}: the map is still decoded (type entries skip maps)
    put_len(entry, 1, "k");
    put_len(entry, 2, "");
    put_len(buf, 11, entry);

    Arena arena;
    ArenaDecodeError err{};
    const fm::Holder* h = fm::Holder::decode(ByteView(buf), arena, &err);
    REQUIRE(h != nullptr);
    CHECK(h->keep() == std::nullopt);  // untouched explicit field, absent
    REQUIRE(h->blob().has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(*h->blob() == ByteView(blob_payload));
    CHECK(h->req_blob() == ByteView(req_blob_payload));
    REQUIRE(h->grp().has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(*h->grp() == ByteView(grp_body));
    REQUIRE(h->blobs().size() == 2);
    CHECK(h->blobs()[0] == ByteView(b0));
    CHECK(h->blobs()[1].empty());            // present element, empty payload
    CHECK(h->blobs()[1].data() != nullptr);  // ...still a real (input-backed) view
    REQUIRE(h->by_name().find(std::string_view("k")) != h->by_name().end());  // decoded map
    // Each raw view decodes through the field type's own decoder.
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    const fm::Blob* blob = fm::Blob::decode(*h->blob(), arena);
    REQUIRE(blob != nullptr);
    REQUIRE(blob->payload().has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(*blob->payload() == "bb");
    const fm::Blob* elem = fm::Blob::decode(h->blobs()[1], arena);  // empty payload: valid Blob{}
    REQUIRE(elem != nullptr);
    CHECK_FALSE(elem->payload().has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    const fm::Holder::Grp* grp = fm::Holder::Grp::decode(*h->grp(), arena);
    REQUIRE(grp != nullptr);
    REQUIRE(grp->g().has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(*grp->g() == 5);
}

TEST_CASE("arena-decode: raw absence and present-empty payloads are distinct", "[arena-decode]") {
    std::string buf;
    holder_base(buf);
    put_len(buf, 7, "");  // blob present with an empty payload (a valid Blob{})
    Arena arena;
    const fm::Holder* h = fm::Holder::decode(ByteView(buf), arena);
    REQUIRE(h != nullptr);
    REQUIRE(h->blob().has_value());  // present-empty != absent (no mask bit: non-null empty view)
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(h->blob()->empty());
    CHECK_FALSE(h->grp().has_value());  // absent raw singular: nullopt
    CHECK(h->blobs().empty());          // absent raw repeated: empty array
}

TEST_CASE("arena-decode: raw singular message keeps stored-field semantics", "[arena-decode]") {
    // A second occurrence of a raw singular message field is rejected as it would be without the
    // profile: raw changes the representation, not the semantics. This holds even when the first
    // record's payload was empty (present-empty is a non-null view, so it counts as seen).
    std::string buf;
    holder_base(buf);
    put_len(buf, 7, "");  // blob, first record (empty payload): fine
    std::string inner;
    put_len(inner, 1, "x");
    put_len(buf, 7, inner);  // blob, second record: RepeatedSingularMessage
    Arena arena;
    ArenaDecodeError err{};
    CHECK(fm::Holder::decode(ByteView(buf), arena, &err) == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::RepeatedSingularMessage);
    CHECK(err.field_number == 7);
    // A mismatched wire type falls to the validated skip, as for a decoded message field; it isn't
    // an occurrence.
    std::string wrong;
    holder_base(wrong);
    put_tag(wrong, 7, 0);  // blob with the varint wire type
    put_varint(wrong, 3);
    const fm::Holder* h = fm::Holder::decode(ByteView(wrong), arena);
    REQUIRE(h != nullptr);
    CHECK_FALSE(h->blob().has_value());
}

TEST_CASE("arena-decode: raw required and dropped fields keep decode guarantees",
          "[arena-decode]") {
    Arena arena;
    // A raw required field that never appears fails MissingRequired, like a stored one.
    std::string no_req;
    put_tag(no_req, 5, 0);  // must only
    put_varint(no_req, 1);
    ArenaDecodeError err{};
    CHECK(fm::Holder::decode(ByteView(no_req), arena, &err) == nullptr);
    CHECK(err.code == ArenaDecodeError::Code::MissingRequired);
    CHECK(err.field_number == 13);
    // A dropped field's records are still wire-validated: a truncated record fails the decode.
    std::string bad;
    holder_base(bad);
    put_tag(bad, 4, 2);  // old_ids (dropped), LEN claiming 5 bytes...
    put_varint(bad, 5);
    bad += "ab";  // ...but only 2 present
    ArenaDecodeError err2{};
    CHECK(fm::Holder::decode(ByteView(bad), arena, &err2) == nullptr);
    CHECK(err2.code == ArenaDecodeError::Code::Wire);
}

// A MessageSet holds only extensions, encoded as repeated groups in field 1 rather than as ordinary
// tagged fields. It decodes as unknown fields (docs/semantics.md#unknown-fields): the encoding is
// well-formed and skips cleanly, and a malformed group still fails.
TEST_CASE("arena: a MessageSet payload decodes as unknown fields, and malformed input still fails",
          "[arena-decode]") {
    Arena arena;
    // 1 { 2: type_id, 3: "abc" }: one extension item in MessageSet encoding.
    std::string wire;
    put_tag(wire, 1, 3);  // start group
    put_tag(wire, 2, 0);
    put_varint(wire, 1547769);  // type_id
    put_tag(wire, 3, 2);
    put_varint(wire, 3);
    wire += "abc";
    put_tag(wire, 1, 4);  // end group
    ArenaDecodeError err{};
    const ms::Outer::Container* m = ms::Outer::Container::decode(ByteView(wire), arena, &err);
    REQUIRE(m != nullptr);  // accepted: the group is well-formed, just not decoded
    CHECK(err.ok());

    // A group with no end tag is still a wire error; accepting the option doesn't weaken
    // validation.
    std::string truncated;
    put_tag(truncated, 1, 3);
    put_tag(truncated, 2, 0);
    put_varint(truncated, 1547769);
    ArenaDecodeError err2{};
    CHECK(ms::Outer::Container::decode(ByteView(truncated), arena, &err2) == nullptr);
    CHECK(err2.code == ArenaDecodeError::Code::Wire);

    // The ordinary field in the same file decodes normally; rejecting the file would lose it.
    std::string outer;
    put_tag(outer, 1, 0);
    put_varint(outer, 42);
    ArenaDecodeError err3{};
    const ms::Outer* o = ms::Outer::decode(ByteView(outer), arena, &err3);
    REQUIRE(o != nullptr);
    CHECK(o->ordinary() == 42);
}

// In a header generated with --unknown-present, has_unknown_fields() is the only sign that a
// MessageSet's contents arrived, since the decoder keeps none of them: the data is skipped,
// neither lost without a trace nor rejected.
TEST_CASE("arena: --unknown-present observes that a MessageSet carried content", "[arena-decode]") {
    Arena arena;
    std::string item;  // 1 { 2: type_id, 3: "abc" }
    put_tag(item, 1, 3);
    put_tag(item, 2, 0);
    put_varint(item, 1547769);
    put_tag(item, 3, 2);
    put_varint(item, 3);
    item += "abc";
    put_tag(item, 1, 4);
    ArenaDecodeError err{};
    const unk::arena::ms::Outer::Container* full =
        unk::arena::ms::Outer::Container::decode(ByteView(item), arena, &err);
    REQUIRE(full != nullptr);
    CHECK(full->has_unknown_fields());  // the extension arrived, not decoded

    ArenaDecodeError err2{};
    const unk::arena::ms::Outer::Container* empty =
        unk::arena::ms::Outer::Container::decode(ByteView(std::string{}), arena, &err2);
    REQUIRE(empty != nullptr);
    CHECK_FALSE(empty->has_unknown_fields());  // nothing on the wire, nothing reported
}
