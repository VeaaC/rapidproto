#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Measure what the generated decoders cost to compile: seconds, .text bytes and peak memory.

    python3 tests/compile_bench.py run                    # measure, write a snapshot
    python3 tests/compile_bench.py run --compiler g++-13 --case chain10
    python3 tests/compile_bench.py table <snapshot> [<snapshot> ...]
    python3 tests/compile_bench.py diff <old> <new>       # exit 1 past a threshold

`bench.py run --compile` adds the same sweep to a throughput snapshot. docs/benchmark-method.md
describes the cases and what each number counts.
"""

# Decode throughput is measured by tests/bench.py. This measures the other half of the bargain a
# code generator strikes with its user: build time, code size, and the compiler's peak memory.
# tests/bench.py embeds this sweep into its own snapshots (opt-in: `run`/`experiment` --compile)
# through collect()/render()/compare() below -- one home for the machinery -- so its `table` and
# `diff` show and gate these numbers beside the throughput; this tool stays usable standalone for
# compile-only investigation.
# All three were invisible, and all three scale with the sub-message closure -- `RP_FLATTEN` on
# every message's `rp_decode_into` transitively inlines it, bounded by
# `LayoutOptions::flatten_budget`. On gcc a 10-message nesting chain takes ~7.1s and 174 KB of
# `.text` (unbounded: ~65s and 599 KB, measured at the flatten-budget work), where clang takes
# ~1.7s and 48 KB.
#
# Methodology
#
# Each translation unit defines one external-linkage function per message, taking the input as a
# parameter. That is the load-bearing part, and the reason is narrow: external linkage obliges the
# compiler to emit each body, and an opaque parameter stops it reasoning about the input.
# Measured, an earlier design that merely `#include`d the header emitted ~0 bytes.
#
# The streaming rows additionally forward each value's address to an undefined `extern` sink. Its
# effect on `.text` is NOT a simple increase: A/B'd, it ranges from -34% (gcc/proto3) to +38%
# (clang/chain10), varying by both compiler and schema. It is kept because it makes the streaming
# rows represent a consumer that actually reads the values it is handed -- not because it
# reliably enlarges the measurement.
#
# The message list comes from the ARENA header for BOTH models, so the two models always measure
# the same set. Deriving each model's list from its own header silently diverged: the streaming
# header nests sub-messages inside their parent, so a top-level scan found 23 of descriptor's 34
# messages and the alphabetical cap then sampled a different set per model.
#
# Peak RSS is reported because it is the failure that actually stops a build: one arena TU peaks
# near 1 GB on gcc, against 16 GB CI runners running parallel jobs.
#
# Caveats that the numbers do NOT capture:
#   * The streaming rows use a catch-all callback, which does not recurse into sub-messages. A
#     recursing consumer over one chain10 message costs ~4.0s/47 KB (measured at the
#     flatten-budget work) against the ~1.9s/50.8 KB reported here for all ten, so the streaming
#     column understates a nesting-heavy consumer and is flat in exactly the dimension flatten
#     stresses. Every record carries `recurses: false`.
#   * `.text` includes shared runtime and libstdc++ COMDAT code that is not attributable to the
#     schema, and its size is COMPILER-dependent: a trivial one-message baseline measures ~10.0 KB
#     on gcc against ~4.0 KB on clang. Since the table puts the two side by side, subtract the
#     baseline before reading a gcc/clang `.text` gap as schema code.
#
# Message counts are CAPPED per case only because compiling every decoder of a large schema is
# impractical: the flatten budget (`LayoutOptions::flatten_budget`) bounds closure growth, it does
# not make a 2223-decoder schema cheap. Every record carries the cap and a digest of the exact
# decoders instantiated; `diff` refuses to compare records whose set differs, because those are
# not the same measurement.
#
# Snapshots follow tests/bench.py's convention (NDJSON, a `{"rec": "snapshot", ...}` header,
# under bench_snapshots/) but carry their own record type: compile seconds and GB/s are not
# comparable quantities. Records are written as they are produced, so an interrupted or
# OOM-killed run still leaves the measurements it completed -- which matters most on the runs
# peak RSS exists to catch.

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Callable
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SNAPDIR = REPO / "bench_snapshots"
CORPUS = REPO / "build" / "corpus"
sys.path.insert(0, str(Path(__file__).resolve().parent))
import fetch_corpus  # noqa: E402  -- owns the corpus pins and each source's -I root

# Arena decode entry points, e.g. `inline const Outer::Inner* Outer::Inner::decode(...)`. The
# qualified name is what a call site needs, and it is the same inside the streaming namespace.
DECODE_DEF = re.compile(r"^inline const ([A-Za-z0-9_:]+)\* \1::decode\(", re.MULTILINE)
NAMESPACE = re.compile(r"^namespace ([A-Za-z0-9_:]+) \{", re.MULTILINE)

# Compile with the flags the project's own performance targets use (CMakeLists' bench targets),
# so these numbers describe the build a user actually ships rather than a debug-ish -O2.
CXXFLAGS = ["-std=c++17", "-O3", "-DNDEBUG"]

# A crude backstop ONLY: it catches a TU that measured nothing at all (a decoder-name regex gone
# stale against the generator, or headers included but never referenced). It deliberately does
# not pretend to catch subtler under-measurement -- with external linkage the code is emitted
# even when a callback is empty, so those modes differ by ~1% and no threshold separates them.
MIN_TEXT_PER_DECODER = 256

# One compile should be seconds to a minute. Past this something is wrong (or a cap was lifted
# without re-checking), and a hung compile must not silently consume the whole run.
COMPILE_TIMEOUT_S = 900


@dataclass(frozen=True)
class Case:
    """One schema to measure.

    `max_messages` caps how many decoders the TU instantiates. None means "all"; a number is
    always a concession to compile cost, never a statement about the schema.
    """

    name: str
    # schema/include are unused when chain_depth is set: that case is synthesized into a temp
    # directory instead of read from the tree.
    schema: str = ""  # relative to REPO, or to CORPUS when corpus_source is set
    include: str = ""  # -I root, same convention; EMPTY for corpus cases (derived from the
    # source's declared include_root, so this file cannot restate it wrongly)
    max_messages: int | None = None
    corpus_source: str | None = None  # fetch_corpus source name; None = in-repo schema
    chain_depth: int | None = None


# Ordered cheapest-first: records are streamed to the snapshot, so an interrupted run still
# yields the cases that completed.
CASES: list[Case] = [
    # In-repo, always available: a feature-complete proto3 schema, and the >64-required-fields
    # message whose multi-word transient mask is its own codegen shape.
    Case("proto3", "tests/corpus/proto3.proto", "tests/corpus"),
    Case("manyreq", "tests/corpus/arena_manyreq.proto", "tests/corpus"),
    # Synthesized nesting chains: the shape that exposed the scaling problem, and the cleanest
    # control for it, since only the depth varies.
    Case("chain5", chain_depth=5),
    Case("chain10", chain_depth=10),
    # Real schemas. descriptor.proto is densely mutually recursive, so its decoders share one
    # closure and a small cap loses little -- N=5 measures 11.6s on g++-13 and N=1/3/5 were
    # FLAT at the flatten-budget work (7.4/7.7/7.7s)
    # (the first decoder already drags in the closure and the rest reuse it). compute.proto is wide
    # and shallow (103k lines, 2223 decoders), where the cap is doing real work.
    Case("descriptor", "protobuf/src/google/protobuf/descriptor.proto",
         max_messages=5, corpus_source="protobuf"),
    Case("compute", "googleapis/google/cloud/compute/v1beta/compute.proto",
         max_messages=10, corpus_source="googleapis"),
]

DEFAULT_COMPILERS = ["g++-13", "clang++-20"]
METRICS = ("seconds", "text_bytes", "peak_rss_kb")


def git_rev() -> str:
    rev = subprocess.run(["git", "-C", str(REPO), "rev-parse", "--short", "HEAD"],
                         capture_output=True, text=True, check=False).stdout.strip()
    dirty = subprocess.run(["git", "-C", str(REPO), "status", "--porcelain"],
                           capture_output=True, text=True, check=False).stdout.strip()
    return (rev or "unknown") + ("-dirty" if dirty else "")


def write_chain(directory: Path, depth: int) -> Path:
    """A chain of `depth` messages, each referencing the next.

    The worst realistic shape for flatten: message N's decoder inlines N+1's, which inlines
    N+2's, so emitted code grows with the whole tail rather than with one message. Each message
    also carries a string, a scalar and a repeated field so its body is not degenerate.
    """
    lines = ['syntax = "proto3";', "package chain;"]
    for i in range(1, depth + 1):
        lines += [f"message M{i} {{", "  string a = 1;", "  int32 b = 2;",
                  "  repeated int64 c = 3;"]
        if i < depth:
            lines.append(f"  M{i + 1} next = 4;")
        lines.append("}")
    path = directory / f"chain{depth}.proto"
    path.write_text("\n".join(lines) + "\n")
    return path


def namespace_of(header: Path) -> str:
    """The header's top-level namespace (a package-less schema still yields the model root,
    e.g. "rp::arena" -- generated types never land at global scope; the "" return survives
    only for a header with no namespace at all, which no current generator emits).

    The generator emits exactly one top-level namespace per header (imports land in their own
    included headers), and every call site here depends on that. Assert it rather than take the
    first match: a future emitter that opened a helper namespace first would otherwise qualify
    every name against the wrong one, silently.
    """
    if not header.is_file():
        raise SystemExit(f"expected generated header {header} is missing")
    found = NAMESPACE.findall(header.read_text())
    if len(found) > 1:
        raise SystemExit(
            f"{header.name} declares {len(found)} top-level namespaces ({', '.join(found)}), and "
            f"the sweep handles only one"
        )
    return found[0] if found else ""


def qualified(namespace: str, name: str) -> str:
    return f"::{namespace}::{name}" if namespace else f"::{name}"


def text_bytes(obj: Path) -> int:
    """Sum the object's executable sections.

    Match `.text` exactly or as a `.text.` prefix -- a substring test also counts
    `.rodata._ZN...SourceContext...` and `.gcc_except_table._ZN...` for any message whose
    MANGLED NAME happens to contain "text", which is neither code nor bounded in principle.
    """
    dump = subprocess.run(["objdump", "-h", str(obj)], capture_output=True, text=True)
    if dump.returncode != 0:
        raise SystemExit(f"objdump failed on {obj}:\n{dump.stderr[-500:]}")
    total = 0
    for line in dump.stdout.splitlines():
        parts = line.split()
        if len(parts) > 2 and (parts[1] == ".text" or parts[1].startswith(".text.")):
            total += int(parts[2], 16)
    return total


def measure(compiler: str, tu: Path, include: Path) -> tuple[float, int, int]:
    """Compile one TU; return (wall seconds, .text bytes, peak RSS KB)."""
    obj = tu.with_suffix(".o")
    # /usr/bin/time for peak RSS: the compiler's own memory is what OOMs a runner, and it is
    # not observable from the parent process.
    argv = ["/usr/bin/time", "-f", "%M", compiler, *CXXFLAGS,
            f"-I{include}", "-c", str(tu), "-o", str(obj)]
    # CCACHE_DISABLE: with the Debian masquerade PATH the compiler name resolves to a ccache
    # shim, and a cache hit would report the LOOKUP's seconds/RSS as the compile's. Documented
    # ccache behavior: with this set the shim execs the real compiler untouched. Other wrappers
    # are refused up front in check_tools -- they have no such switch.
    env = dict(os.environ, CCACHE_DISABLE="1")
    start = time.monotonic()
    try:
        proc = subprocess.run(argv, capture_output=True, text=True, timeout=COMPILE_TIMEOUT_S,
                              env=env)
    except subprocess.TimeoutExpired:
        raise SystemExit(f"{compiler} exceeded {COMPILE_TIMEOUT_S}s on {tu.name}") from None
    elapsed = time.monotonic() - start
    if proc.returncode != 0:
        raise SystemExit(f"compile failed ({compiler}, {tu.name}):\n{proc.stderr[-2000:]}")
    return elapsed, text_bytes(obj), int(proc.stderr.strip().splitlines()[-1])


def emit_tu(path: Path, header: str, namespace: str, names: list[str], model: str) -> None:
    """One external-linkage function per message (see the module docstring on why)."""
    body = [f'#include "{header}"', "#include <cstddef>", ""]
    if model == "stream":
        # Declared, never defined: with -c there is nothing to link, so the call is opaque and
        # &val makes each decoded value's address escape, forcing materialization.
        body += ["extern void rp_bench_sink(const void* value, std::size_t size);", ""]
    for index, name in enumerate(names):
        symbol = f"rp_bench_{index}_{name.replace('::', '_')}"
        target = qualified(namespace, name)
        if model == "arena":
            body += [f"bool {symbol}(::rapidproto::ByteView v, ::rapidproto::Arena& a) {{",
                     f"    return {target}::decode(v, a) != nullptr;", "}"]
        else:
            body += [f"std::size_t {symbol}(::rapidproto::ByteView v) {{",
                     "    std::size_t n = 0;",
                     f"    (void){target}{{v}}.decode([&n](auto, auto&& val) {{",
                     "        rp_bench_sink(&val, sizeof(val));", "        ++n;", "    });",
                     "    return n;", "}"]
    path.write_text("\n".join(body) + "\n")


def run_case(tool: Path, case: Case, compiler: str, work: Path) -> list[dict]:
    """Generate once, then measure both models over the SAME decoder set."""
    root = CORPUS if case.corpus_source else REPO
    if case.chain_depth is not None:
        schema, include = write_chain(work, case.chain_depth), work
    else:
        schema = root / case.schema
        if case.corpus_source:
            # The fetcher owns each source's -I root; main() already verified the pin, so a
            # missing schema here is a moved file, not a drifted checkout.
            include = fetch_corpus.include_root_for(CORPUS, schema)
        else:
            include = root / case.include
        if not schema.is_file():
            raise SystemExit(f"{case.name}: {schema} not found; upstream may have moved it")

    out = work / f"gen-{case.name}"
    # Generated once PER CASE, not per compiler: collect() calls this for every compiler with the
    # same work dir, and regenerating compute.proto's 103k lines twice bought nothing.
    done_marker = out / ".generated"
    if not done_marker.is_file():
        out.mkdir(parents=True, exist_ok=True)
        gen = subprocess.run([str(tool), "--arena", "--stream", f"-I{include}",
                              "--out-dir", str(out), str(schema)], capture_output=True, text=True)
        if gen.returncode != 0:
            raise SystemExit(f"generation failed ({case.name}):\n{gen.stderr[-1000:]}")
        done_marker.touch()

    stem = schema.relative_to(include).with_suffix("")
    arena_header, stream_header = out / f"{stem}.rp.hpp", out / f"{stem}.rp.stream.hpp"
    if not arena_header.is_file():
        raise SystemExit(f"{case.name}: rapidprotoc ran but wrote no {arena_header}, so it may "
                         f"come from a commit with another output layout")
    names = sorted(set(DECODE_DEF.findall(arena_header.read_text())))
    if not names:
        raise SystemExit(
            f"{case.name}: no decoders found in {arena_header.name}; the generator is from an "
            f"older commit, or DECODE_DEF no longer matches its output"
        )
    # The per-model roots (PR #50) made the out-of-line spellings ABSOLUTE (`::rp::arena::p3::M`).
    # Strip the arena header's own namespace so `names` is model-agnostic again -- each model's TU
    # below re-qualifies against ITS header's root, which is what lets one captured list drive
    # both models (re-qualifying the absolute names doubled the root and broke every TU).
    arena_ns = namespace_of(arena_header)
    prefix = f"::{arena_ns}::" if arena_ns else "::"
    relative = []
    for name in names:
        if not name.startswith(prefix):
            raise SystemExit(
                f"{case.name}: decoder {name} is outside {arena_header.name}'s namespace "
                f"{arena_ns}, so the generator may predate this sweep or spell names in a way "
                f"DECODE_DEF doesn't expect")
        relative.append(name[len(prefix):])
    names = relative
    capped = names[: case.max_messages] if case.max_messages else names
    digest = hashlib.sha256("\n".join(capped).encode()).hexdigest()[:12]

    records = []
    for model, header in (("arena", arena_header), ("stream", stream_header)):
        tu = work / f"tu-{case.name}-{model}.cpp"
        emit_tu(tu, f"{stem}.rp.{'stream.' if model == 'stream' else ''}hpp",
                namespace_of(header), capped, model)
        seconds, text, rss = measure(compiler, tu, out)
        if text < MIN_TEXT_PER_DECODER * len(capped):
            raise SystemExit(
                f"{case.name}/{model}/{compiler}: {text} bytes of .text is too little for "
                f"{len(capped)} decoders, as if DECODE_DEF had matched the wrong functions"
            )
        records.append({
            "rec": "compile", "case": case.name, "model": model, "compiler": compiler,
            "schema_messages": len(names), "instantiated": len(capped),
            "max_messages": case.max_messages, "decoder_digest": digest,
            "recurses": model == "arena",  # streaming catch-all does not descend
            "seconds": round(seconds, 2), "text_bytes": text, "peak_rss_kb": rss,
        })
    return records


def check_tools(compilers: list[str]) -> None:
    """Refuse early when a compiler or measuring tool is absent -- or WRAPPED.

    Compiler-launcher shims corrupt two of the three metrics: on a cache hit the "compile" is a
    lookup, so seconds and peak RSS measure the shim, not the compiler (.text stays correct --
    the cached object is byte-identical). ccache is neutralized instead of refused: measure()
    sets CCACHE_DISABLE=1, which ccache documents as a straight pass-through, so the standard
    Debian masquerade PATH (/usr/lib/ccache first) still measures the real compiler. Other
    wrappers (sccache, distcc, icecc) have no off switch this tool relies on, so a compiler
    RESOLVING to one is refused with the fix named. The limit of the defense: a wrapper SCRIPT
    that merely looks like the compiler and execs a launcher is indistinguishable from the
    compiler itself."""
    for compiler in compilers:
        resolved = shutil.which(compiler)
        if not resolved:
            raise SystemExit(f"{compiler} not found")
        target = Path(resolved).resolve().name
        if target in ("sccache", "distcc", "icecc"):
            raise SystemExit(
                f"{compiler} resolves to {target} ({resolved} -> {Path(resolved).resolve()}), "
                f"whose seconds and memory would be measured in place of the compiler's\n"
                f"note: put the real compiler first on PATH")
    for binary in ("/usr/bin/time", "objdump"):
        if not shutil.which(binary):
            raise SystemExit(f"{binary} is required")


def prepare_cases(case_filter: list[str] | None) -> tuple[list[Case], list[str]]:
    """The runnable (cases, skipped-case-names) for this checkout. Skips must be RECORDED in the
    snapshot by the caller: a case that vanishes silently is how a shrinking benchmark comes to
    look like a passing one. Availability is PER SOURCE via the fetcher's own pin check --
    `CORPUS.is_dir()` used to pass with one source fetched and then die inside the other source's
    case where a skip was intended -- and a present-but-stale checkout is an error, not a skip
    (the numbers would claim a corpus they never saw)."""
    cases = [c for c in CASES if not case_filter or c.name in case_filter]
    if case_filter:
        unknown = sorted(set(case_filter) - {c.name for c in CASES})
        if unknown:
            raise SystemExit(f"unknown case(s): {', '.join(unknown)} "
                             f"(known: {', '.join(c.name for c in CASES)})")
    source_by_name = {s.name: s for s in fetch_corpus.SOURCES}
    stale = sorted({c.corpus_source for c in cases
                    if c.corpus_source and (CORPUS / c.corpus_source).is_dir()
                    and not fetch_corpus.is_current(CORPUS, source_by_name[c.corpus_source])})
    if stale:
        raise SystemExit(f"corpus sources not at their pinned commits: {', '.join(stale)}\n"
                         f"note: run tests/fetch_corpus.py to update them")
    skipped = [c.name for c in cases
               if c.corpus_source
               and not fetch_corpus.is_current(CORPUS, source_by_name[c.corpus_source])]
    cases = [c for c in cases if c.name not in skipped]
    if not cases:
        raise SystemExit("no cases to run, since the corpus isn't fetched\n"
                         "note: tests/fetch_corpus.py fetches it")
    if skipped:
        print(f"note: skipping {', '.join(skipped)} (corpus not fetched)", file=sys.stderr)
    return cases, skipped


def collect(tool: Path, compilers: list[str], cases: list[Case],
            on_record: Callable[[dict], None] | None = None) -> list[dict]:
    """Measure every (case, compiler, model), returning the records. THE one home for the
    measurement -- tests/bench.py embeds these records into its own snapshots through this
    function, so the two tools cannot drift on what a compile record means. `on_record` (if
    given) sees each record as it lands, for streaming progress/persistence."""
    records = []
    with tempfile.TemporaryDirectory(prefix="rpcompile-") as tmp:
        for case in cases:
            for compiler in compilers:
                for rec in run_case(tool, case, compiler, Path(tmp)):
                    records.append(rec)
                    if on_record is not None:
                        on_record(rec)
    return records


def progress_line(rec: dict) -> str:
    return (f"{rec['case']:<12}{rec['model']:<8}{rec['compiler']:<12}"
            f"{rec['seconds']:>8.2f}s  text={rec['text_bytes']:>9}  "
            f"rss={rec['peak_rss_kb']:>8}KB  msgs={rec['instantiated']}")


def cmd_run(args: argparse.Namespace) -> int:
    tool = REPO / "build" / "gcc" / "rapidprotoc"
    if not tool.is_file():
        raise SystemExit(f"{tool} not found; build it with 'cmake --build --preset gcc'")
    compilers = args.compiler or DEFAULT_COMPILERS
    check_tools(compilers)
    cases, skipped = prepare_cases(args.case)

    out = Path(args.out) if args.out else \
        SNAPDIR / f"compile-{'+'.join(compilers)}-{git_rev()}.ndjson"
    out.parent.mkdir(parents=True, exist_ok=True)
    if out.exists() and not args.force:
        raise SystemExit(
            f"{out} exists\nnote: pass --force to replace it, or --out to write somewhere else"
        )
    written = 0
    with out.open("w") as handle:
        handle.write(json.dumps({
            "rec": "snapshot", "kind": "compile", "git_rev": git_rev(),
            "compilers": compilers, "cxxflags": CXXFLAGS, "skipped_cases": skipped,
            # What was ASKED for, so a truncated run is detectable: `skipped_cases` alone cannot
            # distinguish "ran everything" from "ran one case via --case".
            "requested_cases": [c.name for c in cases],
        }) + "\n")
        handle.flush()

        def persist(rec: dict) -> None:
            nonlocal written
            handle.write(json.dumps(rec) + "\n")
            handle.flush()  # survive an interrupt or an OOM kill
            written += 1
            print(progress_line(rec), flush=True)

        collect(tool, compilers, cases, on_record=persist)
    print(f"wrote {written} records -> {out}", file=sys.stderr)
    return 0


def load(path: Path) -> tuple[dict, list[dict]]:
    if not Path(path).is_file():
        raise SystemExit(f"{path}: no such snapshot")
    header, records = {}, []
    for line in Path(path).read_text().splitlines():
        if not line.strip():
            continue
        rec = json.loads(line)
        if rec.get("rec") == "snapshot":
            header = rec
        elif rec.get("rec") == "compile":
            records.append(rec)
    return header, records


def key(rec: dict) -> tuple:
    return (rec["case"], rec["model"], rec["compiler"])


def render(records: list[dict], indent: str = "") -> None:
    """The compile-record table body; shared with tests/bench.py's embedded compile section."""
    print(f"{indent}{'case':<12}{'model':<8}{'compiler':<12}{'seconds':>9}{'.text':>11}"
          f"{'peak KB':>10}{'msgs':>7}")
    for rec in sorted(records, key=key):
        print(f"{indent}{rec['case']:<12}{rec['model']:<8}{rec['compiler']:<12}"
              f"{rec['seconds']:>9.2f}{rec['text_bytes']:>11}{rec['peak_rss_kb']:>10}"
              f"{rec['instantiated']:>7}")
    print(f"{indent}  note: the streaming rows decode no sub-message, so they understate code "
          "that does")


