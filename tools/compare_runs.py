#!/usr/bin/env python3
"""Side-by-side comparison of two backtest audit logs via round-trip stats.

Reuses round_trip_report.fifo_match + summarize. Prints a 2-column table and
the deltas, plus the summary JSONs from each run if present.

Usage:
    python3 tools/compare_runs.py \\
        --baseline /tmp/sim_brent_80d_baseline.audit \\
        --variant  /tmp/sim_brent_80d_walking.audit \\
        --tick-size 0.001 --lot-size 0.01 \\
        [--baseline-summary /tmp/..._baseline_summary.json] \\
        [--variant-summary  /tmp/..._walking_summary.json]
"""
from __future__ import annotations

import argparse
import json
import math
import sys
from pathlib import Path

# Import the report tool's primitives
sys.path.insert(0, str(Path(__file__).resolve().parent))
from round_trip_report import parse_audit_fills, fifo_match, summarize  # noqa: E402


def fmt(v, kind="money"):
    if v is None or (isinstance(v, float) and math.isnan(v)):
        return "      nan"
    if kind == "money":
        return f"${v:+10.2f}" if abs(v) < 100_000 else f"${v:+.2e}"
    if kind == "pct":
        return f"{v:+6.2f}%"
    if kind == "int":
        return f"{int(v):>10,}"
    if kind == "f3":
        return f"{v:+.3f}"
    if kind == "f1":
        return f"{v:+.1f}"
    if kind == "bp":
        return f"{v:+.2f} bp"
    return str(v)


ROWS = [
    # key, label, kind
    ("n_trips",              "round trips",         "int"),
    ("n_days",               "trading days",        "int"),
    ("win_rate_pct",         "win rate (%)",        "f1"),
    ("avg_win_usd",          "avg winner",          "money"),
    ("avg_loss_usd",         "avg loser",           "money"),
    ("payoff_ratio",         "payoff ratio",        "f3"),
    ("mean_holding_s",       "mean holding (s)",    "f1"),
    ("median_holding_s",     "median holding (s)",  "f1"),
    ("mean_qty_l",           "mean qty (lots)",     "f1"),
    ("total_volume_usd",     "total volume",        "money"),
    ("total_gross_usd",      "gross PnL",           "money"),
    ("total_fees_usd",       "fees",                "money"),
    ("total_net_usd",        "NET PnL",             "money"),
    ("net_bp_per_volume",    "net bp / volume",     "bp"),
    ("sharpe_per_trip",      "Sharpe per trip",     "f3"),
    ("ann_sharpe_per_day",   "ann Sharpe (day)",    "f3"),
    ("top5_pnl_share",       "top-5 PnL share",     "pct"),
    ("top10_pnl_share",      "top-10 PnL share",    "pct"),
]


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--baseline", type=Path, required=True)
    ap.add_argument("--variant",  type=Path, required=True)
    ap.add_argument("--tick-size", type=float, required=True)
    ap.add_argument("--lot-size",  type=float, required=True)
    ap.add_argument("--baseline-summary", type=Path, default=None)
    ap.add_argument("--variant-summary",  type=Path, default=None)
    ap.add_argument("--baseline-label", default="baseline")
    ap.add_argument("--variant-label",  default="walking")
    args = ap.parse_args(argv)

    print(f"\nParsing audit logs…")
    bl_fills = list(parse_audit_fills(args.baseline))
    va_fills = list(parse_audit_fills(args.variant))
    print(f"  baseline fills: {len(bl_fills):,}")
    print(f"  variant fills:  {len(va_fills):,}")

    bl_trips = fifo_match(bl_fills, tick=args.tick_size, lot=args.lot_size)
    va_trips = fifo_match(va_fills, tick=args.tick_size, lot=args.lot_size)

    bl_s = summarize(bl_trips, label=args.baseline_label, tick=args.tick_size, lot=args.lot_size)
    va_s = summarize(va_trips, label=args.variant_label,  tick=args.tick_size, lot=args.lot_size)

    if not bl_trips and not va_trips:
        print("Both runs produced zero round trips — nothing to compare.")
        return 1

    # Pretty-print side by side
    blpad = max(len(args.baseline_label), 12)
    vapad = max(len(args.variant_label),  12)
    print(f"\n{'metric':<22} {args.baseline_label:>{blpad}}   {args.variant_label:>{vapad}}   {'delta':>14}")
    print("-" * (22 + 2 + blpad + 3 + vapad + 3 + 14))

    for key, label, kind in ROWS:
        bl_v = bl_s.get(key)
        va_v = va_s.get(key)
        if bl_v is None or va_v is None:
            continue
        try:
            delta = va_v - bl_v
        except TypeError:
            delta = float("nan")
        if kind == "pct":
            delta_str = f"{delta*100:+.2f}pp"
        elif kind == "money":
            delta_str = fmt(delta, "money").strip()
        elif kind == "int":
            delta_str = f"{int(delta):+,}"
        elif kind == "bp":
            delta_str = f"{delta:+.2f}"
        else:
            delta_str = f"{delta:+.3f}"
        print(f"{label:<22} {fmt(bl_v, kind):>{blpad}}   {fmt(va_v, kind):>{vapad}}   {delta_str:>14}")

    # Append the engine summary JSONs if present (totals, attribution, etc.)
    for tag, path in [("BASELINE", args.baseline_summary), ("VARIANT", args.variant_summary)]:
        if path and path.exists():
            try:
                data = json.loads(path.read_text())
            except json.JSONDecodeError:
                continue
            print(f"\n--- {tag} engine summary ({path}) ---")
            # Print a few high-value keys if present
            for k in ("realized_pnl_usd", "unrealized_pnl_usd", "fees_usd",
                      "funding_usd", "net_pnl_usd", "total_fills",
                      "total_notional_usd", "max_drawdown_usd"):
                if k in data:
                    print(f"  {k:>22} = {data[k]}")

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
