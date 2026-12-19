"""
strategies/research/hype_purrdat_premium_book.py
================================================

Premium-book notebook — HYPE → xyz:PURRDAT tick-level lead-lag trade.

Thesis
------
HYPE (main HL) Granger-causes PURRDAT (xyz:PURRDAT). Granger F-stats
massively significant at every lag 1..30 min, reverse direction null.
Contemporaneous corr at 1-min bars is only 0.34 → most of the info
transmission happens within a minute. We need tick resolution.

We treat HYPE as the "primary" / fast-updating reference and PURRDAT
as the "secondary" / slow-following derivative. At every tick we
construct a **premium book**: the live deviation of PURRDAT's last
trade price from its "implied fair value" inferred from HYPE.

  implied_purr_t  = exp( α + β · log(HYPE_last_t) )
  premium_t       = log(PURRDAT_last_t) - log(implied_purr_t)
                  = log(PURRDAT_last_t) - α - β · log(HYPE_last_t)

When |premium| > threshold, PURRDAT is "stale" relative to where HYPE
says it should be. The position: trade PURRDAT in the direction that
closes the premium toward zero.

Exit: when premium crosses zero (or some small inside band) OR
       max_hold elapsed.

Why this should work (when 1-min lead-lag didn't show up)
---------------------------------------------------------
1-min bars aggregate all the prints in each minute. If HYPE prints
at second 0 and PURRDAT prints at second 30, both end up in the same
1-min bin — there's no "lag" visible because we averaged over it.

At tick level we keep both clocks distinct. A HYPE move at second 0
updates implied-PURRDAT immediately; the actual PURRDAT print might
not happen until second 30 (or later if it's off-session). During
that interval the premium widens, and we can enter at second 5 once
the move is confirmed.

Notebook structure
------------------
[1]   Load full tick data, summary stats
[2]   Rolling β / α estimation (cointegration coefficient)
[3]   Construct the premium book (tick-by-tick)
[4]   Distribution of |premium| and persistence
[5]   Empirical lead-lag at second resolution
[6]   Strategy backtest: signal = premium-threshold crossing
[7]   PnL, fees, slippage, walk-forward
[8]   Output: trade log, equity curve, per-day breakdown
"""

from pathlib import Path
import os
import sys
import warnings
from dataclasses import dataclass, field
from datetime import datetime, timezone

import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from statsmodels.regression.linear_model import OLS
import statsmodels.api as sm

warnings.filterwarnings("ignore")

SRC = "/tmp/purrdat_hype_full.csv"
OUT = str(Path(__file__).resolve().parents[2] / "results/purrdat_hype_book")
os.makedirs(OUT, exist_ok=True)


# ─── [1] LOAD ─────────────────────────────────────────────────────────

def load():
    df = pd.read_csv(SRC, dtype={"ts_ms": np.int64, "coin": "category",
                                  "price": np.float64, "size": np.float64,
                                  "side": "category"})
    # Filter to PURRDAT lifetime
    purr_t = df.loc[df.coin == "xyz:PURRDAT", "ts_ms"]
    df = df[(df.ts_ms >= purr_t.min()) & (df.ts_ms <= purr_t.max())]
    df = df.sort_values("ts_ms").reset_index(drop=True)
    df["dt"] = pd.to_datetime(df["ts_ms"], unit="ms", utc=True)
    return df


# ─── [2] ROLLING β/α via OLS on a long warmup window ──────────────────

def estimate_alpha_beta(df, warmup_secs=3600):
    """Fit log(PURR) = α + β·log(HYPE) on the first `warmup_secs` of data
    using both venues' contemporaneous last-prices forward-filled to 1-sec."""
    t0 = df.ts_ms.min()
    t_end = t0 + warmup_secs * 1000
    sub = df[df.ts_ms <= t_end].copy()
    # Build aligned series on 1s grid
    g = pd.DataFrame(index=pd.RangeIndex(0))  # will populate
    g_idx = pd.date_range(pd.to_datetime(t0, unit="ms", utc=True),
                          pd.to_datetime(t_end, unit="ms", utc=True),
                          freq="1s")
    # Multiple fills can share a millisecond — keep the LAST one
    s_hype = (sub[sub.coin == "HYPE"].set_index("dt")["price"]
              .groupby(level=0).last().reindex(g_idx, method="ffill"))
    s_purr = (sub[sub.coin == "xyz:PURRDAT"].set_index("dt")["price"]
              .groupby(level=0).last().reindex(g_idx, method="ffill"))
    aligned = pd.concat({"h": s_hype, "p": s_purr}, axis=1).dropna()
    X = sm.add_constant(np.log(aligned["h"]))
    fit = OLS(np.log(aligned["p"]), X).fit()
    return float(fit.params["const"]), float(fit.params["h"]), float(fit.rsquared)


