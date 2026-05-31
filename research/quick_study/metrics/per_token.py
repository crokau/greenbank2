#!/usr/bin/env python3
"""Per-token metrics over the 1m kline cache.

For every symbol with a parquet in `data/1m/`, compute the
Jane-Street-style metrics that drive pair/basket selection in phase 3.

Output:
  metrics/per_token_summary.parquet   one row per symbol (90d aggregates)
  metrics/per_token_daily.parquet     panel (symbol × day): RV, ATR, ρ(1), …
"""

from __future__ import annotations

import argparse
from pathlib import Path

import numpy as np
import pandas as pd

ROOT = Path(__file__).resolve().parents[1]
KLINE_DIR = ROOT / "data" / "1m"
OUT_DIR = ROOT / "metrics"
SUMMARY = OUT_DIR / "per_token_summary.parquet"
DAILY   = OUT_DIR / "per_token_daily.parquet"

MIN_PER_DAY = 1440


def true_range(h: pd.Series, l: pd.Series, c: pd.Series) -> pd.Series:
    prev_c = c.shift(1)
    tr = pd.concat([h - l, (h - prev_c).abs(), (l - prev_c).abs()], axis=1).max(axis=1)
    return tr


def parkinson(h: pd.Series, l: pd.Series) -> float:
    # daily Parkinson variance = (1/(4 ln 2)) * mean(ln(H/L)^2)
    x = np.log(h / l)
    return float(np.sqrt(np.mean(x * x) / (4.0 * np.log(2.0))))


def garman_klass(o: pd.Series, h: pd.Series, l: pd.Series, c: pd.Series) -> float:
    u = np.log(h / l)
    d = np.log(c / o)
    v = 0.5 * (u * u).mean() - (2 * np.log(2) - 1) * (d * d).mean()
    return float(np.sqrt(max(v, 0.0)))


def rogers_satchell(o: pd.Series, h: pd.Series, l: pd.Series, c: pd.Series) -> float:
    rs = np.log(h / c) * np.log(h / o) + np.log(l / c) * np.log(l / o)
    return float(np.sqrt(max(rs.mean(), 0.0)))


def ou_half_life(x: pd.Series) -> float:
    """OLS AR(1) on x: x_t = a + b * x_{t-1}; HL = -ln(2)/ln(b)."""
    x = x.dropna()
    if len(x) < 100:
        return np.nan
    xl = x.shift(1).dropna()
    xa = x.iloc[1:]
    n = len(xa)
    sx, sxl = xa.sum(), xl.sum()
    sxx = (xa * xl).sum()
    sll = (xl * xl).sum()
    denom = n * sll - sxl * sxl
    if denom == 0:
        return np.nan
    b = (n * sxx - sx * sxl) / denom
    if not (0 < b < 1):
        return np.nan
    return float(-np.log(2.0) / np.log(b))


