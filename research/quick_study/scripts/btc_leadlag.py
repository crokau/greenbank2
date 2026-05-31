#!/usr/bin/env python3
"""Phase 4 — BTC lead-lag predictive value.

For every asset (and optionally every pair-delta), regress its current
return on lagged BTC returns and report Newey-West HAC t-stats.

  r_X(t)              = α + β · r_BTC(t − k) + ε       (asset)
  r_A(t) − r_B(t)     = α + β · r_BTC(t − k) + ε       (pair delta)

Conditional variants:
  * "big-move" — restrict to |r_BTC(t − k)| > θ (θ = 1.5 × σ_BTC by default)
  * "session" — split by hour-of-day bucket

Outputs:
  results/leadlag_assets.parquet
  results/leadlag_pairs.parquet   (only if pairs supplied via --pairs-top)

Schema (one row per (target, lag_k, condition)):
  target_type, target_a, target_b
  lag_k                    lag in minutes (= bars at 1m)
  resample_min             aggregation horizon (1, 5, 15, 60)
  condition                "all" | "big_move" | "btc_up_only" | "btc_dn_only"
  n                        observations used
  beta, t_stat, r_squared
  alpha, alpha_t
"""

from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np
import pandas as pd
from statsmodels.regression.linear_model import OLS
from statsmodels.tools.tools import add_constant

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
PANEL = ROOT / "results" / "return_panel_1m.parquet"
PAIRS = ROOT / "results" / "pairs.parquet"
OUT_ASSETS = ROOT / "results" / "leadlag_assets.parquet"
OUT_PAIRS  = ROOT / "results" / "leadlag_pairs.parquet"

LAGS = (1, 2, 3, 5, 10, 15, 30, 60)              # in bars at the resample horizon
RESAMPLE_MINUTES = (1, 5, 15, 60)


def resample_returns(R: pd.DataFrame, minutes: int) -> pd.DataFrame:
    if minutes == 1:
        return R
    return R.resample(f"{minutes}min").sum(min_count=1)


def newey_west_ols(y: np.ndarray, x: np.ndarray, maxlags: int) -> dict:
    X = add_constant(x, has_constant="add")
    mask = np.isfinite(X).all(axis=1) & np.isfinite(y)
    if mask.sum() < 200:
        return {"n": int(mask.sum()), "alpha": np.nan, "alpha_t": np.nan,
                "beta": np.nan, "t_stat": np.nan, "r_squared": np.nan}
    Xc = X[mask]; yc = y[mask]
    res = OLS(yc, Xc).fit(cov_type="HAC", cov_kwds={"maxlags": int(maxlags)})
    return {
        "n": int(mask.sum()),
        "alpha":   float(res.params[0]),
        "alpha_t": float(res.tvalues[0]),
        "beta":    float(res.params[1]),
        "t_stat":  float(res.tvalues[1]),
        "r_squared": float(res.rsquared),
    }


def run_one(target_returns: pd.Series, btc_returns: pd.Series,
            lag_k: int, resample_min: int,
            condition: str, big_move_thresh: float | None) -> dict:
    if lag_k == 0:
        x = btc_returns
    else:
        x = btc_returns.shift(lag_k)
    df = pd.concat([target_returns.rename("y"), x.rename("x")], axis=1).dropna()
    if condition == "big_move" and big_move_thresh is not None:
        df = df[df["x"].abs() >= big_move_thresh]
    elif condition == "btc_up_only" and big_move_thresh is not None:
        df = df[df["x"] >=  big_move_thresh]
    elif condition == "btc_dn_only" and big_move_thresh is not None:
        df = df[df["x"] <= -big_move_thresh]
    if len(df) < 200:
        return {"n": len(df), "alpha": np.nan, "alpha_t": np.nan,
                "beta": np.nan, "t_stat": np.nan, "r_squared": np.nan}
    return newey_west_ols(df["y"].values, df["x"].values, maxlags=max(lag_k, 1))


