#!/usr/bin/env python3
"""Screen for same-tier pair candidates to backtest in the C++ system.

Hypothesis (confirmed by 4-pair C++ run): pair-dispersion-fade works when
the two legs have SIMILAR β to BTC and both are well co-moving (R² ≥ 0.4)
but not TOO tightly correlated (else the corr-regime filter rejects most
events).

Screen (all from quick_study/metrics/per_token_summary.parquet — already
computed on 186 Binance perps with 90 days of 1m klines):

  1. r²_to_btc_1m ∈ [0.4, 0.85] for BOTH legs — co-moves with BTC but
     keeps some idiosyncratic component
  2. |β_A − β_B| / min(β_A, β_B) ≤ 0.15 — same-tier
  3. avg_quote_vol ≥ $5M for both legs — liquid enough
  4. 1m pair correlation in [0.35, 0.78] — neither too independent (no
     mean reversion structure) nor too tight (no dispersion to fade)
  5. Vol within 1.6× of each other — so pair is balanced

Rank by `quality_score`:
   = (1 - beta_diff_norm)         # closer β
   × (corr_1m in sweet spot)      # not too tight, not too loose
   × log10(liquidity_floor)       # liquidity bonus
Output: ranked candidate list + the Tardis symbols to download.
"""

from __future__ import annotations

import argparse
from itertools import combinations
from pathlib import Path

import numpy as np
import pandas as pd

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR  = ROOT / "data" / "1m"
SUMMARY    = ROOT / "metrics" / "per_token_summary.parquet"
OUT_DIR    = ROOT / "results"
OUT_PAIRS  = OUT_DIR / "same_tier_candidates.parquet"


