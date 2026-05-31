#!/usr/bin/env python3
"""Regime analysis — when does the pair signal earn vs lose?

Hypothesis from the per-fold split: pair-fade train Sharpe was negative in
Feb-Mar (BTC range), positive in April-May (BTC trend). Test it
mechanically by binning trade returns on regime indicators:

  1. BTC realized vol regime (24h rolling stdev of 1m returns) — quartile.
  2. BTC trend (price relative to 24h SMA, signed % deviation) — quartile.
  3. Time-of-day bucket (UTC hour rounded to 6 hours).
  4. Pair dispersion |z| at entry — quartile (does signal strength matter?).
  5. Pair correlation regime (rolling 24h corr of A & B) — quartile.

For each bin compute mean per-trade PnL bps, n trades, and a one-sample
Newey-West t-stat (HAC). Output a long-form parquet of per-bin metrics
and a panel plot.
"""

from __future__ import annotations

import argparse
import math
import warnings
from pathlib import Path

import numpy as np
import pandas as pd
import plotnine as gg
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
PLOTS = ROOT / "results" / "leadlag_plots"


def per_trade_with_features(R, btc, sym_a, sym_b,
                             direction, z_thresh, hold_min, signal_lookback,
                             beta_hedge, btc_filter, fee_bps_rt,
                             z_lookback=1440):
    aligned = pd.concat([R[sym_a], R[sym_b], btc], axis=1, join="inner").dropna()
    aligned.columns = ["rA", "rB", "rBTC"]
    if len(aligned) < z_lookback + 500:
        return pd.DataFrame()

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
    else:
        raise ValueError

    fee = 2.0 * fee_bps_rt / 1e4
    pnl = trade_dir * fwd_delta - sig.abs() * fee

    fire = non_overlap_fire(sig.values, hold_min)
    if len(fire) == 0:
        return pd.DataFrame()

    # Feature engineering at entry time
    btc_aligned = btc.reindex(aligned.index)
    btc_rv_24h = btc_aligned.rolling(1440, min_periods=720).std()
    btc_sma_24h = btc_aligned.rolling(1440, min_periods=720).sum()
    rolling_corr = aligned["rA"].rolling(1440, min_periods=720).corr(aligned["rB"])

    df = pd.DataFrame({
        "ts": aligned.index[fire],
        "pnl_bps": pnl.values[fire] * 1e4,
        "abs_z_entry": z.abs().values[fire],
        "btc_rv_24h": btc_rv_24h.values[fire],
        "btc_24h_drift_bps": btc_sma_24h.values[fire] * 1e4,
        "rolling_corr": rolling_corr.values[fire],
        "hour_utc": aligned.index[fire].hour,
    }).dropna()
    df["sym_a"] = sym_a
    df["sym_b"] = sym_b
    df["direction"] = direction
    return df


