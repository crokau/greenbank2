#!/usr/bin/env python3
# Enrich ranked candidates with live HL API: account value, all-time PnL,
# current open positions. Usage: enrich_api.py ranked.csv [N]
import sys, json, time, urllib.request
import pandas as pd

API = "https://api.hyperliquid.xyz/info"


def post(body):
    req = urllib.request.Request(
        API, data=json.dumps(body).encode(),
        headers={"Content-Type": "application/json"})
    return json.load(urllib.request.urlopen(req, timeout=20))


def enrich(addr):
    cs = post({"type": "clearinghouseState", "user": addr})
    ms = cs["marginSummary"]
    av = float(ms["accountValue"]); ntl = float(ms["totalNtlPos"])
    pos = []
    for p in cs.get("assetPositions", []):
        q = p["position"]
        pos.append("%s%+.4g" % (q["coin"], float(q["szi"])))
    atp = vlm = None
    try:
        pf = post({"type": "portfolio", "user": addr})
        for period, obj in pf:
            if period == "allTime":
                ph = obj.get("pnlHistory", [])
                if ph:
                    atp = float(ph[-1][1])
                vh = obj.get("vlm")
                if vh:
                    vlm = float(vh)
    except Exception:
        pass
    return av, ntl, atp, vlm, pos


def main():
    df = pd.read_csv(sys.argv[1])
    n = int(sys.argv[2]) if len(sys.argv) > 2 else 30
    df = df.sort_values("score", ascending=False).head(n)
    rows = []
    hdr = "%-44s %10s %13s %11s  %s" % ("addr", "acctVal", "allTimePnL", "openNtl", "positions")
    print(hdr); print("-" * len(hdr))
    for a in df.addr:
        try:
            av, ntl, atp, vlm, pos = enrich(a)
            print("%-44s %10s %13s %11s  %s" % (
                a, format(av, ",.0f"), format(atp, ",.0f") if atp is not None else "?",
                format(ntl, ",.0f"), ", ".join(pos[:5]) if pos else "(flat)"))
            rows.append(dict(addr=a, acct_value=av, all_time_pnl=atp,
                             open_ntl=ntl, n_pos=len(pos)))
        except Exception as e:
            print("%-44s  ERR %s" % (a, e))
        time.sleep(0.15)
    out = pd.DataFrame(rows)
    merged = df.merge(out, on="addr", how="left")
    merged.to_csv("data/raw/trader_deep_enriched.csv", index=False)
    print("\nwrote data/raw/trader_deep_enriched.csv")


if __name__ == "__main__":
    main()
