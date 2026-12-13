#include "rapidproto/interpret.hpp"

#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/scalar.hpp"
#include "rapidproto/source_id.hpp"

namespace rapidproto {
namespace {

// The value of a simple (1-component, non-extension) option named `name`, or null.
const OptionValue* find_option(const std::vector<Option>& options, std::string_view name) {
    for (const auto& option : options) {
        if (option.name.size() == 1 && !option.name[0].is_extension &&
            option.name[0].name == name) {
            return &option.value;
        }
    }
    return nullptr;
}

void interpret_field(FieldNode& field) {
    // [packed = true|false] overrides the repeated encoding of packable scalars (is_packable_scalar
    // leaves out string and bytes) and of enums, which type resolution has marked by now. An
    // unqualified scalar name is always the scalar, as in resolve_field. The parser keeps true and
    // false as identifiers.
    if (field.is_repeated && (is_packable_scalar(field.type_name) || field.is_enum_type)) {
        if (const OptionValue* packed = find_option(field.options, "packed")) {
            if (const auto* value = std::get_if<Identifier>(&packed->value)) {
                if (value->name == "true") {
                    field.repeated_encoding = RepeatedEncoding::Packed;
                } else if (value->name == "false") {
                    field.repeated_encoding = RepeatedEncoding::Expanded;
                }
            }
        }
    }
    // [default = X] in any syntax, kept as parsed (see FieldNode::default_value).
    if (const OptionValue* value = find_option(field.options, "default")) {
        field.default_value = *value;
    }
}

// A MessageSet holds only extensions, which the decoders don't decode, so they read all of it as
// unknown fields.
// The option gets a warning because an error would fail the whole file, every other message in it
// included. tests/test_interpret.cpp pins the warning.
bool declares_message_set(const MessageNode& message) {
    const OptionValue* option = find_option(message.options, "message_set_wire_format");
    if (option == nullptr) {
        return false;
    }
    const auto* value = std::get_if<Identifier>(&option->value);
    return value != nullptr && value->name == "true";
}

void interpret_message(MessageNode& message, SourceId source, std::vector<Error>* warnings) {
    if (declares_message_set(message) && warnings != nullptr) {
        const std::string name = message.fqn.empty() ? message.name : message.fqn.substr(1);
        warnings->emplace_back(
            source, message.offset,
            "'" + name +
                "' uses the MessageSet wire format, so all of it decodes as unknown fields");
    }
    for (auto& field : message.fields) {
        interpret_field(field);
    }
    for (auto& oneof : message.oneofs) {
        for (auto& field : oneof.fields) {
            interpret_field(field);
        }
    }
    for (auto& extend : message.extends) {
        for (auto& field : extend.fields) {
            interpret_field(field);
        }
    }
    for (auto& nested : message.nested_messages) {
        interpret_message(nested, source, warnings);
    }
}

}  // namespace

void interpret_options(FileNode& file, std::vector<Error>* warnings) {
    for (auto& message : file.messages) {
        interpret_message(message, file.source, warnings);
    }
    for (auto& extend : file.extends) {
        for (auto& field : extend.fields) {
            interpret_field(field);
        }
    }
}

void interpret_options(ResolvedFileSet& file_set, std::vector<Error>* warnings) {
    for (auto& file : file_set.files) {
        interpret_options(file, warnings);
    }
}

}  // namespace rapidproto
