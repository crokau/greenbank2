#!/usr/bin/env python3
"""Round-trip accounting for greenbank2 audit logs.

The audit log records every fill atomically (one row per fill). For market-
making strategies, that's the wrong unit of P&L attribution — a fill is half
an event. A *round trip* is the matched pair of an opening fill and a closing
fill (or fills) that bring inventory back through zero.

This tool FIFO-matches every fill against the running inventory queue and
emits one row per round trip, then aggregates trip-level statistics.

Per-fill markout, hit-rate, and
top-K concentration are noisy and double-count round-trips. Per-trip stats
are the correct unit for evaluating a MM strategy.

Usage:
    python3 tools/round_trip_report.py path/to/run.audit \\
        --tick-size 0.001 --lot-size 0.01 \\
        [--out-csv trips.csv] [--out-summary summary.json] \\
        [--label baseline]

Audit fill row format (tab-separated):
    <ts_ns>\\tfill\\tclient_id=N order_id=M side={bid|ask} price=P qty=Q maker={0|1} fee=F
"""
from __future__ import annotations

import argparse
import json
import math
import statistics
import sys
from collections import deque
from dataclasses import dataclass, asdict
from pathlib import Path
from typing import Iterator


@dataclass
class Fill:
    ts_ns:  int
    side:   str   # 'bid' or 'ask'
    px_t:   int   # price in ticks
    qty_l:  int   # qty in lots
    fee:    float
    maker:  bool


@dataclass
class RoundTrip:
    open_ts_ns:   int
    close_ts_ns:  int
    open_side:    str    # 'long' or 'short' (perspective of the open leg)
    qty_l:        int    # lots matched
    open_px_t:    int    # weighted average open price, ticks
    close_px_t:   int    # weighted average close price, ticks
    holding_ns:   int
    gross_usd:    float  # realized P&L (signed)
    fees_usd:     float  # fees attributed to this trip (open + close legs, pro-rata)
    net_usd:      float  # gross - fees


def parse_audit_fills(path: Path) -> Iterator[Fill]:
    """Yield Fill events in ts order. Audit log is already time-ordered."""
    with path.open("r") as f:
        for line in f:
            parts = line.rstrip("\n").split("\t")
            if len(parts) < 3 or parts[1] != "fill":
                continue
            ts_ns = int(parts[0])
            kvs = dict(kv.split("=", 1) for kv in parts[2].split())
            yield Fill(
                ts_ns=ts_ns,
                side=kvs["side"],
                px_t=int(kvs["price"]),
                qty_l=int(kvs["qty"]),
                fee=float(kvs.get("fee", "0")),
                maker=kvs.get("maker", "0") == "1",
            )


