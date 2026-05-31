#!/usr/bin/env python3
"""Compute live status from audit log; write JSON + post heartbeat/alerts to webhook.

State produced (every INTERVAL seconds):
  /home/ubuntu/gb-state/status.json — current snapshot
  Webhook posts on threshold crossings (PnL down, inventory hot, kill triggered).
"""
from __future__ import annotations
import argparse, json, os, re, time, urllib.request
from pathlib import Path
from collections import defaultdict

def post_webhook(url, msg):
    if not url: return
    try:
        urllib.request.urlopen(
            urllib.request.Request(url,
                data=json.dumps({"content": msg}).encode(),
                headers={"Content-Type": "application/json"}),
            timeout=5)
    except Exception as e:
        print(f"[metrics] webhook failed: {e}")

def tail_lines(path, last_n=2000):
    if not Path(path).exists(): return []
    with open(path, "rb") as f:
        f.seek(0, 2)
        size = f.tell()
        read = min(size, last_n * 200)  # ~200 bytes/line estimate
        f.seek(size - read)
        return f.read().decode("utf8", errors="ignore").splitlines()[-last_n:]

def parse_audit(lines):
    """Build status from audit tab-separated lines."""
    submits = acks = fills = rejects = hbs = ws_drops = 0
    last_hb = None
    last_fill_ts = None
    inv = defaultdict(int)  # mkt -> lots
    fills_buy = fills_sell = 0
    for ln in lines:
        if not ln: continue
        if "\tsubmit\t" in ln: submits += 1
        elif "\tack\t" in ln:
            acks += 1
            if "state=4" in ln or "Reject" in ln: rejects += 1
        elif "\tfill\t" in ln:
            fills += 1
            parts = ln.split("\t")
            if len(parts) > 5:
                last_fill_ts = parts[0]
        elif "\theartbeat\t" in ln:
            hbs += 1; last_hb = ln
        elif "ws-disconnect" in ln.lower() or "reconnect" in ln.lower():
            ws_drops += 1
    return dict(
        submits=submits, acks=acks, fills=fills, rejects=rejects,
        heartbeats=hbs, ws_drops=ws_drops,
        last_heartbeat=last_hb, last_fill_ts=last_fill_ts,
    )

def parse_hb(hb_line):
    """Extract inventory, cash, mtm from heartbeat line."""
    if not hb_line: return {}
    inv = re.search(r"inventory=([-\d.]+)", hb_line)
    cash = re.search(r"cash=([-\d.]+)", hb_line)
    mtm = re.search(r"mtm=([-\d.]+)", hb_line)
    return {
        "inventory": float(inv.group(1)) if inv else None,
        "cash": float(cash.group(1)) if cash else None,
        "mtm": float(mtm.group(1)) if mtm else None,
    }

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--audit", default="/home/ubuntu/gb-state/audit")
    ap.add_argument("--state-dir", default="/home/ubuntu/gb-state")
    ap.add_argument("--interval", type=int, default=60)
    ap.add_argument("--webhook", default=os.environ.get("GB_WEBHOOK", ""))
    ap.add_argument("--pnl-alert-down", type=float, default=-30.0,
                    help="alert when mtm drops below this (USD)")
    ap.add_argument("--inv-alert", type=int, default=500,
                    help="alert when |inv| exceeds this (lots)")
    ap.add_argument("--no-heartbeat-secs", type=int, default=180,
                    help="alert if no heartbeat for this long")
    args = ap.parse_args()

    state_path = Path(args.state_dir) / "status.json"
    alerted = set()
    last_alert_ts = {}

    while True:
        lines = tail_lines(args.audit)
        s = parse_audit(lines)
        hb = parse_hb(s["last_heartbeat"])
        snapshot = {
            "ts": time.time(),
            "audit": s,
            "hb": hb,
        }
        try:
            state_path.write_text(json.dumps(snapshot, indent=2, default=str))
        except Exception:
            pass

        now = time.time()
        # Alerts
        def alert_once(key, msg, throttle=600):
            t = last_alert_ts.get(key, 0)
            if now - t < throttle: return
            last_alert_ts[key] = now
            post_webhook(args.webhook, msg)
            print(f"[ALERT] {msg}")

        mtm = hb.get("mtm")
        if mtm is not None and mtm < args.pnl_alert_down:
            alert_once("pnl_down", f"🟥 GB: mtm=${mtm:.2f} below ${args.pnl_alert_down}")

        inv = hb.get("inventory")
        if inv is not None and abs(inv) > args.inv_alert:
            alert_once("inv_hot", f"🟧 GB: inventory={inv:.2f} > {args.inv_alert} lots")

        # Heartbeat staleness via audit log mtime
        try:
            mtime = Path(args.audit).stat().st_mtime
            if now - mtime > args.no_heartbeat_secs:
                alert_once("hb_stale", f"🟥 GB: no audit activity for {int(now-mtime)}s")
        except Exception:
            pass

        # kill-file detection
        kf = Path(args.state_dir) / "gb.kill"
        if kf.exists():
            alert_once("killed", f"🟥 GB: kill-file present at {kf}")

        time.sleep(args.interval)

if __name__ == "__main__":
    main()
