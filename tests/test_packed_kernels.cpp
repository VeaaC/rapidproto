// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// Unit tests for the packed-varint SWAR kernels (`rapidproto::wire::decode_packed_varints`), which
// only the arena decoder uses; the comment on the packed-varint sinks in runtime.hpp says why the
// streaming decoder doesn't, and docs/optimizations.md#swar-varint-kernels describes the design.
// The tests reach each kernel above `wire::kPackedKernelMinSpan` (256 bytes), the threshold
// itself, a run broken by a shorter varint, short spans, and malformed spans. Each case checks the
// decoded values against the input values, through the kernel directly and through both arena
// entry points: `arena_detail::decode_packed_varints_large`, which calls the kernel, and `_small`,
// the byte loop for short spans, which hands a span that ends inside a varint to `_large`.

#include <catch_amalgamated.hpp>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <vector>

#include "rapidproto/arena_runtime.hpp"
#include "rapidproto/runtime.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

// An int64 whose protobuf varint encoding is `width` bytes (1..10). Width 10 needs the 64th bit,
// so it's a negative int64, sign-extended to 10 bytes; `salt` varies the value within the width.
// A local copy, so that this strict -Werror test file doesn't include the non-strict
// bench_varint.hpp.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): width and salt have unrelated roles
std::int64_t varint_of_width(int width, std::uint64_t salt) {
    if (width <= 1) {
        return static_cast<std::int64_t>(salt % 128U);
    }
    if (width >= 10) {
        return -1 - static_cast<std::int64_t>(salt % 128U);
    }
    const std::uint64_t lo = std::uint64_t{1} << (7U * static_cast<unsigned>(width - 1));
    return static_cast<std::int64_t>(lo + (salt % lo));
}

void put_varint(std::vector<std::uint8_t>& b, std::uint64_t v) {
    while (v >= 0x80U) {
        b.push_back(static_cast<std::uint8_t>(0x80U | (v & 0x7FU)));
        v >>= 7U;
    }
    b.push_back(static_cast<std::uint8_t>(v));
}

// Raw packed-varint payload (no message framing) for the given int64 values.
std::vector<std::uint8_t> encode_packed(const std::vector<std::int64_t>& vals) {
    std::vector<std::uint8_t> b;
    for (const std::int64_t v : vals) {
        put_varint(b, static_cast<std::uint64_t>(v));
    }
    return b;
}

// Decodes a raw packed span three ways and requires each to reproduce `expect`:
//   (1) wire::decode_packed_varints, the kernel directly (array_sink)
//   (2) arena_detail::decode_packed_varints_small, the arena's byte loop for short spans
//   (3) arena_detail::decode_packed_varints_large, the arena's large-span entry (the kernel)
void require_all_paths_decode(const std::vector<std::uint8_t>& bytes,
                              const std::vector<std::int64_t>& expect) {
    const std::uint8_t* const p = bytes.data();
    const std::uint8_t* const end = p + bytes.size();

    // (1)
    {
        std::vector<std::int64_t> out(expect.size() + 8, 0);
        WireError we = WireError::None;
        const std::size_t n = wire::decode_packed_varints(
            p, end, &we, wire::array_sink<std::int64_t, wire::conv_int64>{out.data()});
        REQUIRE(n == expect.size());
        out.resize(n);
        CHECK(out == expect);
    }
    // (2)
    {
        std::vector<std::int64_t> out(expect.size() + 8, 0);
        ArenaDecodeError err{};
        const std::size_t n =
            arena_detail::decode_packed_varints_small<std::int64_t, wire::conv_int64>(
                p, end, out.data(), &err);
        REQUIRE(n == expect.size());
        out.resize(n);
        CHECK(out == expect);
    }
    // (3)
    {
        std::vector<std::int64_t> out(expect.size() + 8, 0);
        ArenaDecodeError err{};
        const std::size_t n =
            arena_detail::decode_packed_varints_large<std::int64_t, wire::conv_int64>(
                p, end, out.data(), &err);
        REQUIRE(n == expect.size());
        out.resize(n);
        CHECK(out == expect);
    }
}