def cmd_table(args: argparse.Namespace) -> int:
    for path in args.snapshots:
        header, records = load(path)
        print(f"\n=== {path}  (rev {header.get('git_rev', '?')}, "
              f"{' '.join(header.get('cxxflags', []))}) ===")
        if header.get("skipped_cases"):
            print(f"  skipped: {', '.join(header['skipped_cases'])}")
        render(records)
    return 0


# The per-metric regression thresholds both this tool's `diff` and tests/bench.py's embedded
# compile gate use -- one home, so the two cannot drift on what counts as a regression. Sized to
# each metric's own reproducibility, measured across independent sweeps of identical code:
# .text reproduced byte-identically (any real growth clears 5%), peak RSS within ~1%, and
# seconds is wall clock, so it alone gets slack for machine load.
METRIC_THRESHOLDS = {"text_bytes": 5.0, "peak_rss_kb": 10.0, "seconds": 20.0}
METRIC_NAMES = {"text_bytes": ".text", "peak_rss_kb": "peak memory", "seconds": "seconds"}
METRIC_UNITS = {"text_bytes": "bytes", "peak_rss_kb": "KB", "seconds": "s"}


def describe_thresholds(thresholds: dict[str, float]) -> str:
    return ", ".join(f"{METRIC_NAMES[m]} {v:g}%" for m, v in thresholds.items())


