cmake_minimum_required(VERSION 3.16)
project(rapidproto VERSION 0.5.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)

# A project that adds RapidProto with add_subdirectory() or FetchContent gets the libraries and
# both executables, without tests, -Werror or install rules, unless it turns them on. A new
# compiler's warnings must not break that project's build.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_rp_top_level ON)
else()
  set(_rp_top_level OFF)
endif()
option(RAPIDPROTO_BUILD_TESTS "Build the test suite" ${_rp_top_level})
option(RAPIDPROTO_WERROR "Treat warnings as errors for our own targets" ${_rp_top_level})
option(RAPIDPROTO_INSTALL "Register install/export rules" ${_rp_top_level})
# A subproject builds with the parent's build type, even when the parent sets none.
if(_rp_top_level AND NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()
# ASan and UBSan, with gcc or clang, on the targets that link rapidproto_strict (vendored Catch2
# doesn't). -fno-sanitize-recover=all makes a finding abort the test run.
option(RAPIDPROTO_SANITIZE "Build our targets with AddressSanitizer + UBSan" OFF)
# clang's source-based coverage on the same targets; gcc rejects the flags. The deep tier of
# check.sh builds with it and runs llvm-cov.
option(RAPIDPROTO_COVERAGE "Build our targets with clang source-based coverage" OFF)

# The executables built here get the 8 MB stack of Linux and macOS rather than Windows' 1 MB. The
# depth limits (kMaxParseDepth in the parser, kMaxDecodeDepth and kMaxGroupDepth in the runtime)
# make a deeply nested input fail with an error, but in an MSVC Debug build even recursion within
# them overflows 1 MB. CMAKE_EXE_LINKER_FLAGS doesn't reach static libraries.
if(MSVC)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /STACK:8388608")
endif()

# Strict warnings. The libraries, the executables and the tests link rapidproto_strict; vendored
# code, the benchmarks and the examples don't.
add_library(rapidproto_strict INTERFACE)

set(_rp_warnings_common
  -Wall -Wextra -Wpedantic
  -Wshadow
  -Wconversion -Wsign-conversion
  -Wcast-qual -Wold-style-cast
  -Wdouble-promotion -Wfloat-equal
  -Wformat=2 -Wundef
  -Wimplicit-fallthrough
  -Wextra-semi
  -Wnon-virtual-dtor -Woverloaded-virtual)
# No -Wnull-dereference. gcc warns only with optimization, so the Debug gate never sees it, and at
# -O3 gcc 13 and 14 (not clang) report false positives on correct code, which would fail a -Werror
# Release build. The deep tier's ASan and UBSan catch null dereferences.
set(_rp_warnings_gcc
  -Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wuseless-cast)

# MSVC spells its flags differently and has its own, smaller warning set, so it gets none of the -W
# flags above. /permissive- is its closest match to their strictness, and /utf-8 reads the sources
# as UTF-8. NOMINMAX keeps <windows.h> from defining min and max macros; _CRT_SECURE_NO_WARNINGS
# silences the CRT's deprecation warnings on C functions such as fopen and getenv.
set(_rp_warnings_msvc /W4 /permissive- /EHsc /utf-8)
target_compile_options(rapidproto_strict INTERFACE
  $<$<CXX_COMPILER_ID:GNU>:${_rp_warnings_common};${_rp_warnings_gcc}>
  $<$<CXX_COMPILER_ID:Clang,AppleClang>:${_rp_warnings_common}>
  $<$<CXX_COMPILER_ID:MSVC>:${_rp_warnings_msvc}>
  $<$<AND:$<BOOL:${RAPIDPROTO_WERROR}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-Werror>
  $<$<AND:$<BOOL:${RAPIDPROTO_WERROR}>,$<CXX_COMPILER_ID:MSVC>>:/WX>
  # RAPIDPROTO_SANITIZE and RAPIDPROTO_COVERAGE apply to gcc and clang; developer builds don't
  # support MSVC.
  $<$<AND:$<BOOL:${RAPIDPROTO_SANITIZE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined;-fno-sanitize-recover=all;-fno-omit-frame-pointer;-g>
  $<$<AND:$<BOOL:${RAPIDPROTO_COVERAGE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fprofile-instr-generate;-fcoverage-mapping>)
target_compile_definitions(rapidproto_strict INTERFACE
  $<$<CXX_COMPILER_ID:MSVC>:NOMINMAX;_CRT_SECURE_NO_WARNINGS>)
target_link_options(rapidproto_strict INTERFACE
  $<$<AND:$<BOOL:${RAPIDPROTO_SANITIZE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined>
  $<$<AND:$<BOOL:${RAPIDPROTO_COVERAGE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fprofile-instr-generate>)

# rapidproto/version.hpp, from project(VERSION), for rapidprotoc's --version and the banner of
# every generated file. Only the build tree has it; no runtime header includes it.
# CMAKE_CURRENT_BINARY_DIR because in a subproject CMAKE_BINARY_DIR is the parent's build directory.
configure_file(cmake/version.hpp.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/include/rapidproto/version.hpp" @ONLY)

# Public headers (Range, Result, combinators, lexer, ...).
add_library(rapidproto INTERFACE)
target_include_directories(rapidproto INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
target_compile_features(rapidproto INTERFACE cxx_std_17)

# The runtime headers as a target: runtime.hpp, arena_runtime.hpp and dump_runtime.hpp, which need
# only the standard library. Installed, it has these three and nothing else from include/. Generated
# code doesn't need it, since every rapidprotoc run copies the runtime beside its headers.
add_library(rapidproto_runtime INTERFACE)
target_include_directories(rapidproto_runtime INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(rapidproto_runtime INTERFACE cxx_std_17)
add_library(rapidproto::runtime ALIAS rapidproto_runtime)

# The schema reader: lexer, parser, resolver, the semantic passes for features, types and options,
# and the bundled well-known types. wellknown/embed_wellknown.py writes src/wellknown_generated.cpp,
# which is checked in.
add_library(rapidproto_lib STATIC
  src/lexer.cpp
  src/interpret.cpp
  src/parser.cpp
  src/features.cpp
  src/resolve.cpp
  src/resolver.cpp
  src/source.cpp
  src/wellknown_generated.cpp)
target_link_libraries(rapidproto_lib PUBLIC rapidproto PRIVATE rapidproto_strict)

# rapidproto_cli resolves a schema and prints a summary. clang-tidy skips it; the strict warnings
# apply.
add_executable(rapidproto_cli src/main.cpp)
target_link_libraries(rapidproto_cli PRIVATE rapidproto_lib rapidproto_strict)

# One rule for the three runtime embeds (codegen, arenagen, dumpgen). cmake/embed_runtime.cmake
# turns the header's text into a generated file of raw-string chunks, so no literal reaches MSVC's
# per-literal cap and no file needs a warning suppression.
function(_rapidproto_embed_runtime out_var header ns func decl)
  get_filename_component(_stem "${header}" NAME_WE)
  set(_out "${CMAKE_CURRENT_BINARY_DIR}/generated/${_stem}_embedded.cpp")
  add_custom_command(
    OUTPUT "${_out}"
    COMMAND ${CMAKE_COMMAND}
      -DRUNTIME_HPP=${CMAKE_CURRENT_SOURCE_DIR}/${header}
      -DRUNTIME_REL=${header}
      -DOUTPUT_CPP=${_out}
      -DEMBED_NS=${ns}
      -DEMBED_FUNC=${func}
      -DEMBED_DECL=${decl}
      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_runtime.cmake
    DEPENDS
      ${CMAKE_CURRENT_SOURCE_DIR}/${header}
      ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_runtime.cmake
    COMMENT "Embedding ${header} -> ${_stem}_embedded.cpp"
    VERBATIM)
  set(${out_var} "${_out}" PARENT_SCOPE)
endfunction()

# The codegen layer every emitter builds on (rapidproto::codegen): the C++ naming tables, the
# Printer, the scalar wire facts in codegen/wire.hpp, and the embedded runtime.hpp.
_rapidproto_embed_runtime(RUNTIME_EMBEDDED_CPP include/rapidproto/runtime.hpp
  rapidproto::codegen runtime_header rapidproto/codegen/runtime_embedded.hpp)
add_library(rapidproto_codegen_lib STATIC
  src/codegen/naming.cpp
  ${RUNTIME_EMBEDDED_CPP})
target_link_libraries(rapidproto_codegen_lib PUBLIC rapidproto PRIVATE rapidproto_strict)

# The streaming decoder's emitter (streamgen). rapidprotoc drives it with arenagen and dumpgen.
# Generated code needs only the runtime headers, never these libraries.
add_library(rapidproto_streamgen_lib STATIC
  src/streamgen/generator.cpp)
target_link_libraries(rapidproto_streamgen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                               PRIVATE rapidproto_strict)

# The arena decoder's emitter (arenagen): the layout planner, the decode profiles (modes.cpp) and
# the generator. arena_runtime.hpp is embedded like runtime.hpp, and since it includes runtime.hpp,
# rapidprotoc writes both.
_rapidproto_embed_runtime(ARENA_RUNTIME_EMBEDDED_CPP include/rapidproto/arena_runtime.hpp
  rapidproto::arenagen arena_runtime_header rapidproto/arenagen/runtime_embedded.hpp)
add_library(rapidproto_arenagen_lib STATIC
  src/arenagen/layout.cpp
  src/arenagen/modes.cpp
  src/arenagen/generator.cpp
  ${ARENA_RUNTIME_EMBEDDED_CPP})
target_link_libraries(rapidproto_arenagen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                              PRIVATE rapidproto_strict)

# The debug dumper's emitter (dumpgen). It writes <stem>.rp.dump.hpp, which prints a decoded arena
# message as JSON-like text through its accessors: a debugging aid, not a serializer. The dumper
# needs dump_runtime.hpp, embedded like the other runtime headers, and the arena header it reads.
_rapidproto_embed_runtime(DUMP_RUNTIME_EMBEDDED_CPP include/rapidproto/dump_runtime.hpp
  rapidproto::dumpgen dump_runtime_header rapidproto/dumpgen/runtime_embedded.hpp)
add_library(rapidproto_dumpgen_lib STATIC
  src/dumpgen/generator.cpp
  ${DUMP_RUNTIME_EMBEDDED_CPP})
# PUBLIC arenagen: dumpgen's public header takes an arenagen::LayoutSet.
target_link_libraries(rapidproto_dumpgen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                                    rapidproto_arenagen_lib
                                             PRIVATE rapidproto_strict)

# rapidprotoc writes the arena decoder, the streaming decoder, the debug dumper and the common
# headers from one parse of the schemas, through the three C++ emitter libraries.
add_executable(rapidprotoc src/rapidprotoc/main.cpp)
target_link_libraries(rapidprotoc
  PRIVATE rapidproto_arenagen_lib rapidproto_streamgen_lib rapidproto_dumpgen_lib rapidproto_strict)

# find_package(rapidproto) imports the same name, so rapidproto_generate() finds the generator
# whether it's installed or built here.
add_executable(rapidproto::rapidprotoc ALIAS rapidprotoc)

# rapidproto_generate(). An installed package gets it from rapidprotoConfig.cmake, which includes
# the installed copy.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rapidproto-generate.cmake)

# Install rules and the package config, through which find_package(rapidproto) provides
# rapidproto::rapidprotoc and rapidproto::runtime.
if(RAPIDPROTO_INSTALL)
  include(CMakePackageConfigHelpers)
  set(RAPIDPROTO_INSTALL_CMAKEDIR ${CMAKE_INSTALL_LIBDIR}/cmake/rapidproto)

  # Exported as rapidproto::runtime, the name of the in-tree ALIAS. rapidprotoc exports under its
  # target name, which already matches its ALIAS.
  set_target_properties(rapidproto_runtime PROPERTIES EXPORT_NAME runtime)

  install(TARGETS rapidprotoc rapidproto_runtime
    EXPORT rapidprotoTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/include/rapidproto/runtime.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/include/rapidproto/arena_runtime.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/include/rapidproto/dump_runtime.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/rapidproto)
  install(EXPORT rapidprotoTargets
    NAMESPACE rapidproto::
    DESTINATION ${RAPIDPROTO_INSTALL_CMAKEDIR})

  configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rapidprotoConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/rapidprotoConfig.cmake
    INSTALL_DESTINATION ${RAPIDPROTO_INSTALL_CMAKEDIR})
  write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/rapidprotoConfigVersion.cmake
    # Before 1.0 a minor release may break compatibility, so 0.5 accepts any 0.5.x but not 0.4 or
    # 0.6. Revisit at 1.0.
    COMPATIBILITY SameMinorVersion
    # The runtime is header-only and rapidprotoc runs on the build machine, so the version check
    # accepts a project with another pointer size, such as a 32-bit target build using a 64-bit
    # install on the build machine.
    ARCH_INDEPENDENT)
  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/rapidprotoConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/rapidprotoConfigVersion.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rapidproto-generate.cmake
    DESTINATION ${RAPIDPROTO_INSTALL_CMAKEDIR})
  # Apache-2.0 redistribution: NOTICE and the third-party attributions go into the installed prefix
  # as well as the source tree.
  install(FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
    ${CMAKE_CURRENT_SOURCE_DIR}/NOTICE
    ${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()

if(RAPIDPROTO_BUILD_TESTS)
  enable_testing()

  # Vendored Catch2 v3, amalgamated, so the tests need no network. It's a library of its own without
  # the strict flags, and its headers are SYSTEM includes, so its code doesn't trip -Werror. The
  # amalgamated .cpp also supplies main().
  add_library(catch2_vendored STATIC tests/catch_amalgamated.cpp)
  target_include_directories(catch2_vendored SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/tests)
  target_compile_features(catch2_vendored PUBLIC cxx_std_17)

  # The tests and rapidproto_diffgen build the Rust generator here, under the strict flags. The
  # rapidproto-build crate compiles its own copy of these sources, which
  # rust/rapidproto-build/wasm/build-wasm.sh writes to its cpp/ directory.
  add_library(rapidproto_rustgen_lib STATIC src/rustgen/generator.cpp src/rustgen/frame.cpp)
  target_link_libraries(rapidproto_rustgen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                                      rapidproto_arenagen_lib
                                               PRIVATE rapidproto_strict)

  # Each public header alone in a file of its own, compiled under the strict flags, so a header
  # that relies on another header's includes fails to build.
  file(GLOB_RECURSE _rp_public_headers CONFIGURE_DEPENDS
       RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp)
  set(_rp_header_tus)
  foreach(_rp_header IN LISTS _rp_public_headers)
    string(MAKE_C_IDENTIFIER "${_rp_header}" _rp_stem)
    set(_rp_tu ${CMAKE_CURRENT_BINARY_DIR}/header_alone/${_rp_stem}.cpp)
    # Written through configure_file, which leaves an unchanged file alone. A reconfigure then
    # rebuilds nothing.
    file(WRITE ${_rp_tu}.in "#include \"${_rp_header}\"  // IWYU pragma: keep\n")
    configure_file(${_rp_tu}.in ${_rp_tu} COPYONLY)
    list(APPEND _rp_header_tus ${_rp_tu})
  endforeach()
  add_library(rapidproto_header_alone OBJECT ${_rp_header_tus})
  target_link_libraries(rapidproto_header_alone PRIVATE rapidproto rapidproto_strict)

  add_executable(rapidproto_tests
    src/header_self_contained.cpp  # every public header under clang-tidy's strict config
    tests/test_range.cpp
    tests/test_result.cpp
    tests/test_source.cpp
    tests/test_combinators.cpp
    tests/test_lexer.cpp
    tests/test_ast.cpp
    tests/test_parser_options.cpp
    tests/test_parser_enums.cpp
    tests/test_parser_fields.cpp
    tests/test_parser_messages.cpp
    tests/test_parser_errors.cpp
    tests/test_wellknown.cpp
    tests/test_resolver.cpp
    tests/test_features.cpp
    tests/test_resolve_fqn.cpp
    tests/test_resolve_types.cpp
    tests/test_interpret.cpp
    tests/test_integration.cpp
    tests/test_pipeline.cpp
    tests/test_golden.cpp
    tests/test_wire.cpp
    tests/test_wire_golden.cpp
    tests/test_arena_runtime.cpp
    tests/test_arena_layout.cpp
    tests/test_arena_modes.cpp
    tests/test_arenagen.cpp
    tests/test_arena_decode.cpp
    tests/test_dumpgen.cpp
    tests/test_decode.cpp
    tests/test_packed_kernels.cpp
    tests/test_printer.cpp
    tests/test_streamgen.cpp
    tests/test_streamgen_includes.cpp
    tests/test_cli_driver.cpp
    tests/test_coexistence.cpp
    tests/test_common_header.cpp
    tests/test_rustgen.cpp
  )
  target_link_libraries(rapidproto_tests PRIVATE rapidproto rapidproto_lib rapidproto_streamgen_lib
                                                 rapidproto_arenagen_lib rapidproto_dumpgen_lib
                                                 rapidproto_rustgen_lib
                                                 rapidproto_strict catch2_vendored)
  # A generated header includes its imports by their path under the output directory, so the
  # streamgen golden directory goes on the include path as an output directory would: in usewkt's
  # closure, google/protobuf/type.rp.stream.hpp includes google/protobuf/any.rp.stream.hpp. Not
  # SYSTEM, so the headers reached through it get the full warning set.
  target_include_directories(rapidproto_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/streamgen_golden)
  # Absolute paths to the golden-test corpus and expected dumps, so the test finds them
  # regardless of the working directory it is launched from.
  target_compile_definitions(rapidproto_tests PRIVATE
    RAPIDPROTO_CORPUS_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus"
    RAPIDPROTO_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden"
    RAPIDPROTO_WIRE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/wire_fixtures"
    RAPIDPROTO_WIRE_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/wire_golden"
    RAPIDPROTO_STREAMGEN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/streamgen_golden"
    RAPIDPROTO_ARENA_LAYOUT_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/arena_layout_golden"
    RAPIDPROTO_ARENAGEN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/arenagen_golden"
    RAPIDPROTO_DUMPGEN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/dumpgen_golden"
    RAPIDPROTO_COMMON_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/common_golden"
    RAPIDPROTO_COEXIST_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/coexist_golden"
    # Emitted-Rust goldens live in a Cargo workspace member (rust/rustgen-golden) that Rust CI
    # compiles, doubling as a compile check. Regenerated by tests/regen_goldens.sh with the rest.
    RAPIDPROTO_RUSTGEN_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/rust/rustgen-golden/goldens"
    # The runtime crate's documentation example: a schema and its generated code, regenerated with
    # the goldens.
    RAPIDPROTO_RUST_EXAMPLE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/rust/rapidproto/src/example")

  add_test(NAME unit COMMAND rapidproto_tests)

  # The harness generator of the randomized differential test: tests/differential.py runs it per
  # schema and compiles what it writes. Test only; tests/diffgen/main.cpp says what it writes and
  # why it takes C++ type names from the CppNameTable.
  add_executable(rapidproto_diffgen tests/diffgen/main.cpp)
  # rustgen, with the arenagen layout planner it needs, so diffgen also writes the Rust decoders and
  # each message's Rust type path, from the same resolve.
  target_link_libraries(rapidproto_diffgen PRIVATE rapidproto_lib rapidproto_codegen_lib
                                                   rapidproto_arenagen_lib rapidproto_rustgen_lib
                                                   rapidproto_strict)

  # The starter CMake project runs rapidproto_generate() end to end: it generates a schema that
  # imports another, compiles a program against it and decodes. Built here, it uses the helper the
  # way a FetchContent build does.
  add_subdirectory(examples/consumer)
  # Decodes OpenStreetMap data with both decoders; skips itself without zlib.
  add_subdirectory(examples/osm-pbf)

  # The benchmark programs, built outside the test binary (tests/bench_streamgen.cpp says why) at
  # -O3 -DNDEBUG under any build type. They don't link rapidproto_strict, so no -Werror.
  # Linux only: tests/bench_harness.hpp reads perf_event counters and fails to compile elsewhere.
  # The check sits here so that a plain `cmake --build` works on macOS.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # bench.proto's arena and streaming decoders, shared by both programs so they decode the same
  # shapes. Generating them needs only rapidprotoc, not protobuf, so they're always built; the
  # streaming program's repeated-varint sweep uses rp::stream::bench::Big.
  set(BENCH_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/bench.proto")
  set(BENCH_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench")
  set(BENCH_GEN "${CMAKE_CURRENT_BINARY_DIR}/generated/bench")
  # protoc's --cpp_out below doesn't create its output directory, and its rule may run before
  # rapidprotoc's, which does.
  file(MAKE_DIRECTORY "${BENCH_GEN}")
  # tests/fetch_corpus.py's default. For a corpus fetched with --dest elsewhere, set CORPUS_DIR to
  # that directory. Only the benchmark programs read it.
  set(CORPUS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/corpus"
      CACHE PATH "Fetched corpus root (tests/fetch_corpus.py)")
  # Google's benchmark schemas (google_message1 and google_message2) join bench.proto's batch, in
  # one output directory: a file can't include generated headers from two output directories
  # (docs/integration.md#the-output-directory).
  set(GM1_DIR "${CORPUS_DIR}/protobuf-benchmarks/benchmarks/datasets/google_message1/proto2")
  set(GM2_DIR "${CORPUS_DIR}/protobuf-benchmarks/benchmarks/datasets/google_message2")
  set(BENCH_PROTOS "${BENCH_PROTO}")
  set(BENCH_IMPORT_DIRS "${BENCH_PROTO_DIR}")
  # The OSM PBF schemas join the batch for the same reason. They're in the repository, so they
  # always do.
  set(OSM_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/examples/osm-pbf/proto")
  list(APPEND BENCH_PROTOS "${OSM_PROTO_DIR}/fileformat.proto" "${OSM_PROTO_DIR}/osmformat.proto")
  list(APPEND BENCH_IMPORT_DIRS "${OSM_PROTO_DIR}")
  if(EXISTS "${GM1_DIR}/benchmark_message1_proto2.proto" AND
     EXISTS "${GM2_DIR}/benchmark_message2.proto")
    set(RAPIDPROTO_GM_PRESENT TRUE)
    list(APPEND BENCH_PROTOS "${GM1_DIR}/benchmark_message1_proto2.proto"
                             "${GM2_DIR}/benchmark_message2.proto")
    list(APPEND BENCH_IMPORT_DIRS "${GM1_DIR}" "${GM2_DIR}")
  else()
    set(RAPIDPROTO_GM_PRESENT FALSE)
  endif()

  # Generated with the helper rather than a hand-written rule, so the build knows every file the run
  # writes, common headers and runtime copies included. One run writes both decoders and one common
  # header per schema, so rp::arena::bench::Dataset, rp::stream::bench::Dataset and protoc's
  # bench::Dataset share bench_arena.cpp.
  rapidproto_generate(rapidproto_bench_schema
    GENERATOR both
    PROTOS ${BENCH_PROTOS}
    IMPORT_DIRS ${BENCH_IMPORT_DIRS}
    OUT_DIR "${BENCH_GEN}")

  add_executable(rapidproto_bench tests/bench_streamgen.cpp)
  # The schema target comes first, so its output directory precedes rapidproto's include/ and every
  # include of the runtime finds the copy rapidprotoc wrote.
  target_link_libraries(rapidproto_bench PRIVATE rapidproto_bench_schema rapidproto)
  target_include_directories(rapidproto_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/streamgen_golden)
  # Benchmark targets only: aligning functions and loops to 64 bytes keeps a decode loop's speed
  # from depending on where the linker places its object. docs/benchmark-method.md#code-placement
  # has the measurements, docs/running-benchmarks.md the recipe.
  set(RAPIDPROTO_BENCH_ALIGN -falign-functions=64 -falign-loops=64)
  target_compile_options(rapidproto_bench PRIVATE -O3 -DNDEBUG ${RAPIDPROTO_BENCH_ALIGN})

  # The fetch scripts that would bring back a part skipped below.
  set(_bench_fetch)

  # The pinned protozero when the corpus has it, as in the arena program below, so both programs
  # measure that version rather than whichever one is installed.
  if(EXISTS "${CORPUS_DIR}/protozero/include/protozero/pbf_reader.hpp")
    target_include_directories(rapidproto_bench SYSTEM PRIVATE "${CORPUS_DIR}/protozero/include")
  endif()

  # The arena benchmark program; tests/bench_arena.cpp lists its scenarios and decoders. protobuf is
  # its baseline, so it's built only when protobuf is found.
  # Prefer protobuf's own CMake package: protobuf 22 and later need Abseil, and the package's
  # protobuf::libprotobuf links it where CMake's FindProtobuf module doesn't. Older installs without
  # the package fall back to the module. To benchmark another protobuf version, point
  # CMAKE_PREFIX_PATH at its install prefix.
  find_package(Protobuf CONFIG QUIET)
  if(NOT Protobuf_FOUND)
    find_package(Protobuf MODULE QUIET)
  endif()
  if(Protobuf_FOUND)
    # protoc must match the libprotobuf just found. Prefer the package's imported protobuf::protoc
    # over the module's Protobuf_PROTOC_EXECUTABLE: that path is cached, so after a reconfigure with
    # a new CMAKE_PREFIX_PATH it would still name the earlier protobuf's protoc.
    if(TARGET protobuf::protoc)
      set(Protobuf_PROTOC_EXECUTABLE "$<TARGET_FILE:protobuf::protoc>")
    endif()
    # protoc's C++ code for bench.proto, the arena program's protoc baseline. The RapidProto
    # decoders come from the batch above.
    add_custom_command(
      OUTPUT "${BENCH_GEN}/bench.pb.cc" "${BENCH_GEN}/bench.pb.h"
      COMMAND ${Protobuf_PROTOC_EXECUTABLE} --cpp_out=${BENCH_GEN} -I${BENCH_PROTO_DIR} ${BENCH_PROTO}
      DEPENDS ${BENCH_PROTO}
      COMMENT "protoc bench.proto -> bench.pb.{h,cc}" VERBATIM)

    add_executable(rapidproto_arena_bench
      tests/bench_arena.cpp
      # The baselines in a file of their own; tests/bench_baselines.hpp says why.
      tests/bench_baselines.cpp
      tests/bench_protoc.cpp
      "${BENCH_GEN}/bench.pb.cc")
    # protobuf::libprotobuf brings protobuf's include directories and, from 22 on, Abseil. The
    # schema target adds BENCH_GEN, where protoc writes bench.pb.h too, and comes first, as above.
    target_link_libraries(rapidproto_arena_bench PRIVATE rapidproto_bench_schema rapidproto
                                                         protobuf::libprotobuf)
    # protobuf's generated headers trip the strict warnings, so this program doesn't link
    # rapidproto_strict either.
    target_compile_options(rapidproto_arena_bench PRIVATE -O3 -DNDEBUG ${RAPIDPROTO_BENCH_ALIGN})

    # `records sparse (dropped)`: bench.proto's arena decoder again, under a drop profile, in its
    # own output directory and object library. Its bench.rp.hpp has the same name as BENCH_GEN's,
    # so its one file (tests/bench_arm_records_sparse.cpp) must not see BENCH_GEN.
    set(BENCH_SPARSE_GEN "${CMAKE_CURRENT_BINARY_DIR}/generated/bench-records-sparse")
    rapidproto_generate(rapidproto_bench_records_sparse_schema
      GENERATOR arena
      PROTOS "${BENCH_PROTO}"
      IMPORT_DIRS "${BENCH_PROTO_DIR}"
      FIELD_MODES "${BENCH_PROTO_DIR}/records_sparse.modes"
      OUT_DIR "${BENCH_SPARSE_GEN}")
    add_library(rapidproto_arena_bench_records_sparse OBJECT tests/bench_arm_records_sparse.cpp)
    target_link_libraries(rapidproto_arena_bench_records_sparse PRIVATE
                          rapidproto_bench_records_sparse_schema rapidproto)
    target_compile_options(rapidproto_arena_bench_records_sparse PRIVATE
                           -O3 -DNDEBUG ${RAPIDPROTO_BENCH_ALIGN})
    target_link_libraries(rapidproto_arena_bench PRIVATE rapidproto_arena_bench_records_sparse)

    # ── upb baseline arm ───────────────────────────────────────────────────────────────────────
    # upb is protobuf's own C decoder. It's compiled from the fetched corpus's protobuf checkout
    # (upb/ and third_party/utf8_range, at the schemas' pin), never vendored. No upb code generator
    # runs, so the build compiles only upb's C runtime and its pre-generated descriptor bootstrap
    # (upb/reflection/cmake/). tests/bench_upb.hpp describes the arm and its timed walk.
    set(UPB_ROOT "${CORPUS_DIR}/protobuf/upb")
    if(EXISTS "${UPB_ROOT}/wire/decode.c")
      # The project is CXX-only; upb is C. Enabled here, inside the guard, so a build without
      # the corpus never requires a C compiler.
      enable_language(C)
      # The directories the decode and reflection code draws from; json, io, text and conformance
      # stay out. The few unused files inside them are compiled, and the linker leaves them out of
      # the program. Tests and the stage0/stage1 bootstraps are filtered out below. No
      # CONFIGURE_DEPENDS: the corpus is pinned, so the file set changes only with the pin.
      file(GLOB_RECURSE UPB_SOURCES
        "${UPB_ROOT}/base/*.c" "${UPB_ROOT}/hash/*.c" "${UPB_ROOT}/lex/*.c"
        "${UPB_ROOT}/mem/*.c" "${UPB_ROOT}/message/*.c" "${UPB_ROOT}/mini_descriptor/*.c"
        "${UPB_ROOT}/mini_table/*.c" "${UPB_ROOT}/reflection/*.c" "${UPB_ROOT}/wire/*.c")
      # Matched only below UPB_ROOT, so a checkout under a directory whose name contains `_test`
      # keeps its sources.
      list(FILTER UPB_SOURCES EXCLUDE REGEX
           "^${UPB_ROOT}/.*(_test|/test/|/stage0/|/stage1/)")
      # The reflection glob already catches the pre-generated bootstrap
      # (reflection/cmake/google/protobuf/descriptor.upb_minitable.c); only utf8_range lives
      # outside the globbed roots and needs an explicit entry.
      list(APPEND UPB_SOURCES
        "${CORPUS_DIR}/protobuf/third_party/utf8_range/utf8_range.c")

      # bench.proto's FileDescriptorSet as a C array (cmake/embed_binary.cmake), which is how the
      # schema reaches upb without a code generator.
      set(UPB_GEN "${CMAKE_CURRENT_BINARY_DIR}/generated/bench-upb")
      file(MAKE_DIRECTORY "${UPB_GEN}")
      add_custom_command(
        OUTPUT "${UPB_GEN}/bench.desc"
        COMMAND ${Protobuf_PROTOC_EXECUTABLE} --descriptor_set_out=${UPB_GEN}/bench.desc
                -I${BENCH_PROTO_DIR} ${BENCH_PROTO}
        DEPENDS ${BENCH_PROTO}
        COMMENT "protoc bench.proto -> bench.desc" VERBATIM)
      add_custom_command(
        OUTPUT "${UPB_GEN}/bench_desc.c"
        COMMAND ${CMAKE_COMMAND}
          -DINPUT=${UPB_GEN}/bench.desc
          -DOUTPUT_C=${UPB_GEN}/bench_desc.c
          -DSYMBOL=rp_upb_bench_desc
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_binary.cmake
        DEPENDS "${UPB_GEN}/bench.desc" ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_binary.cmake
        COMMENT "embedding bench.desc" VERBATIM)

      add_library(rapidproto_upb_bench STATIC ${UPB_SOURCES} "${UPB_GEN}/bench_desc.c")
      target_include_directories(rapidproto_upb_bench SYSTEM PUBLIC
        "${CORPUS_DIR}/protobuf"                       # upb/... includes
        "${UPB_ROOT}/reflection/cmake"                 # google/protobuf/descriptor.upb*.h
        "${CORPUS_DIR}/protobuf/third_party/utf8_range")
      # Third-party C measured as shipped: -O3 like every arm, warnings are upstream's business.
      target_compile_options(rapidproto_upb_bench PRIVATE -O3 -DNDEBUG -w ${RAPIDPROTO_BENCH_ALIGN})
      # Fasttable on x86-64 and arm64 (with gcc or clang), where upb supports it; forced elsewhere,
      # upb #errors. At this pin upb builds fasttable entries for runtime MiniTables too, and
      # without them the arm would time upb's generic decoder, which upb's own numbers don't use.
      # On other processors the arm runs without it.
      # PRIVATE is enough. For a C++ includer the define only adds a trailing flexible-array member
      # to a MiniTable (C code always has it), and only upb's own code reads the fasttable.
      if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|aarch64|arm64")
        target_compile_definitions(rapidproto_upb_bench PRIVATE UPB_ENABLE_FASTTABLE=1)
      endif()
      target_link_libraries(rapidproto_arena_bench PRIVATE rapidproto_upb_bench)
      target_compile_definitions(rapidproto_arena_bench PRIVATE RAPIDPROTO_HAVE_UPB)
    else()
      message(STATUS
        "rapidproto: the corpus has no upb sources, skipping upb in the arena benchmark program")
      list(APPEND _bench_fetch "python3 tests/fetch_corpus.py")
    endif()

    # ── google_message1/2 scenarios ────────────────────────────────────────────────────────────
    # protobuf's published benchmark payloads, from the protobuf-benchmarks corpus source, pinned
    # apart from upb's. Their RapidProto decoders come from the batch above; this block adds
    # protoc's code, the upb descriptors and the scenarios' file. tests/bench_arm_messages.hpp
    # describes the scenarios.
    if(RAPIDPROTO_GM_PRESENT)
      add_custom_command(
        OUTPUT "${BENCH_GEN}/benchmark_message1_proto2.pb.cc"
               "${BENCH_GEN}/benchmark_message1_proto2.pb.h" "${BENCH_GEN}/gm1.desc"
        COMMAND ${Protobuf_PROTOC_EXECUTABLE} --cpp_out=${BENCH_GEN}
                --descriptor_set_out=${BENCH_GEN}/gm1.desc
                -I${GM1_DIR} ${GM1_DIR}/benchmark_message1_proto2.proto
        DEPENDS "${GM1_DIR}/benchmark_message1_proto2.proto"
        COMMENT "protoc benchmark_message1_proto2.proto" VERBATIM)
      add_custom_command(
        OUTPUT "${BENCH_GEN}/benchmark_message2.pb.cc" "${BENCH_GEN}/benchmark_message2.pb.h"
               "${BENCH_GEN}/gm2.desc"
        COMMAND ${Protobuf_PROTOC_EXECUTABLE} --cpp_out=${BENCH_GEN}
                --descriptor_set_out=${BENCH_GEN}/gm2.desc
                -I${GM2_DIR} ${GM2_DIR}/benchmark_message2.proto
        DEPENDS "${GM2_DIR}/benchmark_message2.proto"
        COMMENT "protoc benchmark_message2.proto" VERBATIM)
      foreach(_gm gm1 gm2)
        add_custom_command(
          OUTPUT "${BENCH_GEN}/${_gm}_desc.c"
          COMMAND ${CMAKE_COMMAND}
            -DINPUT=${BENCH_GEN}/${_gm}.desc
            -DOUTPUT_C=${BENCH_GEN}/${_gm}_desc.c
            -DSYMBOL=rp_upb_${_gm}_desc
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_binary.cmake
          DEPENDS "${BENCH_GEN}/${_gm}.desc" ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_binary.cmake
          COMMENT "embedding ${_gm}.desc" VERBATIM)
      endforeach()
      target_sources(rapidproto_arena_bench PRIVATE
        tests/bench_arm_messages.cpp
        "${BENCH_GEN}/benchmark_message1_proto2.pb.cc"
        "${BENCH_GEN}/benchmark_message2.pb.cc")
      if(TARGET rapidproto_upb_bench)
        target_sources(rapidproto_arena_bench PRIVATE
          "${BENCH_GEN}/gm1_desc.c" "${BENCH_GEN}/gm2_desc.c")
      endif()
      target_compile_definitions(rapidproto_arena_bench PRIVATE
        RAPIDPROTO_BENCH_MESSAGES
        RAPIDPROTO_GM1_DATASET="${GM1_DIR}/dataset.google_message1_proto2.pb"
        RAPIDPROTO_GM2_DATASET="${GM2_DIR}/dataset.google_message2.pb")
    else()
      message(STATUS
        "rapidproto: Google's payloads aren't in the corpus, skipping google_message1 and "
        "google_message2")
      list(APPEND _bench_fetch "python3 tests/fetch_corpus.py")
    endif()

    # The pinned protozero, whenever the corpus has it, for the Dataset arm's protozero baseline and
    # libosmium's protobuf layer below, so they measure the version the streaming program does. It
    # doesn't depend on the OSM checks, as the fetch_corpus.py entry says.
    if(EXISTS "${CORPUS_DIR}/protozero/include/protozero/pbf_reader.hpp")
      target_include_directories(rapidproto_arena_bench SYSTEM PRIVATE
        "${CORPUS_DIR}/protozero/include")
    endif()

    # ── OSM PBF scenarios ──────────────────────────────────────────────────────────────────────
    # An OpenStreetMap extract decoded against libosmium and protoc; tests/bench_arm_osm.hpp
    # describes the scenarios. The RapidProto decoders come from the batch above; this block adds
    # protoc's code and the scenarios' file. Needs the pinned dataset (tests/fetch_osm_dataset.py),
    # libosmium and protozero from the corpus, zlib and Threads.
    set(OSM_DATASET "${CORPUS_DIR}/osm/bremen-250101.osm.pbf")
    find_package(ZLIB QUIET)
    find_package(Threads QUIET)
    set(_osm_packages)
    if(NOT ZLIB_FOUND)
      list(APPEND _osm_packages zlib)
    endif()
    if(NOT Threads_FOUND)
      list(APPEND _osm_packages Threads)
    endif()
    set(_osm_unfetched)
    set(_osm_fetch)
    if(NOT EXISTS "${CORPUS_DIR}/libosmium/include/osmium/io/pbf_input.hpp")
      list(APPEND _osm_unfetched libosmium)
      list(APPEND _osm_fetch "python3 tests/fetch_corpus.py")
    endif()
    if(NOT EXISTS "${CORPUS_DIR}/protozero/include/protozero/pbf_reader.hpp")
      list(APPEND _osm_unfetched protozero)
      list(APPEND _osm_fetch "python3 tests/fetch_corpus.py")
    endif()
    if(NOT EXISTS "${OSM_DATASET}")
      list(APPEND _osm_unfetched bremen-250101.osm.pbf)
      list(APPEND _osm_fetch "python3 tests/fetch_osm_dataset.py")
    endif()
    # A missing package is reported alone: fetching wouldn't bring these scenarios back.
    if(_osm_packages)
      list(JOIN _osm_packages " and " _osm_text)
      message(STATUS "rapidproto: ${_osm_text} not found, skipping the OSM benchmarks")
    elseif(_osm_unfetched)
      list(POP_BACK _osm_unfetched _osm_last)
      list(JOIN _osm_unfetched ", " _osm_text)
      if(_osm_text)
        string(APPEND _osm_text " and ")
      endif()
      message(STATUS
        "rapidproto: ${_osm_text}${_osm_last} not fetched, skipping the OSM benchmarks")
      list(APPEND _bench_fetch ${_osm_fetch})
    else()
      add_custom_command(
        OUTPUT "${BENCH_GEN}/osmformat.pb.cc" "${BENCH_GEN}/osmformat.pb.h"
        COMMAND ${Protobuf_PROTOC_EXECUTABLE} --cpp_out=${BENCH_GEN}
                -I${OSM_PROTO_DIR} ${OSM_PROTO_DIR}/osmformat.proto
        DEPENDS "${OSM_PROTO_DIR}/osmformat.proto"
        COMMENT "protoc osmformat.proto" VERBATIM)
      target_sources(rapidproto_arena_bench PRIVATE
        tests/bench_arm_osm.cpp "${BENCH_GEN}/osmformat.pb.cc")
      target_compile_definitions(rapidproto_arena_bench PRIVATE
        RAPIDPROTO_BENCH_OSM
        RAPIDPROTO_OSM_DATASET="${OSM_DATASET}")
      # The scenarios' file reuses the example's framing and inflate helpers (pbf_input.hpp).
      # libosmium's headers are SYSTEM, so its warnings stay out of the build.
      target_include_directories(rapidproto_arena_bench PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/osm-pbf")
      target_include_directories(rapidproto_arena_bench SYSTEM PRIVATE
        "${CORPUS_DIR}/libosmium/include")
      target_link_libraries(rapidproto_arena_bench PRIVATE ZLIB::ZLIB Threads::Threads)
    endif()

    # ── large real-world schema arm ────────────────────────────────────────────────────────────
    # The other scenarios decode small schemas with small decoders, which can't show what
    # RP_FLATTEN's code growth costs at scale. This one decodes googleapis' compute.proto
    # `Instance`. compute.proto isn't in this repository, so the scenario is built only when the
    # fetched corpus has it (tests/fetch_corpus.py). Its flattened decoder is slow to compile.
    set(COMPUTE_PROTO "${CORPUS_DIR}/googleapis/google/cloud/compute/v1beta/compute.proto")
    if(NOT EXISTS "${COMPUTE_PROTO}")
      message(STATUS
        "rapidproto: compute.proto is missing from the corpus, skipping the compute Instance "
        "benchmark")
      list(APPEND _bench_fetch "python3 tests/fetch_corpus.py")
    else()
      # Its own output directory: every run writes runtime copies and common headers, and the
      # helper refuses two targets that write the same file.
      set(COMPUTE_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated/bench-compute")
      rapidproto_generate(rapidproto_compute_schema
        GENERATOR arena
        PROTOS "${COMPUTE_PROTO}"
        IMPORT_DIRS "${CORPUS_DIR}/googleapis" "${CORPUS_DIR}/protobuf/src"
        OUT_DIR "${COMPUTE_OUT}")
      # The entry's generated header, named for the payload rule's file-level dependency below.
      set(COMPUTE_GEN "${COMPUTE_OUT}/google/cloud/compute/v1beta/compute.rp.hpp")

      # The payload, a synthetic Instance that tests/bench/make_compute_payload.py encodes at build
      # time. The script runs protoc itself, so a failed encode leaves no empty file behind and
      # protoc's warning about compute.proto's unused import doesn't reach the gate's check for
      # `warning:` in build output.
      set(COMPUTE_PAYLOAD "${COMPUTE_OUT}/compute_instance.pb")
      set(COMPUTE_PAYLOAD_SCRIPT
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/make_compute_payload.py")
      add_custom_command(
        OUTPUT "${COMPUTE_PAYLOAD}"
        COMMAND python3 "${COMPUTE_PAYLOAD_SCRIPT}"
                --protoc ${Protobuf_PROTOC_EXECUTABLE}
                -I${CORPUS_DIR}/googleapis -I${CORPUS_DIR}/protobuf/src
                --proto ${COMPUTE_PROTO} --out "${COMPUTE_PAYLOAD}"
        # The payload must follow the import closure as the decoder does, or a pin bump to an
        # import would regenerate one and not the other. COMPUTE_GEN stands in for the closure,
        # since the depfile rebuilds it when any import changes. protoc is a dependency too, so a
        # protobuf upgrade re-encodes the payload.
        DEPENDS "${COMPUTE_PAYLOAD_SCRIPT}" "${COMPUTE_PROTO}" "${COMPUTE_GEN}"
                ${Protobuf_PROTOC_EXECUTABLE}
        COMMENT "make_compute_payload.py -> compute_instance.pb" VERBATIM)

      target_sources(rapidproto_arena_bench PRIVATE
        # A file of its own, for the reason tests/bench_baselines.hpp gives.
        tests/bench_arm_compute.cpp
        "${COMPUTE_PAYLOAD}")
      # After rapidproto_bench_schema, so the runtime resolves to BENCH_GEN's copy, which is
      # identical to COMPUTE_OUT's; the compute header's path exists only in COMPUTE_OUT. Keep the
      # two schemas' imports apart: if bench.proto imported a well-known type, BENCH_GEN's header
      # for it (bundled definitions) would shadow COMPUTE_OUT's (the pinned corpus's).
      target_link_libraries(rapidproto_arena_bench PRIVATE rapidproto_compute_schema)
      target_compile_definitions(rapidproto_arena_bench PRIVATE
        RAPIDPROTO_BENCH_COMPUTE
        RAPIDPROTO_COMPUTE_PAYLOAD="${COMPUTE_PAYLOAD}")
    endif()
  else()
    message(STATUS "rapidproto: protobuf not found, skipping the arena benchmark program")
  endif()  # Protobuf_FOUND

  # Without the corpus's copy, the protozero arms compile only if `__has_include` finds an
  # installed protozero. This checks the default include path, on every configure as the corpus
  # checks do; the arena program can still find one beside protobuf.
  unset(RAPIDPROTO_INSTALLED_PROTOZERO CACHE)
  if(NOT EXISTS "${CORPUS_DIR}/protozero/include/protozero/pbf_reader.hpp")
    include(CheckIncludeFileCXX)
    include(CMakePushCheckState)
    cmake_push_check_state(RESET)
    set(CMAKE_REQUIRED_QUIET ON)
    check_include_file_cxx(protozero/pbf_reader.hpp RAPIDPROTO_INSTALLED_PROTOZERO)
    cmake_pop_check_state()
    if(NOT RAPIDPROTO_INSTALLED_PROTOZERO)
      if(TARGET rapidproto_arena_bench)
        set(_protozero_programs "both benchmark programs")
      else()
        set(_protozero_programs "the streaming benchmark program")
      endif()
      message(STATUS
        "rapidproto: protozero not found, skipping protozero in ${_protozero_programs}")
      list(APPEND _bench_fetch "python3 tests/fetch_corpus.py")
    endif()
  endif()

  # The checks above run at configure time, so fetching alone doesn't bring the parts back.
  if(_bench_fetch)
    list(REMOVE_DUPLICATES _bench_fetch)
    list(SORT _bench_fetch)
    list(JOIN _bench_fetch " and " _bench_fetch_text)
    message(STATUS
      "rapidproto: to add the skipped benchmarks, run ${_bench_fetch_text}, then configure again")
  endif()
  else()  # not Linux
    message(STATUS "rapidproto: not building for Linux, skipping the benchmark programs")
  endif()  # Linux-only benches
endif()
