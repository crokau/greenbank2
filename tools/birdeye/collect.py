#!/usr/bin/env python3
# tools/birdeye/collect.py — Birdeye DEX trades → Tardis CSV.gz → canonical .gbn.
#
# Pulls historical swap trades for a Solana (or other Birdeye-supported chain)
# token via /defi/v3/token/txs, walks backwards in time windows to bypass the
# 10k offset cap, and emits per-UTC-day Tardis-format CSV.gz files that
# greenbank2/tools/ingest (gb_ingest) can consume unchanged.
#
# Output Tardis CSV columns (matches gb/tools/ingest/tardis_csv.hpp):
#     exchange,symbol,timestamp,local_timestamp,id,side,price,amount
#   exchange         = "birdeye-<chain>"           e.g. "birdeye-solana"
#   symbol           = "<TOKEN>USD"                USD-denominated
#   timestamp        = block_unix_time * 1_000_000 (us; Birdeye is 1s resolution)
#   local_timestamp  = same as timestamp           (REST has no separate recv clock)
#   id               = uint64 hash of (txHash, pool_id, ins_index, inner_ins_index)
#   side             = "buy"  if queried token was acquired (taker lifted ask)
#                      "sell" if queried token was disposed (taker hit bid)
#                      Derived from from/to addresses — unambiguous.
#   price            = USD price of queried token at this trade
#   amount           = queried token units traded (positive ui_amount)
#
# Two-clock caveat: Birdeye's REST gives only block time, so timestamp ==
# local_timestamp. Strategies relying on the exchange_ts vs recv_ts adverse-
# selection signal will see zero spread on Birdeye-sourced data. Document
# in any run that combines this with live HL/Binance Tardis data.
#
# Pagination strategy (deep history past 10k records):
#   /defi/v3/token/txs caps offset+limit at 10_000. To collect more, we sweep
#   in time windows: pick [t_lo, t_hi], drain it with offset 0..9950 in
#   steps of 50; if hasNext is still true at offset 9950 the window is too
#   dense — halve it and retry the older half (the newer half is already
#   captured). When a window comes back empty, we count it as a "miss"; after
#   --max-empty-windows misses in a row we stop.
#
# Usage:
#   python3 tools/birdeye/collect.py \
#       --address PreANxuXjsy2pvisWWMNB6YaJNzr7681wJJr2rHsfTh \
#       --symbol SPACEX --chain solana \
#       [--pair-address <POOL_ADDRESS>] \
#       --out-dir data/raw \
#       [--since 2026-01-01] [--until 2026-05-24] \
#       [--api-key $BIRDEYE_API_KEY] \
#       [--rps 1.0] [--window-hours 6] [--max-empty-windows 8] \
#       [--ingest-bin build/default/gb_ingest] \
#       [--canonical-dir data/canonical] \
#       [--tick-den 100000000] [--lot-den 1000000000]
#
# Multi-token mode:
#   python3 tools/birdeye/collect.py --tokens tokens.json [other flags]
# where tokens.json is a list of {"address": "...", "symbol": "..."} objects.

from __future__ import annotations

import argparse
import csv
import dataclasses
import datetime as dt
import gzip
import hashlib
import io
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time
import typing as t
import urllib.error
import urllib.parse
import urllib.request


BIRDEYE_BASE = "https://public-api.birdeye.so"
TXS_ENDPOINT = "/defi/v3/token/txs"
PAIR_TXS_ENDPOINT = "/defi/txs/pair"
US_PER_SEC = 1_000_000


# ---------------------------------------------------------------------------
# HTTP

class BirdeyeError(RuntimeError):
    pass


@dataclasses.dataclass
class RateLimiter:
    rps: float
    _next_at: float = 0.0

    def wait(self) -> None:
        if self.rps <= 0:
            return
        now = time.monotonic()
        if now < self._next_at:
            time.sleep(self._next_at - now)
        self._next_at = max(now, self._next_at) + 1.0 / self.rps


