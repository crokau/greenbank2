#!/usr/bin/env python3
# tools/ingest/fetch_hyperliquid.py — pull Hyperliquid S3 archive, emit Tardis CSV.gz.
#
# End goal: drop files into data/raw/ with names that match the existing
# binance-futures Tardis convention so `gb_ingest` consumes them unchanged.
#
#   data/raw/hyperliquid_trades_2025-05-15_BTCUSDT.csv.gz
#   data/raw/hyperliquid_incremental_book_L2_2025-05-15_BTCUSDT.csv.gz
#
# Tardis columns (lock-step with tools/ingest/tardis_csv.hpp):
#   trades: exchange,symbol,timestamp,local_timestamp,id,side,price,amount
#   L2:     exchange,symbol,timestamp,local_timestamp,is_snapshot,side,price,amount
# `timestamp` and `local_timestamp` are microseconds since epoch. Both fields are
# preserved end-to-end (two-clock invariant, see core/event.hpp).
#
# Source bucket: s3://hyperliquid-archive (region ap-northeast-1, REQUESTER-PAYS).
# VERIFIED archive layout (2026-05-25):
#   market_data/YYYYMMDD/H/l2Book/COIN.lz4         L2 book snapshots/diffs
#   asset_ctxs/YYYYMMDD.csv.lz4                    daily mark/OI/funding rollup
# NOTE: there is NO public trades stream and NO node_fills archive. HL only
# publishes book data. Use the /info recentTrades endpoint for trade-by-trade
# data with user addresses (see tools/discovery/hl_oi_holders.py). Recent
# dates lag by ~30 days and may not have all 24 hours populated.
#
# Subcommands:
#   peek    — fetch one hour, decompress, print first N raw lines
#   fetch   — download lz4 hours into data/raw/hl_cache/{coin}/{YYYY-MM-DD}/{HH}.lz4
#   convert — read cached lz4 hours, emit Tardis CSV.gz for a coin/day
#   prepare — fetch + convert (the usual entrypoint)
#
# After cloning the repo: pip install boto3 lz4 (in greenbank2/.venv or system).
# AWS creds: standard chain. On EC2, attach an IAM role; locally, ~/.aws/credentials.

from __future__ import annotations

import argparse
import csv
import gzip
import io
import json
import os
import sys
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Iterable, Iterator

try:
    import boto3
    import botocore
    import lz4.frame
except ImportError as exc:
    sys.stderr.write(
        f"missing dep: {exc.name}. install with: pip install boto3 lz4\n"
    )
    sys.exit(2)


BUCKET = "hyperliquid-archive"
REGION = "ap-northeast-1"
EXCHANGE_TAG = "hyperliquid"
US_PER_MS = 1000

# Default cache + output paths are relative to the repo root.
REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_RAW = REPO_ROOT / "data" / "raw"
DEFAULT_CACHE = DEFAULT_RAW / "hl_cache"


# ---------- S3 layer ---------------------------------------------------------


def s3_client():
    return boto3.client("s3", region_name=REGION)


def s3_key(d: date, hour: int, kind: str, coin: str) -> str:
    # market_data/20250515/3/l2Book/BTC.lz4
    return f"market_data/{d.strftime('%Y%m%d')}/{hour}/{kind}/{coin}.lz4"


def s3_get_bytes(client, key: str) -> bytes:
    obj = client.get_object(Bucket=BUCKET, Key=key, RequestPayer="requester")
    return obj["Body"].read()


def s3_head(client, key: str) -> bool:
    try:
        client.head_object(Bucket=BUCKET, Key=key, RequestPayer="requester")
        return True
    except botocore.exceptions.ClientError as e:
        if e.response["Error"]["Code"] in ("404", "NoSuchKey"):
            return False
        raise


# ---------- HL JSON decoders -------------------------------------------------
#
# These are the ONLY format-aware functions in this file. If HL's schema differs
# from what's assumed below, this is the single place to edit. Use the `peek`
# subcommand to dump real lines, then adjust the field names here to match.
#
# Assumptions (verify with peek before trusting):
#   l2Book line  : {"time": <ms>, "coin": "BTC",
#                   "levels": [bids:[{"px","sz","n"}, ...], asks:[...]],
#                   ...possibly diff/snapshot flag...}
#   trades line  : {"time": <ms>, "coin": "BTC", "px": "...", "sz": "...",
#                   "side": "B"|"A", "tid": 12345, ...}


