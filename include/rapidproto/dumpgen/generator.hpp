// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The debug dumper's generator. It writes `<stem>.rp.dump.hpp`, which prints a decoded arena
// message as JSON-like text for debugging; it isn't a JSON codec or a serializer. The dump reads
// the message through the arena header's accessors, named from the same CppNameTable.

#include <string>

#include "rapidproto/arenagen/layout.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/naming.hpp"

namespace rapidproto::dumpgen {

// Writes the debug-dumper header for `file`. `names` and `layouts` must be the ones the arena
// header was written with. The accessor and type names come from `names`. From `layouts` the
// dumper rebuilds the arena generator's derived names (the oneof visit-tag structs and
// has_unknown_fields()) and learns which fields the profile drops or keeps raw.
std::string generate_header(const FileNode& file, const codegen::CppNameTable& names,
                            const arenagen::LayoutSet& layouts);

}  // namespace rapidproto::dumpgen
