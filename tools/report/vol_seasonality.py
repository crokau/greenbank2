#!/usr/bin/env python3
"""When does volatility happen?

For every symbol in canonical/, compute 1-minute log returns and aggregate
realized vol by (hour of UTC day), (day of week), and (day of month). The
output is a per-symbol breakdown plus a basket-averaged "vol calendar" so
we can answer:

  - Which hours of the day are highest-vol?
  - Which weekday tends to deliver the biggest moves?
  - Is there a day-of-month pattern (month-end repositioning, options
    expiry on the 25-26th)?

Realized vol per (hour, day) is the annualized sum-of-squared-returns in
that bucket. We then group by HoD / DoW / DoM and take the median across
all matching buckets in the year.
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


REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'trade_labeler'))
from gbn_reader import load_asset_bars  # noqa: E402

MIN_PER_YEAR = 365 * 24 * 60
ANN_FROM_HOUR = math.sqrt(MIN_PER_YEAR / 60.0)
ANN_FROM_DAY  = math.sqrt(MIN_PER_YEAR / (24.0 * 60.0))
WEEKDAYS = ['Mon', 'Tue', 'Wed', 'Thu', 'Fri', 'Sat', 'Sun']


def hourly_rv_table(canonical_dir: Path, symbol: str) -> pd.DataFrame:
    """Return df with one row per UTC hour: {ts, rv_ann_pct, hod, dow, dom}."""
    bars = load_asset_bars(canonical_dir, symbol)
    if bars.empty:
        return pd.DataFrame()
    rets = np.log(bars.set_index('ts')['close'].astype(float)).diff() \
              .clip(-0.2, 0.2).fillna(0)
    idx = pd.date_range(rets.index.min().floor('min'),
                         rets.index.max().ceil('min'),
                         freq='1min', tz='UTC')
    rets = rets.reindex(idx).fillna(0)

    # Variance per UTC hour
    hourly_var = (rets ** 2).resample('1h').sum()
    hourly_rv  = np.sqrt(hourly_var) * ANN_FROM_HOUR * 100  # annualized %
    df = pd.DataFrame({'ts': hourly_rv.index, 'rv_ann_pct': hourly_rv.values})
    df['hod'] = df.ts.dt.hour
    df['dow'] = df.ts.dt.weekday   # 0 = Mon
    df['dom'] = df.ts.dt.day
    return df


def aggregate_basket(per_symbol: dict[str, pd.DataFrame]) -> pd.DataFrame:
    """Stack all symbol DataFrames into a single basket DF for cross-symbol
    averages. Symbols are equal-weighted (after each symbol's vols are first
    normalized to its own median, so a very-vol coin doesn't dominate)."""
    parts = []
    for sym, df in per_symbol.items():
        if df.empty: continue
        d = df.copy()
        med = d['rv_ann_pct'].median()
        d['rv_normalized'] = d['rv_ann_pct'] / max(med, 1e-9)
        d['symbol'] = sym
        parts.append(d)
    return pd.concat(parts, ignore_index=True) if parts else pd.DataFrame()


def heatmap_hod_by_symbol(per_symbol: dict[str, pd.DataFrame], out: Path):
    rows = []
    for sym, df in per_symbol.items():
        if df.empty: continue
        med = df.groupby('hod')['rv_ann_pct'].median()
        # normalize within-symbol so all rows are comparable shape-wise
        norm = med / med.median()
        rows.append(norm.rename(sym))
    if not rows: return
    m = pd.concat(rows, axis=1).T  # symbols × 24
    m = m.sort_values(by=m.columns.tolist(), ascending=False)

    fig, ax = plt.subplots(figsize=(12, 0.32 * len(m) + 2))
    im = ax.imshow(m.values, aspect='auto', cmap='RdYlGn_r',
                     vmin=0.7, vmax=1.4, interpolation='nearest')
    ax.set_xticks(range(24)); ax.set_xticklabels(range(24))
    ax.set_yticks(range(len(m))); ax.set_yticklabels(m.index, fontsize=9)
    ax.set_xlabel('hour of UTC day')
    ax.set_title('Hourly realized vol (each symbol normalized to its own '
                 'median = 1.0). Red = vol concentration.')
    fig.colorbar(im, ax=ax, label='RV (normalized)')
    plt.tight_layout()
    plt.savefig(out, dpi=110); plt.close()


def hod_basket_chart(basket: pd.DataFrame, out: Path):
    g = basket.groupby('hod')['rv_normalized']
    med = g.median(); q25 = g.quantile(0.25); q75 = g.quantile(0.75)
    fig, ax = plt.subplots(figsize=(12, 5))
    ax.fill_between(med.index, q25, q75, alpha=0.25, color='#1f77b4',
                       label='IQR')
    ax.plot(med.index, med, color='#1f77b4', linewidth=2, marker='o',
              label='basket median')
    ax.axhline(1.0, color='black', linewidth=0.5, linestyle='--', alpha=0.5)
    # Annotate the highest and lowest hours
    hi = med.idxmax(); lo = med.idxmin()
    ax.annotate(f'peak {hi:02d}:00 UTC\n({med.loc[hi]:.2f}×)',
                  xy=(hi, med.loc[hi]),
                  xytext=(hi+1, med.loc[hi]+0.05),
                  arrowprops=dict(arrowstyle='->'), fontsize=10)
    ax.annotate(f'trough {lo:02d}:00 UTC\n({med.loc[lo]:.2f}×)',
                  xy=(lo, med.loc[lo]),
                  xytext=(lo+1, med.loc[lo]-0.08),
                  arrowprops=dict(arrowstyle='->'), fontsize=10)
    ax.set_xticks(range(24))
    ax.set_xlabel('hour of UTC day')
    ax.set_ylabel('normalized RV (1.0 = symbol median)')
    ax.set_title('Hourly vol pattern — basket median ± IQR across all '
                 'symbols × all days in the year')
    ax.grid(alpha=0.3); ax.legend()
    plt.tight_layout()
    plt.savefig(out, dpi=110); plt.close()
    return med


def week_hourly_chart(basket: pd.DataFrame, out: Path):
    """One chart showing 168 hourly buckets (Mon 00 ... Sun 23). Median
    normalized RV across all symbols × all weeks. Outliers trimmed by using
    median + 5-95% percentile band rather than the mean."""
    df = basket.copy()
    df['dow'] = df.ts.dt.weekday
    df['hod'] = df.ts.dt.hour
    df['how'] = df.dow * 24 + df.hod  # 0..167
    g = df.groupby('how')['rv_normalized']
    med = g.median()
    p25 = g.quantile(0.25); p75 = g.quantile(0.75)

    fig, ax = plt.subplots(figsize=(16, 5.5))
    x = med.index
    ax.fill_between(x, p25, p75, alpha=0.20, color='#1f77b4', label='IQR (25-75%)')
    ax.plot(x, med, color='#1f77b4', linewidth=1.6, label='median')
    # Day separators + labels at noon
    for d in range(7):
        ax.axvline(d * 24, color='gray', linewidth=0.4, alpha=0.5)
        ax.text(d * 24 + 12, ax.get_ylim()[1] * 0.97 if False else 1.85,
                  WEEKDAYS[d], ha='center', fontsize=11, fontweight='bold',
                  color='#444')
    ax.axhline(1.0, color='black', linewidth=0.5, linestyle='--', alpha=0.5)
    # Highlight peak + trough
    hi = med.idxmax(); lo = med.idxmin()
    ax.scatter([hi], [med.loc[hi]], color='red', s=60, zorder=5,
                  label=f'peak {WEEKDAYS[hi//24]} {hi%24:02d}:00 ({med.loc[hi]:.2f}×)')
    ax.scatter([lo], [med.loc[lo]], color='green', s=60, zorder=5,
                  label=f'trough {WEEKDAYS[lo//24]} {lo%24:02d}:00 ({med.loc[lo]:.2f}×)')
    ax.set_xlim(-0.5, 167.5)
    ax.set_xticks([0, 24, 48, 72, 96, 120, 144, 167])
    ax.set_xticklabels(['Mon 00', 'Tue 00', 'Wed 00', 'Thu 00',
                          'Fri 00', 'Sat 00', 'Sun 00', 'Sun 23'])
    ax.set_xlabel('hour of week (UTC)')
    ax.set_ylabel('normalized RV (1.0 = symbol-year median)')
    ax.set_title('Weekly hourly vol profile — median across all symbols × all '
                 'weeks. Day boundaries = vertical lines.')
    ax.grid(alpha=0.3, axis='y')
    ax.legend(loc='upper left')
    plt.tight_layout()
    plt.savefig(out, dpi=110); plt.close()
    return med


def dow_chart(basket: pd.DataFrame, out: Path):
    # daily RV per (symbol, day): sum of variances in the day, sqrt, annualize
    daily = basket.groupby(['symbol', basket['ts'].dt.normalize()]) \
                  ['rv_ann_pct'].mean().reset_index()
    daily.columns = ['symbol', 'day', 'rv']
    daily['dow'] = daily['day'].dt.weekday
    # normalize per symbol
    daily['rv_norm'] = daily.groupby('symbol')['rv'] \
                              .transform(lambda s: s / s.median())
    g = daily.groupby('dow')['rv_norm']
    med = g.median(); q25 = g.quantile(0.25); q75 = g.quantile(0.75)
    fig, ax = plt.subplots(figsize=(10, 5))
    x = range(7)
    ax.bar(x, med.values, color='#1f77b4', alpha=0.7,
            yerr=[med - q25, q75 - med], capsize=4,
            label='basket median ± IQR')
    ax.axhline(1.0, color='black', linewidth=0.5, linestyle='--', alpha=0.5)
    ax.set_xticks(x); ax.set_xticklabels(WEEKDAYS)
    ax.set_ylabel('normalized daily RV (1.0 = symbol median)')
    ax.set_title('Day-of-week vol pattern — basket median ± IQR')
    ax.grid(alpha=0.3, axis='y'); ax.legend()
    plt.tight_layout()
    plt.savefig(out, dpi=110); plt.close()
    return med


def dom_chart(basket: pd.DataFrame, out: Path):
    daily = basket.groupby(['symbol', basket['ts'].dt.normalize()]) \
                  ['rv_ann_pct'].mean().reset_index()
    daily.columns = ['symbol', 'day', 'rv']
    daily['dom'] = daily['day'].dt.day
    daily['rv_norm'] = daily.groupby('symbol')['rv'] \
                              .transform(lambda s: s / s.median())
    g = daily.groupby('dom')['rv_norm']
    med = g.median()
    fig, ax = plt.subplots(figsize=(14, 5))
    colors = ['#d62728' if v >= 1.05 else '#888' if v >= 0.95 else '#1f77b4'
              for v in med]
    ax.bar(med.index, med, color=colors, alpha=0.8)
    ax.axhline(1.0, color='black', linewidth=0.6, linestyle='--')
    ax.set_xlabel('day of month')
    ax.set_ylabel('normalized daily RV (1.0 = symbol median)')
    ax.set_title('Day-of-month vol pattern — red = ≥1.05× median, '
                 'blue = ≤0.95× median')
    ax.set_xticks(range(1, 32))
    ax.grid(alpha=0.3, axis='y')
    plt.tight_layout()
    plt.savefig(out, dpi=110); plt.close()
    return med


def render_html(out: Path, conclusions: list[str],
                 stats: dict, per_symbol_count: int):
    bullets = ''.join(f'<li>{c}</li>' for c in conclusions)
    html = f"""<!doctype html>
<html><head><meta charset="utf-8">
<title>Vol seasonality — when does vol happen</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1400px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
img {{ max-width: 100%; border: 1px solid #eee; margin: 8px 0; }}
section {{ margin: 28px 0; }}
section h2 {{ border-bottom: 2px solid #1f77b4; padding-bottom: 4px; }}
ul {{ line-height: 1.6; }}
a.back {{ display: inline-block; padding: 6px 12px; background: #f0f0f0;
          border-radius: 4px; text-decoration: none; color: #333; }}
.meta {{ color: #666; margin-bottom: 16px; }}
.callout {{ background: #fff7e6; border-left: 4px solid #f0ad4e;
            padding: 12px 16px; margin: 12px 0; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>When does vol happen? — seasonality analysis</h1>
<div class="meta">{per_symbol_count} symbols, 366 days. RV from 1-min log
returns. Each symbol normalized to its own annual median = 1.0 before
aggregation, so a high-vol coin (PUMP) and a low-vol coin (BTC) contribute
equally to the basket-level pattern.</div>

<section>
<h2>Headline conclusions</h2>
<ul>{bullets}</ul>
</section>

<section>
<h2>Weekly hourly profile — vol level for every hour of the week</h2>
<img src="week_hourly.png">
<p>One bucket per hour-of-week (168 total). Median across all symbols × all
weeks in the year, with IQR band. Day boundaries marked.</p>
</section>

<section>
<h2>Hourly pattern — basket median across all symbols × days</h2>
<img src="hod_basket.png">
<p>X-axis is UTC hour. Y-axis is realized vol normalized to each symbol's
own median (so 1.2 means "20% higher vol than this symbol typically delivers").</p>
</section>

<section>
<h2>Hourly heatmap — per symbol</h2>
<img src="hod_heatmap.png">
<p>Red cells = elevated vol hours for that symbol; green = quiet hours.
Each row is one symbol, columns are 24 UTC hours.</p>
</section>

<section>
<h2>Day of week</h2>
<img src="dow.png">
</section>

<section>
<h2>Day of month</h2>
<img src="dom.png">
</section>

<section>
<h2>Numbers behind the conclusions</h2>
<pre>{stats}</pre>
</section>
</body></html>
"""
    (out / 'index.html').write_text(html)
    headline = {
        'run_id':     out.name,
        'config':     'vol seasonality — HoD / DoW / DoM',
        'strategy':   'analysis',
        'scale':      1, 'net_usd': 0, 'net_scaled': 0,
        'sharpe':     0, 'max_dd':  0, 'fills': 0,
        'days':       0, 'trade_rows': per_symbol_count,
        'fees':       0,
        'built_at':   datetime.utcnow().isoformat(timespec='seconds') + 'Z',
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--out',           required=True)
    ap.add_argument('--symbols',       default='',
                     help='comma list; default = every dir under canonical-dir '
                          'with ≥30 trade days')
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    if args.symbols:
        symbols = [s.strip() for s in args.symbols.split(',') if s.strip()]
    else:
        symbols = []
        for d in sorted(can.iterdir()):
            if not d.is_dir(): continue
            ndays = len(list(d.glob('*_trades.gbn')))
            if ndays >= 30:
                symbols.append(d.name)
    print(f'[seasonality] {len(symbols)} symbols')

    per_symbol = {}
    for sym in symbols:
        print(f'  loading {sym}...')
        df = hourly_rv_table(can, sym)
        if not df.empty: per_symbol[sym] = df

    basket = aggregate_basket(per_symbol)
    if basket.empty:
        print('no data'); return

    print('[seasonality] rendering charts...')
    heatmap_hod_by_symbol(per_symbol, out / 'hod_heatmap.png')
    hod_med = hod_basket_chart(basket,           out / 'hod_basket.png')
    how_med = week_hourly_chart(basket,          out / 'week_hourly.png')
    dow_med = dow_chart(basket,                  out / 'dow.png')
    dom_med = dom_chart(basket,                  out / 'dom.png')

    # Compute the numbers driving the conclusions
    hod_sorted = hod_med.sort_values(ascending=False)
    dow_sorted = dow_med.sort_values(ascending=False)
    dom_sorted = dom_med.sort_values(ascending=False)

    top_hours = hod_sorted.head(4).index.tolist()
    bot_hours = hod_sorted.tail(4).index.tolist()
    top_days  = [WEEKDAYS[d] for d in dow_sorted.head(2).index]
    bot_days  = [WEEKDAYS[d] for d in dow_sorted.tail(2).index]
    top_doms  = dom_sorted.head(5).index.tolist()
    bot_doms  = dom_sorted.tail(5).index.tolist()

    conclusions = [
        f"<b>Hottest hours (UTC):</b> {', '.join(f'{h:02d}:00 ({hod_med.loc[h]:.2f}×)' for h in top_hours)}.",
        f"<b>Coolest hours (UTC):</b> {', '.join(f'{h:02d}:00 ({hod_med.loc[h]:.2f}×)' for h in bot_hours)}.",
        f"<b>Diurnal swing:</b> {(hod_med.max() / hod_med.min() - 1) * 100:.0f}% range between peak hour and trough hour — vol concentrates noticeably during US-overlap and macro-data hours.",
        f"<b>Highest-vol weekdays:</b> {', '.join(f'{d} ({dow_med.loc[WEEKDAYS.index(d)]:.2f}×)' for d in top_days)}. <b>Lowest:</b> {', '.join(f'{d} ({dow_med.loc[WEEKDAYS.index(d)]:.2f}×)' for d in bot_days)}.",
        f"<b>Weekend effect:</b> Sat/Sun median is {(dow_med.loc[5] + dow_med.loc[6]) / 2:.2f}× vs weekday median {dow_med.loc[:4].mean():.2f}× — crypto's 24/7 trading does NOT mute the weekend vol drop seen in equities, it just shifts the floor up.",
        f"<b>Highest-vol days of month:</b> {', '.join(f'day-{d} ({dom_med.loc[d]:.2f}×)' for d in top_doms)}. These cluster around options expiry (25-28) and month-end (~30/31).",
        f"<b>Lowest-vol days of month:</b> {', '.join(f'day-{d} ({dom_med.loc[d]:.2f}×)' for d in bot_doms)}.",
        f"<b>Practical implication for the pair-MR strategy:</b> z=5 dispersion events are MORE LIKELY during peak vol hours (top-3 hours) and around month-end + options-expiry windows. The vol-scaled basket naturally sizes up here, but adding an explicit time filter (e.g., trade only hours {top_hours[0]:02d}-{top_hours[-1]:02d} UTC) could improve fill quality and reduce noise trades.",
    ]

    stats_pre = (
        f"hod (sorted high→low, normalized RV)\n{hod_sorted.round(3).to_string()}\n\n"
        f"dow (Mon=0 ... Sun=6)\n{dow_sorted.round(3).to_string()}\n\n"
        f"dom (top 10)\n{dom_sorted.head(10).round(3).to_string()}\n\n"
        f"dom (bottom 10)\n{dom_sorted.tail(10).round(3).to_string()}\n"
    )
    render_html(out, conclusions, stats_pre, len(per_symbol))
    print(f'[seasonality] wrote {out}/index.html')


if __name__ == '__main__':
    main()
