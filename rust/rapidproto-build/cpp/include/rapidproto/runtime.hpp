// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The runtime that generated decoders depend on: the wire-format readers, the packed-varint
// decoder, and the handler dispatch of the streaming decoders. A streaming header includes it
// directly, an arena header through arena_runtime.hpp. It needs only the standard library and
// includes nothing else from RapidProto, so rapidprotoc can copy it beside its output as
// <out-dir>/rapidproto/runtime.hpp. The code generators include this same file, so a translation
// unit with both a generated header and RapidProto's library headers sees one definition of each
// type here.

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

// The `flatten` attribute on GCC and Clang, and nothing on other compilers. Generated decode
// functions carry it, so the wire readers and helpers they call compile into the decode loop
// instead of staying calls. GCC also inlines the calls inside those, to any depth; Clang leaves the
// deeper calls to its own heuristics. Generated headers use the macro, so it stays defined after
// this header. To replace it, define RP_FLATTEN before including a RapidProto header.
#ifndef RP_FLATTEN
#if defined(__GNUC__) || defined(__clang__)
#define RP_FLATTEN __attribute__((flatten))
#else
#define RP_FLATTEN
#endif
#endif

// The `noinline` attribute on GCC and Clang, and nothing on other compilers. It keeps a function
// out of the flattened decode functions. arena_detail::decode_packed_varints_large carries it, so
// one copy of the packed-varint kernel per protobuf scalar type and per enum serves every packed
// field of that type; with GCC, flatten would otherwise copy the kernel into each. The decoders of
// messages the arena generator's flatten budget marks carry it too, which bounds how much of a
// large schema ends up in one decode function. Arena::coalesce carries it to keep reset() small,
// Arena::allocate_slow to keep the chunk refill out of every allocation site, and wire::skip_group
// to keep the group scan out of every loop that inlines wire::skip_value. Override it like
// RP_FLATTEN.
#ifndef RP_NOINLINE
#if defined(__GNUC__) || defined(__clang__)
#define RP_NOINLINE __attribute__((noinline))
#else
#define RP_NOINLINE
#endif
#endif

// The `cold` attribute on GCC and Clang, and nothing on other compilers. It marks a function that
// only a failed decode calls, so the compiler takes each branch to a call of it as the unlikely one
// and lays out the decode loop, and assigns its registers, for the others. The arena decoder's
// failure helpers, such as rp_fail_wire, carry it. Override it like RP_FLATTEN.
#ifndef RP_COLD
#if defined(__GNUC__) || defined(__clang__)
#define RP_COLD __attribute__((cold))
#else
#define RP_COLD
#endif
#endif

namespace rapidproto {

// Raw bytes borrowed from a buffer the caller keeps alive. They need not be text.
using ByteView = std::string_view;

// The wire readers read a ByteView's chars through a `const std::uint8_t*`, which is well-defined
// only when uint8_t is a character type. It is on every supported platform; this pins it.
static_assert(std::is_same_v<std::uint8_t, unsigned char>,
              "rapidproto reads wire bytes through uint8_t*; uint8_t must be unsigned char");

enum class WireType : std::uint8_t {
    Varint = 0,  // int32/64, uint32/64, sint32/64, bool, enum
    I64 = 1,     // fixed64, sfixed64, double
    Len = 2,     // string, bytes, embedded message, packed repeated
    SGroup = 3,  // start group (groups are deprecated in protobuf, and still decoded)
    EGroup = 4,  // end group
    I32 = 5,     // fixed32, sfixed32, float
};

struct Tag {
    std::uint32_t field_number;
    WireType wire_type;
};

enum class WireError : std::uint8_t {
    None,
    TruncatedVarint,
    VarintOverflow,
    InvalidFieldNumber,
    FieldNumberRange,
    ReservedWireType,
    TruncatedI32,
    TruncatedI64,
    LengthExceedsBuffer,
    LengthTooLarge,
    UnexpectedEndGroup,
    EndGroupMismatch,
    UnterminatedGroup,
    GroupTooDeep,
};

// What went wrong, as a short lowercase phrase for a log or an error message: "truncated varint".
[[nodiscard]] inline std::string to_string(WireError error) {
    switch (error) {
        case WireError::None:
            return "no error";
        case WireError::TruncatedVarint:
            return "truncated varint";
        case WireError::VarintOverflow:
            return "varint overflow";
        case WireError::InvalidFieldNumber:
            return "field number 0 in a tag";
        case WireError::FieldNumberRange:
            return "field number out of range";
        case WireError::ReservedWireType:
            return "reserved wire type";
        case WireError::TruncatedI32:
            return "truncated 32-bit value";
        case WireError::TruncatedI64:
            return "truncated 64-bit value";
        case WireError::LengthExceedsBuffer:
            return "truncated length-delimited value";
        case WireError::LengthTooLarge:
            return "length too large for this platform";
        case WireError::UnexpectedEndGroup:
            return "end-group tag outside a group";
        case WireError::EndGroupMismatch:
            return "end-group tag for another field";
        case WireError::UnterminatedGroup:
            return "unterminated group";
        case WireError::GroupTooDeep:
            return "group depth limit exceeded";
    }
    return "unknown wire error";
}

// A field's wire tag as one integer, `(field_number << 3) | wire_type`. For field numbers 1 to 15
// it is a single byte, and generated decoders switch on that byte without splitting it.
constexpr std::uint32_t raw_tag(std::uint32_t field_number, WireType wire_type) noexcept {
    return (field_number << 3U) | static_cast<std::uint32_t>(wire_type);
}

// The largest field number, 2^29 - 1, and how deep groups may nest directly inside one another.
inline constexpr std::uint32_t kMaxFieldNumber = (std::uint32_t{1} << 29U) - 1U;
inline constexpr int kMaxGroupDepth = 100;

// A ByteView over a uint8_t buffer.
inline ByteView byte_view(const std::uint8_t* data, std::size_t size) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes -> char view, no aliasing
    return {reinterpret_cast<const char*>(data), size};
}

// The wire readers, which both decoders call for every field. Each is an inline, allocation-free
// function that takes the cursor and the end of the input and returns the cursor past what it read.
// On malformed input it returns nullptr and writes the WireError to `*err`. read_tag_or_end reports
// through `*state` instead. Passing the cursor by value keeps it in a register between reads.
//
// The readers check everything listed in WireError and know nothing of the schema. Turning a value
// into a protobuf type (zigzag, a float's bits) is up to the caller, with the conversions below.
namespace wire {

// The ByteView's bytes as the `const std::uint8_t*` cursor the readers take.
inline const std::uint8_t* byte_ptr(ByteView v) noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): read the chars as uint8_t
    return reinterpret_cast<const std::uint8_t*>(v.data());
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, cppcoreguidelines-pro-bounds-pointer-arithmetic): every reader takes
// the cursor and the end first, then out-parameters, and decodes with the wire format's masks,
// shifts and cursor arithmetic.

