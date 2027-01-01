#!/usr/bin/env bash
#
# The commands of Rust CI's lint, test and bench jobs. rust-ci.yml runs each in a job of its own,
# and check.sh's rust stage runs all three.
#
#   rust/ci.sh lint test bench
#
# A job stops at its first failing command, and the next job still runs; the exit status is non-zero
# if any command failed. Under GitHub Actions each command's output is a collapsible group.
# Elsewhere each command gets one line, and a failing one its last lines of output and the command
# that reruns it.
#
# `--all-features` covers the workspace except rapidproto-bench: rapidproto with `serde`,
# rapidproto-build (both generator backends, and its golden check through each), consumer-example
# (whose build.rs runs the generator end to end), osm-pbf-example and its golden fixture test,
# rapidproto-diff (the differential test's Serializer) and the rustgen-golden crates.
# rapidproto-bench is linted and tested on its own at its default features: its optional
# `google-upb` arm pulls Google's upb `protobuf` crate, which needs one exact `protoc` version.

set -uo pipefail
cd "$(dirname "$0")"

job=""
step() {  # $1 = label; the rest is the command
  local label="$job: $1" out rc cmd start=$SECONDS
  shift
  if [[ -n "${GITHUB_ACTIONS:-}" ]]; then
    echo "::group::$label"
    "$@"; rc=$?
    echo "::endgroup::"
    [[ $rc -ne 0 ]] && echo "::error::$label failed (exit $rc)"
    return "$rc"
  fi
  out=$("$@" 2>&1); rc=$?
  if [[ $rc -ne 0 ]]; then
    printf -v cmd '%q ' "$@"
    echo "fail    $label ($((SECONDS - start)) s, exit $rc); its last lines:"
    tail -60 <<<"${out:-(no output)}"
    echo "note: to see all of its output, run this in rust/: ${cmd% }"
    return "$rc"
  fi
  echo "ok      $label ($((SECONDS - start)) s)"
}

job_lint() {
  step "Format" cargo fmt --all --check || return
  step "Clippy" cargo clippy --workspace --exclude rapidproto-bench --all-targets --all-features \
    -- -D warnings || return
  step "Clippy (rapidproto-bench, default features)" \
    cargo clippy -p rapidproto-bench --all-targets -- -D warnings || return
  step "Clippy (rapidproto, default features, so without serde)" \
    cargo clippy -p rapidproto --all-targets -- -D warnings || return
  step "Clippy (no-alloc)" \
    cargo clippy -p rapidproto --all-targets --no-default-features -- -D warnings || return
  # The no-alloc tier gets its own runs because a link to an alloc-gated item breaks only there.
  # rapidproto is documented alone, so that rustgen-golden's dependency doesn't turn on its `serde`.
  # Generated code allows warnings, and `-D warnings` misses its broken links. rustdoc_check.py
  # finds them in the goldens' docs, under the target directory cargo reports.
  local doc=(env "RUSTDOCFLAGS=-D warnings" cargo doc --no-deps) target
  target=$(cargo metadata --no-deps --format-version 1 |
    python3 -c 'import json, sys; print(json.load(sys.stdin)["target_directory"])') || return
  step "Docs" "${doc[@]}" --workspace --exclude rapidproto-bench --all-features || return
  step "Docs: the goldens' links" \
    python3 ../tests/rustdoc_check.py "$target/doc" rustgen_golden || return
  step "Docs (rapidproto-bench)" "${doc[@]}" -p rapidproto-bench || return
  step "Docs (rapidproto, no-alloc)" "${doc[@]}" -p rapidproto --no-default-features || return
  step "Docs (rustgen-golden, no-alloc)" "${doc[@]}" -p rustgen-golden --no-default-features
}

job_test() {
  step "Test" cargo test --workspace --exclude rapidproto-bench --all-features || return
  # These two select one package each and build the generated code and rapidproto without serde. In
  # a workspace command, rustgen-golden's dependency turns on `rapidproto/serde`.
  step "Run the consumer example (build.rs -> generator -> decode)" \
    cargo run -p consumer-example || return
  step "Test (rapidproto, default features, so without serde)" cargo test -p rapidproto || return
  # The test harness keeps std (the crate is no_std only outside tests) while `alloc` is off, so
  # this tests the arena without an allocator, including running out of memory.
  step "Test (no-alloc)" cargo test -p rapidproto --no-default-features || return
  # A plain build leaves dev-dependencies out, so the generated decoders build on the no-alloc tier
  # here too, including their serde Serialize impls.
  step "Build the no-alloc tier" \
    cargo build -p rapidproto -p rustgen-golden --no-default-features || return
  # rapidproto-build with one generator backend at a time (`wasm` alone: no C++ compiler needed;
  # `native` alone: no interpreter).
  local backend
  for backend in wasm native; do
    step "Clippy (rapidproto-build, only the $backend generator)" \
      cargo clippy -p rapidproto-build --all-targets --no-default-features --features "$backend" \
      -- -D warnings || return
    step "Smoke test (rapidproto-build, only the $backend generator)" \
      cargo test -p rapidproto-build --no-default-features --features "$backend" --test smoke ||
      return
  done
  # Last, since changing CXX rebuilds rapidproto-build's C++: a failing compiler must fall back to
  # the wasm generator (the smoke test checks that it did).
  step "rapidproto-build falls back to the wasm generator when the C++ build fails" \
    env CXX=false RAPIDPROTO_EXPECT_FALLBACK=1 cargo test -p rapidproto-build --test smoke
}

# rapidproto-bench at its default features: its tests in debug, then in release.
job_bench() {
  step "Test the ecosystem bench (debug)" cargo test -p rapidproto-bench || return
  # The step above skips the release-only `bigset` agreement test: quick-protobuf borrows
  # `Big.reals` as an unaligned `&[f64]`, which a debug build's alignment check aborts on (see
  # rapidproto-bench/tests/agreement.rs).
  step "Test the ecosystem bench in release (adds the release-only bigset test)" \
    cargo test -p rapidproto-bench --release
}

if [[ $# -eq 0 ]]; then
  echo "usage: rust/ci.sh {lint | test | bench}..." >&2
  exit 2
fi
for job in "$@"; do
  case $job in
    lint|test|bench) ;;
    *) echo "error: unknown job '$job'" >&2
       echo "usage: rust/ci.sh {lint | test | bench}..." >&2
       exit 2 ;;
  esac
done
fail=0
for job in "$@"; do
  "job_$job" || fail=1
done
exit "$fail"
