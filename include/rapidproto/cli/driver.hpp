// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// rapidprotoc's driver: flag parsing, the resolve -> analyze pipeline, the output plan (every path
// a run writes, in an order build systems rely on; plan_outputs), and writing the headers under the
// out-dir and the depfile. rapidprotoc's main keeps what fills each planned file, its own input
// refusals, the depfile targets and the --list-inputs normalization.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source.hpp"
#include "rapidproto/version.hpp"

namespace rapidproto::cli {

// A --namespace-prefix is a dot-separated list of C++ identifiers (`[A-Za-z_][A-Za-z0-9_]*`), each
// one ns_prefix_component_problem accepts. This catches typos (`rp:`) before they reach generated
// code, and refuses values that wouldn't compile or would have to be renamed. parse_args refuses
// an empty prefix before this runs, like any empty flag value; `rp` is the default, and there is no
// "no prefix" option.
//
// Returns nullopt when `p` is usable, else the error to print.
inline std::optional<Error> namespace_prefix_problem(std::string_view p) {
    const std::string quoted = "'" + std::string(p) + "'";
    std::size_t start = 0;
    while (true) {
        const std::size_t dot = p.find('.', start);
        const std::string_view comp =
            p.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        const bool identifier =
            !comp.empty() &&
            (std::isalpha(static_cast<unsigned char>(comp[0])) != 0 || comp[0] == '_') &&
            std::all_of(comp.begin(), comp.end(), [](char ch) {
                return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
            });
        if (!identifier) {
            Error error{0, "root namespace " + quoted + " is not valid"};
            error.note = Note{{}, 0, "use C++ identifiers joined by dots, such as 'acme.rp'"};
            return error;
        }
        // Refused, never renamed (see ns_prefix_component_problem).
        if (const std::string problem = codegen::ns_prefix_component_problem(comp, start == 0);
            !problem.empty()) {
            // A component of a dotted prefix is named on its own.
            std::string message = comp == p ? std::string() : "'" + std::string(comp) + "' in ";
            message += "root namespace ";
            message += quoted;
            message += ' ';
            message += problem;
            return Error{0, std::move(message)};
        }
        if (dot == std::string_view::npos) {
            return std::nullopt;
        }
        start = dot + 1;
    }
}

// The flags parse_args handles itself; main adds the model and profile flags through `extra`.
struct Options {
    ResolverConfig config;      // -I include paths, --no-wellknown
    std::string out_dir = ".";  // --out-dir
    // --namespace-prefix (dotted, prepended to each C++ namespace). See
    // namespace_prefix_problem for what is refused and why.
    std::string namespace_prefix{codegen::kDefaultNsPrefix};
    std::string depfile;   // --depfile (emit a Make/Ninja depfile for incremental codegen)
    bool verbose = false;  // --verbose / -v: log each written file
    // Dry runs for build systems, exclusive with each other and with --depfile. The whole resolve
    // and validate pipeline runs, so a broken schema fails as generation would; then one list
    // prints and nothing is written. `list_outputs` prints every path generation would write, one
    // per line, relative to --out-dir, so a build system can declare them without copying the
    // resolver's rules. `list_inputs` prints the on-disk .proto closure (absolute, embedded
    // well-known types left out): the files whose edits can change the output list.
    bool list_outputs = false;  // --list-outputs
    bool list_inputs = false;   // --list-inputs
    std::vector<std::string> entries;
};

// parse_args' result: `options` is engaged on a successful parse. Otherwise the caller exits with
// `exit_code` (0 after --help or --version, 2 on a usage error); everything is already printed.
struct ParseResult {
    std::optional<Options> options;
    int exit_code = 0;
};

// A flag the caller adds to parse_args' own. `apply` gets the flag's value, or "" for a flag that
// takes none.
struct Flag {
    std::string_view name;
    bool takes_value = false;
    std::function<void(std::string_view)> apply;
};

// Parse argv into Options, with `extra` added to parse_args' own flags. A flag that takes a value
// accepts `--flag <value>` and `--flag=<value>`, and `-I` also `-I<dir>` and, as protoc reads it,
// `-I=<dir>`; an empty value is refused. An argument starting with '-' that names no flag is
// refused too, so a typo can't become an entry file; any other argument is an entry. --help prints
// `help` to stdout and --version the tool version, both with exit 0. A usage error prints its
// message and, when the command line itself is malformed, the first line of `help` (the one-line
// usage), both to stderr, with exit 2.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one pass over argv, all spellings
inline ParseResult parse_args(int argc, char** argv, std::string_view help,
                              const std::vector<Flag>& extra = {}) {
    const std::string_view usage = help.substr(0, help.find('\n') + 1);
    Options opts;
    std::vector<Flag> flags = {
        {"-I", true, [&](std::string_view dir) { opts.config.include_paths.emplace_back(dir); }},
        {"--no-wellknown", false, [&](std::string_view) { opts.config.use_wellknown = false; }},
        {"--out-dir", true, [&](std::string_view dir) { opts.out_dir = dir; }},
        {"--namespace-prefix", true, [&](std::string_view ns) { opts.namespace_prefix = ns; }},
        {"--depfile", true, [&](std::string_view file) { opts.depfile = file; }},
        {"--list-outputs", false, [&](std::string_view) { opts.list_outputs = true; }},
        {"--list-inputs", false, [&](std::string_view) { opts.list_inputs = true; }},
        {"--verbose", false, [&](std::string_view) { opts.verbose = true; }},
        {"-v", false, [&](std::string_view) { opts.verbose = true; }},
    };
    flags.insert(flags.end(), extra.begin(), extra.end());
    const auto usage_error = [&](const std::string& message) {
        std::cerr << "error: " << message << '\n' << usage;
        return ParseResult{std::nullopt, 2};
    };
    // The last flag that took a .proto file as its value from the following argument, and the file.
    static constexpr std::string_view kProto = ".proto";
    std::pair<std::string, std::string> proto_taken;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): argv is C's contract
    const std::vector<std::string> args(argv + 1, argv + argc);
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << help;
            return {std::nullopt, 0};
        }
        if (arg == "--version") {
            // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): argv is C's contract
            std::string tool = std::filesystem::path(argv[0]).filename().string();
            if (tool.empty()) {  // a pathological argv[0] (empty, or ending in '/')
                tool = argv[0];
            }
            // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            std::cout << tool << ' ' << kVersion << '\n';
            return {std::nullopt, 0};
        }
        if (!arg.empty() && arg[0] == '-') {
            std::string name = arg;
            std::optional<std::string> value;
            if (const std::size_t eq = arg.find('=');
                arg.rfind("--", 0) == 0 && eq != std::string::npos) {
                name = arg.substr(0, eq);
                value = arg.substr(eq + 1);
            } else if (arg.rfind("-I", 0) == 0 && arg.size() > 2) {
                name = "-I";
                value = arg.substr(arg[2] == '=' ? 3 : 2);
            }
            const auto flag = std::find_if(flags.begin(), flags.end(),
                                           [&](const Flag& known) { return known.name == name; });
            if (flag == flags.end()) {
                if (name == "--help" || name == "--version") {  // matched above when bare
                    return usage_error("'" + name + "' takes no value");
                }
                return usage_error("unknown flag '" + name + "'");
            }
            if (!flag->takes_value) {
                if (value) {
                    return usage_error("'" + name + "' takes no value");
                }
                flag->apply({});
                continue;
            }
            if (!value && i + 1 < args.size()) {
                value = args[++i];
                if (value->size() > kProto.size() &&
                    std::string_view(*value).substr(value->size() - kProto.size()) == kProto) {
                    proto_taken = {name, *value};
                }
            }
            if (!value || value->empty()) {
                return usage_error("'" + name + "' needs a value");
            }
            flag->apply(*value);
            continue;
        }
        opts.entries.push_back(arg);  // as given, which is how diagnostics name it
    }
    if (opts.entries.empty()) {
        std::cerr << "error: no .proto file given\n";
        if (const auto& [flag, file] = proto_taken; !file.empty()) {
            std::cerr << "note: '" << file << "' was taken as the value of '" << flag << "'\n";
        }
        std::cerr << usage;
        return {std::nullopt, 2};
    }
    // One question per invocation: a combined listing would need markers to be parseable, and a
    // depfile is a generation artifact a dry run must not write.
    if (opts.list_outputs || opts.list_inputs) {
        const std::string_view dry_run = opts.list_outputs ? "--list-outputs" : "--list-inputs";
        std::string_view other;
        if (opts.list_outputs && opts.list_inputs) {
            other = "--list-inputs";
        } else if (!opts.depfile.empty()) {
            other = "--depfile";
        }
        if (!other.empty()) {
            std::cerr << "error: '" << dry_run << "' and '" << other << "' cannot be combined\n";
            return {std::nullopt, 2};
        }
    }
    if (const std::optional<Error> problem = namespace_prefix_problem(opts.namespace_prefix)) {
        std::cerr << render_error(*problem, SourceRegistry{}) << '\n';
        return {std::nullopt, 2};
    }
    return {std::move(opts), 0};
}

