#!/usr/bin/env python3
# tools/discovery/harvest_vntl.py — long-running crawl of HL node_fills_by_block
# to extract every Ventuals (vntl:*) fill and convert to Tardis-format CSV.gz.
#
# Source: s3://hl-mainnet-node-data/node_fills_by_block/hourly/YYYYMMDD/H.lz4
# Output: data/raw/hyperliquid_vntl_trades_YYYY-MM-DD_<COIN>.csv.gz
#         /tmp/hl_addrs_vntl_full.txt   (dedup'd 0x addresses)
#         /tmp/harvest_vntl_progress.json
#
# Tardis schema (columns match tools/ingest/tardis_csv.hpp):
#   exchange,symbol,timestamp,local_timestamp,id,side,price,amount
# - exchange       : "hyperliquid_vntl"
# - symbol         : COIN with "vntl:" prefix stripped (e.g. ANTHROPIC)
# - timestamp      : event time field, microseconds
# - local_timestamp: block local_time, microseconds
# - id             : oid (numeric order id from the fill record)
# - side           : "buy" (HL side="B") / "sell" (HL side="A") — aggressor
# - price          : px (as decimal)
# - amount         : sz (as decimal)
#
# Hidden costs to remember:
# - hl-mainnet-node-data is REQUESTER-PAYS. Each hour file is ~25MB compressed.
#   30 days × 24h = 720 files ≈ 18GB. You pay request+egress.
# - lz4 decompression is ~5x → ~100MB raw per hour. CPU-bound on parse.

from __future__ import annotations

import argparse
import csv
import gzip
import io
import json
import os
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import date, datetime, timedelta
from pathlib import Path

import boto3
import botocore
import lz4.frame


BUCKET = "hl-mainnet-node-data"
REGION = "ap-northeast-1"
HOURLY_PREFIX = "node_fills_by_block/hourly"
EXCHANGE_TAG = "hyperliquid_vntl"
COIN_PREFIX = "vntl:"

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OUT = REPO_ROOT / "data" / "raw"
DEFAULT_ADDR_FILE = Path("/tmp/hl_addrs_vntl_full.txt")
DEFAULT_PROGRESS = Path("/tmp/harvest_vntl_progress.json")
DEFAULT_STATS    = Path("/tmp/harvest_vntl_stats.json")


# ---------- helpers ---------------------------------------------------------


def parse_iso_ns_to_us(s: str) -> int:
    # HL local_time is "2026-05-24T12:00:00.107324792" (nanoseconds).
    # Stdlib datetime only handles microseconds, so split on "." and combine.
    if "." in s:
        date_part, frac = s.split(".", 1)
    else:
        date_part, frac = s, "0"
    base = datetime.strptime(date_part, "%Y-%m-%dT%H:%M:%S")
    base_us = int(base.timestamp() * 1_000_000)
    # frac may have 1..9 digits; pad/truncate to 6 (us)
    frac = (frac + "000000")[:6]
    return base_us + int(frac)


def fmt_num(x) -> str:
    if isinstance(x, str):
        return x  # already a decimal string from HL — preserve precision
    s = f"{float(x):.10f}".rstrip("0").rstrip(".")
    return s if s else "0"


def stripped_symbol(coin: str) -> str:
    return coin.split(":", 1)[1] if ":" in coin else coin


# ---------- per-day worker --------------------------------------------------


def s3_client():
    # boto3 clients aren't thread-safe but creating one per worker is cheap.
    return boto3.client("s3", region_name=REGION)


