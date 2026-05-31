#!/usr/bin/env python3
"""BTC lead-lag discovery study — premiumBook-style.

Replaces the simple per-asset Newey-West sweep in btc_leadlag.py with a
visual + statistical discovery workflow modeled on the premiumBook
notebook the user shared:

  * load aligned time series for the universe (1m log-returns, not
    Upbit premiums)
  * overlay-plot returns in plotnine
  * compute lag-correlation as the headline ('does r_X(t) react to
    r_BTC(t−k)?'); render as asset × lag heatmap
  * widen to cumulative predicted-move discovery: build the simplest
    long-only signal — 'when BTC moved up over the last k minutes, go
    long asset X for h minutes' — and report Sharpe + cumulative PnL

All plots go to results/leadlag_plots/*.png. All summary tables to
results/leadlag_*.parquet.
"""

from __future__ import annotations

import argparse
import os
import warnings
from pathlib import Path

import numpy as np
import pandas as pd
import plotnine as gg
from statsmodels.regression.linear_model import OLS
from statsmodels.tools.tools import add_constant

# Stop plotnine yelling about deprecated pd.melt(); keep stdout clean
warnings.filterwarnings("ignore", category=FutureWarning)
warnings.filterwarnings("ignore", category=UserWarning)

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
RESULTS = ROOT / "results"
PLOTS = RESULTS / "leadlag_plots"

LAGS_MIN = [1, 2, 3, 5, 10, 15, 30, 60, 120]
HOLD_MIN = [5, 15, 30, 60]
MOVE_QUANTILES = [0.90, 0.95, 0.99]


# ──────────────────────────────────────────────────────────────────────
# data loading
# ──────────────────────────────────────────────────────────────────────

def load_panel(symbols: list[str]) -> tuple[pd.DataFrame, pd.DataFrame]:
    """Returns (log-return panel, log-price panel)."""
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
    R = pd.concat(rs, axis=1).sort_index() if rs else pd.DataFrame()
    P = pd.concat(ps, axis=1).sort_index() if ps else pd.DataFrame()
    return R, P


# ──────────────────────────────────────────────────────────────────────
# discovery 1 — lag-correlation heatmap (the canonical lead-lag signature)
# ──────────────────────────────────────────────────────────────────────

def lag_corr_table(R: pd.DataFrame, leader: str = "BTCUSDT",
                   lags: list[int] = LAGS_MIN) -> pd.DataFrame:
    """corr(r_X(t), r_BTC(t − k)) for every (X, k)."""
    btc = R[leader]
    rows = []
    for k in lags:
        btc_lag = btc.shift(k)
        for sym in R.columns:
            if sym == leader:
                continue
            x = R[sym]
            df = pd.concat([x, btc_lag], axis=1).dropna()
            if len(df) < 1000:
                rows.append({"symbol": sym, "lag_min": k, "corr": np.nan, "n": len(df)})
                continue
            c = float(df.iloc[:, 0].corr(df.iloc[:, 1]))
            rows.append({"symbol": sym, "lag_min": k, "corr": c, "n": len(df)})
    return pd.DataFrame(rows)


def plot_lag_corr_heatmap(tbl: pd.DataFrame, out: Path,
                          title: str = "Lead-lag: corr(r_X(t), r_BTC(t−k))") -> None:
    # order rows by max |corr| across lags so the strongest leaders sit at top
    order = (tbl.assign(abs_corr=tbl["corr"].abs())
                .groupby("symbol")["abs_corr"].max()
                .sort_values(ascending=False).index.tolist())
    tbl = tbl.copy()
    tbl["symbol"] = pd.Categorical(tbl["symbol"], categories=order, ordered=True)
    tbl["lag_label"] = pd.Categorical(
        tbl["lag_min"].astype(str) + "m",
        categories=[f"{k}m" for k in sorted(tbl["lag_min"].unique())],
        ordered=True,
    )
    tbl["corr_lbl"] = tbl["corr"].round(3)
    p = (
        gg.ggplot(tbl, gg.aes(x="lag_label", y="symbol", fill="corr"))
        + gg.geom_tile()
        + gg.geom_text(gg.aes(label="corr_lbl"), size=6)
        + gg.scale_fill_gradient2(low="#2c7bb6", mid="white", high="#d7191c",
                                  midpoint=0.0, limits=(-0.5, 0.5))
        + gg.labs(title=title, x="BTC lag k", y="asset")
        + gg.theme(figure_size=(10, max(4, 0.22 * tbl["symbol"].nunique())),
                   axis_text_x=gg.element_text(angle=0))
    )
    out.parent.mkdir(parents=True, exist_ok=True)
    p.save(out, dpi=120, verbose=False)


