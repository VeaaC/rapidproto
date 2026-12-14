#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Run every schema in the fetched corpus through rapidprotoc and compare the failures with the
checked-in expected-failure list.

One rapidprotoc run per schema covers the schema reader and all three generators (arena,
streaming, dump). The generated code isn't compiled; tests/corpus_compile.py compiles a sample.

A failure must match its recorded reason as well as its path, so a listed schema that starts
failing with another message fails the sweep. So does a listed schema that now passes: delete
its line in the same change.

Usage:
    python3 tests/corpus_gate.py                    # sweep; skips only if nothing is fetched
    python3 tests/corpus_gate.py --jobs 8
    python3 tests/corpus_gate.py --list-failures    # print every failure, don't compare

Exits 77 when no source is fetched, so the gate runs without the download. A partly fetched
corpus, or one checked out at the wrong pin, is an error.
"""

# RapidProto reads `.proto` files itself rather than taking a protoc FileDescriptorSet, so this
# is what checks the schema reader against schemas protoc accepts. tests/corpus/ pins semantics we
# chose; the fetched corpus has thousands of schemas other people wrote, with option shapes and
# import graphs we never thought of.

from __future__ import annotations

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import fetch_corpus  # noqa: E402  (needs the path insert above)

REPO = Path(__file__).resolve().parent.parent
# See differential.py: 77 means "expected not-run", which check.sh reports as a self-skip.
SKIP_RC = 77

DEFAULT_EXPECTED = Path(__file__).resolve().parent / "corpus_expected_failures.txt"

# A schema takes milliseconds; this guards against a hang, not a budget. A cyclic import graph or
# a runaway recursion, the bugs this corpus is for, would otherwise use up the CI job's whole time
# limit instead of failing with the path named.
PER_SCHEMA_TIMEOUT_S = 120


def load_expected(path: Path) -> dict[str, str]:
    """Map corpus-relative schema path -> the substring its error message must contain."""
    expected: dict[str, str] = {}
    for number, raw in enumerate(path.read_text().splitlines(), start=1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "\t" not in line:
            raise SystemExit(
                f"{path.name}:{number}: error: expected 'path<TAB>reason', found no tab:\n  {line}"
            )
        schema, _, reason = line.partition("\t")
        schema, reason = schema.strip(), reason.strip()
        if not reason:
            raise SystemExit(f"{path.name}:{number}: error: '{schema}' has no reason")
        if schema in expected:
            raise SystemExit(f"{path.name}:{number}: error: '{schema}' is listed twice")
        expected[schema] = reason
    return expected


def fetched_sources(corpus: Path) -> tuple[list, list[str], list[str]]:
    """Delegates to fetch_corpus.fetched_sources; the fetcher owns what is usable."""
    return fetch_corpus.fetched_sources(corpus)


def schemas(corpus: Path, sources: list[fetch_corpus.Source]) -> list[tuple[str, Path, Path]]:
    """(corpus-relative key, -I root, file) for every .proto in every usable source."""
    found = []
    for source in sources:
        base = corpus / source.name
        for path in sorted(base.rglob("*.proto")):
            # The fetcher owns the -I rule (the declared include_root, or the checkout root for
            # files outside it), so this sweep and the compile sample can't disagree on it.
            found.append((str(path.relative_to(corpus)), fetch_corpus.include_root_for(corpus, path),
                          path))
    return found


def check(tool: Path, root: Path, path: Path, timeout: float) -> str | None:
    """None when rapidprotoc accepts the schema, else its first error line.

    A fresh out-dir per schema: generated headers collide across schemas (a shared
    <stem>.rp.common.hpp), and a stale one could mask a generation failure.
    """
    with tempfile.TemporaryDirectory(prefix="rpgate-") as out:
        try:
            proc = subprocess.run(
                # All three generators: otherwise no real-world schema would reach --dump.
                [str(tool), "--arena", "--stream", "--dump",
                 f"-I{root}", "--out-dir", out, str(path)],
                capture_output=True,
                text=True,
                timeout=timeout,
            )
        except subprocess.TimeoutExpired:
            return f"timed out after {timeout}s"
    if proc.returncode == 0:
        return None
    lines = (proc.stderr or proc.stdout).strip().splitlines()
    # Skip non-fatal warnings (`file:line:col: warning: ...`): they precede the real diagnostic,
    # and taking one as the failure reason would diff against corpus_expected_failures.txt as a
    # spurious reason change.
    message = [ln for ln in lines if not re.match(r"(?:.*: )?warning: ", ln.lstrip())]
    return message[0] if message else f"rapidprotoc exited {proc.returncode} without a diagnostic"


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--corpus",
        type=Path,
        default=None,
        metavar="<dir>",
        help="corpus directory (default: the one tests/fetch_corpus.py writes)",
    )
    parser.add_argument(
        "--rapidprotoc",
        type=Path,
        default=REPO / "build" / "gcc" / "rapidprotoc",
        metavar="<path>",
        help="the rapidprotoc to sweep with (default: build/gcc/rapidprotoc)",
    )
    parser.add_argument(
        "--expected",
        type=Path,
        default=DEFAULT_EXPECTED,
        metavar="<file>",
        help=f"expected-failure list (default: {DEFAULT_EXPECTED.name})",
    )
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4, metavar="<n>",
                        help="schemas to run in parallel (default: CPU count)")
    parser.add_argument(
        "--timeout",
        type=float,
        default=PER_SCHEMA_TIMEOUT_S,
        metavar="<seconds>",
        help=f"time limit per schema (default: {PER_SCHEMA_TIMEOUT_S})",
    )
    parser.add_argument(
        "--list-failures", action="store_true", help="print every failure; don't compare"
    )
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")

    # An explicit --corpus that doesn't exist is a typo, not a reason to report success.
    explicit = args.corpus is not None
    corpus = args.corpus or fetch_corpus.DEFAULT_DEST
    if explicit and not corpus.is_dir():
        raise SystemExit(f"error: --corpus {corpus} doesn't exist")

    present, stale, absent = (fetched_sources(corpus) if corpus.is_dir() else ([], [], []))
    # Nothing fetched skips, since the corpus is optional. A source checked out off its pin is an
    # error, tested first: when every source is stale, `present` is empty too.
    if stale:
        by_name = {s.name: s for s in fetch_corpus.SOURCES}
        reasons = ", ".join(
            f"{name} ({fetch_corpus.stale_reason(corpus, by_name[name])})" for name in stale)
        raise SystemExit(
            f"error: stale corpus sources: {reasons}\n"
            f"note: run python3 tests/fetch_corpus.py"
        )
    if not present:
        print(f"corpus gate: skipped, no corpus in {corpus} (python3 tests/fetch_corpus.py "
              f"fetches it)")
        return SKIP_RC
    # Proto-less sources (benchmark baselines) hold no schema, so only a missing schema source
    # makes the corpus partial.
    schema_absent = [n for n in absent
                     if not next(s for s in fetch_corpus.SOURCES if s.name == n).protoless]
    if schema_absent:
        raise SystemExit(
            f"error: the corpus is partly fetched; missing: {', '.join(schema_absent)}\n"
            f"note: run python3 tests/fetch_corpus.py"
        )

    tool = args.rapidprotoc
    if not tool.is_file() or not os.access(tool, os.X_OK):
        raise SystemExit(f"error: {tool} is not executable\nnote: build rapidprotoc first")

    work = schemas(corpus, present)
    if not work:
        raise SystemExit(f"error: {corpus} passed its stamp checks but holds no .proto files")

    failures: dict[str, str] = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = {pool.submit(check, tool, root, path, args.timeout): key for key, root, path in work}
        for future in concurrent.futures.as_completed(futures):
            error = future.result()
            if error is not None:
                failures[futures[future]] = error

    print(f"corpus gate: {len(work)} schemas, {len(failures)} failed ({tool})")

    if args.list_failures:
        for key in sorted(failures):
            print(f"  {key}\n      {failures[key]}")
        return 0

    expected = load_expected(args.expected)
    unexpected = sorted(set(failures) - set(expected))
    fixed = sorted(set(expected) - set(failures))
    changed = sorted(k for k in set(failures) & set(expected) if expected[k] not in failures[k])

    for key in unexpected:
        print(f"error: {key} fails unexpectedly:\n      {failures[key]}")
    for key in fixed:
        print(
            f"error: {key} passes now\n"
            f"      was: {expected[key]}\n"
            f"note: delete its line in {args.expected.name}"
        )
    for key in changed:
        print(
            f"error: {key} fails with another message\n"
            f"      expected: {expected[key]}\n"
            f"      actual  : {failures[key]}"
        )
    if unexpected or fixed or changed:
        return 1

    print(f"corpus gate: matches {args.expected.name} ({len(expected)} known-failing schemas)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
