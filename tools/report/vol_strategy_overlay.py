#!/usr/bin/env python3
"""Overlay one symbol's daily realized vol with a strategy's per-trade
PnL, cumulative PnL, and entry markers. Useful for spotting whether the
strategy is firing during the right vol regimes.

Usage:
    python3 vol_strategy_overlay.py \
        --symbol ZECUSDT \
        --canonical-dir data/canonical \
        --trades results/serious_DASH_ZEC.csv \
        --out runs/vol_overlay_DASH_ZEC \
        --label "DASH_ZEC strat"
"""
from __future__ import annotations
import argparse
import json
import math
import sys
from datetime import datetime
from pathlib import Path

import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import matplotlib.dates as mdates


REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'trade_labeler'))
from gbn_reader import load_asset_bars  # noqa: E402


MIN_PER_YEAR = 365 * 24 * 60


def daily_rv(canonical_dir: Path, symbol: str) -> pd.Series:
    bars = load_asset_bars(canonical_dir, symbol)
    if bars.empty:
        return pd.Series(dtype=float)
    rets = np.log(bars.set_index('ts')['close'].astype(float)).diff()\
              .clip(-0.2, 0.2).fillna(0)
    full_idx = pd.date_range(rets.index.min().floor('min'),
                              rets.index.max().ceil('min'),
                              freq='1min', tz='UTC')
    rets = rets.reindex(full_idx).fillna(0)
    rv = rets.rolling(60 * 24, min_periods=12 * 60).std() \
              * math.sqrt(MIN_PER_YEAR)
    return rv.resample('1D').mean().dropna()


