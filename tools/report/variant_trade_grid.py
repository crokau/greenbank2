#!/usr/bin/env python3
"""For each variant, pick 6 random trades + render a grid showing
intra-trade prices of both legs and the qty/notional info.

Usage:
    python3 variant_trade_grid.py \\
        --variant aws66_leaned --canonical-dir data/canonical \\
        --out runs/grid_aws66_leaned/

Outputs a single 6-panel PNG per variant.
"""
from __future__ import annotations
import argparse, struct, math, sys, glob, random
from pathlib import Path
from datetime import datetime
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

REPO_ROOT = Path(__file__).resolve().parents[2]

GBN_HEADER = 128
BOOK_REC   = struct.Struct('<qqqqBB6s')
TRADE_REC  = struct.Struct('<qqqqQB7s')

# Tick sizes (per_symbol) — used to display USD prices from ticks
TICKS = {
    'PUMPUSDT':1e-6, 'VETUSDT':1e-6, 'XRPUSDT':1e-4, 'SANDUSDT':1e-5,
    'XLMUSDT':1e-5, 'SUIUSDT':1e-4, 'AVAXUSDT':1e-3, '1000BONKUSDT':1e-7,
    '1000PEPEUSDT':1e-7, '1000FLOKIUSDT':1e-6, '1000SHIBUSDT':1e-6,
    'BTCUSDT':0.1,  'LDOUSDT':1e-4, 'LTCUSDT':1e-2, 'DASHUSDT':1e-2,
    'ZECUSDT':1e-2, 'PENGUUSDT':1e-4, 'VIRTUALUSDT':1e-4, 'ADAUSDT':1e-4,
}

# Pair → (symA, symB)
PAIR_MAP_DEFAULT = {
    # Will be auto-derived from CSV columns; this is fallback labels only.
}


def read_synthbook_day(canonical_dir: Path, sym: str, day_str: str):
    """Returns numpy (ts_ns, mid_price). Empty if not present."""
    f = canonical_dir / sym / f'{day_str}_synthbook_avg_s2.gbn'
    if not f.exists():
        # try other suffixes
        for cand in [f'{day_str}_synthbook_avg.gbn',
                     f'{day_str}_synthbook_s2.gbn']:
            f2 = canonical_dir / sym / cand
            if f2.exists(): f = f2; break
        else:
            return None, None
    data = f.read_bytes()
    body = data[GBN_HEADER:]
    n = len(body) // BOOK_REC.size
    if n == 0: return None, None
    tick = TICKS.get(sym, 1.0)
    ts_arr = np.empty(n, dtype='int64')
    mid    = np.full(n, np.nan)
    cur_bid = None; cur_ask = None
    for i in range(n):
        rec = BOOK_REC.unpack_from(body, i * BOOK_REC.size)
        _exch_ts, recv_ts, price_ticks, qty, side, _, _ = rec
        if side == 0:
            cur_bid = price_ticks * tick if qty > 0 else (None if qty == 0 and (cur_bid is not None and abs(cur_bid - price_ticks*tick) < tick*0.5) else cur_bid)
        else:
            cur_ask = price_ticks * tick if qty > 0 else (None if qty == 0 and (cur_ask is not None and abs(cur_ask - price_ticks*tick) < tick*0.5) else cur_ask)
        ts_arr[i] = recv_ts
        if cur_bid is not None and cur_ask is not None:
            mid[i] = (cur_bid + cur_ask) / 2.0
    valid = ~np.isnan(mid)
    return ts_arr[valid], mid[valid]


def slice_window(ts_arr, mid_arr, t_start, t_end):
    if ts_arr is None: return None, None
    i0 = np.searchsorted(ts_arr, t_start, side='left')
    i1 = np.searchsorted(ts_arr, t_end, side='right')
    return ts_arr[i0:i1], mid_arr[i0:i1]


