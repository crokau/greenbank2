#!/usr/bin/env python3
"""Spread mean-reversion pair-sweep — no BTC trigger, many trades, short holds.

Strategy per pair (A, B):
  1. Expanding-window β of A on B (causal — uses up to t-1).
  2. β-hedged spread δ_t = Σ_{last K bars} (r_A,i − β · r_B,i)
  3. Rolling 24h z-score of δ, causal (mean/std end at t-1).
  4. Enter when |z| > entry_thresh: fade (sign = −sign(z))
  5. Hold up to hold_max bars OR exit when |z| < exit_thresh OR
     stop when z * sign(entry_dir) < −stop_thresh (z went MORE against us)
  6. Non-overlapping per pair (one position at a time).

Goal: find combinations with many trades + consistent positive expectancy.
The portfolio aggregate runs N pairs in parallel and adds their PnL streams,
which is the key leverage benefit if trades are uncorrelated across pairs.

Output:
  results/spread_mr_per_pair.parquet      per-pair stats
  results/spread_mr_per_trade.parquet     per-trade rows (all pairs)
  results/spread_mr_portfolio_curve.parquet  daily PnL of the portfolio
"""

from __future__ import annotations

import argparse
from itertools import combinations
from pathlib import Path

import numpy as np
import pandas as pd
from statsmodels.regression.linear_model import OLS

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
SUMMARY = ROOT / "metrics" / "per_token_summary.parquet"
OUT_DIR = ROOT / "results"


def load_returns(symbols: list[str]) -> pd.DataFrame:
    rs = []
    for s in symbols:
        p = KLINE_DIR / f"{s}.parquet"
        if not p.exists():
            continue
        df = pd.read_parquet(p, columns=["open_time", "close"])
        df = df.sort_values("open_time").drop_duplicates("open_time").set_index("open_time")
        r = np.log(df["close"] / df["close"].shift(1)).rename(s)
        rs.append(r)
    return pd.concat(rs, axis=1).sort_index() if rs else pd.DataFrame()


def expanding_beta_aOnb(rA: pd.Series, rB: pd.Series, min_periods: int = 1440) -> pd.Series:
    """Causal expanding β of A on B (regression w/o intercept on 1m log-returns)."""
    s = pd.concat([rA.rename("a"), rB.rename("b")], axis=1).dropna()
    cum_ab = (s["a"] * s["b"]).expanding().sum()
    cum_bb = (s["b"] * s["b"]).expanding().sum()
    beta = (cum_ab / cum_bb).shift(1)
    beta[s["a"].expanding().count().shift(1) < min_periods] = np.nan
    return beta.reindex(rA.index)