def compare(old_records: list[dict], new_records: list[dict],
            thresholds: dict[str, float]) -> tuple[list[str], list[str], int, list[tuple]]:
    """Pairwise metric comparison, returning (regressions, skipped, compared, vanished). THE one
    home for what a compile regression means; tests/bench.py's diff gates embedded compile
    records through this too. `thresholds` maps each METRICS entry to its percent gate
    (METRIC_THRESHOLDS unless the caller overrides)."""
    old_index = {key(r): r for r in old_records}
    regressions, skipped, compared = [], [], 0
    for rec in new_records:
        old = old_index.get(key(rec))
        if old is None:
            continue
        # Comparing across a changed decoder SET is not a regression check. `instantiated`
        # alone is not enough: a corpus pin bump can add a message that sorts into the capped
        # prefix, keeping the count identical while sampling different code.
        if (old.get("instantiated") != rec.get("instantiated")
                or old.get("decoder_digest") != rec.get("decoder_digest")):
            skipped.append(f"{'/'.join(key(rec))}: decoder set changed "
                           f"({old.get('instantiated')} -> {rec.get('instantiated')} decoders)")
            continue
        checked = 0
        for metric in METRICS:
            before, after = old.get(metric), rec.get(metric)
            if not before or not after or before <= 0:
                continue
            checked += 1
            delta = (after - before) / before * 100.0
            if delta > thresholds[metric]:
                unit = METRIC_UNITS[metric]
                regressions.append(
                    f"{'/'.join(key(rec))} {METRIC_NAMES[metric]}: {before} {unit} -> {after} "
                    f"{unit}  (+{delta:.1f}% > {thresholds[metric]:g}%)")
        # Count pairs whose metrics were actually comparable. A renamed metric key would
        # otherwise degrade diff to checking nothing while still reporting a pair count.
        if checked:
            compared += 1
        else:
            skipped.append(f"{'/'.join(key(rec))}: no comparable metrics")
    vanished = sorted(set(old_index) - {key(r) for r in new_records})
    return regressions, skipped, compared, vanished


