// Streaming generator tests. (1) Golden tests: for each schema in the case lists below, the
// streaming header and the common header beside it, regenerated and compared byte for byte with
// the checked-in copies. (2) Runtime tests: the checked-in headers are included below, and their
// decoders run over the protoc wire fixtures and hand-built buffers. (3) Compile-time checks of
// the handler dispatch rules and of the generated names.
//
// After an intentional generator change, regenerate these goldens with tests/regen_goldens.sh
// rather than the in-test RAPIDPROTO_REGEN_GOLDEN mode; the script's header explains.

#include <catch_amalgamated.hpp>

#include "golden_file.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/runtime.hpp"
#include "rapidproto/streamgen/generator.hpp"
#include "temp_dir.hpp"

#include "streamgen_golden/proto2.rp.stream.hpp"  // checked-in generated headers
#include "streamgen_golden/proto3.rp.stream.hpp"
// IWYU pragma: begin_keep
#include "streamgen_golden/collide.rp.stream.hpp"  // Rust-collision-shaped names (pulls collide_*)
#include "streamgen_golden/gluenames.rp.stream.hpp"  // Rust-glue-shaped names (pulls gluenames_sub)
#include "streamgen_golden/main.rp.stream.hpp"    // cross-file: pulls dep/forward/pub via #include
#include "streamgen_golden/naming.rp.stream.hpp"  // identifier dedup + absolute names: must compile
#include "streamgen_golden/nopkg.rp.stream.hpp"   // no package: types directly under rp::stream
#include "streamgen_golden/rppkg.rp.stream.hpp"   // package `rapidproto`: keeps its name
#include "streamgen_golden/stdpkg.rp.stream.hpp"  // package `std` -> namespace std_
#include "streamgen_golden/usewkt.rp.stream.hpp"  // WKT closure: pulls google/protobuf/* headers
#include "streamgen_golden/weakmain.rp.stream.hpp"  // weak import: pulls weakdep via #include
#include "streamgen_golden/xpkg.rp.stream.hpp"  // pulls the dotted rp::stream::com::example::deep
#include "streamgen_golden/xref.rp.stream.hpp"  // mutually-cyclic A<->B: must compile
#include "streamgen_golden/xref_prefixed/xref.rp.stream.hpp"  // prefix pfx: pfx::stream::xr
// IWYU pragma: end_keep
#include "streamgen_golden/wire_all.rp.stream.hpp"  // group + packed coverage
#include "streamgen_golden/packed.rp.stream.hpp"    // packed fixed-width (I32/I64) element decode
#include "streamgen_golden/editions2023.rp.stream.hpp"  // editions DELIMITED + presence features
#include "streamgen_golden/editions2024.rp.stream.hpp"  // editions 2024 defaults, a decode target
#include "streamgen_golden/dep.rp.stream.hpp"           // cross-file decode target (also via main)
#include "streamgen_golden/pub.rp.stream.hpp"           // re-exported cross-file decode target
#include "streamgen_golden/forward.rp.stream.hpp"       // public-import cross-file decode target
#include "streamgen_golden/weakdep.rp.stream.hpp"  // weak-import decode target (also via weakmain)
#include "streamgen_golden/google/protobuf/timestamp.rp.stream.hpp"       // also via usewkt
#include "streamgen_golden/google/protobuf/duration.rp.stream.hpp"        // also via usewkt
#include "streamgen_golden/google/protobuf/type.rp.stream.hpp"            // also via usewkt
#include "streamgen_golden/google/protobuf/any.rp.stream.hpp"             // also via type
#include "streamgen_golden/google/protobuf/source_context.rp.stream.hpp"  // also via type
#include "streamgen_golden/deep.rp.stream.hpp"             // decode target (also via xpkg)
#include "streamgen_golden/gluenames_sub.rp.stream.hpp"    // decode target (also via gluenames)
#include "streamgen_golden/collide_option.rp.stream.hpp"   // decode target (also via collide)
#include "streamgen_golden/collide_visitor.rp.stream.hpp"  // decode target (also via collide)

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

// read_file returns an empty string for a missing file. The fixtures are checked in, so every
// fixture read below requires a non-empty result: a missing one is a broken checkout.
using rapidproto::test::read_file;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): proto path vs include dir, distinct roles
std::string generate_at(const std::string& proto_path, const std::string& include_dir) {
    ResolverConfig config;
    config.include_paths = {include_dir};
    auto resolved = resolve(proto_path, config);
    REQUIRE(resolved.is_ok());
    ResolvedFileSet set = std::move(resolved).value();
    REQUIRE(analyze(set).is_ok());
    return streamgen::generate_header(set.files.back(), set.files);
}

// The common header for the same entry, compared beside each streaming golden below: it holds
// every enum and the nesting mirror, and the streaming golden #includes it.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): entry path vs include dir, distinct roles
std::string common_header_at(const std::string& proto_path, const std::string& include_dir) {
    ResolverConfig config;
    config.include_paths = {include_dir};
    auto resolved = resolve(proto_path, config);
    REQUIRE(resolved.is_ok());
    ResolvedFileSet set = std::move(resolved).value();
    REQUIRE(analyze(set).is_ok());
    const codegen::CppNameTable names =
        codegen::build_cpp_names(set.files.back(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kStreamRoot));
    return codegen::emit_common_header(set.files.back(), names);
}

// Wire-buffer builders for the decode tests below
void put_varint(std::string& b, std::uint64_t v) {
    while (v >= 0x80U) {
        b.push_back(static_cast<char>(0x80U | (v & 0x7FU)));
        v >>= 7U;
    }
    b.push_back(static_cast<char>(v));
}
void put_tag(std::string& b, std::uint32_t field, std::uint32_t wire) {
    put_varint(b, (static_cast<std::uint64_t>(field) << 3) | wire);
}
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): value bits vs byte count, distinct roles
void put_le(std::string& b, std::uint64_t bits, int bytes) {  // little-endian fixed width
    for (int i = 0; i < bytes; ++i) {
        b.push_back(static_cast<char>((bits >> (8 * i)) & 0xFFU));
    }
}
void put_double(std::string& b, double d) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &d, sizeof(bits));
    put_le(b, bits, 8);
}
void put_float(std::string& b, float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof(bits));
    put_le(b, bits, 4);
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one case loop + a completeness glob
TEST_CASE("streamgen: generated headers match the goldens", "[streamgen]") {
    const std::string corpus = RAPIDPROTO_CORPUS_DIR;
    const std::string fixtures = RAPIDPROTO_WIRE_FIXTURE_DIR;
    struct Case {
        std::string name;
        std::string include;
    };
    const std::string imports = corpus + "/imports";
    // Package shapes: deep -> `rp::stream::com::example::deep`, nopkg -> types directly under
    // `rp::stream` (the root, never global scope), xpkg -> a cross-file reference into a dotted
    // package.
    const std::string nsedge = corpus + "/nsedge";
    const std::vector<Case> cases = {
        {"proto2", corpus},         {"proto3", corpus},     {"xref", corpus},
        {"naming", corpus},         {"dep", imports},  // cross-file: dependency, re-export, entry
        {"pub", imports},           {"forward", imports},   {"main", imports},
        {"weakdep", imports},  // weak import: type still usable, header still included
        {"weakmain", imports},      {"wire_all", fixtures}, {"packed", corpus},
        {"editions2023", corpus},  // editions features (DELIMITED, presence)
        {"editions2024", corpus},  // 2024 defaults (EXPLICIT presence, PACKED repeated)
        {"deep", nsedge},          // dotted package
        {"nopkg", nsedge},         // no package at all
        {"xpkg", nsedge},          // cross-file reference into a dotted package
        {"stdpkg", nsedge},        // package `std` -> namespace std_, never namespace std
        {"rppkg", nsedge},         // package `rapidproto`, distinct from the runtime's namespace
        {"gluenames", nsedge},     // names shaped like the Rust stream glue (`rp_rt`, `Sized`, ...)
        {"gluenames_sub", nsedge},   // its sub-package `gluenames.rp_rt`
        {"collide", nsedge},         // names Rust output refers to or derives (`Option`, `u8`, ...)
        {"collide_option", nsedge},  // its sub-package `collide.Option`
        {"collide_visitor", nsedge}};  // its sub-package `collide.NodeVisitor`

    for (const Case& test : cases) {
        const std::string actual =
            generate_at(test.include + "/" + test.name + ".proto", test.include);
        const std::string actual_common =
            common_header_at(test.include + "/" + test.name + ".proto", test.include);
        const std::string golden =
            std::string(RAPIDPROTO_STREAMGEN_GOLDEN_DIR) + "/" + test.name + ".rp.stream.hpp";
        const std::string common_golden =
            std::string(RAPIDPROTO_STREAMGEN_GOLDEN_DIR) + "/" + test.name + ".rp.common.hpp";
        test::check_golden(golden, test.name, actual);
        test::check_golden(common_golden, test.name + " (common)", actual_common);
    }

    // Every common golden in the directory must be compared by this loop, the well-known-type
    // closure loop (usewkt and google/protobuf/*) or the xref_prefixed block. The case lists are
    // kept by hand, so this catches a common golden none of them covers.
    std::set<std::string> covered{"xref_prefixed/xref"};
    for (const Case& test : cases) {
        covered.insert(test.name);
    }
    {
        ResolverConfig config;
        config.include_paths = {corpus};
        auto resolved = resolve(corpus + "/usewkt.proto", config);
        REQUIRE(resolved.is_ok());
        const ResolvedFileSet set = std::move(resolved).value();
        for (const FileNode& file : set.files) {
            std::filesystem::path stem = file.filename;
            stem.replace_extension();
            covered.insert(stem.generic_string());
        }
    }
    const std::filesystem::path root{std::string(RAPIDPROTO_STREAMGEN_GOLDEN_DIR)};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        const std::string name = entry.path().lexically_relative(root).generic_string();
        constexpr std::string_view kExt = ".rp.common.hpp";
        if (name.size() <= kExt.size() ||
            name.compare(name.size() - kExt.size(), kExt.size(), kExt) != 0) {
            continue;
        }
        INFO("streamgen_golden/" << name << " is compared by no case list in this suite");
        CHECK(covered.count(name.substr(0, name.size() - kExt.size())) == 1);
    }
}

