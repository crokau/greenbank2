#!/usr/bin/env python3
# Winning/losing study by UTC hour-of-day, day-of-week, and month — from the
# per-market summary JSONs (hour_mtm/hour_notional/hour_idx, daily_* for month).
import json, sys, datetime
from pathlib import Path
REPO = Path(__file__).resolve().parents[1]; RES = REPO / "results"
summ = json.load(open(sys.argv[1] if len(sys.argv) > 1 else "/tmp/sus_final.json"))
start_cash = summ["params"]["starting_cash"]
mkts = list(summ["markets"].keys())
DOW = ["Mon","Tue","Wed","Thu","Fri","Sat","Sun"]

hod = {h: [0.0, 0.0] for h in range(24)}        # hour-of-day -> [vol, pnl]
dow = {i: [0.0, 0.0] for i in range(7)}          # 0=Mon..6=Sun
mon = {}                                          # 'YYYY-MM' -> [vol, pnl]

for sym in mkts:
    sm = json.load(open(RES / f"xyz_month_{sym}.json"))
    # hourly
    hm, hn, hi = sm["hour_mtm"], sm["hour_notional"], sm["hour_idx"]
    prev = start_cash
    for k in range(len(hm)):
        pnl = hm[k] - prev; prev = hm[k]
        idx = hi[k]; h = idx % 24
        dt = datetime.datetime.utcfromtimestamp(idx * 3600)
        wd = dt.weekday()                          # 0=Mon..6=Sun
        hod[h][0] += hn[k]; hod[h][1] += pnl
        dow[wd][0] += hn[k]; dow[wd][1] += pnl
    # monthly (from daily)
    dm, dn, di = sm["daily_mtm"], sm["daily_notional"], sm["daily_day_idx"]
    prev = start_cash
    for k in range(len(dm)):
        pnl = dm[k] - prev; prev = dm[k]
        ym = datetime.datetime.utcfromtimestamp(di[k]*86400).strftime("%Y-%m")
        mon.setdefault(ym, [0.0, 0.0]); mon[ym][0] += dn[k]; mon[ym][1] += pnl

def line(lbl, v, p): return f"{lbl:6}{v:>15,.0f}{p:>11,.0f}{(1e4*p/v if v else 0):>9.2f}"
print("=== BY UTC HOUR-OF-DAY ===")
print(f"{'hour':6}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
for h in range(24): print(line(f"{h:02d}h", *hod[h]))
print("\n=== BY DAY-OF-WEEK (UTC) ===")
print(f"{'day':6}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
for i in range(7): print(line(DOW[i], *dow[i]))
print("\n=== BY MONTH (limited: only Apr26-May25 ingested) ===")
print(f"{'month':9}{'volume':>15}{'pnl':>11}{'bp/vol':>9}")
for ym in sorted(mon): v,p=mon[ym]; print(f"{ym:9}{v:>15,.0f}{p:>11,.0f}{(1e4*p/v if v else 0):>9.2f}")