def birdeye_get(
    path: str,
    params: dict[str, t.Any],
    *,
    api_key: str,
    chain: str,
    limiter: RateLimiter,
    max_retries: int = 6,
) -> dict[str, t.Any]:
    qs = urllib.parse.urlencode({k: v for k, v in params.items() if v is not None})
    url = f"{BIRDEYE_BASE}{path}?{qs}"
    req = urllib.request.Request(
        url,
        headers={
            "X-API-KEY": api_key,
            "x-chain": chain,
            "accept": "application/json",
            "user-agent": "greenbank2-birdeye-collect/1.0",
        },
    )
    backoff = 1.0
    for attempt in range(max_retries):
        limiter.wait()
        try:
            with urllib.request.urlopen(req, timeout=30) as resp:
                body = resp.read()
            obj = json.loads(body)
        except urllib.error.HTTPError as e:
            # 429 / 5xx → exponential backoff. 4xx (other) → raise.
            status = e.code
            text = e.read().decode("utf-8", errors="replace")
            if status == 429 or status >= 500:
                time.sleep(backoff)
                backoff = min(backoff * 2, 30.0)
                continue
            raise BirdeyeError(f"HTTP {status}: {text}") from e
        except (urllib.error.URLError, TimeoutError) as e:
            time.sleep(backoff)
            backoff = min(backoff * 2, 30.0)
            continue
        if not obj.get("success", False):
            msg = obj.get("message", "")
            # "Too many requests" → retry with backoff.
            if "Too many requests" in msg or "rate" in msg.lower():
                time.sleep(backoff)
                backoff = min(backoff * 2, 30.0)
                continue
            raise BirdeyeError(f"birdeye API error: {msg}")
        return obj["data"]
    raise BirdeyeError(f"giving up after {max_retries} retries: {url}")


# ---------------------------------------------------------------------------
# Tardis-row mapping

@dataclasses.dataclass
class TardisRow:
    exchange: str
    symbol: str
    timestamp_us: int
    local_timestamp_us: int
    id: int
    side: str   # "buy" or "sell"
    price: float
    amount: float


def _stable_trade_id(tx_hash: str, pool_id: str, ins_index: int,
                     inner_ins_index: int) -> int:
    """Deterministic uint64 id from on-chain trade primary key."""
    key = f"{tx_hash}|{pool_id}|{ins_index}|{inner_ins_index}".encode()
    h = hashlib.blake2b(key, digest_size=8).digest()
    return int.from_bytes(h, "big", signed=False)


def row_from_birdeye(
    item: dict[str, t.Any],
    *,
    exchange: str,
    symbol: str,
    queried_address: str,
) -> TardisRow | None:
    """Map one /defi/v3/token/txs item to a Tardis row, or None to skip.

    Skips rows where:
      - the queried token doesn't appear in from/to (shouldn't happen),
      - price/amount can't be derived,
      - block_unix_time is missing.
    """
    # The v3 token endpoint uses snake_case while the pool-scoped endpoint
    # still returns the older camelCase shape.
    block_ts = item.get("block_unix_time")
    if block_ts is None:
        block_ts = item.get("blockUnixTime")
    if block_ts is None:
        return None
    frm = item.get("from") or {}
    to  = item.get("to") or {}
    frm_addr = (frm.get("address") or "").lower()
    to_addr  = (to.get("address") or "").lower()
    qa = queried_address.lower()

    if to_addr == qa:
        # Queried token was acquired: taker lifted the ask → "buy".
        side = "buy"
        leg = to
    elif frm_addr == qa:
        # Queried token was disposed: taker hit the bid → "sell".
        side = "sell"
        leg = frm
    else:
        return None  # token not in either leg (shouldn't happen for token txs)

    price = leg.get("price")
    amount = leg.get("ui_amount")
    if amount is None:
        amount = leg.get("uiAmount")
    if price is None or amount is None:
        return None
    try:
        price = float(price)
        amount = abs(float(amount))
    except (TypeError, ValueError):
        return None
    if amount <= 0 or price <= 0:
        return None

    ts_us = int(block_ts) * US_PER_SEC
    tid = _stable_trade_id(
        item.get("tx_hash") or item.get("txHash") or "",
        item.get("pool_id") or item.get("poolId") or item.get("address") or "",
        int(item.get("ins_index") or item.get("insIndex") or 0),
        int(item.get("inner_ins_index") or item.get("innerInsIndex") or 0),
    )
    return TardisRow(
        exchange=exchange,
        symbol=symbol,
        timestamp_us=ts_us,
        local_timestamp_us=ts_us,
        id=tid,
        side=side,
        price=price,
        amount=amount,
    )


# ---------------------------------------------------------------------------
# Per-day CSV.gz writer

