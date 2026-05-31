#!/usr/bin/env python3
"""Regime-filter validation — train regime thresholds on early-OOS folds,
test on late-OOS folds.

The regime_analysis.py script identified rolling-corr, |z|, and BTC vol
as features that split trade-PnL into earning vs losing buckets. Those
quartile boundaries were chosen using the *full* OOS window — applying
them as filters would be in-sample on the test data we already saw.

This script does the honest version:

  1. Load all trades from a single candidate pair-variant.
  2. Tag each trade with causal regime features (rolling 24h corr,
     BTC 24h rv, BTC 24h drift, hour, |z|).
  3. Split: trades from walk-forward folds {1,2} = filter-build sample;
     folds {3,4} = filter-validate sample.
  4. On the build sample, for each feature, pick a single threshold that
     maximises mean per-trade PnL of trades passing it (i.e. find the
     quartile cutoff with the largest positive mean PnL).
  5. On the validate sample, apply each threshold and report:
       - unfiltered Sharpe / NW-t / n
       - per-feature filtered Sharpe / NW-t / n
       - combined-filter Sharpe (intersection of all single-feature filters)
"""

from __future__ import annotations

import argparse
import warnings
from pathlib import Path

import numpy as np
import pandas as pd
from statsmodels.regression.linear_model import OLS

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from pair_trade_discovery import (
    expanding_beta, load_returns, walkforward_folds, mask_from_idx_range,
)
from pair_variations import non_overlap_fire, make_signal

warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
RESULTS = ROOT / "results" / "pair_trade"


def gen_trades_with_features(R, btc, sym_a, sym_b, direction, z_thresh,
                              hold_min, signal_lookback, beta_hedge,
                              btc_filter, fee_bps_rt, z_lookback=1440):
    aligned = pd.concat([R[sym_a], R[sym_b], btc], axis=1, join="inner").dropna()
    aligned.columns = ["rA", "rB", "rBTC"]
    bf_w, bf_z = (btc_filter if btc_filter else (None, None))
    sig, ratio = make_signal(aligned, signal_lookback, z_lookback, z_thresh,
                              beta_hedge, bf_w, bf_z, btc)
    delta_K = (aligned["rA"] - ratio * aligned["rB"]).rolling(
        signal_lookback, min_periods=signal_lookback).sum()
    mu = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).mean().shift(1)
    sd = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).std().shift(1)
    z = (delta_K - mu) / sd

    fwd_A = aligned["rA"].rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    fwd_B = aligned["rB"].rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    fwd_delta = fwd_A - ratio * fwd_B
    if direction == "fade":
        trade_dir = -sig
    elif direction == "momentum":
        trade_dir = sig
    fee = 2.0 * fee_bps_rt / 1e4
    pnl = trade_dir * fwd_delta - sig.abs() * fee

    fire = non_overlap_fire(sig.values, hold_min)
    if len(fire) == 0:
        return pd.DataFrame()

    btc_aligned = btc.reindex(aligned.index)
    btc_rv = btc_aligned.rolling(1440, min_periods=720).std()
    btc_drift = btc_aligned.rolling(1440, min_periods=720).sum()
    corr_AB = aligned["rA"].rolling(1440, min_periods=720).corr(aligned["rB"])

    return pd.DataFrame({
        "ts":       aligned.index[fire],
        "pnl_bps":  pnl.values[fire] * 1e4,
        "abs_z":    z.abs().values[fire],
        "btc_rv":   btc_rv.values[fire],
        "btc_drift_bps": btc_drift.values[fire] * 1e4,
        "rolling_corr": corr_AB.values[fire],
        "hour_utc": aligned.index[fire].hour,
    }).dropna()


