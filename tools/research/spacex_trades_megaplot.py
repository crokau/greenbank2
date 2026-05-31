#!/usr/bin/env python3
# tools/research/spacex_trades_megaplot.py
#
# Presentable trade report for the SpaceX cross-venue MR production sim.
# Produces a single PNG with:
#   1. KPI strip (trade count, gross/fees/net, win rate, etc.)
#   2. Day-of overview: full-day vntl/10 + xyz line with every entry/exit marker
#   3. Log-spread overview: same window, log(vntl)-log(xyz) with markers
#   4. One detail card per trade in a 2-column grid (price + spread, ±30min)
#
# vntl:SPACEX is a 10x-multiplier contract on the same SpaceX shares as
# xyz:SPCX, so plotting vntl ÷ 10 brings both legs onto a comparable scale.
# The strategy itself uses log(vntl)-log(xyz) which is scale-invariant.

import re
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.dates as mdates
import numpy as np
import pandas as pd

ROOT    = Path("/Users/order66/Documents/GitHub/greenbank2")
UNIFIED = ROOT / "results" / "spacex_unified_hl.csv"
AUDIT   = ROOT / "results" / "spacex_xventue_mr" / "audit.jsonl"
OUT     = ROOT / "results" / "spacex_xventue_mr" / "trades_megaplot.png"

T0_MS = 1779148800000          # 2026-05-20 00:00 UTC
T1_MS = T0_MS + 86400_000 * 7  # +7 days

LEAD_S = 30 * 60
TAIL_S = 30 * 60
TICK = 0.01
LOT  = 0.001
MULT = 10.0

C_VNTL  = "#1d4ed8"   # dark blue
C_XYZ   = "#ea580c"   # dark orange
C_WIN   = "#15803d"   # green
C_LOSS  = "#b91c1c"   # red
C_GRID  = "#e2e8f0"
C_NEUT  = "#475569"
C_AXIS  = "#334155"
C_BG    = "white"

plt.rcParams.update({
    "font.family":       "DejaVu Sans",
    "font.size":         11,
    "axes.titlesize":    12,
    "axes.labelsize":    11,
    "axes.edgecolor":    C_AXIS,
    "axes.linewidth":    0.9,
    "axes.grid":         True,
    "grid.color":        C_GRID,
    "grid.alpha":        0.8,
    "grid.linewidth":    0.6,
    "legend.fontsize":   10,
    "legend.framealpha": 0.95,
    "legend.edgecolor":  "#cbd5e1",
    "xtick.labelsize":   10,
    "ytick.labelsize":   10,
    "figure.facecolor":  C_BG,
    "axes.facecolor":    C_BG,
})

# ─────────────────────────────────────────────────────────────────────────
# data
# ─────────────────────────────────────────────────────────────────────────

def load_prices():
    print("loading prices…", file=sys.stderr)
    df = pd.read_csv(UNIFIED, usecols=["source", "ts_ms", "price", "size"])
    df = df[(df.ts_ms >= T0_MS) & (df.ts_ms < T1_MS)].copy()
    df["ts"] = pd.to_datetime(df.ts_ms, unit="ms", utc=True)
    vntl = (df[df.source == "hl:vntl:SPACEX"][["ts", "price", "size"]]
            .sort_values("ts").reset_index(drop=True))
    xyz  = (df[df.source == "hl:xyz:SPCX"][["ts", "price", "size"]]
            .sort_values("ts").reset_index(drop=True))
    print(f"  vntl prints: {len(vntl):,}   xyz prints: {len(xyz):,}", file=sys.stderr)
    return vntl, xyz


def parse_audit_fills(path):
    rows = []
    pat = re.compile(
        r"^(\d+)\tfill\tclient_id=(\d+) order_id=\d+ side=(\w+) "
        r"price=(-?\d+) qty=(\d+) maker=\d+ fee=([-\d\.]+)"
    )
    with open(path) as f:
        for line in f:
            m = pat.match(line)
            if not m:
                continue
            ts_ns, cid, side, px, qty, fee = m.groups()
            rows.append({
                "ts_ns": int(ts_ns), "client_id": int(cid), "side": side,
                "px": int(px) * TICK, "qty": int(qty) * LOT, "fee": float(fee),
            })
    out = pd.DataFrame(rows)
    out["ts"] = pd.to_datetime(out.ts_ns, unit="ns", utc=True)
    out["notional"] = out.px * out.qty
    return out