// Reads a varint into `*out`. Fails on a varint that is cut short, longer than ten bytes, or above
// 64 bits.
inline const std::uint8_t* read_varint(const std::uint8_t* p, const std::uint8_t* end,
                                       std::uint64_t* out, WireError* err) noexcept {
    if (p < end && (*p & 0x80U) == 0U) {  // 1-byte fast path
        *out = *p;
        return p + 1;
    }
    std::uint64_t result = 0;
    for (unsigned shift = 0; shift < 64U; shift += 7U) {
        if (p >= end) {
            *err = WireError::TruncatedVarint;
            return nullptr;
        }
        const std::uint8_t b = *p;
        if (shift == 63U && b > 1U) {  // 10th byte may only contribute bit 63
            *err = WireError::VarintOverflow;
            return nullptr;
        }
        ++p;
        result |= static_cast<std::uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0U) {
            *out = result;
            return p;
        }
    }
    *err = WireError::VarintOverflow;  // continuation bit still set after 10 bytes
    return nullptr;
}

// Reads a varint into `*out` like read_varint, for a caller that knows a byte under 0x80 sits at
// or after `p` before the end of the input, so the varint can't run past it and the reader needs
// no end. Fails on a varint longer than ten bytes or above 64 bits.
inline const std::uint8_t* read_varint_terminated(const std::uint8_t* p, std::uint64_t* out,
                                                  WireError* err) noexcept {
    if ((*p & 0x80U) == 0U) {  // 1-byte fast path
        *out = *p;
        return p + 1;
    }
    std::uint64_t result = 0;
    for (unsigned shift = 0; shift < 63U; shift += 7U) {  // bytes 1 to 9
        const std::uint8_t b = *p;
        ++p;
        result |= static_cast<std::uint64_t>(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0U) {
            *out = result;
            return p;
        }
    }
    if (*p > 1U) {  // the 10th byte may only contribute bit 63, so it also ends the varint
        *err = WireError::VarintOverflow;
        return nullptr;
    }
    *out = result | (static_cast<std::uint64_t>(*p) << 63U);
    return p + 1;
}

// Skips a varint without assembling its value, and fails where read_varint would: on a varint that
// is cut short, longer than ten bytes, or above 64 bits. skip_value uses it.
inline const std::uint8_t* skip_varint(const std::uint8_t* p, const std::uint8_t* end,
                                       WireError* err) noexcept {
    for (int i = 0; i < 9; ++i) {  // bytes 1 to 9
        if (p >= end) {
            *err = WireError::TruncatedVarint;
            return nullptr;
        }
        const std::uint8_t b = *p;
        ++p;
        if ((b & 0x80U) == 0U) {
            return p;
        }
    }
    if (p >= end) {
        *err = WireError::TruncatedVarint;
        return nullptr;
    }
    if (*p > 1U) {  // the 10th byte may only contribute bit 63, so it also ends the varint
        *err = WireError::VarintOverflow;
        return nullptr;
    }
    return p + 1;
}

// Whether the host is little-endian, like protobuf's fixed-width values. The one byte-order test:
// arena_runtime.hpp's kFixedIsNativeLE is this constant, and swar_detail::load64 repeats the
// condition in an #if, since a constexpr can't steer the preprocessor. Keep the two in step.
inline constexpr bool kIsLittleEndian =
#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(_WIN32)
    true;
#else
    false;  // big-endian, or a toolchain that doesn't say: take the byte-by-byte paths
#endif

// ── SWAR packed-varint decode ────────────────────────────────────────────────────────────────────
// These kernels decode varints a 64-bit word at a time, without the per-byte continuation branch
// that mispredicts on mixed widths, and with only multiplies, shifts and masks (no SIMD). They
// serve packed repeated varints only. Each checks that enough of the span is left before it loads,
// so no load reads past `end`; the byte loop decodes whatever the kernels leave.

namespace swar_detail {
inline constexpr std::uint64_t kMSB = 0x8080808080808080ULL;   // MSB of each byte
inline constexpr std::uint64_t kLow7 = 0x7F7F7F7F7F7F7F7FULL;  // low 7 bits of each byte

// All bits of the low N bytes of a uint64 (every bit for N == 8). `if constexpr` keeps the
// out-of-range `1 << 64` out of the N == 8 instantiation, where some compilers warn about it
// (-Wshift-count-overflow) even in a branch that never runs.
template <int N>
constexpr std::uint64_t low_byte_mask() noexcept {
    static_assert(N >= 1 && N <= 8, "N is a byte count within a uint64");
    if constexpr (N >= 8) {
        return ~std::uint64_t{0};
    } else {
        return (std::uint64_t{1} << (8U * static_cast<unsigned>(N))) - 1U;
    }
}
// Pins the mask for every N, so a rewrite above can't change one unnoticed.
static_assert(low_byte_mask<1>() == 0xFFULL);
static_assert(low_byte_mask<2>() == 0xFFFFULL);
static_assert(low_byte_mask<3>() == 0xFFFFFFULL);
static_assert(low_byte_mask<4>() == 0xFFFFFFFFULL);
static_assert(low_byte_mask<5>() == 0xFFFFFFFFFFULL);
static_assert(low_byte_mask<6>() == 0xFFFFFFFFFFFFULL);
static_assert(low_byte_mask<7>() == 0xFFFFFFFFFFFFFFULL);
static_assert(low_byte_mask<8>() == ~std::uint64_t{0});

// The 8 bytes at p as a uint64 in little-endian order (byte i in bits 8i..8i+7), with no alignment
// needed. The #if is wire::kIsLittleEndian's condition.
inline std::uint64_t load64(const std::uint8_t* p) noexcept {
#if (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) || defined(_WIN32)
    std::uint64_t w = 0;
    std::memcpy(&w, p, sizeof w);
    return w;
#else
    // Big-endian, or a toolchain that doesn't define __BYTE_ORDER__: assemble the value from its
    // bytes, which is right on any host. GCC and Clang fold this to one load (plus a byte swap on a
    // big-endian host); other compilers get slower code that is still correct.
    return static_cast<std::uint64_t>(p[0]) | (static_cast<std::uint64_t>(p[1]) << 8U) |
           (static_cast<std::uint64_t>(p[2]) << 16U) | (static_cast<std::uint64_t>(p[3]) << 24U) |
           (static_cast<std::uint64_t>(p[4]) << 32U) | (static_cast<std::uint64_t>(p[5]) << 40U) |
           (static_cast<std::uint64_t>(p[6]) << 48U) | (static_cast<std::uint64_t>(p[7]) << 56U);
#endif
}
// Count trailing zero bits; precondition x != 0.
inline int ctz64(std::uint64_t x) noexcept {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(x);
#else
    int n = 0;
    while ((x & 1U) == 0U) {
        x >>= 1U;
        ++n;
    }
    return n;
#endif
}
// Gather the low 7 bits of each byte into a contiguous value: three SWAR compaction rounds.
inline std::uint64_t compact7(std::uint64_t x) noexcept {
    x = ((x & 0x7F007F007F007F00ULL) >> 1U) | (x & 0x007F007F007F007FULL);
    x = ((x & 0x3FFF00003FFF0000ULL) >> 2U) | (x & 0x00003FFF00003FFFULL);
    x = ((x & 0x0FFFFFFF00000000ULL) >> 4U) | (x & 0x000000000FFFFFFFULL);
    return x;
}
// movemask without SIMD: gather the MSB of each byte into 8 bits (bit i = MSB of byte i).
inline std::uint64_t bytemask8(std::uint64_t w) noexcept {
    return ((w & kMSB) * 0x0002040810204081ULL) >> 56U;
}
// Reads the 64 bytes at p and returns a mask with bit i set where byte i ends a varint.
inline std::uint64_t stopmask64(const std::uint8_t* p) noexcept {
    std::uint64_t m = 0;
    for (int j = 0; j < 8; ++j) {
        m |= bytemask8(~load64(p + (8 * j))) << (8U * static_cast<unsigned>(j));
    }
    return m;
}
}  // namespace swar_detail

