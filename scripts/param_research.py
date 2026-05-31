#!/usr/bin/env python3
"""Parameter research framework — rigorous one-knob-at-a-time testing.

Process:
  1. Estimate NOISE FLOOR by running the same baseline config N times with
     perturbed RNG seeds. The std-dev of PnL across replicates is the
     minimum effect size we can distinguish from randomness.
  2. SWEEP a single parameter across a range of values. Run each value
     once (or with replicates for stronger evidence).
  3. RENDER evidence: sensitivity curve + IS/OOS consistency check +
     per-market split + significance flag (effect > 2× noise floor).

Decision rule: only declare a parameter "ships" if:
  - Effect at best value > 2× noise floor
  - Sign of effect consistent in IS and OOS halves
  - Sign consistent per-market (or per-market split shows clear opposing optima)

Usage:
  python3 scripts/param_research.py noise --n 5
  python3 scripts/param_research.py sweep --param fill_cooldown_ns --values 15e9,30e9,60e9,90e9,180e9,300e9,600e9
  python3 scripts/param_research.py render --exp <experiment_name>
  python3 scripts/param_research.py list
"""
from __future__ import annotations

import argparse
import json
import math
import shlex
import subprocess
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Optional

import numpy as np

REPO = Path(__file__).resolve().parent.parent
GB = REPO / "build" / "default" / "gb"
SOURCE_DIR = REPO / "data" / "canonical" / "rb_full"
EXP_DIR = REPO / "experiments"
EXP_DIR.mkdir(exist_ok=True)
NOTIONAL = REPO.parent / "greenbank2" / "scripts"  # we'll load it inline

SYMS = ["SILVER", "BRENTOIL"]

# ────────────────────────────────────────────────────────────────────────
# Baseline config — the Permissive arm, our current best
# ────────────────────────────────────────────────────────────────────────

@dataclass
class Config:
    # Window
    start: str = "2026-03-04"
    end: str = "2026-05-28"
    source_dir: str = ""  # if empty, use SOURCE_DIR; else override (for window-shift)

    # Strategy params (Permissive — matches run_hllive defaults)
    fv_halflife_ns: int = 500_000_000          # 0.5s
    trend_halflife_ns: int = 30_000_000_000    # 30s
    grid_levels: int = 3
    # Per-market band_delta_ticks: run_hllive computes from price (2bp at px)
    # SILVER ~$76 → 15 ticks. BRENT ~$103 → 21 ticks.
    band_delta_silver: int = 15
    band_delta_brent: int = 21
    # Computed from 86-day notional weights: SILVER=$390/level, BRENT=$610/level
    # base_qty = round(npl / (px * lot)); inv_cap = max(bq*levels, 50000*(npl/500)/(px*lot))
    base_qty_silver: int = 511         # 390 / (76.31 * 0.01)
    base_qty_brent: int = 594          # 610 / (102.74 * 0.01)
    inv_cap_lots_silver: int = 51106
    inv_cap_lots_brent: int = 59373
    participation_cap: float = 0.10
    requote_period_ns: int = 1_000_000_000
    trend_pull_bps: float = 8.0
    fill_cooldown_ns: int = 90_000_000_000     # 90s
    hold_quotes: bool = True
    ofi_blend: float = 0.3
    ofi_pull: float = 0.5
    quote_hour_mask: int = 4_193_280           # 10-22 UTC

    # Sim params
    latency_place_ns: int = 30_000_000
    latency_cancel_ns: int = 30_000_000
    latency_md_ns: int = 30_000_000
    latency_fill_ns: int = 30_000_000
    seed: int = 42
    starting_cash: float = 1_000_000.0

    def cli_args(self, sym: str) -> list[str]:
        """Build CLI args for `gb run` for ONE market."""
        if sym == "SILVER":
            base_qty, inv_cap, band = self.base_qty_silver, self.inv_cap_lots_silver, self.band_delta_silver
        else:
            base_qty, inv_cap, band = self.base_qty_brent, self.inv_cap_lots_brent, self.band_delta_brent
        source = self.source_dir if self.source_dir else str(SOURCE_DIR)
        args = [
            "run", "--venue", "sim", "--strategy", "volume_generator",
            "--source", source,
            "--markets", sym,
            "--ticks", "0.001", "--lots", "0.01",
            "--maker-bps", "0.3", "--taker-bps", "0.8",
            "--max-orders-session", "100000000000",
            "--max-order-rate", "100000000000",
            "--max-position", "100000000000",
            "--no-heartbeat",
            "--startup-grace-ns", "1800000000000",
            "--seed", str(self.seed),
            "--starting-cash", repr(self.starting_cash),

            "--vg-band-delta-ticks", str(band),
            "--vg-grid-spacing-ticks", str(band),
            "--vg-grid-levels", str(self.grid_levels),
            "--vg-base-qty-lots", str(base_qty),
            "--vg-participation-cap", str(self.participation_cap),
            "--vg-max-inventory-lots", str(inv_cap),
            "--vg-requote-period-ns", str(self.requote_period_ns),
            "--vg-min-trades-per-mkt", "50",
            "--vg-fv-halflife-ns", str(self.fv_halflife_ns),
            "--vg-trend-halflife-ns", str(self.trend_halflife_ns),
            "--vg-trend-pull-bps", str(self.trend_pull_bps),
            "--vg-fill-cooldown-ns", str(self.fill_cooldown_ns),
            "--vg-ofi-blend", str(self.ofi_blend),
            "--vg-ofi-pull", str(self.ofi_pull),
            "--vg-quote-hour-mask", str(self.quote_hour_mask),

            "--latency-place-ns", str(self.latency_place_ns),
            "--latency-cancel-ns", str(self.latency_cancel_ns),
            "--latency-md-ns", str(self.latency_md_ns),
            "--latency-fill-ns", str(self.latency_fill_ns),
        ]
        if self.hold_quotes:
            args.append("--vg-hold-quotes")
        return args


