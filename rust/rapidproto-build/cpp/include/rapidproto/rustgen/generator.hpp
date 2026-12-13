// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter

#pragma once

// The Rust generator: writes Rust decoders for the analyzed schema. The generated code depends only
// on the `rapidproto` crate, and reaches serde through `::rapidproto::serde`.
//
// One invocation writes one module tree for the whole import closure, where the C++ generators
// write a header per .proto: a `common` tree with the enums, then the selected `arena` and `stream`
// trees, so a reference across files or packages resolves within the file. Callers pass the files
// to emit together, the resolved set, as a vector of pointers.

#include <string>
#include <utility>
#include <vector>

#include "rapidproto/arenagen/layout.hpp"  // LayoutSet: the layout planner's output
#include "rapidproto/arenagen/modes.hpp"   // FieldModes: the resolved decode profile
#include "rapidproto/ast.hpp"

namespace rapidproto::rustgen {

// The decode profile: which fields are dropped or kept raw and which messages track unknown
// fields, as arenagen's resolver returns it. A default-constructed (inactive) value decodes every
// field.
using arenagen::FieldModes;

// The layout plan from arenagen's planner (`arenagen::plan_layouts`), which the Rust generator
// shares with the C++ arena generator so that both decoders make the same storage and inlining
// decisions. The Rust generator reads three of them: which singular sub-messages are stored by
// value (fixed-size and at most the cutoff) and which behind an arena pointer, the mask that holds
// the presence bits and the bool values, and the flatten-budget mark, which becomes
// `#[inline(never)]`. It ignores the byte offsets and sizes. It leaves the planner's unknown bit,
// which comes last, out of its mask, since a Rust message keeps an `rp_unknown` field instead.
// `layouts` must come from plan_layouts over the set that holds `files`, with the same decode
// profile, since the emitters read the layout of every message; `generate_rust` (pipeline.hpp) does
// this.
using arenagen::LayoutSet;

// Returns the `pub mod common` item for `files`: for each enum, top-level or nested, an open-enum
// `i32` newtype and a classify enum, in one `pub mod` per package component. Both decoders use
// these types, so the output is the same whichever decoders are generated. Files of one package
// share a module; nested enums go in a per-message submodule. `serde` also implements
// `serde::Serialize` for each enum. A package with no enum in it or below it gets no module, and
// `files` with no enum give an empty string.
std::string generate_common(const std::vector<const FileNode*>& files, bool serde = false);

// Returns the `pub mod arena` item for `files`: the arena decoder's message structs, in one
// `pub mod` per package component, with each message's oneof enums and nested messages in a
// submodule of its own. `modes` is the decode profile; the default decodes every field. Enum-typed
// fields refer to the `common` tree. `serde` also implements `serde::Serialize` for each message.
// `module_path` is where the file is included (see RustOptions). A package with no message in it
// or below it gets no module, and `files` with no message give an empty string. The same holds for
// `generate_stream`.
std::string generate_arena(const std::vector<const FileNode*>& files, const LayoutSet& layouts,
                           const FieldModes& modes = {}, bool serde = false,
                           const std::string& module_path = "crate");

// Returns the `rp_rt` re-export and the `pub mod stream` item for `files`, in the same package
// modules as `arena`, with a message's nested messages in its submodule. Each message gets:
//   - a stream struct `<Msg><'a>`, used as `Msg::new(bytes)?.decode(visitor)`, whose `decode` arm
//     for a field checks `V::WANT_<field>`, so an unselected field compiles to a skip;
//   - a `<Msg>Visitor<'a>` trait with a `const WANT_<field>: bool = false` and a default
//     `on_<field>(&mut self, V) -> Result<Flow, DecodeError>` per field, plus `WANT_UNKNOWN` and
//     `on_unknown`;
//   - a `<msg>_stream!` macro, called as `{ field => closure, .. }`, or as `(state; { .. })` with
//     handlers that share `state`.
//
// A handler gets a scalar as a Rust primitive, a string as `ProtoStr`, bytes as `ProtoBytes`, an
// enum as its `common` newtype, a message or group as its stream struct (call its `decode`), one
// element of a repeated field per call, and one map entry per call as a `(key, value)` pair, the
// value by the same rules. An `Err` or `Flow::Stop` from a handler ends `decode`, which returns it.
// A decode profile changes only the arena decoder, so this takes none.
//
// Each macro expands in the caller's crate and names everything by a path from `$crate` through
// `module_path`, the runtime through a `#[doc(hidden)] rp_rt` re-export beside the `stream` tree,
// so it needs nothing in scope and works from another crate. It is a hidden `#[macro_export]
// __rp_<path>_<fqn>`, re-exported at its module path under its own name. `arena` says whether the
// file also has the arena tree, which the docs then point to.
std::string generate_stream(const std::vector<const FileNode*>& files,
                            const std::string& module_path = "crate", bool arena = true);

// What `generate_file` emits besides `common`, which both decoders refer to. The default is the
// arena decoder alone. At least one decoder must be selected; the caller checks that.
struct RustOptions {
    bool arena = true;
    bool stream = false;
    // The module the user includes the file in: `crate` or `crate::<path>`, validated by the
    // caller. Every generated path starts here.
    std::string module_path = "crate";
    // Implement `serde::Serialize` for the enums and arena messages. The output then needs the
    // runtime's `serde` feature.
    bool serde = false;
};

// Returns the whole generated `.rs` file for `files`, every item a sibling in the module that
// includes it: the `@generated` banner, with the profile's id and lines when `modes` is active; a
// private `rp_check` module that fails to compile unless the runtime accepts the code's version
// number and the file is included at `options.module_path`; the `common` tree; and the selected
// `arena` and `stream` trees, the latter with the `rp_rt` re-export its macros use. `modes` is the
// decode profile; the default decodes every field. rapidproto-build (through frame.cpp), the golden
// test and the differential test all take the file from here.
std::string generate_file(const std::vector<const FileNode*>& files, const LayoutSet& layouts,
                          const FieldModes& modes = {}, const RustOptions& options = {});

// Each message in `files` as its FQN (`.pkg.Msg`) paired with its arena type path, such as
// `crate::schema::arena::pkg::Msg`, in no particular order. The differential test's harness
// generator (tests/diffgen) uses it to decode a message named by its FQN at run time. Naming
// doesn't depend on the layouts or the decode profile, so this takes neither.
std::vector<std::pair<std::string, std::string>> arena_type_paths(
    const std::vector<const FileNode*>& files, const std::string& module_path);

}  // namespace rapidproto::rustgen
