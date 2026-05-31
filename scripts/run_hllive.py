#!/usr/bin/env python3
# Run the volume_generator against REAL HL L2 order books (from hl_live capture).
# Ingests both _book.gbn (real L2 -> real queue in the matcher) and _trades.gbn
# per market, computes relative params, runs gb, parses summary. Pools markets.
from __future__ import annotations
import argparse, csv, gzip, json, subprocess, sys
from collections import Counter
from datetime import date, datetime, timedelta
from pathlib import Path
from statistics import median
REPO = Path(__file__).resolve().parents[1]
GB = REPO/"build"/"default"/"gb"; GBI = REPO/"build"/"default"/"gb_ingest"
RAW = REPO/"data"/"raw_hllive"

def dec(s):
    s=s.strip(); return len(s.split(".",1)[1].rstrip("0")) if "." in s else 0
def detect(paths, pxcol, szcol):
    pc=Counter(); sc=Counter(); pxs=[]
    for p in paths:
        with gzip.open(p,"rt") as fh:
            r=csv.reader(fh); next(r,None)
            for i,row in enumerate(r):
                if len(row)<=max(pxcol,szcol): continue
                pc[dec(row[pxcol])]+=1; sc[dec(row[szcol])]+=1
                if i%50==0:
                    try: pxs.append(float(row[pxcol]))
                    except: pass
    def p95(c):
        t=sum(c.values());
        if not t: return 0
        cum=0
        for d in sorted(c):
            cum+=c[d]
            if cum>=0.95*t: return d
        return max(c)
    return 10.0**-p95(pc), 10.0**-p95(sc), (median(pxs) if pxs else 0)

def daterange(s,e):
    d=s
    while d<=e: yield d.isoformat(); d+=timedelta(days=1)

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--start",required=True); ap.add_argument("--end",required=True)
    ap.add_argument("--markets",required=True); ap.add_argument("--tag",default="rb")
    ap.add_argument("--halfspread-bps",type=float,default=2.0); ap.add_argument("--levels",type=int,default=3)
    ap.add_argument("--notional-per-level",type=float,default=500.0); ap.add_argument("--inv-cap-usd",type=float,default=50000.0)
    ap.add_argument("--maker-bps",type=float,default=0.3); ap.add_argument("--taker-bps",type=float,default=0.8)
    ap.add_argument("--starting-cash",type=float,default=1e6); ap.add_argument("--extra",default="")
    ap.add_argument("--reingest",action="store_true")
    ap.add_argument("--notional-from",default="")
    ap.add_argument("--strategy",default="volume_generator")
    args=ap.parse_args()
    notmap=json.loads(Path(args.notional_from).read_text()) if args.notional_from else {}
    s=datetime.strptime(args.start,"%Y-%m-%d").date(); e=datetime.strptime(args.end,"%Y-%m-%d").date()
    days=list(daterange(s,e)); mk=[m for m in args.markets.split(",") if m]
    canon=REPO/"data"/"canonical"/args.tag
    res={}
    for sym in mk:
        bcsv=[RAW/f"hllive_book_{d}_{sym}.csv.gz" for d in days]; bcsv=[p for p in bcsv if p.exists()]
        tcsv=[RAW/f"hllive_trades_{d}_{sym}.csv.gz" for d in days]; tcsv=[p for p in tcsv if p.exists()]
        if not bcsv or not tcsv:
            print(f"  {sym}: missing csv (book {len(bcsv)} trade {len(tcsv)})",file=sys.stderr); continue
        tick,lot,px=detect(tcsv,6,7)
        if px<=0: print(f"  {sym}: bad px",file=sys.stderr); continue
        td=int(round(1/tick)); ld=int(round(1/lot))
        npl=notmap.get(sym,args.notional_per_level)
        band=max(1,round(px*args.halfspread_bps/1e4/tick)); bq=max(1,round(npl/(px*lot)))
        inv=max(bq*args.levels,round(args.inv_cap_usd*(npl/args.notional_per_level)/(px*lot)))
        mdir=canon/sym; mdir.mkdir(parents=True,exist_ok=True)
        for d,bp,tp in zip([d for d in days if (RAW/f"hllive_book_{d}_{sym}.csv.gz").exists()],bcsv,
                            [RAW/f"hllive_trades_{d}_{sym}.csv.gz" for d in days if (RAW/f"hllive_book_{d}_{sym}.csv.gz").exists()]):
            ob=mdir/f"{d}_book.gbn"; ot=mdir/f"{d}_trades.gbn"
            if not ob.exists() or args.reingest:
                subprocess.run([str(GBI),"--input",str(bp),"--output",str(ob),"--kind","book","--market",f"hl_xyz:{sym}","--tick-num","1","--tick-den",str(td),"--lot-num","1","--lot-den",str(ld)],check=True,stdout=subprocess.DEVNULL)
            if (not ot.exists() or args.reingest) and tp.exists():
                subprocess.run([str(GBI),"--input",str(tp),"--output",str(ot),"--kind","trade","--market",f"hl_xyz:{sym}","--tick-num","1","--tick-den",str(td),"--lot-num","1","--lot-den",str(ld)],check=True,stdout=subprocess.DEVNULL)
        summ=REPO/"results"/args.tag/f"hllive_{sym}.json"; summ.parent.mkdir(parents=True,exist_ok=True)
        cmd=[str(GB),"run","--venue","sim","--strategy",args.strategy,"--source",str(canon),"--markets",sym,
             "--ticks",repr(tick),"--lots",repr(lot),"--maker-bps",str(args.maker_bps),"--taker-bps",str(args.taker_bps),
             "--max-orders-session","100000000000","--max-order-rate","100000000000","--max-position","100000000000",
             "--no-heartbeat","--starting-cash",str(args.starting_cash),"--startup-grace-ns","1800000000000",
             "--vg-band-delta-ticks",str(band),"--vg-grid-spacing-ticks",str(band),"--vg-grid-levels",str(args.levels),
             "--vg-base-qty-lots",str(bq),"--vg-participation-cap","0.10","--vg-max-inventory-lots",str(inv),
             "--vg-fv-halflife-ns","500000000","--vg-requote-period-ns","1000000000",
             "--vg-trend-pull-bps","8","--vg-trend-halflife-ns","30000000000","--vg-fill-cooldown-ns","90000000000",
             "--summary-out",str(summ),"--audit-log","/dev/null"]
        if args.extra: cmd+=args.extra.split()
        subprocess.run(cmd,check=True,stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
        d=json.loads(summ.read_text())
        res[sym]={"vol":d["total_notional_traded_usd"],"pnl":d["total_pnl_usd"],"fills":d["fills"],"book":d["book_updates_observed"]}
        print(f"  {sym:9} px~{px:.2f} tick={tick:g} band={band}t  vol=${res[sym]['vol']:>12,.0f} pnl=${res[sym]['pnl']:>8,.0f} fills={res[sym]['fills']:>7,} book={res[sym]['book']:>9,}",flush=True)
    tv=sum(r["vol"] for r in res.values()); tp=sum(r["pnl"] for r in res.values())
    prof=sum(1 for r in res.values() if r["pnl"]>0); nd=len(days)
    print(f"\nREAL-BOOK TOTAL {len(res)} mkts {nd}d: vol=${tv:,.0f}  $/mkt/day=${tv/max(1,len(res)*nd):,.0f}  pnl=${tp:,.0f}  bp/vol={1e4*tp/tv if tv else 0:.2f}  profitable={prof}/{len(res)}")

if __name__=="__main__": main()
