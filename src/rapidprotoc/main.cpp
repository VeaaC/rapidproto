// rapidprotoc, the C++ code generator's command. It resolves the entry .proto files and their
// imports as one batch, analyzes them, and writes the selected outputs into the output directory:
//   --arena   the arena decoder       `<stem>.rp.hpp` (the default if neither decoder is given)
//   --stream  the streaming decoder   `<stem>.rp.stream.hpp`
//   --dump    the debug dumper        `<stem>.rp.dump.hpp` (implies --arena)
// plus each schema's common header `<stem>.rp.common.hpp` (its enums, each one C++ type both
// decoders use) and a copy of each runtime the outputs need. The two decoders can share a
// translation unit because each model has its own root (`rp::arena::pkg::Msg`,
// `rp::stream::pkg::Msg`, enums at `rp::common::pkg::State`) and the ids don't depend on the model.
// Flag parsing, resolve-and-analyze and file writing live in rapidproto/cli/driver.hpp. A thin
// driver over the library; check.sh doesn't run clang-tidy on it.

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iostream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>  // std::error_code: the non-throwing status overload
#include <utility>
#include <vector>

#include "rapidproto/arenagen/generator.hpp"
#include "rapidproto/arenagen/layout.hpp"
#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/arenagen/runtime_embedded.hpp"
#include "rapidproto/cli/driver.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/codegen/runtime_embedded.hpp"
#include "rapidproto/dumpgen/generator.hpp"
#include "rapidproto/dumpgen/runtime_embedded.hpp"
#include "rapidproto/source.hpp"
#include "rapidproto/source_id.hpp"
#include "rapidproto/streamgen/generator.hpp"

