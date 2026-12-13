#pragma once

// The AST: one model for proto2, proto3 and editions. Presence, enum openness and the repeated and
// message encodings are stored as resolved enums, which the parser sets and the feature pass, type
// resolution and [packed] correct. Everything that affects decoding has a typed field; every
// option, custom ones included, is also kept raw in `options`.
//
// There is no service or method node, since gRPC is out of scope. `extend` blocks, extension
// ranges and groups are kept; the parser turns a group into a nested MessageNode plus a FieldNode
// with is_group set.
//
// Nodes are plain copyable, movable structs. The recursive option value (OptionValue ->
// MessageLiteral/ListLiteral -> OptionValue) uses forward declarations and std::vector's support
// for incomplete types, so it needs no heap indirection of its own.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "rapidproto/source_id.hpp"

namespace rapidproto {

// --- normalized semantic enums ---------------------------------------------

enum class SyntaxLevel : std::uint8_t { Proto2, Proto3, Edition };
enum class FieldPresence : std::uint8_t { Explicit, Implicit, Required };
enum class EnumOpenness : std::uint8_t { Open, Closed };
enum class RepeatedEncoding : std::uint8_t { Packed, Expanded };
enum class MessageEncoding : std::uint8_t {
    LengthPrefixed,
    Delimited
};  // Delimited = group wire format
enum class ImportKind : std::uint8_t { Standard, Public, Weak, Option };
enum class Visibility : std::uint8_t { Default, Export, Local };

// `to max` resolves to a different sentinel depending on context. kMaxMessageFieldNumber has the
// value of runtime.hpp's kMaxFieldNumber, 2^29-1, but is kept separate so the AST doesn't depend
// on the wire reader; a static_assert in src/arenagen/layout.cpp, which sees both, keeps them
// equal.
inline constexpr std::int32_t kMaxMessageFieldNumber = 536870911;  // 2^29 - 1
inline constexpr std::int32_t kMaxEnumNumber = INT32_MAX;

// --- option values: the protobuf text-format value tree --------------------

// An identifier-form option value, kept apart from a string literal: an enum value name, or `true`
// or `false` in a raw option. inf, nan and their negations aren't identifiers; they're stored as a
// double, +/-HUGE_VAL or NaN.
struct Identifier {
    std::string name;
};

struct OptionValue;          // recursive
struct MessageLiteralField;  // recursive

// MessageLiteral: `{ field ... }` or `< field ... >`.
struct MessageLiteral {
    std::vector<MessageLiteralField> fields;
};

// ListLiteral: `[ value, ... ]` (text-format list).
struct ListLiteral {
    std::vector<OptionValue> elements;
};

// A text-format scalar/aggregate value. When constructing the integer alternatives
// directly, use explicitly-sized literals (std::int64_t{...} / std::uint64_t{...}) to
// avoid std::variant overload ambiguity.
struct OptionValue {
    std::variant<bool, std::int64_t, std::uint64_t, double, Identifier, std::string, MessageLiteral,
                 ListLiteral>
        value;
};

// A message-literal field name is a simple name, an extension `[a.b.c]`, or an
// Any type-URL `[domain/type]`.
enum class MessageFieldNameKind : std::uint8_t { Simple, Extension, AnyTypeUrl };
struct MessageLiteralField {
    MessageFieldNameKind name_kind = MessageFieldNameKind::Simple;
    std::string name;  // Simple: field name; Extension: a.b.c without brackets; AnyTypeUrl: domain
    std::string any_type;  // AnyTypeUrl only: the type after '/'
    OptionValue value;
};

// --- options ----------------------------------------------------------------

// One dotted component of an option name; `(foo.bar)` is an extension component.
struct OptionNameComponent {
    std::string name;
    bool is_extension = false;
};

struct Option {
    std::vector<OptionNameComponent> name;
    OptionValue value;
};

// --- shared: number ranges (reserved / extension ranges) -------------------

// Inclusive [start, end]; `end` may be a max sentinel (see kMax* above).
struct NumberRange {
    std::int32_t start = 0;
    std::int32_t end = 0;
};

struct ReservedNode {
    std::vector<NumberRange> ranges;
    std::vector<std::string> names;
};

// --- enums ------------------------------------------------------------------

struct EnumValueNode {
    std::string name;
    std::int32_t number = 0;
    std::vector<Option> options;
    std::string fqn;  // set by the FQN-computation pass
};

struct EnumNode {
    std::string name;
    std::size_t offset = 0;  // source byte offset (the name token), for diagnostics
    Visibility visibility = Visibility::Default;
    // normalized from syntax at parse time; refined for editions by the feature pass
    EnumOpenness openness = EnumOpenness::Open;
    std::vector<EnumValueNode> values;
    std::vector<ReservedNode> reserved;
    std::vector<Option> options;
    std::string fqn;  // set by the FQN-computation pass
};

// --- fields -----------------------------------------------------------------

struct FieldNode {
    std::string name;
    std::string type_name;  // as written: a scalar keyword or a (possibly qualified) type reference
    std::int32_t number = 0;
    // Source byte offset (the field name token) -> file:line:col via FileNode::source +
    // render_error. Only the nodes a diagnostic points at carry an offset; add one to a node
    // (a oneof, say) when a pass starts reporting against it.
    std::size_t offset = 0;

