#!/usr/bin/env python3
"""Join Birdeye ZCAT pool trades with Hyperliquid ZEC/ETH 1-minute candles.

Outputs two gzip-compressed CSVs plus the raw HL candle responses and metadata:

* trade_aligned.csv.gz: one row per ZCAT trade. HL prices use the open of the
  containing UTC minute (or the most recent prior candle if a minute is absent),
  avoiding use of a candle close that occurs after the trade.
* panel_1m.csv.gz: one row per UTC minute. ZCAT OHLCV is built from the Birdeye
  trades; ZEC and ETH OHLCV comes from Hyperliquid candleSnapshot.

Only the Python standard library is required.
"""

from __future__ import annotations

import argparse
import bisect
import csv
import datetime as dt
import glob
import gzip
import json
import time
import urllib.error
import urllib.request
from dataclasses import dataclass
from pathlib import Path
from typing import Any


HL_INFO_URL = "https://api.hyperliquid.xyz/info"
MINUTE_MS = 60_000
DAY_MS = 86_400_000


def parse_utc(value: str) -> dt.datetime:
    parsed = dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=dt.timezone.utc)
    return parsed.astimezone(dt.timezone.utc)


def iso_from_ms(value: int) -> str:
    return dt.datetime.fromtimestamp(value / 1000, tz=dt.timezone.utc).isoformat().replace("+00:00", "Z")


def iso_from_us(value: int) -> str:
    return dt.datetime.fromtimestamp(value / 1_000_000, tz=dt.timezone.utc).isoformat().replace("+00:00", "Z")


def hl_post(payload: dict[str, Any], retries: int = 6) -> Any:
    body = json.dumps(payload, separators=(",", ":")).encode()
    request = urllib.request.Request(
        HL_INFO_URL,
        data=body,
        headers={"Content-Type": "application/json", "User-Agent": "greenbank2-zcat-analysis/1.0"},
    )
    delay = 1.0
    for attempt in range(retries):
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                return json.loads(response.read())
        except urllib.error.HTTPError as exc:
            if exc.code != 429 and exc.code < 500:
                raise
        except (urllib.error.URLError, TimeoutError):
            pass
        if attempt + 1 < retries:
            time.sleep(delay)
            delay = min(delay * 2, 15.0)
    raise RuntimeError(f"Hyperliquid request failed after {retries} attempts: {payload}")


