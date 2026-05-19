#!/usr/bin/env python3
"""sweep_volume.py — A/B sweep for "increase volume without hurting PnL".

Clones a baseline config, overrides one knob per variant, runs N variants in
parallel (RAM-limited), parses the .summary.json output, and prints a
comparison table.

Knobs swept (each isolated; only one differs from baseline per variant):
  - trigger_cooldown_ns:  24h, 12h, 6h, 3h, 1h
  - long_thresh:          0.05625 (baseline), 0.045, 0.035, 0.025
  - short_thresh:         -0.09886 (baseline), -0.07, -0.05, -0.035

Reads baseline from configs/sim_basket_5bps_5asset.json.
Writes per-variant configs to configs/sweep_<name>.json (transient).

Args:
  --jobs N        parallel workers (default 4; each variant peaks ~3 GB)
  --date-start    override sim.date_start (default from baseline)
  --date-end      override sim.date_end   (default from baseline)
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
BASELINE = ROOT / "configs" / "sim_basket_5bps_5asset.json"
GB = ROOT / "scripts" / "greenbank"

HOUR_NS = 3600 * 1_000_000_000

VARIANTS = [
    # name, knob_path, value (parsed at runtime)
    ("baseline",  None, None),
    ("cooldown_12h",  ("strategy_params", "trigger_cooldown_ns"), 12 * HOUR_NS),
    ("cooldown_6h",   ("strategy_params", "trigger_cooldown_ns"),  6 * HOUR_NS),
    ("cooldown_3h",   ("strategy_params", "trigger_cooldown_ns"),  3 * HOUR_NS),
    ("cooldown_1h",   ("strategy_params", "trigger_cooldown_ns"),  1 * HOUR_NS),
    ("thresh_loose1", ("strategy_params", "long_thresh"),  0.045),
    ("thresh_loose2", ("strategy_params", "long_thresh"),  0.035),
    ("thresh_loose3", ("strategy_params", "long_thresh"),  0.025),
    ("short_loose1",  ("strategy_params", "short_thresh"), -0.07),
    ("short_loose2",  ("strategy_params", "short_thresh"), -0.05),
]


def load_baseline() -> dict:
    with BASELINE.open() as f:
        return json.load(f)


def apply_knob(cfg: dict, path: tuple[str, str] | None, value) -> dict:
    if path is None: return cfg
    d = cfg
    for k in path[:-1]:
        d = d[k]
    d[path[-1]] = value
    return cfg


def run_variant(args) -> dict:
    """Pickle-friendly worker: takes (name, cfg) tuple."""
    name, cfg = args
    transient_name = f"sweep_{name}"
    transient = ROOT / "configs" / f"{transient_name}.json"
    cfg["description"] = f"sweep variant: {name}"
    cfg["audit_log"] = "auto"
    cfg["summary"]   = "auto"
    cfg["manifest"]  = "auto"
    with transient.open("w") as f:
        json.dump(cfg, f, indent=2)

    # Each variant gets its OWN stage dir — symlink-stage scopes by config
    # name + session timestamp, so parallel workers never collide.
    t0 = time.time()
    proc = subprocess.run(
        [str(GB), "run", transient_name],
        env={"GB_LOG": "warn", "PATH": os.environ.get("PATH", "/usr/bin:/bin")},
        capture_output=True, text=True,
    )
    wall = time.time() - t0
    if proc.returncode != 0:
        return {"_variant": name, "_error": f"rc={proc.returncode}",
                "_stderr": proc.stderr[-2000:]}

    m = re.search(r"=== run summary ===\s*(\{.*\})", proc.stderr, re.DOTALL)
    if not m:
        return {"_variant": name, "_error": "no_summary",
                "_stderr": proc.stderr[-2000:]}
    summary = json.loads(m.group(1))
    summary["_wall_s"] = wall
    summary["_variant"] = name
    return summary


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--jobs", type=int, default=4,
                    help="parallel workers (each peaks ~3 GB)")
    ap.add_argument("--date-start", default=None)
    ap.add_argument("--date-end", default=None)
    args = ap.parse_args()

    # Wipe ALL prior stage dirs once up front so workers don't collide.
    stage_root = ROOT / "data" / "sim_stage"
    if stage_root.exists():
        for d in stage_root.glob("*"):
            if d.is_dir(): shutil.rmtree(d, ignore_errors=True)

    # Build worker tasks. Each variant gets its own cloned config.
    tasks = []
    for name, path, value in VARIANTS:
        cfg = load_baseline()
        if args.date_start: cfg["sim"]["date_start"] = args.date_start
        if args.date_end:   cfg["sim"]["date_end"]   = args.date_end
        cfg = apply_knob(cfg, path, value)
        tasks.append((name, cfg))

    rows = []
    t_total = time.time()
    print(f"running {len(tasks)} variants on {args.jobs} workers...", flush=True)
    with ProcessPoolExecutor(max_workers=args.jobs) as pool:
        futures = {pool.submit(run_variant, t): t[0] for t in tasks}
        for fut in as_completed(futures):
            r = fut.result()
            tag = r.get("_variant", "?")
            if "_error" in r:
                print(f"  !! {tag}: {r['_error']}", flush=True)
                if r.get("_stderr"):
                    print(r["_stderr"], file=sys.stderr)
                continue
            print(f"  done {tag} in {r['_wall_s']:.0f}s "
                  f"pnl={r.get('total_pnl_usd', 0):+.2f}", flush=True)
            rows.append(r)
    print(f"total wall: {time.time() - t_total:.0f}s")

    if not rows: return 1
    # Sort rows in the original VARIANTS order for readable output.
    order = {n: i for i, (n, *_) in enumerate(VARIANTS)}
    rows.sort(key=lambda r: order.get(r["_variant"], 9999))

    # Pull market labels from the baseline so per-asset columns align.
    syms = [m["symbol"] for m in load_baseline()["sim"]["markets"]]
    cols = [
        ("variant",  lambda r: r["_variant"]),
        ("baskets",  lambda r: r.get("intents", 0) // (2 * len(syms))),
        ("fills",    lambda r: r.get("fills", 0)),
        ("pnl_$",    lambda r: f"{r.get('total_pnl_usd', 0):+.2f}"),
        ("pnl_%",    lambda r: f"{r.get('total_pnl_pct', 0):+.3f}"),
        ("sharpe",   lambda r: f"{r.get('daily_sharpe_ann', 0):+.2f}"),
        ("max_DD_%", lambda r: f"{r.get('max_drawdown_pct', 0):.2f}"),
        ("fees",     lambda r: f"{r.get('total_fees_usd', 0):.0f}"),
        ("fund",     lambda r: f"{r.get('total_funding_usd', 0):+.0f}"),
        ("wall_s",   lambda r: f"{r.get('_wall_s', 0):.0f}"),
    ]
    # Per-asset PnL columns.
    for i, s in enumerate(syms):
        cols.append((f"{s[:4]}_pnl",
                     lambda r, i=i: f"{r.get('per_market_pnl', [0]*16)[i]:+.2f}"))

    widths = [max(len(h), max(len(str(fn(r))) for r in rows)) for h, fn in cols]
    print()
    print("  ".join(h.ljust(w) for (h, _), w in zip(cols, widths)))
    print("  ".join("-" * w for w in widths))
    for r in rows:
        print("  ".join(str(fn(r)).ljust(w) for (h, fn), w in zip(cols, widths)))
    print()
    # Concentration test: largest contributor's share of total absolute PnL.
    print("concentration check (|max asset| / Σ|asset|):")
    for r in rows:
        pnls = r.get("per_market_pnl", [0] * 16)[: len(syms)]
        sa = sum(abs(p) for p in pnls)
        if sa <= 0:
            continue
        top = max(pnls, key=abs)
        top_sym = syms[pnls.index(top)]
        share = abs(top) / sa
        print(f"  {r['_variant']:<14}  top={top_sym} ({top:+.2f})  "
              f"share={share*100:.0f}%  vs others")
    return 0


if __name__ == "__main__":
    sys.exit(main())