# ──────────────────────────────────────────────────────────────────────
# discovery 2 — Newey-West t-stats on the lag regressions (formal version)
# ──────────────────────────────────────────────────────────────────────

def lag_regression_table(R: pd.DataFrame, leader: str = "BTCUSDT",
                         lags: list[int] = LAGS_MIN) -> pd.DataFrame:
    btc = R[leader]
    rows = []
    for k in lags:
        x = btc.shift(k)
        for sym in R.columns:
            if sym == leader:
                continue
            df = pd.concat([R[sym].rename("y"), x.rename("x")], axis=1).dropna()
            if len(df) < 500:
                continue
            X = add_constant(df["x"].values, has_constant="add")
            res = OLS(df["y"].values, X).fit(
                cov_type="HAC", cov_kwds={"maxlags": max(k, 1)}
            )
            rows.append({
                "symbol": sym, "lag_min": k,
                "n": len(df),
                "beta":    float(res.params[1]),
                "t_stat":  float(res.tvalues[1]),
                "alpha":   float(res.params[0]),
                "alpha_t": float(res.tvalues[0]),
                "r_squared": float(res.rsquared),
            })
    return pd.DataFrame(rows)


# ──────────────────────────────────────────────────────────────────────
# discovery 3 — sign-conditional response (premiumBook plot-overlay style)
# ──────────────────────────────────────────────────────────────────────

def event_study_curve(R: pd.DataFrame, leader: str,
                      threshold_q: float = 0.95, max_minute: int = 60,
                      direction: str = "up") -> pd.DataFrame:
    """Avg cumulative return of every non-leader asset over [0, max_minute]
    following a leader move at t=0 whose 1m return is above the
    `threshold_q` quantile in magnitude.

    direction ∈ {"up", "down"} — fixes the sign of the trigger.
    """
    btc = R[leader].dropna()
    abs_thr = btc.abs().quantile(threshold_q)
    if direction == "up":
        events = btc[btc >= abs_thr].index
    elif direction == "down":
        events = btc[btc <= -abs_thr].index
    else:
        raise ValueError(direction)

    rows = []
    other_syms = [c for c in R.columns if c != leader]
    for sym in other_syms:
        x = R[sym]
        # event-time matrix: rows = events, cols = minute offset
        offsets = pd.timedelta_range("0min", periods=max_minute + 1, freq="min")
        mat = np.full((len(events), max_minute + 1), np.nan)
        for i, t0 in enumerate(events):
            w = x.loc[t0: t0 + pd.Timedelta(minutes=max_minute)]
            cum = w.cumsum()
            v = cum.values
            mat[i, : len(v)] = v
        mean_path = np.nanmean(mat, axis=0)
        n_eff = np.sum(~np.isnan(mat[:, 0]))
        for m, val in enumerate(mean_path):
            rows.append({"symbol": sym, "minute": m, "cum_ret": float(val),
                         "n_events": int(n_eff),
                         "direction": direction, "q": threshold_q})
    return pd.DataFrame(rows)


def plot_event_curves(curves_up: pd.DataFrame, curves_dn: pd.DataFrame,
                      out: Path, n_show: int = 12) -> None:
    """Overlay-style plot — one panel per direction, one line per asset
    (top-N by abs cumulative response at the longest horizon)."""
    df = pd.concat([curves_up, curves_dn], ignore_index=True)
    # score by abs cum return at max minute, average across directions
    end = df["minute"].max()
    score = (df[df["minute"] == end].assign(absc=df["cum_ret"].abs())
                                    .groupby("symbol")["absc"].mean()
                                    .sort_values(ascending=False))
    top = score.head(n_show).index.tolist()
    df = df[df["symbol"].isin(top)].copy()
    df["symbol"] = pd.Categorical(df["symbol"], categories=top, ordered=True)
    df["cum_pct"] = df["cum_ret"] * 100.0
    df["dir"] = df["direction"].map({"up": "BTC up move", "down": "BTC down move"})
    p = (
        gg.ggplot(df, gg.aes(x="minute", y="cum_pct", color="symbol"))
        + gg.geom_line(size=0.8)
        + gg.geom_hline(yintercept=0, linetype="dashed", alpha=0.4)
        + gg.facet_wrap("~ dir")
        + gg.labs(title=f"Event-study: average cum-return after extreme BTC move "
                        f"(top {n_show} responders)",
                  x="minutes after event", y="mean cum return (%)")
        + gg.theme(figure_size=(12, 5))
    )
    out.parent.mkdir(parents=True, exist_ok=True)
    p.save(out, dpi=120, verbose=False)


