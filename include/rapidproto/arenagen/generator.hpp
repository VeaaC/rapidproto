// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The arena generator. It writes `<stem>.rp.hpp`: a class per message, with read-only accessors
// and a static decode() that decodes the whole message into an arena. layout.hpp plans each
// class's storage and its mask of presence bits and bool values. The header includes
// rapidproto/arena_runtime.hpp, the schema's common header and each import's `.rp.hpp`.

#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "rapidproto/arenagen/layout.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/codegen/naming.hpp"

namespace rapidproto {
struct ResolvedFileSet;  // rapidproto/resolver.hpp
struct SymbolTable;      // rapidproto/resolve.hpp
}  // namespace rapidproto

namespace rapidproto::arenagen {

// Identifiers the arena generator derives from field, oneof and map names: the <Oneof> visit-tag
// struct, the <Map>Entry type and the has_unknown_fields() accessor. The shared CppNameTable dedups
// the names it assigns (fields, maps, nested types) against each other but not these derived
// forms, so a nested type named `FooEntry` could collide with map `foo`'s entry type. Each derived
// name is unique in its class scope, with `_` appended on a collision, and keyed by node pointer.
// The debug dumper builds the same table, so it names what the arena header declared.
struct SynthNames {
    std::unordered_map<const OneofNode*, std::string> case_tag;       // <Oneof> visit-tag struct
    std::unordered_map<const MapFieldNode*, std::string> entry_type;  // <Map>Entry
    std::unordered_map<const MessageNode*, std::string> unknown;      // has_unknown_fields()
    // Private storage members, deduped in the same class scope. They are `m_` plus the member's
    // id, so without dedup one could take the class's own name (`message m_x { int32 x = 1; }`)
    // or a sibling's accessor (`int32 foo = 1; int32 m_foo = 2;`); both schemas are protoc-valid.
    // Keyed by FieldNode*/MapFieldNode* for a field's storage, and by OneofNode* for its union.
    std::unordered_map<const void*, std::string> storage;
    std::unordered_map<const OneofNode*, std::string> case_member;  // m_rp_<oneof>_case
    std::unordered_map<std::string, std::string> mask;              // message fqn -> m_rp_mask
};

// Builds the SynthNames for every message in `file`, deduped against the names in `names`.
// `layouts` says which members each class stores. The arena header and the debug dumper both
// build the table this way, so they agree.
SynthNames build_synth_names(const codegen::CppNameTable& names, const LayoutSet& layouts,
                             const FileNode& file);

// Writes the header for `file`. Build `names` (build_cpp_names) and `layouts` (plan_layouts) once
// for the whole resolved set and share them across its files; every referenced type resolves
// through them, so no symbol table is needed. `modes` is the resolved decode profile the layouts
// were planned under, or null. An active profile is named in the banner, and the classes go into
// `inline namespace rp_modes_<id>`, so code built under different profiles holds distinct types.
// Passing one between such code usually fails to link, but some mix-ups get past the linker
// (docs/profiles.md).
std::string generate_header(const FileNode& file, const codegen::CppNameTable& names,
                            const LayoutSet& layouts, const FieldModes* modes = nullptr);

// Builds the name table and layouts for `set` and writes `file`'s header. `symbols` is analyze()'s
// table. `namespace_prefix` is the root namespace (`prefix::arena::a::b`), as rapidprotoc's
// `--namespace-prefix` sets it for both decoders. Empty means the default, `rp`, not "no prefix":
// codegen::effective_ns_prefix substitutes it, so a caller that leaves it out can't emit names
// without a root. To write a whole set, build names and layouts once and call the overload above
// per file.
std::string generate_header(const FileNode& file, const ResolvedFileSet& set,
                            const SymbolTable& symbols, const std::string& namespace_prefix = {});

// Two sibling messages in `file`, at any depth, that each need the other defined first in the arena
// header, or nullopt. No order of them compiles, so rapidprotoc refuses the schema.
std::optional<std::pair<const MessageNode*, const MessageNode*>> find_order_cycle(
    const FileNode& file, const LayoutSet& layouts);

}  // namespace rapidproto::arenagen
