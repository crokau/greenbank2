#!/usr/bin/env python3
"""Pair-trade variations sweep.

Builds on pair_trade_discovery.py and tests multiple variations of the
signal so we can see which (if any) variation gives a non-overfit edge.

Variations:
  A. direction        ∈ {"fade", "momentum"}
  B. z_threshold      ∈ {1.5, 2.0, 2.5, 3.0}
  C. hold_min         ∈ {15, 30, 60}
  D. signal_lookback  ∈ {15, 30, 60}
  E. beta_hedge       ∈ {True, False}
  F. btc_filter       ∈ {None, "|btc_30m_z|>2"}    optional BTC trigger gate

Multi-fold robustness gate (relaxed but multi-faceted):
  - pooled NW t > 1.5
  - n_folds_positive ≥ ceil(0.75 * K_folds)
  - pooled Sharpe > 1.0
  - pooled n_trades ≥ 50

Output: results/pair_trade/variations_robust.parquet (one row per
robust (sym_a, sym_b, variation_id))
"""

from __future__ import annotations

import argparse
import math
import warnings
from itertools import combinations, product
from pathlib import Path

import numpy as np
import pandas as pd
import plotnine as gg
from statsmodels.regression.linear_model import OLS

# reuse helpers
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from pair_trade_discovery import (
    expanding_beta, load_returns, mask_from_idx_range, walkforward_folds,
)

warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
SUMMARY = ROOT / "metrics" / "per_token_summary.parquet"
OUT_DIR = ROOT / "results" / "pair_trade"
PLOTS = ROOT / "results" / "leadlag_plots"


def non_overlap_fire(sig_vals: np.ndarray, hold: int) -> np.ndarray:
    """Returns positions (int) where sig is non-zero with non-overlap."""
    out = []
    last = -10**9
    for i, v in enumerate(sig_vals):
        if v != 0 and (i - last) >= hold:
            out.append(i)
            last = i
    return np.asarray(out, dtype=np.int64)


