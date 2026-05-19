#!/usr/bin/env python3
"""sweep_oos.py — A/B the v1 frozen-derived strategy on TRAIN vs TEST window
with REALISTIC fees (taker 4.5/4.5) + spread (BTC 10 ticks, ETH 5, alts 2-3).

Tests the Jane-Street critique:
  - If a variant's PnL is good on TRAIN but bad on TEST → overfit.
  - If both are positive but Sharpe shrinks dramatically → small-sample noise.
  - If both are negative → strategy doesn't work at honest costs.

Variants (each varies ONE knob from the frozen baseline):
  baseline       — frozen v1 params (long=+0.05625, short=-0.09886, cooldown=24h)
  cooldown_3h    — same params, 3h cooldown (best from the in-sample sweep)
  short_loose2   — short_thresh=-0.05 (best from the in-sample sweep)
  combo          — cooldown_3h + short_loose2
  long_loose2    — long_thresh=0.035 (sanity test the other side)

Runs all 5 variants × 2 windows = 10 parallel processes (--jobs 4 by default).
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import time
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TRAIN = ROOT / "configs" / "sim_basket_taker_train.json"
TEST  = ROOT / "configs" / "sim_basket_taker_test.json"
GB    = ROOT / "scripts" / "greenbank"

HOUR = 3600 * 1_000_000_000

VARIANTS = [
    # (name, [(path, value), ...]) — apply each override under strategy_params
    ("baseline",     []),
    ("cooldown_3h",  [("trigger_cooldown_ns", 3 * HOUR)]),
    ("short_loose2", [("short_thresh", -0.05)]),
    ("combo",        [("trigger_cooldown_ns", 3 * HOUR),
                      ("short_thresh", -0.05)]),
    ("long_loose2",  [("long_thresh", 0.035)]),
]


def run_one(args) -> dict:
    window, var_name, overrides = args
    base = TRAIN if window == "train" else TEST
    cfg = json.loads(base.read_text())
    for k, v in overrides:
        cfg["strategy_params"][k] = v
    cfg["description"] = f"OOS sweep: {window} / {var_name}"
    cfg["audit_log"] = "auto"
    cfg["summary"]   = "auto"
    cfg["manifest"]  = "auto"
    transient_name = f"oos_{window}_{var_name}"
    transient = ROOT / "configs" / f"{transient_name}.json"
    transient.write_text(json.dumps(cfg, indent=2) + "\n")

    t0 = time.time()
    proc = subprocess.run(
        [str(GB), "run", transient_name],
        env={"GB_LOG": "warn", "PATH": os.environ.get("PATH", "/usr/bin:/bin")},
        capture_output=True, text=True,
    )
    wall = time.time() - t0
    if proc.returncode != 0:
        return {"_window": window, "_variant": var_name, "_error": f"rc={proc.returncode}",
                "_stderr": proc.stderr[-2000:]}
    m = re.search(r"=== run summary ===\s*(\{.*\})", proc.stderr, re.DOTALL)
    if not m:
        return {"_window": window, "_variant": var_name, "_error": "no_summary",
                "_stderr": proc.stderr[-2000:]}
    s = json.loads(m.group(1))
    s["_window"] = window
    s["_variant"] = var_name
    s["_wall_s"]  = wall
    return s


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=4)
    args = ap.parse_args()

    # Wipe stage dirs once.
    sr = ROOT / "data" / "sim_stage"
    if sr.exists():
        for d in sr.glob("*"):
            if d.is_dir(): shutil.rmtree(d, ignore_errors=True)

    tasks = [(w, n, ov) for w in ("train", "test") for n, ov in VARIANTS]
    print(f"running {len(tasks)} runs on {args.jobs} workers...", flush=True)
    rows = []
    t0 = time.time()
    with ProcessPoolExecutor(max_workers=args.jobs) as pool:
        futs = {pool.submit(run_one, t): t for t in tasks}
        for fut in as_completed(futs):
            r = fut.result()
            tag = f"{r.get('_window','?')}/{r.get('_variant','?')}"
            if "_error" in r:
                print(f"  !! {tag}: {r['_error']}", flush=True)
                continue
            print(f"  done {tag:<24} in {r['_wall_s']:.0f}s  "
                  f"pnl={r.get('total_pnl_usd', 0):+8.2f}  "
                  f"sharpe={r.get('daily_sharpe_ann', 0):+5.2f}",
                  flush=True)
            rows.append(r)
    print(f"total wall: {time.time() - t0:.0f}s")

    # Render side-by-side train | test for each variant.
    order = {n: i for i, (n, _) in enumerate(VARIANTS)}
    by_var = {}
    for r in rows:
        by_var.setdefault(r["_variant"], {})[r["_window"]] = r
    syms = ["BTC", "ETH", "SOL", "XRP", "DOGE"]
    print()
    print(f"{'variant':<14}{'window':<7}{'pnl_$':>9}{'sharpe':>8}"
          f"{'CI lo':>7}{'CI hi':>7}{'DD%':>6}{'pct+':>6}{'topD%':>7}"
          f"{'fees':>6}{'baskets':>9}  per-asset PnL")
    print("-" * 130)
    for var, _ in VARIANTS:
        for win in ("train", "test"):
            r = by_var.get(var, {}).get(win)
            if not r: continue
            pm = r.get("per_market_pnl", [0]*16)[:5]
            pm_str = " ".join(f"{s}{p:+5.0f}" for s, p in zip(syms, pm))
            baskets = r.get("intents", 0) // 10
            print(f"{var:<14}{win:<7}{r['total_pnl_usd']:+9.2f}"
                  f"{r['daily_sharpe_ann']:+8.2f}"
                  f"{r.get('daily_sharpe_ci_lo', 0):+7.2f}"
                  f"{r.get('daily_sharpe_ci_hi', 0):+7.2f}"
                  f"{r.get('max_drawdown_pct', 0):6.2f}"
                  f"{r.get('pct_days_positive', 0):6.1f}"
                  f"{r.get('top_day_pnl_share_pct', 0):7.1f}"
                  f"{r.get('total_fees_usd', 0):6.0f}"
                  f"{baskets:>9}  {pm_str}")
        print()  # blank line between variants
    return 0


if __name__ == "__main__":
    sys.exit(main())
