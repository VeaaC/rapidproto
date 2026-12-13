#pragma once

// The streaming-decoder generator: turns one analyzed FileNode into the text of the C++ header a
// user includes to decode that file's messages.

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/naming.hpp"

namespace rapidproto::streamgen {

// Generate the streaming-decoder header text for `file` from a prebuilt name table, which also
// carries the namespace prefix and the model root. For a whole resolved set, build the table once
// with `build_cpp_names(any_file, set.files, effective_ns_prefix(prefix),
// std::string(kStreamRoot))` and call this per file: the table is the same for every file, and
// rebuilding it per file costs O(files^2).
//
// `file`, and every file the table was built from, must have been through `analyze()`. Otherwise a
// field of a message or enum type names an undeclared `rp_type_not_in_name_table__` identifier,
// and a debug build asserts.
std::string generate_header(const FileNode& file, const codegen::CppNameTable& symbols);

// Convenience: build the name table for `file` and emit. `all_files` is the whole resolved set in
// topological order (a file's imports precede it, and `file` is among them), so a field whose type
// comes from an imported file gets that file's dedup-stable name. Pass `ResolvedFileSet::files`.
//
// `namespace_prefix` (dot-separated, e.g. "rp" or "my.decoders") is the root the generated code
// lives under: `package a.b` becomes `namespace <prefix>::stream::a::b`. Empty means the default,
// `rp`, which codegen::effective_ns_prefix substitutes; cli::parse_args refuses an empty value. The
// roots keep generated names apart from protoc's `a::b`, with the exceptions listed in
// docs/using-both-models.md#next-to-protoc-generated-code.
std::string generate_header(const FileNode& file, const std::vector<FileNode>& all_files,
                            const std::string& namespace_prefix = {});

// Convenience for a self-contained file with no cross-file type references (only `file` is
// indexed).
std::string generate_header(const FileNode& file);

// Two sibling messages in `file`, at any depth, on a dependency cycle in the streaming header, such
// as two that each use a type nested in the other, or nullopt. No order of them compiles, so
// rapidprotoc refuses the schema.
std::optional<std::pair<const MessageNode*, const MessageNode*>> find_order_cycle(
    const FileNode& file);

}  // namespace rapidproto::streamgen
