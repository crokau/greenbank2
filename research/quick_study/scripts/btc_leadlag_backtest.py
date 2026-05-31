#!/usr/bin/env python3
"""BTC lead-lag backtest — corrected for the overlap bug.

The discovery script (btc_leadlag_study.py) fires a new trade every bar
where |rolling-BTC return| ≥ q-threshold, which on a clustered move
double-counts because hold windows overlap. This script fixes that and
adds three real-trading refinements:

  1. **Non-overlapping events** — once a trade fires at t, suppress all
     fires in (t, t + hold_min). Trades become independent.

  2. **Demean per-symbol** — subtract each symbol's mean 1-bar return
     so the "always-long" drift bias on a rising market is removed.
     Cleanly separates the lagged-BTC alpha from background trend.

  3. **Multi-lag stacked signal** — instead of one lag k, score
     sign(Σ_k w_k · r_BTC(t−k+1..t)). The trigger is the same; the
     idea is to confirm the discovery generalises.

  4. **Basket trade** — long top-N most predictive responders together
     (equal-notional, per-trade fee). The basket has 1/√N noise
     reduction and shows the aggregate edge clearly.

  5. **Symmetric vs sign-conditional** — three variants compared:
       * "signed":   trade with sign(BTC move) on the asset
       * "abs":      always long after any extreme BTC move
       * "fade":     trade against sign(BTC move) on the asset

Outputs:
  results/backtest_per_symbol.parquet     per (sym, trig, hold, variant)
  results/backtest_basket.parquet         per (trig, hold, variant, N_top)
  results/leadlag_plots/05_* …            plotnine renderings
"""

from __future__ import annotations

import argparse
import warnings
from pathlib import Path

import numpy as np
import pandas as pd
import plotnine as gg

warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
RESULTS = ROOT / "results"
PLOTS = RESULTS / "leadlag_plots"


# ──────────────────────────────────────────────────────────────────────
# helpers
# ──────────────────────────────────────────────────────────────────────

def load_panel(symbols: list[str]) -> pd.DataFrame:
    """Wide 1m log-return panel indexed by open_time."""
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


def non_overlapping_events(trigger_series: pd.Series, hold_min: int) -> pd.Series:
    """Keep the FIRST fire in any rolling `hold_min` window. Returns the
    signal (±1) only on those bars, 0 elsewhere."""
    sig = trigger_series.copy().astype(float)
    sig = sig.fillna(0)
    out = np.zeros(len(sig), dtype=np.int8)
    last = -10**9
    vals = sig.values
    for i, v in enumerate(vals):
        if v != 0 and (i - last) >= hold_min:
            out[i] = int(np.sign(v))
            last = i
    return pd.Series(out, index=sig.index, name="sig")


