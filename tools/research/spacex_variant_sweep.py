#!/usr/bin/env python3
# tools/research/spacex_variant_sweep.py
#
# Run 20 parameter variants of spacex_xventue_mr against the same 6-day
# canonical data, collect each summary.json, and emit a comparison table
# + a chart.
#
# Variants cover the levers I'd actually pull:
#   - entry_z      (signal sensitivity)
#   - exit_z       (when to take profits)
#   - z_window     (how much history defines "normal")
#   - min_hold_ns  (anti-noise floor — main suspect for thin trade count)
#   - max_hold_ns  (timeout)
#   - target_vol_usd (size)
#   - session multiplier on/off
#   - mode (vntl_only vs paired)
#   - base_inventory_usd (funding carry overlay)

import json
import subprocess
import sys
import time
from pathlib import Path
from copy import deepcopy

ROOT = Path("/Users/order66/Documents/GitHub/greenbank2")
BIN  = ROOT / "build" / "default" / "gb_spacex_mr"
BASE = ROOT / "configs" / "sim_spacex_xventue_mr.json"
CFGDIR = ROOT / "configs" / "sim_spacex_variants"
RESDIR = ROOT / "results" / "spacex_variants"
SUMMARY_OUT = RESDIR / "sweep_summary.csv"
CHART_OUT   = RESDIR / "sweep_chart.png"

# Hours
H = 3600 * 1_000_000_000
M = 60 * 1_000_000_000

# 20 variants. Each is {name: param_overrides}.
# Baseline (V00) is the existing prod config.
VARIANTS = [
    ("V00_baseline",         {}),  # the run that produced $154
    # --- entry threshold sweep ---
    ("V01_entry_1.0",        {"entry_z": 1.0}),
    ("V02_entry_1.25",       {"entry_z": 1.25}),
    ("V03_entry_1.75",       {"entry_z": 1.75}),
    ("V04_entry_2.0",        {"entry_z": 2.0}),
    # --- exit threshold sweep (negative = overshoot) ---
    ("V05_exit_0.0",         {"exit_z": 0.0}),
    ("V06_exit_0.25",        {"exit_z": 0.25}),
    ("V07_exit_neg0.5",      {"exit_z": -0.5}),
    # --- min-hold sweep — prime suspect for trade count ---
    ("V08_minhold_60s",      {"min_hold_ns": 60*1_000_000_000}),
    ("V09_minhold_5m",       {"min_hold_ns": 5*M}),
    ("V10_minhold_30m",      {"min_hold_ns": 30*M}),
    # --- z window sweep — "normal" definition ---
    ("V11_zwin_5k",          {"z_window": 5000}),
    ("V12_zwin_50k",         {"z_window": 50000}),
    # --- max-hold (timeout) sweep ---
    ("V13_maxhold_1h",       {"max_hold_ns": 1*H}),
    ("V14_maxhold_3h",       {"max_hold_ns": 3*H}),
    # --- aggressive composite: tight entry, fast exit, no min-hold ---
    ("V15_aggressive",       {"entry_z": 1.0, "exit_z": 0.0, "min_hold_ns": 60*1_000_000_000, "max_hold_ns": 1*H}),
    # --- conservative composite: only deep z, hold for full revert ---
    ("V16_conservative",     {"entry_z": 2.0, "exit_z": -0.25, "min_hold_ns": 30*M, "max_hold_ns": 6*H}),
    # --- bigger size to see if frictions are dominating ---
    ("V17_size_3x",          {"target_vol_usd": 30000.0, "notional_cap": 600000.0}),
    # --- no session multiplier ---
    ("V18_no_session",       {"session_h_lo": -1, "session_size_mult": 1.0}),
    # --- paired (hedged) mode + funding carry overlay ---
    ("V19_paired",           {"mode": "paired"}),
    ("V20_carry_100k",       {"base_inventory_usd": 100000.0}),  # 21 total counting baseline
]

# Trim/extend to exactly 20 (excl baseline label V00 is the 21st).
# User asked for "20 variations" — keep the 20 variants + baseline as the reference row.
assert len(VARIANTS) == 21, f"expected 21 rows (baseline + 20 variants), got {len(VARIANTS)}"


def build_config(name, overrides):
    with open(BASE) as f: cfg = json.load(f)
    sp = cfg["strategy_params"]
    for k, v in overrides.items():
        sp[k] = v
    # Each variant points to its own results dir.
    out_root = f"results/spacex_variants/{name}"
    cfg["audit_log"] = f"{out_root}/audit.jsonl"
    cfg["summary"]   = f"{out_root}/summary.json"
    sp["trade_log_csv"] = f"{out_root}/trades.csv"
    cfg["description"] = f"variant {name}: {overrides}"
    path = CFGDIR / f"{name}.json"
    with open(path, "w") as f: json.dump(cfg, f, indent=2)
    (RESDIR / name).mkdir(parents=True, exist_ok=True)
    return path


def run_variant(name, cfg_path):
    """Run gb_spacex_mr and return (success, runtime_s, summary_dict)."""
    out_dir = RESDIR / name
    log_path = out_dir / "stderr.log"
    t0 = time.time()
    with open(log_path, "w") as logf:
        proc = subprocess.run(
            [str(BIN), "--config", str(cfg_path), "--log", "WARN"],
            cwd=str(ROOT), stdout=logf, stderr=subprocess.STDOUT,
        )
    rt = time.time() - t0
    summary_path = out_dir / "summary.json"
    summary = {}
    if summary_path.exists():
        with open(summary_path) as f: summary = json.load(f)
    return proc.returncode == 0, rt, summary


