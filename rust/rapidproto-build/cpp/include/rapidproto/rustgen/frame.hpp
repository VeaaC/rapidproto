// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
#pragma once

// The Rust generator's request frame: how the `rapidproto-build` crate hands it a schema -- the
// sources it can offer, the entries, the options -- and gets the generated Rust back. The crate runs
// the generator either in-process (src/rustgen/native_entry.cpp, compiled by its build script) or as
// the embedded wasm command (src/rustgen/wasm_entry.cpp); both decode the frame here, so the two
// produce the same bytes and the same errors.
//
// Frame (all lengths little-endian u32; bodies are raw bytes, so a proto's newlines/quotes need no
// escaping):
//   "RPWF6\n"                                     magic
//   u32 n_entries   { u32 len, bytes }*n_entries  entry names (the import-closure roots)
//   u32 n_files     { u32 len, name,              every source the host could offer (a superset);
//                     u32 len, body }*n_files      the resolver pulls exactly the closure it needs
//   u32 n_profiles  { u32 len, name,              decode profiles, `.modes` texts; the name is what
//                     u32 len, text }*n_profiles   their errors call them
//   u32 n_flags     { u32 len, flag,              single profile entries from flags: "--drop",
//                     u32 len, name }*n_flags      "--raw" or "--unknown", and the name
//   u8  unknown_all                               1 => reserve the unknown-fields bit on every message
//   u8  arena                                     1 => emit the random-access `arena` decoder model
//   u8  stream                                    1 => emit the `stream` visitor decoder model
//   u8  serde                                     1 => implement `serde::Serialize`
//   u32 len, module_path                          where the file is included: `crate` or `crate::<path>`
// At least one of arena/stream must be set. This is the one place the options are validated.
//
// Output (frame_output): on kOk, a little-endian u32 length and that many bytes of warnings, each a
// rendered diagnostic line, then the generated Rust; otherwise the rendered error, with any `note:`
// lines.

#include <cstdint>
#include <string>
#include <string_view>

namespace rapidproto::rustgen {

// Distinct per failure stage, so a host can tell a malformed frame from a bad schema without parsing
// the message. The wasm command exits with these.
enum class FrameStatus : std::uint8_t {
    kOk = 0,
    kBadFrame = 2,      // not a well-formed RPWF6 frame
    kResolveError = 3,  // an entry/import was missing or the schema failed to parse/analyze
    kModesError = 4,    // the `.modes` profile was malformed or named something that does not exist
};

struct FrameResult {
    FrameStatus status = FrameStatus::kOk;
    std::string text;      // the generated Rust on kOk, else the rendered error
    std::string warnings;  // on kOk, the rendered warnings, one line each
};

// Decode one frame and generate. Never exits or throws for a bad frame or schema: the failure comes
// back as a status and a message.
FrameResult run_frame(std::string_view frame);

// What the generator hands the host for `result` (see "Output" above).
std::string frame_output(const FrameResult& result);

}  // namespace rapidproto::rustgen
