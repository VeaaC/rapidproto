// Tests for the field-modes core (rapidproto/arenagen/modes.hpp): the profile-file parser and
// the name resolution/validation that turns entries into a per-field selection. Layout and
// codegen consumption of the resolved modes are covered by the arena layout/generator suites.

#include <catch_amalgamated.hpp>

#include <string>
#include <utility>
#include <vector>

#include "parse_helpers.hpp"
#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source.hpp"
#include "rapidproto/source_id.hpp"
#include "temp_dir.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

// A schema exercising every resolution rule: nested types, oneofs, maps, required, and a type
// used by several fields.
constexpr const char* kSchema = R"(
    syntax = "proto2";
    package m;

    message Blob { optional bytes data = 1; }

    message Msg {
      optional int32 keep = 1;
      optional int32 debug = 2;
      repeated Blob blobs = 3;
      optional Blob one_blob = 4;
      required int32 must = 5;
      map<string, Blob> by_name = 6;
      oneof pick { int32 a = 7; Blob pick_blob = 11; }
      message Nested { optional Blob deep_blob = 1; optional int32 inner = 2; }
      optional Nested nested = 8;
      required Blob req_blob = 9;
      optional Hue hue = 10;
    }

    enum Hue { HUE_RED = 0; }
)";

struct Analyzed {
    ResolvedFileSet set;
    SymbolTable symbols;
};

Analyzed analyze_schema(const char* source = kSchema) {
    Analyzed out;
    FileNode file = test::parse_file_ok(source);
    file.filename = "modes.proto";
    out.set.file_index["modes.proto"] = 0;
    out.set.files.push_back(std::move(file));
    auto table = analyze(out.set);
    REQUIRE(table.is_ok());
    out.symbols = std::move(table).value();
    return out;
}

// Entries as the --drop and --raw flags give them.
arenagen::FieldModesSpec spec_of(std::vector<std::pair<arenagen::FieldMode, std::string>> entries) {
    arenagen::FieldModesSpec spec;
    for (auto& [mode, name] : entries) {
        spec.entries.push_back(
            {mode, std::move(name),
             arenagen::Origin::from_flag(mode == arenagen::FieldMode::Drop ? "--drop" : "--raw")});
    }
    return spec;
}

// Parse `text` as the profile file `p.modes` into `spec`; the rendered error, or "" on success.
std::string parse_profile(const std::string& text, arenagen::FieldModesSpec& spec) {
    SourceRegistry registry;
    auto parsed = arenagen::parse_modes_file(text, registry.add("p.modes", text), spec);
    return parsed.is_ok() ? std::string() : render_error(parsed.error(), registry);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): message FQN vs field name, distinct roles