def load_return_panel(symbols: list[str]) -> pd.DataFrame:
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


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--r2-min",    type=float, default=0.40)
    ap.add_argument("--r2-max",    type=float, default=0.85)
    # The asymmetric-R² constraint — at least one leg should be only
    # moderately BTC-coupled, so the pair dispersion isn't pure BTC noise.
    # Discovered empirically: ETH/SOL (both R²>0.69) fails; SOL/DOGE (one
    # leg R²=0.53) earns +37 bps/trade.
    ap.add_argument("--r2-min-max", type=float, default=0.65,
                    help="min(R²_A, R²_B) must be ≤ this")
    ap.add_argument("--beta-diff-rel-max", type=float, default=0.15)
    ap.add_argument("--liquidity-min-usd", type=float, default=5_000_000)
    ap.add_argument("--corr-min",  type=float, default=0.35)
    ap.add_argument("--corr-max",  type=float, default=0.78)
    ap.add_argument("--vol-ratio-max", type=float, default=1.6)
    ap.add_argument("--top",       type=int,   default=20)
    args = ap.parse_args()

    if not SUMMARY.exists():
        print(f"missing {SUMMARY}")
        return 2
    s = pd.read_parquet(SUMMARY)
    # leg-eligibility screen
    elig = s[
        (s["symbol"] != "BTCUSDT") &
        (s["r2_to_btc_1m"].between(args.r2_min, args.r2_max)) &
        (s["beta_to_btc_1m"] > 0.0) &
        (s["avg_quote_vol"] >= args.liquidity_min_usd) &
        (s["rv_cc_mean"] > 0.0)
    ].copy()
    print(f"eligible single-leg symbols: {len(elig)}")
    leg_cols = ["symbol", "r2_to_btc_1m", "beta_to_btc_1m", "rv_cc_mean", "avg_quote_vol"]
    print(elig.sort_values("avg_quote_vol", ascending=False)[leg_cols]
              .head(40).to_string(index=False))

    # Build return panel for 1m correlation (only on eligible legs)
    syms = elig["symbol"].tolist()
    print(f"\nloading return panel for {len(syms)} eligible symbols …")
    R = load_return_panel(syms)
    if R.empty:
        print("no return data")
        return 2
    print(f"  panel shape {R.shape}")

    # Pairs that pass STRUCTURAL screen
    rows = []
    info = elig.set_index("symbol")[
        ["beta_to_btc_1m", "r2_to_btc_1m", "rv_cc_mean", "avg_quote_vol"]
    ]
    n_pairs_screened = 0
    for a, b in combinations(sorted(syms), 2):
        if a == b: continue
        ba = info.at[a, "beta_to_btc_1m"]; bb = info.at[b, "beta_to_btc_1m"]
        ra = info.at[a, "r2_to_btc_1m"];   rb = info.at[b, "r2_to_btc_1m"]
        va = info.at[a, "rv_cc_mean"];     vb = info.at[b, "rv_cc_mean"]
        la = info.at[a, "avg_quote_vol"];  lb = info.at[b, "avg_quote_vol"]
        n_pairs_screened += 1

        beta_diff_rel = abs(ba - bb) / min(ba, bb)
        if beta_diff_rel > args.beta_diff_rel_max: continue
        vol_ratio = max(va, vb) / min(va, vb)
        if vol_ratio > args.vol_ratio_max: continue
        # Asymmetric R² constraint — discovered empirically.
        if min(ra, rb) > args.r2_min_max: continue

        # 1m pair correlation
        if a not in R.columns or b not in R.columns: continue
        c_aligned = pd.concat([R[a], R[b]], axis=1).dropna()
        if len(c_aligned) < 5000: continue
        corr_1m = float(c_aligned.iloc[:, 0].corr(c_aligned.iloc[:, 1]))
        if not (args.corr_min <= corr_1m <= args.corr_max): continue

        liquidity_floor = min(la, lb)

        # quality score — higher is better
        beta_score = 1.0 - (beta_diff_rel / args.beta_diff_rel_max)
        # corr sweet-spot: peak around the midpoint of [corr_min, corr_max]
        corr_mid = (args.corr_min + args.corr_max) / 2
        corr_score = 1.0 - abs(corr_1m - corr_mid) / ((args.corr_max - args.corr_min) / 2)
        liq_score = float(np.log10(liquidity_floor))
        quality = beta_score * corr_score * liq_score

        rows.append({
            "sym_a": a, "sym_b": b,
            "beta_a": float(ba), "beta_b": float(bb),
            "beta_diff_rel": float(beta_diff_rel),
            "r2_a_to_btc": float(ra), "r2_b_to_btc": float(rb),
            "vol_ratio": float(vol_ratio),
            "corr_1m": corr_1m,
            "liquidity_min_usd": float(liquidity_floor),
            "beta_score": float(beta_score),
            "corr_score": float(corr_score),
            "liq_score":  float(liq_score),
            "quality":    float(quality),
        })

    cand = pd.DataFrame(rows).sort_values("quality", ascending=False).reset_index(drop=True)
    print(f"\n{n_pairs_screened} pairs evaluated, {len(cand)} pass the structural screen")

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    cand.to_parquet(OUT_PAIRS, index=False)
    print(f"wrote {OUT_PAIRS}")

    # Show the top
    show_cols = ["sym_a", "sym_b", "beta_a", "beta_b", "beta_diff_rel",
                 "r2_a_to_btc", "r2_b_to_btc",
                 "corr_1m", "vol_ratio", "liquidity_min_usd", "quality"]
    print(f"\n=== TOP {args.top} same-tier candidates by quality ===")
    print(cand[show_cols].head(args.top).to_string(index=False))

    # Distinct symbols across top-N — for the Tardis download list
    top = cand.head(args.top)
    needed = set(top["sym_a"]) | set(top["sym_b"])
    have = {"BTCUSDT", "ETHUSDT", "SOLUSDT", "DOGEUSDT", "LTCUSDT",
            "XRPUSDT", "BNBUSDT"}
    missing = needed - have
    print(f"\n=== Distinct symbols in top-{args.top} pairs ===")
    print(f"  in top-{args.top}: {sorted(needed)} ({len(needed)})")
    print(f"  already in raw/:  {sorted(needed & have)}")
    print(f"  NEED TARDIS PULL: {sorted(missing)} ({len(missing)})")

    if missing:
        markets_override = ",".join(f"binance-futures|{s}" for s in sorted(missing))
        print(f"\nDownload command (trades-only, in greenbank2/):")
        print(f"  MARKETS_OVERRIDE='{markets_override}' \\")
        print(f"  DATA_TYPES_OVERRIDE='trades' PARALLEL=4 OUTPUT_DIR=data/raw \\")
        print(f"  ../GreenBank/scripts/download_tardis.sh 2025-05-15 2026-05-15")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