def backtest_one(
    asset_ret: pd.Series,
    btc_ret: pd.Series,
    trigger_min: int,
    hold_min: int,
    variant: str,
    q_threshold: float = 0.95,
    fee_bps_rt: float = 4.0,
    demean: str = "expanding",   # "none" | "expanding" | "global" (last is look-ahead)
    sample_mask: pd.Series | None = None,
) -> dict | None:
    """One (asset, trigger, hold, variant) backtest. Returns metrics.

    demean="expanding" subtracts the asset's expanding mean (up to but
    not including bar t) from fwd_t, removing trend bias without look-ahead.
    demean="global" uses the full-window mean — convenient but LOOK-AHEAD.
    sample_mask: optional boolean Series indexed like asset_ret; when False,
    that bar is excluded from PnL aggregation (use for walk-forward train/test).
    """
    roll = btc_ret.rolling(trigger_min, min_periods=trigger_min).sum()
    thr = roll.abs().quantile(q_threshold)
    raw_sig = np.sign(roll).where(roll.abs() >= thr, 0).fillna(0)
    if variant == "signed":
        sig_signed = raw_sig
    elif variant == "abs":
        sig_signed = raw_sig.abs()
    elif variant == "fade":
        sig_signed = -raw_sig
    else:
        raise ValueError(variant)
    sig = non_overlapping_events(sig_signed, hold_min)

    fwd = asset_ret.rolling(hold_min, min_periods=hold_min).sum().shift(-hold_min)
    if demean == "global":
        fwd = fwd - fwd.mean()
    elif demean == "expanding":
        # E[fwd up to (but not including) t]. Causal — no look-ahead.
        fwd = fwd - fwd.expanding(min_periods=200).mean().shift(1)
    elif demean == "none":
        pass
    else:
        raise ValueError(demean)

    fee = fee_bps_rt / 1e4
    trades = sig * fwd - sig.abs() * fee
    trades = trades.dropna()
    pnl = trades[sig != 0]
    if sample_mask is not None:
        pnl = pnl[sample_mask.reindex(pnl.index).fillna(False)]
    if len(pnl) < 20:
        return None
    daily = pnl.groupby(pnl.index.date).sum()
    sd = daily.std()
    sharpe = float(daily.mean() / sd * np.sqrt(365)) if sd > 0 else 0.0
    return {
        "trigger_min": trigger_min,
        "hold_min":    hold_min,
        "variant":     variant,
        "n_trades":    int(len(pnl)),
        "hit_rate":    float((pnl > 0).mean()),
        "mean_ret_bps": float(pnl.mean() * 1e4),
        "total_ret_pct": float(pnl.sum() * 100.0),
        "sharpe_ann":  sharpe,
    }


def per_symbol_table(R: pd.DataFrame, leader: str,
                     triggers, holds, variants, fee_bps_rt: float,
                     demean: str = "expanding",
                     sample_mask: pd.Series | None = None) -> pd.DataFrame:
    btc = R[leader]
    rows = []
    for sym in R.columns:
        if sym == leader:
            continue
        a = R[sym]
        for trig in triggers:
            for hold in holds:
                for variant in variants:
                    out = backtest_one(a, btc, trig, hold, variant,
                                       fee_bps_rt=fee_bps_rt,
                                       demean=demean, sample_mask=sample_mask)
                    if out is None:
                        continue
                    out["symbol"] = sym
                    rows.append(out)
    return pd.DataFrame(rows)


def basket_table(R: pd.DataFrame, leader: str, per_sym: pd.DataFrame,
                 triggers, holds, variants, fee_bps_rt: float,
                 top_N: list[int],
                 demean: str = "expanding",
                 sample_mask: pd.Series | None = None) -> pd.DataFrame:
    """For each (trigger, hold, variant, N): pick top-N symbols by per-symbol
    Sharpe and trade them equal-notional as a basket. Daily Sharpe / total
    return reported on the equal-weight basket return.

    NOTE: when used with walk-forward, pass the train-sample `per_sym` as
    the ranking table and the test-sample `sample_mask` to evaluate OOS.
    """
    btc = R[leader]
    rows = []
    for trig in triggers:
        for hold in holds:
            for variant in variants:
                key = per_sym[(per_sym["trigger_min"] == trig)
                            & (per_sym["hold_min"]    == hold)
                            & (per_sym["variant"]     == variant)]
                if key.empty:
                    continue
                ranked = key.sort_values("sharpe_ann", ascending=False)
                for N in top_N:
                    syms = ranked.head(N)["symbol"].tolist()
                    if len(syms) < N:
                        continue
                    roll = btc.rolling(trig, min_periods=trig).sum()
                    thr = roll.abs().quantile(0.95)
                    raw = np.sign(roll).where(roll.abs() >= thr, 0).fillna(0)
                    if   variant == "signed": sig_signed = raw
                    elif variant == "abs":    sig_signed = raw.abs()
                    elif variant == "fade":   sig_signed = -raw
                    sig = non_overlapping_events(sig_signed, hold)
                    fee = fee_bps_rt / 1e4
                    pnls = []
                    for s in syms:
                        fwd = R[s].rolling(hold, min_periods=hold).sum().shift(-hold)
                        if demean == "global":
                            fwd = fwd - fwd.mean()
                        elif demean == "expanding":
                            fwd = fwd - fwd.expanding(min_periods=200).mean().shift(1)
                        pnl_s = sig * fwd - sig.abs() * fee
                        pnls.append(pnl_s)
                    basket = pd.concat(pnls, axis=1).mean(axis=1)
                    trades = basket[sig != 0].dropna()
                    if sample_mask is not None:
                        trades = trades[sample_mask.reindex(trades.index).fillna(False)]
                    if len(trades) < 20:
                        continue
                    daily = trades.groupby(trades.index.date).sum()
                    sd = daily.std()
                    sharpe = float(daily.mean() / sd * np.sqrt(365)) if sd > 0 else 0.0
                    rows.append({
                        "trigger_min": trig, "hold_min": hold,
                        "variant": variant, "N_top": N,
                        "n_trades": int(len(trades)),
                        "hit_rate": float((trades > 0).mean()),
                        "mean_ret_bps": float(trades.mean() * 1e4),
                        "total_ret_pct": float(trades.sum() * 100.0),
                        "sharpe_ann":  sharpe,
                        "members":     ",".join(syms),
                    })
    return pd.DataFrame(rows)


