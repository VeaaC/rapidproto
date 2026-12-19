// Tests for the shared common header (`codegen::emit_common_header`) and the name table's
// `model_namespace` hook. The common header holds a schema's enums for both decoders under
// `<prefix>::common`, top-level ones directly and nested ones through the namespace mirror.
// `model_namespace` is the root each decoder's messages sit under (`<prefix>::arena` or
// `<prefix>::stream`), which lets the two coexist in one translation unit. The arena and
// streaming golden tests and test_coexistence.cpp cover the decoders' use of both; this file
// tests them on their own.

#include <catch_amalgamated.hpp>

#include "golden_file.hpp"

#include <string>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

// Resolves and analyzes `dir/entry` and its import closure; the entry is `set.files.back()`.
ResolvedFileSet resolve_set(const std::string& dir, const std::string& entry) {
    ResolverConfig config;
    config.include_paths = {dir};
    auto resolved = resolve(dir + "/" + entry, config);
    REQUIRE(resolved.is_ok());
    ResolvedFileSet set = std::move(resolved).value();
    REQUIRE(analyze(set).is_ok());
    return set;
}

std::string common_header(const std::string& dir, const std::string& entry) {
    const ResolvedFileSet set = resolve_set(dir, entry);
    const codegen::CppNameTable names =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kArenaRoot));
    return codegen::emit_common_header(set.files.back(), names);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): golden name vs content, distinct roles
void check_golden(const std::string& name, const std::string& actual) {
    test::check_golden(std::string(RAPIDPROTO_COMMON_GOLDEN_DIR) + "/" + name + ".rp.common.hpp",
                       name, actual);
}

}  // namespace

TEST_CASE("common-header: golden output (enums + import includes)", "[common]") {
    const std::string corpus = RAPIDPROTO_CORPUS_DIR;
    check_golden("proto2", common_header(corpus, "proto2.proto"));  // top-level enum (proto2)
    check_golden("proto3", common_header(corpus, "proto3.proto"));  // top-level enum (proto3)
    // editions2023 has a top-level enum and a nested one; the common header defines both, the
    // nested one in the namespace mirror.
    check_golden("editions2023", common_header(corpus, "editions2023.proto"));
    check_golden("naming",
                 common_header(corpus, "naming.proto"));  // enum-value dedup in the common hdr
    // Cross-file: main imports dep and forward, so its common header includes theirs; dep is an
    // imported file's own common header (its top-level enum is shared across the closure).
    check_golden("main", common_header(corpus + "/imports", "main.proto"));
    check_golden("dep", common_header(corpus + "/imports", "dep.proto"));
}

TEST_CASE("common-header: identical whichever model asked for it", "[common]") {
    // The header both decoders include must not depend on which one asked for it, and comparing
    // the text pins that. The enum-name checks elsewhere in this file compare resolved names,
    // which would still match if the includes, the namespace or the mirror's shape differed.
    //
    // The schemas have a top-level enum, a nested one (the mirror) and imports, so the comparison
    // reaches every part of the header.
    const std::string corpus = RAPIDPROTO_CORPUS_DIR;
    const std::vector<std::pair<std::string, std::string>> schemas = {
        {corpus, "editions2023.proto"},
        {corpus, "naming.proto"},
        {corpus, "proto2.proto"},
        {corpus + "/imports", "main.proto"}};
    for (const auto& [dir, entry] : schemas) {
        INFO("schema " << entry);
        const ResolvedFileSet set = resolve_set(dir, entry);
        const std::string prefix = codegen::effective_ns_prefix({});
        const std::string from_arena = codegen::emit_common_header(
            set.files.back(), codegen::build_cpp_names(set.files.back(), set.files, prefix,
                                                       std::string(codegen::kArenaRoot)));
        const std::string from_stream = codegen::emit_common_header(
            set.files.back(), codegen::build_cpp_names(set.files.back(), set.files, prefix,
                                                       std::string(codegen::kStreamRoot)));
        CHECK(from_arena == from_stream);
        // Two empty strings compare equal too, so the header must also carry the shared root, and
        // it names neither model root.
        CHECK(from_arena.find("namespace rp::common") != std::string::npos);
        CHECK(from_arena.find("rp::arena") == std::string::npos);
        CHECK(from_arena.find("rp::stream") == std::string::npos);
    }
}

