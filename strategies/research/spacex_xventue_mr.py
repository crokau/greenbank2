#!/usr/bin/env python3
# strategies/research/spacex_xventue_mr.py
#
# SpaceX cross-venue mean-reversion strategy. Research-grade Python backtest
# (not yet promoted to C++ greenbank2 live strategy).
#
# Signals:
#   1. WITHIN-VENUE MR on vntl:SPACEX
#      - 5-min VWAP bars
#      - Fade |r_t| / σ_t > K_within (z-score trigger)
#      - Vol-scaled: size = target_vol_$ / (σ_t * sqrt(H_within))
#      - Hold H_within bars, then close
#
#   2. CROSS-VENUE PAIR MR on (vntl ↔ xyz) — both HL perps, fully symmetric
#      - 1-hour VWAP bars
#      - Compute log-spread vs rolling N-hour mean
#      - Fade |Z| > K_pair
#      - Vol-scaled: size = target_vol_$ / (σ_spread * sqrt(H_pair))
#      - Hold H_pair hours, then close
#
# Constraints baked in:
#   - sol:meteora is long-only; this strategy doesn't trade sol at all so
#     the constraint is automatically respected.
#   - HL taker fees: 4.5 bps assumed (worst-case both legs marketable).
#
# Outputs:
#   results/spacex_strategy/trades.csv      — every fill with signal source
#   results/spacex_strategy/equity_*.png    — price lines + PnL line
#   results/spacex_strategy/summary.md      — stats + Sharpe + DD + per-signal

from __future__ import annotations
from pathlib import Path
import argparse, json, math, os, sys
from dataclasses import dataclass, field, asdict
from datetime import datetime
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

UNIFIED = str(Path(__file__).resolve().parents[2] / "results/spacex_unified.csv")
OUTDIR  = str(Path(__file__).resolve().parents[2] / "results/spacex_strategy")


# ────────────────────────── data loading ──────────────────────────

def load_bars(freq: str) -> dict[str, pd.DataFrame]:
    df = pd.read_csv(UNIFIED)
    df['ts'] = pd.to_datetime(df['ts'], utc=True, format='ISO8601')
    df = df[df['price'] > 10].copy()  # drop sol dust
    out = {}
    for v in df['venue'].unique():
        sub = df[df['venue'] == v].set_index('ts').sort_index()
        g = sub.groupby(pd.Grouper(freq=freq))
        b = pd.DataFrame({
            'vwap':    g.apply(lambda x: (x['price']*x['size']).sum() / x['size'].sum() if len(x) else np.nan),
            'open':    g['price'].first(),
            'high':    g['price'].max(),
            'low':     g['price'].min(),
            'close':   g['price'].last(),
            'vol_usd': g['size_usd'].sum(),
            'n':       g.size(),
        }).dropna(subset=['vwap'])
        out[v] = b
    return out


# ────────────────────────── trade model ──────────────────────────

@dataclass
class Trade:
    signal: str           # 'within_vntl' | 'pair_vntl_xyz'
    venue_long: str       # the venue we're long
    venue_short: str | None  # the venue we're short (None for within-venue single-leg)
    entry_ts: pd.Timestamp
    exit_ts:  pd.Timestamp
    entry_px_long:  float
    entry_px_short: float
    exit_px_long:   float
    exit_px_short:  float
    notional_usd:   float
    side:           str   # 'long_minus_short' (we long A, short B) or 'within_long' / 'within_short'
    gross_pnl:      float
    fee:            float
    net_pnl:        float
    z_at_entry:     float
    extra:          dict = field(default_factory=dict)


def fee_rt(notional: float, bps: float = 4.5, legs: int = 2) -> float:
    # round-trip: enter + exit, per leg
    return notional * bps / 10_000 * 2 * legs


# ────────────────────────── signal 1: within-venue MR ──────────────────────────