def fifo_match(fills: list[Fill], tick: float, lot: float) -> list[RoundTrip]:
    """FIFO-match buys against sells. Inventory queue holds unmatched fills
    on the currently-net side; when a fill arrives on the opposite side, it
    matches against the oldest unmatched fill first (lifo would be unusual
    for MM accounting; FIFO is the convention).

    A round-trip's price gets weighted-averaged across multi-fill closes.
    Fees are split pro-rata across qty matched.
    """
    # Each entry: [Fill, remaining_qty, remaining_fee]
    longs:  deque[list] = deque()  # bids waiting to be matched against asks
    shorts: deque[list] = deque()  # asks waiting to be matched against bids
    trips: list[RoundTrip] = []

    for fill in fills:
        rem_qty = fill.qty_l
        rem_fee = fill.fee
        if fill.side == "bid":
            # If shorts are open, this bid closes them (covering shorts).
            while rem_qty > 0 and shorts:
                head = shorts[0]
                head_fill, head_rem_qty, head_rem_fee = head
                match_qty = min(rem_qty, head_rem_qty)

                head_qty = head_fill.qty_l
                open_fee_share = (head_rem_fee * match_qty / head_rem_qty) if head_rem_qty else 0.0
                close_fee_share = (rem_fee * match_qty / rem_qty) if rem_qty else 0.0
                # SHORT round-trip: opened with an ask, closed with a bid.
                # P&L = (open_px - close_px) * qty * tick * lot (per contract)
                gross_per_lot_usd = (head_fill.px_t - fill.px_t) * tick * lot
                gross_usd = gross_per_lot_usd * match_qty
                fees_usd = open_fee_share + close_fee_share

                trips.append(RoundTrip(
                    open_ts_ns  = head_fill.ts_ns,
                    close_ts_ns = fill.ts_ns,
                    open_side   = "short",
                    qty_l       = match_qty,
                    open_px_t   = head_fill.px_t,
                    close_px_t  = fill.px_t,
                    holding_ns  = fill.ts_ns - head_fill.ts_ns,
                    gross_usd   = gross_usd,
                    fees_usd    = fees_usd,
                    net_usd     = gross_usd - fees_usd,
                ))

                # Reduce remaining qty + fee on both sides
                head[1] -= match_qty
                head[2] -= open_fee_share
                rem_qty -= match_qty
                rem_fee -= close_fee_share
                if head[1] == 0:
                    shorts.popleft()

            if rem_qty > 0:
                # Excess on the bid side opens new longs.
                longs.append([fill, rem_qty, rem_fee])

        else:  # ask
            while rem_qty > 0 and longs:
                head = longs[0]
                head_fill, head_rem_qty, head_rem_fee = head
                match_qty = min(rem_qty, head_rem_qty)

                open_fee_share = (head_rem_fee * match_qty / head_rem_qty) if head_rem_qty else 0.0
                close_fee_share = (rem_fee * match_qty / rem_qty) if rem_qty else 0.0
                # LONG round-trip: opened with a bid, closed with an ask.
                gross_per_lot_usd = (fill.px_t - head_fill.px_t) * tick * lot
                gross_usd = gross_per_lot_usd * match_qty
                fees_usd = open_fee_share + close_fee_share

                trips.append(RoundTrip(
                    open_ts_ns  = head_fill.ts_ns,
                    close_ts_ns = fill.ts_ns,
                    open_side   = "long",
                    qty_l       = match_qty,
                    open_px_t   = head_fill.px_t,
                    close_px_t  = fill.px_t,
                    holding_ns  = fill.ts_ns - head_fill.ts_ns,
                    gross_usd   = gross_usd,
                    fees_usd    = fees_usd,
                    net_usd     = gross_usd - fees_usd,
                ))

                head[1] -= match_qty
                head[2] -= open_fee_share
                rem_qty -= match_qty
                rem_fee -= close_fee_share
                if head[1] == 0:
                    longs.popleft()

            if rem_qty > 0:
                shorts.append([fill, rem_qty, rem_fee])

    return trips


def stationary_block_bootstrap(values: list[float], n_boot: int, block_mean_len: int) -> tuple[float, float]:
    """Politis-Romano stationary bootstrap CI on the sum of `values`.
    Returns (lo_95, hi_95). Reasonable for serially-correlated trip PnL.
    Block size drawn from geometric distribution with mean = block_mean_len.
    """
    if not values or n_boot <= 0:
        return (float("nan"), float("nan"))
    n = len(values)
    p = 1.0 / max(1, block_mean_len)
    # Use Python's `random` so a quick run doesn't pull numpy. Cheap enough
    # at n_boot ~5000 and n ~10000.
    import random
    rng = random.Random(42)
    sums = []
    for _ in range(n_boot):
        # Build a bootstrap sample of length n
        total = 0.0
        i = rng.randrange(n)
        for _ in range(n):
            total += values[i]
            if rng.random() < p:
                i = rng.randrange(n)
            else:
                i = (i + 1) % n
        sums.append(total)
    sums.sort()
    lo = sums[int(0.025 * n_boot)]
    hi = sums[int(0.975 * n_boot)]
    return (lo, hi)


