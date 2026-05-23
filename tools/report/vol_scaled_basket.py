#!/usr/bin/env python3
"""Two-fold vol-scaled basket on the existing 9-pair trade CSVs.

For each trade in each pair:

  pair_vol(P, day) = max(daily_RV[A], daily_RV[B])   # higher-vol leg drives dispersion

  own_factor(P, day)      = clip(pair_vol(P, day) / median(pair_vol(P)), 0, 3)
                            # this pair's current regime relative to its own history
  relative_factor(P, day) = clip(pair_vol(P, day) /
                                 mean(pair_vol(*, day)), 0.5, 2.0)
                            # this pair's vol vs the cross-section average that day

  size_mult(P, t) = own_factor * relative_factor

With a floor: skip trades where own_factor < 0.5 (vol too low — empirically
loses money per the DASH_ZEC bucket analysis).

Output: per-pair equity curves, basket combined curve (baseline vs scaled),
Sharpe comparison table, multiplier distribution.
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
SCALE_DEFAULT = 20  # $2k/leg notional

# Each pair → (asset_A, asset_B, csv-path)
PAIRS = {
    'DASH_ZEC':       ('DASHUSDT',  'ZECUSDT',  'results/serious_DASH_ZEC.csv'),
    'LDO_VET':        ('LDOUSDT',   'VETUSDT',  'results/serious_LDO_VET.csv'),
    'LDO_LTC':        ('LDOUSDT',   'LTCUSDT',  'results/serious_LDO_LTC.csv'),
    'PUMP_VET':       ('PUMPUSDT',  'VETUSDT',  'results/ab_v1_stop_PUMP_VET.csv'),
    'PUMP_SAND':      ('PUMPUSDT',  'SANDUSDT', 'results/ab_v1_stop_PUMP_SAND.csv'),
    'PUMP_XLM':       ('PUMPUSDT',  'XLMUSDT',  'results/ab_v1_stop_PUMP_XLM.csv'),
    'PUMP_SUI':       ('PUMPUSDT',  'SUIUSDT',  'results/ab_v1_stop_PUMP_SUI.csv'),
    '1000BONK_XRP':   ('1000BONKUSDT','XRPUSDT', 'results/ab_v1_stop_1000BONK_XRP.csv'),
    '1000BONK_AVAX':  ('1000BONKUSDT','AVAXUSDT','results/ab_v1_stop_1000BONK_AVAX.csv'),
}


def daily_rv(canonical_dir: Path, symbol: str) -> pd.Series:
    """Daily annualized RV (one point per UTC day)."""
    bars = load_asset_bars(canonical_dir, symbol)
    if bars.empty:
        return pd.Series(dtype=float)
    rets = np.log(bars.set_index('ts')['close'].astype(float)).diff()\
              .clip(-0.2, 0.2).fillna(0)
    idx = pd.date_range(rets.index.min().floor('min'),
                         rets.index.max().ceil('min'),
                         freq='1min', tz='UTC')
    rets = rets.reindex(idx).fillna(0)
    rv = rets.rolling(60 * 24, min_periods=60 * 12).std() * math.sqrt(MIN_PER_YEAR)
    daily = rv.resample('1D').mean().dropna()
    daily.index = pd.to_datetime(daily.index).tz_convert('UTC').normalize()
    return daily


def load_trades(csv_path: Path, scale: int) -> pd.DataFrame:
    df = pd.read_csv(csv_path)
    df['ts']  = pd.to_datetime(df['exit_ts_ns'],  unit='ns', utc=True)
    df['entry_ts'] = pd.to_datetime(df['entry_ts_ns'], unit='ns', utc=True)
    df['day'] = df.entry_ts.dt.normalize()
    a = df['direction'] * (df['exit_px_a_ticks'] - df['entry_px_a_ticks']) \
        * df['tick_size_a'] * df['qty_a_lots'] * df['lot_size_a']
    b = -df['direction'] * (df['exit_px_b_ticks'] - df['entry_px_b_ticks']) \
        * df['tick_size_b'] * df['qty_b_lots'] * df['lot_size_b']
    df['net']    = a + b - df.fee_a_usd - df.fee_b_usd
    df['net_sc'] = df.net * scale
    df['notional_a'] = df.entry_px_a_ticks * df.tick_size_a \
                       * df.qty_a_lots * df.lot_size_a
    df['bps']    = df.net / df.notional_a * 1e4
    df['win']    = df.net > 0
    return df


def annualized_sharpe(daily_pnl: pd.Series) -> float:
    if daily_pnl.std(ddof=1) == 0 or daily_pnl.empty:
        return 0.0
    return daily_pnl.mean() / daily_pnl.std(ddof=1) * math.sqrt(365)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--results-root',  required=True,
                     help='dir containing the per-pair trade CSVs')
    ap.add_argument('--out', required=True)
    ap.add_argument('--scale', type=int, default=SCALE_DEFAULT)
    ap.add_argument('--own-vol-floor', type=float, default=0.5,
                     help='skip trades where own-vol factor < this')
    ap.add_argument('--own-cap', type=float, default=3.0)
    ap.add_argument('--rel-min', type=float, default=0.5)
    ap.add_argument('--rel-max', type=float, default=2.0)
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    res = Path(args.results_root)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    # Discover which pairs actually have CSVs available
    rv_cache = {}
    rows = []
    for label, (asset_a, asset_b, csv_rel) in PAIRS.items():
        csv = res / Path(csv_rel).name
        if not csv.exists():
            csv = REPO_ROOT / csv_rel
        if not csv.exists():
            print(f'  {label}: CSV missing → skip')
            continue
        df = load_trades(csv, args.scale)
        if df.empty:
            print(f'  {label}: empty')
            continue
        for sym in (asset_a, asset_b):
            if sym not in rv_cache:
                print(f'  loading RV {sym}...')
                rv_cache[sym] = daily_rv(can, sym)
        df['rv_a']     = df['day'].map(rv_cache[asset_a]).astype(float)
        df['rv_b']     = df['day'].map(rv_cache[asset_b]).astype(float)
        df['pair_vol'] = df[['rv_a','rv_b']].max(axis=1)
        df['pair']     = label
        rows.append(df[['pair','day','ts','net','net_sc','bps','win',
                          'pair_vol','rv_a','rv_b']])
    if not rows:
        print('no pairs with usable CSVs')
        return
    all_t = pd.concat(rows, ignore_index=True).sort_values('ts')\
             .reset_index(drop=True)

    # Own-vol factor: pair_vol(t) / median(pair_vol over that pair's trades)
    pair_med = all_t.groupby('pair')['pair_vol'].transform('median')
    all_t['own_factor'] = (all_t['pair_vol'] / pair_med).clip(0, args.own_cap)

    # Relative factor: this pair's vol / cross-section mean that day.
    # Cross-section average of EACH pair's vol on each day (over pairs that
    # actually traded that day — using each pair's vol-at-trade-day).
    day_mean = all_t.groupby('day')['pair_vol'].transform('mean')
    all_t['rel_factor'] = (all_t['pair_vol'] / day_mean)\
                            .clip(args.rel_min, args.rel_max)

    all_t['size_mult'] = all_t['own_factor'] * all_t['rel_factor']
    # Apply the floor (skip too-low-vol trades)
    all_t['kept'] = all_t['own_factor'] >= args.own_vol_floor
    all_t['scaled_net'] = np.where(all_t['kept'],
                                     all_t['net_sc'] * all_t['size_mult'],
                                     0.0)

    # ---- summarise per-pair ----
    per_pair = all_t.groupby('pair').agg(
        n_trades=('net_sc', 'count'),
        kept=('kept', 'sum'),
        winrate=('win', 'mean'),
        net_baseline=('net_sc', 'sum'),
        net_scaled  =('scaled_net', 'sum'),
        avg_mult    =('size_mult', 'mean'),
    ).round(2)
    per_pair['delta'] = per_pair['net_scaled'] - per_pair['net_baseline']
    per_pair = per_pair.sort_values('net_scaled', ascending=False)
    per_pair.to_csv(out / 'per_pair.csv')

    # ---- basket equity curves ----
    bas = all_t.copy()
    bas['ts'] = pd.to_datetime(bas['ts'], utc=True)
    bas = bas.set_index('ts').sort_index()
    daily_base   = bas['net_sc'].resample('1D').sum()
    daily_scaled = bas['scaled_net'].resample('1D').sum()
    sh_base   = annualized_sharpe(daily_base)
    sh_scaled = annualized_sharpe(daily_scaled)

    cum_base   = daily_base.cumsum()
    cum_scaled = daily_scaled.cumsum()

    fig, ax = plt.subplots(figsize=(14, 6))
    ax.plot(cum_base.index,   cum_base.values,
              color='#888',     linewidth=1.5,
              label=f'baseline equal-size '
                    f'(NET ${cum_base.iloc[-1]:+,.0f}, Sharpe {sh_base:+.2f})')
    ax.plot(cum_scaled.index, cum_scaled.values,
              color='#1f77b4', linewidth=1.8,
              label=f'vol-scaled (NET ${cum_scaled.iloc[-1]:+,.0f}, '
                    f'Sharpe {sh_scaled:+.2f})')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.fill_between(cum_scaled.index, cum_scaled.values, cum_base.values,
                       where=cum_scaled.values >= cum_base.values,
                       alpha=0.15, color='green')
    ax.fill_between(cum_scaled.index, cum_scaled.values, cum_base.values,
                       where=cum_scaled.values <  cum_base.values,
                       alpha=0.15, color='red')
    ax.set_title(f'Two-fold vol-scaled basket vs baseline '
                 f'({all_t.pair.nunique()} pairs, '
                 f'kept {int(all_t.kept.sum())}/{len(all_t)} trades '
                 f'after vol-floor)')
    ax.set_ylabel(f'Cumulative NET ($ @ {args.scale}× scale)')
    ax.grid(alpha=0.3); ax.legend(loc='upper left')
    ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
    ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
    fig.autofmt_xdate()
    plt.tight_layout()
    plt.savefig(out / 'basket_equity.png', dpi=120)
    plt.close()

    # Per-pair bar comparison
    fig, ax = plt.subplots(figsize=(12, 5))
    x = np.arange(len(per_pair))
    w = 0.35
    ax.bar(x - w/2, per_pair['net_baseline'], w, color='#888',
            label='baseline')
    ax.bar(x + w/2, per_pair['net_scaled'],   w, color='#1f77b4',
            label='vol-scaled')
    ax.set_xticks(x); ax.set_xticklabels(per_pair.index, rotation=45, ha='right')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.set_ylabel(f'NET ($ @ {args.scale}×)')
    ax.set_title('Per-pair: baseline vs vol-scaled')
    ax.grid(alpha=0.3, axis='y'); ax.legend()
    plt.tight_layout()
    plt.savefig(out / 'per_pair.png', dpi=120)
    plt.close()

    # Multiplier distribution
    fig, ax = plt.subplots(figsize=(10, 4))
    ax.hist(all_t.size_mult[all_t.kept], bins=40, color='#1f77b4',
              alpha=0.85)
    ax.axvline(1.0, color='black', linewidth=1, linestyle='--', label='1.0×')
    ax.set_xlabel('size_mult (own_factor × rel_factor)')
    ax.set_ylabel('# trades')
    ax.set_title(f'Size multiplier distribution (kept trades: {int(all_t.kept.sum())})')
    ax.grid(alpha=0.3); ax.legend()
    plt.tight_layout()
    plt.savefig(out / 'multipliers.png', dpi=120)
    plt.close()

    # ---- HTML bundle ----
    def fmt_money(v): return f'${v:+,.2f}'
    pair_rows = ''.join(
        f'<tr><td>{p}</td>'
        f'<td>{int(r.n_trades)}</td>'
        f'<td>{int(r.kept)}</td>'
        f'<td>{r.winrate*100:.0f}%</td>'
        f'<td class="{"pos" if r.net_baseline>=0 else "neg"}">{fmt_money(r.net_baseline)}</td>'
        f'<td class="{"pos" if r.net_scaled  >=0 else "neg"}">{fmt_money(r.net_scaled)}</td>'
        f'<td class="{"pos" if r.delta       >=0 else "neg"}">{fmt_money(r.delta)}</td>'
        f'<td>{r.avg_mult:.2f}×</td></tr>'
        for p, r in per_pair.iterrows())

    html = f"""<!doctype html>