def hurst_rs(x: pd.Series) -> float:
    """R/S Hurst on log-returns, lags 10..max."""
    r = x.dropna().values
    if len(r) < 200:
        return np.nan
    lags = np.unique(np.round(np.logspace(1.0, np.log10(min(len(r) // 2, 5000)), 12)).astype(int))
    rs_vals, ll = [], []
    for lag in lags:
        # split into non-overlapping windows of size lag
        m = len(r) // lag
        if m < 2:
            continue
        chunks = r[: m * lag].reshape(m, lag)
        mean = chunks.mean(axis=1, keepdims=True)
        dev = chunks - mean
        cum = dev.cumsum(axis=1)
        R = cum.max(axis=1) - cum.min(axis=1)
        S = chunks.std(axis=1, ddof=1)
        rs = R / np.where(S > 0, S, np.nan)
        rs_mean = np.nanmean(rs)
        if np.isfinite(rs_mean) and rs_mean > 0:
            rs_vals.append(np.log(rs_mean))
            ll.append(np.log(lag))
    if len(rs_vals) < 4:
        return np.nan
    slope, _ = np.polyfit(ll, rs_vals, 1)
    return float(slope)


def daily_metrics(df: pd.DataFrame) -> pd.DataFrame:
    """Per-day metrics indexed by date."""
    df = df.copy()
    df["ret_1m"] = np.log(df["close"] / df["close"].shift(1))
    df["day"] = df["open_time"].dt.floor("D")
    out = []
    for day, g in df.groupby("day", sort=True):
        if len(g) < 0.9 * MIN_PER_DAY:  # skip short days (illiquid / outage)
            continue
        o, h, l, c = g["open"], g["high"], g["low"], g["close"]
        r = g["ret_1m"].dropna()
        tr = true_range(h, l, c).dropna()
        atr14 = tr.tail(14).mean()
        signed_tflow = (2.0 * g["taker_buy_quote"] - g["quote_volume"]).sum()
        out.append({
            "symbol": "",  # filled below
            "day": day,
            "n_bars": len(g),
            "close": float(c.iloc[-1]),
            "ret_cc":      float(np.log(c.iloc[-1] / o.iloc[0])),
            "rv_cc":       float(np.sqrt((r * r).sum())),
            "rv_parkinson":  parkinson(h, l),
            "rv_garmanklass": garman_klass(o, h, l, c),
            "rv_rogerssatchell": rogers_satchell(o, h, l, c),
            "atr14_pct":   float(atr14 / c.iloc[-1]) if c.iloc[-1] > 0 else np.nan,
            "skew_1m":     float(r.skew()),
            "kurt_1m":     float(r.kurt()),
            "ac1_1m":      float(r.autocorr(lag=1)),
            "quote_vol":   float(g["quote_volume"].sum()),
            "signed_tflow_quote": float(signed_tflow),
            "n_trades":    int(g["n_trades"].sum()),
        })
    return pd.DataFrame(out)


def summary_for_symbol(daily: pd.DataFrame, ret_panel: pd.DataFrame, sym: str) -> dict:
    """Aggregates + cross-asset stats vs BTC."""
    d = daily.dropna(subset=["ret_cc", "rv_cc"])
    if d.empty:
        return {"symbol": sym}

    rec = {
        "symbol": sym,
        "days": int(len(d)),
        "avg_quote_vol": float(d["quote_vol"].mean()),
        "median_quote_vol": float(d["quote_vol"].median()),
        "rv_cc_mean":   float(d["rv_cc"].mean()),
        "rv_park_mean": float(d["rv_parkinson"].mean()),
        "rv_gk_mean":   float(d["rv_garmanklass"].mean()),
        "rv_rs_mean":   float(d["rv_rogerssatchell"].mean()),
        "atr14_pct_mean": float(d["atr14_pct"].mean()),
        "ret_cc_mean":  float(d["ret_cc"].mean()),
        "ret_cc_sum":   float(d["ret_cc"].sum()),
        "skew_1m_mean": float(d["skew_1m"].mean()),
        "kurt_1m_mean": float(d["kurt_1m"].mean()),
        "ac1_1m_mean":  float(d["ac1_1m"].mean()),
        "signed_tflow_quote_total": float(d["signed_tflow_quote"].sum()),
    }

    # OU half-life + Hurst on 1m returns over full window
    if sym in ret_panel.columns:
        r = ret_panel[sym].dropna()
        rec["ou_half_life_bars"] = ou_half_life(r.cumsum())
        rec["hurst_rs"] = hurst_rs(r)
        if "BTCUSDT" in ret_panel.columns and sym != "BTCUSDT":
            # OLS β to BTC on aligned 1m returns
            aligned = pd.concat([r, ret_panel["BTCUSDT"]], axis=1, join="inner").dropna()
            if len(aligned) > 1000:
                y = aligned[sym].values
                x = aligned["BTCUSDT"].values
                vx = x.var()
                beta = float(((x - x.mean()) * (y - y.mean())).mean() / vx) if vx > 0 else np.nan
                # R^2
                yhat = beta * x
                ss_res = float(((y - yhat) ** 2).sum())
                ss_tot = float(((y - y.mean()) ** 2).sum())
                rec["beta_to_btc_1m"] = beta
                rec["r2_to_btc_1m"]   = 1.0 - ss_res / ss_tot if ss_tot > 0 else np.nan
                rec["resid_vol_1m"]   = float(np.sqrt(((y - yhat) ** 2).mean()))
            else:
                rec["beta_to_btc_1m"] = np.nan
                rec["r2_to_btc_1m"]   = np.nan
                rec["resid_vol_1m"]   = np.nan

    return rec


def build_return_panel(klines_dir: Path, symbols: list[str]) -> pd.DataFrame:
    """Aligned wide DataFrame of 1m log returns, indexed by open_time."""
    frames = []
    for s in symbols:
        p = klines_dir / f"{s}.parquet"
        if not p.exists():
            continue
        df = pd.read_parquet(p, columns=["open_time", "close"])
        df = df.sort_values("open_time").drop_duplicates("open_time")
        r = np.log(df["close"] / df["close"].shift(1))
        frames.append(pd.DataFrame({s: r.values}, index=df["open_time"].values))
    if not frames:
        return pd.DataFrame()
    panel = pd.concat(frames, axis=1, join="outer").sort_index()
    return panel


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--symbols", type=str, default=None,
                    help="comma-sep override (default: all parquets in data/1m/)")
    args = ap.parse_args()

    OUT_DIR.mkdir(parents=True, exist_ok=True)

    if args.symbols:
        syms = [s.strip().upper() for s in args.symbols.split(",") if s.strip()]
    else:
        syms = sorted(p.stem for p in KLINE_DIR.glob("*.parquet"))
    if not syms:
        print(f"no parquets in {KLINE_DIR}")
        return 2
    print(f"computing metrics for {len(syms)} symbols")

    print("  building return panel …")
    panel = build_return_panel(KLINE_DIR, syms)
    print(f"    panel shape: {panel.shape}")

    daily_rows: list[pd.DataFrame] = []
    summary_rows: list[dict] = []
    for i, sym in enumerate(syms, 1):
        p = KLINE_DIR / f"{sym}.parquet"
        if not p.exists():
            continue
        df = pd.read_parquet(p)
        df = df.sort_values("open_time").drop_duplicates("open_time").reset_index(drop=True)
        d = daily_metrics(df)
        d["symbol"] = sym
        daily_rows.append(d)
        rec = summary_for_symbol(d, panel, sym)
        summary_rows.append(rec)
        if i % 20 == 0 or i == len(syms):
            print(f"  [{i:>3}/{len(syms)}] {sym}")

    daily = pd.concat(daily_rows, ignore_index=True) if daily_rows else pd.DataFrame()
    summary = pd.DataFrame(summary_rows)

    daily.to_parquet(DAILY, index=False)
    summary.to_parquet(SUMMARY, index=False)
    print(f"wrote {DAILY}  ({len(daily):,} rows)")
    print(f"wrote {SUMMARY} ({len(summary):,} rows)")

    show_cols = ["symbol", "days", "rv_cc_mean", "atr14_pct_mean",
                 "ou_half_life_bars", "hurst_rs", "beta_to_btc_1m",
                 "r2_to_btc_1m"]
    show_cols = [c for c in show_cols if c in summary.columns]
    print(summary.sort_values("avg_quote_vol", ascending=False)[show_cols].head(20).to_string(index=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
