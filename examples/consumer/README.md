# A starter CMake project

This directory is a small C++ project that generates RapidProto decoders from a two-file schema
and builds two programs with them. Build it as it stands, or copy it to start a project of your
own.

The example is part of RapidProto's own build whenever the tests are on, as they are by default.
From the repository root, build the two programs and let CTest run them:

```sh
cmake --preset release
cmake --build --preset release --target rapidproto_example_consumer rapidproto_example_lean
ctest --test-dir build/release -R rapidproto_example
```

Each program prints what it checked:

```console
$ build/release/examples/consumer/rapidproto_example_consumer
consumer: truncated input rejected (truncated varint at offset 5)
consumer: arena and streaming agree on demo.Shape (one source file, shared Kind)
$ build/release/examples/consumer/rapidproto_example_lean
lean consumer: dropped sides skipped, raw origin decoded on demand (3,4)
```

## What the programs show

The schema is
[`proto/message.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/proto/message.proto).
Its `Shape` message has a `Point` field, and `Point` lives in
[`proto/types.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/proto/types.proto),
which `message.proto` imports.

[`main.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/main.cpp) decodes a
20-byte `Shape`, encoded by hand, with both decoders in one source file. It reads the arena
decoder's message through accessors and the streaming decoder's fields in handlers. Its `origin`
handler
[passes the sub-message to the arena decoder](../../docs/using-both-models.md#passing-a-sub-message-to-the-arena-decoder)
in the middle of the streaming decode. Both decoders use the same C++ type for the `Kind` enum.

[`lean_main.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/lean_main.cpp)
decodes the same message through the [decode profile](../../docs/profiles.md) in
[`lean.modes`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/lean.modes). Its
decoders come from a second `rapidproto_generate()` target, which writes them to
[a directory of their own](../../docs/profiles.md#several-profiles-in-one-program). The profile
drops `sides`, so the profiled `Shape` has no `sides()` to call. It keeps `origin` as raw bytes
borrowed from the input, and `lean_main.cpp` decodes them into a `Point` only when it needs one.

## Starting your own project

[`CMakeLists.txt`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/CMakeLists.txt)
calls [`rapidproto_generate()`](../../docs/integration.md#cmake-integration) once for each set of
decoders, and each program links the target that call creates. The first call and its program:

```cmake
rapidproto_generate(rapidproto_example_schema
  GENERATOR both
  PROTOS ${CMAKE_CURRENT_SOURCE_DIR}/proto/message.proto
  IMPORT_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/proto)

add_executable(rapidproto_example_consumer main.cpp)
target_compile_features(rapidproto_example_consumer PRIVATE cxx_std_17)
target_link_libraries(rapidproto_example_consumer PRIVATE rapidproto_example_schema)
```

In a copy, point `PROTOS` and `IMPORT_DIRS` at your own schemas and rename the targets and source
files. The generated headers are named after the schema files, so `main.cpp` includes
`message.rp.hpp` and `message.rp.stream.hpp`. If you don't need a decode profile, drop the second
`rapidproto_generate()` call and the program that uses it. The project needs CMake 3.21 or newer
and a C++17 compiler.

When you configure `CMakeLists.txt` on its own, as you would a copy, its first block sets up the
project and finds an installed RapidProto with `find_package()`. Inside RapidProto's build that
block is skipped. To build the example against an installed RapidProto, run `cmake --install` on
the build above and point the example at the prefix:

```sh
cmake --install build/release --prefix <prefix>
cmake -S examples/consumer -B build/consumer-installed -DCMAKE_PREFIX_PATH=<prefix>
cmake --build build/consumer-installed && ctest --test-dir build/consumer-installed
```

If you'd rather not install RapidProto,
[Getting the helper](../../docs/integration.md#getting-the-helper) shows the FetchContent lines
that take the `find_package()` call's place. Either way, the example on the main branch can use
functions that no release has yet, so to build it against a release, installed or fetched, take
the example from that release's tag.
