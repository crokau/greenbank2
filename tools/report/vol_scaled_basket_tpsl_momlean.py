#!/usr/bin/env python3
"""Vol-scaled basket + ±10% TP/SL + MOMENTUM LEAN overlay.

Same as vol_scaled_basket_tpsl.py, but each pair-trade is filtered/weighted
by a momentum-direction lean on the underlying leg assets:
  - FORCED_BULL = {ZECUSDT, HYPEUSDT}: always treated as bullish lean (+1)
  - All other assets: bullish (+1) if close > N-day trailing MA, else bearish (-1)

Per-trade lean alignment:
  - trade direction = +1 (long A, short B): leg_A side=+1, leg_B side=-1
  - trade direction = -1 (short A, long B): leg_A side=-1, leg_B side=+1
  - For each leg, align = +1 if lean matches trade_side, else -1
  - score = align_A + align_B in {-2, 0, +2}
  - size multiplier on top of vol-scaling:
       score=+2 → 1.0×  (both legs flowing with momentum)
       score= 0 → 0.5×  (mixed; half size)
       score=-2 → 0.0×  (skip — pure mean-revert against the wind)

The hypothesis: in regimes where the basket already has a momentum tailwind,
mean-revert wins (fade extreme spreads that revert WITH the macro trend).
Against the wind, the spread keeps drifting and the fade loses.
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

FORCED_BULL = {'ZECUSDT', 'HYPEUSDT'}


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


def daily_close(canonical_dir: Path, symbol: str) -> pd.Series:
    """Daily close series for MA-momentum check."""
    bars = load_asset_bars(canonical_dir, symbol)
    if bars.empty:
        return pd.Series(dtype=float)
    closes = bars.set_index('ts')['close'].astype(float)
    daily = closes.resample('1D').last().dropna()
    daily.index = pd.to_datetime(daily.index).tz_convert('UTC').normalize()
    return daily


def momentum_lean(close: pd.Series, ma_days: int, day: pd.Timestamp,
                   forced_bull: bool) -> int:
    """+1 if bullish (close > trailing MA), -1 if bearish, 0 if unknown.
       forced_bull always returns +1."""
    if forced_bull:
        return +1
    if day not in close.index:
        return 0
    # close at this day vs MA over prior ma_days (excluding today)
    pos = close.index.get_loc(day)
    if pos < ma_days:
        return 0
    window = close.iloc[max(0, pos - ma_days):pos]   # strictly past, no look-ahead
    ma = window.mean()
    c  = close.iloc[pos]
    return +1 if c > ma else -1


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
    ap.add_argument('--tpsl-pct',      type=float, default=10.0)
    ap.add_argument('--ma-days',       type=int,   default=7,
                     help='trailing MA window in days')
    ap.add_argument('--own-vol-floor', type=float, default=0.5)
    ap.add_argument('--own-cap',       type=float, default=3.0)
    ap.add_argument('--rel-min',       type=float, default=0.5)
    ap.add_argument('--rel-max',       type=float, default=2.0)
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    res = Path(args.results_root)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    cap_bps = args.tpsl_pct * 100.0

    rv_cache    = {}
    close_cache = {}
    rows = []
    skipped_pairs = []
    for label, (asset_a, asset_b, csv_rel) in PAIRS.items():
        csv = res / Path(csv_rel).name
        if not csv.exists():
            csv = REPO_ROOT / csv_rel
        if not csv.exists():
            skipped_pairs.append((label, 'CSV missing'))
            continue
        df = load_trades(csv, args.scale)
        if df.empty:
            skipped_pairs.append((label, 'empty CSV'))
            continue
        for sym in (asset_a, asset_b):
            if sym not in rv_cache:
                print(f'  loading RV+close {sym}...')
                rv_cache[sym]    = daily_rv(can, sym)
                close_cache[sym] = daily_close(can, sym)
        df['rv_a']     = df['day'].map(rv_cache[asset_a]).astype(float)
        df['rv_b']     = df['day'].map(rv_cache[asset_b]).astype(float)
        df['pair_vol'] = df[['rv_a','rv_b']].max(axis=1)
        # Per-trade momentum lean for each leg
        df['lean_a'] = df['day'].apply(
            lambda d: momentum_lean(close_cache[asset_a], args.ma_days, d,
                                      forced_bull=asset_a in FORCED_BULL))
        df['lean_b'] = df['day'].apply(
            lambda d: momentum_lean(close_cache[asset_b], args.ma_days, d,
                                      forced_bull=asset_b in FORCED_BULL))
        # Trade side per leg: direction=+1 → long A (side+1), short B (side-1)
        df['side_a'] = df['direction']
        df['side_b'] = -df['direction']
        # Alignment per leg (+1 = lean matches trade side, -1 = opposed, 0 = unknown)
        df['align_a'] = np.where(df['lean_a']==0, 0, np.sign(df['lean_a']*df['side_a']))
        df['align_b'] = np.where(df['lean_b']==0, 0, np.sign(df['lean_b']*df['side_b']))
        df['align_score'] = df['align_a'] + df['align_b']
        # Lean-size multiplier
        df['lean_mult'] = df['align_score'].map({+2: 1.0, +1: 0.75, 0: 0.5,
                                                    -1: 0.25, -2: 0.0}).fillna(0.5)
        df['asset_a'] = asset_a; df['asset_b'] = asset_b
        df['pair']    = label
        rows.append(df[['pair','asset_a','asset_b','day','ts','net','bps',
                          'notional_a','win','pair_vol','lean_a','lean_b',
                          'align_score','lean_mult']])
    all_t = pd.concat(rows, ignore_index=True).sort_values('ts').reset_index(drop=True)

    # Vol scaling (same as parent script)
    pair_med = all_t.groupby('pair')['pair_vol'].transform('median')
    all_t['own_factor'] = (all_t['pair_vol'] / pair_med).clip(0, args.own_cap)
    day_mean = all_t.groupby('day')['pair_vol'].transform('mean')
    all_t['rel_factor'] = (all_t['pair_vol'] / day_mean)\
                            .clip(args.rel_min, args.rel_max)
    all_t['vol_size_mult'] = all_t['own_factor'] * all_t['rel_factor']
    all_t['kept']      = all_t['own_factor'] >= args.own_vol_floor

    # Combined size multiplier = vol_scaling × momentum_lean
    all_t['size_mult'] = all_t['vol_size_mult'] * all_t['lean_mult']

    # TP/SL clip
    all_t['bps_capped'] = all_t['bps'].clip(-cap_bps, cap_bps)
    all_t['net_capped'] = all_t['bps_capped'] / 1e4 * all_t['notional_a']

    # PnL streams
    all_t['net_sc_volsc']      = np.where(all_t['kept'],
                                            all_t['net'] * args.scale * all_t['vol_size_mult'],
                                            0.0)
    all_t['net_sc_volsc_tpsl'] = np.where(all_t['kept'],
                                            all_t['net_capped'] * args.scale * all_t['vol_size_mult'],
                                            0.0)
    all_t['net_sc_leaned']     = np.where(all_t['kept'],
                                            all_t['net_capped'] * args.scale * all_t['size_mult'],
                                            0.0)

    # Per-pair table
    per_pair = all_t.groupby('pair').agg(
        n_trades   =('net', 'count'),
        kept       =('kept', 'sum'),
        forced_bull_legs = ('asset_a', lambda s:
            int(s.iloc[0] in FORCED_BULL) + int(all_t.loc[s.index,'asset_b'].iloc[0] in FORCED_BULL)),
        align_full = ('align_score', lambda s: int((s== 2).sum())),
        align_mix  = ('align_score', lambda s: int((s== 0).sum())),
        align_anti = ('align_score', lambda s: int((s==-2).sum())),
        volsc_net        =('net_sc_volsc',      'sum'),
        volsc_tpsl_net   =('net_sc_volsc_tpsl', 'sum'),
        leaned_net       =('net_sc_leaned',     'sum'),
    ).round(2)
    per_pair['delta_lean_vs_volsctpsl'] = per_pair['leaned_net'] - per_pair['volsc_tpsl_net']
    per_pair = per_pair.sort_values('leaned_net', ascending=False)
    per_pair.to_csv(out / 'per_pair.csv')

    # Basket equity curves
    bas = all_t.set_index(pd.to_datetime(all_t['ts'], utc=True)).sort_index()
    d_volsc      = bas['net_sc_volsc']     .resample('1D').sum()
    d_volsc_tpsl = bas['net_sc_volsc_tpsl'].resample('1D').sum()
    d_leaned     = bas['net_sc_leaned']    .resample('1D').sum()
    sh_volsc      = annualized_sharpe(d_volsc)
    sh_volsc_tpsl = annualized_sharpe(d_volsc_tpsl)
    sh_leaned     = annualized_sharpe(d_leaned)
    c_volsc      = d_volsc     .cumsum()
    c_volsc_tpsl = d_volsc_tpsl.cumsum()
    c_leaned     = d_leaned    .cumsum()

    fig, ax = plt.subplots(figsize=(14, 6))
    ax.plot(c_volsc.index,      c_volsc.values,      color='#888',    linewidth=1.2,
              label=f'vol-scaled (no cap)     NET ${c_volsc.iloc[-1]:+,.0f}  Sh {sh_volsc:+.2f}')
    ax.plot(c_volsc_tpsl.index, c_volsc_tpsl.values, color='#1f77b4', linewidth=1.5,
              label=f'vol-scaled + ±{args.tpsl_pct:.0f}% TP/SL    NET ${c_volsc_tpsl.iloc[-1]:+,.0f}  Sh {sh_volsc_tpsl:+.2f}')
    ax.plot(c_leaned.index,     c_leaned.values,     color='#d62728', linewidth=2.0,
              label=f'+ MOMENTUM LEAN (MA{args.ma_days}d, ZEC/HYPE bull) NET ${c_leaned.iloc[-1]:+,.0f}  Sh {sh_leaned:+.2f}')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.set_title(f'Vol-scaled basket × ±{args.tpsl_pct:.0f}% TP/SL × momentum-lean overlay '
                  f'(MA={args.ma_days}d, ZEC/HYPE forced bullish)')
    ax.set_ylabel(f'Cumulative NET ($ @ {args.scale}× scale)')
    ax.grid(alpha=0.3); ax.legend(loc='upper left')
    ax.xaxis.set_major_locator(mdates.MonthLocator(interval=1))
    ax.xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
    fig.autofmt_xdate()
    plt.tight_layout()
    plt.savefig(out / 'basket_equity.png', dpi=120); plt.close()

    # Lean alignment histogram
    fig, ax = plt.subplots(figsize=(10, 4.5))
    counts = all_t['align_score'].value_counts().sort_index()
    colors = {-2:'#d62728', -1:'#ff9896', 0:'#aaa', 1:'#98df8a', 2:'#2ca02c'}
    ax.bar([str(int(k)) for k in counts.index], counts.values,
              color=[colors.get(int(k),'#888') for k in counts.index])
    ax.set_xlabel('lean alignment score (+2=both legs flow with momentum, -2=both against)')
    ax.set_ylabel('# trades')
    ax.set_title(f'Lean-alignment distribution across {len(all_t)} trades')
    ax.grid(alpha=0.3, axis='y')
    plt.tight_layout()
    plt.savefig(out / 'bps_distribution.png', dpi=120); plt.close()

    # HTML
    def fmt(v): return f'${v:+,.2f}'
    pair_rows = ''.join(
        f'<tr><td>{p}</td>'
        f'<td>{int(r.n_trades)}</td>'
        f'<td>{int(r.kept)}</td>'
        f'<td>{int(r.forced_bull_legs)}</td>'
        f'<td>{int(r.align_full)}</td>'
        f'<td>{int(r.align_mix)}</td>'
        f'<td>{int(r.align_anti)}</td>'
        f'<td class="{"pos" if r.volsc_net      >=0 else "neg"}">{fmt(r.volsc_net)}</td>'
        f'<td class="{"pos" if r.volsc_tpsl_net >=0 else "neg"}">{fmt(r.volsc_tpsl_net)}</td>'
        f'<td class="{"pos" if r.leaned_net     >=0 else "neg"}">{fmt(r.leaned_net)}</td>'
        f'<td class="{"pos" if r.delta_lean_vs_volsctpsl >=0 else "neg"}">{fmt(r.delta_lean_vs_volsctpsl)}</td></tr>'
        for p, r in per_pair.iterrows())

    skip_html = ''.join(f'<li>{p} — {why}</li>' for p, why in skipped_pairs)

    html = f"""<!doctype html>
