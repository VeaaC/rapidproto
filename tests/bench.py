#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Build and run the two C++ decode benchmarks, and compare their results.

    bench.py run [--build-dir <dir>] [--core <n>] [--out <file>] [--repeat <n>] [--compile]
    bench.py table <snapshot> [<snapshot> ...]
    bench.py diff <old> <new> [--threshold <percent>]
    bench.py experiment <baseline> [<variant>]

`run` builds rapidproto_bench, which times the streaming decoder, and rapidproto_arena_bench, which
times the arena decoder. It runs each with RAPIDPROTO_BENCH_JSON=1 and writes their records to a
snapshot, an NDJSON file whose first line names the compiler, the protobuf version and the git
revision. Each record names the decoder it belongs to. `table` shows one snapshot or compares
several. `diff` checks a new snapshot against an old one and exits 1 on a regression in GB/s or,
where both carry the compile-cost sweep that --compile adds, in compile cost. `experiment` makes a
snapshot of each of two commits and diffs them.

docs/running-benchmarks.md shows how to configure build/gcc-pb35 and explains the snapshot, the
regression check and the thresholds.
"""
import argparse
import json
import statistics
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))  # same pattern as compile_bench itself
import compile_bench  # noqa: E402  (owns the compile-cost machinery this tool embeds)

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BENCHES = [("stream", "rapidproto_bench"), ("arena", "rapidproto_arena_bench")]
# Runs per snapshot; docs/benchmark-method.md says why five.
DEFAULT_REPEAT = 5


# run: build, execute, collect

def compiler_label(build_dir):
    """Read CMAKE_CXX_COMPILER out of the build dir's cache; basename is a good short label."""
    cache = os.path.join(build_dir, "CMakeCache.txt")
    try:
        with open(cache) as f:
            for line in f:
                if line.startswith("CMAKE_CXX_COMPILER:"):
                    return os.path.basename(line.split("=", 1)[1].strip())
    except OSError:
        pass
    return "unknown-cxx"


def git_rev():
    try:
        return subprocess.check_output(
            ["git", "-C", REPO, "rev-parse", "--short", "HEAD"], text=True).strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def check_machine(core):
    """Warn about machine settings that make a measurement untrustworthy, each with its fix.

    None of them survives a reboot, and the bench prints numbers either way. Each was measured to
    matter (docs/benchmark-method.md). `tests/bench_box.sh setup` applies them all and saves the
    previous values; `restore` puts them back."""
    def read(path):
        try:
            with open(path) as f:
                return f.read().strip()
        except OSError:
            return None

    problems = []
    paranoid = read("/proc/sys/kernel/perf_event_paranoid")
    # The harness opens a per-task event with exclude_kernel=1, which levels 0 to 2 permit; only
    # level 3 and above (an extra level Debian and Ubuntu carry) deny perf_event_open.
    if paranoid is not None and paranoid.lstrip("-").isdigit() and int(paranoid) >= 3:
        problems.append(("hardware counters are blocked; cyc/B and ins/B will be n/a",
                         "sudo sysctl -w kernel.perf_event_paranoid=2"))
    if read("/sys/devices/system/cpu/smt/control") == "on":
        problems.append(("SMT is on",
                         "sudo sh -c 'echo off > /sys/devices/system/cpu/smt/control'"))
    if read("/sys/devices/system/cpu/intel_pstate/no_turbo") == "0":
        problems.append(("turbo is on",
                         "sudo sh -c 'echo 1 > /sys/devices/system/cpu/intel_pstate/no_turbo'"))
    gov = read(f"/sys/devices/system/cpu/cpu{core}/cpufreq/scaling_governor")
    if gov is not None and gov != "performance":
        problems.append((f"cpu{core} governor is '{gov}', not 'performance'",
                         "sudo sh -c 'for g in /sys/devices/system/cpu/cpu*/cpufreq/"
                         "scaling_governor; do echo performance > $g; done'"))
    if not problems:
        return
    print("\nwarning: this machine isn't set up for benchmarking:", file=sys.stderr)
    for what, how in problems:
        print(f"  - {what}\n      {how}", file=sys.stderr)
    print("note: tests/bench_box.sh setup makes these changes and restore undoes them, as does a "
          "reboot; run setup again after one", file=sys.stderr)
    print(file=sys.stderr)