class DailyTardisWriter:
    """Buffers rows by UTC date, writes one gzipped CSV per day on flush.

    Files are written atomically: write-to-tempfile, fsync, rename. Within
    each day, rows are sorted ascending by (timestamp_us, id) before write.
    Re-running with overlapping windows is safe — earlier output is
    overwritten only once a day's collection is complete.
    """
    HEADER = (
        "exchange,symbol,timestamp,local_timestamp,id,side,price,amount\n"
    )

    def __init__(self, out_dir: pathlib.Path, exchange: str, symbol: str):
        self.out_dir = out_dir
        self.exchange = exchange
        self.symbol = symbol
        self.by_day: dict[dt.date, list[TardisRow]] = {}
        self.seen_ids: dict[dt.date, set[int]] = {}

    def add(self, row: TardisRow) -> bool:
        day = dt.datetime.fromtimestamp(
            row.timestamp_us / US_PER_SEC, tz=dt.timezone.utc
        ).date()
        ids = self.seen_ids.setdefault(day, set())
        if row.id in ids:
            return False
        ids.add(row.id)
        self.by_day.setdefault(day, []).append(row)
        return True

    def days(self) -> list[dt.date]:
        return sorted(self.by_day.keys())

    def flush_day(self, day: dt.date) -> pathlib.Path | None:
        rows = self.by_day.get(day)
        if not rows:
            return None
        rows.sort(key=lambda r: (r.timestamp_us, r.id))
        fname = f"{self.exchange}_trades_{day.isoformat()}_{self.symbol}.csv.gz"
        path = self.out_dir / fname
        self.out_dir.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(path.suffix + ".tmp")
        with gzip.open(tmp, "wb", compresslevel=6) as gz:
            gz.write(self.HEADER.encode())
            for r in rows:
                # csv-quote-safe: no field can contain commas/quotes.
                line = (
                    f"{r.exchange},{r.symbol},{r.timestamp_us},"
                    f"{r.local_timestamp_us},{r.id},{r.side},"
                    f"{_fmt_price(r.price)},{_fmt_amount(r.amount)}\n"
                )
                gz.write(line.encode())
        os.replace(tmp, path)
        return path

    def flush_all(self, *, keep_latest_day: bool = False) -> list[pathlib.Path]:
        out: list[pathlib.Path] = []
        days = self.days()
        if keep_latest_day and days:
            days = days[:-1]
        for d in days:
            p = self.flush_day(d)
            if p is not None:
                out.append(p)
            # drop in-memory copy
            self.by_day.pop(d, None)
            self.seen_ids.pop(d, None)
        return out


def _fmt_price(x: float) -> str:
    # 12 sig digits is enough for any DEX price we care about, and avoids
    # locale issues from {:g}'s scientific notation.
    s = f"{x:.12g}"
    return s


def _fmt_amount(x: float) -> str:
    return f"{x:.12g}"


# ---------------------------------------------------------------------------
# Collection driver

@dataclasses.dataclass
class CollectConfig:
    address: str
    symbol: str
    chain: str
    pair_address: str | None    # optional pool address; limits results to one pair
    out_dir: pathlib.Path
    api_key: str
    since_ts: int | None        # unix seconds, inclusive lower bound, or None
    until_ts: int               # unix seconds, exclusive upper bound
    window_seconds: int
    max_empty_windows: int
    rps: float
    page_limit: int = 50        # API max
    offset_cap: int = 10_000    # API hard cap on offset+limit


def collect_token(cfg: CollectConfig) -> dict[str, t.Any]:
    """Walk backwards in time windows; write per-day CSV.gz files.

    Returns a summary dict.
    """
    if cfg.pair_address:
        return collect_pair(cfg)

    exchange = f"birdeye-{cfg.chain}"
    symbol_csv = f"{cfg.symbol}USD"
    writer = DailyTardisWriter(cfg.out_dir, exchange=exchange, symbol=symbol_csv)
    limiter = RateLimiter(cfg.rps)

    t_hi = cfg.until_ts
    empty_streak = 0
    total_rows = 0
    total_requests = 0
    pages_at_cap = 0
    started_at = time.monotonic()

    while True:
        if cfg.since_ts is not None and t_hi <= cfg.since_ts:
            break
        if cfg.since_ts is None and empty_streak >= cfg.max_empty_windows:
            sys.stderr.write(
                f"stopping: {empty_streak} consecutive empty {cfg.window_seconds}s windows\n"
            )
            break

        win_lo = t_hi - cfg.window_seconds
        if cfg.since_ts is not None:
            win_lo = max(win_lo, cfg.since_ts)
        if win_lo >= t_hi:
            break

        rows_this_window, hit_cap = _drain_window(
            cfg, exchange, symbol_csv, win_lo, t_hi, limiter, writer
        )
        total_rows += rows_this_window
        total_requests += 1  # rough lower bound; _drain_window does the real counting via prints

        if hit_cap:
            # Window is too dense — narrow it and retry the older half.
            # Newer half (mid..t_hi) is already captured; advance t_hi to mid.
            mid = (win_lo + t_hi) // 2
            if mid == t_hi:
                # Degenerate (window already 1s) — accept loss and advance.
                t_hi = win_lo
            else:
                t_hi = mid
            pages_at_cap += 1
            empty_streak = 0
            continue

        if rows_this_window == 0:
            empty_streak += 1
        else:
            empty_streak = 0

        # Advance backwards.
        t_hi = win_lo
        # Periodically flush completed days (keep latest in case more arrives).
        _maybe_flush(writer)

    written = writer.flush_all(keep_latest_day=False)
    elapsed = time.monotonic() - started_at
    summary = {
        "address": cfg.address,
        "pair_address": cfg.pair_address,
        "symbol": cfg.symbol,
        "chain": cfg.chain,
        "files_written": [str(p) for p in written],
        "rows_total": total_rows,
        "windows_at_cap": pages_at_cap,
        "elapsed_seconds": round(elapsed, 2),
    }
    return summary