// Defined below; declared here so the packed-varint decoder (a template) can name it.
inline const std::uint8_t* read_varint_packed(const std::uint8_t* p, const std::uint8_t* end,
                                              std::uint64_t* out, WireError* err) noexcept;

// The kernel for a packed-varint span. packed_strategy picks one from a 64-byte window at the start
// of the span, and again where a kernel stopped after a long run. A wrong pick only costs speed;
// every kernel decodes the same values.
enum class PackedKernel : std::uint8_t {
    ByteLoop,  // the validating scalar loop: short spans, or a window of varints over 10 bytes
    Swar,      // mixed widths, some over 5 bytes: one varint per 8-byte word, no per-byte branch
    Struct,    // mixed widths up to 5 bytes: one stop mask per 64-byte block, then compact7 each
    Bulk1,     // all 1 byte: widen 64 bytes at once (auto-vectorizes)
    Bulk2,     // all 2 bytes: four varints per 8-byte word
    Fixed,     // all one width of 3 to 10 bytes: fixed stride, no search for where each one ends
};

// Spans shorter than this skip the kernels and take the byte loop, since classifying the span and
// dispatching to a kernel would cost more than the kernel saves. packed_strategy,
// decode_packed_varints and the generated arena decoders' packed-field code all use this constant.
inline constexpr std::size_t kPackedKernelMinSpan = 256;

// Picks the kernel for a span of `span` bytes at p from its first 64 bytes, or ByteLoop without
// reading anything when the span is under kPackedKernelMinSpan. Sets `*width` to the varint width
// for Fixed and to 0 otherwise. A window is homogeneous when all its varints have the same width.
inline PackedKernel packed_strategy(const std::uint8_t* p, std::size_t span, int* width) noexcept {
    *width = 0;
    if (span < kPackedKernelMinSpan) {
        return PackedKernel::ByteLoop;
    }
    const std::uint64_t stop =
        swar_detail::stopmask64(p);  // bit i set = byte i terminates a varint
    if (stop == 0) {
        // No varint ends in the first 64 bytes, so the first one is longer than any valid varint
        // (10 bytes); the validating byte loop rejects it.
        return PackedKernel::ByteLoop;
    }
    // Visit every terminator, tracking the first varint's width (for the homogeneity test) and the
    // largest. A mostly 1-byte array with an occasional wide value would look homogeneous to a
    // shorter scan. The largest width decides between Struct and Swar.
    std::uint64_t m = stop;
    int last = -1;  // previous terminator position (-1 => this varint starts at byte 0)
    int g0 = -1;
    int maxw = 0;
    bool homo = true;
    while (m != 0U) {
        const int b = swar_detail::ctz64(m);
        m &= m - 1U;
        const int w = b - last;  // this varint's width (bytes last+1 .. b)
        last = b;
        if (w > maxw) {
            maxw = w;
        }
        if (g0 < 0) {
            g0 = w;
        } else if (w != g0) {
            homo = false;
        }
    }
    if (!homo) {
        // Narrow mixed widths share one stop mask per block; wider ones decode one varint per word.
        // Above 5 bytes, Struct no longer beats Swar.
        return (maxw <= 5) ? PackedKernel::Struct : PackedKernel::Swar;
    }
    if (g0 == 1) {
        return PackedKernel::Bulk1;  // homogeneous 1-byte
    }
    if (g0 == 2) {
        return PackedKernel::Bulk2;  // homogeneous 2-byte
    }
    if (g0 >= 3 && g0 <= 10) {
        *width = g0;
        return PackedKernel::Fixed;  // homogeneous 3..10-byte
    }
    return PackedKernel::ByteLoop;  // g0 > 10: malformed, and the validating byte loop reports it
}

// ── Packed-varint output sinks ───────────────────────────────────────────────────────────────────
// decode_packed_varints hands each element to a sink: put(i, raw) for one, and put2(i, r0, r1) for
// two adjacent ones from a single load, so the two stores share one address computation. Both
// return void, since a sink can't stop the decode, which leaves the stores free to vectorize. The
// arena decoder uses array_sink. The streaming decoder doesn't use the kernels: it calls a handler
// per element, which can't vectorize.

// Stores conv(raw) into the arena array at `out`.
template <class Elem, class Conv>
struct array_sink {
    Elem* out;
    void put(std::size_t i, std::uint64_t raw) const noexcept { out[i] = Conv{}(raw); }
    void put2(std::size_t i, std::uint64_t r0, std::uint64_t r1) const noexcept {
        out[i] = Conv{}(r0);
        out[i + 1] = Conv{}(r1);
    }
};

// Decodes a run of W-byte varints at a fixed stride into `sink`, from index `*np` on. W is a
// template argument, so the masks and the stride specialize. Each element must match the whole
// W-byte pattern (bytes 0..W-2 continue, byte W-1 ends the varint), so a shorter varint followed by
// another can't pass as one. Stops at the first varint of another width and returns the cursor
// there, for the caller's byte loop; `*np` is advanced past the elements decoded.
template <int W, class Sink>
inline const std::uint8_t* fixed_fill(const std::uint8_t* q, const std::uint8_t* end,
                                      std::size_t* np, Sink& sink) noexcept {
    constexpr std::uint64_t kLenMask = swar_detail::low_byte_mask<W>();
    constexpr std::uint64_t kMsbW = swar_detail::kMSB & kLenMask;  // MSB of each of the low W bytes
    // The one accepted pattern: bytes 0..W-2 continue (MSB set), byte W-1 terminates (MSB clear).
    constexpr std::uint64_t kOneVarint =
        kMsbW ^ (std::uint64_t{0x80} << (8U * static_cast<unsigned>(W - 1)));
    std::size_t n = *np;
    if constexpr (W <= 4) {
        // Two W-byte varints fit in one 8-byte load: check the 2W-byte pattern, decode both.
        constexpr std::uint64_t kMsb2 = kMsbW | (kMsbW << (8U * static_cast<unsigned>(W)));
        constexpr std::uint64_t kTwoVarints =
            kOneVarint | (kOneVarint << (8U * static_cast<unsigned>(W)));
        while (static_cast<std::size_t>(end - q) >= 8) {
            const std::uint64_t w = swar_detail::load64(q);
            if ((w & kMsb2) == kTwoVarints) {  // two back-to-back W-byte varints
                sink.put2(n, swar_detail::compact7(w & kLenMask & swar_detail::kLow7),
                          swar_detail::compact7((w >> (8U * static_cast<unsigned>(W))) & kLenMask &
                                                swar_detail::kLow7));
                n += 2;
                q += 2 * W;
            } else if ((w & kMsbW) == kOneVarint) {  // just one, then a width change
                sink.put(n, swar_detail::compact7(w & kLenMask & swar_detail::kLow7));
                ++n;
                q += W;
            } else {
                break;  // not a W-byte varint (wider, narrower, or an interior terminator)
            }
        }
    } else {
        while (static_cast<std::size_t>(end - q) >= 8) {
            const std::uint64_t w = swar_detail::load64(q);
            if ((w & kMsbW) != kOneVarint) {
                break;  // not one whole W-byte varint (wider, narrower, or an interior terminator)
            }
            sink.put(n, swar_detail::compact7(w & kLenMask & swar_detail::kLow7));
            ++n;
            q += W;
        }
    }
    *np = n;
    return q;
}

