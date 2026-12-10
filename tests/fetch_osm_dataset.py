#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Fetch the OpenStreetMap extract that the OSM PBF benchmark scenarios read, and check its SHA-256.

    python3 tests/fetch_osm_dataset.py            # fetch into build/corpus/osm/ unless it's there
    python3 tests/fetch_osm_dataset.py --force    # fetch it again even if the hash matches

The file is Geofabrik's extract of Bremen from 2025-01-01. Their `-latest` extracts change daily,
while the January 1st snapshots of each year stay put, so anyone can fetch the same file and check
numbers measured on it.

The data is (c) OpenStreetMap contributors, ODbL 1.0 (see THIRD_PARTY_NOTICES.md). It is fetched
for local benchmarking only; git ignores it and the project doesn't distribute it.
"""

# A plain HTTPS file, so this doesn't share tests/fetch_corpus.py's sparse-checkout and stamp code.
import argparse
import hashlib
import sys
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
DEFAULT_DEST = REPO / "build" / "corpus" / "osm"

NAME = "bremen-250101.osm.pbf"
URL = f"https://download.geofabrik.de/europe/germany/{NAME}"
SHA256 = "f650fc00f0545501ec75e93f5919b13ce037a8e0b22aba97495a0f6ec1356bef"
SIZE = 20324876  # bytes; a cheap first-line check before hashing


def file_ok(path: Path) -> bool:
    if not path.is_file() or path.stat().st_size != SIZE:
        return False
    return hashlib.sha256(path.read_bytes()).hexdigest() == SHA256


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dest", metavar="<dir>", type=Path, default=DEFAULT_DEST,
                    help="fetch into <dir> (default: build/corpus/osm)")
    ap.add_argument("--force", action="store_true",
                    help="fetch the file again even if its hash matches")
    args = ap.parse_args()
    target = args.dest / NAME
    if args.dest.resolve() != DEFAULT_DEST.resolve():
        print(f"note: the C++ benchmark looks in <CORPUS_DIR>/osm, and CMake's CORPUS_DIR "
              f"defaults to {DEFAULT_DEST.parent}")

    if not args.force and file_ok(target):
        print(f"osm dataset up to date: {target}")
        return 0

    args.dest.mkdir(parents=True, exist_ok=True)
    tmp = target.with_suffix(".tmp")
    print(f"fetching {URL} ...")
    try:
        with urllib.request.urlopen(URL) as r, open(tmp, "wb") as f:
            while chunk := r.read(1 << 20):
                f.write(chunk)
    except OSError as exc:
        print(f"error: cannot fetch {URL}: {exc}", file=sys.stderr)
        tmp.unlink(missing_ok=True)
        return 1

    digest = hashlib.sha256(tmp.read_bytes()).hexdigest()
    if digest != SHA256:
        # Leave nothing plausible behind: a wrong-hash file must not be mistaken for the pin.
        tmp.unlink(missing_ok=True)
        print(f"error: {NAME} has the wrong SHA-256\n  got      {digest}\n  expected {SHA256}\n"
              "note: try again; if it fails twice, the file changed on Geofabrik's side",
              file=sys.stderr)
        return 1
    tmp.replace(target)
    print(f"fetched {target} ({SIZE} bytes, SHA-256 checked)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
