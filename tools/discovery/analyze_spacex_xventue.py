#!/usr/bin/env python3
# tools/discovery/analyze_spacex_xventue.py — cross-venue SpaceX analysis.
#
# Inputs:
#   results/spacex_unified_hl.csv      — xyz:SPCX + vntl:SPACEX (HL perps)
#   results/spacex_unified_solana.csv  — Prestocks SPACEX SPL token on Meteora (Solana)
#
# Outputs:
#   results/spacex_unified.csv          — all venues, normalized schema
#   results/spacex_analysis.md          — statistical report + cross-venue trade analysis
#   results/spacex_chart.png            — price + volume + basis time series
#   results/spacex_basis_hist.png       — basis distribution histogram
#   results/spacex_wallet_overlap.csv   — wallets active on >1 venue
#
# Constraint baked in: Solana side (SPL token) is LONG-ONLY (you can buy/sell what
# you hold; no borrow markets ≈ no shorting). The two HL perps support both
# directions. This asymmetry shapes which arbs are feasible — explored in the
# analysis section.

from __future__ import annotations
from pathlib import Path
import os, sys, json
from datetime import datetime, timezone
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import matplotlib.dates as mdates

RESULTS = str(Path(__file__).resolve().parents[2] / "results")
HL_CSV   = f'{RESULTS}/spacex_unified_hl.csv'
SOL_CSV  = f'{RESULTS}/spacex_unified_solana.csv'
OUT_CSV  = f'{RESULTS}/spacex_unified.csv'
OUT_MD   = f'{RESULTS}/spacex_analysis.md'
OUT_CHART = f'{RESULTS}/spacex_chart.png'
OUT_HIST  = f'{RESULTS}/spacex_basis_hist.png'
OUT_OVERLAP = f'{RESULTS}/spacex_wallet_overlap.csv'


# ───────── load + normalize ─────────

def load_hl():
    df = pd.read_csv(HL_CSV)
    # HL: source=hl:vntl:SPACEX or hl:xyz:SPCX; size is in contracts, price is USD
    df['ts'] = pd.to_datetime(df['ts_ms'].astype('int64'), unit='ms', utc=True)
    df['price'] = df['price'].astype(float)
    df['size'] = df['size'].astype(float)
    df['size_usd'] = df['price'] * df['size']
    # HL fills emit two events per match (one per side) — keep only B side to dedupe
    # to true trades
    df = df[df['side'] == 'B'].copy()
    df['side_str'] = df['dir'].apply(_dir_to_side)
    df['venue'] = df['source']
    df['tx_id'] = df['hash']
    return df[['venue', 'ts', 'price', 'size', 'size_usd', 'side_str', 'address', 'tx_id']]


def _dir_to_side(d):
    if not isinstance(d, str): return '?'
    d = d.lower()
    if 'open long' in d or 'close short' in d: return 'buy'
    if 'open short' in d or 'close long' in d: return 'sell'
    return '?'


def load_sol():
    df = pd.read_csv(SOL_CSV)
    df['ts'] = pd.to_datetime(df['ts_ms'].astype('int64'), unit='ms', utc=True)
    df['price'] = df['price'].astype(float)
    df['size'] = df['size_tokens'].astype(float)
    df['size_usd'] = df['size_usd'].astype(float)
    df['side_str'] = df['side']
    df['venue'] = 'sol:meteora'  # collapse the various Meteora pools into one
    df['tx_id'] = df['tx_hash']
    return df[['venue', 'ts', 'price', 'size', 'size_usd', 'side_str', 'address', 'tx_id']]