// fixed_fill for 9- and 10-byte varints, which span more than one word: compact7 of the first 8
// bytes gives bits 0..55 and the last one or two bytes the rest. A 10th byte above 1 would set bits
// past 63, which read_varint rejects; such a varint ends the run, and the caller's byte loop
// reports the overflow. Like fixed_fill, checks each element's width and stops at the first change.
template <int W, class Sink>
inline const std::uint8_t* fixed_fill_wide(const std::uint8_t* q, const std::uint8_t* end,
                                           std::size_t* np, Sink& sink) noexcept {
    static_assert(W == 9 || W == 10, "fixed_fill_wide handles only 9/10-byte varints");
    std::size_t n = *np;
    while (static_cast<std::size_t>(end - q) >= W) {
        const std::uint64_t w0 =
            swar_detail::load64(q);  // bytes 0..7 (all continue for a >= 9-byte one)
        if ((w0 & swar_detail::kMSB) != swar_detail::kMSB) {
            break;  // a byte in 0..7 ends it: narrower than W
        }
        std::uint64_t value = swar_detail::compact7(w0 & swar_detail::kLow7);  // bits 0..55
        const std::uint8_t b8 = q[8];
        if constexpr (W == 9) {
            if ((b8 & 0x80U) != 0U) {
                break;  // byte 8 continues: wider than 9
            }
            value |= static_cast<std::uint64_t>(b8 & 0x7FU) << 56U;  // bits 56..62
        } else {                                                     // W == 10
            const std::uint8_t b9 = q[9];
            if ((b8 & 0x80U) == 0U || (b9 & 0x80U) != 0U) {
                break;  // not 10 bytes long (byte 8 must continue, byte 9 must terminate)
            }
            if (b9 > 1U) {
                break;  // a 10th byte > 1 sets bits above 63: the byte loop reports it
            }
            value |= static_cast<std::uint64_t>(b8 & 0x7FU) << 56U;  // bits 56..62
            value |= static_cast<std::uint64_t>(b9) << 63U;          // bit 63
        }
        sink.put(n, value);
        ++n;
        q += W;
    }
    *np = n;
    return q;
}

// Decodes the packed-varint span [p, end) and hands each element to `sink`. Returns the element
// count, or SIZE_MAX on a malformed varint, with `*err` set.
template <class Sink>
RP_FLATTEN inline std::size_t decode_packed_varints(const std::uint8_t* p, const std::uint8_t* end,
                                                    WireError* err, Sink sink) noexcept {
    std::size_t n = 0;
    const std::uint8_t* q = p;
    // A span under kPackedKernelMinSpan goes straight to the byte loop below, without the kernel
    // dispatch, so a packed field of a few elements costs no more than the plain loop.
    if (static_cast<std::size_t>(end - p) >= kPackedKernelMinSpan) {
        for (;;) {
            const std::uint8_t* const q_start = q;
            int width = 0;
            const PackedKernel kern = packed_strategy(q, static_cast<std::size_t>(end - q), &width);
            if (kern == PackedKernel::Bulk1) {
                while (static_cast<std::size_t>(end - q) >= 64) {
                    std::uint64_t any = 0;
                    for (int j = 0; j < 8; ++j) {
                        any |= swar_detail::load64(q + (8 * j)) & swar_detail::kMSB;
                    }
                    if (any == 0) {  // all 64 bytes are 1-byte varints: widen them (vectorizes)
                        for (int i = 0; i < 64; ++i) {
                            sink.put(n + static_cast<std::size_t>(i), q[i]);
                        }
                        q += 64;
                        n += 64;
                    } else {
                        break;  // not all 1-byte after all: leave the rest to the byte loop
                    }
                }
            } else if (kern == PackedKernel::Bulk2) {
                while (static_cast<std::size_t>(end - q) >= 8) {
                    const std::uint64_t w = swar_detail::load64(q);
                    if ((w & swar_detail::kMSB) == 0x0080008000800080ULL) {  // four 2-byte varints
                        const std::uint64_t x = w & swar_detail::kLow7;
                        const std::uint64_t y =
                            (x & 0x007F007F007F007FULL) | ((x & 0x7F007F007F007F00ULL) >> 1U);
                        sink.put(n + 0, static_cast<std::uint16_t>(y));
                        sink.put(n + 1, static_cast<std::uint16_t>(y >> 16U));
                        sink.put(n + 2, static_cast<std::uint16_t>(y >> 32U));
                        sink.put(n + 3, static_cast<std::uint16_t>(y >> 48U));
                        q += 8;
                        n += 4;
                    } else {
                        break;  // not four 2-byte varints: leave the rest to the byte loop
                    }
                }
            } else if (kern == PackedKernel::Fixed) {
                // One width of 3 to 10 bytes. Switching to a compile-time width lets the masks and
                // shifts specialize. 9 and 10 bytes span two words (fixed_fill_wide). Both stop at
                // a width change and leave the rest to the byte loop, so this is right on any data.
                switch (width) {
                    case 3:
                        q = fixed_fill<3>(q, end, &n, sink);
                        break;
                    case 4:
                        q = fixed_fill<4>(q, end, &n, sink);
                        break;
                    case 5:
                        q = fixed_fill<5>(q, end, &n, sink);
                        break;
                    case 6:
                        q = fixed_fill<6>(q, end, &n, sink);
                        break;
                    case 7:
                        q = fixed_fill<7>(q, end, &n, sink);
                        break;
                    case 8:
                        q = fixed_fill<8>(q, end, &n, sink);
                        break;
                    case 9:
                        q = fixed_fill_wide<9>(q, end, &n, sink);
                        break;
                    default:  // width == 10 (classifier guarantees 3..10)
                        q = fixed_fill_wide<10>(q, end, &n, sink);
                        break;
                }
            } else if (kern == PackedKernel::Struct) {
                // Mixed widths of at most 5 bytes: one stop mask per 64-byte block finds every
                // terminator, then each varint is an independent compact7, in one pass over the
                // mask. The 8-byte load at `start` (byte 63 at most) needs 72 bytes left in the
                // span; the byte loop finishes the rest. The scalar reader decodes a varint over 8
                // bytes in place, so one outlier doesn't send the whole span to the byte loop.
                while (static_cast<std::size_t>(end - q) >= 72) {
                    std::uint64_t t = swar_detail::stopmask64(q);
                    if (t == 0U) {
                        break;  // no varint ends in this block: leave the rest to the byte loop
                    }
                    int start = 0;
                    do {
                        const int b = swar_detail::ctz64(t);
                        t &= t - 1U;
                        const int len = b - start + 1;
                        if (len <= 8) {
                            const std::uint64_t lenmask =
                                (len >= 8)
                                    ? ~std::uint64_t{0}
                                    : ((std::uint64_t{1} << (8U * static_cast<unsigned>(len))) -
                                       1U);
                            sink.put(n, swar_detail::compact7(swar_detail::load64(q + start) &
                                                              lenmask & swar_detail::kLow7));
                            ++n;
                        } else {  // 9 or 10 bytes: decode and validate with the scalar reader
                            std::uint64_t raw = 0;
                            const std::uint8_t* const np =
                                read_varint_packed(q + start, end, &raw, err);
                            if (np == nullptr) {
                                return SIZE_MAX;
                            }
                            sink.put(n, raw);
                            ++n;
                        }
                        start = b + 1;
                    } while (t != 0U);
                    q += static_cast<std::size_t>(
                        start);  // start = one past the last terminator in the block
                }
            } else if (kern == PackedKernel::Swar) {
                while (static_cast<std::size_t>(end - q) >= 8) {
                    std::uint64_t raw = 0;
                    const std::uint8_t* const np = read_varint_packed(q, end, &raw, err);
                    if (np == nullptr) {
                        return SIZE_MAX;
                    }
                    q = np;
                    sink.put(n, raw);
                    ++n;
                }
            }
            if (static_cast<std::size_t>(end - q) < 512U) {
                break;  // little left: the byte loop finishes it
            }
            if (static_cast<std::size_t>(q - q_start) < 4096U) {
                break;  // little progress (mixed data, or ByteLoop): the byte loop takes the rest
            }
            // a kernel ran a long stretch, then met a width change: classify the rest again
        }
    }
    while (q < end) {  // the validating byte loop (the whole span for ByteLoop)
        std::uint64_t raw = 0;
        const std::uint8_t* const np = read_varint(q, end, &raw, err);
        if (np == nullptr) {
            return SIZE_MAX;
        }
        q = np;
        sink.put(n, raw);
        ++n;
    }
    return n;
}

