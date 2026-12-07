// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// CLI helpers for rapidprotoc: shared flag parsing, the resolve -> analyze pipeline, and writing the
// generated headers (and depfile) into the out-dir. The output PLAN -- every path an invocation
// writes, in its contract-bearing order -- lives here too (plan_outputs). The CLI main keeps the
// model-specific CONTENT (which decoder text fills each planned file) plus its own input-refusal
// policies, the depfile-target derivation and the --list-inputs normalization. Header-only, like
// the main that includes it.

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

// A --namespace-prefix is a dot-separated list of C++ identifiers (`[A-Za-z_][A-Za-z0-9_]*`), none
// of which the generator would have to rename. This catches CLI typos (`rp:`) up front instead of
// emitting uncompilable generated code, and refuses values that would quietly become something
// else. parse_args refuses an empty prefix before this runs, like any empty flag value: there is no
// "no prefix" option, and `rp` is only the default.
//
// Returns "" when `p` is usable, else the reason, ready to print.
inline std::string namespace_prefix_problem(std::string_view p) {
    std::size_t start = 0;
    while (true) {
        const std::size_t dot = p.find('.', start);
        const std::string_view comp =
            p.substr(start, dot == std::string_view::npos ? std::string_view::npos : dot - start);
        if (comp.empty() ||
            (std::isalpha(static_cast<unsigned char>(comp[0])) == 0 && comp[0] != '_')) {
            return "it must be dot-separated C++ identifiers";
        }
        for (const char ch : comp) {
            if (std::isalnum(static_cast<unsigned char>(ch)) == 0 && ch != '_') {
                return "it must be dot-separated C++ identifiers";
            }
        }
        // A component that cannot compile as written is refused, not renamed: the prefix is what
        // the user asked to be called, so handing back a different namespace is a wrong answer.
        // Everything accepted here is emitted VERBATIM (codegen::effective_ns_prefix).
        const std::string problem = codegen::ns_prefix_component_problem(comp, start == 0);
        if (!problem.empty()) {
            return "`" + std::string(comp) + "` cannot be a prefix component: " + problem;
        }
        if (dot == std::string_view::npos) {
            return {};
        }
        start = dot + 1;
    }
}

// The flags shared by every generator CLI.
struct Options {
    ResolverConfig config;      // -I include paths, --no-wellknown
    std::string out_dir = ".";  // --out-dir
    // --namespace-prefix (dotted, prepended to each C++ namespace). See
    // namespace_prefix_problem for what is refused and why.
    std::string namespace_prefix{codegen::kDefaultNsPrefix};
    std::string depfile;   // --depfile (emit a Make/Ninja depfile for incremental codegen)
    bool verbose = false;  // --verbose / -v: log each written file
    // Dry runs for build systems, mutually exclusive with each other and with --depfile: the full
    // resolve/validate pipeline runs (so a broken schema fails here exactly as generation would),
    // then one list prints and NOTHING is written. `list_outputs` prints every path generation
    // would write, one per line, relative to --out-dir -- the single source of truth a build
    // system needs to declare them, instead of mirroring the resolver's rules (which is how the
    // CMake helper once drifted). `list_inputs` prints the on-disk .proto closure (absolute;
    // embedded well-known types excluded), the files whose EDITS can change the output list.
    bool list_outputs = false;  // --list-outputs
    bool list_inputs = false;   // --list-inputs
    std::vector<std::string> entries;
};

// parse_args' result: `options` is engaged on a successful parse; otherwise the caller exits with
// `exit_code` (0 after --help/--version served an informational request, 2 on a usage error --
// everything needed was already printed).
struct ParseResult {
    std::optional<Options> options;
    int exit_code = 0;
};

// A flag a generator adds to the shared ones. `apply` gets the flag's value, or "" for a flag that
// takes none.
struct Flag {
    std::string_view name;
    bool takes_value = false;
    std::function<void(std::string_view)> apply;
};

