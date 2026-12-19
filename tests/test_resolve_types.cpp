#include <catch_amalgamated.hpp>

#include "parse_helpers.hpp"

#include <string>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

FileNode parse_only(std::string src) {
    return test::parse_file_ok(std::move(src));
}

// Build a ResolvedFileSet from (canonical-name, source) pairs and run FQN computation, leaving it
// ready for resolve_types. Imports in a source must reference the other files by their names here.
ResolvedFileSet make_set(std::vector<std::pair<std::string, std::string>> files) {
    ResolvedFileSet set;
    for (auto& [name, src] : files) {
        FileNode file = parse_only(src);
        file.filename = name;
        set.file_index[name] = set.files.size();
        set.files.push_back(std::move(file));
    }
    compute_fqns(set);
    return set;
}

ResolvedFileSet one(std::string src) {
    return make_set({{"a.proto", std::move(src)}});
}

// The encoding the full analysis gives the first field of the first message, a repeated enum.
RepeatedEncoding repeated_enum_encoding(std::string src) {
    ResolvedFileSet set = one(std::move(src));
    REQUIRE(analyze(set).is_ok());
    const FieldNode& f = set.files[0].messages[0].fields[0];
    REQUIRE(f.is_enum_type);
    return f.repeated_encoding;
}

}  // namespace

TEST_CASE("types: a relative reference in the same message scope") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message M { N n = 1; message N {} }
    )");
    auto table = resolve_types(set);
    REQUIRE(table.is_ok());
    const FieldNode& f = set.files[0].messages[0].fields[0];
    CHECK(f.resolved_type_fqn == ".pkg.M.N");
    CHECK(f.is_message_type);
    CHECK_FALSE(f.is_enum_type);
}

TEST_CASE("types: a relative reference resolves in a parent scope") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message Outer {
            message Inner { Sibling s = 1; }
            message Sibling {}
        }
    )");
    REQUIRE(resolve_types(set).is_ok());
    const FieldNode& f = set.files[0].messages[0].nested_messages[0].fields[0];
    CHECK(f.resolved_type_fqn == ".pkg.Outer.Sibling");  // found in the parent (Outer) scope
}

TEST_CASE("types: an absolute reference") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message M { .pkg.Other o = 1; }
        message Other {}
    )");
    REQUIRE(resolve_types(set).is_ok());
    CHECK(set.files[0].messages[0].fields[0].resolved_type_fqn == ".pkg.Other");
}

TEST_CASE("types: enum references and scalar skipping") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message M { Color c = 1; int32 n = 2; enum Color { UNSET = 0; } }
    )");
    REQUIRE(resolve_types(set).is_ok());
    const FieldNode& c = set.files[0].messages[0].fields[0];
    CHECK(c.resolved_type_fqn == ".pkg.M.Color");
    CHECK(c.is_enum_type);
    CHECK_FALSE(c.is_message_type);
    const FieldNode& n = set.files[0].messages[0].fields[1];
    CHECK(n.resolved_type_fqn.empty());  // scalar: not resolved
    CHECK_FALSE(n.is_message_type);
    CHECK_FALSE(n.is_enum_type);
}

TEST_CASE("types: a map value type is resolved (key stays scalar)") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message M { map<string, V> m = 1; message V {} }
    )");
    REQUIRE(resolve_types(set).is_ok());
    const MapFieldNode& m = set.files[0].messages[0].map_fields[0];
    CHECK(m.resolved_value_type_fqn == ".pkg.M.V");
    CHECK(m.value_is_message);
}

TEST_CASE("types: a message-typed map key is rejected") {
    // The parser accepts any key type; analysis must reject a non-scalar key so it never reaches a
    // code generator (which assumes a scalar key).
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message M { map<V, string> m = 1; message V {} }
    )");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "'V' cannot be a map key");
    REQUIRE(table.error().note.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(table.error().note->message == "change the key to an integer, bool or string type");
}

