#include "rapidproto/features.hpp"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "rapidproto/result.hpp"

#include "rapidproto/ast.hpp"
#include "rapidproto/resolver.hpp"

namespace rapidproto {
namespace {

// The resolved features at a scope that affect decoding. utf8_validation is ignored because the
// decoders never check UTF-8, and json_format only affects JSON.
struct ResolvedFeatures {
    FieldPresence field_presence = FieldPresence::Explicit;
    EnumOpenness enum_type = EnumOpenness::Open;
    MessageEncoding message_encoding = MessageEncoding::LengthPrefixed;
    RepeatedEncoding repeated_field_encoding = RepeatedEncoding::Packed;
};

// The editions whose defaults edition_defaults() returns; resolve_features refuses any other.
// Before adding one, check its defaults against the table in architecture.md (Presence, encoding
// and enum openness).
constexpr std::array<std::string_view, 2> kKnownEditions = {"2023", "2024"};

bool is_known_edition(std::string_view edition) {
    return std::find(kKnownEditions.begin(), kKnownEditions.end(), edition) != kKnownEditions.end();
}

ResolvedFeatures edition_defaults(const std::string& /*edition*/) {
    // Every edition in kKnownEditions shares these decode-relevant defaults, so the argument is
    // unused today; branch on it here when an edition arrives that changes one.
    return ResolvedFeatures{};
}

// Apply one `features.<name> = <VALUE>` setting (VALUE is an enum identifier).
void apply_one_feature(const std::string& name, const std::string& value, ResolvedFeatures& out) {
    if (name == "field_presence") {
        if (value == "EXPLICIT") {
            out.field_presence = FieldPresence::Explicit;
        } else if (value == "IMPLICIT") {
            out.field_presence = FieldPresence::Implicit;
        } else if (value == "LEGACY_REQUIRED") {
            out.field_presence = FieldPresence::Required;
        }
    } else if (name == "enum_type") {
        if (value == "OPEN") {
            out.enum_type = EnumOpenness::Open;
        } else if (value == "CLOSED") {
            out.enum_type = EnumOpenness::Closed;
        }
    } else if (name == "repeated_field_encoding") {
        if (value == "PACKED") {
            out.repeated_field_encoding = RepeatedEncoding::Packed;
        } else if (value == "EXPANDED") {
            out.repeated_field_encoding = RepeatedEncoding::Expanded;
        }
    } else if (name == "message_encoding") {
        if (value == "LENGTH_PREFIXED") {
            out.message_encoding = MessageEncoding::LengthPrefixed;
        } else if (value == "DELIMITED") {
            out.message_encoding = MessageEncoding::Delimited;
        }
    }
}

// Aggregate form: `option features = { field_presence: IMPLICIT, ... };`.
void apply_aggregate_features(const MessageLiteral& literal, ResolvedFeatures& out) {
    for (const MessageLiteralField& field : literal.fields) {
        if (field.name_kind != MessageFieldNameKind::Simple) {
            continue;  // extension and Any fields, such as [pb.cpp], don't affect decoding
        }
        if (const auto* value = std::get_if<Identifier>(&field.value.value)) {
            apply_one_feature(field.name, value->name, out);
        }
    }
}

// Merge every `features.*` option from `options` on top of `out` (later overrides earlier).
// Accepts both the dotted form (`option features.X = VALUE;`) and the aggregate form
// (`option features = { X: VALUE };`); the parser retains both.
void apply_features(const std::vector<Option>& options, ResolvedFeatures& out) {
    for (const Option& option : options) {
        if (option.name.empty() || option.name[0].is_extension ||
            option.name[0].name != "features") {
            continue;
        }
        if (option.name.size() == 1) {
            if (const auto* literal = std::get_if<MessageLiteral>(&option.value.value)) {
                apply_aggregate_features(*literal, out);
            }
        } else if (option.name.size() == 2) {
            if (const auto* value = std::get_if<Identifier>(&option.value.value)) {
                apply_one_feature(option.name[1].name, value->name, out);
            }
        }
    }
}

void resolve_field(FieldNode& field, ResolvedFeatures scope, bool is_oneof_member) {
    apply_features(field.options, scope);
    if (!is_oneof_member) {
        field.presence = scope.field_presence;  // oneof members are always explicit
    }
    if (!field.is_group) {
        field.message_encoding = scope.message_encoding;
    }
    // Every repeated field but string and bytes takes the feature. The type kind isn't known yet,
    // so a message-typed field takes it too, and type resolution puts it back to Expanded; an enum
    // keeps it.
    if (field.is_repeated && field.type_name != "string" && field.type_name != "bytes") {
        field.repeated_encoding = scope.repeated_field_encoding;
    }
}

void resolve_enum(EnumNode& node, ResolvedFeatures scope) {
    apply_features(node.options, scope);
    node.openness = scope.enum_type;
    // No feature on an enum value affects decoding, so node.values isn't walked.
}

void resolve_extend(ExtendNode& node, ResolvedFeatures scope) {
    // An extend block has no options (ExtensionElement admits only fields and groups), so its
    // fields get the enclosing file's or message's scope unchanged.
    for (auto& field : node.fields) {
        resolve_field(field, scope, /*is_oneof_member=*/false);
    }
}

void resolve_message(MessageNode& message, ResolvedFeatures scope) {
    apply_features(message.options, scope);
    for (auto& field : message.fields) {
        resolve_field(field, scope, /*is_oneof_member=*/false);
    }
    for (auto& oneof : message.oneofs) {
        ResolvedFeatures oneof_scope = scope;
        apply_features(oneof.options, oneof_scope);
        for (auto& field : oneof.fields) {
            resolve_field(field, oneof_scope, /*is_oneof_member=*/true);
        }
    }
    for (auto& node : message.enums) {
        resolve_enum(node, scope);
    }
    for (auto& nested : message.nested_messages) {
        resolve_message(nested, scope);
    }
    for (auto& extend : message.extends) {
        resolve_extend(extend, scope);
    }
    // map_fields aren't walked: MapFieldNode has no presence or encoding to set, and the
    // generators build the entry message themselves.
}

}  // namespace

Result<std::monostate> resolve_features(FileNode& file) {
    if (file.syntax_level != SyntaxLevel::Edition) {
        return std::monostate{};  // proto2 and proto3 keep what the parser set
    }
    if (!is_known_edition(file.edition)) {
        std::string known;
        for (const std::string_view name : kKnownEditions) {
            if (!known.empty()) {
                known += name == kKnownEditions.back() ? " or " : ", ";
            }
            known += "'";
            known += name;
            known += "'";
        }
        // The edition may be in an import, so the error carries the file's source with the offset.
        Error error{file.source, file.edition_offset, "unknown edition '" + file.edition + "'"};
        error.note = Note{{}, 0, "use edition " + known};
        return error;
    }
    ResolvedFeatures scope = edition_defaults(file.edition);
    apply_features(file.options, scope);
    for (auto& message : file.messages) {
        resolve_message(message, scope);
    }
    for (auto& node : file.enums) {
        resolve_enum(node, scope);
    }
    for (auto& extend : file.extends) {
        resolve_extend(extend, scope);
    }
    return std::monostate{};
}

Result<std::monostate> resolve_features(ResolvedFileSet& file_set) {
    for (auto& file : file_set.files) {
        // Each file resolves against its own edition. With several unknown ones, the error names
        // the first in dependency order.
        if (auto resolved = resolve_features(file); !resolved) {
            return std::move(resolved).error();
        }
    }
    return std::monostate{};
}

}  // namespace rapidproto
