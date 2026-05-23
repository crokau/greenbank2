#!/usr/bin/env python3
"""Build a self-contained HTML report bundle for a single backtest run.

Usage:
    python3 build_run.py --config configs/sim_serious_DASH_ZEC.json \
                         --summary data/results/sim/<timestamp>_<name>.summary.json \
                         --trades  results/serious_DASH_ZEC.csv \
                         --out     runs/<run_id>/

After this writes the bundle, run `build_index.py` to refresh the top-level
listing.
"""
from __future__ import annotations
import argparse
import json
import math
import shutil
from datetime import datetime
from pathlib import Path

import pandas as pd
import numpy as np
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import matplotlib.dates as mdates

SCALE_DEFAULT = 20  # $2k/leg notional sizing for headline numbers


def load_trades(path: Path) -> pd.DataFrame:
    df = pd.read_csv(path)
    df['ts'] = pd.to_datetime(df['exit_ts_ns'], unit='ns', utc=True)
    df['ts_entry'] = pd.to_datetime(df['entry_ts_ns'], unit='ns', utc=True)
    df['pxA_e'] = df.entry_px_a_ticks * df.tick_size_a
    df['pxA_x'] = df.exit_px_a_ticks * df.tick_size_a
    df['pxB_e'] = df.entry_px_b_ticks * df.tick_size_b
    df['pxB_x'] = df.exit_px_b_ticks * df.tick_size_b
    df['retA'] = df.pxA_x / df.pxA_e - 1
    df['retB'] = df.pxB_x / df.pxB_e - 1
    a = df['direction'] * (df['exit_px_a_ticks'] - df['entry_px_a_ticks']) \
        * df['tick_size_a'] * df['qty_a_lots'] * df['lot_size_a']
    b = -df['direction'] * (df['exit_px_b_ticks'] - df['entry_px_b_ticks']) \
        * df['tick_size_b'] * df['qty_b_lots'] * df['lot_size_b']
    df['gross']      = a + b
    df['fees']       = df['fee_a_usd'] + df['fee_b_usd']
    df['net']        = df['gross'] - df['fees']
    df['notional_a'] = df.entry_px_a_ticks * df.tick_size_a \
                       * df.qty_a_lots * df.lot_size_a
    df['bps']        = df.net / df.notional_a * 1e4
    df['hold_min']   = (df.exit_ts_ns - df.entry_ts_ns) / 1e9 / 60
    df['win']        = df.net > 0
    df['abs_z']      = df.entry_z.abs()
    df = df[(df.retA.abs() <= 0.05) & (df.retB.abs() <= 0.05)]
    df = df.drop_duplicates(subset=['entry_ts_ns'], keep='last') \
           .reset_index(drop=True)
    return df


def weekly_breakdown(df: pd.DataFrame, scale: int) -> pd.DataFrame:
    df = df.copy()
    df['net_sc'] = df.net * scale
    df['week'] = df['ts'].dt.tz_convert('UTC').dt.to_period('W-SUN') \
                  .apply(lambda p: p.start_time.date().isoformat())
    g = df.groupby('week').agg(
        n_trades=('net_sc', 'count'),
        winrate=('win', 'mean'),
        net_usd=('net_sc', 'sum'),
        avg_bps=('bps', 'mean'),
    ).reset_index()
    return g


def chart_cumulative(df: pd.DataFrame, scale: int, out: Path) -> None:
    fig, ax = plt.subplots(figsize=(12, 5))
    if df.empty:
        ax.text(0.5, 0.5, 'no trades', ha='center', va='center')
    else:
        cum = (df.net * scale).cumsum()
        ax.plot(df.ts, cum, color='#1f77b4', linewidth=1.5)
        ax.fill_between(df.ts, cum, 0,
                         where=(cum >= 0), alpha=0.15, color='green')
        ax.fill_between(df.ts, cum, 0,
                         where=(cum < 0), alpha=0.15, color='red')
        peak = cum.cummax()
        dd = cum - peak
        ax.plot(df.ts, peak, color='gray', linestyle=':',
                  linewidth=0.8, alpha=0.6, label='peak')
        ax.axhline(0, color='black', linewidth=0.5)
        ax.set_ylabel(f'Cumulative NET PnL ($) @ {scale}× scale')
        ax.set_xlabel('exit time')
        ax.set_title(f'Cumulative PnL — final ${cum.iloc[-1]:+,.0f},'
                     f' MaxDD ${dd.min():+,.0f}')
        ax.grid(alpha=0.3)
        ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
        ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
        fig.autofmt_xdate()
    plt.tight_layout()
    plt.savefig(out, dpi=110)
    plt.close()