def main():
    print('loading HL...', flush=True)
    hl = load_hl()
    print(f'  HL: {len(hl):,} rows  ({hl["venue"].value_counts().to_dict()})')

    print('loading Solana...', flush=True)
    sol = load_sol()
    print(f'  SOL: {len(sol):,} rows')

    df = pd.concat([hl, sol], ignore_index=True).sort_values('ts').reset_index(drop=True)
    df.to_csv(OUT_CSV, index=False)
    print(f'wrote {len(df):,} unified rows → {OUT_CSV}')

    # ───────── per-venue stats ─────────
    venues = df['venue'].unique().tolist()
    print(f'\nvenues: {venues}')

    stats_rows = []
    for v in venues:
        sub = df[df['venue'] == v]
        stats_rows.append({
            'venue': v,
            'trades': len(sub),
            'volume_usd': sub['size_usd'].sum(),
            'first_ts': sub['ts'].min(),
            'last_ts': sub['ts'].max(),
            'days_active': (sub['ts'].max() - sub['ts'].min()).days + 1,
            'price_min': sub['price'].min(),
            'price_max': sub['price'].max(),
            'price_mean': sub['price'].mean(),
            'price_median': sub['price'].median(),
            'price_std': sub['price'].std(),
            'unique_wallets': sub['address'].nunique(),
        })
    stats = pd.DataFrame(stats_rows)
    print('\nper-venue stats:'); print(stats.to_string(index=False))

    # ───────── daily aggregates (VWAP + volume) ─────────
    df['date'] = df['ts'].dt.floor('D')
    def vwap(s, w): return (s * w).sum() / w.sum() if w.sum() else float('nan')
    daily = df.groupby(['date', 'venue']).apply(
        lambda g: pd.Series({
            'trades': len(g),
            'volume_usd': g['size_usd'].sum(),
            'vwap': vwap(g['price'], g['size']),
            'high': g['price'].max(),
            'low': g['price'].min(),
            'open': g.iloc[0]['price'],
            'close': g.iloc[-1]['price'],
        })
    ).reset_index()

    # pivot for plotting
    vwap_pivot = daily.pivot(index='date', columns='venue', values='vwap')
    vol_pivot = daily.pivot(index='date', columns='venue', values='volume_usd').fillna(0)

    # ───────── basis spreads ─────────
    # Basis: each HL perp minus Solana spot
    basis_rows = []
    if 'sol:meteora' in vwap_pivot.columns:
        for col in vwap_pivot.columns:
            if col == 'sol:meteora': continue
            spread = vwap_pivot[col] - vwap_pivot['sol:meteora']
            for d, s in spread.dropna().items():
                basis_rows.append({'date': d, 'pair': f'{col} - sol:meteora', 'basis_usd': s,
                                   'basis_pct': s / vwap_pivot.loc[d, 'sol:meteora'] * 100})
    basis_df = pd.DataFrame(basis_rows)

    # ───────── chart 1: price + volume + basis ─────────
    fig, axes = plt.subplots(3, 1, figsize=(14, 11), sharex=True,
                             gridspec_kw={'height_ratios': [3, 1.5, 1.5]})
    colors = {'hl:xyz:SPCX': '#1f77b4', 'hl:vntl:SPACEX': '#d62728', 'sol:meteora': '#2ca02c'}

    ax = axes[0]
    for v in vwap_pivot.columns:
        ax.plot(vwap_pivot.index, vwap_pivot[v], label=v,
                color=colors.get(v, 'gray'), linewidth=1.8, marker='.', markersize=3)
    ax.set_ylabel('Daily VWAP ($)')
    ax.set_title('SpaceX — cross-venue daily VWAP', fontsize=14, fontweight='bold')
    ax.legend(loc='upper left'); ax.grid(alpha=0.3)

    ax = axes[1]
    bw = 0.8
    x_idx = np.arange(len(vol_pivot.index))
    n = len(vol_pivot.columns)
    for i, v in enumerate(vol_pivot.columns):
        ax.bar(x_idx + (i - (n-1)/2) * (bw/n), vol_pivot[v], width=bw/n,
               label=v, color=colors.get(v, 'gray'), alpha=0.8)
    ax.set_ylabel('Volume ($, daily)')
    ax.set_yscale('symlog')
    ax.legend(loc='upper left', ncols=3); ax.grid(alpha=0.3)
    ax.set_xticks(x_idx[::max(1, len(x_idx)//12)])
    ax.set_xticklabels([d.strftime('%Y-%m-%d') for d in vol_pivot.index[::max(1, len(x_idx)//12)]],
                       rotation=30)

    ax = axes[2]
    if not basis_df.empty:
        for pair, sub in basis_df.groupby('pair'):
            ax.plot(sub['date'], sub['basis_usd'], label=pair,
                    color=colors.get(pair.split(' ')[0], 'gray'), linewidth=1.5, marker='.', markersize=4)
        ax.axhline(0, color='black', linewidth=0.7, alpha=0.5)
        ax.set_ylabel('Basis ($, perp − spot)')
        ax.legend(loc='upper left'); ax.grid(alpha=0.3)
    ax.set_xlabel('Date (UTC)')
    plt.tight_layout()
    plt.savefig(OUT_CHART, dpi=140, bbox_inches='tight')
    plt.close()
    print(f'wrote {OUT_CHART}')

    # ───────── chart 2: basis distribution ─────────
    if not basis_df.empty:
        fig, axes = plt.subplots(1, 2, figsize=(13, 4))
        for ax, col in zip(axes, ['basis_usd', 'basis_pct']):
            for pair, sub in basis_df.groupby('pair'):
                ax.hist(sub[col].dropna(), bins=30, alpha=0.55, label=pair,
                        color=colors.get(pair.split(' ')[0], 'gray'))
            ax.axvline(0, color='black', linewidth=0.7)
            ax.set_xlabel(col.replace('_', ' ').upper()); ax.set_ylabel('days')
            ax.legend(); ax.grid(alpha=0.3)
        plt.suptitle('SpaceX basis distribution — daily VWAP perp − spot')
        plt.tight_layout()
        plt.savefig(OUT_HIST, dpi=140, bbox_inches='tight')
        plt.close()
        print(f'wrote {OUT_HIST}')

    # ───────── wallet overlap ─────────
    addrs_per_venue = {v: set(df[df['venue']==v]['address'].dropna().str.lower()) for v in venues}
    # cross-tabs
    overlap_rows = []
    # collect ALL addresses
    all_addrs = set()
    for s in addrs_per_venue.values(): all_addrs |= s
    for a in all_addrs:
        memberships = [v for v, s in addrs_per_venue.items() if a in s]
        if len(memberships) >= 2:
            overlap_rows.append({'address': a, 'venue_count': len(memberships),
                                 'venues': ','.join(memberships)})
    overlap_df = pd.DataFrame(overlap_rows).sort_values('venue_count', ascending=False) if overlap_rows else pd.DataFrame()
    if not overlap_df.empty:
        overlap_df.to_csv(OUT_OVERLAP, index=False)
        print(f'wrote {OUT_OVERLAP} ({len(overlap_df)} multi-venue wallets)')

    # ───────── correlation (daily VWAP returns) ─────────
    rets = vwap_pivot.pct_change().dropna()
    corr = rets.corr() if len(rets) > 2 else pd.DataFrame()

    # ───────── build the analysis markdown ─────────
    md = []
    md.append('# SpaceX cross-venue trading analysis\n')
    md.append(f'*Snapshot: {datetime.utcnow().isoformat()}Z*\n')
    md.append('## Venues')
    md.append('| venue | what | side |')
    md.append('|---|---|---|')
    md.append('| `hl:xyz:SPCX` | Hyperliquid HIP-3 perp (XYZ Markets dex) | **long + short** |')
    md.append('| `hl:vntl:SPACEX` | Hyperliquid HIP-3 perp (Ventuals dex) | **long + short** |')
    md.append('| `sol:meteora` | Prestocks SPL token on Meteora DLMM (Solana) | **long-only** (no borrow market) |')
    md.append('')
    md.append('## Per-venue statistics\n')
    s = stats.copy()
    s['volume_usd'] = s['volume_usd'].apply(lambda x: f'${x:,.0f}')
    s['price_min'] = s['price_min'].apply(lambda x: f'${x:.2f}')
    s['price_max'] = s['price_max'].apply(lambda x: f'${x:.2f}')
    s['price_mean'] = s['price_mean'].apply(lambda x: f'${x:.2f}')
    s['price_median'] = s['price_median'].apply(lambda x: f'${x:.2f}')
    s['price_std'] = s['price_std'].apply(lambda x: f'${x:.2f}')
    s['first_ts'] = s['first_ts'].dt.strftime('%Y-%m-%d')
    s['last_ts'] = s['last_ts'].dt.strftime('%Y-%m-%d')
    md.append(s.to_markdown(index=False))
    md.append('')

    if not corr.empty:
        md.append('## Daily VWAP-return correlation\n')
        md.append(corr.round(3).to_markdown())
        md.append('')

    if not basis_df.empty:
        md.append('## Basis (perp − spot)\n')
        bs = basis_df.groupby('pair')['basis_pct'].describe()[['count','mean','std','min','25%','50%','75%','max']].round(2)
        md.append('| pair | n | mean % | std % | min % | 25% | median % | 75% | max % |')
        md.append('|---|---|---|---|---|---|---|---|---|')
        for pair, r in bs.iterrows():
            md.append(f"| {pair} | {int(r['count'])} | {r['mean']:.2f} | {r['std']:.2f} | "
                      f"{r['min']:.2f} | {r['25%']:.2f} | {r['50%']:.2f} | {r['75%']:.2f} | {r['max']:.2f} |")
        md.append('')

    if not overlap_df.empty:
        md.append('## Wallet overlap (multi-venue traders)\n')
        md.append(f'**{len(overlap_df)} wallets** traded on more than one venue. Top by venue count:\n')
        md.append('| address | # venues | venues |')
        md.append('|---|---|---|')
        for _, r in overlap_df.head(20).iterrows():
            md.append(f"| `{r['address']}` | {r['venue_count']} | {r['venues']} |")
        md.append('')

    # ───────── cross-venue trade analysis ─────────
    md.append('## Cross-venue trading — what arbs work\n')
    md.append('### The asymmetry that shapes everything\n')
    md.append(
        'The Solana side (`sol:meteora`) is an SPL token held in your wallet. There is no '
        'lending market for Prestocks SPACEX, so **you cannot short the Solana side directly**. '
        'You can long it (buy tokens) and you can sell what you hold — but you cannot establish '
        'a new short position there.\n\n'
        'The two HL perps support both directions natively. That asymmetry means:\n\n'
        '- **Cash-and-carry (spot long + perp short)** is fully expressible when **perp trades '
        'premium to spot**. You long SPACEX on Meteora, short the same dollar size on '
        '`vntl:SPACEX` or `xyz:SPCX`, and collect (basis convergence + short funding). This is '
        'the canonical, fully-hedged arb.\n'
        '- **Reverse cash-and-carry (spot short + perp long)** is **NOT expressible** when '
        'perp trades discount to spot, because the spot-short leg requires borrow markets that '
        'do not exist for SPL tokens on Solana. So when perp < spot, the only way to express '
        'it is HL perp long with no Solana hedge — that is a directional bet, not an arb.\n'
        '- **Perp-vs-perp** (long one HL venue, short the other) IS fully symmetric. Both legs '
        'are HL perps that support both sides. When the two HL marks diverge, this is the '
        'cleanest hedged trade — same underlying thesis, symmetric venue risk.\n'
    )

    md.append('### What the data says about each arb\n')
    md.append(
        '*Numbers are computed from the daily VWAP series above. For live execution the '
        'order-book depth and funding rate matter more than the daily VWAP — see liquidity '
        'caveats below.*\n'
    )
    if not basis_df.empty:
        for pair, sub in basis_df.groupby('pair'):
            mean_pct = sub['basis_pct'].mean()
            std_pct = sub['basis_pct'].std()
            pct_premium = (sub['basis_pct'] > 0).mean() * 100
            md.append(f"\n#### `{pair}`\n")
            md.append(f"- Mean basis: **{mean_pct:+.2f}%**  (std {std_pct:.2f}%)")
            md.append(f"- {pct_premium:.0f}% of days the **perp traded ≥ spot** (cash-and-carry direction available)")
            md.append(f"- {100-pct_premium:.0f}% of days the **perp traded < spot** (no expressible arb due to Solana long-only constraint)")
            if mean_pct > 1.0:
                md.append('- **Net edge: structural premium**. Long Solana + short perp is durable.')
            elif mean_pct < -1.0:
                md.append('- **Net edge: structural discount** — but unexpressible (would need Solana borrow).')
            else:
                md.append('- Basis hovers near flat. Need intraday vol + funding spread to be profitable.')
    md.append('')

    md.append('### Practical liquidity ceiling\n')
    md.append(
        'Daily volumes (approx, USD):\n\n'
        + '\n'.join(f"- **{v}**: ${stats[stats['venue']==v]['volume_usd'].iloc[0]}" for v in venues) + '\n\n'
        'Total daily $ volume across all three venues is the hard ceiling on any single-day '
        'arb size. The smallest venue dominates that ceiling — if `sol:meteora` only does, '
        'say, $200k/day, then $200k is roughly your size limit before you start moving your '
        'own marks. Realistic per-day capacity is probably **1/3 to 1/2 of smallest-venue '
        'daily volume**.\n'
    )

    md.append('### Recommendation summary\n')
    md.append(
        '| arb | feasible? | mechanism | constraint |\n'
        '|---|---|---|---|\n'
        '| Long sol + short hl (perp premium) | ✅ yes | buy SPL token, short HL perp same size | sol liquidity is the ceiling |\n'
        '| Short sol + long hl (perp discount) | ❌ no | needs Solana borrow market | n/a — directional only |\n'
        '| Long vntl + short xyz | ✅ yes | symmetric HL-perp pair trade | per-venue OI limits |\n'
        '| Long xyz + short vntl | ✅ yes | mirror of above | per-venue OI limits |\n'
        '| Triangular (Sol → vntl → xyz → Sol) | ✅ partially | only profitable when total basis > combined fees+funding | three legs of execution risk |\n'
    )

    md.append('')
    md.append('## Files\n')
    md.append(f'- Unified rows: `{OUT_CSV}`')
    md.append(f'- Multi-venue wallets: `{OUT_OVERLAP if not overlap_df.empty else "(none)"}`')
    md.append(f'- Price/volume/basis chart: `{OUT_CHART}`')
    md.append(f'- Basis histogram: `{OUT_HIST}`')

    with open(OUT_MD, 'w') as fh:
        fh.write('\n'.join(md) + '\n')
    print(f'wrote {OUT_MD}')


if __name__ == "__main__":
    main()
