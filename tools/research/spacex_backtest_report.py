#!/usr/bin/env python3
# tools/research/spacex_backtest_report.py
#
# Full backtest report for a spacex_xventue_mr run. Reads audit.jsonl +
# summary.json + the underlying price data, computes per-trade stats +
# rolling equity, and emits:
#   results/<run>/report.html      — single page, embedded charts
#   results/<run>/trades.csv       — per round-trip
#   results/<run>/statistics.json  — sharpe, hit rate, profit factor, etc.
#
# Usage:
#   tools/research/spacex_backtest_report.py results/spacex_fuller_revert

import base64
import io
import json
import math
import re
import sys
from datetime import timezone
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.dates as mdates
import numpy as np
import pandas as pd

ROOT = Path("/Users/order66/Documents/GitHub/greenbank2")
UNIFIED = ROOT / "results" / "spacex_unified_hl.csv"
TICK = 0.01
LOT = 0.001

def parse_audit(path):
    fills = []
    fill_pat = re.compile(
        r"^(\d+)\tfill\tclient_id=(\d+) order_id=\d+ side=(\w+) "
        r"price=(-?\d+) qty=(\d+) maker=\d+ fee=([-\d\.]+)"
    )
    submit_pat = re.compile(
        r"^(\d+)\tsubmit\tclient_id=(\d+) market=(\d+) kind=(\w+) "
        r"side=(\w+) price=(-?\d+) qty=(\d+)"
    )
    submits = []
    with open(path) as f:
        for line in f:
            m = fill_pat.match(line)
            if m:
                ts, cid, side, px, qty, fee = m.groups()
                fills.append(dict(ts_ns=int(ts), client_id=int(cid),
                                  side=side, px_ticks=int(px), qty_lots=int(qty),
                                  fee=float(fee)))
                continue
            m = submit_pat.match(line)
            if m:
                ts, cid, mkt, kind, side, px, qty = m.groups()
                submits.append(dict(ts_ns=int(ts), client_id=int(cid),
                                    market=int(mkt), kind=kind, side=side,
                                    px_ticks=int(px), qty_lots=int(qty)))
    df_f = pd.DataFrame(fills)
    df_s = pd.DataFrame(submits)
    if not df_f.empty:
        df_f["ts"] = pd.to_datetime(df_f.ts_ns, unit="ns", utc=True)
        df_f["px"] = df_f.px_ticks * TICK
        df_f["qty"] = df_f.qty_lots * LOT
        df_f["notional"] = df_f.px * df_f.qty
    return df_s, df_f


def pair_round_trips(fills):
    rts = []
    open_pos = None
    for _, f in fills.iterrows():
        if open_pos is None:
            open_pos = dict(
                entry_ts=f.ts, entry_px=f.px, entry_side=f.side,
                entry_qty=f.qty, entry_fee=f.fee, entry_cid=f.client_id,
                entry_notional=f.notional,
            )
        else:
            entry_dir = +1 if open_pos["entry_side"] == "bid" else -1
            close_dir = +1 if f.side == "bid" else -1
            if close_dir == -entry_dir:
                pnl = entry_dir * (f.px - open_pos["entry_px"]) * f.qty
                fees = open_pos["entry_fee"] + f.fee
                hold_s = (f.ts - open_pos["entry_ts"]).total_seconds()
                rts.append(dict(
                    entry_ts=open_pos["entry_ts"], entry_px=open_pos["entry_px"],
                    exit_ts=f.ts,                  exit_px=f.px,
                    side="LONG" if entry_dir > 0 else "SHORT",
                    qty=f.qty,
                    notional=open_pos["entry_notional"],
                    hold_s=hold_s,
                    gross_pnl=pnl, fees=fees, net_pnl=pnl - fees,
                    return_bps = 1e4 * (pnl - fees) / open_pos["entry_notional"],
                    entry_cid=open_pos["entry_cid"], exit_cid=f.client_id,
                ))
                open_pos = None
    return pd.DataFrame(rts)