<html><head><meta charset="utf-8">
<title>Vol-scaled basket — two-fold sizing</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1400px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
img {{ max-width: 100%; border: 1px solid #eee; margin: 8px 0; }}
table {{ border-collapse: collapse; width: 100%; font-size: 13px; }}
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
.summary {{ background: #eef; padding: 10px 16px; border-radius: 4px;
            margin: 10px 0; font-size: 14px; }}
.summary b {{ font-size: 16px; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>Two-fold vol-scaled basket</h1>
<div class="summary">
{all_t.pair.nunique()} pairs · {len(all_t)} total trades ·
kept after vol-floor: <b>{int(all_t.kept.sum())}</b><br>
Baseline NET: <b class="{"pos" if cum_base.iloc[-1] >=0 else "neg"}">{fmt_money(cum_base.iloc[-1])}</b>
(Sharpe {sh_base:+.2f}) &nbsp;→&nbsp;
Vol-scaled NET: <b class="{"pos" if cum_scaled.iloc[-1] >=0 else "neg"}">{fmt_money(cum_scaled.iloc[-1])}</b>
(Sharpe {sh_scaled:+.2f})<br>
Δ NET: <b class="{"pos" if (cum_scaled.iloc[-1]-cum_base.iloc[-1])>=0 else "neg"}">
{fmt_money(cum_scaled.iloc[-1] - cum_base.iloc[-1])}</b>
&nbsp;|&nbsp; Δ Sharpe: <b>{sh_scaled - sh_base:+.2f}</b>
</div>

<section>
<h2>Basket equity</h2>
<img src="basket_equity.png">
<p>Gray = equal-size baseline. Blue = vol-scaled. Green/red shading shows
where the vol-scaled curve is above/below baseline.</p>
</section>

<section>
<h2>Per-pair contribution</h2>
<img src="per_pair.png">
<table>
<thead><tr>
<th>pair</th><th>trades</th><th>kept</th><th>winrate</th>
<th>baseline NET</th><th>vol-scaled NET</th><th>Δ</th><th>avg mult</th>
</tr></thead>
<tbody>{pair_rows}</tbody></table>
</section>

<section>
<h2>Size multiplier distribution</h2>
<img src="multipliers.png">
<p>1.0× = baseline size. Right tail (2-3×) = high-conviction trades.
The vol floor (skip if own_factor &lt; {args.own_vol_floor}) drops the
left tail entirely.</p>
</section>

<section>
<h2>Sizing rule</h2>
<pre>
pair_vol(P, day)        = max(daily_RV[A], daily_RV[B])
own_factor(P, day)      = clip(pair_vol / median(pair_vol of P), 0, {args.own_cap})
relative_factor(P, day) = clip(pair_vol / mean(pair_vol of all pairs that day),
                                {args.rel_min}, {args.rel_max})

skip if own_factor &lt; {args.own_vol_floor}
size_mult = own_factor × relative_factor
</pre>
</section>
</body></html>
"""
    (out / 'index.html').write_text(html)

    headline = {
        'run_id':     out.name,
        'config':     'two-fold vol-scaled basket',
        'strategy':   'analysis',
        'scale':      args.scale,
        'net_usd':    float(all_t['net'].sum()),
        'net_scaled': float(cum_scaled.iloc[-1]),
        'sharpe':     float(sh_scaled),
        'max_dd':     float((cum_scaled - cum_scaled.cummax()).min()),
        'fills':      int(all_t['kept'].sum()) * 2,
        'days':       int(daily_scaled.size),
        'trade_rows': int(all_t['kept'].sum()),
        'fees':       0,
        'built_at':   datetime.utcnow().isoformat(timespec='seconds') + 'Z',
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))
    print(f'[vol_scaled] baseline: ${cum_base.iloc[-1]:+,.0f} '
          f'(Sharpe {sh_base:+.2f}) → '
          f'scaled: ${cum_scaled.iloc[-1]:+,.0f} (Sharpe {sh_scaled:+.2f})')
    print(f'[vol_scaled] wrote {out}/index.html')


if __name__ == '__main__':
    main()