// Reads one varint of a packed span a word at a time. Precondition: at least 8 readable bytes at
// `p`. A 1-byte value takes a fast path and a 2- to 8-byte value is decoded without branches; with
// 8 bytes readable, such a value can't be cut short or overflow, so it needs no checks. A 9- or
// 10-byte value goes to read_varint, which validates it.
inline const std::uint8_t* read_varint_packed(const std::uint8_t* p, const std::uint8_t* end,
                                              std::uint64_t* out, WireError* err) noexcept {
    if (*p < 0x80U) {  // 1-byte fast path (the common case)
        *out = *p;
        return p + 1;
    }
    const std::uint64_t w = swar_detail::load64(p);
    const std::uint64_t stop = ~w & swar_detail::kMSB;  // MSB set at each terminator byte
    if (stop == 0U) {                                   // 9/10-byte: terminator past this word
        return read_varint(p, end, out, err);
    }
    const int len = (swar_detail::ctz64(stop) >> 3U) + 1;
    const std::uint64_t mask =
        stop ^ (stop - 1U);  // low bits up to & including the first terminator
    *out = swar_detail::compact7(w & mask & swar_detail::kLow7);
    return p + len;
}

// Reads a tag into `*out`, with a fast path for 1-byte tags. Fails on a malformed varint, field
// number 0 (InvalidFieldNumber), a field number above kMaxFieldNumber (FieldNumberRange), or wire
// type 6 or 7 (ReservedWireType).
inline const std::uint8_t* read_tag(const std::uint8_t* p, const std::uint8_t* end, Tag* out,
                                    WireError* err) noexcept {
    if (p < end && (*p & 0x80U) == 0U) {  // fused 1-byte tag
        const std::uint32_t byte = *p;
        const std::uint32_t field = byte >> 3U;
        const std::uint32_t wire = byte & 0x07U;
        if (field != 0U && wire != 6U && wire != 7U) {
            *out = Tag{field, static_cast<WireType>(wire)};
            return p + 1;
        }
    }
    std::uint64_t raw =
        0;  // multi-byte: read the full 64-bit varint so over-range reports FieldNumberRange
    const std::uint8_t* const np = read_varint(p, end, &raw, err);
    if (np == nullptr) {
        return nullptr;
    }
    const auto wire = static_cast<std::uint32_t>(raw & 0x07U);
    const std::uint64_t field = raw >> 3U;
    if (field == 0) {
        *err = WireError::InvalidFieldNumber;
        return nullptr;
    }
    if (field > kMaxFieldNumber) {
        *err = WireError::FieldNumberRange;
        return nullptr;
    }
    if (wire == 6U || wire == 7U) {
        *err = WireError::ReservedWireType;
        return nullptr;
    }
    *out = Tag{static_cast<std::uint32_t>(field), static_cast<WireType>(wire)};
    return np;
}

// Outcome of read_tag_or_end: a decoded tag, a clean end-of-buffer, or a malformed tag.
enum class TagState : std::uint8_t { Tag, End, Error };

// read_tag that also reports a clean end of the input. Sets `*state` to End, Tag or Error. On Tag
// it writes `*out` and returns the cursor past the tag; otherwise it returns `p` unchanged, with
// `*err` set on Error.
inline const std::uint8_t* read_tag_or_end(const std::uint8_t* p, const std::uint8_t* end, Tag* out,
                                           WireError* err, TagState* state) noexcept {
    if (p >= end) {
        *state = TagState::End;
        return p;
    }
    if ((*p & 0x80U) == 0U) {  // fused 1-byte tag
        const std::uint32_t byte = *p;
        const std::uint32_t field = byte >> 3U;
        const std::uint32_t wire = byte & 0x07U;
        if (field != 0U && wire != 6U && wire != 7U) {
            *out = Tag{field, static_cast<WireType>(wire)};
            *state = TagState::Tag;
            return p + 1;
        }
    } else if (static_cast<std::size_t>(end - p) >= 2U &&
               static_cast<std::uint8_t>(p[1] - 1U) < 0x7FU) {
        // A 2-byte tag, for fields 16 to 2047, which this keeps off read_tag's general loop
        // (docs/optimizations.md#fused-tag-reads). p[0] continues (this is the `else`), and
        // `p[1] - 1 < 0x7F` means p[1] is in 1..127, so it ends the varint and the value is at
        // least 128: the field is 16..2047, never 0 and in range. Only a reserved wire type can
        // still fail. Longer, non-canonical and invalid tags fall through to read_tag below.
        const std::uint32_t value =
            (static_cast<std::uint32_t>(p[0]) & 0x7FU) | (static_cast<std::uint32_t>(p[1]) << 7U);
        const std::uint32_t wire = value & 0x07U;
        if (wire != 6U && wire != 7U) {
            *out = Tag{value >> 3U, static_cast<WireType>(wire)};
            *state = TagState::Tag;
            return p + 2;
        }
    }
    const std::uint8_t* const np = read_tag(p, end, out, err);  // rare: 3+ byte or invalid
    if (np == nullptr) {
        *state = TagState::Error;
        return p;
    }
    *state = TagState::Tag;
    return np;
}

// read_fixed32 and read_fixed64 read a little-endian value and fail when fewer than 4 or 8 bytes
// are left.
inline const std::uint8_t* read_fixed32(const std::uint8_t* p, const std::uint8_t* end,
                                        std::uint32_t* out, WireError* err) noexcept {
    if (static_cast<std::size_t>(end - p) < 4U) {
        *err = WireError::TruncatedI32;
        return nullptr;
    }
    *out = static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8U) |
           (static_cast<std::uint32_t>(p[2]) << 16U) | (static_cast<std::uint32_t>(p[3]) << 24U);
    return p + 4;
}
inline const std::uint8_t* read_fixed64(const std::uint8_t* p, const std::uint8_t* end,
                                        std::uint64_t* out, WireError* err) noexcept {
    if (static_cast<std::size_t>(end - p) < 8U) {
        *err = WireError::TruncatedI64;
        return nullptr;
    }
    std::uint64_t v = 0;
    for (unsigned i = 0; i < 8U; ++i) {
        v |= static_cast<std::uint64_t>(p[i]) << (i * 8U);
    }
    *out = v;
    return p + 8;
}