@dataclass
class TardisTrade:
    ts_us: int           # exchange ts (HL `time` * 1000)
    recv_ts_us: int      # collector recv ts; HL archive doesn't provide one,
                         # so we default recv_ts = ts_us (see TWO_CLOCK note)
    trade_id: int
    side: str            # "buy" | "sell" (aggressor)
    price: float
    amount: float


@dataclass
class TardisBookRow:
    ts_us: int
    recv_ts_us: int
    is_snapshot: bool
    side: str            # "bid" | "ask"
    price: float
    amount: float


# TWO_CLOCK note: HL's published archive only carries a single exchange timestamp.
# For the two-clock invariant we set recv_ts_us := ts_us. This means
# adverse-selection analysis on HL-sourced sim is degenerate (no jitter), but
# replay determinism and ordering are unaffected. Document this in the run log.


def decode_hl_trade(line: bytes) -> TardisTrade | None:
    """Map one HL trades line → TardisTrade. Return None to skip malformed."""
    try:
        rec = json.loads(line)
    except json.JSONDecodeError:
        return None
    # Some HL archive formats wrap records under {"channel": "...", "data": {...}}
    if isinstance(rec, dict) and "data" in rec and "time" not in rec:
        rec = rec["data"]
    try:
        ts_ms = int(rec["time"])
        price = float(rec["px"])
        amount = float(rec["sz"])
        # HL side: "B" = buy aggressor, "A" = sell aggressor.
        hl_side = rec.get("side") or rec.get("dir") or ""
        side = "buy" if hl_side.upper().startswith("B") else "sell"
        # HL trade id field is variously tid/id/trade_id depending on archive vintage.
        tid = int(rec.get("tid") or rec.get("id") or rec.get("trade_id") or 0)
    except (KeyError, TypeError, ValueError):
        return None
    ts_us = ts_ms * US_PER_MS
    return TardisTrade(ts_us, ts_us, tid, side, price, amount)


def decode_hl_book(line: bytes) -> list[TardisBookRow]:
    """Map one HL l2Book line → list[TardisBookRow] (one per price level)."""
    try:
        rec = json.loads(line)
    except json.JSONDecodeError:
        return []
    if isinstance(rec, dict) and "data" in rec and "time" not in rec:
        rec = rec["data"]
    if not isinstance(rec, dict):
        return []
    ts_ms = rec.get("time")
    levels = rec.get("levels")
    if ts_ms is None or not isinstance(levels, list) or len(levels) < 2:
        return []
    ts_us = int(ts_ms) * US_PER_MS
    is_snap = bool(rec.get("isSnapshot", True))  # default treat each msg as snap
    out: list[TardisBookRow] = []
    # levels[0] = bids, levels[1] = asks (HL convention).
    for side_name, side_levels in (("bid", levels[0]), ("ask", levels[1])):
        if not isinstance(side_levels, list):
            continue
        for lvl in side_levels:
            try:
                px = float(lvl["px"])
                sz = float(lvl["sz"])
            except (KeyError, TypeError, ValueError):
                continue
            out.append(TardisBookRow(ts_us, ts_us, is_snap, side_name, px, sz))
    return out


# ---------- CSV writers ------------------------------------------------------


TRADE_HEADER = ["exchange", "symbol", "timestamp", "local_timestamp",
                "id", "side", "price", "amount"]
BOOK_HEADER = ["exchange", "symbol", "timestamp", "local_timestamp",
               "is_snapshot", "side", "price", "amount"]


def open_csv_gz(path: Path):
    path.parent.mkdir(parents=True, exist_ok=True)
    return gzip.open(path, "wt", newline="", encoding="utf-8")


def write_trades_csv(out_path: Path, symbol: str, rows: Iterable[TardisTrade]) -> int:
    n = 0
    with open_csv_gz(out_path) as fh:
        w = csv.writer(fh)
        w.writerow(TRADE_HEADER)
        for r in rows:
            w.writerow([EXCHANGE_TAG, symbol, r.ts_us, r.recv_ts_us,
                        r.trade_id, r.side, _fmt_num(r.price), _fmt_num(r.amount)])
            n += 1
    return n