// Parse argv into Options, with `extra` added to the shared flags. A flag that takes a value accepts
// `--flag <value>` and `--flag=<value>`, and `-I` also `-I<dir>` and, as protoc reads it,
// `-I=<dir>`; an empty value is refused. An argument starting with '-' that names no flag is
// refused too, so a typo can't become an entry file; any other argument is an entry. --help prints
// `help` to stdout and --version the tool version, both with exit 0. A usage error prints its
// message and, when the command line itself is malformed, the first line of `help` (the one-line
// usage), both to stderr, with exit 2.
// NOLINTNEXTLINE(readability-function-cognitive-complexity): one pass over argv, every flag spelling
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
        // Absolutised here, which decides where the header lands. canonical_entry_name rebases
        // an entry onto the first -I that contains it and otherwise returns the spelling it was
        // given -- so a relative spelling became the header's PATH, and one with `../` put the
        // header outside --out-dir entirely. Absolute, the fallback is a path header_path
        // reduces to its basename, which is the rule the CMake helper documents and follows
        // (it absolutises too, which is why generated builds never saw this). An entry that
        // does resolve under an -I is unaffected: canonical_entry_name absolutises internally
        // before relativizing, so it rebases exactly as before.
        // absolute() only prepends the cwd; it does NOT collapse `..`, and must not -- that
        // is a textual rewrite, so `lnk/../x.proto` with `lnk` a symlink would name a file the
        // OS never would (measured: it generated from a different schema, exit 0). Resolution
        // stays with canonical_entry_name's weakly_canonical, which follows links.
        std::error_code ec;
        const std::filesystem::path abs = std::filesystem::absolute(arg, ec);
        opts.entries.push_back(ec ? arg : abs.string());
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
    if (const std::string problem = namespace_prefix_problem(opts.namespace_prefix);
        !problem.empty()) {
        std::cerr << "error: --namespace-prefix '" << opts.namespace_prefix << "': " << problem
                  << "\n";
        return {std::nullopt, 2};
    }
    return {std::move(opts), 0};
}

// Resolve `entries` (one union batch) and their imports, then run the semantic pipeline. On error
// prints to stderr and returns nullopt; on success returns the analyzed file set and its symbol
// table. (Moving the set is safe for the table: its node pointers reference the set's vector
// storage, which survives the move.)
inline std::optional<std::pair<ResolvedFileSet, SymbolTable>> resolve_and_analyze(
    const std::vector<std::string>& entries, const ResolverConfig& config) {
    SourceRegistry sources;
    auto resolved = resolve(entries, config, sources);
    if (resolved.is_err()) {
        std::cerr << "error: " << render_error(resolved.error(), sources) << '\n';
        return std::nullopt;
    }
    ResolvedFileSet set = std::move(resolved).value();
    auto analyzed = analyze(set);
    if (analyzed.is_err()) {
        std::cerr << "error: " << render_error(analyzed.error(), sources) << '\n';
        return std::nullopt;
    }
    return std::make_pair(std::move(set), std::move(analyzed).value());
}

// ": <reason>" for the errno a failed file operation left, or "" if it left none. The streams don't
// promise to set errno, but they do on the platforms we build for.
inline std::string errno_reason(int err) {
    return err == 0 ? std::string() : ": " + std::generic_category().message(err);
}

