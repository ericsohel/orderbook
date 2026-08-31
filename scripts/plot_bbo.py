#!/usr/bin/env python3
"""Render a BBO time series from replay_bin --bbo into an SVG chart.

Dev tool only — Python is not a dependency of the project, and neither is
matplotlib: the SVG is written by hand so the chart a fresh clone regenerates
depends on nothing but the standard library.

Usage: plot_bbo.py bbo_AAPL.csv AAPL out.svg
"""
import csv
import sys


def main() -> None:
    if len(sys.argv) != 4:
        sys.exit(f"usage: {sys.argv[0]} BBO_CSV SYMBOL OUT_SVG")
    path, symbol, out_path = sys.argv[1], sys.argv[2], sys.argv[3]

    open_ns, close_ns = 9.5 * 3.6e12, 16 * 3.6e12  # regular session, ns since midnight
    rows = []
    with open(path, newline="") as f:
        for r in csv.DictReader(f):
            ts, bid, ask = int(r["ts_ns"]), int(r["bid"]), int(r["ask"])
            if bid == 0 or ask == 0:  # one-sided book: nothing to chart
                continue
            if open_ns <= ts <= close_ns:
                rows.append((ts, bid / 1e4, ask / 1e4))
    if len(rows) < 2:
        sys.exit("not enough two-sided rows in the regular session")

    # Downsample to ~2000 points: last observation per equal-width time bin.
    bins = 2000
    span = rows[-1][0] - rows[0][0]
    kept, last_bin = [], -1
    for ts, bid, ask in rows:
        b = int((ts - rows[0][0]) * (bins - 1) / span)
        if b == last_bin:
            kept[-1] = (ts, bid, ask)
        else:
            kept.append((ts, bid, ask))
            last_bin = b

    w, h, ml, mr, mt, mb = 900, 320, 56, 14, 26, 34
    lo = min(min(b, a) for _, b, a in kept)
    hi = max(max(b, a) for _, b, a in kept)
    pad = (hi - lo) * 0.06 or 0.01
    lo, hi = lo - pad, hi + pad
    t0, t1 = kept[0][0], kept[-1][0]

    def x(ts: int) -> float:
        return ml + (ts - t0) * (w - ml - mr) / (t1 - t0)

    def y(px: float) -> float:
        return mt + (hi - px) * (h - mt - mb) / (hi - lo)

    def path(idx: int) -> str:
        pts = [f"{x(r[0]):.1f},{y(r[idx]):.1f}" for r in kept]
        return "M" + " L".join(pts)

    svg = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" '
        f'viewBox="0 0 {w} {h}" font-family="ui-monospace,Menlo,monospace" font-size="11">',
        f'<text x="{ml}" y="15" fill="#888">{symbol} inside quote — 2019-12-30, '
        f"regular session ({len(rows):,} quote changes)</text>",
    ]
    for frac in (0.0, 0.25, 0.5, 0.75, 1.0):
        py = lo + (hi - lo) * frac
        yy = y(py)
        svg.append(f'<line x1="{ml}" y1="{yy:.1f}" x2="{w - mr}" y2="{yy:.1f}" '
                   'stroke="#888" stroke-opacity="0.25" stroke-width="0.5"/>')
        svg.append(f'<text x="{ml - 6}" y="{yy + 4:.1f}" text-anchor="end" fill="#888">{py:.2f}</text>')
    for hour in range(10, 17):
        ts = hour * 3.6e12
        if not t0 <= ts <= t1:
            continue
        svg.append(f'<line x1="{x(ts):.1f}" y1="{mt}" x2="{x(ts):.1f}" y2="{h - mb}" '
                   'stroke="#888" stroke-opacity="0.25" stroke-width="0.5"/>')
        svg.append(f'<text x="{x(ts):.1f}" y="{h - mb + 16}" text-anchor="middle" '
                   f'fill="#888">{hour:02d}:00</text>')
    svg.append(f'<path d="{path(2)}" fill="none" stroke="#d62728" stroke-width="1"/>')
    svg.append(f'<path d="{path(1)}" fill="none" stroke="#1f77b4" stroke-width="1"/>')
    svg.append(f'<text x="{w - mr}" y="15" text-anchor="end">'
               '<tspan fill="#1f77b4">bid</tspan> <tspan fill="#888">·</tspan> '
               '<tspan fill="#d62728">ask</tspan></text>')
    svg.append("</svg>")

    with open(out_path, "w") as f:
        f.write("\n".join(svg) + "\n")
    print(f"wrote {out_path}: {len(kept)} points from {len(rows)} session rows")


if __name__ == "__main__":
    main()