def main():
    if not BIN.exists():
        print(f"ERROR: {BIN} not found — build first", file=sys.stderr); sys.exit(1)
    print(f"running {len(VARIANTS)} variants…", file=sys.stderr)
    rows = []
    for i, (name, ov) in enumerate(VARIANTS):
        cfg_path = build_config(name, ov)
        print(f"  [{i+1:2d}/{len(VARIANTS)}] {name:24s} {ov}", file=sys.stderr)
        ok, rt, s = run_variant(name, cfg_path)
        if not ok:
            print(f"    FAILED ({rt:.1f}s) — see {RESDIR/name/'stderr.log'}", file=sys.stderr)
            rows.append({"variant": name, "ok": False, "runtime_s": rt, "overrides": json.dumps(ov)})
            continue
        rows.append({
            "variant": name,
            "ok": True,
            "runtime_s": rt,
            "overrides": json.dumps(ov),
            "net_pnl":   s.get("total_pnl_usd", 0.0),
            "gross_pnl": s.get("total_pnl_usd", 0.0) + s.get("total_fees_usd", 0.0),
            "fees":      s.get("total_fees_usd", 0.0),
            "fills":     s.get("fills", 0),
            "fills_buy": s.get("fills_buy", 0),
            "fills_sell":s.get("fills_sell", 0),
            "trades":    s.get("fills", 0) // 2,
            "notional":  s.get("total_notional_traded_usd", 0.0),
            "peak_mtm":  s.get("peak_mtm", 0.0),
            "trough_mtm":s.get("trough_mtm", 0.0),
            "max_dd_usd":s.get("max_drawdown_usd", 0.0),
            "daily_sharpe": s.get("daily_sharpe_ann", 0.0),
            "pct_days_pos":s.get("pct_days_positive", 0.0),
            "resid_inv": sum(abs(x) for x in s.get("residual_inventory", [])),
        })
        rt_str = f"{rt:5.1f}s"
        print(f"    {rt_str}  net=${rows[-1]['net_pnl']:+8.2f}  fills={rows[-1]['fills']:3d}  notional=${rows[-1]['notional']:>10,.0f}", file=sys.stderr)

    # Write CSV
    import csv
    cols = ["variant","ok","net_pnl","gross_pnl","fees","fills","trades",
            "notional","peak_mtm","trough_mtm","max_dd_usd","daily_sharpe",
            "pct_days_pos","resid_inv","runtime_s","overrides"]
    with open(SUMMARY_OUT, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows: w.writerow(r)
    print(f"\nwrote {SUMMARY_OUT}", file=sys.stderr)

    # Render chart
    render_chart(rows)


def render_chart(rows):
    import matplotlib
    matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    import numpy as np

    valid = [r for r in rows if r.get("ok")]
    names = [r["variant"] for r in valid]
    nets  = [r["net_pnl"] for r in valid]
    fills = [r["fills"]   for r in valid]
    fees  = [r["fees"]    for r in valid]
    gross = [r["gross_pnl"] for r in valid]
    notnl = [r["notional"]/1000 for r in valid]
    dd    = [r["max_dd_usd"]  for r in valid]

    fig, axes = plt.subplots(4, 1, figsize=(16, 18), sharex=True)

    # Net PnL bars (color = sign)
    colors = ["#2ca02c" if v > 0 else "#c0392b" for v in nets]
    axes[0].bar(names, nets, color=colors, edgecolor="black", lw=0.5)
    axes[0].axhline(0, color="black", lw=0.5)
    axes[0].set_ylabel("net PnL ($)")
    axes[0].set_title(f"SpaceX MR — 20-variant sweep on 2026-05-20 → 2026-05-25", fontsize=13)
    axes[0].grid(True, alpha=0.3)
    for i, v in enumerate(nets):
        axes[0].text(i, v + (max(nets)*0.02 if v>=0 else min(nets)*0.05), f"{v:+.0f}",
                     ha="center", fontsize=8, color=colors[i])

    # Gross vs fees stacked
    axes[1].bar(names, gross, color="#1f77b4", alpha=0.8, label="gross PnL")
    axes[1].bar(names, [-f for f in fees], color="#d62728", alpha=0.8, label="fees (neg)")
    axes[1].axhline(0, color="black", lw=0.5)
    axes[1].set_ylabel("$")
    axes[1].legend()
    axes[1].grid(True, alpha=0.3)

    # Fill count
    axes[2].bar(names, fills, color="#888")
    axes[2].set_ylabel("fills (round-trips × 2)")
    axes[2].grid(True, alpha=0.3)
    for i, v in enumerate(fills):
        axes[2].text(i, v + max(fills)*0.02, f"{v}", ha="center", fontsize=8)

    # Notional traded
    axes[3].bar(names, notnl, color="#9467bd")
    axes[3].set_ylabel("notional traded ($k)")
    axes[3].grid(True, alpha=0.3)
    plt.setp(axes[3].get_xticklabels(), rotation=45, ha="right")

    fig.tight_layout()
    fig.savefig(CHART_OUT, dpi=110, bbox_inches="tight")
    print(f"wrote {CHART_OUT}", file=sys.stderr)


if __name__ == "__main__":
    main()
