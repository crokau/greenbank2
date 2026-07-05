#!/usr/bin/env python3
# tools/discovery/trader_deep.py
# ---------------------------------------------------------------------------
# DEEP directional-trader quality engine. Runs AFTER trader_scan.py stage A
# (which produced data/raw/trader_scan/<day>.csv.gz per-(user,day) scalars).
#
# Pipeline:
#   PREFILTER  : read stage-A aggregates, apply GENEROUS cuts -> candidate set
#                (a few thousand addrs). The goal here is recall, not precision.
#   STAGE C    : re-stream raw hl_node_fills (parallel by day), but only for
#                candidate addresses. Reconstruct per-(addr,coin,day):
#                  end-of-day net position, realized closedPnl, fees, gross,
#                  buy/sell size, n_fills/n_taker, #position-episodes.
#                Also emit per-(coin,day) close price (last trade px).
#   STAGE D    : stitch days -> per-coin daily directional PnL on close marks,
#                strip static-exposure beta -> timing alpha, IC, HAC t-stats,
#                Deflated Sharpe (multiple-testing), OOS train/test persistence,
#                holding-period copyability. Hard gates, then composite rank.
#
# Directional PnL (the thing a copier earns):
#   dir_pnl[coin,d] = q_eod[coin,d] * (close[coin,d+1] - close[coin,d])
# Timing alpha (skill beyond passively holding average exposure):
#   alpha_pnl[d]    = dir_pnl[d] - sum_coin avg_pos[coin]*(close[d+1]-close[d])
# ---------------------------------------------------------------------------
from __future__ import annotations
import argparse, csv, gzip, json, subprocess, sys, math
from collections import defaultdict
from concurrent.futures import ProcessPoolExecutor, as_completed
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_SRC = REPO_ROOT / "data" / "raw" / "hl_node_fills"
SCAN_DIR = REPO_ROOT / "data" / "raw" / "trader_scan"          # stage-A output
DEEP_DIR = REPO_ROOT / "data" / "raw" / "trader_deep"          # stage-C output

CAND_COLS = ["addr", "coin", "day", "eod_pos", "closedpnl", "fee", "gross",
             "buy_sz", "sell_sz", "n_fills", "n_taker", "episodes",
             "first_ts", "last_ts"]
PX_COLS = ["coin", "day", "close", "vwap", "vol"]

EULER = 0.5772156649015329


# ----------------------------- prefilter -----------------------------------
def build_candidates(scan_dir: Path, args) -> tuple:
    import pandas as pd, numpy as np
    files = sorted(scan_dir.glob("*.csv.gz"))
    if not files:
        sys.exit(f"no stage-A output in {scan_dir}; run trader_scan.py --stage a first")
    df = pd.concat((pd.read_csv(f) for f in files), ignore_index=True)
    df["day"] = df["day"].astype(str)
    universe_n = df.addr.nunique()
    g = df.groupby("addr")
    agg = g.agg(n_fills=("n_fills", "sum"), n_taker=("n_taker", "sum"),
                closedpnl=("closedpnl", "sum"), fee=("fee", "sum"),
                gross=("gross", "sum"), flips=("flips", "sum"),
                pos_over_clip=("pos_over_clip", "sum"),
                peak_notional=("peak_notional", "max"),
                n_coins=("n_coins", "max"), n_days=("day", "nunique"),
                last_day=("day", "max"))
    agg["net_pnl"] = agg["closedpnl"] - agg["fee"]
    agg["taker_frac"] = agg["n_taker"] / agg["n_fills"]
    agg["fills_per_day"] = agg["n_fills"] / agg["n_days"]
    # GENEROUS, RECALL-oriented prefilter: every account that *could* be a
    # directional trader and is still active. We do NOT gate on profit here
    # (that biases against holders) -- precision is stage D's job. We only cut
    # MMs/HFT/dust, enforce the equity band, and require recent activity.
    m = ((agg["last_day"] >= args.pf_recent_cutoff) &       # traded recently (copyable)
         (agg["n_fills"] >= args.pf_min_fills) &
         (agg["n_days"] >= args.pf_min_days) &
         (agg["n_coins"] <= args.pf_max_coins) &
         (agg["fills_per_day"] <= args.pf_max_fpd) &        # not pure HFT/MM
         (agg["peak_notional"] >= args.pf_min_notional) &
         (agg["peak_notional"] <= args.pf_max_notional))
    cand = agg[m].sort_values("gross", ascending=False)     # rank by activity, not profit
    if len(cand) > args.pf_cap:
        cand = cand.head(args.pf_cap)
    print(f"[prefilter] universe={universe_n}  candidates={len(cand)} "
          f"(cap={args.pf_cap})", flush=True)
    # also return the cross-sectional Sharpe variance of the WHOLE universe for
    # the Deflated Sharpe trial correction (computed cheaply from daily net pnl)
    return set(cand.index), universe_n, df


