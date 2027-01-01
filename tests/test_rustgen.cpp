// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// Rust generator tests: checks on the emitted text, the corpus goldens that rust/rustgen-golden
// compiles, and the rapidproto-build request frame.

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <catch_amalgamated.hpp>

#include "arena_modes_profile.hpp"
#include "parse_helpers.hpp"
#include "rapidproto/arenagen/layout.hpp"  // plan_layouts / LayoutOptions / LayoutSet
#include "rapidproto/arenagen/modes.hpp"   // FieldModesSpec / FieldMode / resolve_field_modes
#include "rapidproto/ast.hpp"
#include "rapidproto/cli/driver.hpp"  // resolve_and_analyze, for a schema's whole import closure
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/rustgen/frame.hpp"
#include "rapidproto/rustgen/generator.hpp"
#include "rapidproto/rustgen/names.hpp"     // escape_rust_ident for the golden crate's module names
#include "rapidproto/rustgen/pipeline.hpp"  // generate_rust: the shared post-analysis tail

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

// Parses and analyzes a single self-contained schema in memory, so FQNs are computed and field
// types resolved (the generator keys its name table by FQN). No imports, so a one-file
// ResolvedFileSet is enough. The callers feed it to generate_common or generate_stream.
FileNode analyzed(std::string src) {
    FileNode file = test::parse_file_ok(std::move(src));
    file.filename = "t.proto";
    ResolvedFileSet set;
    set.file_index["t.proto"] = set.files.size();
    set.files.push_back(std::move(file));
    auto result = analyze(set);
    REQUIRE(result.is_ok());
    return std::move(set.files.back());
}

std::string gen(std::string src) {
    const FileNode file = analyzed(std::move(src));
    return rustgen::generate_common({&file});
}

// Generates the stream module tree (no layouts: the streaming decoder builds no message).
std::string gen_stream(std::string src) {
    const FileNode file = analyzed(std::move(src));
    return rustgen::generate_stream({&file});
}

// Generates the arena module tree. Keeps the ResolvedFileSet and SymbolTable alive so the shared
// storage-layout planner (plan_layouts) sees the same FieldNode pointers the generator walks.
std::string gen_arena(std::string src) {
    ResolvedFileSet set;
    set.file_index["t.proto"] = set.files.size();
    FileNode file = test::parse_file_ok(std::move(src));
    file.filename = "t.proto";
    set.files.push_back(std::move(file));
    auto symbols = analyze(set);
    REQUIRE(symbols.is_ok());
    const auto layouts = arenagen::plan_layouts(set, symbols.value());
    return rustgen::generate_arena({&set.files.back()}, layouts);
}

// Generates the arena module tree under a resolved decode profile. Keeps the ResolvedFileSet alive
// so the FieldNode pointers the resolver keys by are the same ones the generator walks.
std::string gen_arena_modes(std::string src, const arenagen::FieldModesSpec& spec) {
    ResolvedFileSet set;
    set.file_index["t.proto"] = set.files.size();
    FileNode file = test::parse_file_ok(std::move(src));
    file.filename = "t.proto";
    set.files.push_back(std::move(file));
    auto symbols = analyze(set);
    REQUIRE(symbols.is_ok());
    auto modes = arenagen::resolve_field_modes(spec, set, symbols.value());
    REQUIRE(modes.is_ok());
    arenagen::LayoutOptions options;
    options.modes = &modes.value();
    const auto layouts = arenagen::plan_layouts(set, symbols.value(), options);
    return rustgen::generate_arena({&set.files.back()}, layouts, modes.value());
}

bool has(const std::string& haystack, std::string_view needle) {
    return haystack.find(needle) != std::string::npos;
}

// How many (non-overlapping) times `needle` occurs, to show a `pub mod` or type name isn't emitted
// twice (a duplicate doesn't compile in Rust: E0428).
std::size_t count(const std::string& haystack, std::string_view needle) {
    std::size_t n = 0;
    for (std::size_t at = haystack.find(needle); at != std::string::npos;
         at = haystack.find(needle, at + needle.size())) {
        ++n;
    }
    return n;
}

bool starts_with(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
}

std::string_view trim_indent(std::string_view line) {
    const std::size_t start = line.find_first_not_of(' ');
    return start == std::string_view::npos ? std::string_view{} : line.substr(start);
}

// Whether `item`, an unindented line in the top-level module `tree`, declares a generated item,
// which needs a doc comment. Schema items don't need one until `.proto` comments reach generated
// code: arena message structs and their accessors, enum constants, and the variants named after
// enum values or oneof members. Re-exports don't either, since rustdoc shows them with the docs of
// their target.
bool is_generated_item(std::string_view tree, std::string_view item) {
    if (starts_with(item, "pub use ")) {
        return false;
    }
    if (starts_with(item, "pub fn ") && tree == "arena") {
        return starts_with(item, "pub fn decode(") ||
               starts_with(item, "pub fn has_unknown_fields(");
    }
    if (starts_with(item, "pub struct ")) {
        return tree != "arena";
    }
    if (starts_with(item, "pub const ")) {
        return tree != "common";
    }
    return starts_with(item, "pub ") || starts_with(item, "macro_rules! ") ||
           starts_with(item, "const WANT_") || starts_with(item, "fn on_") ||
           (tree == "common" && item == "Unknown(i32),");
}

// The generated items in `rust` without a doc comment, as unindented lines. Attributes may sit
// between a doc and its item. `#[doc(hidden)]` excuses an item, except a macro, which its
// `#[doc(inline)]` re-export shows.
std::vector<std::string> undocumented_items(const std::string& rust) {
    std::vector<std::string_view> lines;
    for (std::size_t at = 0; at < rust.size();) {
        const std::size_t end = std::min(rust.find('\n', at), rust.size());
        lines.push_back(std::string_view(rust).substr(at, end - at));
        at = end + 1;
    }
    std::vector<std::string> missing;
    std::string_view tree;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (starts_with(lines[i], "pub mod ")) {
            tree = lines[i].substr(8, lines[i].find(' ', 8) - 8);
        }
        const std::string_view item = trim_indent(lines[i]);
        if (!is_generated_item(tree, item)) {
            continue;
        }
        std::size_t above = i;
        bool hidden = false;
        while (above > 0 && starts_with(trim_indent(lines[above - 1]), "#[")) {
            hidden = hidden || trim_indent(lines[above - 1]) == "#[doc(hidden)]";
            --above;
        }
        const bool documented = above > 0 && starts_with(trim_indent(lines[above - 1]), "///");
        if (!documented && (!hidden || starts_with(item, "macro_rules! "))) {
            missing.emplace_back(item);
        }
    }
    return missing;
}

bool regenerating() {
    return std::getenv("RAPIDPROTO_REGEN_GOLDEN") != nullptr;
}

// Reads a whole file; the test fails if it doesn't open.
std::string read_file(const std::string& path) {
    const std::ifstream in(path, std::ios::binary);
    INFO("cannot open " << path);
    REQUIRE(in.good());
    std::ostringstream buf;
    buf << in.rdbuf();
    return buf.str();
}

// Every generated item in `body`, the generated file at `path`, has a doc comment.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): file path then its emitted body
void check_docs(const std::string& path, const std::string& body) {
    const std::vector<std::string> missing = undocumented_items(body);
    std::string list;
    for (const std::string& item : missing) {
        list += "\n  " + item;
    }
    INFO("generated items without docs in " << path << ":" << list);
    CHECK(missing.empty());
}

// Compares the committed generated file at `path` with `body` (the emitted .rs), or rewrites it
// under RAPIDPROTO_REGEN_GOLDEN, which tests/regen_goldens.sh sets when it runs this binary.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): file path then its emitted body
void check_generated(const std::string& path, const std::string& body) {
    check_docs(path, body);
    if (regenerating()) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        REQUIRE(out.good());
        out << body;
        SUCCEED();
        return;
    }
    INFO("golden " << path << " differs; regenerate with tests/regen_goldens.sh");
    CHECK(read_file(path) == body);
}

// One golden of the rustgen-golden crate, by stem.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): golden name then its emitted body
void check_golden(const std::string& name, const std::string& body) {
    check_generated(std::string(RAPIDPROTO_RUSTGEN_GOLDEN_DIR) + "/" + name + ".rs", body);
}

// Every `.proto` under the corpus, corpus-relative and sorted. Each is a golden: its whole import
// closure emits as one file, so a schema with imports (`usewkt`, `imports/main`, `nsedge/xpkg`,
// ...) is covered too. The list comes from disk, so a new corpus file is picked up without an edit
// here.
std::vector<std::string> corpus_schemas() {
    const std::filesystem::path root = RAPIDPROTO_CORPUS_DIR;
    std::vector<std::string> rels;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().extension() == ".proto") {
            rels.push_back(std::filesystem::relative(entry.path(), root).generic_string());
        }
    }
    std::sort(rels.begin(), rels.end());
    return rels;
}

// The basename stem of a corpus-relative proto path ("nsedge/stdpkg.proto" -> "stdpkg"). It names
// the golden file and the crate module; the golden test checks the stems are distinct across
// subdirectories.
std::string golden_stem(std::string_view rel) {
    return std::filesystem::path(rel).stem().string();
}

