#!/usr/bin/env python3
# scripts/run_xyz_month.py — drive a month-long volume_generator backtest across
# the xyz builder-dex markets and report VOLUME GENERATED + PnL.
#
# Pipeline per market: detect tick/lot from the harvested Tardis CSVs -> gb_ingest
# each day -> canonical .gbn -> `gb run --venue sim --strategy volume_generator`
# (one market per sim, its own tick/lot, relative band/size params) -> parse
# summary_json. Aggregate volume + PnL across markets.
#
# Expects CSVs already harvested by tools/discovery/harvest_xyz.py into --raw-dir
# (hyperliquid_xyz_trades_<DATE>_<SYM>.csv.gz) plus its <stats>.json coverage file.
#
# Volume generated = sum(total_notional_traded_usd) across markets (fills only).

from __future__ import annotations
import argparse, csv, gzip, json, subprocess, sys
from datetime import date, datetime, timedelta
from pathlib import Path
from statistics import median

REPO = Path(__file__).resolve().parents[1]
GB = REPO / "build" / "default" / "gb"
GB_INGEST = REPO / "build" / "default" / "gb_ingest"


def daterange(s: date, e: date):
    d = s
    while d <= e:
        yield d
        d += timedelta(days=1)


def decimals(num_str: str) -> int:
    num_str = num_str.strip()
    if "." not in num_str:
        return 0
    return len(num_str.split(".", 1)[1].rstrip("0"))


def detect_tick_lot_price(csv_paths):
    """Scan CSVs: tick/lot from the 95th-percentile decimal count (ROBUST to
    rare high-precision outlier prints that previously fooled a max-decimals
    detector and made tick inconsistent across months -> 100x notional bug).
    price = median of sampled px."""
    from collections import Counter
    px_dp = Counter(); sz_dp = Counter(); pxs = []
    for p in csv_paths:
        with gzip.open(p, "rt") as fh:
            r = csv.reader(fh); next(r, None)
            for i, row in enumerate(r):
                if len(row) < 8:
                    continue
                px, sz = row[6], row[7]
                px_dp[decimals(px)] += 1
                sz_dp[decimals(sz)] += 1
                if i % 50 == 0:
                    try: pxs.append(float(px))
                    except ValueError: pass
    def p95(counter):
        # smallest decimal count covering >=95% of prints (ignore rare outliers)
        tot = sum(counter.values());
        if tot == 0: return 0
        cum = 0
        for dp in sorted(counter):
            cum += counter[dp]
            if cum >= 0.95 * tot:
                return dp
        return max(counter)
    px_d = p95(px_dp); sz_d = p95(sz_dp)
    tick = 10.0 ** (-px_d) if px_d else 1.0
    lot = 10.0 ** (-sz_d) if sz_d else 1.0
    px = median(pxs) if pxs else 0.0
    return tick, lot, px, px_d, sz_d


