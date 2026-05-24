#!/usr/bin/env python3
"""Vol-scaled basket (post-hoc) + per-trade TP/SL cap.

Same two-fold sizing as vol_scaled_basket.py, but each trade's NET return
is bounded to ± tpsl_pct of leg-A notional. Approximates the effect of a
hard ± tpsl_pct take-profit / stop-loss without re-running gb (we can't
simulate the actual TP/SL fill timing from the CSV, but bounding the
realized outcome is the strict upper bound on what a real TP/SL would
deliver: a real TP would have exited at +X% as soon as touched, possibly
earlier than the CSV's exit; a real SL would have closed at -X% earlier).

Usage:
    python3 vol_scaled_basket_tpsl.py \
        --canonical-dir data/canonical \
        --results-root  results \
        --out runs/vol_scaled_basket_tpsl \
        --tpsl-pct 10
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
SCALE_DEFAULT = 20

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
    ap.add_argument('--results-root',  required=True)
    ap.add_argument('--out',           required=True)
    ap.add_argument('--scale',         type=int,   default=SCALE_DEFAULT)
    ap.add_argument('--tpsl-pct',      type=float, default=10.0,
                     help='per-trade NET cap in pct of leg-A notional')
    ap.add_argument('--own-vol-floor', type=float, default=0.5)
    ap.add_argument('--own-cap',       type=float, default=3.0)
    ap.add_argument('--rel-min',       type=float, default=0.5)
    ap.add_argument('--rel-max',       type=float, default=2.0)
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    res = Path(args.results_root)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    cap_bps = args.tpsl_pct * 100.0  # 10% = 1000 bps

    rv_cache = {}
    rows = []
    for label, (asset_a, asset_b, csv_rel) in PAIRS.items():
        csv = res / Path(csv_rel).name
        if not csv.exists():
            csv = REPO_ROOT / csv_rel
        if not csv.exists():
            print(f'  {label}: CSV missing'); continue
        df = load_trades(csv, args.scale)
        if df.empty: continue
        for sym in (asset_a, asset_b):
            if sym not in rv_cache:
                print(f'  loading RV {sym}...')
                rv_cache[sym] = daily_rv(can, sym)
        df['rv_a']     = df['day'].map(rv_cache[asset_a]).astype(float)
        df['rv_b']     = df['day'].map(rv_cache[asset_b]).astype(float)
        df['pair_vol'] = df[['rv_a','rv_b']].max(axis=1)
        df['pair']     = label
        rows.append(df[['pair','day','ts','net','bps','notional_a','win','pair_vol']])
    all_t = pd.concat(rows, ignore_index=True).sort_values('ts').reset_index(drop=True)

    # Two-fold size multiplier (as in vol_scaled_basket.py)
    pair_med = all_t.groupby('pair')['pair_vol'].transform('median')
    all_t['own_factor'] = (all_t['pair_vol'] / pair_med).clip(0, args.own_cap)
    day_mean = all_t.groupby('day')['pair_vol'].transform('mean')
    all_t['rel_factor'] = (all_t['pair_vol'] / day_mean)\
                            .clip(args.rel_min, args.rel_max)
    all_t['size_mult'] = all_t['own_factor'] * all_t['rel_factor']
    all_t['kept']      = all_t['own_factor'] >= args.own_vol_floor

    # Apply TP/SL: clip each trade's bps to ± cap_bps
    all_t['bps_capped'] = all_t['bps'].clip(-cap_bps, cap_bps)
    all_t['net_capped'] = all_t['bps_capped'] / 1e4 * all_t['notional_a']
    all_t['net_sc_uncapped'] = np.where(all_t['kept'],
                                          all_t['net']        * args.scale * all_t['size_mult'],
                                          0.0)
    all_t['net_sc_capped']   = np.where(all_t['kept'],
                                          all_t['net_capped'] * args.scale * all_t['size_mult'],
                                          0.0)

    # ---- per-pair table ----
    per_pair = all_t.groupby('pair').agg(
        n_trades   =('net', 'count'),
        kept       =('kept', 'sum'),
        clipped_lo =('bps', lambda s: int((s < -cap_bps).sum())),
        clipped_hi =('bps', lambda s: int((s >  cap_bps).sum())),
        nofilter_net     =('net', lambda s: s.sum() * args.scale),
        volsc_net        =('net_sc_uncapped', 'sum'),
        volsc_tpsl_net   =('net_sc_capped',   'sum'),
    ).round(2)
    per_pair['delta'] = per_pair['volsc_tpsl_net'] - per_pair['volsc_net']
    per_pair = per_pair.sort_values('volsc_tpsl_net', ascending=False)
    per_pair.to_csv(out / 'per_pair.csv')

    # ---- basket equity curves ----
    bas = all_t.set_index(pd.to_datetime(all_t['ts'], utc=True)).sort_index()
    d_volsc = bas['net_sc_uncapped'].resample('1D').sum()
    d_cap   = bas['net_sc_capped']  .resample('1D').sum()
    sh_volsc = annualized_sharpe(d_volsc)
    sh_cap   = annualized_sharpe(d_cap)
    c_volsc  = d_volsc.cumsum()
    c_cap    = d_cap.cumsum()

    fig, ax = plt.subplots(figsize=(14, 6))
    ax.plot(c_volsc.index, c_volsc.values, color='#888',  linewidth=1.5,
              label=f'vol-scaled, no TP/SL  (NET ${c_volsc.iloc[-1]:+,.0f}, Sh {sh_volsc:+.2f})')
    ax.plot(c_cap.index,   c_cap.values,   color='#1f77b4', linewidth=1.8,
              label=f'vol-scaled + ±{args.tpsl_pct:.0f}% TP/SL  '
                    f'(NET ${c_cap.iloc[-1]:+,.0f}, Sh {sh_cap:+.2f})')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.fill_between(c_cap.index, c_cap.values, c_volsc.values,
                       where=c_cap.values >= c_volsc.values,
                       alpha=0.15, color='green')
    ax.fill_between(c_cap.index, c_cap.values, c_volsc.values,
                       where=c_cap.values <  c_volsc.values,
                       alpha=0.15, color='red')
    ax.set_title(f'Vol-scaled basket: with vs without ±{args.tpsl_pct:.0f}% TP/SL '
                 f'({all_t.pair.nunique()} pairs, '
                 f'{int(all_t.kept.sum())}/{len(all_t)} trades kept)')
    ax.set_ylabel(f'Cumulative NET ($ @ {args.scale}× scale)')
    ax.grid(alpha=0.3); ax.legend(loc='upper left')
    ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
    ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
    fig.autofmt_xdate()
    plt.tight_layout()
    plt.savefig(out / 'basket_equity.png', dpi=120); plt.close()

    # Per-trade bps distribution: show where clip fires
    fig, ax = plt.subplots(figsize=(12, 4.5))
    ax.hist(all_t.bps.clip(-2000, 2000), bins=80, color='#1f77b4', alpha=0.85)
    ax.axvline(-cap_bps, color='red', linestyle='--',
                  label=f'SL line -{cap_bps:.0f} bps')
    ax.axvline( cap_bps, color='green', linestyle='--',
                  label=f'TP line +{cap_bps:.0f} bps')
    ax.set_xlabel('per-trade NET (bps of leg-A notional)')
    ax.set_ylabel('# trades')
    n_lo = int((all_t.bps < -cap_bps).sum())
    n_hi = int((all_t.bps >  cap_bps).sum())
    ax.set_title(f'Per-trade PnL distribution (clipped at ±{cap_bps:.0f} bps). '
                 f'TP would have fired {n_hi}× , SL {n_lo}×')
    ax.grid(alpha=0.3); ax.legend()
    plt.tight_layout()
    plt.savefig(out / 'bps_distribution.png', dpi=120); plt.close()

    # ---- HTML ----
    def fmt(v): return f'${v:+,.2f}'
    pair_rows = ''.join(
        f'<tr><td>{p}</td>'
        f'<td>{int(r.n_trades)}</td>'
        f'<td>{int(r.kept)}</td>'
        f'<td>{r.clipped_hi}</td>'
        f'<td>{r.clipped_lo}</td>'
        f'<td class="{"pos" if r.nofilter_net   >=0 else "neg"}">{fmt(r.nofilter_net)}</td>'
        f'<td class="{"pos" if r.volsc_net      >=0 else "neg"}">{fmt(r.volsc_net)}</td>'
        f'<td class="{"pos" if r.volsc_tpsl_net >=0 else "neg"}">{fmt(r.volsc_tpsl_net)}</td>'
        f'<td class="{"pos" if r.delta          >=0 else "neg"}">{fmt(r.delta)}</td></tr>'
        for p, r in per_pair.iterrows())

    html = f"""<!doctype html>