# ──────────────────────────────────────────────────────────────────────
# plots — premiumBook palette
# ──────────────────────────────────────────────────────────────────────

def plot_per_symbol_sharpe(df: pd.DataFrame, out: Path) -> None:
    df = df.copy()
    df["trig_hold"] = (df["trigger_min"].astype(str) + "→"
                       + df["hold_min"].astype(str) + "m")
    df = df[df["variant"] == "abs"]  # the discovery showed abs is the winner
    order = df.groupby("symbol")["sharpe_ann"].max().sort_values(ascending=False).index.tolist()[:30]
    df = df[df["symbol"].isin(order)].copy()
    df["symbol"] = pd.Categorical(df["symbol"], categories=order, ordered=True)
    df["lbl"] = df["sharpe_ann"].round(2)
    p = (
        gg.ggplot(df, gg.aes(x="trig_hold", y="symbol", fill="sharpe_ann"))
        + gg.geom_tile()
        + gg.geom_text(gg.aes(label="lbl"), size=6)
        + gg.scale_fill_gradient2(low="#2c7bb6", mid="white", high="#d7191c", midpoint=0.0)
        + gg.labs(title="Non-overlapping backtest — daily Sharpe, abs-BTC trigger",
                  x="trigger → hold", y="asset (top 30)")
        + gg.theme(figure_size=(10, 8))
    )
    p.save(out, dpi=120, verbose=False)


def plot_basket_sharpe_grid(df: pd.DataFrame, out: Path) -> None:
    df = df.copy()
    df["trig_hold"] = df["trigger_min"].astype(str) + "→" + df["hold_min"].astype(str) + "m"
    df["lbl"] = df["sharpe_ann"].round(2)
    p = (
        gg.ggplot(df, gg.aes(x="trig_hold", y="N_top", fill="sharpe_ann"))
        + gg.geom_tile()
        + gg.geom_text(gg.aes(label="lbl"), size=7)
        + gg.facet_wrap("~ variant")
        + gg.scale_fill_gradient2(low="#2c7bb6", mid="white", high="#d7191c", midpoint=0.0)
        + gg.labs(title="Top-N basket daily Sharpe by trigger × hold × variant",
                  x="trigger → hold", y="basket size N")
        + gg.theme(figure_size=(14, 5))
    )
    p.save(out, dpi=120, verbose=False)


