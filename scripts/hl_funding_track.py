#!/usr/bin/env python3
"""Poll HL userFunding settlements; log + append to a delta file.

HL settles funding hourly. This script polls every N minutes, dedups by ts,
appends new settlements to /home/ubuntu/gb-state/funding.log (CSV) and
maintains a running total in /home/ubuntu/gb-state/funding_total.txt.

Run as a sidecar systemd service. Lightweight (1 REST call every 5 min).
"""
from __future__ import annotations
import argparse, datetime, json, os, sys, time, urllib.request
from pathlib import Path

HL_INFO = "https://api.hyperliquid.xyz/info"

def post(body):
    req = urllib.request.Request(HL_INFO,
        data=json.dumps(body).encode(),
        headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=15) as r:
        return json.loads(r.read())

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--address", required=True)
    ap.add_argument("--state-dir", default="/home/ubuntu/gb-state")
    ap.add_argument("--interval", type=int, default=300, help="poll seconds")
    ap.add_argument("--lookback-hours", type=int, default=24,
                    help="on cold start, how far back to seed")
    args = ap.parse_args()

    sd = Path(args.state_dir); sd.mkdir(parents=True, exist_ok=True)
    log = sd / "funding.log"
    total_file = sd / "funding_total.txt"
    seen = sd / "funding_seen.json"

    # Load seen-ts set
    if seen.exists():
        try: seen_set = set(json.loads(seen.read_text()))
        except Exception: seen_set = set()
    else:
        seen_set = set()

    start_ms = int((time.time() - args.lookback_hours*3600) * 1000)

    while True:
        try:
            end_ms = int(time.time() * 1000)
            entries = post({"type": "userFunding",
                            "user": args.address,
                            "startTime": start_ms,
                            "endTime":   end_ms})
            new_total = 0.0
            try:
                cur_total = float(total_file.read_text())
            except Exception:
                cur_total = 0.0

            new_lines = []
            for e in entries:
                ts = int(e.get("time", 0))
                if ts in seen_set: continue
                seen_set.add(ts)
                usdc = float(e.get("delta", {}).get("usdc", 0) if isinstance(e.get("delta"), dict) else e.get("usdc", 0))
                coin = e.get("delta", {}).get("coin", "?") if isinstance(e.get("delta"), dict) else "?"
                szi  = e.get("delta", {}).get("szi", 0)  if isinstance(e.get("delta"), dict) else 0
                rate = e.get("delta", {}).get("fundingRate", 0) if isinstance(e.get("delta"), dict) else 0
                new_lines.append(f"{ts},{datetime.datetime.fromtimestamp(ts/1000, datetime.timezone.utc).isoformat()},{coin},{szi},{rate},{usdc}")
                new_total += usdc

            if new_lines:
                with log.open("a") as fh:
                    if not log.stat().st_size:
                        fh.write("ts_ms,iso_ts,coin,szi,rate,usdc\n")
                    for ln in new_lines:
                        fh.write(ln + "\n")
                cur_total += new_total
                total_file.write_text(f"{cur_total:.6f}")
                seen.write_text(json.dumps(list(seen_set)))
                print(f"[fund] {len(new_lines)} new settlements totaling ${new_total:+.4f} (running ${cur_total:+.4f})", flush=True)

            start_ms = end_ms - 60_000  # 1-min overlap for safety
        except Exception as e:
            print(f"[fund] error: {e}", file=sys.stderr, flush=True)
        time.sleep(args.interval)

if __name__ == "__main__":
    main()
