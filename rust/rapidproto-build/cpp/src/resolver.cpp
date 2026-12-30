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

// Resolver::visit recurses once per import, so a long enough import chain would overflow the
// stack. A chain of more files than this fails with an error instead.
constexpr std::size_t kMaxImportDepth = 100;

// A file's text, or why it can't be read. Only a regular file is read: ifstream opens a directory
// on Linux and reads nothing from it, and a device such as /dev/zero never ends.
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

    FileNode file = std::move(parsed.value().value);
    file.filename = filename;
    return file;
}

enum class Color : std::uint8_t { Gray, Black };

// How the resolver gets source text, chosen once from the config: the filesystem, searching the
// include paths, or the in-memory provider of the Rust generator's request frame.
struct SourceAccess {
    // Resolves an entry, as given, to {canonical name, text}, or why it can't be read. The name is
    // the key the file registers under, so an entry that is also imported resolves once. It isn't
    // always the path the text was read from, and both are returned.
    std::function<Result<std::pair<std::string, std::string>>(const std::string&)> fetch_entry;
    // Resolves an import by its canonical path: its text, an error if this source has the file but
    // can't read it, or nullopt if neither this source nor the embedded well-known types have it.
    // Each source applies the well-known fallback itself, so a file the source has, such as a first
    // include-path match, is never replaced by the embedded copy, even when it can't be read.
    std::function<std::optional<Result<std::string>>(const std::string&)> fetch_import;
    // The note under a "cannot find" error for an import: what to do differs by source.
    std::string import_not_found_note;
};

// The embedded well-known types, the last resort when a source doesn't have an import.
std::optional<Result<std::string>> wellknown_fallback(const std::string& import_path,
                                                      bool use_wellknown) {
    if (use_wellknown) {
        if (auto embedded = wellknown_source(import_path)) {
            return Result<std::string>(std::string(*embedded));
        }
    }
    return std::nullopt;
}

// In-memory, for the Rust generator's request frame (native or wasm). The host passes each entry
// under the name an importer would use, so that name is both the key and what the provider is
// asked for, and imports go to the same provider. No filesystem canonicalization runs, since the
// sources don't come from the disk.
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
            // The provider's copy if it has one, else the embedded well-known types.
            if (auto provided = provider(import_path)) {
                return Result<std::string>(std::move(*provided));
            }
            return wellknown_fallback(import_path, use_wellknown);
        },
        "include the directory this import path is relative to",
    };
}

