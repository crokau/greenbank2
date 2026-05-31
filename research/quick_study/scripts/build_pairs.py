#!/usr/bin/env python3
"""Phase 3 — pair & basket construction.

Reads `data/1m/<SYM>.parquet` and `metrics/per_token_summary.parquet`,
computes pairwise correlation on aligned 1m log-returns (and a couple
of resampled horizons), runs Engle-Granger cointegration on the strong
correlators, builds hierarchical clusters on correlation distance, and
writes a ranked pair list + cluster labels.

Outputs:
  results/return_panel_1m.parquet      wide DF of aligned 1m log-returns
  results/pairs.parquet                every i<j pair with the metrics below
  results/clusters.parquet             per-symbol cluster id at k ∈ {5,10,20}

Pair columns:
  symbol_a, symbol_b
  corr_1m, corr_5m, corr_60m
  coint_eg_pvalue              Engle-Granger on log-prices (the closer to
                                 zero, the more cointegrated — pairs-trade
                                 candidates live near 0.01)
  vol_ratio_atr14              ATR ratio (larger / smaller)
  beta_a_to_btc, beta_b_to_btc
  beta_diff                    |β_a − β_b|  (smaller = BTC-beta-matched)
  r2_a_to_btc, r2_b_to_btc
  pair_rv_diff                 |rv_cc(a) − rv_cc(b)|
"""

from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np
import pandas as pd
from scipy.cluster.hierarchy import fcluster, linkage
from scipy.spatial.distance import squareform
from statsmodels.tsa.stattools import coint

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
SUMMARY = ROOT / "metrics" / "per_token_summary.parquet"
OUT_DIR = ROOT / "results"
PANEL = OUT_DIR / "return_panel_1m.parquet"
PAIRS = OUT_DIR / "pairs.parquet"
CLUSTERS = OUT_DIR / "clusters.parquet"


def build_return_panel(symbols: list[str]) -> tuple[pd.DataFrame, pd.DataFrame]:
    """Returns (log_return_panel, log_price_panel) aligned on open_time.

    Filled forward at most 1 bar per gap to handle isolated missing
    minutes; multi-bar gaps stay NaN so they don't pollute correlations.
    """
    rs, ps = [], []
    for s in symbols:
        p = KLINE_DIR / f"{s}.parquet"
        if not p.exists():
            continue
        df = pd.read_parquet(p, columns=["open_time", "close"])
        df = df.sort_values("open_time").drop_duplicates("open_time").set_index("open_time")
        df = df.rename(columns={"close": s})
        ps.append(df)
        r = np.log(df[s] / df[s].shift(1)).rename(s)
        rs.append(r.to_frame())
    if not rs:
        return pd.DataFrame(), pd.DataFrame()
    R = pd.concat(rs, axis=1).sort_index()
    P = pd.concat(ps, axis=1).sort_index()
    return R, P