// Write `content` to `path`, creating parent directories; `log_write` (--verbose) logs
// "wrote <path>" to stdout. Returns `path` on success (so a caller can collect every written
// output, e.g. to list them as a depfile's targets); on failure prints an error to stderr and
// returns nullopt -- never reports a file it didn't write.
[[nodiscard]] inline std::optional<std::filesystem::path> write_file(
    const std::filesystem::path& path, std::string_view content, bool log_write = false) {
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {  // a bare-filename output has an empty parent -- nothing to create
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

// Like write_file (same nullopt-after-error contract), but skips the write when `path` already
// holds exactly `content`. For the shared,
// fixed-content runtime drops, which every invocation rewrites: skipping avoids truncate+rewriting
// the file under a concurrent reader and avoids bumping its mtime, which would force needless
// consumer recompiles. Do NOT use for the depfile ANCHOR (plan[0] / a rule's first declared
// output), whose mtime must advance each run; secondary declared outputs may skip -- see
// plan_outputs' ordering contract.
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

// The output path for `file`'s generated header under `out_dir`: the file's import-relative path with
// ".proto" swapped for `extension` (foo/bar.proto -> <out_dir>/foo/bar<ext>). The mirrored layout
// matches the include-root the generated headers reference.
inline std::filesystem::path header_path(const std::string& out_dir, const FileNode& file,
                                         std::string_view extension) {
    std::filesystem::path rel = file.filename;
    if (rel.is_absolute()) {
        rel = rel.filename();
    }
    // Strip a trailing ".proto" exactly (case-sensitively), not replace_extension() which drops any
    // last extension. This agrees with the CMake helper's `.proto$` rule on names the helper must
    // predict, e.g. `a.b.proto` (-> `a.b`) or `Foo.PROTO` (left as-is by both).
    std::string stem = rel.generic_string();
    static constexpr std::string_view kProto = ".proto";
    if (stem.size() >= kProto.size() &&
        std::string_view(stem).substr(stem.size() - kProto.size()) == kProto) {
        stem.erase(stem.size() - kProto.size());
    }
    // Normalized, so the path WRITTEN is the one header_escapes_out_dir tested. Without this a stem
    // like `a/b/../../d/e/f` -- which normalizes clean, so the check accepts it -- was written
    // literally: it creates the intermediate directories, and traverses any symlink among them, so
    // the header could still land outside the out-dir. lexically_normal also collapses `a/./b`.
    stem = std::filesystem::path(stem).lexically_normal().generic_string();
    return std::filesystem::path(out_dir) / (stem + std::string(extension));
}

// True when `file`'s generated header would land OUTSIDE the out-dir.
//
// Only an IMPORT can reach this: an entry's canonical name is either rebased onto an include dir or
// is the absolute path the CLI stored, and header_path reduces the latter to a basename. An import's
// name is the import string itself -- canonical_import_path normalizes it but never rebases it --
// so `import "../up/u.proto"` names a header outside the out-dir, and no -I can move it. Normalized
// first, so `a/../../b` counts and not just a leading `../`.
[[nodiscard]] inline bool header_escapes_out_dir(const FileNode& file) {
    const std::filesystem::path normalized =
        std::filesystem::path(file.filename).lexically_normal();
    return std::any_of(normalized.begin(), normalized.end(),
                       [](const std::filesystem::path& part) { return part == ".."; });
}

// `path` made absolute (against the cwd) and lexically normalized, but WITHOUT resolving symlinks --
// matching how CMake and Ninja canonicalize depfile paths (lexically). Produced this way, a depfile
// entry compares equal to the same file as CMake/Ninja name it, so the dependency edge connects.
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

// One planned output file: its path relative to --out-dir (header_path with an empty out-dir is
// exactly that relative path), which schema it belongs to, and what content fills it.
enum class OutputKind : std::uint8_t {
    Arena,
    Stream,
    Dump,
    Common,
    Runtime,
    ArenaRuntime,
    DumpRuntime
};

struct PlannedOutput {
    std::filesystem::path rel;
    const FileNode* file = nullptr;  // null for the runtime copies
    OutputKind kind = OutputKind::Runtime;
    bool entry = false;  // a LISTED schema, as opposed to an import pulled in by one
};

// Everything one invocation writes, in the order generation writes it -- the single enumeration
// behind the write loop, --list-outputs, AND the depfile's target list, so none of the three can
// disagree.
//
// The ORDER is a contract, not taste: listed entries first (in `entries` order, deduplicated),
// the remaining resolved files after them; per file the selected decoders, then the shared
// common header; the runtime copies last. The FIRST planned path is therefore the first entry's
// first selected decoder header -- the same file the depfile names as its first target (Ninja
// accepts a depfile only when its first target is the rule's first output), and a write_file
// output whose mtime advances every run (a build rule anchored on a skip-identical
// write_shared_file output re-runs forever under Make once any input is newer). The CMake helper
// anchors its custom command on line 1 of --list-outputs, which prints this plan verbatim.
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

// The on-disk .proto files `set` (the union closure of `entries`) was built from: each entry plus
// every import found under an include path. Well-known types loaded from the embedded definitions
// are not on disk, so the include-path search misses them and they are correctly excluded --
// unless the user shadows a WKT with their own copy on an include path, in which case that copy
// IS a real dependency and is listed. These are the depfile's prerequisites.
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
        for (const std::string& include : config.include_paths) {
            const std::filesystem::path full = std::filesystem::path(include) / file.filename;
            std::error_code error;  // an unstattable path (e.g. EACCES) is "not found", not a throw
            if (std::filesystem::exists(full, error)) {
                paths.push_back(full);
                break;
            }
        }
    }
    return paths;
}

namespace detail {

// Collapse duplicates in place, keeping the FIRST occurrence and the caller's order.
//
// Depfile OUTPUTS must use this: Ninja accepts a depfile only when its first target is the edge's
// first output, and a mismatch is not an error -- it reports the outputs dirty and re-runs the
// command on every build ("expected depfile to mention 'x.rp.hpp', got 'x.rp.dump.hpp'"). Sorting
// them did exactly that whenever the first output was not alphabetically first: `<stem>.rp.dump.hpp`
// sorts ahead of the `<stem>.rp.hpp` anchor, so every DUMP consumer regenerated its whole closure
// every time. (GNU Make is unaffected -- it reads the depfile as ordinary rules, in any order.)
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

// Collapse duplicates by sorting. Only for depfile PREREQUISITES: the build tool merely stats
// them, so their order carries no meaning and sorting keeps the output stable.
inline void dedup_sorted(std::vector<std::filesystem::path>& paths) {
    std::sort(paths.begin(), paths.end());
    paths.erase(std::unique(paths.begin(), paths.end()), paths.end());
}

}  // namespace detail