def summarize(trips: list[RoundTrip], label: str, tick: float, lot: float) -> dict:
    if not trips:
        return {"label": label, "n_trips": 0}

    nets = [t.net_usd for t in trips]
    grosses = [t.gross_usd for t in trips]
    holdings_s = [t.holding_ns / 1e9 for t in trips]
    qtys = [t.qty_l for t in trips]

    wins = [n for n in nets if n > 0]
    losses = [n for n in nets if n < 0]

    total_volume_usd = sum(
        t.qty_l * lot * ((t.open_px_t + t.close_px_t) / 2.0) * tick
        for t in trips
    )

    # Per-trip stats
    n = len(nets)
    mean_net = sum(nets) / n
    var_net = sum((x - mean_net) ** 2 for x in nets) / max(1, n - 1)
    sd_net = math.sqrt(var_net)
    sharpe_per_trip = (mean_net / sd_net) if sd_net > 0 else float("nan")

    # Per-day stats: bucket trips by close-day
    by_day: dict[str, float] = {}
    for t in trips:
        # ns since epoch
        from datetime import datetime, timezone
        day = datetime.fromtimestamp(t.close_ts_ns / 1e9, tz=timezone.utc).strftime("%Y-%m-%d")
        by_day[day] = by_day.get(day, 0.0) + t.net_usd
    day_nets = list(by_day.values())
    n_days = len(day_nets)
    if n_days > 1:
        mu_d = sum(day_nets) / n_days
        sd_d = math.sqrt(sum((x - mu_d) ** 2 for x in day_nets) / (n_days - 1))
        ann_sharpe = (mu_d / sd_d * math.sqrt(252)) if sd_d > 0 else float("nan")
    else:
        ann_sharpe = float("nan")

    # Block bootstrap (mean block = sqrt(n))
    block_mean = max(1, int(math.sqrt(n)))
    lo_ci, hi_ci = stationary_block_bootstrap(nets, n_boot=2000, block_mean_len=block_mean)

    # Top-K concentration
    abs_pnls = sorted([abs(x) for x in nets], reverse=True)
    top5_share = sum(abs_pnls[:5]) / sum(abs_pnls) if abs_pnls else 0.0
    top10_share = sum(abs_pnls[:10]) / sum(abs_pnls) if abs_pnls else 0.0

    return {
        "label":                 label,
        "n_trips":               n,
        "n_days":                n_days,
        "win_rate_pct":          100.0 * len(wins) / n,
        "avg_win_usd":           statistics.mean(wins) if wins else 0.0,
        "avg_loss_usd":          statistics.mean(losses) if losses else 0.0,
        "payoff_ratio":          (statistics.mean(wins) / abs(statistics.mean(losses))) if (wins and losses) else float("nan"),
        "mean_holding_s":        statistics.mean(holdings_s),
        "median_holding_s":      statistics.median(holdings_s),
        "mean_qty_l":            statistics.mean(qtys),
        "median_qty_l":          statistics.median(qtys),
        "total_volume_usd":      total_volume_usd,
        "total_gross_usd":       sum(grosses),
        "total_fees_usd":        sum(t.fees_usd for t in trips),
        "total_net_usd":         sum(nets),
        "net_bp_per_volume":     (sum(nets) / total_volume_usd * 1e4) if total_volume_usd > 0 else 0.0,
        "sharpe_per_trip":       sharpe_per_trip,
        "ann_sharpe_per_day":    ann_sharpe,
        "block_boot_95_lo_usd":  lo_ci,
        "block_boot_95_hi_usd":  hi_ci,
        "top5_pnl_share":        top5_share,
        "top10_pnl_share":       top10_share,
    }


def fmt_money(x: float) -> str:
    if x is None or (isinstance(x, float) and math.isnan(x)):
        return "    nan"
    return f"${x:+10.2f}" if abs(x) < 100_000 else f"${x:+.2e}"


