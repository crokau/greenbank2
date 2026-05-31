#!/usr/bin/env python3
# tools/discovery/harvest_xyz.py — extract xyz: builder-dex fills from the LOCAL
# hl_node_fills mirror and convert to Tardis-format trade CSV.gz (one row per
# public trade) plus a per-(market,day) coverage report.
#
# Source (local, no S3):  data/raw/hl_node_fills/YYYYMMDD/H.lz4   (JSON-lines)
# Output:                 data/raw/hyperliquid_xyz_trades_YYYY-MM-DD_<SYM>.csv.gz
#                         <stats>.json  (per-market per-day trade counts + ts span)
#
# Why this exists: harvest_vntl.py pulls from S3 and writes a row per fill
# EVENT (both maker + taker), which double-counts every trade. For a clean trade
# tape we want ONE row per public trade. Each HL match emits two fill records
# (maker crossed=false, taker crossed=true) sharing a `tid`; we keep only the
# crossed=true (aggressor) record. id = tid (unique per print), NOT oid (an oid
# repeats across the sub-trades of one taker order).
#
# Tardis trade schema (matches tools/ingest/tardis_csv.hpp):
#   exchange,symbol,timestamp,local_timestamp,id,side,price,amount
#   - exchange        = "hyperliquid_xyz"
#   - symbol          = coin with "xyz:" stripped (e.g. NVDA, CL, SP500)
#   - timestamp       = fill `time` (ms) * 1000  -> exchange_ts microseconds
#   - local_timestamp = block `local_time` (ISO ns, UTC) -> recv_ts microseconds
#   - id              = tid
#   - side            = "buy" (taker side B) / "sell" (taker side A) -- aggressor
#   - price, amount   = px, sz (decimal strings, precision preserved)
#
# Determinism: rows sorted by (timestamp, tid); dedup by tid per (coin, day).
# recv_ts parsed as UTC explicitly so output is machine-timezone-independent.

from __future__ import annotations

import argparse
import csv
import gzip
import json
import subprocess
import sys
import time
from concurrent.futures import ProcessPoolExecutor, as_completed
from datetime import date, datetime, timedelta, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SRC = REPO_ROOT / "data" / "raw" / "hl_node_fills"
DEFAULT_OUT = REPO_ROOT / "data" / "raw"
EXCHANGE_TAG = "hyperliquid_xyz"
COIN_PREFIX = "xyz:"
COIN_PREFIX_BYTES = b'"xyz:'

# A fixed reference so naive ISO timestamps convert to epoch microseconds
# without depending on the host timezone (the stdlib .timestamp() on a naive
# datetime silently assumes LOCAL time -- a latent bug in the older harvesters).
_EPOCH = datetime(1970, 1, 1, tzinfo=timezone.utc)


def parse_iso_ns_to_us(s: str) -> int:
    """HL local_time is e.g. '2026-05-24T12:00:00.107324792' (UTC, ns)."""
    if not s:
        return 0
    if "." in s:
        date_part, frac = s.split(".", 1)
    else:
        date_part, frac = s, "0"
    base = datetime.strptime(date_part, "%Y-%m-%dT%H:%M:%S").replace(tzinfo=timezone.utc)
    base_us = int((base - _EPOCH).total_seconds()) * 1_000_000
    frac = (frac + "000000")[:6]
    return base_us + int(frac)


