#pragma once

// Option interpretation: copies [packed] and [default] into typed AST fields, in place. Every
// option also stays raw, as the parsed text-format value; option names aren't resolved and
// descriptor.proto isn't read.
//
//   [packed = true|false]                   -> FieldNode::repeated_encoding, repeated packable
//                                              scalars and enums only
//   [default = X], in any syntax            -> FieldNode::default_value
//   option message_set_wire_format = true;  -> a warning in `warnings`, never an error; the
//                                              message decodes as unknown fields
//
// The editions features (field_presence, enum_type, repeated_field_encoding, message_encoding)
// are resolved earlier by resolve_features, and the parser marks a group is_group and Delimited.
//
// Needs compute_fqns and type resolution first: the warning names the message by its FQN, and
// [packed] applies to enums, which only type resolution identifies. analyze() (resolve.hpp) runs
// the passes in order.

#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/result.hpp"

namespace rapidproto {

struct ResolvedFileSet;  // defined in rapidproto/resolver.hpp

// `warnings` (optional) collects non-fatal diagnostics; render_warning prints one.
void interpret_options(FileNode& file, std::vector<Error>* warnings = nullptr);
void interpret_options(ResolvedFileSet& file_set, std::vector<Error>* warnings = nullptr);

}  // namespace rapidproto