// `--namespace-prefix` nests every file's C++ namespace, and every absolute type reference, under
// the prefix. The default prefix is `rp`, and the model root `stream` sits under the prefix either
// way.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): two independent generation checks
TEST_CASE("streamgen: namespace prefix nests the generated namespace", "[streamgen]") {
    ResolverConfig config;
    config.include_paths = {std::string(RAPIDPROTO_CORPUS_DIR)};

    // proto3 with a multi-component prefix: namespace and every absolute reference are nested.
    auto p3 = resolve(std::string(RAPIDPROTO_CORPUS_DIR) + "/proto3.proto", config);
    REQUIRE(p3.is_ok());
    ResolvedFileSet p3set = std::move(p3).value();
    REQUIRE(analyze(p3set).is_ok());
    const std::string prefixed =
        streamgen::generate_header(p3set.files.back(), p3set.files, "rp.dec");
    CHECK(prefixed.find("namespace rp::dec::stream::p3 {") != std::string::npos);
    CHECK(prefixed.find("::rp::dec::stream::p3::Msg") !=
          std::string::npos);  // message refs: prefixed + nested
    // The shared enum is prefixed but carries the common root rather than the model's: it lives in
    // the common header under `<prefix>::common::<pkg>`, aliased into each model.
    CHECK(prefixed.find("::rp::dec::common::p3::State") != std::string::npos);
    CHECK(prefixed.find("::rp::dec::stream::p3::State") == std::string::npos);
    const std::string plain = streamgen::generate_header(p3set.files.back(), p3set.files);
    CHECK(plain.find("namespace rp::stream::p3 {") !=
          std::string::npos);  // the default prefix `rp`, with the stream root under it
    CHECK(plain.find("rp::dec") == std::string::npos);

    // xref (mutually cyclic) with prefix `pfx`: byte-stable against the checked-in golden, which
    // is also #included above, so the prefixed output must compile.
    auto xr = resolve(std::string(RAPIDPROTO_CORPUS_DIR) + "/xref.proto", config);
    REQUIRE(xr.is_ok());
    ResolvedFileSet xrset = std::move(xr).value();
    REQUIRE(analyze(xrset).is_ok());
    const std::string xr_prefixed =
        streamgen::generate_header(xrset.files.back(), xrset.files, "pfx");
    const std::string golden =
        std::string(RAPIDPROTO_STREAMGEN_GOLDEN_DIR) + "/xref_prefixed/xref.rp.stream.hpp";
    // The prefixed common header too. The prefixed and unprefixed generations write files of the
    // same names, so these goldens live in their own subdirectory.
    const codegen::CppNameTable xr_names = codegen::build_cpp_names(
        xrset.files.back(), xrset.files, codegen::effective_ns_prefix("pfx"),
        std::string(codegen::kStreamRoot));
    const std::string xr_common = codegen::emit_common_header(xrset.files.back(), xr_names);
    const std::string common_golden =
        std::string(RAPIDPROTO_STREAMGEN_GOLDEN_DIR) + "/xref_prefixed/xref.rp.common.hpp";
    test::check_golden(golden, "xref_prefixed stream header", xr_prefixed);
    test::check_golden(common_golden, "xref_prefixed common header", xr_common);

    // In one translation unit, the prefixed `pfx::stream::xr::A` and the unprefixed
    // `rp::stream::xr::A` (both #included above) are distinct, usable types.
    static_assert(!std::is_same_v<pfx::stream::xr::A, rp::stream::xr::A>);
}

// An unknown-field handler (a one-argument `[](rapidproto::UnknownField){}`) receives the fields
// whose number isn't in the schema. A known field the caller didn't handle isn't delivered to it;
// it's skipped.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one buffer build + one decode
TEST_CASE("streamgen: an unknown-field handler receives only non-schema fields", "[streamgen]") {
    std::string buf;
    buf.push_back('\x08');  // field 1 (implicit_i, varint): known, handled
    put_varint(buf, 7);
    put_varint(buf, (2U << 3) | 0U);  // field 2 (explicit_i, varint), known but not handled
    put_varint(buf, 20);
    put_varint(buf, (99U << 3) | 0U);  // field 99 (varint), an unknown number
    put_varint(buf, 42);
    put_varint(buf, (100U << 3) | 2U);  // field 100 (LEN), unknown number
    buf.push_back('\x02');
    buf += "hi";

    std::int32_t known = 0;
    std::vector<std::uint32_t> unknown_numbers;
    std::string unknown_len_bytes;
    const rp::stream::p3::Msg msg{ByteView(buf)};
    const DecodeStatus s =
        msg.decode([&](rp::stream::p3::Msg::implicit_i,
                       std::int32_t v) { known = v; },  // a known field (field 2 unhandled)
                   [&](UnknownField uf) {
                       unknown_numbers.push_back(uf.field_number);
                       if (uf.field_number == 100) {
                           CHECK(uf.wire_type == WireType::Len);
                           unknown_len_bytes =
                               std::string(uf.bytes);  // raw value bytes (length prefix + "hi")
                       }
                   });

    CHECK(s.ok());
    CHECK(known == 7);
    // Only the non-schema numbers reach the handler, not field 2 (known but unhandled).
    CHECK(unknown_numbers == std::vector<std::uint32_t>{99, 100});
    CHECK(unknown_len_bytes == std::string("\x02hi", 3));

    // An unknown handler that aborts stops the walk (returns a non-ok, aborted status).
    const DecodeStatus aborted =
        msg.decode([](UnknownField) -> DecodeStatus { return DecodeStatus::abort(); });
    CHECK_FALSE(aborted.ok());
    CHECK(aborted.aborted);
}

// A generic field catch-all is known-fields-only: it does not absorb unknown (non-schema)
// fields; those reach only an explicit [](UnknownField) handler.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one buffer build + three decodes
TEST_CASE("streamgen: a field catch-all does not receive unknown fields", "[streamgen]") {
    std::string buf;
    buf.push_back('\x08');  // field 1 (implicit_i, varint): known
    put_varint(buf, 7);
    put_varint(buf, (99U << 3) | 0U);  // field 99 (varint): unknown number
    put_varint(buf, 42);
    const rp::stream::p3::Msg msg{ByteView(buf)};

    // Catch-all only: it sees the known field but not the unknown one (which is skipped).
    int catchall_calls = 0;
    const DecodeStatus s1 = msg.decode([&](auto /*tag*/, auto&&... /*v*/) { ++catchall_calls; });
    CHECK(s1.ok());
    CHECK(catchall_calls == 1);  // only known field 1, not unknown field 99

    // Catch-all + explicit unknown handler: known -> catch-all, unknown -> UnknownField handler.
    int known_calls = 0;
    std::vector<std::uint32_t> unknown_numbers;
    const DecodeStatus s2 =
        msg.decode([&](auto /*tag*/, auto&&... /*v*/) { ++known_calls; },
                   [&](UnknownField uf) { unknown_numbers.push_back(uf.field_number); });
    CHECK(s2.ok());
    CHECK(known_calls == 1);
    CHECK(unknown_numbers == std::vector<std::uint32_t>{99});

    // A 1-arg generic [](auto) is also a valid unknown handler and is unambiguous next to a
    // variadic catch-all: known -> the (auto, auto&&...) catch-all, unknown -> the [](auto)
    // handler.
    int gen_known = 0;
    int gen_unknown = 0;
    const DecodeStatus s3 = msg.decode([&](auto /*tag*/, auto&&... /*v*/) { ++gen_known; },
                                       [&](auto /*uf*/) { ++gen_unknown; });
    CHECK(s3.ok());
    CHECK(gen_known == 1);
    CHECK(gen_unknown == 1);
}

// Packed fixed-width repeated fields take the packed I32/I64 element path (read_fixed32/64),
// which the varint-only packed fixtures never reach.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): builds three packed payloads
TEST_CASE("streamgen: packed fixed-width repeated fields decode per element", "[streamgen]") {
    std::string buf;
    put_tag(buf, 1, 2);  // pd (double, I64): LEN of two 8-byte doubles
    buf.push_back('\x10');
    put_double(buf, 1.5);
    put_double(buf, -2.25);
    put_tag(buf, 2, 2);  // psf (sfixed32, I32): LEN of two 4-byte values
    buf.push_back('\x08');
    put_le(buf, static_cast<std::uint32_t>(7), 4);
    put_le(buf, static_cast<std::uint32_t>(-3), 4);
    put_tag(buf, 3, 2);  // pf (float, I32): LEN of one 4-byte float
    buf.push_back('\x04');
    put_float(buf, 0.5F);

    std::vector<double> pd;
    std::vector<std::int32_t> psf;
    std::vector<float> pf;
    const rp::stream::pk::Packed p{ByteView(buf)};
    const DecodeStatus s =
        p.decode([&](rp::stream::pk::Packed::pd, double v) { pd.push_back(v); },
                 [&](rp::stream::pk::Packed::psf, std::int32_t v) { psf.push_back(v); },
                 [&](rp::stream::pk::Packed::pf, float v) { pf.push_back(v); });
    CHECK(s.ok());
    CHECK(pd == std::vector<double>{1.5, -2.25});
    CHECK(psf == std::vector<std::int32_t>{7, -3});
    CHECK(pf == std::vector<float>{0.5F});
}

// An editions DELIMITED message field (ed23.M.delim) uses the group wire format (SGROUP and
// EGROUP); the wire form comes from message_encoding, not is_group. The length-prefixed `child`
// and the delimited `delim` both decode their inner field.
TEST_CASE("streamgen: editions DELIMITED field decodes via group wire format", "[streamgen]") {
    std::string buf;
    put_tag(buf, 3, 2);  // child: LEN { implicit_scalar(1) = 42 }
    buf.push_back('\x02');
    buf.push_back('\x08');
    buf.push_back('\x2a');
    put_tag(buf, 6, 3);  // delim: SGROUP { implicit_scalar(1) = 7 } EGROUP
    buf.push_back('\x08');
    buf.push_back('\x07');
    put_tag(buf, 6, 4);  // EGROUP for field 6

    std::int32_t child_inner = 0;
    std::int32_t delim_inner = 0;
    const rp::stream::ed23::M m{ByteView(buf)};
    const DecodeStatus s = m.decode(
        [&](rp::stream::ed23::M::child, rp::stream::ed23::M c) -> DecodeStatus {
            return c.decode(
                [&](rp::stream::ed23::M::implicit_scalar, std::int32_t v) { child_inner = v; });
        },
        [&](rp::stream::ed23::M::delim, rp::stream::ed23::M d) -> DecodeStatus {
            return d.decode(
                [&](rp::stream::ed23::M::implicit_scalar, std::int32_t v) { delim_inner = v; });
        });
    CHECK(s.ok());
    CHECK(child_inner == 42);
    CHECK(delim_inner == 7);  // would be 0 (field skipped) if delim were decoded as length-prefixed
}

// A oneof's members fire per occurrence in wire order; "last wins" is the caller's job (the decoder
// does not dedup). Two members of one oneof in a buffer both fire, in order.
TEST_CASE("streamgen: oneof members fire per occurrence in wire order", "[streamgen]") {
    std::string buf;  // p3.Msg oneof pick { int32 a=10; string b=11; }: a=1, b="hi", a=2
    put_tag(buf, 10, 0);
    put_varint(buf, 1);
    put_tag(buf, 11, 2);
    buf.push_back('\x02');
    buf += "hi";
    put_tag(buf, 10, 0);
    put_varint(buf, 2);

    std::vector<std::string> events;
    const rp::stream::p3::Msg m{ByteView(buf)};
    const DecodeStatus s = m.decode(
        [&](rp::stream::p3::Msg::a, std::int32_t v) { events.push_back("a=" + std::to_string(v)); },
        [&](rp::stream::p3::Msg::b, std::string_view v) {
            events.push_back("b=" + std::string(v));
        });
    CHECK(s.ok());
    CHECK(events == std::vector<std::string>{"a=1", "b=hi", "a=2"});  // wire order, no dedup
}