def select_markets(cov_path: Path, days: list, markets, min_cov: float):
    cov = json.loads(cov_path.read_text())
    chosen, report = [], {}
    cand = markets if markets else sorted(cov.keys())
    n = len(days)
    for sym in cand:
        per_day = cov.get(sym, {})
        present = [d for d in days if d in per_day and per_day[d].get("trades", 0) > 0]
        frac = len(present) / n if n else 0
        tot = sum(per_day.get(d, {}).get("trades", 0) for d in days)
        report[sym] = {"days_present": len(present), "days_total": n,
                       "coverage": round(frac, 3), "trades": tot,
                       "gaps": [d for d in days if d not in present]}
        if frac >= min_cov:
            chosen.append(sym)
    return chosen, report


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--start", default="2026-04-26")
    ap.add_argument("--end", default="2026-05-25")
    ap.add_argument("--markets", default="")
    ap.add_argument("--raw-dir", default=str(REPO / "data" / "raw_xyz"))
    ap.add_argument("--canon-dir", default=str(REPO / "data" / "canonical"))
    ap.add_argument("--cov", default="")
    ap.add_argument("--min-coverage", type=float, default=0.90)
    ap.add_argument("--n-markets", type=int, default=10)
    # strategy params (relative -> per-market ticks/lots)
    ap.add_argument("--halfspread-bps", type=float, default=2.0)
    ap.add_argument("--levels", type=int, default=3)
    ap.add_argument("--notional-per-level", type=float, default=500.0)
    ap.add_argument("--inv-cap-usd", type=float, default=50000.0)
    ap.add_argument("--participation-cap", type=float, default=0.10)
    ap.add_argument("--maker-bps", type=float, default=1.0)
    ap.add_argument("--taker-bps", type=float, default=4.5)
    ap.add_argument("--requote-ns", type=int, default=10_000_000_000)  # 10s
    ap.add_argument("--grace-ns", type=int, default=1_800_000_000_000)  # 30m
    ap.add_argument("--out", default=str(REPO / "results" / "xyz_month_volgen.json"))
    ap.add_argument("--starting-cash", type=float, default=1_000_000.0)
    ap.add_argument("--audit-dir", default="", help="if set, write per-market audit logs here (for verification) instead of /dev/null")
    ap.add_argument("--tag", default="", help="namespace per-market summaries under results/<tag>/ (for joining multiple runs)")
    ap.add_argument("--notional-from", default="", help="JSON {sym: notional_per_level} for volume/spread-weighted sizing (overrides flat --notional-per-level)")
    ap.add_argument("--reingest", action="store_true", help="re-ingest even if .gbn exists")
    ap.add_argument("--extra", default="", help="extra flags appended verbatim to `gb run` (space-separated)")
    ap.add_argument("--label", default="", help="tag for stdout/output filenames")
    args = ap.parse_args()

    raw = Path(args.raw_dir)
    canon = Path(args.canon_dir)
    s = datetime.strptime(args.start, "%Y-%m-%d").date()
    e = datetime.strptime(args.end, "%Y-%m-%d").date()
    days = [d.strftime("%Y-%m-%d") for d in daterange(s, e)]
    mk = [m for m in args.markets.split(",") if m] or None
    cov_path = Path(args.cov) if args.cov else raw / "xyz_month_cov.json"

    chosen, report = select_markets(cov_path, days, mk, args.min_coverage)
    chosen = chosen[: args.n_markets]
    print(f"=== coverage over {args.start}..{args.end} ({len(days)} days) ===")
    for sym, r in sorted(report.items(), key=lambda x: -x[1]["trades"]):
        star = "*" if sym in chosen else " "
        print(f" {star} {sym:10} cov={r['coverage']:.2f} "
              f"days={r['days_present']}/{r['days_total']} trades={r['trades']:>9}"
              + (f"  GAPS={r['gaps']}" if r['gaps'] and sym in chosen else ""))
    print(f"selected {len(chosen)}: {chosen}\n")
    if not chosen:
        print("no markets meet coverage threshold", file=sys.stderr)
        return 1

    results = {}
    for sym in chosen:
        csvs = [raw / f"hyperliquid_xyz_trades_{d}_{sym}.csv.gz" for d in days]
        csvs = [p for p in csvs if p.exists()]
        if not csvs:
            continue
        tick, lot, px, pdp, sdp = detect_tick_lot_price(csvs)
        if px <= 0 or tick <= 0 or lot <= 0:
            print(f"  {sym}: bad tick/lot/px detect; skipping", file=sys.stderr)
            continue
        tick_den = int(round(1.0 / tick))
        lot_den = int(round(1.0 / lot))
        # relative -> integer ticks/lots
        band = max(1, round(px * args.halfspread_bps / 1e4 / tick))
        npl = args.notional_per_level
        if args.notional_from:
            npl = json.loads(Path(args.notional_from).read_text()).get(sym, args.notional_per_level)
        base_qty = max(1, round(npl / (px * lot)))
        inv_cap = max(base_qty * args.levels,
                      round(args.inv_cap_usd * (npl / args.notional_per_level) / (px * lot)))

        # Per-run isolated source dir: SimVenue replays EVERY *_trades.gbn in
        # the market dir, so runs must not share a dir (else a prior run's days
        # — possibly quantized at a different tick — get replayed too).
        base = (canon / args.tag) if args.tag else canon
        mdir = base / sym
        mdir.mkdir(parents=True, exist_ok=True)
        for d, cpath in zip([d for d in days if (raw / f"hyperliquid_xyz_trades_{d}_{sym}.csv.gz").exists()], csvs):
            out_gbn = mdir / f"{d}_trades.gbn"
            if out_gbn.exists() and not args.reingest:
                continue
            subprocess.run([str(GB_INGEST), "--input", str(cpath),
                            "--output", str(out_gbn), "--kind", "trade",
                            "--market", f"hyperliquid_xyz:{sym}",
                            "--tick-num", "1", "--tick-den", str(tick_den),
                            "--lot-num", "1", "--lot-den", str(lot_den)],
                           check=True, stdout=subprocess.DEVNULL)

        summ = (REPO / "results" / args.tag / f"xyz_month_{sym}.json") if args.tag \
               else (REPO / "results" / f"xyz_month_{sym}.json")
        summ.parent.mkdir(parents=True, exist_ok=True)
        cmd = [str(GB), "run", "--venue", "sim", "--strategy", "volume_generator",
               "--source", str(base), "--markets", sym,
               "--ticks", repr(tick), "--lots", repr(lot),
               "--maker-bps", str(args.maker_bps), "--taker-bps", str(args.taker_bps),
               "--max-orders-session", "100000000000", "--max-order-rate", "100000000000",
               "--max-position", "100000000000", "--no-heartbeat",
               "--startup-grace-ns", str(args.grace_ns),
               "--vg-band-delta-ticks", str(band),
               "--vg-grid-spacing-ticks", str(band),
               "--vg-grid-levels", str(args.levels),
               "--vg-base-qty-lots", str(base_qty),
               "--vg-participation-cap", str(args.participation_cap),
               "--vg-max-inventory-lots", str(inv_cap),
               "--vg-requote-period-ns", str(args.requote_ns),
               "--vg-min-trades-per-mkt", "50",
               "--starting-cash", str(args.starting_cash),
               "--summary-out", str(summ),
               "--audit-log", (str(Path(args.audit_dir)/f"{sym}.audit") if args.audit_dir else "/dev/null")]
        if args.audit_dir:
            Path(args.audit_dir).mkdir(parents=True, exist_ok=True)
        if args.extra:
            cmd += args.extra.split()
        print(f"  running {sym}: px~{px:.4g} tick={tick:g} lot={lot:g} "
              f"band={band}t base_qty={base_qty} inv_cap={inv_cap} ...", flush=True)
        subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        d = json.loads(summ.read_text())
        results[sym] = {
            "volume_usd": d["total_notional_traded_usd"],
            "pnl_usd": d["total_pnl_usd"],
            "fees_usd": d["total_fees_usd"],
            "fills": d["fills"],
            "fills_buy": d["fills_buy"], "fills_sell": d["fills_sell"],
            "max_dd_usd": d["max_drawdown_usd"],
            "sharpe_ann": d["daily_sharpe_ann"],
            "resid_inv_lots": d["residual_inventory"][0],
            "tick": tick, "lot": lot, "band": band, "base_qty": base_qty,
        }

    tot_vol = sum(r["volume_usd"] for r in results.values())
    tot_pnl = sum(r["pnl_usd"] for r in results.values())
    tot_fees = sum(r["fees_usd"] for r in results.values())
    tot_fills = sum(r["fills"] for r in results.values())
    print(f"\n=== {args.start}..{args.end}  volume_generator on {len(results)} xyz markets ===")
    print(f"{'market':10} {'volume_usd':>15} {'pnl_usd':>12} {'fees_usd':>10} "
          f"{'fills':>9} {'sharpe':>7} {'maxDD':>10}")
    for sym, r in sorted(results.items(), key=lambda x: -x[1]["volume_usd"]):
        print(f"{sym:10} {r['volume_usd']:>15,.0f} {r['pnl_usd']:>12,.2f} "
              f"{r['fees_usd']:>10,.2f} {r['fills']:>9,} {r['sharpe_ann']:>7.2f} "
              f"{r['max_dd_usd']:>10,.0f}")
    print("-" * 78)
    print(f"{'TOTAL':10} {tot_vol:>15,.0f} {tot_pnl:>12,.2f} {tot_fees:>10,.2f} "
          f"{tot_fills:>9,}")
    print(f"\nVOLUME GENERATED: ${tot_vol:,.0f}   NET PnL: ${tot_pnl:,.2f}   "
          f"(fees ${tot_fees:,.2f}, {len(results)} markets, {len(days)} days)")

    Path(args.out).write_text(json.dumps(
        {"window": [args.start, args.end], "markets": results,
         "totals": {"volume_usd": tot_vol, "pnl_usd": tot_pnl,
                    "fees_usd": tot_fees, "fills": tot_fills},
         "coverage_report": report, "params": vars(args)}, indent=2))
    print(f"\nwrote {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