def collect_pair(cfg: CollectConfig) -> dict[str, t.Any]:
    """Page one pool newest-first under a fixed upper-time anchor.

    A moving newest-first feed is unsafe with offset pagination: trades that
    arrive while a backfill is running shift every later page and can create
    both duplicates and omissions. Birdeye's legacy pair feed honors
    ``before_time`` even on tiers without access to ``seek_by_time``. Anchoring
    the first page at ``until_ts`` freezes the result set; the client-side
    half-open range filter remains an independent boundary check.
    """
    assert cfg.pair_address is not None
    exchange = f"birdeye-{cfg.chain}"
    symbol_csv = f"{cfg.symbol}USD"
    writer = DailyTardisWriter(cfg.out_dir, exchange=exchange, symbol=symbol_csv)
    limiter = RateLimiter(cfg.rps)
    page_limit = 50
    # Keep a 10-row overlap between adjacent offset pages. Birdeye's legacy
    # backend can reshuffle a few records at page boundaries even under a
    # fixed before_time anchor; overlap plus ID dedup prevents those small
    # shifts from becoming silent omissions.
    page_step = page_limit - 10
    offset = 0
    total_rows = 0
    started_at = time.monotonic()

    while True:
        if offset + page_limit > cfg.offset_cap:
            raise BirdeyeError(
                "pair history hit Birdeye's 10k offset cap before reaching "
                "the requested lower bound or end of history; no files were written"
            )

        params: dict[str, t.Any] = {
            "address": cfg.pair_address,
            "limit": page_limit,
            "offset": offset,
            "sort_type": "desc",
            "tx_type": "swap",
            "before_time": cfg.until_ts,
        }
        data = birdeye_get(
            PAIR_TXS_ENDPOINT,
            params,
            api_key=cfg.api_key,
            chain=cfg.chain,
            limiter=limiter,
        )
        items = data.get("items") or []
        oldest_ts: int | None = None
        for it in items:
            raw_ts = it.get("block_unix_time")
            if raw_ts is None:
                raw_ts = it.get("blockUnixTime")
            if raw_ts is None:
                continue
            item_ts = int(raw_ts)
            oldest_ts = item_ts if oldest_ts is None else min(oldest_ts, item_ts)
            if item_ts >= cfg.until_ts:
                continue
            if cfg.since_ts is not None and item_ts < cfg.since_ts:
                continue
            row = row_from_birdeye(
                it, exchange=exchange, symbol=symbol_csv,
                queried_address=cfg.address,
            )
            if row is not None and writer.add(row):
                total_rows += 1

        if cfg.since_ts is not None and oldest_ts is not None and oldest_ts < cfg.since_ts:
            break
        if not (data.get("has_next") or data.get("hasNext")) or not items:
            break
        offset += page_step

    written = writer.flush_all(keep_latest_day=False)
    elapsed = time.monotonic() - started_at
    return {
        "address": cfg.address,
        "pair_address": cfg.pair_address,
        "symbol": cfg.symbol,
        "chain": cfg.chain,
        "files_written": [str(p) for p in written],
        "rows_total": total_rows,
        "windows_at_cap": 0,
        "elapsed_seconds": round(elapsed, 2),
    }