def chart_weekly(weekly: pd.DataFrame, out: Path) -> None:
    fig, ax = plt.subplots(figsize=(12, 4))
    if weekly.empty:
        ax.text(0.5, 0.5, 'no trades', ha='center', va='center')
    else:
        x = pd.to_datetime(weekly['week'])
        colors = ['#2ca02c' if v >= 0 else '#d62728'
                  for v in weekly['net_usd']]
        ax.bar(x, weekly['net_usd'], width=5, color=colors, alpha=0.85)
        ax.axhline(0, color='black', linewidth=0.5)
        total = weekly['net_usd'].sum()
        pos_weeks = int((weekly['net_usd'] > 0).sum())
        ax.set_title(f'Weekly NET PnL — total ${total:+,.0f},'
                     f' positive weeks {pos_weeks}/{len(weekly)}')
        ax.set_ylabel('USD per week')
        ax.grid(alpha=0.3, axis='y')
        ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
        ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
        fig.autofmt_xdate()
    plt.tight_layout()
    plt.savefig(out, dpi=110)
    plt.close()


def chart_z_distribution(df: pd.DataFrame, out: Path) -> None:
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(12, 4))
    if df.empty or df.abs_z.dropna().empty:
        for a in (ax1, ax2):
            a.text(0.5, 0.5, 'no trades', ha='center', va='center')
    else:
        bins = np.arange(5.0, df.abs_z.max() + 0.5, 0.25)
        ax1.hist(df[df.win].abs_z,  bins=bins, color='#2ca02c',
                  alpha=0.7, label='winners')
        ax1.hist(df[~df.win].abs_z, bins=bins, color='#d62728',
                  alpha=0.7, label='losers')
        ax1.set_xlabel('|entry z|')
        ax1.set_ylabel('count')
        ax1.set_title('Entry |z| distribution (win vs loss)')
        ax1.legend()
        ax1.grid(alpha=0.3)

        # Per-bucket avg bps
        g = df.groupby(pd.cut(df.abs_z,
                                bins=[5, 5.25, 5.5, 5.75, 6, 6.5, 7, 8, 10, 20],
                                include_lowest=True),
                        observed=True)['bps'].mean()
        bx = range(len(g))
        colors = ['#2ca02c' if v >= 0 else '#d62728' for v in g]
        ax2.bar(bx, g.values, color=colors, alpha=0.85)
        ax2.axhline(0, color='black', linewidth=0.5)
        ax2.set_xticks(bx)
        ax2.set_xticklabels([str(i.left) + '–' + str(i.right)
                              for i in g.index], rotation=45, ha='right')
        ax2.set_xlabel('|entry z| bucket')
        ax2.set_ylabel('avg net bps')
        ax2.set_title('Per-bucket avg net bps')
        ax2.grid(alpha=0.3, axis='y')
    plt.tight_layout()
    plt.savefig(out, dpi=110)
    plt.close()