def lag_table_for_target(target_returns: pd.Series, btc_returns: pd.Series,
                         resample_min: int) -> list[dict]:
    """All (lag, condition) combos for one target at one resample horizon."""
    sigma = btc_returns.std()
    thresh = 1.5 * sigma if np.isfinite(sigma) else None
    out = []
    for k in LAGS:
        for cond in ("all", "big_move", "btc_up_only", "btc_dn_only"):
            stats = run_one(target_returns, btc_returns, k, resample_min, cond, thresh)
            stats.update(lag_k=k, resample_min=resample_min, condition=cond)
            out.append(stats)
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", type=str, default=None,
                    help="comma-sep override (default: all in return panel)")
    ap.add_argument("--max-symbols", type=int, default=None)
    ap.add_argument("--pairs-top", type=int, default=50,
                    help="run pair-delta lead-lag for top-N pairs by |corr_1m|")
    ap.add_argument("--no-pairs", action="store_true")
    args = ap.parse_args()

    if not PANEL.exists():
        print(f"missing {PANEL} — run build_pairs.py first to produce the return panel")
        return 2
    R = pd.read_parquet(PANEL).set_index("open_time").sort_index()
    if "BTCUSDT" not in R.columns:
        print("BTCUSDT not in return panel — required")
        return 2
    syms = [c for c in R.columns if c != "BTCUSDT"]
    if args.symbols:
        wanted = set(s.strip().upper() for s in args.symbols.split(",") if s.strip())
        syms = [s for s in syms if s in wanted]
    if args.max_symbols:
        syms = syms[: args.max_symbols]
    print(f"lead-lag on {len(syms)} non-BTC assets, {len(RESAMPLE_MINUTES)} horizons "
          f"× {len(LAGS)} lags × 4 conditions = {len(syms)*len(RESAMPLE_MINUTES)*len(LAGS)*4} regs")

    # ── per-asset lag tables ───────────────────────────────────────
    asset_rows = []
    for hor in RESAMPLE_MINUTES:
        Rh = resample_returns(R, hor)
        btc = Rh["BTCUSDT"]
        for i, s in enumerate(syms, 1):
            tgt = Rh[s]
            for rec in lag_table_for_target(tgt, btc, hor):
                rec["target_type"] = "asset"
                rec["target_a"] = s
                rec["target_b"] = ""
                asset_rows.append(rec)
            if i % 20 == 0:
                print(f"  hor={hor}min  [{i:>3}/{len(syms)}] {s}")

    a = pd.DataFrame(asset_rows)
    a = a[["target_type", "target_a", "target_b", "resample_min", "lag_k",
           "condition", "n", "beta", "t_stat", "alpha", "alpha_t", "r_squared"]]
    a.to_parquet(OUT_ASSETS, index=False)
    print(f"wrote {OUT_ASSETS} ({len(a):,} rows)")

    # ── pair-delta lag tables ──────────────────────────────────────
    if args.no_pairs:
        return 0
    if not PAIRS.exists():
        print(f"missing {PAIRS} — skipping pair-delta lag tables")
        return 0
    pairs = pd.read_parquet(PAIRS)
    pairs = pairs.dropna(subset=["corr_1m"]).copy()
    pairs["abs_corr_1m"] = pairs["corr_1m"].abs()
    pairs = pairs.sort_values("abs_corr_1m", ascending=False).head(args.pairs_top)

    pair_rows = []
    for hor in RESAMPLE_MINUTES:
        Rh = resample_returns(R, hor)
        btc = Rh["BTCUSDT"]
        for idx, row in pairs.iterrows():
            a_sym, b_sym = row["symbol_a"], row["symbol_b"]
            if a_sym not in Rh.columns or b_sym not in Rh.columns:
                continue
            delta = (Rh[a_sym] - Rh[b_sym]).rename("delta")
            for rec in lag_table_for_target(delta, btc, hor):
                rec["target_type"] = "pair_delta"
                rec["target_a"] = a_sym
                rec["target_b"] = b_sym
                pair_rows.append(rec)
        print(f"  hor={hor}min  pair-delta done")

    p = pd.DataFrame(pair_rows)
    p = p[["target_type", "target_a", "target_b", "resample_min", "lag_k",
           "condition", "n", "beta", "t_stat", "alpha", "alpha_t", "r_squared"]]
    p.to_parquet(OUT_PAIRS, index=False)
    print(f"wrote {OUT_PAIRS} ({len(p):,} rows)")

    # ── headlines: largest |t-stat| at each lag, asset and pair ───
    print("\nasset lead-lag — top 20 (|t-stat|, all conditions, all horizons):")
    aa = a.copy()
    aa["abs_t"] = aa["t_stat"].abs()
    print(aa.sort_values("abs_t", ascending=False)
          .head(20)[["target_a", "resample_min", "lag_k", "condition",
                     "beta", "t_stat", "r_squared", "n"]].to_string(index=False))

    if not p.empty:
        print("\npair-delta lead-lag — top 20:")
        pp = p.copy()
        pp["abs_t"] = pp["t_stat"].abs()
        print(pp.sort_values("abs_t", ascending=False)
              .head(20)[["target_a", "target_b", "resample_min", "lag_k",
                         "condition", "beta", "t_stat", "r_squared", "n"]].to_string(index=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