def pair_round_trips(fills):
    rts, open_pos = [], None
    for _, f in fills.iterrows():
        if open_pos is None:
            open_pos = dict(entry_ts=f.ts, entry_px=f.px, entry_side=f.side,
                            entry_qty=f.qty, entry_fee=f.fee, entry_cid=f.client_id)
        else:
            entry_dir = +1 if open_pos["entry_side"] == "bid" else -1
            close_dir = +1 if f.side == "bid" else -1
            if close_dir == -entry_dir:
                pnl = entry_dir * (f.px - open_pos["entry_px"]) * f.qty
                fees = open_pos["entry_fee"] + f.fee
                rts.append(dict(
                    entry_ts=open_pos["entry_ts"], entry_px=open_pos["entry_px"],
                    exit_ts=f.ts, exit_px=f.px,
                    side=("LONG" if entry_dir > 0 else "SHORT"),
                    qty=f.qty, notional=open_pos["entry_px"] * f.qty,
                    gross_pnl=pnl, fees=fees, net_pnl=pnl - fees,
                ))
                open_pos = None
    return pd.DataFrame(rts)


def align_logspread(v, x):
    if v.empty or x.empty:
        return pd.DataFrame(columns=["ts", "vntl_px", "xyz_px", "lr"])
    merged = pd.merge_asof(
        v[["ts", "price"]].rename(columns={"price": "vntl_px"}),
        x[["ts", "price"]].rename(columns={"price": "xyz_px"}),
        on="ts", direction="backward", tolerance=pd.Timedelta(seconds=60),
    ).dropna(subset=["xyz_px"])
    merged["lr"] = np.log(merged.vntl_px) - np.log(merged.xyz_px)
    return merged

# ─────────────────────────────────────────────────────────────────────────
# rendering
# ─────────────────────────────────────────────────────────────────────────

def draw_header(ax, rts):
    ax.axis("off")
    n = len(rts)
    w = (rts.net_pnl > 0).sum()
    l = (rts.net_pnl < 0).sum()
    gross = rts.gross_pnl.sum()
    fees  = rts.fees.sum()
    net   = rts.net_pnl.sum()
    notion = rts.notional.sum() * 2
    win_rate = w / n if n else 0
    avg_win  = rts[rts.net_pnl > 0].net_pnl.mean() if w else 0
    avg_loss = rts[rts.net_pnl < 0].net_pnl.mean() if l else 0

    ax.text(0.0, 0.92,
            "SpaceX cross-venue mean reversion — production sim, 6-day window",
            ha="left", va="top", fontsize=20, fontweight="bold",
            color="#0f172a", transform=ax.transAxes)
    ax.text(0.0, 0.76,
            "2026-05-20 → 2026-05-26 UTC   |   strategy: spacex_xventue_mr (vntl_only)   "
            "|   venue: SimVenue replaying canonical .gbn   |   "
            "same code path as live HyperliquidVenue",
            ha="left", va="top", fontsize=11, color=C_NEUT,
            transform=ax.transAxes, style="italic")

    kpis = [
        ("trades",           f"{n}",                 "#0f172a"),
        ("W / L",            f"{w} / {l}",           C_NEUT),
        ("win rate",         f"{win_rate*100:.0f}%", "#0f172a"),
        ("gross PnL",        f"${gross:+,.2f}",      C_WIN if gross > 0 else C_LOSS),
        ("fees paid",        f"${fees:,.2f}",        C_NEUT),
        ("NET PnL",          f"${net:+,.2f}",        C_WIN if net > 0 else C_LOSS),
        ("notional traded",  f"${notion:,.0f}",      "#0f172a"),
        ("avg W / L",        f"${avg_win:+.0f} / ${avg_loss:+.0f}", C_NEUT),
    ]
    nk = len(kpis)
    for i, (label, val, c) in enumerate(kpis):
        x = (i + 0.5) / nk
        ax.text(x, 0.46, val, ha="center", va="center", fontsize=17,
                fontweight="bold", color=c, transform=ax.transAxes)
        ax.text(x, 0.22, label, ha="center", va="center", fontsize=10,
                color=C_NEUT, transform=ax.transAxes)

    ax.text(0.0, 0.02,
            "Note — vntl:SPACEX is a 10× contract on the same underlying as xyz:SPCX. "
            "Charts show vntl ÷ 10 to overlay both legs on the same scale. "
            "The strategy's actual signal is log(vntl) − log(xyz), which is scale-invariant.",
            ha="left", va="bottom", fontsize=10, color=C_NEUT, style="italic",
            transform=ax.transAxes)