// Resolve `entries` (one union batch) and their imports, then analyze them. On error prints to
// stderr and returns nullopt; on success prints any warnings to stderr and returns the analyzed
// file set and its symbol table. Moving the set keeps the table valid: its node pointers point into
// the set's vector storage, which the move keeps.
inline std::optional<std::pair<ResolvedFileSet, SymbolTable>> resolve_and_analyze(
    const std::vector<std::string>& entries, const ResolverConfig& config) {
    SourceRegistry sources;
    auto resolved = resolve(entries, config, sources);
    if (resolved.is_err()) {
        std::cerr << render_error(resolved.error(), sources) << '\n';
        return std::nullopt;
    }
    ResolvedFileSet set = std::move(resolved).value();
    auto analyzed = analyze(set);
    if (analyzed.is_err()) {
        std::cerr << render_error(analyzed.error(), sources) << '\n';
        return std::nullopt;
    }
    // Generation continues: a warning says the output is narrower than the schema, not that the
    // schema is bad, so it never changes the exit code.
    for (const Error& warning : analyzed.value().warnings) {
        std::cerr << render_warning(warning, sources) << '\n';
    }
    return std::make_pair(std::move(set), std::move(analyzed).value());
}

// ": <reason>" for the errno a failed file operation left, or "" if it left none. The streams don't
// promise to set errno, but they do on the platforms we build for.
inline std::string errno_reason(int err) {
    return err == 0 ? std::string() : ": " + std::generic_category().message(err);
}

