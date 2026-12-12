# RapidProto documentation

These pages document RapidProto for C++. If you're new to the project, start with the
[README](../README.md) and its [quick start](../README.md#quick-start), which comes in a C++ and a
Rust version. The README's [Two decoders](../README.md#two-decoders) section also helps you choose
between the arena and the streaming decoder. For Rust, the documentation lives in the two crates
on docs.rs: [`rapidproto`](https://docs.rs/rapidproto) for decoding and
[`rapidproto-build`](https://docs.rs/rapidproto-build) for generating the decoders. A few of the
pages below cover Rust as well, and their lines say so.

- [The arena decoder](arena.md): accessors and what each field kind returns, the arena and
  reusing it, capacity and depth limits for untrusted input, `decode_owned`, decode errors
- [The streaming decoder](streaming.md): handlers and catch-all handlers, sub-messages and unknown
  fields, errors and stopping early, what a decode checks, compile errors for handler mistakes
- [The debug dumper](dumper.md): printing a decoded arena message as JSON-like text while
  debugging, with `--dump`, `rapidproto::dump` and `DumpOptions`
- [Decoding rules](semantics.md): malformed input, strings that aren't valid UTF-8, absent and
  required fields, enums, fields that appear more than once, unknown fields, well-known types, for
  the C++ and the Rust decoders alike
- [Using both models](using-both-models.md): the arena and streaming decoders together, next to
  protoc's generated classes, in one source file, and handing a sub-message from a streaming
  handler to the arena decoder
- [Decode profiles](profiles.md): leaving fields out of the arena decoder, raw sub-messages you
  decode later, tracking unknown fields, and how to write a profile
- [CLI & CMake](integration.md): running `rapidprotoc` by hand or through `rapidproto_generate()`,
  the output directory and its copy of the runtime, the Conan recipe and vcpkg port, cross-compiling
- [Reading OpenStreetMap files](osm-pbf.md): the layout of an OSM PBF file, then a walk through
  `osmstat-arena` and `osmstat-stream`, which count what a file holds
- [One optimization at a time](optimizations.md): how a decoder reads protobuf, then the C++ arena
  decoder's seven optimizations and how much each one gains
- [Benchmarks](benchmarks.md): how the C++ decoders compare with protoc's generated code,
  protozero, upb and libosmium, how the Rust ones compare with prost and four other crates,
  compile cost, and how to reproduce the numbers
- [Benchmark method](benchmark-method.md): how one number is measured, the payloads and
  baselines, how much the numbers move between runs, and how the Rust benchmark is set up
- [Running the benchmarks](running-benchmarks.md): building and running the C++ benchmarks,
  comparing runs before and after a change, and the check that flags a slowdown

The C++ examples are [a starter CMake project](../examples/consumer/) and the
[OSM PBF statistics](../examples/osm-pbf/) programs that the OpenStreetMap page walks through.

Elsewhere in the repository:

- [architecture.md](https://github.com/VeaaC/rapidproto/blob/main/architecture.md): how the schema
  reader, the C++ generators and the runtime work, what they guarantee, and the known limitations
- [CONTRIBUTING.md](https://github.com/VeaaC/rapidproto/blob/main/CONTRIBUTING.md): building,
  testing and submitting a change
- [SECURITY.md](https://github.com/VeaaC/rapidproto/blob/main/SECURITY.md): how to report a
  vulnerability privately, the supported releases, and the threat model
- [CHANGELOG.md](https://github.com/VeaaC/rapidproto/blob/main/CHANGELOG.md): the compatibility
  policy and the changes in each C++ release
- [rust/README.md](https://github.com/VeaaC/rapidproto/blob/main/rust/README.md): the crates in
  the Cargo workspace, their examples, and running the Rust benchmark