// Write a Make/Ninja-style depfile (`out1 out2 ... : in1 in2 ...`) declaring that the outputs
// depend on every input. add_custom_command(DEPFILE ...) reads it so codegen re-runs when any input
// .proto changes, including transitive imports a plain DEPENDS list (outputs only) would never catch.
//
// Callers pass the primary (entry) header(s) as `outputs`: re-running the CLI regenerates the whole
// closure, so the build tool's rule that the depfile target match the command's OUTPUT is met with one
// target. That target is named relative to the CLI's working directory, which the build wrapper points
// at the directory the build tool interprets depfile paths against (CMAKE_CURRENT_BINARY_DIR when CMake
// transforms the depfile under CMP0116 NEW, else the top build dir) -- so an output under it gets the
// build node's relative name. An output OUTSIDE that dir (an out-of-tree OUT_DIR) is named absolutely,
// matching how the tool names an out-of-tree node. Prerequisites stay absolute; the build tool only
// stats them. Spaces, '#', '$', and backslash are escaped; duplicates collapsed.
//
// Output ORDER is preserved as given -- Ninja requires the depfile's first target to be the rule's
// first output; it ignores the rest. (An undeclared name is a hard error only once the FIRST target
// has matched -- in first position it produces the same silent every-build rebuild, which is why
// order is the whole contract here.) Callers must pass outputs in the rule's declared order.
// Returns false after printing an error when the depfile cannot be written.
//
// NOLINTBEGIN(bugprone-easily-swappable-parameters): outputs and prereqs are both path vectors and
// a caller that swapped them would emit an inverted rule. Measured, a swap is NOT loud: the first
// target becomes a .proto path, Ninja's first-target comparison mismatches and short-circuits before
// it ever validates the remaining names, so the result is the same silent rebuild-every-time as the
// bug this order exists to prevent. What actually catches it
// is tests/check_generate_names.sh's declared-outputs fixture, which builds a generated target
// twice (under Ninja where available -- Make cannot see this failure) and requires the second
// build to be a no-op. Kept as two parameters: one call site, and that fixture covers it. (The check stopped
// suppressing this when the two stopped being passed to the same dedup helper: outputs must keep
// their order, prerequisites may be sorted. Bracketed rather than a next-line suppression because
// the diagnostic is reported on the second PARAMETER's line, not the declaration's first line --
// and the marker words are deliberately not spelled out in this prose, since clang-tidy parses
// them wherever they appear in a comment.)
[[nodiscard]] inline bool write_depfile(const std::filesystem::path& depfile_path,
                                        std::vector<std::filesystem::path> outputs,
                                        std::vector<std::filesystem::path> prereqs) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    std::error_code cwd_error;
    const std::filesystem::path base = std::filesystem::current_path(cwd_error);
    const auto as_target = [&](const std::filesystem::path& path) {
        // abs/rel deliberately non-const: they are returned, and const would block the move.
        std::filesystem::path abs = lexically_absolute(path);
        if (cwd_error || base.empty()) {
            return abs;  // no cwd to relativize against -- absolute is the best we can do
        }
        std::filesystem::path rel = abs.lexically_relative(base);
        // Empty (unrelatable, e.g. a different Windows drive) or escaping the build dir (a "../"
        // prefix, i.e. OUT_DIR is outside the build tree)? Then the build tool names this out-of-tree
        // output by its ABSOLUTE path (verified for Ninja), so emit absolute to match. Only an output
        // UNDER the working dir gets a relative node.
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
    detail::dedup_keep_order(outputs);  // FIRST target must stay first -- see the helper
    detail::dedup_sorted(prereqs);
    // Escape per the depfile grammar GCC's -MD emits (what CMake and Ninja consume): a backslash before
    // a space, '#', or backslash; '$' doubled. (':' is left alone -- it is the rule separator; a Windows
    // drive-letter colon in a path is left alone too, which is correct: Ninja's depfile parser is
    // drive-aware, and escaping it would break that, exactly as GCC/Clang -MD leave it on Windows.)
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
