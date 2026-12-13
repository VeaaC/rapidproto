#pragma once

// Lookup for the embedded well-known-type .proto sources. The 11 files are vendored under
// wellknown/ (BSD-3-Clause, Google) and embedded into src/wellknown_generated.cpp by
// wellknown/embed_wellknown.py.
//
// The resolver consults this last, after the include paths or the source provider, so a copy on
// disk or from the provider wins over the embedded one.

#include <optional>
#include <string_view>

namespace rapidproto {

// Returns the embedded source for a canonical WKT import path (e.g.
// "google/protobuf/descriptor.proto"), or nullopt if it is not a well-known type.
std::optional<std::string_view> wellknown_source(std::string_view import_path);

}  // namespace rapidproto
