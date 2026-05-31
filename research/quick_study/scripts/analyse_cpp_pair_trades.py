#!/usr/bin/env python3
"""Analyse the per-trade CSV produced by the C++ pair_dispersion_fade
strategy. Diagnostic, not optimisation — we want to understand which
trades earn vs lose so we can redesign the entry rule.

Input: greenbank2/results/pair_trades.csv (from C++ runs).
Output:
  results/pair_trades_enriched.parquet  one row per trade w/ derived PnL + features
  results/pair_diagnostic.md            human-readable findings

What we compute per trade:
  - leg_a_pnl_usd, leg_b_pnl_usd, total_pnl_usd (gross, after fee)
  - per_trade_bps  (PnL / total notional × 1e4) — comparable across pairs
  - hold_minutes
  - signed_btc_move during hold (proxy for "did BTC keep moving")
  - winners flag

Then we bucket by:
  - pair (which legs work?)
  - direction
  - entry_z magnitude (does extreme z mean better edge?)
  - rolling_corr (the regime filter we relied on)
  - hour-of-day
  - btc_rv quartile
  - ratio (β-hedge ratio)
"""

from __future__ import annotations

import argparse
import warnings
from pathlib import Path

import numpy as np
import pandas as pd

warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1].parent.parent
CSV = ROOT / "results" / "pair_trades.csv"
OUT_DIR = ROOT / "results"
ENRICHED = OUT_DIR / "pair_trades_enriched.parquet"
REPORT = OUT_DIR / "pair_diagnostic.md"


def enrich(df: pd.DataFrame) -> pd.DataFrame:
    df = df.copy()
    # USD price at entry/exit on each leg = ticks × tick_size.
    df["entry_px_a_usd"] = df["entry_px_a_ticks"] * df["tick_size_a"]
    df["exit_px_a_usd"]  = df["exit_px_a_ticks"]  * df["tick_size_a"]
    df["entry_px_b_usd"] = df["entry_px_b_ticks"] * df["tick_size_b"]
    df["exit_px_b_usd"]  = df["exit_px_b_ticks"]  * df["tick_size_b"]
    df["entry_notional_a"] = df["qty_a_lots"] * df["lot_size_a"] * df["entry_px_a_usd"]
    df["entry_notional_b"] = df["qty_b_lots"] * df["lot_size_b"] * df["entry_px_b_usd"]

    # Per-leg side: direction = +1 means long A, short B; -1 means short A, long B.
    sgn_a = df["direction"].astype(int)
    sgn_b = -sgn_a
    df["leg_a_pnl_gross_usd"] = sgn_a * (df["exit_px_a_usd"] - df["entry_px_a_usd"]) \
                                * df["qty_a_lots"] * df["lot_size_a"]
    df["leg_b_pnl_gross_usd"] = sgn_b * (df["exit_px_b_usd"] - df["entry_px_b_usd"]) \
                                * df["qty_b_lots"] * df["lot_size_b"]
    df["leg_a_pnl_usd"] = df["leg_a_pnl_gross_usd"] - df["fee_a_usd"]
    df["leg_b_pnl_usd"] = df["leg_b_pnl_gross_usd"] - df["fee_b_usd"]
    df["total_pnl_usd"] = df["leg_a_pnl_usd"] + df["leg_b_pnl_usd"]

    df["total_entry_notional_usd"] = df["entry_notional_a"] + df["entry_notional_b"]
    df["pnl_bps"] = df["total_pnl_usd"] / df["total_entry_notional_usd"] * 1e4

    df["hold_minutes"] = (df["exit_ts_ns"] - df["entry_ts_ns"]) / 60e9
    df["winner"] = df["total_pnl_usd"] > 0

    df["entry_dt"] = pd.to_datetime(df["entry_ts_ns"], unit="ns", utc=True)
    return df


