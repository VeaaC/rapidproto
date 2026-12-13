cmake_minimum_required(VERSION 3.16)
project(rapidproto VERSION 0.5.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Debug)
endif()

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)

# Top-level-only defaults: a consumer (add_subdirectory / FetchContent) gets just the library +
# CLIs — no tests, no -Werror (a new compiler's warnings must never break a downstream build), and
# no install rules injected into ITS `cmake --install` — unless it opts in explicitly.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(_rp_top_level ON)
else()
  set(_rp_top_level OFF)
endif()
option(RAPIDPROTO_BUILD_TESTS "Build the test suite" ${_rp_top_level})
option(RAPIDPROTO_WERROR "Treat warnings as errors for our own targets" ${_rp_top_level})
option(RAPIDPROTO_INSTALL "Register install/export rules" ${_rp_top_level})
# AddressSanitizer + UndefinedBehaviorSanitizer on our OWN targets only (never vendored Catch2, which
# links no strict target). For an untrusted-input decoder this catches runtime UB the static checks
# can't; -fno-sanitize-recover makes a finding abort so it surfaces in the test run / gate.
option(RAPIDPROTO_SANITIZE "Build our targets with AddressSanitizer + UBSan" OFF)
# Source-based coverage instrumentation on our OWN targets (clang). Run the tests, then llvm-cov over
# src/ + include/ to find untested paths (especially the parser error paths).
option(RAPIDPROTO_COVERAGE "Build our targets with clang source-based coverage" OFF)

# Windows defaults an executable's stack to 1 MB; Linux and macOS default to 8 MB, which is what the
# recursion-depth caps (the parser's kMaxParseDepth, the decoders' kMaxDecodeDepth) were calibrated
# against -- they exist so a cap-bounded but deeply nested input fails CLEANLY instead of overflowing
# the stack. MSVC Debug frames are heavy enough that even the capped recursion overflows a 1 MB stack,
# turning a clean rejection into a crash. Match the 8 MB default for our own executables so the caps
# behave identically on every platform. EXE_LINKER_FLAGS touches only executables, not lib archiving.
if(MSVC)
  set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /STACK:8388608")
endif()

# ---------------------------------------------------------------------------
# Strict warnings, applied ONLY to our own targets (never to vendored code).
# Link this INTERFACE target into anything we author.
# ---------------------------------------------------------------------------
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
# -Wnull-dereference is deliberately omitted: it needs the optimizer to fire (so it is silent at the
# -O0 Debug gate) and at -O3 gcc 13 AND 14 false-positive on correct, pointer-free code (e.g. the
# arena bool-wrapper accessor), which would block a -Werror Release build. Real null-deref coverage
# comes from the deep tier's ASan/UBSan; clang has no such false positive.
set(_rp_warnings_gcc
  -Wduplicated-cond -Wduplicated-branches -Wlogical-op -Wuseless-cast)

