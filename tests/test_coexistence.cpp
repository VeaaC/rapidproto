// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The one test file that includes both decoders' headers for the same schemas.
//
// A collision between the two models' names, such as a message named `stream` or a package
// `sib.stream.logging.v1` beside `sib`, shows up only with both headers in one translation unit.
// Every other test file includes one model's goldens, so the includes below are the test. The
// assertions add what a compile can't show: the two models' types are distinct, and an enum is
// one type in both.

#include <catch_amalgamated.hpp>

#include "golden_file.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "rapidproto/arenagen/generator.hpp"
#include "rapidproto/codegen/emit.hpp"
#include "rapidproto/codegen/naming.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/streamgen/generator.hpp"

// One golden directory written by one rapidprotoc run with both decoders, as a user would
// generate them: the only goldens whose common header both models share (see the coexistence
// step of tests/regen_goldens.sh).
#include "coexist_golden/nestenum.rp.hpp"
#include "coexist_golden/nestenum.rp.stream.hpp"
#include "coexist_golden/pkgalias.rp.hpp"
#include "coexist_golden/pkgalias.rp.stream.hpp"
#include "coexist_golden/pkgaliasdep.rp.hpp"
#include "coexist_golden/pkgaliasdep.rp.stream.hpp"
#include "coexist_golden/rootenum.rp.hpp"
#include "coexist_golden/rootenum.rp.stream.hpp"
#include "coexist_golden/rootnames.rp.hpp"
#include "coexist_golden/rootnames.rp.stream.hpp"
#include "coexist_golden/sibparent.rp.hpp"
#include "coexist_golden/sibparent.rp.stream.hpp"
#include "coexist_golden/sibpkg.rp.hpp"
#include "coexist_golden/sibpkg.rp.stream.hpp"

TEST_CASE("coexistence: types named after the model roots", "[coexistence]") {
    // Messages named `stream`, `arena` and `common` with both models in scope: they compile beside
    // the model roots of the same names, and each model's class is its own type.
    static_assert(!std::is_same_v<rp::arena::rn::stream, rp::stream::rn::stream>);
    static_assert(!std::is_same_v<rp::arena::rn::arena, rp::stream::rn::arena>);
    static_assert(!std::is_same_v<rp::arena::rn::common, rp::stream::rn::common>);
    // ...and a top-level enum of that name is one type, reached the same way through either model.
    static_assert(std::is_same_v<rp::arena::re::stream, rp::stream::re::stream>);
    static_assert(std::is_same_v<rp::arena::re::arena, rp::common::re::arena>);
    // An enum named after the shared root itself: rp::common::re::common.
    static_assert(std::is_same_v<rp::arena::re::common, rp::common::re::common>);
    // A top-level enum named `rp`, the default prefix itself.
    static_assert(std::is_same_v<rp::arena::rn::rp, rp::common::rn::rp>);
    CHECK(true);  // the compile is the assertion
}

TEST_CASE("coexistence: a NESTED enum is one type across both models", "[coexistence]") {
    // The common header's mirror makes a nested enum one type in both models, so a value read
    // from one decoder can be compared with, or passed to code expecting, the other's.
    static_assert(std::is_same_v<rp::arena::ne::Outer::Kind, rp::stream::ne::Outer::Kind>);
    static_assert(std::is_same_v<rp::arena::ne::Outer::Kind, rp::common::ne::Outer::Kind>);
    // ...at depth, through the mirror's nested namespaces.
    static_assert(
        std::is_same_v<rp::arena::ne::Outer::Inner::Deep, rp::stream::ne::Outer::Inner::Deep>);
    static_assert(
        std::is_same_v<rp::arena::ne::Outer::Inner::Deep, rp::common::ne::Outer::Inner::Deep>);
    // Enumerators reach through the alias, which a bare type-identity check wouldn't show.
    CHECK(static_cast<int>(rp::stream::ne::Outer::Kind::B) == 1);
}

TEST_CASE("coexistence: a package whose own name contains a model root", "[coexistence]") {
    // `sib` and `sib.stream.logging.v1` keep distinct namespaces in both models; the sub-package
    // doesn't land on the parent's streaming types.
    static_assert(!std::is_same_v<rp::arena::sib::logging, rp::stream::sib::logging>);
    static_assert(std::is_class_v<rp::arena::sib::stream::logging::v1::Entry>);
    static_assert(std::is_class_v<rp::stream::sib::stream::logging::v1::Entry>);
    CHECK(true);
}

