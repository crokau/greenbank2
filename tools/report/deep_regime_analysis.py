#!/usr/bin/env python3
"""Deep multi-angle analysis of why the strategy stalls Feb-Mar 2026.

Tests 10 hypotheses + builds a HMM regime model to gate trades.
Outputs HTML report with all plots.

Angles tested:
  1. Volatility regime shift (pre/post Feb 1)
  2. Cross-asset correlation regime
  3. Spread mean-reversion half-life (Ornstein-Uhlenbeck fit)
  4. Hurst exponent / variance ratio (Lo-MacKinlay)
  5. BTC dominance / macro regime
  6. z-score distribution stability
  7. Per-trade hit-rate evolution
  8. Time-of-day & day-of-week PnL drift
  9. Volume / liquidity decay
 10. HMM regime gate (2-state Gaussian, Viterbi)

For #10, applies state inference back to trades and measures Sharpe lift.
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
from scipy import stats
from scipy.optimize import minimize_scalar

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'trade_labeler'))
from gbn_reader import load_asset_bars  # noqa: E402

SCALE = 20
MIN_PER_YEAR = 365 * 24 * 60
SPLIT_DATE = pd.Timestamp('2026-02-01', tz='UTC')   # "stall" cutoff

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

ALL_SYMBOLS = sorted({s for _, (a, b, _) in PAIRS.items() for s in (a, b)} | {'BTCUSDT'})

# ---------------------------------------------------------------------------
# Data loading
# ---------------------------------------------------------------------------
def load_minute_returns(canonical_dir: Path, sym: str) -> pd.Series:
    bars = load_asset_bars(canonical_dir, sym)
    if bars.empty:
        return pd.Series(dtype=float)
    s = bars.set_index('ts')['close'].astype(float)
    return np.log(s).diff().clip(-0.2, 0.2).dropna()

def load_minute_closes(canonical_dir: Path, sym: str) -> pd.Series:
    bars = load_asset_bars(canonical_dir, sym)
    if bars.empty:
        return pd.Series(dtype=float)
    return bars.set_index('ts')['close'].astype(float)

def load_trades(csv_path: Path) -> pd.DataFrame:
    df = pd.read_csv(csv_path)
    df['ts']       = pd.to_datetime(df['exit_ts_ns'],  unit='ns', utc=True)
    df['entry_ts'] = pd.to_datetime(df['entry_ts_ns'], unit='ns', utc=True)
    df['day']      = df.entry_ts.dt.normalize()
    df['hour']     = df.entry_ts.dt.hour
    df['dow']      = df.entry_ts.dt.day_name()
    df['month']    = df.entry_ts.dt.to_period('M').astype(str)
    a = df['direction'] * (df['exit_px_a_ticks'] - df['entry_px_a_ticks']) \
        * df['tick_size_a'] * df['qty_a_lots'] * df['lot_size_a']
    b = -df['direction'] * (df['exit_px_b_ticks'] - df['entry_px_b_ticks']) \
        * df['tick_size_b'] * df['qty_b_lots'] * df['lot_size_b']
    df['net']      = a + b - df.fee_a_usd - df.fee_b_usd
    df['notional'] = df.entry_px_a_ticks * df.tick_size_a * df.qty_a_lots * df.lot_size_a
    df['bps']      = df.net / df.notional * 1e4
    df['hold_min'] = (df.exit_ts_ns - df.entry_ts_ns) / 1e9 / 60
    df['win']      = df.net > 0
    df['preFeb']   = df.entry_ts < SPLIT_DATE
    return df

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
def variance_ratio(rets: np.ndarray, q: int) -> float:
    """Lo-MacKinlay VR(q). < 1 = mean-reverting, > 1 = trending, = 1 = random walk."""
    n = len(rets) - (len(rets) % q)
    if n < q*4: return np.nan
    r = rets[:n]
    var1 = r.var(ddof=1)
    rq   = r.reshape(-1, q).sum(axis=1)
    varq = rq.var(ddof=1) / q
    return varq / var1 if var1 > 0 else np.nan

def hurst_rs(rets: np.ndarray, max_lag: int = 60) -> float:
    """Rescaled-range Hurst estimate. 0.5=random walk, <0.5=MR, >0.5=trend."""
    if len(rets) < max_lag * 4: return np.nan
    lags = np.unique(np.round(np.logspace(0.5, np.log10(max_lag), 12)).astype(int))
    rs = []
    for lag in lags:
        chunks = len(rets) // lag
        if chunks < 4: continue
        rng = []
        for i in range(chunks):
            seg = rets[i*lag:(i+1)*lag]
            cs = (seg - seg.mean()).cumsum()
            r = (cs.max() - cs.min()) / (seg.std(ddof=1) + 1e-12)
            rng.append(r)
        rs.append((lag, np.mean(rng)))
    if len(rs) < 3: return np.nan
    lag_arr = np.log(np.array([x[0] for x in rs]))
    rs_arr  = np.log(np.array([x[1] for x in rs]))
    slope, _, _, _, _ = stats.linregress(lag_arr, rs_arr)
    return slope

def ou_half_life(spread: np.ndarray) -> float:
    """Fit Δs_t = -θ·s_{t-1} + ε  →  half-life = ln(2) / θ."""
    if len(spread) < 100: return np.nan
    ds = np.diff(spread)
    s  = spread[:-1] - spread.mean()
    mask = np.isfinite(ds) & np.isfinite(s)
    ds, s = ds[mask], s[mask]
    if len(s) < 50 or s.var() == 0: return np.nan
    theta = -np.cov(ds, s, ddof=1)[0,1] / s.var()
    if theta <= 0: return np.inf
    return math.log(2) / theta

def rolling_pearson(a: pd.Series, b: pd.Series, window: int) -> pd.Series:
    """Rolling correlation."""
    a, b = a.align(b, join='inner')
    return a.rolling(window).corr(b)

# ---------------------------------------------------------------------------
# 2-state Gaussian HMM trained via Baum-Welch (simple, no library)
# ---------------------------------------------------------------------------
def fit_2state_hmm(x: np.ndarray, max_iter: int = 60, tol: float = 1e-5):
    """Tiny 2-state Gaussian HMM. Returns (mu, sigma, A, pi, gamma).
       x is a 1-D observation series."""
    x = np.asarray(x, dtype=float)
    n = len(x)
    # init: state 0 = low-vol (mean+vol of lower half), state 1 = high-vol
    sx = np.sort(x)
    mu = np.array([sx[:n//2].mean(), sx[n//2:].mean()])
    sd = np.array([sx[:n//2].std() + 1e-6, sx[n//2:].std() + 1e-6])
    A  = np.array([[0.95, 0.05], [0.05, 0.95]])
    pi = np.array([0.5, 0.5])

    def emit(t, k):
        return stats.norm.pdf(x[t], mu[k], sd[k]) + 1e-300

    prev_ll = -np.inf
    for it in range(max_iter):
        # Forward
        alpha = np.zeros((n, 2))
        c     = np.zeros(n)
        alpha[0] = pi * np.array([emit(0,k) for k in range(2)])
        c[0] = alpha[0].sum(); alpha[0] /= c[0]
        for t in range(1, n):
            alpha[t] = (alpha[t-1] @ A) * np.array([emit(t,k) for k in range(2)])
            c[t] = alpha[t].sum(); alpha[t] /= max(c[t], 1e-300)
        ll = np.log(c + 1e-300).sum()
        # Backward
        beta = np.zeros((n, 2)); beta[-1] = 1.0
        for t in range(n-2, -1, -1):
            beta[t] = A @ (np.array([emit(t+1,k) for k in range(2)]) * beta[t+1])
            beta[t] /= max(beta[t].sum(), 1e-300)
        # Posterior gamma
        gamma = alpha * beta
        gamma /= gamma.sum(axis=1, keepdims=True) + 1e-300
        # Xi
        xi = np.zeros((n-1, 2, 2))
        for t in range(n-1):
            for i in range(2):
                for j in range(2):
                    xi[t,i,j] = alpha[t,i] * A[i,j] * emit(t+1,j) * beta[t+1,j]
            xi[t] /= max(xi[t].sum(), 1e-300)
        # M-step
        pi = gamma[0]
        A_new = xi.sum(axis=0) / (gamma[:-1].sum(axis=0)[:,None] + 1e-300)
        mu_new = (gamma * x[:,None]).sum(axis=0) / (gamma.sum(axis=0) + 1e-300)
        var_new = (gamma * (x[:,None] - mu_new)**2).sum(axis=0) / (gamma.sum(axis=0) + 1e-300)
        sd_new = np.sqrt(np.maximum(var_new, 1e-12))
        A, mu, sd = A_new, mu_new, sd_new
        if abs(ll - prev_ll) < tol: break
        prev_ll = ll
    # Force state 0 = LOW vol, state 1 = HIGH vol by mu ordering
    if mu[0] > mu[1]:
        mu = mu[::-1]; sd = sd[::-1]
        A = A[::-1,::-1]; pi = pi[::-1]
        gamma = gamma[:,::-1]
    return mu, sd, A, pi, gamma

def viterbi(x, mu, sd, A, pi):
    n = len(x)
    log_pi = np.log(pi + 1e-300)
    log_A  = np.log(A + 1e-300)
    delta = np.zeros((n, 2))
    psi   = np.zeros((n, 2), dtype=int)
    log_emit = lambda t, k: stats.norm.logpdf(x[t], mu[k], sd[k])
    for k in range(2):
        delta[0,k] = log_pi[k] + log_emit(0, k)
    for t in range(1, n):
        for k in range(2):
            scores = delta[t-1] + log_A[:,k]
            psi[t,k]   = scores.argmax()
            delta[t,k] = scores.max() + log_emit(t, k)
    path = np.zeros(n, dtype=int)
    path[-1] = delta[-1].argmax()
    for t in range(n-2, -1, -1):
        path[t] = psi[t+1, path[t+1]]
    return path

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--canonical-dir', required=True)
    ap.add_argument('--out',           required=True)
    args = ap.parse_args()

    can = Path(args.canonical_dir)
    out = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    findings: list[dict] = []

    # =================================================================
    # Load: prices, returns, trades
    # =================================================================
    print('[1] loading minute-bar returns + closes...')
    rets, closes = {}, {}
    for s in ALL_SYMBOLS:
        rets[s]   = load_minute_returns(can, s)
        closes[s] = load_minute_closes(can, s)
        print(f'   {s}: {len(rets[s])} return bars')

    print('[2] loading per-pair trade CSVs...')
    all_trades = []
    for label, (a, b, csv) in PAIRS.items():
        p = REPO_ROOT / csv
        if not p.exists():
            print(f'   {label}: missing'); continue
        df = load_trades(p)
        df['pair'] = label; df['asset_a'] = a; df['asset_b'] = b
        all_trades.append(df)
    trades = pd.concat(all_trades, ignore_index=True).sort_values('entry_ts').reset_index(drop=True)
    print(f'   {len(trades)} trades across {len(PAIRS)} pairs')

    # =================================================================
    # ANGLE 1 — Vol regime shift
    # =================================================================
    print('[A1] vol regime...')
    vol_by_sym = {}
    for s in ALL_SYMBOLS:
        if len(rets[s]) < 1000: continue
        rv = rets[s].rolling(60*24, min_periods=60*4).std() * math.sqrt(MIN_PER_YEAR)
        vol_by_sym[s] = rv.resample('1D').mean().dropna()
    # Cross-symbol median daily vol over time
    vol_df = pd.DataFrame(vol_by_sym)
    cross_median_vol = vol_df.median(axis=1)
    pre  = cross_median_vol[cross_median_vol.index <  SPLIT_DATE]
    post = cross_median_vol[cross_median_vol.index >= SPLIT_DATE]
    t_stat, p_val = stats.ttest_ind(pre.dropna(), post.dropna(), equal_var=False)
    findings.append(dict(
        angle='1. Vol regime',
        hypothesis='Vol declines post-Feb → smaller signals, MR weaker',
        pre_mean=float(pre.mean()), post_mean=float(post.mean()),
        delta_pct=float((post.mean()/pre.mean()-1)*100),
        t_stat=float(t_stat), p_value=float(p_val),
        verdict='SUPPORTED' if (p_val < 0.01 and post.mean() < pre.mean()) else
                'REFUTED'  if (p_val < 0.01 and post.mean() > pre.mean()) else
                'INCONCLUSIVE',
    ))
    # Plot
    fig, ax = plt.subplots(figsize=(12, 4.5))
    cross_median_vol.plot(ax=ax, color='#1f77b4')
    ax.axvline(SPLIT_DATE, color='red', linestyle='--', label='Feb 1, 2026')
    ax.axhline(pre.mean(), color='gray', linestyle=':', alpha=0.6,
                  label=f'pre mean {pre.mean():.2f}')
    ax.axhline(post.mean(), color='black', linestyle=':', alpha=0.6,
                  label=f'post mean {post.mean():.2f}')
    ax.set_title('A1: Cross-asset median annualized realized vol (24h rolling)')
    ax.set_ylabel('annualized RV'); ax.grid(alpha=0.3); ax.legend()
    plt.tight_layout(); plt.savefig(out / 'a1_vol_regime.png', dpi=110); plt.close()

    # =================================================================
    # ANGLE 2 — Cross-asset correlation regime
    # =================================================================
    print('[A2] correlation regime...')
    # Rolling cross-sectional avg correlation (with BTC)
    btc_r = rets['BTCUSDT'].resample('1H').sum()
    corr_by_sym = {}
    for s in ALL_SYMBOLS:
        if s == 'BTCUSDT' or len(rets[s]) < 1000: continue
        r = rets[s].resample('1H').sum()
        c = rolling_pearson(r, btc_r, 24*7)   # 1-week rolling
        corr_by_sym[s] = c
    corr_df = pd.DataFrame(corr_by_sym).resample('1D').mean()
    avg_corr_to_btc = corr_df.mean(axis=1)
    pre  = avg_corr_to_btc[avg_corr_to_btc.index <  SPLIT_DATE]
    post = avg_corr_to_btc[avg_corr_to_btc.index >= SPLIT_DATE]
    t_stat, p_val = stats.ttest_ind(pre.dropna(), post.dropna(), equal_var=False)
    findings.append(dict(
        angle='2. Cross-asset correlation to BTC',
        hypothesis='Alts decouple from BTC post-Feb → more idiosyncratic → MORE MR (this should HELP)',
        pre_mean=float(pre.mean()), post_mean=float(post.mean()),
        delta_pct=float((post.mean()/pre.mean()-1)*100),
        t_stat=float(t_stat), p_value=float(p_val),
        verdict='HIGH-CORR REGIME (bad for MR)' if (p_val < 0.05 and post.mean() > pre.mean()) else
                'DECOUPLED'                       if (p_val < 0.05 and post.mean() < pre.mean()) else
                'INCONCLUSIVE',
    ))
    fig, ax = plt.subplots(figsize=(12, 4.5))
    avg_corr_to_btc.plot(ax=ax, color='#2ca02c')
    ax.axvline(SPLIT_DATE, color='red', linestyle='--', label='Feb 1, 2026')
    ax.axhline(pre.mean(), color='gray', linestyle=':', alpha=0.6)
    ax.axhline(post.mean(), color='black', linestyle=':', alpha=0.6)
    ax.set_title('A2: Avg alt-to-BTC rolling 1w correlation (daily)')
    ax.set_ylabel('correlation'); ax.grid(alpha=0.3); ax.legend()
    plt.tight_layout(); plt.savefig(out / 'a2_correlation.png', dpi=110); plt.close()

    # =================================================================
    # ANGLE 3 — Spread half-life (OU mean-reversion speed)
    # =================================================================
    print('[A3] OU spread half-lives...')
    hl_rows = []
    for label, (a, b, _) in PAIRS.items():
        if a not in closes or b not in closes: continue
        # 1-min spread = log(A) - log(B). Use 30-day rolling windows pre vs post.
        cA = np.log(closes[a].astype(float))
        cB = np.log(closes[b].astype(float))
        cA, cB = cA.align(cB, join='inner')
        spr = (cA - cB).dropna()
        pre_spr  = spr[spr.index <  SPLIT_DATE]
        post_spr = spr[spr.index >= SPLIT_DATE]
        # subsample to hourly for tractability
        hl_pre  = ou_half_life(pre_spr.resample('1H').last().dropna().values)
        hl_post = ou_half_life(post_spr.resample('1H').last().dropna().values)
        hl_rows.append((label, hl_pre, hl_post))
    hl_df = pd.DataFrame(hl_rows, columns=['pair','hl_pre_h','hl_post_h'])
    hl_df['delta_h'] = hl_df.hl_post_h - hl_df.hl_pre_h
    pre_hl_med  = hl_df.hl_pre_h.median()
    post_hl_med = hl_df.hl_post_h.median()
    findings.append(dict(
        angle='3. Spread mean-reversion half-life (OU)',
        hypothesis='Half-life lengthens → spreads take longer to revert → more timeouts',
        pre_mean=float(pre_hl_med), post_mean=float(post_hl_med),
        delta_pct=float((post_hl_med/pre_hl_med-1)*100) if pre_hl_med>0 else float('nan'),
        t_stat=float('nan'), p_value=float('nan'),
        verdict='LENGTHENED (bad for MR)' if post_hl_med > pre_hl_med * 1.3 else
                'UNCHANGED'              if abs(post_hl_med - pre_hl_med) < 0.2*pre_hl_med else
                'SHORTENED (good for MR)',
    ))
    # Plot
    fig, ax = plt.subplots(figsize=(12, 4.5))
    x = np.arange(len(hl_df))
    ax.bar(x-0.2, hl_df.hl_pre_h, 0.4, label='pre-Feb', color='#888')
    ax.bar(x+0.2, hl_df.hl_post_h, 0.4, label='post-Feb', color='#d62728')
    ax.set_xticks(x); ax.set_xticklabels(hl_df['pair'], rotation=45)
    ax.set_ylabel('OU half-life (hours)')
    ax.set_title('A3: per-pair spread half-life pre vs post Feb 1 2026')
    ax.legend(); ax.grid(alpha=0.3, axis='y')
    plt.tight_layout(); plt.savefig(out / 'a3_halflife.png', dpi=110); plt.close()

    # =================================================================
    # ANGLE 4 — Variance ratio (Lo-MacKinlay)
    # =================================================================
    print('[A4] variance ratio test...')
    vr_rows = []
    for label, (a, b, _) in PAIRS.items():
        if a not in closes or b not in closes: continue
        cA = np.log(closes[a].astype(float)); cB = np.log(closes[b].astype(float))
        cA, cB = cA.align(cB, join='inner')
        spr_ret = (cA - cB).diff().dropna()
        pre_r  = spr_ret[spr_ret.index <  SPLIT_DATE].values
        post_r = spr_ret[spr_ret.index >= SPLIT_DATE].values
        vr_pre  = variance_ratio(pre_r, q=30)
        vr_post = variance_ratio(post_r, q=30)
        vr_rows.append((label, vr_pre, vr_post))
    vr_df = pd.DataFrame(vr_rows, columns=['pair','vr30_pre','vr30_post'])
    pre_vr_med  = float(vr_df.vr30_pre.median())
    post_vr_med = float(vr_df.vr30_post.median())
    findings.append(dict(
        angle='4. Lo-MacKinlay VR(30) on spread',
        hypothesis='VR > 1 = trending; VR < 1 = mean-reverting',
        pre_mean=pre_vr_med, post_mean=post_vr_med,
        delta_pct=float((post_vr_med/pre_vr_med-1)*100) if pre_vr_med>0 else float('nan'),
        t_stat=float('nan'), p_value=float('nan'),
        verdict='MORE TRENDY (bad for fade)' if post_vr_med > pre_vr_med * 1.15 else
                'STILL MR'                    if post_vr_med < 1.0 else 'CHANGED',
    ))

    # =================================================================
    # ANGLE 5 — BTC dominance / macro regime
    # =================================================================
    print('[A5] BTC macro regime...')
    btc_close = closes['BTCUSDT'].resample('1D').last()
    btc_ret_d = btc_close.pct_change()
    pre_r  = btc_ret_d[btc_ret_d.index <  SPLIT_DATE]
    post_r = btc_ret_d[btc_ret_d.index >= SPLIT_DATE]
    pre_dirvol  = (pre_r.abs().mean()  / pre_r.std())  if pre_r.std()>0  else 0
    post_dirvol = (post_r.abs().mean() / post_r.std()) if post_r.std()>0 else 0
    findings.append(dict(
        angle='5. BTC return-magnitude / vol (directional thrust)',
        hypothesis='High |ret|/σ means trends dominate → bad for alt-MR',
        pre_mean=float(pre_dirvol), post_mean=float(post_dirvol),
        delta_pct=float((post_dirvol/pre_dirvol-1)*100) if pre_dirvol>0 else float('nan'),
        t_stat=float('nan'), p_value=float('nan'),
        verdict='TRENDIER' if post_dirvol > pre_dirvol * 1.10 else 'SAME OR LESS-TRENDY',
    ))

    # =================================================================
    # ANGLE 6 — z-score distribution stability (entry_z)
    # =================================================================
    print('[A6] z-score distribution...')
    z_pre  = trades[trades.preFeb].entry_z.abs()
    z_post = trades[~trades.preFeb].entry_z.abs()
    ks_stat, ks_p = stats.ks_2samp(z_pre, z_post)
    findings.append(dict(
        angle='6. |entry_z| distribution KS test',
        hypothesis='Z-distribution shifts → strategy entering different signal regime',
        pre_mean=float(z_pre.mean()), post_mean=float(z_post.mean()),
        delta_pct=float((z_post.mean()/z_pre.mean()-1)*100),
        t_stat=float(ks_stat), p_value=float(ks_p),
        verdict='DISTRIBUTION CHANGED' if ks_p < 0.01 else 'STABLE',
    ))

    # =================================================================
    # ANGLE 7 — Hit-rate by month
    # =================================================================
    print('[A7] hit-rate evolution...')
    by_month = trades.groupby('month').agg(
        n=('net','count'), win_rate=('win','mean'),
        mean_bps=('bps','mean'), median_hold=('hold_min','median'),
        total_net=('net','sum'),
    ).reset_index()
    pre_hr  = trades[trades.preFeb].win.mean()
    post_hr = trades[~trades.preFeb].win.mean()
    findings.append(dict(
        angle='7. Hit-rate pre vs post Feb',
        hypothesis='Hit-rate drops → individual trade alpha gone',
        pre_mean=float(pre_hr*100), post_mean=float(post_hr*100),
        delta_pct=float((post_hr/pre_hr-1)*100),
        t_stat=float('nan'), p_value=float('nan'),
        verdict='HIT-RATE COLLAPSED' if post_hr < pre_hr - 0.05 else
                'SLIGHT DECAY'        if post_hr < pre_hr else 'STABLE',
    ))
    fig, ax = plt.subplots(figsize=(14, 4.5))
    ax2 = ax.twinx()
    ax.bar(by_month['month'], by_month['total_net']*SCALE, color='#1f77b4', alpha=0.7,
              label='NET PnL ($2k/leg)')
    ax2.plot(by_month['month'], by_month['win_rate']*100, color='#d62728',
                marker='o', label='hit rate (%)')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.set_xticks(range(len(by_month)))
    ax.set_xticklabels(by_month['month'], rotation=45)
    ax.set_ylabel('NET PnL ($)', color='#1f77b4')
    ax2.set_ylabel('hit rate (%)', color='#d62728')
    ax.set_title('A7: Monthly net PnL + hit rate')
    plt.tight_layout(); plt.savefig(out / 'a7_monthly.png', dpi=110); plt.close()

    # =================================================================
    # ANGLE 8 — Time-of-day & day-of-week drift
    # =================================================================
    print('[A8] time-of-day / DOW drift...')
    pre_hour  = trades[trades.preFeb].groupby('hour')['bps'].mean()
    post_hour = trades[~trades.preFeb].groupby('hour')['bps'].mean()
    hour_corr = pre_hour.corr(post_hour) if len(pre_hour)>3 else float('nan')
    pre_dow  = trades[trades.preFeb].groupby('dow')['bps'].mean()
    post_dow = trades[~trades.preFeb].groupby('dow')['bps'].mean()
    dow_corr = pre_dow.corr(post_dow) if len(pre_dow)>3 else float('nan')
    findings.append(dict(
        angle='8. Hour-of-day & DOW edge persistence',
        hypothesis='If pre/post hour-bps correlation drops → edge pattern shifted',
        pre_mean=float(hour_corr), post_mean=float(dow_corr),
        delta_pct=float('nan'),
        t_stat=float('nan'), p_value=float('nan'),
        verdict='PATTERNS PRESERVED' if hour_corr > 0.4 else 'PATTERN BROKE',
    ))
    fig, axes = plt.subplots(1, 2, figsize=(14, 4))
    axes[0].plot(pre_hour.index, pre_hour.values, color='#888', label='pre-Feb', marker='o')
    axes[0].plot(post_hour.index, post_hour.values, color='#d62728', label='post-Feb', marker='o')
    axes[0].set_xlabel('hour UTC'); axes[0].set_ylabel('mean bps/trade')
    axes[0].set_title(f'A8a: hour-of-day, corr={hour_corr:.2f}'); axes[0].grid(alpha=0.3); axes[0].legend()
    DOW_ORDER = ['Monday','Tuesday','Wednesday','Thursday','Friday','Saturday','Sunday']
    pre_dow_o  = pre_dow.reindex(DOW_ORDER)
    post_dow_o = post_dow.reindex(DOW_ORDER)
    x = np.arange(7)
    axes[1].bar(x-0.2, pre_dow_o.values, 0.4, color='#888', label='pre')
    axes[1].bar(x+0.2, post_dow_o.values, 0.4, color='#d62728', label='post')
    axes[1].set_xticks(x); axes[1].set_xticklabels([d[:3] for d in DOW_ORDER])
    axes[1].set_title(f'A8b: DOW, corr={dow_corr:.2f}'); axes[1].grid(alpha=0.3, axis='y'); axes[1].legend()
    plt.tight_layout(); plt.savefig(out / 'a8_tod_dow.png', dpi=110); plt.close()

    # =================================================================
    # ANGLE 9 — Volume / liquidity proxy
    # =================================================================
    print('[A9] volume / liquidity proxy...')
    # Use BTC 24h dollar volume as macro liquidity proxy
    btc_bars = load_asset_bars(can, 'BTCUSDT')
    btc_qv = (btc_bars.set_index('ts')['close'].astype(float) *
                btc_bars.set_index('ts')['volume'].astype(float))
    qv_d = btc_qv.resample('1D').sum()
    pre = qv_d[qv_d.index < SPLIT_DATE]
    post = qv_d[qv_d.index >= SPLIT_DATE]
    findings.append(dict(
        angle='9. BTC 24h $-volume (liquidity proxy)',
        hypothesis='Volume drop → liquidity squeeze → wider effective spreads',
        pre_mean=float(pre.mean()/1e9), post_mean=float(post.mean()/1e9),
        delta_pct=float((post.mean()/pre.mean()-1)*100),
        t_stat=float('nan'), p_value=float('nan'),
        verdict='VOLUME COLLAPSED' if post.mean() < pre.mean()*0.7 else
                'VOLUME STABLE',
    ))
    fig, ax = plt.subplots(figsize=(12, 4.5))
    qv_d.plot(ax=ax, color='#9467bd')
    ax.axvline(SPLIT_DATE, color='red', linestyle='--')
    ax.set_title('A9: BTC daily $-volume (proxy for crypto liquidity)')
    ax.set_ylabel('$ volume'); ax.grid(alpha=0.3)
    plt.tight_layout(); plt.savefig(out / 'a9_liquidity.png', dpi=110); plt.close()

    # =================================================================
    # ANGLE 10 — 2-state HMM regime + gate
    # =================================================================
    print('[A10] HMM training...')
    # Feature: daily |BTC return| (proxy for vol/trend strength)
    feat = btc_ret_d.dropna().abs().values * 100
    if len(feat) > 100:
        mu, sd, A, pi, gamma = fit_2state_hmm(feat, max_iter=80)
        states = viterbi(feat, mu, sd, A, pi)
        date_idx = btc_ret_d.dropna().index
        state_series = pd.Series(states, index=date_idx, name='state')

        # Per-state edge: avg trade bps when entry day was in state X
        trades['day_only'] = trades.entry_ts.dt.normalize()
        trades['state'] = trades['day_only'].map(state_series).fillna(-1).astype(int)
        per_state = trades.groupby('state').agg(
            n=('net','count'), win=('win','mean'),
            mean_bps=('bps','mean'), total=('net','sum'))
        # State 0 = low vol, State 1 = high vol
        edge_low  = per_state.loc[0, 'mean_bps'] if 0 in per_state.index else 0
        edge_high = per_state.loc[1, 'mean_bps'] if 1 in per_state.index else 0

        # Hypothetical gating: only trade in state with positive edge
        best_state = int(per_state['mean_bps'].idxmax())
        gated = trades[trades.state == best_state]
        gated_total = float(gated.net.sum())
        gated_sh = float((gated.groupby('day_only')['net'].sum().mean() /
                            gated.groupby('day_only')['net'].sum().std(ddof=1) * math.sqrt(365))
                           if gated.groupby('day_only')['net'].sum().std(ddof=1) > 0 else 0)
        baseline_total = float(trades.net.sum())
        baseline_sh = float((trades.groupby('day_only')['net'].sum().mean() /
                              trades.groupby('day_only')['net'].sum().std(ddof=1) * math.sqrt(365))
                             if trades.groupby('day_only')['net'].sum().std(ddof=1) > 0 else 0)

        findings.append(dict(
            angle='10. 2-state HMM (low/high BTC-vol) + gate',
            hypothesis='Restricting to highest-edge regime improves Sharpe',
            pre_mean=float(baseline_sh), post_mean=float(gated_sh),
            delta_pct=float((gated_sh/baseline_sh-1)*100) if baseline_sh>0 else float('nan'),
            t_stat=float(edge_low), p_value=float(edge_high),
            verdict=f'GATE STATE-{best_state}: Sh {baseline_sh:+.2f}→{gated_sh:+.2f}, '
                     f'edge: state0={edge_low:+.1f} bps, state1={edge_high:+.1f} bps',
        ))
        # Plot regime overlay
        fig, axes = plt.subplots(2, 1, figsize=(13, 8), sharex=True)
        axes[0].plot(date_idx, feat, color='#1f77b4', linewidth=0.8)
        axes[0].fill_between(date_idx, 0, feat.max(),
                                  where=(states==1), color='red', alpha=0.15, label='state 1 (high)')
        axes[0].fill_between(date_idx, 0, feat.max(),
                                  where=(states==0), color='green', alpha=0.15, label='state 0 (low)')
        axes[0].axvline(SPLIT_DATE, color='red', linestyle='--')
        axes[0].set_title(f'A10: 2-state HMM on |BTC daily return|. '
                          f'States — μ: {mu[0]:.2f}/{mu[1]:.2f},  '
                          f'σ: {sd[0]:.2f}/{sd[1]:.2f}')
        axes[0].set_ylabel('|BTC daily ret| %'); axes[0].grid(alpha=0.3); axes[0].legend()

        cum_baseline = trades.set_index('entry_ts')['net'].sort_index().cumsum() * SCALE
        cum_gated    = gated.set_index('entry_ts')['net'].sort_index().cumsum() * SCALE
        axes[1].plot(cum_baseline.index, cum_baseline.values, color='#888',
                       label=f'all trades NET ${cum_baseline.iloc[-1]:+,.0f}')
        axes[1].plot(cum_gated.index, cum_gated.values, color='#d62728', linewidth=1.7,
                       label=f'gated state-{best_state} NET ${cum_gated.iloc[-1]:+,.0f}')
        axes[1].axvline(SPLIT_DATE, color='red', linestyle='--')
        axes[1].axhline(0, color='black', linewidth=0.5)
        axes[1].set_title(f'A10: HMM-gated cumulative NET (Sharpe {baseline_sh:+.2f} → {gated_sh:+.2f})')
        axes[1].set_ylabel('cumulative $'); axes[1].grid(alpha=0.3); axes[1].legend()
        axes[1].xaxis.set_major_formatter(mdates.DateFormatter('%Y-%m'))
        plt.tight_layout(); plt.savefig(out / 'a10_hmm.png', dpi=110); plt.close()
    else:
        findings.append(dict(
            angle='10. HMM', hypothesis='not enough data',
            pre_mean=0, post_mean=0, delta_pct=0, t_stat=0, p_value=0,
            verdict='SKIPPED',
        ))

    # =================================================================
    # Save findings + HTML report
    # =================================================================
    findings_df = pd.DataFrame(findings)
    findings_df.to_csv(out / 'per_pair.csv', index=False)

    rows_html = ''
    for f in findings:
        verdict = f['verdict']
        cls = 'pos' if any(w in verdict for w in ('STABLE','SUPPORTED')) else \
              'neg' if any(w in verdict for w in ('COLLAPSED','LENGTHENED','TRENDIER','BROKE','BAD','SHIFTED')) else \
              'neutral'
        delta_s = f"{f['delta_pct']:+.1f}%" if not math.isnan(f['delta_pct']) else 'n/a'
        pv_s = f"{f['p_value']:.4f}" if not math.isnan(f['p_value']) else 'n/a'
        rows_html += (
          f'<tr><td><b>{f["angle"]}</b><br><i>{f["hypothesis"]}</i></td>'
          f'<td>{f["pre_mean"]:.3f}</td><td>{f["post_mean"]:.3f}</td>'
          f'<td>{delta_s}</td><td>{pv_s}</td>'
          f'<td class="{cls}">{verdict}</td></tr>')

    html = f"""<!doctype html>