def render_html(run_id: str,
                 config: dict,
                 summary: dict,
                 weekly: pd.DataFrame,
                 trade_count: int,
                 scale: int) -> str:
    cfg_strat = config.get('strategy', '')
    cfg_label = config.get('description') or config.get('config_id') or run_id
    sp = config.get('strategy_params', {})

    def fmt(v, w=12):
        if isinstance(v, float):
            return f'{v:+,.2f}'
        return str(v)

    # Headline metrics from gb summary + computed scale
    metrics = [
        ('total_pnl_usd', f"${summary.get('total_pnl_usd', 0):+,.2f}"),
        (f'net @ {scale}× ($2k/leg)',
            f"${summary.get('total_pnl_usd', 0) * scale:+,.2f}"),
        ('daily_sharpe_ann',  f"{summary.get('daily_sharpe_ann', 0):+.2f}"),
        ('max_drawdown_usd',  f"${summary.get('max_drawdown_usd', 0):,.2f}"),
        ('fills',             f"{summary.get('fills', 0):,}"),
        ('total_fees_usd',    f"${summary.get('total_fees_usd', 0):,.2f}"),
        ('days_sampled',      summary.get('days_sampled', 0)),
        ('trades observed',   f"{summary.get('trades_observed', 0):,}"),
        ('trade_rows',        trade_count),
    ]

    # Strategy parameters table — only show the keys actually set
    sp_rows = ''.join(
        f'<tr><td>{k}</td><td>{fmt(v)}</td></tr>'
        for k, v in sorted(sp.items()))

    # Weekly table
    if not weekly.empty:
        week_rows = ''.join(
            f'<tr><td>{r.week}</td><td>{int(r.n_trades)}</td>'
            f'<td>{r.winrate*100:.0f}%</td>'
            f'<td class="{"pos" if r.net_usd>=0 else "neg"}">'
            f'${r.net_usd:+,.2f}</td>'
            f'<td>{r.avg_bps:+.1f}</td></tr>'
            for r in weekly.itertuples())
    else:
        week_rows = '<tr><td colspan="5" style="text-align:center">no trades</td></tr>'

    # HTML
    return f"""<!doctype html>
<html><head>
<meta charset="utf-8">
<title>{cfg_label} — {run_id}</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1300px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
h1 {{ margin-bottom: 4px; }}
.meta {{ color: #666; margin-bottom: 16px; }}
.grid {{ display: grid; grid-template-columns: repeat(3, 1fr); gap: 8px 24px;
        margin: 16px 0; }}
.grid > div {{ display: flex; justify-content: space-between;
              border-bottom: 1px dashed #ddd; padding: 4px 0; }}
.grid label {{ color: #666; }}
.grid b {{ font-feature-settings: 'tnum'; }}
img {{ max-width: 100%; border: 1px solid #eee; margin: 8px 0; }}
section {{ margin: 28px 0; }}
section h2 {{ border-bottom: 2px solid #1f77b4; padding-bottom: 4px; }}
table {{ border-collapse: collapse; width: 100%; font-size: 13px; }}
th, td {{ border: 1px solid #e0e0e0; padding: 4px 8px; text-align: right;
        font-feature-settings: 'tnum'; }}
th:first-child, td:first-child {{ text-align: left; }}
th {{ background: #f7f7f7; }}
.pos {{ color: #2ca02c; }}
.neg {{ color: #d62728; }}
a.back {{ display: inline-block; padding: 6px 12px; background: #f0f0f0;
          border-radius: 4px; text-decoration: none; color: #333; }}
pre {{ background: #f7f7f7; padding: 10px; border-radius: 4px;
       overflow: auto; font-size: 12px; max-height: 300px; }}
.files a {{ display: inline-block; padding: 4px 8px; background: #eef;
            margin: 0 4px 4px 0; border-radius: 3px; text-decoration: none;
            color: #336; font-size: 12px; }}
</style>
</head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>{cfg_label}</h1>
<div class="meta">run_id <code>{run_id}</code> · strategy <code>{cfg_strat}</code></div>

<section>
<h2>Headline metrics</h2>
<div class="grid">
{''.join(f'<div><label>{k}</label><b>{v}</b></div>' for k, v in metrics)}
</div>
</section>

<section>
<h2>Cumulative PnL</h2>
<img src="cumulative.png">
</section>

<section>
<h2>Weekly breakdown</h2>
<img src="weekly.png">
<table>
<thead><tr><th>week</th><th>trades</th><th>winrate</th>
<th>net (${scale}×)</th><th>avg bps</th></tr></thead>
<tbody>{week_rows}</tbody>
</table>
</section>

<section>
<h2>Entry z-score</h2>
<img src="z_distribution.png">
</section>

<section>
<h2>Strategy parameters</h2>
<table><thead><tr><th>parameter</th><th>value</th></tr></thead>
<tbody>{sp_rows}</tbody></table>
</section>

<section>
<h2>Artifacts</h2>
<div class="files">
<a href="config.json">config.json</a>
<a href="summary.json">summary.json</a>
<a href="trades.csv">trades.csv</a>
<a href="weekly.csv">weekly.csv</a>
</div>
</section>
</body></html>
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--config',  required=True)
    ap.add_argument('--summary', required=True)
    ap.add_argument('--trades',  required=True)
    ap.add_argument('--out',     required=True)
    ap.add_argument('--scale',   type=int, default=SCALE_DEFAULT)
    ap.add_argument('--run-id',  default=None)
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    config  = json.loads(Path(args.config).read_text())
    summary = json.loads(Path(args.summary).read_text())
    df      = load_trades(Path(args.trades))

    run_id = args.run_id or out.name

    # Copy raw artifacts so the bundle is self-contained.
    shutil.copy(args.config,  out / 'config.json')
    shutil.copy(args.summary, out / 'summary.json')
    shutil.copy(args.trades,  out / 'trades.csv')

    weekly = weekly_breakdown(df, args.scale)
    weekly.to_csv(out / 'weekly.csv', index=False)

    chart_cumulative(df,     args.scale, out / 'cumulative.png')
    chart_weekly    (weekly,             out / 'weekly.png')
    chart_z_distribution(df,             out / 'z_distribution.png')

    html = render_html(run_id, config, summary, weekly, len(df), args.scale)
    (out / 'index.html').write_text(html)

    # Headline for the index card
    headline = {
        'run_id':       run_id,
        'config':       config.get('description') or config.get('config_id'),
        'strategy':     config.get('strategy'),
        'scale':        args.scale,
        'net_usd':      float(summary.get('total_pnl_usd', 0)),
        'net_scaled':   float(summary.get('total_pnl_usd', 0)) * args.scale,
        'sharpe':       float(summary.get('daily_sharpe_ann', 0)),
        'max_dd':       float(summary.get('max_drawdown_usd', 0)),
        'fills':        int(summary.get('fills', 0)),
        'days':         int(summary.get('days_sampled', 0)),
        'trade_rows':   len(df),
        'fees':         float(summary.get('total_fees_usd', 0)),
        'built_at':     datetime.utcnow().isoformat(timespec='seconds') + 'Z',
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))
    print(f'built {out}/index.html  ({headline["net_scaled"]:+,.0f} @ {args.scale}× / Sharpe {headline["sharpe"]:+.2f})')


if __name__ == '__main__':
    main()
