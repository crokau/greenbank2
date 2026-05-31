#!/usr/bin/env python3
# scripts/depth_markout.py — maker markout BUCKETED BY FILL DEPTH (how far from
# the prevailing mid the fill happens). Answers: at what quoting depth is being a
# passive maker favorable vs toxic? Net edge of quoting at depth d and exiting at
# horizon Δ = markout_from_fill(Δ) (which already includes the d entry edge).
#
# ref mid = trailing SMA over N trades (lagged, excludes current trade).
# depth_bps = sgn*(ref - fill)/ref*1e4   (>0 = filled favorably away from mid)
# markout(Δ) = sgn*(future_px - fill)/fill*1e4   (+ = net favorable, post-fill)
#   sgn: sell-aggressor=+1 (we bought), buy-aggressor=-1 (we sold)

from __future__ import annotations
import csv, glob, gzip, sys
from pathlib import Path
import numpy as np

REPO = Path(__file__).resolve().parents[1]
RAW = REPO / "data" / "raw_xyz"
MARKETS = ["SILVER","CL","XYZ100","BRENTOIL","NVDA","MU","SP500","INTC","SNDK","CBRS"]
HOR = [1, 30, 60]                         # seconds
SMA_N = 200                               # trailing trades for ref mid
EDGES = [-1e9, 0, 1, 2, 4, 8, 16, 32, 1e9]  # depth buckets (bps)


def load(sym):
    ts, px, sg = [], [], []
    for p in sorted(glob.glob(str(RAW / f"hyperliquid_xyz_trades_*_{sym}.csv.gz"))):
        with gzip.open(p, "rt") as fh:
            r = csv.reader(fh); next(r, None)
            for row in r:
                if len(row) < 8: continue
                ts.append(int(row[2])); px.append(float(row[6]))
                sg.append(1.0 if row[5] == "sell" else -1.0)
    return np.asarray(ts, np.int64), np.asarray(px, np.float64), np.asarray(sg, np.float64)


def main():
    syms = sys.argv[1:] or MARKETS
    D, M = [], {h: [] for h in HOR}        # depth, markout-by-horizon (concatenated)
    for sym in syms:
        ts, px, sg = load(sym)
        n = len(px)
        if n < SMA_N + 10: continue
        # trailing SMA over previous SMA_N trades (lagged by 1)
        c = np.cumsum(np.insert(px, 0, 0.0))
        ref = np.full(n, np.nan)
        ref[SMA_N:] = (c[SMA_N:n] - c[0:n-SMA_N]) / SMA_N   # mean of px[i-SMA_N:i]
        depth = sg * (ref - px) / ref * 1e4
        for h in HOR:
            tgt = ts + h * 1_000_000
            j = np.searchsorted(ts, tgt, side="right") - 1
            ok = (j > np.arange(n)) & ~np.isnan(ref)
            mk = np.full(n, np.nan)
            mk[ok] = sg[ok] * (px[j[ok]] - px[ok]) / px[ok] * 1e4
            M[h].append(mk)
        D.append(depth)
    depth = np.concatenate(D)
    mk = {h: np.concatenate(M[h]) for h in HOR}
    print(f"maker markout (bps) by FILL DEPTH from mid — {len(syms)} xyz markets, "
          f"{len(depth):,} fills")
    print(f"{'depth bucket(bp)':>18} {'fills':>11} {'avg depth':>10} " + " ".join(f"mk@{h}s".rjust(9) for h in HOR))
    for a, b in zip(EDGES[:-1], EDGES[1:]):
        sel = (depth > a) & (depth <= b) & ~np.isnan(depth)
        if sel.sum() == 0: continue
        lbl = f"({a:g},{b:g}]" if a > -1e8 else f"<=0"
        if b >= 1e8: lbl = f">{a:g}"
        row = f"{lbl:>18} {int(sel.sum()):>11,} {np.nanmean(depth[sel]):>10.2f} "
        row += " ".join(f"{np.nanmean(mk[h][sel]):>9.2f}" for h in HOR)
        print(row)
    print("\n+ = net favorable for a maker quoting at that depth & exiting at Δ "
          "(entry edge already included). Subtract fees ~1.1bp round trip.")


if __name__ == "__main__":
    main()