// Generates the `.rs` for a schema's whole import closure through `rustgen::generate_rust`, the
// post-analysis tail rapidproto-build's native and wasm generators both run, so the goldens match
// what a build writes: resolve and analyze from disk (pulling in imports and well-known types),
// then plan layouts and emit one file over the whole set. The include path is the schema's own
// directory.
std::string gen_file(const std::string& path, const rustgen::RustOptions& options) {
    cli::Options opts;
    opts.config.include_paths = {std::filesystem::path(path).parent_path().string()};
    const auto resolved = cli::resolve_and_analyze({path}, opts.config);
    REQUIRE(resolved.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    const auto& analyzed_set = resolved.value();
    return rustgen::generate_rust(analyzed_set.first, analyzed_set.second, {}, options);
}

std::string gen_corpus(std::string_view rel, const rustgen::RustOptions& options = {}) {
    return gen_file(std::string(RAPIDPROTO_CORPUS_DIR) + "/" + std::string(rel), options);
}

// Where a golden is included: its module in the golden crate's lib.rs, named after its stem
// (escaped for Rust, so a keyword stem like `pub` becomes `r#pub`).
std::string golden_module(const std::string& stem) {
    return "crate::" + rustgen::escape_rust_ident(stem);
}

// Generates a corpus schema under a resolved decode profile (drop, raw, unknown), for the golden
// `stem`. A profile is a generation option over the same schema, so this reuses the corpus rather
// than a profile-specific proto.
std::string gen_corpus_modes(std::string_view rel, const arenagen::FieldModesSpec& spec,
                             std::string_view stem) {
    const std::string path = std::string(RAPIDPROTO_CORPUS_DIR) + "/" + std::string(rel);
    cli::Options opts;
    opts.config.include_paths = {std::filesystem::path(path).parent_path().string()};
    const auto resolved = cli::resolve_and_analyze({path}, opts.config);
    REQUIRE(resolved.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    const auto& analyzed_set = resolved.value();
    auto modes = arenagen::resolve_field_modes(spec, analyzed_set.first, analyzed_set.second);
    REQUIRE(modes.is_ok());
    // Arena only (a profile changes arena storage), with the `Serialize` impls every golden has.
    return rustgen::generate_rust(
        analyzed_set.first, analyzed_set.second, modes.value(),
        rustgen::RustOptions{/*arena=*/true, /*stream=*/false,
                             /*module_path=*/golden_module(std::string(stem)), /*serde=*/true});
}

// The profile golden: proto3 under a drop, raw and unknown profile, compiled by the golden crate
// and decode-tested (tests/decode.rs). The test and the regen share the stem and profile here.
constexpr std::string_view kModesGoldenStem = "proto3_modes";
arenagen::FieldModesSpec modes_golden_spec() {
    arenagen::FieldModesSpec spec;
    spec.entries.push_back({arenagen::FieldMode::Drop, "p3.Msg.name", {}});
    spec.entries.push_back({arenagen::FieldMode::Drop, "p3.Msg.flags", {}});
    spec.entries.push_back({arenagen::FieldMode::Drop, "p3.Msg.blobs", {}});
    spec.entries.push_back({arenagen::FieldMode::Raw, "p3.Msg.self", {}});
    spec.unknowns.push_back({"p3.Msg", {}});
    return spec;
}

// A second profile golden, over the proto2 `arena_modes` schema with the selection of the C++
// arena_modes golden's `lean` profile (tests/arena_modes_profile.hpp): drop debug, extra and
// old_ids, keep the Blob type raw (blob, blobs, req_blob), and keep the group field fm.Holder.grp
// raw. The raw group gives the Rust decoder a compiled raw-group round trip (tests/decode.rs), the
// one group-decode path no plain golden reaches, matching C++ `test_arena_decode` "raw fields hold
// their exact payloads".
constexpr std::string_view kArenaModesLeanGoldenStem = "arena_modes_lean";

// Unknown-tracked goldens: `has_unknown_fields()` is only emitted under unknown-field tracking, so
// these carry the one Rust decode round trip for (a) an inlined sub-message's own unknown mask,
// kept separate from its parent's (au.Holder and its inlined au.Flag wrapper), and (b) a MessageSet
// payload read as unknown content (ms.Outer.Container). Both reuse corpus schemas. au.Clash has a
// field named `has_unknown_fields`, which moves Debug's flag entry to `has_unknown_fields_`.
constexpr std::string_view kArenaUnknownTrackedGoldenStem = "arena_unknown_tracked";
arenagen::FieldModesSpec arena_unknown_tracked_spec() {
    arenagen::FieldModesSpec spec;
    spec.unknowns.push_back({"au.Holder", {}});
    spec.unknowns.push_back({"au.Flag", {}});
    spec.unknowns.push_back({"au.Clash", {}});
    return spec;
}
constexpr std::string_view kMessageSetUnknownGoldenStem = "messageset_unknown";
arenagen::FieldModesSpec messageset_unknown_spec() {
    arenagen::FieldModesSpec spec;
    spec.unknowns.push_back({"ms.Outer.Container", {}});
    return spec;
}

// The benchmark schema under the drop profile of the arena benches' `records sparse (dropped)`
// scenario, read from the same file the C++ arena bench generates from.
constexpr std::string_view kBenchRecordsSparseGoldenStem = "bench_records_sparse";
arenagen::FieldModesSpec bench_records_sparse_spec() {
    const std::string path = std::string(RAPIDPROTO_CORPUS_DIR) + "/../bench/records_sparse.modes";
    arenagen::FieldModesSpec spec;
    REQUIRE(arenagen::parse_modes_file(read_file(path), SourceId{}, spec).is_ok());
    return spec;
}

// Analyzes several in-memory schemas as one set and emits them together, for cross-package edge
// cases the on-disk corpus doesn't cover. The schemas need not import one another, since the merged
// module tree is built from their packages alone, so this tests the package trie directly.
std::string gen_multi(std::vector<std::string> srcs) {
    ResolvedFileSet set;
    for (std::size_t i = 0; i < srcs.size(); ++i) {
        FileNode file = test::parse_file_ok(std::move(srcs[i]));
        file.filename = "f" + std::to_string(i) + ".proto";
        set.file_index[file.filename] = set.files.size();
        set.files.push_back(std::move(file));
    }
    auto result = analyze(set);
    REQUIRE(result.is_ok());
    const auto layouts = arenagen::plan_layouts(set, result.value());
    std::vector<const FileNode*> files;
    files.reserve(set.files.size());
    for (const FileNode& file : set.files) {
        files.push_back(&file);
    }
    return rustgen::generate_file(files, layouts);
}

}  // namespace

TEST_CASE("rustgen arena: a field number protoc rejects generates without undefined behavior") {
    // protoc rejects 4294967295, and the schema reader, which leaves the range to protoc, wraps it
    // to -1. The Rust that comes out doesn't compile, but computing its tag key must not shift a
    // negative number; the sanitizer build catches that.
    const std::string out = gen_arena(R"(syntax = "proto3"; message M { int32 a = 4294967295; })");
    CHECK(out.find("-8u32 =>") != std::string::npos);  // (-1 << 3) | Varint, done unsigned
}

TEST_CASE("rustgen common: an alias variant links classify through self:: without r#") {
    // `enum type` becomes `r#type`, which rustdoc reads as a fragment; a bare `true::classify`
    // doesn't resolve.
    const std::string out = gen(R"(
        syntax = "proto3";
        enum type { option allow_alias = true; A = 0; B = 0; }
        enum true { option allow_alias = true; C = 0; D = 0; }
    )");
    CHECK(out.find("[`classify`](self::type::classify) returns `A`") != std::string::npos);
    CHECK(out.find("[`classify`](self::true::classify) returns `C`") != std::string::npos);
    CHECK(out.find("r#type::classify") == std::string::npos);
}

TEST_CASE("rustgen common: strippable enum strips the prefix and builds the classify enum") {
    // Every value carries the `COLOR_` prefix, so it is stripped from the consts.
    const std::string out = gen(R"(syntax = "proto3"; package m.n;
        enum Color { COLOR_UNKNOWN = 0; COLOR_RED = 1; COLOR_GREEN = 2; })");

    CHECK(has(out, "pub mod common {"));
    CHECK(has(out, "pub mod m {"));
    CHECK(has(out, "pub mod n {"));
    CHECK(has(out, "pub struct Color(pub i32);"));
    CHECK(has(out, "pub const UNKNOWN: Color = Color(0);"));
    CHECK(has(out, "pub const RED: Color = Color(1);"));
    CHECK(has(out, "pub const GREEN: Color = Color(2);"));

    CHECK(has(out, "pub fn classify(self) -> ColorClass {"));
    CHECK(has(out, "1 => ColorClass::Red,"));
    CHECK(has(out, "2 => ColorClass::Green,"));
    CHECK(has(out, "rp_other => ColorClass::Unknown(rp_other),"));

    // Closed: `Unknown(i32)` already covers every number the schema does not name.
    CHECK_FALSE(has(out, "#[non_exhaustive]"));
    CHECK(has(out, "pub enum ColorClass {"));
    CHECK(has(out, "Unknown(i32),"));
    // COLOR_UNKNOWN strips to UNKNOWN; its PascalCase variant `Unknown` collides with the reserved
    // `Unknown(i32)`, so it is deduped to `Unknown_`.
    CHECK(has(out, "Unknown_,"));
    CHECK(has(out, "0 => ColorClass::Unknown_,"));
}

TEST_CASE("rustgen common: a value missing the prefix disables stripping for the whole enum") {
    // `RED` lacks the `E_` prefix, so no value is stripped (all or nothing). No package, no module.
    const std::string out = gen(R"(syntax = "proto3";
        enum E { E_UNKNOWN = 0; RED = 1; })");

    CHECK(has(out, "pub mod common {"));
    CHECK_FALSE(
        has(out, "pub mod m"));  // no package => only the `common` root, no package submodule
    CHECK(has(out, "pub const E_UNKNOWN: E = E(0);"));
    CHECK(has(out, "pub const RED: E = E(1);"));
    CHECK(has(out, "EUnknown,"));  // PascalCase("E_UNKNOWN")
    CHECK(has(out, "Red,"));
}

TEST_CASE("rustgen common: Rust keywords in value names are raw-escaped") {
    // `type` is a Rust keyword; `none` is not. Not strippable (no `E_` prefix), so names are kept.
    const std::string out = gen(R"(syntax = "proto3";
        enum E { none = 0; type = 1; })");

    CHECK(has(out, "pub const none: E = E(0);"));
    CHECK(has(out, "pub const r#type: E = E(1);"));  // keyword const escaped with r#
    CHECK(has(out, "Type,"));                        // PascalCase variant is not a keyword
    CHECK(has(out, "None,"));
}

TEST_CASE("rustgen common: a value named `classify` yields to the method") {
    // Associated consts and methods share the `impl`'s value namespace.
    const std::string out = gen(R"(syntax = "proto3"; enum E { classify = 0; })");
    CHECK(has(out, "pub const classify_: E = E(0);"));
    CHECK(has(out, "pub fn classify(self) -> EClass {"));
}

TEST_CASE("rustgen common: a schema type named like a primitive gains a `_`") {
    // The newtype of an `enum i32` would otherwise wrap itself (`struct i32(pub i32)`).
    const std::string out = gen(R"(syntax = "proto3"; enum i32 { I32_ZERO = 0; })");
    CHECK(has(out, "pub struct i32_(pub i32);"));
    CHECK(has(out, "pub enum i32_Class {"));
}

TEST_CASE("rustgen common: alias values collapse to one match arm") {
    // Two names for number 0 (parse-level; duplicate match arms would not compile).
    const std::string out = gen(R"(syntax = "proto3";
        enum E { A = 0; B = 0; C = 1; })");

    CHECK(has(out, "pub const A: E = E(0);"));
    CHECK(has(out, "pub const B: E = E(0);"));
    CHECK(has(out, "0 => EClass::A,"));
    CHECK_FALSE(has(out, "0 => EClass::B,"));  // the second alias for 0 is skipped
    CHECK(has(out, "1 => EClass::C,"));
}

TEST_CASE("rustgen common: underscore/digit-head value names yield valid variants") {
    // protoc accepts these; `to_pascal_case` would otherwise emit an empty or digit-leading variant
    // (invalid Rust). Not strippable (no `E_` prefix on every value).
    const std::string out = gen(R"(syntax = "proto3";
        enum E { NORMAL = 0; _ = 1; _2D = 2; })");

    // consts keep the underscore forms (valid identifiers).
    CHECK(has(out, "pub const _x: E = E(1);"));  // escape_rust_ident("_") -> "_x"
    CHECK(has(out, "pub const _2D: E = E(2);"));
    // variants get a `V` head where PascalCase left an empty/digit-leading name.
    CHECK(has(out, "pub enum EClass {"));
    CHECK(has(out, "V,"));    // from value `_`
    CHECK(has(out, "V2d,"));  // from value `_2D`
    CHECK(has(out, "1 => EClass::V,"));
    CHECK(has(out, "2 => EClass::V2d,"));
}

TEST_CASE("rustgen common: empty file emits nothing") {
    CHECK(gen(R"(syntax = "proto3"; package x;)").find("pub struct") == std::string::npos);
}

TEST_CASE("rustgen arena: message struct with scalar/string/bytes/enum accessors") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package m.n;
        enum Color { COLOR_UNSPECIFIED = 0; COLOR_RED = 1; }
        message Rec {
          int64 key = 1;
          string name = 2;
          bytes blob = 3;
          bool active = 4;
          Color color = 5;
          optional int32 maybe = 6;
          repeated int32 nums = 7;
        })");

    CHECK(has(out, "pub mod arena {"));
    CHECK(has(out, "pub mod m {"));
    CHECK(has(out, "pub mod n {"));
    CHECK(has(out, "pub struct Rec<'a> {"));
    // Rec borrows the input (string, bytes, repeated), so the struct uses `'a` through a field and
    // carries no PhantomData.
    CHECK(has(out, "name: ::rapidproto::ProtoStr<'a>,"));
    CHECK(!has(out, "_marker"));
    CHECK(has(out, "impl<'a> Rec<'a> {"));

    CHECK(has(out, "pub fn key(&self) -> i64 {"));  // proto3 singular -> bare
    CHECK(has(out, "pub fn name(&self) -> ::rapidproto::ProtoStr<'a> {"));
    CHECK(has(out, "pub fn blob(&self) -> ::rapidproto::ProtoBytes<'a> {"));
    CHECK(has(out, "pub fn active(&self) -> bool {"));
    CHECK(has(out,
              "pub fn maybe(&self) -> ::core::option::Option<i32> {"));  // `optional` -> explicit
    // enum-typed field references the common tree.
    CHECK(has(out, "pub fn color(&self) -> crate::common::m::n::Color {"));
    CHECK(has(out, "pub fn nums(&self) -> &'a [i32] {"));  // repeated scalar -> borrowed slice

    CHECK(has(out,
              "pub fn decode(input: &'a [u8], arena: &'a ::rapidproto::Arena<'a>) -> "
              "::core::result::Result<&'a Rec<'a>, ::rapidproto::DecodeError> {"));
}

