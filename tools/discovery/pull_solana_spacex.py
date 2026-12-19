#!/usr/bin/env python3
# tools/discovery/pull_solana_spacex.py — pull all Prestocks SPACEX trades from
# Solana (Birdeye /defi/v3/token/txs) into one CSV with owner (wallet) preserved.
#
# Unlike the standard Tardis-format collector, this keeps the wallet address
# so we can do cross-venue wallet analysis (overlap with HL vntl:SPACEX +
# xyz:SPCX traders).
#
# Schema:
#   ts_ms,price_usd,size_tokens,size_usd,side,source_dex,owner,tx_hash,pool_id
#
# Walks backwards in time windows (10k offset cap workaround), auto-stops
# after N consecutive empty windows.

from __future__ import annotations
from pathlib import Path
import argparse, csv, json, os, socket, sys, time, urllib.error, urllib.request

BIRDEYE_URL = "https://public-api.birdeye.so/defi/v3/token/txs"
MINT = "PreANxuXjsy2pvisWWMNB6YaJNzr7681wJJr2rHsfTh"


def get(url, headers, retries=8):
    last = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers=headers)
            with urllib.request.urlopen(req, timeout=60) as r:
                body = r.read()
            obj = json.loads(body)
            if isinstance(obj, dict) and obj.get("success") is False:
                msg = obj.get("message", "")
                if "too many" in msg.lower() or "rate" in msg.lower():
                    time.sleep(min(2 ** attempt, 30))
                    continue
            return obj
        except urllib.error.HTTPError as e:
            last = e
            if e.code in (429, 403, 500, 502, 503, 504):
                time.sleep(min(2 ** attempt, 30))
                continue
            time.sleep(min(2 ** attempt, 10))
        except (urllib.error.URLError, TimeoutError, socket.timeout, ConnectionError) as e:
            last = e
            time.sleep(min(2 ** attempt, 30))
    raise RuntimeError(f"get failed after {retries}: {last}")


def page(mint, lo, hi, offset, limit, key):
    # Drop tx_type=swap — triggers spurious rate-limit on this tier.
    url = (f"{BIRDEYE_URL}?address={mint}&offset={offset}&limit={limit}"
           f"&sort_type=desc&before_time={hi}&after_time={lo}")
    return get(url, {"X-API-KEY": key, "x-chain": "solana",
                     "accept": "application/json",
                     "user-agent": "gb2-spacex-puller/1"})


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mint", default=MINT)
    ap.add_argument("--out", default=str(Path(__file__).resolve().parents[2] / "results/spacex_unified_solana.csv"))
    ap.add_argument("--rps", type=float, default=1.0)
    ap.add_argument("--window-hours", type=float, default=6.0)
    ap.add_argument("--max-empty-windows", type=int, default=8)
    ap.add_argument("--since", type=int, default=None, help="unix seconds floor")
    ap.add_argument("--until", type=int, default=None, help="unix seconds ceiling (default: now)")
    args = ap.parse_args()

    key = os.environ.get("BIRDEYE_API_KEY")
    if not key:
        sys.stderr.write("BIRDEYE_API_KEY not set\n"); return 2

    hi = args.until or int(time.time())
    win = int(args.window_hours * 3600)
    lo = hi - win

    rows = []
    empties = 0
    t0 = time.time()
    last_req = 0.0
    interval = 1.0 / args.rps

    sys.stderr.write(f"pulling SPACEX trades, window={args.window_hours}h, max_empty={args.max_empty_windows}\n")
    sys.stderr.flush()

    while True:
        if args.since and lo < args.since:
            sys.stderr.write(f"reached --since floor\n"); break
        if empties >= args.max_empty_windows:
            sys.stderr.write(f"hit {empties} consecutive empty windows — assuming token genesis\n")
            break
        offset = 0
        window_rows = 0
        while True:
            dt = time.time() - last_req
            if dt < interval: time.sleep(interval - dt)
            last_req = time.time()
            try:
                resp = page(args.mint, lo, hi, offset, 50, key)
            except urllib.error.HTTPError as e:
                sys.stderr.write(f"HTTP {e.code} at offset {offset}: {e}\n")
                if e.code == 403: return 3
                break
            items = (resp.get("data") or {}).get("items") or []
            has_next = (resp.get("data") or {}).get("has_next", False)
            for it in items:
                base = it.get("from") or {}
                quote = it.get("to") or {}
                # determine which side has our token
                if base.get("address") == args.mint:
                    px = float(it.get("price_pair") or base.get("price") or 0)
                    sz = float(base.get("ui_amount") or 0)
                    sz_usd = float(quote.get("ui_amount") or 0) * float(quote.get("price") or 0)
                elif quote.get("address") == args.mint:
                    px = float(it.get("price_pair") or quote.get("price") or 0)
                    sz = float(quote.get("ui_amount") or 0)
                    sz_usd = float(base.get("ui_amount") or 0) * float(base.get("price") or 0)
                else:
                    continue
                rows.append({
                    "source": "solana:" + (it.get("source") or "?"),
                    "ts_ms": int(it.get("block_unix_time", 0)) * 1000,
                    "price": px,
                    "size_tokens": sz,
                    "size_usd": float(it.get("volume_usd") or sz_usd or 0),
                    "side": it.get("side"),
                    "address": it.get("owner"),
                    "tx_hash": it.get("tx_hash"),
                    "pool_id": it.get("pool_id"),
                    "interacted_program_id": it.get("interacted_program_id"),
                    "block_number": it.get("block_number"),
                })
                window_rows += 1
            offset += len(items)
            if not has_next or offset >= 9950 or len(items) == 0:
                break

        empties = empties + 1 if window_rows == 0 else 0
        from datetime import datetime as _dt
        lo_iso = _dt.utcfromtimestamp(lo).isoformat()
        hi_iso = _dt.utcfromtimestamp(hi).isoformat()
        sys.stderr.write(f"  [{lo_iso}Z → {hi_iso}Z] +{window_rows} rows  "
                         f"cum={len(rows)}  empties={empties}  "
                         f"({time.time()-t0:.0f}s elapsed)\n")
        sys.stderr.flush()

        # Periodic checkpoint — save rows + next-window cursor every 10 windows.
        if (int(t0) + len(rows)) and len(rows) > 0 and (empties == 0 or len(rows) % 500 == 0):
            try:
                tmp = args.out + ".tmp"
                with open(tmp, "w", newline="") as fh:
                    w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
                    w.writeheader(); w.writerows(rows)
                os.replace(tmp, args.out)
            except Exception as e:
                sys.stderr.write(f"  checkpoint failed: {e}\n")

        hi = lo
        lo = hi - win

    # Write CSV sorted by time
    rows.sort(key=lambda r: int(r["ts_ms"]))
    os.makedirs(os.path.dirname(args.out), exist_ok=True)
    with open(args.out, "w", newline="") as fh:
        if rows:
            w = csv.DictWriter(fh, fieldnames=list(rows[0].keys()))
            w.writeheader(); w.writerows(rows)
    sys.stderr.write(f"\nwrote {len(rows):,} rows to {args.out}\n")
    if rows:
        first = rows[0]["ts_ms"] / 1000
        last = rows[-1]["ts_ms"] / 1000
        from datetime import datetime as _dt
        sys.stderr.write(f"  range: {_dt.utcfromtimestamp(first).isoformat()}Z → {_dt.utcfromtimestamp(last).isoformat()}Z\n")
        sys.stderr.write(f"  unique wallets: {len(set(r['address'] for r in rows if r['address']))}\n")


if __name__ == "__main__":
    sys.exit(main() or 0)