def signal_within_venue(bars: pd.DataFrame, venue: str, *,
                        vol_lookback: int = 24,    # 24 × 5min = 2h rolling vol
                        K: float = 2.0,
                        hold: int = 12,            # 12 × 5min = 60min hold
                        target_vol_usd: float = 10_000,
                        notional_cap: float = 200_000,
                        fee_bps: float = 4.5) -> list[Trade]:
    px = bars['vwap'].values
    ts = bars.index
    lr = np.diff(np.log(px))
    sigma = pd.Series(lr).rolling(vol_lookback, min_periods=vol_lookback).std().values
    trades: list[Trade] = []
    last_exit_i = -1
    for i in range(vol_lookback + 1, len(lr) - hold):
        if i < last_exit_i:  # don't open while previous open
            continue
        s = sigma[i-1]
        if s <= 0: continue
        z = lr[i] / s
        if abs(z) < K: continue
        # Entry at next bar's open
        entry_i = i + 1
        exit_i = entry_i + hold
        if exit_i >= len(px): break
        entry_px = px[entry_i]
        exit_px  = px[exit_i]
        # Vol-scaled notional
        notional = min(target_vol_usd / (s * np.sqrt(hold)), notional_cap)
        # If z > 0 → bar i pumped → SHORT for reversion. PnL = (entry - exit) * size
        # If z < 0 → bar i dumped → LONG for reversion.  PnL = (exit - entry) * size
        is_short = (z > 0)
        gross = (entry_px - exit_px if is_short else exit_px - entry_px) / entry_px * notional
        fee = fee_rt(notional, bps=fee_bps, legs=1)
        net = gross - fee
        trades.append(Trade(
            signal=f'within_{venue.replace(":","_")}',
            venue_long='-' if is_short else venue,
            venue_short=venue if is_short else None,
            entry_ts=ts[entry_i],
            exit_ts=ts[exit_i],
            entry_px_long=0.0 if is_short else entry_px,
            entry_px_short=entry_px if is_short else 0.0,
            exit_px_long=0.0 if is_short else exit_px,
            exit_px_short=exit_px if is_short else 0.0,
            notional_usd=notional,
            side='within_short' if is_short else 'within_long',
            gross_pnl=gross, fee=fee, net_pnl=net,
            z_at_entry=z,
        ))
        last_exit_i = exit_i
    return trades


# ────────────────────────── signal 2: cross-venue pair MR ──────────────────────────

def signal_pair_mr(bars_a: pd.DataFrame, bars_b: pd.DataFrame,
                   venue_a: str, venue_b: str, *,
                   vol_lookback: int = 48,       # 48h rolling
                   K: float = 2.0,
                   hold: int = 12,                # 12 hours
                   target_vol_usd: float = 10_000,
                   notional_cap: float = 200_000,
                   fee_bps: float = 4.5) -> list[Trade]:
    """Pair trade on log(A/B). When z > +K: short A + long B. When z < -K: long A + short B."""
    aligned = pd.concat({'a': bars_a['vwap'], 'b': bars_b['vwap']}, axis=1).dropna()
    if len(aligned) < vol_lookback + hold + 5:
        return []
    spread = np.log(aligned['a']) - np.log(aligned['b'])
    mu = spread.rolling(vol_lookback, min_periods=vol_lookback).mean()
    sd = spread.rolling(vol_lookback, min_periods=vol_lookback).std()
    Z  = (spread - mu) / sd
    ts = aligned.index
    trades: list[Trade] = []
    last_exit_i = -1
    for i in range(vol_lookback + 1, len(spread) - hold):
        if i < last_exit_i: continue
        z = Z.iloc[i]
        if pd.isna(z) or abs(z) < K: continue
        entry_i = i  # enter at this hour's VWAP
        exit_i = i + hold
        if exit_i >= len(spread): break
        sd_now = sd.iloc[i]
        if pd.isna(sd_now) or sd_now <= 0: continue
        notional = min(target_vol_usd / (sd_now * np.sqrt(hold)), notional_cap)
        # if z > 0: A is rich → short A + long B. fwd_spread change is what we earn (negative) → pnl = -(spread_exit - spread_entry) * notional
        # if z < 0: A is cheap → long A + short B → pnl = (spread_exit - spread_entry) * notional
        is_short_a = (z > 0)
        spread_entry = spread.iloc[entry_i]
        spread_exit  = spread.iloc[exit_i]
        d = spread_exit - spread_entry
        gross = (-d if is_short_a else d) * notional
        fee = fee_rt(notional, bps=fee_bps, legs=2)
        net = gross - fee
        trades.append(Trade(
            signal=f'pair_{venue_a.replace(":","_")}_{venue_b.replace(":","_")}',
            venue_long=venue_b if is_short_a else venue_a,
            venue_short=venue_a if is_short_a else venue_b,
            entry_ts=ts[entry_i],
            exit_ts=ts[exit_i],
            entry_px_long=aligned['b'].iloc[entry_i] if is_short_a else aligned['a'].iloc[entry_i],
            entry_px_short=aligned['a'].iloc[entry_i] if is_short_a else aligned['b'].iloc[entry_i],
            exit_px_long=aligned['b'].iloc[exit_i] if is_short_a else aligned['a'].iloc[exit_i],
            exit_px_short=aligned['a'].iloc[exit_i] if is_short_a else aligned['b'].iloc[exit_i],
            notional_usd=notional,
            side='short_A_long_B' if is_short_a else 'long_A_short_B',
            gross_pnl=gross, fee=fee, net_pnl=net,
            z_at_entry=z,
            extra={'spread_entry': spread_entry, 'spread_exit': spread_exit,
                   'spread_sd': sd_now, 'venue_A': venue_a, 'venue_B': venue_b},
        ))
        last_exit_i = exit_i
    return trades


