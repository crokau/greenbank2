#!/usr/bin/env python3
"""Paginated, idempotent 1m kline downloader for the quick_study universe.

For each symbol in `data/universe.parquet`:
  * Compute the time window [start, end].
  * If a local parquet already covers the window, skip.
  * Otherwise fetch only the missing tail (resume-friendly).
  * Atomic write: tmp file then rename.

Parallel: N worker threads, each with its own keep-alive Session, share a
token-bucket on request weight to stay safely under Binance's 2400/min
fapi budget regardless of worker count.

Binance /fapi/v1/klines weight at limit=1500 is 10. Budget per worker is
managed centrally so doubling workers doesn't 429 us.

Output schema (parquet, sorted by open_time):
  open_time (datetime64[ns, UTC])  close_time (datetime64[ns, UTC])
  open  high  low  close  volume  quote_volume  n_trades
  taker_buy_base  taker_buy_quote
"""

from __future__ import annotations

import argparse
import os
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

import pandas as pd
import requests

ROOT = Path(__file__).resolve().parents[1]
UNIVERSE = ROOT / "data" / "universe.parquet"
OUT_DIR = ROOT / "data" / "1m"

FAPI = "https://fapi.binance.com"
KLINES = "/fapi/v1/klines"
HDRS = {"User-Agent": "greenbank2-quickstudy/0.1"}

LIMIT = 1500           # bars per call → weight 10
WEIGHT_PER_CALL = 10
INTERVAL = "1m"
BAR_MS = 60_000

# Token bucket: max ~1800 weight/min (leaves headroom under 2400). Refill
# 30 weight/sec. ≈ 3 requests/sec sustained across all workers combined.
WEIGHT_PER_MIN_BUDGET = 1800
REFILL_PER_SEC = WEIGHT_PER_MIN_BUDGET / 60.0


class WeightBucket:
    """Thread-safe token bucket on request weight."""

    def __init__(self, capacity: float, refill_per_sec: float):
        self.capacity = capacity
        self.tokens = capacity
        self.refill = refill_per_sec
        self.last = time.monotonic()
        self.lock = threading.Lock()

    def acquire(self, cost: float) -> None:
        with self.lock:
            while True:
                now = time.monotonic()
                self.tokens = min(self.capacity, self.tokens + (now - self.last) * self.refill)
                self.last = now
                if self.tokens >= cost:
                    self.tokens -= cost
                    return
                deficit = cost - self.tokens
                wait = deficit / self.refill
            # unreachable; loop returns above
        # unreachable


BUCKET = WeightBucket(capacity=WEIGHT_PER_MIN_BUDGET, refill_per_sec=REFILL_PER_SEC)


def _wait_outside_lock(bucket: WeightBucket, cost: float) -> None:
    """Acquire `cost` tokens — sleep outside the lock when bucket is dry."""
    while True:
        with bucket.lock:
            now = time.monotonic()
            bucket.tokens = min(bucket.capacity, bucket.tokens + (now - bucket.last) * bucket.refill)
            bucket.last = now
            if bucket.tokens >= cost:
                bucket.tokens -= cost
                return
            deficit = cost - bucket.tokens
        time.sleep(max(deficit / bucket.refill, 0.01))


def get_klines(session: requests.Session, symbol: str, start_ms: int, end_ms: int) -> list:
    params = {
        "symbol": symbol,
        "interval": INTERVAL,
        "startTime": start_ms,
        "endTime": end_ms,
        "limit": LIMIT,
    }
    for attempt in range(6):
        _wait_outside_lock(BUCKET, WEIGHT_PER_CALL)
        try:
            r = session.get(f"{FAPI}{KLINES}", params=params, headers=HDRS, timeout=30)
        except requests.RequestException as e:
            wait = 2 ** attempt
            print(f"  net error {e!r}; sleep {wait}s", file=sys.stderr, flush=True)
            time.sleep(wait)
            continue
        if r.status_code == 200:
            return r.json()
        if r.status_code in (418, 429):
            wait = int(r.headers.get("Retry-After", "5"))
            print(f"  rate-limited; sleep {wait}s", file=sys.stderr, flush=True)
            time.sleep(wait)
            continue
        if r.status_code >= 500:
            wait = 2 ** attempt
            print(f"  server {r.status_code}; sleep {wait}s", file=sys.stderr, flush=True)
            time.sleep(wait)
            continue
        r.raise_for_status()
    raise RuntimeError(f"klines failed: {symbol} {start_ms}")


def klines_to_df(rows: list) -> pd.DataFrame:
    if not rows:
        return pd.DataFrame()
    df = pd.DataFrame(rows, columns=[
        "open_time_ms", "open", "high", "low", "close", "volume",
        "close_time_ms", "quote_volume", "n_trades",
        "taker_buy_base", "taker_buy_quote", "_ignore",
    ])
    df = df.drop(columns=["_ignore"])
    df["open_time"]  = pd.to_datetime(df["open_time_ms"],  unit="ms", utc=True)
    df["close_time"] = pd.to_datetime(df["close_time_ms"], unit="ms", utc=True)
    for c in ("open", "high", "low", "close", "volume", "quote_volume",
              "taker_buy_base", "taker_buy_quote"):
        df[c] = df[c].astype(float)
    df["n_trades"] = df["n_trades"].astype("int64")
    cols = ["open_time", "close_time", "open", "high", "low", "close",
            "volume", "quote_volume", "n_trades",
            "taker_buy_base", "taker_buy_quote"]
    return df[cols]