# ─── [3] PREMIUM BOOK ─────────────────────────────────────────────────

def build_premium_book(df, beta, ewma_alpha=0.001):
    """Walk every tick chronologically. Maintain last HYPE / last PURR.
    Spread_t = log(PURR_t) - β·log(HYPE_t). The equilibrium α_t drifts,
    so we estimate it as an EWMA of the spread series. The trade signal
    is the residual spread − α_t, which IS the deviation from the
    slow-moving equilibrium (zero-mean by construction at long horizons).
    """
    n = len(df)
    coin = df["coin"].to_numpy()
    price = df["price"].to_numpy()
    ts = df["ts_ms"].to_numpy()

    hype_px = np.empty(n)
    purr_px = np.empty(n)
    last_h, last_p = np.nan, np.nan
    is_hype = np.empty(n, dtype=bool)
    for i in range(n):
        if coin[i] == "HYPE":
            last_h = price[i]; is_hype[i] = True
        else:
            last_p = price[i]; is_hype[i] = False
        hype_px[i] = last_h
        purr_px[i] = last_p

    mask = ~(np.isnan(hype_px) | np.isnan(purr_px))
    spread = np.log(purr_px[mask]) - beta * np.log(hype_px[mask])

    # EWMA equilibrium — adapts to slow α drift
    alpha_t = np.empty(len(spread))
    a = spread[0]
    for i, s in enumerate(spread):
        a = (1 - ewma_alpha) * a + ewma_alpha * s
        alpha_t[i] = a
    premium = spread - alpha_t

    out = pd.DataFrame({
        "ts_ms": ts[mask],
        "hype_px": hype_px[mask],
        "purr_px": purr_px[mask],
        "spread": spread,
        "alpha_t": alpha_t,
        "premium": premium,
        "is_hype_event": is_hype[mask],
    })
    out["dt"] = pd.to_datetime(out["ts_ms"], unit="ms", utc=True)
    return out


# ─── [4] EMPIRICAL LEAD-LAG AT SECOND RESOLUTION ──────────────────────

def lead_lag_seconds(book, lags_sec=(0, 1, 2, 5, 10, 30, 60, 120, 300)):
    """How does Δlog(HYPE) over the last 60s predict Δlog(PURRDAT)
    over the next k seconds? Compute on a 1-second downsample."""
    s = book.set_index("dt").sort_index()
    s = s.groupby(level=0).last()  # dedup duplicate ms
    g = pd.date_range(s.index.min().floor("s"), s.index.max().ceil("s"), freq="1s")
    h = s["hype_px"].reindex(g, method="ffill")
    p = s["purr_px"].reindex(g, method="ffill")
    out = []
    ret_h_60 = np.log(h).diff(60)
    for k in lags_sec:
        # Δlog PURR over [t, t+60+k] minus [t-60, t] — measure forward response
        if k == 0:
            ret_p = np.log(p).diff(60)
        else:
            ret_p = (np.log(p.shift(-k)) - np.log(p.shift(-k+60)))
        df = pd.concat({"h": ret_h_60, "p": ret_p}, axis=1).dropna()
        if len(df) > 1000:
            c = df["h"].corr(df["p"])
            out.append((k, c, len(df)))
    return pd.DataFrame(out, columns=["lag_sec", "corr", "n"])


# ─── [5] STRATEGY ─────────────────────────────────────────────────────

