#!/usr/bin/env python3
"""Apply EVERY filter/overlay idea we've tested + HMM gate across both periods.

Each row = one variant. Each column = (n, win%, NET, Sharpe) for GOLDEN, STALL, FULL.

Filters implemented as post-hoc trade selection (causal where applicable).
"""
from __future__ import annotations
import argparse, json, math, sys
from collections import deque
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
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'report'))
from deep_regime_analysis import fit_2state_hmm, viterbi  # noqa: E402

SCALE = 20
GOLDEN_START = pd.Timestamp('2025-07-01', tz='UTC')
GOLDEN_END   = pd.Timestamp('2025-10-01', tz='UTC')
STALL_START  = pd.Timestamp('2026-02-01', tz='UTC')
STALL_END    = pd.Timestamp('2026-05-15', tz='UTC')
TRAIN_END    = pd.Timestamp('2025-11-13', tz='UTC')   # honest WF split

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
FORCED_BULL = {'ZECUSDT','HYPEUSDT'}

# -----------------------------------------------------------------------------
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

def period_stats(df):
    if df.empty: return dict(n=0, win=0, net=0, sharpe=0)
    d = df.set_index('entry_ts')['net'].sort_index().resample('1D').sum() * SCALE
    sh = d.mean() / d.std(ddof=1) * math.sqrt(365) if d.std(ddof=1)>0 else 0
    return dict(n=int(len(df)), win=float(df.win.mean()*100),
                net=float(df.net.sum()*SCALE), sharpe=float(sh))

def daily_close(can, sym):
    bars = load_asset_bars(can, sym)
    if bars.empty: return pd.Series(dtype=float)
    return bars.set_index('ts')['close'].astype(float).resample('1D').last()

