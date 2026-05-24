"""Read .gbn trade files and build 1-minute OHLCV bars.

The .gbn format (see venue/canonical.hpp):
  Header: 128 bytes
    uint32 magic, version, schema_id, record_size
    uint64 record_count
    int64  tick_size_num, tick_size_den, lot_size_num, lot_size_den
    char[32] market_name, char[40] reserved
  TradeRec: 48 bytes
    int64 exchange_ts_ns, recv_ts_ns, price_ticks, qty_lots
    uint64 id, uint8 aggressor, uint8 pad[7]
"""
from __future__ import annotations

import struct
from pathlib import Path

import numpy as np
import pandas as pd

HEADER_FMT = "<IIII Q qqqq 32s 40s"
HEADER_SIZE = struct.calcsize(HEADER_FMT)
assert HEADER_SIZE == 128

TRADE_DTYPE = np.dtype([
    ("exchange_ts_ns", "<i8"),
    ("recv_ts_ns", "<i8"),
    ("price_ticks", "<i8"),
    ("qty_lots", "<i8"),
    ("id", "<u8"),
    ("aggressor", "u1"),
    ("pad", "V7"),
])
assert TRADE_DTYPE.itemsize == 48


def read_trades_gbn(path: str | Path) -> tuple[np.ndarray, float, float]:
    """Return (records, tick_size, lot_size). records is structured np.ndarray."""
    path = Path(path)
    with open(path, "rb") as f:
        raw = f.read(HEADER_SIZE)
        magic, version, schema, rec_sz, n, tn, td, ln, ld, name, _ = struct.unpack(HEADER_FMT, raw)
        if magic != 0x314E4247:  # 'GBN1'
            raise ValueError(f"bad magic in {path}: {hex(magic)}")
        if rec_sz != 48:
            raise ValueError(f"unexpected record size in {path}: {rec_sz}")
        data = np.fromfile(f, dtype=TRADE_DTYPE, count=n)
    tick = tn / td
    lot = ln / ld
    return data, tick, lot


def trades_to_minute_bars(records: np.ndarray, tick: float, lot: float) -> pd.DataFrame:
    """Aggregate trade records into 1-minute OHLCV bars."""
    if len(records) == 0:
        return pd.DataFrame(columns=["ts", "open", "high", "low", "close", "volume"])
    ts_ns = records["exchange_ts_ns"]
    price = records["price_ticks"].astype(np.float64) * tick
    qty = records["qty_lots"].astype(np.float64) * lot
    # 1-min bucket key
    bucket = (ts_ns // 60_000_000_000).astype(np.int64)
    df = pd.DataFrame({"bucket": bucket, "price": price, "qty": qty})
    g = df.groupby("bucket", sort=True)
    bars = pd.DataFrame({
        "open": g["price"].first(),
        "high": g["price"].max(),
        "low": g["price"].min(),
        "close": g["price"].last(),
        "volume": g["qty"].sum(),
    }).reset_index()
    bars["ts"] = pd.to_datetime(bars["bucket"] * 60, unit="s", utc=True)
    return bars[["ts", "open", "high", "low", "close", "volume"]]


def load_asset_bars(canonical_dir: str | Path, asset: str) -> pd.DataFrame:
    """Load all daily trade files for `asset` and return a combined minute-bar frame."""
    canonical_dir = Path(canonical_dir)
    files = sorted((canonical_dir / asset).glob("*_trades.gbn"))
    frames = []
    for fp in files:
        recs, tick, lot = read_trades_gbn(fp)
        bars = trades_to_minute_bars(recs, tick, lot)
        if len(bars):
            frames.append(bars)
    if not frames:
        return pd.DataFrame(columns=["ts", "open", "high", "low", "close", "volume"])
    out = pd.concat(frames, ignore_index=True)
    out = out.drop_duplicates(subset="ts", keep="last").sort_values("ts").reset_index(drop=True)
    return out
