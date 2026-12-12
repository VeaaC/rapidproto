# RapidProto Architecture

RapidProto compiles a Protocol Buffers schema (`.proto`) into header-only C++ **decoders**: code that
reads protobuf wire bytes into your program. One CLI, `rapidprotoc`, runs a shared front-end and emits
two complementary decode **models**:

- **Streaming** (the `streamgen` emitter). A message's `decode()` walks the wire once and hands each
  field to a callback. Nothing is materialized, and it's allocation-free. Types live at
  `<prefix>::stream::pkg::Msg`.
- **Arena** (the `arenagen` emitter). `decode()` builds a fully-allocated, read-only object tree in a
  bump arena, navigated by accessor. It's built to beat `protoc` + `google::protobuf::Arena` on
  decode
  time and memory. Types live at `<prefix>::arena::pkg::Msg`.

A third, optional emitter - the **debug dumper** (`dumpgen`, gated on `--dump`) - rides on the arena
model: it prints a decoded arena tree as human-readable, JSON-*like* text over the arena decoder's
public accessors. It's an inspection aid, not a decode model. See [Debug dumper emitter](#debug-dumper-emitter).

```
                 lex()          parse_file()       resolve()/analyze()
  .proto text  ────────► tokens ───────────► FileNode ──────────────► ResolvedFileSet + SymbolTable
  (front-end: parse)                                                          │
                                                          rapidprotoc emits ◄─┘
                          ┌─────────────────────────────┴──────────────────────────────┐
                          ▼ arenagen → <stem>.rp.hpp        streamgen → <stem>.rp.stream.hpp ▼
                          ▼            (+ shared <stem>.rp.common.hpp for the schema's enums) ▼
```

Both models **decode only** (no serialization, no JSON codec), **fully validate** untrusted wire input,
and **trust the schema** (assumed to have passed `protoc`; field *values* are not range-checked). The
`dumpgen` dumper is a deliberate, scoped exception to the no-output rule, layered on the arena
accessors. The output is header-only, so a consumer adds `-I<out-dir>` and links nothing.

> **How to read this doc.** **Part I - Overview** is the onboarding path: read it top to bottom (~10
> minutes) to get the mental model, find the code, build it, and learn the constraints. **Part II -
> Reference** is the deep, per-subsystem detail; jump to the section for whatever you're working on.
> A user-facing guide to *using* the generated decoders starts at [`README.md`](README.md) and
> continues in the [`docs/`](docs/) pages (one per topic: arena, streaming, dumper, semantics,
> profiles, integration, benchmarks).

