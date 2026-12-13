#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Fetch the third-party schemas and sources that the tests and benchmarks use.

    python3 tests/fetch_corpus.py                 # fetch every source that's missing or out of date
    python3 tests/fetch_corpus.py --list          # describe the sources, without the network
    python3 tests/fetch_corpus.py --only protobuf --only googleapis
    python3 tests/fetch_corpus.py --force         # fetch again even if up to date
    python3 tests/fetch_corpus.py --dest <dir>    # fetch into <dir>, not build/corpus

Each source is a sparse git checkout of the paths --list shows, about 100 MB in all, at a pinned
ref and the commit it resolved to when it was pinned. If the ref now resolves to another commit,
the fetch fails instead of changing what the tests run against. Once everything is there, a run
fetches nothing and needs no network. Git ignores the fetched files, and the project distributes
none of them.
"""

# Why the corpus exists and how to bump a pin: CONTRIBUTING.md, "The fetched corpus".

from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
DEFAULT_DEST = REPO / "build" / "corpus"


@dataclass(frozen=True)
class Source:
    """One pinned upstream checkout.

    `ref` is what we ask the server for (a tag, or a SHA when upstream has no tag worth
    pinning). `sha` is that ref resolved when it was pinned, so a moved tag shows as a mismatch
    rather than changing the corpus.

    `patterns` are git sparse-checkout patterns in non-cone mode, because cone mode matches only
    whole directories and these need file globs (`*.proto`, single named files) to keep out
    protobuf's C++ source tree. Git documents non-cone mode as deprecated.

    `include_root` is the path, relative to the checkout, to put on rapidprotoc's `-I` line:
    the directory an `import "..."` in these schemas resolves against.
    """

    name: str
    repo: str
    ref: str
    sha: str
    patterns: list[str]
    include_root: str
    license: str
    why: str
    probe: str  # must exist after a good fetch; its absence means the patterns went stale
    # True for sources with no .proto files (benchmark baselines that ride the corpus fetcher):
    # they add nothing to the sweep, so their absence doesn't make the corpus incomplete.
    protoless: bool = False


SOURCES: list[Source] = [
    Source(
        name="protobuf",
        repo="https://github.com/protocolbuffers/protobuf",
        ref="v35.1",
        sha="35cd01f9fe9afbeea38cc7b979a3b6bfcde82c03",
        patterns=[
            # The conformance suite's message schemas: every feature the format has, one per
            # syntax level. Its editions schemas are the upstream ones the editions support is
            # tested against; otherwise only our own test schemas cover it. There is no
            # editions-2024 conformance schema at this pin.
            "/conformance/conformance.proto",
            "/conformance/test_protos/*.proto",
            "/src/google/protobuf/test_messages_proto2.proto",
            "/src/google/protobuf/test_messages_proto3.proto",
            # The two schemas real tooling consumes.
            "/src/google/protobuf/descriptor.proto",
            "/src/google/protobuf/compiler/plugin.proto",
            # The upb C runtime with its pre-generated bootstrap (upb/reflection/cmake/) and the
            # utf8_range dependency: the arena benchmark's upb baseline compiles them at the
            # same pin as the schemas above, so runtime and schemas move together on a bump.
            # Nothing here is linked into the library or its output. The negation keeps upb's
            # test .proto files out: the sweep expects every fetched .proto to parse, and these
            # import files that resolve only in upstream's own build.
            "/upb/**",
            "!/upb/**/*.proto",
            "/third_party/utf8_range/*.c",
            "/third_party/utf8_range/*.h",
        ],
        # Imports resolve against src/ (`google/protobuf/descriptor.proto`). The conformance
        # schemas import nothing, and test_messages_proto3.proto's seven well-known-type imports
        # resolve from the embedded well-known types (the resolver searches the include paths
        # first, then falls back to them), so upstream's copies aren't fetched.
        include_root="src",
        license="BSD-3-Clause",
        why=(
            "The conformance test schemas, descriptor.proto and plugin.proto, all maintained by "
            "the people who define the format. The unittest*.proto files are left out because "
            "they import a large closure, and some of them are meant to fail compilation, which "
            "the corpus sweep would count as failures. The upb C sources and "
            "third_party/utf8_range come along for the arena program's upb arm, which is "
            "built from this pin."
        ),
        probe="src/google/protobuf/descriptor.proto",
    ),
    Source(
        name="protobuf-benchmarks",
        repo="https://github.com/protocolbuffers/protobuf",
        ref="v21.12",
        sha="f0dc78d7e6e331b8c6bb2d5283e06aa26883ca7c",
        patterns=["/benchmarks/*.proto", "/benchmarks/datasets/**"],
        include_root="benchmarks",
        license="BSD-3-Clause",
        why=(
            "Protobuf's cross-language benchmark suite, benchmarks.proto and the "
            "google_message1 and google_message2 datasets. They are anonymized message shapes "
            "from Google production and the basis of protobuf's own published figures, so "
            "anyone can check numbers measured on them. Pinned to v21.12 because later "
            "releases dropped benchmarks.proto and its datasets. The google_message3 and "
            "google_message4 schemas come along for parse coverage; their datasets aren't in "
            "the repository at this tag."
        ),
        probe="benchmarks/benchmarks.proto",
    ),
    Source(
        name="googleapis",
        repo="https://github.com/googleapis/googleapis",
        ref="09bc253ea6b336c1a214487684f4eb303bd7fc62",
        sha="09bc253ea6b336c1a214487684f4eb303bd7fc62",
        patterns=["/google/**/*.proto"],
        include_root=".",
        license="Apache-2.0",
        why=(
            "Thousands of production schemas with heavy custom options, deep import graphs and "
            "every naming shape in use, where parser gaps show up. Pinned to a commit because "
            "upstream publishes no release tags."
        ),
        probe="google/rpc/status.proto",
    ),
    Source(
        name="libosmium",
        repo="https://github.com/osmcode/libosmium",
        ref="v2.23.1",
        sha="97dccf105391d410701ae8bd52170dc0ee041373",
        patterns=["/include/**"],
        include_root="include",
        license="BSL-1.0",
        why=(
            "The usual C++ library for OSM data. The libosmium arm of the OSM PBF scenarios "
            "(tests/bench_arm_osm.cpp) reads the dataset with it, built from this pin. "
            "Header-only, with no .proto files for the corpus sweep. Its PBF "
            "reader needs protozero (below) and zlib."
        ),
        probe="include/osmium/io/pbf_input.hpp",
        protoless=True,
    ),
    Source(
        name="protozero",
        repo="https://github.com/mapbox/protozero",
        ref="v1.8.2",
        sha="af2f6e274e0a873a00e34d8c9ab99fca76898047",
        patterns=["/include/**"],
        include_root="include",
        license="BSD-2-Clause",
        why=(
            "libosmium's Protobuf layer. Whenever it's fetched, both benchmark programs' "
            "protozero arms use this copy instead of a system install, so every use gets one "
            "recorded version. Header-only, without .proto files."
        ),
        probe="include/protozero/pbf_reader.hpp",
        protoless=True,
    ),
]


def run(args: list[str], cwd: Path | None = None) -> None:
    """Run a git command, turning a failure into a message rather than a traceback; git has
    already printed the reason to stderr."""
    try:
        subprocess.run(args, cwd=cwd, check=True, stdout=subprocess.DEVNULL)
    except subprocess.CalledProcessError as exc:
        # A corpus fetched earlier stays as it was: fetch() stages into <name>.partial and swaps
        # it in only on success.
        raise SystemExit(
            f"git failed (exit {exc.returncode}): {' '.join(args)}\n"
            f"note: fix what git reports above and run this again; a corpus fetched before stays "
            f"as it was"
        ) from exc


def capture(args: list[str], cwd: Path | None = None) -> str:
    """`run`, but for a command whose stdout is the answer. Same failure contract."""
    try:
        return subprocess.run(
            args, cwd=cwd, check=True, capture_output=True, text=True
        ).stdout.strip()
    except subprocess.CalledProcessError as exc:
        raise SystemExit(
            f"git failed (exit {exc.returncode}): {' '.join(args)}\n{(exc.stderr or '').strip()}"
        ) from exc


def stamp_path(dest: Path, source: Source) -> Path:
    return dest / ".stamps" / f"{source.name}.json"


def stale_reason(dest: Path, source: Source) -> str:
    """Words for why is_current() said no. A checkout at the wrong pin and one at the right pin
    fetched with older patterns need different advice, so callers name the cause per source."""
    stamp = stamp_path(dest, source)
    if not stamp.is_file() or not (dest / source.name / source.probe).is_file():
        return "not fetched"
    try:
        recorded = json.loads(stamp.read_text())
    except (OSError, json.JSONDecodeError):
        return "stamp unreadable"
    if recorded.get("ref") != source.ref or recorded.get("sha") != source.sha:
        return "not at the pinned commit"
    if recorded.get("patterns") != source.patterns:
        return "fetched with older sparse patterns"
    return "checkout disagrees with its stamp"


def is_current(dest: Path, source: Source) -> bool:
    """True when this source is already checked out at the pinned commit.

    The stamp alone isn't trusted: it records what we meant to fetch, and a checkout that was
    interrupted, truncated or left behind by a failed pin bump can disagree with it while
    looking plausible. `git rev-parse HEAD` in the checkout decides.
    """
    work = dest / source.name
    stamp = stamp_path(dest, source)
    if not stamp.is_file() or not (work / source.probe).is_file():
        return False
    try:
        recorded = json.loads(stamp.read_text())
    except (OSError, json.JSONDecodeError):
        return False
    if recorded.get("ref") != source.ref or recorded.get("sha") != source.sha:
        return False
    # The patterns are part of what "fetched" means: widening them (the upb sources joining the
    # protobuf entry, say) must refetch, or every existing corpus would lack the new paths while
    # reporting up to date. Old stamps carry no patterns and read as stale.
    if recorded.get("patterns") != source.patterns:
        return False
    try:
        head = subprocess.run(
            ["git", "rev-parse", "HEAD"], cwd=work, check=True, capture_output=True, text=True
        ).stdout.strip()
    except (subprocess.CalledProcessError, OSError):
        return False  # not a usable checkout, whatever the stamp says
    return head == source.sha


def fetched_sources(dest: Path) -> "tuple[list[Source], list[str], list[str]]":
    """Split SOURCES into (present-and-at-their-pin, stale, absent) under `dest`.

    The one answer to which corpus sources are usable: corpus_gate and corpus_compile call it,
    and compile_bench asks is_current per source. Stale and absent stay apart because they mean
    opposite things: nothing fetched is a legitimate skip, a checkout at the wrong commit is an
    error.
    """
    present, stale, absent = [], [], []
    for source in SOURCES:
        if is_current(dest, source):
            present.append(source)
        elif (dest / source.name).is_dir():
            stale.append(source.name)
        else:
            absent.append(source.name)
    return present, stale, absent


def include_root_for(dest: Path, proto: Path) -> Path:
    """The -I root a corpus file is generated with, decided in one place.

    The source's declared include_root (protobuf's schemas import relative to `src`, the
    benchmarks' to `benchmarks`), or the source's checkout root for files outside it (protobuf
    keeps its editions and conformance schemas beside `src`, and those import relative to the
    checkout).
    """
    rel = proto.relative_to(dest)
    source_dir = dest / rel.parts[0]
    declared_rel = next((s.include_root for s in SOURCES if s.name == rel.parts[0]), ".")
    declared = source_dir / declared_rel
    # Resolved only inside the containment test, where it makes symlinks safe; the returned path
    # stays unresolved, because callers call `proto.relative_to(root)` on unresolved paths, which
    # a resolved root breaks when build/ is a symlink.
    inside = declared.resolve() in proto.resolve().parents
    return declared if inside else source_dir




def is_ours(path: Path) -> bool:
    """Whether `path` looks like a checkout this script created (and may therefore delete)."""
    return (path / ".git").exists()


def checkout(work: Path, source: Source) -> None:
    """Populate the (empty) staging directory `work` with `source` at its pinned commit.

    Fetch, then checkout, because `git clone --branch` can't take a pinned SHA. The sparse
    patterns are set before the checkout, so unwanted blobs are never written. Returns only once
    the commit and the probe both check out, so a caller that swaps this in can't publish a wrong
    or truncated tree.
    """
    run(["git", "init", "-q"], cwd=work)
    run(["git", "remote", "add", "origin", source.repo], cwd=work)
    run(["git", "sparse-checkout", "set", "--no-cone", *source.patterns], cwd=work)
    run(
        ["git", "fetch", "-q", "--depth", "1", "--filter=blob:none", "origin", source.ref],
        cwd=work,
    )
    run(["git", "checkout", "-q", "FETCH_HEAD"], cwd=work)

    resolved = capture(["git", "rev-parse", "HEAD"], cwd=work)
    # `sha` pins the commit. For an annotated tag, `git ls-remote --tags` also lists the tag
    # object's own sha, which won't match.
    if resolved != source.sha:
        raise SystemExit(
            f"{source.name}: '{source.ref}' resolved to {resolved}, but its pinned sha is "
            f"{source.sha}\nnote: if {resolved} is the commit you want, make it the sha of the "
            f"'{source.name}' entry in tests/fetch_corpus.py"
        )
    if not (work / source.probe).is_file():
        raise SystemExit(
            f"{source.name}: the fetched tree has no {source.probe}; the sparse-checkout "
            f"patterns no longer match upstream's layout"
        )


def fetch(dest: Path, source: Source) -> None:
    """Fetch one source at its pinned ref and publish it as `dest/<name>`.

    Staged in a sibling `<name>.partial` and swapped in only once the commit and the probe both
    check out. `git checkout` isn't atomic over the working tree (an interrupt or a full disk
    leaves a partial tree), so building in place could give a truncated corpus a valid-looking
    stamp. A failed refetch (bad pin, no network) also leaves the previous corpus untouched.
    """
    final = dest / source.name
    work = dest / f"{source.name}.partial"
    if final.exists() and not is_ours(final):
        raise SystemExit(
            f"{final} exists and isn't a checkout this script made\n"
            f"note: move it aside, or pass another --dest"
        )
    for stale in (work, dest / f"{source.name}.old"):
        if stale.exists():
            shutil.rmtree(stale)
    work.mkdir(parents=True)

    try:
        checkout(work, source)
    except BaseException:  # including SystemExit / KeyboardInterrupt
        # Don't strand the staging tree: for googleapis it's about 100 MB, which nothing else
        # removes until the next run.
        shutil.rmtree(work, ignore_errors=True)
        raise

    # Drop the old stamp before the swap: if the process dies mid-swap, the next run sees "not
    # current" and refetches rather than inheriting a stamp that outlived its tree.
    stamp = stamp_path(dest, source)
    stamp.unlink(missing_ok=True)
    if final.exists():
        final.rename(dest / f"{source.name}.old")
    work.rename(final)
    shutil.rmtree(dest / f"{source.name}.old", ignore_errors=True)

    stamp.parent.mkdir(parents=True, exist_ok=True)
    stamp.write_text(json.dumps(
        {"ref": source.ref, "sha": source.sha, "patterns": source.patterns}, indent=2) + "\n")


def count_protos(root: Path) -> int:
    return sum(1 for _ in root.rglob("*.proto"))


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "--dest",
        metavar="<dir>",
        type=Path,
        default=DEFAULT_DEST,
        help="fetch into <dir> (default: build/corpus)",
    )
    parser.add_argument(
        "--only", action="append", default=[], metavar="<name>",
        help="fetch only the source <name> (repeatable)"
    )
    parser.add_argument("--force", action="store_true",
                        help="fetch again even if a source is up to date")
    parser.add_argument("--list", action="store_true",
                        help="describe the sources and exit, without the network")
    args = parser.parse_args()

    selected = SOURCES
    if args.only:
        known = {s.name for s in SOURCES}
        unknown = sorted(set(args.only) - known)
        if unknown:
            parser.error(f"unknown source(s): {', '.join(unknown)} (known: {', '.join(sorted(known))})")
        selected = [s for s in SOURCES if s.name in args.only]

    if args.list:
        for source in selected:
            print(f"{source.name}  {source.repo}@{source.ref}  [{source.license}]")
            print(f"    include root : <dest>/{source.name}/{source.include_root}")
            print(f"    paths        : {' '.join(source.patterns)}")
            print(f"    why          : {source.why}")
            print()
        return 0

    if not shutil.which("git"):
        raise SystemExit("git is required to fetch the corpus")

    if args.dest.resolve() != DEFAULT_DEST.resolve():
        print("note: the C++ benchmark programs read the corpus from CMake's CORPUS_DIR and the "
              "Rust benchmark from RAPIDPROTO_FETCHED_CORPUS; the tests and compile_bench.py look "
              "in build/corpus")

    args.dest.mkdir(parents=True, exist_ok=True)
    for source in selected:
        if not args.force and is_current(args.dest, source):
            print(f"{source.name}: up to date ({source.ref})", flush=True)
            continue
        print(f"{source.name}: fetching {source.repo}@{source.ref} ...", flush=True)
        fetch(args.dest, source)
        print(f"{source.name}: {count_protos(args.dest / source.name)} .proto files")

    print(f"corpus ready at {args.dest}")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except SystemExit as exc:
        # A refusal is raised as SystemExit(message); print it as an error. Integer exits
        # (argparse) pass through.
        if isinstance(exc.code, str):
            sys.exit(f"error: {exc.code}")
        raise