def process_day(d: date, out_root: Path, force: bool = False) -> dict:
    """Pull all 24 hourly files for `d`, filter vntl fills, write per-coin
    daily CSV.gz, return (addresses, counts)."""
    c = s3_client()
    # per-coin row buffer for this day
    rows_by_coin: dict[str, list[list[str]]] = {}
    addrs: set[str] = set()
    fills = 0
    blocks = 0
    hours_present = 0

    date_str = d.strftime("%Y-%m-%d")
    day_str  = d.strftime("%Y%m%d")

    for h in range(24):
        key = f"{HOURLY_PREFIX}/{day_str}/{h}.lz4"
        try:
            blob = c.get_object(Bucket=BUCKET, Key=key, RequestPayer="requester")["Body"].read()
        except botocore.exceptions.ClientError as e:
            code = e.response["Error"]["Code"]
            if code in ("404", "NoSuchKey"):
                continue
            raise
        try:
            data = lz4.frame.decompress(blob)
        except Exception as e:
            sys.stderr.write(f"  lz4 fail {key}: {e}\n")
            continue
        hours_present += 1

        # Stream lines — byte-filter first since vntl events are sparse (~99%
        # of blocks have zero vntl fills; parsing each one is the hot path).
        VNTL_BYTES = b'"vntl:'
        for line in data.split(b"\n"):
            if not line or VNTL_BYTES not in line:
                continue
            try:
                rec = json.loads(line)
            except json.JSONDecodeError:
                continue
            blocks += 1
            local_time_iso = rec.get("local_time")
            local_us = parse_iso_ns_to_us(local_time_iso) if local_time_iso else 0
            for ev in rec.get("events", []) or []:
                if not (isinstance(ev, list) and len(ev) >= 2):
                    continue
                addr = ev[0]
                fill = ev[1]
                if not isinstance(fill, dict):
                    continue
                coin = fill.get("coin", "")
                if not coin.startswith(COIN_PREFIX):
                    continue
                fills += 1
                addrs.add(addr.lower())
                # exchange timestamp: HL `time` is ms since epoch
                t_ms = fill.get("time")
                ts_us = int(t_ms) * 1000 if t_ms is not None else local_us
                side_raw = (fill.get("side") or "").upper()
                side = "buy" if side_raw.startswith("B") else "sell"
                px = fill.get("px") or "0"
                sz = fill.get("sz") or "0"
                oid = fill.get("oid") or fill.get("tid") or 0
                sym = stripped_symbol(coin)
                rows_by_coin.setdefault(sym, []).append([
                    EXCHANGE_TAG, sym, str(ts_us), str(local_us),
                    str(int(oid)) if isinstance(oid, (int, float)) else str(oid),
                    side, fmt_num(px), fmt_num(sz),
                ])

    # Write per-coin daily CSV.gz atomically.
    out_root.mkdir(parents=True, exist_ok=True)
    written_files = 0
    for sym, rows in rows_by_coin.items():
        out_path = out_root / f"hyperliquid_vntl_trades_{date_str}_{sym}.csv.gz"
        if out_path.exists() and not force:
            # day already done for this coin — skip
            continue
        # Sort by ts_us for determinism
        rows.sort(key=lambda r: int(r[2]))
        tmp = out_path.with_suffix(".csv.gz.tmp")
        with gzip.open(tmp, "wt", newline="", encoding="utf-8") as fh:
            w = csv.writer(fh)
            w.writerow(["exchange", "symbol", "timestamp", "local_timestamp",
                        "id", "side", "price", "amount"])
            w.writerows(rows)
        tmp.rename(out_path)
        written_files += 1

    return {
        "date": date_str,
        "addresses": addrs,
        "fills": fills,
        "blocks": blocks,
        "hours_present": hours_present,
        "files_written": written_files,
        "coins_with_fills": len(rows_by_coin),
    }


# ---------- coordinator -----------------------------------------------------


