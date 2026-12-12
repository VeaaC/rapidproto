# A starter CMake project

This directory is a small C++ project that generates RapidProto decoders and builds two programs
with them. Build it as it stands, or copy its
[`CMakeLists.txt`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/CMakeLists.txt)
to start a project of your own. The file calls
[`rapidproto_generate()`](../../docs/integration.md#cmake-integration) on
[`proto/message.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/proto/message.proto).
Its `Shape` message has a `Point` field, and `Point` lives in
[`proto/types.proto`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/proto/types.proto),
which `message.proto` imports.
[`main.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/main.cpp) decodes a
20-byte `Shape`, encoded by hand, with both decoders in one source file. It reads the arena
decoder's message through accessors and the streaming decoder's fields in handlers, and its
`origin` handler
[passes the sub-message to the arena decoder](../../docs/using-both-models.md#passing-a-sub-message-to-the-arena-decoder)
in the middle of the streaming decode. Both decoders share one C++ type for the `Kind` enum.

[`lean_main.cpp`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/lean_main.cpp)
decodes the same message through the [decode profile](../../docs/profiles.md) in
[`lean.modes`](https://github.com/VeaaC/rapidproto/blob/main/examples/consumer/lean.modes). Its
decoders come from a second `rapidproto_generate()` target, which writes them to
[a directory of their own](../../docs/profiles.md#several-profiles-in-one-program). The profile
drops `sides`, so the profiled `Shape` has no `sides()` to call. It keeps `origin` as raw
bytes borrowed from the input, and `lean_main.cpp` decodes them into a `Point` only when it needs
one.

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

## Building against an installed RapidProto

`CMakeLists.txt` also builds as a top-level project, which is how it runs once you've copied it.
Its first block then sets up the project and finds the installed RapidProto with `find_package()`;
inside RapidProto's build that block is skipped. After the build above, install RapidProto to a
prefix and point the example at it:

```sh
cmake --install build/release --prefix <prefix>
cmake -S examples/consumer -B build/consumer-installed -DCMAKE_PREFIX_PATH=<prefix>
cmake --build build/consumer-installed && ctest --test-dir build/consumer-installed
```

The example on the main branch can use functions that no release has yet. To build it against an
[installed release](../../docs/integration.md#getting-the-helper), take the example from that
release's tag.
