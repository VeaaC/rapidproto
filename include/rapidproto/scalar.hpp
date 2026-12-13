// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// Scalar-type classification for field type names, used by type resolution and option
// interpretation. is_scalar_type holds the full keyword list, and the narrower predicates are
// defined by excluding types from it. The parser and the feature pass test "string" and "bytes"
// by hand.

#include <string_view>

namespace rapidproto {

// Every built-in proto scalar keyword (the 15 wire scalar types).
inline bool is_scalar_type(std::string_view type) {
    return type == "int32" || type == "int64" || type == "uint32" || type == "uint64" ||
           type == "sint32" || type == "sint64" || type == "fixed32" || type == "fixed64" ||
           type == "sfixed32" || type == "sfixed64" || type == "float" || type == "double" ||
           type == "bool" || type == "string" || type == "bytes";
}

// Scalars a repeated field may pack: all but the length-delimited string and bytes.
inline bool is_packable_scalar(std::string_view type) {
    return is_scalar_type(type) && type != "string" && type != "bytes";
}

// Scalars allowed as a map key: the integer types, bool and string. Protobuf forbids float,
// double, bytes, enums and messages as keys, and resolve_map rejects them.
inline bool is_valid_map_key_type(std::string_view type) {
    return is_scalar_type(type) && type != "float" && type != "double" && type != "bytes";
}

}  // namespace rapidproto