def load_trades_for_variant(results_dir: Path, variant_pattern: str):
    """Load all per-trade CSVs matching the pattern, return concatenated df.
       File naming: results/aws66_leaned_<PAIR>.csv or results/fullstack_<PAIR>.csv.
    """
    csvs = sorted(glob.glob(str(results_dir / f'{variant_pattern}*.csv')))
    frames = []
    for c in csvs:
        try:
            df = pd.read_csv(c)
        except Exception:
            continue
        if df.empty: continue
        # extract pair from filename
        base = Path(c).stem
        # strip prefix
        pair = base.replace(variant_pattern, '').lstrip('_').replace('_csv','')
        df['pair'] = pair
        df['source_csv'] = c
        frames.append(df)
    if not frames: return pd.DataFrame()
    return pd.concat(frames, ignore_index=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--variant', required=True,
                     help='trade CSV prefix in results/, e.g. aws66_leaned, aws66_orig, fullstack')
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--results-root',  default='results')
    ap.add_argument('--out',           required=True)
    ap.add_argument('--n',             type=int, default=6,
                     help='number of trades to sample')
    ap.add_argument('--seed',          type=int, default=42)
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    res = Path(args.results_root)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)
    rng = random.Random(args.seed)

    print(f'loading trades for variant prefix: {args.variant}')
    df = load_trades_for_variant(res, args.variant)
    print(f'  total trades: {len(df)}')
    if df.empty:
        print('NO TRADES — cannot render grid'); return

    # Sample N random trades
    if len(df) < args.n:
        sample = df.copy()
    else:
        sample = df.sample(n=args.n, random_state=args.seed).reset_index(drop=True)
    print(f'  sampled {len(sample)} trades')

    # Resolve symA/symB for each — pair_label is e.g. "DASH_ZEC"
    # We need the full asset names with USDT suffix.
    def resolve(pair_label):
        # try simple split; both pieces lack USDT
        parts = pair_label.split('_')
        if len(parts) != 2: return None, None
        a, b = parts
        # add USDT
        sa = a + 'USDT' if not a.endswith('USDT') else a
        sb = b + 'USDT' if not b.endswith('USDT') else b
        # 1000BONK case already includes 1000 prefix
        return sa, sb

    # Layout: 2 columns × 3 rows = 6 panels
    rows = (args.n + 1) // 2
    fig, axes = plt.subplots(rows, 2, figsize=(15, 4 * rows))
    if rows == 1: axes = axes.reshape(1, -1)

    pad_ns = 5 * 60 * 10**9   # 5 min before/after
    for i, row in sample.iterrows():
        ax = axes[i // 2, i % 2]
        pair = str(row.get('pair_label', row.get('pair', '?')))
        symA, symB = resolve(pair)
        et = int(row['entry_ts_ns']); xt = int(row['exit_ts_ns'])
        net = row.get('net', None)
        if net is None:
            # try to compute
            a_pnl = row.direction*(row.exit_px_a_ticks-row.entry_px_a_ticks)*row.tick_size_a*row.qty_a_lots*row.lot_size_a
            b_pnl = -row.direction*(row.exit_px_b_ticks-row.entry_px_b_ticks)*row.tick_size_b*row.qty_b_lots*row.lot_size_b
            fees = row.get('fee_a_usd', 0) + row.get('fee_b_usd', 0)
            net = a_pnl + b_pnl - fees

        day_str = pd.to_datetime(et, unit='ns', utc=True).strftime('%Y-%m-%d')
        # load synthbook windows for both legs
        tsA, midA = read_synthbook_day(can, symA, day_str)
        tsB, midB = read_synthbook_day(can, symB, day_str)
        tsA, midA = slice_window(tsA, midA, et - pad_ns, xt + pad_ns)
        tsB, midB = slice_window(tsB, midB, et - pad_ns, xt + pad_ns)

        # Plot — twin axis for two assets
        ax2 = ax.twinx()
        if tsA is not None and len(tsA) > 5:
            dtA = pd.to_datetime(tsA, unit='ns', utc=True)
            ax.plot(dtA, midA, color='C0', linewidth=1.0, label=f'A: {symA}')
        if tsB is not None and len(tsB) > 5:
            dtB = pd.to_datetime(tsB, unit='ns', utc=True)
            ax2.plot(dtB, midB, color='C1', linewidth=1.0, label=f'B: {symB}')

        # Entry / exit fill prices
        ent_dt = pd.to_datetime(et, unit='ns', utc=True)
        exi_dt = pd.to_datetime(xt, unit='ns', utc=True)
        entA_px = row.entry_px_a_ticks * row.tick_size_a
        exiA_px = row.exit_px_a_ticks  * row.tick_size_a
        entB_px = row.entry_px_b_ticks * row.tick_size_b
        exiB_px = row.exit_px_b_ticks  * row.tick_size_b
        ax.plot([ent_dt], [entA_px], 'v', color='green', markersize=10,
                markeredgecolor='black', label=f'A entry @ ${entA_px:.6g}')
        ax.plot([exi_dt], [exiA_px], '^', color='red', markersize=10,
                markeredgecolor='black', label=f'A exit @ ${exiA_px:.6g}')
        ax2.plot([ent_dt], [entB_px], 'v', color='lime', markersize=10,
                  markeredgecolor='black', label=f'B entry @ ${entB_px:.6g}')
        ax2.plot([exi_dt], [exiB_px], '^', color='salmon', markersize=10,
                  markeredgecolor='black', label=f'B exit @ ${exiB_px:.6g}')

        ax.axvline(ent_dt, color='green', linestyle='--', alpha=0.5)
        ax.axvline(exi_dt, color='red',   linestyle='--', alpha=0.5)

        # Title with all the trade meta
        qtyA = row.qty_a_lots * row.lot_size_a
        qtyB = row.qty_b_lots * row.lot_size_b
        notA = qtyA * entA_px
        notB = qtyB * entB_px
        dir_label = 'LONG A / SHORT B' if row.direction > 0 else 'SHORT A / LONG B'
        color = 'green' if net > 0 else 'red'
        title = (f"{pair}  {ent_dt.strftime('%Y-%m-%d %H:%M')}  z={row.entry_z:+.2f}\n"
                  f"{dir_label}  |  qtyA={qtyA:.4g} (${notA:.2f})  qtyB={qtyB:.4g} (${notB:.2f})\n"
                  f"NET = ${net:+.3f}  hold={(xt-et)/1e9/60:.1f}m")
        ax.set_title(title, fontsize=9, color=color, pad=4)
        ax.set_ylabel(f'A price ({symA})', color='C0', fontsize=8)
        ax2.set_ylabel(f'B price ({symB})', color='C1', fontsize=8)
        ax.tick_params(axis='y', labelcolor='C0', labelsize=7)
        ax2.tick_params(axis='y', labelcolor='C1', labelsize=7)
        ax.tick_params(axis='x', labelsize=7, rotation=20)
        ax.grid(alpha=0.2)

    # Hide unused axes
    for j in range(len(sample), rows * 2):
        axes[j // 2, j % 2].axis('off')

    fig.suptitle(f'Variant: {args.variant}  —  {len(sample)} random trades '
                 f'(of {len(df)} total)',
                 fontsize=12, y=1.00)
    plt.tight_layout()
    out_file = out / f'{args.variant}_random_trades.png'
    plt.savefig(out_file, dpi=110, bbox_inches='tight')
    plt.close()
    print(f'wrote {out_file}')

    # Also dump the sample's metadata as CSV for reference
    sample_cols = ['pair_label','entry_ts_ns','exit_ts_ns','direction','entry_z',
                    'entry_px_a_ticks','exit_px_a_ticks','qty_a_lots','tick_size_a',
                    'entry_px_b_ticks','exit_px_b_ticks','qty_b_lots','tick_size_b',
                    'fee_a_usd','fee_b_usd']
    avail = [c for c in sample_cols if c in sample.columns]
    sample[avail].to_csv(out / f'{args.variant}_random_trades.csv', index=False)


if __name__ == '__main__':
    main()
