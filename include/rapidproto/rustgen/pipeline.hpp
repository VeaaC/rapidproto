// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The Rust generator's steps after analysis: plan the layouts, then write the file. The callers
// are the `[rustgen-golden]` test (tests/test_rustgen.cpp), which pins the committed goldens; the
// request frame (src/rustgen/frame.cpp), which rapidproto-build runs natively or as the wasm blob;
// and the differential test's harness generator (tests/diffgen). Each resolves the decode profile
// and reports errors its own way. Because they share this code, the crate writes the goldens'
// bytes for the same inputs and options; rust/rapidproto-build/tests/goldens.rs checks that.

#include <string>
#include <vector>

#include "rapidproto/arenagen/layout.hpp"
#include "rapidproto/arenagen/modes.hpp"
#include "rapidproto/ast.hpp"
#include "rapidproto/resolve.hpp"
#include "rapidproto/resolver.hpp"
#include "rapidproto/rustgen/generator.hpp"

namespace rapidproto::rustgen {

// Returns the generated Rust for the analyzed `set` under the decode profile `modes` (inactive:
// every field decoded): one file with `common` and the decoders `options` selects, covering every
// file in the set. The layouts are planned with the same options as rapidprotoc's, so the Rust and
// C++ arena decoders make the same layout decisions.
inline std::string generate_rust(const ResolvedFileSet& set, const SymbolTable& symbols,
                                 const arenagen::FieldModes& modes,
                                 const RustOptions& options = {}) {
    arenagen::LayoutOptions layout_options;
    layout_options.modes = &modes;
    const arenagen::LayoutSet layouts = arenagen::plan_layouts(set, symbols, layout_options);
    std::vector<const FileNode*> files;
    files.reserve(set.files.size());
    for (const FileNode& file : set.files) {
        files.push_back(&file);
    }
    return generate_file(files, layouts, modes, options);
}

}  // namespace rapidproto::rustgen