// A probe into a oneof member: `mid` (4) precedes the oneof's int member (5), so rp_do_4's probe
// jumps straight to rp_do_5 without passing the general switch. The golden pins the probe; this
// runs its destination.
TEST_CASE("streamgen: a probe past a straddling oneof reaches the member", "[streamgen]") {
    std::string buf;  // p2.OneofGroupStraddle: mid=7, tail=9 (conformant ascending order)
    put_tag(buf, 4, 0);
    put_varint(buf, 7);
    put_tag(buf, 5, 0);
    put_varint(buf, 9);

    std::int32_t mid = 0;
    std::int32_t tail = 0;
    const rp::stream::p2::OneofGroupStraddle m{ByteView(buf)};
    const DecodeStatus s =
        m.decode([&](rp::stream::p2::OneofGroupStraddle::mid, std::int32_t v) { mid = v; },
                 [&](rp::stream::p2::OneofGroupStraddle::tail, std::int32_t v) { tail = v; });
    CHECK(s.ok());
    CHECK(mid == 7);
    CHECK(tail == 9);
}

// A repeated message field fires its callback once per element, each with the sub-message's
// decoder to recurse into.
TEST_CASE("streamgen: a repeated message field fires per element", "[streamgen]") {
    std::string
        buf;  // p2.Container { items: [Nested{x=11}, Nested{x=22}] } (field 5, repeated msg)
    put_tag(buf, 5, 2);
    buf.push_back('\x02');
    buf.push_back('\x08');
    buf.push_back('\x0b');
    put_tag(buf, 5, 2);
    buf.push_back('\x02');
    buf.push_back('\x08');
    buf.push_back('\x16');

    std::vector<std::int32_t> xs;
    const rp::stream::p2::Container c{ByteView(buf)};
    const DecodeStatus s = c.decode(
        [&](rp::stream::p2::Container::items, rp::stream::p2::Container::Nested n) -> DecodeStatus {
            return n.decode(
                [&](rp::stream::p2::Container::Nested::x, std::int32_t v) { xs.push_back(v); });
        });
    CHECK(s.ok());
    CHECK(xs == std::vector<std::int32_t>{11, 22});  // one callback per element, in wire order
}

// A singular sub-message occurring twice fires the callback twice rather than failing. The arena
// decoder rejects that input with RepeatedSingularMessage, since a read-only message can't merge.
// Neither decoder merges; this one hands both occurrences to the caller, as
// docs/semantics.md#fields-that-appear-more-than-once documents.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): three independent wire inputs
TEST_CASE("streamgen: a singular sub-message occurring twice fires per occurrence", "[streamgen]") {
    std::string buf;        // p3.Msg { self { implicit_i: 1 }, self { implicit_i: 2 } }
    put_tag(buf, 5, 2);     // p3.Msg.self (singular message)
    buf.push_back('\x02');  // length
    buf.push_back('\x08');  // implicit_i tag
    buf.push_back('\x01');  // = 1
    put_tag(buf, 5, 2);     // ...again
    buf.push_back('\x02');
    buf.push_back('\x08');
    buf.push_back('\x02');  // = 2

    std::vector<std::int32_t> seen;
    const rp::stream::p3::Msg m{ByteView(buf)};
    const DecodeStatus s =
        m.decode([&](rp::stream::p3::Msg::self, rp::stream::p3::Msg self) -> DecodeStatus {
            return self.decode(
                [&](rp::stream::p3::Msg::implicit_i, std::int32_t v) { seen.push_back(v); });
        });
    CHECK(s.ok());  // no error: unlike the arena model, this is not a rejection
    CHECK(seen == std::vector<std::int32_t>{1, 2});

    // The same holds for a singular scalar and string: the streaming decoder stores nothing, so
    // it applies no last-wins either. Both occurrences reach the caller, and the two strings
    // arrive separately rather than joined; docs/semantics.md says this for every field kind.
    std::string flat;
    put_tag(flat, 1, 0);  // implicit_i = 1
    put_varint(flat, 1);
    put_tag(flat, 3, 2);  // name = "AAA"
    put_varint(flat, 3);
    flat += "AAA";
    put_tag(flat, 1, 0);  // implicit_i = 2
    put_varint(flat, 2);
    put_tag(flat, 3, 2);  // name = "BBB"
    put_varint(flat, 3);
    flat += "BBB";
    std::vector<std::int32_t> ints;
    std::vector<std::string> names;
    const DecodeStatus s2 = rp::stream::p3::Msg{ByteView(flat)}.decode(
        [&](rp::stream::p3::Msg::implicit_i, std::int32_t v) { ints.push_back(v); },
        [&](rp::stream::p3::Msg::name, std::string_view v) { names.emplace_back(v); });
    CHECK(s2.ok());
    CHECK(ints == std::vector<std::int32_t>{1, 2});
    CHECK(names == std::vector<std::string>{"AAA", "BBB"});

    // The exception docs/semantics.md names: a map entry hands over one (key, value) pair, so a
    // duplicate inside one entry never reaches the caller, only that entry's last key and last
    // value. This is the one place the streaming decoder resolves a duplicate.
    std::string entry;
    put_tag(entry, 1, 2);  // key = "a"
    put_varint(entry, 1);
    entry += "a";
    put_tag(entry, 1, 2);  // key again = "b", the one delivered
    put_varint(entry, 1);
    entry += "b";
    put_tag(entry, 2, 0);  // value = 7
    put_varint(entry, 7);
    put_tag(entry, 2, 0);  // value again = 9, the one delivered
    put_varint(entry, 9);
    std::string mbuf;
    put_tag(mbuf, 9, 2);  // p3.Msg.counts, map<string, int32>
    put_varint(mbuf, entry.size());
    mbuf += entry;
    std::vector<std::string> pairs;
    const DecodeStatus s3 = rp::stream::p3::Msg{ByteView(mbuf)}.decode(
        [&](rp::stream::p3::Msg::counts, rp::stream::p3::Msg::counts::Key k,
            rp::stream::p3::Msg::counts::Value v) {
            pairs.push_back(std::string(k) + "=" + std::to_string(v));
        });
    CHECK(s3.ok());
    CHECK(pairs == std::vector<std::string>{"b=9"});  // one callback, the last of each
}

// Malformed input through a generated map decoder and a generated group decoder propagates the
// wire error. Both are separate paths from a truncated scalar field.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): two independent malformed inputs
TEST_CASE("streamgen: map and group decoders report malformed input", "[streamgen]") {
    SECTION("truncated value inside a map entry") {
        // p2.Container by_id (field 2, map<int32,Color>): a valid 2-byte entry envelope, but the
        // value varint inside the entry is truncated, so the error comes from the entry's own read
        // rather than from the outer length-delimited read.
        std::string buf;
        put_tag(buf, 2, 2);     // field 2 (by_id), LEN
        buf.push_back('\x02');  // entry length 2 (envelope is valid)
        buf.push_back('\x10');  // entry field 2 (value), varint
        buf.push_back('\x80');  // continuation bit set, but the entry ends here -> truncated
        const rp::stream::p2::Container c{ByteView(buf)};
        const DecodeStatus s = c.decode([&](auto, auto&&...) {});
        CHECK_FALSE(s.ok());
        CHECK(s.wire == WireError::TruncatedVarint);  // raised by the entry's read
    }
    SECTION("unterminated group") {
        std::string buf;  // p2.WithGroup MyGroup (field 1, group): SGROUP with no matching EGROUP
        put_tag(buf, 1, 3);
        const rp::stream::p2::WithGroup w{ByteView(buf)};
        const DecodeStatus s = w.decode([&](auto, auto&&...) {});
        CHECK_FALSE(s.ok());
        CHECK(s.wire == WireError::UnterminatedGroup);
    }
}

// An extension field (extend WithGroup { optional int32 ext_a = 100; }) is not a generated struct
// field, so it surfaces via the UnknownField handler, pinning that extensions are unsupported and
// land in the unknown channel.
TEST_CASE("streamgen: an extension field surfaces as an unknown field", "[streamgen]") {
    std::string buf;  // p2.WithGroup carrying field 100 (ext_a, varint) = 9
    put_tag(buf, 100, 0);
    put_varint(buf, 9);

    std::vector<std::uint32_t> unknown;
    const rp::stream::p2::WithGroup w{ByteView(buf)};
    const DecodeStatus s = w.decode([&](UnknownField uf) { unknown.push_back(uf.field_number); });
    CHECK(s.ok());
    CHECK(unknown == std::vector<std::uint32_t>{100});  // the extension number is not in the schema
}

