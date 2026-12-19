# Writes a C++ file that holds a runtime header's text, at build time.
#
# Run as:  cmake -DRUNTIME_HPP=<path> -DRUNTIME_REL=<repo-relative path> -DOUTPUT_CPP=<path>
#                -DEMBED_NS=<ns> -DEMBED_FUNC=<fn> -DEMBED_DECL=<decl-header>
#                -P cmake/embed_runtime.cmake
#
# The output defines <EMBED_NS>::<EMBED_FUNC>(), declared in <EMBED_DECL>, which returns the text;
# rapidprotoc writes it beside its output, so generated headers need nothing else. CMakeLists.txt's
# _rapidproto_embed_runtime() runs this once per runtime header (runtime.hpp, arena_runtime.hpp,
# dump_runtime.hpp) and passes every input. The rule depends on the header and on this script, so
# there's no checked-in copy to keep in sync. Plain CMake, no other tool.

# Every input is required, so a forgotten -D is an error rather than a file in the wrong namespace.
foreach(_required RUNTIME_HPP RUNTIME_REL OUTPUT_CPP EMBED_NS EMBED_FUNC EMBED_DECL)
  if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "embed_runtime.cmake: -D${_required}=... is required (and must be non-empty)")
  endif()
endforeach()

# A runtime header is longer than MSVC lets a single string literal be (error C2026), so the text
# goes in as raw-string chunks in a std::array, joined once at run time. Unlike a hex array, the
# chunks stay readable. The generated file is part of the generator; what rapidprotoc writes is the
# plain header.
file(READ "${RUNTIME_HPP}" _text)
string(LENGTH "${_text}" _total)
if(_total EQUAL 0)
  message(FATAL_ERROR "embed_runtime: ${RUNTIME_HPP} is empty -- refusing to embed a zero-length runtime")
endif()
# The raw-string delimiter must not appear as )RPRT" in the header, or a chunk would end early.
string(FIND "${_text}" ")RPRT\"" _collision)
if(NOT _collision EQUAL -1)
  message(FATAL_ERROR "embed_runtime: raw-string delimiter collision in ${RUNTIME_HPP}")
endif()

# About 8000 bytes per chunk, well under MSVC's cap, each ending at a newline. string(LENGTH),
# string(FIND) and string(SUBSTRING) count bytes, and a newline is one byte, so a break never splits
# a UTF-8 sequence. A chunk runs 8000 bytes plus the rest of the line it ends on, so every line of a
# runtime header must stay far below the cap; the Windows CI job compiles the result. A longer line
# would need splitting on character boundaries, as wellknown/embed_wellknown.py does.
set(_chunk_bytes 8000)
set(_pos 0)
set(_count 0)
set(_elems "")
while(_pos LESS _total)
  math(EXPR _target "${_pos} + ${_chunk_bytes}")
  if(_target GREATER_EQUAL _total)
    set(_end ${_total})
  else()
    math(EXPR _restlen "${_total} - ${_target}")
    string(SUBSTRING "${_text}" ${_target} ${_restlen} _rest)
    string(FIND "${_rest}" "\n" _nl)
    if(_nl EQUAL -1)
      set(_end ${_total})
    else()
      math(EXPR _end "${_target} + ${_nl} + 1")  # include the newline in this chunk
    endif()
  endif()
  math(EXPR _len "${_end} - ${_pos}")
  string(SUBSTRING "${_text}" ${_pos} ${_len} _chunk)
  string(APPEND _elems "    R\"RPRT(${_chunk})RPRT\",\n")
  math(EXPR _count "${_count} + 1")
  set(_pos ${_end})
endwhile()

file(WRITE "${OUTPUT_CPP}"
"// GENERATED at build time from ${RUNTIME_REL} (cmake/embed_runtime.cmake). DO NOT EDIT.
// Carries the runtime header text so the generator can drop a self-contained copy beside its output.

#include \"${EMBED_DECL}\"

#include <array>
#include <string>
#include <string_view>

namespace ${EMBED_NS} {
namespace {

// Raw-string chunks (see embed_runtime.cmake): each is under MSVC's single-literal cap; joined once
// on first use into a static string the returned view spans for the program's lifetime.
constexpr std::array<std::string_view, ${_count}> kChunks = {
${_elems}};

}  // namespace

std::string_view ${EMBED_FUNC}() {
  static const std::string text = [] {
    std::string s;
    for (const std::string_view chunk : kChunks) {
      s += chunk;
    }
    return s;
  }();
  return text;
}

}  // namespace ${EMBED_NS}
")
