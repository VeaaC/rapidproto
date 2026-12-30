#pragma once

// Import resolver: reads and parses the entry .proto files and all their transitive imports, and
// returns the file set in dependency order, imports first. An import is looked up in the include
// paths, or through `source_provider` when one is set, and then among the embedded well-known
// types. An import cycle, a missing import or a parse error fails the resolve.

#include <cstddef>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source.hpp"

namespace rapidproto {

struct ResolverConfig {
    // Reads a file's text by name, or nullopt if it has no such file (see source_provider).
    using SourceProvider = std::function<std::optional<std::string>(const std::string&)>;

    std::vector<std::string> include_paths;  // searched in order for imports
    bool use_wellknown = true;  // fall back to embedded WKTs after the include paths or provider
    // In-memory sources, for a host that sends them (the Rust generator's request frame, native or
    // wasm). When set, every source is read through it instead of the disk, and `include_paths` is
    // ignored. An entry is read by the name it was given, an import by its canonical path. The
    // embedded well-known types are still the fallback, so a provider needn't carry them. Returns
    // the file's text, or nullopt if it has no such file; resolution then goes on as it would from
    // the disk, to the well-known types or a not-found error.
    //
    // An entry name isn't canonicalized, so the host must pass an entry under the name an importer
    // would use for it. Otherwise the file resolves twice, as entry and as import, and its types
    // collide.
    SourceProvider source_provider;
};

struct ResolvedFileSet {
    std::vector<FileNode> files;  // topological order: a file's imports precede it
    std::unordered_map<std::string, std::size_t> file_index;  // canonical name -> index in `files`
};

// Resolves `entry_file` and its transitive imports, registering every loaded file in `sources`
// (an entry under the name it was given, an import under its import path) so render_error can
// print a returned Error as `file:line:col`. A file is registered before it is parsed, so the
// caller can render an error from a failed resolve too.
Result<ResolvedFileSet> resolve(const std::string& entry_file, const ResolverConfig& config,
                                SourceRegistry& sources);

// Convenience overload for callers that do not render errors with line:col (the source registry is
// discarded). Errors still carry their message; only the file:line:col rendering is unavailable.
Result<ResolvedFileSet> resolve(const std::string& entry_file, const ResolverConfig& config);

// Resolves several entries into one set, for a batch generation. Entries are visited in argument
// order, and a file reached twice (listed twice, or listed and imported by another entry) resolves
// once by its canonical name, so shared imports parse once and the batch has one dependency order.
// A one-entry batch gives the same result as the single-entry overloads.
Result<ResolvedFileSet> resolve(const std::vector<std::string>& entry_files,
                                const ResolverConfig& config, SourceRegistry& sources);

// Normalize an import path to a stable canonical key (collapses "./" and "x/../"), so the same file
// imported via different spellings maps to one entry. Used by the resolver and the type resolver's
// visibility lookup so both agree on file identity.
std::string canonical_import_path(const std::string& import_path);

// The canonical key for an entry given as a disk path: its import path relative to the first
// include path containing it (so an entry that is also imported maps to the same key), else the
// path made absolute. The path as given is tried first, without resolving symbolic links, then the
// resolved one. The CLI uses it to match entries against a batch's resolved files.
std::string canonical_entry_name(const std::string& entry,
                                 const std::vector<std::string>& include_paths);

}  // namespace rapidproto