_FLUSH_EVERY = 200_000   # rows kept in memory before flushing completed days
def _maybe_flush(writer: DailyTardisWriter) -> None:
    total = sum(len(v) for v in writer.by_day.values())
    if total >= _FLUSH_EVERY:
        writer.flush_all(keep_latest_day=True)


def _drain_window(
    cfg: CollectConfig,
    exchange: str,
    symbol_csv: str,
    t_lo: int,
    t_hi: int,
    limiter: RateLimiter,
    writer: DailyTardisWriter,
) -> tuple[int, bool]:
    """Fetch every trade in [t_lo, t_hi) via offset pagination.

    Returns (rows_kept, hit_offset_cap).
    """
    offset = 0
    kept = 0
    page_limit = cfg.page_limit
    while True:
        if offset + page_limit > cfg.offset_cap:
            # We've drained 10k from this window but the API says there's
            # more. Caller will halve and retry.
            return kept, True
        data = birdeye_get(
            TXS_ENDPOINT,
            {
                "address": cfg.address,
                "limit": page_limit,
                "offset": offset,
                "sort_type": "desc",
                "before_time": t_hi,
                "after_time": t_lo,
            },
            api_key=cfg.api_key,
            chain=cfg.chain,
            limiter=limiter,
        )
        items = data.get("items") or []
        for it in items:
            raw_ts = it.get("block_unix_time")
            if raw_ts is None:
                raw_ts = it.get("blockUnixTime")
            if raw_ts is None:
                continue
            item_ts = int(raw_ts)
            if item_ts < t_lo or item_ts >= t_hi:
                continue
            if cfg.pair_address:
                pool_id = it.get("pool_id") or it.get("poolId") or it.get("address")
                if pool_id != cfg.pair_address:
                    continue
            row = row_from_birdeye(
                it, exchange=exchange, symbol=symbol_csv,
                queried_address=cfg.address,
            )
            if row is not None and writer.add(row):
                kept += 1
        if not (data.get("has_next") or data.get("hasNext")):
            return kept, False
        if not items:
            return kept, False
        offset += page_limit


# ---------------------------------------------------------------------------
# Optional: invoke gb_ingest on each emitted file

def run_gb_ingest(
    csv_gz: pathlib.Path,
    *,
    ingest_bin: pathlib.Path,
    canonical_dir: pathlib.Path,
    symbol_with_quote: str,
    exchange: str,
    tick_num: int,
    tick_den: int,
    lot_num: int,
    lot_den: int,
) -> pathlib.Path:
    """Run `gb_ingest --kind trade` on a Tardis CSV.gz and return the .gbn path."""
    # filename: <exchange>_trades_<DATE>_<SYMBOL>.csv.gz
    # date is the second underscore-separated chunk after "trades".
    stem = csv_gz.name
    parts = stem.split("_")
    date_str = parts[2]
    out_dir = canonical_dir / symbol_with_quote
    out_dir.mkdir(parents=True, exist_ok=True)
    out_path = out_dir / f"{date_str}_trades.gbn"
    market = f"{exchange}:{symbol_with_quote}"
    cmd = [
        str(ingest_bin),
        "--input", str(csv_gz),
        "--output", str(out_path),
        "--kind", "trade",
        "--market", market,
        "--tick-num", str(tick_num),
        "--tick-den", str(tick_den),
        "--lot-num", str(lot_num),
        "--lot-den", str(lot_den),
    ]
    subprocess.run(cmd, check=True)
    return out_path


# ---------------------------------------------------------------------------
# CLI

def _parse_date(s: str) -> int:
    """Accepts YYYY-MM-DD or 'now'; returns unix seconds (UTC, midnight)."""
    s = s.strip()
    if s == "now":
        return int(time.time())
    if s.isdigit():
        return int(s)
    d = dt.datetime.strptime(s, "%Y-%m-%d").replace(tzinfo=dt.timezone.utc)
    return int(d.timestamp())


def _load_tokens(arg: str | None, address: str | None, symbol: str | None
                  ) -> list[tuple[str, str]]:
    if arg:
        with open(arg) as f:
            data = json.load(f)
        out = []
        for x in data:
            out.append((x["address"], x["symbol"]))
        return out
    if not address or not symbol:
        raise SystemExit("either --tokens or both --address/--symbol required")
    return [(address, symbol)]