def backtest_pair(rA: pd.Series, rB: pd.Series,
                  signal_lookback: int = 30,
                  z_lookback: int = 1440,
                  entry_thresh: float = 2.0,
                  exit_thresh: float = 0.5,
                  stop_thresh: float = 4.0,
                  hold_max: int = 15,
                  fee_bps_rt_per_leg: float = 4.0) -> tuple[dict, pd.DataFrame]:
    """Per-bar loop. Returns (stats, per-trade rows)."""
    aligned = pd.concat([rA, rB], axis=1, join="inner").dropna()
    aligned.columns = ["rA", "rB"]
    if len(aligned) < z_lookback + signal_lookback + 100:
        return {}, pd.DataFrame()

    beta = expanding_beta_aOnb(aligned["rA"], aligned["rB"])
    hedged = aligned["rA"] - beta * aligned["rB"]
    delta_K = hedged.rolling(signal_lookback, min_periods=signal_lookback).sum()
    mu = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).mean().shift(1)
    sd = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).std().shift(1)
    z = ((delta_K - mu) / sd).values

    rA_v = aligned["rA"].values
    rB_v = aligned["rB"].values
    beta_v = beta.values
    ts_v = aligned.index.values
    n = len(aligned)

    pos = 0
    entry_idx = -1
    entry_dir = 0      # +1 = long A short B (z was negative); -1 = short A long B (z was positive)
    entry_ratio = 1.0
    cum_pnl = 0.0
    trades = []
    fee_per_leg_rt = fee_bps_rt_per_leg / 1e4   # one round-trip per leg

    for t in range(z_lookback + signal_lookback, n):
        zt = z[t]
        if pos == 0:
            # No position — look for entry
            if not np.isfinite(zt) or not np.isfinite(beta_v[t]):
                continue
            if beta_v[t] <= 0:
                continue
            if abs(zt) > entry_thresh:
                pos = 1
                entry_idx = t
                entry_dir = -1 if zt > 0 else +1   # fade
                entry_ratio = beta_v[t]
                cum_pnl = -2.0 * fee_per_leg_rt    # entry leg fees (half-RT each leg = full leg cost)
        else:
            # Position open — accumulate PnL, check exits
            bar_pnl = entry_dir * (rA_v[t] - entry_ratio * rB_v[t])
            cum_pnl += bar_pnl
            bars_held = t - entry_idx
            exit = False
            reason = ""
            # Stop-loss: z went MORE against us
            if np.isfinite(zt) and (-entry_dir) * zt > stop_thresh:
                exit, reason = True, "stop"
            elif np.isfinite(zt) and abs(zt) < exit_thresh:
                exit, reason = True, "target"
            elif bars_held >= hold_max:
                exit, reason = True, "timeout"
            if exit:
                # Exit leg fees already netted at entry as 2*fee (assumes round-trip)
                trades.append({
                    "entry_ts": ts_v[entry_idx],
                    "exit_ts":  ts_v[t],
                    "bars_held": bars_held,
                    "entry_dir": entry_dir,
                    "entry_z":   z[entry_idx],
                    "exit_z":    zt,
                    "ratio":     entry_ratio,
                    "pnl":       cum_pnl,
                    "reason":    reason,
                })
                pos = 0
                cum_pnl = 0.0

    tdf = pd.DataFrame(trades)
    if tdf.empty:
        return {"n": 0}, tdf

    daily = (tdf.assign(day=pd.to_datetime(tdf["entry_ts"]).dt.date)
                .groupby("day")["pnl"].sum())
    sd_daily = daily.std()
    sharpe = float(daily.mean() / sd_daily * np.sqrt(365)) if sd_daily > 0 else 0.0
    y = tdf["pnl"].values
    X = np.ones((len(y), 1))
    try:
        nw_t = float(OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": 5}).tvalues[0])
    except Exception:
        nw_t = np.nan

    stats = {
        "n_trades":      int(len(tdf)),
        "hit_rate":      float((tdf["pnl"] > 0).mean()),
        "mean_pnl":      float(tdf["pnl"].mean()),
        "mean_pnl_bps":  float(tdf["pnl"].mean() * 1e4),
        "total_pnl":     float(tdf["pnl"].sum()),
        "total_pnl_bps": float(tdf["pnl"].sum() * 1e4),
        "median_bars_held": int(tdf["bars_held"].median()),
        "daily_sharpe":  sharpe,
        "nw_t":          nw_t,
        "frac_stop":     float((tdf["reason"]=="stop").mean()),
        "frac_target":   float((tdf["reason"]=="target").mean()),
        "frac_timeout":  float((tdf["reason"]=="timeout").mean()),
    }
    return stats, tdf


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--max-symbols",  type=int, default=24)
    ap.add_argument("--entry-thresh", type=float, default=2.0)
    ap.add_argument("--exit-thresh",  type=float, default=0.5)
    ap.add_argument("--stop-thresh",  type=float, default=4.0)
    ap.add_argument("--hold-max",     type=int,   default=15)
    ap.add_argument("--signal-lookback", type=int, default=30)
    ap.add_argument("--fee-bps",      type=float, default=4.0,
                    help="per-leg round-trip fee (bps)")
    args = ap.parse_args()

    if not SUMMARY.exists():
        print(f"missing {SUMMARY}")
        return 2
    s = pd.read_parquet(SUMMARY)
    elig = s[(s["symbol"] != "BTCUSDT") &
             (s["r2_to_btc_1m"].between(0.40, 0.85)) &
             (s["avg_quote_vol"] >= 5_000_000)]
    elig = elig.sort_values("avg_quote_vol", ascending=False).head(args.max_symbols)
    syms = elig["symbol"].tolist()
    print(f"universe: {len(syms)} alts")

    print("loading return panel …")
    R = load_returns(syms)
    print(f"  panel shape {R.shape}")

    pairs = list(combinations(sorted(syms), 2))
    print(f"pairs to test: {len(pairs)}")

    per_pair_rows = []
    all_trades = []
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    for pi, (a, b) in enumerate(pairs, 1):
        if a not in R.columns or b not in R.columns:
            continue
        stats, tdf = backtest_pair(
            R[a], R[b],
            signal_lookback=args.signal_lookback,
            entry_thresh=args.entry_thresh, exit_thresh=args.exit_thresh,
            stop_thresh=args.stop_thresh, hold_max=args.hold_max,
            fee_bps_rt_per_leg=args.fee_bps,
        )
        if not stats or stats.get("n_trades", 0) < 30:
            continue
        rec = {"sym_a": a, "sym_b": b, **stats}
        per_pair_rows.append(rec)
        if not tdf.empty:
            tdf = tdf.copy()
            tdf["sym_a"] = a; tdf["sym_b"] = b
            all_trades.append(tdf)
        if pi % 25 == 0 or pi == len(pairs):
            print(f"  [{pi:>3}/{len(pairs)}] {a}/{b}: n={stats['n_trades']}, "
                  f"mean={stats['mean_pnl_bps']:.1f} bps, sharpe={stats['daily_sharpe']:.2f}, "
                  f"NW t={stats['nw_t']:.2f}")

    pp = pd.DataFrame(per_pair_rows).sort_values("daily_sharpe", ascending=False)
    pp.to_parquet(OUT_DIR / "spread_mr_per_pair.parquet", index=False)
    print(f"\nwrote {OUT_DIR/'spread_mr_per_pair.parquet'}  ({len(pp)} pairs)")

    print(f"\n=== TOP 30 by daily Sharpe ===")
    cols = ["sym_a","sym_b","n_trades","hit_rate","mean_pnl_bps","total_pnl_bps",
            "daily_sharpe","nw_t","median_bars_held","frac_stop","frac_target","frac_timeout"]
    print(pp[cols].head(30).round(3).to_string(index=False))

    # Portfolio: combine all pair trades into a single daily PnL stream.
    if all_trades:
        all_trades_df = pd.concat(all_trades, ignore_index=True)
        all_trades_df.to_parquet(OUT_DIR / "spread_mr_per_trade.parquet", index=False)
        all_trades_df["day"] = pd.to_datetime(all_trades_df["entry_ts"]).dt.date
        # Equal-weight portfolio: sum daily PnL across pairs (each pair runs
        # independently with its own $100/leg). Treat each pair's PnL as a
        # separate stream then sum — that's the leverage benefit.
        portfolio_daily = (all_trades_df.groupby("day")["pnl"].sum()
                                     .reindex(pd.date_range(
                                         all_trades_df["day"].min(),
                                         all_trades_df["day"].max(),
                                         freq="D").date, fill_value=0.0))
        portfolio_daily.to_frame("pnl").to_parquet(OUT_DIR / "spread_mr_portfolio_curve.parquet")
        sd = portfolio_daily.std()
        sharpe = float(portfolio_daily.mean() / sd * np.sqrt(365)) if sd > 0 else 0.0
        print(f"\n=== PORTFOLIO ({len(pp)} pairs combined, equal weight) ===")
        print(f"  total bps:    {portfolio_daily.sum() * 1e4:.1f}")
        print(f"  daily mean:   {portfolio_daily.mean() * 1e4:.2f} bps")
        print(f"  daily std:    {portfolio_daily.std() * 1e4:.2f} bps")
        print(f"  daily Sharpe: {sharpe:.2f}")
        print(f"  days w/ pnl:  {(portfolio_daily != 0).sum()} / {len(portfolio_daily)}")
        print(f"  worst day:    {portfolio_daily.min()*1e4:.1f} bps")
        print(f"  best day:     {portfolio_daily.max()*1e4:.1f} bps")
        # Drawdown
        eq = portfolio_daily.cumsum()
        dd = eq - eq.cummax()
        print(f"  max DD (bps): {dd.min() * 1e4:.1f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
