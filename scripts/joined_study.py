#!/usr/bin/env python3
# Pool multiple monthly runs (results/<tag>/xyz_month_<sym>.json) and report:
# per-market totals, by-month, by UTC hour-of-day, by day-of-week.
# Each month is an independent backtest (resets cash/inventory), so PnL is
# telescoped WITHIN each month then pooled.
import json, datetime
from pathlib import Path
REPO = Path(__file__).resolve().parents[1]; RES = REPO / "results"
TAGS = ["m0", "m1"]
START_CASH = 1_000_000.0
DOW = ["Mon","Tue","Wed","Thu","Fri","Sat","Sun"]

# market list = union across tags
mkts = set()
for t in TAGS:
    for p in (RES/t).glob("xyz_month_*.json"):
        mkts.add(p.stem.replace("xyz_month_",""))
mkts = sorted(mkts)

permkt = {m:[0.0,0.0] for m in mkts}      # vol,pnl across both months
hod = {h:[0.0,0.0] for h in range(24)}
dow = {i:[0.0,0.0] for i in range(7)}
mon = {}

for m in mkts:
    for t in TAGS:
        f = RES/t/f"xyz_month_{m}.json"
        if not f.exists(): continue
        sm = json.load(open(f))
        # hourly
        hm,hn,hi = sm["hour_mtm"], sm["hour_notional"], sm["hour_idx"]
        prev = START_CASH
        for k in range(len(hm)):
            pnl = hm[k]-prev; prev=hm[k]; idx=hi[k]
            dt = datetime.datetime.utcfromtimestamp(idx*3600)
            hod[idx%24][0]+=hn[k]; hod[idx%24][1]+=pnl
            dow[dt.weekday()][0]+=hn[k]; dow[dt.weekday()][1]+=pnl
        # daily -> month + per-market
        dm,dn,di = sm["daily_mtm"], sm["daily_notional"], sm["daily_day_idx"]
        prev = START_CASH
        for k in range(len(dm)):
            pnl=dm[k]-prev; prev=dm[k]
            ym=datetime.datetime.utcfromtimestamp(di[k]*86400).strftime("%Y-%m")
            mon.setdefault(ym,[0.0,0.0]); mon[ym][0]+=dn[k]; mon[ym][1]+=pnl
        permkt[m][0]+=sm["total_notional_traded_usd"]; permkt[m][1]+=sm["total_pnl_usd"]

def row(lbl,v,p,w=10): return f"{lbl:<{w}}{v:>15,.0f}{p:>11,.0f}{(1e4*p/v if v else 0):>9.2f}"
print("=== PER-MARKET TOTALS (2 months pooled) ===")
print(f"{'market':<10}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
TV=TP=0
for m in sorted(permkt,key=lambda x:-permkt[x][1]):
    v,p=permkt[m]; TV+=v; TP+=p; print(row(m,v,p))
print(row("TOTAL",TV,TP))
print("\n=== BY MONTH ===")
print(f"{'month':<10}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
for ym in sorted(mon): print(row(ym,*mon[ym]))
print("\n=== BY UTC HOUR-OF-DAY (pooled) ===")
print(f"{'hour':<10}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
for h in range(24): print(row(f"{h:02d}h",*hod[h]))
print("\n=== BY DAY-OF-WEEK (pooled) ===")
print(f"{'day':<10}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
for i in range(7): print(row(DOW[i],*dow[i]))
