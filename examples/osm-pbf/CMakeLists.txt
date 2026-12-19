# Decodes OpenStreetMap PBF files with both decoders, one program each, so you can read one
# decoder's code at a time:
#   osmstat-arena   decodes each PrimitiveBlock into a message and walks its arrays
#   osmstat-stream  walks each block with handlers and builds no message
# Both print the same statistics for the same file; timing goes to stderr. Like
# examples/consumer, it builds inside RapidProto's build or on its own against an installed
# RapidProto. PBF blobs are zlib-compressed, so the example needs zlib, which RapidProto itself
# doesn't; without zlib the example is skipped.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  # 3.21, so that every CMake generator regenerates the headers after an imported schema changes.
  cmake_minimum_required(VERSION 3.21)
  project(rapidproto_osm_pbf_example CXX)
  enable_testing()
  find_package(rapidproto REQUIRED)
endif()

find_package(ZLIB)
if(NOT ZLIB_FOUND)
  message(STATUS "rapidproto: zlib not found, skipping the osm-pbf example")
  return()
endif()

# fileformat.proto and osmformat.proto don't import each other, but each program includes both,
# and a source file can't include generated headers from two output directories
# (docs/integration.md#the-output-directory). So one call generates both.
rapidproto_generate(rapidproto_osmpbf_schema
  GENERATOR both
  PROTOS ${CMAKE_CURRENT_SOURCE_DIR}/proto/fileformat.proto
         ${CMAKE_CURRENT_SOURCE_DIR}/proto/osmformat.proto
  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto)

foreach(model arena stream)
  add_executable(osmstat-${model} osmstat_${model}.cpp)
  target_compile_features(osmstat-${model} PRIVATE cxx_std_17)
  target_link_libraries(osmstat-${model} PRIVATE rapidproto_osmpbf_schema ZLIB::ZLIB)
endforeach()

# testdata/check_fixture.py checks that the committed fixture matches its generator, that both
# programs print the expected statistics for it, and that both fail on a truncated copy.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME rapidproto_osmstat_fixture
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/testdata/check_fixture.py
            ${CMAKE_CURRENT_SOURCE_DIR}/testdata/mini.osm.pbf
            $<TARGET_FILE:osmstat-arena> $<TARGET_FILE:osmstat-stream>)
else()
  message(STATUS "rapidproto: python3 not found, skipping the osmstat fixture test")
endif()
