#!/usr/bin/env python3
"""Apply the 2-state HMM gate from deep_regime_analysis across BOTH the
golden period (Jul-Sep 2025) and the stall period (Feb-May 2026).

Goal: confirm the gate
  (a) preserves the bulk of gains in Jul-Sep 2025 (golden), and
  (b) restores positive expectancy in Feb-May 2026 (stall).

Outputs cross-period table + cumulative equity overlay.
"""
from __future__ import annotations
import argparse, json, math, sys
from datetime import datetime
from pathlib import Path

import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import matplotlib.dates as mdates
from scipy import stats

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'trade_labeler'))
from gbn_reader import load_asset_bars  # noqa: E402
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'report'))
from deep_regime_analysis import fit_2state_hmm, viterbi  # type: ignore

SCALE = 20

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

# Periods of interest
GOLDEN_START = pd.Timestamp('2025-07-01', tz='UTC')
GOLDEN_END   = pd.Timestamp('2025-10-01', tz='UTC')
STALL_START  = pd.Timestamp('2026-02-01', tz='UTC')
STALL_END    = pd.Timestamp('2026-05-15', tz='UTC')


def load_trades(csv_path: Path) -> pd.DataFrame:
    df = pd.read_csv(csv_path)
    df['ts']       = pd.to_datetime(df['exit_ts_ns'],  unit='ns', utc=True)
    df['entry_ts'] = pd.to_datetime(df['entry_ts_ns'], unit='ns', utc=True)
    df['day']      = df.entry_ts.dt.normalize()
    a = df['direction'] * (df['exit_px_a_ticks'] - df['entry_px_a_ticks']) \
        * df['tick_size_a'] * df['qty_a_lots'] * df['lot_size_a']
    b = -df['direction'] * (df['exit_px_b_ticks'] - df['entry_px_b_ticks']) \
        * df['tick_size_b'] * df['qty_b_lots'] * df['lot_size_b']
    df['net'] = a + b - df.fee_a_usd - df.fee_b_usd
    df['notional_a'] = df.entry_px_a_ticks * df.tick_size_a * df.qty_a_lots * df.lot_size_a
    df['bps'] = df.net / df.notional_a * 1e4
    df['win'] = df.net > 0
    return df