def stats(rts, equity):
    if rts.empty:
        return {}
    wins   = rts[rts.net_pnl > 0]
    losses = rts[rts.net_pnl < 0]
    gross_win  = float(wins.net_pnl.sum())
    gross_loss = float(-losses.net_pnl.sum())
    n = len(rts)
    eq_diff = equity.diff().dropna() if len(equity) > 1 else pd.Series([0.0])
    sharpe = float(eq_diff.mean() / eq_diff.std() * math.sqrt(252)) if eq_diff.std() > 0 else 0.0
    rolling_max = equity.cummax()
    dd = (equity - rolling_max)
    out = dict(
        n_trades=int(n),
        hit_rate=float(len(wins) / n) if n else 0.0,
        avg_win=float(wins.net_pnl.mean()) if not wins.empty else 0.0,
        avg_loss=float(losses.net_pnl.mean()) if not losses.empty else 0.0,
        best_trade=float(rts.net_pnl.max()),
        worst_trade=float(rts.net_pnl.min()),
        gross_pnl=float(rts.gross_pnl.sum()),
        net_pnl=float(rts.net_pnl.sum()),
        total_fees=float(rts.fees.sum()),
        total_notional=float(rts.notional.sum()),
        profit_factor=float(gross_win / gross_loss) if gross_loss > 0 else float("inf"),
        expectancy_usd=float(rts.net_pnl.mean()),
        expectancy_bps=float(rts.return_bps.mean()),
        avg_hold_s=float(rts.hold_s.mean()),
        median_hold_s=float(rts.hold_s.median()),
        max_drawdown_usd=float(dd.min()),
        equity_sharpe_daily_ann=sharpe,
    )
    return out


