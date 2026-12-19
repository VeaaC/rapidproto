# A project that uses RapidProto through rapidproto_generate(). It generates decoders for a schema
# that imports another, then again under a decode profile, and builds a program against each that
# CTest runs to decode a message.
#
# Configured on its own, it finds an installed RapidProto; point CMAKE_PREFIX_PATH at the install
# prefix. RapidProto's own build also adds it when its tests are on, and there it uses the
# generator built alongside, as a project that fetches RapidProto with FetchContent does.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  # From 3.21 on, every CMake generator regenerates the headers when an imported schema changes.
  cmake_minimum_required(VERSION 3.21)
  project(rapidproto_consumer_example CXX)
  enable_testing()
  find_package(rapidproto REQUIRED)
endif()

# One call turns the schema into a header-only target. GENERATOR both writes the arena and the
# streaming decoder, which share the enums in the common header. message.proto imports types.proto,
# whose headers are generated too and regenerated after an edit to it.
rapidproto_generate(rapidproto_example_schema
  GENERATOR both
  PROTOS ${CMAKE_CURRENT_SOURCE_DIR}/proto/message.proto
  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto)

add_executable(rapidproto_example_consumer main.cpp)
target_compile_features(rapidproto_example_consumer PRIVATE cxx_std_17)
# Linking the schema target generates the headers before main.cpp compiles and puts their directory
# on the include path. With the runtime in that directory too, the program needs no other RapidProto
# target.
target_link_libraries(rapidproto_example_consumer PRIVATE rapidproto_example_schema)

add_test(NAME rapidproto_example_decode COMMAND rapidproto_example_consumer)

# The same schema under the decode profile in lean.modes, which drops `sides` and keeps `origin`
# raw. The profiled copy needs a target and output directory of its own, because generated headers
# have the same names under every profile. Its types live in an inline `rp_modes_lean_<hash>`
# namespace; don't pass them to code built without the profile (docs/profiles.md says why).
rapidproto_generate(rapidproto_example_schema_lean
  PROTOS ${CMAKE_CURRENT_SOURCE_DIR}/proto/message.proto
  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto
  FIELD_MODES ${CMAKE_CURRENT_SOURCE_DIR}/lean.modes)

add_executable(rapidproto_example_lean lean_main.cpp)
target_compile_features(rapidproto_example_lean PRIVATE cxx_std_17)
target_link_libraries(rapidproto_example_lean PRIVATE rapidproto_example_schema_lean)

add_test(NAME rapidproto_example_lean_decode COMMAND rapidproto_example_lean)
