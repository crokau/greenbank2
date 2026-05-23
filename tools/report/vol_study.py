#!/usr/bin/env python3
"""Realized & implied-from-realized vol study across the traded universe.

For every symbol we have canonical trade data for, compute:

  - RV (backward): rolling std of 1-min log returns over the window ending
    at t, annualized. This is "what vol the market just delivered".
  - "IV from our data" (forward): rolling std of 1-min log returns over the
    window STARTING at t. Same computation, just shifted forward. This is
    "the vol the market actually delivered next" — a model-free IV proxy
    since we don't have options on these names.

Outputs are written to <out_dir>/ as an HTML bundle:

  - vol_<symbol>_hourly.png  : per-symbol 1-hour resolution, RV + IV-proxy
  - vol_<symbol>_daily.png   : per-symbol 24-hour resolution
  - vol_combined_hourly.png  : every symbol overlaid (RV only)
  - vol_combined_daily.png   : every symbol overlaid (RV only)
  - index.html                : page tying it all together

Usage:
    python3 vol_study.py --canonical-dir data/canonical --out runs/vol_study \
                          [--symbols BTCUSDT,DASHUSDT,...] \
                          [--start 2025-05-15 --end 2026-05-15]
"""
from __future__ import annotations
import argparse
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


MIN_PER_YEAR = 365 * 24 * 60  # 525,600


