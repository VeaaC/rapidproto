#include "rapidproto/resolver.hpp"

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "rapidproto/ast.hpp"
#include "rapidproto/lexer.hpp"
#include "rapidproto/parser.hpp"
#include "rapidproto/range.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source.hpp"
#include "rapidproto/source_id.hpp"
#include "rapidproto/wellknown.hpp"

namespace rapidproto {
namespace {

// The import graph is resolved by a recursive DFS (Resolver::visit). A deep import CHAIN (a file
// imports a file imports ... thousands deep) would overflow the stack, so cap the chain depth and
// fail cleanly -- the safety floor is unconditional: never crash, even on a hostile input set. Real
// import chains are double-digit at most.
constexpr std::size_t kMaxImportDepth = 100;

// A file's text, or why it can't be read. Only a regular file is read: ifstream opens a directory
// on Linux and reads nothing, which made a directory an empty schema, and a device such as
// /dev/zero never ends.
Result<std::string> read_file_contents(const std::filesystem::path& path) {
    std::error_code ec;
    const std::filesystem::file_status status = std::filesystem::status(path, ec);
    if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status)) {
        return Error{
            0, "'" + path.string() + "' is " +
                   (std::filesystem::is_directory(status) ? "a directory" : "not a regular file")};
    }
    errno = 0;
    const std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::string message = "cannot read '" + path.string() + "'";
        if (errno != 0) {  // the streams don't promise errno, but set it where we build
            message += ": " + std::generic_category().message(errno);
        }
        return Error{0, std::move(message)};
    }
    std::ostringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

// Lex + parse one source into a FileNode (filename set), tagging any lex/parse error with `id` and
// a source byte offset, so it renders as file:line:col.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): filename vs source, distinct roles
Result<FileNode> parse_source(const std::string& filename, std::string source, SourceId id) {
    auto lexed_result = lex(std::move(source));
    if (!lexed_result) {
        Error error = std::move(lexed_result).error();
        error.source = id;  // the lexer's byte offset indexes into this source
        return error;
    }
    const LexResult lexed = std::move(lexed_result).value();

    auto parsed = parse_file(Range<Token>(lexed.tokens));
    if (!parsed) {
        // Parser offsets are token indices; map back to a source byte offset.
        Error error = std::move(parsed).error();
        const std::size_t token_index = error.byte_offset;
        std::size_t byte_offset = lexed.source ? lexed.source->size() : 0;
        if (token_index < lexed.tokens.size()) {
            byte_offset = lexed.tokens[token_index].byte_offset;
        }
        error.byte_offset = byte_offset;
        error.source = id;
        return error;
    }
    if (const Range<Token> rest = parsed.value().remaining; !rest.empty()) {
        return Error{id, rest.front().byte_offset, unexpected_token(rest)};
    }

    FileNode file = std::move(parsed.value().value);
    file.filename = filename;
    return file;
}

enum class Color : std::uint8_t { Gray, Black };

// How the resolver obtains source text. Chosen ONCE from the config -- the filesystem (search the
// include paths) or the in-memory provider (the request-frame front-end) -- so the resolver body has
// a single uniform path with no per-call "do we have a provider?" branch.
struct SourceAccess {
    // Resolve the entry ARGUMENT to {canonical name, text}, or the reason it cannot be read. The
    // name is the identity key the file registers under (so an entry that is also imported dedupes);
    // it is derived differently from how the file is read, which is why this returns both.
    std::function<Result<std::pair<std::string, std::string>>(const std::string&)> fetch_entry;
    // Resolve an import by its canonical path to its text: nullopt if neither this source nor the
    // embedded well-known types have it, an error if this source has it but can't read it. The WKT
    // fallback lives INSIDE each source (not in the resolver body) so a source that OWNS a path -- a
    // first include-path match, even an unreadable one -- is never silently shadowed by a stock WKT.
    std::function<std::optional<Result<std::string>>(const std::string&)> fetch_import;
    // The note under a "cannot find" error for an import: what to do differs by source.
    std::string import_not_found_note;
};

// The embedded well-known types, the shared last resort when a source does not own an import path.
std::optional<Result<std::string>> wellknown_fallback(const std::string& import_path,
                                                      bool use_wellknown) {
    if (use_wellknown) {
        if (auto embedded = wellknown_source(import_path)) {
            return Result<std::string>(std::string(*embedded));
        }
    }
    return std::nullopt;
}

