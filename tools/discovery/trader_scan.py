#!/usr/bin/env python3
# tools/discovery/trader_scan.py
# ---------------------------------------------------------------------------
# Scan the LOCAL hl_node_fills mirror for REAL DIRECTIONAL traders:
# active + consistent + profitable, while filtering out market makers,
# funding/basis farmers, wash/volume farmers, and one-trade gamblers.
#
# Source (local):  data/raw/hl_node_fills/YYYYMMDD/H.lz4   (JSON-lines blocks)
#   block = {"local_time":..,"events":[ [addr, fill], ... ]}
#   fill  = {coin,px,sz,side(B/A),time,startPosition,dir,closedPnl,crossed,fee,
#            builderFee?,tid,oid,...}
#
# Two stages:
#   A) per day (parallel): stream every fill, key by USER, emit one compact row
#      per (user, day) with the scalar aggregates we need. Written gzipped.
#   B) load all (user,day) rows, aggregate per user, derive features, classify,
#      rank, print the candidate list.
#
# stdlib only for stage A; stage B uses pandas/numpy.
# ---------------------------------------------------------------------------
from __future__ import annotations
import argparse, csv, gzip, json, subprocess, sys, os
from collections import defaultdict
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SRC = REPO_ROOT / "data" / "raw" / "hl_node_fills"
DEFAULT_OUT = REPO_ROOT / "data" / "raw" / "trader_scan"

# stage-A per-(user,day) columns
COLS = ["addr", "day", "n_fills", "n_taker", "closedpnl", "fee", "gross",
        "flips", "pos_over_clip", "long_fills", "short_fills",
        "peak_notional", "n_coins"]