def cmd_diff(args: argparse.Namespace) -> int:
    """Regression check on compile seconds, .text and peak RSS between two snapshots.

    All three are gated, each at its own threshold (METRIC_THRESHOLDS): .text is deterministic
    and peak RSS nearly so, with no code-placement floor to hide behind, so those gate far
    tighter than the decode benchmark's placement-floored gate; seconds is wall clock and gets
    the slack.
    """
    if args.threshold is not None and args.threshold < 0:
        raise SystemExit("--threshold must be at least 0")
    old_header, old_records = load(args.old)
    new_header, new_records = load(args.new)
    for name, header in (("old", old_header), ("new", new_header)):
        if header.get("kind") != "compile":
            raise SystemExit(
                f"the {name} snapshot is not from compile_bench.py\n"
                f"note: compare bench.py snapshots with 'bench.py diff'"
            )
    if old_header.get("cxxflags") != new_header.get("cxxflags"):
        raise SystemExit(
            f"the snapshots used different compiler flags "
            f"({' '.join(old_header.get('cxxflags') or [])} and "
            f"{' '.join(new_header.get('cxxflags') or [])})"
        )
    # An explicit --threshold applies uniformly; the default is the per-metric table.
    thresholds = ({m: args.threshold for m in METRICS} if args.threshold is not None
                  else METRIC_THRESHOLDS)
    regressions, skipped, compared, vanished = compare(old_records, new_records, thresholds)
    gate_desc = (f"{args.threshold:g}%" if args.threshold is not None else
                 describe_thresholds(thresholds))
    for missing in vanished:
        print(f"missing from the new snapshot: {'/'.join(missing)}")
    for line in skipped:
        print(f"skipped (not the same measurement): {line}")
    for line in regressions:
        print(f"regression: {line}")
    if vanished:
        print(f"FAIL: {len(vanished)} measurement(s) of {args.old} are missing from {args.new}\n"
              f"note: measure the missing cases again; an unfetched corpus, an interrupted run or "
              f"--case can leave them out")
        return 1
    if regressions:
        print(f"FAIL: {len(regressions)} regression(s) beyond {gate_desc}")
        return 1
    # A comparison that matched nothing must never read as success -- snapshots from different
    # compilers share no keys at all, and skipped pairs are not compared pairs.
    if compared == 0:
        raise SystemExit(
            f"the snapshots share no comparable measurement ({len(skipped)} skipped), so "
            f"nothing was checked"
        )
    print(f"OK: {compared} pairs compared ({len(skipped)} skipped), no regression beyond "
          f"{gate_desc}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    run_parser = sub.add_parser("run", help="measure and write a snapshot")
    run_parser.add_argument("--compiler", metavar="<compiler>", action="append",
                            help=f"compile with <compiler> (repeatable; default: "
                                 f"{' and '.join(DEFAULT_COMPILERS)})")
    run_parser.add_argument("--case", metavar="<case>", action="append",
                            help=f"measure only <case>, one of "
                                 f"{', '.join(c.name for c in CASES)} (repeatable)")
    run_parser.add_argument("--out", metavar="<file>",
                            help="write the snapshot to <file> "
                                 "(default: bench_snapshots/compile-<compilers>-<rev>.ndjson)")
    run_parser.add_argument("--force", action="store_true",
                            help="replace the snapshot file if it exists")
    run_parser.set_defaults(func=cmd_run)

    table_parser = sub.add_parser("table", help="show one or more snapshots")
    table_parser.add_argument("snapshots", metavar="<snapshot>", nargs="+", type=Path,
                              help="a snapshot file")
    table_parser.set_defaults(func=cmd_table)

    diff_parser = sub.add_parser("diff", help="check a new snapshot against an old one, exit 1 "
                                              "on a regression")
    diff_parser.add_argument("old", metavar="<old>", type=Path,
                             help="the snapshot to compare against")
    diff_parser.add_argument("new", metavar="<new>", type=Path, help="the snapshot to check")
    diff_parser.add_argument("--threshold", metavar="<percent>", type=float, default=None,
                             help=f"fail when any metric grows by more than <percent> (default: "
                                  f"{describe_thresholds(METRIC_THRESHOLDS).replace('%', '%%')})")
    diff_parser.set_defaults(func=cmd_diff)

    args = parser.parse_args()
    return args.func(args)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SystemExit as exc:
        # A refusal is raised as SystemExit(message); print it as an error. Integer exits (the
        # verdicts, argparse) pass through.
        if isinstance(exc.code, str):
            sys.exit(f"error: {exc.code}")
        raise
