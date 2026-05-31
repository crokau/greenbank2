#!/usr/bin/env python3
# Daily PnL + volume per market, straight from the C++ summary JSONs (no audit).
# Uses daily_mtm (PnL = day-over-day change), daily_notional (traded USD/day),
# daily_day_idx (UTC day index -> date). Run after the per-market sims.
import json, sys, datetime
from pathlib import Path
REPO = Path(__file__).resolve().parents[1]
RES = REPO / "results"
summ = json.load(open(sys.argv[1] if len(sys.argv) > 1 else "/tmp/sus_final.json"))
SUB = (sys.argv[2] + "/") if len(sys.argv) > 2 else ""   # results subdir (tag)
start_cash = summ["params"]["starting_cash"]
mkts = list(summ["markets"].keys())

def d(idx): return datetime.datetime.utcfromtimestamp(idx * 86400).date().isoformat()

port = {}   # date -> [vol, pnl]
tot = {}
for sym in mkts:
    sm = json.load(open(RES / f"{SUB}xyz_month_{sym}.json"))
    mtm = sm["daily_mtm"]; vol = sm["daily_notional"]; idx = sm["daily_day_idx"]
    prev = start_cash; tv = tp = 0.0
    for i in range(len(mtm)):
        pnl = mtm[i] - prev; prev = mtm[i]
        dt = d(idx[i]); v = vol[i]
        port.setdefault(dt, [0.0, 0.0]); port[dt][0] += v; port[dt][1] += pnl
        tv += v; tp += pnl
    # reconcile: summed daily PnL must equal the C++ summary total
    recon = tp - sm["total_pnl_usd"]
    if abs(recon) > 0.01:
        print(f"  !! {sym} RECON MISMATCH: dailysum {tp:.2f} vs summary {sm['total_pnl_usd']:.2f} (diff {recon:.2f})")
    tot[sym] = (tv, tp)

# CSV: date,market,volume,pnl
out = RES / "xyz_daily_breakdown.csv"
import csv
with open(out, "w", newline="") as fh:
    w = csv.writer(fh); w.writerow(["date", "market", "volume_usd", "pnl_usd"])
    for sym in mkts:
        sm = json.load(open(RES / f"{SUB}xyz_month_{sym}.json"))
        prev = start_cash
        for i in range(len(sm["daily_mtm"])):
            pnl = sm["daily_mtm"][i] - prev; prev = sm["daily_mtm"][i]
            w.writerow([d(sm["daily_day_idx"][i]), sym, f'{sm["daily_notional"][i]:.2f}', f"{pnl:.2f}"])

print("=== PER-MARKET TOTALS (cool90s, 30d) ===")
print(f"{'market':9}{'volume_usd':>15}{'$/day':>11}{'pnl_usd':>10}{'bp/vol':>8}")
for s in sorted(tot, key=lambda x: -tot[x][1]):
    v, p = tot[s]; print(f"{s:9}{v:>15,.0f}{v/30:>11,.0f}{p:>10,.0f}{1e4*p/v if v else 0:>8.1f}")
TV = sum(t[0] for t in tot.values()); TP = sum(t[1] for t in tot.values())
print(f"{'TOTAL':9}{TV:>15,.0f}{TV/30:>11,.0f}{TP:>10,.0f}{1e4*TP/TV if TV else 0:>8.1f}")
print("\n=== PORTFOLIO DAILY ===")
print(f"{'date':12}{'volume_usd':>15}{'pnl_usd':>10}")
for dt in sorted(port):
    print(f"{dt:12}{port[dt][0]:>15,.0f}{port[dt][1]:>10,.0f}")
print(f"\nfull per-market-per-day CSV -> {out}")
