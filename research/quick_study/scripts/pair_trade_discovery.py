#!/usr/bin/env python3
"""Pair-trade discovery — BTC-conditioned, β-hedged dispersion fade.

Economic hypothesis:
    When BTC moves, both alts in a pair move with it, but at different
    speeds / magnitudes. The PAIR DELTA r_A − r_B (or β-hedged form)
    transiently widens, then mean-reverts. The widening is the cost of
    the imperfect synchronisation; the reversion is the trade.

Signal (rigorously causal — no look-ahead):
    1. For each pair (A, B) — both with R²_to_BTC > co_move_floor —
       compute the β-hedged pair delta over the last K bars:
           δ_t = Σ_{i=t-K+1..t} ( r_A,i  −  (β_A / β_B) · r_B,i )
       β_A, β_B are *expanding* OLS coefficients on 1m returns to BTC,
       evaluated using only data up to bar t-1 (no future leakage).
    2. Roll a z-score over a long lookback L (default 24h = 1440 bars):
           z_t = (δ_t  −  μ_L(δ))  /  σ_L(δ)
       μ_L and σ_L are rolling windows ending at t-1 (`.shift(1)`).
    3. Event: |z_t| > z_threshold. Optionally: AND |BTC roll over K| > btc_q.
       Non-overlapping: once we fire at t, we suppress fires in (t, t+hold).

Trade:
    sign of trade = − sign(z_t)              ← fade the dispersion
    long-leg, short-leg sized for dollar-neutral, β-hedged ratio.
    PnL per trade (log-return space):
       pnl = − sign(z_t) · ( r_A[t..t+h]  −  (β_A/β_B) · r_B[t..t+h] )
             − 2 · fee_bps_rt / 1e4         ← two legs trade in & out

Walk-forward:
    K-fold expanding train, fixed-size test. A pair is "robust" only if
    it earns positive PnL on at least min_folds_positive of K folds AND
    its pooled OOS Newey-West t-stat on per-trade PnL exceeds t_thresh.

Outputs:
    results/pair_trade/pairs_universe.parquet         candidate pairs
    results/pair_trade/walkforward_per_pair.parquet   per (pair, fold)
    results/pair_trade/robust_pairs.parquet           pairs passing OOS gate
    results/leadlag_plots/08_pair_robust_*.png        diagnostics
"""

from __future__ import annotations

import argparse
import warnings
from itertools import combinations
from pathlib import Path

import numpy as np
import pandas as pd
import plotnine as gg
from statsmodels.regression.linear_model import OLS
from statsmodels.tools.tools import add_constant

warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
SUMMARY = ROOT / "metrics" / "per_token_summary.parquet"
OUT_DIR = ROOT / "results" / "pair_trade"
PLOTS = ROOT / "results" / "leadlag_plots"


# ──────────────────────────────────────────────────────────────────────
# data
# ──────────────────────────────────────────────────────────────────────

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
    R = pd.concat(rs, axis=1).sort_index() if rs else pd.DataFrame()
    return R


# ──────────────────────────────────────────────────────────────────────
# rolling β to BTC (causal — uses .shift(1))
# ──────────────────────────────────────────────────────────────────────

def expanding_beta(asset: pd.Series, btc: pd.Series,
                   min_periods: int = 1440) -> pd.Series:
    """Expanding OLS β of asset on BTC, no intercept (rationalised at
    1-bar log-returns whose mean ≈ 0). Causal: β_t uses [0, t-1]."""
    s = pd.concat([asset.rename("a"), btc.rename("b")], axis=1)
    # Use cumulative sums so the formula is O(n)
    s["ab"] = s["a"] * s["b"]
    s["bb"] = s["b"] * s["b"]
    cum_ab = s["ab"].expanding().sum()
    cum_bb = s["bb"].expanding().sum()
    beta = (cum_ab / cum_bb).shift(1)  # SHIFT for causality
    beta[s["a"].expanding().count().shift(1) < min_periods] = np.nan
    return beta


# ──────────────────────────────────────────────────────────────────────
# pair signal + backtest
# ──────────────────────────────────────────────────────────────────────

def non_overlap_event_indices(sig: pd.Series, hold: int) -> np.ndarray:
    """Returns positions (integer) of the first sign(sig)≠0 fire in each
    rolling `hold` window. `sig` should be 0 outside events, ±1 on events."""
    out = []
    last = -10**9
    vals = sig.values
    for i, v in enumerate(vals):
        if v != 0 and (i - last) >= hold:
            out.append(i)
            last = i
    return np.asarray(out, dtype=np.int64)


