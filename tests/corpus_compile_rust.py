#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Compile a sample of the Rust that rapidproto-rust generates for the fetched corpus.

The Rust counterpart of tests/corpus_compile.py, over the same sample. It builds rapidproto-rust and
the rapidproto runtime in rust/, generates each schema's arena and streaming decoders and serde
impls, and type-checks each schema's code as a crate of its own with rustc. For a schema with
messages, a second crate calls its `*_stream!` macros with every field selected. A schema the
generator rejects passes only when tests/corpus_expected_failures.txt lists it with that reason.
Exits 77 when the corpus isn't fetched or cargo or rustc isn't installed.

    python3 tests/corpus_compile_rust.py [--sample 150] [--jobs 8]
"""

# No other check runs the Rust generator over the corpus; the Rust goldens, which
# rust/rustgen-golden compiles, come from the test schemas only. Run by the deep tier and CI's
# corpus job.
from __future__ import annotations

import argparse
import concurrent.futures
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import corpus_compile  # noqa: E402  (the sample and the fetched-corpus checks)
import corpus_gate  # noqa: E402  (the expected generator failures)
import differential  # noqa: E402  (rustc flags for the prebuilt runtime)
import fetch_corpus  # noqa: E402  (each file's -I root)

CORPUS = corpus_compile.CORPUS
LABEL = "corpus compile (Rust)"


def cargo_build(cargo: str, *args: str) -> str:
    """Runs `cargo build` in rust/, which uses rust/Cargo.lock, and returns its JSON messages."""
    built = subprocess.run(
        [cargo, "build", "--manifest-path", str(corpus_compile.REPO / "rust" / "Cargo.toml"),
         "--message-format=json-render-diagnostics", *args],
        capture_output=True, text=True, check=False)
    if built.returncode != 0:
        raise SystemExit(f"error: cargo build {' '.join(args)} failed:\n{built.stderr[-3000:]}")
    return built.stdout


def executable(cargo_json: str, name: str) -> str:
    """The path of the binary `name` in cargo's JSON build messages."""
    for line in cargo_json.splitlines():
        if line.startswith("{"):
            message = json.loads(line)
            if (message.get("reason") == "compiler-artifact" and message.get("executable")
                    and message["target"]["name"] == name):
                return message["executable"]
    raise SystemExit(f"error: cargo reported no executable '{name}'")


def failure(what: str, tool: str, returncode: int, stderr: str, out: pathlib.Path) -> str:
    """The message for a failed step: its diagnostics, or a note that there were none, which is
    how a process killed by a signal, such as the OOM killer's, fails."""
    detail = stderr.strip().replace(str(out) + "/", "<generated>/")
    if not detail:
        detail = f"{tool} exited {returncode} with no diagnostics (killed by a signal?)"
    return f"{what}:\n{detail}"


def macro_calls(name: str, code: str) -> tuple[int, str]:
    """The number of `*_stream!` macros in `code`, the Rust generated for the schema `name`, and the
    source of a crate that calls each twice, once per form, with every field selected. A call that
    leaves a field out never expands that field's row, so rustc never checks it. `macro_calls` finds
    the macros by the same line prefixes that rust/rustgen-golden/macro-check/build.rs matches in
    the goldens."""
    entry = "($($f:ident => $c:expr),* $(,)?) => { "
    row, end = "(@r $m:ident $l:lifetime ", "(@r $m:ident $l:lifetime $bad:ident) =>"
    macros, path, keys, calls = 0, "", [], []
    for line in map(str.lstrip, code.splitlines()):
        if line.startswith("macro_rules! "):
            macros += 1
        elif line.startswith(entry):
            # The entry arm calls the macro's `@r` arms by its path.
            path = "::corpus_schema" + line.split(" [$crate", 1)[-1].split("!(@r", 1)[0]
        elif line.startswith(end):
            # The generator gives every macro an `unknown` row, so a macro without rows means the
            # rows' lines no longer match.
            if not keys:
                raise SystemExit(f"{name}: error: found a stream macro with no field rows")
            plain = ", ".join(f"{key} => |_| ()" for key in keys)
            shared = ", ".join(f"{key} => |_, _| ()" for key in keys)
            calls += [f"let _ = {path}! {{ {plain} }};",
                      f"let _ = {path}!(&mut state; {{ {shared} }});"]
            keys = []
        elif line.startswith(row):
            keys.append(line[len(row):].split(")", 1)[0])
    # Macros counted without calls, and calls built for macros the count missed, both fail here
    # instead of going unchecked.
    if len(calls) != 2 * macros:
        raise SystemExit(f"{name}: error: the stream macros counted and those given calls differ "
                         f"({macros} and {len(calls) // 2})")
    # `no_std`, like rust/rustgen-golden/macro-check, so an expansion that needs `std` fails. And no
    # `recursion_limit`: some sampled messages have more fields than rustc's default limit of 128,
    # so a call whose expansion depth grew with its keys would fail here.
    return macros, "\n".join(["#![no_std]", "pub fn call_every_macro() {", "let mut state = ();",
                              *calls, "}", ""])