// Reads a length prefix and returns the payload in `*out` and the cursor past it. Fails if the
// length is malformed, runs past `end`, or doesn't fit in a size_t.
inline const std::uint8_t* read_length_delimited(const std::uint8_t* p, const std::uint8_t* end,
                                                 ByteView* out, WireError* err) noexcept {
    std::uint64_t len = 0;
    const std::uint8_t* const np = read_varint(p, end, &len, err);
    if (np == nullptr) {
        return nullptr;
    }
    if constexpr (sizeof(std::size_t) < sizeof(std::uint64_t)) {  // 32-bit hosts only
        if (len > std::numeric_limits<std::size_t>::max()) {
            *err = WireError::LengthTooLarge;
            return nullptr;
        }
    }
    const auto avail = static_cast<std::uint64_t>(end - np);
    if (len > avail) {
        *err = WireError::LengthExceedsBuffer;
        return nullptr;
    }
    const auto n = static_cast<std::size_t>(len);
    *out = byte_view(np, n);
    return np + n;
}

// The group readers: skip_group, skip_value, scan_group_end and read_group.

// Finds the end of a group for `field_number` whose start-group tag is already read, and returns
// the cursor past its end-group tag. If `egroup_tag` isn't null, it gets the position of that tag.
// `depth` is the group's nesting level; above kMaxGroupDepth it fails with GroupTooDeep.
inline const std::uint8_t* scan_group_end(const std::uint8_t* p, const std::uint8_t* end,
                                          std::uint32_t field_number, int depth, WireError* err,
                                          const std::uint8_t** egroup_tag = nullptr) noexcept;

// Skips a group whose start-group tag is already read, at nesting level `depth`, and returns the
// cursor past its end-group tag.
//
// Out of line because skip_value, which calls it for a group value, is inlined into decode loops;
// inlined there, the group scan would grow every loop for a value that is rare and costs a scan of
// the whole group anyway. Nested groups recurse through this one copy.
RP_NOINLINE inline const std::uint8_t* skip_group(const std::uint8_t* p, const std::uint8_t* end,
                                                  std::uint32_t field_number, int depth,
                                                  WireError* err) noexcept {
    return scan_group_end(p, end, field_number, depth, err);
}

// Skips the value after `tag`, which is already read; a group value is at depth + 1. An end-group
// tag here has no group to close and fails with UnexpectedEndGroup.
inline const std::uint8_t* skip_value(const std::uint8_t* p, const std::uint8_t* end, Tag tag,
                                      int depth, WireError* err) noexcept {
    switch (tag.wire_type) {
        case WireType::Varint:
            return skip_varint(p, end, err);
        case WireType::I64: {
            std::uint64_t discard = 0;
            return read_fixed64(p, end, &discard, err);
        }
        case WireType::I32: {
            std::uint32_t discard = 0;
            return read_fixed32(p, end, &discard, err);
        }
        case WireType::Len: {
            ByteView discard;
            return read_length_delimited(p, end, &discard, err);
        }
        case WireType::SGroup:
            return skip_group(p, end, tag.field_number, depth + 1, err);
        case WireType::EGroup:
            *err = WireError::UnexpectedEndGroup;
            return nullptr;
    }
    return nullptr;  // unreachable: wire_type came from a validated tag
}

inline const std::uint8_t* scan_group_end(const std::uint8_t* p, const std::uint8_t* end,
                                          std::uint32_t field_number, int depth, WireError* err,
                                          const std::uint8_t** egroup_tag) noexcept {
    if (depth > kMaxGroupDepth) {
        *err = WireError::GroupTooDeep;
        return nullptr;
    }
    while (true) {
        const std::uint8_t* const tag_start = p;
        if (p >= end) {
            *err = WireError::UnterminatedGroup;
            return nullptr;
        }
        Tag tag{};
        const std::uint8_t* const np = read_tag(p, end, &tag, err);
        if (np == nullptr) {
            return nullptr;
        }
        p = np;
        if (tag.wire_type == WireType::EGroup) {
            if (tag.field_number != field_number) {
                *err = WireError::EndGroupMismatch;
                return nullptr;
            }
            if (egroup_tag != nullptr) {
                *egroup_tag = tag_start;  // the caller's group body ends at this tag
            }
            return p;  // the cursor just past the matching end-group tag
        }
        const std::uint8_t* const sp = skip_value(p, end, tag, depth, err);
        if (sp == nullptr) {
            return nullptr;
        }
        p = sp;
    }
}

// Reads a group whose start-group tag is already read: returns its body, up to the matching
// end-group tag, in `*body` and the cursor past that tag. The group is at depth 1.
inline const std::uint8_t* read_group(const std::uint8_t* p, const std::uint8_t* end,
                                      std::uint32_t field_number, ByteView* body,
                                      WireError* err) noexcept {
    const std::uint8_t* egroup_tag = nullptr;
    const std::uint8_t* const np = scan_group_end(p, end, field_number, 1, err, &egroup_tag);
    if (np == nullptr) {
        return nullptr;
    }
    *body = byte_view(p, static_cast<std::size_t>(egroup_tag - p));
    return np;
}
// NOLINTEND(bugprone-easily-swappable-parameters, cppcoreguidelines-avoid-magic-numbers,
// readability-magic-numbers, cppcoreguidelines-pro-bounds-pointer-arithmetic)

}  // namespace wire

// Conversions from raw wire values to protobuf types. None of them can fail.

constexpr std::int32_t zigzag_decode_32(std::uint32_t v) noexcept {
    return static_cast<std::int32_t>((v >> 1U) ^ (0U - (v & 1U)));
}
constexpr std::int64_t zigzag_decode_64(std::uint64_t v) noexcept {
    return static_cast<std::int64_t>((v >> 1U) ^ (0ULL - (v & 1ULL)));
}
inline float bit_cast_float(std::uint32_t bits) noexcept {
    float out = 0.0F;
    std::memcpy(&out, &bits, sizeof out);  // C++17 has no std::bit_cast
    return out;
}
inline double bit_cast_double(std::uint64_t bits) noexcept {
    double out = 0.0;
    std::memcpy(&out, &bits, sizeof out);  // C++17 has no std::bit_cast
    return out;
}
constexpr bool varint_to_bool(std::uint64_t v) noexcept {
    return v != 0;
}
constexpr std::int32_t varint_to_int32(std::uint64_t v) noexcept {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(v));
}
constexpr std::int64_t varint_to_int64(std::uint64_t v) noexcept {
    return static_cast<std::int64_t>(v);
}