// Runs the decoders of the well-known-type and cross-file goldens: the WKT Timestamp and Duration,
// the cross-file main.Main -> dep/pub/fwd recursion, the weak-import weakmain.WMain ->
// weakdep.WDep, and a message from each golden no other test decodes.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): independent decode groups
TEST_CASE("streamgen: well-known-type and cross-file decoders run", "[streamgen]") {
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): field number vs inner value, distinct
    const auto sub_i32 = [](std::string& b, std::uint32_t field, std::int32_t inner) {
        put_tag(b, field, 2);  // a LEN sub-message holding { field 1 (int32) = inner }
        b.push_back('\x02');
        b.push_back('\x08');
        b.push_back(static_cast<char>(inner));
    };

    SECTION("WKT Timestamp and Duration") {
        std::string ts;  // google.protobuf.Timestamp { seconds=5, nanos=7 }
        put_tag(ts, 1, 0);
        put_varint(ts, 5);
        put_tag(ts, 2, 0);
        put_varint(ts, 7);
        std::int64_t tsec = 0;
        std::int32_t tnanos = 0;
        CHECK(rp::stream::google::protobuf::Timestamp{ByteView(ts)}
                  .decode([&](rp::stream::google::protobuf::Timestamp::seconds,
                              std::int64_t v) { tsec = v; },
                          [&](rp::stream::google::protobuf::Timestamp::nanos, std::int32_t v) {
                              tnanos = v;
                          })
                  .ok());
        CHECK(tsec == 5);
        CHECK(tnanos == 7);

        std::string du;  // google.protobuf.Duration { seconds=3 }
        put_tag(du, 1, 0);
        put_varint(du, 3);
        std::int64_t dsec = 0;
        CHECK(rp::stream::google::protobuf::Duration{ByteView(du)}
                  .decode([&](rp::stream::google::protobuf::Duration::seconds, std::int64_t v) {
                      dsec = v;
                  })
                  .ok());
        CHECK(dsec == 3);
    }
    SECTION("cross-file main.Main -> dep.Dep / pub.Pub / fwd.Fwd") {
        std::string buf;  // main.Main { d: dep.Dep{v=9}, p: pub.Pub{w=8}, f: fwd.Fwd{z=7} }
        sub_i32(buf, 1, 9);
        sub_i32(buf, 2, 8);
        sub_i32(buf, 3, 7);
        std::int32_t dv = 0;
        std::int32_t pw = 0;
        std::int32_t fz = 0;
        const rp::stream::main::Main mn{ByteView(buf)};
        const DecodeStatus s = mn.decode(
            [&](rp::stream::main::Main::d, rp::stream::dep::Dep d) -> DecodeStatus {
                return d.decode([&](rp::stream::dep::Dep::v, std::int32_t v) { dv = v; });
            },
            [&](rp::stream::main::Main::p, rp::stream::pub::Pub p) -> DecodeStatus {
                return p.decode([&](rp::stream::pub::Pub::w, std::int32_t v) { pw = v; });
            },
            [&](rp::stream::main::Main::f, rp::stream::fwd::Fwd f) -> DecodeStatus {
                return f.decode([&](rp::stream::fwd::Fwd::z, std::int32_t v) { fz = v; });
            });
        CHECK(s.ok());
        CHECK(dv == 9);
        CHECK(pw == 8);
        CHECK(fz == 7);
    }
    SECTION("weak import weakmain.WMain -> weakdep.WDep") {
        std::string buf;  // wm.WMain { d: wd.WDep{v=5} }
        sub_i32(buf, 1, 5);
        std::int32_t v = 0;
        const rp::stream::wm::WMain w{ByteView(buf)};
        const DecodeStatus s =
            w.decode([&](rp::stream::wm::WMain::d, rp::stream::wd::WDep d) -> DecodeStatus {
                return d.decode([&](rp::stream::wd::WDep::v, std::int32_t inner) { v = inner; });
            });
        CHECK(s.ok());
        CHECK(v == 5);
    }

    // One message from each golden that no other test decodes.
    const auto put_len = [](std::string& b, std::uint32_t field, const std::string& payload) {
        put_tag(b, field, 2);
        put_varint(b, payload.size());
        b += payload;
    };
    namespace deep = rp::stream::com::example::deep;
    SECTION("xref: the A <-> B cycle") {
        std::string inner;  // xr.A { id = 3 }
        put_tag(inner, 2, 0);
        put_varint(inner, 3);
        std::string b;  // xr.B { a = inner }
        put_len(b, 1, inner);
        std::string buf;  // xr.A { b = b, id = 2 }
        put_len(buf, 1, b);
        put_tag(buf, 2, 0);
        put_varint(buf, 2);
        std::int32_t outer_id = 0;
        std::int32_t inner_id = 0;
        const DecodeStatus s = rp::stream::xr::A{ByteView(buf)}.decode(
            [&](rp::stream::xr::A::b, rp::stream::xr::B bv) -> DecodeStatus {
                return bv.decode([&](rp::stream::xr::B::a, rp::stream::xr::A av) -> DecodeStatus {
                    return av.decode([&](rp::stream::xr::A::id, std::int32_t v) { inner_id = v; });
                });
            },
            [&](rp::stream::xr::A::id, std::int32_t v) { outer_id = v; });
        CHECK(s.ok());
        CHECK(outer_id == 2);
        CHECK(inner_id == 3);
    }
    SECTION("xref_prefixed: pfx::stream::xr::A") {
        std::string buf;  // xr.A { id = 9 }
        put_tag(buf, 2, 0);
        put_varint(buf, 9);
        std::int32_t id = 0;
        const DecodeStatus s = pfx::stream::xr::A{ByteView(buf)}.decode(
            [&](pfx::stream::xr::A::id, std::int32_t v) { id = v; });
        CHECK(s.ok());
        CHECK(id == 9);
    }
    SECTION("editions2024: M") {
        std::string packed;
        put_varint(packed, 2);
        put_varint(packed, 3);
        std::string buf;  // ed24.M { a = 1, b = [2, 3] }, b packed
        put_tag(buf, 1, 0);
        put_varint(buf, 1);
        put_len(buf, 2, packed);
        std::int32_t a = 0;
        std::vector<std::int32_t> b;
        const DecodeStatus s = rp::stream::ed24::M{ByteView(buf)}.decode(
            [&](rp::stream::ed24::M::a, std::int32_t v) { a = v; },
            [&](rp::stream::ed24::M::b, std::int32_t v) { b.push_back(v); });
        CHECK(s.ok());
        CHECK(a == 1);
        CHECK(b == std::vector<std::int32_t>{2, 3});
    }
    SECTION("deep: a dotted package") {
        std::string buf;  // Outer { inner { x = 4 }, mode = 1 }
        sub_i32(buf, 1, 4);
        put_tag(buf, 3, 0);
        put_varint(buf, 1);
        std::int32_t x = 0;
        int mode = -1;
        const DecodeStatus s = deep::Outer{ByteView(buf)}.decode(
            [&](deep::Outer::inner, deep::Outer::Inner in) -> DecodeStatus {
                return in.decode([&](deep::Outer::Inner::x, std::int32_t v) { x = v; });
            },
            [&](deep::Outer::mode, deep::Mode v) { mode = static_cast<int>(v); });
        CHECK(s.ok());
        CHECK(x == 4);
        CHECK(mode == 1);
    }
    SECTION("xpkg: a reference into a dotted package") {
        std::string outer;  // Outer { inner { x = 6 } }
        sub_i32(outer, 1, 6);
        std::string buf;  // other.Ref { target = outer }
        put_len(buf, 1, outer);
        std::int32_t x = 0;
        const DecodeStatus s = rp::stream::other::Ref{ByteView(buf)}.decode(
            [&](rp::stream::other::Ref::target, deep::Outer o) -> DecodeStatus {
                return o.decode([&](deep::Outer::inner, deep::Outer::Inner in) -> DecodeStatus {
                    return in.decode([&](deep::Outer::Inner::x, std::int32_t v) { x = v; });
                });
            });
        CHECK(s.ok());
        CHECK(x == 6);
    }
    SECTION("nopkg: no package") {
        std::string buf;  // Root { sub { y = 5 } }
        sub_i32(buf, 1, 5);
        std::int32_t y = 0;
        const DecodeStatus s = rp::stream::Root{ByteView(buf)}.decode(
            [&](rp::stream::Root::sub, rp::stream::Root::Sub sub) -> DecodeStatus {
                return sub.decode([&](rp::stream::Root::Sub::y, std::int32_t v) { y = v; });
            });
        CHECK(s.ok());
        CHECK(y == 5);
    }
    SECTION("stdpkg: package std") {
        std::string buf;  // std.Types { n = 7, s = "hi" }
        put_tag(buf, 1, 0);
        put_varint(buf, 7);
        put_len(buf, 2, "hi");
        std::int32_t n = 0;
        std::string str;
        const DecodeStatus s = rp::stream::std_::Types{ByteView(buf)}.decode(
            [&](rp::stream::std_::Types::n, std::int32_t v) { n = v; },
            [&](rp::stream::std_::Types::s, std::string_view v) { str = std::string(v); });
        CHECK(s.ok());
        CHECK(n == 7);
        CHECK(str == "hi");
    }
    SECTION("rppkg: package rapidproto") {
        std::string buf;  // rapidproto.wire { x = 8 }
        put_tag(buf, 1, 0);
        put_varint(buf, 8);
        std::int32_t x = 0;
        const DecodeStatus s = rp::stream::rapidproto::wire{ByteView(buf)}.decode(
            [&](rp::stream::rapidproto::wire::x, std::int32_t v) { x = v; });
        CHECK(s.ok());
        CHECK(x == 8);
    }
    SECTION("gluenames and gluenames_sub: Holder -> rp_rt.Sub -> rp_rt.rp_rt") {
        std::string sub;  // gluenames.rp_rt.Sub { inner { v = 9 } }
        sub_i32(sub, 1, 9);
        std::string buf;  // gluenames.Holder { sub = sub }
        put_len(buf, 2, sub);
        namespace gn = rp::stream::gluenames;
        std::int32_t v = 0;
        const DecodeStatus s = gn::Holder{ByteView(buf)}.decode(
            [&](gn::Holder::sub, gn::rp_rt_::Sub sv) -> DecodeStatus {
                return sv.decode([&](gn::rp_rt_::Sub::inner, gn::rp_rt_::rp_rt_ r) -> DecodeStatus {
                    return r.decode([&](gn::rp_rt_::rp_rt_::v, std::int32_t x) { v = x; });
                });
            });
        CHECK(s.ok());
        CHECK(v == 9);
    }
    SECTION("collide, collide_option and collide_visitor: Holder") {
        std::string buf;  // collide.Holder { Some = 1, opt { v = 2 }, sub { v = 3 } }
        put_tag(buf, 1, 0);
        put_varint(buf, 1);
        sub_i32(buf, 21, 2);
        sub_i32(buf, 22, 3);
        namespace cl = rp::stream::collide;
        std::int32_t some = 0;
        std::int32_t opt = 0;
        std::int32_t sub = 0;
        const DecodeStatus s = cl::Holder{ByteView(buf)}.decode(
            [&](cl::Holder::Some, std::int32_t v) { some = v; },
            [&](cl::Holder::opt, cl::Option::Opt o) -> DecodeStatus {
                return o.decode([&](cl::Option::Opt::v, std::int32_t v) { opt = v; });
            },
            [&](cl::Holder::sub, cl::NodeVisitor::X xv) -> DecodeStatus {
                return xv.decode([&](cl::NodeVisitor::X::v, std::int32_t v) { sub = v; });
            });
        CHECK(s.ok());
        CHECK(some == 1);
        CHECK(opt == 2);
        CHECK(sub == 3);
    }
    SECTION("naming: M, whose fields have escaped names") {
        // nm.M { decode = 1, decode_ = 2, int_field { x = 3 }, int_ = 4, e = decode_,
        //        decode__ = 6 }
        std::string buf;
        put_tag(buf, 1, 0);
        put_varint(buf, 1);
        put_tag(buf, 2, 0);
        put_varint(buf, 2);
        sub_i32(buf, 3, 3);
        put_tag(buf, 4, 0);
        put_varint(buf, 4);
        put_tag(buf, 5, 0);
        put_varint(buf, 1);
        put_tag(buf, 6, 0);
        put_varint(buf, 6);
        namespace nm = rp::stream::nm;
        std::int32_t f1 = 0;
        std::int32_t f2 = 0;
        std::int32_t x = 0;
        std::int32_t f4 = 0;
        int e = -1;
        std::int32_t f6 = 0;
        const DecodeStatus s = nm::M{ByteView(buf)}.decode(
            [&](nm::M::decode_, std::int32_t v) { f1 = v; },
            [&](nm::M::decode__, std::int32_t v) { f2 = v; },
            [&](nm::M::int_field, nm::M::int_ in) -> DecodeStatus {
                return in.decode([&](nm::M::int_::x, std::int32_t v) { x = v; });
            },
            [&](nm::M::int__, std::int32_t v) { f4 = v; },
            [&](nm::M::e, nm::E v) { e = static_cast<int>(v); },
            [&](nm::M::decode___, std::int32_t v) { f6 = v; });
        CHECK(s.ok());
        CHECK(f1 == 1);
        CHECK(f2 == 2);
        CHECK(x == 3);
        CHECK(f4 == 4);
        CHECK(e == 1);
        CHECK(f6 == 6);
    }
    SECTION("usewkt: Event") {
        std::string buf;  // uw.Event { at { seconds = 5 }, took { seconds = 6 } }
        sub_i32(buf, 1, 5);
        sub_i32(buf, 2, 6);
        std::int64_t at = 0;
        std::int64_t took = 0;
        const DecodeStatus s = rp::stream::uw::Event{ByteView(buf)}.decode(
            [&](rp::stream::uw::Event::at,
                rp::stream::google::protobuf::Timestamp t) -> DecodeStatus {
                return t.decode([&](rp::stream::google::protobuf::Timestamp::seconds,
                                    std::int64_t v) { at = v; });
            },
            [&](rp::stream::uw::Event::took,
                rp::stream::google::protobuf::Duration d) -> DecodeStatus {
                return d.decode([&](rp::stream::google::protobuf::Duration::seconds,
                                    std::int64_t v) { took = v; });
            });
        CHECK(s.ok());
        CHECK(at == 5);
        CHECK(took == 6);
    }
    SECTION("type, any and source_context: Event.shape") {
        namespace gp = rp::stream::google::protobuf;
        std::string field;  // google.protobuf.Field { kind = TYPE_INT32, number = 1, name = "f" }
        put_tag(field, 1, 0);
        put_varint(field, 5);
        put_tag(field, 3, 0);
        put_varint(field, 1);
        put_len(field, 4, "f");
        std::string any;  // google.protobuf.Any { type_url = "u", value = "v" }
        put_len(any, 1, "u");
        put_len(any, 2, "v");
        std::string option;  // google.protobuf.Option { name = "o", value = any }
        put_len(option, 1, "o");
        put_len(option, 2, any);
        std::string context;  // google.protobuf.SourceContext { file_name = "t.proto" }
        put_len(context, 1, "t.proto");
        // google.protobuf.Type { name = "T", fields = [field], options = [option],
        //                        source_context = context }
        std::string type;
        put_len(type, 1, "T");
        put_len(type, 2, field);
        put_len(type, 4, option);
        put_len(type, 5, context);
        std::string buf;  // uw.Event { shape = type }
        put_len(buf, 3, type);
        std::string_view type_name;  // the views below point into buf
        int kind = -1;
        std::int32_t number = 0;
        std::string_view field_name;
        std::string_view option_name;
        std::string_view type_url;
        std::string_view any_value;
        std::string_view file_name;
        const DecodeStatus s = rp::stream::uw::Event{ByteView(buf)}.decode(
            [&](rp::stream::uw::Event::shape, gp::Type t) -> DecodeStatus {
                return t.decode(
                    [&](gp::Type::name, std::string_view v) { type_name = v; },
                    [&](gp::Type::fields, gp::Field f) -> DecodeStatus {
                        return f.decode(
                            [&](gp::Field::kind, gp::Field::Kind v) { kind = static_cast<int>(v); },
                            [&](gp::Field::number, std::int32_t v) { number = v; },
                            [&](gp::Field::name, std::string_view v) { field_name = v; });
                    },
                    [&](gp::Type::options, gp::Option o) -> DecodeStatus {
                        return o.decode(
                            [&](gp::Option::name, std::string_view v) { option_name = v; },
                            [&](gp::Option::value, gp::Any a) -> DecodeStatus {
                                return a.decode(
                                    [&](gp::Any::type_url, std::string_view v) { type_url = v; },
                                    [&](gp::Any::value, std::string_view v) { any_value = v; });
                            });
                    },
                    [&](gp::Type::source_context, gp::SourceContext c) -> DecodeStatus {
                        return c.decode([&](gp::SourceContext::file_name, std::string_view v) {
                            file_name = v;
                        });
                    });
            });
        CHECK(s.ok());
        CHECK(type_name == "T");
        CHECK(kind == 5);
        CHECK(number == 1);
        CHECK(field_name == "f");
        CHECK(option_name == "o");
        CHECK(type_url == "u");
        CHECK(any_value == "v");
        CHECK(file_name == "t.proto");
    }
}

