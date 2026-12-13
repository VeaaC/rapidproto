#pragma once

// The arena runtime header as text. cmake/embed_runtime.cmake embeds the text of
// include/rapidproto/arena_runtime.hpp in the arenagen library at build time, so the CLI can write
// a copy to <out-dir>/rapidproto/arena_runtime.hpp. That header includes rapidproto/runtime.hpp,
// which the CLI writes too, from codegen::runtime_header().

#include <string_view>

namespace rapidproto::arenagen {

// The exact text of include/rapidproto/arena_runtime.hpp, embedded at build time.
std::string_view arena_runtime_header();

}  // namespace rapidproto::arenagen
