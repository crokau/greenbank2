#!/usr/bin/env python3
"""Add Binance ZECUSDT 1m futures candles and select volatility windows."""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import gzip
import json
import math
import statistics
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path
from typing import Any


BINANCE_URL = "https://fapi.binance.com/fapi/v1/klines"
MINUTE_MS = 60_000
WINDOW_MINUTES = 240
WINDOW_POINTS = WINDOW_MINUTES + 1


def iso_ms(value: int) -> str:
    return dt.datetime.fromtimestamp(value / 1000, tz=dt.timezone.utc).isoformat().replace("+00:00", "Z")


def get_json(url: str, params: dict[str, Any], retries: int = 6) -> Any:
    query = urllib.parse.urlencode(params)
    request = urllib.request.Request(
        f"{url}?{query}",
        headers={"accept": "application/json", "user-agent": "greenbank2-zcat-analysis/1.0"},
    )
    delay = 1.0
    for attempt in range(retries):
        try:
            with urllib.request.urlopen(request, timeout=30) as response:
                return json.loads(response.read())
        except urllib.error.HTTPError as exc:
            if exc.code not in (418, 429) and exc.code < 500:
                raise
        except (urllib.error.URLError, TimeoutError):
            pass
        if attempt + 1 < retries:
            time.sleep(delay)
            delay = min(delay * 2, 15.0)
    raise RuntimeError(f"request failed after {retries} attempts: {request.full_url}")


def fetch_klines(start_ms: int, end_ms: int) -> list[list[Any]]:
    by_time: dict[int, list[Any]] = {}
    cursor = start_ms
    while cursor < end_ms:
        rows = get_json(
            BINANCE_URL,
            {
                "symbol": "ZECUSDT",
                "interval": "1m",
                "startTime": cursor,
                "endTime": end_ms - 1,
                "limit": 1500,
            },
        )
        if not isinstance(rows, list):
            raise RuntimeError(f"unexpected Binance response: {rows!r}")
        if not rows:
            break
        for row in rows:
            by_time[int(row[0])] = row
        next_cursor = int(rows[-1][0]) + MINUTE_MS
        if next_cursor <= cursor:
            raise RuntimeError("Binance pagination did not advance")
        cursor = next_cursor
        time.sleep(0.05)
    return [by_time[key] for key in sorted(by_time)]


def validate_klines(rows: list[list[Any]], start_ms: int, end_ms: int) -> dict[str, Any]:
    expected = list(range(start_ms, end_ms, MINUTE_MS))
    errors: list[str] = []
    if len(rows) != len(expected):
        errors.append(f"row count {len(rows)} != {len(expected)}")
    for index, (row, timestamp) in enumerate(zip(rows, expected)):
        if len(row) != 12:
            errors.append(f"row {index} has {len(row)} fields")
            continue
        if int(row[0]) != timestamp:
            errors.append(f"row {index} timestamp {row[0]} != {timestamp}")
        if int(row[6]) != timestamp + MINUTE_MS - 1:
            errors.append(f"row {index} close timestamp mismatch")
        open_, high, low, close, volume = map(float, row[1:6])
        if not (low <= min(open_, close) <= max(open_, close) <= high):
            errors.append(f"row {index} violates OHLC bounds")
        if open_ <= 0 or close <= 0 or volume < 0 or int(row[8]) < 0:
            errors.append(f"row {index} has invalid values")
    if errors:
        raise RuntimeError("Binance validation failed: " + "; ".join(errors[:10]))
    return {
        "rows": len(rows),
        "first_open_time": rows[0][0],
        "last_open_time": rows[-1][0],
        "missing_minutes": 0,
        "duplicate_minutes": 0,
        "ohlc_errors": 0,
    }


def optional_float(value: str) -> float | None:
    return float(value) if value else None


def log_returns(values: list[float | None]) -> list[float]:
    returns = [0.0] * len(values)
    for index in range(1, len(values)):
        left, right = values[index - 1], values[index]
        if left is not None and right is not None and left > 0 and right > 0:
            returns[index] = math.log(right / left)
    return returns