def date_range(start: date, end: date):
    d = start
    while d <= end:
        yield d
        d += timedelta(days=1)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--start", required=True, help="YYYY-MM-DD inclusive")
    ap.add_argument("--end", required=True, help="YYYY-MM-DD inclusive (usually yesterday)")
    ap.add_argument("--out", default=str(DEFAULT_OUT), help="Tardis CSV.gz output root")
    ap.add_argument("--addr-out", default=str(DEFAULT_ADDR_FILE))
    ap.add_argument("--progress", default=str(DEFAULT_PROGRESS))
    ap.add_argument("--stats", default=str(DEFAULT_STATS))
    ap.add_argument("--parallel", type=int, default=6,
                    help="concurrent day workers (each does 24 sequential GETs)")
    ap.add_argument("--force", action="store_true",
                    help="re-process days even if their CSV.gz exists")
    args = ap.parse_args()

    start = datetime.strptime(args.start, "%Y-%m-%d").date()
    end   = datetime.strptime(args.end,   "%Y-%m-%d").date()
    out_root = Path(args.out)
    progress_path = Path(args.progress)
    addr_path     = Path(args.addr_out)
    stats_path    = Path(args.stats)

    # Resume support: load already-done days
    done_days: set[str] = set()
    if progress_path.exists() and not args.force:
        try:
            done_days = set(json.loads(progress_path.read_text()).get("done", []))
            sys.stderr.write(f"resuming: {len(done_days)} days already done\n")
        except Exception:
            pass

    # Global address pool — load existing if resuming
    all_addrs: set[str] = set()
    if addr_path.exists() and not args.force:
        for ln in addr_path.read_text().splitlines():
            ln = ln.strip().lower()
            if ln.startswith("0x") and len(ln) == 42:
                all_addrs.add(ln)
        sys.stderr.write(f"loaded {len(all_addrs)} prior addresses\n")

    addr_lock = threading.Lock()
    done_lock = threading.Lock()

    days_todo = [d for d in date_range(start, end) if d.strftime("%Y-%m-%d") not in done_days]
    total_days = len(days_todo)
    sys.stderr.write(f"plan: {total_days} days, {args.parallel} parallel workers\n")
    sys.stderr.write(f"writing CSVs to {out_root}\n")
    sys.stderr.write(f"addresses → {addr_path}\n")
    sys.stderr.write(f"progress  → {progress_path}\n")
    sys.stderr.flush()

    t0 = time.time()
    total_fills = 0
    total_files = 0
    days_done = 0

    def persist_state():
        # Atomic writes
        tmp_addr = addr_path.with_suffix(".tmp")
        with addr_lock:
            tmp_addr.write_text("\n".join(sorted(all_addrs)) + "\n")
        tmp_addr.rename(addr_path)

        with done_lock:
            done_snapshot = sorted(done_days)
        tmp_p = progress_path.with_suffix(".tmp")
        tmp_p.write_text(json.dumps({"done": done_snapshot, "total_addrs": len(all_addrs)}, indent=2))
        tmp_p.rename(progress_path)

    with ThreadPoolExecutor(max_workers=args.parallel) as ex:
        futs = {ex.submit(process_day, d, out_root, args.force): d for d in days_todo}
        for fut in as_completed(futs):
            d = futs[fut]
            try:
                res = fut.result()
            except Exception as e:
                sys.stderr.write(f"ERR {d}: {type(e).__name__}: {e}\n")
                continue
            with addr_lock:
                all_addrs |= res["addresses"]
            with done_lock:
                done_days.add(res["date"])
            total_fills += res["fills"]
            total_files += res["files_written"]
            days_done += 1
            elapsed = time.time() - t0
            rate = days_done / elapsed if elapsed else 0
            remaining = (total_days - days_done) / rate if rate else 0
            sys.stderr.write(
                f"  [{days_done}/{total_days}] {res['date']}  "
                f"fills={res['fills']:>6}  files={res['files_written']:>2}  "
                f"hours={res['hours_present']:>2}/24  "
                f"addrs={len(all_addrs):>5}  "
                f"ETA={remaining/60:.1f}m\n"
            )
            sys.stderr.flush()
            if days_done % 5 == 0:
                persist_state()

    persist_state()
    stats_path.write_text(json.dumps({
        "start": args.start, "end": args.end,
        "days_scanned": total_days,
        "total_fills": total_fills,
        "files_written": total_files,
        "total_addresses": len(all_addrs),
        "wall_seconds": round(time.time() - t0, 1),
    }, indent=2))
    sys.stderr.write(
        f"\nDONE: {total_days} days, {total_fills:,} vntl fills, "
        f"{total_files} CSV files, {len(all_addrs):,} unique addresses, "
        f"{(time.time()-t0)/60:.1f} min wall\n"
    )


if __name__ == "__main__":
    main()