// Write `content` to `path`, creating parent directories; with `log_write` (--verbose) print
// "wrote <path>" to stdout. Returns `path` on success. On failure prints an error to stderr and
// returns nullopt, so it never reports a file it didn't write.
[[nodiscard]] inline std::optional<std::filesystem::path> write_file(
    const std::filesystem::path& path, std::string_view content, bool log_write = false) {
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {  // a bare file name has an empty parent: nothing to create
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) {
            std::cerr << "error: cannot create directory '" << parent.string()
                      << "': " << error.message() << '\n';
            return std::nullopt;
        }
    }
    errno = 0;
    std::ofstream out(path, std::ios::binary);
    out << content;
    out.close();  // flushes; a full-disk or unwritable-path failure surfaces in the stream state
    if (!out) {
        std::cerr << "error: cannot write '" << path.string() << "'" << errno_reason(errno) << '\n';
        return std::nullopt;
    }
    if (log_write) {
        std::cout << "wrote " << path.string() << '\n';
    }
    return path;
}

// Like write_file, with the same result, but skips the write when `path` already holds `content`.
// For outputs that usually come out the same every run, the runtime copies and the common headers:
// skipping leaves the file alone under a concurrent reader and keeps its mtime; a new mtime would
// force user recompiles. Don't use it for the depfile anchor (plan[0], a rule's first declared
// output), whose mtime must advance each run; later declared outputs may skip (see plan_outputs).
[[nodiscard]] inline std::optional<std::filesystem::path> write_shared_file(
    const std::filesystem::path& path, std::string_view content, bool log_write = false) {
    std::error_code error;
    if (std::filesystem::exists(path, error)) {
        const std::ifstream in(path, std::ios::binary);
        std::ostringstream buffer;
        buffer << in.rdbuf();
        const std::string current = buffer.str();
        if (std::string_view(current) == content) {
            return path;
        }
    }
    return write_file(path, content, log_write);
}