// Filesystem, for the native CLI. An entry is read from the path given, which may be outside every
// include path, but named relative to the include paths. An import belongs to the first include
// path that has it.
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
                if (error == std::errc::permission_denied) {
                    // An -I directory that can't be searched may hold the file, so looking further
                    // could pick up a shadowed copy. protoc stops here too.
                    return Result<std::string>(
                        Error{0, "cannot read '" + full.string() + "': " + error.message()});
                }
                // A directory doesn't hold the file, so the search goes on, as protoc's does.
                // import_target (cli/driver.hpp) follows the same rule.
                if (std::filesystem::exists(status) && !std::filesystem::is_directory(status)) {
                    return read_file_contents(full);
                }
            }
            return wellknown_fallback(import_path, use_wellknown);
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

    Result<ResolvedFileSet> run(const std::vector<std::string>& entry_files) {
        for (const std::string& entry_file : entry_files) {
            auto resolved = m_access.fetch_entry(entry_file);
            if (!resolved) {
                return std::move(resolved).error();
            }
            auto& [entry_name, text] = resolved.value();
            if (m_parsed.count(entry_name) != 0) {
                // Already resolved, as an earlier entry or as one's import. The entry was read to
                // learn its name, so an entry path that can't be read fails above even then.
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

        // Register the source (copies the text) so a parse error, or a later semantic error that
        // points into this file, can be rendered as file:line:col.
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

// `path` as an absolute path with its links unresolved and its `.` parts dropped, or nullopt if a
// `..` follows a directory name, since after a link it names another directory. Leading `..`s step
// up from the working directory because getcwd has no links and Windows collapses `..` as text.
// cli::lexically_absolute, by contrast, collapses every `..`, as CMake and Ninja do.
std::optional<std::filesystem::path> absolute_as_given(const std::string& path) {
    const std::filesystem::path given(path);
    const bool relative = !given.has_root_path();
    std::error_code ec;
    std::filesystem::path out;
    std::filesystem::path rest = given;
    if (relative) {
        out = std::filesystem::current_path(ec);
    } else {
        rest = std::filesystem::absolute(given, ec);
    }
    if (ec) {
        return std::nullopt;
    }
    bool leading = relative;
    for (const std::filesystem::path& part : rest) {
        if (part == "..") {
            if (!leading) {
                return std::nullopt;
            }
            out = out.parent_path();
        } else if (part != "." && !part.empty()) {
            leading = false;
            out /= part;
        }
    }
    return out;
}

// `entry` relative to `include` by its components, or nullopt if `include` doesn't hold it.
std::optional<std::string> name_below(const std::filesystem::path& entry,
                                      const std::filesystem::path& include) {
    const auto [in_include, in_entry] =
        std::mismatch(include.begin(), include.end(), entry.begin(), entry.end());
    if (in_include != include.end() || in_entry == entry.end()) {
        return std::nullopt;
    }
    std::filesystem::path relative;
    for (auto part = in_entry; part != entry.end(); ++part) {
        relative /= *part;
    }
    return relative.generic_string();
}

// `resolved_entry` relative to `include` with the include's links resolved, or nullopt if the
// entry isn't under it.
std::optional<std::string> name_resolved(const std::filesystem::path& resolved_entry,
                                         const std::string& include) {
    std::error_code ec;
    const std::filesystem::path resolved_include = std::filesystem::weakly_canonical(include, ec);
    if (ec) {
        return std::nullopt;
    }
    const std::filesystem::path relative =
        std::filesystem::relative(resolved_entry, resolved_include, ec);
    // Not under this include path: no relation, the include path itself, or a `..` first.
    if (ec || relative.empty() || relative == "." || *relative.begin() == "..") {
        return std::nullopt;
    }
    return relative.generic_string();
}

}  // namespace

std::string canonical_import_path(const std::string& import_path) {
    return std::filesystem::path(import_path).lexically_normal().generic_string();
}

std::string canonical_entry_name(const std::string& entry,
                                 const std::vector<std::string>& include_paths) {
    // An entry under no include path is named by its absolute path, because that decides where its
    // header lands: header_path reduces an absolute name to its basename, while the path as given
    // would become the header's path, and a `../` one would land outside --out-dir. absolute()
    // only prepends the cwd. It must not collapse `..`, which is a textual rewrite: with `lnk` a
    // symlink, `lnk/../x.proto` collapsed would name a file the OS never would.
    std::error_code ec;
    std::filesystem::path fallback = std::filesystem::absolute(entry, ec);
    if (ec) {
        fallback = entry;
    }
    const std::filesystem::path resolved_entry = std::filesystem::weakly_canonical(entry, ec);
    const bool resolved = !ec;
    // As given first, as protoc names an entry: one under a symbolic link keeps the link's name,
    // which its imports use. An include path whose `..` follows a directory name still takes its
    // turn, compared against the entry's resolved path.
    if (const std::optional<std::filesystem::path> given_entry = absolute_as_given(entry)) {
        for (const auto& include : include_paths) {
            if (include.empty()) {
                continue;
            }
            std::optional<std::string> name;
            if (const std::optional<std::filesystem::path> given = absolute_as_given(include)) {
                name = name_below(*given_entry, *given);
            } else if (resolved) {
                name = name_resolved(resolved_entry, include);
            }
            if (name) {
                return *name;
            }
        }
    }
    // Then resolved throughout, for an entry with a `..` after a directory name, or one whose
    // include path is reached through a link.
    if (resolved) {
        for (const auto& include : include_paths) {
            if (std::optional<std::string> name = name_resolved(resolved_entry, include)) {
                return *name;
            }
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