def square_prefix(values: list[float]) -> list[float]:
    out = [0.0]
    for value in values:
        out.append(out[-1] + value * value)
    return out


def rv(prefix: list[float], start: int, end: int) -> float:
    return math.sqrt(max(0.0, prefix[end + 1] - prefix[start + 1]))


def select_windows(series: dict[str, list[float | None]]) -> list[dict[str, Any]]:
    returns = {name: log_returns(values) for name, values in series.items()}
    prefixes = {name: square_prefix(values) for name, values in returns.items()}
    candidates: list[dict[str, Any]] = []
    final_start = len(next(iter(series.values()))) - WINDOW_POINTS
    for start in range(1, final_start + 1):
        end = start + WINDOW_MINUTES
        zcat_rv = rv(prefixes["zcat"], start, end)
        hl_rv = rv(prefixes["zec_hl"], start, end)
        binance_rv = rv(prefixes["zec_binance"], start, end)
        eth_rv = rv(prefixes["eth"], start, end)
        candidates.append({
            "start": start,
            "end": end,
            "zcat_rv": zcat_rv,
            "zec_hl_rv": hl_rv,
            "zec_binance_rv": binance_rv,
            "zec_rv": (hl_rv + binance_rv) / 2,
            "eth_rv": eth_rv,
        })

    medians = {
        name: statistics.median(item[name] for item in candidates)
        for name in ("zcat_rv", "zec_rv", "eth_rv")
    }
    for item in candidates:
        item["score"] = sum(
            item[name] / medians[name] if medians[name] else 0.0
            for name in ("zcat_rv", "zec_rv", "eth_rv")
        ) / 3

    chosen: list[dict[str, Any]] = []
    for candidate in sorted(candidates, key=lambda item: item["score"], reverse=True):
        if any(not (candidate["end"] < item["start"] or candidate["start"] > item["end"]) for item in chosen):
            continue
        chosen.append(candidate)
        if len(chosen) == 4:
            break
    return chosen


