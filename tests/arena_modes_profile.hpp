#pragma once

// Test support: the decode profile for tests/corpus/arena_modes.proto, shared by the layout dump
// golden (test_arena_layout.cpp), the arena and dumper header goldens (test_arenagen.cpp,
// test_dumpgen.cpp) and the Rust golden (test_rustgen.cpp).
//
// It must stay in lockstep with tests/corpus/arena_modes.modes, the same selection in the CLI's
// format: regen_arenagen_goldens.sh and regen_dumpgen_goldens.sh generate their goldens through the
// .modes file, test_arenagen.cpp and test_dumpgen.cpp generate them again through this header, and
// the golden comparison fails if the two disagree.

#include <initializer_list>
#include <utility>

#include "catch_amalgamated.hpp"
#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"

namespace rapidproto::test {

// The profile's selection without its `name`; test_rustgen.cpp's Rust golden uses it unnamed.
inline arenagen::FieldModesSpec arena_modes_spec() {
    arenagen::FieldModesSpec spec;
    for (const auto& [mode, name] :
         std::initializer_list<std::pair<arenagen::FieldMode, const char*>>{
             {arenagen::FieldMode::Drop, "fm.Holder.debug"},
             {arenagen::FieldMode::Drop, "fm.Holder.extra"},
             {arenagen::FieldMode::Drop, "fm.Holder.old_ids"},
             {arenagen::FieldMode::Raw, "fm.Blob"},  // covers blob/blobs/req_blob; skips the map
             {arenagen::FieldMode::Raw, "fm.Holder.grp"}}) {
        spec.entries.push_back({mode, name, {}});
    }
    return spec;
}

inline arenagen::FieldModes arena_modes_profile(const ResolvedFileSet& set,
                                                const SymbolTable& symbols) {
    arenagen::FieldModesSpec spec = arena_modes_spec();
    spec.profile_name = "lean";
    auto resolved = arenagen::resolve_field_modes(spec, set, symbols);
    REQUIRE(resolved.is_ok());
    return std::move(resolved).value();
}

}  // namespace rapidproto::test