def render(out_dir, summary, rts, fills, prices_v, prices_x):
    cfg_audit = out_dir / "audit.jsonl"
    n_trades = len(rts)

    fig = plt.figure(figsize=(20, 14))
    gs = fig.add_gridspec(4, 2, height_ratios=[3, 3, 2, 2], hspace=0.45, wspace=0.18)

    # ── 1: vntl + xyz price with trade markers ─────────────────────────
    ax1 = fig.add_subplot(gs[0, :])
    ax1.plot(prices_v.ts, prices_v.price, color="#1f77b4", lw=0.5, alpha=0.85,
             label=f"vntl:SPACEX ({len(prices_v):,})")
    ax1b = ax1.twinx()
    ax1b.plot(prices_x.ts, prices_x.price, color="#d62728", lw=0.5, alpha=0.85,
              label=f"xyz:SPCX ({len(prices_x):,})")
    for _, t in rts.iterrows():
        c = "#2ca02c" if t.net_pnl > 0 else "#c0392b"
        ax1.scatter(t.entry_ts, t.entry_px, color=c, s=120,
                    marker="^" if t.side == "LONG" else "v",
                    zorder=5, edgecolor="black", lw=0.8)
        ax1.scatter(t.exit_ts, t.exit_px, color=c, s=120, marker="x", zorder=5, lw=2.4)
        ax1.plot([t.entry_ts, t.exit_ts], [t.entry_px, t.exit_px], color=c, lw=1.2, alpha=0.7)
    ax1.set_ylabel("vntl px (USD)", color="#1f77b4"); ax1b.set_ylabel("xyz px (USD)", color="#d62728")
    ax1.set_title(f"Price tape with trades — n={n_trades}", fontsize=12, loc="left")
    ax1.grid(True, alpha=0.25)
    ax1.xaxis.set_major_formatter(mdates.DateFormatter("%m-%d %H:%M"))

    # ── 2: log-ratio spread ────────────────────────────────────────────
    ax2 = fig.add_subplot(gs[1, :], sharex=ax1)
    v_s = prices_v.sort_values("ts").rename(columns={"price":"vntl"})
    x_s = prices_x.sort_values("ts").rename(columns={"price":"xyz"})
    merged = pd.merge_asof(v_s[["ts","vntl"]], x_s[["ts","xyz"]],
                            on="ts", direction="backward",
                            tolerance=pd.Timedelta(seconds=120))
    merged = merged.dropna()
    merged["lr"] = np.log(merged.vntl) - np.log(merged.xyz)
    ax2.plot(merged.ts, merged.lr, color="#444", lw=0.5)
    mu, sd = merged.lr.mean(), merged.lr.std()
    ax2.axhline(mu,        color="#666", lw=0.5)
    ax2.axhline(mu + 1.5*sd, color="#888", lw=0.5, ls="--", label="±1.5σ (entry)")
    ax2.axhline(mu - 1.5*sd, color="#888", lw=0.5, ls="--")
    ax2.axhline(mu - 0.5*sd, color="#aaa", lw=0.5, ls=":", label="−0.5σ (fuller exit)")
    ax2.axhline(mu + 0.5*sd, color="#aaa", lw=0.5, ls=":")
    for _, t in rts.iterrows():
        c = "#2ca02c" if t.net_pnl > 0 else "#c0392b"
        ax2.axvspan(t.entry_ts, t.exit_ts, color=c, alpha=0.10)
    ax2.set_ylabel("log(vntl) − log(xyz)")
    ax2.set_title(f"Spread — global μ={mu:+.3f} σ={sd:.4f} (strategy uses rolling 20k-tick window)",
                  fontsize=12, loc="left")
    ax2.grid(True, alpha=0.25)
    ax2.legend(loc="upper right", fontsize=9)

    # ── 3: cumulative equity curve ─────────────────────────────────────
    ax3 = fig.add_subplot(gs[2, 0])
    if not rts.empty:
        eq = rts.sort_values("exit_ts").copy()
        eq["cum"] = eq.net_pnl.cumsum()
        ax3.step(eq.exit_ts, eq.cum, where="post", color="#2ca02c", lw=2)
        ax3.fill_between(eq.exit_ts, eq.cum, 0, where=(eq.cum >= 0), color="#2ca02c", alpha=0.15, step="post")
        ax3.fill_between(eq.exit_ts, eq.cum, 0, where=(eq.cum < 0),  color="#c0392b", alpha=0.15, step="post")
    ax3.axhline(0, color="black", lw=0.5)
    ax3.set_ylabel("cum net PnL ($)")
    ax3.set_title("Equity curve", fontsize=12, loc="left")
    ax3.grid(True, alpha=0.25)
    ax3.xaxis.set_major_formatter(mdates.DateFormatter("%m-%d"))

    # ── 4: trade PnL bar ────────────────────────────────────────────────
    ax4 = fig.add_subplot(gs[2, 1])
    if not rts.empty:
        rts_sorted = rts.sort_values("entry_ts").reset_index(drop=True)
        colors = ["#2ca02c" if v > 0 else "#c0392b" for v in rts_sorted.net_pnl]
        ax4.bar(range(len(rts_sorted)), rts_sorted.net_pnl, color=colors, edgecolor="black", lw=0.4)
        for i, v in enumerate(rts_sorted.net_pnl):
            ax4.text(i, v + (max(abs(rts_sorted.net_pnl))*0.04 * (1 if v > 0 else -1)),
                     f"{v:+.0f}", ha="center", fontsize=8, color=colors[i])
    ax4.axhline(0, color="black", lw=0.5)
    ax4.set_xlabel("trade #")
    ax4.set_ylabel("net PnL ($)")
    ax4.set_title("Per-trade PnL", fontsize=12, loc="left")
    ax4.grid(True, alpha=0.25)

    # ── 5: daily PnL bar ────────────────────────────────────────────────
    ax5 = fig.add_subplot(gs[3, 0])
    daily = summary.get("daily_mtm", [])
    if daily:
        daily_pnl = [daily[0]] + [daily[i] - daily[i-1] for i in range(1, len(daily))]
        colors = ["#2ca02c" if v > 0 else ("#c0392b" if v < 0 else "#888") for v in daily_pnl]
        ax5.bar(range(len(daily_pnl)), daily_pnl, color=colors, edgecolor="black", lw=0.4)
        for i, v in enumerate(daily_pnl):
            if v != 0:
                ax5.text(i, v + (max(daily_pnl)*0.03 if v>0 else min(daily_pnl)*0.05),
                         f"{v:+.0f}", ha="center", fontsize=8, color=colors[i])
    ax5.axhline(0, color="black", lw=0.5)
    ax5.set_xlabel("day")
    ax5.set_ylabel("daily PnL ($)")
    ax5.set_title("Daily PnL", fontsize=12, loc="left")
    ax5.grid(True, alpha=0.25)

    # ── 6: hold-time / return scatter ───────────────────────────────────
    ax6 = fig.add_subplot(gs[3, 1])
    if not rts.empty:
        colors = ["#2ca02c" if v > 0 else "#c0392b" for v in rts.net_pnl]
        ax6.scatter(rts.hold_s/60, rts.return_bps, c=colors, s=80, edgecolor="black", lw=0.5)
        for _, t in rts.iterrows():
            ax6.annotate(f"{t.side}", (t.hold_s/60, t.return_bps),
                         fontsize=7, ha="left", va="bottom", color="#555")
    ax6.axhline(0, color="black", lw=0.5)
    ax6.set_xlabel("hold time (min)")
    ax6.set_ylabel("return (bps)")
    ax6.set_title("Hold-time vs return", fontsize=12, loc="left")
    ax6.grid(True, alpha=0.25)

    fig.suptitle(
        f"SpaceX cross-venue MR — fuller-revert backtest report\n"
        f"window: {prices_v.ts.min().strftime('%Y-%m-%d')} → {prices_v.ts.max().strftime('%Y-%m-%d')}   "
        f"|   trades={n_trades}   |   net=${rts.net_pnl.sum():+.2f}   |   fees=${rts.fees.sum():.2f}",
        fontsize=14, y=0.995,
    )
    fig.subplots_adjust(top=0.94, bottom=0.05, left=0.05, right=0.95)

    img_path = out_dir / "report_chart.png"
    fig.savefig(img_path, dpi=110, bbox_inches="tight")
    return img_path


