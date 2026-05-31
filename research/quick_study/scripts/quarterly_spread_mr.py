#!/usr/bin/env python3
"""Per-quarter spread mean-reversion sweep.

Runs the spread-MR backtest on each calendar quarter independently across
all C(N,2) pairs of an alt universe. Reports which pairs are positive in
EVERY quarter (alpha-survives candidates) vs which are quarter-specific.

Quarter split: ⅓ each across the available data range.

Output:
  results/quarterly_per_pair.parquet   one row per (pair, quarter)
  results/quarterly_robust.parquet     pairs positive in ALL quarters
"""

from __future__ import annotations

import argparse
from itertools import combinations
from pathlib import Path

import numpy as np
import pandas as pd
from statsmodels.regression.linear_model import OLS

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from spread_mr_pair_sweep import backtest_pair, load_returns

ROOT = Path(__file__).resolve().parents[1]
OUT_DIR = ROOT / "results"

# 18-pair universe from the recent walk-forward survivor list (+ a few alts
# common across pairs)
DEFAULT_SYMS = (
    "1000BONKUSDT,1000PEPEUSDT,1000SHIBUSDT,1000FLOKIUSDT,"
    "PUMPUSDT,PENGUUSDT,VIRTUALUSDT,"
    "SOLUSDT,DOGEUSDT,ETHUSDT,ADAUSDT,SANDUSDT,AVAXUSDT,"
    "SUIUSDT,XRPUSDT,BNBUSDT,LINKUSDT,XLMUSDT,VETUSDT"
)


def quarter_label(ts: pd.Timestamp) -> str:
    return f"{ts.year}Q{(ts.month - 1) // 3 + 1}"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", type=str, default=DEFAULT_SYMS)
    ap.add_argument("--entry-thresh", type=float, default=5.0)
    ap.add_argument("--exit-thresh",  type=float, default=0.5)
    ap.add_argument("--stop-thresh",  type=float, default=8.0)
    ap.add_argument("--hold-max",     type=int,   default=30)
    ap.add_argument("--signal-lookback", type=int, default=30)
    ap.add_argument("--fee-bps",      type=float, default=4.0)
    ap.add_argument("--min-per-quarter", type=int, default=3,
                    help="min trades per quarter to consider a pair")
    args = ap.parse_args()

    syms = [s.strip() for s in args.symbols.split(",") if s.strip()]
    print(f"loading {len(syms)} symbols …")
    R = load_returns(syms)
    print(f"  panel shape {R.shape}, range {R.index.min()} → {R.index.max()}")

    pairs = list(combinations(sorted(syms), 2))
    print(f"  pairs to backtest: {len(pairs)}")

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    rows = []
    for pi, (a, b) in enumerate(pairs, 1):
        if a not in R.columns or b not in R.columns:
            continue
        stats, tdf = backtest_pair(
            R[a], R[b],
            signal_lookback=args.signal_lookback,
            entry_thresh=args.entry_thresh, exit_thresh=args.exit_thresh,
            stop_thresh=args.stop_thresh, hold_max=args.hold_max,
            fee_bps_rt_per_leg=args.fee_bps)
        if tdf.empty:
            continue
        tdf = tdf.copy()
        tdf["sym_a"] = a; tdf["sym_b"] = b
        tdf["entry_ts"] = pd.to_datetime(tdf["entry_ts"], utc=True)
        tdf["quarter"] = tdf["entry_ts"].apply(quarter_label)
        for q, qg in tdf.groupby("quarter"):
            if len(qg) < args.min_per_quarter:
                continue
            d = qg.groupby(qg.entry_ts.dt.date)["pnl"].sum()
            sd = d.std()
            sh = float(d.mean() / sd * np.sqrt(365)) if sd > 0 else 0.0
            try:
                t = float(OLS(qg.pnl.values, np.ones((len(qg), 1))).fit(
                    cov_type="HAC", cov_kwds={"maxlags": 5}).tvalues[0])
            except Exception:
                t = np.nan
            rows.append({
                "pair": f"{a}/{b}", "quarter": q,
                "n_trades": len(qg),
                "pnl_total": float(qg.pnl.sum()),
                "pnl_bps":   float(qg.pnl.sum() * 1e4),
                "hit_rate":  float((qg.pnl > 0).mean()),
                "mean_bps":  float(qg.pnl.mean() * 1e4),
                "sharpe":    sh,
                "nw_t":      t,
            })
        if pi % 25 == 0 or pi == len(pairs):
            print(f"  [{pi:>3}/{len(pairs)}] processed")

    df = pd.DataFrame(rows)
    if df.empty:
        print("no rows produced")
        return 1
    df.to_parquet(OUT_DIR / "quarterly_per_pair.parquet", index=False)
    print(f"\nwrote {OUT_DIR/'quarterly_per_pair.parquet'}  ({len(df):,} rows)")

    # Pivot: quarter × pair → sharpe
    sharpe_pivot = df.pivot_table(index="pair", columns="quarter",
                                   values="sharpe", aggfunc="first")
    pnl_pivot = df.pivot_table(index="pair", columns="quarter",
                                values="pnl_bps", aggfunc="first")
    quarters = sorted(df.quarter.unique())
    print(f"\nQuarters detected: {quarters}")

    # Robust filter: positive Sharpe (>0) in EVERY quarter the pair traded in
    sharpe_pivot_full = sharpe_pivot.fillna(np.nan)
    has_all_q = sharpe_pivot_full.notna().sum(axis=1) == len(quarters)
    all_positive = (sharpe_pivot_full > 0).sum(axis=1) == len(quarters)
    robust = sharpe_pivot_full[has_all_q & all_positive]
    print(f"\nPairs positive in EVERY quarter ({len(quarters)} quarters): {len(robust)} of {len(sharpe_pivot)}")
    if len(robust):
        # add total PnL and mean sharpe across quarters
        robust = robust.copy()
        robust["mean_sharpe"] = robust.mean(axis=1)
        robust["total_pnl_bps"] = pnl_pivot.reindex(robust.index).sum(axis=1)
        robust = robust.sort_values("mean_sharpe", ascending=False)
        robust.to_parquet(OUT_DIR / "quarterly_robust.parquet")
        print(robust.round(2).to_string())

    # Also report best per quarter
    print("\nBest-3 pairs per quarter (by Sharpe):")
    for q in quarters:
        sub = df[df.quarter == q].nlargest(5, "sharpe")
        print(f"\n  {q}:")
        print(sub[["pair", "n_trades", "pnl_bps", "sharpe", "nw_t", "hit_rate"]].to_string(index=False))

    # ANY pair with mean Sharpe > 1 across quarters
    print("\nFull pivot (Sharpe per quarter, all pairs):")
    print(sharpe_pivot.round(2).to_string())

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