// Checks one decode path's rejection: count SIZE_MAX, and the expected error code.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): positional: result pair, expected code
void expect_reject(std::size_t n, WireError code, WireError expect_code) {
    CHECK(n == static_cast<std::size_t>(-1));
    CHECK(code == expect_code);
}

// Requires all three entry points to reject `bytes` with `expect_code`, so they agree on the error.
// For a span that ends inside a varint, `_small` hands over to `_large`, so (2) and (3) run the
// same code.
void require_all_paths_reject(const std::vector<std::uint8_t>& bytes, WireError expect_code) {
    const std::uint8_t* const p = bytes.data();
    const std::uint8_t* const end = p + bytes.size();
    std::vector<std::int64_t> out1(bytes.size() + 8, 0);
    std::vector<std::int64_t> out2(bytes.size() + 8, 0);
    std::vector<std::int64_t> out3(bytes.size() + 8, 0);
    WireError we1 = WireError::None;
    ArenaDecodeError err2{};
    ArenaDecodeError err3{};
    const std::size_t n1 = wire::decode_packed_varints(
        p, end, &we1, wire::array_sink<std::int64_t, wire::conv_int64>{out1.data()});
    const std::size_t n2 =
        arena_detail::decode_packed_varints_small<std::int64_t, wire::conv_int64>(
            p, end, out2.data(), &err2);
    const std::size_t n3 =
        arena_detail::decode_packed_varints_large<std::int64_t, wire::conv_int64>(
            p, end, out3.data(), &err3);
    expect_reject(n1, we1, expect_code);
    expect_reject(n2, err2.wire, expect_code);
    expect_reject(n3, err3.wire, expect_code);
}

// `count` int64 values that each encode to `width` bytes, with a deterministic salt.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): width and count have unrelated roles
std::vector<std::int64_t> fixed_width_values(int width, int count) {
    std::vector<std::int64_t> v;
    v.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        v.push_back(
            varint_of_width(width, static_cast<std::uint64_t>(i) * std::uint64_t{2654435761}));
    }
    return v;
}

// A width-3 run of 1023 bytes, then a 10-byte varint at bytes 1023..1032, then a width-3 tail.
// Fixed<3> stops at the outlier, and since 1023 bytes is short of the 4096 a new classification
// needs, the byte loop decodes the rest. A malformed case below cuts the span inside the outlier.
std::vector<std::int64_t> straddle_span() {
    std::vector<std::int64_t> v;
    v.reserve(842);
    for (int i = 0; i < 341; ++i) {
        v.push_back(varint_of_width(3, static_cast<std::uint64_t>(i)));
    }
    v.push_back(varint_of_width(10, 7));
    for (int i = 0; i < 500; ++i) {
        v.push_back(varint_of_width(3, static_cast<std::uint64_t>(i)));
    }
    return v;
}

// One 64-byte Bulk1 block of 1-byte values, then 4- and 7-byte values: Bulk1 stops after the
// block, and with 64 bytes of progress the byte loop decodes the rest.
std::vector<std::int64_t> handoff_span() {
    std::vector<std::int64_t> v;
    v.reserve(464);
    for (int i = 0; i < 64; ++i) {
        v.push_back(varint_of_width(1, static_cast<std::uint64_t>(i)));
    }
    for (int i = 0; i < 400; ++i) {
        v.push_back(varint_of_width(i % 3 == 0 ? 7 : 4, static_cast<std::uint64_t>(i)));
    }
    return v;
}

// handoff_span's wide values behind 4096 one-byte values: Bulk1 decodes 4096 bytes, the progress
// the decoder needs before it classifies the remaining 2002 bytes again.
std::vector<std::int64_t> bulk1_reclassify_span() {
    std::vector<std::int64_t> v = fixed_width_values(1, 4096);
    for (int i = 0; i < 400; ++i) {
        v.push_back(varint_of_width(i % 3 == 0 ? 7 : 4, static_cast<std::uint64_t>(i)));
    }
    return v;
}