# MSVC has an unrelated flag spelling and a different, much smaller warning set; the GNU/Clang -W*
# names above are errors to it. /permissive- turns on conformant two-phase lookup and other
# standard behavior (the closest cl.exe has to the strictness above); /EHsc is the standard C++
# exception model; /utf-8 makes the source charset match the UTF-8 headers; NOMINMAX and
# _CRT_SECURE_NO_WARNINGS keep the Windows CRT from defining min/max macros or warning on the
# standard library. /WX (warnings-as-errors) is gated the same as -Werror.
set(_rp_warnings_msvc /W4 /permissive- /EHsc /utf-8)
target_compile_options(rapidproto_strict INTERFACE
  $<$<CXX_COMPILER_ID:GNU>:${_rp_warnings_common};${_rp_warnings_gcc}>
  $<$<CXX_COMPILER_ID:Clang,AppleClang>:${_rp_warnings_common}>
  $<$<CXX_COMPILER_ID:MSVC>:${_rp_warnings_msvc}>
  $<$<AND:$<BOOL:${RAPIDPROTO_WERROR}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-Werror>
  $<$<AND:$<BOOL:${RAPIDPROTO_WERROR}>,$<CXX_COMPILER_ID:MSVC>>:/WX>
  # The sanitizer/coverage flags are gcc/clang spellings; gate them off MSVC so
  # -DRAPIDPROTO_SANITIZE=ON on an MSVC build fails with a clear "unknown option" rather than
  # feeding -fsanitize to cl.exe. (CI only ever sets these on the Linux clang/gcc jobs.)
  $<$<AND:$<BOOL:${RAPIDPROTO_SANITIZE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined;-fno-sanitize-recover=all;-fno-omit-frame-pointer;-g>
  $<$<AND:$<BOOL:${RAPIDPROTO_COVERAGE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fprofile-instr-generate;-fcoverage-mapping>)
target_compile_definitions(rapidproto_strict INTERFACE
  $<$<CXX_COMPILER_ID:MSVC>:NOMINMAX;_CRT_SECURE_NO_WARNINGS>)
target_link_options(rapidproto_strict INTERFACE
  $<$<AND:$<BOOL:${RAPIDPROTO_SANITIZE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fsanitize=address,undefined>
  $<$<AND:$<BOOL:${RAPIDPROTO_COVERAGE}>,$<NOT:$<CXX_COMPILER_ID:MSVC>>>:-fprofile-instr-generate>)

# The version header (rapidproto/version.hpp): generated so the CLIs' --version and the emitters'
# generated-file banner can never drift from project(VERSION). Build-tree only; the installed
# runtime headers don't use it. CURRENT_BINARY_DIR, not BINARY_DIR: under add_subdirectory /
# FetchContent the latter is the CONSUMER'S build dir (pollution, and a colliding
# generated/include there would silently win).
configure_file(cmake/version.hpp.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/include/rapidproto/version.hpp" @ONLY)

# Public headers (Range, Result, combinators, lexer, ...).
add_library(rapidproto INTERFACE)
target_include_directories(rapidproto INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/include
  "${CMAKE_CURRENT_BINARY_DIR}/generated/include")
target_compile_features(rapidproto INTERFACE cxx_std_17)

# Installable public runtime: the three std-library-only headers generated code includes
# (runtime.hpp + arena_runtime.hpp, and dump_runtime.hpp for --dump output). The CLIs also drop a
# copy beside their output, so this target is for consumers who prefer the installed form; the
# install interface exposes nothing else from include/.
add_library(rapidproto_runtime INTERFACE)
target_include_directories(rapidproto_runtime INTERFACE
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_compile_features(rapidproto_runtime INTERFACE cxx_std_17)
add_library(rapidproto::runtime ALIAS rapidproto_runtime)

# Compiled library (lexer, parser, resolver, feature/type/option semantic passes, and the
# generated well-known sources).
# src/wellknown_generated.cpp is generated by wellknown/embed_wellknown.py (checked in).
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

# CLI driver (thin; kept out of clang-tidy/format like a normal main, but built strict).
add_executable(rapidproto_cli src/main.cpp)
target_link_libraries(rapidproto_cli PRIVATE rapidproto_lib rapidproto_strict)

# Generator-agnostic codegen layer (rapidproto::codegen): the C++ naming/type tables, the Printer,
# the shared scalar-wire facts (codegen/wire.hpp), and the embedded runtime.hpp text. Both code
# generators build on this; neither depends on the other.
# One rule for the three runtime embeds (codegen/arenagen/dumpgen): each header's text becomes a
# generated TU via cmake/embed_runtime.cmake. A function rather than three copied 20-line blocks --
# each copy carried two silent-failure modes (dropping the DEPENDS on embed_runtime.cmake yields a
# stale embed; a fourth emitter added by copy-paste inherits whichever copy its author picked).
# The runtime is embedded as raw-string chunks joined at run time (embed_runtime.cmake), so no
# single literal hits MSVC's per-literal cap and no per-TU warning suppression is needed.
function(_rapidproto_embed_runtime out_var header ns func decl)
  get_filename_component(_stem "${header}" NAME_WE)
  # NAME_WE keys the output file, so two same-dir calls with headers sharing a stem would collide
  # on one OUTPUT. CMake diagnoses a duplicate first output itself, but names only the build-dir
  # path; refuse it here with the header named instead. Keyed per binary dir, matching where the
  # collision is real.
  get_property(_used GLOBAL PROPERTY RAPIDPROTO_EMBED_STEMS)
  if("${CMAKE_CURRENT_BINARY_DIR}|${_stem}" IN_LIST _used)
    message(FATAL_ERROR "_rapidproto_embed_runtime: a second header with stem '${_stem}' "
                        "(from ${header}) would collide with the first embed's output rule")
  endif()
  set_property(GLOBAL APPEND PROPERTY RAPIDPROTO_EMBED_STEMS "${CMAKE_CURRENT_BINARY_DIR}|${_stem}")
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

_rapidproto_embed_runtime(RUNTIME_EMBEDDED_CPP include/rapidproto/runtime.hpp
  rapidproto::codegen runtime_header rapidproto/codegen/runtime_embedded.hpp)
add_library(rapidproto_codegen_lib STATIC
  src/codegen/naming.cpp
  ${RUNTIME_EMBEDDED_CPP})
target_link_libraries(rapidproto_codegen_lib PUBLIC rapidproto PRIVATE rapidproto_strict)

# Streaming-decoder code generator library: the emitter, built on the shared codegen layer. Generated
# code depends only on the header-only runtime, never on this generator. The CLI that drives it is the
# unified `rapidprotoc` (below), shared with arenagen.
add_library(rapidproto_streamgen_lib STATIC
  src/streamgen/generator.cpp)
target_link_libraries(rapidproto_streamgen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                               PRIVATE rapidproto_strict)

# Arena object-tree decoder code generator library: a separate library built on the schema library,
# mirroring the streamgen split. It comprises the layout planner (the analysis "brain") and the
# struct/parse emitter. Generated code depends only on the header-only arena runtime, never on this
# generator.
# arena_runtime.hpp is embedded at build time (reusing embed_runtime.cmake with arenagen's namespace/
# function) so the CLI can drop a self-contained copy beside its output, exactly as the codegen layer
# does for runtime.hpp. The CLI drops BOTH headers (arena_runtime.hpp #includes runtime.hpp).
_rapidproto_embed_runtime(ARENA_RUNTIME_EMBEDDED_CPP include/rapidproto/arena_runtime.hpp
  rapidproto::arenagen arena_runtime_header rapidproto/arenagen/runtime_embedded.hpp)
add_library(rapidproto_arenagen_lib STATIC
  src/arenagen/layout.cpp
  src/arenagen/modes.cpp
  src/arenagen/generator.cpp
  ${ARENA_RUNTIME_EMBEDDED_CPP})
target_link_libraries(rapidproto_arenagen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                              PRIVATE rapidproto_strict)

# Debug-dumper code generator library: emits <stem>.rp.dump.hpp, a companion to the arena header that
# prints a decoded arena tree as JSON-like text over the arena accessors (a debugging aid, not a wire /
# JSON serializer). A first-class emitter mirroring the streamgen/arenagen split. Generated code depends
# only on the header-only dump runtime (rapidproto/dump_runtime.hpp) plus the arena header it dumps.
# dump_runtime.hpp is embedded at build time (reusing embed_runtime.cmake with dumpgen's namespace/
# function) so the CLI can drop a self-contained copy beside its output, exactly as the other layers do.
_rapidproto_embed_runtime(DUMP_RUNTIME_EMBEDDED_CPP include/rapidproto/dump_runtime.hpp
  rapidproto::dumpgen dump_runtime_header rapidproto/dumpgen/runtime_embedded.hpp)
add_library(rapidproto_dumpgen_lib STATIC
  src/dumpgen/generator.cpp
  ${DUMP_RUNTIME_EMBEDDED_CPP})
# PUBLIC arenagen: the debug dumper names arenagen's SynthNames (visit-tag dedup) to match the arena
# header, and takes the arena LayoutSet, so its public API surfaces those types.
target_link_libraries(rapidproto_dumpgen_lib PUBLIC rapidproto_lib rapidproto_codegen_lib
                                                    rapidproto_arenagen_lib
                                             PRIVATE rapidproto_strict)

# The unified code-generator CLI: one tool emitting the arena and/or streaming decoder (+ the shared
# common header) from a single parse, built on all three C++ emitter libraries.
add_executable(rapidprotoc src/rapidprotoc/main.cpp)
target_link_libraries(rapidprotoc
  PRIVATE rapidproto_arenagen_lib rapidproto_streamgen_lib rapidproto_dumpgen_lib rapidproto_strict)

# Stable, source-agnostic handle: find_package(rapidproto) exposes the same name, so a downstream
# rapidproto_generate() works whether the CLI is installed or built in-tree.
add_executable(rapidproto::rapidprotoc ALIAS rapidprotoc)

# The rapidproto_generate() helper -- available in-tree here, and to installed consumers via the Config
# (which include()s the installed copy). Defines the function downstream targets call to run codegen.
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rapidproto-generate.cmake)

# ---------------------------------------------------------------------------
# Install + package config: `find_package(rapidproto)` provides the imported CLI
# (rapidproto::rapidprotoc) and the runtime headers (rapidproto::runtime).
# Gated by RAPIDPROTO_INSTALL (default: top-level only), so an add_subdirectory /
# FetchContent consumer's own `cmake --install` doesn't receive our files.
# ---------------------------------------------------------------------------
if(RAPIDPROTO_INSTALL)
  include(CMakePackageConfigHelpers)
  set(RAPIDPROTO_INSTALL_CMAKEDIR ${CMAKE_INSTALL_LIBDIR}/cmake/rapidproto)

  # Export under a short, namespaced name (rapidproto::rapidprotoc, not ::rapidprotoc) so the installed
  # imported target matches the in-tree ALIAS -- one rapidproto_generate() works either way.
  set_target_properties(rapidprotoc PROPERTIES EXPORT_NAME rapidprotoc)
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
    # Pre-1.0: each 0.x is its own compatibility bucket (the SemVer-0 convention, where the minor is the
    # breaking axis) -- SameMajorVersion would treat all 0.x as interchangeable. Revisit at 1.0.
    COMPATIBILITY SameMinorVersion
    # The runtime is header-only and rapidprotoc is a HOST tool, so the version check must not
    # reject a consumer with a different target pointer size (the documented cross-compile flow:
    # a 32-bit target build importing a 64-bit host install).
    ARCH_INDEPENDENT)
  install(FILES
    ${CMAKE_CURRENT_BINARY_DIR}/rapidprotoConfig.cmake
    ${CMAKE_CURRENT_BINARY_DIR}/rapidprotoConfigVersion.cmake
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rapidproto-generate.cmake
    DESTINATION ${RAPIDPROTO_INSTALL_CMAKEDIR})
  # Apache-2.0 redistribution: NOTICE (and the third-party attributions) must travel with the
  # installed prefix, not just the source tree.
  install(FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/LICENSE
    ${CMAKE_CURRENT_SOURCE_DIR}/NOTICE
    ${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()

if(RAPIDPROTO_BUILD_TESTS)
  enable_testing()

  # Vendored Catch2 v3 (amalgamated) — no network needed. Built as its own lib
  # with default (non-strict) flags so Catch2's internals don't trip -Werror, and
  # its headers are exposed as SYSTEM includes so they don't either. The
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

  # Each public header in a translation unit of its own, compiled under the strict flags, so a
  # header that relies on another header's includes fails to build.
  file(GLOB_RECURSE _rp_public_headers CONFIGURE_DEPENDS
       RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp)
  set(_rp_header_tus)
  foreach(_rp_header IN LISTS _rp_public_headers)
    string(MAKE_C_IDENTIFIER "${_rp_header}" _rp_stem)
    set(_rp_tu ${CMAKE_CURRENT_BINARY_DIR}/header_alone/${_rp_stem}.cpp)
    # Written through configure_file, which leaves an unchanged file alone, so a reconfigure
    # rebuilds nothing.
    file(WRITE ${_rp_tu}.in "#include \"${_rp_header}\"  // IWYU pragma: keep\n")
    configure_file(${_rp_tu}.in ${_rp_tu} COPYONLY)
    list(APPEND _rp_header_tus ${_rp_tu})
  endforeach()
  add_library(rapidproto_header_alone OBJECT ${_rp_header_tus})
  target_link_libraries(rapidproto_header_alone PRIVATE rapidproto rapidproto_lib
                                                        rapidproto_streamgen_lib
                                                        rapidproto_dumpgen_lib
                                                        rapidproto_rustgen_lib rapidproto_strict)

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
    tests/test_cli_driver.cpp
    tests/test_coexistence.cpp
    tests/test_common_header.cpp
    tests/test_rustgen.cpp
  )
  target_link_libraries(rapidproto_tests PRIVATE rapidproto rapidproto_lib rapidproto_streamgen_lib
                                                 rapidproto_arenagen_lib rapidproto_dumpgen_lib
                                                 rapidproto_rustgen_lib
                                                 rapidproto_strict catch2_vendored)
  # A generated header includes its imports by out-dir-relative path, so -- like a consumer's out-dir
  # -- the streamgen golden dir is on the include path: usewkt's closure has an import that lives in
  # a subdirectory itself (google/protobuf/type -> google/protobuf/any). Not SYSTEM: the goldens are
  # compiled with the full warning set, and headers reached only through this path must be too.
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

  # Harness generator for the randomized differential test (tests/differential.py). Test-only: it
  # exists to name the exact C++ types the arena header declared, which it reads off the shared
  # CppNameTable rather than re-deriving from proto names (keyword escapes and collision suffixes
  # make that unpredictable). The Python driver runs it per schema and compiles what it emits.
  add_executable(rapidproto_diffgen tests/diffgen/main.cpp)
  # rustgen (+ its arenagen layout planner dep) so diffgen emits the Rust decoders and the FQN -> Rust
  # type-path dispatch alongside the C++ harness, in one resolve pass.
  target_link_libraries(rapidproto_diffgen PRIVATE rapidproto_lib rapidproto_codegen_lib
                                                   rapidproto_arenagen_lib rapidproto_rustgen_lib
                                                   rapidproto_strict)

  # Consumer example: exercises rapidproto_generate() end to end -- generate a cross-file schema,
  # compile a TU against it, decode. The in-tree mirror of a downstream find_package/FetchContent user.
  add_subdirectory(examples/consumer)
  # OSM PBF showcase: real-world decode with both models (skips itself without zlib).
  add_subdirectory(examples/osm-pbf)

  # Standalone decode micro-benchmark, kept OUT of the test binary on purpose: measuring decoders
  # inside the large test binary makes results layout-sensitive (see tests/bench_streamgen.cpp).
  # Built at -O3 -DNDEBUG even under the Debug preset so its numbers are meaningful; no -Werror
  # (it is not linked against rapidproto_strict). Run pinned: taskset -c 0 ./rapidproto_bench
  # LINUX-ONLY, whole section: tests/bench_harness.hpp is built on perf_event self-monitoring and
  # #errors anywhere else by design -- an unguarded bench in `all` made every macOS build fail.
  # The platform fact lives here (not in a CI target list) so `cmake --build` works for macOS
  # contributors, not just CI.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The bench schema's decoders (arena + streaming, under the `rp` prefix), shared by BOTH benches so
  # they decode the same shapes. Generating it needs only rapidprotoc (no protobuf), so it is emitted
  # unconditionally -- the streaming bench uses rp::stream::bench::Big for the repeated-varint sweep.
  set(BENCH_PROTO "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/bench.proto")
  set(BENCH_PROTO_DIR "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench")
  set(BENCH_GEN "${CMAKE_CURRENT_BINARY_DIR}/generated/bench")
  # protoc's --cpp_out below does NOT create its output directory (rapidprotoc does, but the two
  # rules are independent and either can run first): make it at configure time.
  file(MAKE_DIRECTORY "${BENCH_GEN}")
  # tests/fetch_corpus.py's default. For a corpus fetched with --dest elsewhere, set CORPUS_DIR to
  # that directory.
  set(CORPUS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/build/corpus"
      CACHE PATH "Fetched corpus root (tests/fetch_corpus.py)")
  # google_message1/2 datasets: generated in the SAME batch as bench.proto -- one
  # invocation, one OUT_DIR, one runtime copy. Separate rapidproto_generate calls would each
  # drop a runtime beside their headers, and a TU mixing two generated trees then includes two
  # distinct copies (a quoted include searches the includer's own directory first), which does
  # not compile. The multi-entry batch is the CLI's designed answer.
  set(GM1_DIR "${CORPUS_DIR}/protobuf-benchmarks/benchmarks/datasets/google_message1/proto2")
  set(GM2_DIR "${CORPUS_DIR}/protobuf-benchmarks/benchmarks/datasets/google_message2")
  set(BENCH_PROTOS "${BENCH_PROTO}")
  set(BENCH_IMPORT_DIRS "${BENCH_PROTO_DIR}")
  # The OSM PBF schema rides in the same batch (vendored in-tree, so unconditionally): the OSM
  # bench arm's TU may include ONE generated tree only, and that tree is this batch's.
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

  # Through the helper, not a hand-rolled add_custom_command: the hand rule under-declared its
  # outputs (the common header and both runtime drops were written but undeclared, so deleting
  # one broke the build with no rule to restore it) -- the exact defect rapidproto_generate()
  # exists to prevent, re-implemented 150 lines below its include(). One invocation emits BOTH
  # decoders under the `rp` prefix, sharing ONE common header (rp::common::bench): all three of
  # rp::arena::bench::Dataset / rp::stream::bench::Dataset / protoc's bench::Dataset coexist in
  # one translation unit.
  rapidproto_generate(rapidproto_bench_schema
    GENERATOR both
    NAMESPACE_PREFIX rp
    PROTOS ${BENCH_PROTOS}
    IMPORT_DIRS ${BENCH_IMPORT_DIRS}
    OUT_DIR "${BENCH_GEN}")

  add_executable(rapidproto_bench tests/bench_streamgen.cpp tests/bench_stream_isolated.cpp)
  # Schema target FIRST: its OUT_DIR (carrying the CLI's own runtime drop) must precede
  # rapidproto's include/ in the search order, so every include site resolves the ONE generated
  # copy -- the pre-helper -I order did the same.
  target_link_libraries(rapidproto_bench PRIVATE rapidproto_bench_schema rapidproto)
  target_include_directories(rapidproto_bench PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/streamgen_golden)
  # Benchmark-only alignment pinning: 64-byte function entries and loop tops make an arm's
  # address phase independent of where the linker drops its object, collapsing the measured
  # cross-layout GB/s spread from up to ~22% to ~6.5% worst-arm, mostly <4% (shuffle-relink
  # calibration, 20 layouts per variant, quiesced box, ins/B flat except upb's ~1%; recipe in
  # docs/running-benchmarks.md). The residual mixes run noise, the prebuilt protobuf library these flags cannot
  # reach, and loop-phase luck. Bench targets ONLY -- consumers' builds are untouched.
  set(RAPIDPROTO_BENCH_ALIGN -falign-functions=64 -falign-loops=64)
  target_compile_options(rapidproto_bench PRIVATE -O3 -DNDEBUG ${RAPIDPROTO_BENCH_ALIGN})

  # The fetch scripts that would bring back a part skipped below.
  set(_bench_fetch)

  # The pinned protozero when the corpus carries it, as in the arena bench below, so both benches
  # measure the same recorded version instead of whatever is installed.
  if(EXISTS "${CORPUS_DIR}/protozero/include/protozero/pbf_reader.hpp")
    target_include_directories(rapidproto_bench SYSTEM PRIVATE "${CORPUS_DIR}/protozero/include")
  endif()

  # Arena benchmark: decode the SAME realistic buffer up to four ways -- the arenagen decoder, protoc +
  # google::protobuf::Arena, the streamgen decoder, and (if <protozero/pbf_reader.hpp> is present)
  # protozero -- comparing parse time + peak memory. Built only when protobuf is available (the
  # apples-to-apples baseline); a normal build doesn't need it.
  # Prefer the protobuf CONFIG package: protobuf 22+ ships one, and its protobuf::libprotobuf target
  # carries the transitive Abseil link deps that the legacy ${Protobuf_LIBRARIES} variable omits. Fall
  # back to CMake's FindProtobuf module for older system installs (e.g. 3.x). To benchmark a specific
  # protobuf version WITHOUT vendoring it, point CMAKE_PREFIX_PATH at that install prefix.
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
    # protoc C++ codegen for the arena bench's materializing baseline (the rapidproto decoders come
    # from the unconditional BENCH_GEN generation above).
    add_custom_command(
      OUTPUT "${BENCH_GEN}/bench.pb.cc" "${BENCH_GEN}/bench.pb.h"
      COMMAND ${Protobuf_PROTOC_EXECUTABLE} --cpp_out=${BENCH_GEN} -I${BENCH_PROTO_DIR} ${BENCH_PROTO}
      DEPENDS ${BENCH_PROTO}
      COMMENT "protoc bench.proto -> bench.pb.{h,cc}" VERBATIM)

    add_executable(rapidproto_arena_bench
      tests/bench_arena.cpp
      # Baselines in their own TU: gcc's inline-growth budget is per-TU, so keeping them beside
      # the decoders let OUR code's size change THEIR codegen (see tests/bench_baselines.hpp).
      tests/bench_baselines.cpp
      tests/bench_protoc.cpp
      "${BENCH_GEN}/bench.pb.cc")
    # protobuf::libprotobuf carries protobuf's include dirs and (on 22+) its Abseil deps transitively;
    # rapidproto_bench_schema generates the rapidproto headers and adds BENCH_GEN to the includes
    # (still needed directly too, for protoc's bench.pb.h beside them).
    # Schema target first, as above: one runtime copy for every include site.
    target_link_libraries(rapidproto_arena_bench PRIVATE rapidproto_bench_schema rapidproto
                                                         protobuf::libprotobuf)
    target_include_directories(rapidproto_arena_bench PRIVATE "${BENCH_GEN}")
    # -O3 for the measured code; protobuf's generated headers trip our strict warnings, so the bench
    # is NOT linked against rapidproto_strict (it is a standalone measurement, like rapidproto_bench).
    target_compile_options(rapidproto_arena_bench PRIVATE -O3 -DNDEBUG ${RAPIDPROTO_BENCH_ALIGN})

    # `records sparse (dropped)`: bench.proto again, arena only, under a drop profile, in its own
    # OUT_DIR and its own object library. The profiled tree's bench.rp.hpp has the same name as
    # BENCH_GEN's, so its one TU (tests/bench_arm_records_sparse.cpp) must not see BENCH_GEN.
    set(BENCH_SPARSE_GEN "${CMAKE_CURRENT_BINARY_DIR}/generated/bench-records-sparse")
    rapidproto_generate(rapidproto_bench_records_sparse_schema
      GENERATOR arena
      NAMESPACE_PREFIX rp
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
    # upb: protobuf upstream's speed-focused C parser -- the honest materializing yardstick.
    # Compiled from the fetched corpus's protobuf checkout (fetch_corpus.py brings upb/ +
    # third_party/utf8_range at the SAME pin as the schemas): dev-only, never vendored --
    # protozero's model, plus compilation. No upb codegen plugin: the bench decodes through a
    # MiniTable built at runtime from an embedded FileDescriptorSet (tests/bench_upb.hpp), so
    # only upb's C runtime is compiled -- including its pre-generated descriptor bootstrap
    # (upb/reflection/cmake/), which upstream ships precisely so reflection works uncodegenned.
    set(UPB_ROOT "${CORPUS_DIR}/protobuf/upb")
    if(EXISTS "${UPB_ROOT}/wire/decode.c")
      # The project is CXX-only; upb is C. Enabled here, inside the guard, so a build without
      # the corpus never requires a C compiler.
      enable_language(C)
      # The subdirectories the decode + reflection path draws from (json/io/text/conformance
      # are not globbed; a handful of compiled-but-unreferenced TUs inside these roots is left
      # to the static-lib linker). Test files and stage0/stage1 bootstraps excluded. GLOB_RECURSE per
      # design here: the corpus is PINNED, so the file set only changes on a deliberate pin
      # bump, where a build error is the desired signal.
      file(GLOB_RECURSE UPB_SOURCES
        "${UPB_ROOT}/base/*.c" "${UPB_ROOT}/hash/*.c" "${UPB_ROOT}/lex/*.c"
        "${UPB_ROOT}/mem/*.c" "${UPB_ROOT}/message/*.c" "${UPB_ROOT}/mini_descriptor/*.c"
        "${UPB_ROOT}/mini_table/*.c" "${UPB_ROOT}/reflection/*.c" "${UPB_ROOT}/wire/*.c")
      # Anchored under UPB_ROOT: an unanchored pattern matched the whole checkout path, so a
      # repo cloned under a directory containing `_test` silently emptied the source list.
      list(FILTER UPB_SOURCES EXCLUDE REGEX
           "^${UPB_ROOT}/.*(_test|/test/|/stage0/|/stage1/)")
      # The reflection glob already catches the pre-generated bootstrap
      # (reflection/cmake/google/protobuf/descriptor.upb_minitable.c); only utf8_range lives
      # outside the globbed roots and needs an explicit entry.
      list(APPEND UPB_SOURCES
        "${CORPUS_DIR}/protobuf/third_party/utf8_range/utf8_range.c")

      # bench.proto's FileDescriptorSet, embedded as a C array (cmake/embed_binary.cmake --
      # embed_runtime.cmake's binary sibling): how the schema reaches upb without a plugin.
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
      # Fasttable ON where upb supports it (x86-64/arm64 + GCC/Clang; upb #errors elsewhere
      # when forced): at this pin upb builds fasttable entries for RUNTIME MiniTables too
      # (mini_descriptor/decode.c + wire/decode_fast/select.c), and without it the arm times
      # upb's generic interpreter -- not the configuration upb's own numbers are quoted at.
      # PRIVATE, not PUBLIC: the define adds only a trailing flexible-array member (no sizeof or
      # offset changes; upstream deliberately keeps it out of consumer code), and the decoder
      # reading the fasttable is lib-internal. On other arches the arm still runs, interpreted.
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
    # protobuf's own published benchmark payloads (the protobuf-benchmarks corpus source, a
    # DIFFERENT pinned source than upb's): numbers third parties can check against protobuf's
    # published cross-language figures. The rapidproto decoders were generated in the shared
    # bench batch above (one runtime copy); this block adds the protoc arm's codegen, the upb
    # descriptors, and the scenarios' translation unit. Wrapper unwrapping and the checksum
    # convention live in tests/bench_arm_messages.hpp.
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

    # The pinned protozero, whenever the corpus carries it: the Dataset arm's protozero baseline
    # and libosmium's protobuf layer below then measure the same version as the streaming bench.
    # Independent of the OSM guard, as the fetch_corpus.py entry says.
    if(EXISTS "${CORPUS_DIR}/protozero/include/protozero/pbf_reader.hpp")
      target_include_directories(rapidproto_arena_bench SYSTEM PRIVATE
        "${CORPUS_DIR}/protozero/include")
    endif()

    # ── OSM PBF scenarios ──────────────────────────────────────────────────────────────────────
    # Real-world data against libosmium (the de-facto C++ OSM library) from the corpus pin, plus
    # protoc on the same blocks; scenario design + checksum convention in tests/bench_arm_osm.hpp.
    # The rapidproto decoders were generated in the shared bench batch above; this block adds the
    # protoc arm's codegen and the scenarios' translation unit. Needs the pinned dataset
    # (tests/fetch_osm_dataset.py), the libosmium+protozero corpus pins, zlib and Threads.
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
      # The example's framing/inflate helpers (pbf_input.hpp) are reused by the arm's TU; the
      # baseline headers are SYSTEM so upstream's warnings stay upstream's business. Putting the
      # pinned protozero on the include path also moves the Dataset arm's protozero baseline
      # onto the pin whenever the corpus is present (recorded version > whatever is installed).
      target_include_directories(rapidproto_arena_bench PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/examples/osm-pbf")
      target_include_directories(rapidproto_arena_bench SYSTEM PRIVATE
        "${CORPUS_DIR}/libosmium/include")
      target_link_libraries(rapidproto_arena_bench PRIVATE ZLIB::ZLIB Threads::Threads)
    endif()

    # ── large real-world schema arm ────────────────────────────────────────────────────────────
    # Every other arena scenario decodes tests/bench/bench.proto -- a schema written for this
    # repository, small enough that its whole decoder fits in cache. That cannot show what
    # RP_FLATTEN's code growth costs at scale: one compute.proto `Instance` decoder is 646,334
    # bytes of .text against 163,864 when built with -DRP_FLATTEN= (3.9x). This arm decodes that.
    #
    # Opt-in by construction: it builds only when the fetched corpus is present (tests/
    # fetch_corpus.py), because compute.proto is not in this repository. Note the cost -- that
    # decoder takes ~99s to compile on gcc against ~9s unflattened, which is the effect under
    # test showing up in this project's own build.
    #
    # The decoder is generated under the `rp` namespace prefix so RapidProto's
    # google::cloud::compute types cannot collide with anything protoc emits in the same TU.
    set(COMPUTE_PROTO "${CORPUS_DIR}/googleapis/google/cloud/compute/v1beta/compute.proto")
    if(NOT EXISTS "${COMPUTE_PROTO}")
      message(STATUS
        "rapidproto: compute.proto is missing from the corpus, skipping the compute Instance "
        "benchmark")
      list(APPEND _bench_fetch "python3 tests/fetch_corpus.py")
    else()
      # Its OWN out-dir: the compute closure drops runtime copies and commons like any
      # generation, and two rapidproto_generate targets sharing one OUT_DIR is exactly the
      # overlap the helper refuses (the hand-rolled rule this replaces shared BENCH_GEN and
      # survived only because its writes were undeclared). The helper also owns the depfile
      # (with the CMake-version/generator gating the hand rule lacked).
      set(COMPUTE_OUT "${CMAKE_CURRENT_BINARY_DIR}/generated/bench-compute")
      rapidproto_generate(rapidproto_compute_schema
        GENERATOR arena
        NAMESPACE_PREFIX rp
        PROTOS "${COMPUTE_PROTO}"
        IMPORT_DIRS "${CORPUS_DIR}/googleapis" "${CORPUS_DIR}/protobuf/src"
        OUT_DIR "${COMPUTE_OUT}")
      # The entry's generated header, named for the payload rule's file-level dependency below.
      set(COMPUTE_GEN "${COMPUTE_OUT}/google/cloud/compute/v1beta/compute.rp.hpp")

      # The payload: a synthesized Instance encoded to wire bytes at build time, so nothing
      # derived is committed and a corpus pin bump cannot leave a stale payload. The script owns
      # the protoc call so it can write atomically (a shell `>` redirect leaves a zero-byte file
      # when the encode fails) and filter protoc's lint about compute.proto's own unused import,
      # which would otherwise trip the gate's build-output warning check.
      set(COMPUTE_PAYLOAD "${COMPUTE_OUT}/compute_instance.pb")
      set(COMPUTE_PAYLOAD_SCRIPT
          "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/make_compute_payload.py")
      add_custom_command(
        OUTPUT "${COMPUTE_PAYLOAD}"
        COMMAND python3 "${COMPUTE_PAYLOAD_SCRIPT}"
                --protoc ${Protobuf_PROTOC_EXECUTABLE}
                -I${CORPUS_DIR}/googleapis -I${CORPUS_DIR}/protobuf/src
                --proto ${COMPUTE_PROTO} --out "${COMPUTE_PAYLOAD}"
        # The generated DECODER tracks the import closure via --depfile; the payload needs the
        # same, or a pin bump to an import re-generates one and not the other. COMPUTE_GEN stands
        # in for that closure (it is rebuilt when any import changes), and protoc itself is a
        # dependency so a protobuf upgrade cannot leave stale bytes.
        DEPENDS "${COMPUTE_PAYLOAD_SCRIPT}" "${COMPUTE_PROTO}" "${COMPUTE_GEN}"
                ${Protobuf_PROTOC_EXECUTABLE}
        COMMENT "make_compute_payload.py -> compute_instance.pb" VERBATIM)

      target_sources(rapidproto_arena_bench PRIVATE
        # Its own TU: measured variants sharing one re-time each other on any edit (see
        # tests/bench_arm_compute.hpp).
        tests/bench_arm_compute.cpp
        "${COMPUTE_PAYLOAD}")
      # After rapidproto_bench_schema (bench.rp.* stay with BENCH_GEN's runtime copy); the
      # compute TU includes its header by the import-relative path, unique to COMPUTE_OUT.
      # COMPUTE_OUT's own runtime drop is byte-identical to BENCH_GEN's, so the order is safe;
      # were bench.proto ever to import a WKT, its BENCH_GEN header (embedded definitions) would
      # shadow COMPUTE_OUT's (pinned-corpus definitions) -- keep the two schemas import-disjoint.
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