TEST_CASE("types: a float map key is rejected (only integral/string keys are valid)") {
    ResolvedFileSet set =
        one(R"(syntax = "proto3"; package pkg; message M { map<float, string> m = 1; })");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "'float' cannot be a map key");
}

TEST_CASE("types: an unknown type name fails") {
    ResolvedFileSet set = one(R"(syntax = "proto3"; package pkg; message M { Nope x = 1; })");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "unknown type 'Nope' in message 'pkg.M'");
}

TEST_CASE("types: an unresolved map value type fails") {
    ResolvedFileSet set =
        one(R"(syntax = "proto3"; package pkg; message M { map<string, Nope> m = 1; })");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "unknown type 'Nope' in message 'pkg.M'");
}

TEST_CASE("types: an unknown extendee, or extension field type, fails") {
    ResolvedFileSet set =
        one(R"(syntax = "proto2"; package pkg; extend Nope { optional int32 x = 100; })");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "unknown type 'Nope'");

    // An extension field's own type is named by the extension, which has no message to be in.
    ResolvedFileSet field = one(R"(
        syntax = "proto2"; package pkg;
        message T { extensions 100 to max; }
        extend T { optional Nope x = 100; }
    )");
    auto field_table = resolve_types(field);
    REQUIRE(field_table.is_err());
    CHECK(field_table.error().message == "unknown type 'Nope' in extension 'pkg.x'");
}

// --- imports / visibility ---------------------------------------------------

TEST_CASE("types: a reference into a directly imported file") {
    ResolvedFileSet set = make_set({
        {"a.proto",
         R"(syntax = "proto3"; package a; import "b.proto"; message A { b.B field = 1; })"},
        {"b.proto", R"(syntax = "proto3"; package b; message B {})"},
    });
    REQUIRE(resolve_types(set).is_ok());
    CHECK(set.files[0].messages[0].fields[0].resolved_type_fqn == ".b.B");
}

TEST_CASE("types: a reference into a non-imported file fails") {
    ResolvedFileSet set = make_set({
        {"a.proto", R"(syntax = "proto3"; package a; message A { b.B field = 1; })"},  // no import
        {"b.proto", R"(syntax = "proto3"; package b; message B {})"},
    });
    SourceRegistry registry;
    set.files[0].source = registry.add("a.proto", std::string());
    set.files[1].source = registry.add("b.proto", std::string());
    auto table = resolve_types(set);
    REQUIRE(table.is_err());  // B exists but is not visible to a.proto
    CHECK(table.error().message == "'b.B' is in a file that isn't imported here");
    // The note points at the definition, so it names the file the way diagnostics do.
    REQUIRE(table.error().note.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(registry.filename(table.error().note->source) == "b.proto");
    CHECK(table.error().note->byte_offset ==
          std::string(R"(syntax = "proto3"; package b; message B {})").find("B {}"));
    CHECK(table.error().note->message == "import this file to use it");
    // NOLINTEND(bugprone-unchecked-optional-access)

    // An `import option` file supplies options only, and the message says so.
    ResolvedFileSet option_set = make_set({
        {"a.proto",
         R"(edition = "2024"; package a; import option "b.proto"; message A { b.B f = 1; })"},
        {"b.proto", R"(edition = "2024"; package b; message B {})"},
    });
    auto option_table = resolve_types(option_set);
    REQUIRE(option_table.is_err());
    CHECK(option_table.error().message == "'b.B' is in a file imported with 'import option'");
    REQUIRE(option_table.error().note.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(option_table.error().note->message == "remove 'option' from the import of this file");
}

TEST_CASE("types: a transitively public-imported type is visible") {
    ResolvedFileSet set = make_set({
        {"a.proto",
         R"(syntax = "proto3"; package a; import "b.proto"; message A { c.C field = 1; })"},
        {"b.proto", R"(syntax = "proto3"; package b; import public "c.proto"; message B {})"},
        {"c.proto", R"(syntax = "proto3"; package c; message C {})"},
    });
    // a imports b; b publicly imports c -> C is visible to a.
    REQUIRE(resolve_types(set).is_ok());
    CHECK(set.files[0].messages[0].fields[0].resolved_type_fqn == ".c.C");
}

TEST_CASE("types: a NON-public transitive import is not visible") {
    ResolvedFileSet set = make_set({
        {"a.proto",
         R"(syntax = "proto3"; package a; import "b.proto"; message A { c.C field = 1; })"},
        {"b.proto",
         R"(syntax = "proto3"; package b; import "c.proto"; message B {})"},  // not public
        {"c.proto", R"(syntax = "proto3"; package c; message C {})"},
    });
    auto table = resolve_types(set);
    REQUIRE(table.is_err());  // c is imported by b but not re-exported, so invisible to a
}

// --- post-resolution fixup --------------------------------------------------

TEST_CASE("types: proto3 message-typed field without optional gets explicit presence") {
    ResolvedFileSet set = one(R"(syntax = "proto3"; package pkg; message M { M self = 1; })");
    REQUIRE(resolve_types(set).is_ok());
    const FieldNode& f = set.files[0].messages[0].fields[0];
    CHECK(f.is_message_type);
    CHECK(f.presence == FieldPresence::Explicit);  // fixed up from the parse-time Implicit
}

TEST_CASE("types: proto3 enum-typed field stays implicit") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg; message M { E e = 1; enum E { Z = 0; } }
    )");
    REQUIRE(resolve_types(set).is_ok());
    const FieldNode& f = set.files[0].messages[0].fields[0];
    CHECK(f.is_enum_type);
    CHECK(f.presence == FieldPresence::Implicit);  // enums keep implicit presence in proto3
}

