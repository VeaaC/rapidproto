#pragma once

// Two of the analysis passes over the parsed AST, and analyze(), which runs all four in order.
// The other two are resolve_features (features.hpp) and interpret_options (interpret.hpp).
//
// compute_fqns sets the fully qualified name (FQN) of every message, enum, enum value and
// extension field in place. FQNs are absolute, such as ".pkg.Outer.Inner". As in protobuf, an
// enum value is qualified by the enum's enclosing scope (".pkg.VALUE", not ".pkg.Enum.VALUE"),
// and an extension field by the scope its `extend` block is in rather than by the extendee.
//
// resolve_types resolves every type reference (field, map value, extendee, extension and group
// types) to an FQN and a kind, and builds the symbol table and extension registry. It needs
// compute_fqns first.

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>

#include "rapidproto/ast.hpp"
#include "rapidproto/result.hpp"

namespace rapidproto {

struct ResolvedFileSet;  // defined in rapidproto/resolver.hpp

void compute_fqns(FileNode& file);
void compute_fqns(ResolvedFileSet& file_set);

enum class SymbolKind : std::uint8_t { Message, Enum };

struct SymbolTable {
    std::unordered_map<std::string, SymbolKind> symbols;  // FQN -> kind
    // FQN -> the defining node, built in the same walk as `symbols` so the generators can look up
    // a referenced type without walking the AST again. These and `extensions` point into the node
    // vectors of `file_set`, which must outlive the table. A pass after resolve_types may edit
    // nodes but must not reallocate a vector; moving `file_set` keeps the pointers valid.
    std::unordered_map<std::string, const MessageNode*> messages;
    std::unordered_map<std::string, const EnumNode*> enums;
    // (extendee FQN, field number) -> the extension's FieldNode. No generator reads it yet.
    std::map<std::pair<std::string, std::int32_t>, const FieldNode*> extensions;
    // Non-fatal diagnostics from the passes; render_warning prints one. `rapidprotoc` prints them
    // to stderr, and other callers may ignore them. A failure is the Result's Error instead, so a
    // table with warnings always means analysis succeeded.
    std::vector<Error> warnings;
};

// Resolves every type reference in `file_set` in place (resolved_type_fqn, is_message_type,
// is_enum_type, and the presence and encoding fixup for message fields) and returns the symbol
// table. Fails on an unknown or invisible type, a message or enum defined twice, an invalid map
// key, an extension of a scalar or enum, or an extension number used twice for one extendee.
// Needs compute_fqns(file_set) first.
Result<SymbolTable> resolve_types(ResolvedFileSet& file_set);

// Runs every pass in order on a resolved file set: features, FQNs, type resolution, option
// interpretation. Returns the symbol table, warnings included, or the first error. Callers run it
// on the file set resolve() (resolver.hpp) returns.
Result<SymbolTable> analyze(ResolvedFileSet& file_set);

}  // namespace rapidproto