// In-memory (the request-frame front-end, native or wasm): the host hands the entry under the
// canonical name any importer would use, so that name is both the identity and the lookup key;
// imports look up the same provider. Filesystem canonicalization is skipped, because the sources do
// not come from the disk.
SourceAccess make_provider_access(const ResolverConfig::SourceProvider& provider,
                                  bool use_wellknown) {
    return SourceAccess{
        [provider](const std::string& entry) -> Result<std::pair<std::string, std::string>> {
            if (auto text = provider(entry)) {
                return std::make_pair(entry, std::move(*text));
            }
            return Error{0, "cannot find '" + entry + "'"};
        },
        [provider,
         use_wellknown](const std::string& import_path) -> std::optional<Result<std::string>> {
            // The provider owns the file if it has it; otherwise the embedded WKTs.
            if (auto provided = provider(import_path)) {
                return Result<std::string>(std::move(*provided));
            }
            return wellknown_fallback(import_path, use_wellknown);
        },
        "include the directory this import path is relative to",
    };
}

// Filesystem (native CLI): an entry's identity is its name relative to the include paths, but it is
// READ from the path given (which may be outside any include path); imports are searched across the
// include paths, the first match owning the file.
SourceAccess make_filesystem_access(const std::vector<std::string>& include_paths,
                                    bool use_wellknown) {
    return SourceAccess{
        [include_paths](const std::string& entry) -> Result<std::pair<std::string, std::string>> {
            auto text = read_file_contents(entry);
            if (!text) {
                return std::move(text).error();
            }
            return std::make_pair(canonical_entry_name(entry, include_paths),
                                  std::move(text).value());
        },
        [include_paths,
         use_wellknown](const std::string& import_path) -> std::optional<Result<std::string>> {
            for (const auto& include : include_paths) {
                if (include.empty()) {
                    continue;  // an empty include entry would silently mean "search CWD"
                }
                const std::filesystem::path full = std::filesystem::path(include) / import_path;
                std::error_code error;
                const std::filesystem::file_status status = std::filesystem::status(full, error);
                if (status.type() == std::filesystem::file_type::none) {
                    // Neither there nor missing: the lookup itself failed, e.g. an -I directory
                    // that can't be searched. Looking further could pick up a shadowed copy.
                    return Result<std::string>(
                        Error{0, "cannot read '" + full.string() + "': " + error.message()});
                }
                // A directory doesn't hold the file, so the search goes on, as protoc's does.
                if (std::filesystem::exists(status) && !std::filesystem::is_directory(status)) {
                    // The first include path that has the file owns it: do not fall through to a
                    // shadowed copy (or the embedded WKT) if it happens to be unreadable -- return
                    // read_file_contents directly, error and all.
                    return read_file_contents(full);
                }
            }
            return wellknown_fallback(import_path,
                                      use_wellknown);  // no owner: WKTs are last resort
        },
        "point -I at the directory this import path is relative to",
    };
}

SourceAccess make_source_access(const ResolverConfig& config) {
    if (config.source_provider) {
        return make_provider_access(config.source_provider, config.use_wellknown);
    }
    return make_filesystem_access(config.include_paths, config.use_wellknown);
}

// DFS import resolver with white/gray/black cycle detection and post-order (topological)
// collection.
class Resolver {
public:
    Resolver(const ResolverConfig& config, SourceRegistry& sources)
        : m_access(make_source_access(config)), m_sources(sources) {}

    // Resolve every entry into ONE union set. Entries visit in argument order; a file reached
    // twice -- listed twice, or listed AND imported by an earlier entry -- resolves once (the
    // canonical name is the identity), so the union stays a set and the topological order holds
    // across entries.
    Result<ResolvedFileSet> run(const std::vector<std::string>& entry_files) {
        for (const std::string& entry_file : entry_files) {
            auto resolved = m_access.fetch_entry(entry_file);
            if (!resolved) {
                return std::move(resolved).error();
            }
            auto& [entry_name, text] = resolved.value();
            if (m_parsed.count(entry_name) != 0) {
                // Already resolved via an earlier entry (as it, or as its import). We read it to
                // learn its name; the re-read of an already-resolved file is negligible and keeps
                // the single fetch_entry op. One intended consequence of reading before this check:
                // an entry listed by a path that is not readable as typed is now reported above even
                // if its canonical name was already imported -- where the pre-seam resolver named it
                // without reading and deduped it silently. Surfacing a typo'd/absent entry path is
                // the better behavior, and no successful run's output changes.
                continue;
            }
            // Diagnostics name an entry as it was given, the way a compiler names its input.
            if (auto error = visit(entry_name, entry_file, std::move(text))) {
                return *error;
            }
        }

        ResolvedFileSet set;
        for (auto& name : m_order) {
            set.file_index.emplace(name, set.files.size());
            set.files.push_back(std::move(m_parsed[name]));
        }
        return set;
    }

private:
    // Render the current gray DFS stack as a cycle path ending back at `import_path`.
    std::string render_cycle(const std::string& import_path) const {
        std::string message = "import cycle: ";
        const auto start = std::find(m_stack.begin(), m_stack.end(), import_path);
        for (auto it = start; it != m_stack.end(); ++it) {
            message += *it;
            message += " -> ";
        }
        message += import_path;
        return message;
    }