def lz4_lines(path: Path):
    p = subprocess.Popen(["lz4", "-dc", str(path)],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    try:
        for raw in p.stdout:
            yield raw
    finally:
        p.stdout.close()
        p.wait()


def process_day(day_dir_str: str, out_dir_str: str) -> tuple:
    day_dir = Path(day_dir_str)
    day = day_dir.name
    out_path = Path(out_dir_str) / f"{day}.csv.gz"
    if out_path.exists():
        return (day, "cached", 0)

    # per-user accumulators for this day
    acc = defaultdict(lambda: [0, 0, 0.0, 0.0, 0.0, 0, 0.0, 0, 0, 0.0])
    # idx: 0 n_fills 1 n_taker 2 closedpnl 3 fee 4 gross 5 flips
    #      6 pos_over_clip 7 long_fills 8 short_fills 9 peak_notional
    coins = defaultdict(set)
    n_ev = 0

    for shard in sorted(day_dir.glob("*.lz4"), key=lambda p: int(p.stem)):
        for raw in lz4_lines(shard):
            try:
                rec = json.loads(raw)
            except Exception:
                continue
            for ev in rec.get("events", []) or []:
                if not (isinstance(ev, list) and len(ev) >= 2):
                    continue
                addr = ev[0]
                f = ev[1]
                if not isinstance(f, dict):
                    continue
                try:
                    px = float(f["px"]); sz = float(f["sz"])
                except (KeyError, ValueError, TypeError):
                    continue
                if sz <= 0:
                    continue
                side = (f.get("side") or "").upper()
                buy = side.startswith("B")
                try:
                    sp = float(f.get("startPosition", 0.0) or 0.0)
                except (ValueError, TypeError):
                    sp = 0.0
                ep = sp + (sz if buy else -sz)
                try:
                    cp = float(f.get("closedPnl", 0.0) or 0.0)
                except (ValueError, TypeError):
                    cp = 0.0
                try:
                    fee = float(f.get("fee", 0.0) or 0.0)
                except (ValueError, TypeError):
                    fee = 0.0
                bf = f.get("builderFee")
                if bf:
                    try: fee += float(bf)
                    except (ValueError, TypeError): pass

                a = acc[addr]
                a[0] += 1
                if f.get("crossed"):
                    a[1] += 1
                a[2] += cp
                a[3] += fee
                a[4] += px * sz
                if (sp > 0 and ep < 0) or (sp < 0 and ep > 0):
                    a[5] += 1
                a[6] += abs(sp) / sz
                if sp > 0: a[7] += 1
                elif sp < 0: a[8] += 1
                pn = max(abs(sp), abs(ep)) * px
                if pn > a[9]: a[9] = pn
                coins[addr].add(f.get("coin", ""))
                n_ev += 1

    tmp = out_path.with_suffix(".tmp.gz")
    with gzip.open(tmp, "wt", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(COLS)
        for addr, a in acc.items():
            w.writerow([addr, day, a[0], a[1], f"{a[2]:.6f}", f"{a[3]:.6f}",
                        f"{a[4]:.2f}", a[5], f"{a[6]:.4f}", a[7], a[8],
                        f"{a[9]:.2f}", len(coins[addr])])
    tmp.rename(out_path)
    return (day, len(acc), n_ev)


def stage_a(src: Path, out_dir: Path, workers: int, days: list):
    out_dir.mkdir(parents=True, exist_ok=True)
    day_dirs = [src / d for d in days] if days else \
               sorted([p for p in src.iterdir() if p.is_dir()])
    print(f"[stageA] {len(day_dirs)} days, {workers} workers -> {out_dir}", flush=True)
    done = 0
    with ProcessPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(process_day, str(d), str(out_dir)): d.name for d in day_dirs}
        for fut in as_completed(futs):
            day, nusers, nev = fut.result()
            done += 1
            print(f"[stageA] {done}/{len(day_dirs)} {day}: {nusers} users, {nev} fills", flush=True)
    print("[stageA] complete", flush=True)


# ----------------------------- stage B -------------------------------------
def stage_b(out_dir: Path, args):
    import numpy as np, pandas as pd
    files = sorted(out_dir.glob("*.csv.gz"))
    if not files:
        sys.exit("no stage-A output found; run stage A first")
    print(f"[stageB] loading {len(files)} day files", flush=True)
    df = pd.concat((pd.read_csv(f) for f in files), ignore_index=True)
    df["net"] = df["closedpnl"] - df["fee"]
    print(f"[stageB] {len(df)} (user,day) rows, {df.addr.nunique()} users", flush=True)

    g = df.groupby("addr")
    agg = g.agg(
        n_fills=("n_fills", "sum"),
        n_taker=("n_taker", "sum"),
        closedpnl=("closedpnl", "sum"),
        fee=("fee", "sum"),
        gross=("gross", "sum"),
        flips=("flips", "sum"),
        pos_over_clip=("pos_over_clip", "sum"),
        long_fills=("long_fills", "sum"),
        short_fills=("short_fills", "sum"),
        peak_notional=("peak_notional", "max"),
        n_coins=("n_coins", "max"),
        n_days=("day", "nunique"),
    )
    agg["net_pnl"] = agg["closedpnl"] - agg["fee"]

    # per-user daily net pnl series -> consistency stats
    daily = df.groupby("addr")["net"]
    agg["mean_day"] = daily.mean()
    agg["std_day"] = daily.std().fillna(0.0)
    pos_days = df.assign(pos=(df["net"] > 0).astype(int)).groupby("addr")["pos"].sum()
    agg["pct_pos_days"] = pos_days / agg["n_days"]
    # biggest single up-day as share of total profit (fluke detector)
    max_day = daily.max()
    agg["top_day_share"] = (max_day / agg["net_pnl"]).where(agg["net_pnl"] > 0, np.nan)

    # derived features
    agg["taker_frac"] = agg["n_taker"] / agg["n_fills"]
    agg["flip_rate"] = agg["flips"] / agg["n_fills"]
    agg["mean_pos_over_clip"] = agg["pos_over_clip"] / agg["n_fills"]
    tot_side = (agg["long_fills"] + agg["short_fills"]).replace(0, np.nan)
    agg["side_balance"] = np.minimum(agg["long_fills"], agg["short_fills"]) / tot_side
    # simple t-stat on daily pnl (NW refinement later)
    agg["t_stat"] = agg["mean_day"] / (agg["std_day"] / np.sqrt(agg["n_days"]))
    agg["t_stat"] = agg["t_stat"].replace([np.inf, -np.inf], np.nan)
    agg["fills_per_day"] = agg["n_fills"] / agg["n_days"]

    full = agg.reset_index()

    # ---------- classification filters ----------
    a = args
    f = full
    active   = (f["n_fills"] >= a.min_fills) & (f["n_days"] >= a.min_days)
    profit   = (f["net_pnl"] >= a.min_pnl)
    # consistency: positive expectancy with statistical support, not a 1-day fluke
    consist  = (f["t_stat"] >= a.min_t) & (f["pct_pos_days"] >= a.min_pos_days) & \
               ((f["top_day_share"] <= a.max_top_day) | f["top_day_share"].isna())
    # directional: holds real net inventory but NOT a big-book MM. Discriminators:
    #  - focuses on a handful of coins (MM/HFT shops quote 100+ coins)
    #  - human/discretionary cadence, not 50k-200k fills/day HFT churn
    #  - takes liquidity to express a view (pure MMs are ~all maker)
    #  - holds position across several clips, but pos/clip not MM-huge (big book)
    #  - doesn't flip on every fill (MM inventory churn)
    direction = (f["n_coins"] <= a.max_coins) & \
                (f["fills_per_day"] <= a.max_fills_per_day) & \
                (f["taker_frac"] >= a.min_taker) & \
                (f["mean_pos_over_clip"] >= a.min_pos_clip) & \
                (f["mean_pos_over_clip"] <= a.max_pos_clip) & \
                (f["flip_rate"] <= a.max_flip)
    # not a static funding/basis farmer that never changes its view
    notfarmer = (f["side_balance"] >= a.min_side_bal)
    # equity band proxy (peak position notional); leverage means notional > equity,
    # so use a generous upper bound and trust API true-up later
    band     = (f["peak_notional"] >= a.min_notional) & (f["peak_notional"] <= a.max_notional)

    f = f.assign(active=active, profit=profit, consist=consist,
                 direction=direction, notfarmer=notfarmer, band=band)
    keep = f[active & profit & consist & direction & notfarmer & band].copy()

    # ---------- score & rank ----------
    # reward statistical consistency, real directionality, breadth; penalize fluke
    keep["score"] = (
        keep["t_stat"].clip(upper=15) * 1.0
        + keep["pct_pos_days"] * 5.0
        + np.log10(keep["net_pnl"].clip(lower=1)) * 1.5
        - keep["top_day_share"].fillna(0).clip(lower=0) * 3.0
    )
    keep = keep.sort_values("score", ascending=False)

    out_csv = out_dir.parent / "trader_scan_candidates.csv"
    cols = ["addr", "score", "net_pnl", "n_fills", "n_days", "fills_per_day",
            "t_stat", "pct_pos_days", "top_day_share", "taker_frac",
            "flip_rate", "mean_pos_over_clip", "side_balance", "n_coins",
            "peak_notional", "gross"]
    keep[cols].to_csv(out_csv, index=False)

    print(f"\n[stageB] universe={len(full)}  passed_all_filters={len(keep)}", flush=True)
    for name in ["active", "profit", "consist", "direction", "notfarmer", "band"]:
        print(f"   pass {name:10s}: {int(f[name].sum())}", flush=True)
    print(f"[stageB] candidates written -> {out_csv}\n", flush=True)

    topn = keep.head(a.top)
    pd.set_option("display.width", 220, "display.max_columns", 30,
                  "display.float_format", lambda x: f"{x:,.2f}")
    show = ["addr", "score", "net_pnl", "n_fills", "n_days", "t_stat",
            "pct_pos_days", "top_day_share", "taker_frac", "flip_rate",
            "mean_pos_over_clip", "side_balance", "n_coins", "peak_notional"]
    print(topn[show].to_string(index=False))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", choices=["a", "b", "ab"], default="ab")
    ap.add_argument("--src", type=Path, default=DEFAULT_SRC)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--days", nargs="*", default=None,
                    help="specific YYYYMMDD dirs (default: all)")
    # filters
    ap.add_argument("--min-fills", type=int, default=200)
    ap.add_argument("--min-days", type=int, default=20)
    ap.add_argument("--min-pnl", type=float, default=5000.0)
    ap.add_argument("--min-t", type=float, default=2.0)
    ap.add_argument("--min-pos-days", type=float, default=0.50)
    ap.add_argument("--max-top-day", type=float, default=0.50)
    ap.add_argument("--min-pos-clip", type=float, default=1.0)
    ap.add_argument("--max-pos-clip", type=float, default=200.0)
    ap.add_argument("--max-coins", type=int, default=25)
    ap.add_argument("--max-fills-per-day", type=float, default=3000.0)
    ap.add_argument("--min-taker", type=float, default=0.05)
    ap.add_argument("--max-flip", type=float, default=0.40)
    ap.add_argument("--min-side-bal", type=float, default=0.02)
    ap.add_argument("--min-notional", type=float, default=10_000.0)
    ap.add_argument("--max-notional", type=float, default=200_000_000.0)
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()

    if args.stage in ("a", "ab"):
        stage_a(args.src, args.out, args.workers, args.days)
    if args.stage in ("b", "ab"):
        stage_b(args.out, args)


if __name__ == "__main__":
    main()