// The output path for `file`'s header under `out_dir`: the file's import-relative path with
// ".proto" swapped for `extension` (foo/bar.proto -> <out_dir>/foo/bar<ext>), matching the include
// paths the generated headers use. An absolute name keeps only its basename.
inline std::filesystem::path header_path(const std::string& out_dir, const FileNode& file,
                                         std::string_view extension) {
    std::filesystem::path rel = file.filename;
    if (rel.is_absolute()) {
        rel = rel.filename();
    }
    // Strip a trailing ".proto", case-sensitively, rather than call replace_extension(), which
    // drops any last extension. This agrees with the CMake helper's `.proto$` rule on names the
    // helper must predict, e.g. `a.b.proto` (-> `a.b`) or `Foo.PROTO` (left as is by both).
    std::string stem = rel.generic_string();
    static constexpr std::string_view kProto = ".proto";
    if (stem.size() >= kProto.size() &&
        std::string_view(stem).substr(stem.size() - kProto.size()) == kProto) {
        stem.erase(stem.size() - kProto.size());
    }
    // Normalized, so the path written is the one header_escapes_out_dir tested. A stem like
    // `a/b/../../d/e/f` normalizes clean, so the check accepts it; written as is, it would create
    // the intermediate directories and follow any symlink among them, and the header could land
    // outside the out-dir. lexically_normal also collapses `a/./b`.
    stem = std::filesystem::path(stem).lexically_normal().generic_string();
    return std::filesystem::path(out_dir) / (stem + std::string(extension));
}

// True when `file`'s generated header would land outside the out-dir.
//
// Only an import can get here. An entry's canonical name is either rebased onto an include dir or
// is its absolute path, which header_path reduces to a basename. An import's name is the import
// string itself, which canonical_import_path normalizes but never rebases, so
// `import "../up/u.proto"` names a header outside the out-dir and no -I can move it. Normalized
// first, so `a/../../b` counts and not just a leading `../`.
[[nodiscard]] inline bool header_escapes_out_dir(const FileNode& file) {
    const std::filesystem::path normalized =
        std::filesystem::path(file.filename).lexically_normal();
    return std::any_of(normalized.begin(), normalized.end(),
                       [](const std::filesystem::path& part) { return part == ".."; });
}

// `path` made absolute against the cwd (left relative when the cwd can't be read) and lexically
// normalized, without resolving symlinks, the way CMake and Ninja canonicalize depfile paths. A
// depfile entry made this way compares equal to the same file as CMake and Ninja name it, so the
// dependency edge connects.
inline std::filesystem::path lexically_absolute(const std::filesystem::path& path) {
    std::error_code error;
    const std::filesystem::path abs = std::filesystem::absolute(path, error);
    return (error ? path : abs).lexically_normal();
}

// Which generators one invocation runs; groups what would otherwise be three adjacent bool
// parameters (--dump implies --arena at the flag layer, so callers never build an inconsistent
// selection here).
struct SelectedModels {
    bool arena = false;
    bool stream = false;
    bool dump = false;
};

enum class OutputKind : std::uint8_t {
    Arena,
    Stream,
    Dump,
    Common,
    Runtime,
    ArenaRuntime,
    DumpRuntime
};