const FieldNode* field_named(const Analyzed& a, const std::string& msg_fqn,
                             const std::string& name) {
    const MessageNode* msg = a.symbols.messages.at(msg_fqn);
    for (const FieldNode& field : msg->fields) {
        if (field.name == name) {
            return &field;
        }
    }
    return nullptr;
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("modes: file parser accepts directives, comments, and rejects malformed lines") {
    const std::string text = R"(
        # a decode profile
        name lean          # trailing comment
        drop m.Msg.debug
        raw  m.Blob
    )";
    SourceRegistry registry;
    const SourceId id = registry.add("p.modes", text);
    arenagen::FieldModesSpec spec;
    REQUIRE(arenagen::parse_modes_file(text, id, spec).is_ok());
    CHECK(spec.profile_name == "lean");
    REQUIRE(spec.entries.size() == 2);
    CHECK(spec.entries[0].mode == arenagen::FieldMode::Drop);
    CHECK(spec.entries[0].name == "m.Msg.debug");
    // The origin is the name's place in the file, so an error about it points there.
    CHECK(spec.entries[0].origin.source == id);
    CHECK(spec.entries[0].origin.byte_offset == text.find("m.Msg.debug"));
    CHECK(spec.entries[1].mode == arenagen::FieldMode::Raw);

    arenagen::FieldModesSpec bad;
    CHECK(parse_profile("shred m.Msg.debug\n", bad) ==
          "p.modes:1:1: error: unknown directive 'shred'\n"
          "note: start the line with 'drop', 'raw', 'unknown-fields' or 'name'");
    CHECK(parse_profile("drop\n", bad) == "p.modes:1:1: error: 'drop' needs a field or type");
    CHECK(parse_profile("unknown-fields\n", bad) ==
          "p.modes:1:1: error: 'unknown-fields' needs a message");
    CHECK(parse_profile("drop a b\n", bad) ==
          "p.modes:1:8: error: 'drop' takes one argument, a field or type");
    arenagen::FieldModesSpec renamed;
    CHECK(parse_profile("name x\nname y\n", renamed) ==
          "p.modes:2:6: error: profile already named 'x'\np.modes:1:6: note: named here");

    // A UTF-8 BOM is skipped, as in a schema.
    arenagen::FieldModesSpec bom;
    CHECK(parse_profile("\xEF\xBB\xBF"
                        "drop m.Msg.debug\n",
                        bom)
              .empty());
    REQUIRE(bom.entries.size() == 1);
    CHECK(bom.entries[0].mode == arenagen::FieldMode::Drop);
    // Columns still count from the file's first byte, as the schema lexer's do.
    CHECK(parse_profile("\xEF\xBB\xBF"
                        "drop\n",
                        bom) == "p.modes:1:4: error: 'drop' needs a field or type");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("modes: field and type entries resolve, with field-level precedence") {
    const Analyzed a = analyze_schema();
    const auto modes =
        arenagen::resolve_field_modes(spec_of({{arenagen::FieldMode::Drop, "m.Msg.debug"},
                                               {arenagen::FieldMode::Raw, "m.Blob"},
                                               // explicit field entry overrides the type-level raw:
                                               {arenagen::FieldMode::Drop, "m.Msg.one_blob"}}),
                                      a.set, a.symbols);
    REQUIRE(modes.is_ok());
    const arenagen::FieldModes& m = modes.value();
    CHECK(m.active());
    CHECK(m.fields.at(field_named(a, ".m.Msg", "debug")) == arenagen::FieldMode::Drop);
    CHECK(m.fields.at(field_named(a, ".m.Msg", "blobs")) == arenagen::FieldMode::Raw);  // via type
    CHECK(m.fields.at(field_named(a, ".m.Msg", "one_blob")) ==
          arenagen::FieldMode::Drop);  // field beats type
    CHECK(m.fields.at(field_named(a, ".m.Msg.Nested", "deep_blob")) ==
          arenagen::FieldMode::Raw);  // type entries reach any depth
    CHECK(m.fields.count(field_named(a, ".m.Msg", "keep")) == 0);
    CHECK(m.maps.empty());  // a type-level RAW silently leaves map<string, Blob> materialized
    CHECK(m.profile_id.size() == 16);  // content hash (no `name` given)
    // Type-level raw DOES apply to a required field (only drop is excluded there); the oneof
    // member is excluded for both modes.
    CHECK(m.fields.at(field_named(a, ".m.Msg", "req_blob")) == arenagen::FieldMode::Raw);
    bool oneof_member_selected = false;
    for (const auto& [node, mode] : m.fields) {
        oneof_member_selected |= node->name == "pick_blob";
    }
    CHECK_FALSE(oneof_member_selected);
}

TEST_CASE("modes: explicit map drops, enum type drops, and raw-required resolve") {
    const Analyzed a = analyze_schema();
    const auto modes = arenagen::resolve_field_modes(
        spec_of({{arenagen::FieldMode::Drop, "m.Msg.by_name"},    // explicit MAP field entry
                 {arenagen::FieldMode::Drop, "m.Hue"},            // enum TYPE entry
                 {arenagen::FieldMode::Raw, "m.Msg.req_blob"}}),  // raw on required is legal
        a.set, a.symbols);
    REQUIRE(modes.is_ok());
    const arenagen::FieldModes& m = modes.value();
    REQUIRE(m.maps.size() == 1);
    CHECK(m.maps.begin()->second == arenagen::FieldMode::Drop);
    CHECK(m.fields.at(field_named(a, ".m.Msg", "hue")) == arenagen::FieldMode::Drop);
    CHECK(m.fields.at(field_named(a, ".m.Msg", "req_blob")) == arenagen::FieldMode::Raw);
    // Type-level DROP silently skips the required field (no explicit entry to error on) while
    // still dropping the type's other, non-required uses.
    const auto drop_type = arenagen::resolve_field_modes(
        spec_of({{arenagen::FieldMode::Drop, "m.Blob"}}), a.set, a.symbols);
    REQUIRE(drop_type.is_ok());
    CHECK(drop_type.value().fields.count(field_named(a, ".m.Msg", "req_blob")) == 0);
    CHECK(drop_type.value().fields.at(field_named(a, ".m.Msg", "one_blob")) ==
          arenagen::FieldMode::Drop);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("modes: validation rejects unknown names, oneof members, required drops, conflicts") {
    const Analyzed a = analyze_schema();
    // Flag entries have no place in a file, so the error has no location.
    const auto err_of = [&](std::vector<std::pair<arenagen::FieldMode, std::string>> entries) {
        auto r = arenagen::resolve_field_modes(spec_of(std::move(entries)), a.set, a.symbols);
        REQUIRE(r.is_err());
        return render_error(r.error(), SourceRegistry{});
    };
    CHECK(err_of({{arenagen::FieldMode::Drop, "m.Msg.nope"}}) ==
          "error: no field or type named 'm.Msg.nope'");
    // A name whose first part is a later part of a type's name most likely lacks what goes in
    // front, and the note spells it out.
    CHECK(err_of({{arenagen::FieldMode::Drop, "Msg.debug"}}) ==
          "error: no field or type named 'Msg.debug'\n"
          "note: write the name in full, as in 'm.Msg.debug'");
    CHECK(err_of({{arenagen::FieldMode::Drop, "Nested.inner"}}) ==
          "error: no field or type named 'Nested.inner'\n"
          "note: write the name in full, as in 'm.Msg.Nested.inner'");
    // A name already in full, from a schema the run doesn't read, gets no such note.
    CHECK(err_of({{arenagen::FieldMode::Drop, "acme.people.Person.email"}}) ==
          "error: no field or type named 'acme.people.Person.email'");
    // The note offers only a spelling that names something, and of two the one with the least in
    // front: `s.Person.address` rather than `s.Other.Person.address`, though it sorts after it.
    // With neither there is no note. Every place a type's name holds the first component counts:
    // `Deep.x` is in the inner `Deep`.
    const Analyzed twins = analyze_schema(R"(
        syntax = "proto3";
        package s;
        message Other { message Person { string address = 1; } }
        message Person { string address = 1; }
        message Deep { message Deep { int32 x = 1; } }
    )");
    const auto twin_err = [&](const char* name) {
        auto r = arenagen::resolve_field_modes(spec_of({{arenagen::FieldMode::Drop, name}}),
                                               twins.set, twins.symbols);
        REQUIRE(r.is_err());
        return render_error(r.error(), SourceRegistry{});
    };
    CHECK(twin_err("Person.address") ==
          "error: no field or type named 'Person.address'\n"
          "note: write the name in full, as in 's.Person.address'");
    CHECK(twin_err("Person.nope") == "error: no field or type named 'Person.nope'");
    CHECK(twin_err("Deep.x") ==
          "error: no field or type named 'Deep.x'\n"
          "note: write the name in full, as in 's.Deep.Deep.x'");
    CHECK(err_of({{arenagen::FieldMode::Raw, "m.Msg.a"}}) ==
          "error: cannot keep oneof member 'm.Msg.a' raw");
    CHECK(err_of({{arenagen::FieldMode::Drop, "m.Msg.a"}}) ==
          "error: cannot drop oneof member 'm.Msg.a'");
    CHECK(err_of({{arenagen::FieldMode::Drop, "m.Msg.must"}}) ==
          "error: cannot drop required field 'm.Msg.must'");
    CHECK(err_of({{arenagen::FieldMode::Drop, ""}}) == "error: 'drop' needs a field or type");
    CHECK(err_of({{arenagen::FieldMode::Raw, ""}}) == "error: 'raw' needs a field or type");
    // With no line in a file to point at, a conflict has no note.
    CHECK(err_of({{arenagen::FieldMode::Drop, "m.Msg.one_blob"},
                  {arenagen::FieldMode::Raw, "m.Msg.one_blob"}}) ==
          "error: 'm.Msg.one_blob' is already dropped");
    CHECK(err_of({{arenagen::FieldMode::Drop, "m.Blob"}, {arenagen::FieldMode::Raw, "m.Blob"}}) ==
          "error: 'm.Blob' is already dropped");
    // Raw applies to message-typed fields only: a payload is what the later decode() consumes.
    CHECK(err_of({{arenagen::FieldMode::Raw, "m.Msg.debug"}}) ==
          "error: cannot keep non-message field 'm.Msg.debug' raw");
    CHECK(err_of({{arenagen::FieldMode::Raw, "m.Msg.by_name"}}) ==
          "error: cannot keep map 'm.Msg.by_name' raw");
    CHECK(err_of({{arenagen::FieldMode::Raw, "m.Hue"}}) == "error: cannot keep enum 'm.Hue' raw");

    // From a profile file, the error points at the entry and the conflict's note at the other.
    arenagen::FieldModesSpec spec;
    SourceRegistry registry;
    const std::string text = "drop m.Msg.one_blob\nraw m.Msg.one_blob\n";
    REQUIRE(arenagen::parse_modes_file(text, registry.add("p.modes", text), spec).is_ok());
    auto clash = arenagen::resolve_field_modes(spec, a.set, a.symbols);
    REQUIRE(clash.is_err());
    CHECK(render_error(clash.error(), registry) ==
          "p.modes:2:5: error: 'm.Msg.one_blob' is already dropped\n"
          "p.modes:1:6: note: by this entry");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("modes: profile identity is stable, order-independent, and name-overridable") {
    const Analyzed a = analyze_schema();
    const auto id_of = [&](std::vector<std::pair<arenagen::FieldMode, std::string>> entries,
                           std::string name = {}) {
        auto spec = spec_of(std::move(entries));
        spec.profile_name = std::move(name);
        auto r = arenagen::resolve_field_modes(spec, a.set, a.symbols);
        REQUIRE(r.is_ok());
        return r.value().profile_id;
    };
    const std::string ab =
        id_of({{arenagen::FieldMode::Drop, "m.Msg.debug"}, {arenagen::FieldMode::Raw, "m.Blob"}});
    const std::string ba =
        id_of({{arenagen::FieldMode::Raw, "m.Blob"}, {arenagen::FieldMode::Drop, "m.Msg.debug"}});
    CHECK(ab == ba);  // normalization sorts, so entry order can't fork the identity
    // Leading-dot and bare spellings normalize together.
    CHECK(id_of({{arenagen::FieldMode::Drop, ".m.Msg.debug"},
                 {arenagen::FieldMode::Raw, "m.Blob"}}) == ab);
    CHECK(id_of({{arenagen::FieldMode::Drop, "m.Msg.debug"}}) != ab);
    // A `name` keeps a human-readable prefix but still carries the content hash: two DIFFERENT
    // selections sharing a name must not produce one identity (they would link silently).
    const std::string named = id_of({{arenagen::FieldMode::Drop, "m.Msg.debug"}}, "lean");
    CHECK(named.rfind("lean_", 0) == 0);
    CHECK(named.size() == 5 + 8);
    CHECK(id_of({{arenagen::FieldMode::Drop, "m.Msg.keep"}}, "lean") != named);
    // Duplicate identical entries dedup into the same identity.
    CHECK(id_of({{arenagen::FieldMode::Drop, "m.Msg.debug"},
                 {arenagen::FieldMode::Drop, "m.Msg.debug"}}) ==
          id_of({{arenagen::FieldMode::Drop, "m.Msg.debug"}}));
    // No entries at all: inactive, no identity, default output.
    auto empty = arenagen::resolve_field_modes({}, a.set, a.symbols);
    REQUIRE(empty.is_ok());
    CHECK_FALSE(empty.value().active());
    CHECK(empty.value().profile_id.empty());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a linear list of assertions
TEST_CASE("modes: unknown-fields selects per message, folds into the id, and validates") {
    const Analyzed a = analyze_schema();
    const MessageNode* msg = a.symbols.messages.at(".m.Msg");
    const MessageNode* blob = a.symbols.messages.at(".m.Blob");
    const MessageNode* nested = a.symbols.messages.at(".m.Msg.Nested");

    // The file parser accepts the directive into spec.unknowns.
    arenagen::FieldModesSpec parsed;
    REQUIRE(parse_profile("unknown-fields m.Msg\n", parsed).empty());
    REQUIRE(parsed.unknowns.size() == 1);
    CHECK(parsed.unknowns[0].name == "m.Msg");

    // Per-message: exactly the named message wants the bit; a profile with only unknowns is active.
    const auto one = arenagen::resolve_field_modes(parsed, a.set, a.symbols);
    REQUIRE(one.is_ok());
    CHECK(one.value().active());
    CHECK(one.value().wants_unknown(msg));
    CHECK_FALSE(one.value().wants_unknown(blob));

    // --unknown-present (unknown_all) flags every message, including nested ones.
    arenagen::FieldModesSpec all_spec;
    all_spec.unknown_all = true;
    const auto all = arenagen::resolve_field_modes(all_spec, a.set, a.symbols);
    REQUIRE(all.is_ok());
    CHECK(all.value().wants_unknown(msg));
    CHECK(all.value().wants_unknown(blob));
    CHECK(all.value().wants_unknown(nested));
    CHECK(all.value().normalized == std::vector<std::string>{"unknown *"});

    // Subsumption + id stability: --unknown-present collapses any explicit per-message entries to
    // the single stable `unknown *` line, so the flag's identity is one value regardless of extras.
    arenagen::FieldModesSpec all_plus;
    all_plus.unknown_all = true;
    all_plus.unknowns.push_back({"m.Blob", arenagen::Origin::from_flag("--unknown")});
    const auto plus = arenagen::resolve_field_modes(all_plus, a.set, a.symbols);
    REQUIRE(plus.is_ok());
    CHECK(plus.value().profile_id == all.value().profile_id);
    // A per-message selection is a DIFFERENT identity from the global one.
    CHECK(one.value().profile_id != all.value().profile_id);

    // Validation: unknown-fields names a message -- an enum, a field, or a typo is a hard error.
    const auto err_of = [&](const char* name) {
        arenagen::FieldModesSpec spec;
        spec.unknowns.push_back({name, arenagen::Origin::from_flag("--unknown")});
        auto r = arenagen::resolve_field_modes(spec, a.set, a.symbols);
        REQUIRE(r.is_err());
        return render_error(r.error(), SourceRegistry{});
    };
    CHECK(err_of("m.Hue") == "error: 'm.Hue' is an enum, not a message");
    // A real field, not a typo: the note names its message.
    CHECK(err_of("m.Msg.debug") ==
          "error: 'm.Msg.debug' is a field, not a message\nnote: name its message, 'm.Msg'");
    CHECK(err_of("m.Nope") == "error: no message named 'm.Nope'");
    // The note's spelling has to be a message here, not just anything.
    CHECK(err_of("Nested") ==
          "error: no message named 'Nested'\nnote: write the name in full, as in 'm.Msg.Nested'");
    CHECK(err_of("Msg.debug") == "error: no message named 'Msg.debug'");
    // An empty name, which only the Rust API can give, is worded as a bare directive line.
    CHECK(err_of("") == "error: 'unknown-fields' needs a message");
}

TEST_CASE("modes: parser handles CRLF and a missing trailing newline; identifiers enforced") {
    arenagen::FieldModesSpec spec;
    REQUIRE(parse_profile("drop m.Msg.debug\r\nraw m.Blob", spec).empty());
    REQUIRE(spec.entries.size() == 2);
    CHECK(spec.entries[0].name == "m.Msg.debug");  // \r trimmed
    CHECK(spec.entries[1].name == "m.Blob");       // last line without newline still parses
    arenagen::FieldModesSpec bad;
    CHECK(parse_profile("name le-an\n", bad) ==
          "p.modes:1:6: error: profile name 'le-an' must be letters, digits and '_', not starting "
          "with a digit");
    CHECK_FALSE(parse_profile("name 9x\n", bad).empty());
}

TEST_CASE("modes: one profile resolves across a batch of unrelated entry files") {
    // The global-profile workflow: entries that do NOT import each other, one profile naming
    // fields from both. Resolution runs against the batch's union symbols, so every name lands.
    const test::TempDir dir("modes_batch");
    dir.write("one.proto", R"(syntax = "proto3"; package one;
                              message Payload { bytes data = 1; }
                              message Holder { Payload p = 1; int32 skip_me = 2; })");
    dir.write("two.proto", R"(syntax = "proto3"; package two;
                              message Other { string note = 1; })");
    ResolverConfig config;
    config.include_paths = {dir.root()};
    SourceRegistry sources;
    auto resolved = resolve({dir.path("one.proto"), dir.path("two.proto")}, config, sources);
    REQUIRE(resolved.is_ok());
    ResolvedFileSet set = std::move(resolved).value();
    auto analyzed = analyze(set);
    REQUIRE(analyzed.is_ok());
    const SymbolTable symbols = std::move(analyzed).value();

    const auto modes =
        arenagen::resolve_field_modes(spec_of({{arenagen::FieldMode::Raw, "one.Payload"},
                                               {arenagen::FieldMode::Drop, "one.Holder.skip_me"},
                                               {arenagen::FieldMode::Drop, "two.Other.note"}}),
                                      set, symbols);
    REQUIRE(modes.is_ok());
    CHECK(modes.value().fields.size() == 3);  // p (via type), skip_me, note -- across both files
}