TEST_CASE("rustgen arena: proto2 required/optional presence") {
    const std::string out = gen_arena(R"(syntax = "proto2";
        message M {
          required int32 req = 1;
          optional int32 opt = 2;
        })");
    CHECK(has(out, "pub fn req(&self) -> i32 {"));  // required -> bare (always present)
    CHECK(has(
        out,
        "pub fn opt(&self) -> ::core::option::Option<i32> {"));  // optional -> explicit presence
}

TEST_CASE("rustgen arena: a group field decodes via read_group on the SGROUP key") {
    // A proto2 `group` field is delimited (SGROUP and EGROUP on the wire, no length prefix), so its
    // decode arm keys on the start-group tag (`field << 3 | 3`) and reads the body with
    // `read_group`; an arm on the length-delimited tag (`| 2`) would never match.
    const std::string out = gen_arena(R"(syntax = "proto2";
        message WithGroup {
          optional group MyGroup = 1 {
            optional int32 a = 2;
          }
        })");
    CHECK(has(out, "pub fn mygroup(&self)"));  // the group field is exposed as an accessor
    CHECK(has(out, "11u32 => {"));             // field 1 SGROUP tag (1 << 3 | 3)
    CHECK(has(out, "::rapidproto::wire::read_group("));  // decoded via the group-body reader
    CHECK_FALSE(has(out, "10u32 => {"));  // never the length-delimited tag (1 << 3 | 2)
}

TEST_CASE("rustgen arena: accessor names dedup against decode and each other") {
    const std::string out = gen_arena(R"(syntax = "proto3";
        message M { int32 decode = 1; int32 self = 2; int32 self_ = 3; int32 decode_owned = 4; })");
    CHECK(has(out, "pub fn decode_(&self) -> i32 {"));  // field `decode` vs the decode() method
    CHECK(has(out, "pub fn self_(&self) -> i32 {"));    // `self` is raw-ineligible -> self_
    CHECK(has(out, "pub fn self__(&self) -> i32 {"));   // field `self_` collides -> self__
    CHECK(has(out, "pub fn decode(input: &'a [u8],"));  // the real decode method still present
    // Field `decode_owned` vs the method impl_decode_owned! adds.
    CHECK(has(out, "pub fn decode_owned_(&self) -> i32 {"));
}

TEST_CASE("rustgen arena: decode-body names stay apart from field names") {
    // A field's decode local is `rp_field_<n>`, so neither a field named like a prelude variant
    // (as a `let` binding, `Some` is a pattern) nor one named like a decode parameter (`rp_out`)
    // clashes; a field name starting `rp_` gains a `_`, keeping the prefix the generator's own.
    const std::string out = gen_arena(R"(syntax = "proto3";
        message M { int32 Some = 1; int32 rp_out = 2; int32 decode_into = 3; })");
    CHECK(has(out, "let mut rp_field_1: i32 = 0;"));
    CHECK(has(out, "Some: rp_field_1,"));
    CHECK(has(out, "pub fn rp__out(&self) -> i32 {"));
    CHECK(has(out, "rp__out: rp_field_2,"));
    CHECK(has(out, "pub fn decode_into(&self) -> i32 {"));  // the worker is `rp_decode_into`
    CHECK(has(out, "pub(in crate::arena) fn rp_decode_into<'id>("));
}

TEST_CASE("rustgen: a message named like a primitive gains a `_`") {
    // A struct `u8` would shadow the primitive for every `&'a [u8]` in its module.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message u8 { bytes b = 1; }
        message M { u8 m = 1; })");
    CHECK(has(out, "pub struct u8_<'a> {"));
    CHECK(has(out, "b: ::rapidproto::ProtoBytes<'a>,"));
    CHECK(has(out, "pub fn b(&self) -> ::rapidproto::ProtoBytes<'a> {"));
    CHECK_FALSE(has(out, "pub struct u8<"));
}

TEST_CASE("rustgen: dedup compares identifiers, not spellings (`r#type` is `type`)") {
    // `Type`'s submodule and `type`'s struct both escape to `r#type`, the identifier `type`, beside
    // a real `type_`. Compared as spellings, `r#type_` would look free and define `type_` twice.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message Type { message X { int32 v = 1; } }
        message type { int32 v = 1; }
        message type_ { int32 v = 1; })");
    CHECK(has(out, "pub mod r#type {"));         // the submodule keeps its name (a path segment)
    CHECK(has(out, "pub struct type_<'a> {"));   // `type`'s struct, bumped off the submodule
    CHECK(has(out, "pub struct type__<'a> {"));  // the real `type_`, bumped off that
    CHECK_FALSE(has(out, "r#type_"));
}

TEST_CASE("rustgen: Debug prints a raw identifier's type as the identifier") {
    // `derive(Debug)` prints `r#type` as `type`, and the generated impls do the same.
    const std::string schema = R"(syntax = "proto3"; package p; message type { int32 v = 1; })";
    const std::string arena = gen_arena(schema);
    CHECK(has(arena, "impl<'a> ::core::fmt::Debug for r#type<'a> {"));
    CHECK(has(arena, "let mut rp_s = rp_f.debug_struct(\"type\");"));
    const std::string stream = gen_stream(schema);
    CHECK(has(stream, "impl ::core::fmt::Debug for r#type<'_> {"));
    CHECK(has(stream, "rp_f.debug_struct(\"type\").field(\"len\", &self.rp_input.len()).finish()"));
}

TEST_CASE("rustgen stream: a visitor trait yields to a sibling item of its name") {
    // `Node`'s trait meets a message `NodeVisitor`: the trait is bumped, never the struct, which
    // arena-only users see too. Every use of the trait takes the bumped name.
    const std::string out = gen_stream(R"(syntax = "proto3"; package p;
        message Node { int32 v = 1; }
        message NodeVisitor { int32 v = 1; })");
    CHECK(has(out, "pub struct NodeVisitor<'a> {"));
    CHECK(has(out, "pub trait NodeVisitor_<'a> {"));
    CHECK(has(out, "pub fn decode<V: NodeVisitor_<'a>>("));
    CHECK(has(out, "stream_visitor!($crate::stream::p::NodeVisitor_<'rp_a>, "));
    CHECK(has(out, "pub trait NodeVisitorVisitor<'a> {"));
}

TEST_CASE("rustgen arena: an init struct takes what the accessors return") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message Inner { int32 x = 1; }
        message Big { string s = 1; }
        message M {
          int32 a = 1;
          optional int32 b = 2;
          optional bool f = 3;
          bool g = 4;
          repeated int32 r = 5;
          Inner inner = 6;
          Big big = 7;
          map<string, int32> m = 8;
          oneof o { string os = 9; Inner om = 10; }
        })");
    CHECK(has(out, "#[derive(Default)]\n    pub struct MInit<'a> {"));
    CHECK(has(out, "pub a: i32,"));
    CHECK(has(out, "pub b: ::core::option::Option<i32>,"));
    CHECK(has(out, "pub f: ::core::option::Option<bool>,"));
    CHECK(has(out, "pub g: bool,"));
    CHECK(has(out, "pub r: &'a [i32],"));
    // An inline sub-message is an `&'a` borrow like a pointer one, whatever the planner chose.
    CHECK(has(out, "inner: crate::arena::p::Inner<'a>,"));  // stored inline
    CHECK(has(out, "pub inner: ::core::option::Option<&'a crate::arena::p::Inner<'a>>,"));
    CHECK(has(out, "pub big: ::core::option::Option<&'a crate::arena::p::Big<'a>>,"));
    CHECK(has(out, "pub m: &'a [(::rapidproto::ProtoStr<'a>, i32)],"));
    CHECK(has(out, "pub o: ::core::option::Option<crate::arena::p::m::O<'a>>,"));
    // `new` sets the presence bits, copies the inline message and checks the slices.
    CHECK(has(out, "#[track_caller]\n      pub fn new(init: MInit<'a>) -> Self {"));
    CHECK(has(out, "if init.b.is_some() {"));
    CHECK(has(out, "if let ::core::option::Option::Some(rp_v) = init.f {"));
    CHECK(has(out, "if init.g {"));
    CHECK(has(out, "b: init.b.unwrap_or_default(),"));
    CHECK(has(out, "Some(rp_v) => rp_v.rp_copy(),"));
    CHECK(has(out, "None => <crate::arena::p::Inner<'a>>::rp_default(),"));
    CHECK(has(out, "pub(in crate::arena) fn rp_copy(&self) -> Self {"));  // Inner, stored inline
    CHECK(has(out, "x: self.x,"));
    // The struct doc names the two exceptions, and M has no required field to mention.
    CHECK(has(out, "/// its entries as a slice and a oneof its enum by value.\n"));
    CHECK_FALSE(has(out, "A required scalar"));
    CHECK(has(out, "r: ::rapidproto::PackedSlice::new_checked(init.r),"));
    CHECK(has(out, "m: ::rapidproto::MapView::new_checked(init.m),"));
    // `to_init` reads the accessors, a map's entries, and copies the oneof member.
    CHECK(has(out, "pub fn to_init(&'a self) -> MInit<'a> {"));
    CHECK(has(out, "m: self.m().entries(),"));
    CHECK(has(out,
              "::core::option::Option::Some(crate::arena::p::m::O::Om(rp_v)) => "
              "::core::option::Option::Some(crate::arena::p::m::O::Om(*rp_v)),"));
}

TEST_CASE("rustgen arena: a required field's init doc says what leaving it out reads back") {
    // An inline required message reads back as its zero value, one behind a pointer as `None`.
    const std::string out = gen_arena(R"(syntax = "proto2"; package p;
        message Small { optional int32 x = 1; }
        message Big { optional string s = 1; }
        message M { required int32 n = 1; required Small small = 2; required Big big = 3; })");
    CHECK(has(out,
              "/// A required scalar, enum, string or bytes field left out holds its zero value."));
    CHECK(has(out, "/// The `small` field. Left out, it reads back as an empty message."));
    CHECK(has(out, "/// The `big` field. Left out, its accessor returns `None`."));
}

