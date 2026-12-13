// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The Rust generator behind a C ABI, which the `rapidproto-build` crate calls in-process when its
// build script compiled the generator natively. It takes the request frame
// (rapidproto/rustgen/frame.hpp) and returns what the wasm command (wasm_entry.cpp) writes to
// stdout or stderr: the frame's output (frame_output), or an error message, which the wasm command
// ends with a newline.

#include <cstddef>
#include <exception>
#include <string>
#include <string_view>

#include "rapidproto/rustgen/frame.hpp"

namespace {

// The status for a failure inside the generator rather than in the schema; the crate reports a
// wasm trap with the same -1.
constexpr int kInternalError = -1;

}  // namespace

extern "C" {

// Receives the output: `context` as the caller passed it, and `len` bytes at `data`, valid only for
// the duration of the call.
using RapidprotoRustgenSink = void (*)(void* context, const char* data, std::size_t len);

// Generates from the `frame_len`-byte frame at `frame` and calls `sink` once, before returning,
// with the output (frame_output) or the error message. Returns 0 on success, a
// rapidproto::rustgen::FrameStatus for a bad frame or schema, -1 for an internal failure (an
// exception, which never crosses this boundary).
int rapidproto_rustgen_run(const char* frame, std::size_t frame_len, RapidprotoRustgenSink sink,
                           void* context) noexcept {
    int status = kInternalError;
    std::string text;
    try {
        const rapidproto::rustgen::FrameResult result =
            rapidproto::rustgen::run_frame(std::string_view(frame, frame_len));
        // The status last: building the output can throw, which must leave it at kInternalError.
        text = rapidproto::rustgen::frame_output(result);
        status = static_cast<int>(result.status);
    } catch (const std::exception& e) {
        text = e.what();
    } catch (...) {
        text = "unknown exception";
    }
    sink(context, text.data(), text.size());
    return status;
}

}  // extern "C"