# ──────────────────────────────────────────────────────────────────────
# discovery 4 — the simplest tradable signal that falls out
# ──────────────────────────────────────────────────────────────────────

def signal_pnl_table(R: pd.DataFrame, leader: str = "BTCUSDT",
                     trigger_minutes: list[int] = (5, 15, 30),
                     hold_minutes: list[int] = (5, 15, 30, 60),
                     fee_bps_rt: float = 4.0,
                     q_threshold: float = 0.95) -> pd.DataFrame:
    """For each (asset, trigger_window, hold_window):
       * Compute rolling BTC return over the last `trigger_minutes`.
       * Take its sign on events where |BTC roll-ret| ≥ q_threshold.
       * Enter the SAME sign on the asset, hold for `hold_minutes`.
       * Score: # trades, hit rate, mean return, total return, Sharpe ann.
    """
    btc = R[leader]
    rows = []
    fee = fee_bps_rt / 1e4
    for trig in trigger_minutes:
        roll = btc.rolling(trig, min_periods=trig).sum()
        thr = roll.abs().quantile(q_threshold)
        sig = np.sign(roll).where(roll.abs() >= thr, 0).fillna(0)
        events = sig[sig != 0]
        for hold in hold_minutes:
            for sym in R.columns:
                if sym == leader:
                    continue
                x = R[sym]
                # Forward return over the next `hold` bars (sum of 1m log-rets)
                fwd = x.rolling(hold, min_periods=hold).sum().shift(-hold)
                trade_ret = (events * fwd).dropna()
                if len(trade_ret) < 30:
                    continue
                pnl = trade_ret - fee
                hit = float((pnl > 0).mean())
                # Daily Sharpe — bucket by date, sum pnl per day
                daily = pnl.groupby(pnl.index.date).sum()
                sd = daily.std()
                sharpe = float(daily.mean() / sd * np.sqrt(365)) if sd > 0 else 0.0
                rows.append({
                    "symbol": sym, "trigger_min": trig, "hold_min": hold,
                    "n_trades": int(len(pnl)),
                    "hit_rate": hit,
                    "mean_ret_bps": float(pnl.mean() * 1e4),
                    "total_ret_pct": float(pnl.sum() * 100.0),
                    "sharpe_ann": sharpe,
                })
    return pd.DataFrame(rows)


def plot_signal_heatmap(sig: pd.DataFrame, metric: str, out: Path,
                        title: str) -> None:
    # Pick a fixed hold horizon to keep the heatmap readable; produce one
    # heatmap per hold.
    holds = sorted(sig["hold_min"].unique())
    for hold in holds:
        d = sig[sig["hold_min"] == hold].copy()
        if d.empty: continue
        order = d.groupby("symbol")[metric].max().sort_values(ascending=False).index.tolist()
        d["symbol"] = pd.Categorical(d["symbol"], categories=order, ordered=True)
        d["trigger_min_lbl"] = pd.Categorical(
            d["trigger_min"].astype(str) + "m",
            categories=[f"{k}m" for k in sorted(d['trigger_min'].unique())],
            ordered=True,
        )
        d["lbl"] = d[metric].round(2)
        p = (
            gg.ggplot(d, gg.aes(x="trigger_min_lbl", y="symbol", fill=metric))
            + gg.geom_tile()
            + gg.geom_text(gg.aes(label="lbl"), size=6)
            + gg.scale_fill_gradient2(low="#2c7bb6", mid="white", high="#d7191c",
                                      midpoint=0.0)
            + gg.labs(title=f"{title} (hold={hold}m)", x="trigger window", y="asset")
            + gg.theme(figure_size=(8, max(4, 0.22 * d["symbol"].nunique())))
        )
        out_p = out.with_name(out.stem + f"_hold{hold}m.png")
        p.save(out_p, dpi=120, verbose=False)


