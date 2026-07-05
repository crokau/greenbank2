#!/usr/bin/env python3
# Build the copyTrade Info JSON: every strong-tier directional trader with full
# model metrics + live HL API enrichment (account, all-time/period PnL, open
# positions w/ entry, leverage, unrealized). Writes JSON to the output dir.
import sys, json, time, math, datetime, urllib.request
from pathlib import Path
import pandas as pd, numpy as np

API = "https://api.hyperliquid.xyz/info"
RANKED = Path("data/raw/trader_deep_ranked.csv")
OUTDIR = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(".")
GEN_DATE = datetime.date.today().isoformat()   # fresh run stamp
WINDOW = {"start": "2025-11-13", "end": "2026-05-26", "trading_days": 195}


def post(body, tries=3):
    for i in range(tries):
        try:
            req = urllib.request.Request(API, data=json.dumps(body).encode(),
                                         headers={"Content-Type": "application/json"})
            return json.load(urllib.request.urlopen(req, timeout=20))
        except Exception:
            if i == tries - 1:
                raise
            time.sleep(0.5)


def num(x):
    try:
        v = float(x)
        return None if (math.isnan(v) or math.isinf(v)) else round(v, 6)
    except Exception:
        return None


def enrich(addr):
    out = {"account_value": None, "total_ntl_pos": None, "total_margin_used": None,
           "all_time_pnl": None, "all_time_vlm": None, "month_pnl": None,
           "week_pnl": None, "positions": [], "is_flat": True, "fetch_ok": False}
    cs = post({"type": "clearinghouseState", "user": addr})
    ms = cs.get("marginSummary", {})
    out["account_value"] = num(ms.get("accountValue"))
    out["total_ntl_pos"] = num(ms.get("totalNtlPos"))
    out["total_margin_used"] = num(ms.get("totalMarginUsed"))
    for ap in cs.get("assetPositions", []):
        p = ap.get("position", {})
        lev = p.get("leverage", {}) or {}
        out["positions"].append({
            "coin": p.get("coin"),
            "size": num(p.get("szi")),
            "side": "long" if num(p.get("szi") or 0) and float(p["szi"]) > 0 else "short",
            "entry_px": num(p.get("entryPx")),
            "position_value": num(p.get("positionValue")),
            "unrealized_pnl": num(p.get("unrealizedPnl")),
            "return_on_equity": num(p.get("returnOnEquity")),
            "leverage": num(lev.get("value")),
            "leverage_type": lev.get("type"),
            "liquidation_px": num(p.get("liquidationPx")),
        })
    out["is_flat"] = len(out["positions"]) == 0
    try:
        pf = post({"type": "portfolio", "user": addr})
        for period, obj in pf:
            ph = obj.get("pnlHistory", [])
            last = num(ph[-1][1]) if ph else None
            if period == "allTime":
                out["all_time_pnl"] = last
                out["all_time_vlm"] = num(obj.get("vlm"))
            elif period == "month":
                out["month_pnl"] = last
            elif period == "week":
                out["week_pnl"] = last
    except Exception:
        pass
    out["fetch_ok"] = True
    return out


def classify(model, live):
    atp = live.get("all_time_pnl")
    av = live.get("account_value") or 0
    ntl = live.get("total_ntl_pos") or 0
    active = (av >= 5000) or (ntl >= 5000)
    if atp is not None and atp < 0:
        return "flagged_all_time_loss"
    if active and (atp is None or atp > 0):
        return "tier1_active_profitable"
    if not active and atp is not None and atp > 50000:
        return "tier2_flat_rich_watch"
    return "tier3_marginal"