def bin_and_aggregate(df: pd.DataFrame, col: str, q: int = 4) -> pd.DataFrame:
    """Bin a feature into q quantiles, compute per-bin PnL + NW t-stat."""
    try:
        df["bin"] = pd.qcut(df[col], q, labels=False, duplicates="drop")
    except ValueError:
        return pd.DataFrame()
    rows = []
    for b, g in df.groupby("bin", dropna=True):
        if len(g) < 30:
            continue
        y = g["pnl_bps"].values
        X = np.ones((len(y), 1))
        try:
            res = OLS(y, X).fit(cov_type="HAC", cov_kwds={"maxlags": 5})
            nw_t = float(res.tvalues[0])
        except Exception:
            nw_t = np.nan
        rows.append({
            "feature": col, "bin": int(b),
            "low":  float(g[col].min()),
            "high": float(g[col].max()),
            "mean_pnl_bps": float(g["pnl_bps"].mean()),
            "n_trades":     int(len(g)),
            "hit_rate":     float((g["pnl_bps"] > 0).mean()),
            "nw_t_stat":    nw_t,
        })
    return pd.DataFrame(rows)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--pairs-from", type=str,
                    default=str(RESULTS / "variations_robust.parquet"),
                    help="parquet with robust pairs to analyse")
    ap.add_argument("--top", type=int, default=10,
                    help="analyse top-N pairs from --pairs-from")
    ap.add_argument("--co-move-floor", type=float, default=0.30)
    ap.add_argument("--max-symbols", type=int, default=25)
    ap.add_argument("--fee-bps", type=float, default=4.0)
    args = ap.parse_args()

    p = Path(args.pairs_from)
    if not p.exists() or pd.read_parquet(p).empty:
        # Fall back to the original aggregate
        p = RESULTS / "pairs_aggregate.parquet"
        print(f"falling back to {p}")
    robust = pd.read_parquet(p)
    if "direction" not in robust.columns:
        # original schema — assume fade
        robust["direction"] = "fade"
        robust["z_thresh"]  = 2.0
        robust["hold_min"]  = 60
        robust["signal_lookback"] = 30
        robust["beta_hedge"] = True
        robust["btc_filter"] = ""
    robust = robust.head(args.top)
    print(f"analysing top {len(robust)} pairs from {p}")
    print(robust[["sym_a","sym_b","direction","z_thresh","hold_min",
                  "pooled_nw_t","pooled_sharpe","pooled_n_trades"]].to_string(index=False))

    summary = pd.read_parquet(ROOT / "metrics" / "per_token_summary.parquet")
    universe = (summary[(summary["symbol"] != "BTCUSDT") &
                        (summary["r2_to_btc_1m"].notna()) &
                        (summary["r2_to_btc_1m"] >= args.co_move_floor)]
                .sort_values("r2_to_btc_1m", ascending=False)
                .head(args.max_symbols)["symbol"].tolist())

    syms_needed = set(["BTCUSDT"]) | set(robust["sym_a"]) | set(robust["sym_b"]) | set(universe)
    R = load_returns(sorted(syms_needed))
    btc = R["BTCUSDT"]
    print(f"loaded {R.shape[1]} symbols, {R.shape[0]:,} bars")

    # ── Gather all trades from selected pairs into one long DF ────
    all_trades = []
    for _, row in robust.iterrows():
        btc_filter = None
        if str(row.get("btc_filter", "")) and str(row["btc_filter"]) != "":
            # parse "btc30m_z1.5"
            try:
                s = str(row["btc_filter"])
                w = int(s.split("btc")[1].split("m_")[0])
                z = float(s.split("z")[-1])
                btc_filter = (w, z)
            except Exception:
                btc_filter = None
        df = per_trade_with_features(
            R, btc, row["sym_a"], row["sym_b"],
            row["direction"], float(row["z_thresh"]), int(row["hold_min"]),
            int(row["signal_lookback"]), bool(row["beta_hedge"]),
            btc_filter, args.fee_bps)
        if not df.empty:
            all_trades.append(df)
    if not all_trades:
        print("no trades extracted — exiting")
        return 1
    trades = pd.concat(all_trades, ignore_index=True)
    print(f"\ntotal trades extracted: {len(trades):,}")
    print(f"overall mean PnL: {trades['pnl_bps'].mean():.2f} bps  "
          f"hit rate: {(trades['pnl_bps']>0).mean():.3f}")

    trades.to_parquet(RESULTS / "regime_trades_long.parquet", index=False)

    # ── Per-feature regime breakdown ──────────────────────────────
    print("\n=== regime breakdowns (per-trade quartile means) ===")
    feature_dfs = []
    for col in ["abs_z_entry", "btc_rv_24h", "btc_24h_drift_bps",
                "rolling_corr", "hour_utc"]:
        if col == "hour_utc":
            # 4-hour buckets
            t = trades.copy()
            t["bin"] = t["hour_utc"] // 6
            rows = []
            for b, g in t.groupby("bin"):
                if len(g) < 30: continue
                y = g["pnl_bps"].values
                X = np.ones((len(y), 1))
                try:
                    nw_t = float(OLS(y, X).fit(
                        cov_type="HAC", cov_kwds={"maxlags": 5}).tvalues[0])
                except Exception:
                    nw_t = np.nan
                rows.append({
                    "feature": col, "bin": int(b),
                    "low":  float(g["hour_utc"].min()),
                    "high": float(g["hour_utc"].max()),
                    "mean_pnl_bps": float(g["pnl_bps"].mean()),
                    "n_trades": int(len(g)),
                    "hit_rate": float((g["pnl_bps"] > 0).mean()),
                    "nw_t_stat": nw_t,
                })
            d = pd.DataFrame(rows)
        else:
            d = bin_and_aggregate(trades, col, q=4)
        if not d.empty:
            print(f"\n{col}:")
            print(d.to_string(index=False))
            feature_dfs.append(d)
    out = pd.concat(feature_dfs, ignore_index=True)
    out.to_parquet(RESULTS / "regime_per_feature.parquet", index=False)

    # ── Plot: PnL per bin per feature (faceted) ───────────────────
    plot_df = out.copy()
    plot_df["bin_lbl"] = plot_df.apply(
        lambda r: f"Q{int(r['bin'])+1}\n[{r['low']:.3g},{r['high']:.3g}]"
        if r["feature"] != "hour_utc"
        else f"{int(r['low']):02d}-{int(r['high']):02d}h", axis=1)
    plot_df = plot_df.assign(
        sig=plot_df["nw_t_stat"].apply(
            lambda t: ("✓" if abs(t) >= 2 else "·") if pd.notna(t) else "?"))
    p = (
        gg.ggplot(plot_df,
                  gg.aes(x="bin_lbl", y="mean_pnl_bps", fill="nw_t_stat"))
        + gg.geom_col()
        + gg.geom_text(gg.aes(label="sig"),
                       position=gg.position_stack(vjust=0.5), size=9, color="white")
        + gg.geom_hline(yintercept=0, alpha=0.4)
        + gg.facet_wrap("~ feature", scales="free")
        + gg.scale_fill_gradient2(low="#2c7bb6", mid="white", high="#d7191c",
                                  midpoint=0.0)
        + gg.labs(title="Pair-trade PnL conditional on regime (mean bps per trade, ✓ = |NW t|≥2)",
                  x="bin", y="mean PnL (bps)")
        + gg.theme(figure_size=(14, 8),
                   axis_text_x=gg.element_text(angle=30, hjust=1, size=7))
    )
    p.save(PLOTS / "10_regime_breakdown.png", dpi=120, verbose=False)
    print(f"\nplot → {PLOTS / '10_regime_breakdown.png'}")

    # ── Identify the most predictive feature ──────────────────────
    spread = (out.groupby("feature")
              .apply(lambda g: g["mean_pnl_bps"].max() - g["mean_pnl_bps"].min())
              .sort_values(ascending=False))
    print("\nfeature with biggest PnL-spread across bins (regime-strength):")
    print(spread.to_string())
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