namespace wire {

// The conversion decode_packed_varints applies to each raw varint, one functor per protobuf scalar
// type. A named type, where a lambda would be new for every field, makes the kernel instantiate
// once per protobuf scalar type and per enum, shared by every field of that type and merged across
// translation units. The arena generator picks one through codegen::ScalarWire::packed_conv.
struct conv_int32 {
    std::int32_t operator()(std::uint64_t r) const noexcept { return varint_to_int32(r); }
};
struct conv_int64 {
    std::int64_t operator()(std::uint64_t r) const noexcept { return varint_to_int64(r); }
};
struct conv_uint32 {
    std::uint32_t operator()(std::uint64_t r) const noexcept {
        return static_cast<std::uint32_t>(r);
    }
};
struct conv_uint64 {
    std::uint64_t operator()(std::uint64_t r) const noexcept { return r; }
};
struct conv_sint32 {
    std::int32_t operator()(std::uint64_t r) const noexcept {
        return zigzag_decode_32(static_cast<std::uint32_t>(r));
    }
};
struct conv_sint64 {
    std::int64_t operator()(std::uint64_t r) const noexcept { return zigzag_decode_64(r); }
};
struct conv_bool {
    bool operator()(std::uint64_t r) const noexcept { return varint_to_bool(r); }
};
// A packed enum element: the raw varint's low 32 bits as the enum type, as for a single enum field.
// Enums are open, so every value is kept. One instantiation per enum type serves all its fields.
template <class E>
struct conv_enum {
    E operator()(std::uint64_t r) const noexcept { return static_cast<E>(varint_to_int32(r)); }
};

}  // namespace wire

// ── Handler dispatch ─────────────────────────────────────────────────────────────────────────────
// A generated streaming `decode(handlers...)` puts its handlers into one overload set with combine.
// For each field of the schema it decides at compile time, with the traits below, whether some
// handler takes the field. If one does, the decoder reads the value and calls invoke_field;
// otherwise it skips the value. A field number the schema doesn't declare goes to an UnknownField
// handler if there is one and is skipped if not. The first status that isn't ok, from the input or
// from a handler, ends the decode, and decode returns it.
//
// Handlers run in wire order as the fields are read, once per element of a repeated field. A
// failure doesn't undo the calls made before it, so on a failed status, discard partial results.
// An arena message's oneof reader picks its handler with the same traits and calls it through
// invoke_handler.

// The result of a streaming decode, and what a handler may return instead of void. A
// default-constructed status is success. Malformed input sets `wire`; a handler that wants to stop
// returns a status whose ok() is false, usually abort(), and decode passes it on unchanged. No
// allocation.
//
// Generated decoders build a wire failure as {wire, false}, so keep the member order.
struct [[nodiscard]] DecodeStatus {
    WireError wire = WireError::None;  // what was malformed, or None
    bool aborted = false;              // set by abort(): a handler stopped the decode

    [[nodiscard]] constexpr bool ok() const noexcept { return wire == WireError::None && !aborted; }
    explicit constexpr operator bool() const noexcept { return ok(); }

    static constexpr DecodeStatus success() noexcept { return {}; }
    static constexpr DecodeStatus abort() noexcept { return {WireError::None, true}; }
};

// The status as a short lowercase phrase: "truncated varint", "aborted by a handler", or
// "no error".
[[nodiscard]] inline std::string to_string(const DecodeStatus& status) {
    if (status.wire != WireError::None) {
        return to_string(status.wire);
    }
    return status.aborted ? "aborted by a handler" : "no error";
}

// An overload set of handlers: it inherits each one's operator(), so a call with a field's
// (Tag, Value...) picks the handler that takes it. combine builds one from copies of the handlers,
// or moves for rvalues.
template <class... Fs>
struct overloaded : Fs... {
    using Fs::operator()...;
};

template <class... Fs>
constexpr overloaded<std::decay_t<Fs>...> combine(Fs&&... fs) {
    return overloaded<std::decay_t<Fs>...>{std::forward<Fs>(fs)...};
}

// Which handler takes which field. A handler takes a field when its parameter types, decayed, are
// the field's (Tag, Value...). Convertible types aren't enough, so a `(Tag, float)` handler can't
// silently narrow a double field, and a `(Tag, std::optional<int32_t>)` one doesn't take an int32
// field. A catch-all has a templated operator() and no fixed parameters: `[](auto, const auto&...)`
// takes every field, and `[](auto, auto)` every field but a map. A handler that is generic in only
// some parameters, such as `(auto, int32_t)` or `(Foo::id, auto)`, fails a generated static_assert
// if it accepts one of the message's fields. One that accepts none of them is never called, and
// nothing reports it.

// Converts to no protobuf value type, so only a templated value parameter accepts it. Probing with
// it tells a catch-all `(auto, auto)`, which accepts it, from a partial generic `(auto, int32_t)`.
struct generic_probe {};
template <class>
using as_generic_probe = generic_probe;  // map each value slot to a probe (preserves arity)

// Stands in for a field tag type in the tag slot of a probe. It has a tag's kNumber and kName, so a
// two-parameter catch-all with a deduced return type that reads `tag.kName` or `tag.kNumber` still
// compiles when probed; with generic_probe there, it would not. It converts to nothing, so a
// handler that pins the tag type doesn't accept it.
struct tag_probe {
    static constexpr std::uint32_t kNumber = 0;
    static constexpr std::string_view kName = {};
};

// A handler is a lambda, or a functor with one operator() that isn't ref-qualified (const or not).
// A ref-qualified or overloaded operator() can't be introspected: call_params treats it as generic,
// and it is rejected as partially generic, so pass separate lambdas instead. The probes also assume
// that no field Value type converts implicitly from an empty struct. Every generated one holds to
// it: scalars, string_view, open enums, and sub-message decoders, whose one constructor is an
// explicit one from ByteView.

// Marks a handler whose operator() is a template, or can't be introspected: it has no fixed
// parameters.
struct generic_params {};

// The decayed parameter types of a handler's operator(), as a tuple. Handlers are classes, since
// `overloaded` inherits from each, so there is no overload for function pointers.
template <class R, class C, class... A>
std::tuple<std::decay_t<A>...> param_tuple_of(R (C::*)(A...));
template <class R, class C, class... A>
std::tuple<std::decay_t<A>...> param_tuple_of(R (C::*)(A...) const);
template <class R, class C, class... A>
std::tuple<std::decay_t<A>...> param_tuple_of(R (C::*)(A...) noexcept);
template <class R, class C, class... A>
std::tuple<std::decay_t<A>...> param_tuple_of(R (C::*)(A...) const noexcept);

// The handler's parameter tuple, or generic_params when its operator() is a template or can't be
// introspected (ref-qualified or overloaded). The SFINAE test covers the whole
// `param_tuple_of(...)` call, so an operator() that matches no overload above gives generic_params,
// not a hard error.
template <class F, class = void>
struct call_params {
    using type = generic_params;
};
template <class F>
struct call_params<F, std::void_t<decltype(param_tuple_of(&F::operator()))>> {
    using type = decltype(param_tuple_of(&F::operator()));
};

// True when the handler's operator() is a template or can't be introspected: a catch-all or a
// partial generic, which the traits below tell apart.
template <class Cb>
inline constexpr bool is_generic_callback =
    std::is_same_v<typename call_params<std::decay_t<Cb>>::type, generic_params>;

// True when the handler's parameter types decay to (Tag, Vs...). Generated code counts these over
// the handlers, so two handlers for one field are a compile error. A handler that takes a wrapper,
// such as `(Tag, std::optional<V>)`, doesn't count.
template <class Cb, class Tag, class... Vs>
inline constexpr bool specifically_handles =
    std::is_same_v<typename call_params<std::decay_t<Cb>>::type, std::tuple<Tag, Vs...>>;