def lz4_lines(path: Path):
    """Stream decompressed lines from an .lz4 shard via the lz4 CLI."""
    proc = subprocess.Popen(
        ["lz4", "-dc", str(path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        bufsize=1024 * 1024,
    )
    try:
        for line in proc.stdout:
            yield line
    finally:
        proc.stdout.close()
        proc.wait()


def process_day(args_tuple) -> dict:
    d_iso, src_root, out_root, markets, force = args_tuple
    d = datetime.strptime(d_iso, "%Y-%m-%d").date()
    day_str = d.strftime("%Y%m%d")
    day_dir = Path(src_root) / day_str
    out_root = Path(out_root)

    rows_by_coin: dict[str, list] = {}
    seen_tids: dict[str, set] = {}
    hours_present = 0
    n_events_seen = 0

    if not day_dir.is_dir():
        return {"date": d_iso, "missing": True, "coins": {}, "hours_present": 0}

    shards = sorted(day_dir.glob("*.lz4"), key=lambda p: int(p.stem))
    for shard in shards:
        present = False
        for raw in lz4_lines(shard):
            if COIN_PREFIX_BYTES not in raw:
                continue
            try:
                rec = json.loads(raw)
            except json.JSONDecodeError:
                continue
            present = True
            local_us = parse_iso_ns_to_us(rec.get("local_time", ""))
            for ev in rec.get("events", []) or []:
                if not (isinstance(ev, list) and len(ev) >= 2):
                    continue
                fill = ev[1]
                if not isinstance(fill, dict):
                    continue
                coin = fill.get("coin", "")
                if not coin.startswith(COIN_PREFIX):
                    continue
                # public trade = aggressor (taker) leg only
                if not fill.get("crossed", False):
                    continue
                sym = coin[len(COIN_PREFIX):]
                if markets and sym not in markets:
                    continue
                n_events_seen += 1
                tid = fill.get("tid")
                if tid is None:
                    continue
                seen = seen_tids.setdefault(sym, set())
                if tid in seen:
                    continue
                seen.add(tid)
                t_ms = fill.get("time")
                ts_us = int(t_ms) * 1000 if t_ms is not None else local_us
                side_raw = (fill.get("side") or "").upper()
                side = "buy" if side_raw.startswith("B") else "sell"
                px = fill.get("px") or "0"
                sz = fill.get("sz") or "0"
                rows_by_coin.setdefault(sym, []).append(
                    [EXCHANGE_TAG, sym, ts_us, local_us, int(tid), side, px, sz]
                )
        if present:
            hours_present += 1

    out_root.mkdir(parents=True, exist_ok=True)
    coins_stat = {}
    for sym, rows in rows_by_coin.items():
        rows.sort(key=lambda r: (r[2], r[4]))  # (ts_us, tid)
        out_path = out_root / f"hyperliquid_xyz_trades_{d_iso}_{sym}.csv.gz"
        coins_stat[sym] = {
            "trades": len(rows),
            "first_ts_us": rows[0][2] if rows else 0,
            "last_ts_us": rows[-1][2] if rows else 0,
            "volume": sum(float(r[7]) for r in rows),
        }
        if out_path.exists() and not force:
            continue
        tmp = out_path.with_suffix(".csv.gz.tmp")
        with gzip.open(tmp, "wt", newline="", encoding="utf-8") as fh:
            w = csv.writer(fh)
            w.writerow(["exchange", "symbol", "timestamp", "local_timestamp",
                        "id", "side", "price", "amount"])
            for r in rows:
                w.writerow([r[0], r[1], str(r[2]), str(r[3]), str(r[4]),
                            r[5], r[6], r[7]])
        tmp.rename(out_path)

    return {"date": d_iso, "missing": False, "coins": coins_stat,
            "hours_present": hours_present}


def date_range(start: date, end: date):
    d = start
    while d <= end:
        yield d
        d += timedelta(days=1)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--start", required=True, help="YYYY-MM-DD inclusive")
    ap.add_argument("--end", required=True, help="YYYY-MM-DD inclusive")
    ap.add_argument("--src", default=str(DEFAULT_SRC))
    ap.add_argument("--out", default=str(DEFAULT_OUT))
    ap.add_argument("--markets", default="",
                    help="comma list of syms to keep (default: all xyz markets)")
    ap.add_argument("--parallel", type=int, default=6)
    ap.add_argument("--stats", default=str(REPO_ROOT / "data" / "raw" / "xyz_coverage.json"))
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    start = datetime.strptime(args.start, "%Y-%m-%d").date()
    end = datetime.strptime(args.end, "%Y-%m-%d").date()
    markets = set(s for s in args.markets.split(",") if s) if args.markets else None
    days = [d.strftime("%Y-%m-%d") for d in date_range(start, end)]

    sys.stderr.write(f"harvest_xyz: {len(days)} days, parallel={args.parallel}, "
                     f"markets={'ALL' if not markets else sorted(markets)}\n")
    sys.stderr.flush()

    coverage: dict[str, dict] = {}  # sym -> {date -> stat}
    t0 = time.time()
    done = 0
    tasks = [(d, args.src, args.out, markets, args.force) for d in days]
    with ProcessPoolExecutor(max_workers=args.parallel) as ex:
        futs = {ex.submit(process_day, t): t[0] for t in tasks}
        for fut in as_completed(futs):
            d = futs[fut]
            try:
                res = fut.result()
            except Exception as e:
                sys.stderr.write(f"ERR {d}: {type(e).__name__}: {e}\n")
                continue
            done += 1
            for sym, st in res["coins"].items():
                coverage.setdefault(sym, {})[res["date"]] = st
            tot = sum(st["trades"] for st in res["coins"].values())
            el = time.time() - t0
            eta = (len(days) - done) / (done / el) / 60 if done and el else 0
            tag = "MISSING" if res.get("missing") else f"{res['hours_present']:>2}/24h"
            sys.stderr.write(f"  [{done}/{len(days)}] {res['date']} {tag} "
                             f"coins={len(res['coins']):>3} trades={tot:>8} "
                             f"ETA={eta:.1f}m\n")
            sys.stderr.flush()

    Path(args.stats).write_text(json.dumps(coverage, indent=2, sort_keys=True))
    sys.stderr.write(f"\nDONE in {(time.time()-t0)/60:.1f}m. coverage -> {args.stats}\n")


if __name__ == "__main__":
    main()