// A run of 3-byte values broken by a 1-byte and a 2-byte value. Their bytes 05 89 01 pass as one
// 3-byte varint if only the last two bytes are checked.
std::vector<std::int64_t> merged_guard_span() {
    std::vector<std::int64_t> v;
    v.reserve(402);
    for (int i = 0; i < 200; ++i) {
        v.push_back(varint_of_width(3, static_cast<std::uint64_t>(i)));
    }
    v.push_back(varint_of_width(1, 5));
    v.push_back(varint_of_width(2, 9));
    for (int i = 0; i < 200; ++i) {
        v.push_back(varint_of_width(3, static_cast<std::uint64_t>(i) + 1000U));
    }
    return v;
}

// Mixed widths 1-3 (classified Struct) with a 10-byte outlier every 100 elements. The Struct kernel
// decodes a varint over 8 bytes in place with its scalar reader; no other span reaches that
// branch, and a malformed case below makes it reject.
std::vector<std::int64_t> struct_wide_outlier_span() {
    std::vector<std::int64_t> v;
    v.reserve(1000);
    for (int i = 0; i < 1000; ++i) {
        const int w = (i % 100 == 50) ? 10 : (1 + (i % 3));
        v.push_back(varint_of_width(w, static_cast<std::uint64_t>(i) * std::uint64_t{2654435761}));
    }
    return v;
}

// Two long runs of different widths, each over 4096 bytes. Fixed<3> runs to the width change;
// with at least 4096 bytes of progress and 512 left, the decoder classifies the rest again and
// picks Fixed<5>. The mixed and skewed distributions never take this path.
std::vector<std::int64_t> reclassify_span() {
    std::vector<std::int64_t> v;
    v.reserve(4000);
    for (int i = 0; i < 2000; ++i) {  // 6000 bytes of width-3 -> Fixed<3>
        v.push_back(varint_of_width(3, static_cast<std::uint64_t>(i)));
    }
    for (int i = 0; i < 2000; ++i) {  // then 10000 bytes of width-5 -> re-classify -> Fixed<5>
        v.push_back(varint_of_width(5, static_cast<std::uint64_t>(i)));
    }
    return v;
}

}  // namespace

TEST_CASE("packed-kernels: homogeneous widths 1..10 above the 256B gate", "[packed-kernels]") {
    // Each width selects a distinct kernel: 1->Bulk1, 2->Bulk2, 3..8->Fixed<W>, 9/10->Fixed<9/10>.
    for (int w = 1; w <= 10; ++w) {
        // Enough elements that the span exceeds 256 bytes, so the kernel runs, not the byte loop.
        const int count = 300;
        const std::vector<std::int64_t> vals = fixed_width_values(w, count);
        const std::vector<std::uint8_t> bytes = encode_packed(vals);
        REQUIRE(bytes.size() >= 256U);
        CAPTURE(w, bytes.size());
        require_all_paths_decode(bytes, vals);
    }
}

TEST_CASE("packed-kernels: mixed-width distributions above threshold", "[packed-kernels]") {
    // Struct (narrow-mixed) and Swar (wide/uniform) are only reachable via non-homogeneous windows.
    std::mt19937_64 rng(12345);
    struct Dist {
        const char* name;
        int lo, hi;
    };
    for (const Dist d : {Dist{"narrow-1-2", 1, 2}, Dist{"narrow-1-3", 1, 3},
                         Dist{"uniform-1-10", 1, 10}, Dist{"wide-6-10", 6, 10}}) {
        std::uniform_int_distribution<int> width(d.lo, d.hi);
        std::vector<std::int64_t> vals;
        vals.reserve(400);
        for (int i = 0; i < 400; ++i) {
            vals.push_back(varint_of_width(width(rng), rng()));
        }
        CAPTURE(d.name);
        require_all_paths_decode(encode_packed(vals), vals);
    }
    // Skew: 90% 1-byte values with occasional wide ones, which classifies as Swar (per-element SWAR
    // with a 1-byte fast path). Real data often looks like this: small ids and a rare big one.
    {
        std::uniform_int_distribution<int> tenth(0, 9);
        std::uniform_int_distribution<int> any(1, 10);
        std::vector<std::int64_t> vals;
        vals.reserve(2000);
        for (int i = 0; i < 2000; ++i) {
            const int w = (tenth(rng) == 0) ? any(rng) : 1;
            vals.push_back(varint_of_width(w, rng()));
        }
        require_all_paths_decode(encode_packed(vals), vals);
    }
}

