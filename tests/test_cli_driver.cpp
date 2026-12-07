// Tests for the shared CLI driver (rapidproto/cli/driver.hpp): flag parsing and its refusals,
// the output PLAN and its ordering contract (plan_outputs), the on-disk .proto closure
// (disk_proto_paths, embedded well-known types excluded), the writers' failure reporting, and the
// `outputs : prereqs` depfile (write_depfile). The CLIs' end-to-end depfile + incremental
// regeneration is exercised by the consumer example the gate builds.

#include <catch_amalgamated.hpp>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <optional>
#include <sstream>
#include <streambuf>
#include <string>
#include <utility>
#include <vector>

#include "golden_file.hpp"
#include "rapidproto/ast.hpp"  // FileNode, constructed directly for header_path
#include "rapidproto/cli/driver.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/result.hpp"
#include "rapidproto/source.hpp"
#include "rapidproto/version.hpp"
#include "temp_dir.hpp"

using namespace rapidproto;  // NOLINT(google-build-using-namespace): test convenience

namespace {

bool has_filename(const std::vector<std::filesystem::path>& paths, const std::string& name) {
    return std::any_of(paths.begin(), paths.end(), [&](const std::filesystem::path& p) {
        return p.filename().string() == name;
    });
}

bool mentions(const std::vector<std::filesystem::path>& paths, const std::string& needle) {
    return std::any_of(paths.begin(), paths.end(), [&](const std::filesystem::path& p) {
        return p.generic_string().find(needle) != std::string::npos;
    });
}

std::vector<std::filesystem::path> deps_of(const std::string& dir, const std::string& entry) {
    ResolverConfig config;
    config.include_paths = {dir};
    const std::string path = dir + "/" + entry;
    auto resolved = resolve(path, config);
    REQUIRE(resolved.is_ok());
    const ResolvedFileSet set = std::move(resolved).value();
    return cli::disk_proto_paths({path}, set, config);
}

std::string read_text(const std::filesystem::path& path) {
    return test::read_file(path.string());
}

}  // namespace

TEST_CASE("driver: disk_proto_paths lists the entry + transitive imports", "[cli]") {
    const std::string imports = std::string(RAPIDPROTO_CORPUS_DIR) + "/imports";
    const auto deps = deps_of(imports, "main.proto");
    // main -> {dep, forward -> pub}: the whole on-disk closure, so touching any of them re-triggers
    // codegen (the point of the depfile -- a plain output-only DEPENDS would miss the imports).
    CHECK(has_filename(deps, "main.proto"));
    CHECK(has_filename(deps, "dep.proto"));
    CHECK(has_filename(deps, "forward.proto"));
    CHECK(has_filename(deps, "pub.proto"));
}

TEST_CASE("driver: disk_proto_paths excludes embedded well-known types", "[cli]") {
    const auto deps = deps_of(RAPIDPROTO_CORPUS_DIR, "usewkt.proto");
    CHECK(has_filename(deps, "usewkt.proto"));
    // The WKT resolves from the embedded definitions, not a file on an include path, so it is not a
    // build dependency and must not appear -- else CMake would stat a path that does not exist.
    CHECK_FALSE(mentions(deps, "google/protobuf"));
}

TEST_CASE("driver: disk_proto_paths lists the file the resolver read", "[cli]") {
    // The import search passes over a directory with the import's name, so the dependency is the
    // file found in the next -I, not the directory.
    const test::TempDir tmp("cli_deps_dir");
    tmp.write("a.proto", R"(syntax = "proto3"; import "b.proto"; message A { B b = 1; })");
    tmp.write("first/b.proto/x.proto", "");
    tmp.write("second/b.proto", R"(syntax = "proto3"; message B {})");
    ResolverConfig config;
    config.include_paths = {tmp.path("first"), tmp.path("second")};
    auto resolved = resolve(tmp.path("a.proto"), config);
    REQUIRE(resolved.is_ok());
    const auto deps = cli::disk_proto_paths({tmp.path("a.proto")}, resolved.value(), config);
    REQUIRE(deps.size() == 2);
    CHECK(deps[1] == std::filesystem::path(tmp.path("second/b.proto")));
}

