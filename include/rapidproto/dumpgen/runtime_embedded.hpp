#pragma once

// The debug-dumper runtime header as text. cmake/embed_runtime.cmake embeds the text of
// include/rapidproto/dump_runtime.hpp in the dumpgen library at build time, so the CLI can write a
// copy to <out-dir>/rapidproto/dump_runtime.hpp. A generated <stem>.rp.dump.hpp includes it, so
// like the other runtime headers it has to resolve from the output directory, without the
// rapidproto sources.

#include <string_view>

namespace rapidproto::dumpgen {

// The exact text of include/rapidproto/dump_runtime.hpp, embedded at build time.
std::string_view dump_runtime_header();

}  // namespace rapidproto::dumpgen
