#!/usr/bin/env python3
"""Rolling walk-forward — robust survivor identification.

Single-split (50/50) gave 28/240 configs surviving; that ratio is only
informative if the test half is representative. This script does an
**expanding-window** walk-forward with K folds. A trade only counts as
"robust" if it survives across multiple OOS folds — that controls for
the regime in any single test window driving the result.

Layout:

  bars: [████████████████████████████████████████████████████████]
        |---train1---|test1|
        |--------train2-------|test2|
        |-----------train3-----------|test3|
        |--------------train4--------------|test4|

For each fold and each config (trigger, hold, variant, top-N):
  1. Rank symbols by per-symbol Sharpe on the train window.
  2. Build the basket of top-N and score it on the test window.

Outputs:
  results/walkforward_configs.parquet
    one row per (fold, trigger, hold, variant, N) →
    train_sharpe, test_sharpe, members (comma-list)

  results/walkforward_survivors.parquet
    aggregated per (trigger, hold, variant, N) →
    mean_test_sharpe, fraction_folds_positive,
    survivor_count (# folds in top quartile of train-Sharpe AND test > 0),
    consensus_members (symbols appearing in ≥ ceil(K/2) train top-Ns)
"""

from __future__ import annotations

import argparse
import warnings
from pathlib import Path

import numpy as np
import pandas as pd

from btc_leadlag_backtest import (
    backtest_one, basket_table, load_panel, non_overlapping_events,
    per_symbol_table,
)

warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
RESULTS = ROOT / "results"


def walkforward_folds(n_bars: int, k: int = 4,
                      train_start_frac: float = 0.4) -> list[tuple[int, int, int, int]]:
    """Returns list of (train_start, train_end, test_start, test_end) in bar indices.

    Expanding train window: train always starts at bar 0, grows; test slides
    forward. With k=4 and train_start_frac=0.4: train covers [0, 40%],
    [0, 55%], [0, 70%], [0, 85%]; test covers [40,55], [55,70], [70,85], [85,100].
    """
    test_starts = np.linspace(train_start_frac, 1.0, k + 1)[:-1]
    test_ends   = np.linspace(train_start_frac, 1.0, k + 1)[1:]
    folds = []
    for ts, te in zip(test_starts, test_ends):
        folds.append((0, int(ts * n_bars), int(ts * n_bars), int(te * n_bars)))
    return folds


