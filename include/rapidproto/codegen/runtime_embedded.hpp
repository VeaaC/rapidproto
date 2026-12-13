#pragma once

// The runtime header's text, embedded at build time. cmake/embed_runtime.cmake writes
// include/rapidproto/runtime.hpp into a generated source file as raw-string chunks joined at run
// time, so the CLI can write a self-contained copy to <out-dir>/rapidproto/runtime.hpp.

#include <string_view>

namespace rapidproto::codegen {

// The text of include/rapidproto/runtime.hpp as it was at build time, byte for byte.
std::string_view runtime_header();

}  // namespace rapidproto::codegen
