# Writes a C file that holds a binary file's bytes, at build time.
#
# Run as:  cmake -DINPUT=<path> -DOUTPUT_C=<path> -DSYMBOL=<identifier> -P cmake/embed_binary.cmake
#
# The output defines `const unsigned char <SYMBOL>[]` and `const unsigned <SYMBOL>_len`, with
# external linkage, and keeps every byte, NULs included. embed_runtime.cmake does the same for text,
# as readable raw strings behind an accessor. Plain CMake, no xxd or Python.
#
# Every input is required, so a forgotten -D is an error rather than a wrongly named symbol.
foreach(_required INPUT OUTPUT_C SYMBOL)
  if(NOT DEFINED ${_required} OR "${${_required}}" STREQUAL "")
    message(FATAL_ERROR "embed_binary.cmake: -D${_required}=... is required (and must be non-empty)")
  endif()
endforeach()

file(READ "${INPUT}" _hex HEX)
string(LENGTH "${_hex}" _hexlen)
math(EXPR _bytes "${_hexlen} / 2")
if(_bytes EQUAL 0)
  message(FATAL_ERROR "embed_binary.cmake: ${INPUT} is empty -- refusing to embed a zero-length array")
endif()
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _array "${_hex}")

get_filename_component(_input_name "${INPUT}" NAME)
file(WRITE "${OUTPUT_C}"
"/* GENERATED at build time from ${_input_name} (cmake/embed_binary.cmake). DO NOT EDIT. */
const unsigned char ${SYMBOL}[] = {${_array}};
const unsigned ${SYMBOL}_len = ${_bytes}u;
")
