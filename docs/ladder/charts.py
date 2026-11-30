#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 Christian Vetter
"""Render ../optimizations.md's charts (ladder-step*.svg and ladder-total.svg, next to this
script) from the committed ladder-data.json (extract.py). One SVG per article step: each
benchmark's arena throughput relative to protoc's as a bar, the part the step changed colored --
gains blue, losses orange -- with the change printed above it. Changes within the scenario's own
measured protoc drift stay uncolored. ladder-total.svg sets the baseline build against the last."""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))

BASE, GAIN, LOSS = "#d9d8d5", "#2a78d6", "#eb6834"
INK, INK2, GRID, SURF = "#0b0b0b", "#52514e", "#e7e6e3", "#fcfcfb"

data = json.load(open(sys.argv[1] if len(sys.argv) > 1
                      else os.path.join(HERE, "ladder-data.json")))
ROWS = data["rows"]
HI = max(max(r["ratios"]) for r in ROWS) * 1.13
GROUP = 4  # the first four rows are whole messages, the rest single packed arrays


def times(v):
    return f"{v:.1f}&#215;" if v >= 1 else f"{v:.2g}&#215;"


def change(f):
    if f >= 2:
        return f"{f:.1f}&#215; as fast"
    return f"+{(f - 1) * 100:.0f}%" if f > 1 else f"&#8722;{(1 - f) * 100:.0f}%"


STEP_KEY = (f'<tspan fill="{GAIN}" font-weight="600">&#9632; gained</tspan>&#160;&#160;'
            f'<tspan fill="{LOSS}" font-weight="600">&#9632; lost</tspan>&#160;&#160;'
            f'Changes within a benchmark&#8217;s measurement noise stay grey.')


def render(prev_idx, idx, title, key, out):
    W, H, ML, MR, MT, MB = 760, 330, 46, 16, 66, 44
    ph = H - MT - MB

    def Y(v):
        return MT + ph - v / HI * ph
    n, ggap, gap = len(ROWS), 22, 14
    bw = (W - ML - MR - ggap - (n - 1) * gap - 2 * gap) / n
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" '
         f'font-family="system-ui,sans-serif">',
         f'<rect width="{W}" height="{H}" fill="{SURF}"/>',
         f'<style>.t{{font-size:15px;font-weight:600;fill:{INK}}}'
         f'.a{{font-size:11px;fill:{INK2}}}.v,.c{{font-size:11px;paint-order:stroke;'
         f'stroke:{SURF};stroke-width:4px}}.v{{fill:{INK}}}.c{{font-weight:600}}</style>',
         f'<text x="{ML}" y="24" class="t">{title}</text>',
         f'<text x="{ML}" y="42" class="a">Arena decoder throughput as a multiple of '
         f'protoc&#8217;s on the same input.</text>',
         f'<text x="{ML}" y="57" class="a">{key}</text>']
    for tick in range(1, int(HI) + 1):
        y = Y(tick)
        ref = tick == 1
        o.append(f'<line x1="{ML}" y1="{y:.1f}" x2="{W - MR}" y2="{y:.1f}" '
                 f'stroke="{INK2 if ref else GRID}" stroke-width="1"'
                 + (' stroke-dasharray="5 4"' if ref else '') + '/>')
        o.append(f'<text x="{ML - 6}" y="{y + 3.5:.1f}" class="a" text-anchor="end">'
                 f'{tick}&#215;</text>')
    x = ML + gap
    for i, r in enumerate(ROWS):
        if i == GROUP:
            x += ggap
        c = r["ratios"][idx]
        pv = c if prev_idx is None else r["ratios"][prev_idx]
        sig = abs(c / pv - 1) > r["thresh"]
        y0 = MT + ph
        lo = min(c, pv) if sig else c
        o.append(f'<rect x="{x:.1f}" y="{Y(lo):.1f}" width="{bw:.1f}" '
                 f'height="{y0 - Y(lo):.1f}" fill="{BASE}"/>')
        top = Y(lo)
        if sig:
            hi, col = max(c, pv), GAIN if c > pv else LOSS
            o.append(f'<rect x="{x:.1f}" y="{Y(hi):.1f}" width="{bw:.1f}" '
                     f'height="{Y(lo) - Y(hi):.1f}" fill="{col}"/>')
            top = Y(hi)
            o.append(f'<text x="{x + bw / 2:.1f}" y="{top - 20:.1f}" class="c" fill="{col}" '
                     f'text-anchor="middle">{change(c / pv)}</text>')
        o.append(f'<text x="{x + bw / 2:.1f}" y="{top - 6:.1f}" class="v" '
                 f'text-anchor="middle">{times(c)}</text>')
        for j, line in enumerate(r["label"]):
            o.append(f'<text x="{x + bw / 2:.1f}" y="{y0 + 16 + j * 13}" class="a" '
                     f'text-anchor="middle">{line}</text>')
        x += bw + gap
    o.append(f'<line x1="{ML}" y1="{MT + ph}" x2="{W - MR}" y2="{MT + ph}" '
             f'stroke="{INK2}" stroke-width="1"/>')
    o.append('</svg>')
    open(out, "w").write("\n".join(o))


# Article numbering: the memory-layout build (R2) has no section; steps renumber past it. Each
# step is drawn against the build just before it, so step 2 starts from R2.
ARTICLE = [0, 1, 3, 4, 5, 6, 7, 8]  # article step n -> campaign build index
render(None, 0, "The baseline build", "The dashed line is protoc&#8217;s throughput.",
       os.path.join(HERE, "ladder-step0.svg"))
for n in range(1, len(ARTICLE)):
    ri = ARTICLE[n]
    t = data["titles"][ri]
    render(ri - 1, ri, f"Step {n}: {t[0].upper()}{t[1:]}", STEP_KEY,
           os.path.join(HERE, f"ladder-step{n}.svg"))
render(0, 8, "The baseline build against the finished decoder",
       f'Grey: the baseline build. <tspan fill="{GAIN}" font-weight="600">&#9632; gained '
       f'over all eight builds</tspan>', os.path.join(HERE, "ladder-total.svg"))
print("wrote ladder-step0..7.svg, ladder-total.svg")
