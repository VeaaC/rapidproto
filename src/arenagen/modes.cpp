// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#include "rapidproto/arenagen/modes.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source_id.hpp"

namespace rapidproto::arenagen {
namespace {

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

// Split off the first whitespace-delimited word; `rest` gets the trimmed remainder.
std::string_view first_word(std::string_view line, std::string_view& rest) {
    const std::size_t space = line.find_first_of(" \t");
    if (space == std::string_view::npos) {
        rest = {};
        return line;
    }
    rest = trim(line.substr(space + 1));
    return line.substr(0, space);
}

bool is_identifier(std::string_view s) {
    if (s.empty() || (std::isalpha(static_cast<unsigned char>(s[0])) == 0 && s[0] != '_')) {
        return false;
    }
    return std::all_of(s.begin(), s.end(), [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    });
}

const char* mode_word(FieldMode mode) {
    switch (mode) {
        case FieldMode::Raw:
            return "raw";
        case FieldMode::Drop:
            return "drop";
        case FieldMode::Materialize:  // apply_entry rejects it before any path that stores a mode,
            break;                    // but a total mapping must not silently mislabel it "drop"
    }
    return "materialize";
}

// What `mode` does to a field, as a diagnostic says it.
const char* mode_done(FieldMode mode) {
    switch (mode) {
        case FieldMode::Raw:
            return "kept raw";
        case FieldMode::Drop:
            return "dropped";
        case FieldMode::Materialize:
            break;
    }
    return "decoded";
}

Error error_at(const Origin& origin, std::string message) {
    return Error{origin.source, origin.byte_offset, std::move(message)};
}

// The quoted name, as a diagnostic names what the user wrote.
std::string quoted(std::string_view name) {
    return "'" + std::string(name) + "'";
}

// A dotted name normalized to the FQN spelling the symbol table uses (leading dot). Total on any
// input, including empty -- callers reject empty names for their own reasons, but this function
// must not be the thing that makes that guard load-bearing.
std::string normalize_name(std::string_view name) {
    return (!name.empty() && name.front() == '.') ? std::string(name) : "." + std::string(name);
}

// FNV-1a 64 over the normalized entry lines: the default profile identity. Stable across
// platforms, order-independent (the input is sorted), and short enough for a namespace.
std::string hash_id(const std::vector<std::string>& normalized) {
    // NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the FNV-1a-64
    // offset basis and prime are the algorithm's definition, not tunables.
    std::uint64_t h = 0xcbf29ce484222325ULL;
    const auto mix = [&h](std::string_view s) {
        for (const char c : s) {
            h ^= static_cast<std::uint8_t>(c);
            h *= 0x100000001b3ULL;
        }
        h ^= static_cast<std::uint8_t>('\n');
        h *= 0x100000001b3ULL;
    };
    for (const std::string& line : normalized) {
        mix(line);
    }
    std::string out(16, '0');
    for (int i = 15; i >= 0; --i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): masked to 0-15
        out[static_cast<std::size_t>(i)] = "0123456789abcdef"[h & 0xFU];
        h >>= 4U;
    }
    // NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
    return out;
}

// Search `message` (not its nested types) for a field or map named `name`; a oneof member is
// found but flagged, so the caller can reject it with a specific error.
struct FieldHit {
    const FieldNode* field = nullptr;
    const MapFieldNode* map_field = nullptr;
    bool in_oneof = false;
};
FieldHit find_field(const MessageNode& message, std::string_view name) {
    for (const FieldNode& field : message.fields) {
        if (field.name == name) {
            return {&field, nullptr, false};
        }
    }
    for (const MapFieldNode& map : message.map_fields) {
        if (map.name == name) {
            return {nullptr, &map, false};
        }
    }
    for (const OneofNode& oneof : message.oneofs) {
        for (const FieldNode& field : oneof.fields) {
            if (field.name == name) {
                return {&field, nullptr, true};
            }
        }
    }
    return {};
}

// Pass-1 state: the entry lists split by level, plus the canonical lines they came from
// (appended at insert time -- the pointer-keyed maps are never iterated, keeping every
// derived artifact deterministic).
struct Selection {
    std::map<std::string, FieldMode> type_modes;  // type FQN -> mode (ordered: iterated in pass 2)
    std::unordered_map<const FieldNode*, FieldMode> field_modes;
    std::unordered_map<const MapFieldNode*, FieldMode> map_modes;
    std::map<std::string, Origin> origins;  // canonical line -> first origin (for conflicts)
    std::vector<std::string> normalized;
};

// The hard errors an explicit FIELD entry can hit (a type entry has its own checks above its
// insertion; type-level fan-out silently excludes these cases instead -- see apply_to_message).
std::optional<Error> field_entry_error(const ModeEntry& entry, const FieldHit& hit) {
    const bool raw = entry.mode == FieldMode::Raw;
    if (hit.in_oneof) {  // the discriminant owns a member's storage
        return error_at(entry.origin,
                        raw ? "cannot keep oneof member " + quoted(entry.name) + " raw"
                            : "cannot drop oneof member " + quoted(entry.name));
    }
    // A dropped required field's presence check would be meaningless.
    if (!raw && hit.field != nullptr && hit.field->presence == FieldPresence::Required) {
        return error_at(entry.origin, "cannot drop required field " + quoted(entry.name));
    }
    // Raw stores the payload for the field type's own decode(); only message-typed fields
    // (groups included) have one. Scalars/strings/enums are cheap to materialize (or drop);
    // a map's entry type is generated internals no consumer could decode.
    if (raw && hit.map_field != nullptr) {
        return error_at(entry.origin, "cannot keep map " + quoted(entry.name) + " raw");
    }
    if (raw && hit.field != nullptr && !hit.field->is_message_type) {
        return error_at(entry.origin,
                        "cannot keep non-message field " + quoted(entry.name) + " raw");
    }
    return std::nullopt;
}

// Add one well-formed profile line, `directive arg` with `arg` at `origin`, to `spec`.
std::optional<Error> add_directive(std::string_view directive, std::string_view arg,
                                   const Origin& origin, FieldModesSpec& spec) {
    if (directive == "name") {
        if (!is_identifier(arg)) {
            return error_at(origin, "profile name " + quoted(arg) +
                                        " must be letters, digits and '_', not starting with a "
                                        "digit");
        }
        if (!spec.profile_name.empty() && spec.profile_name != arg) {
            Error error = error_at(origin, "profile already named " + quoted(spec.profile_name));
            if (spec.profile_name_origin.source.valid()) {
                error.note = Note{spec.profile_name_origin.source,
                                  spec.profile_name_origin.byte_offset, "named here"};
            }
            return error;
        }
        spec.profile_name = std::string(arg);
        spec.profile_name_origin = origin;
    } else if (directive == "unknown-fields") {
        spec.unknowns.push_back({std::string(arg), origin});
    } else {
        spec.entries.push_back(
            {directive == "drop" ? FieldMode::Drop : FieldMode::Raw, std::string(arg), origin});
    }
    return std::nullopt;
}

// What `directive` takes, as its errors say it, or "" for a word that is no directive.
std::string_view directive_takes(std::string_view directive) {
    if (directive == "drop" || directive == "raw") {
        return "a field or type";
    }
    if (directive == "unknown-fields") {
        return "a message";
    }
    if (directive == "name") {
        return "an identifier";
    }
    return {};
}

// Split an FQN into (parent message, leaf) and look the leaf up as a field of the parent -- the
// one resolution rule both the mode entries and the unknown-fields entries use.
FieldHit find_field_by_fqn(const SymbolTable& symbols, const std::string& fqn) {
    const std::size_t dot = fqn.rfind('.');
    const std::string parent = dot == 0 ? std::string{} : fqn.substr(0, dot);
    const auto parent_it = symbols.messages.find(parent);
    return parent_it != symbols.messages.end()
               ? find_field(*parent_it->second, std::string_view(fqn).substr(dot + 1))
               : FieldHit{};
}

// Whether `fqn` names a message, or when not `message_only` also an enum, field or map.
bool names_something(const SymbolTable& symbols, const std::string& fqn, bool message_only) {
    if (symbols.messages.count(fqn) != 0) {
        return true;
    }
    if (message_only) {
        return false;
    }
    const FieldHit hit = find_field_by_fqn(symbols, fqn);
    return symbols.enums.count(fqn) != 0 || hit.field != nullptr || hit.map_field != nullptr;
}

// Whether `candidate` is a better spelling to suggest than `best` ("" for none yet): fewer
// components, so the least added in front, then first in name order.
bool better_spelling(const std::string& candidate, const std::string& best) {
    if (best.empty()) {
        return true;
    }
    const auto candidate_dots = std::count(candidate.begin(), candidate.end(), '.');
    const auto best_dots = std::count(best.begin(), best.end(), '.');
    return candidate_dots != best_dots ? candidate_dots < best_dots : candidate < best;
}

// The error for an entry `name` that names no field or type, or no message when `message_only`.
// The name may lack the package or outer types in front (`Person.email` for
// `example.Person.email`). When its first component is a later component of some type's name and
// that spelling names something (names_something), the note gives it. Of several, it gives the
// better_spelling, so the text is the same on every run.
Error unknown_name(const Origin& origin, std::string_view name, const SymbolTable& symbols,
                   bool message_only) {
    Error error = error_at(origin, std::string(message_only ? "no message" : "no field or type") +
                                       " named " + quoted(name));
    if (name.empty() || name.front() == '.') {
        return error;
    }
    const std::size_t dot = name.find('.');
    const std::string_view first = name.substr(0, dot);
    const std::string_view rest = dot == std::string_view::npos ? "" : name.substr(dot);
    std::string full;  // with its leading dot
    const auto consider = [&](const std::string& symbol) {
        for (std::size_t at = symbol.find('.', 1); at != std::string::npos;
             at = symbol.find('.', at + 1)) {
            const std::size_t end = at + 1 + first.size();
            if (symbol.compare(at + 1, first.size(), first) != 0 ||
                (end != symbol.size() && symbol[end] != '.')) {
                continue;
            }
            std::string candidate = symbol.substr(0, end) + std::string(rest);
            if (better_spelling(candidate, full) &&
                names_something(symbols, candidate, message_only)) {
                full = std::move(candidate);
            }
        }
    };
    for (const auto& entry : symbols.messages) {
        consider(entry.first);
    }
    for (const auto& entry : symbols.enums) {
        consider(entry.first);
    }
    if (!full.empty()) {
        error.note = Note{{}, 0, "write the name in full, as in " + quoted(full.substr(1))};
    }
    return error;
}

// Resolve one entry into `sel`; nullopt on success.
std::optional<Error> apply_entry(const ModeEntry& entry, const SymbolTable& symbols,
                                 Selection& sel) {
    if (entry.mode == FieldMode::Materialize) {
        return error_at(entry.origin, "an entry drops or keeps raw; decoding is the default");
    }
    if (entry.name.empty()) {
        const std::string_view word = mode_word(entry.mode);
        return error_at(entry.origin,
                        quoted(word) + " needs " + std::string(directive_takes(word)));
    }
    const std::string fqn = normalize_name(entry.name);
    const auto conflict = [&](FieldMode existing) {
        Error error =
            error_at(entry.origin, quoted(entry.name) + " is already " + mode_done(existing));
        // A note can only point at a line in a file; an entry given on its own needs none.
        if (const Origin& other = sel.origins[std::string(mode_word(existing)) + " " + fqn];
            other.source.valid()) {
            error.note = Note{other.source, other.byte_offset, "by this entry"};
        }
        return error;
    };
    const auto note = [&](FieldMode mode) {
        const std::string line = std::string(mode_word(mode)) + " " + fqn;
        sel.origins.emplace(line, entry.origin);
        sel.normalized.push_back(line);
    };
    // A type? (message or enum -- one namespace per message scope, so a dotted name is never
    // ambiguous between a type and a field.)
    if (symbols.messages.count(fqn) != 0 || symbols.enums.count(fqn) != 0) {
        if (entry.mode == FieldMode::Raw && symbols.messages.count(fqn) == 0) {
            return error_at(entry.origin, "cannot keep enum " + quoted(entry.name) + " raw");
        }
        const auto [it, inserted] = sel.type_modes.emplace(fqn, entry.mode);
        if (!inserted && it->second != entry.mode) {
            return conflict(it->second);
        }
        if (inserted) {
            note(entry.mode);
        }
        return std::nullopt;
    }
    // A field: parent FQN + field name.
    const FieldHit hit = find_field_by_fqn(symbols, fqn);
    if (hit.field == nullptr && hit.map_field == nullptr) {
        return unknown_name(entry.origin, entry.name, symbols, false);
    }
    if (auto err = field_entry_error(entry, hit)) {
        return err;
    }
    const auto record = [&](auto& map, const auto* node) -> std::optional<FieldMode> {
        const auto [it, inserted] = map.emplace(node, entry.mode);
        if (!inserted && it->second != entry.mode) {
            return it->second;  // the conflicting pre-existing mode
        }
        if (inserted) {
            note(entry.mode);
        }
        return std::nullopt;
    };
    const std::optional<FieldMode> clash = hit.field != nullptr
                                               ? record(sel.field_modes, hit.field)
                                               : record(sel.map_modes, hit.map_field);
    if (clash) {
        return conflict(*clash);
    }
    return std::nullopt;
}

// Pass 2: fan type-level modes out to every matching field, with explicit entries winning.
// Type-level modes silently leave oneof members and required+drop combinations materialized:
// with no `materialize` directive to narrow a type entry per field, a hard error there would
// make type-level selection unusable on such schemas.
void apply_to_message(const Selection& sel, const MessageNode& message, FieldModes& out) {
    const auto type_mode_for = [&](const std::string& type_fqn) -> const FieldMode* {
        const auto it = sel.type_modes.find(type_fqn);
        return it != sel.type_modes.end() ? &it->second : nullptr;
    };
    for (const FieldNode& field : message.fields) {
        const auto ex = sel.field_modes.find(&field);
        if (ex != sel.field_modes.end()) {
            out.fields[&field] = ex->second;
            continue;
        }
        if (field.resolved_type_fqn.empty()) {
            continue;
        }
        const FieldMode* tm = type_mode_for(field.resolved_type_fqn);
        if (tm != nullptr &&
            (*tm != FieldMode::Drop || field.presence != FieldPresence::Required)) {
            out.fields[&field] = *tm;
        }
    }
    for (const MapFieldNode& map : message.map_fields) {
        const auto ex = sel.map_modes.find(&map);
        if (ex != sel.map_modes.end()) {
            out.maps[&map] = ex->second;
            continue;
        }
        if (map.resolved_value_type_fqn.empty()) {
            continue;
        }
        // Raw never applies to maps (their entry type is generated internals); a type-level raw
        // on the VALUE type silently leaves the map materialized, like the other type-entry
        // exclusions. Only drop fans out to maps.
        const FieldMode* tm = type_mode_for(map.resolved_value_type_fqn);
        if (tm != nullptr && *tm != FieldMode::Raw) {
            out.maps[&map] = *tm;
        }
    }
}

// Visit every message in the set -- top-level and (recursively) nested -- in an unspecified but
// deterministic order. The single traversal shared by the type-mode fan-out and the global
// `--unknown-present` walk. `fn` is by value (copied once, then invoked per message): a callable
// called N times, so NOT a forwarding reference.
template <class Fn>
void for_each_message(const ResolvedFileSet& set, Fn fn) {
    for (const FileNode& file : set.files) {
        std::vector<const MessageNode*> stack;
        stack.reserve(file.messages.size());
        for (const MessageNode& message : file.messages) {
            stack.push_back(&message);
        }
        while (!stack.empty()) {
            const MessageNode& message = *stack.back();
            stack.pop_back();
            for (const MessageNode& nested : message.nested_messages) {
                stack.push_back(&nested);
            }
            fn(message);
        }
    }
}

void apply_selection(const Selection& sel, const ResolvedFileSet& set, FieldModes& out) {
    for_each_message(set, [&](const MessageNode& message) { apply_to_message(sel, message, out); });
}

// Resolve one `unknown-fields <msg>` entry: it must name a MESSAGE (unknown-field detection reserves
// that message's has_unknown_fields() bit). Records the message and, if newly seen, appends its
// canonical line to `lines`; nullopt on success.
std::optional<Error> apply_unknown_entry(const UnknownEntry& entry, const SymbolTable& symbols,
                                         FieldModes& out, std::vector<std::string>& lines) {
    if (entry.name.empty()) {
        return error_at(entry.origin,
                        "'unknown-fields' needs " + std::string(directive_takes("unknown-fields")));
    }
    const std::string fqn = normalize_name(entry.name);
    const auto it = symbols.messages.find(fqn);
    if (it == symbols.messages.end()) {
        if (symbols.enums.count(fqn) != 0) {
            return error_at(entry.origin, quoted(entry.name) + " is an enum, not a message");
        }
        // An existing FIELD name? Say so, rather than claiming the whole name is unknown -- the
        // fix is to name its parent message instead.
        const FieldHit hit = find_field_by_fqn(symbols, fqn);
        if (hit.field != nullptr || hit.map_field != nullptr) {
            Error error = error_at(entry.origin, quoted(entry.name) + " is a field, not a message");
            const std::string_view name = entry.name;
            error.note =
                Note{{}, 0, "name its message, " + quoted(name.substr(0, name.rfind('.')))};
            return error;
        }
        return unknown_name(entry.origin, entry.name, symbols, true);
    }
    if (out.unknown_messages.insert(it->second).second) {
        lines.push_back("unknown " + fqn);
    }
    return std::nullopt;
}

}  // namespace