<html><head><meta charset="utf-8">
<title>Vol-scaled basket × ±{args.tpsl_pct:.0f}% TP/SL × MA-lean</title>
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
section h2 {{ border-bottom: 2px solid #d62728; padding-bottom: 4px; }}
.summary {{ background: #fee; padding: 10px 16px; border-radius: 4px; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>Vol-scaled basket × ±{args.tpsl_pct:.0f}% TP/SL × Momentum Lean</h1>
<div class="summary">
<b>Overlay:</b> trailing-MA (MA={args.ma_days}d) momentum lean on each leg; ZEC and HYPE
forced bullish. Per-trade size multiplier in <code>{{0.0, 0.25, 0.5, 0.75, 1.0}}</code>
mapped from alignment score in <code>{{-2,-1,0,+1,+2}}</code>.<br><br>
<b>Vol-scaled (no cap):</b> <span class="{"pos" if c_volsc.iloc[-1]>=0 else "neg"}">{fmt(c_volsc.iloc[-1])}</span> (Sh {sh_volsc:+.2f})<br>
<b>Vol-scaled + ±{args.tpsl_pct:.0f}% TP/SL:</b> <span class="{"pos" if c_volsc_tpsl.iloc[-1]>=0 else "neg"}">{fmt(c_volsc_tpsl.iloc[-1])}</span> (Sh {sh_volsc_tpsl:+.2f})<br>
<b>+ momentum lean overlay:</b> <span class="{"pos" if c_leaned.iloc[-1]>=0 else "neg"}">{fmt(c_leaned.iloc[-1])}</span> (Sh {sh_leaned:+.2f})<br>
<b>Δ lean vs base:</b> <span class="{"pos" if (c_leaned.iloc[-1]-c_volsc_tpsl.iloc[-1])>=0 else "neg"}">{fmt(c_leaned.iloc[-1]-c_volsc_tpsl.iloc[-1])}</span>
&nbsp;|&nbsp; Δ Sharpe: <b>{sh_leaned - sh_volsc_tpsl:+.2f}</b>
</div>

<section><h2>Basket equity (3 streams)</h2><img src="basket_equity.png"></section>
<section><h2>Lean-alignment distribution</h2><img src="bps_distribution.png"></section>

<section>
<h2>Per-pair</h2>
<table><thead><tr>
<th>pair</th><th>trades</th><th>kept</th><th>forced-bull legs</th>
<th>align +2</th><th>align 0</th><th>align -2</th>
<th>vol-scaled</th><th>+TP/SL</th><th>+lean</th><th>Δ lean</th>
</tr></thead><tbody>{pair_rows}</tbody></table>
</section>

<section><h2>Method notes</h2>
<ul>
  <li><b>Momentum lean</b>: bullish if today's close &gt; trailing N-day MA (today excluded).
      Bearish if below. Computed per leg per trade-day.</li>
  <li><b>Forced bull set</b>: <code>{sorted(FORCED_BULL)}</code> — always +1 regardless of MA.
      Note: HYPE is in this set but NO current pair contains HYPE.</li>
  <li><b>Size weighting</b>: trade size multiplier = vol_scaling × momentum_lean.
      Lean mult ∈ {{1.0, 0.75, 0.5, 0.25, 0.0}} for alignment scores {{+2,+1,0,-1,-2}}.</li>
  <li><b>Skipped pairs (no data)</b>: <ul>{skip_html or '<li>none</li>'}</ul></li>
</ul></section>
</body></html>
"""
    (out / 'index.html').write_text(html)
    headline = {
        'run_id':     out.name,
        'config':     f'vol-scaled basket + ±{args.tpsl_pct:.0f}% TP/SL + MA{args.ma_days}d lean (ZEC/HYPE bull)',
        'strategy':   'analysis',
        'scale':      args.scale,
        'net_usd':    float(all_t['net_capped'].sum()),
        'net_scaled': float(c_leaned.iloc[-1]),
        'sharpe':     float(sh_leaned),
        'max_dd':     float((c_leaned - c_leaned.cummax()).min()),
        'fills':      int(all_t['kept'].sum()) * 2,
        'days':       int(d_leaned.size),
        'trade_rows': int(all_t['kept'].sum()),
        'fees':       0,
        'built_at':   datetime.utcnow().isoformat(timespec='seconds') + 'Z',
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))
    print(f'[mom_lean] vol-scaled no-cap : ${c_volsc.iloc[-1]:+,.0f} (Sh {sh_volsc:+.2f})')
    print(f'[mom_lean] vol-scaled + TP/SL: ${c_volsc_tpsl.iloc[-1]:+,.0f} (Sh {sh_volsc_tpsl:+.2f})')
    print(f'[mom_lean] + momentum lean   : ${c_leaned.iloc[-1]:+,.0f} (Sh {sh_leaned:+.2f})')
    print(f'[mom_lean] alignment counts  : {dict(all_t.align_score.value_counts().sort_index())}')


if __name__ == '__main__':
    main()