<html><head><meta charset="utf-8">
<title>Vol-scaled basket — with ±{args.tpsl_pct:.0f}% TP/SL</title>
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
.summary {{ background: #eef; padding: 10px 16px; border-radius: 4px; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>Vol-scaled basket × ±{args.tpsl_pct:.0f}% TP/SL</h1>
<div class="summary">
{all_t.pair.nunique()} pairs · {int(all_t.kept.sum())}/{len(all_t)} trades kept after vol-floor.<br>
Without TP/SL: <b class="{"pos" if c_volsc.iloc[-1]>=0 else "neg"}">{fmt(c_volsc.iloc[-1])}</b> (Sh {sh_volsc:+.2f})<br>
With TP/SL:    <b class="{"pos" if c_cap.iloc[-1]>=0 else "neg"}">{fmt(c_cap.iloc[-1])}</b> (Sh {sh_cap:+.2f})<br>
Δ NET: <b class="{"pos" if (c_cap.iloc[-1]-c_volsc.iloc[-1])>=0 else "neg"}">{fmt(c_cap.iloc[-1]-c_volsc.iloc[-1])}</b>
&nbsp;|&nbsp; Δ Sharpe: <b>{sh_cap - sh_volsc:+.2f}</b>
</div>

<section>
<h2>Basket equity</h2>
<img src="basket_equity.png">
</section>

<section>
<h2>Per-trade PnL distribution + TP/SL fire lines</h2>
<img src="bps_distribution.png">
</section>

<section>
<h2>Per-pair detail</h2>
<table><thead><tr>
<th>pair</th><th>trades</th><th>kept</th><th>TP fired</th><th>SL fired</th>
<th>baseline equal-size NET</th><th>vol-scaled NET</th><th>vol-scaled + TP/SL</th><th>Δ vs volsc</th>
</tr></thead><tbody>{pair_rows}</tbody></table>
</section>

<section>
<h2>Method notes</h2>
<p>The TP/SL is applied as a hard ±{args.tpsl_pct:.0f}% (= ±{cap_bps:.0f} bps) clip on
each trade's per-trade NET in bps of leg-A notional. We cannot reconstruct intra-trade
prices from the CSV, so this is the strict <em>upper bound</em> on what a real TP/SL
would deliver:</p>
<ul>
  <li>A real TP would have exited at +X% as soon as the spread move touched +X% — possibly
    earlier than the CSV's exit, freeing capital for the next trade. We don't capture that.</li>
  <li>A real SL would have closed at -X% sooner — capturing slightly less than the clipped
    -X% (slippage past stop). We're slightly optimistic on the SL side too.</li>
</ul>
<p>For a true backtest, add <code>--pair-tpsl-bps</code> to the strategy and re-run gb. The
post-hoc here is a fast sanity check on the magnitude.</p>
</section>
</body></html>
"""
    (out / 'index.html').write_text(html)
    headline = {
        'run_id':     out.name,
        'config':     f'vol-scaled basket + ±{args.tpsl_pct:.0f}% TP/SL (post-hoc)',
        'strategy':   'analysis',
        'scale':      args.scale,
        'net_usd':    float(all_t['net_capped'].sum()),
        'net_scaled': float(c_cap.iloc[-1]),
        'sharpe':     float(sh_cap),
        'max_dd':     float((c_cap - c_cap.cummax()).min()),
        'fills':      int(all_t['kept'].sum()) * 2,
        'days':       int(d_cap.size),
        'trade_rows': int(all_t['kept'].sum()),
        'fees':       0,
        'built_at':   datetime.utcnow().isoformat(timespec='seconds') + 'Z',
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))
    print(f'[volsc_tpsl] volsc no-cap : ${c_volsc.iloc[-1]:+,.0f} (Sh {sh_volsc:+.2f})')
    print(f'[volsc_tpsl] volsc + ±{args.tpsl_pct:.0f}%: ${c_cap.iloc[-1]:+,.0f} (Sh {sh_cap:+.2f})')
    print(f'[volsc_tpsl] TP fired {int((all_t.bps > cap_bps).sum())}× '
          f'SL fired {int((all_t.bps < -cap_bps).sum())}×')


if __name__ == '__main__':
    main()