def backtest_pair(R: pd.DataFrame, btc: pd.Series,
                  sym_a: str, sym_b: str,
                  signal_lookback: int = 30,
                  z_lookback: int = 1440,
                  z_threshold: float = 2.0,
                  hold_min: int = 60,
                  fee_bps_rt: float = 4.0,
                  beta_hedge: bool = True,
                  sample_mask: pd.Series | None = None,
                  ) -> tuple[dict, pd.Series | None]:
    """Returns (metrics_dict, per-trade PnL series) for one pair.

    Pair delta over the LAST `signal_lookback` bars: cumulative log-returns
    difference (β-hedged if beta_hedge).
    """
    rA, rB = R[sym_a], R[sym_b]
    aligned = pd.concat([rA, rB, btc], axis=1, join="inner").dropna()
    if len(aligned) < z_lookback + 1000:
        return ({}, None)
    aligned.columns = ["rA", "rB", "rBTC"]

    if beta_hedge:
        bA = expanding_beta(aligned["rA"], aligned["rBTC"])
        bB = expanding_beta(aligned["rB"], aligned["rBTC"])
        # Use β_A/β_B as the hedge ratio for the B leg
        ratio = (bA / bB).replace([np.inf, -np.inf], np.nan)
        hedged_delta = aligned["rA"] - ratio * aligned["rB"]
    else:
        ratio = pd.Series(1.0, index=aligned.index)
        hedged_delta = aligned["rA"] - aligned["rB"]

    delta_K = hedged_delta.rolling(signal_lookback, min_periods=signal_lookback).sum()
    # CAUSAL rolling z: mean and std end at t-1
    mu = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).mean().shift(1)
    sd = delta_K.rolling(z_lookback, min_periods=z_lookback // 4).std().shift(1)
    z = (delta_K - mu) / sd

    sig = np.sign(z).where(z.abs() >= z_threshold, 0).fillna(0).astype(np.int8)

    # forward PnL of the trade — we go SHORT the dispersion (fade)
    fwd_A = aligned["rA"].rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    fwd_B = aligned["rB"].rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    fwd_delta = fwd_A - ratio.shift(-hold_min) * fwd_B
    # The hedge ratio at the EXIT time is what we hedge against — but since
    # we set positions at entry, we use the entry-time ratio.
    fwd_delta = fwd_A - ratio * fwd_B

    fee = (2.0 * fee_bps_rt) / 1e4  # both legs charged round-trip
    trade_pnl = -sig * fwd_delta - sig.abs() * fee

    # non-overlapping firing
    idx = non_overlap_event_indices(sig, hold_min)
    if len(idx) == 0:
        return ({}, None)
    pnl_series = pd.Series(trade_pnl.values[idx], index=trade_pnl.index[idx])
    pnl_series = pnl_series.dropna()
    if sample_mask is not None:
        pnl_series = pnl_series[sample_mask.reindex(pnl_series.index).fillna(False)]
    if len(pnl_series) < 20:
        return ({}, None)

    daily = pnl_series.groupby(pnl_series.index.date).sum()
    sd_daily = daily.std()
    sharpe = float(daily.mean() / sd_daily * np.sqrt(365)) if sd_daily > 0 else 0.0

    # Newey-West HAC t-stat on per-trade PnL (one-sample test: mean=0)
    y = pnl_series.values
    X = np.ones((len(y), 1))
    res = OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": 5})
    nw_t = float(res.tvalues[0])

    return ({
        "n_trades":      int(len(pnl_series)),
        "hit_rate":      float((pnl_series > 0).mean()),
        "mean_pnl_bps":  float(pnl_series.mean() * 1e4),
        "total_pnl_pct": float(pnl_series.sum() * 100.0),
        "sharpe_ann":    sharpe,
        "nw_t_stat":     nw_t,
    }, pnl_series)


# ──────────────────────────────────────────────────────────────────────
# walk-forward
# ──────────────────────────────────────────────────────────────────────

def walkforward_folds(n_bars: int, k: int = 4,
                      train_start_frac: float = 0.40):
    test_starts = np.linspace(train_start_frac, 1.0, k + 1)[:-1]
    test_ends   = np.linspace(train_start_frac, 1.0, k + 1)[1:]
    return [(0, int(ts * n_bars), int(ts * n_bars), int(te * n_bars))
            for ts, te in zip(test_starts, test_ends)]


def mask_from_idx_range(idx: pd.DatetimeIndex, lo: int, hi: int) -> pd.Series:
    m = pd.Series(False, index=idx)
    m.iloc[lo:hi] = True
    return m


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--co-move-floor", type=float, default=0.30,
                    help="symbol qualifies if r² to BTC ≥ this")
    ap.add_argument("--max-symbols", type=int, default=40,
                    help="cap on universe size (top by R² to BTC)")
    ap.add_argument("--signal-lookback", type=int, default=30)
    ap.add_argument("--z-lookback", type=int, default=1440)
    ap.add_argument("--z-threshold", type=float, default=2.0)
    ap.add_argument("--hold-min", type=int, default=60)
    ap.add_argument("--fee-bps", type=float, default=4.0,
                    help="per-leg round-trip fee (bps); total charged 2× per pair trade")
    ap.add_argument("--folds", type=int, default=4)
    ap.add_argument("--min-folds-positive", type=int, default=3)
    ap.add_argument("--nw-t-min", type=float, default=2.0)
    ap.add_argument("--no-beta-hedge", action="store_true")
    args = ap.parse_args()

    if not SUMMARY.exists():
        print(f"missing {SUMMARY} — run metrics/per_token.py first")
        return 2

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    PLOTS.mkdir(parents=True, exist_ok=True)

    summary = pd.read_parquet(SUMMARY)
    # Pick high-r²-to-BTC alts (non-BTC, has metric)
    eligible = (summary[(summary["symbol"] != "BTCUSDT") &
                        (summary["r2_to_btc_1m"].notna()) &
                        (summary["r2_to_btc_1m"] >= args.co_move_floor)]
                       .sort_values("r2_to_btc_1m", ascending=False))
    universe = eligible.head(args.max_symbols)["symbol"].tolist()
    print(f"universe ({len(universe)} symbols, R²-to-BTC ≥ {args.co_move_floor}):")
    print(eligible.head(args.max_symbols)[
        ["symbol", "r2_to_btc_1m", "beta_to_btc_1m", "rv_cc_mean"]
    ].to_string(index=False))

    syms_to_load = ["BTCUSDT"] + universe
    print(f"\nloading {len(syms_to_load)} symbols …")
    R = load_returns(syms_to_load)
    btc = R["BTCUSDT"]
    print(f"  panel shape {R.shape}")

    # Build pair universe — all combinations
    pairs = list(combinations(universe, 2))
    print(f"\ncandidate pairs: {len(pairs)}")

    n_bars = len(R)
    folds = walkforward_folds(n_bars, k=args.folds)
    for i, (a, b, c, d) in enumerate(folds, 1):
        print(f"  fold {i}: train [{R.index[a]} → {R.index[b-1]}]  "
              f"test [{R.index[c]} → {R.index[d-1]}]")

    # ── per-pair walk-forward ──────────────────────────────────────
    per_pair_rows = []
    pooled_oos_t = {}            # (sym_a, sym_b) → pooled OOS pnl series
    full_metrics = {}
    for pi, (a, b) in enumerate(pairs, 1):
        oos_pnls = []
        train_sharpe_by_fold, test_sharpe_by_fold = [], []
        for fi, (ta, tb, sa, sb) in enumerate(folds, 1):
            train_mask = mask_from_idx_range(R.index, ta, tb)
            test_mask  = mask_from_idx_range(R.index, sa, sb)
            train_metrics, _ = backtest_pair(
                R, btc, a, b,
                signal_lookback=args.signal_lookback,
                z_lookback=args.z_lookback,
                z_threshold=args.z_threshold,
                hold_min=args.hold_min,
                fee_bps_rt=args.fee_bps,
                beta_hedge=not args.no_beta_hedge,
                sample_mask=train_mask)
            test_metrics, test_pnl = backtest_pair(
                R, btc, a, b,
                signal_lookback=args.signal_lookback,
                z_lookback=args.z_lookback,
                z_threshold=args.z_threshold,
                hold_min=args.hold_min,
                fee_bps_rt=args.fee_bps,
                beta_hedge=not args.no_beta_hedge,
                sample_mask=test_mask)
            if test_pnl is not None:
                oos_pnls.append(test_pnl)
            row = {
                "sym_a": a, "sym_b": b, "fold": fi,
                "train_sharpe": train_metrics.get("sharpe_ann", np.nan),
                "test_sharpe":  test_metrics.get("sharpe_ann", np.nan),
                "test_n_trades": test_metrics.get("n_trades", 0),
                "test_hit_rate": test_metrics.get("hit_rate", np.nan),
                "test_mean_pnl_bps": test_metrics.get("mean_pnl_bps", np.nan),
                "test_total_pnl_pct": test_metrics.get("total_pnl_pct", np.nan),
                "test_nw_t_stat": test_metrics.get("nw_t_stat", np.nan),
            }
            per_pair_rows.append(row)
            train_sharpe_by_fold.append(row["train_sharpe"])
            test_sharpe_by_fold.append(row["test_sharpe"])

        # Pooled OOS metrics
        if oos_pnls:
            pooled = pd.concat(oos_pnls).sort_index()
            if len(pooled) >= 50:
                y = pooled.values
                X = np.ones((len(y), 1))
                res = OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": 5})
                pooled_nw_t = float(res.tvalues[0])
                daily = pooled.groupby(pooled.index.date).sum()
                pooled_sharpe = (float(daily.mean() / daily.std() * np.sqrt(365))
                                 if daily.std() > 0 else 0.0)
                pooled_total = float(pooled.sum() * 100.0)
                pooled_n = int(len(pooled))
                pooled_hit = float((pooled > 0).mean())
                pooled_oos_t[(a, b)] = pooled
                full_metrics[(a, b)] = {
                    "pooled_n_trades": pooled_n,
                    "pooled_hit_rate": pooled_hit,
                    "pooled_total_pct": pooled_total,
                    "pooled_sharpe":    pooled_sharpe,
                    "pooled_nw_t":      pooled_nw_t,
                    "n_folds_positive": int(sum(s > 0 for s in test_sharpe_by_fold
                                                if pd.notna(s))),
                    "mean_test_sharpe": float(np.nanmean(test_sharpe_by_fold)),
                    "min_test_sharpe":  float(np.nanmin(test_sharpe_by_fold)),
                    "max_test_sharpe":  float(np.nanmax(test_sharpe_by_fold)),
                    "mean_train_sharpe": float(np.nanmean(train_sharpe_by_fold)),
                }
        if pi % 25 == 0 or pi == len(pairs):
            print(f"  [{pi:>4}/{len(pairs)}] {a} / {b}")

    per_pair = pd.DataFrame(per_pair_rows)
    per_pair.to_parquet(OUT_DIR / "walkforward_per_pair.parquet", index=False)

    # ── aggregate to robust-pair table ─────────────────────────────
    agg_rows = []
    for (a, b), m in full_metrics.items():
        rec = {"sym_a": a, "sym_b": b, **m}
        agg_rows.append(rec)
    agg = pd.DataFrame(agg_rows)
    agg.to_parquet(OUT_DIR / "pairs_aggregate.parquet", index=False)

    # ── robust filter ──────────────────────────────────────────────
    robust = agg[
        (agg["n_folds_positive"] >= args.min_folds_positive) &
        (agg["pooled_nw_t"]      >= args.nw_t_min) &
        (agg["pooled_sharpe"]    >  0.5) &
        (agg["pooled_n_trades"]  >= 50)
    ].sort_values("pooled_nw_t", ascending=False)
    robust.to_parquet(OUT_DIR / "robust_pairs.parquet", index=False)

    print(f"\n{'='*70}")
    print(f"{len(robust)} robust pairs of {len(agg)} tested  "
          f"({100.0 * len(robust) / max(len(agg), 1):.1f}%)")
    print(f"  filter: ≥{args.min_folds_positive} of {args.folds} folds positive AND "
          f"NW t ≥ {args.nw_t_min} AND pooled Sharpe > 0.5")
    print(f"{'='*70}\n")

    if not robust.empty:
        cols = ["sym_a", "sym_b", "pooled_sharpe", "pooled_nw_t",
                "pooled_total_pct", "pooled_n_trades", "pooled_hit_rate",
                "n_folds_positive", "mean_test_sharpe", "min_test_sharpe"]
        print(robust[cols].to_string(index=False))

    # ── diagnostic plot — pooled cum PnL of top-5 robust pairs ─────
    if not robust.empty:
        top = robust.head(5)
        all_curves = []
        for _, row in top.iterrows():
            pnl = pooled_oos_t[(row["sym_a"], row["sym_b"])]
            cum = pnl.cumsum() * 100.0
            df = pd.DataFrame({
                "ts":     cum.index,
                "cum_pct": cum.values,
                "pair":   f"{row['sym_a']}/{row['sym_b']}",
            })
            all_curves.append(df)
        plot_df = pd.concat(all_curves, ignore_index=True)
        p = (
            gg.ggplot(plot_df, gg.aes(x="ts", y="cum_pct", color="pair"))
            + gg.geom_line(size=0.5)
            + gg.geom_hline(yintercept=0, linetype="dashed", alpha=0.4)
            + gg.labs(title="Pooled OOS cum PnL — top robust pairs (β-hedged fade)",
                      x="time", y="cumulative log-return (%)")
            + gg.theme(figure_size=(12, 5))
        )
        p.save(PLOTS / "08_pair_robust_cum.png", dpi=120, verbose=False)
        print(f"\nplot → {PLOTS / '08_pair_robust_cum.png'}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
