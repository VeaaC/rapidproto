#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Distill ladder-data.json from the optimization-ladder campaign snapshots
(../optimizations.md). Needs bench_snapshots/ladder-R*.ndjson at the repo root, the local
(gitignored) timing runs of the article's nine builds -- so this reruns only with a new
campaign. The committed json is the source the charts render from (charts.py).

Output: ladder-data.json (next to this script)
  { "rungs": [names...], "titles": [...], "rows": [ {id, label, ratios[9], thresh} ... ] }
ratio = the arena decoder's throughput / protoc's, from the SAME snapshot; thresh = the
scenario's own protoc drift across all nine builds (max/min - 1), floored at 3%.
"""
import json
import glob
import os

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

ROWS = [  # (scenario, chart label lines) -- fixed article order
    ("Dataset", ["Dataset"]),
    ("google_message1", ["google_message1"]),
    ("scalar records (dispatch-bound)", ["scalar records"]),
    ("osm_blocks", ["osm_blocks"]),
    ("packed double(fixed)", ["packed double", "(fixed)"]),
    ("rv fx1 1M", ["rv fx1", "1-byte varints"]),
    ("rv mix13 1M", ["rv mix13", "1&#8211;3-byte varints"]),
]
RUNGS = [f"R{i}" for i in range(9)]
RUNG_TITLES = [
    "the baseline", "borrowed strings", "memory layout", "packed pre-sizing",
    "forced inlining", "fused tag reads", "SWAR varint kernels", "the one-byte peek hub",
    "field-order threading"]

snaps = {}
for f in glob.glob(os.path.join(ROOT, "bench_snapshots", "ladder-R*.ndjson")):
    name = f.split("ladder-")[1].split(".")[0]
    rows = {}
    for l in open(f):
        r = json.loads(l)
        if r.get("rec") == "arm":
            rows[(r["decoder"], r["scenario"], r["arm"])] = r["gb_s"]
    snaps[name] = rows

def series(dec, scen, gen_arm, ref_arm):
    ratios, refs = [], []
    for rg in RUNGS:
        g = snaps[rg].get((dec, scen, gen_arm))
        p = snaps[rg].get((dec, scen, ref_arm))
        if g is None or p is None:
            return None
        ratios.append(g / p)
        refs.append(p)
    drift = max(refs) / min(refs) - 1
    return {"ratios": [round(x, 4) for x in ratios],
            "thresh": round(max(drift, 0.03), 4)}

rows = []
for scen, label in ROWS:
    s = series("arena", scen, "arena-warm", "protoc")
    if s is None:
        print(f"MISSING: {scen}")
        continue
    rows.append({"id": scen, "label": label, **s})
out = {"rungs": RUNGS, "titles": RUNG_TITLES, "rows": rows}
json.dump(out, open(os.path.join(HERE, "ladder-data.json"), "w"), indent=1)
print(f"wrote ladder-data.json: {len(rows)} bars")
# quick sanity: biggest per-rung movers
for i in range(1, 9):
    best = max((r["ratios"][i] / r["ratios"][i - 1], r["id"]) for r in rows)
    print(f"{RUNGS[i]} {RUNG_TITLES[i]:24} biggest: {best[0]:.2f}x  {best[1]}")