// One planned output file: its path relative to --out-dir (header_path with an empty out-dir gives
// that relative path), the schema it belongs to, and what content fills it.
struct PlannedOutput {
    std::filesystem::path rel;
    const FileNode* file = nullptr;  // null for the runtime copies
    OutputKind kind = OutputKind::Runtime;
    bool entry = false;  // a listed schema, as opposed to an import pulled in by one
};

// Everything one run writes, in the order it writes it. The write loop, --list-outputs and the
// depfile's targets all come from this list, so they can't disagree.
//
// The order is a contract. Listed entries come first, in `entries` order and deduplicated, then the
// other resolved files; per file the selected decoder and dumper headers, then the common header;
// the runtime copies last. So the first planned path is the first entry's first selected decoder
// header. The depfile names it as its first target (Ninja accepts a depfile only when its first
// target is the rule's first output), and write_file writes it, so its mtime advances every run (a
// rule anchored on a skip-identical write_shared_file output re-runs forever under Make once an
// input is newer). The CMake helper anchors its custom command on line 1 of --list-outputs, which
// prints this list.
inline std::vector<PlannedOutput> plan_outputs(const Options& opts, const ResolvedFileSet& set,
                                               SelectedModels models) {
    std::vector<PlannedOutput> plan;
    const auto plan_file = [&](const FileNode& file, bool entry) {
        if (models.arena) {
            plan.push_back({header_path("", file, ".rp.hpp"), &file, OutputKind::Arena, entry});
        }
        if (models.stream) {
            plan.push_back(
                {header_path("", file, ".rp.stream.hpp"), &file, OutputKind::Stream, entry});
        }
        if (models.dump) {
            plan.push_back({header_path("", file, ".rp.dump.hpp"), &file, OutputKind::Dump, entry});
        }
        plan.push_back({header_path("", file, ".rp.common.hpp"), &file, OutputKind::Common, entry});
    };
    std::vector<const FileNode*> entry_files;
    for (const std::string& entry : opts.entries) {
        const auto it = set.file_index.find(canonical_entry_name(entry, opts.config.include_paths));
        if (it == set.file_index.end()) {
            continue;  // unreachable: every entry resolves into the set
        }
        const FileNode& file = set.files[it->second];
        if (std::find(entry_files.begin(), entry_files.end(), &file) == entry_files.end()) {
            entry_files.push_back(&file);
        }
    }
    for (const FileNode* file : entry_files) {
        plan_file(*file, /*entry=*/true);
    }
    for (const FileNode& file : set.files) {
        if (std::find(entry_files.begin(), entry_files.end(), &file) == entry_files.end()) {
            plan_file(file, /*entry=*/false);
        }
    }
    plan.push_back(
        {std::filesystem::path("rapidproto") / "runtime.hpp", nullptr, OutputKind::Runtime, false});
    if (models.arena) {
        plan.push_back({std::filesystem::path("rapidproto") / "arena_runtime.hpp", nullptr,
                        OutputKind::ArenaRuntime, false});
    }
    if (models.dump) {
        plan.push_back({std::filesystem::path("rapidproto") / "dump_runtime.hpp", nullptr,
                        OutputKind::DumpRuntime, false});
    }
    return plan;
}

// The file an import of `name` reads: the first one under an include path that is something other
// than a directory, as fetch_import in resolver.cpp finds it, or empty. A failed lookup counts as
// "not here", while the resolver stops at an include path it can't search.
inline std::filesystem::path import_target(const std::string& name,
                                           const std::vector<std::string>& include_paths) {
    for (const std::string& include : include_paths) {
        if (include.empty()) {
            continue;
        }
        const std::filesystem::path full = std::filesystem::path(include) / name;
        std::error_code error;
        const std::filesystem::file_status status = std::filesystem::status(full, error);
        if (std::filesystem::exists(status) && !std::filesystem::is_directory(status)) {
            return full;
        }
    }
    return {};
}