# ────────────────────────── equity curve + stats ──────────────────────────

def equity_curve(trades: list[Trade]) -> pd.Series:
    if not trades: return pd.Series(dtype=float)
    df = pd.DataFrame([{'ts': t.exit_ts, 'net_pnl': t.net_pnl} for t in trades]).sort_values('ts')
    return df.set_index('ts')['net_pnl'].cumsum()


def perf_stats(trades: list[Trade]) -> dict:
    if not trades: return {'n_trades': 0}
    pnl = np.array([t.net_pnl for t in trades])
    gross = np.array([t.gross_pnl for t in trades])
    notion = np.array([t.notional_usd for t in trades])
    n = len(pnl)
    # Sharpe: assume each trade independent, scale by (trades/year)
    if pnl.std() > 0:
        # annualized assuming uniform distribution over the run window
        ts_first = min(t.entry_ts for t in trades)
        ts_last  = max(t.exit_ts  for t in trades)
        years = max((ts_last - ts_first).total_seconds() / (365*24*3600), 1/365)
        trades_per_yr = n / years
        sharpe = pnl.mean() / pnl.std() * np.sqrt(trades_per_yr)
    else:
        sharpe = 0
    eq = equity_curve(trades).values
    peak = np.maximum.accumulate(eq)
    dd = (eq - peak)  # absolute $ drawdown
    return {
        'n_trades': n,
        'gross_pnl': float(gross.sum()),
        'fees': float((gross - pnl).sum()),
        'net_pnl': float(pnl.sum()),
        'mean_net_per_trade': float(pnl.mean()),
        'std_net_per_trade': float(pnl.std()),
        'win_rate': float((pnl > 0).mean()),
        'sharpe_ann': float(sharpe),
        'max_dd_usd': float(dd.min()),
        'avg_notional': float(notion.mean()),
        'total_notional': float(notion.sum()),
    }


# ────────────────────────── plotting ──────────────────────────

def plot_strategy(bars_dict, trades: list[Trade], title: str, out_path: str):
    eq = equity_curve(trades)
    fig, (ax_px, ax_pnl) = plt.subplots(2, 1, figsize=(14, 9), sharex=True,
                                        gridspec_kw={'height_ratios': [2, 1]})

    colors = {'hl:xyz:SPCX':'#1f77b4','hl:vntl:SPACEX':'#d62728','sol:meteora':'#2ca02c'}
    # Price lines (use one axis per venue with shared x, twin-y for different scales)
    axes = [ax_px]
    for i, (v, b) in enumerate(bars_dict.items()):
        if i == 0:
            ax_px.plot(b.index, b['vwap'], label=v, color=colors.get(v,'gray'), linewidth=1.1)
            ax_px.set_ylabel(f'{v} (${{}})')
        else:
            ax_t = ax_px.twinx()
            ax_t.plot(b.index, b['vwap'], label=v, color=colors.get(v,'gray'), linewidth=1.1, alpha=0.85)
            ax_t.set_ylabel(f'{v} ($)', color=colors.get(v,'gray'))
            ax_t.tick_params(axis='y', labelcolor=colors.get(v,'gray'))
            axes.append(ax_t)
    # Trade markers (entry only — exit follows hold rule)
    for t in trades:
        marker = '^' if 'long' in t.side else 'v'
        color = 'green' if t.net_pnl > 0 else 'red'
        # plot on the primary axis
        ax_px.scatter([t.entry_ts], [t.entry_px_long if 'long' in t.side and t.entry_px_long else t.entry_px_short],
                      marker=marker, c=color, s=22, alpha=0.55, zorder=5)
    # Combined legend
    lines, labels = [], []
    for ax in axes:
        l, lab = ax.get_legend_handles_labels()
        lines += l; labels += lab
    ax_px.legend(lines, labels, loc='upper left')
    ax_px.set_title(title, fontsize=13, fontweight='bold')
    ax_px.grid(alpha=0.3)

    # PnL pane
    ax_pnl.plot(eq.index, eq.values, color='black', linewidth=1.8, label='Cumulative net PnL')
    ax_pnl.fill_between(eq.index, eq.values, 0,
                        where=(eq.values >= 0), color='green', alpha=0.15)
    ax_pnl.fill_between(eq.index, eq.values, 0,
                        where=(eq.values < 0), color='red', alpha=0.15)
    ax_pnl.axhline(0, color='black', linewidth=0.5)
    ax_pnl.set_ylabel('Net PnL ($)')
    ax_pnl.set_xlabel('Date (UTC)')
    ax_pnl.legend(loc='upper left')
    ax_pnl.grid(alpha=0.3)

    plt.tight_layout()
    plt.savefig(out_path, dpi=140, bbox_inches='tight')
    plt.close()


