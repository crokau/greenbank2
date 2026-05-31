#!/usr/bin/env python3
# Distribute per-level trade size across markets by VOLUME / SPREAD.
# volume  = total traded USD over the window (from the trade tape)
# spread  = effective-spread proxy = median |consecutive log-return| in bps
#           (the bid-ask bounce; wide/illiquid -> big, tight/liquid -> small)
# weight  = volume / max(spread, floor);  notional_per_level[mkt] =
#           (N * base_notional) * weight/sum(weight)   (total budget preserved)
# Writes {sym: notional_per_level} JSON and prints the allocation table.
from __future__ import annotations
import argparse, csv, gzip, glob, json, math, sys
from datetime import date, datetime, timedelta
from pathlib import Path
from statistics import median
REPO = Path(__file__).resolve().parents[1]
RAW = REPO / "data" / "raw_xyz"

def daterange(s, e):
    d = s
    while d <= e: yield d.isoformat(); d += timedelta(days=1)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--start", required=True); ap.add_argument("--end", required=True)
    ap.add_argument("--markets", required=True)
    ap.add_argument("--base-notional", type=float, default=500.0)
    ap.add_argument("--spread-floor-bps", type=float, default=1.0)
    ap.add_argument("--out", default="/tmp/notional.json")
    args = ap.parse_args()
    s = datetime.strptime(args.start, "%Y-%m-%d").date(); e = datetime.strptime(args.end, "%Y-%m-%d").date()
    days = list(daterange(s, e)); mk = [m for m in args.markets.split(",") if m]
    stats = {}
    for sym in mk:
        vol = 0.0; rets = []
        last = None
        for d in days:
            p = RAW / f"hyperliquid_xyz_trades_{d}_{sym}.csv.gz"
            if not p.exists(): continue
            with gzip.open(p, "rt") as fh:
                r = csv.reader(fh); next(r, None)
                for row in r:
                    if len(row) < 8: continue
                    try: px = float(row[6]); sz = float(row[7])
                    except: continue
                    vol += px * sz
                    if last and last > 0 and px > 0 and px != last:
                        rets.append(abs(math.log(px / last)) * 1e4)
                    last = px
        spread = median(rets) if rets else args.spread_floor_bps
        stats[sym] = {"volume": vol, "spread_bps": max(spread, args.spread_floor_bps)}
    total_budget = len(mk) * args.base_notional
    wsum = sum(st["volume"] / st["spread_bps"] for st in stats.values()) or 1.0
    print(f"{'market':9}{'volume_usd':>15}{'spread_bp':>11}{'weight%':>9}{'notional/lvl':>13}")
    out = {}
    for sym in sorted(stats, key=lambda x: -stats[x]["volume"]/stats[x]["spread_bps"]):
        st = stats[sym]; w = st["volume"] / st["spread_bps"]
        notion = total_budget * w / wsum
        out[sym] = round(notion, 2)
        print(f"{sym:9}{st['volume']:>15,.0f}{st['spread_bps']:>11.2f}{100*w/wsum:>9.1f}{notion:>13,.0f}")
    Path(args.out).write_text(json.dumps(out))
    print(f"\nwrote {args.out}  (total budget ${total_budget:,.0f} preserved)")

if __name__ == "__main__":
    main()