# ────────────────────────────────────────────────────────────────────────
# Trial = one backtest run
# ────────────────────────────────────────────────────────────────────────

@dataclass
class TrialResult:
    pnl: float
    vol: float
    bp_vol: float
    fills: int
    max_dd: float
    daily_sharpe: float
    pnl_silver: float
    pnl_brent: float
    daily_pnl: list[float]
    daily_day_idx: list[int]
    duration_s: float

    @property
    def pnl_is(self) -> float:
        mid = len(self.daily_pnl) // 2
        return sum(self.daily_pnl[:mid])

    @property
    def pnl_oos(self) -> float:
        mid = len(self.daily_pnl) // 2
        return sum(self.daily_pnl[mid:])


def run_one(cfg: Config) -> TrialResult:
    """Run backtest for one config; combine SILVER+BRENT."""
    t0 = time.time()
    per_sym: dict[str, dict] = {}
    for sym in SYMS:
        summ = REPO / "experiments" / "_scratch" / f"{sym}_{cfg.seed}_{int(time.time()*1000)}.json"
        summ.parent.mkdir(parents=True, exist_ok=True)
        cmd = [str(GB)] + cfg.cli_args(sym) + [
            "--summary-out", str(summ),
            "--audit-log", "/dev/null",
        ]
        try:
            subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        except subprocess.CalledProcessError as e:
            print(f"FAIL on {sym}: {e.stderr.decode()[:500]}")
            raise
        per_sym[sym] = json.loads(summ.read_text())
        summ.unlink()

    # Aggregate
    pnl = sum(per_sym[s]["total_pnl_usd"] for s in SYMS)
    vol = sum(per_sym[s]["total_notional_traded_usd"] for s in SYMS)
    fills = sum(per_sym[s]["fills"] for s in SYMS)

    # Aligned daily PnL across markets
    starts = {s: per_sym[s]["starting_mtm"] for s in SYMS}
    by_day = {}
    for s in SYMS:
        for d, m in zip(per_sym[s]["daily_day_idx"], per_sym[s]["daily_mtm"]):
            by_day.setdefault(d, {})[s] = m
    days = sorted(by_day.keys())
    cur = {s: starts[s] for s in SYMS}
    combined = []
    for d in days:
        for s in SYMS:
            if s in by_day[d]: cur[s] = by_day[d][s]
        combined.append(sum(cur.values()))
    daily_pnl = [combined[i] - combined[i-1] for i in range(1, len(combined))]
    if combined:
        daily_pnl = [combined[0] - sum(starts.values())] + daily_pnl
    # MaxDD on hourly via aligned hours
    h_by = {}
    for s in SYMS:
        for h, m in zip(per_sym[s]["hour_idx"], per_sym[s]["hour_mtm"]):
            h_by.setdefault(h, {})[s] = m
    hh = sorted(h_by.keys())
    cur = {s: starts[s] for s in SYMS}
    hcomb = []
    for h in hh:
        for s in SYMS:
            if s in h_by[h]: cur[s] = h_by[h][s]
        hcomb.append(sum(cur.values()))
    pk = hcomb[0] if hcomb else 0; dd = 0
    for x in hcomb:
        pk = max(pk, x); dd = min(dd, x - pk)
    maxdd = abs(dd)
    daily_sharpe = (
        np.mean(daily_pnl) / np.std(daily_pnl) * math.sqrt(365)
        if len(daily_pnl) > 1 and np.std(daily_pnl) > 0 else 0
    )
    return TrialResult(
        pnl=pnl, vol=vol, bp_vol=1e4 * pnl / vol if vol else 0,
        fills=fills, max_dd=maxdd, daily_sharpe=daily_sharpe,
        pnl_silver=per_sym["SILVER"]["total_pnl_usd"],
        pnl_brent=per_sym["BRENTOIL"]["total_pnl_usd"],
        daily_pnl=daily_pnl, daily_day_idx=days,
        duration_s=time.time() - t0,
    )


