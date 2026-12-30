// Tests for the shared CLI driver (rapidproto/cli/driver.hpp): flag parsing and its refusals, the
// output plan and its order (plan_outputs), the on-disk .proto closure (disk_proto_paths, embedded
// well-known types excluded), the writers' failure reporting, and the `outputs : prereqs` depfile
// (write_depfile). tests/check_generate_names.sh, the gate's `names` stage, checks the depfile's
// first target and incremental regeneration through a CMake build.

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

#ifndef _WIN32
#include <unistd.h>  // geteuid
#endif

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
    // main -> {dep, forward -> pub}: the whole on-disk closure, so editing an import regenerates.
    CHECK(has_filename(deps, "main.proto"));
    CHECK(has_filename(deps, "dep.proto"));
    CHECK(has_filename(deps, "forward.proto"));
    CHECK(has_filename(deps, "pub.proto"));
}

TEST_CASE("driver: disk_proto_paths excludes embedded well-known types", "[cli]") {
    const auto deps = deps_of(RAPIDPROTO_CORPUS_DIR, "usewkt.proto");
    CHECK(has_filename(deps, "usewkt.proto"));
    // The well-known type comes from the embedded definitions, not an include path, so it isn't a
    // build dependency; listed, it would send the build tool looking for a file that doesn't exist.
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
    const test::TempDir dir("cli_depfile");
    const std::filesystem::path tmp(dir.root());
    const std::filesystem::path depfile = tmp / "out.d";
    CHECK(cli::write_depfile(depfile, {tmp / "a.rp.stream.hpp", tmp / "b.rp.stream.hpp"},
                             {tmp / "a.proto", tmp / "b.proto"}));
    const std::string text = read_text(depfile);
    INFO("depfile: " << text);
    // find(": ") finds the separator on every platform: a prerequisite (the entry .proto) always
    // follows it, a drive letter's colon is followed by a slash, and a space in a path is escaped.
    const auto colon = text.find(": ");
    REQUIRE(colon != std::string::npos);
    CHECK(text.find("a.rp.stream.hpp") < colon);
    CHECK(text.find("b.rp.stream.hpp") < colon);
    CHECK(text.find("a.proto") > colon);
    CHECK(text.find("b.proto") > colon);
    CHECK(text.back() == '\n');
}