    // Decode-relevant attributes: set by the parser and the feature pass, corrected for message
    // types by type resolution; [packed] also sets repeated_encoding.
    FieldPresence presence = FieldPresence::Explicit;
    bool is_repeated = false;
    RepeatedEncoding repeated_encoding = RepeatedEncoding::Expanded;
    bool is_group = false;
    MessageEncoding message_encoding = MessageEncoding::LengthPrefixed;
    // [default = ...] in any syntax, as parsed: a number is an int, uint or double, an enum
    // default is an Identifier holding the value's name, and a bool is Identifier "true" or
    // "false". Reading it needs the field's resolved type. A message or list literal here means
    // invalid input. No generator reads it, since the decoders don't apply defaults.
    std::optional<OptionValue> default_value;

    std::vector<Option> options;  // all options retained raw

    // Set by the FQN-computation pass for extension fields only (declaration scope + name);
    // empty for other fields.
    std::string fqn;

    // set by the type-resolution pass:
    std::string resolved_type_fqn;  // empty for scalar types
    bool is_message_type = false;
    bool is_enum_type = false;
};

struct MapFieldNode {
    std::string name;
    std::string key_type;
    std::string value_type;
    std::int32_t number = 0;
    std::size_t offset = 0;  // source byte offset (the field name token), for diagnostics
    std::vector<Option> options;

    // set by the type-resolution pass (resolves the value type; map keys are always scalar):
    std::string resolved_value_type_fqn;
    bool value_is_message = false;
    bool value_is_enum = false;
};

struct OneofNode {
    std::string name;
    std::vector<FieldNode> fields;
    std::vector<Option> options;
};

struct ExtensionRangeNode {
    std::vector<NumberRange> ranges;
    std::vector<Option> options;
};

// --- messages / extend / file ----------------------------------------------

struct MessageNode;  // recursive (nested_messages)

// `extend Extendee { ... }`. Valid at file scope (FileNode::extends) and nested
// in a message (MessageNode::extends). A group inside it becomes a FieldNode with
// is_group = true here, plus a synthesized MessageNode in the enclosing scope.
struct ExtendNode {
    std::string extendee_type_name;
    std::size_t offset = 0;  // source byte offset (the `extend` keyword), for diagnostics
    std::vector<FieldNode> fields;
    // No options: ExtensionElement admits only fields and groups (see parser.cpp).
};

struct MessageNode {
    std::string name;
    std::size_t offset = 0;  // source byte offset (the name token), for diagnostics
    Visibility visibility = Visibility::Default;
    std::vector<FieldNode> fields;
    std::vector<MapFieldNode> map_fields;
    std::vector<OneofNode> oneofs;
    std::vector<EnumNode> enums;
    std::vector<MessageNode> nested_messages;
    std::vector<ReservedNode> reserved;
    std::vector<ExtensionRangeNode> extension_ranges;
    std::vector<ExtendNode> extends;
    std::vector<Option> options;
    std::string fqn;  // set by the FQN-computation pass
};

struct ImportNode {
    std::string path;
    ImportKind kind = ImportKind::Standard;
    std::size_t offset = 0;  // source byte offset (the path string), for diagnostics
};

struct FileNode {
    SyntaxLevel syntax_level = SyntaxLevel::Proto2;  // absent syntax/edition decl => proto2
    std::string edition;                             // for SyntaxLevel::Edition (e.g. "2023")
    // Source byte offset of the edition string, where the feature pass reports an edition it has
    // no defaults for.
    std::size_t edition_offset = 0;
    std::string package;
    std::string filename;
    SourceId
        source;  // set by the resolver; combined with a node's `offset` to render file:line:col
    std::vector<ImportNode> imports;
    std::vector<MessageNode> messages;
    std::vector<EnumNode> enums;
    std::vector<ExtendNode> extends;
    std::vector<Option> options;
};

}  // namespace rapidproto