// Whether `path` is a regular file that opens. The naming checks leave any other entry to the
// resolver, which says why it can't read it.
inline bool readable_file(const std::string& path) {
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) && std::ifstream(path).is_open();
}

// The file an earlier include path holds under `entry`'s name, which every import of that name
// reads instead of `entry` (protoc calls the entry shadowed), or empty if there is none. An entry
// under no include path has an absolute name, which no import uses.
inline std::filesystem::path shadowing_file(const std::string& entry,
                                            const std::vector<std::string>& include_paths) {
    if (!readable_file(entry)) {
        return {};
    }
    const std::string name = canonical_entry_name(entry, include_paths);
    if (std::filesystem::path(name).is_absolute()) {
        return {};
    }
    std::filesystem::path target = import_target(name, include_paths);
    std::error_code error;
    if (target.empty() || std::filesystem::equivalent(target, entry, error) || error) {
        return {};
    }
    return target;
}

// The on-disk .proto files `set` (the union closure of `entries`) was built from: each entry plus
// every import found under an include path. The embedded well-known types aren't on disk, so the
// search misses them, unless the user puts their own copy of one on an include path; that copy is
// a real dependency and is listed. These are the depfile's prerequisites.
inline std::vector<std::filesystem::path> disk_proto_paths(const std::vector<std::string>& entries,
                                                           const ResolvedFileSet& set,
                                                           const ResolverConfig& config) {
    std::vector<std::filesystem::path> paths;
    // Entries are given as disk paths: list those spellings directly, and skip their canonical
    // names below (the include-resolved spelling can differ from the given one, and dedup would
    // not collapse the two).
    std::unordered_set<std::string> entry_names;
    for (const std::string& entry : entries) {
        paths.emplace_back(entry);
        entry_names.insert(canonical_entry_name(entry, config.include_paths));
    }
    for (const FileNode& file : set.files) {
        if (entry_names.count(file.filename) != 0) {
            continue;
        }
        // An -I the resolver couldn't search would have stopped the run before this.
        std::filesystem::path full = import_target(file.filename, config.include_paths);
        if (!full.empty()) {
            paths.push_back(std::move(full));
        }
    }
    return paths;
}

namespace detail {

// Collapse duplicates in place, keeping the first occurrence and the caller's order.
//
// Depfile outputs need this. Ninja accepts a depfile only when its first target is the edge's first
// output, and a mismatch isn't an error: it reports the outputs dirty and re-runs the command on
// every build ("expected depfile to mention 'x.rp.hpp', got 'x.rp.dump.hpp'"). Sorting would put
// `<stem>.rp.dump.hpp` ahead of the `<stem>.rp.hpp` anchor. GNU Make reads the depfile as ordinary
// rules, in any order.
inline void dedup_keep_order(std::vector<std::filesystem::path>& paths) {
    std::vector<std::filesystem::path> unique;
    unique.reserve(paths.size());
    for (std::filesystem::path& path : paths) {
        if (std::find(unique.begin(), unique.end(), path) == unique.end()) {
            unique.push_back(std::move(path));
        }
    }
    paths = std::move(unique);
}

// Collapse duplicates by sorting. Only for depfile prerequisites, which the build tool only stats,
// so their order means nothing and sorting keeps the output stable.
inline void dedup_sorted(std::vector<std::filesystem::path>& paths) {
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
}

}  // namespace detail