def build_and_run(build_dir, core, repeat=DEFAULT_REPEAT):
    """Build both bench targets in build_dir and run each pinned (core='none'/'' skips pinning)
    `repeat` times, returning (records, protobuf_version) with every record tagged by its decoder.

    One run's number doesn't reproduce across process launches, although each run already takes
    the median of many rotated rounds (bench_harness.hpp), so a snapshot repeats the run. Each arm
    keeps its median run, with every run's GB/s beside it in run order, so a snapshot can be
    analyzed again without measuring. The fastest run would keep upward flukes that the next
    snapshot has no reason to repeat. docs/benchmark-method.md ("Five runs and the median") has
    the measurements behind five runs and the median.

    The median's sampling variance falls with the run count, so two snapshots compare only at
    equal `repeat`, which `diff` enforces."""
    check_machine(core)
    targets = [t for _, t in BENCHES]
    print(f"building {', '.join(targets)} in {build_dir} ...", file=sys.stderr)
    subprocess.check_call(["cmake", "--build", build_dir, "--target", *targets])

    env = dict(os.environ, RAPIDPROTO_BENCH_JSON="1")
    no_pin = str(core).lower() in ("", "none")
    pin = [] if no_pin else ["taskset", "-c", str(core)]
    protobuf_version = None
    meta, chosen_by_key = [], {}  # key -> the one run kept for this arm
    runs_by_key = {}  # key -> [record per run], so the kept one carries its own run's counters
    other = {}  # non-arm records (`mem` etc.): keep one, never aggregate
    for decoder, target in BENCHES:
        binary = os.path.join(build_dir, target)
        where = "without taskset" if no_pin else f"under taskset on core {core}"
        for r in range(repeat):
            print(f"running {decoder} ({binary}) {where} [{r + 1}/{repeat}] ...", file=sys.stderr)
            try:
                out = subprocess.check_output([*pin, binary], env=env, text=True)
            except subprocess.CalledProcessError as e:
                # The binaries exit nonzero on a checksum mismatch, and which scenario and arm
                # diverged is in their captured output ('"ok":false' per arm in JSON mode).
                # Without this echo, a failed CI bench run would say only "exit status 1".
                sys.stderr.write(e.output or "")
                raise
            for line in out.splitlines():
                if not line.startswith("{"):
                    continue
                rec = json.loads(line)
                rec["decoder"] = decoder
                if rec.get("rec") == "meta":
                    if "protobuf_version" in rec:
                        protobuf_version = rec["protobuf_version"]
                    if r == 0:
                        meta.append(rec)
                    continue
                if rec.get("rec") != "arm":  # `mem` and anything else: keep one, never aggregate
                    other.setdefault((decoder, rec.get("rec"), rec.get("shape")), rec)
                    continue
                key = (decoder, rec.get("scenario"), rec.get("arm"))
                gb = rec.get("gb_s")
                if gb is None:
                    chosen_by_key.setdefault(key, rec)
                    continue
                runs_by_key.setdefault(key, []).append(rec)
    for key, records in runs_by_key.items():
        v = [r["gb_s"] for r in records]  # run order
        ordered = sorted(range(len(v)), key=lambda i: v[i])
        # The median run, so the record carries that run's own cyc/ins/verdict rather than a value
        # interpolated across runs. At an even count this is the upper of the two middle runs.
        chosen = records[ordered[len(ordered) // 2]]
        chosen_by_key[key] = chosen
        chosen["runs"] = len(v)
        # Run order, not sorted: a whole-run effect is visible only in order.
        chosen["gb_s_runs"] = v
        # No mismatch handling here: a binary with any mismatched arm exits nonzero, so
        # check_output raises above and no snapshot is written. (`render` still reads "ok", since
        # older snapshots, written before the verdicts reached the exit codes, can carry ok:false.)
        #
        # Two-sided dispersion about the median: the interquartile range relative to the median.
        # The recorded value is the median, so what matters is how much the middle of the
        # distribution moves; an IQR ignores one outlier in either direction. It needs at least 5
        # runs, because statistics.quantiles interpolates: at 3 runs the "IQR" is half the full
        # range, and at 4 the extremes still weigh in. From 5 it is v[-2] - v[1]. Below 5 the arm
        # reports 0.0, and `diff` falls back to the flat threshold and says so.
        chosen["spread_pct"] = 0.0
        if len(v) >= 5:
            q1, med, q3 = statistics.quantiles(sorted(v), n=4, method="inclusive")
            if med > 0:
                chosen["spread_pct"] = (q3 - q1) / med * 100.0
    return meta + list(other.values()) + list(chosen_by_key.values()), protobuf_version


def write_snapshot(records, protobuf_version, build_dir, core, out_path, extra_header=None):
    """Write a snapshot (header + records) to out_path (defaulted from compiler+rev), returning it.
    `extra_header` carries the embedded compile sweep's comparability fields (see
    collect_compile)."""
    header = {
        "rec": "snapshot",
        "compiler": compiler_label(build_dir),
        "protobuf_version": protobuf_version,
        "git_rev": git_rev(),  # after a checkout this reports the checked-out ref's rev
        "build_dir": os.path.relpath(build_dir, REPO),
        "core": core,
        # A filtered snapshot covers only part of the suite; `diff` refuses to gate on one.
        "scenario_filter": os.environ.get("RAPIDPROTO_BENCH_ONLY") or None,
    }
    # Merged last, so a collision would show in review; collect_compile prefixes every extra key
    # with compile_, so none can shadow the fields above.
    header.update(extra_header or {})
    out_path = out_path or os.path.join(
        REPO, "bench_snapshots", f"{header['compiler']}-{header['git_rev']}.ndjson")
    os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
    with open(out_path, "w") as f:
        f.write(json.dumps(header) + "\n")
        for rec in records:
            f.write(json.dumps(rec) + "\n")
    print(f"wrote {len(records)} records -> {out_path}", file=sys.stderr)
    return out_path


def compile_preflight(enabled):
    """The cheap availability checks, run before any measuring (as experiment does for
    RAPIDPROTO_BENCH_ONLY): a machine without /usr/bin/time or a pinned compiler is refused up
    front rather than after a bench run of several minutes. Returns (cases, skipped), or
    (None, None) when the sweep is off."""
    if not enabled:
        return None, None
    compile_bench.check_tools(compile_bench.DEFAULT_COMPILERS)
    return compile_bench.prepare_cases(None)


def collect_compile(build_dir, cases, skipped):
    """Build rapidprotoc in build_dir (so `experiment` measures each ref's own generator) and run
    the prepared compile-cost cases, returning (records, header_fields). The records
    (rec:"compile") go into the decode snapshot, so `table` and `diff` can show what the
    throughput costs; tests/compile_bench.py owns the machinery.

    The pieces come from two places, fixed at import: the harness, cases, flags and chain
    synthesis are the invoking checkout's compile_bench (bound in sys.modules before any
    experiment checkout, so both refs are measured the same way); the generator and the
    tests/corpus schemas are the checked-out ref's; descriptor and compute come from the shared
    build/corpus. An edit to a tests/corpus schema in the variant shows as a compile delta."""
    subprocess.check_call(["cmake", "--build", build_dir, "--target", "rapidprotoc"])
    tool = Path(build_dir) / "rapidprotoc"
    if not tool.is_file():
        raise SystemExit(f"{tool} not found after building target rapidprotoc")
    print(f"measuring compile cost ({len(cases)} cases x "
          f"{len(compile_bench.DEFAULT_COMPILERS)} compilers) ...", file=sys.stderr)
    records = compile_bench.collect(
        tool, compile_bench.DEFAULT_COMPILERS, cases,
        on_record=lambda rec: print("  " + compile_bench.progress_line(rec), file=sys.stderr))
    header_fields = {
        "compile_compilers": compile_bench.DEFAULT_COMPILERS,
        "compile_cxxflags": compile_bench.CXXFLAGS,
        "compile_skipped_cases": skipped,
        "compile_requested_cases": [c.name for c in cases],
    }
    return records, header_fields


def run(args):
    if args.repeat < 1:  # repeat=0 would write a header-only snapshot and exit 0
        sys.exit("--repeat must be at least 1")
    if os.environ.get("RAPIDPROTO_BENCH_ONLY"):
        print("warning: RAPIDPROTO_BENCH_ONLY is set, so this snapshot covers only part of the "
              "suite and diff will refuse it", file=sys.stderr)
    cases, skipped = compile_preflight(args.compile)
    records, pv = build_and_run(args.build_dir, args.core, args.repeat)
    extra_header = {}
    if cases is not None:
        # Degrade rather than abort, as experiment does: a sweep failure after the bench run
        # mustn't discard the throughput snapshot (the preflight covers only the cheap failures;
        # generation and compile failures show here).
        try:
            compile_records, extra_header = collect_compile(args.build_dir, cases, skipped)
            records = records + compile_records
        except (SystemExit, subprocess.CalledProcessError, OSError) as e:
            print(f"warning: the compile-cost sweep failed and the snapshot has throughput only: "
                  f"{e}", file=sys.stderr)
            extra_header = {}
    write_snapshot(records, pv, args.build_dir, args.core, args.out, extra_header)


# table: render and compare

def load(path):
    header, arms, mems, compiles = None, [], [], []
    with open(path) as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            rec = json.loads(line)
            kind = rec.get("rec")
            if kind == "snapshot":
                header = rec
            elif kind == "arm":
                arms.append(rec)
            elif kind == "mem":
                mems.append(rec)
            elif kind == "compile":
                compiles.append(rec)
    return header, arms, mems, compiles


def fmt(v, spec):
    if v is None or v < 0:  # pad the sentinel to the field width so columns stay aligned
        m = re.search(r"\d+", spec)
        return "n/a".rjust(int(m.group()) if m else 0)
    return format(v, spec)


def render_one(path):
    header, arms, mems, compiles = load(path)
    h = header or {}
    print(f"snapshot: {h.get('compiler','?')} / protobuf {h.get('protobuf_version','?')} "
          f"/ rev {h.get('git_rev','?')}   ({os.path.basename(path)})")
    for decoder, title in (("stream", "streaming decoder"), ("arena", "arena decoder")):
        rows = [a for a in arms if a["decoder"] == decoder]
        if not rows:
            continue
        print(f"\n{title}")
        print(f"  {'scenario':<24}{'arm':<14}{'GB/s':>7}{'cyc/B':>8}{'ins/B':>9}"
              f"{'vs base':>10}  verdict")
        last = None
        for a in rows:
            scen = "" if a["scenario"] == last else a["scenario"]
            last = a["scenario"]
            vs = "baseline" if a["baseline"] else f"{a['vs_base_pct']:+.1f}%"
            flag = "" if a["ok"] else "  checksum mismatch"
            print(f"  {scen:<24}{a['arm']:<14}{a['gb_s']:>7.2f}"
                  f"{fmt(a.get('cyc_b'), '>8.2f')}{fmt(a.get('ins_b'), '>9.2f')}"
                  f"{vs:>10}  {a['verdict']}{flag}")
    if mems:
        print("\nmemory in bytes, arena decoder against protoc (lower is better)")
        print(f"  {'shape':<14}{'arena_used':>12}{'protoc_used':>13}{'used x':>8}"
              f"{'arena_held':>13}{'protoc_held':>13}{'held x':>8}")
        for m in mems:
            ux = m["arena_used"] / m["protoc_used"] if m["protoc_used"] else 0
            hx = m["arena_held"] / m["protoc_held"] if m["protoc_held"] else 0
            print(f"  {m['shape']:<14}{m['arena_used']:>12}{m['protoc_used']:>13}{ux:>8.2f}"
                  f"{m['arena_held']:>13}{m['protoc_held']:>13}{hx:>8.2f}")
    if compiles:
        print("\ncompile cost of the generated decoders (seconds are wall-clock time)")
        if h.get("compile_skipped_cases"):
            print(f"  skipped: {', '.join(h['compile_skipped_cases'])}")
        compile_bench.render(compiles, indent="  ")


def render_compare(paths):
    """Several snapshots side by side, keyed on (decoder, scenario, arm). GB/s, the measured decode
    throughput, is the primary metric, so its delta between snapshots and the winner are computed:
    this is the cross-compiler and cross-backend comparison (higher is better). GB/s is
    same-machine and carries some placement and frequency noise, so read small deltas with care.
    ins/B is shown below as deterministic context (lower is less retired work; a rough proxy, not
    measured time)."""
    snaps = [load(p) for p in paths]
    labels = [(h or {}).get("compiler", os.path.basename(p)) for (h, *_), p in zip(snaps, paths)]
    for lab, p in zip(labels, paths):
        print(f"  {lab:<16} <- {os.path.basename(p)}")

    keys, index = [], {}
    for si, (_, arms, _, _) in enumerate(snaps):
        for a in arms:
            k = (a["decoder"], a["scenario"], a["arm"])
            if k not in index:
                index[k] = {}
                keys.append(k)
            index[k][si] = a

    def print_rows(metric, delta, higher_better):
        head = f"  {'decoder':<8}{'scenario':<24}{'arm':<14}"
        head += "".join(f"{lab[:10]:>11}" for lab in labels)
        if delta:
            head += f"{'delta':>9}  win"
        print(head)
        last = None
        for k in keys:
            decoder, scen, arm = k
            tag = (decoder, scen)
            d = "" if last and decoder == last[0] else decoder
            s = "" if tag == last else scen
            last = tag
            vals = [(index[k].get(si) or {}).get(metric) for si in range(len(snaps))]
            cells = "".join(fmt(v, ">11.2f") if v is not None else f"{'--':>11}" for v in vals)
            tail = ""
            if delta:
                present = [(si, v) for si, v in enumerate(vals) if v is not None and v >= 0]
                if len(present) >= 2:  # GB/s: highest wins; ins/B: lowest wins
                    best_si, _ = (max if higher_better else min)(present, key=lambda t: t[1])
                    win = labels[best_si][:10]
                    if len(snaps) == 2 and all(v is not None and v >= 0 for v in vals) and vals[0]:
                        dpct = (vals[1] - vals[0]) / vals[0] * 100
                        tail = f"{dpct:>+8.1f}%  {win}"
                    else:
                        # >2 snapshots: name the winner, skip the ambiguous Δ
                        tail = f"{'':>9}  {win}"
            print(f"  {d:<8}{s:<24}{arm:<14}{cells}{tail}")

    print("\nGB/s  (higher is better; delta is the second snapshot against the first)")
    print_rows("gb_s", delta=True, higher_better=True)
    print("\nins/B  (instructions retired per byte, lower is better)")
    print_rows("ins_b", delta=True, higher_better=False)

    # Compile cost side by side, keyed like compile_bench (case, model, compiler): what the
    # throughput above costs. Only when every snapshot carries compile records; a mixed set would
    # render a half-empty table that reads as data.
    if all(comp for (_, _, _, comp) in snaps):
        by_key = [{compile_bench.key(r): r for r in comp} for (_, _, _, comp) in snaps]
        ckeys = sorted({k for m in by_key for k in m})
        # Columns are labeled by git rev (or the file name) rather than by the decode build's
        # compiler: the embedded sweep always measures the same pinned compiler pair, so in a
        # gcc-vs-clang decode comparison two `g++-13` headings over identical rows would look like
        # a comparison while showing one measurement twice. Rows carry their own compiler column.
        clabels = [(h or {}).get("git_rev") or os.path.basename(p)
                   for (h, *_), p in zip(snaps, paths)]
        if len(set(clabels)) < len(clabels):
            clabels = [os.path.basename(p) for p in paths]
        for metric, title, spec in (("seconds", "compile seconds  (lower is better)", ">10.2f"),
                                    ("text_bytes", ".text bytes  (lower is better)", ">10"),
                                    ("peak_rss_kb", "peak compiler memory KB  (lower is better)",
                                     ">10")):
            print(f"\n{title}")
            head = "".join(f"{lab[:14]:>15}" for lab in clabels)
            print(f"  {'case':<12}{'model':<8}{'compiler':<12}{head}")
            for k in ckeys:
                cells = "".join(
                    f"{m[k][metric]:{spec}}".rjust(15) if k in m else f"{'-':>15}"
                    for m in by_key)
                print(f"  {k[0]:<12}{k[1]:<8}{k[2]:<12}{cells}")
    elif any(comp for (_, _, _, comp) in snaps):
        print("\nnote: only some of the snapshots have the compile-cost sweep, so the table leaves "
              "compile cost out; --compile adds it to a snapshot")


def table(args):
    if len(args.snapshots) == 1:
        render_one(args.snapshots[0])
    else:
        render_compare(args.snapshots)


def overhead_dominated(scenario):
    """The repeated-varint sweep's smallest rows (n <= 100, buffers of tens to hundreds of bytes)
    are shown but left out of pass/fail: with one buffer per sample, per-call timer overhead
    dominated their GB/s, which swung far more than the placement floor. Whole-pool batched
    samples amortize that overhead, but no cross-build floor has been measured for them. The
    deterministic ins/B column compares them fine. Only the sweep uses this `rv <dist> <count>`
    naming."""
    return scenario.startswith("rv ") and scenario.rsplit(" ", 1)[-1] in ("10", "100")


def diff_compile(old_header, new_header, old_records, new_records, requested=False):
    """Gate the embedded compile records if both snapshots carry them. Returns (fail_line or None,
    ungated_reason or None): at most one is non-None, and (None, None) means a clean gate or a
    pair that both ran without --compile (the note branch below). compile_bench.compare does the
    comparison. One-sided or incomparable snapshots report and skip rather than gate, so an
    archived baseline from before the embedding doesn't fail every diff against it. `requested`
    means the caller asked for the sweep (experiment --compile), so records missing on both sides
    are a failure the verdict must mention, not an opt-out."""
    if not old_records and not new_records:
        if requested:
            print("\nnote: neither snapshot has the compile-cost sweep, which failed at both "
                  "commits (see the warnings above)")
            return None, "the sweep failed at both commits"
        # Both sides ran without --compile: one note and a clean verdict. Marking every
        # throughput-only verdict "not checked" would teach readers to ignore that tail in the
        # one-sided cases below, where it matters.
        print("\nnote: neither snapshot has the compile-cost sweep; --compile adds it")
        return None, None
    side = "old" if not old_records else "new"
    if not old_records or not new_records:
        print(f"\nnote: the {side} snapshot has no compile-cost sweep to compare")
        return None, f"the {side} snapshot has no compile-cost sweep"
    for field, what in (("compile_cxxflags", "compiler flags"),
                        ("compile_requested_cases", "cases"),
                        ("compile_compilers", "compilers")):
        if old_header.get(field) != new_header.get(field):
            print(f"\nnote: the two compile-cost sweeps used different {what} and can't be "
                  f"compared")
            return None, f"the sweeps used different {what}"
    thresholds = compile_bench.METRIC_THRESHOLDS
    regressions, skipped, compared, vanished = compile_bench.compare(
        old_records, new_records, thresholds)
    print(f"\ncompile cost (thresholds: {compile_bench.describe_thresholds(thresholds)})")
    for line in skipped:
        print(f"  skipped (not the same measurement): {line}")
    for line in regressions:
        print(f"  regression: {line}")
    for missing in vanished:
        print(f"  missing from the new snapshot: {'/'.join(missing)}")
    if compared == 0 and not vanished:
        print("  note: the two sweeps share no measurement to compare")
        return None, "no measurement appears in both sweeps"
    if regressions:
        return (f"failed: {len(regressions)} compile-cost regression(s) past their metric's "
                f"threshold (listed above); GB/s passed"), None
    if vanished:
        return (f"failed: {len(vanished)} compile-cost measurement(s) of the old snapshot are "
                f"missing from the new one"), None
    print(f"  passed: {compared} pairs compared, no compile regression past the per-metric "
          f"thresholds")
    return None, None


def diff(args):
    """Regression check between two snapshots (old -> new), keyed on (decoder, scenario, arm). It
    gates on GB/s, the measured decode throughput, which catches what ins/B can't (branch
    mispredictions, cache and memory stalls), and exits 1 if any arm's GB/s dropped past the gate.

    An arm fails only past both the flat threshold (--threshold, 10% by default, above the
    worst-arm placement floor of the alignment-pinned builds; docs/benchmark-method.md) and its
    own measured spread_pct. Arms that moved past the flat threshold but stayed within their own
    noise are listed on their own and never fail: an arm that noisy can't resolve a change that
    size.

    For a change below the floor, read the deterministic ins/B column, or the within-run
    `vs <baseline>` verdict in the benchmark's human-readable output, which placement doesn't
    move because it compares arms back to back in one binary. Run both snapshots pinned on a
    quiesced machine (tests/bench_box.sh). The sweep's n <= 100 scenarios are left out of
    pass/fail (see overhead_dominated)."""
    # A negative threshold would make the regression/improvement sets overlap.
    if args.threshold < 0:
        sys.exit("--threshold must be at least 0")
    (ho, ao, _, co), (hn, an, _, cn) = load(args.old), load(args.new)
    ho, hn = ho or {}, hn or {}
    tag = lambda h: f"{h.get('compiler', '?')} rev {h.get('git_rev', '?')}"
    print(f"diff: {tag(ho)}  ->  {tag(hn)}   (threshold {args.threshold:.1f}% GB/s)")
    if ho.get("compiler") != hn.get("compiler"):
        print("  note: the snapshots come from different compilers, so a change may be the "
              "compiler's")

    by_key = lambda arms: {(a["decoder"], a["scenario"], a["arm"]): a for a in arms}
    old_i, new_i = by_key(ao), by_key(an)

    # Both snapshots must use the same `repeat`. The median's sampling variance falls with the run
    # count, and at an even count the harness keeps the upper of the two middle runs, so a mixed
    # pair compares two estimators that behave differently. Refuse rather than print a number
    # nobody should act on.
    runs = lambda arms: {a.get("runs") for a in arms if a.get("gb_s")} or {None}
    ro, rn = runs(ao), runs(an)
    # Refuse only when both sides state a count and they disagree. A snapshot written before
    # `runs` was recorded states none, and refusing it would make every archived snapshot
    # impossible to diff, so those fall through to the flat threshold and the note below.
    if None not in ro and None not in rn and ro != rn:
        counts = lambda ks: "/".join(str(k) for k in sorted(ks))
        sys.exit(f"the snapshots were made with different --repeat counts ({counts(ro)} and "
                 f"{counts(rn)})\nnote: use one --repeat for both")

    # (gb_s delta%, decoder, scenario, arm, old_gb, new_gb, old_ins, new_ins). The delta is signed
    # as a performance change: positive is faster (GB/s up), negative is slower (a regression).
    rows = []
    excluded = 0
    for k, a in new_i.items():
        if overhead_dominated(k[1]):
            excluded += 1
            continue
        og = (old_i.get(k) or {}).get("gb_s")
        ng = a.get("gb_s")
        if og is None or ng is None or og <= 0 or ng <= 0:
            continue
        oi = (old_i.get(k) or {}).get("ins_b")
        ni = a.get("ins_b")
        # This arm's own measured noise: the wider of the two snapshots' run-to-run spreads. An
        # arm that moved less than that showed nothing the repeated runs didn't already show on
        # unchanged code, so it is reported but never fails.
        noise = max((old_i.get(k) or {}).get("spread_pct") or 0.0, a.get("spread_pct") or 0.0)
        rows.append(((ng - og) / og * 100, k[0], k[1], k[2], og, ng, oi, ni, noise))
    added = [k for k in new_i if k not in old_i]
    removed = [k for k in old_i if k not in new_i]

    t = args.threshold
    # Gate an arm only when it clears both the flat threshold and its own measured spread. Spreads
    # differ widely between arms, so one global number would be too tight for the noisy arms and
    # too loose for the quiet ones. Snapshots without spread data (repeat=1, or older ones) score 0
    # noise and fall back to the flat threshold alone.
    def gate(r):
        return max(t, r[8])

    regr = sorted((r for r in rows if r[0] < -gate(r)), key=lambda r: r[0])  # slower: GB/s dropped
    impr = sorted((r for r in rows if r[0] > gate(r)), key=lambda r: -r[0])  # faster: GB/s rose
    muted = [r for r in rows if abs(r[0]) > t and abs(r[0]) <= gate(r)]

    def ins_delta(oi, ni):
        if oi is None or ni is None or oi < 0 or ni < 0 or not oi:
            return "     n/a"
        return f"{(ni - oi) / oi * 100:>+7.1f}%"

    def show(title, group):
        if not group:
            return
        print(f"\n{title}")
        print(f"  {'decoder':<8}{'scenario':<24}{'arm':<14}{'old GB/s':>9}{'new GB/s':>9}"
              f"{'delta':>9}{'noise':>8}{'ins/B':>9}")
        for dpct, dec, scen, arm, og, ng, oi, ni, noise in group:
            print(f"  {dec:<8}{scen:<24}{arm:<14}{og:>9.2f}{ng:>9.2f}{dpct:>+8.1f}%"
                  f"{noise:>7.1f}%{ins_delta(oi, ni):>9}")

    show(f"regressions (GB/s down, beyond {t:.1f}% and the arm's own noise)", regr)
    show(f"improvements (GB/s up, beyond {t:.1f}% and the arm's own noise)", impr)
    show(f"moved more than {t:.1f}% but within their own noise (these pass)", muted)

    # Before the scenario-filter, no-rows and removed-arm refusals below: those abort the GB/s
    # verdict, and the measured compile data should be reported by then rather than dropped. (The
    # mixed --repeat refusal fires earlier; that pair doesn't compare at all, compile records
    # included.)
    compile_fail_line, compile_ungated = diff_compile(
        ho, hn, co, cn, requested=getattr(args, "compile_requested", False))

    for h, side in ((ho, "old"), (hn, "new")):
        if h.get("scenario_filter"):
            sys.exit(f"the {side} snapshot was made with RAPIDPROTO_BENCH_ONLY="
                     f"{h['scenario_filter']!r}\n"
                     f"note: run it again without RAPIDPROTO_BENCH_ONLY")
    if not rows:
        sys.exit("no arm appears in both snapshots; nothing was checked\n"
                 "note: check that neither snapshot is empty or cut short")
    if removed:
        sys.exit(f"{len(removed)} arm(s) of the old snapshot are missing from the new one, "
                 f"such as {'/'.join(removed[0])}")
    ex = f"; {excluded} arms on 10- and 100-value pools left out" if excluded else ""
    extra = f"; {len(added)} added" if added else ""  # removed arms were refused above
    quiet = len(rows) - len(regr) - len(impr) - len(muted)
    print(f"\n{quiet} arms unchanged (|delta| <= {t:.1f}%){ex}{extra}")
    # Fires when either side has no usable per-arm noise: no `spread_pct` at all (an archived
    # snapshot), or fewer than 5 runs, where the statistic isn't defined. Such a pair gates on the
    # flat threshold alone, and one-sidedly if only one side is short, so say so.
    gated_keys = {(r[1], r[2], r[3]) for r in rows}
    thin = [a for a in (*ao, *an)
            if (a.get("decoder"), a.get("scenario"), a.get("arm")) in gated_keys
            and (a.get("spread_pct") is None or (a.get("runs") or 1) < 5)]
    if rows and thin:
        print("note: some arms lack a noise figure in one or both snapshots (fewer than 5 runs, "
              "or an older snapshot); --repeat 5 or more gives every arm one")
    if regr:
        print(f"\nfailed: {len(regr)} GB/s regression(s) exceed {t:.1f}%")
        sys.exit(1)
    if compile_fail_line:
        print(f"\n{compile_fail_line}")
        sys.exit(1)
    # The verdict line says when the compile half of the check didn't run.
    tail_note = f" (compile cost not checked: {compile_ungated})" if compile_ungated else ""
    if muted:
        print(f"\npassed: no GB/s regression beyond {t:.1f}% and each arm's own noise{tail_note}")
        print(f"note: {len(muted)} arm(s) moved more than {t:.1f}% within their own noise (listed "
              f"above), where a real regression would pass too")
    else:
        print(f"\npassed: no GB/s regression beyond {t:.1f}%{tail_note}")


def current_ref():
    """The branch name if on one, else the detached-HEAD commit sha: what to restore afterwards."""
    try:
        branch = subprocess.check_output(
            ["git", "-C", REPO, "symbolic-ref", "-q", "--short", "HEAD"], text=True).strip()
        if branch:
            return branch
    except subprocess.CalledProcessError:
        pass  # detached HEAD -> symbolic-ref exits non-zero; fall back to the sha
    return subprocess.check_output(["git", "-C", REPO, "rev-parse", "HEAD"], text=True).strip()


def experiment(args):
    """Build and snapshot two git refs (baseline, then variant) in the same build directory and
    compare them on GB/s with diff(). The two are independent builds with different code
    placement, so a small GB/s delta can be layout or frequency noise (the 10% default threshold
    sits above the pinned builds' worst-arm floor). Keep the machine quiesced and pinned; for a
    change in the noise band, read the deterministic ins/B column, or run the benchmark again in
    its human-readable mode and read its within-run `vs <baseline>` verdict. Refuses a dirty
    working tree (it checks out refs) and always restores the original ref."""
    if args.repeat < 1:
        sys.exit("--repeat must be at least 1")
    # Checked before measuring: a filtered snapshot can't be gated, and finding that out after ten
    # runs across two checkouts wastes tens of minutes.
    if os.environ.get("RAPIDPROTO_BENCH_ONLY"):
        sys.exit("RAPIDPROTO_BENCH_ONLY is set, and diff refuses snapshots of part of the suite\n"
                 "note: unset it")
    if args.threshold < 0:
        sys.exit("--threshold must be at least 0")
    if subprocess.check_output(["git", "-C", REPO, "status", "--porcelain"], text=True).strip():
        sys.exit("the working tree has changes or untracked files, and experiment checks out "
                 "other commits\nnote: commit or remove them, or stash them with 'git stash -u'")

    compile_cases, compile_skipped = compile_preflight(args.compile)

    original = current_ref()
    snapdir = os.path.join(REPO, "bench_snapshots")

    def resolve(ref):  # pin to a sha before any checkout: HEAD-relative refs (HEAD, HEAD^)
        try:  # would otherwise move with HEAD and compare a ref with itself
            return subprocess.check_output(
                ["git", "-C", REPO, "rev-parse", "--verify", "-q", f"{ref}^{{commit}}"], text=True).strip()
        except subprocess.CalledProcessError:
            sys.exit(f"'{ref}' is not a commit in this repository")

    baseline_sha = resolve(args.baseline)
    variant_sha = resolve(args.variant or "HEAD")

    def snapshot_ref(sha, ref, name):
        print(f"\n=== {name}: {ref} ({sha[:9]}) ===", file=sys.stderr)
        subprocess.check_call(["git", "-C", REPO, "checkout", "-q", sha])
        records, pv = build_and_run(args.build_dir, args.core, args.repeat)
        if not any(r.get("rec") == "arm" for r in records):
            sys.exit(f"the benchmarks at '{ref}' wrote no NDJSON arm records; that commit may be "
                     f"older than their NDJSON output")
        extra_header = {}
        if compile_cases is not None:
            # The checked-out ref's own generator and headers: rapidprotoc is rebuilt in this
            # build directory per ref, so the compile diff below measures the change's codegen
            # cost. Degrade rather than abort: a ref older than the current generated-code shape
            # (the per-decoder namespace roots, say) makes the invoking checkout's sweep refuse,
            # which mustn't throw away the bench run that just finished. diff_compile reports
            # the one-sided snapshot as "compile cost not checked" rather than failing.
            try:
                compile_records, extra_header = collect_compile(
                    args.build_dir, compile_cases, compile_skipped)
                records = records + compile_records
            except (SystemExit, subprocess.CalledProcessError, OSError) as e:
                print(f"warning: the compile-cost sweep failed at '{ref}', and that snapshot has "
                      f"throughput only: {e}", file=sys.stderr)
                extra_header = {}
        return write_snapshot(records, pv, args.build_dir, args.core,
                              os.path.join(snapdir, f"exp-{name}.ndjson"), extra_header)

    try:
        base_snap = snapshot_ref(baseline_sha, args.baseline, "baseline")
        var_snap = snapshot_ref(variant_sha, args.variant or "HEAD", "variant")
    finally:
        try:
            subprocess.check_call(["git", "-C", REPO, "checkout", "-q", original])
            print(f"restored {original}", file=sys.stderr)
        except subprocess.CalledProcessError:  # a stranded checkout warns, not a raw traceback
            print(f"warning: could not check out {original} again; run 'git checkout {original}'",
                  file=sys.stderr)

    print()
    # compile_requested: with --compile, records missing from both snapshots mean the sweep failed
    # at both refs (warned above), and diff says so in its verdict rather than reading it as an
    # opt-out.
    diff(argparse.Namespace(old=base_snap, new=var_snap, threshold=args.threshold,
                            compile_requested=args.compile))


# cli

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    r = sub.add_parser("run", help="build and run both programs, and write a snapshot")
    r.add_argument("--build-dir", metavar="<dir>", default=os.path.join(REPO, "build", "gcc-pb35"),
                   help="build and run in <dir> (default: build/gcc-pb35)")
    r.add_argument("--core", metavar="<n>", default="2",
                   help="run the programs under taskset on core <n>, or without taskset with "
                        "'none' (default: 2)")
    r.add_argument("--out", metavar="<file>", default=None,
                   help="write the snapshot to <file> "
                        "(default: bench_snapshots/<compiler>-<rev>.ndjson)")
    r.add_argument("--repeat", metavar="<n>", type=int, default=DEFAULT_REPEAT,
                   help=f"run each program <n> times and keep each arm's median run "
                        f"(default: {DEFAULT_REPEAT})")
    r.add_argument("--compile", action="store_true",
                   help="add the compile-cost sweep to the snapshot, which takes under two minutes")
    r.set_defaults(func=run)

    t = sub.add_parser("table", help="show one snapshot, or compare several")
    t.add_argument("snapshots", nargs="+", metavar="<snapshot>", help="a snapshot file")
    t.set_defaults(func=table)

    d = sub.add_parser("diff",
                       help="check a new snapshot against an old one, exit 1 on a regression")
    d.add_argument("old", metavar="<old>", help="the snapshot to compare against")
    d.add_argument("new", metavar="<new>", help="the snapshot to check")
    d.add_argument("--threshold", metavar="<percent>", type=float, default=10.0,
                   help="fail an arm whose GB/s drops by more than both <percent> and its own "
                        "noise (default: 10)")
    d.set_defaults(func=diff)

    e = sub.add_parser("experiment", help="make a snapshot of each of two commits and diff them")
    e.add_argument("baseline", metavar="<baseline>", help="the commit to compare against")
    e.add_argument("variant", metavar="<variant>", nargs="?", default=None,
                   help="the commit to check (default: HEAD)")
    e.add_argument("--build-dir", metavar="<dir>", default=os.path.join(REPO, "build", "gcc-pb35"),
                   help="build and run in <dir> (default: build/gcc-pb35)")
    e.add_argument("--core", metavar="<n>", default="2",
                   help="run the programs under taskset on core <n>, or without taskset with "
                        "'none' (default: 2)")
    e.add_argument("--repeat", metavar="<n>", type=int, default=DEFAULT_REPEAT,
                   help=f"run each program <n> times per commit and keep each arm's median run "
                        f"(default: {DEFAULT_REPEAT})")
    e.add_argument("--threshold", metavar="<percent>", type=float, default=10.0,
                   help="fail an arm whose GB/s drops by more than both <percent> and its own "
                        "noise (default: 10)")
    e.add_argument("--compile", action="store_true",
                   help="add the compile-cost sweep to both snapshots and check it, which takes "
                        "under two minutes per commit")
    e.set_defaults(func=experiment)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    try:
        main()
    except SystemExit as exc:
        # A refusal is raised as SystemExit(message); print it as an error. Integer exits (the
        # verdicts, argparse) pass through.
        if isinstance(exc.code, str):
            sys.exit(f"error: {exc.code}")
        raise
