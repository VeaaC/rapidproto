// rapidprotoc: the rapidproto code-generator CLI. Resolves a .proto entry file and its imports, runs
// the semantic pipeline, and emits the selected decoder model(s) into the output directory:
//   --arena   an arena object-tree decoder   `<stem>.rp.hpp`         (the default if neither is given)
//   --stream  a streaming callback decoder    `<stem>.rp.stream.hpp`
// plus the shared common header `<stem>.rp.common.hpp` (the schema's enums, one C++ type both
// models include) per file, plus a self-contained copy of each model's runtime. Parsing once and
// emitting both models from one name analysis is what lets the two decoders coexist in a single TU
// (arena at `rp::arena::pkg::Msg`, streaming at `rp::stream::pkg::Msg`, enums shared at
// `rp::common::pkg::State`). A thin driver
// over the library; not linted. The shared flag parsing / resolve-analyze / file writing live in
// rapidproto/cli/driver.hpp.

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

    // The entries resolve as ONE batch: a union closure in which shared imports parse once, every
    // file generates once, and a field-modes profile resolves against every entry's symbols at
    // once -- so one profile can span schemas that live in different entry files.
    auto analyzed = rapidproto::cli::resolve_and_analyze(opts->entries, opts->config);
    if (!analyzed) {
        return 1;
    }
    const rapidproto::ResolvedFileSet& set = analyzed->first;
    const rapidproto::SymbolTable& symbols = analyzed->second;

    // Three things are refused before ANY file is written, so a refused run leaves nothing behind.
    // Each is a way two schemas silently lose work rather than a malformed input.
    //
    // Two distinct schemas must not resolve to one canonical name. They are deduplicated by that
    // name -- the mechanism that makes a shared import parse once -- so when two different files
    // collide the second is silently DROPPED, and the user gets a decoder for one of the two
    // schemas they asked for. weakly_canonical separates "the same file twice" (fine, and
    // deduplicated on purpose) from "two files, one name".
    std::map<std::string, std::string> by_canonical_name;
    for (const std::string& entry : opts->entries) {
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

    for (const rapidproto::FileNode& file : set.files) {
        // Only an IMPORT can still land outside the out-dir: an entry's fallback name is absolute,
        // which header_path reduces to a basename. An import's name is the import string itself
        // -- canonical_import_path normalizes it but never rebases it on an include dir -- so a
        // `..` there escapes, and no -I can move it.
        if (rapidproto::cli::header_escapes_out_dir(file)) {
            // Name the file that has to be edited, not just the one that cannot be placed: the
            // offending path is an import STATEMENT, which lives in whoever imports it.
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

    // ...and two schemas must not generate the SAME header. Distinct canonical names can still
    // share one output stem, because a name that is not import-relative reduces to its basename:
    // `/a/x.proto` and `/b/x.proto` both wrote x.rp.hpp, the second over the first, exit 0.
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

    // Build the name table(s) ONCE for the whole resolved set (identical for every file), then emit
    // per file. `names` carries the ARENA root, so it drives both the arena decoder and the
    // model-agnostic common header (enums sit under their own root either way). `names_stream`
    // carries the stream root; built only when needed.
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

    // Two sibling messages that each need the other defined first, as when each uses a type nested
    // in the other, have no order that compiles in C++.
    for (const rapidproto::FileNode& file : set.files) {
        auto cycle =
            layouts ? rapidproto::arenagen::find_order_cycle(file, *layouts) : std::nullopt;
        if (!cycle && stream) {
            cycle = rapidproto::streamgen::find_order_cycle(file);
        }
        if (cycle) {
            const auto name = [](const rapidproto::MessageNode* m) {
                return m->fqn.empty() ? m->name : m->fqn.substr(1);
            };
            const auto [first, second] = cycle->first->offset < cycle->second->offset
                                             ? *cycle
                                             : std::make_pair(cycle->second, cycle->first);
            std::cerr << "error: '" << name(first) << "' and '" << name(second)
                      << "' each need the other defined first, which the C++ decoders can't do\n"
                      << "note: move a type that one of them uses out of the other, to file "
                         "scope\n";
            return 1;
        }
    }

    // ONE enumeration of everything this invocation writes -- see cli::plan_outputs for the
    // ordering contract it carries (the CMake helper anchors on the first path; the depfile's
    // targets are derived from it below).
    const std::vector<rapidproto::cli::PlannedOutput> plan = rapidproto::cli::plan_outputs(
        *opts, set, {/*arena=*/arena, /*stream=*/stream, /*dump=*/dump});

    // The dry runs exit here: everything above ran (resolve, analyze, the out-dir and collision
    // refusals, field-modes resolution), so a schema that cannot generate fails a listing the
    // same way -- which is the point, a build system learns of the error at configure time.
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
            // CWD, and a build system consuming this list (CMAKE_CONFIGURE_DEPENDS) would anchor
            // it somewhere else. Deduplicated after absolutizing, the same way the depfile dedups
            // its prerequisites: one file reached under two spellings is one input.
            inputs.push_back(std::filesystem::absolute(in).lexically_normal().generic_string());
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
    std::vector<std::filesystem::path> targets;  // entry decoder headers: the depfile's targets
    std::vector<std::filesystem::path> prereqs;  // every input .proto (+ profiles): prerequisites
    if (!opts->depfile.empty() && !set.files.empty()) {
        // The depfile's targets are the ENTRIES' selected decoder headers (one batch = one rule
        // producing them all); imports' headers regenerate with them, so their staleness rides on
        // the entry targets, mirroring what the CMake helper declares as the command's OUTPUT.
        // DERIVED from the plan rather than re-enumerated, so the depfile's first target is the
        // plan's first path by construction -- the anchor contract plan_outputs documents.
        for (const rapidproto::cli::PlannedOutput& out : plan) {
            // POSITIVE filter: only the decoder kinds may ever be depfile targets, so a future
            // per-file kind added to plan_outputs stays out until someone decides otherwise.
            const bool decoder = out.kind == rapidproto::cli::OutputKind::Arena ||
                                 out.kind == rapidproto::cli::OutputKind::Stream ||
                                 out.kind == rapidproto::cli::OutputKind::Dump;
            if (out.entry && decoder) {
                targets.push_back(std::filesystem::path(opts->out_dir) / out.rel);
            }
        }
        prereqs = rapidproto::cli::disk_proto_paths(opts->entries, set, opts->config);
        // Editing a decode profile changes the generated shape, so profiles are prerequisites
        // exactly like the .proto inputs.
        prereqs.insert(prereqs.end(), modes_files.begin(), modes_files.end());
    }

    if (!opts->depfile.empty() &&
        !rapidproto::cli::write_depfile(opts->depfile, targets, prereqs)) {
        return 1;
    }

    return 0;
}