# ──────────────────────────────────────────────────────────────────────
# entry point
# ──────────────────────────────────────────────────────────────────────

def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", type=str, default=None)
    ap.add_argument("--max-symbols", type=int, default=80,
                    help="cap for heatmap readability")
    ap.add_argument("--leader", type=str, default="BTCUSDT")
    ap.add_argument("--fee-bps", type=float, default=4.0)
    args = ap.parse_args()

    if args.symbols:
        syms = [s.strip().upper() for s in args.symbols.split(",") if s.strip()]
    else:
        syms = sorted(p.stem for p in KLINE_DIR.glob("*.parquet"))
    if args.leader not in syms:
        print(f"leader {args.leader} not present in {KLINE_DIR}")
        return 2
    if args.max_symbols:
        # keep leader + top-N by file size (proxy for liquidity / completeness)
        others = [s for s in syms if s != args.leader]
        others.sort(key=lambda s: -(KLINE_DIR / f"{s}.parquet").stat().st_size)
        syms = [args.leader] + others[: args.max_symbols]

    RESULTS.mkdir(parents=True, exist_ok=True)
    PLOTS.mkdir(parents=True, exist_ok=True)

    print(f"loading panel for {len(syms)} symbols …")
    R, P = load_panel(syms)
    print(f"  panel shape R={R.shape}")

    # 1. lag-corr heatmap
    print("1. lag-corr table …")
    lc = lag_corr_table(R, leader=args.leader)
    lc.to_parquet(RESULTS / "leadlag_corr.parquet", index=False)
    plot_lag_corr_heatmap(lc, PLOTS / "01_lagcorr_heatmap.png")
    top_corr = (lc.assign(absc=lc["corr"].abs())
                  .sort_values("absc", ascending=False).head(15))
    print(top_corr[["symbol", "lag_min", "corr", "n"]].to_string(index=False))

    # 2. Newey-West regression t-stats
    print("\n2. Newey-West HAC regression …")
    reg = lag_regression_table(R, leader=args.leader)
    reg.to_parquet(RESULTS / "leadlag_regression.parquet", index=False)
    print(reg.assign(abs_t=reg["t_stat"].abs())
          .sort_values("abs_t", ascending=False)
          .head(15)[["symbol", "lag_min", "beta", "t_stat", "r_squared", "n"]]
          .to_string(index=False))

    # 3. event-study curves (BTC up / down extreme moves)
    print("\n3. event-study curves (q=0.95 BTC moves) …")
    cup = event_study_curve(R, args.leader, threshold_q=0.95, direction="up")
    cdn = event_study_curve(R, args.leader, threshold_q=0.95, direction="down")
    pd.concat([cup, cdn], ignore_index=True).to_parquet(
        RESULTS / "leadlag_event_study.parquet", index=False)
    plot_event_curves(cup, cdn, PLOTS / "02_event_study_overlay.png")

    # 4. tradable signal table + heatmap
    print("\n4. simplest tradable signal — rolling-BTC threshold → hold …")
    sig = signal_pnl_table(R, leader=args.leader, fee_bps_rt=args.fee_bps)
    sig.to_parquet(RESULTS / "leadlag_signal.parquet", index=False)
    print(sig.sort_values("sharpe_ann", ascending=False)
          .head(20)[["symbol", "trigger_min", "hold_min", "n_trades",
                     "hit_rate", "mean_ret_bps", "total_ret_pct", "sharpe_ann"]]
          .to_string(index=False))
    plot_signal_heatmap(sig, "sharpe_ann", PLOTS / "03_signal_sharpe.png",
                        title="Daily-Sharpe of BTC-lag signal × asset × trigger window")
    plot_signal_heatmap(sig, "total_ret_pct", PLOTS / "04_signal_totalret.png",
                        title="Total log-return % of BTC-lag signal")

    print(f"\nall plots → {PLOTS}")
    print(f"all tables → {RESULTS}/leadlag_*.parquet")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