TEST_CASE("rustgen arena: an init struct without a borrowed field has no lifetime") {
    const std::string out =
        gen_arena(R"(syntax = "proto3"; package p; message P { int32 x = 1; bool y = 2; })");
    CHECK(has(out, "pub struct PInit {"));
    // No map and no oneof, so no exceptions.
    CHECK(has(out, "/// Each field takes what the accessor of its name returns.\n"));
    CHECK(has(out, "pub fn new(init: PInit) -> Self {"));
    CHECK(has(out, "pub fn to_init(&self) -> PInit {"));
    CHECK_FALSE(has(out, "#[track_caller]"));  // nothing to check, so no panic
    CHECK_FALSE(has(out, "# Panics"));
}

TEST_CASE("rustgen arena: an init struct yields to a sibling item of its name") {
    // A message or a oneof enum of the same name keeps it, and the init struct is bumped.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message Node { int32 v = 1; }
        message NodeInit { int32 v = 1; }
        message Outer {
          message Inner { int32 v = 1; }
          oneof inner_init { int32 a = 1; }
        })");
    CHECK(has(out, "pub struct NodeInit<'a> {"));
    CHECK(has(out, "pub struct NodeInit_ {"));
    CHECK(has(out, "pub fn new(init: NodeInit_) -> Self {"));
    CHECK(has(out, "pub struct NodeInitInit {"));
    CHECK(has(out, "pub enum InnerInit {"));
    CHECK(has(out, "pub struct InnerInit_ {"));
}

TEST_CASE("rustgen arena: new and to_init are reserved accessor names") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message M { int32 new = 1; int32 to_init = 2; })");
    CHECK(has(out, "pub fn new_(&self) -> i32 {"));
    CHECK(has(out, "pub fn to_init_(&self) -> i32 {"));
    CHECK(has(out, "pub new_: i32,"));
    CHECK(has(out, "new_: self.new_(),"));
}

TEST_CASE("rustgen arena: new sets presence bits past the first mask word") {
    std::string fields;
    for (int i = 1; i <= 70; ++i) {
        fields += "optional int32 f" + std::to_string(i) + " = " + std::to_string(i) + "; ";
    }
    const std::string out =
        gen_arena(R"(syntax = "proto3"; package p; message W { )" + fields + "}");
    // The decoder sets the same bits, so look only at `new`.
    const std::size_t begin = out.find("pub fn new(");
    REQUIRE(begin != std::string::npos);
    const std::string body = out.substr(begin, out.find("pub fn to_init(") - begin);
    CHECK(has(body, "let mut rp_presence: [u64; 2] = [0; 2];"));
    CHECK(has(body, "rp_presence[0] |= 1 << 0;"));
    CHECK(has(body, "rp_presence[1] |= 1 << 5;"));  // f70, bit 69
}

TEST_CASE("rustgen modes: an init struct leaves dropped fields out and takes raw ones as bytes") {
    const char* schema = R"(syntax = "proto3"; package p;
        message Sub { int32 x = 1; }
        message M { int32 keep = 1; repeated int32 gone = 2; Sub sub = 3; })";
    arenagen::FieldModesSpec spec;
    spec.entries.push_back({arenagen::FieldMode::Drop, "p.M.gone", {}});
    spec.entries.push_back({arenagen::FieldMode::Raw, "p.M.sub", {}});
    spec.unknowns.push_back({"p.M", {}});
    const std::string out = gen_arena_modes(schema, spec);
    CHECK_FALSE(has(out, "pub gone:"));
    CHECK_FALSE(has(out, "#[track_caller]"));  // the one slice is dropped
    CHECK(has(out, "pub sub: ::core::option::Option<::rapidproto::ProtoBytes<'a>>,"));
    CHECK(has(out, "sub: init.sub,"));
    CHECK(has(out, "rp_unknown: false,"));
    CHECK(has(out,
              "/// The message's [`has_unknown_fields`](Self::has_unknown_fields) returns "
              "`false`."));
}

TEST_CASE("rustgen stream: a child handle path in the decode driver is absolute") {
    // The driver's type parameter `V` would take over a relative path starting at a message `V`.
    const std::string out = gen_stream(R"(syntax = "proto3"; package p;
        message V { V child = 1; })");
    CHECK(has(out, "visitor.on_child(crate::stream::p::V::rp_new(rp_p))"));
}

TEST_CASE("rustgen arena: repeated fields become borrowed slices") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        enum Color { COLOR_UNSPECIFIED = 0; COLOR_RED = 1; }
        message M {
          repeated int32 nums = 1;
          repeated string names = 2;
          repeated bytes blobs = 3;
          repeated Color palette = 4;
          repeated M children = 5;
        })");
    CHECK(has(out, "pub fn nums(&self) -> &'a [i32] {"));
    CHECK(has(out, "pub fn names(&self) -> &'a [::rapidproto::ProtoStr<'a>] {"));
    CHECK(has(out, "pub fn blobs(&self) -> &'a [::rapidproto::ProtoBytes<'a>] {"));
    CHECK(has(out, "pub fn palette(&self) -> &'a [crate::common::p::Color] {"));
    // repeated message -> slice of values
    CHECK(has(out, "pub fn children(&self) -> &'a [crate::arena::p::M<'a>] {"));
}

TEST_CASE("rustgen arena: maps become MapView accessors") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        enum Color { COLOR_UNSPECIFIED = 0; COLOR_RED = 1; }
        message Inner { int32 x = 1; }
        message M {
          map<string, int32> counts = 1;
          map<int32, Color> colors = 2;
          map<string, Inner> nested = 3;
          oneof pick { int32 a = 4; string b = 5; }
        })");
    CHECK(has(out,
              "pub fn counts(&self) -> ::rapidproto::MapView<'a, ::rapidproto::ProtoStr<'a>, "
              "i32> {"));
    CHECK(has(out,
              "pub fn colors(&self) -> ::rapidproto::MapView<'a, i32, "
              "crate::common::p::Color> {"));
    CHECK(has(out,
              "pub fn nested(&self) -> ::rapidproto::MapView<'a, ::rapidproto::ProtoStr<'a>, "
              "crate::arena::p::Inner<'a>> {"));  // message-valued map -> inline value
    // oneof accessor (borrowed)
    CHECK(
        has(out, "pub fn pick(&self) -> ::core::option::Option<&crate::arena::p::m::Pick<'a>> {"));
    CHECK(has(out, "pub mod m {"));          // M's submodule holds the enum
    CHECK(has(out, "pub enum Pick<'a> {"));  // borrows (string) -> <'a>
    CHECK(has(out, "A(i32),"));
    CHECK(has(out, "B(::rapidproto::ProtoStr<'a>),"));
}

TEST_CASE("rustgen arena: nested messages/enums and message-typed fields") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message Outer {
          message Inner {
            int32 id = 1;
            Outer parent = 2;
          }
          enum Kind { KIND_UNSPECIFIED = 0; KIND_A = 1; }
          Inner inner = 1;
          repeated Inner many = 2;
          Kind kind = 3;
        }
        message Top { Outer outer = 1; })");

    // Outer's accessors: nested message inner (singular -> Option<&>), repeated -> slice, nested
    // enum.
    CHECK(has(out, "pub struct Outer<'a> {"));
    CHECK(has(
        out,
        "pub fn inner(&self) -> ::core::option::Option<&'a crate::arena::p::outer::Inner<'a>> {"));
    CHECK(has(out, "pub fn many(&self) -> &'a [crate::arena::p::outer::Inner<'a>] {"));
    CHECK(has(out, "pub fn kind(&self) -> crate::common::p::outer::Kind {"));
    // Inner lives in a snake-case submodule; it refers back to Outer.
    CHECK(has(out, "pub mod outer {"));
    CHECK(has(out, "pub struct Inner<'a> {"));
    CHECK(has(out,
              "pub fn parent(&self) -> ::core::option::Option<&'a crate::arena::p::Outer<'a>> {"));
    // A top-level sibling reference.
    CHECK(has(out,
              "pub fn outer(&self) -> ::core::option::Option<&'a crate::arena::p::Outer<'a>> {"));
}

TEST_CASE("rustgen common: nested enums live in a per-message submodule") {
    const std::string out = gen(R"(syntax = "proto3"; package p;
        message Outer { enum Kind { KIND_UNSPECIFIED = 0; } })");
    CHECK(has(out, "pub mod common {"));
    CHECK(has(out, "pub mod p {"));
    CHECK(has(out, "pub mod outer {"));
    CHECK(has(out, "pub struct Kind(pub i32);"));
}

TEST_CASE("rustgen: sibling messages with colliding snake names get distinct submodules") {
    // `MyMsg` and `My_Msg` are distinct proto identifiers but both snake-fold to `my_msg`; each
    // needs a submodule for its nested type. Without dedup both would emit `pub mod my_msg`, and
    // Rust rejects the second (E0428).
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message MyMsg { message Inner { int32 a = 1; } }
        message My_Msg { message Inner { int32 b = 1; } })");
    CHECK(count(out, "pub mod my_msg {") == 1);
    CHECK(count(out, "pub mod my_msg_ {") == 1);
    CHECK(has(out, "pub struct MyMsg<'a> {"));
    CHECK(has(out, "pub struct My_Msg<'a> {"));
}

TEST_CASE("rustgen: a message name colliding with a sibling's submodule bumps the struct") {
    // Message `foo` (struct `foo`) sits in the same arena scope as the `pub mod foo` holding
    // `Foo`'s nested type. The module keeps the name (it's a path segment); the struct is bumped to
    // `foo_`.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message foo { int32 a = 1; }
        message Foo { message Inner { int32 b = 1; } })");
    CHECK(count(out, "pub mod foo {") == 1);   // Foo's submodule keeps the plain name
    CHECK(has(out, "pub struct foo_<'a> {"));  // the colliding struct is bumped
    CHECK(has(out, "pub struct Foo<'a> {"));
    CHECK(has(out, "pub struct Inner<'a> {"));
}

TEST_CASE("rustgen: a classify-enum name colliding with a sibling enum is deduped") {
    // `Color`'s classify enum is `ColorClass`; a sibling enum literally named `ColorClass` must not
    // collide with it. The second enum's newtype and its Class both gain a trailing `_`.
    const std::string out = gen(R"(syntax = "proto3"; package p;
        enum Color { COLOR_UNSPECIFIED = 0; }
        enum ColorClass { COLOR_CLASS_UNSPECIFIED = 0; })");
    CHECK(has(out, "pub struct Color(pub i32);"));
    CHECK(has(out, "pub enum ColorClass {"));             // Color's classify enum
    CHECK(has(out, "pub struct ColorClass_(pub i32);"));  // the sibling enum's newtype, bumped
    CHECK(has(out, "pub enum ColorClass_Class {"));       // and its classify enum
    CHECK(count(out, "pub enum ColorClass {") == 1);
}

TEST_CASE("rustgen: a message whose own snake submodule collides with its struct name") {
    // A single message `foo` with a nested type: its submodule is `pub mod foo`, so its own struct
    // is bumped to `foo_`. The module (a path segment) keeps the name.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message foo { message Inner { int32 a = 1; } })");
    CHECK(count(out, "pub mod foo {") == 1);
    CHECK(has(out, "pub struct foo_<'a> {"));
    CHECK(has(out, "pub struct Inner<'a> {"));
}