def shade_session(ax, day_start):
    """Shade the 12-17 UTC session window."""
    s = day_start + pd.Timedelta(hours=12)
    e = day_start + pd.Timedelta(hours=17)
    ax.axvspan(s, e, color="#fef9c3", alpha=0.5, zorder=0, label="session window 12–17 UTC")


def draw_overview(ax_p, ax_s, vntl, xyz, rts):
    """Full May 20 day with every trade marked."""
    day_start = pd.Timestamp("2026-05-20", tz="UTC")
    day_end   = day_start + pd.Timedelta(days=1)
    v = vntl[(vntl.ts >= day_start) & (vntl.ts < day_end)].copy()
    x = xyz [(xyz.ts  >= day_start) & (xyz.ts  < day_end)].copy()
    v["px_norm"] = v.price / MULT

    shade_session(ax_p, day_start)
    ax_p.plot(v.ts, v.px_norm, color=C_VNTL, lw=1.1, alpha=0.95,
              label=f"vntl:SPACEX ÷ 10 ({len(v):,} prints)")
    ax_p.plot(x.ts, x.price,   color=C_XYZ,  lw=1.1, alpha=0.95,
              label=f"xyz:SPCX ({len(x):,} prints)")
    for i, t in rts.reset_index(drop=True).iterrows():
        c = C_WIN if t.net_pnl > 0 else C_LOSS
        ax_p.axvspan(t.entry_ts, t.exit_ts, color=c, alpha=0.13, zorder=0)
        mk = "^" if t.side == "LONG" else "v"
        ax_p.scatter([t.entry_ts], [t.entry_px / MULT], color=c, s=160,
                     marker=mk, zorder=5, edgecolor="black", lw=1.0)
        ax_p.scatter([t.exit_ts],  [t.exit_px  / MULT], color=c, s=160,
                     marker="X",  zorder=5, edgecolor="black", lw=1.0)
        ax_p.annotate(f"#{i+1} {t.side}\n${t.net_pnl:+.0f}",
                      (t.entry_ts, t.entry_px / MULT),
                      xytext=(0, 14), textcoords="offset points",
                      ha="center", fontsize=9, fontweight="bold", color=c)
    ax_p.set_title("Overview — every trade across May 20  (full day, 00:00 → 24:00 UTC)",
                   loc="left", fontsize=14, fontweight="bold", color="#0f172a", pad=8)
    ax_p.set_ylabel("price (USD)")
    ax_p.legend(loc="upper left", ncol=3)
    ax_p.xaxis.set_major_formatter(mdates.DateFormatter("%H:%M"))

    # log-spread overview
    spread_df = align_logspread(v, x)
    if not spread_df.empty:
        ax_s.plot(spread_df.ts, spread_df.lr, color=C_NEUT, lw=0.9,
                  label="log(vntl) − log(xyz)")
        mu, sd = spread_df.lr.mean(), spread_df.lr.std()
        ax_s.axhline(mu,      color="#64748b", lw=0.7, ls="-",  alpha=0.7,
                     label=f"day μ = {mu:.3f}")
        ax_s.axhline(mu + sd, color="#64748b", lw=0.7, ls="--", alpha=0.5,
                     label=f"μ ± 1σ ({sd:.3f})")
        ax_s.axhline(mu - sd, color="#64748b", lw=0.7, ls="--", alpha=0.5)
    shade_session(ax_s, day_start)
    for _, t in rts.iterrows():
        c = C_WIN if t.net_pnl > 0 else C_LOSS
        ax_s.axvspan(t.entry_ts, t.exit_ts, color=c, alpha=0.13, zorder=0)
        ax_s.axvline(t.entry_ts, color=c, lw=1.4, ls="--", alpha=0.9)
        ax_s.axvline(t.exit_ts,  color=c, lw=1.4, ls=":",  alpha=0.9)
    ax_s.set_ylabel("log-spread\n(strategy signal)")
    ax_s.set_xlabel("time UTC")
    ax_s.legend(loc="upper left", ncol=4)
    ax_s.xaxis.set_major_formatter(mdates.DateFormatter("%H:%M"))