def period_stats(name, df):
    if df.empty: return dict(period=name, n=0, net_sc=0, win=0, bps=0)
    daily = df.set_index('entry_ts')['net'].sort_index().resample('1D').sum() * SCALE
    sh = (daily.mean() / daily.std(ddof=1) * math.sqrt(365)) if daily.std(ddof=1)>0 else 0
    return dict(period=name, n=int(len(df)), net_sc=float(df.net.sum()*SCALE),
                win=float(df.win.mean()*100), bps=float(df.bps.mean()), sharpe=float(sh))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--out',           required=True)
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    # ---- Load all trades ----
    print('loading trades...')
    rows = []
    for label, (_a, _b, csv) in PAIRS.items():
        p = REPO_ROOT / csv
        if not p.exists(): continue
        df = load_trades(p)
        df['pair'] = label
        rows.append(df)
    trades = pd.concat(rows, ignore_index=True).sort_values('entry_ts').reset_index(drop=True)
    print(f'  {len(trades)} trades across {len(PAIRS)} pairs')

    # ---- Train HMM on |BTC daily ret| over the FULL period ----
    print('loading BTC + training HMM...')
    btc = load_asset_bars(can, 'BTCUSDT')
    btc_close = btc.set_index('ts')['close'].astype(float).resample('1D').last()
    btc_ret = btc_close.pct_change().dropna()
    feat = btc_ret.abs().values * 100   # |daily ret| in %
    mu, sd, A, pi, gamma = fit_2state_hmm(feat, max_iter=100)
    states = viterbi(feat, mu, sd, A, pi)
    state_series = pd.Series(states, index=btc_ret.index, name='state')
    print(f'  state-0 (low)  μ={mu[0]:.2f}%  σ={sd[0]:.2f}')
    print(f'  state-1 (high) μ={mu[1]:.2f}%  σ={sd[1]:.2f}')
    print(f'  A = {A.tolist()}')

    # ---- Tag trades with state ----
    trades['state'] = trades['day'].map(state_series).fillna(-1).astype(int)
    trades['period'] = 'OTHER'
    trades.loc[(trades.entry_ts >= GOLDEN_START) & (trades.entry_ts < GOLDEN_END),  'period'] = 'GOLDEN (Jul-Sep 25)'
    trades.loc[(trades.entry_ts >= STALL_START)  & (trades.entry_ts < STALL_END),   'period'] = 'STALL (Feb-May 26)'

    # ---- Per-period × per-state breakdown ----
    print('per-period stats:')
    print(f"{'variant':<22} {'period':<22} {'n':>5} {'win%':>6} {'bps/trade':>10} {'NET $2k':>9} {'Sharpe':>7}")
    print('-' * 92)
    rows = []
    for period_name in ['GOLDEN (Jul-Sep 25)', 'STALL (Feb-May 26)']:
        sub = trades[trades.period == period_name]
        for variant_name, s in [
            ('BASELINE all',      sub),
            ('HMM gate state 1',  sub[sub.state == 1]),
            ('HMM gate state 0',  sub[sub.state == 0]),
        ]:
            st = period_stats(variant_name, s)
            st['variant'] = variant_name
            st['period']  = period_name
            rows.append(st)
            print(f"{variant_name:<22} {period_name:<22} {st['n']:>5} {st['win']:>5.1f}% {st['bps']:>+9.2f} {st['net_sc']:>+9.0f} {st.get('sharpe',0):>+7.2f}")

    # ---- Per-month, base vs gated ----
    trades['month'] = trades.entry_ts.dt.to_period('M').astype(str)
    base_by_m = trades.groupby('month').net.sum() * SCALE
    gated_by_m = trades[trades.state==1].groupby('month').net.sum() * SCALE
    state0_by_m = trades[trades.state==0].groupby('month').net.sum() * SCALE
    months = sorted(set(base_by_m.index) | set(gated_by_m.index))
    by_month = pd.DataFrame({
        'base':    [base_by_m.get(m,0)  for m in months],
        'gated_1': [gated_by_m.get(m,0) for m in months],
        'state_0': [state0_by_m.get(m,0)for m in months],
    }, index=months)

    print()
    print('Monthly NET ($2k/leg):')
    print(by_month.round(0).to_string())

    # ---- Plot ----
    fig, axes = plt.subplots(2, 1, figsize=(14, 9), gridspec_kw={'height_ratios':[1, 1.4]})
    # Top: monthly bars
    x = np.arange(len(by_month))
    axes[0].bar(x-0.2, by_month['base'].values,    0.4, color='#888',    label='all-state baseline')
    axes[0].bar(x+0.2, by_month['gated_1'].values, 0.4, color='#d62728', label='HMM gate state-1 only')
    axes[0].set_xticks(x); axes[0].set_xticklabels(by_month.index, rotation=45)
    axes[0].axhline(0, color='black', linewidth=0.5)
    axes[0].axvspan(by_month.index.tolist().index('2025-07') - 0.5,
                     by_month.index.tolist().index('2025-09') + 0.5,
                     color='green', alpha=0.10, label='GOLDEN')
    if '2026-02' in by_month.index:
        s = by_month.index.tolist().index('2026-02') - 0.5
        e = (by_month.index.tolist().index('2026-05') if '2026-05' in by_month.index else by_month.index.tolist().index(by_month.index[-1])) + 0.5
        axes[0].axvspan(s, e, color='red', alpha=0.10, label='STALL')
    axes[0].legend(loc='upper left'); axes[0].set_title('Monthly NET PnL: baseline vs HMM state-1 gated')
    axes[0].set_ylabel('NET ($)'); axes[0].grid(alpha=0.3, axis='y')

    # Bottom: cumulative equity curves restricted to the two periods of interest
    def cum(df, label, color, lw=1.5):
        if df.empty: return
        eq = df.sort_values('entry_ts').set_index('entry_ts')['net'].cumsum() * SCALE
        axes[1].plot(eq.index, eq.values, label=f'{label} (NET ${eq.iloc[-1]:+,.0f})',
                       color=color, linewidth=lw)
    base_all = trades.copy()
    gated_all = trades[trades.state == 1].copy()
    cum(base_all,  'baseline all',       '#888',   lw=1.2)
    cum(gated_all, 'HMM gate state-1',   '#d62728', lw=1.8)
    axes[1].axvline(STALL_START, color='red', linestyle='--', alpha=0.6, label='stall start')
    axes[1].axvspan(GOLDEN_START, GOLDEN_END, color='green', alpha=0.10)
    axes[1].axvspan(STALL_START, STALL_END, color='red', alpha=0.10)
    axes[1].axhline(0, color='black', linewidth=0.5)
    axes[1].grid(alpha=0.3); axes[1].legend(loc='upper left')
    axes[1].set_title('Cumulative NET: baseline vs gated, both periods highlighted')
    axes[1].set_ylabel('cumulative $'); axes[1].xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
    plt.tight_layout(); plt.savefig(out / 'basket_equity.png', dpi=110); plt.close()

    # ---- HTML ----
    period_rows_html = ''
    for r in rows:
        cls = 'pos' if r['net_sc'] > 0 else 'neg'
        period_rows_html += (
          f'<tr><td>{r["variant"]}</td><td>{r["period"]}</td>'
          f'<td>{r["n"]}</td><td>{r["win"]:.1f}%</td>'
          f'<td>{r["bps"]:+.2f}</td>'
          f'<td class="{cls}">${r["net_sc"]:+,.0f}</td>'
          f'<td>{r.get("sharpe",0):+.2f}</td></tr>')

    month_rows_html = ''
    for m, r in by_month.iterrows():
        cls_b = 'pos' if r['base']>=0 else 'neg'
        cls_g = 'pos' if r['gated_1']>=0 else 'neg'
        savings = r['gated_1'] - r['base']
        cls_s = 'pos' if savings>=0 else 'neg'
        month_rows_html += (
          f'<tr><td>{m}</td>'
          f'<td class="{cls_b}">${r["base"]:+,.0f}</td>'
          f'<td class="{cls_g}">${r["gated_1"]:+,.0f}</td>'
          f'<td>${r["state_0"]:+,.0f}</td>'
          f'<td class="{cls_s}">${savings:+,.0f}</td></tr>')

    html = f"""<!doctype html><html><head><meta charset="utf-8">
<title>HMM gate — cross-period effect</title>
<style>
body{{font-family:-apple-system,Helvetica,Arial,sans-serif;max-width:1400px;
     margin:20px auto;padding:0 20px;color:#222;}}
img{{max-width:100%;border:1px solid #eee;margin:8px 0;}}
table{{border-collapse:collapse;width:100%;font-size:13px;}}
th,td{{border:1px solid #e0e0e0;padding:6px 10px;text-align:right;
      font-feature-settings:'tnum';}}
th:first-child,td:first-child{{text-align:left;}}
th{{background:#f0f0f0;}}
.pos{{color:#2ca02c;font-weight:600;}}
.neg{{color:#d62728;font-weight:600;}}
section{{margin:28px 0;}} section h2{{border-bottom:2px solid #1f77b4;padding-bottom:4px;}}
.summary{{background:#eef;padding:12px 18px;border-radius:6px;line-height:1.6;}}
a.back{{display:inline-block;padding:6px 12px;background:#f0f0f0;
       border-radius:4px;text-decoration:none;color:#333;}}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>HMM gate — cross-period effect (Jul-Sep 25 vs Feb-May 26)</h1>
<div class="summary">
HMM state-1 = high BTC vol days (μ={mu[1]:.2f}% daily ret, σ={sd[1]:.2f});
state-0 = low (μ={mu[0]:.2f}%, σ={sd[0]:.2f}). Persistence A[1→1]={A[1,1]:.2f}, A[0→0]={A[0,0]:.2f}.
<br><b>Goal:</b> preserve gains in golden period; restore expectancy in stall.
</div>

<section><h2>Periods × variants — net PnL @ $2k/leg</h2>
<table><thead><tr><th>variant</th><th>period</th><th>n</th><th>win%</th>
<th>bps/trade</th><th>NET</th><th>Sharpe</th></tr></thead><tbody>{period_rows_html}</tbody></table>
</section>

<section><h2>Monthly NET — baseline vs gated</h2>
<table><thead><tr><th>month</th><th>baseline NET</th><th>HMM gate s-1</th>
<th>(state-0 only)</th><th>Δ gain vs baseline</th></tr></thead><tbody>{month_rows_html}</tbody></table>
</section>

<section><h2>Visual: monthly + cumulative</h2><img src="basket_equity.png"></section>

<section><h2>How to read it</h2>
<ul>
<li><b>Baseline</b> column = no filter — straight strategy PnL aggregated by month.</li>
<li><b>HMM gate s-1</b> = only trades whose entry day was classified as high-vol regime (state 1).</li>
<li>If gating PRESERVES the GOLDEN bars (≈100% of base) AND turns red STALL bars positive,
    the gate is a real edge restorer. If it CUTS the GOLDEN bars too, the cost is real and we should
    look at a refined gate (3-state HMM, intraday Bayesian).</li>
</ul>
</section>
</body></html>"""
    (out / 'index.html').write_text(html)

    # per-pair csv for inventory
    by_pair_state = trades.groupby(['pair','state'])['net'].agg(['count','sum']).reset_index()
    by_pair_state['net_sc'] = by_pair_state['sum'] * SCALE
    by_pair_state.to_csv(out / 'per_pair.csv', index=False)

    headline = dict(
        run_id=out.name,
        config='HMM gate effect: golden vs stall periods',
        strategy='analysis',
        scale=SCALE, net_usd=0.0, net_scaled=0.0, sharpe=0.0, max_dd=0.0,
        fills=int(len(trades)), days=int(trades.day.nunique()), trade_rows=int(len(trades)),
        fees=0,
        built_at=datetime.utcnow().isoformat(timespec='seconds') + 'Z',
        period_results=rows,
        monthly={m: dict(base=float(r['base']), gated_1=float(r['gated_1']))
                  for m, r in by_month.iterrows()},
    )
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))


if __name__ == '__main__':
    main()