TEST_CASE("types: a repeated message field is expanded") {
    ResolvedFileSet set = one(
        R"(syntax = "proto3"; package pkg; message M { repeated Item items = 1; message Item {} })");
    REQUIRE(resolve_types(set).is_ok());
    const FieldNode& f = set.files[0].messages[0].fields[0];
    CHECK(f.is_message_type);
    CHECK(f.repeated_encoding == RepeatedEncoding::Expanded);
}

// Unlike a message, an enum is packable: the full analysis gives a repeated enum the syntax
// default, the [packed] option or the editions feature, as for a numeric scalar.
TEST_CASE("types: a repeated enum takes the syntax default encoding") {
    CHECK(repeated_enum_encoding(
              R"(syntax = "proto3"; enum E { A = 0; } message M { repeated E e = 1; })") ==
          RepeatedEncoding::Packed);
    CHECK(repeated_enum_encoding(
              R"(syntax = "proto2"; enum E { A = 0; } message M { repeated E e = 1; })") ==
          RepeatedEncoding::Expanded);
}

TEST_CASE("types: [packed] sets a repeated enum's encoding") {
    CHECK(repeated_enum_encoding(R"(syntax = "proto2"; enum E { A = 0; }
                                    message M { repeated E e = 1 [packed = true]; })") ==
          RepeatedEncoding::Packed);
    CHECK(repeated_enum_encoding(R"(syntax = "proto3"; enum E { A = 0; }
                                    message M { repeated E e = 1 [packed = false]; })") ==
          RepeatedEncoding::Expanded);
}

TEST_CASE("types: the editions feature sets a repeated enum's encoding") {
    CHECK(repeated_enum_encoding(
              R"(edition = "2023"; enum E { A = 0; } message M { repeated E e = 1; })") ==
          RepeatedEncoding::Packed);
    CHECK(repeated_enum_encoding(R"(edition = "2023"; enum E { A = 0; } message M {
                                    repeated E e = 1 [features.repeated_field_encoding = EXPANDED];
                                    })") == RepeatedEncoding::Expanded);
}

// --- symbol table + extension registry --------------------------------------