TEST_CASE("driver: write_file reports an unwritable path instead of crashing", "[cli]") {
    const test::TempDir tmp("cli_write_fail");
    tmp.write("blocker", "not a directory");
    // The target's parent "directory" is a regular file, so create_directories fails; write_file
    // returns no path instead of throwing std::filesystem_error.
    const auto under_file =
        cli::write_file(std::filesystem::path(tmp.path("blocker")) / "sub" / "out.hpp", "content");
    CHECK_FALSE(under_file.has_value());
    // The target is an existing directory, so opening the stream fails, and that is reported too.
    std::filesystem::create_directories(tmp.path("adir"));
    CHECK_FALSE(cli::write_file(tmp.path("adir"), "content").has_value());
    const auto ok = cli::write_file(tmp.path("ok/out.hpp"), "content");
    REQUIRE(ok.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(read_text(*ok) == "content");
}

TEST_CASE("driver: a header path that would leave the out-dir is detected", "[cli]") {
    FileNode file;
    // Only an import's name can escape: it is the import string, normalized but never rebased on
    // an include dir (an entry's name is rebased or absolute). The CLI refuses it, as protoc does.
    file.filename = "../up/u.proto";
    CHECK(cli::header_escapes_out_dir(file));
    file.filename = "a/../../b/c.proto";  // normalizes to ../b/c, so the test is not textual
    CHECK(cli::header_escapes_out_dir(file));

    // Names that stay inside are accepted: an import-relative subpath (what the CMake helper
    // declares as its custom command's OUTPUT) and a `.` component, which header_path drops.
    file.filename = "sub/deep.proto";
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/sub/deep.rp.hpp"));
    file.filename = "a/./b.proto";
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/a/b.rp.hpp"));
    // Normalizes clean, so the check accepts it; header_path must then write the normalized path,
    // the one the check tested.
    file.filename = "a/b/../../d/e/f.proto";
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/d/e/f.rp.hpp"));
    // An absolute name (an entry under no -I) reduces to its basename. Built from
    // temp_directory_path because a bare "/abs/dir/x.proto" isn't absolute on Windows.
    file.filename = (std::filesystem::temp_directory_path() / "abs" / "dir" / "x.proto").string();
    CHECK_FALSE(cli::header_escapes_out_dir(file));
    CHECK(cli::header_path("gen", file, ".rp.hpp") == std::filesystem::path("gen/x.rp.hpp"));
}

TEST_CASE("driver: write_depfile keeps the caller's output order", "[cli]") {
    const test::TempDir tmp("cli_depfile_order");
    // Ninja accepts a depfile only when its first target is the rule's first output, and re-runs
    // the command on every build otherwise. `.rp.dump.hpp` sorts ahead of the `.rp.hpp` anchor the
    // CMake helper lists first, so the writer keeps the caller's order.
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

    // Duplicates still collapse, keeping the first occurrence.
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
    // The CMake helper anchors its custom command on the first planned path, and rapidprotoc takes
    // the depfile's targets from the same plan (entry rows of a decoder kind), so the order and the
    // kind and entry tags are all contracts. tests/check_generate_names.sh checks the result
    // through a CMake build; this test needs no build tool.
    const std::string imports = std::string(RAPIDPROTO_CORPUS_DIR) + "/imports";
    cli::Options opts;
    opts.config.include_paths = {imports};
    // forward.proto is main.proto's last import in resolve order, and it's listed twice. At plan
    // position 3, right after main's rows, it shows that entries precede imports (an entry early in
    // resolve order would land there anyway), and the duplicate must collapse.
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
    // Per file: decoders before the common header, each row with its real kind. The depfile's
    // targets are picked by kind, so a common row tagged as a decoder would join them.
    CHECK(plan[1].rel == std::filesystem::path("main.rp.stream.hpp"));
    CHECK(plan[1].kind == cli::OutputKind::Stream);
    CHECK(plan[2].rel == std::filesystem::path("main.rp.common.hpp"));
    CHECK(plan[2].kind == cli::OutputKind::Common);
    // The second entry comes ahead of the imports, only once, although it's listed twice.
    CHECK(plan[3].rel == std::filesystem::path("forward.rp.hpp"));
    CHECK(plan[3].entry);
    int forward_arena_count = 0;
    bool seen_non_entry = false;  // entries first across the plan: no entry row may follow a
                                  // non-entry row (the runtime rows are non-entry too)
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
    // The runtime copies close the plan as non-entry rows; no dump_runtime without --dump.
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
    const cli::ParseResult typo = parse({"--outdir=x", "a.proto"});
    CHECK_FALSE(typo.options.has_value());
    CHECK(typo.exit_code == 2);
    // A generator's own flag, passed in `extra`, is still accepted.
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
    // Under no -I the canonical name is absolute, so header_path reduces it to a basename and the
    // header lands in --out-dir. The CMake helper makes entries absolute to predict the same path.
    const std::filesystem::path name = canonical_entry_name(entries.front(), {});
    CHECK(name.is_absolute());
    CHECK(name.filename() == "a.proto");
}

TEST_CASE("driver: an entry through a linked directory keeps the link's name", "[cli]") {
    // Imports of the entry use the link's name, which is also protoc's name for it.
    const test::TempDir tmp("entry_link");
    tmp.write("real/a.proto", "syntax = \"proto3\";");
    std::filesystem::create_directory_symlink("real", tmp.path("lnk"));
    CHECK(canonical_entry_name(tmp.path("lnk/a.proto"), {tmp.root()}) == "lnk/a.proto");
    CHECK(canonical_entry_name(tmp.path("real/./a.proto"), {tmp.root()}) == "real/a.proto");
    // An include path reached through a link matches the entry's resolved path too.
    CHECK(canonical_entry_name(tmp.path("real/a.proto"), {tmp.path("lnk")}) == "a.proto");
    // `..x` is a directory name, not a step up, in the resolved paths too.
    tmp.write("real/..x/b.proto", "syntax = \"proto3\";");
    CHECK(canonical_entry_name(tmp.path("real/..x/b.proto"), {tmp.path("lnk")}) == "..x/b.proto");
    // An include path that is the entry itself doesn't hold it.
    CHECK(std::filesystem::path(
              canonical_entry_name(tmp.path("real/a.proto"), {tmp.path("real/a.proto")}))
              .is_absolute());
}

TEST_CASE("driver: a `..` is resolved unless it starts a relative path", "[cli]") {
    const test::TempDir tmp("entry_dotdot");
    tmp.write("real/a.proto", "syntax = \"proto3\";");
    tmp.write("real/sub/x.proto", "syntax = \"proto3\";");
    std::filesystem::create_directory_symlink("real", tmp.path("lnk"));
    // Through `..` the path as given isn't trusted, so the resolved one names the entry.
    CHECK(canonical_entry_name(tmp.path("real/sub/../a.proto"), {tmp.path("real")}) == "a.proto");
    // An include path spelled with `..` is compared resolved, and still takes its turn.
    CHECK(canonical_entry_name(tmp.path("real/sub/x.proto"),
                               {tmp.path("real/sub/../.."), tmp.path("real/sub")}) ==
          "real/sub/x.proto");
    CHECK(canonical_entry_name(tmp.path("lnk/a.proto"),
                               {tmp.path("real/../real/sub"), tmp.root()}) == "lnk/a.proto");
    // A relative path's leading `..` steps up from the working directory, as the OS resolves it.
    std::filesystem::path up;
    for ([[maybe_unused]] const auto& part : std::filesystem::current_path().relative_path()) {
        up /= "..";
    }
    const std::string root = (up / std::filesystem::path(tmp.root()).relative_path()).string();
    CHECK(canonical_entry_name(root + "/lnk/a.proto", {root}) == "lnk/a.proto");
}

TEST_CASE("driver: an entry an earlier include path shadows is found", "[cli]") {
    const test::TempDir tmp("shadowed");
    tmp.write("inc/b.proto", "syntax = \"proto3\";");
    tmp.write("inc2/b.proto", "syntax = \"proto3\";");
    const std::vector<std::string> includes = {tmp.path("inc"), tmp.path("inc2")};
    CHECK(cli::shadowing_file(tmp.path("inc2/b.proto"), includes) == tmp.path("inc/b.proto"));
    CHECK(cli::shadowing_file(tmp.path("inc/b.proto"), includes).empty());
    // Under no include path, no import reads the entry by its name.
    CHECK(cli::shadowing_file(tmp.path("inc2/b.proto"), {tmp.path("inc")}).empty());
    // The resolver reports a directory given as the entry, or a file that doesn't open.
    std::filesystem::create_directories(tmp.path("inc3/b.proto"));
    CHECK(
        cli::shadowing_file(tmp.path("inc3/b.proto"), {tmp.path("inc"), tmp.path("inc3")}).empty());
#ifndef _WIN32
    if (geteuid() != 0) {  // root opens any file
        std::filesystem::permissions(tmp.path("inc2/b.proto"), std::filesystem::perms::none);
        CHECK(cli::shadowing_file(tmp.path("inc2/b.proto"), includes).empty());
    }
#endif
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
    // The default is `rp`, so a caller that never passes the flag still gets a root namespace.
    const cli::ParseResult defaulted = parse({"a.proto"});
    REQUIRE(defaulted.options.has_value());
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access): guarded by the REQUIRE above
    CHECK(defaulted.options->namespace_prefix ==
          std::string(rapidproto::codegen::kDefaultNsPrefix));
    CHECK(cli::namespace_prefix_problem("").has_value());
    // A prefix that wouldn't compile as written is refused rather than renamed (`std` doesn't
    // become `std_`), and so is one that reaches into the generator's own names. `rapidproto` is
    // refused in any position: a component of that name looks like the runtime's namespace.
    // `__x` and `_X` are reserved in every scope; `linux` and `unix` are macros under the GNU
    // default; `_x` is reserved only in the global namespace, where the first component lands.
    for (const char* bad :
         {"std", "class", "int", "EOF", "rp_x", "RP_FOO", "rapidproto", "my.rapidproto", "__x",
          "_Xy", "my.__x", "__LINE__", "linux", "unix", "_x", "_"}) {
        INFO("prefix " << bad);
        CHECK(cli::namespace_prefix_problem(bad).has_value());
        CHECK(parse({"--namespace-prefix", bad, "a.proto"}).exit_code == 2);
    }
    // The member-reserved words (`decode`, `Value`, `Key`, `kNumber`, `kName`) clash only with a
    // generated member, so a prefix may use them. So may `arena` and `override`, which no C++
    // generator escapes.
    for (const char* fine : {"decode", "Value", "Key", "kNumber", "kName", "arena", "override"}) {
        INFO("prefix " << fine);
        CHECK_FALSE(cli::namespace_prefix_problem(fine).has_value());
        CHECK(parse({"--namespace-prefix", fine, "a.proto"}).exit_code == 0);
    }
    // What validation accepts is emitted as typed: an accepted member-reserved word such as
    // `Value` keeps its name.
    CHECK(rapidproto::codegen::effective_ns_prefix("Value") == "Value");
    CHECK(rapidproto::codegen::effective_ns_prefix("my.decode") == "my::decode");
    // The library safety net still escapes what could never compile, for callers that skip the
    // CLI's validation.
    CHECK(rapidproto::codegen::effective_ns_prefix("class") == "class_");
    // An ordinary name, a dotted one, and `_x` after a dot (reserved only at global scope) pass.
    CHECK_FALSE(cli::namespace_prefix_problem("myco").has_value());
    CHECK_FALSE(cli::namespace_prefix_problem("my.decoders").has_value());
    CHECK_FALSE(cli::namespace_prefix_problem("my._x").has_value());
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): a flat list of CHECKs
TEST_CASE("driver: a refused --namespace-prefix says what is wrong with it", "[cli]") {
    const auto text = [](std::string_view prefix) {
        const std::optional<Error> problem = cli::namespace_prefix_problem(prefix);
        REQUIRE(problem.has_value());
        return render_error(*problem, SourceRegistry{});
    };
    // Said as "root namespace", the manual's word, which reads right for the CMake helper's
    // NAMESPACE_PREFIX too.
    CHECK(text("rp:") ==
          "error: root namespace 'rp:' is not valid\n"
          "note: use C++ identifiers joined by dots, such as 'acme.rp'");
    CHECK(text("class") == "error: root namespace 'class' is a C++ keyword");
    // A component of a dotted prefix is named on its own.
    CHECK(text("acme.class") == "error: 'class' in root namespace 'acme.class' is a C++ keyword");
    CHECK(text("my.std") ==
          "error: 'std' in root namespace 'my.std' is the standard library's name");
    CHECK(text("rp_x") == "error: root namespace 'rp_x' uses RapidProto's own 'rp_' prefix");
    CHECK(text("EOF") == "error: root namespace 'EOF' is a macro name");
    CHECK(text("acme.__x") ==
          "error: '__x' in root namespace 'acme.__x' is reserved to the C++ implementation");
    CHECK(text("_x") ==
          "error: root namespace '_x' starts with '_', which only a later component may");
    CHECK(text("rapidproto") == "error: root namespace 'rapidproto' names the RapidProto runtime");
}