Result<std::monostate> parse_modes_file(std::string_view text, SourceId source,
                                        FieldModesSpec& spec) {
    const char* const begin = text.data();
    const auto at = [&](std::string_view part) {
        return Origin{source, static_cast<std::size_t>(part.data() - begin), {}};
    };
    if (text.substr(0, 3) == "\xEF\xBB\xBF") {
        text.remove_prefix(3);  // a UTF-8 BOM, which the schema lexer skips too
    }
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = text.substr(0, nl);
        text.remove_prefix(nl == std::string_view::npos ? text.size() : nl + 1);
        if (const std::size_t hash = line.find('#'); hash != std::string_view::npos) {
            line = line.substr(0, hash);
        }
        line = trim(line);
        if (line.empty()) {
            continue;
        }
        std::string_view arg;
        const std::string_view directive = first_word(line, arg);
        const std::string_view takes = directive_takes(directive);
        if (takes.empty()) {
            Error error = error_at(at(directive), "unknown directive " + quoted(directive));
            error.note =
                Note{{}, 0, "start the line with 'drop', 'raw', 'unknown-fields' or 'name'"};
            return error;
        }
        if (arg.empty()) {
            return error_at(at(directive), quoted(directive) + " needs " + std::string(takes));
        }
        if (const std::size_t space = arg.find_first_of(" \t"); space != std::string_view::npos) {
            return error_at(at(trim(arg.substr(space))),
                            quoted(directive) + " takes one argument, " + std::string(takes));
        }
        if (auto error = add_directive(directive, arg, at(arg), spec)) {
            return std::move(*error);
        }
    }
    return std::monostate{};
}

