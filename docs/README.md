# RapidProto documentation

These pages document RapidProto for C++. If you're new to the project, start with the
[README](../README.md) and its [quick start](../README.md#quick-start), which comes in a C++ and a
Rust version. For Rust, the documentation lives in the two crates on docs.rs:
[`rapidproto`](https://docs.rs/rapidproto) for decoding and
[`rapidproto-build`](https://docs.rs/rapidproto-build) for generating the decoders. Decoding rules,
Benchmarks and Benchmark method cover Rust as well as C++.

- [The arena decoder](arena.md): accessors and what each field kind returns, the arena and
  reusing it, capacity and depth limits for untrusted input, `decode_owned`, decode errors
- [The streaming decoder](streaming.md): a handler for each field you want, catch-all handlers,
  sub-messages and unknown fields, errors and stopping early, what a decode checks, compile errors
  for handler mistakes
- [The debug dumper](dumper.md): printing a decoded arena message as JSON-like text while
  debugging, with `--dump`, `rapidproto::dump` and `DumpOptions`
- [Decoding rules](semantics.md): malformed input, strings that aren't valid UTF-8, absent and
  required fields, enums, fields that appear more than once, unknown fields, well-known types
- [Using both models](using-both-models.md): both decoders and protoc's generated classes in one
  source file, and handing a sub-message from a streaming handler to the arena decoder
- [Decode profiles](profiles.md): leaving fields out of the arena decoder, deferring sub-messages
  until you decode their bytes, tracking unknown fields, and how to write a profile
- [CLI & CMake](integration.md): running `rapidprotoc` by hand or through `rapidproto_generate()`,
  the output directory and its copy of the runtime, the Conan recipe and vcpkg port, cross-compiling
- [Reading OpenStreetMap files](osm-pbf.md): the layout of an OSM PBF file, then a walk through
  `osmstat-arena` and `osmstat-stream`, which count what a file holds
- [One optimization at a time](optimizations.md): how a decoder reads protobuf, then the C++ arena
  decoder's seven optimizations put back one at a time and measured after each
- [Benchmarks](benchmarks.md): C++ against protoc's generated code, protozero, upb and libosmium,
  Rust against prost and four other crates, compile cost, and what reproducing the numbers takes
- [Benchmark method](benchmark-method.md): how one number is measured, the payloads and
  baselines, measurement noise, the Rust benchmark
- [Running the benchmarks](running-benchmarks.md): building and running the C++ benchmarks,
  comparing runs before and after a change, the regression check

The C++ examples are [a starter CMake project](../examples/consumer/) and the
[OSM PBF statistics](../examples/osm-pbf/) programs that the OpenStreetMap page walks through.

Elsewhere in the repository:

- [architecture.md](https://github.com/VeaaC/rapidproto/blob/main/architecture.md): how the schema
  reader, the C++ generators and the runtime work, what they guarantee, and the known limitations
- [CONTRIBUTING.md](https://github.com/VeaaC/rapidproto/blob/main/CONTRIBUTING.md): building,
  testing and submitting a change
- [SECURITY.md](https://github.com/VeaaC/rapidproto/blob/main/SECURITY.md): the threat model,
  which releases are supported, and how to report a vulnerability privately
- [CHANGELOG.md](https://github.com/VeaaC/rapidproto/blob/main/CHANGELOG.md): the compatibility
  policy and the changes in each C++ release
- [rust/README.md](https://github.com/VeaaC/rapidproto/blob/main/rust/README.md): the crates in
  the Rust workspace, the Rust examples, and running the Rust benchmark
