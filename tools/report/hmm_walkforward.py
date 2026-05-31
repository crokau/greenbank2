#!/usr/bin/env python3
"""Honest walk-forward HMM evaluation.

- TRAIN HMM on the first half of BTC daily returns (no future data).
- Apply Viterbi on the FULL series using fixed TRAIN parameters.
- Score the gated strategy only on the OOS half.
- Compare to a randomized-trade-drop baseline (1000 sims): if HMM-gated
  Sharpe is > 2σ above random-drop, the gate is real.
- Also: in-sample (full-year retrained, original report) for comparison.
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

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'trade_labeler'))
from gbn_reader import load_asset_bars  # noqa: E402
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'report'))
from deep_regime_analysis import fit_2state_hmm, viterbi  # noqa: E402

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

def load_trades(p):
    df = pd.read_csv(p)
    df['ts']       = pd.to_datetime(df['exit_ts_ns'],  unit='ns', utc=True)
    df['entry_ts'] = pd.to_datetime(df['entry_ts_ns'], unit='ns', utc=True)
    df['day']      = df.entry_ts.dt.normalize()
    a = df['direction']*(df['exit_px_a_ticks']-df['entry_px_a_ticks'])*df['tick_size_a']*df['qty_a_lots']*df['lot_size_a']
    b = -df['direction']*(df['exit_px_b_ticks']-df['entry_px_b_ticks'])*df['tick_size_b']*df['qty_b_lots']*df['lot_size_b']
    df['net']      = a + b - df.fee_a_usd - df.fee_b_usd
    df['notional'] = df.entry_px_a_ticks * df.tick_size_a * df.qty_a_lots * df.lot_size_a
    df['bps']      = df.net / df.notional * 1e4
    df['win']      = df.net > 0
    return df

def stats(df, label):
    if df.empty: return dict(label=label, n=0, net=0, win=0, bps=0, sharpe=0)
    daily = df.set_index('entry_ts')['net'].sort_index().resample('1D').sum() * SCALE
    sh = daily.mean()/daily.std(ddof=1)*math.sqrt(365) if daily.std(ddof=1)>0 else 0
    return dict(label=label, n=int(len(df)), net=float(df.net.sum()*SCALE),
                win=float(df.win.mean()*100), bps=float(df.bps.mean()), sharpe=float(sh))

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--out',           required=True)
    args = ap.parse_args()
    can = Path(args.canonical_dir)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    # Load all trades
    print('loading trades...')
    rows = []
    for label, (_a,_b,csv) in PAIRS.items():
        p = REPO_ROOT / csv
        if not p.exists(): continue
        df = load_trades(p); df['pair']=label
        rows.append(df)
    trades = pd.concat(rows, ignore_index=True).sort_values('entry_ts').reset_index(drop=True)
    print(f'  {len(trades)} trades, {trades.day.nunique()} unique days')

    # Load BTC daily returns
    print('loading BTC...')
    btc = load_asset_bars(can, 'BTCUSDT')
    btc_close = btc.set_index('ts')['close'].astype(float).resample('1D').last()
    btc_ret = btc_close.pct_change().dropna()
    feat = btc_ret.abs().values * 100   # |daily ret| %

    # Define split: train on first half, test on second
    n = len(btc_ret)
    split = n // 2
    split_date = btc_ret.index[split]
    train_feat = feat[:split]
    print(f'TRAIN: {btc_ret.index[0].date()} → {btc_ret.index[split-1].date()} ({split} days)')
    print(f'OOS:   {btc_ret.index[split].date()} → {btc_ret.index[-1].date()} ({n-split} days)')

    # In-sample (full-year fit, the original sketchy version)
    mu_is, sd_is, A_is, pi_is, _ = fit_2state_hmm(feat, max_iter=100)
    states_is = viterbi(feat, mu_is, sd_is, A_is, pi_is)

    # Walk-forward: fit on TRAIN only
    mu_wf, sd_wf, A_wf, pi_wf, _ = fit_2state_hmm(train_feat, max_iter=100)
    states_wf = viterbi(feat, mu_wf, sd_wf, A_wf, pi_wf)
    print(f'IS params  μ={mu_is[0]:.2f}/{mu_is[1]:.2f}  σ={sd_is[0]:.2f}/{sd_is[1]:.2f}')
    print(f'WF params  μ={mu_wf[0]:.2f}/{mu_wf[1]:.2f}  σ={sd_wf[0]:.2f}/{sd_wf[1]:.2f}')

    state_is = pd.Series(states_is, index=btc_ret.index)
    state_wf = pd.Series(states_wf, index=btc_ret.index)
    trades['state_is'] = trades['day'].map(state_is).fillna(-1).astype(int)
    trades['state_wf'] = trades['day'].map(state_wf).fillna(-1).astype(int)
    trades['oos'] = trades.entry_ts >= split_date

    # Per-segment stats
    print()
    print(f"{'segment':<32} {'n':>5} {'win%':>5} {'bps':>7} {'NET $2k':>10} {'Sharpe':>7}")
    print('-'*78)
    results = []
    for seg_name, mask in [
        ('IS train (baseline all)',        ~trades.oos),
        ('IS train (IS-HMM gate state1)',  (~trades.oos) & (trades.state_is == 1)),
        ('IS train (WF-HMM gate state1)',  (~trades.oos) & (trades.state_wf == 1)),
        ('OOS test (baseline all)',         trades.oos),
        ('OOS test (IS-HMM gate state1)',   trades.oos & (trades.state_is == 1)),
        ('OOS test (WF-HMM gate state1)',   trades.oos & (trades.state_wf == 1)),
        ('FULL year (baseline)',            pd.Series(True, index=trades.index)),
        ('FULL year (IS-HMM gate state1)',  trades.state_is == 1),
        ('FULL year (WF-HMM gate state1)',  trades.state_wf == 1),
    ]:
        s = stats(trades[mask], seg_name)
        print(f"{seg_name:<32} {s['n']:>5} {s['win']:>4.1f}% {s['bps']:>+6.1f} {s['net']:>+10.0f} {s['sharpe']:>+7.2f}")
        results.append(s)

    # ---- Randomized null baseline: drop trades to match WF-HMM count ----
    print()
    oos_trades = trades[trades.oos].copy()
    keep_n = (oos_trades.state_wf == 1).sum()
    n_oos = len(oos_trades)
    print(f'random null: keeping {keep_n}/{n_oos} oos trades, 1000 sims')
    rng = np.random.default_rng(42)
    sims = []
    for i in range(1000):
        idx = rng.choice(n_oos, size=keep_n, replace=False)
        sub = oos_trades.iloc[idx]
        s = stats(sub, 'sim')
        sims.append((s['net'], s['sharpe']))
    sim_nets = np.array([x[0] for x in sims])
    sim_shs  = np.array([x[1] for x in sims])
    # Compare to actual gated OOS
    actual = stats(oos_trades[oos_trades.state_wf == 1], 'actual_wf_oos')
    z_net = (actual['net'] - sim_nets.mean()) / sim_nets.std(ddof=1)
    z_sh  = (actual['sharpe'] - sim_shs.mean()) / sim_shs.std(ddof=1)
    pct_net = (sim_nets < actual['net']).mean() * 100
    pct_sh  = (sim_shs  < actual['sharpe']).mean() * 100
    print()
    print(f'  RANDOM-DROP NULL (1000 sims, keeping same # trades as HMM)')
    print(f'    NET    mean=${sim_nets.mean():+,.0f}  std=${sim_nets.std(ddof=1):,.0f}')
    print(f'    Sharpe mean={sim_shs.mean():+.2f}     std={sim_shs.std(ddof=1):.2f}')
    print(f'  ACTUAL HMM-WF gated:')
    print(f'    NET    = ${actual["net"]:+,.0f}     ({z_net:+.2f}σ vs null, {pct_net:.0f}-th percentile)')
    print(f'    Sharpe = {actual["sharpe"]:+.2f}    ({z_sh:+.2f}σ vs null, {pct_sh:.0f}-th percentile)')

    null_results = dict(
        sim_n=1000, kept_per_sim=int(keep_n), n_oos=int(n_oos),
        net_mean=float(sim_nets.mean()), net_std=float(sim_nets.std(ddof=1)),
        sharpe_mean=float(sim_shs.mean()), sharpe_std=float(sim_shs.std(ddof=1)),
        actual_net=float(actual['net']), actual_sharpe=float(actual['sharpe']),
        z_net=float(z_net), z_sharpe=float(z_sh),
        pct_net=float(pct_net), pct_sharpe=float(pct_sh),
    )

    # ---- Plot: equity in OOS, baseline vs IS-HMM vs WF-HMM vs random null sample ----
    print('plotting...')
    fig, axes = plt.subplots(2, 1, figsize=(14, 9), sharex=False)

    # Top: OOS cumulative equity — baseline vs IS-HMM vs WF-HMM
    for mask, label, color, lw in [
        (trades.oos, 'baseline OOS', '#888', 1.2),
        (trades.oos & (trades.state_is == 1), 'IS-HMM gate (overfit)', '#1f77b4', 1.6),
        (trades.oos & (trades.state_wf == 1), 'WF-HMM gate (honest)',  '#d62728', 2.0),
    ]:
        sub = trades[mask].sort_values('entry_ts')
        if sub.empty: continue
        eq = sub.set_index('entry_ts')['net'].cumsum() * SCALE
        axes[0].plot(eq.index, eq.values, label=f'{label} (NET ${eq.iloc[-1]:+,.0f})',
                       color=color, linewidth=lw)
    axes[0].axhline(0, color='black', linewidth=0.5)
    axes[0].axvline(split_date, color='red', linestyle='--', alpha=0.5)
    axes[0].set_title(f'OOS cumulative NET — HONEST walk-forward vs in-sample HMM (split {split_date.date()})')
    axes[0].set_ylabel('cumulative $')
    axes[0].grid(alpha=0.3); axes[0].legend(loc='upper left')
    axes[0].xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))

    # Bottom: null distribution histogram
    axes[1].hist(sim_shs, bins=40, color='#888', alpha=0.7,
                    label=f'random-drop Sharpe (1000 sims)')
    axes[1].axvline(actual['sharpe'], color='#d62728', linewidth=3,
                       label=f'WF-HMM Sharpe = {actual["sharpe"]:+.2f}  ({z_sh:+.2f}σ, {pct_sh:.0f}%ile)')
    axes[1].set_title(f'Randomized null: dropping {n_oos-keep_n} random trades to match HMM keep-count')
    axes[1].set_xlabel('Sharpe (annualized)')
    axes[1].set_ylabel('# simulations')
    axes[1].grid(alpha=0.3); axes[1].legend()
    plt.tight_layout(); plt.savefig(out / 'basket_equity.png', dpi=110); plt.close()

    # ---- HTML ----
    def cls(v): return 'pos' if v >= 0 else 'neg'
    table_rows = ''
    for r in results:
        table_rows += (
            f'<tr><td>{r["label"]}</td><td>{r["n"]}</td><td>{r["win"]:.1f}%</td>'
            f'<td>{r["bps"]:+.1f}</td>'
            f'<td class="{cls(r["net"])}">${r["net"]:+,.0f}</td>'
            f'<td>{r["sharpe"]:+.2f}</td></tr>')
    z_cls_net = 'pos' if z_net > 1 else 'neg' if z_net < -1 else 'neutral'
    z_cls_sh  = 'pos' if z_sh  > 1 else 'neg' if z_sh  < -1 else 'neutral'
    html = f"""<!doctype html><html><head><meta charset="utf-8">
