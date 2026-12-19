"""Tinder-style trade labeling app.

Usage:
  python server.py --port 5057
Then open http://localhost:5057
"""
from __future__ import annotations

import argparse
import json
import os
import threading
from pathlib import Path

import pandas as pd
from flask import Flask, jsonify, render_template, request, send_from_directory

import discover

ROOT = Path(__file__).resolve().parent
CANONICAL_DIR = Path(os.environ.get("GBN_CANONICAL", str(Path(__file__).resolve().parents[2] / "data/canonical")))
CACHE_DIR = ROOT / "cache"
LABEL_DIR = ROOT / "labels"
CACHE_DIR.mkdir(exist_ok=True)
LABEL_DIR.mkdir(exist_ok=True)

# Chart context around each trade. We scale with trade duration so very-fast
# trades still get useful context, while multi-day trades don't dwarf the chart.
MIN_PAD_MIN = 120     # always show >=2h on either side
MAX_PAD_MIN = 24 * 60 # but cap at 24h on either side

app = Flask(__name__, template_folder=str(ROOT / "templates"))

# In-memory cache so we don't re-read parquet on every request
_bars_cache: dict[str, pd.DataFrame] = {}
_trades_cache: dict[str, list[dict]] = {}
_discover_locks: dict[str, threading.Lock] = {}
_discover_status: dict[str, dict] = {}


def list_assets() -> list[str]:
    return sorted([p.name for p in CANONICAL_DIR.iterdir() if p.is_dir()])


def get_bars(asset: str) -> pd.DataFrame:
    if asset in _bars_cache:
        return _bars_cache[asset]
    p = CACHE_DIR / f"{asset}_bars.parquet"
    if not p.exists():
        return pd.DataFrame()
    df = pd.read_parquet(p)
    df["ts"] = pd.to_datetime(df["ts"], utc=True)
    _bars_cache[asset] = df
    return df


def get_trades(asset: str) -> list[dict]:
    if asset in _trades_cache:
        return _trades_cache[asset]
    p = CACHE_DIR / f"{asset}_trades.json"
    if not p.exists():
        return []
    payload = json.loads(p.read_text())
    _trades_cache[asset] = payload["trades"]
    return _trades_cache[asset]


def labels_path(asset: str) -> Path:
    return LABEL_DIR / f"{asset}.jsonl"


def labeled_indices(asset: str) -> set[int]:
    p = labels_path(asset)
    if not p.exists():
        return set()
    out = set()
    with open(p) as f:
        for line in f:
            try:
                row = json.loads(line)
                out.add(int(row["idx"]))
            except Exception:
                continue
    return out


def label_counts(asset: str) -> dict[str, int]:
    p = labels_path(asset)
    counts = {"good": 0, "bad": 0, "skip": 0}
    if not p.exists():
        return counts
    with open(p) as f:
        for line in f:
            try:
                row = json.loads(line)
                k = row.get("label")
                if k in counts:
                    counts[k] += 1
            except Exception:
                continue
    return counts


@app.route("/")
def index():
    return render_template("index.html")


@app.route("/api/assets")
def api_assets():
    assets = list_assets()
    out = []
    for a in assets:
        trades = get_trades(a)
        out.append({
            "asset": a,
            "trades": len(trades),
            "labeled": len(labeled_indices(a)),
            "counts": label_counts(a),
            "ready": (CACHE_DIR / f"{a}_trades.json").exists(),
            "status": _discover_status.get(a, {}).get("state", "idle"),
        })
    return jsonify(out)


@app.route("/api/discover/<asset>", methods=["POST"])
def api_discover(asset: str):
    if asset not in list_assets():
        return jsonify({"error": "unknown asset"}), 404
    lock = _discover_locks.setdefault(asset, threading.Lock())
    if not lock.acquire(blocking=False):
        return jsonify({"state": "running"}), 202

    args = request.get_json(silent=True) or {}
    min_move = float(args.get("min_move_pct", 1.5))
    min_pnl = float(args.get("min_pnl_pct", 1.5))
    max_trades = int(args.get("max_trades", 500))

    def _job():
        try:
            _discover_status[asset] = {"state": "running"}
            res = discover.build_and_cache(
                CANONICAL_DIR, CACHE_DIR, asset,
                min_move_pct=min_move,
                min_pnl_pct=min_pnl,
                max_trades=max_trades,
            )
            _bars_cache.pop(asset, None)
            _trades_cache.pop(asset, None)
            _discover_status[asset] = {"state": "done", **res}
        except Exception as e:  # noqa: BLE001
            _discover_status[asset] = {"state": "error", "error": str(e)}
        finally:
            lock.release()

    threading.Thread(target=_job, daemon=True).start()
    return jsonify({"state": "started"}), 202