TEST_CASE("packed-kernels: 256-byte engagement boundary", "[packed-kernels]") {
    // Spans of 255, 256 and 257 bytes decode the same whether the kernel runs (256 and up) or the
    // byte loop does (under 256). With 1-byte values the byte count is the element count.
    for (const int nbytes : {255, 256, 257}) {
        const std::vector<std::int64_t> vals = fixed_width_values(1, nbytes);
        const std::vector<std::uint8_t> bytes = encode_packed(vals);
        REQUIRE(bytes.size() == static_cast<std::size_t>(nbytes));
        CAPTURE(nbytes);
        require_all_paths_decode(bytes, vals);
    }
}

TEST_CASE("packed-kernels: large spans with embedded wide varints", "[packed-kernels]") {
    // Multi-kilobyte spans: width-3 values across a range of lengths, which make Fixed<3> run long
    // stretches, then a span with a 10-byte outlier in such a run, and one where Bulk1 stops after
    // one block and the byte loop decodes the wide values.
    for (const int count : {342, 400, 683, 1000, 2000}) {  // 1026..6000 bytes
        const std::vector<std::int64_t> vals = fixed_width_values(3, count);
        const std::vector<std::uint8_t> bytes = encode_packed(vals);
        REQUIRE(bytes.size() > 1024U);
        CAPTURE(count, bytes.size());
        require_all_paths_decode(bytes, vals);
    }
    SECTION("10-byte varint embedded in a Fixed<3> run") {
        const std::vector<std::int64_t> vals = straddle_span();
        const std::vector<std::uint8_t> bytes = encode_packed(vals);
        REQUIRE(bytes.size() > 1032U);
        require_all_paths_decode(bytes, vals);
    }
    SECTION("one Bulk1 block, then the byte loop decodes the wide values") {
        const std::vector<std::int64_t> vals = handoff_span();
        require_all_paths_decode(encode_packed(vals), vals);
    }
}

TEST_CASE("packed-kernels: fixed_fill must not merge a shorter varint into its run",
          "[packed-kernels]") {
    // The run must decode element by element: fixed_fill checks the continuation bit of every
    // byte in a W-byte slot, so it stops at the shorter varint, and the byte loop decodes the rest.
    const std::vector<std::int64_t> vals = merged_guard_span();
    require_all_paths_decode(encode_packed(vals), vals);
}

TEST_CASE("packed-kernels: Struct 9/10-byte in-place + re-classify paths", "[packed-kernels]") {
    // Paths the width and mixed cases above don't reach: the Struct kernel's in-place decode of a
    // varint over 8 bytes (10-byte outliers here), and a new classification for the rest of the
    // span after a long run of one width, once after Fixed<3> and once after Bulk1.
    SECTION("Struct decodes a 9/10-byte outlier in place") {
        const std::vector<std::int64_t> vals = struct_wide_outlier_span();
        require_all_paths_decode(encode_packed(vals), vals);
    }
    SECTION("re-classify after a long homogeneous run hits a width change") {
        const std::vector<std::int64_t> vals = reclassify_span();
        require_all_paths_decode(encode_packed(vals), vals);
    }
    SECTION("a long Bulk1 run, then the wide values are classified again") {
        const std::vector<std::int64_t> vals = bulk1_reclassify_span();
        const std::vector<std::uint8_t> bytes = encode_packed(vals);
        int width = 0;
        REQUIRE(wire::packed_strategy(bytes.data(), bytes.size(), &width) ==
                wire::PackedKernel::Bulk1);
        REQUIRE(wire::packed_strategy(bytes.data() + 4096, bytes.size() - 4096, &width) ==
                wire::PackedKernel::Swar);
        require_all_paths_decode(bytes, vals);
    }
}