def main():
    if len(sys.argv) < 2:
        print("usage: spacex_backtest_report.py <results_dir>", file=sys.stderr)
        sys.exit(2)
    out_dir = Path(sys.argv[1])
    audit_path = out_dir / "audit.jsonl"
    summary_path = out_dir / "summary.json"
    if not audit_path.exists() or not summary_path.exists():
        print(f"missing audit.jsonl or summary.json in {out_dir}", file=sys.stderr); sys.exit(2)

    with open(summary_path) as f: summary = json.load(f)
    submits, fills = parse_audit(audit_path)
    rts = pair_round_trips(fills) if not fills.empty else pd.DataFrame()
    print(f"parsed {len(submits)} submits, {len(fills)} fills, {len(rts)} round trips")

    # Load price data for the report window
    if not fills.empty:
        t_lo = fills.ts.min() - pd.Timedelta(hours=24)
        t_hi = fills.ts.max() + pd.Timedelta(hours=24)
    else:
        t_lo = pd.Timestamp("2026-05-17", tz="UTC"); t_hi = pd.Timestamp("2026-05-26", tz="UTC")
    df = pd.read_csv(UNIFIED, usecols=["source","ts_ms","price","size"])
    df["ts"] = pd.to_datetime(df.ts_ms, unit="ms", utc=True)
    df = df[(df.ts >= t_lo) & (df.ts <= t_hi)]
    v = df[df.source == "hl:vntl:SPACEX"][["ts","price"]].sort_values("ts").reset_index(drop=True)
    x = df[df.source == "hl:xyz:SPCX" ][["ts","price"]].sort_values("ts").reset_index(drop=True)
    print(f"price tape: vntl={len(v):,}  xyz={len(x):,}")

    # Equity curve for stats
    if not rts.empty:
        eq = rts.sort_values("exit_ts").copy()
        eq["cum"] = eq.net_pnl.cumsum()
        equity = eq.set_index("exit_ts").cum
    else:
        equity = pd.Series([0.0])
    st = stats(rts, equity)
    with open(out_dir / "statistics.json", "w") as f: json.dump(st, f, indent=2)
    print(f"\nstatistics: {json.dumps(st, indent=2)}")

    if not rts.empty:
        rts.to_csv(out_dir / "trades.csv", index=False)
        print(f"wrote {out_dir/'trades.csv'}")

    img_path = render(out_dir, summary, rts, fills, v, x)
    print(f"wrote {img_path}")

    # HTML report
    with open(img_path, "rb") as f: img_b64 = base64.b64encode(f.read()).decode()
    rows_html = ""
    for i, t in rts.iterrows():
        sign = "+" if t.net_pnl > 0 else ""
        rows_html += (
            f"<tr><td>{i+1}</td><td>{t.side}</td>"
            f"<td>{t.entry_ts.strftime('%Y-%m-%d %H:%M:%S')}</td>"
            f"<td>{t.exit_ts.strftime('%Y-%m-%d %H:%M:%S')}</td>"
            f"<td>{t.hold_s/60:.1f}m</td>"
            f"<td>${t.entry_px:,.2f}</td><td>${t.exit_px:,.2f}</td>"
            f"<td>{t.qty:.3f}</td><td>${t.notional:,.0f}</td>"
            f"<td>${t.gross_pnl:+,.2f}</td><td>${t.fees:.2f}</td>"
            f"<td class='{'p' if t.net_pnl>0 else 'n'}'>${sign}{t.net_pnl:,.2f}</td>"
            f"<td>{t.return_bps:+.1f}</td></tr>"
        )
    stat_rows = "".join(f"<tr><td>{k}</td><td>{v:.4f}</td></tr>" for k,v in st.items())
    html = f"""<!doctype html><html><head><meta charset='utf-8'>
<title>SpaceX MR — Backtest Report</title>
<style>
body{{font-family:-apple-system,BlinkMacSystemFont,sans-serif;margin:24px;color:#222;}}
h1{{font-size:22px;margin:0 0 4px;}}
h2{{font-size:16px;margin:24px 0 8px;border-bottom:1px solid #ddd;padding-bottom:4px;}}
table{{border-collapse:collapse;font-size:12px;}}
th,td{{border:1px solid #ddd;padding:4px 8px;text-align:right;}}
th{{background:#f5f5f5;text-align:left;}}
td:first-child,th:first-child{{text-align:left;}}
.p{{color:#15803d;font-weight:600;}}.n{{color:#b91c1c;font-weight:600;}}
img{{max-width:100%;border:1px solid #eee;}}
.meta{{color:#666;font-size:12px;}}
</style></head><body>
<h1>SpaceX cross-venue MR — fuller-revert backtest</h1>
<div class='meta'>
  Run dir: <code>{out_dir}</code><br>
  Strategy: <code>spacex_xventue_mr</code> (mode=vntl_only, exit_z=−0.5)<br>
  Window: {pd.Timestamp(t_lo).strftime('%Y-%m-%d')} → {pd.Timestamp(t_hi).strftime('%Y-%m-%d')}<br>
  Same C++ code path as live (same binary, swap --venue sim → --venue hyperliquid_native).
</div>
<h2>Statistics</h2>
<table>{stat_rows}</table>
<h2>Chart</h2>
<img src='data:image/png;base64,{img_b64}'/>
<h2>Per-trade tape</h2>
<table>
<tr><th>#</th><th>side</th><th>entry</th><th>exit</th><th>hold</th>
<th>entry px</th><th>exit px</th><th>qty</th><th>notional</th>
<th>gross</th><th>fees</th><th>net</th><th>bps</th></tr>
{rows_html}
</table>
</body></html>"""
    rpt = out_dir / "report.html"
    with open(rpt, "w") as f: f.write(html)
    print(f"wrote {rpt}")


if __name__ == "__main__":
    main()
