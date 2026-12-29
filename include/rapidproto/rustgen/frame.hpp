// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The request frame the `rapidproto-build` crate sends the Rust generator (the entries, the sources
// it can offer and the options), and the output it gets back. The crate runs the generator
// in-process (src/rustgen/native_entry.cpp, compiled by its build script) or as the embedded wasm
// command (src/rustgen/wasm_entry.cpp). Both decode the frame with the code here, so they produce
// the same bytes and the same errors.
//
// Frame (every count and length a little-endian u32, every body raw bytes):
//   "RPWF7\n"                                     magic
//   u32 n_entries   { u32 len, bytes }*n_entries  entry names (the import-closure roots)
//   u32 n_files     { u32 len, name,              every source the host could offer, a superset
//                     u32 len, body }*n_files      of the closure the resolver reads
//   u32 n_profiles  { u32 len, name,              decode profiles as `.modes` text; errors refer
//                     u32 len, text }*n_profiles   to a profile by its name
//   u32 n_lines     { u32 len, directive,         profile lines given on their own: "drop",
//                     u32 len, name }*n_lines      "raw" or "unknown-fields", and the name
//   u8  unknown_all                               1 => `has_unknown_fields()` on every message
//   u8  arena                                     1 => emit the arena decoder (`arena` tree)
//   u8  stream                                    1 => emit the streaming decoder (`stream` tree)
//   u8  serde                                     1 => implement `serde::Serialize`
//   u32 len, module_path                          `crate` or `crate::<path>`, the including module
// Any nonzero flag byte counts as 1. The crate's `Config` passes the options through unchecked;
// check_options in frame.cpp validates them: at least one entry, arena or stream set, a decode
// profile only with arena set, known directives and a well-formed module path.
//
// Output (frame_output): on kOk, two sections, each a little-endian u32 length and that many bytes,
// then the generated Rust. The first holds the warnings, each a rendered diagnostic line, and the
// second the names of the request's sources the resolver read, one per line: the entries and their
// imports, except an import that only the embedded well-known types have. On a failure the output
// is the rendered error, with any `note:` lines.

#include <cstdint>
#include <string>
#include <string_view>

namespace rapidproto::rustgen {

// One status per failure stage, so a host can tell a malformed frame from a bad schema without
// parsing the message. The wasm command exits with these, and rapidproto_rustgen_run returns them.
enum class FrameStatus : std::uint8_t {
    kOk = 0,
    kBadFrame = 2,      // not a well-formed RPWF7 frame, or its options are invalid
    kResolveError = 3,  // an entry/import was missing or the schema failed to parse/analyze
    kModesError = 4,    // a decode profile was malformed or named something that does not exist
};

struct FrameResult {
    FrameStatus status = FrameStatus::kOk;
    std::string text;          // the generated Rust on kOk, else the rendered error
    std::string warnings;      // on kOk, the rendered warnings, one line each
    std::string sources_read;  // on kOk, the names of the sources the resolver read, one line each
};

// Decode one frame and generate. Never exits or throws for a bad frame or schema: the failure comes
// back as a status and a message.
FrameResult run_frame(std::string_view frame);

// What the generator hands the host for `result` (see "Output" above).
std::string frame_output(const FrameResult& result);

}  // namespace rapidproto::rustgen
