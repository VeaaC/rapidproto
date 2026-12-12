# Fuzzing the arena decoder

The `rapidproto-fuzz` crate holds the [cargo-fuzz](https://github.com/rust-fuzz/cargo-fuzz)
target `fuzz_arena`. It feeds each input to several generated arena decoders built with
AddressSanitizer. After each successful decode it reads every field by formatting the message with
`Debug` into a byte-counting sink. The decoders are the committed goldens in
`rust/rustgen-golden/goldens/`, pulled in by the `rustgen-golden` crate with `include!`. They're
the same code the generator writes for these schemas in a user's build. The
target is part of the testing behind
[the security promise for malformed input](https://github.com/VeaaC/rapidproto/blob/main/SECURITY.md#testing).
The decoded messages cover:

- proto3 strings, repeated fields, maps and oneofs, with recursion up to the depth limit
- proto2 groups, packed fields and fixed-width fields
- more than 64 `required` fields, enough for a required mask wider than one word
- unknown-field tracking
- a [decode profile](../../../docs/profiles.md) that drops some fields and keeps sub-messages raw,
  groups and required and repeated ones included; the target then decodes the raw `blob` payload
  in a second arena

To run it, you need a nightly toolchain and cargo-fuzz, installed once with
`cargo install cargo-fuzz`. Then, from `rust/rustgen-golden`:

```sh
mkdir -p fuzz/corpus/fuzz_arena
cargo +nightly fuzz build fuzz_arena
cargo +nightly fuzz run fuzz_arena fuzz/corpus/fuzz_arena fuzz/seeds/fuzz_arena
```

[libFuzzer](https://llvm.org/docs/LibFuzzer.html) adds the inputs it finds to the first directory.
It's gitignored and kept between runs, so a new run picks up the coverage earlier runs reached.
The second directory holds the seeds, four encoded messages copied from `tests/wire_fixtures/`,
and libFuzzer only reads it. The seeds give it well-formed messages to mutate; random bytes seldom
get a tag and its length right.

A run goes on until it crashes or you stop it. To bound it, pass libFuzzer flags after `--`, such
as `-- -max_total_time=300` for five minutes or `-- -runs=N` for N inputs.

A prebuilt cargo-fuzz defaults to a musl target, whose standard library usually isn't installed
and whose static libc ASan rejects. With one of those, add `--target x86_64-unknown-linux-gnu`
(or your host's gnu triple) to every `build` and `run`, as CI does. A cargo-fuzz built by
`cargo install` already targets the host.

## Crashes

A crash stops the run and saves the input in `fuzz/artifacts/fuzz_arena/`, gitignored like the
corpus. To replay it, pass the file in place of the directories:

```sh
cargo +nightly fuzz run fuzz_arena fuzz/artifacts/fuzz_arena/<file>
```

## CI

The `fuzz` job in [`rust-ci.yml`](../../../.github/workflows/rust-ci.yml) runs on every pull
request and every push to main, with the latest nightly and a prebuilt cargo-fuzz. It builds the
target and then fuzzes for 30 seconds from the seeds, with `-max_total_time=30 -timeout=10`.
Longer runs happen locally, as they do for the C++ fuzzers.
