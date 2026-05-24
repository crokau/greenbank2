"""Discover candidate "best trades" via a zigzag-style pivot scan.

A pivot is a local extremum that hasn't been retraced by `min_move_pct`
from its peak/trough. Successive pivots define alternating long/short legs.
We emit each leg as a candidate trade (entry=first pivot, exit=second pivot,
side determined by direction).
"""
from __future__ import annotations

import json
from dataclasses import dataclass, asdict
from pathlib import Path

import numpy as np
import pandas as pd

from gbn_reader import load_asset_bars


@dataclass
class Trade:
    side: str            # "long" or "short"
    entry_ts: str        # ISO8601
    entry_px: float
    exit_ts: str
    exit_px: float
    pnl_pct: float
    duration_min: int


def zigzag_pivots(prices: np.ndarray, ts: np.ndarray, min_move_pct: float) -> list[tuple[int, float, int]]:
    """Standard zigzag. Returns list of (idx, price, direction) where direction is
    +1 for peak (high pivot) and -1 for trough (low pivot)."""
    if len(prices) < 2:
        return []
    pivots: list[tuple[int, float, int]] = []
    last_pivot_idx = 0
    last_pivot_px = prices[0]
    direction = 0  # 0=unknown, +1=up-leg in progress, -1=down-leg in progress
    extreme_idx = 0
    extreme_px = prices[0]
    thr = min_move_pct / 100.0

    for i in range(1, len(prices)):
        p = prices[i]
        if direction >= 0:
            # tracking an up-leg from last_pivot_idx; extreme = highest so far
            if p > extreme_px:
                extreme_px = p
                extreme_idx = i
            # reversal if price falls thr below extreme
            if extreme_px > 0 and (extreme_px - p) / extreme_px >= thr:
                # confirm the up-leg: extreme becomes a peak pivot
                if direction == 0:
                    # first pivot: also record the seed as a trough
                    pivots.append((last_pivot_idx, last_pivot_px, -1))
                pivots.append((extreme_idx, extreme_px, +1))
                last_pivot_idx = extreme_idx
                last_pivot_px = extreme_px
                direction = -1
                extreme_idx = i
                extreme_px = p
        if direction <= 0:
            if p < extreme_px:
                extreme_px = p
                extreme_idx = i
            if extreme_px > 0 and (p - extreme_px) / extreme_px >= thr:
                if direction == 0:
                    pivots.append((last_pivot_idx, last_pivot_px, +1))
                pivots.append((extreme_idx, extreme_px, -1))
                last_pivot_idx = extreme_idx
                last_pivot_px = extreme_px
                direction = +1
                extreme_idx = i
                extreme_px = p
    return pivots


def pivots_to_trades(
    bars: pd.DataFrame,
    pivots: list[tuple[int, float, int]],
    min_pnl_pct: float = 1.0,
    max_duration_min: int = 7 * 24 * 60,
    min_duration_min: int = 5,
) -> list[Trade]:
    trades: list[Trade] = []
    for a, b in zip(pivots, pivots[1:]):
        idx_a, px_a, dir_a = a
        idx_b, px_b, dir_b = b
        if dir_a == dir_b:
            continue
        ts_a = bars["ts"].iloc[idx_a]
        ts_b = bars["ts"].iloc[idx_b]
        if dir_a < 0 and dir_b > 0:
            side = "long"
            pnl_pct = (px_b - px_a) / px_a * 100.0
        elif dir_a > 0 and dir_b < 0:
            side = "short"
            pnl_pct = (px_a - px_b) / px_a * 100.0
        else:
            continue
        if pnl_pct < min_pnl_pct:
            continue
        duration_min = int((ts_b - ts_a).total_seconds() // 60)
        if duration_min < min_duration_min or duration_min > max_duration_min:
            continue
        trades.append(Trade(
            side=side,
            entry_ts=ts_a.isoformat(),
            entry_px=float(px_a),
            exit_ts=ts_b.isoformat(),
            exit_px=float(px_b),
            pnl_pct=float(pnl_pct),
            duration_min=duration_min,
        ))
    return trades


def discover_trades(
    canonical_dir: str | Path,
    asset: str,
    min_move_pct: float = 1.5,
    min_pnl_pct: float = 1.5,
    max_trades: int = 500,
    max_duration_min: int = 7 * 24 * 60,
    min_duration_min: int = 5,
) -> tuple[pd.DataFrame, list[Trade]]:
    bars = load_asset_bars(canonical_dir, asset)
    if bars.empty:
        return bars, []
    pivots = zigzag_pivots(bars["close"].to_numpy(), bars["ts"].to_numpy(), min_move_pct)
    trades = pivots_to_trades(
        bars, pivots,
        min_pnl_pct=min_pnl_pct,
        max_duration_min=max_duration_min,
        min_duration_min=min_duration_min,
    )
    # Subsample to roughly max_trades, keeping highest-pnl picks for variety
    if len(trades) > max_trades:
        trades.sort(key=lambda t: -t.pnl_pct)
        trades = trades[:max_trades]
        trades.sort(key=lambda t: t.entry_ts)
    return bars, trades


def cache_path(cache_dir: Path, asset: str, kind: str) -> Path:
    return cache_dir / f"{asset}_{kind}.parquet" if kind == "bars" else cache_dir / f"{asset}_trades.json"


def build_and_cache(canonical_dir: str | Path, cache_dir: str | Path, asset: str, **kw) -> dict:
    cache_dir = Path(cache_dir)
    cache_dir.mkdir(parents=True, exist_ok=True)
    bars_path = cache_dir / f"{asset}_bars.parquet"
    trades_path = cache_dir / f"{asset}_trades.json"
    bars, trades = discover_trades(canonical_dir, asset, **kw)
    bars.to_parquet(bars_path, index=False)
    payload = {"asset": asset, "count": len(trades), "trades": [asdict(t) for t in trades]}
    with open(trades_path, "w") as f:
        json.dump(payload, f, indent=2)
    return {"asset": asset, "bars": len(bars), "trades": len(trades), "bars_path": str(bars_path), "trades_path": str(trades_path)}


if __name__ == "__main__":
    import argparse
    p = argparse.ArgumentParser()
    p.add_argument("--canonical", default="/Users/order66/Documents/GitHub/greenbank2/data/canonical")
    p.add_argument("--cache", default="/Users/order66/Documents/GitHub/greenbank2/tools/trade_labeler/cache")
    p.add_argument("--asset", required=True)
    p.add_argument("--min-move", type=float, default=1.5)
    p.add_argument("--min-pnl", type=float, default=1.5)
    p.add_argument("--max-trades", type=int, default=500)
    a = p.parse_args()
    out = build_and_cache(
        a.canonical, a.cache, a.asset,
        min_move_pct=a.min_move, min_pnl_pct=a.min_pnl, max_trades=a.max_trades,
    )
    print(json.dumps(out, indent=2))