def write_book_csv(out_path: Path, symbol: str, rows: Iterable[TardisBookRow]) -> int:
    n = 0
    with open_csv_gz(out_path) as fh:
        w = csv.writer(fh)
        w.writerow(BOOK_HEADER)
        for r in rows:
            w.writerow([EXCHANGE_TAG, symbol, r.ts_us, r.recv_ts_us,
                        "true" if r.is_snapshot else "false",
                        r.side, _fmt_num(r.price), _fmt_num(r.amount)])
            n += 1
    return n


def _fmt_num(x: float) -> str:
    # Tardis-style: trim trailing zeros, no scientific notation for normal sizes.
    s = f"{x:.10f}".rstrip("0").rstrip(".")
    return s if s else "0"


# ---------- Cache layer ------------------------------------------------------


def cache_path(cache_root: Path, coin: str, kind: str, d: date, hour: int) -> Path:
    return cache_root / coin / kind / d.strftime("%Y-%m-%d") / f"{hour:02d}.lz4"


def fetch_hour(client, coin: str, kind: str, d: date, hour: int,
               cache_root: Path, force: bool = False) -> Path | None:
    out = cache_path(cache_root, coin, kind, d, hour)
    if out.exists() and not force:
        return out
    key = s3_key(d, hour, kind, coin)
    try:
        data = s3_get_bytes(client, key)
    except botocore.exceptions.ClientError as e:
        code = e.response["Error"]["Code"]
        if code in ("404", "NoSuchKey"):
            return None  # missing hour is normal (e.g. coin not listed yet)
        raise
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(".lz4.tmp")
    tmp.write_bytes(data)
    tmp.rename(out)
    return out


def iter_lines_lz4(path: Path) -> Iterator[bytes]:
    # lz4.frame.open returns a binary file-like; iterate line-by-line to keep
    # memory bounded even for large hourly files.
    with lz4.frame.open(str(path), mode="rb") as fh:
        for line in fh:
            yield line.rstrip(b"\n")


# ---------- High-level operations -------------------------------------------


def date_range(start: date, end: date) -> Iterator[date]:
    d = start
    while d <= end:
        yield d
        d += timedelta(days=1)


def cmd_peek(args: argparse.Namespace) -> int:
    d = _parse_date(args.date)
    client = s3_client()
    key = s3_key(d, args.hour, args.kind, args.coin)
    sys.stderr.write(f"GET s3://{BUCKET}/{key}\n")
    blob = s3_get_bytes(client, key)
    fh = lz4.frame.decompress(blob)
    lines = fh.split(b"\n")
    n = max(1, args.n)
    for line in lines[:n]:
        if not line:
            continue
        sys.stdout.write(line.decode("utf-8", errors="replace") + "\n")
    sys.stderr.write(f"({len(lines)} lines total, {len(blob)}B compressed)\n")
    return 0


def cmd_fetch(args: argparse.Namespace) -> int:
    start = _parse_date(args.start)
    end = _parse_date(args.end)
    cache_root = Path(args.cache).resolve()
    client = s3_client()

    jobs: list[tuple[str, str, date, int]] = []
    for coin in args.coins:
        for d in date_range(start, end):
            for h in range(24):
                for kind in args.kinds:
                    jobs.append((coin, kind, d, h))

    fetched = missing = cached = 0
    with ThreadPoolExecutor(max_workers=args.parallel) as ex:
        futs = {
            ex.submit(fetch_hour, client, coin, kind, d, h, cache_root, args.force):
                (coin, kind, d, h)
            for (coin, kind, d, h) in jobs
        }
        for fut in as_completed(futs):
            coin, kind, d, h = futs[fut]
            try:
                p = fut.result()
            except Exception as e:
                sys.stderr.write(f"ERR {coin} {kind} {d} {h:02d}: {e}\n")
                continue
            if p is None:
                missing += 1
            elif p.stat().st_mtime > (datetime.now() - timedelta(seconds=5)).timestamp():
                fetched += 1
                sys.stderr.write(f"GOT {coin} {kind} {d} {h:02d}\n")
            else:
                cached += 1
    sys.stderr.write(
        f"fetch done: {fetched} new, {cached} cached, {missing} missing\n"
    )
    return 0