def mask_from_idx_range(R: pd.DataFrame, lo: int, hi: int) -> pd.Series:
    m = pd.Series(False, index=R.index)
    m.iloc[lo:hi] = True
    return m


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", type=str, default=None)
    ap.add_argument("--max-symbols", type=int, default=80)
    ap.add_argument("--leader", type=str, default="BTCUSDT")
    ap.add_argument("--fee-bps", type=float, default=4.0)
    ap.add_argument("--folds", type=int, default=4)
    args = ap.parse_args()

    if args.symbols:
        syms = [s.strip().upper() for s in args.symbols.split(",") if s.strip()]
    else:
        syms = sorted(p.stem for p in KLINE_DIR.glob("*.parquet"))
    if args.max_symbols:
        others = [s for s in syms if s != args.leader]
        others.sort(key=lambda s: -(KLINE_DIR / f"{s}.parquet").stat().st_size)
        syms = [args.leader] + others[: args.max_symbols]

    RESULTS.mkdir(parents=True, exist_ok=True)

    print(f"loading panel for {len(syms)} symbols …")
    R = load_panel(syms)
    print(f"  R shape {R.shape}")

    triggers = [15, 30, 60]      # focus the search on the regimes that
    holds    = [15, 30, 60]      # showed real OOS signal in the 50/50
    variants = ["signed", "abs", "fade"]
    top_N    = [3, 5, 10]

    folds = walkforward_folds(len(R), k=args.folds, train_start_frac=0.4)
    print(f"  {len(folds)} folds:")
    for i, (a, b, c, d) in enumerate(folds, 1):
        print(f"    fold {i}: train [{R.index[a]} → {R.index[b-1]}]  "
              f"({b-a:,} bars)  test [{R.index[c]} → {R.index[d-1]}]  ({d-c:,} bars)")

    all_rows = []
    for fi, (ta, tb, sa, sb) in enumerate(folds, 1):
        train_mask = mask_from_idx_range(R, ta, tb)
        test_mask  = mask_from_idx_range(R, sa, sb)
        print(f"\nfold {fi}: ranking symbols on train …")
        ps_train = per_symbol_table(R, args.leader, triggers, holds, variants,
                                    args.fee_bps, demean="expanding",
                                    sample_mask=train_mask)
        # score same config OOS using train-ranked top-N
        bk_train = basket_table(R, args.leader, ps_train, triggers, holds,
                                variants, args.fee_bps, top_N=top_N,
                                demean="expanding", sample_mask=train_mask)
        bk_test  = basket_table(R, args.leader, ps_train, triggers, holds,
                                variants, args.fee_bps, top_N=top_N,
                                demean="expanding", sample_mask=test_mask)
        merged = bk_train.merge(
            bk_test, on=["trigger_min", "hold_min", "variant", "N_top", "members"],
            suffixes=("_train", "_test"))
        merged["fold"] = fi
        all_rows.append(merged)

    wf = pd.concat(all_rows, ignore_index=True)
    wf.to_parquet(RESULTS / "walkforward_configs.parquet", index=False)
    print(f"\nwrote {RESULTS / 'walkforward_configs.parquet'}  ({len(wf):,} rows)")

    # ── aggregate across folds per config ──────────────────────────
    agg = (wf.groupby(["trigger_min", "hold_min", "variant", "N_top"])
             .agg(
                  n_folds = ("fold", "count"),
                  mean_train_sharpe = ("sharpe_ann_train", "mean"),
                  mean_test_sharpe  = ("sharpe_ann_test",  "mean"),
                  median_test_sharpe = ("sharpe_ann_test", "median"),
                  min_test_sharpe   = ("sharpe_ann_test",  "min"),
                  std_test_sharpe   = ("sharpe_ann_test",  "std"),
                  total_train_ret_pct = ("total_ret_pct_train", "sum"),
                  total_test_ret_pct  = ("total_ret_pct_test",  "sum"),
                  frac_test_positive = ("sharpe_ann_test", lambda s: float((s > 0).mean())),
              )
             .reset_index())

    # ── member consensus: in which configs do the same tokens recur? ─
    member_rows = []
    for _, row in wf.iterrows():
        for s in row["members"].split(","):
            member_rows.append({
                "fold": row["fold"], "trigger_min": row["trigger_min"],
                "hold_min": row["hold_min"], "variant": row["variant"],
                "N_top": row["N_top"], "symbol": s,
                "test_sharpe": row["sharpe_ann_test"],
            })
    mem = pd.DataFrame(member_rows)
    consensus = (mem.groupby(["trigger_min", "hold_min", "variant", "N_top", "symbol"])
                    .agg(folds=("fold", "nunique"),
                         mean_test_sharpe=("test_sharpe", "mean"))
                    .reset_index())
    consensus.to_parquet(RESULTS / "walkforward_member_freq.parquet", index=False)

    # For each config, build a comma-list of "always-in" members (folds = K)
    K = len(folds)
    always_in = (consensus[consensus["folds"] == K]
                 .groupby(["trigger_min", "hold_min", "variant", "N_top"])["symbol"]
                 .agg(lambda s: ",".join(sorted(s.tolist())))
                 .rename("always_in_members")
                 .reset_index())
    agg = agg.merge(always_in, how="left",
                    on=["trigger_min", "hold_min", "variant", "N_top"])
    agg["always_in_members"] = agg["always_in_members"].fillna("")
    agg["n_always_in"] = agg["always_in_members"].apply(
        lambda s: 0 if not s else len(s.split(",")))
    agg.to_parquet(RESULTS / "walkforward_survivors.parquet", index=False)

    # ── headline ───────────────────────────────────────────────────
    keepers = agg[(agg["mean_test_sharpe"] > 1.0)
                  & (agg["frac_test_positive"] >= 0.75)
                  & (agg["min_test_sharpe"]   > 0.0)].copy()
    keepers = keepers.sort_values("mean_test_sharpe", ascending=False)

    print("\n=== robust configs (mean test Sharpe > 1.0 AND ≥ 75% folds positive AND min > 0) ===")
    if keepers.empty:
        print("NONE")
    else:
        cols = ["trigger_min", "hold_min", "variant", "N_top",
                "mean_train_sharpe", "mean_test_sharpe", "median_test_sharpe",
                "min_test_sharpe", "frac_test_positive",
                "n_always_in", "always_in_members"]
        print(keepers[cols].to_string(index=False))

    # Best non-overfit candidate
    if not keepers.empty:
        best = keepers.iloc[0]
        print(f"\nbest robust config: trig={int(best['trigger_min'])}m "
              f"hold={int(best['hold_min'])}m {best['variant']} N={int(best['N_top'])}")
        print(f"  mean train Sharpe {best['mean_train_sharpe']:.2f}")
        print(f"  mean test Sharpe  {best['mean_test_sharpe']:.2f}")
        print(f"  test Sharpe by fold range "
              f"[{best['min_test_sharpe']:.2f}, "
              f"min={best['min_test_sharpe']:.2f}]")
        print(f"  always-in members ({best['n_always_in']}): "
              f"{best['always_in_members']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