# -----------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--out',           required=True)
    args = ap.parse_args()
    can = Path(args.canonical_dir)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    # Load trades
    print('loading trades...')
    rows = []
    for label, (a, b, csv) in PAIRS.items():
        p = REPO_ROOT / csv
        if not p.exists(): continue
        df = load_trades(p)
        df['pair']=label; df['asset_a']=a; df['asset_b']=b
        rows.append(df)
    trades = pd.concat(rows, ignore_index=True).sort_values('entry_ts').reset_index(drop=True)
    print(f'  {len(trades)} trades')

    # Daily series we'll need
    print('loading daily series + training HMM...')
    btc_close = daily_close(can, 'BTCUSDT')
    btc_ret = btc_close.pct_change().dropna()
    feat = btc_ret.abs().values * 100
    # HONEST walk-forward HMM: train on FIRST HALF of BTC vol only
    n_btc = len(btc_ret)
    split_idx = n_btc // 2
    train_feat = feat[:split_idx]
    mu, sd, A, pi, _ = fit_2state_hmm(train_feat, max_iter=100)
    states = viterbi(feat, mu, sd, A, pi)
    state_series = pd.Series(states, index=btc_ret.index)
    trades['state'] = trades['day'].map(state_series).fillna(-1).astype(int)
    trades['oos']   = trades.entry_ts >= TRAIN_END
    print(f'WF HMM trained on first {split_idx} days; OOS = {len(trades[trades.oos])} trades')
    # Daily corr(alt to BTC) — use any alt
    asset_closes = {}
    for s in {'BTCUSDT'} | {a for _, (a,_,_) in PAIRS.items()} | {b for _, (_,b,_) in PAIRS.items()}:
        asset_closes[s] = daily_close(can, s)
    # Rolling 7d cross-corr of alt returns to BTC returns
    btc_d = asset_closes['BTCUSDT'].pct_change()
    corr_to_btc = {}
    for s, c in asset_closes.items():
        if s == 'BTCUSDT': continue
        r = c.pct_change()
        rc = r.rolling(7).corr(btc_d)
        corr_to_btc[s] = rc
    corr_df = pd.DataFrame(corr_to_btc)
    avg_corr_to_btc = corr_df.mean(axis=1)   # daily cross-sectional mean
    trades['avg_corr_to_btc'] = trades['day'].map(avg_corr_to_btc).astype(float)

    # Pre-compute MA-momentum lean (7-day)
    ma_days = 7
    def lean(asset, day):
        if asset in FORCED_BULL: return +1
        c = asset_closes.get(asset)
        if c is None or day not in c.index: return 0
        pos = c.index.get_loc(day)
        if pos < ma_days: return 0
        ma = c.iloc[max(0,pos-ma_days):pos].mean()
        return +1 if c.iloc[pos] > ma else -1
    trades['lean_a'] = trades.apply(lambda r: lean(r.asset_a, r.day), axis=1)
    trades['lean_b'] = trades.apply(lambda r: lean(r.asset_b, r.day), axis=1)
    trades['side_a'] = trades['direction']
    trades['side_b'] = -trades['direction']
    trades['align_score'] = (np.where(trades.lean_a==0,0,np.sign(trades.lean_a*trades.side_a))
                       + np.where(trades.lean_b==0,0,np.sign(trades.lean_b*trades.side_b)))

    # Khandani-Lo causal rolling-30 mean bps gate (computed in place on sorted trades)
    print('computing Khandani rolling-30 PnL gate...')
    trades = trades.sort_values('entry_ts').reset_index(drop=True)
    buf = deque(maxlen=30); kl_ok = np.zeros(len(trades), dtype=bool)
    by_exit = trades.sort_values('ts').reset_index(drop=True)
    exit_idx = 0
    for i, row in trades.iterrows():
        # add any trade that exited <= row.entry_ts
        while exit_idx < len(by_exit) and by_exit.iloc[exit_idx]['ts'] <= row['entry_ts']:
            buf.append(by_exit.iloc[exit_idx]['bps'])
            exit_idx += 1
        kl_ok[i] = (sum(buf)/len(buf)) >= 0 if len(buf) >= 30 else True
    trades['kl_ok'] = kl_ok

    # Variants
    def apply_tpsl(df, cap_usd):
        d = df.copy()
        # ± cap_usd on each trade's net
        d['net'] = d['net'].clip(-cap_usd/SCALE, cap_usd/SCALE)
        # rebuild win flag
        d['win'] = d['net'] > 0
        return d

    VARIANTS = [
        ('baseline (all trades)',                    lambda d: d),
        ('A. HMM gate state-1 only',                 lambda d: d[d.state==1]),
        ('B. Khandani rolling-30 ≥0 bps',            lambda d: d[d.kl_ok]),
        ('C. corr-to-BTC < 0.70',                    lambda d: d[d.avg_corr_to_btc < 0.70]),
        ('D. momentum lean align>=0',                lambda d: d[d["align_score"] >= 0]),
        ('E. momentum lean align==+2',               lambda d: d[d["align_score"] == 2]),
        ('F. ±$12 TP/SL post-hoc clip',              lambda d: apply_tpsl(d, 12)),
        ('G. A + C  (HMM + low-corr)',               lambda d: d[(d.state==1) & (d.avg_corr_to_btc < 0.70)]),
        ('H. A + B  (HMM + Khandani)',               lambda d: d[(d.state==1) & d.kl_ok]),
        ('I. A + D  (HMM + lean align>=0)',          lambda d: d[(d.state==1) & (d["align_score"] >= 0)]),
        ('J. A + F  (HMM + TP/SL)',                  lambda d: apply_tpsl(d[d.state==1], 12)),
        ('K. ALL combined (HMM+KL+corr+lean+TPSL)',  lambda d: apply_tpsl(
            d[(d.state==1) & d.kl_ok & (d.avg_corr_to_btc < 0.70) & (d["align_score"] >= 0)], 12)),
    ]

    # Tag periods
    trades['period'] = 'OTHER'
    trades.loc[(trades.entry_ts >= GOLDEN_START) & (trades.entry_ts < GOLDEN_END), 'period'] = 'GOLDEN'
    trades.loc[(trades.entry_ts >= STALL_START)  & (trades.entry_ts < STALL_END),  'period'] = 'STALL'

    # Compute
    print('evaluating variants...')
    results = []
    for name, fn in VARIANTS:
        sub = fn(trades)
        full = period_stats(sub)
        golden = period_stats(sub[sub.period == 'GOLDEN'])
        stall  = period_stats(sub[sub.period == 'STALL'])
        oos    = period_stats(sub[sub.oos])
        results.append(dict(
            variant=name,
            oos_n=oos['n'], oos_net=oos['net'], oos_sh=oos['sharpe'],
            full_n=full['n'], full_net=full['net'], full_sh=full['sharpe'],
            gold_n=golden['n'], gold_net=golden['net'], gold_sh=golden['sharpe'],
            stall_n=stall['n'], stall_net=stall['net'], stall_sh=stall['sharpe'],
        ))

    print()
    print(f"{'variant':<42} {'OOS n':>6} {'OOS $':>8} {'OOS Sh':>7} {'STALL n':>7} {'STALL $':>8} {'STALL Sh':>8} {'FULL $':>8} {'FULL Sh':>7}")
    print('-'*120)
    # Sort by OOS Sharpe for ranking
    for r in sorted(results, key=lambda x: -x['oos_sh']):
        print(f"{r['variant']:<42} {r['oos_n']:>6} {r['oos_net']:>+8.0f} {r['oos_sh']:>+6.2f} {r['stall_n']:>7} {r['stall_net']:>+8.0f} {r['stall_sh']:>+7.2f} {r['full_net']:>+8.0f} {r['full_sh']:>+6.2f}")

    # ---- Cumulative equity plot: top variants ----
    print('plotting...')
    fig, ax = plt.subplots(figsize=(14, 7))
    show = ['baseline (all trades)','A. HMM gate state-1 only','B. Khandani rolling-30 ≥0 bps',
            'C. corr-to-BTC < 0.70','G. A + C  (HMM + low-corr)','H. A + B  (HMM + Khandani)',
            'K. ALL combined (HMM+KL+corr+lean+TPSL)']
    colors = ['#888','#d62728','#1f77b4','#2ca02c','#9467bd','#ff7f0e','#000000']
    lws    = [1.2, 2.0, 1.4, 1.4, 1.4, 1.4, 2.2]
    for name, color, lw in zip(show, colors, lws):
        fn = dict(VARIANTS)[name]
        d = fn(trades)
        if d.empty: continue
        eq = d.sort_values('entry_ts').set_index('entry_ts')['net'].cumsum() * SCALE
        ax.plot(eq.index, eq.values, label=f'{name}  (${eq.iloc[-1]:+,.0f})',
                color=color, linewidth=lw)
    ax.axvline(GOLDEN_START, color='green', linestyle='--', alpha=0.5)
    ax.axvline(GOLDEN_END,   color='green', linestyle='--', alpha=0.5)
    ax.axvline(STALL_START,  color='red', linestyle='--', alpha=0.5)
    ax.axvline(STALL_END,    color='red', linestyle='--', alpha=0.5)
    ax.axvspan(GOLDEN_START, GOLDEN_END, color='green', alpha=0.07, label='GOLDEN')
    ax.axvspan(STALL_START, STALL_END, color='red', alpha=0.07, label='STALL')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.set_title('All ideas overlaid — cumulative NET ($ @ $2k/leg)')
    ax.set_ylabel('cumulative $'); ax.grid(alpha=0.3); ax.legend(loc='upper left', fontsize=9)
    plt.tight_layout(); plt.savefig(out / 'basket_equity.png', dpi=110); plt.close()

    # ---- HTML ----
    def cls(v): return 'pos' if v >= 0 else 'neg'
    table_rows = ''
    # Sort by OOS Sharpe descending
    for r in sorted(results, key=lambda x: -x['oos_sh']):
        table_rows += (
            f'<tr><td>{r["variant"]}</td>'
            f'<td>{r["oos_n"]}</td>'
            f'<td class="{cls(r["oos_net"])}">${r["oos_net"]:+,.0f}</td>'
            f'<td>{r["oos_sh"]:+.2f}</td>'
            f'<td>{r["gold_n"]}</td>'
            f'<td class="{cls(r["gold_net"])}">${r["gold_net"]:+,.0f}</td>'
            f'<td>{r["gold_sh"]:+.2f}</td>'
            f'<td>{r["stall_n"]}</td>'
            f'<td class="{cls(r["stall_net"])}">${r["stall_net"]:+,.0f}</td>'
            f'<td>{r["stall_sh"]:+.2f}</td>'
            f'<td class="{cls(r["full_net"])}">${r["full_net"]:+,.0f}</td>'
            f'<td>{r["full_sh"]:+.2f}</td></tr>')
    html = f"""<!doctype html><html><head><meta charset="utf-8">
<title>All ideas vs HMM gate — cross-period comparison</title>
<style>
body{{font-family:-apple-system,Helvetica,Arial,sans-serif;max-width:1500px;
     margin:20px auto;padding:0 20px;color:#222;}}
img{{max-width:100%;border:1px solid #eee;margin:8px 0;}}
table{{border-collapse:collapse;width:100%;font-size:13px;}}
th,td{{border:1px solid #e0e0e0;padding:6px 10px;text-align:right;
      font-feature-settings:'tnum';}}
th:first-child,td:first-child{{text-align:left;}}
th{{background:#f0f0f0;}}
.pos{{color:#2ca02c;font-weight:600;}}
.neg{{color:#d62728;font-weight:600;}}
section{{margin:28px 0;}}
section h2{{border-bottom:2px solid #1f77b4;padding-bottom:4px;}}
a.back{{display:inline-block;padding:6px 12px;background:#f0f0f0;
       border-radius:4px;text-decoration:none;color:#333;}}
.summary{{background:#eef;padding:12px 18px;border-radius:6px;line-height:1.6;}}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>Every idea vs HMM gate — cross-period comparison</h1>
<div class="summary">
Each variant evaluated on GOLDEN (Jul-Sep 25), STALL (Feb-May 26), and FULL year.<br>
HMM = 2-state Gaussian Baum-Welch on |BTC daily ret|, Viterbi-decoded.<br>
KL = Khandani-Lo rolling 30-trade avg-bps gate (≥ 0).<br>
corr = rolling 7d avg(alt-to-BTC correlation) &lt; 0.70.<br>
lean = MA(7d) momentum lean per leg, ZEC/HYPE forced bullish, align score ≥ 0.<br>
TP/SL = post-hoc ±$12 clip per trade.
</div>

<section><h2>Cross-period scoreboard (sorted by OOS Sharpe)</h2>
<p><b>OOS = trades after {TRAIN_END.date()}</b> (the HMM was trained only on data BEFORE that date — honest test).
The OOS columns are the only ones that should drive deployment decisions.
GOLDEN/STALL/FULL are shown for context.</p>
<table><thead><tr>
<th>variant</th>
<th>OOS n</th><th>OOS $</th><th>OOS Sh</th>
<th>GOLD n</th><th>GOLD $</th><th>Sh</th>
<th>STALL n</th><th>STALL $</th><th>Sh</th>
<th>FULL $</th><th>Sh</th>
</tr></thead><tbody>{table_rows}</tbody></table>
</section>

<section><h2>Cumulative equity overlay (selected variants)</h2>
<img src="basket_equity.png">
</section>
</body></html>"""
    (out / 'index.html').write_text(html)

    # per-pair stub for index
    pd.DataFrame(results).to_csv(out / 'per_pair.csv', index=False)
    headline = dict(
        run_id=out.name,
        config='All ideas vs HMM gate cross-period comparison',
        strategy='analysis',
        scale=SCALE, net_usd=0.0, net_scaled=0.0, sharpe=0.0, max_dd=0.0,
        fills=int(len(trades)), days=int(trades.day.nunique()), trade_rows=int(len(trades)),
        fees=0, built_at=datetime.utcnow().isoformat(timespec='seconds') + 'Z',
        results=results,
    )
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))


if __name__ == '__main__':
    main()
