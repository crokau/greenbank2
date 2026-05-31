#!/usr/bin/env python3
"""Build the quick_study universe.

Pulls Binance USDⓂ-futures `exchangeInfo` (for listing date, status,
contractType) and `ticker/24hr` (for notional volume), filters to
PERPETUAL USDT-margined contracts that have been live for the full
study window, ranks by 24h quote volume, and writes a parquet listing
every symbol we will fetch.

Output: research/quick_study/data/universe.parquet
"""

from __future__ import annotations

import argparse
import sys
import time
from pathlib import Path

import pandas as pd
import requests

ROOT = Path(__file__).resolve().parents[1]
OUT_PATH = ROOT / "data" / "universe.parquet"

FAPI = "https://fapi.binance.com"
HDRS = {"User-Agent": "greenbank2-quickstudy/0.1"}


def get(path: str, params: dict | None = None) -> dict | list:
    url = f"{FAPI}{path}"
    for attempt in range(5):
        r = requests.get(url, params=params, headers=HDRS, timeout=20)
        if r.status_code == 200:
            return r.json()
        if r.status_code in (418, 429):
            wait = int(r.headers.get("Retry-After", "5"))
            print(f"rate-limited ({r.status_code}); sleeping {wait}s", file=sys.stderr)
            time.sleep(wait)
            continue
        r.raise_for_status()
    raise RuntimeError(f"GET {url} failed after retries")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--min-history-days", type=int, default=95,
                    help="symbol must have been live this long to qualify")
    ap.add_argument("--min-24h-quote-vol", type=float, default=5_000_000,
                    help="filter floor on 24h quote-volume (USD)")
    ap.add_argument("--max-symbols", type=int, default=300,
                    help="cap on universe size (top-N by 24h quote vol)")
    args = ap.parse_args()

    print("fetching exchangeInfo …")
    info = get("/fapi/v1/exchangeInfo")
    sym_rows = []
    for s in info["symbols"]:
        if s.get("contractType") != "PERPETUAL":
            continue
        if s.get("quoteAsset") != "USDT":
            continue
        if s.get("status") != "TRADING":
            continue
        sym_rows.append({
            "symbol": s["symbol"],
            "base": s["baseAsset"],
            "onboard_ms": int(s.get("onboardDate", 0)),
            "tick_size": float(next(f["tickSize"] for f in s["filters"]
                                    if f["filterType"] == "PRICE_FILTER")),
        })
    syms = pd.DataFrame(sym_rows)
    syms["onboard"] = pd.to_datetime(syms["onboard_ms"], unit="ms", utc=True)
    print(f"  {len(syms)} PERPETUAL/USDT/TRADING symbols")

    print("fetching 24h tickers …")
    tickers = get("/fapi/v1/ticker/24hr")
    tdf = pd.DataFrame(tickers)
    tdf = tdf[["symbol", "quoteVolume", "lastPrice", "count"]].copy()
    tdf["quoteVolume"] = tdf["quoteVolume"].astype(float)
    tdf["lastPrice"] = tdf["lastPrice"].astype(float)
    tdf["count"] = tdf["count"].astype(int)

    u = syms.merge(tdf, on="symbol", how="inner")
    now = pd.Timestamp.utcnow()
    u["age_days"] = (now - u["onboard"]).dt.total_seconds() / 86_400.0

    pre = len(u)
    u = u[u["age_days"] >= args.min_history_days]
    u = u[u["quoteVolume"] >= args.min_24h_quote_vol]
    u = u.sort_values("quoteVolume", ascending=False).head(args.max_symbols)
    u = u.reset_index(drop=True)
    print(f"  after filter (age≥{args.min_history_days}d, 24hQV≥"
          f"{args.min_24h_quote_vol:,.0f}, top {args.max_symbols}): "
          f"{len(u)} of {pre}")

    OUT_PATH.parent.mkdir(parents=True, exist_ok=True)
    u.to_parquet(OUT_PATH, index=False)
    print(f"wrote {OUT_PATH}")
    print(u[["symbol", "base", "age_days", "quoteVolume", "lastPrice"]].head(20).to_string(index=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