def index_window(values: list[float | None], start: int, end: int) -> list[float | None]:
    base = next((value for value in values[start:end + 1] if value is not None), None)
    if base is None:
        return [None] * (end - start + 1)
    return [value / base * 100 if value is not None else None for value in values[start:end + 1]]


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--bundle", required=True)
    parser.add_argument("--site-data-out", required=True)
    args = parser.parse_args()

    bundle = Path(args.bundle)
    panel_path = bundle / "zcat_zec_eth_1m.csv.gz"
    with gzip.open(panel_path, "rt", newline="", encoding="utf-8") as handle:
        panel_rows = list(csv.DictReader(handle))
        panel_fields = list(handle and panel_rows[0].keys()) if panel_rows else []
    if not panel_rows:
        raise SystemExit("minute panel is empty")

    timestamps = [int(row["minute_ts_ms"]) for row in panel_rows]
    start_ms = timestamps[0]
    end_ms = timestamps[-1] + MINUTE_MS
    first_pass = fetch_klines(start_ms, end_ms)
    first_stats = validate_klines(first_pass, start_ms, end_ms)
    second_pass = fetch_klines(start_ms, end_ms)
    second_stats = validate_klines(second_pass, start_ms, end_ms)
    if first_pass != second_pass:
        raise RuntimeError("independent Binance fetches differ")

    raw_path = bundle / "binance_ZECUSDT_1m.json"
    raw_path.write_text(json.dumps(first_pass, separators=(",", ":")) + "\n")
    candles = {int(row[0]): row for row in first_pass}

    added_fields = [
        "binance_zec_open", "binance_zec_high", "binance_zec_low", "binance_zec_close",
        "binance_zec_volume", "binance_zec_quote_volume", "binance_zec_trade_count",
        "binance_zec_taker_buy_base", "binance_zec_taker_buy_quote",
    ]
    augmented_path = bundle / "zcat_zec_hl_binance_eth_1m.csv.gz"
    with gzip.open(augmented_path, "wt", newline="", encoding="utf-8") as handle:
        writer = csv.DictWriter(handle, fieldnames=panel_fields + added_fields)
        writer.writeheader()
        for row in panel_rows:
            candle = candles[int(row["minute_ts_ms"])]
            row.update({
                "binance_zec_open": candle[1],
                "binance_zec_high": candle[2],
                "binance_zec_low": candle[3],
                "binance_zec_close": candle[4],
                "binance_zec_volume": candle[5],
                "binance_zec_quote_volume": candle[7],
                "binance_zec_trade_count": candle[8],
                "binance_zec_taker_buy_base": candle[9],
                "binance_zec_taker_buy_quote": candle[10],
            })
            writer.writerow(row)

    series: dict[str, list[float | None]] = {
        "zcat": [optional_float(row["zcat_close_ffill_usd"]) for row in panel_rows],
        "zec_hl": [float(row["zec_match_price"]) for row in panel_rows],
        "zec_binance": [float(candles[timestamp][1]) for timestamp in timestamps],
        "eth": [float(row["eth_match_price"]) for row in panel_rows],
    }
    selected = select_windows(series)
    windows: list[dict[str, Any]] = []
    for rank, item in enumerate(selected, 1):
        start, end = item["start"], item["end"]
        indexed = {name: index_window(values, start, end) for name, values in series.items()}
        points = []
        for offset, index in enumerate(range(start, end + 1)):
            points.append([
                timestamps[index],
                indexed["zcat"][offset], indexed["zec_hl"][offset],
                indexed["zec_binance"][offset], indexed["eth"][offset],
                series["zcat"][index], series["zec_hl"][index],
                series["zec_binance"][index], series["eth"][index],
            ])
        windows.append({
            "rank": rank,
            "start": iso_ms(timestamps[start]),
            "end": iso_ms(timestamps[end]),
            "score": item["score"],
            "rvBps": {
                "zcat": item["zcat_rv"] * 10_000,
                "zecHl": item["zec_hl_rv"] * 10_000,
                "zecBinance": item["zec_binance_rv"] * 10_000,
                "eth": item["eth_rv"] * 10_000,
            },
            "points": points,
        })

    report = {
        "validated_at": dt.datetime.now(tz=dt.timezone.utc).isoformat().replace("+00:00", "Z"),
        "status": "pass",
        "source": BINANCE_URL,
        "market": "Binance USDⓈ-M perpetual",
        "symbol": "ZECUSDT",
        "interval": "1m",
        "first_fetch": first_stats,
        "second_fetch": second_stats,
        "fetches_match_exactly": True,
        "augmented_rows": len(panel_rows),
        "missing_joined_minutes": 0,
        "volatility_selection": {
            "window_minutes": WINDOW_MINUTES,
            "windows": [{key: value for key, value in window.items() if key != "points"} for window in windows],
            "score": "mean(normalized ZCAT RV, average normalized HL/Binance ZEC RV, normalized ETH RV)",
            "overlap": "none",
        },
    }
    (bundle / "binance_validation.json").write_text(json.dumps(report, indent=2) + "\n")
    (bundle / "volatility_windows.json").write_text(json.dumps({"meta": report, "windows": windows}, indent=2) + "\n")

    browser_payload = {
        "schema": [
            "minute_ts_ms", "zcat_index", "zec_hl_index", "zec_binance_index", "eth_index",
            "zcat_usd", "zec_hl_usd", "zec_binance_usdt", "eth_usd",
        ],
        "meta": report,
        "windows": windows,
    }
    site_path = Path(args.site_data_out)
    site_path.parent.mkdir(parents=True, exist_ok=True)
    site_path.write_text("window.VOLATILITY_DATA=" + json.dumps(browser_payload, separators=(",", ":")) + ";\n")
    print(json.dumps({
        "status": "pass",
        "binance_rows": len(first_pass),
        "augmented_rows": len(panel_rows),
        "windows": [{"rank": row["rank"], "start": row["start"], "end": row["end"], "score": row["score"]} for row in windows],
    }, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
