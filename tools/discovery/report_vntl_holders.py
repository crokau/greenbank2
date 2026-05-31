#!/usr/bin/env python3
# tools/discovery/report_vntl_holders.py — final ranking pass.
#
# Inputs:
#   --addrs   address pool file (one 0x.. per line) — typically
#             /tmp/hl_addrs_vntl_full.txt produced by harvest_vntl.py
# Outputs:
#   results/vntl_holders_<MARKET>.csv    per-market full holdings dump
#   results/vntl_top_summary.md          per-market top 20 + cross-market whale list
#   results/vntl_consolidated.csv        every (address, market, side, notional, ...) row
#
# For each vntl market currently listed in the dex:
#   - call /info clearinghouseState(user=addr, dex=vntl) once per address
#     (a single call returns positions across ALL vntl markets, so we cache it)
#   - extract the position for each coin, rank by |notional|
#   - aggregate per address: total notional, total uPnL, # markets active
#
# /info has no auth but rate-limits — use ~6 parallel workers with backoff.

from __future__ import annotations

import argparse
import csv
import json
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path

INFO_URL = "https://api.hyperliquid.xyz/info"
DEX = "vntl"

REPO_ROOT = Path(__file__).resolve().parents[2]


def info_post(payload, retries=6):
    body = json.dumps(payload).encode()
    headers = {"Content-Type": "application/json", "User-Agent": "gb2-vntl-report/1"}
    for attempt in range(retries):
        try:
            req = urllib.request.Request(INFO_URL, data=body, headers=headers)
            with urllib.request.urlopen(req, timeout=30) as resp:
                return json.loads(resp.read())
        except urllib.error.HTTPError as e:
            if e.code in (429, 500, 502, 503, 504):
                time.sleep(min(2 ** attempt, 30))
                continue
            raise
        except (urllib.error.URLError, TimeoutError):
            time.sleep(min(2 ** attempt, 30))
    raise RuntimeError("info_post exhausted retries")


def fetch_vntl_meta():
    """Return list of (coin_name, oi, mark) for every vntl market."""
    res = info_post({"type": "metaAndAssetCtxs", "dex": DEX})
    meta, ctxs = res[0], res[1]
    out = []
    for a, c in zip(meta["universe"], ctxs):
        out.append((
            a["name"],
            float(c.get("openInterest", 0) or 0),
            float(c.get("markPx", 0) or 0),
        ))
    return out


def fetch_user_positions(addr: str) -> list[dict]:
    """Returns list of position dicts for the user, ALL vntl coins."""
    state = info_post({"type": "clearinghouseState", "user": addr, "dex": DEX})
    out = []
    for ap in state.get("assetPositions", []):
        p = ap.get("position") or {}
        if not p.get("coin"):
            continue
        szi = float(p.get("szi", 0) or 0)
        if szi == 0:
            continue
        out.append({
            "address": addr,
            "coin": p["coin"],
            "szi": szi,
            "notional_usd": float(p.get("positionValue", 0) or 0),
            "entry_px": float(p.get("entryPx", 0) or 0),
            "unrealized_pnl": float(p.get("unrealizedPnl", 0) or 0),
        })
    return out


