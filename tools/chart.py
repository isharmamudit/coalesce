#!/usr/bin/env python3
"""Draw docs/bench.svg from docs/bench.json. No dependencies."""
import json
import math
import os

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BG, CARD, GRID, HAIR = "#1C1C1E", "#2C2C2E", "#48484A", "#3A3A3C"
TEXT, MUTED = "#F5F5F7", "#98989D"
SYSTEM, MINE = "#8E8E93", "#0A84FF"
FONT = "-apple-system, BlinkMacSystemFont, 'SF Pro Text', system-ui, sans-serif"

W = 900
ROW = 30
LABEL = 118
PAD = 22


def esc(t):
    return t.replace("&", "&amp;").replace("<", "&lt;")


def main():
    data = json.load(open(os.path.join(ROOT, "docs", "bench.json")))
    rows = data["results"]
    n = len(rows)
    panel_h = 58 + n * ROW + 34
    H = PAD + panel_h * 2 + 24 + 40
    out = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
           f'font-family="{FONT}" font-size="12">',
           f'<rect width="{W}" height="{H}" rx="16" fill="{BG}"/>']

    # ---- panel 1: own cost, log scale
    top = PAD
    x0, x1 = PAD + LABEL, W - PAD - 56
    lo, hi = 1.0, 2000.0
    sx = lambda v: x0 + (math.log10(max(v, lo)) - math.log10(lo)) / (math.log10(hi) - math.log10(lo)) * (x1 - x0)
    out.append(f'<text x="{PAD}" y="{top + 18}" fill="{TEXT}" font-size="15" font-weight="600">'
               f'Each allocator\'s own cost per operation</text>')
    out.append(f'<text x="{PAD}" y="{top + 38}" fill="{MUTED}">nanoseconds, after subtracting the '
               f'benchmark harness; log scale. Shorter is faster.</text>')
    gy0, gy1 = top + 52, top + 52 + n * ROW
    for v in (1, 10, 100, 1000):
        x = sx(v)
        out.append(f'<line x1="{x:.1f}" y1="{gy0}" x2="{x:.1f}" y2="{gy1}" stroke="{HAIR}"/>')
        out.append(f'<text x="{x:.1f}" y="{gy1 + 16}" fill="{MUTED}" font-size="10" text-anchor="middle">{v:g}</text>')
    for i, r in enumerate(rows):
        y = gy0 + i * ROW
        own_s = max(0.0, r["system"] - r["harness"])
        own_c = max(0.0, r["coalesce"] - r["harness"])
        out.append(f'<text x="{PAD}" y="{y + 19}" fill="{TEXT}">{esc(r["workload"])}</text>')
        for k, (v, colour) in enumerate(((own_s, SYSTEM), (own_c, MINE))):
            by = y + 5 + k * 11
            w = max(2.0, sx(v) - x0)
            out.append(f'<rect x="{x0}" y="{by}" width="{w:.1f}" height="9" rx="2" fill="{colour}"/>')
            label = "< 1" if v < 1 else f"{v:.0f}" if v >= 10 else f"{v:.1f}"
            out.append(f'<text x="{x0 + w + 6:.1f}" y="{by + 8}" fill="{MUTED}" font-size="10">{esc(label)}</text>')

    # ---- panel 2: footprint relative to what was asked for
    top = PAD + panel_h + 12
    lo2, hi2 = 0.0, 3.0
    sx2 = lambda v: x0 + (min(v, hi2) - lo2) / (hi2 - lo2) * (x1 - x0)
    out.append(f'<text x="{PAD}" y="{top + 18}" fill="{TEXT}" font-size="15" font-weight="600">'
               f'Peak resident memory, relative to the peak asked for</text>')
    out.append(f'<text x="{PAD}" y="{top + 38}" fill="{MUTED}">1.0 would be perfect packing '
               f'with no overhead at all. Shorter is leaner.</text>')
    gy0, gy1 = top + 52, top + 52 + n * ROW
    for v in (0, 1, 2, 3):
        x = sx2(v)
        out.append(f'<line x1="{x:.1f}" y1="{gy0}" x2="{x:.1f}" y2="{gy1}" '
                   f'stroke="{GRID if v == 1 else HAIR}"/>')
        out.append(f'<text x="{x:.1f}" y="{gy1 + 16}" fill="{MUTED}" font-size="10" text-anchor="middle">{v}&#215;</text>')
    for i, r in enumerate(rows):
        y = gy0 + i * ROW
        asked = r["requested_peak"]
        mib = asked / (1 << 20)
        out.append(f'<text x="{PAD}" y="{y + 14}" fill="{TEXT}">{esc(r["workload"])}</text>')
        out.append(f'<text x="{PAD}" y="{y + 26}" fill="{MUTED}" font-size="10">asked {mib:.1f} MiB</text>')
        for k, (key, colour) in enumerate((("system_rss", SYSTEM), ("coalesce_rss", MINE))):
            v = r[key] / asked if asked else 0
            by = y + 5 + k * 11
            w = max(2.0, sx2(v) - x0)
            out.append(f'<rect x="{x0}" y="{by}" width="{w:.1f}" height="9" rx="2" fill="{colour}"/>')
            out.append(f'<text x="{x0 + w + 6:.1f}" y="{by + 8}" fill="{MUTED}" font-size="10">{v:.2f}&#215;</text>')

    # ---- legend and provenance
    ly = H - 26
    m = data.get("machine", {})
    out.append(f'<rect x="{PAD}" y="{ly - 9}" width="10" height="10" rx="2" fill="{SYSTEM}"/>')
    out.append(f'<text x="{PAD + 16}" y="{ly}" fill="{MUTED}">glibc malloc</text>')
    out.append(f'<rect x="{PAD + 110}" y="{ly - 9}" width="10" height="10" rx="2" fill="{MINE}"/>')
    out.append(f'<text x="{PAD + 126}" y="{ly}" fill="{MUTED}">coalesce</text>')
    prov = f'{m.get("os", "")}, {m.get("cpu", "")}; CPU time, median of {data.get("repeats", "?")}'
    out.append(f'<text x="{W - PAD}" y="{ly}" fill="{MUTED}" font-size="11" text-anchor="end">{esc(prov)}</text>')
    out.append("</svg>")

    path = os.path.join(ROOT, "docs", "bench.svg")
    with open(path, "w") as f:
        f.write("".join(out))
    print(f"docs/bench.svg  {W}x{H}")


if __name__ == "__main__":
    main()