@dataclass
class StratParams:
    # MAKER strategy params: post resting limits at implied fair ± offset.
    # PURRDAT swing hits our limit → we fill at OUR price (the limit), not the
    # spike's. Maker fee << taker; no latency penalty; no adverse slippage on entry.
    entry_offset: float = 0.005       # 0.5 % away from fair → resting limit prices
    exit_offset: float = 0.001        # bracket: exit at fair ± 0.1 %
    min_hold_sec: int = 5
    max_hold_sec: int = 600
    target_vol_usd: float = 10_000.0
    notional_cap: float = 100_000.0
    maker_fee_bps_per_leg: float = 1.5   # HL maker (entry)
    taker_fee_bps_per_leg: float = 4.5   # HL taker (timeout exit only)
    fill_prob: float = 0.4              # probability of fill when PURRDAT print
                                        # crosses our limit (queue priority haircut)
    cancel_replace_lag_ms: int = 200    # how long until cancelled limit is gone
                                        # OR new limit becomes effective
    # Anti-adverse-selection: don't post limits when HYPE is moving fast.
    # If HYPE moved more than `momentum_pct` over the last `momentum_window_ms`
    # then withdraw limits — we'd be adverse-selected by traders catching the
    # HYPE info before we can cancel.
    momentum_window_ms: int = 30_000    # 30s window
    momentum_pct: float = 0.003         # 0.3% HYPE move → withdraw


@dataclass
class TradeRec:
    entry_ts: int
    exit_ts: int
    entry_premium: float
    exit_premium: float
    entry_purr_px: float
    exit_purr_px: float
    notional: float
    side: str       # "long" or "short" of PURRDAT
    gross: float
    fee: float
    slip: float
    pnl: float
    timed_out: bool