    // Resolve the file `name` (its identity) and its imports; diagnostics call it `display`.
    // Returns an Error on failure, nullopt on success.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): identity vs display, distinct roles
    std::optional<Error> visit(const std::string& name, const std::string& display,
                               std::string source) {
        m_color[name] = Color::Gray;
        m_stack.push_back(name);

        // Register the source (copies the text) so a parse error -- or a later semantic error that
        // points into this file -- can be rendered as file:line:col.
        const SourceId id = m_sources.add(display, source);
        auto file_result = parse_source(name, std::move(source), id);
        if (!file_result) {
            return std::move(file_result).error();
        }
        FileNode file = std::move(file_result).value();
        file.source = id;  // so a semantic error pointing at one of this file's nodes can render

        const std::vector<ImportNode> imports = file.imports;
        m_parsed.emplace(name, std::move(file));

        for (const ImportNode& import : imports) {
            // Canonicalize so different spellings of the same path map to one entry.
            const std::string import_path = canonical_import_path(import.path);
            if (const auto found = m_color.find(import_path); found != m_color.end()) {
                if (found->second == Color::Gray) {
                    return Error{id, import.offset, render_cycle(import_path)};
                }
                continue;  // Black: already fully resolved (diamond dependency)
            }
            auto import_source = m_access.fetch_import(import_path);
            if (!import_source) {
                Error error{id, import.offset, "cannot find '" + import_path + "'"};
                error.note = Note{{}, 0, m_access.import_not_found_note};
                return error;
            }
            if (!*import_source) {  // found, but unreadable
                Error error = std::move(*import_source).error();
                error.source = id;
                error.byte_offset = import.offset;
                return error;
            }
            // m_stack.size() is the current import-chain depth.
            if (m_stack.size() >= kMaxImportDepth) {
                return Error{id, import.offset,
                             "the import chain is longer than " + std::to_string(kMaxImportDepth) +
                                 " files"};
            }
            if (auto error = visit(import_path, import_path, std::move(*import_source).value())) {
                return error;
            }
        }

        m_color[name] = Color::Black;
        m_stack.pop_back();
        m_order.push_back(name);  // post-order => topological
        return std::nullopt;
    }

    SourceAccess m_access;  // filesystem or in-memory; chosen once from the config
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-const-or-ref-data-members): borrowed for the run
    SourceRegistry& m_sources;  // every loaded file is registered here (filename + text)
    std::unordered_map<std::string, Color> m_color;
    std::unordered_map<std::string, FileNode> m_parsed;
    std::vector<std::string> m_stack;  // current gray DFS path (for cycle diagnostics)
    std::vector<std::string> m_order;
};

}  // namespace

std::string canonical_import_path(const std::string& import_path) {
    return std::filesystem::path(import_path).lexically_normal().generic_string();
}

std::string canonical_entry_name(const std::string& entry,
                                 const std::vector<std::string>& include_paths) {
    // Under no include path, the name is the entry made absolute, which is what decides where its
    // header lands: header_path reduces an absolute name to its basename, the rule the CMake helper
    // documents. The spelling as given would become the header's PATH, and a `../` one would put it
    // outside --out-dir. absolute() only prepends the cwd; it does NOT collapse `..`, and must not:
    // that is a textual rewrite, so `lnk/../x.proto` with `lnk` a symlink would name a file the OS
    // never would.
    std::error_code ec;
    std::filesystem::path fallback = std::filesystem::absolute(entry, ec);
    if (ec) {
        fallback = entry;
    }
    const std::filesystem::path abs_entry = std::filesystem::weakly_canonical(entry, ec);
    if (ec) {
        return fallback.string();
    }
    for (const auto& include : include_paths) {
        const std::filesystem::path abs_include = std::filesystem::weakly_canonical(include, ec);
        if (ec) {
            continue;
        }
        const std::filesystem::path relative =
            std::filesystem::relative(abs_entry, abs_include, ec);
        if (ec || relative.empty()) {
            continue;
        }
        const std::string name = relative.generic_string();
        if (name.rfind("..", 0) != 0) {  // entry is under this include path
            return name;
        }
    }
    return fallback.string();
}

Result<ResolvedFileSet> resolve(const std::string& entry_file, const ResolverConfig& config,
                                SourceRegistry& sources) {
    return Resolver(config, sources).run({entry_file});
}

Result<ResolvedFileSet> resolve(const std::string& entry_file, const ResolverConfig& config) {
    SourceRegistry discard;  // callers using this overload do not render with line:col
    return Resolver(config, discard).run({entry_file});
}

Result<ResolvedFileSet> resolve(const std::vector<std::string>& entry_files,
                                const ResolverConfig& config, SourceRegistry& sources) {
    return Resolver(config, sources).run(entry_files);
}

}  // namespace rapidproto