<title>HMM gate — honest walk-forward + null test</title>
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
.neutral{{color:#888;}}
section{{margin:28px 0;}} section h2{{border-bottom:2px solid #d62728;padding-bottom:4px;}}
.summary{{background:#fee;padding:14px 18px;border-radius:6px;line-height:1.6;}}
a.back{{display:inline-block;padding:6px 12px;background:#f0f0f0;
       border-radius:4px;text-decoration:none;color:#333;}}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>HMM gate — HONEST walk-forward + random-null test</h1>
<div class="summary">
<b>The skeptical test:</b> earlier the HMM was trained on the full year then applied back — pure in-sample.
Here we (1) train on the FIRST HALF only, (2) freeze params, (3) Viterbi-decode the whole series,
(4) score gating only on the OOS half.<br>
<b>Plus a null test:</b> if I randomly drop the same # of trades the HMM-gate drops, does Sharpe improve
mechanically? If yes, the HMM is no better than random selection.<br><br>
TRAIN: {btc_ret.index[0].date()} → {btc_ret.index[split-1].date()} ({split} days)<br>
OOS:   {btc_ret.index[split].date()} → {btc_ret.index[-1].date()} ({n-split} days)<br><br>
<b>HMM params (IS):</b> μ={mu_is[0]:.2f}/{mu_is[1]:.2f}  σ={sd_is[0]:.2f}/{sd_is[1]:.2f}<br>
<b>HMM params (WF):</b> μ={mu_wf[0]:.2f}/{mu_wf[1]:.2f}  σ={sd_wf[0]:.2f}/{sd_wf[1]:.2f}
</div>

<section><h2>Per-segment stats</h2>
<table><thead><tr><th>segment</th><th>n</th><th>win%</th><th>bps</th>
<th>NET $2k</th><th>Sharpe</th></tr></thead><tbody>{table_rows}</tbody></table>
</section>

<section><h2>Equity curves + null distribution</h2>
<img src="basket_equity.png">
</section>

<section><h2>Randomized null verdict</h2>
<table>
<tr><th>metric</th><th>random null mean</th><th>null std</th>
<th>actual WF-HMM</th><th>z-score</th><th>percentile</th></tr>
<tr><td>NET</td>
<td>${null_results['net_mean']:+,.0f}</td>
<td>${null_results['net_std']:,.0f}</td>
<td class="{cls(null_results['actual_net'])}">${null_results['actual_net']:+,.0f}</td>
<td class="{z_cls_net}">{null_results['z_net']:+.2f}σ</td>
<td>{null_results['pct_net']:.0f}-th</td></tr>
<tr><td>Sharpe</td>
<td>{null_results['sharpe_mean']:+.2f}</td>
<td>{null_results['sharpe_std']:.2f}</td>
<td>{null_results['actual_sharpe']:+.2f}</td>
<td class="{z_cls_sh}">{null_results['z_sharpe']:+.2f}σ</td>
<td>{null_results['pct_sharpe']:.0f}-th</td></tr>
</table>
<p><b>Reading the null:</b> if WF-HMM Sharpe is at percentile &gt;95 (z &gt; 1.65), the gate is statistically
significant. If it sits near the 50th percentile, it's no better than random selection.</p>
</section>

</body></html>"""
    (out / 'index.html').write_text(html)

    pd.DataFrame(results).to_csv(out / 'per_pair.csv', index=False)
    headline = dict(
        run_id=out.name,
        config='HMM gate honest walk-forward + null test',
        strategy='analysis',
        scale=SCALE, net_usd=0.0, net_scaled=0.0,
        sharpe=float(actual['sharpe']),
        max_dd=0.0,
        fills=int(len(trades)), days=int(trades.day.nunique()),
        trade_rows=int(len(trades)), fees=0,
        built_at=datetime.utcnow().isoformat(timespec='seconds') + 'Z',
        segments=results, null=null_results,
    )
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))


if __name__ == '__main__':
    main()
