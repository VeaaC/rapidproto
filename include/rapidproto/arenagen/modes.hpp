// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Decode profiles: the selection `--field-modes`, `--drop`, `--raw`, `--unknown` and
// `--unknown-present` make, parsed and resolved against the schema. A field is one of
//   - Materialize, the default: decoded as usual;
//   - Raw, for message-typed fields, groups included: the payload is stored as an ArenaString
//     that borrows from the input, like a string or bytes field, and the accessor returns it as a
//     ByteView for the field type's own decode(). Repeated raw is an ArrayView<ArenaString>, one
//     payload per element. Raw decodes like the stored field would (presence,
//     RepeatedSingularMessage, required, the skip on a wrong wire type); only the storage differs.
//     Raw on a scalar, string, enum or map is an error: the first three are cheap to decode or
//     drop, and a map's entry type is generated;
//   - Drop: no storage and no accessor. The decoder still checks a dropped record's framing as it
//     skips it.
// A profile can also give messages has_unknown_fields(). The resolved profile carries an id hashed
// from its content, which the generator turns into an inline namespace, so code built under
// different profiles holds distinct types. Passing one between such code usually fails to link,
// but some mix-ups get past the linker (docs/profiles.md).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source_id.hpp"

namespace rapidproto {
struct ResolvedFileSet;  // rapidproto/resolver.hpp
struct SymbolTable;      // rapidproto/resolve.hpp
}  // namespace rapidproto

namespace rapidproto::arenagen {

enum class FieldMode : std::uint8_t { Materialize, Raw, Drop };

// Where an entry came from, which its errors point at. For a profile line it is the name's place
// in the file, which the caller registered in a SourceRegistry (render_error then prints
// `file:line:col: error: ...`). An entry given on its own has no place, and its errors no
// location; `flag` may name the flag that gave it, for the caller's own messages.
struct Origin {
    SourceId source;              // valid for a profile line
    std::size_t byte_offset = 0;  // the entry's name in that source
    std::string flag;             // "--drop", "--raw", "--unknown" for an entry from a flag

    [[nodiscard]] static Origin from_flag(std::string name) {
        Origin origin;
        origin.flag = std::move(name);
        return origin;
    }
};

// One requested entry, before resolution. `name` is a dotted name as the user wrote it, of a field
// (`pkg.Msg.field`) or a type (`pkg.Type`). Resolution tells which: fields and types share one
// namespace per message scope, so a name can't be both.
struct ModeEntry {
    FieldMode mode = FieldMode::Materialize;
    std::string name;
    Origin origin;
};

// One requested unknown-fields selection: a message whose "unknown fields present" bit + accessor
// to reserve. `name` is a dotted FQN as the user wrote it (a message type only; unknown-field
// detection is a message-level property, so an enum or a field name is an error).
struct UnknownEntry {
    std::string name;
    Origin origin;
};

// The parsed, unresolved selection: every entry from every file and direct flag, in order.
struct FieldModesSpec {
    std::string profile_name;    // optional `name` directive (else the profile id is a hash)
    Origin profile_name_origin;  // the `name` line, for a conflicting second one
    std::vector<ModeEntry> entries;
    std::vector<UnknownEntry> unknowns;  // `unknown-fields <msg>` / `--unknown <message>`
    bool unknown_all = false;  // `--unknown-present`: the unknown bit on every message (one
                               // `unknown *` line in the profile id; see resolve_field_modes)
};

// Parses one profile file's text into `spec`, appending. Each line holds one directive,
// `name <identifier>`, `drop <dotted-name>`, `raw <dotted-name>` or
// `unknown-fields <dotted-message>`, and `#` starts a comment anywhere on a line. Blank lines, a
// leading UTF-8 BOM and a CR before the newline are ignored. Stops at the first error. `source` is
// the text's id in the caller's SourceRegistry; errors and entry origins point into it.
[[nodiscard]] Result<std::monostate> parse_modes_file(std::string_view text, SourceId source,
                                                      FieldModesSpec& spec);

// The resolved, validated selection the layout planner and generator consume.
struct FieldModes {
    std::unordered_map<const FieldNode*, FieldMode> fields;
    std::unordered_map<const MapFieldNode*, FieldMode> maps;
    // Messages whose "unknown fields present" bit + has_unknown_fields() accessor to reserve
    // (`unknown-fields <msg>`, or every message for `--unknown-present`). A message property, not
    // a field one, so it is kept separately from `fields`/`maps`.
    std::unordered_set<const MessageNode*> unknown_messages;
    // The profile's id: `<name>_<8 hex>` with a `name` directive, else 16 hex digits. The hex is an
    // FNV-1a-64 hash of `normalized`, so two profiles that share a name but select different things
    // still get different ids, and distinct types. Non-empty iff active(); a profile whose entries
    // match nothing generates the default output, with no id and no inline namespace.
    std::string profile_id;
    // Canonical "drop .pkg.M.f" / "raw .pkg.T" / "unknown .pkg.M" (or "unknown *") lines, sorted
    // and deduplicated -- the hash input and the generated banner's content.
    std::vector<std::string> normalized;

    [[nodiscard]] bool active() const noexcept {
        return !fields.empty() || !maps.empty() || !unknown_messages.empty();
    }
    // Whether `message` should reserve the unknown-fields bit + accessor.
    [[nodiscard]] bool wants_unknown(const MessageNode* message) const noexcept {
        return unknown_messages.count(message) != 0;
    }
};

// Resolves `spec` against an analyzed file set and validates it. Each error points at its entry:
// a Materialize entry or an empty name; a name that matches nothing; two modes for one field or
// one type; any mode on a oneof member, whose storage the discriminant owns; `drop` of a required
// field, which the decoder would still require but never record; `raw` on a map, on a field that
// isn't message-typed, or on an enum type. A field entry takes precedence over a type entry; that
// isn't a conflict.
//
// A type entry applies to every field of that type, repeated fields included, and a type `drop`
// also drops each map whose values have that type, as a whole. It passes over oneof members,
// required fields under `drop` and maps under `raw`, leaving them decoded: there is no per-field
// `materialize` to narrow a type entry, so an error there would make type entries unusable on such
// schemas. Naming one of those fields in a field entry is still an error.
//
// `unknown-fields` entries resolve separately. Each must name a message; an enum or a field is an
// error. `spec.unknown_all` gives every message the bit. Each explicit entry adds an
// `unknown .pkg.M` line to the id, but `unknown_all` replaces them all with one `unknown *` line,
// so its id doesn't change as the schema gains messages.
[[nodiscard]] Result<FieldModes> resolve_field_modes(const FieldModesSpec& spec,
                                                     const ResolvedFileSet& set,
                                                     const SymbolTable& symbols);

}  // namespace rapidproto::arenagen