def draw_trade_card(ax_p, ax_s, vntl, xyz, t, idx):
    win_lo = t.entry_ts - pd.Timedelta(seconds=LEAD_S)
    win_hi = t.exit_ts  + pd.Timedelta(seconds=TAIL_S)
    v = vntl[(vntl.ts >= win_lo) & (vntl.ts <= win_hi)].copy()
    x = xyz [(xyz.ts  >= win_lo) & (xyz.ts  <= win_hi)].copy()
    v["px_norm"] = v.price / MULT

    is_win = t.net_pnl > 0
    c = C_WIN if is_win else C_LOSS
    badge = "WIN " if is_win else "LOSS"

    # ── price ────────────────────────────────────────────────────────────
    ax_p.axvspan(t.entry_ts, t.exit_ts, color=c, alpha=0.12, zorder=0,
                 label=f"hold window ({(t.exit_ts-t.entry_ts).total_seconds()/60:.1f} min)")
    ax_p.plot(v.ts, v.px_norm, color=C_VNTL, lw=1.5,
              label=f"vntl:SPACEX ÷ 10 ({len(v)} prints)")
    ax_p.plot(x.ts, x.price,   color=C_XYZ,  lw=1.5,
              label=f"xyz:SPCX ({len(x)} prints)")

    e_y = t.entry_px / MULT
    x_y = t.exit_px  / MULT
    mk = "^" if t.side == "LONG" else "v"
    ax_p.scatter([t.entry_ts], [e_y], color=c, s=260, marker=mk,
                 zorder=5, edgecolor="black", lw=1.3,
                 label=f"ENTRY {t.side} @ ${t.entry_px:,.2f}")
    ax_p.scatter([t.exit_ts],  [x_y], color=c, s=270, marker="X",
                 zorder=5, edgecolor="black", lw=1.3,
                 label=f"EXIT @ ${t.exit_px:,.2f}")
    ax_p.annotate(f"  ENTRY  ${t.entry_px:,.2f}", (t.entry_ts, e_y),
                  xytext=(8, 14), textcoords="offset points",
                  fontsize=10, fontweight="bold", color=c)
    ax_p.annotate(f"  EXIT  ${t.exit_px:,.2f}", (t.exit_ts, x_y),
                  xytext=(8, -22), textcoords="offset points",
                  fontsize=10, fontweight="bold", color=c)

    pnl_bps = t.gross_pnl / t.notional * 1e4 if t.notional else 0
    title = (f"  Trade #{idx+1}  —  {t.side} vntl   [{badge}]   "
             f"gross ${t.gross_pnl:+.2f} ({pnl_bps:+.1f} bps)   "
             f"fees ${t.fees:.2f}   "
             f"NET ${t.net_pnl:+.2f}")
    ax_p.set_title(title, loc="left", fontsize=13, fontweight="bold",
                   color=c, pad=10)
    sub = (f"qty {t.qty:.3f}   notional ${t.notional:,.0f}   "
           f"hold {(t.exit_ts-t.entry_ts).total_seconds()/60:.1f} min   "
           f"{t.entry_ts.strftime('%H:%M:%S')} → {t.exit_ts.strftime('%H:%M:%S')} UTC")
    ax_p.text(0.0, 1.005, sub, transform=ax_p.transAxes, ha="left", va="bottom",
              fontsize=10, color=C_NEUT)
    ax_p.set_ylabel("price (USD)")
    ax_p.legend(loc="upper left", ncol=2, framealpha=0.95)
    ax_p.xaxis.set_major_formatter(mdates.DateFormatter("%H:%M"))
    plt.setp(ax_p.get_xticklabels(), visible=False)

    # ── spread ───────────────────────────────────────────────────────────
    spread_df = align_logspread(v, x)
    if not spread_df.empty:
        ax_s.axvspan(t.entry_ts, t.exit_ts, color=c, alpha=0.12, zorder=0)
        ax_s.plot(spread_df.ts, spread_df.lr, color=C_NEUT, lw=1.2,
                  label="log(vntl) − log(xyz)")
        mu, sd = spread_df.lr.mean(), spread_df.lr.std()
        ax_s.axhline(mu,      color="#64748b", lw=0.8, ls="-",  alpha=0.7,
                     label=f"window μ ({mu:+.3f})")
        ax_s.axhline(mu + sd, color="#64748b", lw=0.8, ls="--", alpha=0.5,
                     label=f"μ ± 1σ ({sd:.3f})")
        ax_s.axhline(mu - sd, color="#64748b", lw=0.8, ls="--", alpha=0.5)

        e_lr = spread_df.lr.iloc[(spread_df.ts - t.entry_ts).abs().argsort().iloc[0]]
        x_lr = spread_df.lr.iloc[(spread_df.ts - t.exit_ts).abs().argsort().iloc[0]]
        ax_s.scatter([t.entry_ts], [e_lr], color=c, s=180,
                     marker=("^" if t.side == "LONG" else "v"),
                     zorder=5, edgecolor="black", lw=1.2)
        ax_s.scatter([t.exit_ts],  [x_lr], color=c, s=180, marker="X",
                     zorder=5, edgecolor="black", lw=1.2)
        ax_s.axvline(t.entry_ts, color=c, lw=1.5, ls="--", alpha=0.9)
        ax_s.axvline(t.exit_ts,  color=c, lw=1.5, ls=":",  alpha=0.9)
        ax_s.legend(loc="upper left", ncol=3, fontsize=9)

    ax_s.set_ylabel("log-spread")
    ax_s.set_xlabel(f"{t.entry_ts.strftime('%Y-%m-%d')} UTC   (entry−30min … exit+30min)")
    ax_s.xaxis.set_major_formatter(mdates.DateFormatter("%H:%M"))


