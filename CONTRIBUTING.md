# Contributing to RapidProto

The generator and the C++ runtime are written in C++17. To get a change in, you build it with two
pinned compilers, run `./check.sh` until every check passes, then open a pull request against
`main`, where CI runs those checks and more on other platforms. Read Part I of
[architecture.md](architecture.md) before you change any code. It takes about ten minutes and
covers the terms, the source layout, the rules and invariants a change must keep, and the
subsystem map. Part II is reference for one subsystem at a time. If you're planning a feature,
check [Known limitations and non-goals](architecture.md#known-limitations-and-non-goals) first.
The README's [When not to use RapidProto](README.md#when-not-to-use-rapidproto) lists what it
doesn't do.

## Tools

`./check.sh` needs these installed:

- `g++-13` and `clang++-20`, which the `gcc` and `clang` presets in
  [`CMakePresets.json`](CMakePresets.json) name. [`check.sh`](check.sh) configures both presets
  before any stage and stops if either fails.
- `clang-format-20` and `clang-tidy-20`
- CMake 3.21 or newer with Ninja or Make. The presets leave the generator to CMake, which uses
  Make unless you set `CMAKE_GENERATOR=Ninja`.
- bash 4.4 or newer. With an older bash, `check.sh` exits and points you at
  [`tests/system_build_test.sh`](tests/system_build_test.sh), covered at the end of
  [The quality gate](#the-quality-gate).
- `python3` and `git`

The rest is optional. [The differential test](#the-differential-test) needs `protoc` and protobuf's
Python bindings, plus plain `g++` for its harnesses unless you pass `--cxx`. It also uses `cargo`
and `rustc` if they're installed. The `rust` stage needs `cargo` with clippy and rustfmt, and runs
[`check-wasm.sh`](rust/rapidproto-build/wasm/check-wasm.sh) when it finds a wasi-sdk, which must
then be 34.0 (see [Rust](#rust)). Its C and C++ builds use `cc` and `c++` unless `CC` and `CXX` name
others. The `format` stage checks the Rust files only if rustfmt is installed, and prints a note
when it isn't. `./check.sh deep` needs `llvm-cov-20`,
`llvm-profdata-20` and clang-20's libFuzzer and sanitizer runtimes. CI installs its tools with
[`.github/actions/setup-toolchain/action.yml`](.github/actions/setup-toolchain/action.yml), which is
the full package list.

## Building and testing

```sh
cmake --preset gcc
cmake --build --preset gcc
./build/gcc/rapidproto_tests
```

That's a Debug build in `build/gcc` with warnings as errors, followed by the Catch2 suite. The
`clang` preset builds in `build/clang`. Without the pinned compilers, the `default` (Debug) and
`release` presets use your system compiler with `-Werror` off.

The first configure may print some `rapidproto: ... skipping ...` lines about benchmark programs
that need protobuf, protozero, [the fetched corpus](#the-fetched-corpus) or an OSM extract. You
don't need any of them to build, test or pass `./check.sh`.

## The quality gate

```sh
./check.sh
```

`./check.sh` is the gate, and every one of its stages has to pass before you commit. Each stage is
one check, named by a short key. The default gate runs these:

| Stage | What it checks |
|---|---|
| `format` | The hand-written C++ matches clang-format-20 and the Rust workspace matches rustfmt (dry runs) |
| `docs` | Relative links and anchors in tracked Markdown files, a link to every `docs/` page from `README.md` and `docs/README.md`, and a few checks for outdated code names |
| `fixtures` | Shell and Python syntax, test-file and public-header registration, the embedded well-known types, `tests/check_fixture_coverage.sh` |
| `gcc`, `clang` | A build with zero warnings, `rapidproto_tests`, a test case from every test file, the two programs in [`examples/consumer`](examples/consumer/); `gcc` also runs [`tests/streamgen_compile_bench.sh`](tests/streamgen_compile_bench.sh) `--check` and the [decode profile](docs/profiles.md) link check |
| `cf` | Compile-fail tests for the streaming decoder, the arena decoder and the [debug dumper](docs/dumper.md) |
| `fuzz` | The fuzz harnesses pass a syntax-only compile |
| `tidy` | clang-tidy-20, strict on the library and relaxed on tests |
| `rust` | Rust CI's `lint`, `test` and `bench` jobs, and `check-wasm.sh` |
| `cxx20` | Generated headers compile as C++20 and C++23 |
| `names` | The header paths `rapidproto_generate()` predicts match the ones `rapidprotoc` writes |
| `differential` | The differential test |

A compile-fail test passes only if the compiler rejects its source file with the expected error.
One more key, `corpus`, isn't in the default gate. It runs the sweep, which walks the fetched
corpus schema by schema.

The stages' output appears only once all of them have finished. The summary at the end lists how
long each stage took, which ran and which failed. Its last lines are usually enough to see what
broke:

```sh
./check.sh | tail -20
```

The full output of each stage stays in `build/gate-logs/<stage>`, where `build/gate-logs` links to
the latest run. To run only some stages, or all but some, set one of two variables:

```sh
RAPIDPROTO_GATE_STAGES='gcc tidy' ./check.sh
RAPIDPROTO_GATE_SKIP='tidy' ./check.sh
```

Separate keys with spaces. Setting both variables is an error. `corpus` and `differential` build the
binaries they need in `build/gcc`, so they also run without `gcc`. Three stages can skip without
turning the gate red: `differential` when `protoc` or the protobuf bindings are missing, `corpus`
when nothing has been fetched, and `rust` when `cargo` is missing. The summary lists such a stage as
"self-skipped (missing tool or data)".

The default gate is one tier, a fixed set of checks. Given an argument, `check.sh` runs `fix`,
`format` or one of three other tiers:

- `./check.sh fix` applies clang-format and rustfmt to your files, then runs the default gate. You
  don't need a plain `./check.sh` after it.
- `./check.sh format` runs only the `format` stage's checks, in a few seconds, without configuring
  the presets. To run it before each commit, enable the pre-commit hook in
  [`.githooks/`](.githooks/) with `git config core.hooksPath .githooks`. The hook checks the working
  tree, so unstaged changes count too.
- `./check.sh quick` rewrites your files as `fix` does, then builds and tests with gcc only. It
  isn't enough before a commit.
- `./check.sh compilers` runs `gcc`, `clang`, `cf` and `fuzz`, the stages whose results can depend
  on the CPU.
- `./check.sh deep` runs none of the default stages. It runs the test suite under ASan and UBSan,
  fails if the library's line coverage drops below 85% (`COV_FLOOR`), runs each
  [fuzzer](#fuzzing) for a short time and runs the checks over the fetched corpus. Last, it reruns
  the [golden](#goldens) regeneration scripts and fails if they change anything under `tests/` or
  a Rust golden. That check is skipped while any of those has uncommitted changes.

If your bash is older than 4.4 (macOS ships 3.2) or you lack the pinned compilers, run
`tests/system_build_test.sh` instead. It builds the `default` preset, runs ctest on the unit suite
and two example decodes, then the three compile-fail scripts with `c++`. It works with any
compiler but skips the warnings check. CI's Linux jobs run everything else on your pull request.

## CI

[`ci.yml`](.github/workflows/ci.yml) runs the default gate on every pull request and every push to
`main`, spread over several jobs. It leaves out the `rust` stage, whose checks [Rust CI](#rust)
runs. Other jobs add what a local `./check.sh` doesn't run:

- `./check.sh deep` and the checks over the fetched corpus
- `./check.sh compilers` on arm64
- `tests/system_build_test.sh` on macOS with AppleClang and libc++
- an MSVC Debug build and ctest on Windows
- Release builds with `-Werror` on both pinned compilers
- an installed package, with `examples/consumer` building against it through `find_package` and
  the generated headers compiled as C++20 and C++23
- `conan create`

[`pages.yml`](.github/workflows/pages.yml) builds the documentation site on every pull request and
runs [`tests/site_check.py`](tests/site_check.py) over it, checking links, anchors, the base path
and the sidebar. Renaming a heading can fail a docs-only pull request there, so for a docs change,
run the same build locally with Docker as the comment at the top of `pages.yml` shows.

## Making a change

The `format` stage checks all hand-written C++ against clang-format-20: everything under `include/`,
`src/`, `tests/` and `examples/`, benchmarks and fuzz harnesses included, and the Conan test
package. Only the vendored Catch2 and the generated `src/wellknown_generated.cpp` are exempt. It
checks the Rust workspace against rustfmt. Neither tool rewraps comments. Keep them within 100
columns yourself.

Write docs, comments and messages in plain words, using the terms in the
[glossary](agents/glossary.md). Comments hold what the code can't show, such as an invariant or the
reason for a choice a reader might otherwise undo, and leave the history to the commit message.
Diagnostics look like a compiler's, `file:line:col: error: message`, or `error: message` without a
location, with the message in lowercase, no final period and the offending name in single quotes.
When the user has to act on one, a `note:` line below it says what to do. Coding agents follow the
detailed guides in [agents/](agents/), which you can read too.

No input bytes may crash a decoder or the runtime or lead to undefined behavior. Schemas are
trusted, but the schema reader still has to answer a malformed one with a diagnostic, which is
what [`fuzz_parser`](#fuzzing) checks. [SECURITY.md](SECURITY.md#threat-model) has the threat
model.

Some additions have to be registered before the checks pass:

- A new `tests/test_*.cpp` goes into `add_executable(rapidproto_tests ...)` in
  [`CMakeLists.txt`](CMakeLists.txt) and needs at least one test case.
- A new public header under `include/rapidproto/` gets an `#include` in
  [`src/header_self_contained.cpp`](src/header_self_contained.cpp).
- A new or renamed page under `docs/` goes into the page lists in [docs/README.md](docs/README.md)
  and the README's [Documentation](README.md#documentation) section, and into
  [`.github/pages/_data/nav.yml`](.github/pages/_data/nav.yml). The `docs` stage fails if
  `README.md` or `docs/README.md` doesn't link the page, and the site check fails if the sidebar
  leaves it out.

[CHANGELOG.md](CHANGELOG.md) records user-visible changes to the C++ side: `rapidprotoc`, the code
it generates, the CMake package, the runtime headers, the release downloads, the Conan recipe and
the vcpkg port. The Rust crates aren't in it. If your pull request changes any of those in a way
users will notice, add an entry under `## Unreleased`: one sentence on what changed for users, and
one on what they have to do about it, if anything. A change that breaks compatibility goes under
`### Breaking`. The version number stays as it is until the release pull request. The
compatibility policy at the top of `CHANGELOG.md` says which releases may break what.

Benchmark numbers live in [docs/benchmarks.md](docs/benchmarks.md), and the README's headline
figures come from it. Only a release pull request changes them, whether the release is of C++ or
of Rust. It measures every benchmark again, in both languages, and the compile cost. Then it
updates the numbers, the comparison between the two languages, the dates the page gives them and
every claim the docs and READMEs make from them. A pull request that adds a payload, a competitor
crate or a column to the benchmarks leaves its numbers off the page until the next release.
[docs/running-benchmarks.md](docs/running-benchmarks.md) shows how to run and compare benchmarks,
the benchmark page's [Reproducing](docs/benchmarks.md#reproducing) section lists what they need,
and [docs/benchmark-method.md](docs/benchmark-method.md) explains what the numbers measure.

Keep commit messages short. A pull request's description says what the change does once it's
merged. It leaves out how the change got there and the test results (CI shows those). It lists
any fact the change removes from the docs or comments. Make it about as long as the change needs;
even a large change rarely needs more than 40 lines.

## Goldens

A golden is a committed file holding the exact output a test expects. If the code's output
differs from it by a single byte, the test fails. Most live in [`tests/golden/`](tests/golden/)
and the other `tests/*_golden/` directories, which hold the analyzed AST, wire structure, each C++
generator's output and the arena layout plan. The Rust generator's goldens are
[`rust/rustgen-golden/goldens/`](rust/rustgen-golden/goldens/),
[`rust/rustgen-golden/src/lib.rs`](rust/rustgen-golden/src/lib.rs) and
[`rust/rapidproto/src/example/weather.rs`](rust/rapidproto/src/example/weather.rs).

Don't edit a golden by hand. After a change that's meant to alter generated code or the AST or wire
dumper's output, regenerate them all, read the diff and run the gate:

```sh
tests/regen_goldens.sh
git diff
./check.sh
```

The diff shows what your change did to the generated code, including anything you didn't intend.
Commit the goldens with the change. [`tests/regen_goldens.sh`](tests/regen_goldens.sh) builds
`build/gcc/rapidprotoc` with the gcc preset first. For the streaming, arena and dump goldens, it
and the two scripts it calls overwrite each committed file and fail if one is no longer produced.
They skip a file that doesn't exist yet, without a word. So for a new streaming, arena or dump
golden, add its schema to the script that makes it, create the golden as an empty file, then
rerun `tests/regen_goldens.sh`. That run writes all the other goldens from scratch, including the
Rust ones and any new ones.

Fixtures are the inputs tests read, such as the test schemas in [`tests/corpus/`](tests/corpus/),
the encoded messages in [`tests/wire_fixtures/`](tests/wire_fixtures/) and the small OSM file in
[`examples/osm-pbf/testdata/`](examples/osm-pbf/testdata/). A new schema among the namespace edge
cases in [`tests/corpus/nsedge/`](tests/corpus/nsedge/) needs its goldens generated, an entry in
`tests/regen_goldens.sh` and [`tests/regen_arenagen_goldens.sh`](tests/regen_arenagen_goldens.sh),
and a case and an `#include` in [`tests/test_streamgen.cpp`](tests/test_streamgen.cpp) and
[`tests/test_arenagen.cpp`](tests/test_arenagen.cpp).
[`tests/check_fixture_coverage.sh`](tests/check_fixture_coverage.sh), in the fixtures stage, fails
until the goldens, the script entries and the test cases are in place, and its message lists the
steps.

## Rust

[rust/README.md](rust/README.md) describes the crates in the [`rust/`](rust/) Cargo workspace.
[`rust-ci.yml`](.github/workflows/rust-ci.yml) checks them on every pull request and push to `main`.
Its `lint`, `test` and `bench` jobs run [`rust/ci.sh`](rust/ci.sh). The gate's `rust` stage runs it
too, then the wasm-blob job's `check-wasm.sh`. Only CI runs Miri, the fuzzer, the MSRV build, the
docs.rs build and the generators on macOS and Windows. The stage builds with the toolchain rustup
picks, while CI uses the latest stable, so if your default toolchain is older, set
`RUSTUP_TOOLCHAIN=stable`. Without the C++ tools the gate needs, run `rust/ci.sh lint test bench` on
its own. The differential stage builds Rust too, and `./check.sh deep` adds the
[Rust compile sample](#the-fetched-corpus) over the fetched corpus.

Changing only C++ can still break Rust CI, because the Rust generator in
[`src/rustgen/`](src/rustgen/) is C++. It's built from the same schema-reader sources as
`rapidprotoc`, plus the code-generation naming, the arena layout planner, decode profiles and the
runtime headers `runtime.hpp` and `arena_runtime.hpp`.

`rapidproto-build` carries the generator twice.
[`rust/rapidproto-build/cpp/`](rust/rapidproto-build/cpp/) holds copies of its C++ sources and the
project headers they include, with a `version.hpp` made from `project(VERSION)` in
[`CMakeLists.txt`](CMakeLists.txt). [`rustgen.wasm`](rust/rapidproto-build/wasm/) is the same
generator built for WebAssembly. The crates' tests and the Rust compile sample run these committed
copies, so they don't see a change until you rebuild them. After you change a file that `cpp/`
copies, [`src/rustgen/wasm_entry.cpp`](src/rustgen/wasm_entry.cpp) or the project version,
regenerate the goldens and rebuild both copies, then run the gate:

```sh
tests/regen_goldens.sh
rust/rapidproto-build/wasm/build-wasm.sh
./check.sh
```

Commit what the first two write. `rapidproto_tests` compares the Rust goldens' text but doesn't
compile them. The `rust` stage compiles and tests them, and a regenerated golden can break a Rust
test that never mentions it.

`build-wasm.sh` only works with wasi-sdk 34.0, installed in `/opt/wasi-sdk` or wherever `WASI_SDK`
points. Rust CI's wasm-blob job shows where to download it.
`check-wasm.sh`, next to it, rebuilds in a temporary directory and tells you whether the committed
files are out of date. The wasm-blob job runs it.

## The differential test

The differential test, [`tests/differential.py`](tests/differential.py), checks the generated
decoders against protobuf. Protobuf builds random messages through reflection and serializes them,
the generated C++ arena decoder decodes the same bytes, and the script compares every field. With
`cargo` and `rustc` installed, the generated Rust arena decoder decodes every payload too.

```sh
python3 tests/differential.py
python3 tests/differential.py --schema tests/corpus/<file>.proto --verbose
python3 tests/differential.py --messages 1000 --seed 7 --jobs 8
```

The first command is the gate's differential stage. It covers every schema under `tests/corpus/`
and its subdirectories, with 40 messages per type and seed 0. `--schema` can be repeated. `--help`
lists the other flags and what the test can't cover. The script takes `rapidprotoc` and
`rapidproto_diffgen` from `build/gcc`; run directly, it skips if they aren't built.
`rapidproto_diffgen` generates each schema's harness, and a new test schema needs no extra code to
be covered.

A schema is skipped when protoc rejects it or when it has no messages. Skip reasons print on every
run, and `--verbose` also names each schema. The test fails when a field decodes differently, when
`rapidprotoc` rejects a schema protoc accepted, when `rapidproto_diffgen` fails, or when a harness
doesn't compile.

## Fuzzing

[`tests/fuzz/`](tests/fuzz/) holds four libFuzzer targets:

- `fuzz_wire`, the wire reader's tag walk and skip
- `fuzz_arena`, five generated arena decoders
- `fuzz_stream`, three streaming decoders, one of them decoded recursively
- `fuzz_parser`, the lexer, parser and semantic passes, without import resolution or file I/O

The default gate only compiles them. `./check.sh deep` builds them with clang++-20,
`-fsanitize=fuzzer,address,undefined` and `-fno-sanitize-recover=all`, and runs each for
`FUZZ_TIME` seconds, 30 unless you set another positive integer, with a 10-second limit per input.

Each fuzzer keeps the inputs it has found in its fuzz corpus, `build/fuzz/corpus/<name>`, where
`<name>` is `wire`, `arena`, `stream` or `parser`. Locally, a fuzz corpus keeps growing from run to
run and nothing prunes it. Delete the directory if replaying it eats the time budget. Every run
restages the seeds: the test schemas for `fuzz_parser`, and `tests/wire_fixtures/*.bin` plus
anything in `build/fuzz/payload-seeds/` for the decode targets. CI starts from the seeds alone. To
add thousands of valid messages to the decode seeds and fuzz for longer:

```sh
python3 tests/differential.py --write-seeds build/fuzz/payload-seeds
FUZZ_TIME=300 ./check.sh deep
```

A crash or a UBSan report fails `deep`. libFuzzer saves the input under `build/fuzz/` and the log
goes to `build/fuzz/log_<name>`. To reproduce the crash:

```sh
./build/fuzz/fuzz_<name> <file>
```

If your change makes an input in a fuzz corpus crash, every later run fails on it until the bug is
fixed. When CI's deep job fails, it uploads `build/fuzz/` as the artifact `fuzz-artifacts`, with
the crashing input inside.

The generated Rust arena decoders have a cargo-fuzz target of their own, `fuzz_arena`, in
[`rust/rustgen-golden/fuzz/`](rust/rustgen-golden/fuzz/), a separate workspace on nightly.
[Its README](rust/rustgen-golden/fuzz/README.md) has the commands.

## The fetched corpus

RapidProto reads `.proto` files with its own schema reader, and the fetched corpus tests it
against real-world schemas that protoc accepts. The corpus is about 8,000 third-party schemas at
pinned commits.

```sh
python3 tests/fetch_corpus.py
```

[`tests/fetch_corpus.py`](tests/fetch_corpus.py) makes sparse checkouts of two protobuf releases,
googleapis, libosmium and protozero in `build/corpus`, which git ignores. The whole fetch is about
100 MB. `--list` shows the sources and their pins without touching the network.

Fetch all of it, to the default destination, since the gate and the tests look only in
`build/corpus`. With nothing fetched, the corpus checks skip. They fail if a source is off its pin,
or if the corpus is partial, with some sources fetched but one of the two protobuf releases or
googleapis missing. Fetching with `--only`, or fetching just protozero and libosmium for the
benchmarks, leaves a partial corpus.

`./check.sh deep` runs the sweep. To run it alone, as CI's corpus job does:

```sh
RAPIDPROTO_GATE_STAGES='corpus' ./check.sh
```

The sweep runs every fetched schema through `rapidprotoc` to generated arena, streaming and dump
headers and compares the failures with the expected list. It also runs the `[corpus]` resolver
cases in `rapidproto_tests`, for about 48 CPU-minutes in all. The C++ compile sample,
[`tests/corpus_compile.py`](tests/corpus_compile.py), adds about 13 more by compiling a sample of
175 schemas with both decoders in one file.
[`tests/corpus_compile_rust.py`](tests/corpus_compile_rust.py) builds `rapidproto-rust`, generates
Rust for the same schemas, and type-checks each schema's arena and streaming decoders and serde
impls as a crate of its own with `rustc`. It then calls each schema's `*_stream!` macros from a
second crate, selecting every field. The Rust compile sample skips without `cargo` or `rustc`;
otherwise it adds about 7 CPU-minutes. `deep` and CI's corpus job run both samples.

[`tests/corpus_expected_failures.txt`](tests/corpus_expected_failures.txt) lists the known
failures, one `path<TAB>error substring` per line. Any failure the file doesn't list fails the
sweep, and so does a listed schema that now passes or fails with a different message. The Rust
compile sample fails, too, when `rapidproto-rust` rejects a sampled schema the file doesn't list,
or gives a listed one another reason. If your change fixes one, delete its line in the same change.

The parse sweep, which no tier runs, lexes and parses each schema on its own and reports errors
file by file in under a minute:

```sh
./build/gcc/rapidproto_tests "[sweep]"
```

Each source in `tests/fetch_corpus.py` records a ref and the commit it resolved to. When a ref
moves, the fetch stops with a note giving the new commit for the source's `sha` field. Put a pin
bump in its own commit, with a sweep before and after it, so a new failure can be traced to the
new schemas.

## Releasing

C++ and the Rust crates release separately. For a C++ release:

1. Open a release pull request that sets the version in `project(rapidproto VERSION ...)` in
   `CMakeLists.txt` and in [`ports/rapidproto/vcpkg.json`](ports/rapidproto/vcpkg.json), renames
   `## Unreleased` in `CHANGELOG.md` to `## x.y.z - YYYY-MM-DD`, and updates the version wherever
   [docs/integration.md](docs/integration.md) mentions it. A minor release also gets a
   `### Breaking` entry saying that `find_package` with the previous minor version no longer
   finds the package, so that call and a Conan reference need the new version. Rerun
   `tests/regen_goldens.sh` and `build-wasm.sh` in it too, since every generated header and
   `version.hpp` carry the version. The pull request also carries the benchmark numbers, measured
   again as [Making a change](#making-a-change) describes.
2. Tag the merged commit on `main` as `v<version>` and push the tag.
   [`release.yml`](.github/workflows/release.yml) reruns the checks for each platform, refuses to
   publish if `rapidprotoc --version` doesn't match the tag, and publishes a GitHub Release that
   links to `CHANGELOG.md` at the tag.
3. Open a follow-up pull request that sets the SHA512 in
   [`ports/rapidproto/portfile.cmake`](ports/rapidproto/portfile.cmake) to the hash of the tag's
   source tarball, which GitHub creates with the tag.

For the Rust crates, one pull request changes:

- `version` in [`rust/rapidproto/Cargo.toml`](rust/rapidproto/Cargo.toml) and
  [`rust/rapidproto-build/Cargo.toml`](rust/rapidproto-build/Cargo.toml)
- the `=` pins in `README.md` and
  [`rust/rapidproto-build/README.md`](rust/rapidproto-build/README.md)
- the `cargo install --version` line in
  [`rust/rapidproto-build/src/lib.rs`](rust/rapidproto-build/src/lib.rs)
- [`rust/Cargo.lock`](rust/Cargo.lock) and
  [`rust/rustgen-golden/fuzz/Cargo.lock`](rust/rustgen-golden/fuzz/Cargo.lock)
- the benchmark numbers, measured again as [Making a change](#making-a-change) describes

Tag its merged commit `rapidproto-<version>`.