// The dispatch gate is an exact value-type match. A correct callback still decodes; a
// generic `[](auto, const auto&...)` catch-all matches every field; and mixing a catch-all with a
// specific callback routes each field to the most specialized handler (no spurious "duplicate"
// error). Wrong-value-type and duplicate-callback cases are compile errors, which
// tests/streamgen_compile_fail.sh checks.
TEST_CASE("streamgen: exact-match dispatch routes catch-all and specific callbacks",
          "[streamgen]") {
    const std::string bin = read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/msg.bin");
    REQUIRE_FALSE(bin.empty());

    std::int32_t a = 0;    // routed to the specific callback
    int other_fields = 0;  // routed to the catch-all
    const rp::stream::p3::Msg msg{ByteView(bin)};
    const DecodeStatus status = msg.decode(
        [&](rp::stream::p3::Msg::a, std::int32_t v) { a = v; },            // specific
        [&](auto /*tag*/, const auto&... /*value*/) { ++other_fields; });  // generic catch-all

    CHECK(status.ok());
    CHECK(a == 7);            // the specific callback won for field `a`
    CHECK(other_fields > 0);  // the catch-all handled the remaining fields
}

// A catch-all may read the tag's compile-time identity (kName and kNumber), as the documented
// logging pattern does, and still be a valid catch-all.
TEST_CASE("streamgen: a catch-all can introspect the tag's kName/kNumber", "[streamgen]") {
    const std::string bin = read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/msg.bin");
    REQUIRE_FALSE(bin.empty());
    int fields = 0;
    std::string a_name;
    const rp::stream::p3::Msg msg{ByteView(bin)};
    const DecodeStatus status = msg.decode([&](auto tag, auto&& /*value*/) {
        ++fields;
        if (tag.kNumber == 10) {
            a_name = std::string(tag.kName);  // field `a` (#10) is in the fixture
        }
    });

    CHECK(status.ok());
    CHECK(fields >= 1);    // the catch-all fired, reading tag.kNumber
    CHECK(a_name == "a");  // ... and tag.kName gave field 10's real proto name
}

namespace {
struct CbExactA {
    void operator()(rp::stream::p3::Msg::a /*tag*/, std::int32_t /*v*/) const {}
};
struct CbWrongA {
    void operator()(rp::stream::p3::Msg::a /*tag*/, double /*v*/) const {
    }  // convertible-but-wrong type
};
struct CbOptionalA {
    void operator()(rp::stream::p3::Msg::a /*tag*/, std::optional<std::int32_t> /*v*/) const {
    }  // wrapper of V
};
struct CbCatchAll {
    template <class T, class V>
    void operator()(T /*tag*/, V /*v*/) const {}
};
struct CbPartialValue {  // concrete tag, generic value -> partially generic (rejected)
    template <class V>
    void operator()(rp::stream::p3::Msg::a /*tag*/, V /*v*/) const {}
};
struct CbPartialTag {  // generic tag, concrete value -> partially generic (rejected)
    template <class T>
    void operator()(T /*tag*/, std::int32_t /*v*/) const {}
};
struct CbVariadicCatchAll {  // generic tag + value pack -> a catch-all (also handles map arity)
    template <class T, class... V>
    void operator()(T /*tag*/, V&&... /*v*/) const {}
};
struct CbUnknown {  // the explicit unknown-field handler
    void operator()(rapidproto::UnknownField /*uf*/) const {}
};
struct CbIntrospectingCatchAll {  // a fixed-arity catch-all that reads kName and kNumber
    template <class T, class V>
    void operator()(T tag, V&& /*v*/) const {
        (void)tag.kNumber;
        (void)tag.kName;
    }
};
}  // namespace

// The exact-match gate primitives (which the generated static_asserts are built on) accept and
// reject the right callback types, checked at compile time. The end-to-end "this snippet must fail
// to compile" cases live in tests/streamgen_compile_fail.sh, which check.sh runs.
TEST_CASE("streamgen: the exact-match dispatch gate accepts and rejects the right types",
          "[streamgen]") {
    using A = rp::stream::p3::Msg::a;
    using V = rp::stream::p3::Msg::a::Value;  // std::int32_t
    // An exact callback handles the field; a convertible-but-wrong one and a wrapper-of-V one
    // don't (they would narrow or wrap the value):
    static_assert(handles_one<CbExactA, A, V>);
    static_assert(!handles_one<CbWrongA, A, V>);
    static_assert(!handles_one<CbOptionalA, A, V>);
    // A generic catch-all handles every field; it is a catch-all, not a specific handler:
    static_assert(handles_one<CbCatchAll, A, V>);
    static_assert(is_catch_all<CbCatchAll, A, V>);
    static_assert(!is_catch_all<CbExactA, A, V>);
    // Duplicate detection counts only specific handlers, so a catch-all is exempt:
    static_assert(specifically_handles<CbExactA, A, V>);
    static_assert(!specifically_handles<CbCatchAll, A, V>);
    static_assert(!specifically_handles<CbOptionalA, A, V>);
    // A wrong-type or wrapper callback still targets the field -> a wrong-type error, not a skip:
    static_assert(targets<CbWrongA, A, V>);
    static_assert(targets<CbOptionalA, A, V>);
    // Partial-generic callbacks (auto in one of the two positions only) are rejected; neither a
    // concrete handler nor a full catch-all (including a variadic one) is partial-generic:
    static_assert(is_partial_generic<CbPartialValue, A, V>);
    static_assert(is_partial_generic<CbPartialTag, A, V>);
    static_assert(!is_partial_generic<CbExactA, A, V>);
    static_assert(!is_partial_generic<CbCatchAll, A, V>);
    static_assert(!is_partial_generic<CbVariadicCatchAll, A, V>);
    // The unknown handler must specifically take UnknownField. A field catch-all, even a variadic
    // one that happens to accept a lone UnknownField, is known-fields-only and isn't the unknown
    // handler:
    static_assert(specifically_handles_unknown<CbUnknown>);
    static_assert(!specifically_handles_unknown<CbCatchAll>);
    static_assert(!specifically_handles_unknown<CbVariadicCatchAll>);
    static_assert(!specifically_handles_unknown<CbExactA>);
    static_assert(is_catch_all<CbVariadicCatchAll, A, V>);  // it is a (known-field) catch-all
    // A fixed-arity catch-all may read the tag's identity (kName/kNumber) and still classify as a
    // catch-all, not partial-generic: the tag slot is probed with a tag-shaped type (tag_probe).
    static_assert(is_catch_all<CbIntrospectingCatchAll, A, V>);
    static_assert(!is_partial_generic<CbIntrospectingCatchAll, A, V>);
    static_assert(handles_one<CbIntrospectingCatchAll, A, V>);
    static_assert(
        !specifically_handles_unknown<CbIntrospectingCatchAll>);  // a field catch-all, not unknown
    SUCCEED("exact-match gate trait values verified at compile time");
}

// A generated decoder propagates a wire-level failure (the value read fails) and a
// callback abort, both as a non-ok DecodeStatus, and the callback does not fire on a failed read.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): two independent sections
TEST_CASE("streamgen: a generated decoder reports malformed input and callback aborts",
          "[streamgen]") {
    SECTION("truncated value -> wire error") {
        // field 1 (implicit_i, varint), then a varint byte with the continuation bit set and no
        // continuation: the value read fails with TruncatedVarint.
        const std::string truncated("\x08\x80", 2);
        const rp::stream::p3::Msg msg{ByteView(truncated)};
        bool fired = false;
        const DecodeStatus s =
            msg.decode([&](rp::stream::p3::Msg::implicit_i, std::int32_t) { fired = true; });
        CHECK_FALSE(s.ok());
        CHECK(s.wire == WireError::TruncatedVarint);
        CHECK_FALSE(fired);  // a failed read never invokes the callback
    }
    SECTION("callback abort -> aborted status") {
        const std::string valid("\x08\x0a", 2);  // field 1 (implicit_i) = 10
        const rp::stream::p3::Msg msg{ByteView(valid)};
        const DecodeStatus s =
            msg.decode([&](rp::stream::p3::Msg::implicit_i, std::int32_t) -> DecodeStatus {
                return DecodeStatus::abort();
            });
        CHECK_FALSE(s.ok());
        CHECK(s.aborted);
        CHECK(s.wire == WireError::None);  // an abort is distinct from a wire error
    }
}