int main(int argc, char** argv) {
    const std::string help =
        "usage: rapidprotoc [options] <entry.proto>...\n"
        "\n"
        "Input and output:\n"
        "  -I <dir>                 look for imported schemas in <dir> (repeatable)\n"
        "  --no-wellknown           don't fall back on the bundled well-known types\n"
        "  --out-dir <dir>          write the generated files under <dir> (default: .)\n"
        "\n"
        "Generated code:\n"
        "  --arena                  write <stem>.rp.hpp, the arena decoder (default)\n"
        "  --stream                 write <stem>.rp.stream.hpp, the streaming decoder\n"
        "  --dump                   write <stem>.rp.dump.hpp, the debug dumper; implies --arena\n"
        "  --namespace-prefix <ns>  set the root namespace (default: rp)\n"
        "\n"
        "Decode profile, arena decoder only (repeatable):\n"
        "  --field-modes <file>     read a profile from <file>; see docs/profiles.md\n"
        "  --drop <name>            drop a field, or every field of type <name>\n"
        "  --raw <name>             keep a sub-message field raw, or every field of type <name>\n"
        "  --unknown <message>      add has_unknown_fields() to <message>\n"
        "  --unknown-present        add has_unknown_fields() to every message\n"
        "\n"
        "Build systems:\n"
        "  --depfile <file>         also write <file>, a Make-style depfile\n"
        "  --list-outputs           list the files the run would write; write nothing\n"
        "  --list-inputs            list the schema files the run reads; write nothing\n"
        "\n"
        "Other:\n"
        "  -v, --verbose            print the path of each header written\n"
        "  -h, --help               print this help\n"
        "  --version                print the version\n";
    bool arena = false;
    bool stream = false;
    bool dump = false;  // emit <stem>.rp.dump.hpp alongside the arena header
    std::vector<std::string> modes_files;
    rapidproto::arenagen::FieldModesSpec
        modes_spec;  // direct --drop/--raw/--unknown + file entries
    using rapidproto::arenagen::FieldMode;
    using rapidproto::arenagen::Origin;
    const std::vector<rapidproto::cli::Flag> flags = {
        {"--arena", false, [&](std::string_view) { arena = true; }},
        {"--stream", false, [&](std::string_view) { stream = true; }},
        // The debug dumper reads the arena decoder's classes, so it needs the arena header.
        {"--dump", false,
         [&](std::string_view) {
             dump = true;
             arena = true;
         }},
        {"--field-modes", true, [&](std::string_view file) { modes_files.emplace_back(file); }},
        {"--drop", true,
         [&](std::string_view name) {
             modes_spec.entries.push_back(
                 {FieldMode::Drop, std::string(name), Origin::from_flag("--drop")});
         }},
        {"--raw", true,
         [&](std::string_view name) {
             modes_spec.entries.push_back(
                 {FieldMode::Raw, std::string(name), Origin::from_flag("--raw")});
         }},
        {"--unknown", true,
         [&](std::string_view name) {
             modes_spec.unknowns.push_back({std::string(name), Origin::from_flag("--unknown")});
         }},
        // has_unknown_fields() on every message (folds into the profile id).
        {"--unknown-present", false, [&](std::string_view) { modes_spec.unknown_all = true; }},
    };
    const auto parsed = rapidproto::cli::parse_args(argc, argv, help, flags);
    if (!parsed.options) {
        return parsed.exit_code;
    }
    const auto& opts = parsed.options;
    if (!arena && !stream) {
        arena = true;  // arena is the default model
    }
    // A decode profile flag that was given, or "" for none. Every entry so far comes from a flag;
    // the files' entries are read below.
    std::string profile_flag;
    if (!modes_files.empty()) {
        profile_flag = "--field-modes";
    } else if (!modes_spec.entries.empty()) {
        profile_flag = modes_spec.entries[0].origin.flag;
    } else if (!modes_spec.unknowns.empty()) {
        profile_flag = "--unknown";
    } else if (modes_spec.unknown_all) {
        profile_flag = "--unknown-present";
    }
    if (!profile_flag.empty() && !arena) {
        std::cerr << "error: '" << profile_flag << "' applies only to the arena decoder\n"
                  << "note: add --arena to generate it next to the streaming decoder\n";
        return 2;
    }
    // The profile files, so that an error about an entry can point at its line.
    rapidproto::SourceRegistry profiles;
    for (const std::string& file : modes_files) {
        // Only a regular file: ifstream opens a directory on Linux and reads nothing, so a typo'd
        // path would silently become an empty profile, and a device such as /dev/zero never ends.
        std::error_code ec;
        const std::filesystem::file_status status = std::filesystem::status(file, ec);
        if (std::filesystem::exists(status) && !std::filesystem::is_regular_file(status)) {
            std::cerr << "error: '" << file << "' is "
                      << (std::filesystem::is_directory(status) ? "a directory"
                                                                : "not a regular file")
                      << '\n';
            return 1;
        }
        errno = 0;
        const std::ifstream in(file, std::ios::binary);
        if (!in) {
            std::cerr << "error: cannot read '" << file << "'"
                      << rapidproto::cli::errno_reason(errno) << '\n';
            return 1;
        }
        std::ostringstream text;
        text << in.rdbuf();
        const std::string contents = text.str();
        const rapidproto::SourceId id = profiles.add(file, contents);
        if (auto r = rapidproto::arenagen::parse_modes_file(contents, id, modes_spec); r.is_err()) {
            std::cerr << rapidproto::render_error(r.error(), profiles) << '\n';
            return 1;
        }
    }

    // Two files must not get one name. Files are known by name, which is how a shared import parses
    // once, so the resolver would read only the first. weakly_canonical tells "the same file twice"
    // (fine, deduplicated) from "two files, one name". Resolving first would fail on a symptom such
    // as an unknown type. The resolver reports an entry that isn't a regular file.
    std::map<std::string, std::string> by_canonical_name;
    for (const std::string& entry : opts->entries) {
        std::error_code status_error;
        if (!std::filesystem::is_regular_file(entry, status_error)) {
            continue;
        }
        const std::string name =
            rapidproto::canonical_entry_name(entry, opts->config.include_paths);
        std::error_code ec;
        const std::string disk = std::filesystem::weakly_canonical(entry, ec).string();
        const auto [it, fresh] = by_canonical_name.emplace(name, ec ? entry : disk);
        if (!fresh && it->second != (ec ? entry : disk)) {
            std::cerr << "error: '" << it->second << "' and '" << (ec ? entry : disk)
                      << "' are both '" << name << "' relative to the include paths\n"
                      << "note: pick -I directories under which their paths differ\n";
            return 1;
        }
    }
    // ...and an entry must be the file an import of its name reads.
    for (const std::string& entry : opts->entries) {
        const std::filesystem::path shadow =
            rapidproto::cli::shadowing_file(entry, opts->config.include_paths);
        if (!shadow.empty()) {
            std::cerr << "error: '" << entry << "' is shadowed by '" << shadow.string()
                      << "', which an import of '"
                      << rapidproto::canonical_entry_name(entry, opts->config.include_paths)
                      << "' finds first\n"
                      << "note: pass '" << shadow.string() << "' instead, or put an -I directory "
                      << "that holds '" << entry << "' first\n";
            return 1;
        }
    }

    // The entries resolve as one batch, a union closure: shared imports parse once, every file
    // generates once, and a profile resolves against every entry's symbols, so one profile can
    // cover schemas in different entry files.
    auto analyzed = rapidproto::cli::resolve_and_analyze(opts->entries, opts->config);
    if (!analyzed) {
        return 1;
    }
    const rapidproto::ResolvedFileSet& set = analyzed->first;
    const rapidproto::SymbolTable& symbols = analyzed->second;

    // These two inputs are refused before any file is written, so a refused run leaves nothing
    // behind. Each would otherwise overwrite or misplace a header without an error.
    for (const rapidproto::FileNode& file : set.files) {
        // Only an import can land outside the out-dir; see header_escapes_out_dir.
        if (rapidproto::cli::header_escapes_out_dir(file)) {
            // Name the file to edit, not just the one that can't be placed: the offending path is
            // in an import statement, which lives in the importing file.
            std::string importer;
            for (const rapidproto::FileNode& other : set.files) {
                for (const rapidproto::ImportNode& import : other.imports) {
                    if (rapidproto::canonical_import_path(import.path) == file.filename) {
                        importer = other.filename;
                        break;
                    }
                }
                if (!importer.empty()) {
                    break;
                }
            }
            std::cerr << "error: the headers for '" << file.filename
                      << "' would land outside --out-dir '" << opts->out_dir << "'\n";
            if (!importer.empty()) {
                std::cerr << "note: pass an -I directory above it and import it from '" << importer
                          << "' without '..'\n";
            }
            return 1;
        }
    }

    // ...and two schemas must not generate the same header. Distinct canonical names can still
    // share an output stem, because a name that isn't import-relative reduces to its basename:
    // `/a/x.proto` and `/b/x.proto` would both write x.rp.hpp, the second over the first.
    std::map<std::string, std::string> by_output;
    for (const rapidproto::FileNode& file : set.files) {
        const std::string stem = rapidproto::cli::header_path(opts->out_dir, file, "").string();
        const auto [it, fresh] = by_output.emplace(stem, file.filename);
        if (!fresh) {
            std::cerr << "error: '" << it->second << "' and '" << file.filename
                      << "' both generate '" << stem << ".*'\n"
                      << "note: add an -I directory that holds both\n";
            return 1;
        }
    }

    // The name tables, built once for the whole set and shared by every file. `names` has the arena
    // root and also drives the common header (enums sit under their own root either way);
    // `names_stream` has the stream root and is built only when needed.
    const rapidproto::codegen::CppNameTable names =
        set.files.empty() ? rapidproto::codegen::CppNameTable{}
                          : rapidproto::codegen::build_cpp_names(
                                set.files.front(), set.files,
                                rapidproto::codegen::effective_ns_prefix(opts->namespace_prefix),
                                std::string(rapidproto::codegen::kArenaRoot));
    rapidproto::codegen::CppNameTable names_stream;
    if (stream && !set.files.empty()) {
        names_stream = rapidproto::codegen::build_cpp_names(
            set.files.front(), set.files,
            rapidproto::codegen::effective_ns_prefix(opts->namespace_prefix),
            std::string(rapidproto::codegen::kStreamRoot));
    }
    std::optional<rapidproto::arenagen::LayoutSet> layouts;
    rapidproto::arenagen::FieldModes modes;  // inactive unless a selection resolved
    if (arena) {
        if (!profile_flag.empty()) {
            auto resolved = rapidproto::arenagen::resolve_field_modes(modes_spec, set, symbols);
            if (resolved.is_err()) {
                std::cerr << rapidproto::render_error(resolved.error(), profiles) << '\n';
                return 1;
            }
            modes = std::move(resolved).value();
        }
        rapidproto::arenagen::LayoutOptions options;
        options.modes = &modes;
        layouts = rapidproto::arenagen::plan_layouts(set, symbols, options);
    }

    // Two messages that each need the other defined first, such as siblings that use types nested
    // in each other, have no order that compiles in C++.
    for (const rapidproto::FileNode& file : set.files) {
        auto cycle =
            layouts ? rapidproto::arenagen::find_order_cycle(file, *layouts) : std::nullopt;
        const char* header = "arena";
        if (!cycle && stream) {
            cycle = rapidproto::streamgen::find_order_cycle(file);
            header = "streaming";
        }
        if (cycle) {
            const auto name = [](const rapidproto::MessageNode* m) {
                return m->fqn.empty() ? m->name : m->fqn.substr(1);
            };
            const auto [first, second] = cycle->first->offset < cycle->second->offset
                                             ? *cycle
                                             : std::make_pair(cycle->second, cycle->first);
            std::cerr << "error: '" << name(first) << "' and '" << name(second)
                      << "' each need the other defined first in the " << header << " header\n"
                      << "note: move a type that one of them uses out of the other, to file "
                         "scope\n";
            return 1;
        }
    }

    // Everything this run writes. cli::plan_outputs gives the order, which the CMake helper and the
    // depfile's targets below rely on.
    const std::vector<rapidproto::cli::PlannedOutput> plan = rapidproto::cli::plan_outputs(
        *opts, set, {/*arena=*/arena, /*stream=*/stream, /*dump=*/dump});

    // The dry runs exit here, after everything above (resolve, analyze, the refusals, profile
    // resolution), so a schema that can't generate fails a listing too, and a build system learns
    // of the error at configure time.
    if (opts->list_outputs) {
        for (const rapidproto::cli::PlannedOutput& out : plan) {
            std::cout << out.rel.generic_string() << '\n';
        }
        return 0;
    }
    if (opts->list_inputs) {
        std::vector<std::string> inputs;
        for (const std::filesystem::path& in :
             rapidproto::cli::disk_proto_paths(opts->entries, set, opts->config)) {
            // Absolutized: an import resolved through a relative -I comes back relative to the
            // working directory, and a build system reading this list (CMAKE_CONFIGURE_DEPENDS)
            // would anchor it somewhere else. Deduplicated after absolutizing, as the depfile's
            // prerequisites are, so one file reached under two spellings is one input.
            inputs.push_back(rapidproto::cli::lexically_absolute(in).generic_string());
        }
        std::sort(inputs.begin(), inputs.end());
        inputs.erase(std::unique(inputs.begin(), inputs.end()), inputs.end());
        for (const std::string& in : inputs) {
            std::cout << in << '\n';
        }
        return 0;
    }

    for (const rapidproto::cli::PlannedOutput& out : plan) {
        const std::filesystem::path path = std::filesystem::path(opts->out_dir) / out.rel;
        bool ok = true;
        switch (out.kind) {
            case rapidproto::cli::OutputKind::Common:
                // The shared common header (the schema's enums, nested ones via the mirror) every
                // selected decoder includes.
                ok = rapidproto::cli::write_shared_file(
                         path, rapidproto::codegen::emit_common_header(*out.file, names),
                         opts->verbose)
                         .has_value();
                break;
            case rapidproto::cli::OutputKind::Arena:
                ok = rapidproto::cli::write_file(
                         path,
                         rapidproto::arenagen::generate_header(*out.file, names, *layouts, &modes),
                         opts->verbose)
                         .has_value();
                break;
            case rapidproto::cli::OutputKind::Stream:
                ok = rapidproto::cli::write_file(
                         path, rapidproto::streamgen::generate_header(*out.file, names_stream),
                         opts->verbose)
                         .has_value();
                break;
            case rapidproto::cli::OutputKind::Dump:
                // --dump implies --arena, so `layouts` is always engaged here.
                ok = rapidproto::cli::write_file(
                         path, rapidproto::dumpgen::generate_header(*out.file, names, *layouts),
                         opts->verbose)
                         .has_value();
                break;
            // The self-contained runtime copies, so the generated #includes resolve with no
            // rapidproto build-tree dependency. runtime.hpp serves both models;
            // arena_runtime.hpp (which #includes runtime.hpp) only the arena decoder;
            // dump_runtime.hpp the debug dumper's escaper/hex/Writer support.
            case rapidproto::cli::OutputKind::Runtime:
                ok = rapidproto::cli::write_shared_file(path, rapidproto::codegen::runtime_header(),
                                                        opts->verbose)
                         .has_value();
                break;
            case rapidproto::cli::OutputKind::ArenaRuntime:
                ok = rapidproto::cli::write_shared_file(
                         path, rapidproto::arenagen::arena_runtime_header(), opts->verbose)
                         .has_value();
                break;
            case rapidproto::cli::OutputKind::DumpRuntime:
                ok = rapidproto::cli::write_shared_file(
                         path, rapidproto::dumpgen::dump_runtime_header(), opts->verbose)
                         .has_value();
                break;
        }
        if (!ok) {
            return 1;
        }
    }
    std::vector<std::filesystem::path> targets;  // the entries' decoder and dumper headers
    std::vector<std::filesystem::path> prereqs;  // every input .proto (+ profiles): prerequisites
    if (!opts->depfile.empty() && !set.files.empty()) {
        // The depfile's targets are the entries' selected decoder and dumper headers, one rule
        // producing them all. The imports' headers regenerate in the same run, so the entry targets
        // cover them. They come from the plan, so the first target is the plan's first path, the
        // anchor plan_outputs describes. In query mode the CMake helper declares every listed path
        // as an OUTPUT; only the first has to match.
        for (const rapidproto::cli::PlannedOutput& out : plan) {
            // Only the decoder and dumper kinds can be targets, so a per-file kind added to
            // plan_outputs stays out until it's added here.
            const bool decoder = out.kind == rapidproto::cli::OutputKind::Arena ||
                                 out.kind == rapidproto::cli::OutputKind::Stream ||
                                 out.kind == rapidproto::cli::OutputKind::Dump;
            if (out.entry && decoder) {
                targets.push_back(std::filesystem::path(opts->out_dir) / out.rel);
            }
        }
        prereqs = rapidproto::cli::disk_proto_paths(opts->entries, set, opts->config);
        // Editing a decode profile changes the generated code, so profiles are prerequisites like
        // the .proto inputs.
        prereqs.insert(prereqs.end(), modes_files.begin(), modes_files.end());
    }

    if (!opts->depfile.empty() &&
        !rapidproto::cli::write_depfile(opts->depfile, targets, prereqs)) {
        return 1;
    }

    return 0;
}