# ────────────────────────── main ──────────────────────────

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--K-within', type=float, default=2.0)
    ap.add_argument('--hold-within-min', type=int, default=60)
    ap.add_argument('--K-pair', type=float, default=2.0)
    ap.add_argument('--hold-pair-hours', type=int, default=12)
    ap.add_argument('--target-vol-usd', type=float, default=10_000)
    ap.add_argument('--fee-bps', type=float, default=4.5)
    ap.add_argument('--outdir', default=OUTDIR)
    args = ap.parse_args()
    os.makedirs(args.outdir, exist_ok=True)

    print(f'loading bars...')
    bars_5min = load_bars('5min')
    bars_1h   = load_bars('1h')
    for f, b in [('5min', bars_5min), ('1h', bars_1h)]:
        for v, df in b.items():
            print(f'  {f}  {v}: {len(df)} bars')

    # ─── Signal 1: within-venue MR on vntl ───
    print('\nrunning signal 1: within-venue MR (vntl:SPACEX, 5-min bars)')
    s1_trades = signal_within_venue(
        bars_5min['hl:vntl:SPACEX'], 'hl:vntl:SPACEX',
        K=args.K_within, hold=args.hold_within_min // 5,
        target_vol_usd=args.target_vol_usd, fee_bps=args.fee_bps,
    )
    s1_stats = perf_stats(s1_trades)
    print(f'  → {s1_stats["n_trades"]} trades, ${s1_stats["net_pnl"]:,.0f} net, Sharpe {s1_stats["sharpe_ann"]:.2f}')

    # ─── Signal 2: pair MR vntl ↔ xyz ───
    print('\nrunning signal 2: pair MR (vntl:SPACEX ↔ xyz:SPCX, 1h bars)')
    s2_trades = signal_pair_mr(
        bars_1h['hl:vntl:SPACEX'], bars_1h['hl:xyz:SPCX'],
        'hl:vntl:SPACEX', 'hl:xyz:SPCX',
        K=args.K_pair, hold=args.hold_pair_hours,
        target_vol_usd=args.target_vol_usd, fee_bps=args.fee_bps,
    )
    s2_stats = perf_stats(s2_trades)
    print(f'  → {s2_stats["n_trades"]} trades, ${s2_stats["net_pnl"]:,.0f} net, Sharpe {s2_stats["sharpe_ann"]:.2f}')

    # Combined portfolio (assume independent risk budgets)
    all_trades = s1_trades + s2_trades
    all_stats = perf_stats(all_trades)
    print(f'\ncombined portfolio: {all_stats["n_trades"]} trades, '
          f'${all_stats["net_pnl"]:,.0f} net, Sharpe {all_stats["sharpe_ann"]:.2f}, '
          f'win {all_stats["win_rate"]*100:.0f}%, maxDD ${all_stats["max_dd_usd"]:,.0f}')

    # ─── Write trade log ───
    tdf = pd.DataFrame([asdict(t) for t in all_trades])
    if not tdf.empty:
        tdf = tdf.sort_values('entry_ts')
        # flatten 'extra' dict to JSON
        tdf['extra'] = tdf['extra'].apply(json.dumps)
        tdf.to_csv(os.path.join(args.outdir, 'trades.csv'), index=False)
        print(f'wrote {args.outdir}/trades.csv ({len(tdf)} rows)')

    # ─── Charts: one per signal, one combined ───
    plot_strategy({'hl:vntl:SPACEX': bars_5min['hl:vntl:SPACEX']}, s1_trades,
                  f'Signal 1: within-venue MR on vntl:SPACEX  '
                  f'(K={args.K_within}σ, hold={args.hold_within_min}min, '
                  f'${args.target_vol_usd:.0f} vol/trade)',
                  os.path.join(args.outdir, 'equity_signal1_within_vntl.png'))
    if s2_trades:
        plot_strategy({'hl:vntl:SPACEX': bars_1h['hl:vntl:SPACEX'],
                       'hl:xyz:SPCX':   bars_1h['hl:xyz:SPCX']},
                      s2_trades,
                      f'Signal 2: pair MR  vntl ↔ xyz  '
                      f'(K={args.K_pair}σ, hold={args.hold_pair_hours}h)',
                      os.path.join(args.outdir, 'equity_signal2_pair_vntl_xyz.png'))
    # Combined chart
    plot_strategy(bars_1h, all_trades,
                  f'Combined portfolio  (Signal 1 + Signal 2)',
                  os.path.join(args.outdir, 'equity_combined.png'))

    # ─── Summary md ───
    def render(stats, name):
        return (
            f'**{name}**\n\n'
            f'| metric | value |\n|---|---|\n'
            f"| trades | {stats.get('n_trades', 0)} |\n"
            f"| gross PnL | ${stats.get('gross_pnl', 0):,.0f} |\n"
            f"| fees | ${stats.get('fees', 0):,.0f} |\n"
            f"| net PnL | ${stats.get('net_pnl', 0):,.0f} |\n"
            f"| mean net / trade | ${stats.get('mean_net_per_trade', 0):,.2f} |\n"
            f"| std net / trade | ${stats.get('std_net_per_trade', 0):,.2f} |\n"
            f"| win rate | {stats.get('win_rate', 0)*100:.1f}% |\n"
            f"| Sharpe (ann) | {stats.get('sharpe_ann', 0):.2f} |\n"
            f"| max DD ($) | ${stats.get('max_dd_usd', 0):,.0f} |\n"
            f"| avg notional | ${stats.get('avg_notional', 0):,.0f} |\n"
        )
    md = [
        '# SpaceX cross-venue mean-reversion strategy — backtest results',
        f'*Run: {datetime.utcnow().isoformat()}Z*',
        '',
        '## Configuration',
        '| param | value |',
        '|---|---|',
        f'| K within | {args.K_within}σ |',
        f'| hold within | {args.hold_within_min} min |',
        f'| K pair | {args.K_pair}σ |',
        f'| hold pair | {args.hold_pair_hours} h |',
        f'| target vol per trade | ${args.target_vol_usd:,.0f} |',
        f'| fee assumption | {args.fee_bps} bps round-trip per leg |',
        '',
        '## Signal 1 — within-venue MR on vntl:SPACEX',
        '5-min VWAP bars. Fade |r_t| / σ_t > K. Hold N bars then close. Vol-scaled notional.',
        '',
        render(s1_stats, 'Signal 1 stats'),
        '',
        '## Signal 2 — pair MR on vntl ↔ xyz',
        '1-hour VWAP bars. Z-score on log-spread vs 48h rolling. Fade |Z| > K.',
        'Fully symmetric — both legs HL perps, no long-only constraint.',
        '',
        render(s2_stats, 'Signal 2 stats'),
        '',
        '## Combined portfolio',
        '',
        render(all_stats, 'Combined stats'),
        '',
        '## Outputs',
        '',
        f'- Trade log: `{args.outdir}/trades.csv`',
        f'- Signal 1 chart: `{args.outdir}/equity_signal1_within_vntl.png`',
        f'- Signal 2 chart: `{args.outdir}/equity_signal2_pair_vntl_xyz.png`',
        f'- Combined chart: `{args.outdir}/equity_combined.png`',
    ]
    with open(os.path.join(args.outdir, 'summary.md'), 'w') as f:
        f.write('\n'.join(md) + '\n')
    print(f'wrote {args.outdir}/summary.md')


if __name__ == '__main__':
    main()