@app.route("/api/status/<asset>")
def api_status(asset: str):
    return jsonify(_discover_status.get(asset, {"state": "idle"}))


@app.route("/api/next/<asset>")
def api_next(asset: str):
    """Return the next unlabeled trade with chart data around it."""
    trades = get_trades(asset)
    bars = get_bars(asset)
    if not trades or bars.empty:
        return jsonify({"done": True, "reason": "no trades — run discovery first"})
    labeled = labeled_indices(asset)
    # Find next unlabeled
    nxt_idx = None
    for i, _ in enumerate(trades):
        if i not in labeled:
            nxt_idx = i
            break
    if nxt_idx is None:
        return jsonify({"done": True, "total": len(trades)})

    trade = trades[nxt_idx]
    entry_ts = pd.to_datetime(trade["entry_ts"], utc=True)
    exit_ts = pd.to_datetime(trade["exit_ts"], utc=True)
    dur = max(1, int(trade["duration_min"]))
    pad = max(MIN_PAD_MIN, min(MAX_PAD_MIN, dur))
    win_start = entry_ts - pd.Timedelta(minutes=pad)
    win_end = exit_ts + pd.Timedelta(minutes=pad)

    mask = (bars["ts"] >= win_start) & (bars["ts"] <= win_end)
    sub = bars.loc[mask, ["ts", "open", "high", "low", "close", "volume"]].copy()
    if sub.empty:
        # Skip a candidate whose window has no data (gap in canonical files).
        return jsonify({"skip": True, "idx": nxt_idx, "remaining": len(trades) - len(labeled)})

    # If still huge (multi-day trade), downsample bars so the chart stays responsive.
    if len(sub) > 1500:
        stride = len(sub) // 1500 + 1
        agg = sub.groupby(sub.index // stride).agg(
            ts=("ts", "first"),
            open=("open", "first"),
            high=("high", "max"),
            low=("low", "min"),
            close=("close", "last"),
            volume=("volume", "sum"),
        )
        sub = agg
    sub["ts"] = sub["ts"].astype("int64") // 10**6  # ms epoch

    return jsonify({
        "idx": nxt_idx,
        "asset": asset,
        "trade": trade,
        "bars": sub.to_dict(orient="list"),
        "remaining": len(trades) - len(labeled) - 1,
        "total": len(trades),
        "progress": len(labeled),
        "pad_min": pad,
    })


@app.route("/api/label", methods=["POST"])
def api_label():
    payload = request.get_json(force=True)
    asset = payload["asset"]
    idx = int(payload["idx"])
    label = payload["label"]
    if label not in ("good", "bad", "skip"):
        return jsonify({"error": "label must be good|bad|skip"}), 400
    trades = get_trades(asset)
    if idx < 0 or idx >= len(trades):
        return jsonify({"error": "idx out of range"}), 400
    row = {
        "asset": asset,
        "idx": idx,
        "label": label,
        "trade": trades[idx],
        "ts_labeled": pd.Timestamp.utcnow().isoformat(),
    }
    with open(labels_path(asset), "a") as f:
        f.write(json.dumps(row) + "\n")
    return jsonify({"ok": True})


@app.route("/api/undo/<asset>", methods=["POST"])
def api_undo(asset: str):
    p = labels_path(asset)
    if not p.exists():
        return jsonify({"ok": False, "reason": "no labels"})
    lines = p.read_text().splitlines()
    if not lines:
        return jsonify({"ok": False, "reason": "no labels"})
    removed = lines.pop()
    p.write_text("\n".join(lines) + ("\n" if lines else ""))
    return jsonify({"ok": True, "removed": json.loads(removed)})


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=5057)
    parser.add_argument("--debug", action="store_true")
    args = parser.parse_args()
    print(f"trade-labeler on http://{args.host}:{args.port}")
    app.run(host=args.host, port=args.port, debug=args.debug)