TEST_CASE("rustgen: raw-ineligible escaping composes with dedup (self / self_ siblings)") {
    // `self` is raw-ineligible, so escape_rust_ident appends `_`, which then goes through the same
    // dedup as a sibling literally named `self_`. Submodules land on self_ and self__, structs on
    // self___ and self____; all four must be distinct and each emitted once.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message self { message Inner { int32 a = 1; } }
        message self_ { message Inner { int32 b = 1; } })");
    CHECK(count(out, "pub mod self_ {") == 1);
    CHECK(count(out, "pub mod self__ {") == 1);
    CHECK(has(out, "pub struct self___<'a> {"));
    CHECK(has(out, "pub struct self____<'a> {"));
}

TEST_CASE("rustgen: an enum colliding with a message's common submodule is bumped") {
    // In the common tree, `HolderBox`'s enum lives in `pub mod holder_box`; a sibling enum named
    // `holder_box` would collide with that module, so its newtype is bumped. This is the common
    // tree's version of the arena struct-against-submodule case.
    const std::string out = gen(R"(syntax = "proto3"; package p;
        message HolderBox { enum E { E_X = 0; } }
        enum holder_box { HOLDER_BOX_X = 0; })");
    CHECK(count(out, "pub mod holder_box {") == 1);  // HolderBox's enum submodule keeps the name
    CHECK(has(out, "pub struct holder_box_(pub i32);"));  // the colliding enum newtype is bumped
}

TEST_CASE("rustgen: snake-name dedup also applies in a nested scope") {
    // build_scope runs at every depth: the MyMsg/My_Msg collision must be resolved inside `Outer`
    // too, not only at the top level.
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message Outer {
          message MyMsg { message Inner { int32 a = 1; } }
          message My_Msg { message Inner { int32 b = 1; } }
        })");
    CHECK(count(out, "pub mod my_msg {") == 1);
    CHECK(count(out, "pub mod my_msg_ {") == 1);
}

TEST_CASE("rustgen oneof: native enum in the message submodule, variants over all value kinds") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        enum Color { COLOR_UNSPECIFIED = 0; }
        message Sub { int32 x = 1; }
        message M {
          oneof choice {
            int32 num = 1;
            string text = 2;
            bytes blob = 3;
            Color col = 4;
            Sub sub = 5;
          }
        })");
    // Accessor on M returns a borrow into M's own submodule; enum borrows -> carries <'a>.
    CHECK(has(out,
              "pub fn choice(&self) -> ::core::option::Option<&crate::arena::p::m::Choice<'a>> {"));
    CHECK(has(out, "pub mod m {"));
    CHECK(has(out, "pub enum Choice<'a> {"));
    CHECK(has(out, "Num(i32),"));
    CHECK(has(out, "Text(::rapidproto::ProtoStr<'a>),"));
    CHECK(has(out, "Blob(::rapidproto::ProtoBytes<'a>),"));
    CHECK(has(out, "Col(crate::common::p::Color),"));       // enum variant -> common newtype
    CHECK(has(out, "Sub(&'a crate::arena::p::Sub<'a>),"));  // message variant -> borrowed arena ref
}

TEST_CASE("rustgen oneof: a oneof that borrows nothing carries no lifetime") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        enum E { E_UNSPECIFIED = 0; }
        message M { oneof pick { int32 n = 1; E e = 2; } })");
    CHECK(has(out, "pub enum Pick {"));  // only scalar + enum (Copy) variants -> no <'a>
    CHECK(!has(out, "pub enum Pick<'a>"));
    CHECK(has(out, "pub fn pick(&self) -> ::core::option::Option<&crate::arena::p::m::Pick> {"));
    CHECK(has(out, "N(i32),"));
    CHECK(has(out, "E(crate::common::p::E),"));
}

TEST_CASE("rustgen oneof: a message with only a oneof still gets a submodule") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message M { oneof pick { int32 n = 1; } })");
    CHECK(has(out, "pub struct M<'a> {"));
    CHECK(
        has(out, "pub mod m {"));  // no nested messages, yet a submodule exists for the oneof enum
    CHECK(has(out, "pub enum Pick {"));
}

TEST_CASE("rustgen oneof: multiple oneofs become separate enums") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message M {
          oneof a { int32 x = 1; }
          oneof b { string y = 2; }
        })");
    CHECK(has(out, "pub enum A {"));      // borrows nothing
    CHECK(has(out, "pub enum B<'a> {"));  // borrows (string)
    CHECK(has(out, "pub fn a(&self) -> ::core::option::Option<&crate::arena::p::m::A> {"));
    CHECK(has(out, "pub fn b(&self) -> ::core::option::Option<&crate::arena::p::m::B<'a>> {"));
}

TEST_CASE(
    "rustgen oneof: oneof accessor name dedups against decode, variant names against each other") {
    const std::string out = gen_arena(R"(syntax = "proto3"; package p;
        message M {
          oneof decode { int32 a = 1; }
          oneof c { int32 foo = 2; int32 foo_ = 3; }
        })");
    // against the decode() method
    CHECK(
        has(out, "pub fn decode_(&self) -> ::core::option::Option<&crate::arena::p::m::Decode> {"));
    CHECK(has(out, "pub fn decode(input: &'a [u8],"));  // the real decode still present
    CHECK(has(out, "Foo(i32),"));                       // foo
    CHECK(has(out, "Foo_(i32),"));                      // foo_ -> same PascalCase -> bumped
}

TEST_CASE("rustgen decode: a message with map / oneof / required gets a real decoder") {
    const std::string out = gen_arena(R"(syntax = "proto2"; package p;
        message M {
          message Sub { optional int32 x = 1; }
          required int32 req = 1;
          map<string, Sub> by_name = 2;
          oneof pick { int32 n = 3; Sub s = 4; }
        })");
    CHECK(has(out, "by_name: ::rapidproto::MapView<"));  // real struct storage
    CHECK(has(out, "pick: ::core::option::Option<"));
    // proto2 required: a MissingRequired check keyed to the field, emitted after the loop.
    CHECK(has(out, "::rapidproto::ErrorKind::MissingRequired).with_field(1)"));
    // map: accumulate entries into a DecodeVec, finalize to a MapView.
    CHECK(has(out, "let mut rp_map_2 = ::rapidproto::DecodeVec::new(rp_arena);"));
    CHECK(has(out, "::rapidproto::MapView::new(rp_map_2.into_slice())"));
    // oneof: the slot is set per member; a message variant decodes in place into its arena slot
    // (`emplace`, no by-value copy) then stores the borrow.
    CHECK(has(out, "rp_oneof_0 = ::core::option::Option::Some("));
    CHECK(has(out, "let rp_ptr = rp_arena.emplace(|rp_out|"));
}

TEST_CASE("rustgen decode: a required small fixed-size message inlines with no presence bit") {
    // A `required` singular message of a small fixed-size type is inlined by value (bare `T`), but
    // unlike an explicit-presence inlined message it has no presence bit at rest (the planner's
    // needs_presence rejects non-Explicit). The inlined-message emit paths must guard the presence
    // bit: emit `1 << -1` nowhere (rustc rejects it as an overflow), return the value
    // unconditionally, and reject a duplicate through the transient `rp_req_<n>` flag.
    const std::string out = gen_arena(R"(syntax = "proto2"; package p;
        message Small { optional int32 x = 1; }
        message Holder { required Small s = 1; })");
    // The never-emit-`1 << -1` invariant, stated directly.
    CHECK_FALSE(has(out, "1 << -1"));
    // Inlined by value (bare `T`, not a pointer), with a hidden zero for the absent or default
    // local.
    CHECK(has(out, "s: crate::arena::p::Small<'a>,"));
    CHECK(has(out, "pub(in crate::arena) fn rp_default() -> Self {"));
    CHECK(has(out, "<crate::arena::p::Small<'a>>::rp_default()"));
    // The message structs don't derive `Default`; only their init structs do.
    CHECK_FALSE(has(out, "Default)]\n    pub struct Small<"));
    CHECK_FALSE(has(out, "Default)]\n    pub struct Holder<"));
    // A required inlined message is always present after a successful decode, so the getter returns
    // `Some(&..)` without a bit test, as a required scalar returns its bare value.
    CHECK(has(out, "pub fn s(&self) -> ::core::option::Option<&crate::arena::p::Small<'a>> {"));
    CHECK(has(out, "::core::option::Option::Some(&self.s)"));
    // Decoded in place; a duplicate is rejected through the required seen-flag (not a mask bit);
    // then validated.
    CHECK(has(out, "::rapidproto::decode_value(|rp_out|"));
    CHECK(has(out, "if rp_req_1 {"));
    CHECK(has(out, "::rapidproto::ErrorKind::MissingRequired).with_field(1)"));
}

TEST_CASE(
    "rustgen decode: a proto2 [default=...] field decodes as a plain Option (not materialized)") {
    // As in the C++ decoder, a custom default isn't applied: a defaulted field is stored and
    // decoded like any other proto2 optional (Option<T>, None when absent), and the default
    // literal is never emitted. A defaulted required field is bare (required), its default
    // irrelevant.
    const std::string out = gen_arena(R"(syntax = "proto2"; package p;
        enum Color { COLOR_UNKNOWN = 0; COLOR_RED = 1; }
        message M {
          required int32 r = 1 [default = -7];
          optional int32 n = 2 [default = 42];
          optional string s = 3 [default = "hi"];
          optional Color c = 4 [default = COLOR_RED];
          optional int32 plain = 5;
        })");
    // A defaulted optional reads like a no-default optional: the getter still returns `Option`, but
    // presence is packed into `rp_presence` and the value stored bare (default 0, never 42).
    CHECK(has(out, "pub fn n(&self) -> ::core::option::Option<i32> {"));
    CHECK(has(out, "pub fn plain(&self) -> ::core::option::Option<i32> {"));
    CHECK(
        has(out, "let mut rp_presence: u8 = 0;"));  // packed presence mask for the explicit fields
    CHECK(has(out, "let mut rp_field_2: i32 = 0;"));         // bare storage; default 42 not applied
    CHECK(has(out, "let mut rp_field_3: &'a [u8] = &[];"));  // a string local holds its slice
    CHECK(has(out, "let mut rp_field_4: crate::common::p::Color = crate::common::p::Color(0);"));
    // No default values appear anywhere.
    CHECK_FALSE(has(out, "= 42"));
    CHECK_FALSE(has(out, "Color::RED"));
    CHECK_FALSE(has(out, "b\"hi\""));
    // A defaulted required field is bare and required-checked (its default is irrelevant).
    CHECK(has(out, "pub fn r(&self) -> i32 {"));
    CHECK(has(out, "let mut rp_field_1: i32 = 0;"));
}

TEST_CASE("rustgen modes: a dropped repeated enum declares no packed conversion") {
    // Each repeated enum field with a packed arm gets an `rp_conv_<number>` for it; a dropped
    // field has no arm, so it gets none.
    const char* schema = R"(syntax = "proto3"; package p;
        enum E { E_ZERO = 0; E_ONE = 1; }
        message M { repeated E kept = 1; repeated E gone = 2; })";
    arenagen::FieldModesSpec spec;
    spec.entries.push_back({arenagen::FieldMode::Drop, "p.M.gone", {}});
    const std::string out = gen_arena_modes(schema, spec);
    CHECK(has(out, "fn rp_conv_1(rp_v: u64)"));
    CHECK_FALSE(has(out, "rp_conv_2"));
}

