// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Christian Vetter
//
// The Rust generator as a standalone wasm32-wasi command: the request frame
// (rapidproto/rustgen/frame.hpp) on stdin, its output (frame_output: the warnings and the names of
// the sources read, then the generated Rust) on stdout. On an error, stdout stays empty, stderr
// gets the message and a newline, and the exit code is the frame status.
//
// It runs the same frame decode and generate_rust as the native build, so both write the same
// bytes for a frame. check-wasm.sh checks that the committed blob is current, and
// rust/rapidproto-build/tests/goldens.rs checks the blob's output against the goldens.
//
// The host preopens no directory and wires up only stdin, stdout and stderr, so the frame carries
// every source the generator may read.

#include <array>
#include <cstddef>
#include <cstdio>
#include <string>

#include "rapidproto/rustgen/frame.hpp"

namespace {

std::string read_all_stdin() {
    std::string data;
    static constexpr std::size_t kReadChunk = 8192;
    std::array<char, kReadChunk> buffer{};
    std::size_t n = 0;
    while ((n = std::fread(buffer.data(), 1, buffer.size(), stdin)) > 0) {
        data.append(buffer.data(), n);
    }
    return data;
}

}  // namespace

int main() {
    const rapidproto::rustgen::FrameResult result =
        rapidproto::rustgen::run_frame(read_all_stdin());
    const std::string output = rapidproto::rustgen::frame_output(result);
    if (result.status != rapidproto::rustgen::FrameStatus::kOk) {
        std::fwrite(output.data(), 1, output.size(), stderr);
        std::fputc('\n', stderr);
        return static_cast<int>(result.status);
    }
    std::fwrite(output.data(), 1, output.size(), stdout);
    return 0;
}