def make_signal(aligned: pd.DataFrame,
                signal_lookback: int, z_lookback: int, z_thresh: float,
                beta_hedge: bool,
                btc_filter_window: int | None,
                btc_filter_z: float | None,
                btc: pd.Series,
                ) -> tuple[pd.Series, pd.Series]:
    """Returns (signal, ratio) where signal ∈ {-1, 0, +1}."""
    if beta_hedge:
        bA = expanding_beta(aligned["rA"], aligned["rBTC"])
        bB = expanding_beta(aligned["rB"], aligned["rBTC"])
        ratio = (bA / bB).replace([np.inf, -np.inf], np.nan)
        hedged = aligned["rA"] - ratio * aligned["rB"]
    else:
        ratio = pd.Series(1.0, index=aligned.index)
        hedged = aligned["rA"] - aligned["rB"]
    delta_K = hedged.rolling(signal_lookback, min_periods=signal_lookback).sum()
    mu = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).mean().shift(1)
    sd = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).std().shift(1)
    z = (delta_K - mu) / sd
    sig = np.sign(z).where(z.abs() >= z_thresh, 0).fillna(0).astype(np.int8)

    if btc_filter_window is not None and btc_filter_z is not None:
        # require |BTC rolling z over btc_filter_window| ≥ btc_filter_z
        btc_aligned = btc.reindex(aligned.index)
        roll = btc_aligned.rolling(btc_filter_window, min_periods=btc_filter_window).sum()
        rmu = roll.rolling(z_lookback, min_periods=z_lookback // 4).mean().shift(1)
        rsd = roll.rolling(z_lookback, min_periods=z_lookback // 4).std().shift(1)
        rz = (roll - rmu) / rsd
        sig = sig.where(rz.abs() >= btc_filter_z, 0).astype(np.int8)
    return sig, ratio


def evaluate_pair_variation(
    R: pd.DataFrame, btc: pd.Series, sym_a: str, sym_b: str,
    direction: str, z_thresh: float, hold_min: int,
    signal_lookback: int, beta_hedge: bool,
    btc_filter: tuple[int, float] | None,
    fee_bps_rt: float,
    folds: list[tuple[int, int, int, int]],
    z_lookback: int = 1440,
) -> tuple[dict | None, list[pd.Series]]:
    aligned = pd.concat([R[sym_a], R[sym_b], btc], axis=1, join="inner").dropna()
    aligned.columns = ["rA", "rB", "rBTC"]
    if len(aligned) < z_lookback + 500:
        return None, []

    bf_w, bf_z = (btc_filter if btc_filter else (None, None))
    sig, ratio = make_signal(aligned, signal_lookback, z_lookback, z_thresh,
                             beta_hedge, bf_w, bf_z, btc)

    fwd_A = aligned["rA"].rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    fwd_B = aligned["rB"].rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    fwd_delta = fwd_A - ratio * fwd_B  # entry-time ratio

    if direction == "fade":
        trade_dir = -sig
    elif direction == "momentum":
        trade_dir = +sig
    else:
        raise ValueError(direction)

    fee = 2.0 * fee_bps_rt / 1e4
    trade_pnl = trade_dir * fwd_delta - sig.abs() * fee

    # non-overlap event positions in the *aligned* index
    fire = non_overlap_fire(sig.values, hold_min)
    if len(fire) == 0:
        return None, []
    pnl = pd.Series(trade_pnl.values[fire], index=aligned.index[fire])
    pnl = pnl.dropna()

    test_metrics_per_fold = []
    pooled_oos = []
    n_pos = 0
    for fi, (ta, tb, sa, sb) in enumerate(folds, 1):
        test_mask = mask_from_idx_range(aligned.index, sa, sb)
        p_test = pnl[test_mask.reindex(pnl.index).fillna(False)]
        if len(p_test) >= 10:
            d = p_test.groupby(p_test.index.date).sum()
            test_sharpe = float(d.mean() / d.std() * np.sqrt(365)) if d.std() > 0 else 0.0
            test_metrics_per_fold.append({"fold": fi, "n": len(p_test),
                                           "sharpe": test_sharpe,
                                           "mean_bps": float(p_test.mean() * 1e4)})
            if test_sharpe > 0:
                n_pos += 1
            pooled_oos.append(p_test)
        else:
            test_metrics_per_fold.append({"fold": fi, "n": len(p_test),
                                           "sharpe": np.nan, "mean_bps": np.nan})

    if not pooled_oos:
        return None, []
    pooled = pd.concat(pooled_oos).sort_index()
    if len(pooled) < 50:
        return None, pooled_oos
    daily = pooled.groupby(pooled.index.date).sum()
    pooled_sharpe = float(daily.mean() / daily.std() * np.sqrt(365)) if daily.std() > 0 else 0.0
    pooled_total = float(pooled.sum() * 100.0)

    # Newey-West t-stat (HAC)
    y = pooled.values
    X = np.ones((len(y), 1))
    res = OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": 5})
    nw_t = float(res.tvalues[0])

    return {
        "sym_a": sym_a, "sym_b": sym_b,
        "direction": direction, "z_thresh": z_thresh,
        "hold_min": hold_min, "signal_lookback": signal_lookback,
        "beta_hedge": beta_hedge,
        "btc_filter": "" if not btc_filter else f"btc{btc_filter[0]}m_z{btc_filter[1]}",
        "pooled_n_trades": int(len(pooled)),
        "pooled_hit_rate": float((pooled > 0).mean()),
        "pooled_total_pct": pooled_total,
        "pooled_sharpe": pooled_sharpe,
        "pooled_nw_t":   nw_t,
        "n_folds_positive": n_pos,
        "n_folds": len(folds),
        "test_sharpe_by_fold": ",".join(f"{m['sharpe']:.2f}" for m in test_metrics_per_fold),
    }, pooled_oos


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--co-move-floor", type=float, default=0.40)
    ap.add_argument("--max-symbols", type=int, default=25)
    ap.add_argument("--folds", type=int, default=4)
    ap.add_argument("--fee-bps", type=float, default=4.0)
    ap.add_argument("--nw-t-min", type=float, default=1.5)
    ap.add_argument("--min-frac-folds-positive", type=float, default=0.75)
    args = ap.parse_args()

    summary = pd.read_parquet(SUMMARY)
    eligible = (summary[(summary["symbol"] != "BTCUSDT") &
                        (summary["r2_to_btc_1m"].notna()) &
                        (summary["r2_to_btc_1m"] >= args.co_move_floor)]
                .sort_values("r2_to_btc_1m", ascending=False))
    universe = eligible.head(args.max_symbols)["symbol"].tolist()
    print(f"universe: {len(universe)} symbols")

    syms = ["BTCUSDT"] + universe
    R = load_returns(syms)
    btc = R["BTCUSDT"]
    print(f"panel shape {R.shape}")

    folds = walkforward_folds(len(R), k=args.folds)
    pairs = list(combinations(universe, 2))
    print(f"pairs: {len(pairs)}")

    # Variation grid — broader sweep for full-universe re-validation.
    grid = list(product(
        ["fade", "momentum"],                    # direction
        [2.0, 2.5, 3.0],                         # z_thresh — drop 1.5 (weakest)
        [30, 60, 90],                            # hold_min
        [30],                                    # signal_lookback (fixed)
        [True, False],                           # beta_hedge
        [None, (30, 1.5), (60, 1.5)],            # btc_filter — add 60m
    ))
    print(f"variations: {len(grid)}  →  total backtests: {len(pairs) * len(grid):,}")

    rows = []
    pooled_by_key: dict[tuple, pd.Series] = {}
    for pi, (a, b) in enumerate(pairs, 1):
        for direction, z, hold, sl, bh, bf in grid:
            rec, pooled_list = evaluate_pair_variation(
                R, btc, a, b, direction, z, hold, sl, bh, bf,
                args.fee_bps, folds)
            if rec is None:
                continue
            rows.append(rec)
            if pooled_list:
                key = (a, b, direction, z, hold, sl, bh, "btc" if bf else "no")
                pooled_by_key[key] = pd.concat(pooled_list).sort_index()
        if pi % 10 == 0 or pi == len(pairs):
            print(f"  [{pi:>3}/{len(pairs)}] {a} / {b}  ({len(rows)} records)")

    res = pd.DataFrame(rows)
    res.to_parquet(OUT_DIR / "variations_all.parquet", index=False)
    print(f"\n{len(res):,} variation records")

    # ── robust filter ────────────────────────────────────────────
    min_folds_pos = math.ceil(args.min_frac_folds_positive * args.folds)
    robust = res[
        (res["pooled_nw_t"] >= args.nw_t_min) &
        (res["n_folds_positive"] >= min_folds_pos) &
        (res["pooled_sharpe"] > 1.0) &
        (res["pooled_n_trades"] >= 50)
    ].copy()
    robust = robust.sort_values("pooled_nw_t", ascending=False)
    robust.to_parquet(OUT_DIR / "variations_robust.parquet", index=False)

    print(f"\n{'='*70}")
    print(f"{len(robust)} ROBUST variations of {len(res):,} tested  "
          f"({100.0 * len(robust) / max(len(res), 1):.1f}%)")
    print(f"  filter: NW t ≥ {args.nw_t_min}, "
          f"≥{min_folds_pos}/{args.folds} folds positive, "
          f"pooled Sharpe > 1.0, ≥50 trades")
    print(f"{'='*70}\n")

    if not robust.empty:
        cols = ["sym_a", "sym_b", "direction", "z_thresh", "hold_min",
                "beta_hedge", "btc_filter", "pooled_n_trades",
                "pooled_hit_rate", "pooled_total_pct",
                "pooled_sharpe", "pooled_nw_t", "n_folds_positive",
                "test_sharpe_by_fold"]
        print(robust[cols].head(40).to_string(index=False))

    # ── plot top robust variations OOS cum PnL ────────────────────
    if not robust.empty:
        top = robust.head(5)
        curves = []
        for _, row in top.iterrows():
            key = (row["sym_a"], row["sym_b"], row["direction"], row["z_thresh"],
                   row["hold_min"], row["signal_lookback"], row["beta_hedge"],
                   "btc" if row["btc_filter"] else "no")
            if key not in pooled_by_key:
                continue
            p = pooled_by_key[key]
            cum = p.cumsum() * 100.0
            lbl = (f"{row['sym_a']}/{row['sym_b']} {row['direction']} "
                   f"z>{row['z_thresh']:.1f} h={row['hold_min']}m "
                   f"βh={int(row['beta_hedge'])} "
                   f"NW t={row['pooled_nw_t']:.2f}")
            curves.append(pd.DataFrame({
                "ts": cum.index, "cum_pct": cum.values, "config": lbl}))
        if curves:
            df = pd.concat(curves, ignore_index=True)
            p = (
                gg.ggplot(df, gg.aes(x="ts", y="cum_pct", color="config"))
                + gg.geom_line(size=0.6)
                + gg.geom_hline(yintercept=0, linetype="dashed", alpha=0.4)
                + gg.labs(title="Top robust pair variations — pooled OOS cum log-return",
                          x="time", y="cum return (%)")
                + gg.theme(figure_size=(13, 6), legend_position="bottom",
                           legend_direction="vertical")
            )
            p.save(PLOTS / "09_variations_robust_cum.png", dpi=120, verbose=False)
            print(f"\nplot → {PLOTS / '09_variations_robust_cum.png'}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