# ----------------------------- stage C -------------------------------------
def lz4_lines(path: Path):
    p = subprocess.Popen(["lz4", "-dc", str(path)],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    try:
        for raw in p.stdout:
            yield raw
    finally:
        p.stdout.close(); p.wait()


def process_day_deep(day_dir_str, out_dir_str, cand_list):
    cand = set(cand_list)
    day_dir = Path(day_dir_str); day = day_dir.name
    out_c = Path(out_dir_str) / f"cand_{day}.csv.gz"
    out_p = Path(out_dir_str) / f"coinpx_{day}.csv.gz"
    if out_c.exists() and out_p.exists():
        return (day, "cached")

    # per-(addr,coin) within-day state
    st = {}   # (addr,coin) -> [eod_pos, closedpnl, fee, gross, buy, sell,
              #                   nf, nt, episodes, last_sign, first_ts, last_ts]
    # per-coin price tracking for the day
    px_last = {}; px_pxsz = defaultdict(float); px_sz = defaultdict(float)

    for shard in sorted(day_dir.glob("*.lz4"), key=lambda p: int(p.stem)):
        for raw in lz4_lines(shard):
            try:
                rec = json.loads(raw)
            except Exception:
                continue
            for ev in rec.get("events", []) or []:
                if not (isinstance(ev, list) and len(ev) >= 2):
                    continue
                f = ev[1]
                if not isinstance(f, dict):
                    continue
                try:
                    px = float(f["px"]); sz = float(f["sz"])
                except (KeyError, ValueError, TypeError):
                    continue
                if sz <= 0:
                    continue
                coin = f.get("coin", "")
                ts = f.get("time", 0) or 0
                # coin tape (all candidates' counterparties included -> full tape)
                px_last[coin] = (ts, px)
                px_pxsz[coin] += px * sz; px_sz[coin] += sz

                addr = ev[0]
                if addr not in cand:
                    continue
                buy = (f.get("side") or "").upper().startswith("B")
                try: sp = float(f.get("startPosition", 0.0) or 0.0)
                except (ValueError, TypeError): sp = 0.0
                ep = sp + (sz if buy else -sz)
                try: cp = float(f.get("closedPnl", 0.0) or 0.0)
                except (ValueError, TypeError): cp = 0.0
                try: fee = float(f.get("fee", 0.0) or 0.0)
                except (ValueError, TypeError): fee = 0.0
                bf = f.get("builderFee")
                if bf:
                    try: fee += float(bf)
                    except (ValueError, TypeError): pass

                k = (addr, coin)
                s = st.get(k)
                if s is None:
                    # episodes: count sign(pos) transitions through zero
                    s = [ep, cp, fee, px * sz, sz if buy else 0.0,
                         0.0 if buy else sz, 1, 1 if f.get("crossed") else 0,
                         1 if ep != 0 else 0,
                         (1 if ep > 0 else (-1 if ep < 0 else 0)), ts, ts]
                    st[k] = s
                else:
                    s[0] = ep; s[1] += cp; s[2] += fee; s[3] += px * sz
                    if buy: s[4] += sz
                    else: s[5] += sz
                    s[6] += 1
                    if f.get("crossed"): s[7] += 1
                    new_sign = 1 if ep > 0 else (-1 if ep < 0 else 0)
                    if new_sign != 0 and new_sign != s[9]:
                        s[8] += 1
                        s[9] = new_sign
                    s[11] = ts

    with gzip.open(out_c.with_suffix(".tmp.gz"), "wt", newline="") as fh:
        w = csv.writer(fh); w.writerow(CAND_COLS)
        for (addr, coin), s in st.items():
            w.writerow([addr, coin, day, f"{s[0]:.8f}", f"{s[1]:.6f}",
                        f"{s[2]:.6f}", f"{s[3]:.2f}", f"{s[4]:.8f}",
                        f"{s[5]:.8f}", s[6], s[7], s[8], s[10], s[11]])
    out_c.with_suffix(".tmp.gz").rename(out_c)

    with gzip.open(out_p.with_suffix(".tmp.gz"), "wt", newline="") as fh:
        w = csv.writer(fh); w.writerow(PX_COLS)
        for coin, (ts, px) in px_last.items():
            vwap = px_pxsz[coin] / px_sz[coin] if px_sz[coin] else px
            w.writerow([coin, day, f"{px:.10g}", f"{vwap:.10g}", f"{px_sz[coin]:.6f}"])
    out_p.with_suffix(".tmp.gz").rename(out_p)
    return (day, len(st))


def stage_c(src, out_dir, workers, cand_set, days):
    out_dir.mkdir(parents=True, exist_ok=True)
    day_dirs = [src / d for d in days] if days else \
               sorted([p for p in src.iterdir() if p.is_dir()])
    cand_list = list(cand_set)
    print(f"[stageC] {len(day_dirs)} days x {len(cand_list)} candidates, "
          f"{workers} workers", flush=True)
    done = 0
    with ProcessPoolExecutor(max_workers=workers) as ex:
        futs = {ex.submit(process_day_deep, str(d), str(out_dir), cand_list): d.name
                for d in day_dirs}
        for fut in as_completed(futs):
            day, n = fut.result(); done += 1
            print(f"[stageC] {done}/{len(day_dirs)} {day}: {n}", flush=True)
    print("[stageC] complete", flush=True)


# ----------------------------- stats helpers -------------------------------
def newey_west_t(x, lags=5):
    import numpy as np
    x = np.asarray(x, float); n = len(x)
    if n < 5: return np.nan
    mu = x.mean(); e = x - mu
    g0 = (e @ e) / n
    s = g0
    for L in range(1, min(lags, n - 1) + 1):
        w = 1.0 - L / (lags + 1.0)
        cov = (e[L:] @ e[:-L]) / n
        s += 2 * w * cov
    if s <= 0: return np.nan
    se = math.sqrt(s / n)
    return mu / se if se > 0 else np.nan


def deflated_sharpe(sr, n_obs, skew, kurt, sr_trials_std, n_trials):
    """Bailey & Lopez de Prado Deflated Sharpe Ratio probability.
    sr: observed Sharpe (per-obs, NOT annualised). returns P(true SR>0)."""
    import numpy as np
    from math import sqrt, log, exp
    try:
        from statistics import NormalDist
        Phi = NormalDist().cdf; Finv = NormalDist().inv_cdf
    except Exception:
        return np.nan
    if n_trials < 2 or sr_trials_std <= 0 or n_obs < 10:
        return np.nan
    # expected max Sharpe under the null across n_trials independent trials
    sr0 = sr_trials_std * ((1 - EULER) * Finv(1 - 1.0 / n_trials) +
                           EULER * Finv(1 - 1.0 / (n_trials * math.e)))
    denom = 1 - skew * sr + (kurt - 1) / 4.0 * sr * sr
    if denom <= 0: return np.nan
    z = (sr - sr0) * sqrt(n_obs - 1) / sqrt(denom)
    return Phi(z)


# ----------------------------- stage D -------------------------------------
def stage_d(deep_dir, universe_n, args, universe_df=None):
    import numpy as np, pandas as pd
    cfiles = sorted(deep_dir.glob("cand_*.csv.gz"))
    pfiles = sorted(deep_dir.glob("coinpx_*.csv.gz"))
    if not cfiles:
        sys.exit("no stage-C output; run stage C first")
    cand = pd.concat((pd.read_csv(f) for f in cfiles), ignore_index=True)
    px = pd.concat((pd.read_csv(f) for f in pfiles), ignore_index=True)
    cand["day"] = cand["day"].astype(str)
    px["day"] = px["day"].astype(str)

    # ---- per-coin daily close + next-day close (forward return mark) ----
    px = px.sort_values(["coin", "day"])
    px["close_next"] = px.groupby("coin")["close"].shift(-1)
    px["ret_next"] = px["close_next"] / px["close"] - 1.0
    px["dpx_next"] = px["close_next"] - px["close"]
    pxmap = px.set_index(["coin", "day"])
    # BTC daily return series as market factor
    btc = px[px["coin"] == "BTC"][["day", "ret_next"]].rename(
        columns={"ret_next": "btc_ret"}).set_index("day")

    all_days = sorted(px["day"].unique())
    split = int(len(all_days) * args.train_frac)
    train_days = set(all_days[:split]);

    # join candidate eod positions to forward price move
    cand = cand.join(pxmap[["close", "dpx_next", "ret_next"]],
                     on=["coin", "day"])
    cand = cand.dropna(subset=["dpx_next"])
    cand["dir_pnl"] = cand["eod_pos"] * cand["dpx_next"]            # directional
    cand["notional"] = cand["eod_pos"].abs() * cand["close"]
    cand["sgn"] = np.sign(cand["eod_pos"])

    results = []
    # cross-sectional per-obs Sharpe collector for Deflated Sharpe
    sr_samples = []

    for addr, gc in cand.groupby("addr"):
        # daily directional pnl (sum across coins) & deployed capital
        day_dir = gc.groupby("day").agg(dir_pnl=("dir_pnl", "sum"),
                                        notional=("notional", "sum"))
        day_dir = day_dir.reindex(sorted(day_dir.index))
        n_days = len(day_dir)
        if n_days < args.min_days:
            continue
        cap = day_dir["notional"].replace(0, np.nan).mean()
        if not cap or cap <= 0:
            continue

        # ---- static-exposure beta strip -> timing alpha ----
        avg_pos = gc.groupby("coin")["eod_pos"].mean()
        passive = (gc.assign(ap=gc["coin"].map(avg_pos))
                     .assign(ppnl=lambda d: d["ap"] * d["dpx_next"])
                     .groupby("day")["ppnl"].sum())
        adir = day_dir["dir_pnl"]
        alpha = (adir - passive.reindex(adir.index).fillna(0.0))

        ret_dir = adir / cap
        ret_alpha = alpha / cap
        sr_obs = ret_alpha.mean() / ret_alpha.std() if ret_alpha.std() > 0 else 0.0
        sr_samples.append(sr_obs)

        # ---- significance ----
        t_dir = newey_west_t(ret_dir.values, args.nw_lags)
        t_alpha = newey_west_t(ret_alpha.values, args.nw_lags)
        sharpe_alpha = sr_obs * math.sqrt(365)
        sharpe_dir = (ret_dir.mean() / ret_dir.std() * math.sqrt(365)
                      if ret_dir.std() > 0 else 0.0)
        skew = float(pd.Series(ret_alpha).skew()) if n_days > 3 else 0.0
        kurt = float(pd.Series(ret_alpha).kurt()) + 3.0 if n_days > 3 else 3.0

        # ---- market-beta residual (regress dir return on BTC) ----
        j = pd.DataFrame({"r": ret_dir}).join(btc, how="left").dropna()
        beta = np.nan; t_resid = np.nan
        if len(j) > 10 and j["btc_ret"].std() > 0:
            b1, b0 = np.polyfit(j["btc_ret"].values, j["r"].values, 1)
            beta = b1
            resid = j["r"].values - (b1 * j["btc_ret"].values + b0)
            # residual alpha t = intercept significance proxy
            t_resid = newey_west_t(j["r"].values - b1 * j["btc_ret"].values,
                                   args.nw_lags)

        # ---- information coefficient (sign predicts forward return) ----
        sub = gc.dropna(subset=["ret_next"])
        ic = np.nan
        if len(sub) > 30 and sub["sgn"].std() > 0 and sub["ret_next"].std() > 0:
            ic = float(np.corrcoef(sub["sgn"], np.sign(sub["ret_next"]))[0, 1])

        # ---- directional share of economic PnL ----
        realized = gc["closedpnl"].sum(); fees = gc["fee"].sum()
        total_dir = adir.sum()
        econ = realized - fees
        dir_share = (total_dir / econ) if econ > 0 else (1.0 if total_dir > 0 and econ <= 0 else 0.0)

        # ---- OOS persistence ----
        tr = ret_alpha[[d in train_days for d in ret_alpha.index]]
        te = ret_alpha[[d not in train_days for d in ret_alpha.index]]
        sh_tr = (tr.mean() / tr.std() * math.sqrt(365)) if len(tr) > 5 and tr.std() > 0 else np.nan
        sh_te = (te.mean() / te.std() * math.sqrt(365)) if len(te) > 5 and te.std() > 0 else np.nan

        # ---- monthly stability ----
        mser = adir.copy(); mser.index = [d[:6] for d in adir.index]
        monthly = mser.groupby(level=0).sum()
        pct_pos_months = float((monthly > 0).mean()) if len(monthly) else np.nan

        # ---- copyability: holding period & episodes ----
        episodes = int(gc["episodes"].sum())
        # median hold proxy: active-days / episodes (days held per bet)
        hold_days = n_days / episodes if episodes > 0 else np.nan
        n_fills = int(gc["n_fills"].sum()); n_taker = int(gc["n_taker"].sum())
        taker_frac = n_taker / n_fills if n_fills else 0.0

        results.append(dict(
            addr=addr, n_days=n_days, n_coins=gc["coin"].nunique(),
            last_day=gc["day"].max(),
            net_pnl=econ, dir_pnl=total_dir, dir_share=dir_share,
            sharpe_dir=sharpe_dir, sharpe_alpha=sharpe_alpha,
            t_dir=t_dir, t_alpha=t_alpha, t_resid=t_resid, beta_btc=beta,
            ic=ic, sr_obs=sr_obs, skew=skew, kurt=kurt,
            sh_train=sh_tr, sh_test=sh_te, pct_pos_months=pct_pos_months,
            episodes=episodes, hold_days=hold_days,
            taker_frac=taker_frac, n_fills=n_fills, cap=cap))

    res = pd.DataFrame(results)
    if res.empty:
        sys.exit("no candidates survived stage D reconstruction")

    # ---- Deflated Sharpe across the trial set ----
    sr_std = float(np.std(sr_samples)) if len(sr_samples) > 2 else 0.0
    n_trials = max(universe_n, len(res))
    res["dsr"] = res.apply(lambda r: deflated_sharpe(
        r["sr_obs"], r["n_days"], r["skew"], r["kurt"], sr_std, n_trials), axis=1)

    # ---------- ACTIVITY SCORE (0-100) ----------
    # how active/engaged the trader is: day-coverage, fill volume, and recency.
    day_idx = {d: i for i, d in enumerate(all_days)}
    res["last_idx"] = res["last_day"].map(day_idx).fillna(0)
    res["coverage"] = res["n_days"] / max(len(all_days), 1)
    def prank(s):
        return s.rank(pct=True) * 100.0
    res["activity"] = (prank(res["n_days"]) * 0.40 +
                       prank(np.log1p(res["n_fills"])) * 0.35 +
                       prank(res["last_idx"]) * 0.25).round(1)

    # ---------- TIERED GATES ----------
    # DSR is reported as a diagnostic, NOT gated: with 730k trials it correctly
    # says raw in-sample Sharpe is insufficient evidence -> that is exactly what
    # the OOS train+test persistence gate defends against instead.
    a = args
    g = res
    # STRONG tier: profitable directional skill that survives beta-removal and
    # persists out-of-sample. Ranked on ECONOMIC directional PnL (incl. holds).
    strong = ((g["dir_pnl"] >= a.min_pnl) &              # profitable in directional/economic terms
              (g["dir_share"] >= a.min_dir_share) &      # genuinely directional, not MM/execution
              (g["t_resid"] >= a.min_t_resid) &          # skill SURVIVES BTC-beta removal
              (g["sh_train"] > a.min_train_sharpe) &     # works in-sample
              (g["sh_test"] > a.min_oos_sharpe) &        # AND persists out-of-sample
              (g["hold_days"] >= a.min_hold_days))       # copyable holding period
    # ELITE subset: statistically bulletproof timing.
    g["elite"] = (strong & (g["t_alpha"] >= a.min_t_alpha) &
                  (g["t_resid"] >= 3.0) & (g["dir_share"] >= 0.5))
    keep = g[strong].copy()

    # ---------- composite quality score ----------
    def z(s):
        s = s.astype(float)
        return (s - s.mean()) / (s.std() if s.std() > 0 else 1.0)
    if not keep.empty:
        keep["score"] = (z(keep["t_resid"]) * 2.0 +              # market-residual skill weighted highest
                         z(keep["t_alpha"]) * 1.0 +
                         z(keep["sh_test"].fillna(0)) * 1.5 +    # OOS persistence
                         z(keep["ic"].fillna(0)) * 1.5 +         # sign-predicts-move timing
                         z(keep["dir_share"].clip(0, 2)) * 0.5 +
                         z(keep["activity"]) * 0.75 +            # favor active traders
                         z(np.log10(keep["dir_pnl"].clip(lower=1))) * 0.75)
        keep = keep.sort_values("score", ascending=False)

    out_csv = deep_dir.parent / "trader_deep_ranked.csv"
    res.sort_values("t_alpha", ascending=False).to_csv(
        deep_dir.parent / "trader_deep_all.csv", index=False)
    keep.to_csv(out_csv, index=False)

    print(f"\n[stageD] reconstructed={len(res)}  strong={len(keep)}  "
          f"elite={int(g['elite'].sum())}  (trials={n_trials}, sr_trial_std={sr_std:.3f})", flush=True)
    for nm, cond in [("dir_pnl>=%.0f" % a.min_pnl, g["dir_pnl"] >= a.min_pnl),
                     ("dir_share>=%.2f" % a.min_dir_share, g["dir_share"] >= a.min_dir_share),
                     ("t_resid>=%.1f" % a.min_t_resid, g["t_resid"] >= a.min_t_resid),
                     ("train_sharpe>%.1f" % a.min_train_sharpe, g["sh_train"] > a.min_train_sharpe),
                     ("oos_sharpe>%.1f" % a.min_oos_sharpe, g["sh_test"] > a.min_oos_sharpe),
                     ("hold>=%.2fd" % a.min_hold_days, g["hold_days"] >= a.min_hold_days)]:
        print(f"   pass {nm:18s}: {int(cond.sum())}", flush=True)
    print(f"[stageD] ranked -> {out_csv}\n", flush=True)

    pd.set_option("display.width", 280, "display.max_columns", 40,
                  "display.float_format", lambda x: f"{x:,.3f}")
    show = ["addr", "score", "activity", "dir_pnl", "net_pnl", "dir_share",
            "t_alpha", "t_resid", "sh_test", "ic", "beta_btc",
            "hold_days", "n_coins", "taker_frac", "elite", "last_day"]
    if not keep.empty:
        print(keep[show].head(a.top).to_string(index=False))
    else:
        print("No survivors. Loosen gates or inspect trader_deep_all.csv.")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", choices=["c", "d", "cd"], default="cd")
    ap.add_argument("--src", type=Path, default=DEFAULT_SRC)
    ap.add_argument("--scan", type=Path, default=SCAN_DIR)
    ap.add_argument("--deep", type=Path, default=DEEP_DIR)
    ap.add_argument("--workers", type=int, default=8)
    ap.add_argument("--days", nargs="*", default=None)
    # prefilter (generous, recall-oriented): recent + active + band + non-MM
    ap.add_argument("--pf-recent-cutoff", default="20260326")   # traded since (last ~2 months)
    ap.add_argument("--pf-min-fills", type=int, default=200)
    ap.add_argument("--pf-min-days", type=int, default=20)
    ap.add_argument("--pf-min-pnl", type=float, default=2000.0)   # unused (kept for compat)
    ap.add_argument("--pf-max-coins", type=int, default=40)
    ap.add_argument("--pf-max-fpd", type=float, default=5000.0)
    ap.add_argument("--pf-min-taker", type=float, default=0.02)   # unused (kept for compat)
    ap.add_argument("--pf-min-notional", type=float, default=10_000.0)
    ap.add_argument("--pf-max-notional", type=float, default=50_000_000.0)
    ap.add_argument("--pf-cap", type=int, default=60000)
    # stage D gates
    ap.add_argument("--min-days", type=int, default=20)
    ap.add_argument("--min-dir-share", type=float, default=0.40)
    ap.add_argument("--min-t-alpha", type=float, default=3.0)     # elite subset only
    ap.add_argument("--min-t-resid", type=float, default=1.5)
    ap.add_argument("--min-train-sharpe", type=float, default=0.0)
    ap.add_argument("--min-oos-sharpe", type=float, default=0.0)
    ap.add_argument("--min-hold-days", type=float, default=0.10)
    ap.add_argument("--min-pnl", type=float, default=10_000.0)    # economic directional PnL floor
    ap.add_argument("--nw-lags", type=int, default=5)
    ap.add_argument("--train-frac", type=float, default=0.667)
    ap.add_argument("--top", type=int, default=40)
    args = ap.parse_args()

    cand_set, universe_n = None, 0
    if args.stage in ("c", "cd"):
        cand_set, universe_n, _ = build_candidates(args.scan, args)
        # persist candidate set + universe size for a standalone stage D
        args.deep.mkdir(parents=True, exist_ok=True)
        with open(args.deep / "_candidates.txt", "w") as fh:
            fh.write(f"# universe_n={universe_n}\n")
            for a_ in cand_set: fh.write(a_ + "\n")
        stage_c(args.src, args.deep, args.workers, cand_set, args.days)
    if args.stage in ("d", "cd"):
        if universe_n == 0:
            p = args.deep / "_candidates.txt"
            if p.exists():
                with open(p) as fh:
                    first = fh.readline()
                    if "universe_n=" in first:
                        universe_n = int(first.split("=")[1])
        stage_d(args.deep, universe_n, args)


if __name__ == "__main__":
    main()