// Each input holds two values of one field. The catch-all is called at each call site for `Msg`'s
// fields, one per field and encoding, and the unknown handler at the one for fields `Msg` doesn't
// declare, here 127. Both abort at the first value, so the decode returns an aborted status after
// one call.
TEST_CASE("streamgen: a handler's abort ends the decode from every field shape", "[streamgen]") {
    const auto bytes = [](std::initializer_list<unsigned char> in) {
        return std::string(in.begin(), in.end());
    };
    const std::string d(8, '\0');  // a double
    struct Shape {
        const char* name;
        std::uint32_t field;
        std::string input;
    };
    const std::vector<Shape> shapes = {
        {"implicit_i", 1, bytes({0x08, 1, 0x08, 2})},
        {"explicit_i", 2, bytes({0x10, 1, 0x10, 2})},
        {"name", 3, bytes({0x1a, 1, 'a', 0x1a, 1, 'b'})},
        {"state", 4, bytes({0x20, 1, 0x20, 1})},
        {"self", 5, bytes({0x2a, 0, 0x2a, 0})},
        {"nums", 6, bytes({0x30, 1, 0x30, 2})},
        {"nums, packed", 6, bytes({0x32, 2, 1, 2})},
        {"unpacked", 7, bytes({0x38, 1, 0x38, 2})},
        {"unpacked, packed", 7, bytes({0x3a, 2, 1, 2})},
        {"states", 8, bytes({0x40, 1, 0x40, 1})},
        {"states, packed", 8, bytes({0x42, 2, 1, 1})},
        {"counts", 9, bytes({0x4a, 0, 0x4a, 0})},
        {"a", 10, bytes({0x50, 1, 0x50, 2})},
        {"b", 11, bytes({0x5a, 0, 0x5a, 0})},
        {"reals", 12, bytes({0x61}) + d + bytes({0x61}) + d},
        {"reals, packed", 12, bytes({0x62, 16}) + d + d},
        {"codes", 13, bytes({0x6d, 0, 0, 0, 0, 0x6d, 0, 0, 0, 0})},
        {"codes, packed", 13, bytes({0x6a, 8, 0, 0, 0, 0, 0, 0, 0, 0})},
        {"flags", 14, bytes({0x72, 0, 0x72, 0})},
        {"c", 15, bytes({0x78, 1, 0x78, 0})},
        {"d", 16, bytes({0x81, 0x01}) + d + bytes({0x81, 0x01}) + d},
        {"bools", 17, bytes({0x88, 0x01, 1, 0x88, 0x01, 0})},
        {"bools, packed", 17, bytes({0x8a, 0x01, 2, 1, 0})},
        {"toggles", 18, bytes({0x92, 0x01, 0, 0x92, 0x01, 0})},
        {"ratios", 19, bytes({0x9a, 0x01, 0, 0x9a, 0x01, 0})},
        {"ratio", 20, bytes({0xa1, 0x01}) + d + bytes({0xa1, 0x01}) + d},
        {"scale", 21, bytes({0xad, 0x01, 0, 0, 0, 0, 0xad, 0x01, 0, 0, 0, 0})},
        {"blobs", 22, bytes({0xb2, 0x01, 0, 0xb2, 0x01, 0})},
        {"e", 23, bytes({0xba, 0x01, 0, 0xba, 0x01, 0})},
        {"chunks", 24, bytes({0xc2, 0x01, 0, 0xc2, 0x01, 0})},
        {"unknown", 127, bytes({0xf8, 0x07, 1, 0xf8, 0x07, 1})},
    };
    for (const Shape& shape : shapes) {
        CAPTURE(shape.name);
        int calls = 0;
        const auto abort_at = [&](std::uint32_t number) {
            if (number != shape.field) {
                return DecodeStatus::success();
            }
            ++calls;
            return DecodeStatus::abort();
        };
        const rp::stream::p3::Msg msg{ByteView(shape.input)};
        const DecodeStatus s = msg.decode(
            [&](auto tag, const auto&... /*value*/) -> DecodeStatus {
                return abort_at(tag.kNumber);
            },
            [&](UnknownField uf) { return abort_at(uf.field_number); });
        CHECK(s.aborted);
        CHECK(s.wire == WireError::None);
        CHECK(calls == 1);
    }
}

// The CLI generates the whole resolved closure (entry + transitive imports + well-known
// types), so a schema using google.protobuf.* compiles standalone. This regenerates every file in
// usewkt.proto's closure (including the embedded WKT sources) and golden-checks each.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one loop, two golden comparisons
TEST_CASE("streamgen: well-known-type closure generates self-contained headers", "[streamgen]") {
    ResolverConfig config;
    config.include_paths = {std::string(RAPIDPROTO_CORPUS_DIR)};
    auto resolved = resolve(std::string(RAPIDPROTO_CORPUS_DIR) + "/usewkt.proto", config);
    REQUIRE(resolved.is_ok());
    ResolvedFileSet set = std::move(resolved).value();
    REQUIRE(analyze(set).is_ok());

    for (const FileNode& file : set.files) {
        std::filesystem::path stem = file.filename;
        stem.replace_extension();  // "google/protobuf/timestamp.proto" -> ".../timestamp"
        const std::filesystem::path golden =
            std::filesystem::path(RAPIDPROTO_STREAMGEN_GOLDEN_DIR) /
            (stem.string() + ".rp.stream.hpp");
        const std::string actual = streamgen::generate_header(file, set.files);
        // Each file's common header too: the embedded WKT sources have enums of their own
        // (google.protobuf.Field.Kind and others), and nothing else compares their common headers.
        const codegen::CppNameTable names = codegen::build_cpp_names(
            file, set.files, codegen::effective_ns_prefix({}), std::string(codegen::kStreamRoot));
        const std::string actual_common = codegen::emit_common_header(file, names);
        const std::filesystem::path common_golden =
            std::filesystem::path(RAPIDPROTO_STREAMGEN_GOLDEN_DIR) /
            (stem.string() + ".rp.common.hpp");
        if (test::regen_goldens()) {
            std::filesystem::create_directories(golden.parent_path());  // google/protobuf subdir
        }
        test::check_golden(golden.string(), stem.string(), actual);
        test::check_golden(common_golden.string(), stem.string() + " (common)", actual_common);
    }
}