TEST_CASE("types: analyze() composes resolution + interpretation and returns the symbol table") {
    ResolvedFileSet set = make_set({{"a.proto", R"(
        syntax = "proto2";
        package pkg;
        message M {
            optional Inner child = 1;
            optional int32 n = 2 [default = 9];
            message Inner {}
        }
    )"}});
    auto table = analyze(set);  // runs features -> fqns -> types -> interpret
    REQUIRE(table.is_ok());
    const MessageNode& m = set.files[0].messages[0];
    CHECK(m.fields[0].resolved_type_fqn == ".pkg.M.Inner");  // type resolution
    CHECK(m.fields[0].is_message_type);
    CHECK(m.fields[1]
              .default_value.has_value());  // option interpretation ran (value in test_interpret)
    CHECK(table.value().symbols.at(".pkg.M.Inner") == SymbolKind::Message);
}

TEST_CASE("types: analyze() applies the editions feature then the message-presence fixup") {
    ResolvedFileSet set = make_set({{"a.proto", R"(
        edition = "2023";
        package pkg;
        option features.field_presence = IMPLICIT;
        message M { int32 scalar = 1; M child = 2; }
    )"}});
    REQUIRE(analyze(set).is_ok());
    const MessageNode& m = set.files[0].messages[0];
    CHECK(m.fields[0].presence == FieldPresence::Implicit);  // feature pass
    CHECK(m.fields[1].presence ==
          FieldPresence::Explicit);  // type resolution promotes message-typed
}

TEST_CASE("types: the symbol table records every message and enum FQN with its kind") {
    ResolvedFileSet set = one(R"(
        syntax = "proto3"; package pkg;
        message M { message Inner {} enum E { Z = 0; } }
    )");
    auto table = resolve_types(set);
    REQUIRE(table.is_ok());
    CHECK(table.value().symbols.at(".pkg.M") == SymbolKind::Message);
    CHECK(table.value().symbols.at(".pkg.M.Inner") == SymbolKind::Message);
    CHECK(table.value().symbols.at(".pkg.M.E") == SymbolKind::Enum);
}

TEST_CASE("types: a group field resolves to its synthesized message (preserving delimited)") {
    ResolvedFileSet set = one(R"(
        syntax = "proto2"; package pkg;
        message M { optional group G = 1 { optional int32 v = 2; } }
    )");
    REQUIRE(resolve_types(set).is_ok());
    const FieldNode& g = set.files[0].messages[0].fields[0];
    CHECK(g.is_group);
    CHECK(g.is_message_type);
    CHECK(g.resolved_type_fqn == ".pkg.M.G");
    CHECK(g.message_encoding == MessageEncoding::Delimited);  // survives resolution
}

TEST_CASE("types: weak imports are visible (weak only affects linking)") {
    ResolvedFileSet set = make_set({
        {"a.proto",
         R"(syntax = "proto3"; package a; import weak "b.proto"; message A { b.B f = 1; })"},
        {"b.proto", R"(syntax = "proto3"; package b; message B {})"},
    });
    REQUIRE(resolve_types(set).is_ok());
    CHECK(set.files[0].messages[0].fields[0].resolved_type_fqn == ".b.B");
}

TEST_CASE("types: extending a non-message fails") {
    ResolvedFileSet set = one(R"(
        syntax = "proto2"; package pkg;
        enum E { Z = 0; }
        extend E { optional int32 x = 1; }
    )");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "cannot extend enum 'pkg.E'");

    ResolvedFileSet scalar = one(R"(syntax = "proto2"; extend int32 { optional int32 x = 1; })");
    auto scalar_table = resolve_types(scalar);
    REQUIRE(scalar_table.is_err());
    CHECK(scalar_table.error().message == "cannot extend 'int32'");
}

TEST_CASE("types: a cross-file extension with a message-typed extension field") {
    ResolvedFileSet set = make_set({
        {"a.proto",
         R"(syntax = "proto2"; package a; import "b.proto";
            message Payload {}
            extend b.Target { optional Payload p = 100; })"},
        {"b.proto", R"(syntax = "proto2"; package b; message Target { extensions 100 to max; })"},
    });
    auto table = resolve_types(set);
    REQUIRE(table.is_ok());
    REQUIRE(table.value().extensions.count({".b.Target", 100}) == 1);  // keyed by imported FQN
    const FieldNode* ext = table.value().extensions.at({".b.Target", 100});
    CHECK(ext->name == "p");
    CHECK(ext->is_message_type);  // the extension field's own type is resolved
    CHECK(ext->resolved_type_fqn == ".a.Payload");
}

TEST_CASE("types: the extension registry keys on (extendee FQN, number)") {
    ResolvedFileSet set = one(R"(
        syntax = "proto2"; package pkg;
        message Target { extensions 100 to max; }
        extend Target { optional int32 ext_a = 100; optional string ext_b = 101; }
    )");
    auto table = resolve_types(set);
    REQUIRE(table.is_ok());
    const SymbolTable& t = table.value();
    REQUIRE(t.extensions.count({".pkg.Target", 100}) == 1);
    REQUIRE(t.extensions.count({".pkg.Target", 101}) == 1);
    CHECK(t.extensions.at({".pkg.Target", 100})->name == "ext_a");
    CHECK(t.extensions.at({".pkg.Target", 101})->name == "ext_b");
}

TEST_CASE("types: a duplicate extension number is rejected") {
    // Two extensions of the same message at the same number collide; protoc rejects this, so analysis
    // does too rather than silently last-winning.
    ResolvedFileSet set = one(R"(
        syntax = "proto2"; package pkg;
        message Target { extensions 100 to 200; }
        extend Target { optional int32 a = 100; optional int32 b = 100; }
    )");
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message ==
          "extension number 100 of 'pkg.Target' is already used by 'pkg.a'");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of CHECKs
TEST_CASE("types: a duplicate type FQN is rejected") {
    // Two definitions of one FQN (invalid input protoc rejects) would otherwise split the truth
    // between the last-wins symbol map and the first-wins node index, surfacing later as a baffling
    // duplicate-class error in generated code -- so analysis fails with a clear schema error.
    const std::string src = R"(
        syntax = "proto3"; package pkg;
        message M { int32 a = 1; }
        message M { int32 b = 1; }
    )";
    ResolvedFileSet set = one(src);
    auto table = resolve_types(set);
    REQUIRE(table.is_err());
    CHECK(table.error().message == "'pkg.M' is defined twice");
    // At the second definition's name, with a note at the first.
    CHECK(table.error().byte_offset == src.rfind("M {"));
    REQUIRE(table.error().note.has_value());
    // NOLINTBEGIN(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(table.error().note->byte_offset == src.find("M {"));
    CHECK(table.error().note->message == "the first definition is here");
    // NOLINTEND(bugprone-unchecked-optional-access)

    // The same in source order when the enum comes first: messages are collected before enums.
    const std::string enum_first = R"(
        syntax = "proto3"; package pkg;
        enum E { Z = 0; }
        message E {}
    )";
    ResolvedFileSet enum_set = one(enum_first);
    auto enum_table = resolve_types(enum_set);
    REQUIRE(enum_table.is_err());
    CHECK(enum_table.error().byte_offset == enum_first.find("E {}"));
    REQUIRE(enum_table.error().note.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(enum_table.error().note->byte_offset == enum_first.find("E {"));

    // Cross-file duplicates (same package, two files) are caught by the same check.
    ResolvedFileSet two_files = make_set({
        {"a.proto", "syntax = \"proto3\"; package pkg; message Dup { int32 a = 1; }"},
        {"b.proto", "syntax = \"proto3\"; package pkg; message Dup { int32 b = 1; }"},
    });
    auto table2 = resolve_types(two_files);
    REQUIRE(table2.is_err());
    CHECK(table2.error().message == "'pkg.Dup' is defined twice");
}