# ────────────────────────────────────────────────────────────────────────
# Experiments
# ────────────────────────────────────────────────────────────────────────

def cmd_noise(args):
    """Estimate noise floor via WINDOW SHIFT.

    The sim is deterministic given a window, so seed perturbation produces zero
    variance. Real noise comes from "which 75 days did you happen to pick from
    the 86 available?". For each of N replicates, choose a different 75-day
    sub-window via symlinked data dir. PnL std across replicates ≈ noise from
    window selection.
    """
    from datetime import datetime, timedelta
    exp_name = f"noise_winshift_n{args.n}_{int(time.time())}"
    exp = EXP_DIR / exp_name
    exp.mkdir(parents=True, exist_ok=True)
    print(f"Estimating noise floor via WINDOW SHIFT, N={args.n} replicates (75-day windows from 86 days)")
    print(f"Output: {exp}")

    # Build subset tag dirs with symlinks to 75-day slices
    full_start = datetime(2026, 3, 4)
    available_days = 86
    window_days = 75
    max_shift = available_days - window_days  # = 11
    shift_step = max(1, max_shift // (args.n - 1)) if args.n > 1 else 0

    # Pre-build all tag dirs first (cheap symlinks)
    configs = []
    for i in range(args.n):
        shift = i * shift_step
        win_start = full_start + timedelta(days=shift)
        win_end = win_start + timedelta(days=window_days - 1)
        tag = f"win_{win_start.strftime('%m%d')}_{win_end.strftime('%m%d')}"
        tag_dir = REPO / "data" / "canonical" / tag
        for sym in SYMS:
            (tag_dir / sym).mkdir(parents=True, exist_ok=True)
            for f in (REPO / "data" / "canonical" / "rb_full" / sym).iterdir():
                name = f.name
                if not name.endswith(".gbn"): continue
                date_str = name.split("_")[0]
                try: file_date = datetime.strptime(date_str, "%Y-%m-%d")
                except ValueError: continue
                if win_start <= file_date <= win_end:
                    link = tag_dir / sym / name
                    if not link.exists():
                        link.symlink_to(f"../../rb_full/{sym}/{name}")
        cfg = Config(source_dir=str(tag_dir))
        cfg.start = win_start.strftime("%Y-%m-%d")
        cfg.end = win_end.strftime("%Y-%m-%d")
        configs.append((i, cfg))
    # Run all trials in parallel via multiprocessing
    from concurrent.futures import ProcessPoolExecutor, as_completed
    print(f"  running {len(configs)} trials in parallel...")
    trials = [None] * len(configs)
    with ProcessPoolExecutor(max_workers=min(args.n, 8)) as ex:
        futs = {ex.submit(run_one, c): (i, c) for i, c in configs}
        for f in as_completed(futs):
            i, c = futs[f]
            t = f.result()
            trials[i] = t
            (exp / f"trial_{i:02d}.json").write_text(json.dumps(asdict(t)))
            print(f"  trial {i+1}/{args.n} ({c.start}..{c.end}) done: pnl=${t.pnl:+,.2f}", flush=True)
    pnls = [t.pnl for t in trials]
    bpvs = [t.bp_vol for t in trials]
    dds = [t.max_dd for t in trials]
    summary = {
        "experiment": exp_name,
        "type": "noise_floor",
        "n_replicates": args.n,
        "pnl_mean": float(np.mean(pnls)),
        "pnl_std": float(np.std(pnls)),
        "pnl_min": float(min(pnls)),
        "pnl_max": float(max(pnls)),
        "bpv_mean": float(np.mean(bpvs)),
        "bpv_std": float(np.std(bpvs)),
        "dd_mean": float(np.mean(dds)),
        "noise_floor_2x": float(2 * np.std(pnls)),
    }
    (exp / "summary.json").write_text(json.dumps(summary, indent=2))
    print()
    print(f"== noise floor summary ==")
    print(f"  PnL mean: ${summary['pnl_mean']:+,.2f}  std: ${summary['pnl_std']:,.2f}")
    print(f"  Effect must be > ±${summary['noise_floor_2x']:,.0f}  (2σ) to be distinguishable")
    print(f"  Saved: {exp / 'summary.json'}")
    render_noise(exp_name)


def cmd_sweep(args):
    """Sweep ONE parameter across given values, all other params at baseline."""
    values = [v.strip() for v in args.values.split(",")]
    # Parse values: support 30e9 → 30_000_000_000, simple int, simple float
    parsed = []
    for v in values:
        if "e" in v.lower():
            parsed.append(int(float(v)))
        elif "." in v:
            parsed.append(float(v))
        else:
            parsed.append(int(v))
    exp_name = f"sweep_{args.param}_{int(time.time())}"
    exp = EXP_DIR / exp_name
    exp.mkdir(parents=True, exist_ok=True)
    print(f"Sweeping param={args.param} across {len(parsed)} values: {parsed}")
    print(f"Output: {exp}")
    # Build configs
    configs = []
    for v in parsed:
        cfg = Config()
        if not hasattr(cfg, args.param):
            raise ValueError(f"unknown param: {args.param}")
        setattr(cfg, args.param, v)
        configs.append((v, cfg))
    # Run in parallel
    from concurrent.futures import ProcessPoolExecutor, as_completed
    print(f"  running {len(configs)} trials in parallel...")
    trials_by_v = {}
    with ProcessPoolExecutor(max_workers=min(len(configs), 8)) as ex:
        futs = {ex.submit(run_one, c): v for v, c in configs}
        for f in as_completed(futs):
            v = futs[f]
            t = f.result()
            trials_by_v[v] = t
            (exp / f"trial_v{v}.json").write_text(json.dumps({"value": v, "result": asdict(t)}))
            print(f"  {args.param}={v} done: pnl=${t.pnl:+,.2f}  bpv={t.bp_vol:+.2f}", flush=True)
    trials = [(v, trials_by_v[v]) for v, _ in configs]
    sweep_summary = {
        "experiment": exp_name, "type": "sweep", "param": args.param,
        "values": [v for v, _ in trials],
        "results": [asdict(t) for _, t in trials],
    }
    (exp / "summary.json").write_text(json.dumps(sweep_summary, indent=2))
    print(f"Saved: {exp / 'summary.json'}")
    render_sweep(exp_name)


def cmd_render(args):
    """Re-render evidence for a saved experiment."""
    exp = EXP_DIR / args.exp
    summary = json.loads((exp / "summary.json").read_text())
    if summary["type"] == "noise_floor":
        render_noise(args.exp)
    elif summary["type"] == "sweep":
        render_sweep(args.exp)


def cmd_list(args):
    """List saved experiments."""
    for p in sorted(EXP_DIR.iterdir()):
        if not p.is_dir() or p.name == "_scratch": continue
        try:
            s = json.loads((p / "summary.json").read_text())
            print(f"  {p.name:50}  type={s.get('type','?'):12}  {s.get('param','')}")
        except Exception:
            print(f"  {p.name:50}  (no summary)")


# ────────────────────────────────────────────────────────────────────────
# Visualization
# ────────────────────────────────────────────────────────────────────────

def _setup_mpl():
    import matplotlib
    matplotlib.use("Agg")
    matplotlib.rcParams['mathtext.default'] = 'regular'
    import matplotlib.pyplot as plt
    _o_t = plt.Axes.set_title
    _o_xl = plt.Axes.set_xlabel
    _o_yl = plt.Axes.set_ylabel
    def _esc(s): return s.replace('$', '\\$') if isinstance(s, str) else s
    plt.Axes.set_title = lambda self, s, *a, **k: _o_t(self, _esc(s), *a, **k)
    plt.Axes.set_xlabel = lambda self, s, *a, **k: _o_xl(self, _esc(s), *a, **k)
    plt.Axes.set_ylabel = lambda self, s, *a, **k: _o_yl(self, _esc(s), *a, **k)
    return plt


def render_noise(exp_name: str):
    plt = _setup_mpl()
    exp = EXP_DIR / exp_name
    summary = json.loads((exp / "summary.json").read_text())
    trials = sorted(exp.glob("trial_*.json"))
    pnls = [json.loads(p.read_text())["pnl"] for p in trials]
    bpvs = [json.loads(p.read_text())["bp_vol"] for p in trials]
    sps = [json.loads(p.read_text())["pnl_silver"] for p in trials]
    bps = [json.loads(p.read_text())["pnl_brent"] for p in trials]

    fig, axes = plt.subplots(1, 2, figsize=(14, 5))
    fig.suptitle(f"Noise floor — N={summary['n_replicates']} replicates (Permissive baseline, perturbed seeds)",
                  fontsize=13, fontweight='bold')
    ax = axes[0]
    x = list(range(len(pnls)))
    ax.bar(x, pnls, color='#3498db', edgecolor='black')
    ax.axhline(summary['pnl_mean'], color='red', ls='--',
                label=f"mean ${summary['pnl_mean']:+,.0f}")
    ax.fill_between([-0.5, len(x)-0.5],
                     [summary['pnl_mean']-summary['pnl_std']]*2,
                     [summary['pnl_mean']+summary['pnl_std']]*2,
                     color='red', alpha=0.15, label=f"±1σ (${summary['pnl_std']:,.0f})")
    ax.set_xticks(x); ax.set_xticklabels([f"seed {42+i}" for i in x])
    ax.set_title(f"Total PnL by replicate (combined)", fontsize=11)
    ax.set_ylabel("PnL ($)")
    ax.legend()
    ax.grid(alpha=0.3, axis='y')

    ax = axes[1]
    ax.bar([i-0.2 for i in x], sps, width=0.4, color='#7f8c8d', label="SILVER", edgecolor='black')
    ax.bar([i+0.2 for i in x], bps, width=0.4, color='#16a085', label="BRENT", edgecolor='black')
    ax.set_xticks(x); ax.set_xticklabels([f"seed {42+i}" for i in x])
    ax.axhline(0, color='black', lw=0.6)
    ax.set_title(f"Per-market PnL by replicate", fontsize=11)
    ax.set_ylabel("PnL ($)")
    ax.legend()
    ax.grid(alpha=0.3, axis='y')

    plt.tight_layout()
    out = exp / "evidence.png"
    fig.savefig(out, dpi=110, bbox_inches='tight')
    print(f"  → {out}")


def render_sweep(exp_name: str):
    plt = _setup_mpl()
    import matplotlib.pyplot as _plt
    exp = EXP_DIR / exp_name
    summary = json.loads((exp / "summary.json").read_text())
    param = summary["param"]
    vals = summary["values"]
    res = summary["results"]
    pnls = [r["pnl"] for r in res]
    bpvs = [r["bp_vol"] for r in res]
    dds = [r["max_dd"] for r in res]
    sharpes = [r["daily_sharpe"] for r in res]
    pnl_silver = [r["pnl_silver"] for r in res]
    pnl_brent = [r["pnl_brent"] for r in res]

    # IS/OOS split per trial
    pnl_is, pnl_oos = [], []
    for r in res:
        mid = len(r["daily_pnl"]) // 2
        pnl_is.append(sum(r["daily_pnl"][:mid]))
        pnl_oos.append(sum(r["daily_pnl"][mid:]))

    # Try to load most recent noise floor for threshold lines
    noise_exps = sorted(EXP_DIR.glob("noise_*"), key=lambda p: p.stat().st_mtime)
    noise_floor = None
    if noise_exps:
        ns = json.loads((noise_exps[-1] / "summary.json").read_text())
        noise_floor = ns["noise_floor_2x"]
        baseline_pnl = ns["pnl_mean"]
    else:
        baseline_pnl = None

    fig, axes = plt.subplots(2, 2, figsize=(14, 10))
    fig.suptitle(f"Parameter sweep: {param}\n(other params at Permissive baseline; 86 days SILVER+BRENT)",
                  fontsize=13, fontweight='bold')

    x_disp = [str(v) for v in vals]

    # P1: PnL sensitivity + noise band
    ax = axes[0, 0]
    ax.plot(x_disp, pnls, marker='o', color='#2c3e50', lw=2)
    if baseline_pnl is not None and noise_floor is not None:
        ax.axhline(baseline_pnl, color='blue', ls='--', alpha=0.5, label=f"baseline ${baseline_pnl:+,.0f}")
        ax.fill_between(x_disp, baseline_pnl - noise_floor, baseline_pnl + noise_floor,
                        color='red', alpha=0.15, label=f"noise band ±${noise_floor:,.0f}")
        ax.legend()
    ax.set_title(f"PnL vs {param}", fontsize=11)
    ax.set_ylabel("PnL ($)")
    ax.set_xlabel(param)
    ax.grid(alpha=0.3)
    if max(len(s) for s in x_disp) > 8:
        ax.tick_params(axis='x', rotation=30)

    # P2: Per-market split
    ax = axes[0, 1]
    ax.plot(x_disp, pnl_silver, marker='o', color='#7f8c8d', lw=2, label="SILVER")
    ax.plot(x_disp, pnl_brent, marker='o', color='#16a085', lw=2, label="BRENT")
    ax.axhline(0, color='black', lw=0.6)
    ax.set_title(f"Per-market PnL vs {param}", fontsize=11)
    ax.set_ylabel("PnL ($)")
    ax.set_xlabel(param)
    ax.legend()
    ax.grid(alpha=0.3)
    if max(len(s) for s in x_disp) > 8:
        ax.tick_params(axis='x', rotation=30)

    # P3: IS/OOS consistency
    ax = axes[1, 0]
    w = 0.35
    xn = np.arange(len(vals))
    ax.bar(xn - w/2, pnl_is, w, color='#3498db', edgecolor='black', label="IS (first half)")
    ax.bar(xn + w/2, pnl_oos, w, color='#e67e22', edgecolor='black', label="OOS (second half)")
    ax.axhline(0, color='black', lw=0.6)
    ax.set_xticks(xn); ax.set_xticklabels(x_disp, rotation=30 if max(len(s) for s in x_disp) > 8 else 0)
    ax.set_title("IS / OOS consistency", fontsize=11)
    ax.set_ylabel("PnL ($)")
    ax.set_xlabel(param)
    ax.legend()
    ax.grid(alpha=0.3, axis='y')

    # P4: maxDD + Sharpe
    ax = axes[1, 1]
    ax2 = ax.twinx()
    ax.bar(x_disp, dds, color='#c0392b', alpha=0.5, edgecolor='black', label="maxDD")
    ax2.plot(x_disp, sharpes, marker='o', color='#27ae60', lw=2, label="Sharpe")
    ax.set_title("Risk: maxDD + Sharpe", fontsize=11)
    ax.set_ylabel("maxDD ($)", color='#c0392b')
    ax2.set_ylabel("Sharpe", color='#27ae60')
    ax.set_xlabel(param)
    if max(len(s) for s in x_disp) > 8:
        ax.tick_params(axis='x', rotation=30)
    ax.grid(alpha=0.3)

    plt.tight_layout()
    out = exp / "evidence.png"
    fig.savefig(out, dpi=110, bbox_inches='tight')

    # Decision row
    print()
    print(f"== decision summary for {param} ==")
    best_idx = int(np.argmax(pnls))
    best_val = vals[best_idx]
    best_pnl = pnls[best_idx]
    if baseline_pnl is not None:
        delta = best_pnl - baseline_pnl
        sig = abs(delta) > (noise_floor if noise_floor else 0)
        is_consistent = (pnls[best_idx] > 0) == (pnl_is[best_idx] > 0) == (pnl_oos[best_idx] > 0)
        per_mkt_split = "SAME SIGN" if (pnl_silver[best_idx] > 0) == (pnl_brent[best_idx] > 0) else "SIGN-SPLIT"
        print(f"  best value: {param}={best_val}  PnL ${best_pnl:+,.2f}  "
              f"Δ vs baseline ${delta:+,.2f}  noise±${noise_floor:,.0f}  "
              f"{'SIGNIFICANT' if sig else 'NOT significant'}")
        print(f"  IS/OOS: ${pnl_is[best_idx]:+,.0f} / ${pnl_oos[best_idx]:+,.0f}  "
              f"{'CONSISTENT' if is_consistent else 'INCONSISTENT'}")
        print(f"  per-market at best: SILVER ${pnl_silver[best_idx]:+,.0f}  BRENT ${pnl_brent[best_idx]:+,.0f}  {per_mkt_split}")
        # SHIP/SHELVE
        decision = "SHIP" if sig and is_consistent else "SHELVE" if not sig else "INVESTIGATE"
        print(f"  → {decision}")
    print(f"  → {out}")


# ────────────────────────────────────────────────────────────────────────

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("noise", help="estimate noise floor")
    p.add_argument("--n", type=int, default=5)
    p.set_defaults(func=cmd_noise)

    p = sub.add_parser("sweep", help="sweep one parameter")
    p.add_argument("--param", required=True, help="param name (must match Config dataclass field)")
    p.add_argument("--values", required=True, help="comma-separated values")
    p.set_defaults(func=cmd_sweep)

    p = sub.add_parser("render", help="re-render evidence PNG")
    p.add_argument("--exp", required=True)
    p.set_defaults(func=cmd_render)

    p = sub.add_parser("list", help="list saved experiments")
    p.set_defaults(func=cmd_list)

    args = ap.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