// Write a Make/Ninja depfile (`out1 out2 ... : in1 in2 ...`) declaring that the outputs depend on
// every input. add_custom_command(DEPFILE ...) reads it, so codegen re-runs when any input .proto
// changes, transitive imports included, which a DEPENDS list can't track.
//
// Callers pass the entry decoder and dumper headers as `outputs`, in the rule's declared order, and
// the first must be the rule's first output (see detail::dedup_keep_order). A run regenerates the
// whole closure, so the entry targets cover the imports' headers. A target is named relative to the
// working directory, which the build wrapper sets to the directory the build tool resolves depfile
// paths against (CMAKE_CURRENT_BINARY_DIR when CMake transforms the depfile under CMP0116 NEW, else
// the top build dir). An output outside it (an out-of-tree OUT_DIR) is named absolutely, as the
// tool names an out-of-tree node. Prerequisites are absolute; the tool only stats them. Spaces,
// '#', '$' and backslashes are escaped and duplicates collapsed. Returns false after printing an
// error when the depfile can't be written.
//
// NOLINTBEGIN(bugprone-easily-swappable-parameters): swapped outputs and prereqs would write an
// inverted rule, which Ninja rebuilds every time without an error; the declared-outputs fixture in
// tests/check_generate_names.sh catches that. Bracketed because the diagnostic lands on the second
// parameter's line. clang-tidy reads its marker words anywhere in a comment, so prose here
// mustn't spell them.
[[nodiscard]] inline bool write_depfile(const std::filesystem::path& depfile_path,
                                        std::vector<std::filesystem::path> outputs,
                                        std::vector<std::filesystem::path> prereqs) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    std::error_code cwd_error;
    const std::filesystem::path base = std::filesystem::current_path(cwd_error);
    const auto as_target = [&](const std::filesystem::path& path) {
        // abs and rel aren't const: they are returned, and const would block the move.
        std::filesystem::path abs = lexically_absolute(path);
        if (cwd_error || base.empty()) {
            return abs;  // no cwd to relativize against, so absolute
        }
        std::filesystem::path rel = abs.lexically_relative(base);
        // Empty (unrelatable, e.g. another Windows drive) or leaving the build dir (a "../" prefix,
        // OUT_DIR outside the build tree): the build tool names such an output by its absolute
        // path (verified for Ninja), so emit that. Only an output under the working dir gets a
        // relative node.
        const std::string rels = rel.generic_string();
        if (rels.empty() || rels == ".." || rels.rfind("../", 0) == 0) {
            return abs;
        }
        return rel;
    };
    for (std::filesystem::path& path : outputs) {
        path = as_target(path);  // build-dir-relative, matching the build tool's output node
    }
    for (std::filesystem::path& path : prereqs) {
        path = lexically_absolute(path);
    }
    detail::dedup_keep_order(outputs);  // the first target must stay first; see the helper
    detail::dedup_sorted(prereqs);
    // Escape per the depfile grammar GCC's -MD writes, which CMake and Ninja read: a backslash
    // before a space, '#' or backslash, and '$' doubled. ':' is the rule separator and stays. So
    // does a Windows drive-letter colon: Ninja's depfile parser handles drive letters, escaping one
    // would break that, and GCC and Clang -MD leave it alone on Windows too.
    const auto escape = [](const std::filesystem::path& path) {
        std::string out;
        for (const char ch : path.generic_string()) {
            switch (ch) {
                case ' ':
                case '#':
                case '\\':
                    out.push_back('\\');
                    out.push_back(ch);
                    break;
                case '$':
                    out += "$$";
                    break;
                default:
                    out.push_back(ch);
            }
        }
        return out;
    };
    const std::filesystem::path depfile_dir = depfile_path.parent_path();
    if (!depfile_dir.empty()) {  // a bare-filename depfile (no dir) has an empty parent
        std::error_code error;
        std::filesystem::create_directories(depfile_dir, error);
        if (error) {
            std::cerr << "error: cannot create directory '" << depfile_dir.string()
                      << "': " << error.message() << '\n';
            return false;
        }
    }
    errno = 0;
    std::ofstream depfile(depfile_path, std::ios::binary);
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        depfile << (i == 0 ? "" : " ") << escape(outputs[i]);
    }
    depfile << ':';
    for (const std::filesystem::path& prereq : prereqs) {
        depfile << ' ' << escape(prereq);
    }
    depfile << '\n';
    depfile.close();
    if (!depfile) {
        std::cerr << "error: cannot write '" << depfile_path.string() << "'" << errno_reason(errno)
                  << '\n';
        return false;
    }
    return true;
}

}  // namespace rapidproto::cli