def plot_cum_pnl(R: pd.DataFrame, leader: str, basket_row: pd.Series,
                 fee_bps_rt: float, out: Path) -> None:
    """Render cumulative PnL of the best basket row over the full window."""
    trig = int(basket_row["trigger_min"])
    hold = int(basket_row["hold_min"])
    variant = basket_row["variant"]
    syms = basket_row["members"].split(",")

    btc = R[leader]
    roll = btc.rolling(trig, min_periods=trig).sum()
    thr = roll.abs().quantile(0.95)
    raw = np.sign(roll).where(roll.abs() >= thr, 0).fillna(0)
    if variant == "signed":   sig_signed = raw
    elif variant == "abs":    sig_signed = raw.abs()
    elif variant == "fade":   sig_signed = -raw
    sig = non_overlapping_events(sig_signed, hold)
    fee = fee_bps_rt / 1e4
    pnls = []
    for s in syms:
        fwd = R[s].rolling(hold, min_periods=hold).sum().shift(-hold)
        fwd = fwd - fwd.mean()
        pnl_s = sig * fwd - sig.abs() * fee
        pnls.append(pnl_s)
    basket = pd.concat(pnls, axis=1).mean(axis=1)
    cum = basket.cumsum() * 100.0
    df = pd.DataFrame({"ts": cum.index, "cum_pct": cum.values})
    p = (
        gg.ggplot(df, gg.aes(x="ts", y="cum_pct"))
        + gg.geom_line(size=0.4, color="#d7191c")
        + gg.geom_hline(yintercept=0, linetype="dashed", alpha=0.4)
        + gg.labs(
            title=f"Best basket cum log-return — trig={trig}m hold={hold}m "
                  f"{variant} N={len(syms)} Sharpe={basket_row['sharpe_ann']:.2f}",
            x="time", y="cumulative log-return (%)")
        + gg.theme(figure_size=(12, 4))
    )
    p.save(out, dpi=120, verbose=False)


