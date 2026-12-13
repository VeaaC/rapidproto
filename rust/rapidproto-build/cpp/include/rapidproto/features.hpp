#pragma once

// Editions feature resolution. After parsing, this walks the AST top-down and resolves each feature
// that affects decoding. A scope starts from its parent's features and applies its own `features.*`
// options. The chain starts at the edition's defaults and runs through the file, each enclosing
// message and a oneof, to a field's `[features.*]` or an enum's `option features.*`. An extend
// block passes its scope through.
//
// The results go into FieldNode::presence, repeated_encoding and message_encoding and into
// EnumNode::openness. Proto2 and proto3 files keep what the parser set. Type resolution and
// [packed] can still change a field afterwards.

#include <variant>

#include "rapidproto/ast.hpp"
#include "rapidproto/result.hpp"

namespace rapidproto {

struct ResolvedFileSet;  // defined in rapidproto/resolver.hpp

// Resolves the features of every editions file in place and leaves proto2 and proto3 files alone.
// Fails on an edition the schema reader has no defaults for: a later edition may change a
// default, and reading it with another edition's defaults would give wrong code without an error.
Result<std::monostate> resolve_features(FileNode& file);
Result<std::monostate> resolve_features(ResolvedFileSet& file_set);

}  // namespace rapidproto