Result<FieldModes> resolve_field_modes(const FieldModesSpec& spec, const ResolvedFileSet& set,
                                       const SymbolTable& symbols) {
    FieldModes out;
    Selection sel;
    for (const ModeEntry& entry : spec.entries) {
        if (auto err = apply_entry(entry, symbols, sel)) {
            return *err;
        }
    }
    apply_selection(sel, set, out);

    // Unknown-fields entries resolve independently of drop/raw. Explicit entries are validated even
    // under --unknown-present (so a typo'd name still errors), but the global flag then subsumes them
    // with a single stable `unknown *` id line -- so the flag's identity never shifts as the schema
    // gains messages, and `--unknown-present --unknown=X` yields the same id as `--unknown-present`.
    std::vector<std::string> unknown_lines;
    for (const UnknownEntry& entry : spec.unknowns) {
        if (auto err = apply_unknown_entry(entry, symbols, out, unknown_lines)) {
            return *err;
        }
    }
    if (spec.unknown_all) {
        for_each_message(
            set, [&](const MessageNode& message) { out.unknown_messages.insert(&message); });
        unknown_lines.assign(1, "unknown *");
    }
    for (std::string& line : unknown_lines) {
        sel.normalized.push_back(std::move(line));
    }

    if (!out.active()) {
        return out;  // incl. a no-op profile: default output, no identity, no inline namespace
    }
    out.normalized = std::move(sel.normalized);
    std::sort(out.normalized.begin(), out.normalized.end());
    // A named profile still carries a content-hash suffix: the name alone would let two DIFFERENT
    // selections that share a name link silently -- the exact ODR hole the id exists to close.
    // The name is for humans (banner, mangled-symbol readability); the hash is the identity.
    // 8 hex (32 bits) suffices: it guards against accidents, not adversaries.
    constexpr std::size_t kNameHashHexChars = 8;
    out.profile_id =
        spec.profile_name.empty()
            ? hash_id(out.normalized)
            : spec.profile_name + "_" + hash_id(out.normalized).substr(0, kNameHashHexChars);
    return out;
}

}  // namespace rapidproto::arenagen
