#!/usr/bin/env python3
# tools/research/spacex_dashboard.py
#
# Production dashboard for the spacex_xventue_mr strategy. Reads the audit log
# (Tab-separated event log written by POMS) + summary.json + tick-level trade
# tape and produces a self-contained HTML dashboard with embedded charts.
#
# Renders:
#   1. Headline stats panel (PnL, fills, Sharpe, DD, etc.)
#   2. Price chart with trade entry/exit markers
#   3. Equity curve (cumulative net PnL)
#   4. Per-trade table
#   5. Strategy state timeline
#
# Same dashboard works for sim AND live since both audit logs share format.
#
#   python tools/research/spacex_dashboard.py
#       --audit  results/spacex_xventue_mr/audit.jsonl
#       --summary results/spacex_xventue_mr/summary.json
#       --out    results/spacex_xventue_mr/dashboard.html

import argparse, json, os, re, sys
from datetime import datetime, timezone
from pathlib import Path
import base64
import io

import pandas as pd
import numpy as np
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt


def parse_audit(audit_path):
    """Audit log format (greenbank2): TS_NS\\tEVENT_TYPE\\tDATA
    Event types include: heartbeat, intent, ack, fill, reject, warmup, ..."""
    rows = []
    with open(audit_path) as fh:
        for line in fh:
            line = line.rstrip('\n')
            if not line: continue
            parts = line.split('\t', 2)
            if len(parts) < 2: continue
            try:
                ts_ns = int(parts[0])
            except ValueError:
                continue
            event = parts[1]
            data  = parts[2] if len(parts) > 2 else ''
            if event == 'heartbeat':
                continue   # skip — too many
            rows.append({'ts_ns': ts_ns, 'event': event, 'data': data})
    return pd.DataFrame(rows)


def parse_fills(events):
    """Audit fill format:
       'client_id=N order_id=M side=ask|bid price=P qty=Q maker=B fee=F'"""
    fills = []
    pat = re.compile(
        r'client_id=(\d+)\s+order_id=(\d+)\s+side=(ask|bid)\s+price=(\d+)\s+qty=(\d+)'
        r'\s+maker=(\d+)\s+fee=([\-\d\.]+)'
    )
    cumulative_inv = 0
    cumulative_mtm = 0.0
    for _, r in events[events['event']=='fill'].iterrows():
        m = pat.search(r['data'])
        if not m: continue
        cid   = int(m.group(1))
        side  = m.group(3)              # 'ask' or 'bid'
        side_str = 'BUY' if side == 'bid' else 'SELL'
        qty   = int(m.group(5))
        price = int(m.group(4))
        fee   = float(m.group(7))
        delta_inv = qty if side == 'bid' else -qty
        cumulative_inv += delta_inv
        fills.append({
            'ts_ns': r['ts_ns'], 'mkt': 0, 'side': side_str, 'qty': qty,
            'price_ticks': price, 'cid': cid,
            'maker': bool(int(m.group(6))), 'fee': fee,
            'inv': cumulative_inv, 'cash': 0.0, 'mtm': 0.0,
        })
    df = pd.DataFrame(fills)
    if df.empty: return df
    # Compute running mtm using mark-to-market at each fill: cash + inv × last_price
    # Cash accrued from sells minus buys: cash += sell_qty * price - buy_qty * price - fee.
    cash = 0.0
    mtms = []
    for r in df.itertuples():
        price_usd = r.price_ticks * 0.01
        notional  = r.qty * 0.001 * price_usd  # lot_size = 0.001
        if r.side == 'BUY':
            cash -= notional
        else:
            cash += notional
        cash -= r.fee
        inv_value_usd = (r.inv * 0.001) * price_usd
        mtms.append(cash + inv_value_usd)
    df['mtm'] = mtms
    df['cash'] = mtms  # approximation when residual inv == 0
    return df