TEST_CASE("driver: write_depfile emits `outputs : prereqs`", "[cli]") {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "rp_cli_driver_test";
    std::filesystem::create_directories(tmp);
    const std::filesystem::path depfile = tmp / "out.d";
    CHECK(cli::write_depfile(depfile, {tmp / "a.rp.stream.hpp", tmp / "b.rp.stream.hpp"},
                             {tmp / "a.proto", tmp / "b.proto"}));
    const std::string text = read_text(depfile);
    INFO("depfile: " << text);
    // The separator colon is followed by a space here because there is always at least one
    // prerequisite (the entry .proto); a Windows drive letter (C:/...) is a colon followed by a
    // slash, and a path space is escaped to backslash-space, so find(": ") lands on the separator
    // on every platform.
    const auto colon = text.find(": ");
    REQUIRE(colon != std::string::npos);
    // Generated headers are targets (before the colon); the .proto inputs are prerequisites (after it).
    CHECK(text.find("a.rp.stream.hpp") < colon);
    CHECK(text.find("b.rp.stream.hpp") < colon);
    CHECK(text.find("a.proto") > colon);
    CHECK(text.find("b.proto") > colon);
    CHECK(text.back() == '\n');
}

TEST_CASE("driver: write_file reports an unwritable path instead of crashing", "[cli]") {
    const test::TempDir tmp("cli_write_fail");
    tmp.write("blocker", "not a directory");
    // The target's parent "directory" is a regular file: create_directories must fail cleanly
    // (this used to escape as an uncaught std::filesystem_error and abort the CLI).
    const auto under_file =
        cli::write_file(std::filesystem::path(tmp.path("blocker")) / "sub" / "out.hpp", "content");
    CHECK_FALSE(under_file.has_value());
    // The target path itself is an existing directory: the stream open fails, and it must be
    // REPORTED (this used to print "wrote ..." and succeed with nothing written).
    std::filesystem::create_directories(tmp.path("adir"));
    CHECK_FALSE(cli::write_file(tmp.path("adir"), "content").has_value());
    // Success still returns the path and writes the content.
    const auto ok = cli::write_file(tmp.path("ok/out.hpp"), "content");
    REQUIRE(ok.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(read_text(*ok) == "content");
}

TEST_CASE("driver: a header path that would leave the out-dir is detected", "[cli]") {
    FileNode file;
    // Names reach here from two places. An ENTRY's is absolute under no -I (canonical_entry_name),
    // so header_path reduces it to a basename and it cannot escape. An IMPORT's is the
    // import string itself -- canonical_import_path normalizes it but never rebases it on an
    // include dir -- so `import "../up/u.proto"` still names a path outside the out-dir, which the
    // CLI refuses (as protoc does).
    file.filename = "../up/u.proto";
    CHECK(cli::header_escapes_out_dir(file));
    file.filename = "a/../../b/c.proto";  // normalizes to ../b/c, so the test is not textual
    CHECK(cli::header_escapes_out_dir(file));

    // Everything that stays inside is accepted, and header_path is unchanged for all of it: an
    // import-relative subpath (what the CMake helper declares as its custom command's OUTPUT), a
    // `.` component, and an absolute name reduced to its basename -- which is what an entry under
    // no -I is by the time it gets here, and the rule the CMake helper documents.
    file.filename = "sub/deep.proto";
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/sub/deep.rp.hpp"));
    file.filename = "a/./b.proto";
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/a/b.rp.hpp"));
    // Normalizes CLEAN, so the check accepts it -- and header_path must therefore write the
    // normalized path. Written literally, it creates the intermediate directories and traverses
    // any symlink among them, so the header could land outside the out-dir the check just cleared.
    file.filename = "a/b/../../d/e/f.proto";
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/d/e/f.rp.hpp"));
    // An absolute name (an entry under no -I) reduces to its basename. Derived from
    // temp_directory_path so it is genuinely absolute on every platform -- a bare
    // "/abs/dir/x.proto" is root-relative, not absolute, on Windows.
    file.filename = (std::filesystem::temp_directory_path() / "abs" / "dir" / "x.proto").string();
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/x.rp.hpp"));
}

TEST_CASE("driver: write_depfile keeps the caller's output order", "[cli]") {
    const test::TempDir tmp("cli_depfile_order");
    // Ninja accepts a depfile only when its FIRST target is the rule's FIRST output; anything else
    // leaves the outputs dirty and re-runs the command on every build. Sorting the outputs broke
    // exactly this: `.rp.dump.hpp` sorts ahead of the `.rp.hpp` anchor the CMake helper lists
    // first, so every DUMP consumer regenerated its whole closure every time.
    const std::filesystem::path depfile = tmp.path("order.d");
    CHECK(cli::write_depfile(depfile, {tmp.path("m.rp.hpp"), tmp.path("m.rp.dump.hpp")},
                             {tmp.path("m.proto")}));
    const std::string text = read_text(depfile);
    INFO("depfile: " << text);
    CHECK(text.find("m.rp.hpp") < text.find("m.rp.dump.hpp"));

    // Same for entries whose order is not alphabetical (PROTOS listed b, a).
    const std::filesystem::path multi = tmp.path("multi.d");
    CHECK(cli::write_depfile(multi, {tmp.path("b.rp.hpp"), tmp.path("a.rp.hpp")},
                             {tmp.path("b.proto"), tmp.path("a.proto")}));
    const std::string multi_text = read_text(multi);
    INFO("depfile: " << multi_text);
    CHECK(multi_text.find("b.rp.hpp") < multi_text.find("a.rp.hpp"));

    // Duplicates still collapse, and the FIRST occurrence is the one that survives.
    const std::filesystem::path dup = tmp.path("dup.d");
    CHECK(cli::write_depfile(dup,
                             {tmp.path("x.rp.hpp"), tmp.path("w.rp.hpp"), tmp.path("x.rp.hpp")},
                             {tmp.path("x.proto"), tmp.path("x.proto")}));
    const std::string dup_text = read_text(dup);
    INFO("depfile: " << dup_text);
    CHECK(dup_text.find("x.rp.hpp") < dup_text.find("w.rp.hpp"));
    CHECK(dup_text.find("x.rp.hpp", dup_text.find("w.rp.hpp")) == std::string::npos);
    CHECK(dup_text.find("x.proto", dup_text.find("x.proto") + 1) == std::string::npos);
}

TEST_CASE("driver: write_depfile reports an unwritable path", "[cli]") {
    const test::TempDir tmp("cli_depfile_fail");
    tmp.write("blocker", "not a directory");
    CHECK_FALSE(cli::write_depfile(std::filesystem::path(tmp.path("blocker")) / "d" / "out.d",
                                   {tmp.path("a.hpp")}, {tmp.path("a.proto")}));
}

namespace {

// Captures what std::cerr prints while it is alive.
class CerrCapture {
public:
    CerrCapture() : m_saved(std::cerr.rdbuf(m_text.rdbuf())) {}
    ~CerrCapture() { std::cerr.rdbuf(m_saved); }
    CerrCapture(const CerrCapture&) = delete;
    CerrCapture& operator=(const CerrCapture&) = delete;
    CerrCapture(CerrCapture&&) = delete;
    CerrCapture& operator=(CerrCapture&&) = delete;
    [[nodiscard]] std::string text() const { return m_text.str(); }

private:
    mutable std::ostringstream m_text;  // written through std::cerr, also on a const capture
    std::streambuf* m_saved;
};

// Run parse_args over a fake argv (argv[0] included here) with a fixed help text, whose first line
// is the usage.
cli::ParseResult parse(std::vector<const char*> args, const std::vector<cli::Flag>& extra = {}) {
    args.insert(args.begin(), "rapidprotoc");
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): main-style argv for the test
    return cli::parse_args(static_cast<int>(args.size()), const_cast<char**>(args.data()),
                           "usage: test\nflags\n", extra);
}

}  // namespace

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a dozen positional CHECKs, one loop
TEST_CASE("driver: plan_outputs' order is the anchor contract", "[cli]") {
    // The CMake helper anchors its custom command on the FIRST planned path, and the depfile's
    // target list is derived from the same plan (entry rows of decoder kind) -- so both the ORDER
    // and the kind/entry tags are contracts. The shell guard pins them end-to-end only where
    // Ninja exists; this pins them everywhere.
    const std::string imports = std::string(RAPIDPROTO_CORPUS_DIR) + "/imports";
    cli::Options opts;
    opts.config.include_paths = {imports};
    // forward.proto is LAST in main.proto's resolve order and listed twice: hoisting it to plan
    // position 3 (right after main's rows) is what proves entries precede imports -- an entry
    // early in resolve order would land there anyway -- and the duplicate must collapse.
    opts.entries = {imports + "/main.proto", imports + "/forward.proto",
                    imports + "/forward.proto"};
    auto resolved = resolve(opts.entries[0], opts.config);
    REQUIRE(resolved.is_ok());
    const ResolvedFileSet set = std::move(resolved).value();
    const auto plan = cli::plan_outputs(opts, set,
                                        {/*arena=*/true, /*stream=*/true,
                                         /*dump=*/false});
    REQUIRE(plan.size() >= 8);
    // The anchor: first entry's first selected decoder.
    CHECK(plan[0].rel == std::filesystem::path("main.rp.hpp"));
    CHECK(plan[0].entry);
    CHECK(plan[0].kind == cli::OutputKind::Arena);
    // Per file: decoders before the common header, each row carrying its real kind -- the depfile
    // derivation selects on kind, so a mistagged common would silently join the targets.
    CHECK(plan[1].rel == std::filesystem::path("main.rp.stream.hpp"));
    CHECK(plan[1].kind == cli::OutputKind::Stream);
    CHECK(plan[2].rel == std::filesystem::path("main.rp.common.hpp"));
    CHECK(plan[2].kind == cli::OutputKind::Common);
    // Second listed entry HOISTED ahead of the imports -- once, despite being listed twice.
    CHECK(plan[3].rel == std::filesystem::path("forward.rp.hpp"));
    CHECK(plan[3].entry);
    int forward_arena_count = 0;
    bool seen_non_entry = false;  // entries first as a GLOBAL property: no entry row may follow
                                  // a non-entry row (runtime rows are non-entry, pinned too)
    for (const cli::PlannedOutput& out : plan) {
        if (out.rel == std::filesystem::path("forward.rp.hpp")) {
            ++forward_arena_count;
        }
        if (!out.entry) {
            seen_non_entry = true;
        } else {
            CHECK_FALSE(seen_non_entry);
        }
    }
    CHECK(forward_arena_count == 1);
    // Runtime copies close the plan, non-entry (or they would leak into the depfile targets);
    // no dump_runtime without --dump.
    CHECK(plan[plan.size() - 2].rel == std::filesystem::path("rapidproto/runtime.hpp"));
    CHECK_FALSE(plan[plan.size() - 2].entry);
    CHECK(plan.back().rel == std::filesystem::path("rapidproto/arena_runtime.hpp"));
    CHECK_FALSE(plan.back().entry);
}

