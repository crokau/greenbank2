#!/usr/bin/env python3
# tools/discovery/live_record_hip3.py — live HIP-3 dex WS recorder.
#
# Subscribes to trades + l2Book for every market on `vntl` and `xyz` (and any
# other HIP-3 dexs in --dexes). Writes raw incoming messages to per-day, per-
# dex JSONL files at <out>/<dex>/<YYYY-MM-DD>.jsonl, one JSON object per line:
#   {"recv_ts_us": int, "msg": <raw HL WS payload>}
#
# Rolls files at UTC midnight. Reconnects on disconnect with exponential
# backoff. Re-subscribes on every reconnect. Heartbeat with `{"method":"ping"}`
# every 30s to keep the WS alive.
#
# This is a temporary capture path while venue/hl_native_md.hpp picks up its
# `dex` field thread-through. Output JSONL can be folded into the lz4 mirror
# format later or consumed directly.

from __future__ import annotations
import argparse, asyncio, gzip, json, os, signal, sys, time
from datetime import datetime, timezone
from pathlib import Path
import urllib.request
import websockets

WS_URL   = "wss://api.hyperliquid.xyz/ws"
INFO_URL = "https://api.hyperliquid.xyz/info"


def fetch_markets(dex: str) -> list[str]:
    body = json.dumps({"type": "metaAndAssetCtxs", "dex": dex}).encode()
    req = urllib.request.Request(INFO_URL, data=body, headers={"Content-Type":"application/json"})
    with urllib.request.urlopen(req, timeout=30) as r:
        meta, _ = json.loads(r.read())
    return [a["name"] for a in meta["universe"]]


def day_path(out_root: Path, dex: str, channel: str) -> Path:
    today = datetime.now(timezone.utc).strftime("%Y-%m-%d")
    p = out_root / dex / channel / f"{today}.jsonl"
    p.parent.mkdir(parents=True, exist_ok=True)
    return p


def utc_now_us() -> int:
    return int(time.time() * 1_000_000)


async def heartbeat(ws):
    while True:
        try:
            await ws.send(json.dumps({"method":"ping"}))
            await asyncio.sleep(30)
        except Exception:
            return


async def run(args):
    dexes = args.dexes.split(",")
    print(f"[live-rec] starting, dexes={dexes}, out={args.out}", flush=True)
    out_root = Path(args.out)
    stats = {"trades": 0, "l2Book": 0, "other": 0, "errors": 0, "since": utc_now_us()}

    # build subscription list
    subs = []
    for dex in dexes:
        try:
            markets = fetch_markets(dex)
        except Exception as e:
            print(f"[live-rec] failed to fetch {dex} markets: {e}", flush=True); continue
        print(f"[live-rec] {dex}: {len(markets)} markets", flush=True)
        for coin in markets:
            subs.append({"channel": "trades",  "coin": coin, "dex": dex})
            subs.append({"channel": "l2Book",  "coin": coin, "dex": dex})
    print(f"[live-rec] total subscriptions: {len(subs)}", flush=True)

    # status file
    status_path = out_root / "status.json"
    out_root.mkdir(parents=True, exist_ok=True)

    backoff = 1.0
    while True:
        try:
            async with websockets.connect(WS_URL, max_size=2**24, ping_interval=20, ping_timeout=20) as ws:
                print(f"[live-rec] connected; subscribing {len(subs)} channels", flush=True)
                # send subscriptions
                for s in subs:
                    msg = {"method": "subscribe",
                           "subscription": {"type": s["channel"], "coin": s["coin"], "dex": s["dex"]}}
                    await ws.send(json.dumps(msg))
                # heartbeat task
                hb = asyncio.create_task(heartbeat(ws))
                backoff = 1.0
                async for raw in ws:
                    try:
                        msg = json.loads(raw)
                    except Exception:
                        stats["errors"] += 1; continue
                    chan = msg.get("channel") or msg.get("type") or "other"
                    data = msg.get("data") or {}
                    # infer dex from the coin string when present
                    coin = (data.get("coin") if isinstance(data, dict) else None) \
                           or (data[0].get("coin") if isinstance(data, list) and data and isinstance(data[0], dict) else None)
                    if isinstance(coin, str) and ":" in coin:
                        dex = coin.split(":",1)[0]
                    else:
                        dex = "_unknown"
                    if chan not in ("trades", "l2Book"):
                        stats["other"] += 1
                        # still log it under _other for safety
                        path = day_path(out_root, dex, "_other")
                    else:
                        stats[chan] += 1
                        path = day_path(out_root, dex, chan)
                    with path.open("a") as fh:
                        fh.write(json.dumps({"recv_ts_us": utc_now_us(), "msg": msg}) + "\n")
                    # periodic status dump
                    if (stats["trades"] + stats["l2Book"]) % 1000 == 0:
                        with status_path.open("w") as fh:
                            json.dump({**stats, "now": utc_now_us(), "uptime_s":
                                       (utc_now_us()-stats["since"])//1_000_000}, fh)
                hb.cancel()
        except (websockets.ConnectionClosed, OSError, asyncio.TimeoutError) as e:
            stats["errors"] += 1
            print(f"[live-rec] disconnect: {e!r} — backoff {backoff:.1f}s", flush=True)
            await asyncio.sleep(min(backoff, 60))
            backoff = min(backoff * 2, 60)
        except KeyboardInterrupt:
            print("[live-rec] interrupted, exiting", flush=True); return
        except Exception as e:
            stats["errors"] += 1
            print(f"[live-rec] error: {e!r} — backoff {backoff:.1f}s", flush=True)
            await asyncio.sleep(min(backoff, 60))
            backoff = min(backoff * 2, 60)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dexes", default="vntl,xyz",
                    help="comma-separated HIP-3 dex names to subscribe to")
    ap.add_argument("--out", default=str(Path(__file__).resolve().parents[2] / "data/raw/hl_live"),
                    help="output root; <out>/<dex>/<channel>/<date>.jsonl")
    args = ap.parse_args()
    try:
        asyncio.run(run(args))
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
