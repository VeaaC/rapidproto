// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The streaming goldens' cross-file include chain. This file includes only the importing schemas'
// headers, so an imported type below is declared only if those headers include their imports'
// headers. test_streamgen.cpp includes the imported headers directly, so it can't check that.

#include <catch_amalgamated.hpp>

#include <type_traits>

#include "streamgen_golden/main.rp.stream.hpp"
#include "streamgen_golden/usewkt.rp.stream.hpp"
#include "streamgen_golden/weakmain.rp.stream.hpp"

// A field typed from an imported .proto resolves through the import's header, which the generated
// header #includes: `main` pulls in dep and forward, and forward re-exports pub (a public import).
// The static_asserts also pin each cross-file binding.
TEST_CASE("streamgen: cross-file type references resolve through emitted includes", "[streamgen]") {
    // The imported types are reached only through the included headers' own includes, the chain
    // this test checks.
    // NOLINTBEGIN(misc-include-cleaner)
    static_assert(std::is_same_v<rp::stream::main::Main::d::Value,
                                 ::rp::stream::dep::Dep>);  // standard import
    static_assert(std::is_same_v<rp::stream::main::Main::e::Value,
                                 ::rp::stream::dep::DepEnum>);  // imported enum
    static_assert(
        std::is_same_v<rp::stream::main::Main::f::Value, ::rp::stream::fwd::Fwd>);  // forward.proto
    static_assert(std::is_same_v<rp::stream::main::Main::p::Value,
                                 ::rp::stream::pub::Pub>);  // public re-export
    static_assert(std::is_same_v<rp::stream::wm::WMain::d::Value,
                                 ::rp::stream::wd::WDep>);  // weak import, type still usable
    static_assert(std::is_same_v<rp::stream::uw::Event::at::Value,
                                 ::rp::stream::google::protobuf::Timestamp>);  // WKT
    static_assert(std::is_same_v<rp::stream::uw::Event::took::Value,
                                 ::rp::stream::google::protobuf::Duration>);
    // NOLINTEND(misc-include-cleaner)
    SUCCEED("cross-file include chain compiled");
}