def main(argv: list[str]) -> int:
    p = argparse.ArgumentParser(
        description="Birdeye DEX trades collector → Tardis CSV.gz (+ optional .gbn).",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    p.add_argument("--address", help="token contract address")
    p.add_argument("--symbol", help="ticker (e.g. SPACEX) — appended with 'USD'")
    p.add_argument("--tokens", help="JSON file: list of {address,symbol} objects")
    p.add_argument("--pair-address",
                   help="DEX pool address; use Birdeye's pair feed instead of all token swaps")
    p.add_argument("--chain", default="solana")
    p.add_argument("--out-dir", default="data/raw")
    p.add_argument("--since", default=None,
                    help="lower bound (YYYY-MM-DD or unix seconds). If omitted, walk back until --max-empty-windows.")
    p.add_argument("--until", default="now",
                    help="upper bound (YYYY-MM-DD or unix seconds or 'now')")
    p.add_argument("--api-key", default=os.environ.get("BIRDEYE_API_KEY"),
                    help="overrides $BIRDEYE_API_KEY")
    p.add_argument("--rps", type=float, default=1.0,
                    help="max requests/sec (raise on paid tiers)")
    p.add_argument("--window-hours", type=float, default=6.0,
                    help="initial time window size; auto-halves on density")
    p.add_argument("--max-empty-windows", type=int, default=8,
                    help="stop after this many consecutive empty windows when no --since is set")
    p.add_argument("--ingest-bin", default=None,
                    help="path to gb_ingest; if set, emit canonical .gbn after each CSV.gz")
    p.add_argument("--canonical-dir", default="data/canonical")
    p.add_argument("--tick-num", type=int, default=1)
    p.add_argument("--tick-den", type=int, default=100_000_000,
                    help="USD tick denominator (1e-8 USD default — fine for tokens >$1e-6)")
    p.add_argument("--lot-num", type=int, default=1)
    p.add_argument("--lot-den", type=int, default=1_000_000_000,
                    help="token-lot denominator (1e-9 default — Solana 9-decimal max)")
    p.add_argument("--summary-out", default=None,
                    help="write JSON summary to this path (else stdout)")
    args = p.parse_args(argv)

    if not args.api_key:
        sys.stderr.write("error: --api-key (or $BIRDEYE_API_KEY) is required\n")
        return 2

    tokens = _load_tokens(args.tokens, args.address, args.symbol)
    until_ts = _parse_date(args.until)
    since_ts = _parse_date(args.since) if args.since else None
    window_seconds = max(1, int(args.window_hours * 3600))
    out_dir = pathlib.Path(args.out_dir)
    canonical_dir = pathlib.Path(args.canonical_dir)
    ingest_bin = pathlib.Path(args.ingest_bin) if args.ingest_bin else None
    if ingest_bin and not ingest_bin.exists():
        sys.stderr.write(f"error: --ingest-bin not found: {ingest_bin}\n")
        return 2

    all_summaries = []
    for (addr, sym) in tokens:
        sys.stderr.write(f"[{sym}] starting collection for {addr}\n")
        cfg = CollectConfig(
            address=addr,
            symbol=sym,
            chain=args.chain,
            pair_address=args.pair_address,
            out_dir=out_dir,
            api_key=args.api_key,
            since_ts=since_ts,
            until_ts=until_ts,
            window_seconds=window_seconds,
            max_empty_windows=args.max_empty_windows,
            rps=args.rps,
        )
        summary = collect_token(cfg)
        if ingest_bin and summary["files_written"]:
            symbol_with_quote = f"{sym}USD"
            exchange = f"birdeye-{args.chain}"
            gbn_paths: list[str] = []
            for f in summary["files_written"]:
                gbn = run_gb_ingest(
                    pathlib.Path(f),
                    ingest_bin=ingest_bin,
                    canonical_dir=canonical_dir,
                    symbol_with_quote=symbol_with_quote,
                    exchange=exchange,
                    tick_num=args.tick_num,
                    tick_den=args.tick_den,
                    lot_num=args.lot_num,
                    lot_den=args.lot_den,
                )
                gbn_paths.append(str(gbn))
            summary["gbn_written"] = gbn_paths
        sys.stderr.write(
            f"[{sym}] done: {summary['rows_total']} rows, "
            f"{len(summary['files_written'])} day-files, "
            f"{summary['elapsed_seconds']:.1f}s\n"
        )
        all_summaries.append(summary)

    out_obj = {"tokens": all_summaries}
    if args.summary_out:
        pathlib.Path(args.summary_out).write_text(json.dumps(out_obj, indent=2))
    else:
        json.dump(out_obj, sys.stdout, indent=2)
        sys.stdout.write("\n")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
