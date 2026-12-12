# Fuzzing the arena decoder

The `rapidproto-fuzz` crate holds the [cargo-fuzz](https://github.com/rust-fuzz/cargo-fuzz)
target [`fuzz_arena`](fuzz_targets/fuzz_arena.rs). It feeds each input to several generated arena
decoders built with AddressSanitizer. After each successful decode it reads every field by
formatting the message with `Debug` into a byte-counting sink. The decoders are the committed
goldens in [`rust/rustgen-golden/goldens/`](../goldens/), pulled in by the `rustgen-golden`
crate with `include!`. They're the same code the generator writes for these schemas in a user's
build. The target is part of the testing behind
[the security promise for malformed input](https://github.com/VeaaC/rapidproto/blob/main/SECURITY.md#testing).
The decoded messages cover:

- proto3 strings, repeated fields, maps and oneofs, with recursion up to the depth limit
- proto2 groups, packed fields and fixed-width fields
- more than 64 `required` fields, enough for a required mask wider than one word
- unknown-field tracking
- a [decode profile](../../../docs/profiles.md) with dropped fields and raw sub-messages, groups
  among them, followed by a decode of one raw payload in a second arena

To run it, you need a nightly toolchain and cargo-fuzz, installed once with
`cargo install cargo-fuzz`. Then, from `rust/rustgen-golden`:

```sh
mkdir -p fuzz/corpus/fuzz_arena
cargo +nightly fuzz build fuzz_arena
cargo +nightly fuzz run fuzz_arena fuzz/corpus/fuzz_arena fuzz/seeds/fuzz_arena
```

[libFuzzer](https://llvm.org/docs/LibFuzzer.html) adds the inputs it finds to the corpus in
`fuzz/corpus/`, which is gitignored and kept between runs, so a new run picks up the coverage
earlier runs reached. libFuzzer only reads `fuzz/seeds/`, which holds four encoded messages
copied from [`tests/wire_fixtures/`](../../../tests/wire_fixtures/). They give it well-formed
messages to mutate; random bytes seldom get a tag and its length right.

A run goes on until it crashes or you stop it. To bound it, pass libFuzzer flags after `--`, such
as `-- -max_total_time=300` for five minutes or `-- -runs=N` for N inputs.

A prebuilt Linux cargo-fuzz defaults to a musl target, whose standard library usually isn't
installed and whose static libc ASan rejects. With one of those, add
`--target x86_64-unknown-linux-gnu` (or your host's gnu triple) to every `build` and `run`, as CI
does. A cargo-fuzz built by `cargo install` already targets the host.

## Crashes

A crash stops the run and saves the input in `fuzz/artifacts/fuzz_arena/`, which is gitignored
too. To replay it, pass the file in place of the directories:

```sh
cargo +nightly fuzz run fuzz_arena fuzz/artifacts/fuzz_arena/<file>
```

## CI

The `fuzz` job in [`rust-ci.yml`](../../../.github/workflows/rust-ci.yml) runs on every pull
request and every push to main, with the latest nightly and a prebuilt cargo-fuzz. It builds the
target, then fuzzes from the seeds for 30 seconds. An input that takes more than ten seconds fails
the job, as a crash does. Longer runs happen locally, as they do for the
[C++ fuzzers](../../../CONTRIBUTING.md#fuzzing).