TEST_CASE("rustgen modes: drop / raw / unknown-fields on a decodable message") {
    const char* schema = R"(syntax = "proto3"; package p;
        message Sub { int32 x = 1; }
        message M {
          int32 keep = 1;
          int32 gone = 2;         // drop
          Sub sub = 3;            // raw (singular message -> payload view)
          repeated Sub subs = 4;  // raw (repeated message -> one payload view per element)
        })";
    arenagen::FieldModesSpec spec;
    spec.entries.push_back({arenagen::FieldMode::Drop, "p.M.gone", {}});
    spec.entries.push_back({arenagen::FieldMode::Raw, "p.M.sub", {}});
    spec.entries.push_back({arenagen::FieldMode::Raw, "p.M.subs", {}});
    spec.unknowns.push_back({"p.M", {}});
    const std::string out = gen_arena_modes(schema, spec);

    // drop: no storage field, no getter and no arm. It falls to the loop's `_` catch-all, which
    // skips it, and its number is in the catch-all's known-number set (checked below). In field
    // order, its threading probe skips it with its constant key.
    CHECK(!has(out, "pub fn gone(&self)"));
    CHECK(!has(out, "gone:"));
    CHECK(has(out, "skip_field(rp_rest, 16u32)"));
    CHECK(has(out, "keep: i32,"));  // the untouched field is unaffected
    // raw: the payload bytes rather than a decoded Sub; `bytes` storage and getter, no decode_into.
    CHECK(has(out, "sub: ::core::option::Option<::rapidproto::ProtoBytes<'a>>,"));
    CHECK(has(out, "subs: ::rapidproto::PackedSlice<'a, ::rapidproto::ProtoBytes<'a>>,"));
    CHECK(has(out, "pub fn sub(&self) -> ::core::option::Option<::rapidproto::ProtoBytes<'a>> {"));
    CHECK(has(out, "pub fn subs(&self) -> &'a [::rapidproto::ProtoBytes<'a>] {"));
    CHECK(has(out, "rp_field_3 = ::core::option::Option::Some(rp_p);"));  // a slice local
    CHECK(has(
        out, "sub: rp_field_3.map(::rapidproto::ProtoBytes::new_truncating),"));  // packed at build
    CHECK(!has(out, "Sub::rp_decode_into"));  // a raw field is not recursed into
    // unknown-fields: the accessor, its storage bit, and the catch-all that sets it only for a
    // field number the message doesn't declare. The known-number set covers every declared field
    // (kept 1, 3 and 4, and dropped 2), so a known field with the wrong wire type, or the dropped
    // field, is skipped as known and never counted unknown. One `matches!` over `rp_tagkey >> 3`
    // tests the set.
    CHECK(has(out, "pub fn has_unknown_fields(&self) -> bool {"));
    CHECK(has(out, "rp_unknown: bool,"));
    CHECK(has(out, "if !::core::matches!(rp_tagkey >> 3, 1u32 | 2u32 | 3u32 | 4u32) {"));
    CHECK(has(out, "rp_unknown = true;"));
    // generate_file adds the banner, not generate_arena; the arena body carries no profile id.
}

TEST_CASE("rustgen modes: an empty unknown-tracked message sets the bit unconditionally") {
    // A fieldless message with unknown tracking declares no field numbers, so the loop's `_`
    // catch-all must set rp_unknown unconditionally: `if !matches!(rp_tagkey >> 3, )`, with an
    // empty or-pattern, is a Rust syntax error. The `matches!` routing applies only when the
    // message declares at least one number.
    arenagen::FieldModesSpec spec;
    spec.unknowns.push_back({"p.Empty", {}});
    const std::string out =
        gen_arena_modes(R"(syntax = "proto3"; package p; message Empty {})", spec);
    CHECK(has(out, "rp_unknown = true;"));
    CHECK(!has(out, "matches!(rp_tagkey >> 3, )"));           // the broken empty-pattern form
    CHECK(!has(out, "if !::core::matches!(rp_tagkey >> 3"));  // fieldless -> no routing guard
}

TEST_CASE("rustgen modes: a raw group field stores its scanned body undecoded") {
    // `raw` on a group field stores the group's scanned body span (read with `read_group` on the
    // SGroup key) as undecoded bytes, the group's version of a raw length-delimited payload.
    const char* schema = R"(syntax = "proto2"; package p;
        message HasGroup { optional group G = 1 { optional int32 a = 2; } })";
    arenagen::FieldModesSpec spec;
    spec.entries.push_back({arenagen::FieldMode::Raw, "p.HasGroup.G", {}});
    const std::string out = gen_arena_modes(schema, spec);
    // raw -> stored as borrowed bytes
    CHECK(has(out, "pub fn g(&self) -> ::core::option::Option<::rapidproto::ProtoBytes<'a>> {"));
    CHECK(has(out, "::rapidproto::wire::read_group("));  // body read via the group reader
    CHECK(has(out, "11u32 => {"));                       // dispatched on the SGroup key (field 1)
    CHECK(has(out, "rp_field_1 = ::core::option::Option::Some(rp_p);"));  // stored undecoded
}

TEST_CASE("rustgen imports: a cross-file closure merges into one tree with resolving refs") {
    // imports/main.proto (package main) imports dep.proto (package dep) and references dep.Dep. The
    // whole closure emits as one module tree; the cross-package reference goes through
    // `arena::dep`, and dep's enum resolves into the shared common tree.
    const std::string out = gen_corpus("imports/main.proto");
    CHECK(has(out, "pub mod main {"));  // both packages are sibling sub-modules of one tree
    CHECK(has(out, "pub mod dep {"));
    // cross-package message; Dep is fixed-size, so it inlines by value (the getter borrows `&self`,
    // not 'a)
    CHECK(has(out, "pub fn d(&self) -> ::core::option::Option<&crate::arena::dep::Dep<'a>> {"));
    CHECK(has(out,
              "pub fn e(&self) -> ::core::option::Option<crate::common::dep::DepEnum> "
              "{"));  // cross-pkg enum
}

TEST_CASE("rustgen imports: a package whose Rust name is a keyword is raw-escaped") {
    // imports/main.proto's closure includes package `pub` -> `pub mod r#pub` (a bare `pub` is
    // illegal).
    const std::string out = gen_corpus("imports/main.proto");
    CHECK(has(out, "pub mod r#pub {"));
    // Pub inlines by value
    CHECK(has(out, "pub fn p(&self) -> ::core::option::Option<&crate::arena::r#pub::Pub<'a>> {"));
}

TEST_CASE("rustgen imports: a message submodule yields to a colliding sibling sub-package") {
    // Package `p` has message `Sub` (submodule `sub`); package `p.sub` is a sibling sub-package
    // (also `pub mod sub`). The sub-package keeps the name (a path segment); `Sub`'s submodule is
    // bumped.
    const std::string out = gen_multi({R"(syntax = "proto3"; package p;
                      message Sub { message Inner { int32 a = 1; } enum E { E_X = 0; } })",
                                       R"(syntax = "proto3"; package p.sub;
                      message X { int32 b = 1; })"});
    CHECK(count(out, "pub mod sub {") == 1);   // the sub-package p.sub: arena (no enums, no common)
    CHECK(count(out, "pub mod sub_ {") == 2);  // Sub's bumped submodule: arena (Inner) + common (E)
    CHECK(has(out, "pub struct Sub<'a> {"));
    CHECK(has(out, "pub struct X<'a> {"));
}

TEST_CASE("rustgen imports: sibling packages whose Rust names collide are deduped") {
    // Packages `p.self` and `p.self_` both escape toward `self_`; the trie dedups them so each gets
    // a distinct `pub mod`.
    const std::string out = gen_multi({R"(syntax = "proto3"; package p.self;
                                           message X { int32 a = 1; })",
                                       R"(syntax = "proto3"; package p.self_;
                                           message Y { int32 b = 1; })"});
    CHECK(count(out, "pub mod self_ {") == 1);   // p.self -> self_  (arena; no enums, no common)
    CHECK(count(out, "pub mod self__ {") == 1);  // p.self_ -> self__ (bumped)
}

TEST_CASE("rustgen: a package with nothing for a tree gets no module there") {
    // `p.e` has only an enum and `p.m` only a message, so `common` has no `m` and `arena` has no
    // `e`. A schema with no enum has no `common` at all.
    const std::string out =
        gen_multi({R"(syntax = "proto3"; package p.e; enum E { A = 0; })",
                   R"(syntax = "proto3"; package p.m; message M { int32 a = 1; })"});
    CHECK(count(out, "pub mod e {") == 1);
    CHECK(count(out, "pub mod m {") == 1);
    CHECK(count(out, "pub mod p {") == 2);
    CHECK_FALSE(has(gen_arena(R"(syntax = "proto3"; package p; message M { int32 a = 1; })"),
                    "pub mod common"));
}

TEST_CASE("rustgen: the docs check finds generated items without docs and skips schema items") {
    const std::string rust =
        "/// Enums.\n"
        "#[allow(warnings)]\n"
        "pub mod common {\n"
        "  pub struct E(pub i32);\n"
        "  impl E {\n"
        "    pub const A: E = E(0);\n"
        "  }\n"
        "  pub enum EClass {\n"
        "    A,\n"
        "    Unknown(i32),\n"
        "  }\n"
        "}\n"
        "pub mod arena {\n"
        "  pub struct M<'a> {\n"
        "  }\n"
        "  impl<'a> M<'a> {\n"
        "    pub fn x(&self) -> i32 {\n"
        "    }\n"
        "    pub fn decode(input: &'a [u8]) {\n"
        "    }\n"
        "    pub fn has_unknown_fields(&self) -> bool {\n"
        "    }\n"
        "  }\n"
        "}\n"
        "#[doc(hidden)]\n"
        "pub use ::rapidproto::rp_rt;\n"
        "pub mod stream {\n"
        "  pub struct M<'a> {\n"
        "  }\n"
        "  impl<'a> M<'a> {\n"
        "    #[doc(hidden)]\n"
        "    pub fn rp_x() {}\n"
        "  }\n"
        "  pub trait MVisitor<'a> {\n"
        "    const WANT_x: bool = false;\n"
        "    fn on_x(&mut self, value: i32) {}\n"
        "  }\n"
        "  #[doc(hidden)]\n"
        "  #[macro_export]\n"
        "  macro_rules! __rp_m {\n"
        "  }\n"
        "  #[doc(inline)]\n"
        "  pub use __rp_m as m_stream;\n"
        "}\n";
    CHECK(undocumented_items(rust) ==
          std::vector<std::string>{"pub struct E(pub i32);", "pub enum EClass {", "Unknown(i32),",
                                   "pub mod arena {", "pub fn decode(input: &'a [u8]) {",
                                   "pub fn has_unknown_fields(&self) -> bool {", "pub mod stream {",
                                   "pub struct M<'a> {", "pub trait MVisitor<'a> {",
                                   "const WANT_x: bool = false;",
                                   "fn on_x(&mut self, value: i32) {}", "macro_rules! __rp_m {"});
}