def main():
    vntl, xyz = load_prices()
    fills = parse_audit_fills(AUDIT)
    rts = pair_round_trips(fills)
    n = len(rts)
    print(f"\nfills: {len(fills)}   round trips: {n}", file=sys.stderr)
    print(rts[["entry_ts", "exit_ts", "side", "entry_px", "exit_px",
               "gross_pnl", "fees", "net_pnl"]].to_string(index=False), file=sys.stderr)
    if n == 0:
        print("no trades, nothing to render", file=sys.stderr); return

    # Layout: header (1 col) + overview (1 col, full width 2 cells)
    #         + n trade cards in 2-col grid
    ncols = 2
    n_rows_cards = (n + ncols - 1) // ncols

    h_header   = 1.6
    h_overview_p = 4.0
    h_overview_s = 1.5
    h_card_p   = 4.0
    h_card_s   = 1.5
    spacer     = 0.4

    height_ratios = (
        [h_header]
        + [h_overview_p, h_overview_s]
        + [spacer]
        + sum(([h_card_p, h_card_s, spacer] for _ in range(n_rows_cards)), [])
    )
    total_rows = len(height_ratios)
    fig_h = sum(height_ratios) + 1.5
    fig_w = 24
    fig = plt.figure(figsize=(fig_w, fig_h), facecolor=C_BG)
    gs = fig.add_gridspec(total_rows, ncols,
                          height_ratios=height_ratios,
                          width_ratios=[1] * ncols,
                          hspace=0.55, wspace=0.13,
                          left=0.04, right=0.985, top=0.99, bottom=0.015)

    # header — spans both columns
    ax_hdr = fig.add_subplot(gs[0, :]); draw_header(ax_hdr, rts)

    # overview — spans both columns
    ax_op = fig.add_subplot(gs[1, :])
    ax_os = fig.add_subplot(gs[2, :], sharex=ax_op)
    draw_overview(ax_op, ax_os, vntl, xyz, rts)
    plt.setp(ax_op.get_xticklabels(), visible=False)

    # trade cards
    for i, trade in rts.reset_index(drop=True).iterrows():
        col = i % ncols
        row_base = 4 + (i // ncols) * 3  # skip header(0), op(1), os(2), spacer(3)
        ax_p = fig.add_subplot(gs[row_base,     col])
        ax_s = fig.add_subplot(gs[row_base + 1, col], sharex=ax_p)
        draw_trade_card(ax_p, ax_s, vntl, xyz, trade, i)

    fig.savefig(OUT, dpi=130, bbox_inches="tight", facecolor=C_BG)
    print(f"\nwrote {OUT}", file=sys.stderr)

    csv_out = OUT.with_suffix(".csv")
    rts.to_csv(csv_out, index=False)
    print(f"wrote {csv_out}", file=sys.stderr)


if __name__ == "__main__":
    main()