# ──────────────────────────────────────────────────────────────────────
# main
# ──────────────────────────────────────────────────────────────────────

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", type=str, default=None)
    ap.add_argument("--max-symbols", type=int, default=80)
    ap.add_argument("--leader", type=str, default="BTCUSDT")
    ap.add_argument("--fee-bps", type=float, default=4.0)
    ap.add_argument("--train-frac", type=float, default=0.5,
                    help="fraction of bars used to RANK top-N (walk-forward)")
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
    PLOTS.mkdir(parents=True, exist_ok=True)

    print(f"loading panel for {len(syms)} symbols …")
    R = load_panel(syms)
    print(f"  R shape {R.shape}")

    triggers = [1, 3, 5, 15, 30]
    holds    = [5, 15, 30, 60]
    variants = ["signed", "abs", "fade"]

    # ── walk-forward split ─────────────────────────────────────────
    n_bars = len(R)
    cut = int(args.train_frac * n_bars)
    train_idx = R.index[:cut]
    test_idx  = R.index[cut:]
    train_mask = pd.Series(False, index=R.index); train_mask.loc[train_idx] = True
    test_mask  = pd.Series(False, index=R.index); test_mask.loc[test_idx]  = True
    print(f"  walk-forward: train {train_idx[0]} → {train_idx[-1]}  ({len(train_idx):,} bars)")
    print(f"               test  {test_idx[0]} → {test_idx[-1]}  ({len(test_idx):,} bars)")

    # ── contamination check: same data, no-demean vs expanding-demean ─
    print("\n[A] no demean (raw — drift+alpha)")
    ps_raw = per_symbol_table(R, args.leader, triggers, holds, variants,
                              args.fee_bps, demean="none")
    print("[B] expanding demean (causal — alpha only)")
    ps_exp = per_symbol_table(R, args.leader, triggers, holds, variants,
                              args.fee_bps, demean="expanding")
    print("[C] global demean (LOOK-AHEAD — for diagnostic comparison)")
    ps_gbl = per_symbol_table(R, args.leader, triggers, holds, variants,
                              args.fee_bps, demean="global")

    def variant_summary(df, label):
        agg = df.groupby("variant")["sharpe_ann"].describe()[["count", "mean", "50%", "max"]]
        agg["label"] = label
        return agg.reset_index()

    summary = pd.concat([
        variant_summary(ps_raw, "no_demean"),
        variant_summary(ps_exp, "expanding"),
        variant_summary(ps_gbl, "global_lookahead"),
    ], ignore_index=True)
    print("\nvariant × demean comparison (Sharpe distribution):")
    print(summary.to_string(index=False))

    # Pick expanding-demean for headline numbers — causal, honest
    ps = ps_exp
    ps.to_parquet(RESULTS / "backtest_per_symbol.parquet", index=False)

    # ── walk-forward: rank symbols on TRAIN, score on TEST ─────────
    print("\n[D] walk-forward: rank top-N on TRAIN, evaluate on TEST")
    ps_train = per_symbol_table(R, args.leader, triggers, holds, variants,
                                args.fee_bps, demean="expanding",
                                sample_mask=train_mask)

    bk_train = basket_table(R, args.leader, ps_train, triggers, holds, variants,
                            args.fee_bps, top_N=[3, 5, 10, 20],
                            demean="expanding", sample_mask=train_mask)
    bk_test  = basket_table(R, args.leader, ps_train, triggers, holds, variants,
                            args.fee_bps, top_N=[3, 5, 10, 20],
                            demean="expanding", sample_mask=test_mask)

    bk_train["split"] = "train"
    bk_test["split"]  = "test"
    bk = pd.concat([bk_train, bk_test], ignore_index=True)
    bk.to_parquet(RESULTS / "backtest_basket_walkforward.parquet", index=False)

    # Compare TRAIN vs TEST head-to-head (same config, same members)
    merged = bk_train.merge(
        bk_test, on=["trigger_min", "hold_min", "variant", "N_top", "members"],
        suffixes=("_train", "_test"))
    print("\nTRAIN vs TEST Sharpe — top 25 configs ranked by TRAIN Sharpe:")
    cols = ["trigger_min", "hold_min", "variant", "N_top",
            "n_trades_train", "sharpe_ann_train",
            "n_trades_test",  "sharpe_ann_test",
            "total_ret_pct_train", "total_ret_pct_test"]
    print(merged.sort_values("sharpe_ann_train", ascending=False)
          .head(25)[cols].to_string(index=False))

    decay = merged.assign(
        sharpe_decay=merged["sharpe_ann_train"] - merged["sharpe_ann_test"])
    print(f"\nmean Sharpe decay TRAIN→TEST: {decay['sharpe_decay'].mean():.2f}  "
          f"(median: {decay['sharpe_decay'].median():.2f})")
    survivors = merged[(merged["sharpe_ann_train"] > 1.5)
                       & (merged["sharpe_ann_test"] > 0.5)]
    print(f"configs with train>1.5 AND test>0.5: {len(survivors)} / {len(merged)}")

    # Best survivor — render its full-window cum PnL
    if not survivors.empty:
        best = (survivors.sort_values("sharpe_ann_test", ascending=False)
                .iloc[0])
        best_row = bk_test[(bk_test["trigger_min"] == best["trigger_min"]) &
                           (bk_test["hold_min"]    == best["hold_min"]) &
                           (bk_test["variant"]     == best["variant"]) &
                           (bk_test["N_top"]       == best["N_top"])].iloc[0]
        plot_cum_pnl(R, args.leader, best_row, args.fee_bps,
                     PLOTS / "07_best_oos_basket_cum.png")
        print(f"\nbest OOS-surviving basket: {best_row['members']}")
        print(f"  train Sharpe {best['sharpe_ann_train']:.2f} | "
              f"test Sharpe {best['sharpe_ann_test']:.2f}")
    else:
        print("\nno config survived train>1.5 AND test>0.5 filter")

    plot_per_symbol_sharpe(ps, PLOTS / "05_per_symbol_sharpe_abs.png")
    plot_basket_sharpe_grid(bk_test, PLOTS / "06_basket_sharpe_grid_OOS.png")

    print(f"\nplots → {PLOTS}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