def load_addrs(p: Path) -> list[str]:
    return [
        ln.strip().lower() for ln in p.read_text().splitlines()
        if ln.strip().lower().startswith("0x") and len(ln.strip()) == 42
    ]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--addrs", default="/tmp/hl_addrs_vntl_full.txt")
    ap.add_argument("--out-dir", default=str(REPO_ROOT / "results"))
    ap.add_argument("--parallel", type=int, default=6)
    ap.add_argument("--limit", type=int, default=20, help="rows per market in summary md")
    args = ap.parse_args()

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    addrs = load_addrs(Path(args.addrs))
    if not addrs:
        sys.stderr.write(f"no addresses in {args.addrs}\n")
        return 2
    sys.stderr.write(f"loaded {len(addrs)} addresses\n")

    markets = fetch_vntl_meta()
    market_oi = {m: oi for m, oi, _ in markets}
    market_mark = {m: mk for m, _, mk in markets}
    sys.stderr.write(f"{len(markets)} vntl markets\n")

    all_positions: list[dict] = []
    seen = 0

    with ThreadPoolExecutor(max_workers=args.parallel) as ex:
        futs = {ex.submit(fetch_user_positions, a): a for a in addrs}
        for fut in as_completed(futs):
            seen += 1
            try:
                positions = fut.result()
            except Exception as e:
                sys.stderr.write(f"ERR {futs[fut]}: {e}\n")
                continue
            all_positions.extend(positions)
            if seen % 100 == 0:
                sys.stderr.write(f"  queried {seen}/{len(addrs)}, found {len(all_positions)} positions\n")
                sys.stderr.flush()

    sys.stderr.write(f"\ntotal positions discovered: {len(all_positions)}\n")

    # Per-market CSVs and a summary md
    summary_path = out_dir / "vntl_top_summary.md"
    consolidated_path = out_dir / "vntl_consolidated.csv"

    lines = ["# Ventuals top OI holders\n"]

    with open(consolidated_path, "w", newline="") as fh:
        cw = csv.writer(fh)
        cw.writerow(["market", "address", "side", "szi", "notional_usd",
                     "entry_px", "unrealized_pnl", "pct_market_oi"])
        for p in sorted(all_positions, key=lambda r: -r["notional_usd"]):
            oi = market_oi.get(p["coin"], 0)
            pct = abs(p["szi"]) / oi * 100 if oi else 0
            side = "long" if p["szi"] > 0 else "short"
            cw.writerow([p["coin"], p["address"], side, p["szi"],
                         p["notional_usd"], p["entry_px"], p["unrealized_pnl"],
                         round(pct, 4)])

    # per-market
    by_market: dict[str, list[dict]] = {}
    for p in all_positions:
        by_market.setdefault(p["coin"], []).append(p)

    for m, oi, mark in sorted(markets, key=lambda r: -r[1] * r[2]):
        ps = by_market.get(m, [])
        ps.sort(key=lambda r: -abs(r["szi"]))
        # Write per-market CSV
        safe = m.replace(":", "_")
        path = out_dir / f"vntl_holders_{safe}.csv"
        with open(path, "w", newline="") as fh:
            cw = csv.writer(fh)
            cw.writerow(["rank", "address", "side", "szi", "notional_usd",
                         "entry_px", "unrealized_pnl", "pct_oi"])
            for i, p in enumerate(ps, 1):
                pct = abs(p["szi"]) / oi * 100 if oi else 0
                side = "long" if p["szi"] > 0 else "short"
                cw.writerow([i, p["address"], side, p["szi"],
                             p["notional_usd"], p["entry_px"], p["unrealized_pnl"],
                             round(pct, 4)])

        # Append to summary md
        oi_usd = oi * mark
        if oi_usd < 10000 and not ps:  # skip empty markets
            continue
        lines.append(f"\n## {m}  —  mark ${mark:,.2f}  OI ${oi_usd:,.0f} ({oi:,.2f} contracts)\n")
        if not ps:
            lines.append("  (no holders found in address pool)\n")
            continue
        lines.append("| # | address | side | size | notional ($) | entry | uPnL ($) | % OI |")
        lines.append("|---|---|---|---|---|---|---|---|")
        for i, p in enumerate(ps[:args.limit], 1):
            pct = abs(p["szi"]) / oi * 100 if oi else 0
            side = "LONG" if p["szi"] > 0 else "SHORT"
            lines.append(
                f"| {i} | `{p['address']}` | {side} | {p['szi']:.4f} | "
                f"${p['notional_usd']:,.0f} | ${p['entry_px']:.4f} | "
                f"${p['unrealized_pnl']:,.0f} | {pct:.2f}% |"
            )
        total_long = sum(p["szi"] for p in ps if p["szi"] > 0)
        total_short = sum(-p["szi"] for p in ps if p["szi"] < 0)
        captured = (total_long + total_short) / (2 * oi) * 100 if oi else 0
        lines.append(f"\n*Captured ≈ {captured:.1f}% of OI ({len(ps)} holders)*\n")

    # Cross-market whale ranking — top traders by total |notional|
    whale: dict[str, dict] = {}
    for p in all_positions:
        w = whale.setdefault(p["address"], {"total_notional": 0.0, "total_upnl": 0.0, "markets": []})
        w["total_notional"] += p["notional_usd"]
        w["total_upnl"] += p["unrealized_pnl"]
        w["markets"].append((p["coin"], "L" if p["szi"] > 0 else "S",
                             p["szi"], p["notional_usd"], p["unrealized_pnl"]))

    lines.append("\n---\n\n# Cross-market whale ranking (by total notional across all vntl)\n")
    lines.append("| # | address | total notional ($) | total uPnL ($) | markets |")
    lines.append("|---|---|---|---|---|")
    ranked = sorted(whale.items(), key=lambda kv: -kv[1]["total_notional"])
    for i, (addr, w) in enumerate(ranked[:30], 1):
        legs = "  ".join(f"{c.split(':',1)[-1]} {s} {sz:+.2f}" for c, s, sz, _, _ in w["markets"])
        lines.append(
            f"| {i} | `{addr}` | ${w['total_notional']:,.0f} | "
            f"${w['total_upnl']:,.0f} | {legs} |"
        )

    summary_path.write_text("\n".join(lines) + "\n")
    sys.stderr.write(f"\nwrote {summary_path}\n")
    sys.stderr.write(f"wrote {consolidated_path}\n")


if __name__ == "__main__":
    main()