def realized_vol(returns: pd.Series, window_min: int) -> tuple[pd.Series,
                                                                pd.Series]:
    """Return (backward RV, forward 'IV' proxy), both annualized."""
    ann = math.sqrt(MIN_PER_YEAR / 1.0)  # per-minute std → annualized
    back = returns.rolling(window=window_min, min_periods=window_min // 2)\
                  .std() * ann
    # forward at t = backward at t+W
    fwd = back.shift(-window_min)
    return back, fwd


def plot_per_symbol(symbol: str,
                     bars: pd.DataFrame,
                     out_dir: Path) -> dict:
    """Plot hourly + daily vol panels for one symbol. Return stats dict."""
    df = bars.set_index('ts').sort_index()
    # log returns of close-to-close, capped to remove obvious gaps
    df['ret'] = np.log(df['close'].astype(float)).diff()
    df['ret'] = df['ret'].clip(-0.2, 0.2)  # cap pathological print errors
    # Ensure regular 1-min grid (fill missing minutes with 0 return)
    full_idx = pd.date_range(df.index.min().floor('min'),
                              df.index.max().ceil('min'),
                              freq='1min', tz='UTC')
    rets = df['ret'].reindex(full_idx).fillna(0.0)

    stats = {'symbol': symbol, 'n_minutes': int(len(rets))}
    for label, window in [('hourly', 60), ('daily', 60 * 24)]:
        back, fwd = realized_vol(rets, window)

        # Downsample to the chart's natural grain to keep PNGs small.
        rule = '1h' if label == 'hourly' else '1D'
        b = back.resample(rule).mean().dropna()
        f = fwd.resample(rule).mean().dropna()

        fig, ax = plt.subplots(figsize=(12, 4))
        if b.empty:
            ax.text(0.5, 0.5, 'no returns', ha='center', va='center')
        else:
            ax.plot(b.index, b.values * 100, color='#1f77b4',
                     linewidth=1.2, label=f'RV (backward, {window}m)')
            if not f.empty:
                ax.plot(f.index, f.values * 100, color='#d62728',
                         linewidth=1.0, alpha=0.7,
                         label=f'IV-proxy (forward, {window}m)')
            ax.set_ylabel('annualized vol (%)')
            ax.set_xlabel('date (UTC)')
            ax.set_title(f'{symbol} — {label} resolution '
                         f'(median RV {b.median()*100:.0f}%, '
                         f'p95 {b.quantile(0.95)*100:.0f}%)')
            ax.grid(alpha=0.3)
            ax.legend(loc='upper right')
            ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
            ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
            fig.autofmt_xdate()
        plt.tight_layout()
        plt.savefig(out_dir / f'vol_{symbol}_{label}.png', dpi=110)
        plt.close()

        stats[f'{label}_rv_median_pct']      = float(b.median() * 100) if not b.empty else None
        stats[f'{label}_rv_p95_pct']         = float(b.quantile(0.95) * 100) if not b.empty else None
        stats[f'{label}_iv_median_pct']      = float(f.median() * 100) if not f.empty else None
        stats[f'{label}_iv_minus_rv_median'] = (
            float((f - b).median() * 100) if not f.empty and not b.empty else None)
    return stats


def plot_combined(per_symbol_rvs: dict, label: str, out: Path):
    """Overlay all symbols' backward RV at the given resolution."""
    fig, ax = plt.subplots(figsize=(14, 6))
    cmap = plt.get_cmap('tab20')
    if not per_symbol_rvs:
        ax.text(0.5, 0.5, 'no data', ha='center', va='center')
    else:
        for i, (sym, s) in enumerate(sorted(per_symbol_rvs.items())):
            ax.plot(s.index, s.values * 100, linewidth=0.9,
                     color=cmap(i % 20), label=sym, alpha=0.85)
        ax.set_ylabel('annualized RV (%)')
        ax.set_title(f'Realized vol — combined ({label} resolution, '
                     f'{len(per_symbol_rvs)} symbols)')
        ax.grid(alpha=0.3)
        ax.legend(loc='upper left', ncol=3, fontsize=8)
        ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
        ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
        fig.autofmt_xdate()
    plt.tight_layout()
    plt.savefig(out, dpi=110)
    plt.close()


def render_html(stats: list[dict], out_dir: Path, started_at: str):
    rows = ''.join(
        f'<tr><td>{s["symbol"]}</td>'
        f'<td>{s["n_minutes"]:,}</td>'
        f'<td>{s.get("hourly_rv_median_pct", 0):.0f}%</td>'
        f'<td>{s.get("hourly_rv_p95_pct", 0):.0f}%</td>'
        f'<td>{s.get("daily_rv_median_pct", 0):.0f}%</td>'
        f'<td>{s.get("daily_rv_p95_pct", 0):.0f}%</td>'
        f'<td><a href="vol_{s["symbol"]}_hourly.png">hourly</a> · '
        f'<a href="vol_{s["symbol"]}_daily.png">daily</a></td></tr>'
        for s in stats)

    html = f"""<!doctype html>
<html><head><meta charset="utf-8">
<title>Vol study — RV & IV-from-our-data</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1400px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
img {{ max-width: 100%; border: 1px solid #eee; margin: 8px 0; }}
table {{ border-collapse: collapse; width: 100%; font-size: 13px; }}
th, td {{ border: 1px solid #e0e0e0; padding: 6px 10px; text-align: right;
        font-feature-settings: 'tnum'; }}
th:first-child, td:first-child {{ text-align: left; }}
th {{ background: #f0f0f0; }}
.meta {{ color: #666; margin-bottom: 16px; }}
section {{ margin: 28px 0; }}
section h2 {{ border-bottom: 2px solid #1f77b4; padding-bottom: 4px; }}
a.back {{ display: inline-block; padding: 6px 12px; background: #f0f0f0;
          border-radius: 4px; text-decoration: none; color: #333; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>Volatility study</h1>
<div class="meta">started {started_at} · {len(stats)} symbols ·
Realized vol from 1-min log returns. "IV-from-our-data" = same window shifted
forward (model-free proxy since these names have no options).</div>

<section>
<h2>Combined — all symbols overlaid</h2>
<img src="vol_combined_hourly.png">
<img src="vol_combined_daily.png">
</section>

<section>
<h2>Per-symbol stats</h2>
<table><thead><tr>
<th>symbol</th><th>1-min bars</th>
<th>hourly RV median</th><th>hourly RV p95</th>
<th>daily RV median</th><th>daily RV p95</th>
<th>charts</th></tr></thead>
<tbody>{rows}</tbody></table>
</section>

<section>
<h2>Per-symbol charts</h2>
""" + ''.join(
        f'<h3>{s["symbol"]}</h3>'
        f'<img src="vol_{s["symbol"]}_hourly.png">'
        f'<img src="vol_{s["symbol"]}_daily.png">'
        for s in stats) + """
</section>
</body></html>
"""
    (out_dir / 'index.html').write_text(html)

    # Headline so the top-level index can list it
    headline = {
        'run_id':     out_dir.name,
        'config':     'vol study — RV + forward-RV',
        'strategy':   'analysis',
        'scale':      1,
        'net_usd':    0,
        'net_scaled': 0,
        'sharpe':     0,
        'max_dd':     0,
        'fills':      0,
        'days':       len(stats),
        'trade_rows': sum(s.get('n_minutes', 0) for s in stats),
        'fees':       0,
        'built_at':   started_at,
    }
    import json
    (out_dir / 'headline.json').write_text(json.dumps(headline, indent=2))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--symbols', default='',
                     help='comma list; default = every dir under canonical-dir')
    ap.add_argument('--start', default=None, help='YYYY-MM-DD inclusive')
    ap.add_argument('--end',   default=None, help='YYYY-MM-DD exclusive')
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    if args.symbols:
        symbols = [s.strip() for s in args.symbols.split(',') if s.strip()]
    else:
        symbols = sorted(p.name for p in can.iterdir()
                          if p.is_dir() and any(p.glob('*_trades.gbn')))
    print(f'[vol_study] {len(symbols)} symbols: {", ".join(symbols)}')

    started = datetime.utcnow().isoformat(timespec='seconds') + 'Z'

    per_symbol_back_hourly = {}
    per_symbol_back_daily  = {}
    stats = []

    for sym in symbols:
        print(f'[vol_study] loading {sym}...')
        bars = load_asset_bars(can, sym)
        if bars.empty:
            print(f'[vol_study]   {sym}: no data')
            continue
        if args.start:
            bars = bars[bars.ts >= pd.Timestamp(args.start, tz='UTC')]
        if args.end:
            bars = bars[bars.ts <  pd.Timestamp(args.end,   tz='UTC')]
        if bars.empty:
            print(f'[vol_study]   {sym}: empty after filter')
            continue
        s = plot_per_symbol(sym, bars, out)
        stats.append(s)

        # cache backward RV for combined chart
        rets = np.log(bars.set_index('ts')['close'].astype(float)).diff()\
                  .clip(-0.2, 0.2).fillna(0)
        full_idx = pd.date_range(rets.index.min().floor('min'),
                                  rets.index.max().ceil('min'),
                                  freq='1min', tz='UTC')
        rets = rets.reindex(full_idx).fillna(0)
        back_h, _ = realized_vol(rets, 60)
        back_d, _ = realized_vol(rets, 60 * 24)
        per_symbol_back_hourly[sym] = back_h.resample('1h').mean().dropna()
        per_symbol_back_daily [sym] = back_d.resample('1D').mean().dropna()

    plot_combined(per_symbol_back_hourly, 'hourly', out / 'vol_combined_hourly.png')
    plot_combined(per_symbol_back_daily,  'daily',  out / 'vol_combined_daily.png')

    render_html(stats, out, started)
    print(f'[vol_study] wrote {out}/index.html')


if __name__ == '__main__':
    main()