TEST_CASE("naming: same-package files share one dedup scope, and real names win", "[common]") {
    // escdedup_a declares `enum decode`, which is reserved (the decoders have a static `decode()`)
    // and sanitizes onto `decode_`, the name escdedup_b gives a message.
    const ResolvedFileSet set =
        resolve_set(std::string(RAPIDPROTO_CORPUS_DIR) + "/imports", "escdedup_a.proto");
    const codegen::CppNameTable names =
        codegen::build_cpp_names(set.files.back(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kArenaRoot));
    const std::string enum_name = codegen::cpp_type_name(names, ".escdedup.decode");
    const std::string message_name = codegen::cpp_type_name(names, ".escdedup.decode_");
    INFO("enum -> " << enum_name << ", message -> " << message_name);
    CHECK(enum_name != message_name);
    // The literal identifier keeps its spelling, and the escaped one moves on.
    CHECK(message_name == "::rp::arena::escdedup::decode_");
    CHECK(enum_name == "::rp::common::escdedup::decode__");

    // ...and that doesn't depend on the order the files are indexed in, so one schema always gets
    // one set of C++ names.
    std::vector<FileNode> reversed(set.files.rbegin(), set.files.rend());
    const codegen::CppNameTable flipped =
        codegen::build_cpp_names(reversed.front(), reversed, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kArenaRoot));
    CHECK(codegen::cpp_type_name(flipped, ".escdedup.decode") == enum_name);
    CHECK(codegen::cpp_type_name(flipped, ".escdedup.decode_") == message_name);

    // ...nor on the model. The dedup scope is keyed on the package namespace so the two models
    // agree: the enum is emitted once, into the shared common header, and the streaming decoder's
    // references to it must match.
    const codegen::CppNameTable streamed =
        codegen::build_cpp_names(set.files.back(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kStreamRoot));
    CHECK(codegen::cpp_type_name(streamed, ".escdedup.decode") == enum_name);
}

TEST_CASE("common-header: model_namespace nests messages, not enums", "[common]") {
    const ResolvedFileSet set = resolve_set(RAPIDPROTO_CORPUS_DIR, "proto3.proto");
    const FileNode& file = set.files.back();
    REQUIRE_FALSE(file.messages.empty());
    REQUIRE_FALSE(file.enums.empty());
    const std::string msg_fqn = file.messages.front().fqn;
    const std::string enum_fqn = file.enums.front().fqn;

    // model_namespace = "stream": the top-level message nests under ::stream::; the enum does not.
    const codegen::CppNameTable nested =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kStreamRoot));
    CHECK(codegen::cpp_type_name(nested, msg_fqn).find("::stream::") != std::string::npos);
    CHECK(codegen::cpp_type_name(nested, enum_fqn).find("::stream::") == std::string::npos);

    // The arena root: messages sit under `<prefix>::arena::<pkg>`, and the enum stays at
    // `<prefix>::common::<pkg>`, the same from either model.
    const codegen::CppNameTable plain =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kArenaRoot));
    CHECK(codegen::cpp_type_name(plain, msg_fqn).find("::arena::") != std::string::npos);
    CHECK(codegen::cpp_type_name(nested, enum_fqn) == codegen::cpp_type_name(plain, enum_fqn));

    // `--namespace-prefix` wraps the roots: `::acme::stream::p3::Msg`, and the enum at
    // `::acme::common::p3::State`, outside the model roots, so the two models alias one type.
    const codegen::CppNameTable prefixed =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix("acme"),
                                 std::string(codegen::kStreamRoot));
    CHECK(codegen::cpp_type_name(prefixed, msg_fqn).rfind("::acme::stream::p3::", 0) == 0);
    CHECK(codegen::cpp_type_name(prefixed, enum_fqn).rfind("::acme::common::p3::", 0) == 0);
    CHECK(codegen::cpp_type_name(prefixed, enum_fqn).find("::stream::") == std::string::npos);
}

TEST_CASE("common-header: model_namespace nests every message (incl. imported), never an enum",
          "[common]") {
    // Across an import closure (main imports dep and forward): with "stream", every top-level
    // message, imported ones included, nests under `::stream::`, and no top-level enum does, so the
    // two models share one enum type per schema.
    const ResolvedFileSet set =
        resolve_set(std::string(RAPIDPROTO_CORPUS_DIR) + "/imports", "main.proto");
    const codegen::CppNameTable names =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kStreamRoot));
    for (const FileNode& file : set.files) {
        for (const auto& message : file.messages) {
            INFO("message " << message.fqn);
            CHECK(codegen::cpp_type_name(names, message.fqn).find("::stream::") !=
                  std::string::npos);
        }
        for (const auto& node : file.enums) {
            INFO("top-level enum " << node.fqn);
            CHECK(codegen::cpp_type_name(names, node.fqn).find("::stream::") == std::string::npos);
        }
    }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat sweep over every nested enum
TEST_CASE("common-header: a nested enum is shared, mirrored under the common root", "[common]") {
    // A nested enum is defined once, in the common header's namespace mirror, and aliased into
    // each model, so its absolute name carries the common root and is the same whichever model
    // asked.
    const ResolvedFileSet set = resolve_set(RAPIDPROTO_CORPUS_DIR, "editions2023.proto");
    const codegen::CppNameTable stream_names =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kStreamRoot));
    const codegen::CppNameTable arena_names =
        codegen::build_cpp_names(set.files.front(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kArenaRoot));
    bool saw_nested_enum = false;
    for (const FileNode& file : set.files) {
        for (const auto& message : file.messages) {
            for (const auto& nested_enum : message.enums) {
                INFO("nested enum " << nested_enum.fqn);
                const std::string from_stream =
                    codegen::cpp_type_name(stream_names, nested_enum.fqn);
                CHECK(from_stream.find("::common::") != std::string::npos);
                CHECK(from_stream.find("::stream::") == std::string::npos);
                CHECK(from_stream == codegen::cpp_type_name(arena_names, nested_enum.fqn));
                saw_nested_enum = true;
            }
        }
    }
    CHECK(
        saw_nested_enum);  // editions2023 must contain a nested enum for this test to mean anything
}