**Contents.**
Part I: [Terminology](#terminology) · [Orientation](#orientation) ·
[Core model & invariants](#core-model--invariants) · [Subsystem map](#subsystem-map).
Part II: [Front-end](#front-end) · [Wire reader](#wire-reader) ·
[Streaming emitter](#streaming-emitter) · [Arena emitter](#arena-emitter) ·
[Debug dumper emitter](#debug-dumper-emitter) ·
[Shared emitter infrastructure](#shared-emitter-infrastructure) ·
[Coexistence design](#coexistence-design) ·
[Normalization truth tables](#normalization-truth-tables) ·
[Known limitations and non-goals](#known-limitations-and-non-goals).

---
---

# Part I - Overview

## Terminology

Naming is kept consistent across the code and docs:

- **parse.** The `.proto` **front-end** (lex → parse → resolve → analyze a schema into the AST). The one
  place "parse" is the right verb.
- **decode.** Reading serialized message **bytes** through a generated decoder. The runtime entry point
  on every generated type is `decode(...)`, never "parse" or "read".
- **model.** One of the two decode strategies emitted from a schema: **arena** or **streaming**.
- **emitter.** The library that generates a model's code: `streamgen` (→ the streaming model) and
  `arenagen` (→ the arena model), plus **`dumpgen`** (→ the arena debug dumper). All are driven by
  the
  single CLI, **`rapidprotoc`**.
- **decoder.** The generated type a user calls (`rp::arena::pkg::Msg`, `rp::stream::pkg::Msg`).
  "Parser" is reserved for the schema front-end.

[docs/dumper.md](docs/dumper.md) describes the debug dumper.
[docs/integration.md](docs/integration.md#file-names) explains the generated file names and
describes the [common header](docs/integration.md#the-output-directory).

## Orientation

```
include/rapidproto/   public headers: range, result, source_id, source, combinators, lexer, ast,
  parser, resolver, resolve, features, interpret, wellknown, runtime (wire reader +
  streaming dispatch), arena_runtime; codegen/ (printer, naming, wire, the shared
  codegen layer, incl. emit.hpp); streamgen/ + arenagen/ (the two emitters; arenagen also has the
  layout planner); dumpgen/ (the debug dumper emitter) + dump_runtime.hpp (its runtime);
                      cli/driver.hpp (shared CLI driver)
src/                  implementations + main.cpp (schema-inspection CLI) + wellknown_generated.cpp
  (generated); codegen/; streamgen/; arenagen/; dumpgen/; rapidprotoc/main.cpp (the CLI)
cmake/                embed_runtime.cmake (build-time: embeds each emitter's runtime header into the CLI)
wellknown/            vendored WKT .proto sources + embed_wellknown.py
tests/                Catch2 unit tests + the golden harnesses (AST, wire, streamgen, arenagen,
  dumpgen, coexistence, arena layout) + corpus/ + benchmarks; regen_goldens.sh; the
  compile-fail + stress harnesses
CMakeLists.txt · CMakePresets.json · check.sh
```

Building, the gate (`./check.sh`), the goldens and the tests are covered in
[CONTRIBUTING.md](CONTRIBUTING.md), the benchmarks in
[docs/running-benchmarks.md](docs/running-benchmarks.md).

## Core model & invariants

The single governing constraint is **decode-only**, applied asymmetrically:

- **Trust the schema (front-end).** A `.proto` is assumed to have already passed `protoc`. The front-end
  does **no** semantic validation (no duplicate-number, range, enum-zero, or FQN-uniqueness
  checks) and
  trusts numeric literals to be in range. That keeps a clean seam for a future `validate(FileSet)`
  pass
  and lets numeric interpretation be infallible. There is **no `descriptor.proto` dependency**.
- **Distrust the wire (decoders).** Serialized message bytes are **untrusted**, so the wire reader is
  **fully validating**: every varint overflow, truncation, length overrun, reserved wire type, and
  group
  mismatch is detected, and adversarial nesting is depth-capped. Malformed input fails cleanly and
  never
  causes UB. But *valid* wire is decoded even when non-canonical: the encoding spec is silent on
  varint
  minimality, so a non-minimally-encoded (over-long) tag or value is accepted and decoded like its
  canonical form (only truncation / >10-byte overflow / reserved wire type are rejected). Field
  *values*
  are still not range-checked (that's the schema's job, which it trusts).

The full list of intentional non-goals and known limitations is in [Known limitations and
non-goals](#known-limitations-and-non-goals) (Part II). The load-bearing **invariants** a contributor
must not break:

- **SymbolTable pointer stability.** The table's `extensions` (`const FieldNode*`) and `messages`/`enums`
  node index point into the node vectors inside `file_set`. `resolve_types` builds them; the only
  later
  pass (`interpret_options`) mutates fields in place and never reallocates a node-holding vector,
  so the
  pointers stay valid for `file_set`'s lifetime (which must outlive the table). They also survive
  *moving*
  the `file_set` (a `std::vector` move transfers its buffer, preserving element addresses), which
  is what
  lets the CLI return the analyzed set and its table together by value.
- **Arena trivial-destructibility.** Every object an arena decoder places in the `Arena` is trivially
  destructible (`ArenaString`'s big buffer is itself arena-owned), so no destructor ever runs.
  That makes
  `reset()` a pointer rewind and dropping the arena a single bulk free. The generated headers
  `static_assert` it per message.
- **AST value semantics.** The recursive `OptionValue` is fully self-owning; copies are independent and
  deep, moves leave nothing dangling.
- **Offset duality.** The lexer works in byte offsets; the parser in token indices. The single
  translation point (token index → byte offset) is in the resolver's per-file parse step.
- **Coexistence output invariance.** Each model's generated output is byte-identical whether that model is
  generated alone or together with the other (see [Coexistence design](#coexistence-design)).

## Subsystem map

The codebase is a shared front-end + wire reader, two emitters built on a shared codegen layer, and the
coexistence glue. Each has a reference section in Part II:

- **Front-end** (`lexer` → `parser` → `resolver` → semantic passes → `SymbolTable`). Turns `.proto` text
  into a normalized, fully-resolved AST that captures everything decode-relevant and nothing else.
  It's
  built as **parser combinators** returning `Result<T>`; if that idiom is unfamiliar, read the
  comments in [`range.hpp`](include/rapidproto/range.hpp),
  [`result.hpp`](include/rapidproto/result.hpp) and
  [`source_id.hpp`](include/rapidproto/source_id.hpp) before the front-end code. See
  [Front-end](#front-end).
- **Wire reader** (`runtime.hpp`). A type-agnostic, fully-validating pull reader of the binary wire
  format, with no AST dependency; the hot path both models build on. See [Wire
  reader](#wire-reader).
- **Streaming emitter** (`src/streamgen/`). Emits callback decoders (`.rp.stream.hpp`) with compile-time
  dispatch (no allocation, no `std::function`, no virtual calls). See
  [Streaming emitter](#streaming-emitter).
- **Arena emitter** (`src/arenagen/`). Emits materializing decoders (`.rp.hpp`); a layout planner packs
  each message into a read-only arena tree. See [Arena emitter](#arena-emitter).
- **Debug dumper emitter** (`src/dumpgen/`). Emits `<stem>.rp.dump.hpp`, JSON-*like* text dumpers over
  the arena accessors - a debugging aid, gated on `--dump` (implies `--arena`). See
  [Debug dumper emitter](#debug-dumper-emitter).
- **Coexistence.** Model namespacing plus a shared common header let both decoders for one schema compile
  in one TU. See [Coexistence design](#coexistence-design).
- **Shared codegen layer** (`codegen/`). The `Printer`, the C++ naming table, and the scalar/wire facts
  both emitters reuse. See [Shared emitter infrastructure](#shared-emitter-infrastructure).

---
---

# Part II - Reference

## Front-end

`resolve(entry_file, config)` reads the entry `.proto` and all transitive imports from disk (lexing +
parsing each), returning a `ResolvedFileSet` (files in topological order - imports precede their
importer). `analyze(file_set)` then runs four in-place semantic passes and returns a `SymbolTable`. Both
return `Result<T>` and stop at the first error.

The lexer, the AST, the parser and the import resolver are described in the comments of their
headers and sources: [`lexer.hpp`](include/rapidproto/lexer.hpp),
[`ast.hpp`](include/rapidproto/ast.hpp), [`parser.hpp`](include/rapidproto/parser.hpp) and
[`src/parser.cpp`](src/parser.cpp), and [`resolver.hpp`](include/rapidproto/resolver.hpp) and
[`src/resolver.cpp`](src/resolver.cpp). The
embedded well-known types are described in
[`wellknown/embed_wellknown.py`](wellknown/embed_wellknown.py).

### Combinators (`combinators.hpp`, header-only)

[`combinators.hpp`](include/rapidproto/combinators.hpp) describes each combinator in its comments,
including how `alt` reports the farthest error and how `cut` stops backtracking.

- **A hub's combinator type must not leak into enclosing instantiation names.** A grammar hub (a
  `many(alt(...))` over rich branches - `message_element`, `file_element`, the lexer's token
  alternates, …) and any deep-chain branch feeding one are plain functions with the signature
  `Range<I> -> Result<Parsed<O, I>>`, invoking their combinator expression internally (and
  parser-internal variants like `MessageElement` are wrapper structs, not `using` aliases, so they
  mangle by name). Passing a hub's combinator *type* upward re-spells the entire subtree into every
  enclosing instantiation name.

### Semantic passes (`resolve.cpp`, `features.cpp`, `interpret.cpp`)

The first two of the four passes, feature resolution (`resolve_features`) and FQN computation
(`compute_fqns`), are described in [`features.hpp`](include/rapidproto/features.hpp) and
[`resolve.hpp`](include/rapidproto/resolve.hpp), which also lists what the `SymbolTable` holds.

3. **Type resolution** (`resolve_types`): resolves every type reference to its FQN and kind, writing
  `resolved_type_fqn` / `is_message_type` / `is_enum_type`, and builds the `SymbolTable`. It
  applies the
  post-resolution fixup the parser couldn't (a message-typed `Implicit` field → `Explicit`; a
  repeated
  message/enum field → `Expanded`). Lookup is progressive innermost-out scope-prefix search; a
  leading
  dot is absolute. Visibility is self + direct imports + the transitive **public**-import closure
  (weak
   visible; option imports excluded). Unresolved or not-visible → error.
4. **Option interpretation** (`interpret_options`): lifts the hardcoded decode-relevant options into
  typed fields: `[packed]` → `repeated_encoding` (gated on repeated non-message, non-enum so it
  never
  clobbers the type-resolution fixup), proto2 `[default]` → `default_value`. `option
  message_set_wire_format = true` is accepted with a warning appended to the symbol table's
  `warnings` (see the MessageSet non-goal). All options remain in the raw `options` vectors.

### Schema-inspection CLI (`src/main.cpp`)

A thin driver for *inspecting* a schema (distinct from `rapidprotoc`, which it shares `cli/driver.hpp`
with): parse `-I` / `--no-wellknown` / `<entry.proto>`, run `resolve()` then `analyze()`, and print a
summary (file/symbol/extension counts, per-file stats). Built strict, excluded from tidy/format.

---

## Wire reader

`runtime.hpp` reads the protobuf binary wire format directly from a byte buffer. It is deliberately
**type-agnostic**: it yields the ordered `(field_number, wire_type, raw_value)` sequence, leaving all
type-dependent interpretation (zigzag, float bit-cast, packed-array splitting, presence/merge) to the
caller, with **no AST dependency**. Its defining constraint is the inverse of the front-end's: **wire
input is untrusted**, so it is **fully validating** (every overflow, truncation, length overrun, reserved
wire type, and group mismatch → a `WireError`).

The reader's API, its value-threaded calling convention and the helpers that interpret a raw value
(zigzag, float bit-cast, varint narrowing) are described in the comments of
[`runtime.hpp`](include/rapidproto/runtime.hpp).

---

## Streaming emitter

[docs/streaming.md](docs/streaming.md) describes the generated API, the handlers and the decode
status, and [docs/integration.md](docs/integration.md#the-output-directory) what a run writes to the
output directory.

- **Exact-match dispatch.** A callback claims a field only when its value type is *exactly*
  the field's `Value`; a wrong-but-convertible type or a duplicate is a **compile error**. The whole
  dispatch is compile-time: a hub `switch` (over the whole 1-byte tag for the common fields 1–15,
  else the
  field number) enters a **field-order-threaded** label chain, an `if constexpr` filter, and
  `static_assert`s that evaporate. There is no allocation, no `std::function`, and no virtual
  calls. See
  [Field-order threading](#field-order-threading) for the loop shape both models share. After a
  change to this dispatch machinery, run `tests/streamgen_compile_bench.sh` by hand to see what it
  costs in compile time; the gate runs only its `--check` mode.
- **`decode()` is out-of-line.** The templated definition follows all struct shells, so a message-typed
  field (including forward and mutually-cyclic references) is a complete type where its decode
  compiles.

---

## Arena emitter

[docs/arena.md](docs/arena.md) describes the generated API and the arena, and
[`arena_runtime.hpp`](include/rapidproto/arena_runtime.hpp) documents the runtime types in its
comments. Decode profiles are covered in [docs/profiles.md](docs/profiles.md) and, for how the
generator resolves and applies them, in [`modes.hpp`](include/rapidproto/arenagen/modes.hpp). The
common header, which holds the shared enums, stays outside a profile's inline namespace, so a
profiled arena header still works beside the streaming header.

### The layout planner (`arenagen/layout.{hpp,cpp}`)

A pure analysis pass (no codegen), golden-tested on its own via a deterministic layout dump
(`tests/arena_layout_dump.hpp` → `tests/arena_layout_golden/*.txt`) so every decision is reviewable as text
before any C++ is emitted. Given a `MessageNode` + the FQN → node index, it computes a `MessageLayout`: a
**field kind** per field plus the byte layout. The field kinds and the member order are described
in [`layout.hpp`](include/rapidproto/arenagen/layout.hpp).

### Inside the emitter (`generator.cpp`)

The emitter (`generator.cpp`, the project's largest file) is a flat collection of small free
`emit_*` functions, each threaded with an `Emit` bundle - references to the `Printer`, the
`CppNameTable`, the `LayoutSet`, a per-message `SynthNames`, and the `SymbolTable`. How
`CppNameTable` and `SynthNames` divide the naming is described in
[`arenagen/generator.hpp`](include/rapidproto/arenagen/generator.hpp), and
[`codegen/naming.hpp`](include/rapidproto/codegen/naming.hpp) has the rule for names synthesized
from a proto name.

- **Shells first, then decode bodies.** All struct shells are emitted before any out-of-line
  **`rp_decode_into`** body (so forward and cyclic references are complete types). Each body is
  assembled from per-field *arms* (`emit_singular_arm` / `emit_repeated_arm` / `emit_map_arm`; `emit_oneof_arm`
  remains only for unthreadable oneof members - groups and numbers past the 2-byte tag range),
  wrapped by growable-array setup/finalize and the transient required-field bitmask.

### Tuning (benchmark-driven knobs)

These knobs were tuned against `tests/bench_arena.cpp` (see
[docs/benchmark-method.md](docs/benchmark-method.md)) and locked at their chosen values; each is a
single constant with a rationale comment:

- **Repeated strategy: single-pass growable.** A two-pass exact-size variant (pre-count, then fill)
  cut memory to ≈ 0.35× protoc's but cost ≈ +65 % decode time, so it was rejected.
- The arena chunk cap (`kMaxChunk`, 96 KiB) and the inline-sub-message cutoff (16 bytes) were swept
  with [`tests/bench_arena.cpp`](tests/bench_arena.cpp), whose knob-tuning comment gives the
  measurements.
- **Flatten budget = 4 decode arms** (`LayoutOptions::flatten_budget`, applied in
  `arenagen/layout.cpp`). The comment on `flatten_budget` in
  [`layout.hpp`](include/rapidproto/arenagen/layout.hpp) explains the mechanism and gives the
  compile-time totals and the known gap. The totals come from eight googleapis schemas of 1 to 288
  messages, with every decoder instantiated in one TU
  (`google/{ads/googleads/v21/services/reach_plan_service, cloud/dialogflow/v2/session,
  cloud/aiplatform/v1/prediction_service, container/v1beta1/cluster_service, rpc/status,
  type/datetime, longrunning/operations, api/httpbody}.proto`, g++-13 `-O3 -DNDEBUG`). Two of the
  totals are censored, at different caps, so they bound the trend rather than measure it: at budget
  32 one schema hadn't finished after 240 s, and unbounded the total passed 430 s with two schemas
  stopped at 120 s, one of which alone needs more than 280 s. On throughput no decode regression was found.
  The arms that read lower decode leaf messages whose code is identical at every budget, and a
  cross-build comparison carries too much [placement noise](docs/benchmark-method.md#code-placement)
  to give a figure. Adding `|| own_arms > budget` to the mark condition would close the known gap,
  at the cost of marking wide leaves; across googleapis the widest exempt over-budget message has 21
  arms.

## Debug dumper emitter

The output format is described in [docs/dumper.md](docs/dumper.md), and the generator and its
runtime in the comments of [`dumpgen/generator.hpp`](include/rapidproto/dumpgen/generator.hpp),
[`src/dumpgen/generator.cpp`](src/dumpgen/generator.cpp) and
[`dump_runtime.hpp`](include/rapidproto/dump_runtime.hpp).

## Shared emitter infrastructure

Both emitters work over the same analyzed AST, so they share (rather than duplicate) the
generator-agnostic pieces (the `codegen/` module; neither emitter depends on the other):

- **`Printer` + the C++ naming layer** (`codegen/{printer,naming}.hpp`): the `$placeholder$` text emitter
  and `CppNameTable` (proto FQN → C++ name, identifier sanitization, `package a.b → namespace
  a::b`, the
  `--namespace-prefix` and `model_namespace` nesting; see [Coexistence
  design](#coexistence-design)).
- **The scalar/wire codegen table** (`codegen/wire.hpp`): the `scalar → {wire type, read call, value
  conversion}` table + packability predicate, which is literal wire-format knowledge, identical
  for both
  emitters, naming `::rapidproto::` runtime helpers. (Value-typed concerns, like streamgen's
  callback type
  and arena's storage type, stay each emitter's own.)
- **The FQN → node type index** in the front-end `SymbolTable`, built during the resolver's type walk, so
  neither emitter re-walks the AST to resolve a referenced type.
- **The CLI driver** (`cli/driver.hpp`): flag parsing (with a hook for model-specific flags like the arena
  model's `--unknown-present`), the resolve → analyze step, and header writing, shared by the CLI
  main.
- **The field-order-threaded loop shape** (`codegen::`): a single shape generator emits the threaded decode
  loop both models run (see [Field-order threading](#field-order-threading)); each emitter
  supplies only its
  per-field body (materialize into the node, or fire the callback / skip).

### Field-order threading

[docs/optimizations.md](docs/optimizations.md#field-order-threading) explains the loop shape, and
the comments in [`codegen/emit.hpp`](include/rapidproto/codegen/emit.hpp) cover the probe order and
the fields that can't be threaded. An if-chain in place of the hub `switch`, and a `memcpy` for a
single fixed-width field, both looked faster and turned out to be
[placement](docs/benchmark-method.md#code-placement) artifacts; neither was adopted.

**Targets.** `rapidproto_lib` (front-end + wire reader) underlies everything; `rapidproto_codegen_lib`
(the shared layer + the embedded `runtime.hpp` text) builds on it; `rapidproto_streamgen_lib`,
`rapidproto_arenagen_lib`, and `rapidproto_dumpgen_lib` are the emitter libraries (`dumpgen` links
`arenagen` publicly, since its API surfaces arenagen's `SynthNames` and `LayoutSet` to match the arena
header); the one `rapidprotoc` CLI links all three, each linking `rapidproto_codegen_lib`. Each
emitter's runtime header (`runtime.hpp`, `arena_runtime.hpp`, `dump_runtime.hpp`) is embedded into the
CLI at build time (`cmake/embed_runtime.cmake`) so it can never drift, and dropped into the out-dir on
each invocation.

---

## Coexistence design

`rapidprotoc` emits both decode models for one schema so they compile together in a single translation
unit. Three pieces make that work:

- **Per-model ROOTS.** Each model owns a root segment between the prefix and the package:
  `<prefix>::arena::pkg::Msg` and `<prefix>::stream::pkg::Msg`, driven by `model_namespace` on
  `CppNameTable` (`kArenaRoot` / `kStreamRoot`, threaded through `build_cpp_names`). Roots rather
  than a sub-namespace *inside* the package is what makes coexistence unconditional: the generator
  introduces no name into package scope, so a top-level type of any name - including `stream` -
  cannot collide with one. It also keeps generated code out of protoc's namespace, so a `.pb.h` and
  a `.rp.hpp` for one schema compile together (one narrow exception - protoc putting a TYPE
  exactly where a root opens - is documented in docs/using-both-models.md).
- **Shared enums under their own root.** A schema's enums are emitted ONCE into
  `<stem>.rp.common.hpp` at `<prefix>::common::pkg`, by `codegen::emit_common_header`. Both decoders
  `#include` it (re-exported via an IWYU `export` pragma, so a TU that includes only the decoder still
  "directly provides" the enums) and each aliases every enum into its own model namespace, so
  `<prefix>::arena::pkg::State` and `<prefix>::stream::pkg::State` name one type. A third root rather
  than package scope keeps the ids model-independent while leaving package scope empty of anything
  the generator invented. NESTED enums are shared the same way, through a **namespace mirror** of the
  message nesting (`rp::common::pkg::Msg::Kind`), aliased back into each model's class. The mirror
  reuses the ids the model already assigned, so its path is the model path with the root swapped and
  no second dedup pass exists; namespaces rather than scope structs, since a namespace cannot be
  named as a type and so cannot be mistaken for the message.
- **Parse once, emit per model.** `rapidprotoc` runs the front-end once, builds a name table per selected
  model, and emits the common header plus the selected decoders into one out-dir. The common
  header is
  model-agnostic, so it is byte-identical whichever model(s) are requested.

**Invariant.** Each model's generated output is byte-identical whether that model is generated alone or
together with the other - so a consumer adds the second model without touching the first. Both golden
suites assert this (regenerating with `rapidprotoc --arena` or `--stream` produces no change), and
`examples/consumer` decodes the same bytes with both models in one TU as an end-to-end check.

Using the decoders next to protoc's generated headers, and `--namespace-prefix`, are covered in
[docs/using-both-models.md](docs/using-both-models.md#next-to-protoc-generated-code) and
[docs/integration.md](docs/integration.md#the-root-namespace).

---

## Normalization truth tables

The rules the parser + feature pass + type-resolution fixup implement.

**Field presence**

| Syntax | singular scalar/enum | `optional` | message-typed singular | `required` | repeated |
|---|---|---|---|---|---|
| proto2 | Explicit | Explicit | Explicit | Required | (n/a) |
| proto3 | Implicit | Explicit | Explicit¹ | - | (n/a) |
| editions | from `field_presence` (default Explicit) | - | Explicit¹ | `LEGACY_REQUIRED` → Required | (n/a) |

¹ message-typed fields are forced to Explicit by the type-resolution fixup (the parser sets Implicit
before the type kind is known).

**Repeated encoding** (only for `is_repeated`)

| Type | proto2 | proto3 | editions |
|---|---|---|---|
| packable scalar | Expanded | Packed | from `repeated_field_encoding` (default Packed) |
| string/bytes/message/enum | Expanded | Expanded | Expanded² |

An explicit `[packed = ...]` overrides. ² A repeated message/enum is forced Expanded by the
type-resolution fixup; an editions `repeated_field_encoding` on a repeated *enum* is therefore not
reflected (a documented simplification; decoders accept both wire forms).

**Enum openness**

| proto2 | proto3 | editions |
|---|---|---|
| Closed | Open | from `enum_type` (default Open) |

---

## Known limitations and non-goals

**Intentional non-goals:**

- No semantic validation, no [serialization](README.md#when-not-to-use-rapidproto) and no JSON codec
  (`json_format` and `json_name` are never interpreted).
- The debug dumper prints a [well-known type](docs/dumper.md#what-it-prints) as its plain fields,
  with no JSON special form.
- The debug dumper shows whether a message [had unknown fields](docs/dumper.md#what-it-prints),
  never what they held.
- A duplicate singular sub-message fails the arena decode instead of being
  [merged](docs/semantics.md#fields-that-appear-more-than-once). Merging was prototyped and declined
  because it added `.text` to every decoder with such a field.
- gRPC is [out of scope](README.md#when-not-to-use-rapidproto); the parser skips `service` and
  `rpc` definitions.
- **`extend` / extension fields are retained but not emitted.** The AST keeps the extension registry
  (for a future typed-extension consumer), but no emitter emits typed extension accessors today: an
  extension is "a field not in your schema", so streamgen surfaces it via the untyped unknown-field
  handler and arenagen drops it.
- A MessageSet (`option message_set_wire_format = true`) decodes as
  [unknown fields](docs/semantics.md#unknown-fields); the option draws a warning naming the message
  rather than an error.
- **Options: raw except the decode-relevant set.** Option values are kept verbatim as a text-format value
  tree; only `packed`, the `features.*` set, and proto2 `default` are lifted into typed fields. No
  `descriptor.proto` dependency.
- The **schema** parser's recursion (over trusted nested `.proto` declarations) is unbounded, a deliberate
  non-goal. The **decoders** over untrusted *wire* input are bounded: the wire reader caps group
  nesting
  (`kMaxGroupDepth`) and the arena decoder caps sub-message nesting (`kMaxDecodeDepth`).
- The arena decoder drops unknown fields; a [decode profile](docs/profiles.md#unknown-fields) can
  record only whether a message had any.
- Type resolution uses progressive scope search rather than protobuf's first-component-binds rule; for
  valid input the result is identical (shadowing edge cases `protoc` rejects are not diagnosed).
- The parser is over-permissive where `protoc` would reject (`optional`/`required` in editions, `extend` in
  proto3, `import option`, `export` and `local` in any syntax), which is harmless under
  trust-protoc. The same applies to
  `group`: the cardinality is optional where the spec makes it mandatory, the name is not required
  to start uppercase, groups are not gated to proto2, and a `group G` beside a field `g` is deduped
  rather than refused. A oneof body is the one position that matches the spec exactly, since
  `OneofGroupDecl` has no cardinality slot at all.
- An editions `repeated_field_encoding` on a repeated *enum* is not reflected in `repeated_encoding` (forced
  Expanded); decoders accept both wire forms regardless.
- Closed enums decode as [open](docs/semantics.md#enums); the front-end resolves `EnumOpenness`, but
  no emitter reads it.

**Deferred** (worth fixing if the trust-protoc assumption is relaxed):

- A missing `weak` import is a hard error (`protoc` treats weak as optional).
- A hex/octal integer literal overflowing `uint64` collapses to a wrong float value (decimal overflow is
  handled correctly); an octal string escape `> \377` truncates its high bit; text-format
  `-someident` is
  rejected.

A future `validate(FileSet)` pass is the natural home for the checks RapidProto intentionally skips.
