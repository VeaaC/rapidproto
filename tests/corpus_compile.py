#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Compile a sample of the headers rapidprotoc generates for the fetched corpus.

The corpus sweep (tests/corpus_gate.py) generates every schema but compiles none, so it can't
see a header that generates and doesn't compile. This compiles a sample spread across every
source, with each schema's arena, streaming and dump headers in one file, which also catches a
collision between the decoders. Exits 77 when the corpus isn't fetched.

    python3 tests/corpus_compile.py --rapidprotoc build/gcc/rapidprotoc [--sample 150] [--jobs 8]
"""

# What the sweep misses: a name that collides only in C++, a nesting mirror that puts an alias
# somewhere unreachable, a cross-file reference to a scope that was never opened. The arena
# benchmark and tests/compile_bench.py compile compute.proto and descriptor.proto; this covers
# many schemas instead of two. Run by the deep tier and CI's corpus job.
import argparse
import concurrent.futures
import pathlib
import subprocess
import sys
import tempfile

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fetch_corpus  # noqa: E402  (owns which sources are usable and each file's -I root)

REPO = pathlib.Path(__file__).resolve().parent.parent
CORPUS = REPO / "build" / "corpus"
NOT_FETCHED = 77


def schemas(sample: int, sources: list) -> list[pathlib.Path]:
    """A sample spread evenly within each corpus source, so a run covers every source's package
    and feature shapes. A sample of the flat sorted list wouldn't: googleapis is almost all of the
    files, so an evenly spaced sample never reaches protobuf's own test schemas (descriptor.proto,
    the editions files, groups and extensions), which sort last. Deterministic, so a failure
    reproduces from the same --sample."""
    by_source: dict[str, list[pathlib.Path]] = {}
    for source in sources:  # only the pin-verified sources
        for proto in sorted((CORPUS / source.name).rglob("*.proto")):
            by_source.setdefault(source.name, []).append(proto)
    if sample <= 0:
        return [p for group in by_source.values() for p in group]
    # Proportional to each source's size, with a floor of at least one so a small source isn't
    # sampled away: protobuf's own test schemas are 25 files, and they carry the shapes googleapis
    # lacks (groups, extensions, editions, deep recursion).
    total = sum(len(g) for g in by_source.values())
    floor = max(1, min(20, sample // max(1, len(by_source))))
    picked: list[pathlib.Path] = []
    for group in by_source.values():
        want = max(floor, round(sample * len(group) / total))
        if want >= len(group):
            picked.extend(group)
            continue
        step = len(group) / want
        picked.extend(group[int(i * step)] for i in range(want))
    return picked


def usable_sources(label: str) -> list:
    """The fetched sources at their pins, to pass to schemas(). Without a corpus, prints that the
    check named `label` skips and exits NOT_FETCHED; a stale or partial corpus exits 1."""
    present, stale, absent = fetch_corpus.fetched_sources(CORPUS)
    if stale:
        # A checkout at the wrong commit isn't sampled, or the summary would claim coverage the
        # pinned corpus never got (corpus_gate.py does the same).
        by_name = {s.name: s for s in fetch_corpus.SOURCES}
        described = ", ".join(
            f"{name} ({fetch_corpus.stale_reason(CORPUS, by_name[name])})" for name in stale)
        print(f"error: stale corpus sources: {described}", file=sys.stderr)
        print("note: run python3 tests/fetch_corpus.py", file=sys.stderr)
        raise SystemExit(1)
    if not present:
        print(f"{label}: skipped, no corpus in {CORPUS} (python3 tests/fetch_corpus.py fetches it)")
        raise SystemExit(NOT_FETCHED)
    # Proto-less sources (bench baselines) hold no schema to sample, so only a missing schema
    # source makes the corpus partial (corpus_gate treats this the same way).
    protoless = {s.name for s in fetch_corpus.SOURCES if s.protoless}
    schema_absent = [name for name in absent if name not in protoless]
    if schema_absent:
        # Partial is an error rather than a smaller run, or a partly fetched corpus would pass
        # like a full one. All-absent above is the one legitimate skip.
        print(f"error: the corpus is partly fetched; missing: {', '.join(schema_absent)}",
              file=sys.stderr)
        print("note: run python3 tests/fetch_corpus.py", file=sys.stderr)
        raise SystemExit(1)
    return present


def compile_one(binary: pathlib.Path, cxx: str,
                proto: pathlib.Path) -> tuple[pathlib.Path, str, bool]:
    """Generate all three headers for `proto` and compile them together.

    Returns (proto, error, compiled). `compiled` is False when the generator rejected the schema,
    so the caller can tell "nothing to compile" from "compiled clean"; a count of sampled schemas
    would let the run pass without invoking the compiler."""
    rel = proto.relative_to(CORPUS)
    # The -I root comes from the fetcher, as in corpus_gate.py.
    root = fetch_corpus.include_root_for(CORPUS, proto)
    with tempfile.TemporaryDirectory(prefix="rp_cc_") as tmp:
        out = pathlib.Path(tmp)
        gen = subprocess.run(
            [str(binary), "--arena", "--stream", "--dump", "-I", str(root), "--out-dir", str(out),
             str(proto)],
            capture_output=True, text=True, check=False)
        if gen.returncode != 0:
            # corpus_gate.py reports a schema the generator rejects.
            return proto, "", False
        # The header path is relative to the import root rapidprotoc was given.
        stem = proto.relative_to(root).with_suffix("")
        tu = out / "rp_cc_tu.cpp"
        # All three headers: the dump generator puts every schema's hooks in one shared namespace
        # (rapidproto::dump_detail), and a clash there is invisible to a file that holds only the
        # arena and streaming headers.
        tu.write_text('#include "{0}.rp.hpp"\n#include "{0}.rp.stream.hpp"\n'
                      '#include "{0}.rp.dump.hpp"\nint main() {{}}\n'.format(stem.as_posix()))
        cc = subprocess.run([cxx, "-std=c++17", "-Wall", "-fsyntax-only", "-I", str(out), str(tu)],
                            capture_output=True, text=True, check=False)
        if cc.returncode == 0:
            return proto, "", True
        # A non-zero exit with empty stderr is still a failure: a compiler killed by a signal,
        # such as the OOM killer's, writes nothing. The caller keys on this string being
        # non-empty, so it is never empty when the compile failed.
        detail = cc.stderr[:1500].replace(str(out) + "/", "<generated>/")
        if not detail.strip():
            detail = f"{cxx} exited {cc.returncode} with no diagnostics (killed by a signal?)"
        return proto, detail, True


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--rapidprotoc", default="build/gcc/rapidprotoc", metavar="<path>",
                    help="the rapidprotoc to run (default: %(default)s)")
    ap.add_argument("--cxx", default="g++", metavar="<compiler>",
                    help="compiler to run (default: %(default)s)")
    ap.add_argument("--sample", type=int, default=150, metavar="<n>",
                    help="schemas to compile, 0 for all (default: %(default)s)")
    ap.add_argument("--jobs", type=int, default=8, metavar="<n>",
                    help="parallel compiles (default: %(default)s)")
    args = ap.parse_args()

    present = usable_sources("corpus compile")
    binary = pathlib.Path(args.rapidprotoc).resolve()
    if not binary.is_file():
        print(f"error: {binary} not found", file=sys.stderr)
        return 1

    picked = schemas(args.sample, present)
    failures = []
    compiled = 0
    compiled_sources: set[str] = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for proto, err, ok in pool.map(lambda p: compile_one(binary, args.cxx, p), picked):
            compiled += int(ok)
            if ok:
                compiled_sources.add(proto.relative_to(CORPUS).parts[0])
            if err:
                failures.append((proto, err))

    for proto, err in failures:
        print(f"{proto.relative_to(CORPUS)}: error: the generated headers don't compile:",
              file=sys.stderr)
        print("\n".join(err.splitlines()[:6]), file=sys.stderr)
    sources = len(compiled_sources)
    print(f"corpus compile: {compiled - len(failures)}/{len(picked)} schemas compiled clean across "
          f"{sources} sources, all three headers in one file, {len(failures)} failed")
    # No failures isn't a pass: a generator that rejects everything, or a sampler that picks
    # nothing, never invokes the compiler. The floor is "compiled at all" rather than a rejection
    # rate, since the corpus holds schemas this generator declines (corpus_gate.py owns those),
    # and a ratio would turn flaky as the corpus is refetched.
    if compiled == 0:
        print(f"error: none of the {len(picked)} sampled schemas reached the compiler",
              file=sys.stderr)
        return 1
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