def load_trades_pnl(csv_path: Path, scale: int):
    df = pd.read_csv(csv_path)
    df['ts'] = pd.to_datetime(df['exit_ts_ns'], unit='ns', utc=True)
    a = df['direction'] * (df['exit_px_a_ticks'] - df['entry_px_a_ticks']) \
        * df['tick_size_a'] * df['qty_a_lots'] * df['lot_size_a']
    b = -df['direction'] * (df['exit_px_b_ticks'] - df['entry_px_b_ticks']) \
        * df['tick_size_b'] * df['qty_b_lots'] * df['lot_size_b']
    df['net'] = a + b - df.fee_a_usd - df.fee_b_usd
    df['net_sc'] = df.net * scale
    df['cum'] = df['net_sc'].cumsum()
    df['win'] = df.net > 0
    return df


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--symbol', required=True,
                     help='canonical symbol whose vol to plot (e.g. ZECUSDT)')
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--trades', required=True, help='per-trade CSV')
    ap.add_argument('--out', required=True)
    ap.add_argument('--label', default='strategy')
    ap.add_argument('--scale', type=int, default=20)
    args = ap.parse_args()

    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    print(f'[overlay] computing daily RV for {args.symbol}...')
    rv = daily_rv(Path(args.canonical_dir), args.symbol)
    print(f'[overlay] loaded {len(rv)} daily RV points')

    print(f'[overlay] loading trades from {args.trades}...')
    trades = load_trades_pnl(Path(args.trades), args.scale)
    print(f'[overlay] {len(trades)} trades, NET ${trades.net_sc.sum():+.2f}')

    # Main chart: dual axis
    fig, ax_rv = plt.subplots(figsize=(14, 6))
    ax_rv.plot(rv.index, rv.values * 100, color='#888', linewidth=1.0,
                  alpha=0.7, label=f'{args.symbol} daily RV')
    ax_rv.fill_between(rv.index, rv.values * 100, 0,
                          color='#ccc', alpha=0.25)
    ax_rv.set_ylabel(f'{args.symbol} annualized daily RV (%)',
                       color='#444')
    ax_rv.set_ylim(0, max(120, float(rv.quantile(0.97) * 100) * 1.1))
    ax_rv.grid(alpha=0.3)
    ax_rv.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
    ax_rv.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))

    ax_pnl = ax_rv.twinx()
    if not trades.empty:
        ax_pnl.plot(trades.ts, trades.cum, color='#1f77b4',
                       linewidth=1.8,
                       label=f'cum NET @ {args.scale}×')
        wins   = trades[trades.win]
        losses = trades[~trades.win]
        ax_pnl.scatter(wins.ts,   wins.cum,   color='#2ca02c', s=15,
                          alpha=0.9, zorder=5, label='winner')
        ax_pnl.scatter(losses.ts, losses.cum, color='#d62728', s=15,
                          alpha=0.9, zorder=5, label='loser')
        ax_pnl.axhline(0, color='#1f77b4', linewidth=0.6, alpha=0.5)
        ax_pnl.set_ylabel(f'{args.label} cumulative NET ($)',
                            color='#1f77b4')

    fig.autofmt_xdate()
    lines, labels = ax_rv.get_legend_handles_labels()
    lines2, labels2 = ax_pnl.get_legend_handles_labels()
    ax_pnl.legend(lines + lines2, labels + labels2, loc='upper left')
    plt.title(f'{args.symbol} daily RV vs {args.label} '
              f'(NET ${trades.net_sc.sum():+.0f}, '
              f'{len(trades)} trades, {trades.win.sum()} wins)')
    plt.tight_layout()
    plt.savefig(out / 'overlay.png', dpi=120)
    plt.close()

    # Per-trade scatter: vol-at-entry vs trade PnL
    if not trades.empty and not rv.empty:
        rv_at_entry = rv.reindex(trades.ts.dt.tz_convert('UTC').dt.normalize(),
                                  method='ffill')
        trades_x = trades.copy()
        trades_x['rv_pct'] = rv_at_entry.values * 100
        fig, ax = plt.subplots(figsize=(10, 5))
        ax.scatter(trades_x.rv_pct[trades_x.win],
                     trades_x.net_sc[trades_x.win],
                     color='#2ca02c', s=20, alpha=0.7, label='winners')
        ax.scatter(trades_x.rv_pct[~trades_x.win],
                     trades_x.net_sc[~trades_x.win],
                     color='#d62728', s=20, alpha=0.7, label='losers')
        ax.axhline(0, color='black', linewidth=0.5)
        ax.set_xlabel(f'{args.symbol} daily RV at entry (%)')
        ax.set_ylabel(f'per-trade NET ($ @ {args.scale}×)')
        ax.set_title(f'Per-trade PnL vs entry-day {args.symbol} vol')
        ax.grid(alpha=0.3)
        ax.legend()
        plt.tight_layout()
        plt.savefig(out / 'pnl_vs_vol.png', dpi=120)
        plt.close()

        # Vol-bucketed table
        bins = [0, 40, 60, 80, 100, 150, 250, 500]
        trades_x['vol_bin'] = pd.cut(trades_x['rv_pct'], bins=bins)
        g = trades_x.groupby('vol_bin', observed=True).agg(
            n=('net_sc', 'count'),
            winrate=('win', 'mean'),
            avg_net=('net_sc', 'mean'),
            total_net=('net_sc', 'sum'),
        ).round(2)
        g.index = g.index.astype(str)
        g.to_csv(out / 'pnl_by_vol_bucket.csv')
        bucket_html = '<table><thead><tr>' \
            '<th>RV bucket</th><th>n</th><th>winrate</th>' \
            '<th>avg net</th><th>total net</th></tr></thead><tbody>' + \
            ''.join(
                f'<tr><td>{b}</td><td>{int(g.loc[b,"n"])}</td>'
                f'<td>{g.loc[b,"winrate"]*100:.0f}%</td>'
                f'<td class="{"pos" if g.loc[b,"avg_net"]>=0 else "neg"}">'
                f'${g.loc[b,"avg_net"]:+,.2f}</td>'
                f'<td class="{"pos" if g.loc[b,"total_net"]>=0 else "neg"}">'
                f'${g.loc[b,"total_net"]:+,.2f}</td></tr>'
                for b in g.index) + '</tbody></table>'
    else:
        bucket_html = '<p>(no trades)</p>'

    html = f"""<!doctype html>
<html><head><meta charset="utf-8">
<title>{args.symbol} RV vs {args.label}</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1400px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
img {{ max-width: 100%; border: 1px solid #eee; margin: 8px 0; }}
table {{ border-collapse: collapse; width: 60%; font-size: 13px; }}
th, td {{ border: 1px solid #e0e0e0; padding: 6px 10px; text-align: right;
        font-feature-settings: 'tnum'; }}
th:first-child, td:first-child {{ text-align: left; }}
th {{ background: #f0f0f0; }}
.pos {{ color: #2ca02c; }}
.neg {{ color: #d62728; }}
a.back {{ display: inline-block; padding: 6px 12px; background: #f0f0f0;
          border-radius: 4px; text-decoration: none; color: #333; }}
section {{ margin: 28px 0; }}
section h2 {{ border-bottom: 2px solid #1f77b4; padding-bottom: 4px; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>{args.symbol} daily RV vs {args.label}</h1>
<section>
<h2>Overlay</h2>
<p>Gray line = {args.symbol} daily realized vol (annualized, left axis).
Blue line = {args.label} cumulative NET PnL (right axis). Dots = trade exits
(green winner, red loser).</p>
<img src="overlay.png">
</section>

<section>
<h2>Per-trade PnL vs entry-day vol</h2>
<img src="pnl_vs_vol.png">
</section>

<section>
<h2>PnL by vol bucket at entry</h2>
{bucket_html}
</section>
</body></html>
"""
    (out / 'index.html').write_text(html)

    headline = {
        'run_id':     out.name,
        'config':     f'{args.symbol} RV overlay × {args.label}',
        'strategy':   'analysis',
        'scale':      args.scale,
        'net_usd':    float(trades.net.sum()),
        'net_scaled': float(trades.net_sc.sum()),
        'sharpe':     0,
        'max_dd':     0,
        'fills':      len(trades) * 2,
        'days':       int(len(rv)),
        'trade_rows': len(trades),
        'fees':       float(trades.fee_a_usd.sum() + trades.fee_b_usd.sum()),
        'built_at':   datetime.utcnow().isoformat(timespec='seconds') + 'Z',
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))
    print(f'[overlay] wrote {out}/index.html')


if __name__ == '__main__':
    main()