// Compile smoke test over the whole corpus: every corpus schema's import closure is emitted through
// `rustgen::generate_rust`, committed as a golden and compiled by Rust CI (rust/rustgen-golden), so
// the generated common, arena and oneof output must be valid Rust, cross-file and cross-package
// references included. The byte compare here fails a generator change that wasn't regenerated.
// Regenerate with tests/regen_goldens.sh.
TEST_CASE("rustgen goldens match the corpus (compile smoke-test)", "[rustgen-golden]") {
    // Every corpus golden carries both decoders (arena and stream) in one file, so streaming
    // coverage follows arena coverage over the whole corpus, and the two module trees must
    // coexist. Streaming is opt-in for users (`RustOptions` defaults to arena only); the goldens
    // turn on both. Many goldens carry the same imported messages (`dep.Dep` in both `dep` and
    // `main`), so only their module paths keep the macros' crate-root names apart. Every golden
    // also has the `Serialize` impls, so those compile over the whole corpus too; output without
    // them has its own test case below.
    const auto both = [](const std::string& stem) {
        return rustgen::RustOptions{/*arena=*/true, /*stream=*/true,
                                    /*module_path=*/golden_module(stem), /*serde=*/true};
    };
    std::vector<std::string> stems;
    for (const std::string& rel : corpus_schemas()) {
        const std::string stem = golden_stem(rel);
        check_golden(stem, gen_corpus(rel, both(stem)));
        stems.push_back(stem);
    }
    // A decode profile golden beside the plain corpus goldens (see kModesGoldenStem).
    check_golden(std::string(kModesGoldenStem),
                 gen_corpus_modes("proto3.proto", modes_golden_spec(), kModesGoldenStem));
    stems.emplace_back(kModesGoldenStem);
    // A second profile golden: the proto2 arena_modes schema (a raw group, raw and dropped fields)
    // under the C++ arena_modes profile's selection, so the Rust raw-group decode path has a
    // compiled round trip.
    check_golden(
        std::string(kArenaModesLeanGoldenStem),
        gen_corpus_modes("arena_modes.proto", test::arena_modes_spec(), kArenaModesLeanGoldenStem));
    stems.emplace_back(kArenaModesLeanGoldenStem);
    // Unknown-tracked goldens for the MessageSet and inlined-wrapper unknown-mask round trips.
    check_golden(std::string(kArenaUnknownTrackedGoldenStem),
                 gen_corpus_modes("arena_unknown.proto", arena_unknown_tracked_spec(),
                                  kArenaUnknownTrackedGoldenStem));
    stems.emplace_back(kArenaUnknownTrackedGoldenStem);
    check_golden(std::string(kMessageSetUnknownGoldenStem),
                 gen_corpus_modes("messageset.proto", messageset_unknown_spec(),
                                  kMessageSetUnknownGoldenStem));
    stems.emplace_back(kMessageSetUnknownGoldenStem);
    // The shared benchmark schema (tests/bench/bench.proto, package `bench`), generated so the Rust
    // decode benchmark (rust/rapidproto-bench/benches/decode.rs) measures a record decoder over the
    // schema the C++ arena bench uses.
    check_golden("bench", gen_corpus("../bench/bench.proto", both("bench")));
    stems.emplace_back("bench");
    // The same schema under the `records sparse (dropped)` profile, the Rust bench's decoder for
    // that scenario.
    check_golden(std::string(kBenchRecordsSparseGoldenStem),
                 gen_corpus_modes("../bench/bench.proto", bench_records_sparse_spec(),
                                  kBenchRecordsSparseGoldenStem));
    stems.emplace_back(kBenchRecordsSparseGoldenStem);
    // The wire-fixture schema (tests/wire_fixtures/wire_all.proto, package `wire`): every wire
    // type, a group included, and the schema of the protoc-encoded all_wire.bin the streaming tests
    // decode. The C++ generators' goldens have it too.
    check_golden("wire_all", gen_corpus("../wire_fixtures/wire_all.proto", both("wire_all")));
    stems.emplace_back("wire_all");
    // A presence mask past one 64-bit word, which no corpus schema needs.
    check_golden("wide_mask", gen_corpus("../rustgen_fixtures/wide_mask.proto", both("wide_mask")));
    stems.emplace_back("wide_mask");
    // One packed field per runtime conversion and one of an enum type, which converts locally. No
    // other golden has a packed uint64 or sint32 field.
    check_golden("packed_varints",
                 gen_corpus("../rustgen_fixtures/packed_varints.proto", both("packed_varints")));
    stems.emplace_back("packed_varints");
    // A stream-only golden (no arena): `common` and the stream tree must compile on their own, the
    // public `Config::arena(false).stream(true)` path, which the goldens with both decoders never
    // take. nestenum is small but has enums (common) and nested messages.
    check_golden("streamonly",
                 gen_corpus("nsedge/nestenum.proto",
                            rustgen::RustOptions{/*arena=*/false, /*stream=*/true,
                                                 /*module_path=*/golden_module("streamonly"),
                                                 /*serde=*/true}));
    stems.emplace_back("streamonly");
    // Stream-only with no references between its types: only the generated module path check can
    // reject a wrong path for this one. The golden crate's doctests pin that.
    check_golden("streamonly_flat",
                 gen_corpus("nsedge/sibpkg.proto",
                            rustgen::RustOptions{/*arena=*/false, /*stream=*/true,
                                                 /*module_path=*/golden_module("streamonly_flat"),
                                                 /*serde=*/true}));
    stems.emplace_back("streamonly_flat");
    // Fields named like `stream_visitor!`'s own names or a primitive type, and a message with more
    // fields than rustc's default recursion limit. Stream-only, since only the stream tree has
    // macros.
    check_golden("stream_keys",
                 gen_corpus("../rustgen_fixtures/stream_keys.proto",
                            rustgen::RustOptions{/*arena=*/false, /*stream=*/true,
                                                 /*module_path=*/golden_module("stream_keys"),
                                                 /*serde=*/true}));
    stems.emplace_back("stream_keys");
    // Golden file names (and lib.rs module names) are the bare stems, so they must be distinct
    // across subdirectories; otherwise two schemas (nsedge/foo and imports/foo, say) would share
    // one golden and one module.
    CHECK(std::set<std::string>(stems.begin(), stems.end()).size() == stems.size());
    // The golden crate's lib.rs, one module per golden, each `include!`-ing its file at
    // golden_module(stem). Regen rewrites it; otherwise it must match, so every golden compiles.
    {
        std::string lib =
            "//! Compile check for the Rust generator's emitted output: each committed golden is\n"
            "//! generated code (see tests/test_rustgen.cpp), included under its own module so a\n"
            "//! schema's `arena`/`common` trees are siblings, matching how a user's crate\n"
            "//! includes one schema's generated file. Generated by the `[rustgen-golden]` test;\n"
            "//! regenerate with tests/regen_goldens.sh.\n"
            "//!\n"
            "//! A file must be included at the module path it was generated for. This one has no\n"
            "//! references between its types, so only its generated check can reject a wrong "
            "path:\n"
            "//!\n"
            "//! ```compile_fail\n"
            "//! mod elsewhere {\n"
            "//!     include!(concat!(env!(\"CARGO_MANIFEST_DIR\"), "
            "\"/goldens/streamonly_flat.rs\"));\n"
            "//! }\n"
            "//! fn main() {}\n"
            "//! ```\n"
            "//!\n"
            "//! A module named like the check does not hide a wrong path:\n"
            "//!\n"
            "//! ```compile_fail\n"
            "//! mod streamonly_flat {\n"
            "//!     mod rp_check {\n"
            "//!         include!(concat!(env!(\"CARGO_MANIFEST_DIR\"), "
            "\"/goldens/streamonly_flat.rs\"));\n"
            "//!     }\n"
            "//! }\n"
            "//! fn main() {}\n"
            "//! ```\n"
            "//!\n"
            "//! The same file at its own path compiles:\n"
            "//!\n"
            "//! ```\n"
            "//! mod streamonly_flat {\n"
            "//!     include!(concat!(env!(\"CARGO_MANIFEST_DIR\"), "
            "\"/goldens/streamonly_flat.rs\"));\n"
            "//! }\n"
            "//! fn main() {}\n"
            "//! ```\n"
            "#![cfg_attr(not(test), no_std)]\n"
            "// A crate that denies `unused` must be able to include generated code. The `extern "
            "crate`\n"
            "// below is this crate's own, not generated.\n"
            "#![deny(unused)]\n"
            "#![allow(unused_extern_crates)]\n"
            "// The `rapidproto` docs say generated code has no `unsafe`. The lint checks what "
            "the\n"
            "// generator writes, not what the runtime's macros expand to.\n"
            "#![forbid(unsafe_code)]\n"
            "// Generated code names every prelude item by its full path, since a schema type\n"
            "// (`Option`, `Result`) or a caller's macro (`matches!`) can shadow the bare name: "
            "without\n"
            "// the prelude, an unqualified use fails to compile here.\n"
            "#![no_implicit_prelude]\n\n"
            "// Generated code must also compile in a crate that declares the runtime this way.\n"
            "extern crate rapidproto;\n\n";
        for (const std::string& stem : stems) {
            lib += "pub mod " + rustgen::escape_rust_ident(stem) +
                   " {\n    include!(\"../goldens/" + stem + ".rs\");\n}\n\n";
        }
        if (lib.size() >= 2 && lib[lib.size() - 1] == '\n' && lib[lib.size() - 2] == '\n') {
            lib.pop_back();  // rustfmt: one trailing newline, no blank line before EOF
        }
        const std::string lib_path = std::string(RAPIDPROTO_RUSTGEN_GOLDEN_DIR) + "/../src/lib.rs";
        if (regenerating()) {
            std::ofstream out(lib_path, std::ios::binary | std::ios::trunc);
            REQUIRE(out.good());
            out << lib;
        } else {
            INFO(lib_path << " is stale; regenerate with tests/regen_goldens.sh");
            CHECK(read_file(lib_path) == lib);
        }
    }
}

// The runtime crate's documentation example: the code generated for
// rust/rapidproto/src/example/weather.proto, shown on docs.rs as `rapidproto::example` and included
// by the crate's doctests. Both decoders, as `Config::new("crate::example").stream(true)` generates
// them, so the docs show each message's `<msg>_stream!` macro.
TEST_CASE("rustgen docs example matches its schema", "[rustgen-golden]") {
    const std::string dir = RAPIDPROTO_RUST_EXAMPLE_DIR;
    check_generated(
        dir + "/weather.rs",
        gen_file(dir + "/weather.proto", rustgen::RustOptions{/*arena=*/true, /*stream=*/true,
                                                              /*module_path=*/"crate::example"}));
}

// The request frame (rapidproto/rustgen/frame.hpp)

namespace {

// Builds a frame field by field, as the rapidproto-build crate encodes one.
struct FrameBuilder {
    std::string bytes = "RPWF7\n";
    FrameBuilder& u32(std::uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) {
            bytes.push_back(static_cast<char>((value >> (8U * i)) & 0xFFU));
        }
        return *this;
    }
    FrameBuilder& str(std::string_view text) {
        u32(static_cast<std::uint32_t>(text.size()));
        bytes.append(text);
        return *this;
    }
    FrameBuilder& u8(bool flag) {
        bytes.push_back(flag ? '\1' : '\0');
        return *this;
    }
};

struct FrameOptions {
    bool arena = true;
    bool stream = false;
    std::string_view module_path = "crate";
    std::string_view modes;  // one profile, `p.modes`, unless empty
    bool serde = false;
    bool unknown_all = false;
    // Directive, name. Initialized, or the aggregate inits that leave it out trip
    // -Wmissing-field-initializers.
    // NOLINTNEXTLINE(readability-redundant-member-init): see above
    std::vector<std::pair<std::string_view, std::string_view>> lines = {};
};

// A frame generating `body` as its one entry, `a.proto`.
std::string frame_for(std::string_view body, const FrameOptions& options = {}) {
    FrameBuilder frame;
    frame.u32(1).str("a.proto");
    frame.u32(1).str("a.proto").str(body);
    if (options.modes.empty()) {
        frame.u32(0);
    } else {
        frame.u32(1).str("p.modes").str(options.modes);
    }
    frame.u32(static_cast<std::uint32_t>(options.lines.size()));
    for (const auto& [directive, name] : options.lines) {
        frame.str(directive).str(name);
    }
    frame.u8(options.unknown_all).u8(options.arena).u8(options.stream).u8(options.serde);
    frame.str(options.module_path);
    return frame.bytes;
}