<html><head><meta charset="utf-8"><title>Deep regime analysis — why does the strat stall?</title>
<style>
body {{ font-family:-apple-system,Helvetica,Arial,sans-serif; max-width:1400px;
        margin:20px auto; padding:0 20px; color:#222; }}
img {{ max-width:100%; border:1px solid #eee; margin:8px 0; }}
table {{ border-collapse:collapse; width:100%; font-size:13px; }}
th, td {{ border:1px solid #e0e0e0; padding:6px 10px; text-align:right;
        font-feature-settings:'tnum'; }}
th:first-child, td:first-child {{ text-align:left; max-width:380px; }}
th {{ background:#f0f0f0; }}
.pos {{ color:#2ca02c; font-weight:600; }}
.neg {{ color:#d62728; font-weight:600; }}
.neutral {{ color:#888; }}
section {{ margin:32px 0; }}
section h2 {{ border-bottom:2px solid #1f77b4; padding-bottom:4px; }}
.summary {{ background:#eef; padding:14px 18px; border-radius:6px; line-height:1.6; }}
a.back {{ display:inline-block; padding:6px 12px; background:#f0f0f0;
          border-radius:4px; text-decoration:none; color:#333; }}
</style></head><body>
<a class="back" href="../index.html">← all runs</a>
<h1>Deep regime analysis — why does the pair-MR basket stall post Feb 2026?</h1>
<div class="summary">
10 angles tested + HMM regime gate. Pre/post split at {SPLIT_DATE.date()}.
<br>Each row's verdict is colour-coded: <span class="pos">green</span> = stable/positive,
<span class="neg">red</span> = a real driver of decay, <span class="neutral">grey</span> = inconclusive.
</div>

<section><h2>Findings table</h2>
<table><thead><tr>
<th>Angle &amp; hypothesis</th><th>pre</th><th>post</th><th>Δ%</th><th>p-value</th><th>verdict</th>
</tr></thead><tbody>{rows_html}</tbody></table>
</section>

<section><h2>A1 — Volatility regime</h2><img src="a1_vol_regime.png"></section>
<section><h2>A2 — Cross-asset correlation to BTC</h2><img src="a2_correlation.png"></section>
<section><h2>A3 — Spread mean-reversion half-life (Ornstein-Uhlenbeck)</h2><img src="a3_halflife.png"></section>
<section><h2>A7 — Monthly hit rate &amp; NET PnL</h2><img src="a7_monthly.png"></section>
<section><h2>A8 — Time-of-day &amp; day-of-week edge</h2><img src="a8_tod_dow.png"></section>
<section><h2>A9 — BTC $-volume (liquidity proxy)</h2><img src="a9_liquidity.png"></section>
<section><h2>A10 — HMM regime gate</h2><img src="a10_hmm.png"></section>

<section><h2>Method notes</h2>
<ul>
<li>A1 vol = 24h rolling std of 1-min log returns × √(365×24×60). Pre/post means; Welch t-test.</li>
<li>A3 OU fit: Δs_t = -θ·(s_{{t-1}} - μ) + ε, half-life = ln(2)/θ. Hourly spread.</li>
<li>A4 Lo-MacKinlay VR(30): if &gt; 1 spread is trending, &lt; 1 mean-reverting.</li>
<li>A10 HMM: 2-state Gaussian, Baum-Welch trained on |BTC daily return|.
    Viterbi decoded path; per-trade entry day mapped to state; best-state gating tested.</li>
</ul></section>
</body></html>"""
    (out / 'index.html').write_text(html)

    # Headline
    headline = dict(
        run_id=out.name,
        config='deep regime analysis (10 angles + HMM gate)',
        strategy='analysis',
        scale=SCALE,
        net_usd=0.0, net_scaled=0.0, sharpe=0.0, max_dd=0.0,
        fills=int(len(trades)), days=int(trades.entry_ts.dt.normalize().nunique()),
        trade_rows=int(len(trades)), fees=0,
        built_at=datetime.utcnow().isoformat(timespec='seconds') + 'Z',
        findings=findings,
    )
    (out / 'headline.json').write_text(json.dumps(headline, indent=2, default=str))

    print()
    print('=' * 60)
    print('FINDINGS:')
    for f in findings:
        print(f"  [{f['angle']:<40}] {f['verdict']}")


if __name__ == '__main__':
    main()
