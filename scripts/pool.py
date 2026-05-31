#!/usr/bin/env python3
# Pool a results/<tag> dir: print "vol pnl bpvol profit/10".
import json, glob, os, sys
tag = sys.argv[1]; v = p = 0.0; permkt = {}
for f in glob.glob(f"results/{tag}/xyz_month_*.json"):
    s = os.path.basename(f)[len("xyz_month_"):-len(".json")]
    d = json.load(open(f)); v += d["total_notional_traded_usd"]; p += d["total_pnl_usd"]
    permkt[s] = d["total_pnl_usd"]
prof = sum(1 for x in permkt.values() if x > 0)
lbl = sys.argv[2] if len(sys.argv) > 2 else tag
print(f"{lbl:30} vol=${v:>13,.0f}  $/mkt/day=${v/600:>9,.0f}  pnl=${p:>9,.0f}  bp/vol={(1e4*p/v if v else 0):>6.2f}  profit={prof}/10")