def bucket_stats(df: pd.DataFrame, col: str, q: int = 4) -> pd.DataFrame:
    if df[col].dtype == object:
        groups = df.groupby(col, observed=True)
    else:
        try:
            df = df.copy()
            df["_bin"] = pd.qcut(df[col], q, labels=False, duplicates="drop")
            groups = df.groupby("_bin", observed=True)
        except ValueError:
            return pd.DataFrame()
    rows = []
    for k, g in groups:
        if len(g) < 5:
            continue
        rows.append({
            "feature":    col,
            "bin":        str(k),
            "n":          len(g),
            "lo":         float(g[col].min()) if df[col].dtype != object else "",
            "hi":         float(g[col].max()) if df[col].dtype != object else "",
            "mean_bps":   float(g["pnl_bps"].mean()),
            "median_bps": float(g["pnl_bps"].median()),
            "hit_rate":   float(g["winner"].mean()),
            "mean_pnl_usd": float(g["total_pnl_usd"].mean()),
            "sum_pnl_usd":  float(g["total_pnl_usd"].sum()),
        })
    return pd.DataFrame(rows)


def report(df: pd.DataFrame, lines: list[str]) -> None:
    def add(s=""): lines.append(s)
    add(f"# Pair-trade diagnostic — {len(df)} trades across {df['pair_label'].nunique()} pairs")
    add()
    add(f"Window: {df['entry_dt'].min()} → {df['entry_dt'].max()}")
    add()
    add("## Per-pair aggregate")
    per_pair = df.groupby("pair_label").agg(
        n=("pnl_bps", "size"),
        mean_bps=("pnl_bps", "mean"),
        median_bps=("pnl_bps", "median"),
        hit_rate=("winner", "mean"),
        total_pnl=("total_pnl_usd", "sum"),
        gross_pnl=("leg_a_pnl_gross_usd", lambda x: x.sum() + df.loc[x.index, "leg_b_pnl_gross_usd"].sum()),
        fees=("fee_a_usd", lambda x: x.sum() + df.loc[x.index, "fee_b_usd"].sum()),
    ).sort_values("mean_bps", ascending=False)
    add("```")
    add(per_pair.to_string())
    add("```")

    add("## Direction × pair")
    cross = df.groupby(["pair_label", "direction"]).agg(
        n=("pnl_bps", "size"),
        mean_bps=("pnl_bps", "mean"),
        hit_rate=("winner", "mean"),
    ).unstack(fill_value=0)
    add("```")
    add(cross.to_string())
    add("```")

    add()
    add("## Regime buckets (pooled across pairs)")
    for col in ["entry_z", "entry_bz", "entry_corr", "entry_btc_rv",
                "entry_hour_utc", "hold_minutes", "entry_ratio"]:
        if col == "entry_z":
            d = df.assign(_az=df["entry_z"].abs())
            t = bucket_stats(d, "_az", q=4)
        else:
            t = bucket_stats(df, col, q=4)
        if t.empty:
            continue
        add(f"### {col}")
        add("```")
        add(t.to_string(index=False))
        add("```")

    add("## Per-pair × hour-of-day (sum bps)")
    pivot = (df.groupby(["pair_label", "entry_hour_utc"])["pnl_bps"]
               .mean().unstack(fill_value=0).round(1))
    add("```")
    add(pivot.to_string())
    add("```")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--csv", default=str(CSV))
    args = ap.parse_args()
    if not Path(args.csv).exists():
        print(f"CSV not found: {args.csv}")
        return 2

    df = pd.read_csv(args.csv)
    print(f"loaded {len(df):,} raw trades from {args.csv}")
    print(f"pair labels: {sorted(df['pair_label'].unique())}")

    df = enrich(df)
    print(f"  pnl summary (USD): "
          f"mean={df['total_pnl_usd'].mean():.4f}  "
          f"sum={df['total_pnl_usd'].sum():.2f}  "
          f"hit={df['winner'].mean():.3f}  "
          f"n={len(df)}")
    print(f"  per-pair sums:")
    print(df.groupby("pair_label")["total_pnl_usd"].agg(["sum", "count", "mean"]).to_string())

    df.to_parquet(ENRICHED, index=False)
    print(f"wrote {ENRICHED}")

    lines: list[str] = []
    report(df, lines)
    REPORT.write_text("\n".join(lines))
    print(f"wrote {REPORT}")
    print()
    # Echo a short stdout summary
    print("=" * 60)
    print("HEADLINE BUCKETS")
    print("=" * 60)
    for col in ["pair_label", "direction"]:
        print(f"\n{col}:")
        agg = df.groupby(col).agg(
            n=("pnl_bps", "size"),
            mean_bps=("pnl_bps", "mean"),
            hit=("winner", "mean"),
            total_usd=("total_pnl_usd", "sum"),
        )
        print(agg.to_string())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