// True when the handler is a catch-all for this field's arity: a templated operator() that accepts
// a generic argument in every position. The tag slot is probed with tag_probe, so a catch-all may
// read the tag's kName and kNumber, and each value slot with generic_probe, so a handler that pins
// a value type isn't a catch-all. Neither is one that pins the tag type, such as `(Foo::id, auto)`,
// since it doesn't accept tag_probe.
template <class Cb, class Tag, class... Vs>
inline constexpr bool is_catch_all =
    is_generic_callback<Cb> &&
    std::is_invocable_v<std::decay_t<Cb>&, tag_probe, as_generic_probe<Vs>...>;

// True when the handler takes this field, with exact types or as a catch-all. Folded over the
// handlers, it decides whether the decoder reads the field or skips it.
template <class Cb, class Tag, class... Vs>
inline constexpr bool handles_one =
    specifically_handles<Cb, Tag, Vs...> || is_catch_all<Cb, Tag, Vs...>;

// True when a generic handler accepts this field's (Tag, Vs...) but is no catch-all, because it
// pins the tag or a value type, such as `(auto, int32_t)` or `(Foo::id, auto)`. A generated
// static_assert rejects it for each handler, since the dispatch, which takes only exact types,
// would otherwise never call it. The test tries lvalue value arguments as well, so `(auto, auto&)`,
// which the catch-all probe rejects because a decoded value is a prvalue, is reported here instead
// of being skipped silently.
template <class Cb, class Tag, class... Vs>
inline constexpr bool is_partial_generic =
    is_generic_callback<Cb> &&
    (std::is_invocable_v<std::decay_t<Cb>&, Tag, Vs...> ||
     std::is_invocable_v<std::decay_t<Cb>&, Tag, std::add_lvalue_reference_t<Vs>...>) &&
    !is_catch_all<Cb, Tag, Vs...>;

// The first type of a call_params result, or void for a generic handler.
template <class T>
struct first_param {
    using type = void;
};
template <class First, class... Rest>
struct first_param<std::tuple<First, Rest...>> {
    using type = First;
};

// True when the handler's first parameter is this Tag, whatever its value parameters. Generated
// code checks each handler, not the combined set: one that names a field but doesn't take it,
// through a wrong value type or arity such as a map handler missing its value, is a compile error
// instead of a silent skip.
template <class Cb, class Tag, class... Vs>
inline constexpr bool targets =
    std::is_same_v<typename first_param<typename call_params<std::decay_t<Cb>>::type>::type, Tag>;

// Calls the handler that takes this field value and returns its DecodeStatus, or success for a void
// handler. Precondition: some handler handles_one this field, which the caller checked.
template <class D, class Tag, class... Vs>
constexpr DecodeStatus invoke_field(D& dispatcher, Tag tag, Vs&&... vs) {
    using Ret = std::invoke_result_t<D&, Tag, Vs...>;
    static_assert(std::is_void_v<Ret> || std::is_same_v<Ret, DecodeStatus>,
                  "a field handler must return void or rapidproto::DecodeStatus");
    if constexpr (std::is_void_v<Ret>) {
        dispatcher(tag, std::forward<Vs>(vs)...);
        return DecodeStatus::success();
    } else {
        return dispatcher(tag, std::forward<Vs>(vs)...);
    }
}

// Calls the handler for a oneof member in an arena message's oneof reader. The message is already
// decoded, so a handler has nothing to stop; it must return void, since a returned status would be
// ignored.
template <class D, class Tag, class... Vs>
constexpr void invoke_handler(D& dispatcher, Tag tag, Vs&&... vs) {
    static_assert(std::is_void_v<std::invoke_result_t<D&, Tag, Vs...>>,
                  "a oneof handler must return void");
    dispatcher(tag, std::forward<Vs>(vs)...);
}

// A field whose number the schema doesn't declare. decode() passes each one to a handler that takes
// a lone UnknownField, `[](rapidproto::UnknownField)` or a one-parameter `[](auto)`, and skips it
// when there is none. `bytes` is the value as it follows the tag: a length-delimited value with its
// length prefix, a group as its body plus the end-group tag. The tag itself is the varint
// `(field_number << 3) | wire_type`. A declared field never comes here: without a handler, or with
// the wrong wire type, it is skipped. A catch-all `[](auto, const auto&...)` receives the declared
// fields that have no handler of their own.
struct UnknownField {
    std::uint32_t field_number;
    WireType wire_type;
    ByteView bytes;
};

// True when the handler takes a lone UnknownField and isn't a field handler. A variadic catch-all,
// `(auto, const auto&...)` or `(auto, auto&&...)`, accepts a lone UnknownField too, but it is for
// declared fields and doesn't count, so unknown fields need an explicit `[](UnknownField)` or
// one-parameter generic handler. std::conjunction skips the second probe for a handler that fails
// the first, such as a fixed-arity catch-all, so its body is never instantiated with an
// UnknownField; that matters when the body reads `tag.kName`, which UnknownField lacks.
template <class Cb>
inline constexpr bool specifically_handles_unknown = std::conjunction_v<
    std::is_invocable<std::decay_t<Cb>&, UnknownField>,
    std::negation<std::is_invocable<std::decay_t<Cb>&, UnknownField, generic_probe>>>;

// True when the handler's first parameter is one of `Tags`, whatever the rest of its signature; the
// per-tag checks then enforce the exact shape. False for a generic handler, which has no fixed
// first parameter, and for an empty tag list.
template <class Cb, class... Tags>
inline constexpr bool names_some_tag =
    (... || std::is_same_v<typename first_param<typename call_params<std::decay_t<Cb>>::type>::type,
                           Tags>);

// True when a handler could never run in an arena oneof reader whose tag types are `Tags`, the
// member tags plus std::monostate for the unset case: it is concrete and names none of them. A
// generated static_assert rejects it. The usual cause is a handler copied from a different oneof's
// reader: its tag type exists, so no other check fires, and it would compile and never be called.
template <class Cb, class... Tags>
inline constexpr bool is_stray_handler = !is_generic_callback<Cb> && !names_some_tag<Cb, Tags...>;

// The same check for a streaming decode(), which also accepts the unknown-field handler, though it
// names no tag.
template <class Cb, class... Tags>
inline constexpr bool is_stray_callback =
    is_stray_handler<Cb, Tags...> && !specifically_handles_unknown<Cb>;

// Calls the unknown-field handler and returns its DecodeStatus, or success for a void handler.
// Precondition: some handler specifically_handles_unknown, which the generated decoder checks with
// `if constexpr`; overload resolution then picks that handler from the combined set.
template <class D>
constexpr DecodeStatus invoke_unknown(D& dispatcher, UnknownField field) {
    using Ret = std::invoke_result_t<D&, UnknownField>;
    static_assert(std::is_void_v<Ret> || std::is_same_v<Ret, DecodeStatus>,
                  "an unknown-field handler must return void or rapidproto::DecodeStatus");
    if constexpr (std::is_void_v<Ret>) {
        dispatcher(field);
        return DecodeStatus::success();
    } else {
        return dispatcher(field);
    }
}

}  // namespace rapidproto