// The parts of frame_output's success form.
struct Output {
    std::string warnings;
    std::string sources_read;
    std::string code;
};

Output split_output(std::string_view output) {
    const auto section = [&output] {
        REQUIRE(output.size() >= 4);
        std::size_t length = 0;
        for (std::size_t i = 0; i < 4; ++i) {
            length |= static_cast<std::size_t>(static_cast<unsigned char>(output[i])) << (8U * i);
        }
        REQUIRE(output.size() >= 4 + length);
        std::string bytes(output.substr(4, length));
        output.remove_prefix(4 + length);
        return bytes;
    };
    std::string warnings = section();
    std::string sources_read = section();
    return {std::move(warnings), std::move(sources_read), std::string(output)};
}

constexpr std::string_view kFrameSchema =
    R"(syntax = "proto3"; package t; message M { int32 x = 1; })";

using rapidproto::rustgen::FrameStatus;
using rapidproto::rustgen::run_frame;

}  // namespace

TEST_CASE("rustgen frame: a valid frame generates the schema") {
    const auto result = run_frame(frame_for(kFrameSchema));
    REQUIRE(result.status == FrameStatus::kOk);
    CHECK(has(result.text, "pub mod t {"));
}

TEST_CASE("rustgen frame: a malformed frame fails with its first error") {
    const std::string valid = frame_for(kFrameSchema);
    const auto bad_frame = [](const std::string& frame, std::string_view message) {
        const auto result = run_frame(frame);
        CHECK(result.status == FrameStatus::kBadFrame);
        CHECK(has(result.text, message));
    };
    bad_frame("", "error: input is not a RPWF7 frame");
    bad_frame("RPWF6\n", "not a RPWF7 frame");
    bad_frame(valid.substr(0, valid.size() - 1), "truncated");  // the module path one byte short
    bad_frame(valid + "x", "trailing bytes");
    // A count far past the data stops at the first failed read (and reserves only what fits), for
    // the entries, the sources, the profiles and the lines.
    bad_frame(FrameBuilder{}.u32(0xFFFFFFFFU).bytes, "truncated");
    bad_frame(FrameBuilder{}.u32(0).u32(0xFFFFFFFFU).bytes, "truncated");
    bad_frame(FrameBuilder{}.u32(0).u32(0).u32(0xFFFFFFFFU).bytes, "truncated");
    bad_frame(FrameBuilder{}.u32(0).u32(0).u32(0).u32(0xFFFFFFFFU).bytes, "truncated");
}

TEST_CASE("rustgen frame: bad options, an unresolved schema and a bad profile each have a status") {
    const auto none = run_frame(frame_for(kFrameSchema, {false, false, "crate", ""}));
    CHECK(none.status == FrameStatus::kBadFrame);
    CHECK(none.text == "error: the arena and the streaming decoders are both turned off");

    const auto missing = run_frame(frame_for(R"(syntax = "proto3"; import "b.proto";)"));
    CHECK(missing.status == FrameStatus::kResolveError);
    CHECK(missing.text ==
          "a.proto:1:27: error: cannot find 'b.proto'\n"
          "note: include the directory this import path is relative to");

    // A profile's errors name it; a line given on its own has no location.
    const auto profile =
        run_frame(frame_for(kFrameSchema, {true, false, "crate", "# lean\ndrop t.Nope\n"}));
    CHECK(profile.status == FrameStatus::kModesError);
    CHECK(profile.text == "p.modes:2:6: error: no field or type named 't.Nope'");
    FrameOptions single;
    single.lines = {{"drop", "t.M"}, {"raw", "t.M"}};
    const auto clash = run_frame(frame_for(kFrameSchema, single));
    CHECK(clash.status == FrameStatus::kModesError);
    CHECK(clash.text == "error: 't.M' is already dropped");
    single.lines = {{"keep", "t.M.x"}};
    CHECK(run_frame(frame_for(kFrameSchema, single)).text ==
          "error: unknown profile directive 'keep'");
}

TEST_CASE("rustgen frame: a decode profile needs the arena decoder") {
    FrameOptions stream_only;
    stream_only.arena = false;
    stream_only.stream = true;
    REQUIRE(run_frame(frame_for(kFrameSchema, stream_only)).status == FrameStatus::kOk);
    // A profile, a line and the flag for every message, each refused with the streaming decoder
    // alone and accepted next to the arena decoder.
    FrameOptions with_profile = stream_only;
    with_profile.modes = "drop t.M.x\n";
    FrameOptions with_line = stream_only;
    with_line.lines = {{"unknown-fields", "t.M"}};
    FrameOptions with_unknown_all = stream_only;
    with_unknown_all.unknown_all = true;
    for (FrameOptions options : {with_profile, with_line, with_unknown_all}) {
        const auto refused = run_frame(frame_for(kFrameSchema, options));
        CHECK(refused.status == FrameStatus::kBadFrame);
        CHECK(refused.text ==
              "error: a decode profile applies only to the arena decoder, which is turned off");
        options.arena = true;
        CHECK(run_frame(frame_for(kFrameSchema, options)).status == FrameStatus::kOk);
    }
}

TEST_CASE("rustgen frame: warnings come ahead of the generated code") {
    const auto result = run_frame(frame_for(R"(syntax = "proto2"; package t;
        message M { option message_set_wire_format = true; extensions 4 to max; })"));
    REQUIRE(result.status == FrameStatus::kOk);
    CHECK(result.warnings ==
          "a.proto:2:17: warning: 't.M' uses the MessageSet wire format, so all of it decodes as "
          "unknown fields\n");
    const Output output = split_output(rapidproto::rustgen::frame_output(result));
    CHECK(output.warnings == result.warnings);
    CHECK(output.code == result.text);
    // No warnings: an empty section, still with its length.
    const auto plain = rapidproto::rustgen::frame_output(run_frame(frame_for(kFrameSchema)));
    CHECK(split_output(plain).warnings.empty());
}

TEST_CASE("rustgen frame: the output names the sources the resolver read") {
    // `a.proto` imports `b.proto` and a well-known type, which the frame doesn't carry; `c.proto`
    // is offered and never imported.
    FrameBuilder frame;
    frame.u32(1).str("a.proto");
    frame.u32(3);
    frame.str("a.proto").str(R"(syntax = "proto3"; package t;
        import "b.proto"; import "google/protobuf/empty.proto";
        message A { B b = 1; google.protobuf.Empty e = 2; })");
    frame.str("b.proto").str(R"(syntax = "proto3"; package t; message B {})");
    frame.str("c.proto").str(R"(syntax = "proto3"; package t; message C {})");
    frame.u32(0).u32(0).u8(false).u8(true).u8(false).u8(false).str("crate");

    const auto result = run_frame(frame.bytes);
    REQUIRE(result.status == FrameStatus::kOk);
    CHECK(result.sources_read == "a.proto\nb.proto\n");
    const Output output = split_output(rapidproto::rustgen::frame_output(result));
    CHECK(output.warnings.empty());
    CHECK(output.sources_read == result.sources_read);
    CHECK(output.code == result.text);
}

TEST_CASE("rustgen frame: the module path is a path from the crate root") {
    for (const std::string_view good : {"crate", "crate::a", "crate::a::_b1::r#type"}) {
        CAPTURE(good);
        const FrameOptions options{true, true, good, ""};
        CHECK(run_frame(frame_for(kFrameSchema, options)).status == FrameStatus::kOk);
    }
    for (const std::string_view bad : {"",
                                       "a",
                                       "::a",
                                       "crates",
                                       "crate::",
                                       "crate::a::",
                                       "crate:a",
                                       "crate::::a",
                                       "crate::1a",
                                       "crate::a-b",
                                       "crate::a b",
                                       "crate::r#",
                                       "crate::r#1a",
                                       "self::a",
                                       "super::a",
                                       "crate::_",
                                       "crate::self",
                                       "crate::super",
                                       "crate::crate",
                                       "crate::Self",
                                       "crate::r#_",
                                       "crate::r#self",
                                       "crate::r#crate",
                                       "crate::r#super",
                                       "crate::é",
                                       "crate::a\n"}) {
        CAPTURE(bad);
        const FrameOptions options{true, true, bad, ""};
        const auto result = run_frame(frame_for(kFrameSchema, options));
        CHECK(result.status == FrameStatus::kBadFrame);
        CHECK(has(result.text, "must be `crate` or a path from it of ASCII identifiers"));
    }
}

TEST_CASE("rustgen frame: generated paths and macro names start from the module path") {
    constexpr std::string_view kSchema = R"(syntax = "proto3"; package p;
        enum E { A = 0; }
        message Child { int32 v = 1; }
        message Parent { Child child = 1; E e = 2; string s = 3; })";

    const FrameOptions nested{true, true, "crate::a::r#type", ""};
    const std::string out = run_frame(frame_for(kSchema, nested)).text;
    CHECK(has(out, "const _: () = crate::a::r#type::rp_check::C;"));
    CHECK(has(out, "pub(in crate::a::r#type::arena) fn rp_decode_into<'id>("));
    CHECK(has(out, "child: crate::a::r#type::arena::p::Child<'a>,"));
    CHECK(has(out, "fn on_child(&mut self, value: crate::a::r#type::stream::p::Child<'a>)"));
    CHECK(has(out, "fn on_e(&mut self, value: crate::a::r#type::common::p::E)"));
    CHECK(has(out, "macro_rules! __rp_1a4type_1p6Parent {"));
    CHECK(has(out,
              "$crate::a::r#type::rp_rt::stream_visitor!("
              "$crate::a::r#type::stream::p::ParentVisitor<'rp_a>, [$($f),*], [], "
              "$($f [$crate::a::r#type::stream::p::parent_stream!(@r bound 'rp_a $f)] "));
    CHECK(has(out, "on_child: $crate::a::r#type::stream::p::Child<$l>} };"));
    CHECK(has(out, "on_e: $crate::a::r#type::common::p::E} };"));
    CHECK(has(out, "on_s: $crate::a::r#type::rp_rt::ProtoStr<$l>} };"));

    const std::string root = run_frame(frame_for(kSchema, {true, true, "crate", ""})).text;
    CHECK(has(root, "const _: () = crate::rp_check::C;"));
    CHECK(has(root, "child: crate::arena::p::Child<'a>,"));
    CHECK(has(root, "macro_rules! __rp__1p6Parent {"));
}

TEST_CASE("rustgen frame: Serialize impls are opt-in, and no output reads a cargo feature") {
    constexpr std::string_view kSchema =
        R"(syntax = "proto3"; package t; enum E { A = 0; } message M { E e = 1; })";

    const auto plain = run_frame(frame_for(kSchema, {true, true, "crate", ""}));
    REQUIRE(plain.status == FrameStatus::kOk);
    CHECK_FALSE(has(plain.text, "serde"));
    CHECK_FALSE(has(plain.text, "feature"));

    const auto serde = run_frame(frame_for(kSchema, {true, true, "crate", "", /*serde=*/true}));
    REQUIRE(serde.status == FrameStatus::kOk);
    CHECK(has(serde.text, "impl ::rapidproto::serde::Serialize for E {"));
    CHECK(has(serde.text, "impl<'a> ::rapidproto::serde::Serialize for M<'a> {"));
    CHECK_FALSE(has(serde.text, "feature"));
}