def backtest_purr_only(book, params: StratParams):
    """MAKER strategy on PURRDAT.

    Mechanism:
      - At every event, compute implied_purr from latest HYPE: F_t = exp(α_t + β·log(HYPE_t))
      - Maintain TWO virtual resting limits on PURRDAT:
            BUY at  F_t × (1 − entry_offset)   ← catches downside swings
            SELL at F_t × (1 + entry_offset)   ← catches upside swings
      - When PURRDAT prints at price P_t:
            if P_t ≤ BUY_limit  → we may fill the buy (with fill_prob)
            if P_t ≥ SELL_limit → we may fill the sell
      - Filled at OUR limit price, not the print price — that's the key.
      - On fill, post the OPPOSITE-side limit at F_t (the fair value) as the
        bracket exit. Also enforce max_hold; if reached, exit as TAKER.

    Cancel-replace lag: when HYPE moves, our limits need updating. We model a
    cancel_replace_lag_ms during which the OLD limits are still live (potential
    adverse fill). This is the real maker risk — getting picked off when HYPE
    moves but we haven't repositioned yet.
    """
    pts = book.to_dict("records")
    n = len(pts)
    trades = []

    # Inventory state
    in_pos = False
    side = ""               # "long" or "short"
    entry_ts = 0
    entry_px = 0.0
    notional = 0.0

    # Vol tracking for sizing
    premium_window = []
    window_n = 600

    # Current desired limit prices (BUY low, SELL high). They are derived from
    # implied_fair = F_t. Modeling cancel-replace lag: the "active" limits are
    # those that were valid lag_ms ago.
    pending_buy_px = None
    pending_sell_px = None
    pending_at_ts = 0       # when the pending was set
    active_buy_px = None    # what's actually resting in book right now
    active_sell_px = None
    active_at_ts = 0

    import random
    from collections import deque
    random.seed(42)

    # Track HYPE price history for momentum filter
    hype_history = deque()  # (ts, hype_px) entries within momentum_window_ms

    for i, ev in enumerate(pts):
        ts = ev["ts_ms"]
        prem = ev["premium"]
        # Implied fair value of PURRDAT given current HYPE
        # F = purr_px × exp(-premium)  (because premium = log(purr) - log(F))
        F = ev["purr_px"] * np.exp(-prem)
        prem_track = prem
        premium_window.append(prem_track)
        if len(premium_window) > window_n:
            premium_window = premium_window[-window_n:]

        # Update HYPE history and compute momentum
        if ev["is_hype_event"]:
            hype_history.append((ts, ev["hype_px"]))
        while hype_history and ts - hype_history[0][0] > params.momentum_window_ms:
            hype_history.popleft()
        hype_in_momentum = False
        if len(hype_history) >= 2:
            h_lo = hype_history[0][1]
            h_hi = ev["hype_px"]
            hype_move = abs(np.log(h_hi / h_lo))
            hype_in_momentum = hype_move >= params.momentum_pct

        # Update pending limits based on current F.
        # WITHDRAW (set to None) if HYPE momentum is too hot — we don't want
        # to be adverse-selected by traders front-running PURRDAT before we
        # can cancel.
        if hype_in_momentum:
            new_buy = None
            new_sell = None
        elif not in_pos:
            new_buy = F * (1 - params.entry_offset)
            new_sell = F * (1 + params.entry_offset)
        elif side == "long":
            new_buy = None
            new_sell = F * (1 + params.exit_offset)
        else:  # short
            new_buy = F * (1 - params.exit_offset)
            new_sell = None

        # Promote pending → active after cancel_replace_lag_ms.
        if ts - pending_at_ts >= params.cancel_replace_lag_ms:
            active_buy_px = pending_buy_px
            active_sell_px = pending_sell_px
            active_at_ts = pending_at_ts
        # If the desired limits changed, queue them as new pendings.
        if new_buy != pending_buy_px or new_sell != pending_sell_px:
            pending_buy_px = new_buy
            pending_sell_px = new_sell
            pending_at_ts = ts

        # Only PURRDAT prints can fill us
        if ev["is_hype_event"]:
            continue

        P = ev["purr_px"]

        # Check for fill on active limits
        filled = None
        if not in_pos:
            if active_buy_px is not None and P <= active_buy_px:
                # PURRDAT printed at or below our resting buy → potential long fill
                if random.random() < params.fill_prob:
                    filled = ("long", active_buy_px)
            elif active_sell_px is not None and P >= active_sell_px:
                if random.random() < params.fill_prob:
                    filled = ("short", active_sell_px)
            if filled is not None:
                side, fill_px = filled
                sd = float(np.std(premium_window)) if len(premium_window) >= 50 else 0
                if sd <= 0: continue
                notional = min(params.target_vol_usd / sd, params.notional_cap)
                entry_ts = ts
                entry_px = fill_px
                in_pos = True
        else:
            held_sec = (ts - entry_ts) / 1000
            if held_sec < params.min_hold_sec:
                continue

            # Check exit-bracket fills (also maker — opposite-side limit at F ± exit_offset)
            exit_filled = None
            if side == "long" and active_sell_px is not None and P >= active_sell_px:
                if random.random() < params.fill_prob:
                    exit_filled = (active_sell_px, False, "maker")
            elif side == "short" and active_buy_px is not None and P <= active_buy_px:
                if random.random() < params.fill_prob:
                    exit_filled = (active_buy_px, False, "maker")

            # Timeout — force exit as TAKER at current PURR print
            if exit_filled is None and held_sec >= params.max_hold_sec:
                exit_filled = (P, True, "taker")

            if exit_filled is not None:
                exit_px, timed_out, exec_type = exit_filled
                ret = (exit_px - entry_px) / entry_px
                gross = (ret if side == "long" else -ret) * notional
                # Entry was always maker. Exit is maker unless timeout.
                entry_fee = notional * params.maker_fee_bps_per_leg / 10_000
                if exec_type == "maker":
                    exit_fee = notional * params.maker_fee_bps_per_leg / 10_000
                    slip = 0.0
                else:
                    exit_fee = notional * params.taker_fee_bps_per_leg / 10_000
                    slip = notional * 5.0 / 10_000  # ~5 bps slip on taker exit
                pnl = gross - entry_fee - exit_fee - slip
                trades.append(TradeRec(
                    entry_ts=entry_ts, exit_ts=ts,
                    entry_premium=0.0, exit_premium=prem,
                    entry_purr_px=entry_px, exit_purr_px=exit_px,
                    notional=notional, side=side,
                    gross=gross, fee=(entry_fee + exit_fee), slip=slip, pnl=pnl,
                    timed_out=timed_out,
                ))
                in_pos = False
    return trades


# ─── [6] MAIN ─────────────────────────────────────────────────────────

