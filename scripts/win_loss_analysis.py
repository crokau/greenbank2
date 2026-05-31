#!/usr/bin/env python3
# What separates winning vs losing (market,day) cells for the cool90s config?
# Joins per-(market,day) PnL from xyz_daily_breakdown.csv with that day's price
# behavior from the trade tape: net directional move, total path (variation),
# efficiency ratio (|net|/path -> trend vs chop), realized vol, range, #trades.
import csv, gzip, math
from pathlib import Path
import numpy as np
REPO = Path(__file__).resolve().parents[1]
RAW = REPO / "data" / "raw_xyz"

cells = {}
with open(REPO/"results"/"xyz_daily_breakdown.csv") as fh:
    r = csv.DictReader(fh)
    for row in r:
        cells[(row["date"], row["market"])] = (float(row["volume_usd"]), float(row["pnl_usd"]))

def stats(date, mkt):
    p = RAW / f"hyperliquid_xyz_trades_{date}_{mkt}.csv.gz"
    if not p.exists(): return None
    px = []
    with gzip.open(p, "rt") as fh:
        r = csv.reader(fh); next(r, None)
        for row in r:
            if len(row) >= 8: px.append(float(row[6]))
    if len(px) < 20: return None
    px = np.array(px)
    lr = np.diff(np.log(px))
    net = abs(math.log(px[-1]/px[0])) * 1e4              # |net move| bps
    path = np.sum(np.abs(lr)) * 1e4                       # total variation bps
    eff = net / path if path > 0 else 0                   # efficiency ratio (trend vs chop)
    vol = np.std(lr) * 1e4                                # per-trade vol bps
    rng = (px.max() - px.min()) / px[0] * 1e4             # day range bps
    return dict(net=net, path=path, eff=eff, vol=vol, rng=rng, n=len(px))

W, L = [], []      # winning / losing cell stats
for (date, mkt), (vol, pnl) in cells.items():
    if vol <= 0: continue
    s = stats(date, mkt)
    if not s: continue
    s["pnl"] = pnl; s["bpv"] = 1e4*pnl/vol
    (W if pnl > 0 else L).append(s)

def avg(rows, k): return np.mean([r[k] for r in rows]) if rows else float("nan")
print(f"winning cells: {len(W)}   losing cells: {len(L)}")
print(f"{'metric':28}{'WIN avg':>12}{'LOSE avg':>12}")
for k, lbl in [("net","|net move| bps"),("path","path/variation bps"),
               ("eff","efficiency |net|/path"),("vol","per-trade vol bps"),
               ("rng","day range bps"),("n","# trades")]:
    print(f"{lbl:28}{avg(W,k):>12.2f}{avg(L,k):>12.2f}")

# correlation of pnl-bp/vol with each metric across all cells
allc = W + L
import numpy as np
y = np.array([c["bpv"] for c in allc])
print(f"\ncorr( bp/vol , metric ) across {len(allc)} cells:")
for k in ["net","path","eff","vol","rng","n"]:
    x = np.array([c[k] for c in allc])
    cr = np.corrcoef(x, y)[0,1]
    print(f"  {k:6} {cr:+.3f}")