TEST_CASE("driver: the list dry-runs parse alone and refuse to combine", "[cli]") {
    const cli::ParseResult outs = parse({"--list-outputs", "a.proto"});
    REQUIRE(outs.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(outs.options->list_outputs);
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK_FALSE(outs.options->list_inputs);
    const cli::ParseResult ins = parse({"--list-inputs", "a.proto"});
    REQUIRE(ins.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(ins.options->list_inputs);
    // One question per invocation, and a dry run writes no depfile: both combinations are usage
    // errors rather than a silently ignored flag.
    CHECK(parse({"--list-outputs", "--list-inputs", "a.proto"}).exit_code == 2);
    CHECK(parse({"--list-outputs", "--depfile", "x.d", "a.proto"}).exit_code == 2);
    CHECK(parse({"--list-inputs", "--depfile=x.d", "a.proto"}).exit_code == 2);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of CHECKs
TEST_CASE("driver: parse_args rejects an unknown flag instead of treating it as a file", "[cli]") {
    // A typo'd flag used to fall through to the entry list and fail later with a baffling
    // "entry file not found: --outdir=x".
    const cli::ParseResult typo = parse({"--outdir=x", "a.proto"});
    CHECK_FALSE(typo.options.has_value());
    CHECK(typo.exit_code == 2);
    // A '-'-prefixed arg that names a generator's own flag is still fine (not an unknown flag).
    bool model_flag = false;
    const cli::ParseResult hooked =
        parse({"--model-flag", "a.proto"},
              {{"--model-flag", false, [&](std::string_view) { model_flag = true; }}});
    REQUIRE(hooked.options.has_value());
    CHECK(model_flag);
}

TEST_CASE("driver: an entry keeps its spelling, and its name under no -I is absolute", "[cli]") {
    // Entries are stored as given, which is how diagnostics name them.
    const cli::ParseResult parsed = parse({"../a.proto"});
    REQUIRE(parsed.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    const std::vector<std::string>& entries = parsed.options.value().entries;
    REQUIRE(entries.size() == 1);
    CHECK(entries.front() == "../a.proto");
    // Their canonical name under no -I is ABSOLUTE, and that is what decides where the header
    // lands: a relative one became the header's path (and a `../` one put it outside --out-dir).
    // Absolute, it is a name header_path reduces to a basename -- the rule the CMake helper
    // follows, which absolutises for the same reason.
    const std::filesystem::path name = canonical_entry_name(entries.front(), {});
    CHECK(name.is_absolute());
    CHECK(name.filename() == "a.proto");
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of spellings
TEST_CASE("driver: parse_args takes a flag's value after '=' or as the next argument", "[cli]") {
    std::vector<std::string> drops;
    const std::vector<cli::Flag> extra = {
        {"--drop", true, [&](std::string_view name) { drops.emplace_back(name); }},
        {"--arena", false, [](std::string_view) {}}};
    const cli::ParseResult both = parse({"--drop", "a.B.c", "--drop=a.B.d", "a.proto"}, extra);
    REQUIRE(both.options.has_value());
    CHECK(drops == std::vector<std::string>{"a.B.c", "a.B.d"});
    // The shared value flags take both spellings, and -I its joined one as well.
    // `-I=i3` is i3, as protoc reads it.
    const cli::ParseResult shared =
        parse({"-I", "i1", "-Ii2", "-I=i3", "--out-dir", "o", "--depfile=d", "a.proto"});
    REQUIRE(shared.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    const cli::Options& opts = shared.options.value();
    CHECK(opts.config.include_paths == std::vector<std::string>{"i1", "i2", "i3"});
    CHECK(opts.out_dir == "o");
    CHECK(opts.depfile == "d");
    // A missing or empty value is a usage error in either spelling, for every value flag, and a
    // flag without a value refuses one.
    for (const std::vector<const char*>& args :
         {std::vector<const char*>{"a.proto", "--drop"},
          std::vector<const char*>{"--drop=", "a.proto"},
          std::vector<const char*>{"--drop", "", "a.proto"},
          std::vector<const char*>{"--out-dir=", "a.proto"},
          std::vector<const char*>{"--depfile", "", "a.proto"},
          std::vector<const char*>{"a.proto", "-I"},
          std::vector<const char*>{"--arena=x", "a.proto"},
          std::vector<const char*>{"--verbose=1", "a.proto"},
          std::vector<const char*>{"--help=x"}}) {
        std::string joined;
        for (const char* arg : args) {
            joined += std::string(" '") + arg + "'";
        }
        INFO("args" << joined);
        const cli::ParseResult refused = parse(args, extra);
        CHECK_FALSE(refused.options.has_value());
        CHECK(refused.exit_code == 2);
    }
}

TEST_CASE("driver: a usage error prints its message and at most the usage line", "[cli]") {
    const std::vector<cli::Flag> extra = {{"--arena", false, [](std::string_view) {}},
                                          {"--drop", true, [](std::string_view) {}}};
    const std::vector<std::pair<std::vector<const char*>, std::string>> cases = {
        {{"--out-dir"}, "error: '--out-dir' needs a value\nusage: test\n"},
        {{"--bogus=1", "a.proto"}, "error: unknown flag '--bogus'\nusage: test\n"},
        {{"--arena=x", "a.proto"}, "error: '--arena' takes no value\nusage: test\n"},
        {{"--help=x"}, "error: '--help' takes no value\nusage: test\n"},
        {{}, "error: no .proto file given\nusage: test\n"},
        // A flag that took the only .proto as its value says so.
        {{"--drop", "a.proto", "--out-dir", "o"},
         "error: no .proto file given\nnote: 'a.proto' was taken as the value of '--drop'\n"
         "usage: test\n"},
        // A conflict between valid flags prints no usage line.
        {{"--list-outputs", "--list-inputs", "a.proto"},
         "error: '--list-outputs' and '--list-inputs' cannot be combined\n"},
    };
    for (const auto& [args, want] : cases) {
        INFO("expecting " << want);
        const CerrCapture captured;
        const cli::ParseResult refused = parse(args, extra);
        CHECK(refused.exit_code == 2);
        CHECK(captured.text() == want);
    }
}

TEST_CASE("driver: a failed write gives the system's reason", "[cli]") {
    const test::TempDir tmp("cli_write_reason");
    const std::string dir = tmp.path("adir");
    std::filesystem::create_directories(dir);
    const std::string prefix = "error: cannot write '" + dir + "': ";
    {
        const CerrCapture captured;
        CHECK_FALSE(cli::write_file(dir, "content").has_value());
        CHECK(captured.text().rfind(prefix, 0) == 0);
        CHECK(captured.text().size() > prefix.size() + 1);
    }
    {
        const CerrCapture captured;
        CHECK_FALSE(cli::write_depfile(dir, {tmp.path("a.hpp")}, {tmp.path("a.proto")}));
        CHECK(captured.text().rfind(prefix, 0) == 0);
        CHECK(captured.text().size() > prefix.size() + 1);
    }
}

TEST_CASE("driver: parse_args serves --help and --version with exit 0", "[cli]") {
    const cli::ParseResult help = parse({"--help"});
    CHECK_FALSE(help.options.has_value());
    CHECK(help.exit_code == 0);
    const cli::ParseResult h = parse({"-h"});
    CHECK(h.exit_code == 0);
    const cli::ParseResult version = parse({"--version"});
    CHECK_FALSE(version.options.has_value());
    CHECK(version.exit_code == 0);
    // The version string is CMake-configured; pin that it looks like a version, not a placeholder.
    CHECK(std::string_view(kVersion).find('.') != std::string_view::npos);
}

TEST_CASE("driver: parse_args --verbose / -v set verbose (quiet is the default)", "[cli]") {
    const cli::ParseResult quiet = parse({"a.proto"});
    REQUIRE(quiet.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK_FALSE(quiet.options.value().verbose);
    const cli::ParseResult verbose = parse({"--verbose", "a.proto"});
    REQUIRE(verbose.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(verbose.options.value().verbose);
    const cli::ParseResult short_form = parse({"-v", "a.proto"});
    REQUIRE(short_form.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(short_form.options.value().verbose);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of usage errors
TEST_CASE("driver: parse_args usage errors all exit 2", "[cli]") {
    // A flag missing its value, no entry files at all, and a malformed --namespace-prefix (which
    // reports through its own error path, not usage_error) must all agree on exit code 2.
    CHECK(parse({"--out-dir"}).exit_code == 2);
    CHECK(parse({}).exit_code == 2);
    const cli::ParseResult bad_prefix = parse({"--namespace-prefix", "not:valid", "a.proto"});
    CHECK_FALSE(bad_prefix.options.has_value());
    CHECK(bad_prefix.exit_code == 2);
    // Empty is refused too, like any empty flag value: there is no "no prefix" option. Both
    // spellings.
    for (const std::vector<const char*>& form :
         {std::vector<const char*>{"--namespace-prefix", "", "a.proto"},
          std::vector<const char*>{"--namespace-prefix=", "a.proto"}}) {
        const cli::ParseResult empty_prefix = parse(form);
        CHECK_FALSE(empty_prefix.options.has_value());
        CHECK(empty_prefix.exit_code == 2);
    }
    // ...and the default is a real prefix, so a caller that never passes the flag still gets roots.
    const cli::ParseResult defaulted = parse({"a.proto"});
    REQUIRE(defaulted.options.has_value());
    if (defaulted.options.has_value()) {
        CHECK(defaulted.options->namespace_prefix ==
              std::string(rapidproto::codegen::kDefaultNsPrefix));
    }
    CHECK(cli::namespace_prefix_problem("").has_value());
    // A prefix that would not COMPILE as written is refused rather than silently altered --
    // `--namespace-prefix=std` used to hand back `std_`, a namespace nobody asked for -- as is one
    // that reaches into the generator's own names. `rapidproto` is refused in any position: as a
    // component it names a namespace like the runtime's own.
    // `__x`/`_X` are reserved to the implementation in every scope (`__LINE__` emitted
    // `namespace __LINE__::...`); `linux`/`unix` macro-expand under the GNU default; `_x` is
    // reserved only in the GLOBAL namespace, which is exactly where the FIRST component lands.
    for (const char* bad :
         {"std", "class", "int", "EOF", "rp_x", "RP_FOO", "rapidproto", "my.rapidproto", "__x",
          "_Xy", "my.__x", "__LINE__", "linux", "unix", "_x", "_"}) {
        INFO("prefix " << bad);
        CHECK(cli::namespace_prefix_problem(bad).has_value());
        CHECK(parse({"--namespace-prefix", bad, "a.proto"}).exit_code == 2);
    }
    // Reserved for a proto NAME is not reserved for a namespace. These clash only with a generated
    // member, so refusing them as a prefix rejected names that compile -- the mirror image of the
    // silent-rename bug above, and just as wrong an answer.
    for (const char* fine : {"decode", "Value", "Key", "kNumber", "kName", "arena", "override"}) {
        INFO("prefix " << fine);
        CHECK_FALSE(cli::namespace_prefix_problem(fine).has_value());
        CHECK(parse({"--namespace-prefix", fine, "a.proto"}).exit_code == 0);
    }
    // ...and what validation accepts is emitted VERBATIM: an accepted member-reserved word must
    // not be silently renamed on the way out (`Value` once became `namespace Value_`).
    CHECK(rapidproto::codegen::effective_ns_prefix("Value") == "Value");
    CHECK(rapidproto::codegen::effective_ns_prefix("my.decode") == "my::decode");
    // The library safety net still escapes what could never compile, for callers that skip the
    // CLI's validation.
    CHECK(rapidproto::codegen::effective_ns_prefix("class") == "class_");
    // An ordinary name, a dotted one, and `_x` AFTER a dot (global-scope-reserved only) pass.
    CHECK_FALSE(cli::namespace_prefix_problem("myco").has_value());
    CHECK_FALSE(cli::namespace_prefix_problem("my.decoders").has_value());
    CHECK_FALSE(cli::namespace_prefix_problem("my._x").has_value());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of CHECKs
TEST_CASE("driver: a refused --namespace-prefix says what is wrong with it", "[cli]") {
    const auto text = [](std::string_view prefix) {
        const std::optional<Error> problem = cli::namespace_prefix_problem(prefix);
        REQUIRE(problem.has_value());
        return render_error(*problem,
                            SourceRegistry{});  // NOLINT(bugprone-unchecked-optional-access)
    };
    CHECK(text("rp:") ==
          "error: --namespace-prefix 'rp:' is not valid\n"
          "note: use C++ identifiers joined by dots, such as 'acme.rp'");
    CHECK(text("class") == "error: --namespace-prefix 'class' is a C++ keyword");
    // A component of a dotted prefix is named on its own.
    CHECK(text("acme.class") ==
          "error: 'class' in --namespace-prefix 'acme.class' is a C++ keyword");
    CHECK(text("my.std") ==
          "error: 'std' in --namespace-prefix 'my.std' is the standard library's name");
    CHECK(text("rp_x") == "error: --namespace-prefix 'rp_x' uses RapidProto's own 'rp_' prefix");
    CHECK(text("EOF") == "error: --namespace-prefix 'EOF' is a macro name");
    CHECK(text("acme.__x") ==
          "error: '__x' in --namespace-prefix 'acme.__x' is reserved to the C++ implementation");
    CHECK(text("_x") ==
          "error: --namespace-prefix '_x' starts with '_', which only a later component may");
    CHECK(text("rapidproto") ==
          "error: --namespace-prefix 'rapidproto' names the RapidProto runtime");
}