def make_session() -> requests.Session:
    s = requests.Session()
    s.headers.update(HDRS)
    adapter = requests.adapters.HTTPAdapter(pool_connections=4, pool_maxsize=4, max_retries=0)
    s.mount("https://", adapter)
    s.mount("http://", adapter)
    return s


def fetch_symbol(session: requests.Session, symbol: str, start_ms: int, end_ms: int,
                 out_path: Path) -> tuple[int, int]:
    """Returns (bars_written, requests_made)."""
    existing: pd.DataFrame | None = None
    if out_path.exists():
        existing = pd.read_parquet(out_path)
        if len(existing):
            last_open_ms = int(existing["open_time"].iloc[-1].timestamp() * 1000)
            resume_ms = last_open_ms + BAR_MS
            if resume_ms >= end_ms:
                return 0, 0
            start_ms = resume_ms

    cursor = start_ms
    chunks: list[pd.DataFrame] = []
    reqs = 0
    while cursor < end_ms:
        rows = get_klines(session, symbol, cursor, end_ms)
        reqs += 1
        if not rows:
            break
        df = klines_to_df(rows)
        chunks.append(df)
        last_close = int(rows[-1][6])
        next_cursor = last_close + 1
        if next_cursor <= cursor:
            break
        cursor = next_cursor
        if len(rows) < LIMIT:
            break

    if not chunks:
        return 0, reqs

    fresh = pd.concat(chunks, ignore_index=True)
    if existing is not None and len(existing):
        merged = pd.concat([existing, fresh], ignore_index=True)
        merged = merged.drop_duplicates(subset=["open_time"], keep="last")
        merged = merged.sort_values("open_time").reset_index(drop=True)
    else:
        merged = fresh.drop_duplicates(subset=["open_time"], keep="last")

    tmp = out_path.with_suffix(".parquet.tmp")
    merged.to_parquet(tmp, index=False, compression="zstd")
    os.replace(tmp, out_path)
    return len(fresh), reqs


_PRINT_LOCK = threading.Lock()


def _log(msg: str) -> None:
    with _PRINT_LOCK:
        print(msg, flush=True)


def _worker(sym: str, start_ms: int, end_ms: int) -> tuple[str, int, int, str | None]:
    out = OUT_DIR / f"{sym}.parquet"
    session = make_session()
    try:
        bars, reqs = fetch_symbol(session, sym, start_ms, end_ms, out)
        return sym, bars, reqs, None
    except Exception as e:
        return sym, 0, 0, repr(e)
    finally:
        session.close()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--days", type=int, default=90)
    ap.add_argument("--end", type=str, default=None)
    ap.add_argument("--only", type=str, default=None,
                    help="comma-sep list of symbols (default: full universe)")
    ap.add_argument("--limit-symbols", type=int, default=None)
    ap.add_argument("--workers", type=int, default=4,
                    help="parallel workers (shared rate budget)")
    args = ap.parse_args()

    if not UNIVERSE.exists():
        print(f"missing {UNIVERSE} — run build_universe.py first", file=sys.stderr)
        return 2

    universe = pd.read_parquet(UNIVERSE)
    syms = universe["symbol"].tolist()
    if args.only:
        wanted = set(s.strip().upper() for s in args.only.split(",") if s.strip())
        syms = [s for s in syms if s in wanted]
    if args.limit_symbols:
        syms = syms[: args.limit_symbols]

    if args.end:
        end = pd.Timestamp(args.end, tz="UTC")
    else:
        end = pd.Timestamp.utcnow().floor("min")
    start = end - pd.Timedelta(days=args.days)
    start_ms = int(start.timestamp() * 1000)
    end_ms   = int(end.timestamp()   * 1000)
    _log(f"window: {start} → {end}  ({args.days}d, {len(syms)} symbols, "
         f"{args.workers} workers, budget {WEIGHT_PER_MIN_BUDGET} weight/min)")

    OUT_DIR.mkdir(parents=True, exist_ok=True)

    t0 = time.time()
    total_bars = 0
    total_reqs = 0
    done = 0

    with ThreadPoolExecutor(max_workers=args.workers) as ex:
        futures = {ex.submit(_worker, s, start_ms, end_ms): s for s in syms}
        for fut in as_completed(futures):
            sym, bars, reqs, err = fut.result()
            done += 1
            elapsed = time.time() - t0
            if err is not None:
                _log(f"[{done:>3}/{len(syms)}] {sym:<15} FAILED: {err}")
                continue
            total_bars += bars
            total_reqs += reqs
            _log(f"[{done:>3}/{len(syms)}] {sym:<15} +{bars:>6} bars ({reqs} req) "
                 f"| running: {total_bars:>10,} bars, {total_reqs:>6} req, "
                 f"{elapsed:>6.1f}s")

    _log(f"\ndone: {total_bars:,} bars across {len(syms)} symbols in "
         f"{(time.time()-t0):.1f}s ({total_reqs} requests)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
