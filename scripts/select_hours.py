#!/usr/bin/env python3
# From results/<tag>, compute pooled hour-of-day + day-of-week PnL and emit a
# selection mask: "HOURMASK DOWMASK" where HOURMASK keeps hours with positive
# pooled PnL, DOWMASK skips days with negative pooled PnL. Used for OOS: select
# on one period, apply to another.
import json, glob, os, sys, datetime
tag = sys.argv[1]
hod = {h: [0.0, 0.0] for h in range(24)}
dow = {d: [0.0, 0.0] for d in range(7)}
for f in glob.glob(f"results/{tag}/xyz_month_*.json"):
    sm = json.load(open(f))
    hm, hn, hi = sm["hour_mtm"], sm["hour_notional"], sm["hour_idx"]
    prev = sm.get("starting_mtm", 1e6)
    for k in range(len(hm)):
        pnl = hm[k] - prev; prev = hm[k]; idx = hi[k]
        hod[idx % 24][0] += hn[k]; hod[idx % 24][1] += pnl
        d = datetime.datetime.utcfromtimestamp(idx * 3600).weekday()
        dow[d][0] += hn[k]; dow[d][1] += pnl
good = [h for h in range(24) if hod[h][1] > 0]
hmask = sum(1 << h for h in good)
dmask = sum(1 << d for d in range(7) if dow[d][1] < 0)
print(hmask, dmask)