def main():
    df = pd.read_csv(RANKED).sort_values("score", ascending=False).reset_index(drop=True)
    traders = []
    n = len(df)
    for i, r in df.iterrows():
        a = r["addr"]
        model = {
            "score": num(r.get("score")),
            "rank": i + 1,
            "elite": bool(r.get("elite")),
            "activity_score": num(r.get("activity")),
            "directional_pnl_usd": num(r.get("dir_pnl")),
            "realized_net_pnl_usd": num(r.get("net_pnl")),
            "directional_share": num(r.get("dir_share")),
            "t_alpha": num(r.get("t_alpha")),
            "t_resid_btc": num(r.get("t_resid")),
            "t_dir": num(r.get("t_dir")),
            "sharpe_directional_ann": num(r.get("sharpe_dir")),
            "sharpe_alpha_ann": num(r.get("sharpe_alpha")),
            "sharpe_train": num(r.get("sh_train")),
            "sharpe_test_oos": num(r.get("sh_test")),
            "information_coefficient": num(r.get("ic")),
            "beta_btc": num(r.get("beta_btc")),
            "pct_positive_months": num(r.get("pct_pos_months")),
            "deflated_sharpe_prob": num(r.get("dsr")),
            "hold_days_per_bet": num(r.get("hold_days")),
            "episodes": int(r.get("episodes")) if not pd.isna(r.get("episodes")) else None,
            "n_coins": int(r.get("n_coins")) if not pd.isna(r.get("n_coins")) else None,
            "n_days_active": int(r.get("n_days")) if not pd.isna(r.get("n_days")) else None,
            "n_fills": int(r.get("n_fills")) if not pd.isna(r.get("n_fills")) else None,
            "taker_fraction": num(r.get("taker_frac")),
            "avg_deployed_notional_usd": num(r.get("cap")),
            "last_trade_day": str(r.get("last_day")),
        }
        try:
            live = enrich(a)
        except Exception as e:
            live = {"fetch_ok": False, "error": str(e)}
        tier = classify(model, live) if live.get("fetch_ok") else "unknown_fetch_failed"
        traders.append({
            "address": a,
            "tier": tier,
            "links": {
                "hyperdash": f"https://hyperdash.info/trader/{a}",
                "hypurrscan": f"https://hypurrscan.io/address/{a}",
                "hl_explorer": f"https://app.hyperliquid.xyz/explorer/address/{a}",
            },
            "model": model,
            "live_as_of_" + GEN_DATE.replace("-", ""): live,
        })
        if (i + 1) % 25 == 0:
            print(f"  enriched {i+1}/{n}", flush=True)
        time.sleep(0.12)

    # ---- fold in the all-time-PnL gate + a copy-priority re-rank ----
    livekey = "live_as_of_" + GEN_DATE.replace("-", "")
    for tr in traders:
        m = tr["model"]; lv = tr.get(livekey, {}) or {}
        atp = lv.get("all_time_pnl")
        prof = (atp is not None and atp > 0)
        active = ((lv.get("account_value") or 0) >= 5000) or ((lv.get("total_ntl_pos") or 0) >= 5000)
        p = (m.get("score") or 0.0)
        p += math.log10(max(atp, 1)) * 1.0 if prof else -100.0   # all-time gate: losers sink
        p += (m.get("information_coefficient") or 0.0) * 3.0      # timing skill
        if (m.get("hold_days_per_bet") or 0) >= 0.3:              # copyable hold
            p += 1.0
        if active:                                               # currently deployable
            p += 1.0
        tr["all_time_profitable"] = bool(prof)
        tr["currently_active"] = bool(active)
        tr["copy_priority_score"] = round(p, 3)
    traders.sort(key=lambda t: (t["all_time_profitable"], t["copy_priority_score"]), reverse=True)
    for i, tr in enumerate(traders):
        tr["copy_rank"] = i + 1
    clean = [t["address"] for t in traders if t["all_time_profitable"]]

    tier_counts = {}
    for t in traders:
        tier_counts[t["tier"]] = tier_counts.get(t["tier"], 0) + 1

    doc = {
        "schema_version": "1.0",
        "dataset": "hyperliquid_directional_trader_candidates",
        "purpose": "Ranked Hyperliquid traders screened for genuine DIRECTIONAL "
                   "skill (not market-making, funding-carry, hedging, or luck), "
                   "intended as copy-trade candidates. READ THE README BEFORE USE.",
        "generated_date": GEN_DATE,
        "data_window": WINDOW,
        "provenance": {
            "source": "Hyperliquid L1 node_fills mirror (every on-chain fill, per address)",
            "recency_filter": "only addresses that traded since 2026-03-26 (last ~2 months)",
            "universe_addresses": 730348,
            "recent_directional_pool_analyzed": 39574,
            "reconstructed": 39412,
            "strong_tier_count": int((df.shape[0])),
            "elite_count": int(df["elite"].sum()) if "elite" in df else None,
            "live_fields_note": "Fields under live_as_of_* came from the Hyperliquid "
                                "public info API on generated_date and go stale; "
                                "model.* fields are computed over data_window.",
        },
        "methodology_summary": (
            "Per-address position trajectories were reconstructed from node_fills "
            "(startPosition + signed size). Directional PnL = end-of-day net "
            "position marked on daily close-to-close moves. Timing alpha = "
            "directional PnL minus a passive benchmark holding the trader's "
            "time-average exposure; t_resid_btc additionally regresses out BTC "
            "beta. Significance via Newey-West HAC t-stats; multiple-testing via "
            "Deflated Sharpe. Persistence via 2/3 train, 1/3 out-of-sample split."
        ),
        "tier_definitions": {
            "tier1_active_profitable": "Live (acct or open notional >= $5k) AND all-time PnL > 0. Primary copy candidates.",
            "tier2_flat_rich_watch": "Currently flat but all-time PnL > $50k. Watch for re-entry.",
            "tier3_marginal": "Active but small all-time PnL, or flat with small history.",
            "flagged_all_time_loss": "Passed model gates but API all-time PnL < 0 (windowed MTM reversed). DO NOT COPY without investigation.",
            "unknown_fetch_failed": "Live API enrichment failed; model metrics only.",
        },
        "gates_applied": {
            "directional_pnl_usd": ">= 10000",
            "directional_share": ">= 0.40",
            "t_resid_btc": ">= 1.5",
            "sharpe_train": "> 0",
            "sharpe_test_oos": "> 0",
            "hold_days_per_bet": ">= 0.10",
            "elite_extra": "t_alpha >= 3 AND t_resid_btc >= 3 AND directional_share >= 0.5",
        },
        "tier_counts": tier_counts,
        "trader_count": len(traders),
        "all_time_profitable_count": len(clean),
        "ranking_note": "traders[] is sorted by copy_priority_score (all-time "
                        "profitable first, then model score + IC + copyability + "
                        "live-active bonuses). all_time_profitable=false means the "
                        "windowed directional PnL did NOT hold up on live all-time "
                        "PnL -- do not copy. See README.",
        "fresh_ranked_copy_candidates": clean[:75],
        "deployable_now_candidates": [t["address"] for t in traders
                                      if t.get("currently_active") and t.get("all_time_profitable")][:75],
        "deployable_now_note": "Subset that is BOTH all-time profitable AND has a "
                               "live position/balance right now (currently_active). "
                               "Default working set for immediate copy; the rest are "
                               "flat (watch for re-entry) or gated out.",
        "traders": traders,
    }
    OUTDIR.mkdir(parents=True, exist_ok=True)
    outp = OUTDIR / "hl_directional_traders.json"
    outp.write_text(json.dumps(doc, indent=2))
    print(f"\nwrote {outp}  ({len(traders)} traders)")
    print("tier counts:", tier_counts)


if __name__ == "__main__":
    main()
