# RapidProto architecture

RapidProto's generators turn `.proto` schemas into decoders. For C++ they write headers that need
nothing linked, only the output directory on the include path
([docs/integration.md](docs/integration.md#the-output-directory)). For Rust they write one `.rs`
file during the build, and a module includes it. Read Part I before a first change, and a
subsystem's section in Part II before changing that subsystem. How to use RapidProto is in the
[README](README.md) and the [manual](docs/README.md).

Each language gets two decoders from one schema. The [streaming decoder](docs/streaming.md) walks
the input once and passes each field you wrote a handler for straight to that handler. The
[arena decoder](docs/arena.md) builds the decoded message in an arena, and you read it back
through accessors. In C++, `rapidprotoc` runs the schema reader once and writes the decoders you
select. With `--dump` it adds a [debug dumper](docs/dumper.md) that prints a decoded arena message
as JSON-like text. In Rust, the `rapidproto-build` crate runs the same schema reader and the Rust
generator from a build script, or from a shell as the `rapidproto-rust` command.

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

# Part I: Overview

## Terms

The schema reader is the lexer, the parser, the import resolver and the semantic passes. It turns
`.proto` text into the analyzed AST, a `ResolvedFileSet` with the `SymbolTable` built over it.

A generator writes code from the analyzed AST. The four generator libraries are `streamgen`,
`arenagen`, `dumpgen` and `rustgen`; `rapidprotoc` drives the first three, `rapidproto-build` the
fourth. A decoder is a generated type such as `rp::arena::pkg::Msg` or `rp::stream::pkg::Msg`,
with an entry point that's always called `decode`. In the code, the arena and streaming decoders
are the two models (`model_namespace`). The runtime is what generated code depends on. For Rust
it's the `rapidproto` crate. For C++ it's the headers `rapidprotoc` writes to
`<out-dir>/rapidproto/`, which are `runtime.hpp` on every run, `arena_runtime.hpp` with the arena
decoder and `dump_runtime.hpp` with `--dump`.

## Source layout

How to build, test and regenerate goldens is in [CONTRIBUTING.md](CONTRIBUTING.md), and how to run
the benchmarks in [docs/running-benchmarks.md](docs/running-benchmarks.md).

- [`include/rapidproto/`](include/rapidproto/): headers. The schema reader's and the runtime's are
  at the top level, the generators' in subdirectories. Only the three runtime headers are
  installed and copied into generated output.
- [`src/`](src/): the implementations, plus [`rapidprotoc/main.cpp`](src/rapidprotoc/main.cpp) for
  the command and [`main.cpp`](src/main.cpp) for the `rapidproto_cli` schema summary.
- [`tests/`](tests/): the Catch2 suite, goldens, fixtures, fuzzers, the
  [differential test](tests/differential.py), the benchmarks and their scripts.
- [`rust/`](rust/README.md): the Cargo workspace with the `rapidproto` runtime crate,
  `rapidproto-build` and the Rust golden tests.
- [`examples/`](examples/): a C++ starter project in `consumer/`, which the gate builds and runs,
  and two OSM programs in `osm-pbf/`.
- [`docs/`](docs/README.md): the user manual, published to GitHub Pages.
- [`agents/`](agents/): the writing guide, the guide to comments and messages, the glossary and
  the review process.
- [`cmake/`](cmake/): the CMake helpers, among them
  [`embed_runtime.cmake`](cmake/embed_runtime.cmake) and
  [`rapidproto-generate.cmake`](cmake/rapidproto-generate.cmake).
- [`wellknown/`](wellknown/): the vendored well-known-type schemas and
  [`embed_wellknown.py`](wellknown/embed_wellknown.py), which writes
  `src/wellknown_generated.cpp`.
- [`ports/rapidproto/`](ports/rapidproto/), [`conanfile.py`](conanfile.py) and
  [`test_package/`](test_package/): the vcpkg port and the Conan recipe
  ([package managers](docs/integration.md#package-managers)).
- [`.github/`](.github/): the workflows. [`ci.yml`](.github/workflows/ci.yml) runs the gate and
  [`rust-ci.yml`](.github/workflows/rust-ci.yml) the Rust jobs.
- [`.githooks/`](.githooks/): the pre-commit hook, which runs `./check.sh format`.
- The root: [`check.sh`](check.sh) (the gate) and [`CMakePresets.json`](CMakePresets.json) with the
  presets `gcc`, `clang`, `default` and `release`.

## Rules

RapidProto only decodes. It has no encoder or JSON codec, and decoded messages are read-only
([README](README.md#when-not-to-use-rapidproto)). The only generated code that writes a message out
is the C++ debug dumper and, in Rust, the `Debug` impls and the opt-in serde `Serialize`.

The schema reader assumes protoc would accept the schema ([SECURITY.md](SECURITY.md#threat-model)).
It leaves protoc's own checks to protoc, such as duplicate field numbers, range violations and a
first enum value other than zero. It refuses what it couldn't generate correct code for, such
as:

- a message or enum name defined twice
- an extension number used twice for one extendee
- an invalid map key type
- an extension of a scalar or an enum
- an unknown or invisible type
- an unknown `syntax` or edition
- a missing import or an import cycle

Interpreting a numeric literal never fails, because literals are trusted to be in range. An integer
past 64 bits becomes a double, and float overflow saturates. Options are interpreted without
reading `descriptor.proto`, which is embedded only so that schemas importing it resolve.

Trusting the schema doesn't excuse a crash. A schema the reader can't read fails with a
diagnostic, never a crash, which the `fuzz_parser` fuzzer tests. Declarations and option literals
nest at most 50 deep (`kMaxParseDepth`). Import chains stop at 100 (`kMaxImportDepth`).

The input isn't trusted. A decode fails on [malformed input](docs/semantics.md#malformed-input) in
any byte it reads, though some bytes go unread. The streaming decoder passes over a packed field
or map entry that has no handler, and over a sub-message that no handler decodes, without looking
inside. The arena decoder steps over
the fields a [profile](docs/profiles.md) drops or keeps raw. Given enough stack (the same section
says how much), malformed input must never cause undefined behavior. CI fuzzes the C++ decoders
under ASan and UBSan and the Rust arena decoder under ASan. The Rust streaming decoder has no fuzz
target.

The arena decoder's depth limit is 100 levels of sub-messages and groups (`kMaxDecodeDepth`,
`MAX_DECODE_DEPTH` in Rust). The wire reader has the same limit for groups (`kMaxGroupDepth`).
Streaming sub-messages have no limit, and a recursive handler must count the depth itself. Values
aren't range-checked. An over-long varint of up to ten bytes decodes like the short form.

## Invariants

A change has to keep each of these true. Several items name the test or check that enforces
them.

- AST nodes are plain copyable, movable structs whose copies are deep, recursive option values
  included ([ast.hpp](include/rapidproto/ast.hpp)). [tests/test_ast.cpp](tests/test_ast.cpp)
  checks it.
- AST offsets are bytes, while parser errors carry token indices. `parse_source` in
  [src/resolver.cpp](src/resolver.cpp) turns an error's token index into a byte offset, and
  [tests/test_resolver.cpp](tests/test_resolver.cpp) checks that a diagnostic lands on the token
  that caused it.
- The `SymbolTable`'s `messages`, `enums` and `extensions` point into the node vectors of
  `file_set`. A pass after `resolve_types` may edit nodes in place but must never reallocate a
  node vector. Moving `file_set` keeps the pointers valid, which is how `cli::resolve_and_analyze`
  returns the set and the table together by value.
- The choice a grammar loop repeats, such as `message_element` or `file_element`, is a plain
  function shaped `Range<I> -> Result<Parsed<O, I>>`. Where the choice stays an `auto` combinator,
  as the lexer's `token_stream()` does, its alternatives built from many nested combinators are
  plain functions instead: `string_literal`, `comment` and `numeric_literal`. Written as an `auto`
  combinator, such a rule would have its type spelled into the name of every template instantiation
  around it, giving megabyte symbols and gigabytes of `.debug_str`. The comments in
  [src/parser.cpp](src/parser.cpp) and [src/lexer.cpp](src/lexer.cpp) give the details.
  `MessageElement` is a wrapper struct for the same reason.
- Everything in an arena is trivially destructible, so `reset()` runs no destructors. Each generated
  header `static_assert`s it for every top-level message, and `Arena::create` rejects other types at
  compile time. `ArenaString` qualifies because it borrows from the input
  ([arena_runtime.hpp](include/rapidproto/arena_runtime.hpp)).
- An active [decode profile](docs/profiles.md#several-profiles-in-one-program) wraps every arena
  class in `inline namespace rp_modes_<id>`, with an id that
  [modes.hpp](include/rapidproto/arenagen/modes.hpp) computes from the profile's name and entries.
  Passing a generated type between code built with different profiles then usually fails to link,
  though some mix-ups get past the linker.
  [tests/arena_modes_link.sh](tests/arena_modes_link.sh) links code built with two profiles and
  checks that it fails. The [common header](docs/integration.md#the-output-directory) stays
  outside that namespace, which lets a profiled arena header work beside the streaming header.
- A model's output is the same bytes whether it's generated alone or beside the other.
  [tests/test_coexistence.cpp](tests/test_coexistence.cpp) and
  [tests/test_common_header.cpp](tests/test_common_header.cpp) check it.
- Because [cmake/embed_runtime.cmake](cmake/embed_runtime.cmake) embeds each runtime header as text
  in its generator library, the copy a run writes to `<out-dir>/rapidproto/` always matches the
  source.
- [`rust/rapidproto-build/cpp/`](rust/rapidproto-build/cpp/) is a committed copy of the Rust
  generator's C++ sources, among them the schema reader and the layout planner, and of every
  header they include. [`wasm/rustgen.wasm`](rust/rapidproto-build/wasm/rustgen.wasm) is the same
  generator compiled to WebAssembly. After a change to any of those sources, rebuild both with
  [`build-wasm.sh`](rust/rapidproto-build/wasm/build-wasm.sh)
  ([CONTRIBUTING.md](CONTRIBUTING.md#rust)).
  [`check-wasm.sh`](rust/rapidproto-build/wasm/check-wasm.sh) fails CI when either doesn't match.

## Subsystem map

- [Schema reader](#schema-reader), at the top level of `src/` and `include/rapidproto/`: `.proto`
  text to the analyzed AST. Services are dropped. Reserved ranges, extension ranges and `extend`
  blocks are kept, though no generator uses them.
- [Wire reader](#wire-reader), `runtime.hpp`: reads the wire format without a schema for every
  generated C++ decoder.
- [Shared code generation](#shared-code-generation), `codegen/` and `cli/`: naming, the common
  header, the decode loop both C++ decoders run, and `rapidprotoc`'s driver.
- [Streaming generator](#streaming-generator), `streamgen/`: writes `<stem>.rp.stream.hpp` and
  its compile-time handler dispatch.
- [Arena generator](#arena-generator), `arenagen/`: writes `<stem>.rp.hpp`. Its layout planner
  decides each message's storage, for the dumper and the Rust generator too.
- [Debug dumper](#debug-dumper), `dumpgen/`: writes `<stem>.rp.dump.hpp` over the arena
  accessors. `--dump` implies `--arena`.
- [Rust generator](#rust-generator), `rustgen/` and `rust/rapidproto-build/`: writes the Rust
  decoders. It runs as native code, or as WebAssembly when the native build fails or is turned
  off.
- [Coexistence](#coexistence): a [root namespace](docs/integration.md#the-root-namespace) per
  model and one common header let both C++ decoders of a schema share a translation unit.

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
[`analyze()`](include/rapidproto/resolve.hpp) then runs four passes over the set in place. They
resolve features, compute full names, resolve types and interpret options, and the call returns
the `SymbolTable` with any warnings.

Each stage is documented in its header: [lexer.hpp](include/rapidproto/lexer.hpp),
[ast.hpp](include/rapidproto/ast.hpp), [parser.hpp](include/rapidproto/parser.hpp),
resolver.hpp, resolve.hpp, [features.hpp](include/rapidproto/features.hpp) and
[interpret.hpp](include/rapidproto/interpret.hpp). The comments in
[result.hpp](include/rapidproto/result.hpp) and [range.hpp](include/rapidproto/range.hpp) explain
the combinator idiom. [combinators.hpp](include/rapidproto/combinators.hpp) describes each
combinator.

Type resolution in [src/resolve.cpp](src/resolve.cpp) looks a name up from the innermost scope
outward, and a leading dot makes it absolute. A file sees its own types, those of its direct
imports and the public-import closure of those. Weak imports count, `import option` ones don't. An
unknown type is an error, and so is an invisible one, whose message names the file to import. The
pass also fixes up message fields. An `Implicit` message field becomes `Explicit` and a repeated
one `Expanded`. Enum fields keep their syntax or feature default.

[src/interpret.cpp](src/interpret.cpp) reads `[packed]` and `[default]` into typed fields and
keeps every option raw as well. `[default]` is read in any syntax, though the decoders don't apply
it. `message_set_wire_format = true` only draws a warning.

`rapidproto_cli`, built from [src/main.cpp](src/main.cpp), runs both calls on one entry file and
prints statistics. It's built with the strict warnings and formatted, but clang-tidy skips it.

### Presence, encoding and enum openness

The parser sets presence and repeated encoding for proto2 and proto3, and the feature pass sets
them for editions. The type-resolution fixup has the last word on message fields. The first
table gives a singular field's presence.

| Syntax | Unlabeled scalar or enum | `optional` | Unlabeled message | `required` | Oneof member |
|---|---|---|---|---|---|
| proto2 | Explicit | Explicit | Explicit | Required | Explicit |
| proto3 | Implicit | Explicit | Explicit (fixup) | protoc rejects | Explicit |
| editions | `field_presence`, default Explicit | protoc rejects | Explicit (fixup) | protoc rejects | Explicit |

Where protoc rejects a label, or requires one as proto2 does, the parser accepts the field anyway.
In proto3 `required` gives Required. In editions the feature overwrites the label, and Required
comes only from `field_presence = LEGACY_REQUIRED`.

The second table gives a repeated field's encoding.

| Element type | proto2 | proto3 | editions |
|---|---|---|---|
| Numeric scalar, bool | Expanded | Packed | `repeated_field_encoding`, default Packed |
| Enum | Expanded | Packed | `repeated_field_encoding`, default Packed |
| String, bytes | Expanded | Expanded | Expanded |
| Message, group | Expanded | Expanded (fixup) | Expanded (fixup) |

`[packed]` overrides the table for numeric scalars and enums. The streaming and arena generators
only use the encoding to pick which wire form to check for first, since both forms decode. The
Rust generator ignores it.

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

The schema reader ignores `utf8_validation`, since the decoders never check UTF-8. It also ignores
`json_format`, which only affects JSON.

As of protobuf v35, no feature that affects decoding changes its default after 2023. Before adding
an edition to the known list, check its defaults against this table.

## Wire reader

[include/rapidproto/runtime.hpp](include/rapidproto/runtime.hpp) reads the wire format without
knowing the schema; the Rust runtime has its own in
[rust/rapidproto/src/wire.rs](rust/rapidproto/src/wire.rs). It yields a field number, a wire type
and a raw value, and leaves zigzag decoding, float bit-casts, packed splitting and presence to the
caller. A varint overflow, truncation, a length past the end, a reserved wire type or a group
mismatch fails with a `WireError`. The reads are free functions in `rapidproto::wire` that take
`(p, end, out, err)` and return the advanced pointer, or `nullptr` on failure. The header defines
`RP_FLATTEN`, `RP_NOINLINE` and `RP_COLD` unless the including file already has. `RP_FLATTEN`
forces the inlining that the [flatten budget](#tuned-constants) bounds, `RP_NOINLINE` keeps marked
decoders and the packed kernels out of line, and `RP_COLD` marks the arena decoder's failure helpers
cold, so the branches to them are the unlikely ones.

## Shared code generation

Code that no single generator owns lives in
[include/rapidproto/codegen/](include/rapidproto/codegen/). The streaming and arena generators
don't depend on each other, but the debug dumper and the Rust generator link the arena generator.

- [printer.hpp](include/rapidproto/codegen/printer.hpp): `Printer`, the `$name$` template printer
  all four generators use.
- [naming.hpp](include/rapidproto/codegen/naming.hpp) and
  [src/codegen/naming.cpp](src/codegen/naming.cpp): `CppNameTable`, which gives every full name
  and struct member a collision-free C++ identifier, rooted at `::` under the `--namespace-prefix`
  and model roots.
- [wire.hpp](include/rapidproto/codegen/wire.hpp): per-scalar wire facts and packed-kernel
  functors for the streaming and arena generators.
- [emit.hpp](include/rapidproto/codegen/emit.hpp): enum value naming, the common header and its
  enum mirror, the dispatch guards and the decode loop's shape.
- [cli/driver.hpp](include/rapidproto/cli/driver.hpp): `rapidprotoc`'s flag parsing,
  `resolve_and_analyze`, output planning and file writing.

Both C++ decoders run one decode loop, which emit.hpp writes around each generator's per-field
body. The loop uses [field-order threading](docs/optimizations.md#field-order-threading). After each
field it checks whether the next tag belongs to one of the next two fields in number order. When
that probe misses, it falls back to the hub, a `switch` on the first tag byte. The comments in
emit.hpp give the probe order and the fields the loop can't thread.

The generators take no symbol table. They reach other types through the name table and the
layouts. The `SymbolTable`'s index serves the layout planner and the profile resolver.

### Build targets

| Target | Contents | Links |
|---|---|---|
| `rapidproto`, interface | `include/` and the generated `version.hpp` | |
| `rapidproto_runtime`, installed as `rapidproto::runtime`, interface | the three runtime headers | |
| `rapidproto_lib` | the schema reader and `wellknown_generated.cpp` | `rapidproto` |
| `rapidproto_cli` | `src/main.cpp` | `rapidproto_lib` |
| `rapidproto_codegen_lib` | `naming.cpp` and the embedded `runtime.hpp` | `rapidproto` |
| `rapidproto_streamgen_lib` | the streaming generator | `rapidproto_lib`, `rapidproto_codegen_lib` |
| `rapidproto_arenagen_lib` | layout planner, profiles, arena generator, embedded `arena_runtime.hpp` | `rapidproto_lib`, `rapidproto_codegen_lib` |
| `rapidproto_dumpgen_lib` | the dumper and the embedded `dump_runtime.hpp` | `rapidproto_lib`, `rapidproto_codegen_lib`, `rapidproto_arenagen_lib` |
| `rapidprotoc`, installed as `rapidproto::rapidprotoc` | `src/rapidprotoc/main.cpp` | the streamgen, arenagen and dumpgen libraries |
| `rapidproto_rustgen_lib`, tests only | the Rust generator's `generator.cpp` and `frame.cpp` | `rapidproto_lib`, `rapidproto_codegen_lib`, `rapidproto_arenagen_lib` |

The dumper links the arena generator because its public header takes a `LayoutSet`. Only the test
executables link `rapidproto_rustgen_lib`.

## Streaming generator

[src/streamgen/generator.cpp](src/streamgen/generator.cpp) writes `<stem>.rp.stream.hpp`.
[docs/streaming.md](docs/streaming.md) documents the API and the
[compile errors](docs/streaming.md#compile-errors) a wrong handler gets. Dispatch is settled at
compile time, through the decode loop, an `if constexpr` filter and `static_assert`s, with no
allocation, `std::function` or virtual call. The support code is in
[runtime.hpp](include/rapidproto/runtime.hpp). `emit_dispatch_guards` writes the guards.
After a change to dispatch, run [tests/streamgen_compile_bench.sh](tests/streamgen_compile_bench.sh)
by hand to see its compile-time cost. The gate runs the script only with `--check`.

Each message's `decode()` is defined out of line after all the struct shells. A message-typed
field is then complete where its decode compiles, even when its type is declared later or the
types form a cycle.

## Arena generator

The arena header, `<stem>.rp.hpp`, comes from [src/arenagen/](src/arenagen/). Users read about
its API in [docs/arena.md](docs/arena.md) and about the profile format in
[docs/profiles.md](docs/profiles.md). The runtime types are documented in
[arena_runtime.hpp](include/rapidproto/arena_runtime.hpp).

### Layout planner

[layout.hpp](include/rapidproto/arenagen/layout.hpp) and
[src/arenagen/layout.cpp](src/arenagen/layout.cpp) plan each message's storage without writing
code. A `MessageLayout` holds each field's kind (`InlineScalar` through `Raw`), the member order,
the presence and bool mask, the fixed-size analysis that decides which sub-messages are stored
inline, and the flatten-budget mark. Tests print the plans as text and compare them with the
goldens in [tests/arena_layout_golden/](tests/arena_layout_golden/). Every decision can be
reviewed there before any C++ is written.

### Decode bodies

[src/arenagen/generator.cpp](src/arenagen/generator.cpp) is a flat set of small free `emit_*`
functions. Each takes an `Emit` bundle with the `Printer`, `CppNameTable`, `LayoutSet` and
`SynthNames`. [arenagen/generator.hpp](include/rapidproto/arenagen/generator.hpp) explains how
`SynthNames` and `CppNameTable` divide the naming. `SynthNames` holds the names the generator
invents for each file, such as `<Map>Entry` and the oneof visit-tag struct.

Every message gets a private `rp_decode_into`, the wire loop that fills a message already
allocated. The public `decode()` allocates the root message and calls its `rp_decode_into`
directly. A parent's decoder reaches a sub-message's private `rp_decode_into` through the
`arena_detail::decode_into` forwarder. All class shells come before the first `rp_decode_into`,
which makes forward and cyclic references complete where they're used. A nested class is defined
after the top-level class, as `class Outer::Inner`, when a member of its own stores an enclosing
class by value (incomplete inside its own body), or stores, or names a type nested in, a class
already moved there (`plan_class`).

A field the loop threads gets its code from the threading hooks, `emit_fast_singular_value`,
`emit_repeated_element` and their siblings. `emit_singular_arm`, `emit_repeated_arm` and
`emit_oneof_arm` write the fields the loop can't thread. Every map field goes through
`emit_map_arm` and every raw field through `emit_raw_arm`. Repeated fields grow in one pass, and
required fields are tracked in `rp_req`, a local bit set.

### Decode profiles

`resolve_field_modes` in [modes.hpp](include/rapidproto/arenagen/modes.hpp) validates a profile
against the analyzed set and resolves it. A dropped field gets no storage, accessor or decode
code, but the decoder still checks it while skipping it. A raw field keeps a message field's
payload as a view that borrows from the input. Unknown-field tracking takes one bit in the
presence mask.

### Tuned constants

Sweeps with [tests/bench_arena.cpp](tests/bench_arena.cpp), whose comment has the numbers, set
two values. The arena's chunk cap `kMaxChunk`, in arena_runtime.hpp, is 96 KiB. A sub-message is
stored inline up to 16 bytes, a limit set in layout.hpp.

The flatten budget, `LayoutOptions::flatten_budget` in layout.hpp, is 4 decode arms. A decode arm
is the code one field, map field or oneof member adds to a decode body. The budget decides which
message decoders the layout planner marks to stay out of line rather than be inlined into their
callers. A smaller budget means less forced inlining and shorter compiles. The comment beside the
budget explains the mechanism and the known gap. layout.cpp applies the budget.
Unless the budget is 0, it also marks one message in every cycle.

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

To write `<stem>.rp.dump.hpp`, [src/dumpgen/generator.cpp](src/dumpgen/generator.cpp) takes the
arena header's `CppNameTable` and `LayoutSet` and derives `SynthNames` from them, which gives it
the arena header's identifiers. [docs/dumper.md](docs/dumper.md) describes the output. The dumper
reads through the arena accessors and changes nothing in the arena runtime. Its internals sit in
an `rp_dump_detail` namespace per file. `rapidproto::dump` dispatches through `dumper<T>`
specializations, and recursive calls are fully qualified because argument-dependent lookup doesn't
search a sub-namespace. [dump_runtime.hpp](include/rapidproto/dump_runtime.hpp)
formats every value itself, so the output doesn't depend on the stream's locale or flags.

## Rust generator

The Rust generator lives in [src/rustgen/](src/rustgen/), with headers in
[include/rapidproto/rustgen/](include/rapidproto/rustgen/). The golden tests and the build both
call the pipeline in [pipeline.hpp](include/rapidproto/rustgen/pipeline.hpp), which plans layouts
with the arena layout planner. The pipeline writes the whole import closure as one `.rs` module
tree, with a `common` tree and the `arena` and `stream` trees the build selects. A private
`rp_check` module, described with the rest of the tree in
[generator.hpp](include/rapidproto/rustgen/generator.hpp), fails the build on a runtime version
mismatch or a wrong module path.

A `NameTable` built over the whole import closure, separate from `CppNameTable`, holds the module
path and name of every message and enum. A type's definition and every reference to it take them
from there.
[names.hpp](include/rapidproto/rustgen/names.hpp) escapes Rust keywords. From codegen the
generator takes the `Printer`, the enum prefix rule and the threading rules. Because Rust has
no `goto`, threading becomes a straight-line prologue that checks the threadable fields in number
order before the general loop; the comments in [generator.cpp](src/rustgen/generator.cpp) list the
fields it covers. Profiles go through the arena generator's `resolve_field_modes`. A decoder with
the flatten-budget mark gets `#[inline(never)]`.

[rapidproto-build](rust/rapidproto-build/) sends the generator a request frame with the sources,
profiles and flags, laid out in [frame.hpp](include/rapidproto/rustgen/frame.hpp), and gets back a
status, the warnings, the names of the sources it read and the code. Its
[build.rs](rust/rapidproto-build/build.rs) compiles the committed C++ copy in `cpp/`, and the crate
calls that copy through [native_entry.cpp](src/rustgen/native_entry.cpp) when it generates code. If
the native build fails or the `native` feature is off, and the default `wasm` feature is on, the
crate runs `wasm/rustgen.wasm`, built from [wasm_entry.cpp](src/rustgen/wasm_entry.cpp), in wasmi.
After a change to the generator's sources,
[`build-wasm.sh`](rust/rapidproto-build/wasm/build-wasm.sh) rebuilds both copies. They must write
the same bytes for the same frame, which [tests/goldens.rs](rust/rapidproto-build/tests/goldens.rs)
checks.

[tests/test_rustgen.cpp](tests/test_rustgen.cpp) pins the Rust goldens in
[rust/rustgen-golden/goldens/](rust/rustgen-golden/goldens/), which the `rustgen-golden` crate
compiles and tests. The differential test also runs the Rust arena decoder when cargo is
installed. A change to the C++ code can break either.

## Coexistence

`rapidprotoc` can write both C++ decoders for one schema into headers that compile together in one
translation unit. [docs/using-both-models.md](docs/using-both-models.md) is the user's guide.
[examples/consumer/main.cpp](examples/consumer/main.cpp), which the gate runs, decodes the same
bytes with both.

Each model has its own root namespace, `<prefix>::arena::<pkg>::Msg` or
`<prefix>::stream::<pkg>::Msg`, set through `model_namespace` on the name table. With the root
above the package, the generator adds no name to the package's scope, and a type of any name,
`stream` included, can't collide with it. The roots also keep the `.rp.hpp` apart from protoc's
`.pb.h`, with [one exception](docs/using-both-models.md#next-to-protoc-generated-code).

Enums are written once per schema, by `codegen::emit_common_header`, to `<stem>.rp.common.hpp`
under `<prefix>::common::<pkg>`. Both decoder headers include it with `// IWYU pragma: export` and
alias each enum, which makes both names one type. A nested enum lives in a namespace that mirrors
the message nesting, as in `rp::common::pkg::Msg::Kind`, and is aliased back into each class. The
mirror reuses the model's identifiers and needs no second dedup. It's made of namespaces because a
namespace can't be named as a type. [src/rapidprotoc/main.cpp](src/rapidprotoc/main.cpp) builds
the arena name table even for a streaming-only run, because the common header takes its names
from it.

## Known limitations and non-goals

Some features are out of scope, and some behavior differs from protobuf.

- Serialization and JSON are out of scope ([Rules](#rules)). `json_format` and `json_name` are
  never read.
- gRPC is out of scope. The parser skips `service` and `rpc` definitions.
- `extend` blocks go into the `SymbolTable`'s extension registry, kept for a later typed API, but
  no generator writes extension accessors. An extension arrives as an unknown field. The streaming
  decoders pass it to the unknown handler and the arena decoders skip it, in C++ and in Rust.
- A message with `message_set_wire_format = true` decodes as unknown fields
  ([unknown fields](docs/semantics.md#unknown-fields)).
- Apart from `packed`, `features.*` and `default`, which are also read into typed fields, options
  are kept only raw, as a text-format value tree.
- The arena decoder skips unknown fields. A profile can record whether a message had any and
  nothing more ([docs/profiles.md](docs/profiles.md#unknown-fields)).
- The dumper prints well-known types as plain fields and shows only whether a message had unknown
  fields ([what it prints](docs/dumper.md#what-it-prints)).
- The arena decoder rejects a second copy of a singular sub-message that protobuf would merge
  ([docs/semantics.md](docs/semantics.md#fields-that-appear-more-than-once)).
- Closed enums decode as open. The schema reader resolves `EnumOpenness`, but no generator reads
  it ([enums](docs/semantics.md#enums)).
- The C++ generators write a nested message as a nested class, which can't be named before its
  enclosing class is defined. So sibling messages that use types nested in each other, directly
  or through a chain, have no order that compiles, and `rapidprotoc` refuses them
  ([docs/integration.md](docs/integration.md#the-rapidprotoc-cli)). In the arena decoder the same
  holds when one stores the other by value and the other uses a type nested in it, and when a
  class can't be defined before or after the class it waits for, such as a message using a type
  nested in a class that stores the message. The Rust generator handles all of these.
- On a message with several hundred singular varint fields, LLVM can overflow the compiler's stack
  while its ScalarEvolution analysis recurses through the arena decoder's pointer arithmetic. rustc
  1.91.1 at opt-level 3 compiles a message of 350 `int32` fields and crashes at 375. At 400 it
  crashes at opt-level 2 as well, and so does rustc 1.97.1 at opt-level 3. At `-O2`, clang++-20
  compiles the C++ arena decoder at 700 such fields; at 1,000 it crashes at `-O2` and `-O3`, where
  g++-13 still compiles it. A nightly rustc on LLVM 23 compiles the Rust arena decoder at 1,000 too.
  Neither generator works around the crash, because the widest message in the
  [fetched corpus](CONTRIBUTING.md#the-fetched-corpus) has 281 fields.
- Type resolution searches scopes progressively, where protobuf binds the first name component.
  Valid input resolves the same way, and the shadowing cases protoc rejects go undiagnosed.
- The parser accepts more than protoc. It takes `optional` and `required` in editions, and
  `import option`, `export` and `local` in any syntax. In proto3 it lets `extend` name any message,
  where protoc allows only the descriptor options. A `group` needs no label, its name needn't start
  with a capital, and it isn't limited to proto2. A `group G` beside a field `g`, which protoc
  refuses, is deduped to `g` and `g_`. An empty oneof passes too.

If the schema reader ever stops trusting protoc, these are worth fixing.

- A missing `weak` import is an error. protoc treats it as optional.
- A hex or octal integer literal past `uint64` becomes the wrong float. It goes through the float
  parser, which reads hex differently in each standard library. Decimal overflow comes out right.
- An octal escape above `\377` loses bit 8.
- Text-format `-someident` is refused, because a sign is accepted only before a number.
- The checks the schema reader leaves to protoc would go in a `validate(FileSet)` pass. No such
  pass exists yet.

Each of these designs was tried and declined.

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