def metric(pnl: pd.Series) -> dict:
    if len(pnl) < 20:
        return {"n": int(len(pnl)), "mean_bps": np.nan, "sharpe": np.nan, "nw_t": np.nan}
    daily = pnl.groupby(pnl.index.date).sum()
    sharpe = float(daily.mean() / daily.std() * np.sqrt(365)) if daily.std() > 0 else 0.0
    y = pnl.values
    X = np.ones((len(y), 1))
    try:
        nw_t = float(OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": 5}).tvalues[0])
    except Exception:
        nw_t = np.nan
    return {"n": len(pnl), "mean_bps": float(pnl.mean()), "sharpe": sharpe, "nw_t": nw_t}


def best_threshold(feat: pd.Series, pnl: pd.Series, direction: str = "less") -> tuple[float | None, dict]:
    """Returns (threshold, metric_at_that_threshold).
    direction='less' means keep where feat ≤ threshold; 'greater' means ≥.
    Picks the threshold (from feat quartile boundaries) that maximises mean PnL
    of the kept subset, subject to keeping ≥ 30% of trades.
    """
    best_t, best_m, best_mean = None, None, -np.inf
    quantiles = np.linspace(0.20, 0.95, 16)
    for q in quantiles:
        t = float(feat.quantile(q))
        if direction == "less":
            mask = feat <= t
        else:
            mask = feat >= t
        if mask.sum() < max(30, 0.3 * len(feat)):
            continue
        sub = pnl[mask]
        m = metric(sub)
        if m["mean_bps"] is not None and np.isfinite(m["mean_bps"]) and m["mean_bps"] > best_mean:
            best_mean = m["mean_bps"]
            best_t = t
            best_m = m
    return best_t, best_m


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--sym-a", default="ETCUSDT")
    ap.add_argument("--sym-b", default="PUMPUSDT")
    ap.add_argument("--direction", default="fade")
    ap.add_argument("--z-thresh", type=float, default=2.5)
    ap.add_argument("--hold-min", type=int, default=60)
    ap.add_argument("--signal-lookback", type=int, default=30)
    ap.add_argument("--beta-hedge", type=int, default=1)
    ap.add_argument("--btc-filter-window", type=int, default=30)
    ap.add_argument("--btc-filter-z", type=float, default=1.5)
    ap.add_argument("--fee-bps", type=float, default=4.0)
    ap.add_argument("--folds", type=int, default=4)
    ap.add_argument("--build-folds", type=int, default=2)
    args = ap.parse_args()

    syms = ["BTCUSDT", args.sym_a, args.sym_b]
    R = load_returns(syms)
    btc = R["BTCUSDT"]
    print(f"loaded {R.shape}")

    folds = walkforward_folds(len(R), k=args.folds)
    btc_filter = (args.btc_filter_window, args.btc_filter_z)

    trades = gen_trades_with_features(
        R, btc, args.sym_a, args.sym_b,
        args.direction, args.z_thresh, args.hold_min,
        args.signal_lookback, bool(args.beta_hedge),
        btc_filter, args.fee_bps)
    if trades.empty:
        print("no trades generated")
        return 1
    trades = trades.set_index("ts").sort_index()
    print(f"generated {len(trades)} trades")

    # Mark fold membership of each trade
    fold_ids = pd.Series(-1, index=trades.index, dtype=np.int8)
    for fi, (ta, tb, sa, sb) in enumerate(folds, 1):
        win_start, win_end = R.index[sa], R.index[min(sb - 1, len(R) - 1)]
        m = (trades.index >= win_start) & (trades.index <= win_end)
        fold_ids[m] = fi
    trades["fold"] = fold_ids.values
    trades = trades[trades["fold"] > 0].copy()

    build_mask = trades["fold"] <= args.build_folds
    test_mask  = trades["fold"] >  args.build_folds
    print(f"build (folds 1..{args.build_folds}): {build_mask.sum()} trades")
    print(f"test  (folds {args.build_folds+1}..{args.folds}): {test_mask.sum()} trades")

    pnl_build = pd.Series(trades.loc[build_mask, "pnl_bps"].values,
                          index=trades.index[build_mask]) / 1e4
    pnl_test  = pd.Series(trades.loc[test_mask, "pnl_bps"].values,
                          index=trades.index[test_mask]) / 1e4

    print("\nUNFILTERED baseline:")
    print(f"  build : {metric(pnl_build)}")
    print(f"  test  : {metric(pnl_test)}")

    # Search a threshold per feature on BUILD
    feats = [
        ("rolling_corr", "less"),        # low corr → MR works (per regime_analysis)
        ("btc_rv",       "less"),        # low/normal vol → works
        ("abs_z",        "greater"),     # extreme z → works
        ("btc_drift_bps","less"),        # less extreme drift → works (small/down/flat)
    ]
    thresholds = {}
    print("\nbest single-feature thresholds (chosen on BUILD, applied to TEST):")
    print(f"  {'feature':<14} {'dir':<7} {'thr':>10}  "
          f"{'build_n':>7} {'build_mean':>11} {'test_n':>7} "
          f"{'test_mean_bps':>13} {'test_sharpe':>11} {'test_nw_t':>9}")
    for feat, direction in feats:
        feat_build = trades.loc[build_mask, feat]
        feat_test  = trades.loc[test_mask, feat]
        t, m_build = best_threshold(feat_build, pnl_build, direction)
        if t is None:
            print(f"  {feat:<14} {direction:<7} (no valid threshold)")
            continue
        thresholds[feat] = (t, direction)
        if direction == "less":
            mask_t = feat_test <= t
        else:
            mask_t = feat_test >= t
        m_test = metric(pnl_test[mask_t])
        print(f"  {feat:<14} {direction:<7} {t:>10.4g}  "
              f"{m_build['n']:>7d} {m_build['mean_bps']*1e4:>11.2f} "
              f"{m_test['n']:>7d} {m_test['mean_bps']*1e4:>13.2f} "
              f"{m_test['sharpe']:>11.2f} {m_test['nw_t']:>9.2f}")

    # Combined filter — intersection of all single-feature filters
    if thresholds:
        comb_mask_test = pd.Series(True, index=trades.index[test_mask])
        comb_mask_build = pd.Series(True, index=trades.index[build_mask])
        for f, (t, direction) in thresholds.items():
            ft = trades.loc[test_mask, f]
            fb = trades.loc[build_mask, f]
            if direction == "less":
                comb_mask_test &= (ft <= t).values
                comb_mask_build &= (fb <= t).values
            else:
                comb_mask_test &= (ft >= t).values
                comb_mask_build &= (fb >= t).values
        m_comb_build = metric(pnl_build[comb_mask_build])
        m_comb_test  = metric(pnl_test[comb_mask_test])
        print("\nCOMBINED filter (all single-feature filters intersected):")
        print(f"  build: {m_comb_build}")
        print(f"  test : {m_comb_test}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