def cmd_convert(args: argparse.Namespace) -> int:
    cache_root = Path(args.cache).resolve()
    raw_root = Path(args.raw).resolve()
    suffix = args.symbol_suffix
    for coin in args.coins:
        symbol = f"{coin}{suffix}"
        for d in date_range(_parse_date(args.start), _parse_date(args.end)):
            _convert_day(cache_root, raw_root, coin, symbol, d, args.kinds)
    return 0


def _convert_day(cache_root: Path, raw_root: Path, coin: str, symbol: str,
                 d: date, kinds: list[str]) -> None:
    date_str = d.strftime("%Y-%m-%d")

    if "trades" in kinds:
        out = raw_root / f"hyperliquid_trades_{date_str}_{symbol}.csv.gz"
        def trade_iter() -> Iterator[TardisTrade]:
            for h in range(24):
                p = cache_path(cache_root, coin, "trades", d, h)
                if not p.exists():
                    continue
                for line in iter_lines_lz4(p):
                    if not line:
                        continue
                    rec = decode_hl_trade(line)
                    if rec is not None:
                        yield rec
        n = write_trades_csv(out, symbol, trade_iter())
        sys.stderr.write(f"WROTE {out.name} ({n} rows)\n")

    if "l2Book" in kinds or "book" in kinds:
        out = raw_root / f"hyperliquid_incremental_book_L2_{date_str}_{symbol}.csv.gz"
        def book_iter() -> Iterator[TardisBookRow]:
            for h in range(24):
                p = cache_path(cache_root, coin, "l2Book", d, h)
                if not p.exists():
                    continue
                for line in iter_lines_lz4(p):
                    if not line:
                        continue
                    for row in decode_hl_book(line):
                        yield row
        n = write_book_csv(out, symbol, book_iter())
        sys.stderr.write(f"WROTE {out.name} ({n} rows)\n")


def cmd_prepare(args: argparse.Namespace) -> int:
    rc = cmd_fetch(args)
    if rc != 0:
        return rc
    return cmd_convert(args)


# ---------- CLI --------------------------------------------------------------


def _parse_date(s: str) -> date:
    return datetime.strptime(s, "%Y-%m-%d").date()


def _add_common(p: argparse.ArgumentParser, with_dates: bool = True) -> None:
    p.add_argument("--coins", nargs="+", required=True,
                   help="HL coin symbols (e.g. BTC ETH SOL)")
    if with_dates:
        p.add_argument("--start", required=True, help="YYYY-MM-DD inclusive")
        p.add_argument("--end", required=True, help="YYYY-MM-DD inclusive")
    p.add_argument("--cache", default=str(DEFAULT_CACHE),
                   help="local lz4 cache root (default: data/raw/hl_cache)")
    p.add_argument("--kinds", nargs="+", default=["l2Book"],
                   help="archive kinds (only 'l2Book' is published by HL today)")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    pk = sub.add_parser("peek", help="download one hourly file, print first N lines")
    pk.add_argument("--coin", required=True)
    pk.add_argument("--date", required=True, help="YYYY-MM-DD")
    pk.add_argument("--hour", type=int, default=0)
    pk.add_argument("--kind", default="l2Book", choices=["l2Book", "trades"])
    pk.add_argument("-n", type=int, default=5, help="lines to print")
    pk.set_defaults(func=cmd_peek)

    fe = sub.add_parser("fetch", help="download lz4 hours into local cache")
    _add_common(fe)
    fe.add_argument("--parallel", type=int, default=8)
    fe.add_argument("--force", action="store_true",
                    help="re-download even if cached")
    fe.set_defaults(func=cmd_fetch)

    cv = sub.add_parser("convert", help="cached lz4 → Tardis CSV.gz")
    _add_common(cv)
    cv.add_argument("--raw", default=str(DEFAULT_RAW),
                    help="Tardis raw dir (default: data/raw)")
    cv.add_argument("--symbol-suffix", default="USDT",
                    help="appended to HL coin to form symbol (default: USDT → BTCUSDT)")
    cv.set_defaults(func=cmd_convert)

    pr = sub.add_parser("prepare", help="fetch + convert (usual entrypoint)")
    _add_common(pr)
    pr.add_argument("--parallel", type=int, default=8)
    pr.add_argument("--force", action="store_true")
    pr.add_argument("--raw", default=str(DEFAULT_RAW))
    pr.add_argument("--symbol-suffix", default="USDT")
    pr.set_defaults(func=cmd_prepare)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
