#!/usr/bin/env python3
# Convert hl_live JSONL (real HL L2 book snapshots + trades) -> Tardis CSV.gz
# that gb_ingest consumes. l2Book is a FULL top-20 snapshot each update; since
# SimVenue applies every BookRec as a DIFF (no clear-on-snapshot), we emit true
# diffs WITH removals (qty=0) between consecutive snapshots so the matcher's
# book stays clean (and the output stays small).
#
# Out (per market per day):
#   data/raw_hllive/hllive_book_<DATE>_<SYM>.csv.gz   (L2: exchange,symbol,timestamp,local_timestamp,is_snapshot,side,price,amount)
#   data/raw_hllive/hllive_trades_<DATE>_<SYM>.csv.gz (trades schema)
# timestamp = exchange µs (book data.time ms*1000 / trade time ms*1000),
# local_timestamp = recv_ts_us (already µs).
from __future__ import annotations
import argparse, csv, gzip, json, sys
from datetime import date, datetime, timedelta
from pathlib import Path
REPO = Path(__file__).resolve().parents[1]
SRC = REPO / "data" / "raw" / "hl_live" / "xyz"
OUT = REPO / "data" / "raw_hllive"

def daterange(s, e):
    d = s
    while d <= e:
        yield d.isoformat(); d += timedelta(days=1)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--start", required=True); ap.add_argument("--end", required=True)
    ap.add_argument("--markets", required=True)
    ap.add_argument("--src", default=str(SRC)); ap.add_argument("--out", default=str(OUT))
    ap.add_argument("--downsample-ms", type=int, default=500, help="min ms between book snapshots kept")
    args = ap.parse_args()
    mk = set("xyz:" + m for m in args.markets.split(",") if m)
    coin_subs = [('"' + c + '"') for c in mk]   # byte pre-filter before json.loads
    def hit(line): return any(cs in line for cs in coin_subs)
    OUTP = Path(args.out); OUTP.mkdir(parents=True, exist_ok=True)
    SRCP = Path(args.src)
    s = datetime.strptime(args.start, "%Y-%m-%d").date(); e = datetime.strptime(args.end, "%Y-%m-%d").date()

    for d in daterange(s, e):
        # ---- L2 book -> diffs ----
        bookf = SRCP / "l2Book" / f"{d}.jsonl"
        if bookf.exists():
            prev = {m: ({}, {}) for m in mk}          # sym -> (bids{px:sz}, asks{px:sz})
            last_ts = {m: 0 for m in mk}
            writers = {}; fhs = {}
            def bw(sym):
                if sym not in writers:
                    p = OUTP / f"hllive_book_{d}_{sym.split(':')[1]}.csv.gz"
                    fhs[sym] = gzip.open(p, "wt", newline=""); writers[sym] = csv.writer(fhs[sym])
                    writers[sym].writerow(["exchange","symbol","timestamp","local_timestamp","is_snapshot","side","price","amount"])
                return writers[sym]
            for line in open(bookf):
                if not hit(line): continue
                try: rec = json.loads(line)
                except: continue
                data = rec.get("msg", {}).get("data", {})
                coin = data.get("coin", "")
                if coin not in mk: continue
                t_ms = data.get("time"); recv = rec.get("recv_ts_us", 0)
                if t_ms is None: continue
                ts_us = int(t_ms) * 1000
                if ts_us - last_ts[coin] < args.downsample_ms * 1000: continue
                last_ts[coin] = ts_us
                lv = data.get("levels", [[], []])
                nb = {l["px"]: l["sz"] for l in lv[0]}
                na = {l["px"]: l["sz"] for l in lv[1]}
                pb, pa = prev[coin]
                w = bw(coin); sym = coin.split(":")[1]
                for side, new, old in (("bid", nb, pb), ("ask", na, pa)):
                    for px, sz in new.items():
                        if old.get(px) != sz:
                            w.writerow(["hl_xyz", sym, ts_us, recv, "false", side, px, sz])
                    for px in old:
                        if px not in new:
                            w.writerow(["hl_xyz", sym, ts_us, recv, "false", side, px, "0"])
                prev[coin] = (nb, na)
            for fh in fhs.values(): fh.close()
        # ---- trades ----
        trf = SRCP / "trades" / f"{d}.jsonl"
        if trf.exists():
            tw = {}; tfhs = {}
            def trw(sym):
                if sym not in tw:
                    p = OUTP / f"hllive_trades_{d}_{sym.split(':')[1]}.csv.gz"
                    tfhs[sym] = gzip.open(p, "wt", newline=""); tw[sym] = csv.writer(tfhs[sym])
                    tw[sym].writerow(["exchange","symbol","timestamp","local_timestamp","id","side","price","amount"])
                return tw[sym]
            for line in open(trf):
                if not hit(line): continue
                try: rec = json.loads(line)
                except: continue
                recv = rec.get("recv_ts_us", 0)
                for t in rec.get("msg", {}).get("data", []) or []:
                    coin = t.get("coin", "")
                    if coin not in mk: continue
                    ts_us = int(t["time"]) * 1000
                    side = "buy" if (t.get("side","") == "B") else "sell"
                    trw(coin).writerow(["hl_xyz", coin.split(":")[1], ts_us, recv, t.get("tid",0), side, t["px"], t["sz"]])
            for fh in tfhs.values(): fh.close()
        print(f"  {d}: done", file=sys.stderr)

if __name__ == "__main__":
    main()
