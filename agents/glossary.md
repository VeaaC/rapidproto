# RapidProto glossary

This glossary is written for coding agents working in this repository; human contributors find
what they need in [CONTRIBUTING.md](../CONTRIBUTING.md), which sends them here for the terms.

One preferred term per concept. "Introduced on" names the page that explains the term; every
other page uses the word plainly and links there the first time. Don't gloss a term on a page
that isn't its home. The definitions below say what a term means; they are not sentences to
paste. A sentence such as "It builds no message and allocates nothing", met on three pages,
reads as a template.

## The project and its parts

**RapidProto**. A code generator that turns `.proto` schemas into Protobuf decoders for C++ and
Rust. Write it like that in prose; `rapidproto` only as a crate or namespace name. Introduced
on: the [README](../README.md).

**generator**. The program that reads schemas and writes decoder code: the `rapidprotoc`
command in C++, and in Rust the code `rapidproto-build` runs during the build (also the
`rapidproto-rust` command). Avoid: compiler (for our tool), emitter (generator sources only).
Introduced on: the README's [quick start](../README.md#quick-start);
[docs/integration.md](../docs/integration.md#the-rapidprotoc-cli) for the C++ CLI.

**runtime**. The code the generated decoders depend on: the headers `rapidprotoc` copies into
the output directory, or the `rapidproto` crate. Avoid: library (for the headers), support
code. Introduced on: [docs/integration.md](../docs/integration.md) (C++), the
[`rapidproto` crate root](https://docs.rs/rapidproto/latest/rapidproto/) (Rust).

**schema**. A `.proto` file, or the set of them a generation reads. Say "schema" in prose and
`.proto` when naming a file. Avoid: proto, descriptor.

**generated code**, **generated decoder**. What the generator writes for a schema.

**decoder**. A generated type you call `decode` on. Say "the arena decoder" or "the streaming
decoder" when it matters which. Avoid: parser (reserved for the schema front-end), reader.

## The two decoders

**arena decoder**. The decoder that reads the whole message into an arena and gives you a
read-only message with an accessor per field. Introduced on: the README's
[Two decoders](../README.md#two-decoders) (briefly), [docs/arena.md](../docs/arena.md) (in full),
the `rapidproto`
[crate root](https://docs.rs/rapidproto/latest/rapidproto/#arena-and-streaming-decoders) (Rust).

**streaming decoder**. The decoder that reads the input once, calls your handler for each field
you asked for, and builds no message. Preferred in prose for both languages. Code names keep
their spelling: `--stream`, `Config::stream`, the `stream` module, `msg_stream!`. Avoid:
stream decoder, streaming model, visitor model. Introduced on: the README's
[Two decoders](../README.md#two-decoders) (briefly), [docs/streaming.md](../docs/streaming.md),
the [`rapidproto::stream`][stream] module docs.

**model**, as in "both models" or "the two decode models". Use sparingly; "the two decoders"
is usually clearer. Avoid: kind of decoder, strategy, mode (collides with field modes).

**message**. A decoded message, the thing the arena decoder returns; also the Protobuf concept
when the context is the schema. Avoid: tree, object tree, node, materialized tree.

**sub-message**. A message-typed field's value, including groups unless the text is about
groups. Avoid: nested message, child, embedded message, sub-decoder (for the streaming handle a
handler receives, say "the sub-message's decoder").

**accessor**. A generated method that reads one field of a decoded message, named after the
field. Avoid: getter. Introduced on:
[docs/arena.md](../docs/arena.md#what-each-field-kind-returns), the
[`example` module](https://docs.rs/rapidproto/latest/rapidproto/example/index.html#accessors)
(Rust). Elsewhere just say "accessor".

**handler**. The code the streaming decoder calls for a field, in both languages. C++ pages may
say "callback" where the C++ API's own words are at stake. Avoid: visitor (except for the Rust
`MsgVisitor` trait), listener. Introduced on:
[docs/streaming.md](../docs/streaming.md#handlers),
[`rapidproto::stream`](https://docs.rs/rapidproto/latest/rapidproto/stream/index.html#handlers).

**visitor** (Rust only). What you pass to a streaming `decode`: the value `msg_stream!` builds
from your handlers, or your own type implementing `MsgVisitor`. Introduced on:
[`rapidproto::stream`][stream].

**field tag type** (C++ streaming). The nested type `Person::name` that names a field in a
handler's signature. Avoid: tag type alone (collides with the wire tag). Introduced on:
[docs/streaming.md](../docs/streaming.md#handlers).

**member tag type** (C++ arena oneofs). The nested type `Person::Workplace::office` that names a
oneof member in a oneof handler's signature. It carries only `Value`, unlike a field tag type.
Introduced on: [docs/arena.md](../docs/arena.md#what-each-field-kind-returns).

**catch-all handler** (C++). A generic handler, such as `[](auto tag, auto value) -> void`, that
takes every field (or oneof member) without a handler of its own. Introduced on:
[docs/streaming.md](../docs/streaming.md#catch-all-handlers);
[docs/arena.md](../docs/arena.md#what-each-field-kind-returns) for oneofs.

## The arena

**arena**. The memory the arena decoder allocates the message in. It hands out memory by moving
a pointer forward, frees everything at once, and `reset` makes it reusable. Avoid: bump arena,
bump allocator (fine once, as the explanation on its home page), allocator. Introduced on:
[docs/arena.md](../docs/arena.md#the-arena), the
[`Arena`](https://docs.rs/rapidproto/latest/rapidproto/struct.Arena.html) type docs (Rust).
Elsewhere: "the arena", linked.

**reset**. `Arena::reset` makes the arena's memory available again and invalidates every
message decoded into it. Introduced on: [docs/arena.md](../docs/arena.md#the-arena),
[`Arena::reset`](https://docs.rs/rapidproto/latest/rapidproto/struct.Arena.html#method.reset).

**capacity limit**. `Arena::set_capacity_limit`: the most memory the arena may hold; a decode
that would exceed it fails. Avoid: cap, bound, memory limit. Introduced on:
[docs/arena.md](../docs/arena.md#limiting-memory), [`Arena::set_capacity_limit`][limit].

**borrows from the input**. Strings, bytes and raw payloads in a decoded message point into the
input bytes rather than copying them. Say it this way, with the consequence once per page where
it matters ("keep the input alive while you use the message"). Avoid: zero-copy, views into the
wire buffer. Introduced on: [docs/arena.md](../docs/arena.md), the `rapidproto`
[crate root](https://docs.rs/rapidproto/latest/rapidproto/#arena-and-streaming-decoders).

**owned message** / `decode_owned`. A decode that keeps the input and the arena together with
the message. C++: `rapidproto::decode_owned<T>` returns a `shared_ptr`. Rust:
`Msg::decode_owned` returns an `Owned<Msg>`. Avoid: self-contained decode, owning handle.
Introduced on: [docs/arena.md](../docs/arena.md#owned-messages),
[`Owned`](https://docs.rs/rapidproto/latest/rapidproto/struct.Owned.html).

**init struct** / `MsgInit` (Rust only). The struct of a message's fields that `Msg::new` builds
the message from and `to_init` returns. Avoid: builder, message literal. Introduced on: the
[`example`](https://docs.rs/rapidproto/latest/rapidproto/example/index.html#building-messages)
module docs.

## Input and wire format

**input**. The encoded message bytes you give a decoder. "The input" in a sentence about a
decode; "an encoded message" when contrasting with a decoded one. Avoid: wire bytes, the wire
buffer, the input wire buffer, serialized message bytes, payload (reserved for benchmarks and
`raw` fields), buffer.

**wire format**, **on the wire**. Protobuf's binary encoding; "on the wire" means "in the
encoded bytes". No definition needed.

**field number**, **wire type**, **tag**. Protobuf's words. Introduced only in an article whose
subject is the encoding; link to protobuf.dev's
[encoding guide](https://protobuf.dev/programming-guides/encoding/) elsewhere.

**varint**, **packed field**, **length-delimited**. Protobuf's words. Avoid LEN and VARINT in
capitals in prose. No definition needed outside an encoding article.

**unknown field**. A field whose number the schema does not declare. A declared field that
arrives with the wrong wire type is skipped but is not an unknown field. Introduced on:
[docs/semantics.md](../docs/semantics.md#unknown-fields),
[docs/profiles.md](../docs/profiles.md#unknown-fields) (unknown-field tracking),
[docs/streaming.md](../docs/streaming.md#unknown-fields) (the unknown handler).

**malformed input**. Input that violates the wire format. Decoders fail on it and never crash.
"Untrusted input" is input that may be malformed; use it in the security discussion. Avoid:
corrupt, adversarial, hostile.

## Schema concepts

**presence**, **default value**, **open enum**, **oneof**, **map**, **group**, **required**,
**repeated**, **well-known types**, **proto2 / proto3 / editions**. Protobuf's words; our
readers know them. State RapidProto's behavior (every enum is open; `[default = X]` is not
applied; a message field's presence is its null pointer or `Option`) on docs/semantics.md and on
the page that lists [accessor return types](../docs/arena.md#what-each-field-kind-returns), and
link there from elsewhere. Avoid: hazzer, has-bit (except in a sentence about implementation).

## Decode profiles

**decode profile**. A per-build description of what the arena decoder does with each field beyond
the schema's default: drop it, keep it as raw bytes, or track unknown fields. Preferred term in
prose. The flag `--field-modes`, the methods `Config::field_modes` and `Config::field_modes_file`,
and the `.modes` file extension keep their names. Avoid: field modes (in prose), modes file.
Introduced on: [docs/profiles.md](../docs/profiles.md), [`Config::field_modes_file`][modes].

**drop**, **raw**, **unknown-field tracking**. The three things a profile does. `drop` removes
a field and its accessor. `raw` keeps a message-typed field as its encoded bytes ("raw field",
"raw payload"). Unknown-field tracking adds `has_unknown_fields()`. Avoid: the unknown-fields
bit, detection bit. Introduced on: [docs/profiles.md](../docs/profiles.md).

## Errors and limits

**decode error**. What a failed decode reports: `ArenaDecodeError` (C++ arena), a
`DecodeStatus` whose `ok()` is false (C++ streaming), `DecodeError` with an `ErrorKind` (Rust).
Say "the decode fails" in prose rather than "returns a non-ok status". Introduced on:
[docs/arena.md](../docs/arena.md#errors),
[docs/streaming.md](../docs/streaming.md#errors-and-stopping-early),
[`DecodeError`](https://docs.rs/rapidproto/latest/rapidproto/struct.DecodeError.html).

**depth limit**. How deep sub-messages and groups may nest in the arena decoder: 100 levels,
`kMaxDecodeDepth` in C++ and `MAX_DECODE_DEPTH` in Rust. The streaming decoders have no limit
for sub-messages. Groups nested directly inside one another have a limit of their own in both
decoders, `kMaxGroupDepth` in C++ (also 100) and `MAX_DECODE_DEPTH` again in Rust. Avoid:
recursion cap, depth guard, nesting cap. Introduced on:
[docs/arena.md](../docs/arena.md#depth-limits).

## Build and integration

**stem**. The part of a generated file name that comes from the schema's path: `person` in
`person.rp.hpp`. Introduced on: [docs/integration.md](../docs/integration.md#file-names).

**common header**. `<stem>.rp.common.hpp`, which holds the schema's enums for both C++
decoders. Introduced on: [docs/integration.md](../docs/integration.md#the-output-directory),
[docs/using-both-models.md](../docs/using-both-models.md).

**root namespace** / `--namespace-prefix`. The `rp` in `rp::arena::pkg::Msg`. "Root namespace"
for the concept, the flag for the flag. Introduced on:
[docs/integration.md](../docs/integration.md#the-root-namespace).

**debug dumper** (C++). The `<stem>.rp.dump.hpp` that `rapidprotoc --dump` writes, and
`rapidproto::dump`, which prints a decoded arena message as JSON-like text for debugging. Not a
JSON codec or a serializer. Avoid: JSON output, pretty-printer. Introduced on:
[docs/dumper.md](../docs/dumper.md).

**module path** (Rust). The argument to `Config::new`, where the generated file is included.
Introduced on: [`Config::new`][config-new], the README's [Rust quick start](../README.md#rust).

**native generator** / **wasm generator** (Rust). The two ways `rapidproto-build` runs the
generator: compiled with your C++ compiler, or a WebAssembly build in an interpreter.
Introduced on: the [`rapidproto-build` crate root][build-root].

## Benchmarks

**throughput**. Bytes decoded per second; the number the benchmark pages compare.

**payload**. One encoded input the benchmark decodes, or a named family of them (`Dataset`).
Name what a payload contains the first time it appears on a page.

**baseline**. The decoder a ratio is measured against. Name it in the sentence or table header.

**scenario**, **arm**, **placement**, **quiesce**, **pinning**. Harness and method words.
Contributor pages only, each defined where first used. On the user benchmark page say
"payload" and "decoder".

## Words to avoid

materialize (decode into, build, keep), zero-copy (borrows from the input), TU (translation
unit), consumer (your code, your program, you), surface (as a noun for API), lever, knob,
story ("the ODR story"), by construction, load-bearing, honest (of code or tests), suits (as
in "suits a large message"), hub and threading except where their entry under
[Contributor terms](#contributor-terms) allows them.

## Contributor terms

These appear in [CONTRIBUTING.md](../CONTRIBUTING.md), [`check.sh`](../check.sh), the
[CI workflows](../.github/workflows/) and the test sources. Define each where a contributor first
meets it (CONTRIBUTING.md); use it plainly elsewhere.

**gate**. `./check.sh`, the checks that must pass before a commit. "The gate is green" means
every stage passed. Avoid: quality bar, one-stop bar, commit bar. Introduced on:
[CONTRIBUTING.md](../CONTRIBUTING.md#the-quality-gate).

**stage**. One check inside the gate: format, build and test on one compiler, tidy,
compile-fail, doc links, differential, and so on. `RAPIDPROTO_GATE_STAGES` selects stages.
Avoid: leg, step. Introduced on: [CONTRIBUTING.md](../CONTRIBUTING.md#the-quality-gate).

**tier**. A named group of stages run together: the default gate, `quick`, `compilers`, `deep`.
Introduced on: [CONTRIBUTING.md](../CONTRIBUTING.md#the-quality-gate).

**job**. One unit of work in a GitHub Actions workflow; it runs one or more stages. CI only.

**golden**. A checked-in expected output (an analyzed AST, a generated header, a layout dump)
that a test compares against byte for byte. "Regenerate the goldens" means running
[`tests/regen_goldens.sh`](../tests/regen_goldens.sh) after an intentional change. Avoid:
snapshot (benchmark result files), expected file. Introduced on:
[CONTRIBUTING.md](../CONTRIBUTING.md#goldens).

**fixture**. An input a test is built on: a schema under [`tests/corpus/`](../tests/corpus/), an
encoded message under [`tests/wire_fixtures/`](../tests/wire_fixtures/), the small OSM file
under [`examples/osm-pbf/testdata/`](../examples/osm-pbf/testdata/). A fixture is an input; a
golden is an expected output. Introduced on: [CONTRIBUTING.md](../CONTRIBUTING.md#goldens).

**corpus**. Two meanings: the in-tree test schemas (`tests/corpus/`) and the fetched corpus
(`build/corpus/`, about 8000 third-party schemas [`tests/fetch_corpus.py`](../tests/fetch_corpus.py)
downloads). Say "the test schemas" for the first and "the fetched corpus" for the second. The
fuzzers' input sets under `build/fuzz/corpus/` are "the fuzz corpus".

**sweep**. Running a check over every schema in the fetched corpus, each schema separately. The
`corpus` stage's sweep, also part of `deep`, puts each through `rapidprotoc`; the parse sweep only
parses them. The compile samples, which `deep` runs as well, compile only 175 of them, as C++ and
as Rust. Avoid: scan (reserved for the doc rot scans). Introduced on:
[CONTRIBUTING.md](../CONTRIBUTING.md#the-fetched-corpus). In the
[review process](review-process.md#a-sweep-of-comments-or-messages), a sweep is a pass over the
comments or messages of one area.

**differential test**. [`tests/differential.py`](../tests/differential.py): decode
protobuf-produced bytes with the generated decoder and compare every field with protobuf's own
result. Not "the differential" alone on first use.

**rot scan**. The `docs` stage's scans for code spellings the generator no longer emits.
check.sh only.

**compile-fail test**. A test that passes when a source file fails to compile with the expected
error; used for the C++ decoders and the debug dumper (the `cf` stage) and for the compile-time
rules of the Rust runtime and of generated Rust code.

**snapshot**. A benchmark result file written by [`tests/bench.py`](../tests/bench.py) `run`.
Benchmarks only.

**front-end**. The schema reader: lexer, parser, resolver and the semantic passes. The one place
"parse" is the right verb. Generator sources only;
[architecture.md](../architecture.md#terms) says "schema reader".

**emitter**. One of the code-generating libraries (`streamgen`, `arenagen`, `dumpgen`,
`rustgen`). Generator sources only; the docs, architecture.md included, say "generator".

**threading**, **hub**, **probe**. The decode loop's field-order dispatch: the hub is the switch
on the first tag byte; a probe is the compare against the next expected field's tag; threading
is the chain of jumps they form. Generator sources, the
[optimization article](../docs/optimizations.md), which defines them, and architecture.md, which
links the article's [field-order threading](../docs/optimizations.md#field-order-threading) section
at first use.

**kernel**. One of the packed-varint decode loops chosen per span (`ByteLoop`, `Swar`, `Struct`,
`Bulk1`, `Bulk2`, `Fixed`; see [`PackedKernel`](../include/rapidproto/runtime.hpp)). Runtime
headers and the optimization article only.

[stream]: https://docs.rs/rapidproto/latest/rapidproto/stream/index.html
[limit]: https://docs.rs/rapidproto/latest/rapidproto/struct.Arena.html#method.set_capacity_limit
[modes]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html#method.field_modes_file
[config-new]: https://docs.rs/rapidproto-build/latest/rapidproto_build/struct.Config.html#method.new
[build-root]: https://docs.rs/rapidproto-build/latest/rapidproto_build/#how-the-generator-runs
