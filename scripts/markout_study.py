#!/usr/bin/env python3
# scripts/markout_study.py — measure the ADVERSE-SELECTION / markout of being a
# passive maker on the xyz trade tape, independent of any strategy or fill model.
#
# For every public trade we treat ourselves as the resting maker on the side the
# aggressor took (sell-aggressor hit our bid -> we bought; buy-aggressor lifted
# our ask -> we sold). We then look at the price Δ seconds later and compute our
# per-unit markout (signed so + = price moved IN OUR FAVOR after the fill):
#     bought (sell aggressor): markout = future_px - fill_px
#     sold   (buy  aggressor): markout = fill_px  - future_px
# In bps of price. Averaged over fills this is the realized edge of a maker who
# captures ZERO spread. The half-spread you must quote to break even at holding
# horizon Δ is -markout(Δ). If markout RECOVERS toward 0 at longer Δ, there is
# reversion to harvest ("sell just above buy"); if it stays/gets more negative,
# the flow is pure continuation (toxic) and entry-timing alone can't save it.
#
# Reads harvested CSVs in data/raw_xyz (hyperliquid_xyz_trades_<DATE>_<SYM>.csv.gz).

from __future__ import annotations
import csv, glob, gzip, sys
from pathlib import Path
import numpy as np

REPO = Path(__file__).resolve().parents[1]
RAW = REPO / "data" / "raw_xyz"
HORIZONS_S = [1, 5, 30, 60, 300, 900]
MARKETS = ["SILVER", "CL", "XYZ100", "BRENTOIL", "NVDA", "MU", "SP500", "INTC", "SNDK", "CBRS"]


def load_market(sym: str):
    ts, px, sgn = [], [], []
    for p in sorted(glob.glob(str(RAW / f"hyperliquid_xyz_trades_*_{sym}.csv.gz"))):
        with gzip.open(p, "rt") as fh:
            r = csv.reader(fh); next(r, None)
            for row in r:
                if len(row) < 8:
                    continue
                # timestamp(us), side(buy/sell), price
                ts.append(int(row[2])); px.append(float(row[6]))
                # we are the maker OPPOSITE the aggressor:
                #   side=sell (hit bid) -> we BOUGHT  -> sign +1
                #   side=buy  (lift ask)-> we SOLD    -> sign -1
                sgn.append(1.0 if row[5] == "sell" else -1.0)
    return (np.asarray(ts, dtype=np.int64),
            np.asarray(px, dtype=np.float64),
            np.asarray(sgn, dtype=np.float64))


def markout(sym: str):
    ts, px, sgn = load_market(sym)
    n = len(ts)
    if n < 100:
        return None
    out = {"n": n}
    for h in HORIZONS_S:
        tgt = ts + h * 1_000_000           # +Δ in microseconds
        j = np.searchsorted(ts, tgt, side="right") - 1   # last trade <= t+Δ
        valid = j > np.arange(n)            # future index must advance
        jj = j[valid]
        fut = px[jj]
        fill = px[valid]
        s = sgn[valid]
        mk_bps = 1e4 * s * (fut - fill) / fill
        out[h] = float(np.mean(mk_bps))
    return out


def main():
    syms = sys.argv[1:] or MARKETS
    print(f"{'market':9} {'fills':>9} " + " ".join(f"{h}s".rjust(9) for h in HORIZONS_S)
          + "   (maker markout, bps; +=favorable)")
    agg = {h: [] for h in HORIZONS_S}
    for sym in syms:
        r = markout(sym)
        if not r:
            print(f"{sym:9} (insufficient data)"); continue
        print(f"{sym:9} {r['n']:>9,} " + " ".join(f"{r[h]:>9.2f}" for h in HORIZONS_S))
        for h in HORIZONS_S:
            agg[h].append(r[h])
    print("-" * (9 + 10 + 10 * len(HORIZONS_S)))
    print(f"{'MEAN':9} {'':>9} " + " ".join(f"{np.mean(agg[h]):>9.2f}" for h in HORIZONS_S))
    print("\nInterpretation: markout(Δ) is the maker's per-fill edge at zero spread.")
    print("Break-even half-spread at horizon Δ ≈ -markout(Δ) bps.")


if __name__ == "__main__":
    main()