def parse_intents(events):
    """submit format:
       'client_id=N market=M kind=market|limit side=ask|bid price=P qty=Q'"""
    pat = re.compile(
        r'client_id=(\d+)\s+market=(\d+)\s+kind=\w+\s+side=(ask|bid)\s+price=(-?\d+)\s+qty=(\d+)')
    out = []
    for _, r in events[events['event'] == 'submit'].iterrows():
        m = pat.search(r['data'])
        if not m: continue
        out.append({'ts_ns': r['ts_ns'], 'mkt': int(m.group(2)),
                    'side': 'BUY' if m.group(3)=='bid' else 'SELL',
                    'qty': int(m.group(5)),
                    'price_ticks': int(m.group(4)),
                    'cid': int(m.group(1))})
    return pd.DataFrame(out)


def fig_to_b64(fig):
    buf = io.BytesIO()
    fig.savefig(buf, format='png', dpi=120, bbox_inches='tight')
    plt.close(fig)
    return base64.b64encode(buf.getvalue()).decode('ascii')


def render_dashboard(args):
    audit = parse_audit(args.audit)
    summary = json.loads(Path(args.summary).read_text()) if Path(args.summary).exists() else {}
    fills = parse_fills(audit)
    print(f'  audit events (non-heartbeat): {len(audit)}', file=sys.stderr)
    print(f'  fills parsed: {len(fills)}', file=sys.stderr)

    # Convert timestamps to UTC datetimes for plotting.
    if not fills.empty:
        fills['dt'] = pd.to_datetime(fills['ts_ns'], unit='ns', utc=True)
        fills['price_usd'] = fills['price_ticks'] * 0.01  # tick=0.01 from config

    # Reconstruct equity curve from fills (cumulative mtm at fill time).
    equity = fills[['dt','mtm']].copy() if not fills.empty else pd.DataFrame(columns=['dt','mtm'])

    # Optional: price tape (vntl) for chart context
    px_tape = None
    if args.unified_csv and Path(args.unified_csv).exists():
        df = pd.read_csv(args.unified_csv)
        df['ts'] = pd.to_datetime(df['ts'], utc=True, format='ISO8601')
        df = df[(df['venue']=='hl:vntl:SPACEX') & (df['price']>10)]
        if not fills.empty:
            df = df[df['ts'] >= fills['dt'].min() - pd.Timedelta(hours=2)]
            df = df[df['ts'] <= fills['dt'].max() + pd.Timedelta(hours=2)]
        # 1-min VWAP for snappy chart
        sub = df.set_index('ts').sort_index()
        g = sub.groupby(pd.Grouper(freq='1min'))
        px_tape = g.apply(lambda x: (x['price']*x['size']).sum()/x['size'].sum() if len(x) else np.nan).dropna()
        print(f'  price tape: {len(px_tape)} 1-min bars', file=sys.stderr)

    # ─── chart 1: price + entries/exits + equity ───
    fig = plt.figure(figsize=(14, 9))
    gs  = fig.add_gridspec(3, 1, height_ratios=[2, 1.2, 1.2], hspace=0.4)

    ax = fig.add_subplot(gs[0])
    if px_tape is not None and not px_tape.empty:
        ax.plot(px_tape.index, px_tape.values, color='#d62728', linewidth=1.0, label='vntl:SPACEX 1m VWAP')
    if not fills.empty:
        # Mark entries (cid even cycle) vs exits (odd cycle within trade)
        for _, f in fills.iterrows():
            color = 'green' if f['side'] == 'BUY' else 'red'
            marker = '^' if f['side'] == 'BUY' else 'v'
            ax.scatter([f['dt']], [f['price_usd']], marker=marker, c=color, s=85,
                       alpha=0.85, edgecolor='black', linewidth=0.7, zorder=5)
    ax.set_ylabel('Price (USD)')
    ax.set_title(f'spacex_xventue_mr — {summary.get("days_sampled","?")} days, '
                 f'{summary.get("fills",0)} fills, '
                 f'net PnL ${summary.get("total_pnl_usd",0):.2f}',
                 fontsize=13, fontweight='bold')
    ax.legend(loc='upper left')
    ax.grid(alpha=0.3)

    ax = fig.add_subplot(gs[1], sharex=ax)
    if not equity.empty:
        ax.plot(equity['dt'], equity['mtm'], color='black', linewidth=2, drawstyle='steps-post')
        ax.fill_between(equity['dt'], equity['mtm'], 0,
                        where=(equity['mtm']>=0), color='green', alpha=0.18, step='post')
        ax.fill_between(equity['dt'], equity['mtm'], 0,
                        where=(equity['mtm']<0),  color='red',   alpha=0.18, step='post')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.set_ylabel('Cumulative MTM ($)')
    ax.grid(alpha=0.3)

    ax = fig.add_subplot(gs[2], sharex=ax)
    if not fills.empty:
        ax.step(fills['dt'], fills['inv'], color='#1f77b4', linewidth=1.5, where='post')
        ax.fill_between(fills['dt'], fills['inv'], 0, alpha=0.18, color='#1f77b4', step='post')
    ax.axhline(0, color='black', linewidth=0.5)
    ax.set_ylabel('Inventory (lots)')
    ax.set_xlabel('Time (UTC)')
    ax.grid(alpha=0.3)

    chart_b64 = fig_to_b64(fig)

    # ─── headline metrics card ───
    def fmt_usd(v): return f"${float(v):,.2f}" if v is not None else "—"
    def fmt_int(v): return f"{int(v):,}" if v is not None else "—"
    def fmt_pct(v): return f"{float(v):.2f}%" if v is not None else "—"
    s = summary
    cards = [
        ('Net PnL',           fmt_usd(s.get('total_pnl_usd'))),
        ('Total Notional',    fmt_usd(s.get('total_notional_traded_usd'))),
        ('Fees',              fmt_usd(s.get('total_fees_usd'))),
        ('Funding',           fmt_usd(s.get('total_funding_usd'))),
        ('Peak MTM',          fmt_usd(s.get('peak_mtm'))),
        ('Trough MTM',        fmt_usd(s.get('trough_mtm'))),
        ('Max DD',            fmt_usd(s.get('max_drawdown_usd'))),
        ('Sharpe (daily, ann)', f"{float(s.get('daily_sharpe_ann') or 0):.2f}"),
        ('Fills',             fmt_int(s.get('fills'))),
        ('Buy / Sell',        f"{int(s.get('fills_buy') or 0)} / {int(s.get('fills_sell') or 0)}"),
        ('Intents',           fmt_int(s.get('intents'))),
        ('Rejects',           fmt_int(s.get('rejects'))),
        ('Days sampled',      fmt_int(s.get('days_sampled'))),
        ('% days positive',   fmt_pct(s.get('pct_days_positive'))),
        ('Top day share',     fmt_pct(s.get('top_day_pnl_share_pct'))),
        ('Residual inv',      ','.join(str(x) for x in (s.get('residual_inventory') or [])[:2])),
    ]
    cards_html = '\n'.join(
        f'<div class="card"><div class="card-label">{k}</div><div class="card-value">{v}</div></div>'
        for k, v in cards
    )

    # ─── trade table ───
    rows_html = ''
    if not fills.empty:
        # Pair entries with exits via cumulative inventory crossing zero
        # Simpler: just dump every fill chronologically
        for _, f in fills.iterrows():
            rows_html += (
                f'<tr><td>{f["dt"].strftime("%Y-%m-%d %H:%M:%S")}</td>'
                f'<td>{f["mkt"]}</td>'
                f'<td class="{"buy" if f["side"]=="BUY" else "sell"}">{f["side"]}</td>'
                f'<td>{f["qty"]}</td>'
                f'<td>${f["price_usd"]:.2f}</td>'
                f'<td>${f["fee"]:.2f}</td>'
                f'<td>{f["inv"]}</td>'
                f'<td>${f["mtm"]:.2f}</td>'
                f'<td>{"maker" if f["maker"] else "taker"}</td>'
                f'</tr>'
            )

    # ─── final HTML ───
    html = f"""<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<title>spacex_xventue_mr dashboard</title>
<style>
  body {{ font-family: -apple-system, system-ui, sans-serif; margin: 0; padding: 20px;
         background: #f4f6f9; color: #1a1d21; }}
  h1 {{ font-size: 22px; margin: 0 0 4px; }}
  .sub {{ color: #6b7280; font-size: 13px; margin-bottom: 24px; }}
  .cards {{ display: grid; grid-template-columns: repeat(auto-fit, minmax(170px, 1fr));
            gap: 12px; margin-bottom: 28px; }}
  .card {{ background: white; border-radius: 10px; padding: 14px 16px;
           box-shadow: 0 1px 3px rgba(0,0,0,.07); }}
  .card-label {{ font-size: 11px; color: #6b7280; text-transform: uppercase; letter-spacing: .04em; }}
  .card-value {{ font-size: 20px; font-weight: 600; margin-top: 4px; color: #111827; }}
  .chart {{ background: white; border-radius: 10px; padding: 16px; box-shadow: 0 1px 3px rgba(0,0,0,.07);
            margin-bottom: 24px; }}
  .chart img {{ max-width: 100%; height: auto; }}
  table {{ width: 100%; border-collapse: collapse; background: white; border-radius: 10px;
           overflow: hidden; box-shadow: 0 1px 3px rgba(0,0,0,.07); }}
  th, td {{ padding: 8px 12px; text-align: left; font-size: 13px;
            border-bottom: 1px solid #eef0f3; }}
  th {{ background: #f9fafb; font-weight: 600; color: #374151; }}
  td.buy {{ color: #047857; font-weight: 600; }}
  td.sell {{ color: #b91c1c; font-weight: 600; }}
  .footer {{ font-size: 11px; color: #6b7280; margin-top: 24px; }}
</style></head>
<body>
<h1>spacex_xventue_mr — production dashboard</h1>
<div class="sub">Cross-venue mean reversion: vntl:SPACEX (Ventuals) ↔ xyz:SPCX (XYZ Markets).
  Same strategy code drives sim and live HL. Built from <code>{args.audit}</code> +
  <code>{args.summary}</code>. Generated {datetime.utcnow().isoformat()}Z.</div>

<div class="cards">{cards_html}</div>

<div class="chart">
  <img src="data:image/png;base64,{chart_b64}" alt="strategy chart">
</div>

<h2 style="font-size:16px;margin-bottom:8px;">Trade tape ({len(fills)} fills)</h2>
<table>
<thead><tr><th>Time (UTC)</th><th>Market</th><th>Side</th><th>Qty</th>
<th>Price</th><th>Fee</th><th>Inv after</th><th>MTM</th><th>Maker/Taker</th></tr></thead>
<tbody>{rows_html}</tbody>
</table>

<div class="footer">
  greenbank2 / spacex_xventue_mr — strategy=<code>{summary.get("strategy","spacex_xventue_mr")}</code>,
  venue=<code>{summary.get("venue","sim")}</code>.
  To deploy live: swap SimVenue → HyperliquidVenue in <code>apps/spacex_mr_run.cpp</code> and run the same launcher.
</div>
</body></html>
"""
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(html)
    print(f'wrote {out}', file=sys.stderr)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--audit',   default='results/spacex_xventue_mr/audit.jsonl')
    ap.add_argument('--summary', default='results/spacex_xventue_mr/summary.json')
    ap.add_argument('--out',     default='results/spacex_xventue_mr/dashboard.html')
    ap.add_argument('--unified-csv', default='results/spacex_unified.csv')
    args = ap.parse_args()
    render_dashboard(args)


if __name__ == '__main__':
    main()