TEST_CASE("coexistence: a type and a sibling package with one sanitized id", "[coexistence]") {
    // `message linux_` beside `package pa.linux`, which sanitizes to `linux_`. The package keeps
    // the id, since its namespace must agree across every file that names it, and the message
    // becomes `linux__` in every root.
    static_assert(std::is_class_v<rp::arena::pa::linux__>);
    static_assert(std::is_class_v<rp::arena::pa::linux_::Sub>);
    // The two `E`s are distinct types in distinct scopes...
    static_assert(!std::is_same_v<rp::common::pa::linux_::E, rp::common::pa::linux__::E>);
    // ...and each model's spelling aliases the right one.
    static_assert(std::is_same_v<rp::arena::pa::linux__::E, rp::common::pa::linux__::E>);
    static_assert(std::is_same_v<rp::stream::pa::linux_::E, rp::common::pa::linux_::E>);
    CHECK(static_cast<int>(rp::arena::pa::linux__::E::E0) == 0);
}

namespace {

using rapidproto::test::compare_golden;

// Regenerates one fixture through the library and compares it byte for byte with the checked-in
// golden. The includes above show that these headers compile together; this shows they are what
// the generator writes today.
void check_pair(const std::string& stem) {
    using namespace rapidproto;
    ResolverConfig config;
    config.include_paths = {std::string(RAPIDPROTO_CORPUS_DIR) + "/nsedge"};
    auto resolved =
        resolve(std::string(RAPIDPROTO_CORPUS_DIR) + "/nsedge/" + stem + ".proto", config);
    REQUIRE(resolved.is_ok());
    ResolvedFileSet set = std::move(resolved).value();
    auto analyzed = analyze(set);
    REQUIRE(analyzed.is_ok());
    const SymbolTable symbols = std::move(analyzed).value();
    const std::string dir = std::string(RAPIDPROTO_COEXIST_GOLDEN_DIR) + "/" + stem;
    // compare_golden rather than check_golden: rapidprotoc writes these goldens
    // (tests/regen_goldens.sh), so this compares the library's output with the CLI's. An in-test
    // regen would have the library agree with itself.
    INFO("coexistence golden " << stem << " -- run tests/regen_goldens.sh [4/6]");
    compare_golden(dir + ".rp.hpp", stem + " arena header",
                   arenagen::generate_header(set.files.back(), set, symbols));
    compare_golden(dir + ".rp.stream.hpp", stem + " stream header",
                   streamgen::generate_header(set.files.back(), set.files));
    // The common header too: it holds the enum mirror these fixtures pin.
    const codegen::CppNameTable names =
        codegen::build_cpp_names(set.files.back(), set.files, codegen::effective_ns_prefix({}),
                                 std::string(codegen::kArenaRoot));
    compare_golden(dir + ".rp.common.hpp", stem + " common header",
                   codegen::emit_common_header(set.files.back(), names));
}

}  // namespace

TEST_CASE("coexistence: the goldens this TU compiles are the ones the generator emits",
          "[coexistence]") {
    // The stems come from the golden directory, so a fixture added there can't be compiled
    // without being compared. The #include list above is kept by hand, since an include can't be
    // globbed; tests/check_fixture_coverage.sh checks it.
    std::vector<std::string> stems;
    constexpr std::string_view kArenaExt = ".rp.hpp";
    for (const auto& entry :
         std::filesystem::directory_iterator(std::string(RAPIDPROTO_COEXIST_GOLDEN_DIR))) {
        const std::string name = entry.path().filename().string();
        // Exact-suffix test: ".rp.stream.hpp" / ".rp.common.hpp" do not end in ".rp.hpp".
        if (name.size() > kArenaExt.size() &&
            name.compare(name.size() - kArenaExt.size(), kArenaExt.size(), kArenaExt) == 0) {
            stems.push_back(name.substr(0, name.size() - kArenaExt.size()));
        }
    }
    std::sort(stems.begin(), stems.end());
    // An empty or moved golden directory must fail as a broken walk, not pass as a small set.
    REQUIRE(stems.size() >= 7);
    for (const std::string& stem : stems) {
        check_pair(stem);
    }
}