def main():
    print("[1] loading full tick data …")
    df = load()
    print(f"    {len(df):,} fills total")
    print(f"    HYPE: {(df.coin == 'HYPE').sum():,}   "
          f"xyz:PURRDAT: {(df.coin == 'xyz:PURRDAT').sum():,}")
    print(f"    window: {df.dt.min()} → {df.dt.max()}")

    print("\n[2] estimating α, β from first hour of co-trading …")
    alpha, beta, r2 = estimate_alpha_beta(df, warmup_secs=3600)
    print(f"    log(PURR) = {alpha:+.4f} + {beta:.4f} · log(HYPE)   R² = {r2:.3f}")

    print("\n[3] building premium book at every tick (EWMA α_t adapts to drift) …")
    book = build_premium_book(df, beta=beta, ewma_alpha=0.0005)
    print(f"    {len(book):,} ticks with both sides defined")
    print(f"    premium: mean={book.premium.mean():+.4f}  "
          f"std={book.premium.std():.4f}  "
          f"p1={book.premium.quantile(0.01):+.3f}  "
          f"p99={book.premium.quantile(0.99):+.3f}")

    print("\n[4] empirical lead-lag (60s window forward by k seconds) …")
    ll = lead_lag_seconds(book)
    print(ll.to_string(index=False))

    print("\n[5] MAKER strategy backtest — resting limits at implied fair ± offset …")
    p = StratParams(
        entry_offset=0.008,        # post 80 bps off fair — bigger swings only
        exit_offset=0.0,           # bracket exit AT fair (more likely to fill as maker)
        min_hold_sec=5,
        max_hold_sec=7200,         # 2h — give it time to revert; minimize timeouts
        target_vol_usd=10_000.0,
        notional_cap=100_000.0,
        maker_fee_bps_per_leg=1.5,
        taker_fee_bps_per_leg=4.5,
        fill_prob=0.4,
        cancel_replace_lag_ms=200,
        momentum_window_ms=30_000,
        momentum_pct=0.003,
    )
    trades = backtest_purr_only(book, p)
    print(f"    {len(trades)} trades")
    if not trades:
        print("    no trades — check entry threshold or premium dispersion")
        return

    T = pd.DataFrame([t.__dict__ for t in trades])
    T["entry_dt"] = pd.to_datetime(T["entry_ts"], unit="ms", utc=True)
    T["exit_dt"] = pd.to_datetime(T["exit_ts"], unit="ms", utc=True)
    T["duration_sec"] = (T["exit_ts"] - T["entry_ts"]) / 1000
    T["cum_pnl"] = T["pnl"].cumsum()
    T["date"] = T["exit_dt"].dt.floor("D")

    print(f"    net PnL: ${T.pnl.sum():,.0f}")
    print(f"    gross: ${T.gross.sum():,.0f}   fees: ${T.fee.sum():,.0f}   "
          f"slip: ${T.slip.sum():,.0f}")
    print(f"    win rate: {(T.pnl > 0).mean()*100:.1f}%")
    print(f"    mean / trade: ${T.pnl.mean():,.2f}   sd: ${T.pnl.std():,.2f}")
    print(f"    max DD: ${(T.cum_pnl - T.cum_pnl.cummax()).min():,.0f}")
    print(f"    avg duration: {T.duration_sec.mean():.1f}s  "
          f"median: {T.duration_sec.median():.1f}s")
    print(f"    timeouts: {T.timed_out.sum()} / {len(T)}")

    print("\n    PnL by day:")
    print(T.groupby("date").agg(n=("pnl", "count"),
                                  win=("pnl", lambda x: (x > 0).sum()),
                                  net=("pnl", "sum")).reset_index().to_string(index=False))

    print("\n[6] saving artifacts …")
    T.drop(columns=["entry_dt", "exit_dt"]).to_csv(f"{OUT}/trades.csv", index=False)
    # Downsample premium book for plot
    plot_book = book.iloc[::max(1, len(book) // 5000)]

    fig = plt.figure(figsize=(15, 12))
    gs = fig.add_gridspec(4, 1, height_ratios=[2, 2, 1.4, 1.2], hspace=0.35)

    # Panel A: prices (twin-y)
    ax = fig.add_subplot(gs[0])
    ax.plot(plot_book.dt, plot_book.hype_px, color="#1f77b4", linewidth=0.8, label="HYPE")
    ax.set_ylabel("HYPE ($)", color="#1f77b4")
    ax.tick_params(axis="y", labelcolor="#1f77b4")
    ax2 = ax.twinx()
    ax2.plot(plot_book.dt, plot_book.purr_px, color="#d62728", linewidth=0.8,
             label="xyz:PURRDAT", alpha=0.85)
    ax2.set_ylabel("xyz:PURRDAT ($)", color="#d62728")
    ax2.tick_params(axis="y", labelcolor="#d62728")
    ax.set_title(f"Premium-book strategy — HYPE leads PURRDAT  "
                 f"(α={alpha:.3f}, β={beta:.3f}, warmup R²={r2:.2f})",
                 fontsize=13, fontweight="bold")
    ax.grid(alpha=0.3)
    # Mark trade entries
    for _, t in T.iterrows():
        c = "green" if t.pnl > 0 else "red"
        mk = "^" if t.side == "long" else "v"
        ax2.scatter([pd.to_datetime(t.entry_ts, unit="ms", utc=True)],
                    [t.entry_purr_px], marker=mk, c=c, s=35, alpha=0.6,
                    edgecolors="black", linewidth=0.5, zorder=5)

    # Panel B: premium with entry/exit bands
    ax = fig.add_subplot(gs[1])
    ax.plot(plot_book.dt, plot_book.premium, color="black", linewidth=0.6)
    ax.axhline(0, color="purple", linewidth=0.7)
    ax.axhline(p.entry_offset, color="red", linewidth=0.6, linestyle="--",
               label=f"±{p.entry_offset*100:.1f}% entry")
    ax.axhline(-p.entry_offset, color="red", linewidth=0.6, linestyle="--")
    ax.axhline(p.exit_offset, color="green", linewidth=0.6, linestyle=":",
               label=f"±{p.exit_offset*100:.2f}% exit")
    ax.axhline(-p.exit_offset, color="green", linewidth=0.6, linestyle=":")
    ax.set_ylabel("premium  log(actual PURR) − log(implied PURR | HYPE)")
    ax.set_title("Premium book — PURRDAT deviation from HYPE-implied fair value")
    ax.legend(loc="upper left")
    ax.grid(alpha=0.3)

    # Panel C: equity curve
    ax = fig.add_subplot(gs[2])
    ax.plot(T.exit_dt, T.cum_pnl, color="black", linewidth=2)
    ax.fill_between(T.exit_dt, T.cum_pnl, 0, where=T.cum_pnl >= 0,
                    color="green", alpha=0.2)
    ax.fill_between(T.exit_dt, T.cum_pnl, 0, where=T.cum_pnl < 0,
                    color="red", alpha=0.2)
    ax.axhline(0, color="black", linewidth=0.5)
    ax.set_ylabel("Cumulative net PnL ($)")
    ax.set_title("Equity curve — premium-book PURRDAT-only strategy")
    ax.grid(alpha=0.3)

    # Panel D: per-day PnL
    ax = fig.add_subplot(gs[3])
    d = T.groupby("date").agg(n=("pnl", "count"),
                                win_rate=("pnl", lambda x: (x > 0).mean()),
                                net=("pnl", "sum")).reset_index()
    colors = ["green" if v >= 0 else "red" for v in d["net"]]
    ax.bar(d["date"], d["net"], color=colors, alpha=0.7, edgecolor="black")
    for _, row in d.iterrows():
        ax.text(row["date"], row["net"] + (1 if row["net"] >= 0 else -1) * 50,
                f"{int(row['n'])}t\n{row['win_rate']*100:.0f}%",
                ha="center", fontsize=9,
                va="bottom" if row["net"] >= 0 else "top")
    ax.axhline(0, color="black", linewidth=0.5)
    ax.set_ylabel("Daily net PnL ($)")
    ax.set_xlabel("Date (UTC)")
    ax.grid(alpha=0.3)

    plt.savefig(f"{OUT}/strategy_chart.png", dpi=140, bbox_inches="tight")
    plt.close()
    print(f"    wrote {OUT}/strategy_chart.png")
    print(f"    wrote {OUT}/trades.csv  ({len(T)} rows)")


if __name__ == "__main__":
    main()
