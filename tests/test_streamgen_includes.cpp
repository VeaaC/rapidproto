// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The streaming goldens' cross-file include chain. This file includes only the headers of the
// importing schemas, so every imported type below is declared only if those headers include their
// imports' headers. test_streamgen.cpp includes the imported headers directly and can't check that.

#include <catch_amalgamated.hpp>

#include <type_traits>

#include "streamgen_golden/main.rp.stream.hpp"
#include "streamgen_golden/usewkt.rp.stream.hpp"
#include "streamgen_golden/weakmain.rp.stream.hpp"

// A field whose type comes from an imported .proto resolves because the generated header
// #includes the import's header. `main` pulls dep + forward; forward re-exports pub (public
// import). Reaching this body means the whole include chain compiled with the right cross-file
// bindings.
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