def check_one(generator: str, rustc: str, link_args: list[str], search_args: list[str],
              expected: dict[str, str], proto: pathlib.Path) -> tuple[str, str, int]:
    """Generates `proto`'s Rust, type-checks it and calls its `*_stream!` macros. Returns (outcome,
    message, macros): outcome is "clean", "rejected" for a rejection corpus_expected_failures.txt
    lists with this reason, or "failed"; macros counts the macros called, 0 unless the outcome is
    clean."""
    root = fetch_corpus.include_root_for(CORPUS, proto)
    with tempfile.TemporaryDirectory(prefix="rp_ccr_") as tmp:
        out = pathlib.Path(tmp)
        gen = subprocess.run(
            [generator, "--module-path", "crate::schema", "--stream", "--serde", "-I", str(root),
             "-o", str(out / "schema.rs"), str(proto)],
            capture_output=True, text=True, check=False)
        if gen.returncode != 0:
            reason = expected.get(proto.relative_to(CORPUS).as_posix())
            if reason is not None and reason in gen.stderr:
                return "rejected", "", 0
            return "failed", failure("rapidproto-rust failed", "rapidproto-rust", gen.returncode,
                                     gen.stderr, out), 0
        (out / "lib.rs").write_text("pub mod schema;\n")
        check = subprocess.run(
            [rustc, "--edition", "2021", "--crate-type", "lib", "--crate-name", "corpus_schema",
             "--emit=metadata", "--out-dir", str(out), *link_args, str(out / "lib.rs")],
            capture_output=True, text=True, check=False)
        if check.returncode != 0:
            return "failed", failure("the generated Rust doesn't compile", "rustc",
                                     check.returncode, check.stderr, out), 0
        macros, calls = macro_calls(str(proto.relative_to(CORPUS)), (out / "schema.rs").read_text())
        if macros == 0:
            return "clean", "", 0
        (out / "calls.rs").write_text(calls)
        # The calls crate gets the runtime only through the schema crate, like a user's crate whose
        # only dependency is the crate with the generated code. A macro that expands to a
        # `rapidproto::` path fails to compile here.
        check = subprocess.run(
            [rustc, "--edition", "2021", "--crate-type", "lib", "--crate-name", "corpus_calls",
             "--emit=metadata", "--out-dir", str(out), "--extern",
             f"corpus_schema={out / 'libcorpus_schema.rmeta'}", *search_args,
             str(out / "calls.rs")],
            capture_output=True, text=True, check=False)
        if check.returncode != 0:
            return "failed", failure("a stream macro call doesn't compile", "rustc",
                                     check.returncode, check.stderr, out), 0
    return "clean", "", macros


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--sample", type=int, default=150, metavar="<n>",
                    help="schemas to sample, 0 for all (default: %(default)s)")
    ap.add_argument("--jobs", type=int, default=8, metavar="<n>",
                    help="parallel builds and schemas (default: %(default)s)")
    args = ap.parse_args()

    present = corpus_compile.usable_sources(LABEL)
    cargo, rustc = shutil.which("cargo"), shutil.which("rustc")
    if cargo is None or rustc is None:
        print(f"{LABEL}: skipped, it needs cargo and rustc")
        return corpus_compile.NOT_FETCHED
    expected = corpus_gate.load_expected(corpus_gate.DEFAULT_EXPECTED)
    jobs = ["--jobs", str(args.jobs)]
    # The native generator alone, so that a generator whose C++ doesn't build fails here instead
    # of falling back to the slower wasm one.
    generator = executable(
        cargo_build(cargo, "-p", "rapidproto-build", "--bin", "rapidproto-rust",
                    "--no-default-features", "--features", "native", *jobs),
        "rapidproto-rust")
    link_args = differential.rust_link_args(
        cargo_build(cargo, "-p", "rapidproto", "--features", "rapidproto/serde", *jobs),
        ("rapidproto",))
    search_args = [arg for flag, value in zip(link_args[::2], link_args[1::2]) if flag == "-L"
                   for arg in (flag, value)]

    picked = corpus_compile.schemas(args.sample, present)
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        results = list(pool.map(
            lambda proto: check_one(generator, rustc, link_args, search_args, expected, proto),
            picked))

    for proto, (outcome, message, _) in zip(picked, results):
        if outcome == "failed":
            print(f"{proto.relative_to(CORPUS)}: error: " + "\n".join(message.splitlines()[:12]),
                  file=sys.stderr)
    outcomes = [outcome for outcome, _, _ in results]
    clean, rejected, failed = (outcomes.count(o) for o in ("clean", "rejected", "failed"))
    called = sum(macros for _, _, macros in results)
    sources = len({proto.relative_to(CORPUS).parts[0]
                   for proto, outcome in zip(picked, outcomes) if outcome == "clean"})
    print(f"{LABEL}: {clean}/{len(picked)} schemas compiled clean across {sources} sources "
          f"({called} stream macros called with every field), {rejected} rejected as "
          f"{corpus_gate.DEFAULT_EXPECTED.name} lists, {failed} failed")
    # No failures isn't a pass when no code reached the compiler (corpus_compile.py says why the
    # floor isn't a rejection rate).
    if rejected == len(picked):
        print(f"error: none of the {len(picked)} sampled schemas reached rustc", file=sys.stderr)
        return 1
    # Nor when no clean schema had a macro. If `macro_calls` stops recognizing the macros, each
    # schema then passes as if it had no messages.
    if clean and not called and not failed:
        print(f"error: found no stream macro in the {clean} schemas that compiled clean",
              file=sys.stderr)
        return 1
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