TEST_CASE("packed-kernels: malformed input rejected on every path", "[packed-kernels]") {
    SECTION("truncated final varint, error deep in a large span") {
        std::vector<std::int64_t> vals =
            fixed_width_values(3, 1500);        // 4500 bytes, a long Fixed<3> run
        vals.push_back(varint_of_width(5, 3));  // a multi-byte value to truncate
        std::vector<std::uint8_t> bytes = encode_packed(vals);
        bytes.pop_back();  // drop its terminator -> truncated
        require_all_paths_reject(bytes, WireError::TruncatedVarint);
    }
    SECTION("truncated wide varint embedded mid-span") {
        // straddle_span()'s 10-byte varint sits at bytes 1023..1032. Cutting the span inside it
        // leaves that value truncated.
        std::vector<std::uint8_t> bytes = encode_packed(straddle_span());
        bytes.resize(1030);  // inside the 10-byte varint at bytes 1023..1032
        require_all_paths_reject(bytes, WireError::TruncatedVarint);
    }
    SECTION("overlong varint (11 continuation bytes) -> overflow") {
        std::vector<std::uint8_t> bytes = encode_packed(fixed_width_values(1, 300));
        bytes.insert(bytes.end(), 11, 0x80U);  // 11 continuation bytes, never terminating
        bytes.push_back(0x00U);
        require_all_paths_reject(bytes, WireError::VarintOverflow);
    }
    SECTION("10-byte varint past bit 63 inside a Struct block") {
        // struct_wide_outlier_span()'s first 10-byte value sits at bytes 99..108; a last byte of 2
        // sets bit 64.
        std::vector<std::uint8_t> bytes = encode_packed(struct_wide_outlier_span());
        REQUIRE(bytes[108] == 0x01U);
        bytes[108] = 0x02U;
        require_all_paths_reject(bytes, WireError::VarintOverflow);
    }
    SECTION("short span that ends inside a varint") {
        require_all_paths_reject({0x05U, 0x80U}, WireError::TruncatedVarint);
        std::vector<std::uint8_t> bytes{0x01U};
        bytes.insert(bytes.end(), 9, 0x80U);  // nine continuation bytes, no 10th
        require_all_paths_reject(bytes, WireError::TruncatedVarint);
    }
    SECTION("short span with a 10-byte varint past bit 63") {
        std::vector<std::uint8_t> bytes(9, 0xFFU);
        bytes.push_back(0x02U);  // a 10th byte of 2 sets bit 64
        require_all_paths_reject(bytes, WireError::VarintOverflow);
        bytes.back() = 0x81U;  // a 10th byte that continues
        bytes.push_back(0x00U);
        require_all_paths_reject(bytes, WireError::VarintOverflow);
    }
}

TEST_CASE("packed-kernels: a short span's 10-byte varints take bit 63 from the 10th byte",
          "[packed-kernels]") {
    // 0 written in ten bytes, 2^63 and 2^64 - 1, as int64: 0, INT64_MIN and -1.
    std::vector<std::uint8_t> bytes(9, 0x80U);
    bytes.push_back(0x00U);
    bytes.insert(bytes.end(), 9, 0x80U);
    bytes.push_back(0x01U);
    bytes.insert(bytes.end(), 9, 0xFFU);
    bytes.push_back(0x01U);
    require_all_paths_decode(bytes, {0, std::numeric_limits<std::int64_t>::min(), -1});
}