def print_summary(s: dict) -> None:
    print(f"\n=== Round-trip report — label={s.get('label','(unlabeled)')} ===")
    if s.get("n_trips", 0) == 0:
        print("  no round trips")
        return
    rows = [
        ("trips",                    f"{s['n_trips']:,}"),
        ("trading days",             f"{s['n_days']:,}"),
        ("win rate",                 f"{s['win_rate_pct']:.1f}%"),
        ("avg win",                  fmt_money(s['avg_win_usd'])),
        ("avg loss",                 fmt_money(s['avg_loss_usd'])),
        ("payoff ratio",             f"{s['payoff_ratio']:.2f}" if not math.isnan(s['payoff_ratio']) else "nan"),
        ("mean holding",             f"{s['mean_holding_s']:8.1f} s"),
        ("median holding",           f"{s['median_holding_s']:8.1f} s"),
        ("mean qty (lots)",          f"{s['mean_qty_l']:8.2f}"),
        ("total volume",             fmt_money(s['total_volume_usd'])),
        ("total gross",              fmt_money(s['total_gross_usd'])),
        ("total fees",               fmt_money(s['total_fees_usd'])),
        ("TOTAL NET P&L",            fmt_money(s['total_net_usd'])),
        ("net (bp / volume)",        f"{s['net_bp_per_volume']:+.2f} bp"),
        ("Sharpe per trip",          f"{s['sharpe_per_trip']:+.3f}"),
        ("annualised Sharpe (day)",  f"{s['ann_sharpe_per_day']:+.3f}"),
        ("95% CI (block boot)",      f"[{fmt_money(s['block_boot_95_lo_usd'])}, {fmt_money(s['block_boot_95_hi_usd'])}]"),
        ("top-5 PnL share",          f"{100*s['top5_pnl_share']:.1f}%"),
        ("top-10 PnL share",         f"{100*s['top10_pnl_share']:.1f}%"),
    ]
    width = max(len(k) for k, _ in rows)
    for k, v in rows:
        print(f"  {k:<{width}}   {v}")


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("audit_path", type=Path)
    ap.add_argument("--tick-size", type=float, required=True,
                    help="USD value of one price tick (e.g. 0.001 for BRENT)")
    ap.add_argument("--lot-size", type=float, required=True,
                    help="Underlying units per lot (e.g. 0.01 for BRENT)")
    ap.add_argument("--label", default="run")
    ap.add_argument("--out-csv", type=Path, default=None,
                    help="Write per-trip rows to CSV")
    ap.add_argument("--out-summary", type=Path, default=None,
                    help="Write summary stats to JSON")
    args = ap.parse_args(argv)

    fills = list(parse_audit_fills(args.audit_path))
    if not fills:
        print(f"no fills found in {args.audit_path}", file=sys.stderr)
        return 1

    trips = fifo_match(fills, tick=args.tick_size, lot=args.lot_size)
    s = summarize(trips, label=args.label, tick=args.tick_size, lot=args.lot_size)
    print_summary(s)

    if args.out_csv:
        with args.out_csv.open("w") as f:
            f.write("open_ts_ns,close_ts_ns,open_side,qty_l,open_px_t,close_px_t,"
                    "holding_ns,gross_usd,fees_usd,net_usd\n")
            for t in trips:
                f.write(f"{t.open_ts_ns},{t.close_ts_ns},{t.open_side},"
                        f"{t.qty_l},{t.open_px_t},{t.close_px_t},"
                        f"{t.holding_ns},{t.gross_usd:.6f},{t.fees_usd:.6f},{t.net_usd:.6f}\n")
        print(f"\n  wrote {len(trips)} trips → {args.out_csv}")

    if args.out_summary:
        args.out_summary.write_text(json.dumps(s, indent=2))
        print(f"  wrote summary → {args.out_summary}")

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
