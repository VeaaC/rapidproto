# Part I: Overview

RapidProto generates Protobuf decoders for C++ and Rust from `.proto` schemas. The C++ output is a
set of headers that needs nothing linked, only the output directory on the include path
([docs/integration.md](docs/integration.md#the-output-directory)). The Rust output is one `.rs`
file, written during the build and included into a module. Part I of this page gives the terms,
where the code lives, and the rules and invariants any change has to keep. Part II takes the
subsystems one at a time and points into the source comments that hold the detail. How to use
RapidProto is in the [README](README.md) and the [manual](docs/README.md).

Each language gets two decoders from one schema. The [streaming decoder](docs/streaming.md) reads
the input once and calls a handler for each field you asked for, without building a message. The
[arena decoder](docs/arena.md) decodes the whole message into an arena and gives you accessors to
read it. It was built to beat protobuf's C++ code with `google::protobuf::Arena` on decode time and
memory; [docs/benchmarks.md](docs/benchmarks.md) has the measurements. In C++, `rapidprotoc` runs
the schema reader once and writes the decoders you select. With `--dump` it adds a
[debug dumper](docs/dumper.md) that prints a decoded arena message as JSON-like text. In Rust, the
`rapidproto-build` crate runs the same schema reader and the Rust generator from a build script,
or from a shell as the `rapidproto-rust` command.

```
.proto files
    │  resolve(): lex() and parse_file() each file, follow its imports
    ▼
ResolvedFileSet                     one FileNode per file, imports first
    │  analyze(): features, full names, type resolution, options
    ▼
ResolvedFileSet + SymbolTable       the analyzed AST
    │
    ├── rapidprotoc
    │     ├── streamgen ──► <stem>.rp.stream.hpp ──┐
    │     ├── arenagen ───► <stem>.rp.hpp ─────────┴──► both include <stem>.rp.common.hpp
    │     └── dumpgen ────► <stem>.rp.dump.hpp           (with --dump)
    │     runtime: rapidproto/runtime.hpp, arena_runtime.hpp, dump_runtime.hpp
    │
    └── rapidproto-build, rapidproto-rust
          └── rustgen ────► one .rs file for the whole import closure
          runtime: the rapidproto crate
```

## Terms

The schema reader is the lexer, the parser, the import resolver and the semantic passes. It turns
`.proto` text into the analyzed AST, a `ResolvedFileSet` with the `SymbolTable` built over it.
It's the one place where "parse" is the right verb.

A generator writes code from the analyzed AST. The four generator libraries are `streamgen`,
`arenagen`, `dumpgen` and `rustgen`; `rapidprotoc` drives the first three, `rapidproto-build` the
fourth. A decoder is a generated type such as `rp::arena::pkg::Msg` or `rp::stream::pkg::Msg`,
with an entry point that's always called `decode`. The code also calls the arena and streaming
decoders the two models (`model_namespace`), though "the two decoders" usually reads better. The
runtime is what generated code depends on. For C++ that's three headers `rapidprotoc` copies
beside its output, for Rust the `rapidproto` crate.

## Source layout

How to build, test and regenerate goldens is in [CONTRIBUTING.md](CONTRIBUTING.md), and how to run
the benchmarks in [docs/running-benchmarks.md](docs/running-benchmarks.md).

- [`include/rapidproto/`](include/rapidproto/): headers, with the schema reader's at the top level
  and the generators' in subdirectories. Only the three runtime headers are installed and copied
  into generated output.
- [`src/`](src/): the implementations, plus [`rapidprotoc/main.cpp`](src/rapidprotoc/main.cpp) for
  the command and [`main.cpp`](src/main.cpp) for the `rapidproto_cli` schema summary.
- [`tests/`](tests/): the Catch2 suite, goldens, fixtures, fuzzers, the
  [differential test](tests/differential.py), the benchmarks and their scripts.
- [`rust/`](rust/README.md): the Cargo workspace with the `rapidproto` runtime crate,
  `rapidproto-build` and the Rust golden tests.
- [`examples/`](examples/): a C++ starter project in `consumer/`, which the gate builds and runs,
  and two OSM programs in `osm-pbf/`.
- [`docs/`](docs/README.md): the user manual, published to GitHub Pages.
- [`cmake/`](cmake/): [`embed_runtime.cmake`](cmake/embed_runtime.cmake),
  [`rapidproto-generate.cmake`](cmake/rapidproto-generate.cmake) and the package config template.
- [`wellknown/`](wellknown/): the vendored well-known-type schemas and
  [`embed_wellknown.py`](wellknown/embed_wellknown.py), which writes
  `src/wellknown_generated.cpp`.
- [`ports/rapidproto/`](ports/rapidproto/), [`conanfile.py`](conanfile.py) and
  [`test_package/`](test_package/): the vcpkg port and the Conan recipe
  ([package managers](docs/integration.md#package-managers)).
- [`.github/`](.github/): the workflows. [`ci.yml`](.github/workflows/ci.yml) runs the gate and
  [`rust-ci.yml`](.github/workflows/rust-ci.yml) the Rust jobs.
- The root: [`check.sh`](check.sh) (the gate) and [`CMakePresets.json`](CMakePresets.json) with the
  presets `gcc`, `clang`, `default` and `release`.

## Rules

RapidProto only decodes. There's no encoder or JSON codec, and a decoded message is read-only
([README](README.md#when-not-to-use-rapidproto)). The only generated code that writes a message out
is the C++ debug dumper and, in Rust, the `Debug` impls and the opt-in serde `Serialize`.

The schema is trusted. Output is promised correct only for schemas protoc accepts
([SECURITY.md](SECURITY.md#threat-model)). The schema reader leaves protoc's own checks to protoc
and doesn't look for duplicate field numbers, range violations or a first enum value other than
zero. It does refuse what it couldn't generate correct code for: a name defined twice, an
extension number used twice for one extendee, an invalid map key type, an extension of a scalar or
an enum, an unknown or invisible type, an unknown edition, a missing import and an import cycle.
Interpreting a numeric literal never fails, because literals are trusted to be in range. An integer
past 64 bits becomes a double; a float that overflows saturates. Options are interpreted without
reading `descriptor.proto`, which ships among the embedded well-known types only so that schemas
importing it resolve.

Trusting the schema still doesn't allow a crash. The `fuzz_parser` fuzzer tests that the schema
reader answers every malformed schema with a diagnostic. Declarations and option literals nest at
most 50 deep (`kMaxParseDepth`), import chains at most 100 (`kMaxImportDepth`). SECURITY.md treats
a schema that crashes the generator as an ordinary bug, reported in public.

Decoders treat their input as untrusted. A decode checks what it reads and fails with an error on
[malformed input](docs/semantics.md#malformed-input), but not every decode reads every byte. The
streaming decoder skips packed fields and map entries without a handler, along with sub-messages
no handler decodes. The arena decoder reads every field except those a profile drops or keeps raw,
which it steps over. Given enough stack, malformed input never causes undefined behavior; the
decoders are fuzzed under ASan and UBSan. The arena decoder fails past 100 nested sub-messages and
groups (`kMaxDecodeDepth`, or `MAX_DECODE_DEPTH` in Rust) and the wire reader past 100 nested
groups (`kMaxGroupDepth`). Streaming sub-messages have no depth limit, so a handler that recurses
has to count. Values aren't range-checked. An `int32` keeps the low 32 bits of what it reads, a
`bool` sent as 2 is true, and an over-long varint of up to ten bytes decodes like the short form.

## Invariants

A change has to keep each of these true.

- AST nodes are plain copyable, movable structs. Copies are deep and moves leave nothing
  dangling, recursive option values included ([ast.hpp](include/rapidproto/ast.hpp)).
- AST offsets are bytes, while parser errors carry token indices. `parse_source` in
  [src/resolver.cpp](src/resolver.cpp) turns an error's token index into a byte offset.
- The `SymbolTable`'s `messages`, `enums` and `extensions` point into the node vectors of
  `file_set`. A pass after `resolve_types` may edit nodes in place but must never reallocate a
  node vector. Moving `file_set` keeps the pointers valid, which is how `cli::resolve_and_analyze`
  returns the set and the table together by value.
- A grammar rule that loops over a choice of rich branches (`message_element`, `file_element`,
  the lexer's token alternatives), and any deep branch feeding one, is a plain function
  `Range<I> -> Result<Parsed<O, I>>`. As an `auto` combinator its type would be spelled into the
  name of every enclosing template instantiation, giving megabyte symbols and gigabytes of
  `.debug_str`. `MessageElement` is a wrapper struct for the same reason. The comments in
  [src/parser.cpp](src/parser.cpp) give the details.
- Everything in an arena is trivially destructible, so `reset()` only rewinds a pointer.
  Generated headers and `Arena::create` enforce it at compile time, and `ArenaString` qualifies
  because it borrows from the input ([arena_runtime.hpp](include/rapidproto/arena_runtime.hpp)).
- An active [decode profile](docs/profiles.md#several-profiles-in-one-program) wraps every arena
  class in `inline namespace rp_modes_<id>`, with the id hashed from the profile's entries. Code
  built with different profiles then fails to link instead of breaking the one-definition rule.
  The common header stays outside that namespace, which lets a profiled arena header work beside
  the streaming header. [modes.hpp](include/rapidproto/arenagen/modes.hpp) defines the id.
- A model's output is the same bytes whether it's generated alone or beside the other.
  [tests/test_coexistence.cpp](tests/test_coexistence.cpp) and
  [tests/test_common_header.cpp](tests/test_common_header.cpp) check it.
- Each runtime header is embedded as text in its generator library by
  [cmake/embed_runtime.cmake](cmake/embed_runtime.cmake), so the copy a run writes to
  `<out-dir>/rapidproto/` always matches the source. A file there that already holds the same
  bytes is left alone, modification time included.
- [`rust/rapidproto-build/cpp/`](rust/rapidproto-build/cpp/) and
  [`rust/rapidproto-build/wasm/rustgen.wasm`](rust/rapidproto-build/wasm/rustgen.wasm) are
  committed copies of the generator and must match the sources, which CI checks.

## Subsystem map

- [Schema reader](#schema-reader), at the top level of `src/` and `include/rapidproto/`: `.proto`
  text to the analyzed AST. What affects decoding becomes typed fields. Custom options, reserved
  ranges, extension ranges and `extend` blocks are kept raw, and services are dropped.
- [Wire reader](#wire-reader), `runtime.hpp`: reads the wire format without a schema for every
  generated C++ decoder.
- [Shared code generation](#shared-code-generation), `codegen/` and `cli/`: the printer, the C++
  name table, the common header, the decode loop both C++ decoders run, and `rapidprotoc`'s
  driver.
- [Streaming generator](#streaming-generator), `streamgen/`: writes `<stem>.rp.stream.hpp` and
  its compile-time handler dispatch.
- [Arena generator](#arena-generator), `arenagen/`: writes `<stem>.rp.hpp`. Its layout planner
  decides each message's storage, for the dumper and the Rust generator too.
- [Debug dumper](#debug-dumper), `dumpgen/`: writes `<stem>.rp.dump.hpp` over the arena
  accessors. `--dump` implies `--arena`.
- [Rust generator](#rust-generator), `rustgen/` and `rust/rapidproto-build/`: writes the Rust
  decoders, run natively or as WebAssembly.
- [Coexistence](#coexistence): a root namespace per model and one common header let both C++
  decoders of a schema share a translation unit.
- The runtimes: three C++ headers, each described with the subsystem that uses it, and the
  `rapidproto` crate.

# Part II: Reference

[Schema reader](#schema-reader) · [Wire reader](#wire-reader) ·
[Shared code generation](#shared-code-generation) · [Streaming generator](#streaming-generator) ·
[Arena generator](#arena-generator) · [Debug dumper](#debug-dumper) ·
[Rust generator](#rust-generator) · [Coexistence](#coexistence) ·
[Known limitations and non-goals](#known-limitations-and-non-goals)

## Schema reader

The schema reader runs in two calls. Each returns a `Result<T>` and stops at the first error.
[`resolve()`](include/rapidproto/resolver.hpp) reads the entry files and their transitive imports,
lexing and parsing each one, and returns a `ResolvedFileSet` with imports first. It looks for an
import in the `-I` directories, then among the embedded well-known types. The Rust generator
passes an in-memory `source_provider` instead of the disk.
[`analyze()`](include/rapidproto/resolve.hpp) then runs four passes in place, feature resolution,
full names, type resolution and option interpretation, and returns the `SymbolTable` along with
any warnings.

Each stage is documented in its header: [lexer.hpp](include/rapidproto/lexer.hpp),
[ast.hpp](include/rapidproto/ast.hpp), [parser.hpp](include/rapidproto/parser.hpp),
resolver.hpp, resolve.hpp and [features.hpp](include/rapidproto/features.hpp). The parser is
built from combinators that return `Result<T>`.
[combinators.hpp](include/rapidproto/combinators.hpp) describes each one, and
[result.hpp](include/rapidproto/result.hpp) and [range.hpp](include/rapidproto/range.hpp) explain
the idiom.

Type resolution in [src/resolve.cpp](src/resolve.cpp) looks a name up from the innermost scope
outward, and a leading dot makes it absolute. A file sees its own types, those of its direct
imports (weak ones included, `import option` ones not) and the public-import closure of those. An
unknown type is an error, and so is an invisible one, whose message names the file to import. The
pass also fixes up message fields. An `Implicit` message field becomes `Explicit` and a repeated
one `Expanded`. Enum fields keep their syntax or feature default.

[src/interpret.cpp](src/interpret.cpp) reads `[packed]` and `[default]` into typed fields and
keeps every option raw as well. `[default]` is read in any syntax, though the decoders don't apply
it. `message_set_wire_format = true` only draws a warning.

`rapidproto_cli`, built from [src/main.cpp](src/main.cpp), runs both calls on one entry file and
prints statistics. It's built with the strict warnings and formatted, but clang-tidy skips it.

### Presence, encoding and enum openness

The parser sets presence and repeated encoding for proto2 and proto3, the feature pass sets them
for editions, and the fixup has the last word on message fields. A singular field's presence:

| Syntax | Scalar or enum | `optional` | Message | `required` | Oneof member |
|---|---|---|---|---|---|
| proto2 | Explicit | Explicit | Explicit | Required | Explicit |
| proto3 | Implicit | Explicit | Explicit (fixup) | protoc rejects | Explicit |
| editions | `field_presence`, default Explicit | protoc rejects | Explicit (fixup) | `LEGACY_REQUIRED` | Explicit |

Where protoc rejects a label, the parser accepts it anyway. In proto3 `required` gives Required,
and in editions the feature overwrites the label. A repeated field's encoding:

| Element type | proto2 | proto3 | editions |
|---|---|---|---|
| Numeric scalar, bool | Expanded | Packed | `repeated_field_encoding`, default Packed |
| Enum | Expanded | Packed | `repeated_field_encoding`, default Packed |
| String, bytes | Expanded | Expanded | Expanded |
| Message, group | Expanded | Expanded | Expanded (fixup) |

`[packed]` overrides it for numeric scalars and enums. The streaming and arena generators only use
the encoding to pick which wire form to check for first, since both forms decode. The Rust
generator ignores it.

Enums are closed in proto2 and open in proto3. In editions `enum_type` decides, open by default
and inherited from the file and message scope. The editions feature
`message_encoding = DELIMITED` gives a message field the group wire format, which groups always
have. The streaming, arena and Rust generators read it.

The known editions are 2023 and 2024, and any other is an error. Both have the same defaults,
built into [src/features.cpp](src/features.cpp).

| Feature | Default in 2023 and 2024 |
|---|---|
| `field_presence` | `EXPLICIT` |
| `enum_type` | `OPEN` |
| `repeated_field_encoding` | `PACKED` |
| `message_encoding` | `LENGTH_PREFIXED` |
| `utf8_validation` | `VERIFY`, carried but not stored |

As of protobuf v35, no feature that affects decoding changes its default after 2023. Before adding
an edition to the known list, check its defaults against this table.

## Wire reader

[include/rapidproto/runtime.hpp](include/rapidproto/runtime.hpp) reads the wire format without
knowing the schema. It yields a field number, a wire type and a raw value, and leaves zigzag
decoding, float bit-casts, packed splitting and presence to the caller. A varint overflow,
truncation, a length past the end, a reserved wire type or a group mismatch fails with a
`WireError`. The reads are free functions in `rapidproto::wire` that take `(p, end, out, err)` and
return the advanced pointer, or `nullptr` on failure. The header also holds the streaming
decoders' dispatch support. It defines `RP_FLATTEN` and `RP_NOINLINE` for the
[flatten budget](#tuned-constants) unless the including file already has. The Rust runtime's wire
reader is [rust/rapidproto/src/wire.rs](rust/rapidproto/src/wire.rs).

## Shared code generation

Code that no single generator owns lives in
[include/rapidproto/codegen/](include/rapidproto/codegen/). The streaming and arena generators
don't depend on each other, but the debug dumper and the Rust generator link the arena generator.

- [printer.hpp](include/rapidproto/codegen/printer.hpp): `Printer`, the `$name$` template printer
  all four generators use.
- [naming.hpp](include/rapidproto/codegen/naming.hpp) and
  [src/codegen/naming.cpp](src/codegen/naming.cpp): `CppNameTable`, which gives every full name
  and struct member a collision-free C++ identifier, rooted at `::` under the `--namespace-prefix`
  and model roots. The Rust generator shares its `dedup_suffix`.
- [wire.hpp](include/rapidproto/codegen/wire.hpp): per-scalar wire facts and packed-kernel
  functors for the streaming and arena generators.
- [emit.hpp](include/rapidproto/codegen/emit.hpp): enum value naming, the common header and its
  enum mirror, the dispatch guards and the decode loop's shape.
- [cli/driver.hpp](include/rapidproto/cli/driver.hpp): `rapidprotoc`'s flag parsing,
  `resolve_and_analyze`, output planning and file writing.

Both C++ decoders run one decode loop, which emit.hpp writes around each generator's per-field
body. The loop uses [field-order threading](docs/optimizations.md#field-order-threading). After
each field it checks whether the next tag belongs to the next field in number order, and when that
probe misses it falls back to the hub, a `switch` on the first tag byte. The comments in emit.hpp
give the probe order and the fields that can't be threaded.

The generators take no symbol table. They reach other types through the name table and the
layouts, and the `SymbolTable`'s index serves the layout planner and the profile resolver.

### Build targets

| Target | Contents | Links |
|---|---|---|
| `rapidproto`, interface | `include/` and the generated `version.hpp` | |
| `rapidproto_runtime`, installed as `rapidproto::runtime`, interface | the three runtime headers | |
| `rapidproto_lib` | the schema reader: lexer, parser, resolver, features, resolve, interpret, source, `wellknown_generated` | `rapidproto` |
| `rapidproto_cli` | `src/main.cpp` | `rapidproto_lib` |
| `rapidproto_codegen_lib` | `naming.cpp` and the embedded `runtime.hpp` | `rapidproto` |
| `rapidproto_streamgen_lib` | the streaming generator | `rapidproto_lib`, `rapidproto_codegen_lib` |
| `rapidproto_arenagen_lib` | layout planner, profiles, arena generator, embedded `arena_runtime.hpp` | `rapidproto_lib`, `rapidproto_codegen_lib` |
| `rapidproto_dumpgen_lib` | the dumper and the embedded `dump_runtime.hpp` | `rapidproto_lib`, `rapidproto_codegen_lib`, `rapidproto_arenagen_lib` (public) |
| `rapidprotoc`, installed as `rapidproto::rapidprotoc` | `src/rapidprotoc/main.cpp` | the streamgen, arenagen and dumpgen libraries |
| `rapidproto_rustgen_lib`, tests only | the Rust generator's `generator.cpp` and `frame.cpp` | `rapidproto_lib`, `rapidproto_codegen_lib`, `rapidproto_arenagen_lib` |

The wire reader is header-only, in the interface targets. The dumper links the arena generator
publicly because its public header takes a `LayoutSet`. Only the test executables link
`rapidproto_rustgen_lib`.

## Streaming generator

[src/streamgen/generator.cpp](src/streamgen/generator.cpp) writes `<stem>.rp.stream.hpp`.
[docs/streaming.md](docs/streaming.md) documents the API and the
[compile errors](docs/streaming.md#compile-errors) a wrong handler gets. Dispatch is settled at
compile time, through the decode loop, an `if constexpr` filter and `static_assert`s, with no
allocation, `std::function` or virtual call. The support code is in
[runtime.hpp](include/rapidproto/runtime.hpp), and `emit_dispatch_guards` writes the guards.
After a change to dispatch, run [tests/streamgen_compile_bench.sh](tests/streamgen_compile_bench.sh)
by hand to see its compile-time cost. The gate runs the script only with `--check`.

Each message's `decode()` is defined out of line after all the struct shells. A message-typed
field is then complete where its decode compiles, even when its type is declared later or the
types form a cycle.

## Arena generator

[src/arenagen/](src/arenagen/) writes `<stem>.rp.hpp`. Its user API is in
[docs/arena.md](docs/arena.md), and the runtime types are documented in
[arena_runtime.hpp](include/rapidproto/arena_runtime.hpp). For profiles, users read
[docs/profiles.md](docs/profiles.md), and contributors read
[modes.hpp](include/rapidproto/arenagen/modes.hpp) for how the generator resolves them.

### Layout planner

[layout.hpp](include/rapidproto/arenagen/layout.hpp) and
[src/arenagen/layout.cpp](src/arenagen/layout.cpp) plan each message's storage without writing
code. A `MessageLayout` holds each field's kind (`InlineScalar` through `Raw`), the member order,
the presence and bool mask, the fixed-size analysis that decides which sub-messages are stored
inline, and the flatten-budget mark. Tests print the plans as text and compare them with the
goldens in [tests/arena_layout_golden/](tests/arena_layout_golden/). Every decision can be
reviewed there before any C++ is written. The debug dumper and the Rust generator use the same plan.

### Decode bodies

[src/arenagen/generator.cpp](src/arenagen/generator.cpp) is a flat set of small free `emit_*`
functions. Each takes an `Emit` bundle with the `Printer`, `CppNameTable`, `LayoutSet` and
`SynthNames`. `SynthNames` holds the names the generator
invents for each file, such as `<Map>Entry` and the oneof visit-tag struct.
[arenagen/generator.hpp](include/rapidproto/arenagen/generator.hpp) explains how it divides the
naming with `CppNameTable`.

Every message gets a private `rp_decode_into`, the wire loop that fills a message already
allocated. The public `decode()` allocates the message and calls it through the
`arena_detail::decode_into` forwarder. All class shells come before the first `rp_decode_into`, so
forward and cyclic references are complete where they're used. A decode body is assembled from
per-field code that `emit_singular_arm`, `emit_repeated_arm`, `emit_map_arm` and `emit_raw_arm`
write. `emit_oneof_arm` is left only for oneof members the loop can't thread, such as groups and
fields numbered past 2047. Repeated fields grow in one pass, and required fields are tracked in
`rp_req`, a local bit set.

### Decode profiles

`resolve_field_modes` in modes.hpp validates a profile against the analyzed set and resolves it. A
dropped field gets no storage, accessor or decode code, but the decoder still checks it while
skipping it. A raw field keeps a message field's payload as a view that borrows from the input.
Unknown-field tracking takes one bit in the presence mask.

### Tuned constants

These values were tuned with [tests/bench_arena.cpp](tests/bench_arena.cpp), using the method in
[docs/benchmark-method.md](docs/benchmark-method.md). The arena's chunk cap `kMaxChunk` (96 KiB,
in arena_runtime.hpp) and the 16-byte limit for storing a sub-message inline (in layout.hpp) were
swept with bench_arena.cpp, whose comment has the numbers.

The flatten budget is 4 decode arms (`LayoutOptions::flatten_budget`). A decode arm is the code one
field, map field or oneof member adds to a decode body. The budget decides which message decoders
the layout planner marks to stay out of line rather than be inlined into their callers. A smaller
budget means less forced inlining and shorter compiles. The comment in layout.hpp explains the
mechanism, the totals and the known gap, and layout.cpp applies the budget.

The budget comes from a sample of eight googleapis schemas with 1 to 288 messages each,
`google/{ads/googleads/v21/services/reach_plan_service, cloud/dialogflow/v2/session,
cloud/aiplatform/v1/prediction_service, container/v1beta1/cluster_service, rpc/status,
type/datetime, longrunning/operations, api/httpbody}.proto`, with every decoder of a schema in one
translation unit, built with g++-13 `-O3 -DNDEBUG`. The total compile time was 185 s at a budget
of 4, 220 s at 8, at least 329 s at 32 and over 430 s unbounded. The last two totals are censored
at different caps. At 32, one schema hadn't finished after 240 s. Unbounded, two schemas were
stopped at 120 s; one of them alone needs over 280 s. Throughput showed no regression. The
benchmarks that measured slower decode only leaf messages, whose code is the same at every budget.
Comparisons across builds carry too much
[placement noise](docs/benchmark-method.md#code-placement), about 6.5%, to give a figure.

## Debug dumper

[src/dumpgen/generator.cpp](src/dumpgen/generator.cpp) writes `<stem>.rp.dump.hpp`, and
[docs/dumper.md](docs/dumper.md) describes the output. The generator takes the arena header's
`CppNameTable` and `LayoutSet` and derives `SynthNames` from them. That way it uses the arena
header's identifiers. It reads through the arena accessors and changes nothing in the arena
runtime.
Its internals sit in an `rp_dump_detail` namespace per file. `rapidproto::dump` dispatches through
`dumper<T>` specializations, and recursive calls are fully qualified because argument-dependent
lookup doesn't search a sub-namespace. [dump_runtime.hpp](include/rapidproto/dump_runtime.hpp)
formats every value itself, so the output doesn't depend on the stream's locale or flags.

## Rust generator

The Rust generator lives in [src/rustgen/](src/rustgen/), with headers in
[include/rapidproto/rustgen/](include/rapidproto/rustgen/), and the code it writes depends only on
the `rapidproto` crate. The golden tests and the build both go through
[pipeline.hpp](include/rapidproto/rustgen/pipeline.hpp). It plans layouts with the arena layout
planner and writes the whole import closure as one `.rs` module tree with `common`, `arena` and
`stream` trees. [generator.hpp](include/rapidproto/rustgen/generator.hpp) describes the tree,
including the `rp_check` module that fails the build on a runtime version mismatch. Profiles go
through the arena generator's `resolve_field_modes`, and a decoder with the flatten-budget mark
gets `#[inline(never)]`. Because Rust has no `goto`, threading becomes a straight-line prologue
that checks the threadable fields in number order before the general loop. The comments in
[generator.cpp](src/rustgen/generator.cpp) say which fields it covers.

[rapidproto-build](rust/rapidproto-build/) sends the generator a request frame with the sources,
profiles and flags, laid out in [frame.hpp](include/rapidproto/rustgen/frame.hpp), and gets back a
status, warnings and code. Its [build.rs](rust/rapidproto-build/build.rs) compiles the committed
C++ copy in `cpp/` and calls it through [native_entry.cpp](src/rustgen/native_entry.cpp). If that
fails and the default `wasm` feature is on, it warns and runs `wasm/rustgen.wasm`, built from
[wasm_entry.cpp](src/rustgen/wasm_entry.cpp), in wasmi. Both must write the same bytes for the
same frame, which [tests/goldens.rs](rust/rapidproto-build/tests/goldens.rs) checks.
`build-wasm.sh` refreshes both copies after a generator change, as
[CONTRIBUTING.md](CONTRIBUTING.md#rust) describes. The `rapidproto-rust` command uses only
`Config`'s public methods.

[tests/test_rustgen.cpp](tests/test_rustgen.cpp) pins the Rust goldens in
[rust/rustgen-golden/goldens/](rust/rustgen-golden/goldens/), which the `rustgen-golden` crate
compiles and tests. The differential test also runs the Rust arena decoder when cargo is
installed. A change to the C++ code can break either.

## Coexistence

`rapidprotoc` can write both C++ decoders for one schema into headers that compile together in one
translation unit. [docs/using-both-models.md](docs/using-both-models.md) is the user's guide, and
[examples/consumer/main.cpp](examples/consumer/main.cpp), which the gate runs, decodes the same
bytes with both.

Each model has its own root namespace, `<prefix>::arena::<pkg>::Msg` or
`<prefix>::stream::<pkg>::Msg`, set through `model_namespace` on the name table. With the root
above the package, the generator adds no name to the package's scope, and a type of any name,
`stream` included, can't collide with it. The roots also keep the `.rp.hpp` apart from protoc's
`.pb.h`, with one exception described under
[next to protoc-generated code](docs/using-both-models.md#next-to-protoc-generated-code).

Enums are written once per schema, by `codegen::emit_common_header`, to `<stem>.rp.common.hpp`
under `<prefix>::common::<pkg>`. Both decoder headers include it with `// IWYU pragma: export` and
alias each enum, which makes both names one type. A nested enum lives in a namespace that mirrors
the message nesting (`rp::common::pkg::Msg::Kind`) and is aliased back into each class. The mirror
reuses the model's identifiers and needs no second dedup. It's made of namespaces because a
namespace can't be named as a type. [src/rapidprotoc/main.cpp](src/rapidprotoc/main.cpp) builds
the arena name table even for a streaming-only run, because the common header takes its names from
it.

## Known limitations and non-goals

These are out of scope, or behave differently from protobuf.

- Serialization and JSON are out of scope, as the [Rules](#rules) say. `json_format` and
  `json_name` are never read.
- gRPC is out of scope. The parser skips `service` and `rpc` definitions.
- `extend` blocks go into the `SymbolTable`'s extension registry, kept for a later typed API, but
  no generator writes extension accessors. An extension arrives as an unknown field. The streaming
  decoders pass it to the unknown handler and the arena decoders skip it, in C++ and in Rust.
- A message with `message_set_wire_format = true` decodes as unknown fields
  ([unknown fields](docs/semantics.md#unknown-fields)).
- Options stay raw, as a text-format value tree, except `packed`, `features.*` and proto2
  `default`.
- The arena decoder skips unknown fields. A profile can record whether a message had any and
  nothing more ([docs/profiles.md](docs/profiles.md#unknown-fields)).
- The dumper prints a well-known type as plain fields, with no JSON form. It shows that a message
  had unknown fields without showing them ([what it prints](docs/dumper.md#what-it-prints)).
- A singular sub-message that appears twice fails the arena decode, where protobuf merges the two
  ([docs/semantics.md](docs/semantics.md#fields-that-appear-more-than-once)).
- Closed enums decode as open. The schema reader resolves `EnumOpenness`, but no generator reads
  it ([enums](docs/semantics.md#enums)).
- Type resolution searches scopes progressively, where protobuf binds the first name component.
  Valid input resolves the same way, and the shadowing cases protoc rejects go undiagnosed.
- The parser accepts more than protoc. It takes `optional` and `required` in editions, `extend` in
  proto3, and `import option`, `export` and `local` in any syntax. A `group` needs no label, its
  name needn't start with a capital, and it isn't limited to proto2. A `group G` beside a field
  `g` gets deduped where protoc refuses it (the generator names them `g` and `g_`). An empty oneof
  passes too. A oneof body otherwise matches the spec, since `OneofGroupDecl` has no slot for a
  label.

These are worth fixing if the schema reader ever stops trusting protoc.

- A missing `weak` import is an error. protoc treats it as optional.
- A hex or octal integer literal past `uint64` becomes the wrong float. It goes through the float
  parser, which reads hex differently in each standard library. Decimal overflow comes out right.
- An octal escape above `\377` loses bit 8.
- Text-format `-someident` is refused, because a sign is accepted only before a number.
- The checks the schema reader leaves to protoc would go in a `validate(FileSet)` pass. No such
  pass exists yet.

These were tried and declined.

- Sizing repeated fields in two passes. It brought memory down to about 35% of protoc's, but
  decoding took about 65% longer.
- Merging a singular sub-message that appears twice. The prototype added `.text` to every decoder
  with such a field.
- An if-chain in place of the hub `switch`, and a `memcpy` for a single fixed-width field. Both
  measured faster, but the gains were [code placement](docs/benchmark-method.md#code-placement)
  artifacts.
- Closing the flatten budget's known gap by adding `|| own_arms > budget` to the mark condition.
  That would also mark wide leaf messages. Across googleapis, the widest over-budget message the
  condition exempts has 21 decode arms.