// Distinct proto names that sanitize alike are de-duplicated per scope (no struct/
// enumerator redefinition), tags keep the real proto name in kName, and type references are
// absolute. These bindings are checked at compile time; reaching this body means they held.
TEST_CASE("streamgen: colliding identifiers are de-duplicated and types bind absolutely",
          "[streamgen]") {
    // Field tag `decode` -> decode_, sibling `decode_` -> decode__, oneof `decode__` -> decode___.
    static_assert(rp::stream::nm::M::decode_::kNumber == 1);
    static_assert(rp::stream::nm::M::decode__::kNumber == 2);
    static_assert(rp::stream::nm::M::decode___::kNumber == 6);
    CHECK(rp::stream::nm::M::decode_::kName ==
          "decode");  // identifier deduped, wire name preserved
    CHECK(rp::stream::nm::M::decode__::kName == "decode_");
    CHECK(rp::stream::nm::M::decode___::kName == "decode__");
    // Nested type `int` keeps `int_` (indexed first); field `int_` becomes `int__`.
    static_assert(std::is_same_v<rp::stream::nm::M::int_field::Value, rp::stream::nm::M::int_>);
    static_assert(rp::stream::nm::M::int__::kName[0] ==
                  'i');  // the field, distinct from the nested type
    // Enum value `decode` -> decode_, `decode_` -> decode__; type reference is fully ::-rooted.
    static_assert(rp::stream::nm::E::decode_ == static_cast<rp::stream::nm::E>(0));
    static_assert(rp::stream::nm::E::decode__ == static_cast<rp::stream::nm::E>(1));
    static_assert(std::is_same_v<rp::stream::nm::M::e::Value, rp::stream::nm::E>);
    // `std` is escaped in every role. Unescaped, each would shadow the namespace the generated
    // members name unrooted (`std::int32_t`, `std::string_view`), and the class wouldn't compile,
    // so compiling these bindings is the test; the kName checks pin the wire name.
    static_assert(
        std::is_same_v<rp::stream::nm::Std::s::Value, rp::stream::nm::Std::std_>);  // nested type
    static_assert(
        std::is_same_v<rp::stream::nm::StdEnum::e::Value, rp::stream::nm::StdEnum::std_>);  // enum
    CHECK(rp::stream::nm::StdField::std_::kName == "std");                                  // field
    CHECK(rp::stream::nm::StdMap::std_::kName == "std");  // map field
    // A package named `std` is escaped the same way.
    static_assert(std::is_same_v<rp::stream::std_::Types::n::Value, std::int32_t>);
    // `RP_`-prefixed names are escaped like the lowercase `rp_` ones: RP_FLATTEN and RP_NOINLINE
    // are object-like macros, so an unescaped name here would macro-expand rather than compile.
    static_assert(
        std::is_same_v<rp::stream::nm::Macros::m::Value, rp::stream::nm::Macros::RP_FLATTEN_>);
    CHECK(rp::stream::nm::Macros::RP_NOINLINE_::kName == "RP_NOINLINE");
    static_assert(rp::stream::nm::MacroEnum::RP_FLATTEN_ ==
                  static_cast<rp::stream::nm::MacroEnum>(0));
    // A package named `rapidproto` keeps its name. Under the roots it lands at
    // `rp::stream::rapidproto`, outside the runtime's `::rapidproto`, so even a schema that names
    // its messages `wire` and `Arena` can't redeclare anything the runtime owns. Only the prefix
    // could, and the CLI refuses that (`cli::namespace_prefix_problem`).
    static_assert(std::is_same_v<rp::stream::rapidproto::wire::x::Value, std::int32_t>);
    static_assert(rp::stream::rapidproto::WireType::A ==
                  static_cast<rp::stream::rapidproto::WireType>(0));
    // A field named `stream` keeps its name: the model roots sit above the package, so `stream` is
    // an ordinary identifier everywhere below them.
    CHECK(rp::stream::nm::UsesStream::stream::kName == "stream");
    // Names the generators don't reserve, because their own identifiers take the `rp_` prefix.
    // These compile only if the proto name survived unescaped.
    static_assert(rp::stream::nm::Freed::Callbacks::kNumber == 1);
    static_assert(rp::stream::nm::Freed::RpFs::kNumber == 2);
    static_assert(rp::stream::nm::Freed::RpT::kNumber == 3);
    static_assert(rp::stream::nm::Freed::RpTag::kNumber == 4);
    SUCCEED("dedup + absolute-binding bindings compiled");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one callback per scalar field
TEST_CASE("streamgen: a generated decoder decodes a wire fixture", "[streamgen]") {
    const std::string bin = read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/scalars.bin");
    REQUIRE_FALSE(bin.empty());

    std::int32_t i32 = 0;
    std::int64_t i64 = 0;
    std::uint32_t u32 = 0;
    std::uint64_t u64 = 0;
    std::int32_t s32 = 0;
    std::int64_t s64 = 0;
    std::uint32_t f32 = 0;
    std::uint64_t f64 = 0;
    std::int32_t sf32 = 0;
    std::int64_t sf64 = 0;
    bool b = false;
    std::string s;
    std::string by;
    float fl = 0;
    double db = 0;

    const rp::stream::p2::Scalars decoder{ByteView(bin)};
    const DecodeStatus status = decoder.decode(
        [&](rp::stream::p2::Scalars::i32, std::int32_t v) { i32 = v; },
        [&](rp::stream::p2::Scalars::i64, std::int64_t v) { i64 = v; },
        [&](rp::stream::p2::Scalars::u32, std::uint32_t v) { u32 = v; },
        [&](rp::stream::p2::Scalars::u64, std::uint64_t v) { u64 = v; },
        [&](rp::stream::p2::Scalars::s32, std::int32_t v) { s32 = v; },
        [&](rp::stream::p2::Scalars::s64, std::int64_t v) { s64 = v; },
        [&](rp::stream::p2::Scalars::f32, std::uint32_t v) { f32 = v; },
        [&](rp::stream::p2::Scalars::f64, std::uint64_t v) { f64 = v; },
        [&](rp::stream::p2::Scalars::sf32, std::int32_t v) { sf32 = v; },
        [&](rp::stream::p2::Scalars::sf64, std::int64_t v) { sf64 = v; },
        [&](rp::stream::p2::Scalars::b, bool v) { b = v; },
        [&](rp::stream::p2::Scalars::s, std::string_view v) { s = std::string(v); },
        [&](rp::stream::p2::Scalars::by, std::string_view v) { by = std::string(v); },
        [&](rp::stream::p2::Scalars::fl, float v) { fl = v; },
        [&](rp::stream::p2::Scalars::db, double v) { db = v; });

    CHECK(status.ok());  // color (enum) and repeated fields are skipped, not errors
    CHECK(i32 == -7);
    CHECK(i64 == 42);
    CHECK(u32 == 300);
    CHECK(u64 == 1000000);
    CHECK(s32 == -5);
    CHECK(s64 == -2);
    CHECK(f32 == 0x01020304U);
    CHECK(f64 == 0x0102030405060708ULL);
    CHECK(sf32 == -2);
    CHECK(sf64 == -3);
    CHECK(b);
    CHECK(s == "hi");
    CHECK(by == std::string("\x00\x01\xff", 3));
    CHECK(fl == Catch::Approx(1.5F));
    CHECK(db == Catch::Approx(-2.25));
}

// The one-byte tag fast path (fields 1..15) must behave as the general path (fields 16 and up)
// does, at the boundary and on malformed input. Scalars spans it: i32 = 1 (fast) and color = 16
// (general).
// NOLINTNEXTLINE(readability-function-cognitive-complexity): four independent buffers in one case
TEST_CASE("streamgen: raw-byte fast path matches the general path across the 15/16 boundary",
          "[streamgen]") {
    // (1) Boundary: a <=15 field (i32, 1-byte tag, fast path) and a >=16 field (color, 2-byte tag,
    //     general path) both decode in one message.
    {
        std::string buf;
        put_tag(buf, 1, 0);
        put_varint(buf, 123);  // i32
        put_tag(buf, 16, 0);
        put_varint(buf, 2);  // color (enum), 2-byte tag 0x80 0x01
        std::int32_t i32 = 0;
        int color = -1;
        const DecodeStatus s = rp::stream::p2::Scalars{ByteView(buf)}.decode(
            [&](rp::stream::p2::Scalars::i32, std::int32_t v) { i32 = v; },
            [&](rp::stream::p2::Scalars::color, ::rp::stream::p2::Color v) {
                color = static_cast<int>(v);
            });
        CHECK(s.ok());
        CHECK(i32 == 123);
        CHECK(color == 2);
    }

    // (2) A known field with the wrong wire type is skipped, for the fast field (i32) and the
    //     general field (color) alike, and never delivered to an unknown-field handler, which gets
    //     non-schema numbers only. The wrong wire type misses the fast switch, and the field arm's
    //     wire-type guard on the general path skips it.
    {
        std::string buf;
        put_tag(buf, 1, 2);  // i32 (fast) as LEN, the wrong wire type
        put_varint(buf, 1);
        buf += "x";
        put_tag(buf, 16, 2);  // color (general) as LEN, the wrong wire type
        put_varint(buf, 1);
        buf += "y";
        std::int32_t i32 = -1;
        int color = -1;
        std::vector<std::uint32_t> unknown;
        const DecodeStatus s = rp::stream::p2::Scalars{ByteView(buf)}.decode(
            [&](rp::stream::p2::Scalars::i32, std::int32_t v) { i32 = v; },
            [&](rp::stream::p2::Scalars::color, ::rp::stream::p2::Color v) {
                color = static_cast<int>(v);
            },
            [&](UnknownField uf) { unknown.push_back(uf.field_number); });
        CHECK(s.ok());
        CHECK(i32 == -1);        // wrong-wire fast field skipped, callback not fired
        CHECK(color == -1);      // wrong-wire general field skipped, callback not fired
        CHECK(unknown.empty());  // neither known field leaked to the unknown handler
    }

    // (3) An invalid tag is rejected the same way in one byte (fast-path range) or two (general):
    //     a reserved wire type (6) never matches a fast case, so both go through the same
    //     validating read_tag_or_end and fail.
    {
        std::string one;
        put_tag(one, 1, 6);  // 1-byte reserved-wire tag
        std::string two;
        put_tag(two, 16, 6);  // 2-byte reserved-wire tag
        const DecodeStatus s1 = rp::stream::p2::Scalars{ByteView(one)}.decode(
            [](rp::stream::p2::Scalars::i32, std::int32_t) {});
        const DecodeStatus s2 = rp::stream::p2::Scalars{ByteView(two)}.decode(
            [](rp::stream::p2::Scalars::i32, std::int32_t) {});
        CHECK_FALSE(s1.ok());
        CHECK_FALSE(s2.ok());
    }

    // (4) A non-minimal (over-long) tag of a low field is valid protobuf: the wire format doesn't
    //     require minimal varints, and the reference parsers accept them. It misses the one-byte
    //     fast path (continuation bit set), takes the general path and decodes as a canonical tag
    //     would, delivering the value to its callback. Field 1 (i32, Varint) as 0x88 0x00 (tag 8,
    //     non-minimal), then value 55.
    {
        std::string buf;
        buf.push_back('\x88');
        buf.push_back('\x00');  // over-long tag: field 1, Varint
        put_varint(buf, 55);
        std::int32_t i32 = -1;
        std::vector<std::uint32_t> unknown;
        const DecodeStatus s = rp::stream::p2::Scalars{ByteView(buf)}.decode(
            [&](rp::stream::p2::Scalars::i32, std::int32_t v) { i32 = v; },
            [&](UnknownField uf) { unknown.push_back(uf.field_number); });
        CHECK(s.ok());
        CHECK(i32 == 55);  // value delivered on the general path
        CHECK(unknown
                  .empty());  // a known field -> delivered to its callback, not surfaced as unknown
    }
}

// A non-minimal (over-long) tag must decode as the canonical one-byte tag does for each fast field
// kind below, including the string, sub-message and oneof members (field numbers up to 15) that
// run the length, recursion and oneof-dispatch logic on the general arm. over2() re-encodes such a
// field's one-byte tag as a 2-byte non-minimal varint.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one independent block per kind
TEST_CASE("streamgen: non-minimal tags decode identically across fast field kinds", "[streamgen]") {
    const auto tg = [](std::uint32_t f, std::uint32_t w) {
        return (static_cast<std::uint64_t>(f) << 3U) | w;
    };
    const auto over2 = [&](std::string& b, std::uint32_t f, std::uint32_t w) {
        const std::uint64_t t = tg(f, w);  // a <=15 field's canonical tag is one byte (< 128)
        b.push_back(static_cast<char>(0x80U | (t & 0x7FU)));
        b.push_back(static_cast<char>(t >> 7U));  // 0x00 for t < 128
    };

    // string s (Scalars field 12, wire LEN): the over-long tag delivers the same value.
    {
        std::string over;
        over2(over, 12, 2);
        put_varint(over, 5);
        over += "hello";
        std::string got_over;
        std::vector<std::uint32_t> unknown;
        const DecodeStatus so = rp::stream::p2::Scalars{ByteView(over)}.decode(
            [&](rp::stream::p2::Scalars::s, std::string_view v) { got_over = std::string(v); },
            [&](UnknownField uf) { unknown.push_back(uf.field_number); });
        std::string canon;
        put_tag(canon, 12, 2);
        put_varint(canon, 5);
        canon += "hello";
        std::string got_canon;
        const DecodeStatus sc = rp::stream::p2::Scalars{ByteView(canon)}.decode(
            [&](rp::stream::p2::Scalars::s, std::string_view v) { got_canon = std::string(v); });
        CHECK(so.ok());
        CHECK(sc.ok());
        CHECK(got_over == got_canon);
        CHECK(got_over == "hello");
        CHECK(unknown.empty());
    }

    // oneof sub-message cn (Container field 4, wire LEN): the general arm runs oneof dispatch and
    // message recursion; the over-long tag hands over the sub-message's decoder with the same
    // nested value.
    {
        std::string nested;  // Nested { x = 42 }
        put_tag(nested, 1, 0);
        put_varint(nested, 42);
        std::string over;
        over2(over, 4, 2);
        put_varint(over, nested.size());
        over += nested;
        std::int32_t cn_x = 0;
        const DecodeStatus s = rp::stream::p2::Container{ByteView(over)}.decode(
            [&](rp::stream::p2::Container::cn,
                rp::stream::p2::Container::Nested v) -> DecodeStatus {
                return v.decode(
                    [&](rp::stream::p2::Container::Nested::x, std::int32_t xv) { cn_x = xv; });
            });
        CHECK(s.ok());
        CHECK(cn_x == 42);  // the over-long oneof sub-message tag, decoded through its decoder
    }

    // repeated sub-message items (Container field 5, wire LEN): an over-long element tag fires the
    // element callback with the same value as a canonical one, both in a single decode.
    {
        const auto nested = [&](std::int32_t x) {
            std::string n;
            put_tag(n, 1, 0);
            put_varint(n, static_cast<std::uint64_t>(x));
            return n;
        };
        const std::string n1 = nested(7);
        const std::string n2 = nested(8);
        std::string buf;
        over2(buf, 5, 2);  // over-long element tag
        put_varint(buf, n1.size());
        buf += n1;
        put_tag(buf, 5, 2);  // canonical element tag
        put_varint(buf, n2.size());
        buf += n2;
        std::vector<std::int32_t> xs;
        const DecodeStatus s = rp::stream::p2::Container{ByteView(buf)}.decode(
            [&](rp::stream::p2::Container::items,
                rp::stream::p2::Container::Nested v) -> DecodeStatus {
                std::int32_t x = 0;
                const DecodeStatus sub = v.decode(
                    [&](rp::stream::p2::Container::Nested::x, std::int32_t xv) { x = xv; });
                xs.push_back(x);
                return sub;
            });
        CHECK(s.ok());
        REQUIRE(xs.size() == 2);  // over-long and canonical element tags both fire the callback
        CHECK(xs[0] == 7);
        CHECK(xs[1] == 8);
    }

    // fixed32 f32 and fixed64 f64 (Scalars fields 7 and 8, wire I32 and I64).
    {
        std::string buf;
        over2(buf, 7, 5);
        put_le(buf, 0x01020304U, 4);
        over2(buf, 8, 1);
        put_le(buf, 0x0102030405060708ULL, 8);
        std::uint32_t f32 = 0;
        std::uint64_t f64 = 0;
        const DecodeStatus s = rp::stream::p2::Scalars{ByteView(buf)}.decode(
            [&](rp::stream::p2::Scalars::f32, std::uint32_t v) { f32 = v; },
            [&](rp::stream::p2::Scalars::f64, std::uint64_t v) { f64 = v; });
        CHECK(s.ok());
        CHECK(f32 == 0x01020304U);
        CHECK(f64 == 0x0102030405060708ULL);
    }

    // repeated packable nums (p3 field 6): an over-long element tag (Varint) and an over-long
    // packed run (LEN).
    {
        std::string buf;
        over2(buf, 6, 0);
        put_varint(buf, 4);
        over2(buf, 6, 2);
        put_varint(buf, 2);  // length
        put_varint(buf, 5);
        put_varint(buf, 6);
        std::vector<std::int32_t> nums;
        const DecodeStatus s = rp::stream::p3::Msg{ByteView(buf)}.decode(
            [&](rp::stream::p3::Msg::nums, std::int32_t v) { nums.push_back(v); });
        CHECK(s.ok());
        CHECK(nums == std::vector<std::int32_t>{4, 5, 6});
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one callback per field
TEST_CASE("streamgen: a generated decoder decodes enum, sub-message, and oneof fields",
          "[streamgen]") {
    const std::string bin = read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/msg.bin");
    REQUIRE_FALSE(bin.empty());

    std::int32_t implicit_i = 0;
    std::int32_t a = 0;
    std::int32_t self_implicit = 0;
    rp::stream::p3::State state = rp::stream::p3::State::UNKNOWN;
    bool saw_self = false;
    std::vector<std::int32_t> nums;             // repeated int32 (packed on the wire)
    std::vector<std::int32_t> unpacked;         // repeated int32 [packed=false] (expanded)
    std::vector<rp::stream::p3::State> states;  // repeated enum (packed)
    std::vector<std::pair<std::string, std::int32_t>> counts;  // map<string,int32>, per entry

    const rp::stream::p3::Msg msg{ByteView(bin)};
    const DecodeStatus status = msg.decode(
        [&](rp::stream::p3::Msg::implicit_i, std::int32_t v) { implicit_i = v; },
        [&](rp::stream::p3::Msg::state, rp::stream::p3::State v) { state = v; },  // open enum value
        [&](rp::stream::p3::Msg::self,
            rp::stream::p3::Msg sub) -> DecodeStatus {  // its decoder, read recursively
            saw_self = true;
            return sub.decode(
                [&](rp::stream::p3::Msg::implicit_i, std::int32_t v) { self_implicit = v; });
        },
        [&](rp::stream::p3::Msg::nums, std::int32_t v) { nums.push_back(v); },  // fires per element
        [&](rp::stream::p3::Msg::unpacked, std::int32_t v) {
            unpacked.push_back(v);
        },  // expanded, per element
        [&](rp::stream::p3::Msg::states, rp::stream::p3::State v) { states.push_back(v); },
        [&](rp::stream::p3::Msg::counts, std::string_view k,
            std::int32_t v) {  // map entry: (Tag, Key, Value)
            counts.emplace_back(std::string(k), v);
        },
        [&](rp::stream::p3::Msg::a, std::int32_t v) { a = v; });

    CHECK(status.ok());
    CHECK(implicit_i == 10);
    CHECK(state == rp::stream::p3::State::ON);
    CHECK(a == 7);  // the oneof member that is set
    CHECK(saw_self);
    CHECK(self_implicit == 99);  // nested message decoded through its decoder
    CHECK(nums == std::vector<std::int32_t>{1, 2, 3});   // packed scalar -> per element
    CHECK(unpacked == std::vector<std::int32_t>{4, 5});  // expanded scalar -> per element
    CHECK(states == std::vector<rp::stream::p3::State>{rp::stream::p3::State::ON,
                                                       rp::stream::p3::State::UNKNOWN});
    CHECK(counts == std::vector<std::pair<std::string, std::int32_t>>{{"x", 1}, {"y", 2}});
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one callback per map field
TEST_CASE("streamgen: a generated decoder decodes message-value and enum-value maps",
          "[streamgen]") {
    const std::string bin = read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/container.bin");
    REQUIRE_FALSE(bin.empty());

    std::vector<std::pair<std::string, std::int32_t>> by_name;  // map<string, Nested> -> (key, x)
    std::vector<std::pair<std::int32_t, rp::stream::p2::Color>> by_id;  // map<int32, Color>
    DecodeStatus nested_status = DecodeStatus::success();

    const rp::stream::p2::Container container{ByteView(bin)};
    const DecodeStatus status = container.decode(
        // Message-value map: the value arrives as a Nested decoder, read recursively.
        [&](rp::stream::p2::Container::by_name, std::string_view k,
            rp::stream::p2::Container::Nested v) -> DecodeStatus {
            std::int32_t x = 0;
            const DecodeStatus sub =
                v.decode([&](rp::stream::p2::Container::Nested::x, std::int32_t xv) { x = xv; });
            if (!sub.ok()) {
                nested_status = sub;
            }
            by_name.emplace_back(std::string(k), x);
            return DecodeStatus::success();
        },
        // Enum-value map: open enum, COLOR_NEG is a negative (10-byte) varint on the wire.
        [&](rp::stream::p2::Container::by_id, std::int32_t k, rp::stream::p2::Color v) {
            by_id.emplace_back(k, v);
        });

    CHECK(status.ok());
    CHECK(nested_status.ok());
    CHECK(by_name ==
          std::vector<std::pair<std::string, std::int32_t>>{{"alpha", 11}, {"beta", 22}});
    CHECK(by_id == std::vector<std::pair<std::int32_t, rp::stream::p2::Color>>{
                       {1, rp::stream::p2::Color::RED}, {2, rp::stream::p2::Color::NEG}});
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one callback per field
TEST_CASE("streamgen: a generated decoder decodes packed-repeated and group fields",
          "[streamgen]") {
    const std::string bin = read_file(std::string(RAPIDPROTO_WIRE_FIXTURE_DIR) + "/all_wire.bin");
    REQUIRE_FALSE(bin.empty());

    std::int64_t zz = 0;
    std::uint32_t fx = 0;
    std::string s;
    std::int64_t nested_zz = 0;  // nested AllWire.zz is sint64
    std::int32_t group_a = 0;
    std::int32_t oi = 0;
    std::vector<std::int32_t> packed;
    bool saw_group = false;

    const ::rp::stream::wire::AllWire all{ByteView(bin)};
    const DecodeStatus status = all.decode(
        [&](::rp::stream::wire::AllWire::zz, std::int64_t v) { zz = v; },  // sint64 (zigzag)
        [&](::rp::stream::wire::AllWire::fx, std::uint32_t v) { fx = v; },
        [&](::rp::stream::wire::AllWire::s, std::string_view v) { s = std::string(v); },
        [&](::rp::stream::wire::AllWire::nested, ::rp::stream::wire::AllWire sub) -> DecodeStatus {
            return sub.decode(
                [&](::rp::stream::wire::AllWire::zz, std::int64_t v) { nested_zz = v; });
        },
        [&](::rp::stream::wire::AllWire::packed, std::int32_t v) {
            packed.push_back(v);
        },  // packed repeated
        [&](::rp::stream::wire::AllWire::g,
            ::rp::stream::wire::AllWire::G grp) -> DecodeStatus {  // the group's decoder
            saw_group = true;
            return grp.decode(
                [&](::rp::stream::wire::AllWire::G::a, std::int32_t v) { group_a = v; });
        },
        [&](::rp::stream::wire::AllWire::oi, std::int32_t v) { oi = v; });

    CHECK(status.ok());
    CHECK(zz == -1234567890123);
    CHECK(fx == 305419896);
    CHECK(s == "wire");
    CHECK(nested_zz == 7);                                   // recursed sub-message
    CHECK(packed == std::vector<std::int32_t>{10, 20, 30});  // packed repeated -> per element
    CHECK(saw_group);
    CHECK(group_a == 99);  // recursed group body
    CHECK(oi == 5);
}

TEST_CASE("streamgen: a long sibling dependency chain is emitted in dependency order",
          "[streamgen]") {
    // The twin of test_arenagen.cpp's long-chain test: each M(k) holds a field of M(k-1).Inner, so
    // naming the nested type needs M(k-1)'s definition first. The chain is one long must-precede
    // path, unbounded in a protoc-valid schema; `ordered_siblings` walks it iteratively through
    // `topo_order_siblings`, and this pins the order on a long one.
    constexpr int kChainLen = 300;
    std::string schema = "syntax = \"proto3\";\npackage chain;\n";
    for (int i = kChainLen; i >= 2; --i) {
        schema += "message M" + std::to_string(i) + " { M" + std::to_string(i - 1) +
                  ".Inner f = 1; message Inner { int32 v = 1; } }\n";
    }
    schema += "message M1 { message Inner { int32 v = 1; } }\n";
    const test::TempDir dir("streamgen_chain");
    dir.write("chain.proto", schema);

    const std::string header = generate_at(dir.path("chain.proto"), dir.root());
    // Dependencies force the definition order M1 < M2 < ... against the reversed declaration
    // order. The trailing " {" keeps "struct M1" from matching M19 and the like.
    std::size_t previous = header.find("struct M1 {");
    REQUIRE(previous != std::string::npos);
    for (int i = 2; i <= kChainLen; ++i) {
        const std::size_t at = header.find("struct M" + std::to_string(i) + " {");
        INFO("struct M" << i);
        REQUIRE(at != std::string::npos);
        CHECK(previous < at);
        previous = at;
    }
}

TEST_CASE("streamgen: rp_bytes() exposes the exact undecoded span", "[streamgen]") {
    // Streaming the outer message and arena-decoding a chosen sub-message needs the sub-message's
    // decoder to expose its field bytes alone: a length-delimited payload without its length
    // prefix, a group or DELIMITED body without its SGROUP and EGROUP tags, since the arena
    // decoder's decode() takes a plain field sequence. examples/consumer runs the whole handoff;
    // this pins the span.
    std::string sub;
    put_tag(sub, 1, 0);  // child.implicit_scalar = 42
    put_varint(sub, 42);

    std::string len_buf;  // child (field 3): LEN framing
    put_tag(len_buf, 3, 2);
    put_varint(len_buf, sub.size());
    len_buf += sub;

    std::string group_buf;  // delim (field 6): SGROUP body EGROUP framing
    put_tag(group_buf, 6, 3);
    group_buf += sub;
    put_tag(group_buf, 6, 4);

    rapidproto::ByteView len_span;
    rapidproto::ByteView group_span;
    REQUIRE(rp::stream::ed23::M{rapidproto::ByteView(len_buf)}
                .decode([&](rp::stream::ed23::M::child, rp::stream::ed23::M inner) {
                    len_span = inner.rp_bytes();
                })
                .ok());
    REQUIRE(rp::stream::ed23::M{rapidproto::ByteView(group_buf)}
                .decode([&](rp::stream::ed23::M::delim, rp::stream::ed23::M inner) {
                    group_span = inner.rp_bytes();
                })
                .ok());
    CHECK(len_span == rapidproto::ByteView(sub));    // payload only, no length prefix
    CHECK(group_span == rapidproto::ByteView(sub));  // body only, framing excluded
    // Pointer identity: the span borrows from the input buffer rather than matching a copy.
    CHECK(len_span.data() == len_buf.data() + 2);      // after the 1-byte tag + 1-byte length
    CHECK(group_span.data() == group_buf.data() + 1);  // after the 1-byte SGROUP tag
    // The root decoder's span is the whole input.
    CHECK(rp::stream::ed23::M{rapidproto::ByteView(len_buf)}.rp_bytes() ==
          rapidproto::ByteView(len_buf));
}
