#pragma once

// Streaming-decoder code generator: turns one analyzed FileNode into the C++ header text a
// consumer includes to decode that file's messages.

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/naming.hpp"

namespace rapidproto::streamgen {

// Generate the streaming-decoder header text for `file` from a prebuilt C++ name table. When
// emitting a whole resolved set, build the table ONCE with `build_cpp_names(any_file, set.files,
// effective_ns_prefix(prefix), std::string(kStreamRoot))` and call this per file -- the table is
// identical for every file in the set, so this avoids an O(files^2) rebuild. The table also carries
// the namespace prefix and the model root.
//
// Precondition: `file` (and every file the table was built from) has been ANALYZED -- run
// `analyze()` on the ResolvedFileSet first; otherwise a field referencing a user-defined (message/
// enum) type would emit an empty type name.
std::string generate_header(const FileNode& file, const codegen::CppNameTable& symbols);

// Convenience: build the name table for `file` and emit. `all_files` is the whole resolved set
// (topological order; a file's imports precede it, and `file` is one of them) so a field whose type
// comes from an imported file resolves to that file's dedup-stable name. Pass
// `ResolvedFileSet::files`.
//
// `namespace_prefix` (dot-separated, e.g. "rp" or "my.decoders") is the ROOT the generated code
// lives under: a proto `package a.b` becomes `namespace prefix::stream::a::b`. Empty means the
// default (`rp`), NOT "no prefix" -- see codegen::effective_ns_prefix, which substitutes it, and
// cli::parse_args, which refuses an empty value at the CLI. Coexistence with protoc's headers
// needs no flag: the roots keep every generated name clear of protoc's `a::b`.
std::string generate_header(const FileNode& file, const std::vector<FileNode>& all_files,
                            const std::string& namespace_prefix = {});

// Convenience for a self-contained file with no cross-file type references (only `file` is
// indexed).
std::string generate_header(const FileNode& file);

// Two sibling messages in `file`, at any depth, that each need the other defined first in the
// streaming header, or nullopt. No order of them compiles, so rapidprotoc refuses the schema.
std::optional<std::pair<const MessageNode*, const MessageNode*>> find_order_cycle(
    const FileNode& file);

}  // namespace rapidproto::streamgen
