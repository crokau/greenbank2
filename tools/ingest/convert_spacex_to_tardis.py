#!/usr/bin/env python3
# tools/ingest/convert_spacex_to_tardis.py
#
# Convert results/spacex_unified_hl.csv  →  data/raw/hyperliquid_trades_<DATE>_<SYM>.csv.gz
# in Tardis CSV format that gb_ingest can consume.
#
# Tardis trade schema (matches tools/ingest/tardis_csv.hpp):
#   exchange,symbol,timestamp,local_timestamp,id,side,price,amount
#
# - exchange         = "hyperliquid"
# - symbol           = SPACEX or SPCX  (strip vntl: / xyz: prefix)
# - timestamp        = ts_ms × 1000 (microseconds, exchange clock)
# - local_timestamp  = parse local_time ISO ns → microseconds (collector clock)
# - id               = oid (numeric order id)
# - side             = "buy" if HL side=B (buy aggressor), "sell" if A
# - price, amount    = px, sz (decimal strings)

import argparse, csv, gzip, os, sys
from datetime import datetime
from collections import defaultdict
from pathlib import Path

INPUT = '/Users/order66/Documents/GitHub/greenbank2/results/spacex_unified_hl.csv'
OUTDIR = Path('/Users/order66/Documents/GitHub/greenbank2/data/raw')


def parse_local_iso_to_us(s):
    """HL local_time is e.g. '2026-05-24T12:00:00.107324792'. Parse to µs."""
    if not s or '.' not in s:
        try:
            return int(datetime.strptime(s, '%Y-%m-%dT%H:%M:%S').timestamp() * 1_000_000)
        except Exception:
            return 0
    date_part, frac = s.split('.', 1)
    base = datetime.strptime(date_part, '%Y-%m-%dT%H:%M:%S')
    base_us = int(base.timestamp() * 1_000_000)
    frac = (frac + '000000')[:6]
    return base_us + int(frac)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--input', default=INPUT)
    ap.add_argument('--out-dir', default=str(OUTDIR))
    ap.add_argument('--start-date', default=None, help='YYYY-MM-DD inclusive')
    ap.add_argument('--end-date',   default=None, help='YYYY-MM-DD inclusive')
    args = ap.parse_args()
    out_dir = Path(args.out_dir); out_dir.mkdir(parents=True, exist_ok=True)

    # Bucket rows by (date, symbol)
    buckets = defaultdict(list)  # (date_str, symbol) → list[dict]

    sys.stderr.write(f'reading {args.input} ...\n')
    n_total = 0
    with open(args.input) as fh:
        rd = csv.DictReader(fh)
        for row in rd:
            n_total += 1
            ts_ms = int(row['ts_ms'])
            ts_us = ts_ms * 1000
            local_us = parse_local_iso_to_us(row['local_time'])
            # Date in UTC
            d = datetime.utcfromtimestamp(ts_ms / 1000).strftime('%Y-%m-%d')
            if args.start_date and d < args.start_date: continue
            if args.end_date   and d > args.end_date:   continue

            src = row['source']  # 'hl:vntl:SPACEX' or 'hl:xyz:SPCX'
            if src == 'hl:vntl:SPACEX':
                symbol = 'SPACEX'
            elif src == 'hl:xyz:SPCX':
                symbol = 'SPCX'
            else:
                continue

            side_raw = row['side']
            # HL side: B=buy aggressor; A=sell aggressor.
            # Tardis convention: side = aggressor direction. "buy" / "sell".
            side = 'buy' if side_raw == 'B' else 'sell'

            buckets[(d, symbol)].append({
                'exchange': 'hyperliquid',
                'symbol': symbol,
                'timestamp': ts_us,
                'local_timestamp': local_us,
                'id': row['oid'],
                'side': side,
                'price': row['price'],
                'amount': row['size'],
            })

    sys.stderr.write(f'  read {n_total} rows, {len(buckets)} (date,symbol) buckets\n')

    written = 0
    for (date, sym), rows in sorted(buckets.items()):
        rows.sort(key=lambda r: int(r['timestamp']))
        path = out_dir / f'hyperliquid_trades_{date}_{sym}.csv.gz'
        with gzip.open(path, 'wt', newline='') as out:
            w = csv.DictWriter(out, fieldnames=['exchange','symbol','timestamp','local_timestamp',
                                                 'id','side','price','amount'])
            w.writeheader()
            w.writerows(rows)
        sys.stderr.write(f'  wrote {path.name}  ({len(rows)} rows)\n')
        written += 1
    sys.stderr.write(f'done: {written} files in {out_dir}\n')


if __name__ == '__main__':
    main()