def coint_p(prices_a: pd.Series, prices_b: pd.Series, max_n: int = 20_000) -> float:
    a = np.log(prices_a)
    b = np.log(prices_b)
    aligned = pd.concat([a, b], axis=1).dropna()
    if len(aligned) < 1000:
        return np.nan
    if len(aligned) > max_n:
        # downsample with stride; coint on 20k bars is more than enough power
        step = len(aligned) // max_n + 1
        aligned = aligned.iloc[::step]
    try:
        _, pval, _ = coint(aligned.iloc[:, 0].values, aligned.iloc[:, 1].values, trend="c", autolag="aic")
        return float(pval)
    except Exception:
        return np.nan


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--limit", type=int, default=None,
                    help="cap on number of symbols (top-N from universe by avg quote vol)")
    ap.add_argument("--coint-top", type=int, default=2000,
                    help="only run Engle-Granger on the top-N pairs by |corr_1m|")
    ap.add_argument("--symbols", type=str, default=None)
    args = ap.parse_args()

    if not SUMMARY.exists():
        print(f"missing {SUMMARY} — run metrics/per_token.py first")
        return 2
    sumdf = pd.read_parquet(SUMMARY)
    sumdf = sumdf.sort_values("avg_quote_vol", ascending=False)
    syms = sumdf["symbol"].tolist()
    if args.symbols:
        wanted = set(s.strip().upper() for s in args.symbols.split(",") if s.strip())
        syms = [s for s in syms if s in wanted]
    if args.limit:
        syms = syms[: args.limit]

    print(f"building return panel on {len(syms)} symbols …")
    R, P = build_return_panel(syms)
    print(f"  panel shape: R={R.shape} P={P.shape}")

    # Drop symbols with too few aligned bars (illiquid / outage / new listing)
    min_bars = int(0.7 * len(R))
    keep = [s for s in syms if s in R.columns and R[s].notna().sum() >= min_bars]
    dropped = set(syms) - set(keep)
    if dropped:
        print(f"  dropping {len(dropped)} thin-history symbols: {sorted(dropped)[:10]}…")
    syms = keep
    R = R[syms]
    P = P[syms]

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    R.reset_index().to_parquet(PANEL, index=False)
    print(f"  wrote {PANEL}")

    # ── correlations ────────────────────────────────────────────────
    print("computing correlations (1m, 5m, 60m) …")
    C1 = R.corr()
    C5  = R.resample("5min").sum(min_count=1).corr()
    C60 = R.resample("60min").sum(min_count=1).corr()

    # ── pair table ──────────────────────────────────────────────────
    bmap = sumdf.set_index("symbol")
    rows = []
    n = len(syms)
    for i in range(n):
        a = syms[i]
        for j in range(i + 1, n):
            b = syms[j]
            rows.append({
                "symbol_a": a, "symbol_b": b,
                "corr_1m":  float(C1.loc[a, b]),
                "corr_5m":  float(C5.loc[a, b]) if a in C5.columns and b in C5.columns else np.nan,
                "corr_60m": float(C60.loc[a, b]) if a in C60.columns and b in C60.columns else np.nan,
            })
    pairs = pd.DataFrame(rows)
    pairs["abs_corr_1m"] = pairs["corr_1m"].abs()

    # ── cointegration on the strongest correlators ─────────────────
    pairs = pairs.sort_values("abs_corr_1m", ascending=False).reset_index(drop=True)
    print(f"running Engle-Granger on top {min(args.coint_top, len(pairs))} pairs …")
    cp = np.full(len(pairs), np.nan)
    top = min(args.coint_top, len(pairs))
    for k in range(top):
        a = pairs.at[k, "symbol_a"]; b = pairs.at[k, "symbol_b"]
        cp[k] = coint_p(P[a], P[b])
        if (k + 1) % 200 == 0:
            print(f"  coint {k+1}/{top}")
    pairs["coint_eg_pvalue"] = cp

    # ── beta / vol overlays ─────────────────────────────────────────
    def safe(col, sym):
        return float(bmap.at[sym, col]) if (sym in bmap.index and col in bmap.columns
                                            and pd.notna(bmap.at[sym, col])) else np.nan
    pairs["beta_a_to_btc"] = pairs["symbol_a"].map(lambda s: safe("beta_to_btc_1m", s))
    pairs["beta_b_to_btc"] = pairs["symbol_b"].map(lambda s: safe("beta_to_btc_1m", s))
    pairs["beta_diff"]     = (pairs["beta_a_to_btc"] - pairs["beta_b_to_btc"]).abs()
    pairs["r2_a_to_btc"]   = pairs["symbol_a"].map(lambda s: safe("r2_to_btc_1m", s))
    pairs["r2_b_to_btc"]   = pairs["symbol_b"].map(lambda s: safe("r2_to_btc_1m", s))
    atr_a = pairs["symbol_a"].map(lambda s: safe("atr14_pct_mean", s))
    atr_b = pairs["symbol_b"].map(lambda s: safe("atr14_pct_mean", s))
    pairs["vol_ratio_atr14"] = np.maximum(atr_a, atr_b) / np.minimum(atr_a, atr_b)
    pairs["pair_rv_diff"]  = (pairs["symbol_a"].map(lambda s: safe("rv_cc_mean", s)) -
                              pairs["symbol_b"].map(lambda s: safe("rv_cc_mean", s))).abs()

    pairs.to_parquet(PAIRS, index=False)
    print(f"wrote {PAIRS} ({len(pairs):,} pairs)")

    # ── hierarchical clustering on correlation distance ────────────
    print("hierarchical clustering on 1m correlation distance …")
    C = C1.copy()
    np.fill_diagonal(C.values, 1.0)
    D = np.sqrt(np.clip(2 * (1 - C.values), 0.0, None))
    np.fill_diagonal(D, 0.0)
    cond = squareform(D, checks=False)
    Z = linkage(cond, method="average")
    cluster_rows = []
    for k in (5, 10, 20):
        if n >= k:
            lab = fcluster(Z, t=k, criterion="maxclust")
            for s, l in zip(syms, lab):
                cluster_rows.append({"symbol": s, "k": k, "cluster": int(l)})
    cl = pd.DataFrame(cluster_rows)
    cl.to_parquet(CLUSTERS, index=False)
    print(f"wrote {CLUSTERS}")

    # ── headline preview ───────────────────────────────────────────
    pp = pairs.copy()
    pp["coint_rank"] = pp["coint_eg_pvalue"].rank(ascending=True, na_option="bottom")
    cols = ["symbol_a", "symbol_b", "corr_1m", "corr_60m", "coint_eg_pvalue",
            "beta_diff", "vol_ratio_atr14"]
    print("\ntop 15 by |corr_1m|:")
    print(pp[cols].head(15).to_string(index=False))
    print("\ntop 15 by cointegration (lowest p-value):")
    print(pp.sort_values("coint_eg_pvalue")[cols].head(15).to_string(index=False))

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