def fetch_hl_candles(coin: str, interval: str, start_ms: int, end_ms: int) -> list[dict[str, Any]]:
    """Fetch candles in daily chunks and deduplicate by candle start."""
    by_time: dict[int, dict[str, Any]] = {}
    cursor = (start_ms // MINUTE_MS) * MINUTE_MS
    final_ms = ((end_ms - 1) // MINUTE_MS) * MINUTE_MS + MINUTE_MS - 1
    while cursor <= final_ms:
        chunk_end = min(cursor + DAY_MS - 1, final_ms)
        rows = hl_post({
            "type": "candleSnapshot",
            "req": {
                "coin": coin,
                "interval": interval,
                "startTime": cursor,
                "endTime": chunk_end,
            },
        })
        if not isinstance(rows, list):
            raise RuntimeError(f"unexpected Hyperliquid response for {coin}: {rows!r}")
        for row in rows:
            if isinstance(row, dict) and "t" in row:
                by_time[int(row["t"])] = row
        cursor = chunk_end + 1
        time.sleep(0.1)
    return [by_time[key] for key in sorted(by_time)]


@dataclass(frozen=True)
class ZcatTrade:
    ts_us: int
    trade_id: str
    side: str
    price: float
    amount: float


def load_zcat_trades(pattern: str, start_us: int, end_us: int) -> tuple[list[ZcatTrade], list[str]]:
    paths = sorted(glob.glob(pattern))
    if not paths:
        raise FileNotFoundError(f"no ZCAT trade files match {pattern!r}")
    trades: list[ZcatTrade] = []
    for name in paths:
        with gzip.open(name, "rt", newline="", encoding="utf-8") as handle:
            for row in csv.DictReader(handle):
                ts_us = int(row["timestamp"])
                if start_us <= ts_us < end_us:
                    trades.append(ZcatTrade(
                        ts_us=ts_us,
                        trade_id=row["id"],
                        side=row["side"],
                        price=float(row["price"]),
                        amount=float(row["amount"]),
                    ))
    trades.sort(key=lambda row: (row.ts_us, row.trade_id))
    return trades, paths


class HybridCandleSeries:
    """Prefer an exact 1m candle, then use the containing/prior 5m candle."""

    def __init__(self, minute_rows: list[dict[str, Any]], five_minute_rows: list[dict[str, Any]]):
        self.minute = {int(row["t"]): row for row in minute_rows}
        self.five_minute = {int(row["t"]): row for row in five_minute_rows}
        self.five_times = sorted(self.five_minute)

    def at_minute(self, minute_ms: int) -> tuple[dict[str, Any] | None, int | None, str | None]:
        row = self.minute.get(minute_ms)
        if row is not None:
            return row, 0, "1m"
        bucket_ms = (minute_ms // (5 * MINUTE_MS)) * (5 * MINUTE_MS)
        row = self.five_minute.get(bucket_ms)
        if row is not None:
            return row, minute_ms - bucket_ms, "5m"
        index = bisect.bisect_right(self.five_times, minute_ms) - 1
        if index < 0:
            return None, None, None
        candle_ms = self.five_times[index]
        return self.five_minute[candle_ms], minute_ms - candle_ms, "5m_prior"


def number(row: dict[str, Any] | None, key: str) -> float | int | None:
    if row is None or row.get(key) is None:
        return None
    if key == "n":
        return int(row[key])
    return float(row[key])


def write_trade_join(
    path: Path,
    trades: list[ZcatTrade],
    zec: HybridCandleSeries,
    eth: HybridCandleSeries,
) -> dict[str, int]:
    fields = [
        "trade_ts_us", "trade_ts_utc", "minute_ts_ms", "minute_utc",
        "trade_id", "side", "zcat_price_usd", "zcat_amount", "zcat_notional_usd",
        "zec_candle_ts_ms", "zec_candle_lag_ms", "zec_source_interval", "zec_hl_match_price",
        "zec_open", "zec_high", "zec_low", "zec_close", "zec_volume", "zec_trade_count",
        "eth_candle_ts_ms", "eth_candle_lag_ms", "eth_source_interval", "eth_hl_match_price",
        "eth_open", "eth_high", "eth_low", "eth_close", "eth_volume", "eth_trade_count",
        "zcat_price_zec", "zcat_price_eth", "hl_match_method",
    ]
    missing_zec = missing_eth = 0
    max_zec_lag = max_eth_lag = 0
    with gzip.open(path, "wt", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=fields)
        writer.writeheader()
        for trade in trades:
            trade_ms = trade.ts_us // 1000
            minute_ms = (trade_ms // MINUTE_MS) * MINUTE_MS
            zec_row, zec_lag, zec_interval = zec.at_minute(minute_ms)
            eth_row, eth_lag, eth_interval = eth.at_minute(minute_ms)
            missing_zec += zec_row is None
            missing_eth += eth_row is None
            max_zec_lag = max(max_zec_lag, zec_lag or 0)
            max_eth_lag = max(max_eth_lag, eth_lag or 0)
            zec_match = number(zec_row, "o")
            eth_match = number(eth_row, "o")
            writer.writerow({
                "trade_ts_us": trade.ts_us,
                "trade_ts_utc": iso_from_us(trade.ts_us),
                "minute_ts_ms": minute_ms,
                "minute_utc": iso_from_ms(minute_ms),
                "trade_id": trade.trade_id,
                "side": trade.side,
                "zcat_price_usd": trade.price,
                "zcat_amount": trade.amount,
                "zcat_notional_usd": trade.price * trade.amount,
                "zec_candle_ts_ms": int(zec_row["t"]) if zec_row else None,
                "zec_candle_lag_ms": zec_lag,
                "zec_source_interval": zec_interval,
                "zec_hl_match_price": zec_match,
                "zec_open": number(zec_row, "o"),
                "zec_high": number(zec_row, "h"),
                "zec_low": number(zec_row, "l"),
                "zec_close": number(zec_row, "c"),
                "zec_volume": number(zec_row, "v"),
                "zec_trade_count": number(zec_row, "n"),
                "eth_candle_ts_ms": int(eth_row["t"]) if eth_row else None,
                "eth_candle_lag_ms": eth_lag,
                "eth_source_interval": eth_interval,
                "eth_hl_match_price": eth_match,
                "eth_open": number(eth_row, "o"),
                "eth_high": number(eth_row, "h"),
                "eth_low": number(eth_row, "l"),
                "eth_close": number(eth_row, "c"),
                "eth_volume": number(eth_row, "v"),
                "eth_trade_count": number(eth_row, "n"),
                "zcat_price_zec": trade.price / zec_match if zec_match else None,
                "zcat_price_eth": trade.price / eth_match if eth_match else None,
                "hl_match_method": f"zec:{zec_interval}_open|eth:{eth_interval}_open",
            })
    return {
        "rows": len(trades),
        "missing_zec": missing_zec,
        "missing_eth": missing_eth,
        "max_zec_lag_ms": max_zec_lag,
        "max_eth_lag_ms": max_eth_lag,
    }


def write_minute_panel(
    path: Path,
    trades: list[ZcatTrade],
    zec: HybridCandleSeries,
    eth: HybridCandleSeries,
    start_ms: int,
    end_ms: int,
) -> dict[str, int]:
    buckets: dict[int, list[ZcatTrade]] = {}
    for trade in trades:
        minute_ms = ((trade.ts_us // 1000) // MINUTE_MS) * MINUTE_MS
        buckets.setdefault(minute_ms, []).append(trade)

    fields = [
        "minute_ts_ms", "minute_utc",
        "zcat_open_usd", "zcat_high_usd", "zcat_low_usd", "zcat_close_usd",
        "zcat_close_ffill_usd", "zcat_amount", "zcat_notional_usd",
        "zcat_trade_count", "zcat_buy_count", "zcat_sell_count",
        "zec_candle_ts_ms", "zec_candle_lag_ms", "zec_source_interval", "zec_match_price", "zec_open", "zec_high", "zec_low", "zec_close", "zec_volume", "zec_trade_count",
        "eth_candle_ts_ms", "eth_candle_lag_ms", "eth_source_interval", "eth_match_price", "eth_open", "eth_high", "eth_low", "eth_close", "eth_volume", "eth_trade_count",
        "zcat_ffill_price_zec", "zcat_ffill_price_eth",
    ]
    first_minute = (start_ms // MINUTE_MS) * MINUTE_MS
    last_minute = ((end_ms - 1) // MINUTE_MS) * MINUTE_MS
    row_count = zcat_active = zec_5m = eth_5m = missing_zec = missing_eth = 0
    zcat_close_ffill: float | None = None
    with gzip.open(path, "wt", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=fields)
        writer.writeheader()
        minute_ms = first_minute
        while minute_ms <= last_minute:
            minute_trades = buckets.get(minute_ms, [])
            prices = [trade.price for trade in minute_trades]
            if minute_trades:
                zcat_active += 1
                zcat_close_ffill = minute_trades[-1].price
            zec_row, zec_lag, zec_interval = zec.at_minute(minute_ms)
            eth_row, eth_lag, eth_interval = eth.at_minute(minute_ms)
            zec_5m += zec_interval != "1m" and zec_interval is not None
            eth_5m += eth_interval != "1m" and eth_interval is not None
            missing_zec += zec_row is None
            missing_eth += eth_row is None
            zec_match = number(zec_row, "o")
            eth_match = number(eth_row, "o")
            zec_close = number(zec_row, "c")
            eth_close = number(eth_row, "c")
            writer.writerow({
                "minute_ts_ms": minute_ms,
                "minute_utc": iso_from_ms(minute_ms),
                "zcat_open_usd": prices[0] if prices else None,
                "zcat_high_usd": max(prices) if prices else None,
                "zcat_low_usd": min(prices) if prices else None,
                "zcat_close_usd": prices[-1] if prices else None,
                "zcat_close_ffill_usd": zcat_close_ffill,
                "zcat_amount": sum(trade.amount for trade in minute_trades),
                "zcat_notional_usd": sum(trade.price * trade.amount for trade in minute_trades),
                "zcat_trade_count": len(minute_trades),
                "zcat_buy_count": sum(trade.side == "buy" for trade in minute_trades),
                "zcat_sell_count": sum(trade.side == "sell" for trade in minute_trades),
                "zec_candle_ts_ms": int(zec_row["t"]) if zec_row else None,
                "zec_candle_lag_ms": zec_lag,
                "zec_source_interval": zec_interval,
                "zec_match_price": zec_match,
                "zec_open": number(zec_row, "o"),
                "zec_high": number(zec_row, "h"),
                "zec_low": number(zec_row, "l"),
                "zec_close": zec_close,
                "zec_volume": number(zec_row, "v"),
                "zec_trade_count": number(zec_row, "n"),
                "eth_candle_ts_ms": int(eth_row["t"]) if eth_row else None,
                "eth_candle_lag_ms": eth_lag,
                "eth_source_interval": eth_interval,
                "eth_match_price": eth_match,
                "eth_open": number(eth_row, "o"),
                "eth_high": number(eth_row, "h"),
                "eth_low": number(eth_row, "l"),
                "eth_close": eth_close,
                "eth_volume": number(eth_row, "v"),
                "eth_trade_count": number(eth_row, "n"),
                "zcat_ffill_price_zec": zcat_close_ffill / zec_match if zcat_close_ffill and zec_match else None,
                "zcat_ffill_price_eth": zcat_close_ffill / eth_match if zcat_close_ffill and eth_match else None,
            })
            row_count += 1
            minute_ms += MINUTE_MS
    return {
        "rows": row_count,
        "zcat_active_minutes": zcat_active,
        "zec_5m_fallback_minutes": zec_5m,
        "eth_5m_fallback_minutes": eth_5m,
        "missing_zec_minutes": missing_zec,
        "missing_eth_minutes": missing_eth,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--start", required=True, help="inclusive UTC ISO-8601 timestamp")
    parser.add_argument("--end", required=True, help="exclusive UTC ISO-8601 timestamp")
    parser.add_argument(
        "--zcat-glob",
        default="data/raw/birdeye-solana_trades_*_ZCATUSD.csv.gz",
        help="glob for Birdeye ZCAT trade files",
    )
    parser.add_argument("--out-dir", required=True)
    args = parser.parse_args()

    start = parse_utc(args.start)
    end = parse_utc(args.end)
    if end <= start:
        raise SystemExit("--end must be later than --start")
    start_ms = int(start.timestamp() * 1000)
    end_ms = int(end.timestamp() * 1000)
    start_us = start_ms * 1000
    end_us = end_ms * 1000

    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    trades, source_files = load_zcat_trades(args.zcat_glob, start_us, end_us)
    if not trades:
        raise SystemExit("no ZCAT trades fall inside the requested range")

    # Include five preceding minutes so an absent boundary candle can be safely
    # forward-filled and its lag made explicit in the output.
    candle_start_ms = start_ms - 5 * MINUTE_MS
    zec_rows = fetch_hl_candles("ZEC", "1m", candle_start_ms, end_ms)
    eth_rows = fetch_hl_candles("ETH", "1m", candle_start_ms, end_ms)
    zec_5m_rows = fetch_hl_candles("ZEC", "5m", candle_start_ms, end_ms)
    eth_5m_rows = fetch_hl_candles("ETH", "5m", candle_start_ms, end_ms)
    (out_dir / "hl_ZEC_1m.json").write_text(json.dumps(zec_rows, separators=(",", ":")))
    (out_dir / "hl_ETH_1m.json").write_text(json.dumps(eth_rows, separators=(",", ":")))
    (out_dir / "hl_ZEC_5m.json").write_text(json.dumps(zec_5m_rows, separators=(",", ":")))
    (out_dir / "hl_ETH_5m.json").write_text(json.dumps(eth_5m_rows, separators=(",", ":")))

    zec_series = HybridCandleSeries(zec_rows, zec_5m_rows)
    eth_series = HybridCandleSeries(eth_rows, eth_5m_rows)

    trade_path = out_dir / "zcat_trades_with_hl_zec_eth.csv.gz"
    panel_path = out_dir / "zcat_zec_eth_1m.csv.gz"
    trade_stats = write_trade_join(trade_path, trades, zec_series, eth_series)
    panel_stats = write_minute_panel(
        panel_path, trades, zec_series, eth_series, start_ms, end_ms,
    )
    metadata = {
        "generated_at": dt.datetime.now(tz=dt.timezone.utc).isoformat().replace("+00:00", "Z"),
        "range": {"start_inclusive": args.start, "end_exclusive": args.end},
        "zcat": {
            "source": "Birdeye /defi/txs/pair",
            "pool": "BTccxxTFi7a9xJTE1exKn38Jgie35s6gNeRxd8DM61Rc",
            "base_mint": "HcRLc9VDgjLeK154xDawfb1dmVJ98DoSqcwTHGqiDeJR",
            "quote_mint": "A7bdiYdS5GjqGFtxf17ppRHtDKPkkRqbKtR27dxvQXaS",
            "source_files": source_files,
            "trade_rows": len(trades),
        },
        "hyperliquid": {
            "source": HL_INFO_URL,
            "intervals": ["1m", "5m"],
            "coins": {
                "ZEC": {"1m": len(zec_rows), "5m": len(zec_5m_rows)},
                "ETH": {"1m": len(eth_rows), "5m": len(eth_5m_rows)},
            },
        },
        "matching": {
            "trade_level": "HL 1m candle open when present; otherwise containing HL 5m candle open",
            "minute_panel": "UTC minute; ZCAT close forward-filled; HL match_price uses source-candle open and source interval is labeled per row",
        },
        "outputs": {"trade_aligned": str(trade_path), "minute_panel": str(panel_path)},
        "validation": {"trade_aligned": trade_stats, "minute_panel": panel_stats},
    }
    (out_dir / "metadata.json").write_text(json.dumps(metadata, indent=2) + "\n")
    print(json.dumps(metadata, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
