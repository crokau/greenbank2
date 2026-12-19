#!/usr/bin/env python3
"""Validate the ZCAT/Birdeye + ZEC/ETH/Hyperliquid analysis bundle."""

from __future__ import annotations

import argparse
import csv
import datetime as dt
import glob
import gzip
import json
import math
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any


MINUTE_MS = 60_000


class Validator:
    def __init__(self) -> None:
        self.error_count = 0
        self.errors: list[str] = []
        self.stats: dict[str, Any] = {}

    def check(self, condition: bool, message: str) -> None:
        if condition:
            return
        self.error_count += 1
        if len(self.errors) < 100:
            self.errors.append(message)


def parse_utc(value: str) -> dt.datetime:
    parsed = dt.datetime.fromisoformat(value.replace("Z", "+00:00"))
    if parsed.tzinfo is None:
        parsed = parsed.replace(tzinfo=dt.timezone.utc)
    return parsed.astimezone(dt.timezone.utc)


def iso_ms(value: int) -> str:
    return dt.datetime.fromtimestamp(value / 1000, tz=dt.timezone.utc).isoformat().replace("+00:00", "Z")


def iso_us(value: int) -> str:
    return dt.datetime.fromtimestamp(value / 1_000_000, tz=dt.timezone.utc).isoformat().replace("+00:00", "Z")


def close(a: float, b: float, rel: float = 1e-9, absolute: float = 1e-9) -> bool:
    return math.isclose(a, b, rel_tol=rel, abs_tol=absolute)


def as_float(row: dict[str, str], key: str) -> float | None:
    value = row.get(key, "")
    return None if value == "" else float(value)


def as_int(row: dict[str, str], key: str) -> int | None:
    value = row.get(key, "")
    return None if value == "" else int(value)


def load_candles(
    validator: Validator,
    path: Path,
    coin: str,
    interval: str,
    step_ms: int,
) -> dict[int, dict[str, Any]]:
    rows = json.loads(path.read_text())
    validator.check(isinstance(rows, list), f"{path}: root is not a list")
    by_time: dict[int, dict[str, Any]] = {}
    previous = -1
    for index, row in enumerate(rows):
        try:
            ts = int(row["t"])
            end_ts = int(row["T"])
            o, h, low, c = (float(row[key]) for key in ("o", "h", "l", "c"))
            volume = float(row["v"])
            count = int(row["n"])
        except (KeyError, TypeError, ValueError) as exc:
            validator.check(False, f"{path}: malformed candle {index}: {exc}")
            continue
        validator.check(ts > previous, f"{path}: timestamps not strictly increasing at {index}")
        validator.check(ts not in by_time, f"{path}: duplicate candle timestamp {ts}")
        validator.check(ts % step_ms == 0, f"{path}: unaligned {interval} timestamp {ts}")
        validator.check(end_ts == ts + step_ms - 1, f"{path}: incorrect candle end at {ts}")
        validator.check(row.get("s") == coin, f"{path}: coin mismatch at {ts}: {row.get('s')}")
        validator.check(row.get("i") == interval, f"{path}: interval mismatch at {ts}: {row.get('i')}")
        validator.check(low <= min(o, c) <= max(o, c) <= h, f"{path}: invalid OHLC at {ts}")
        validator.check(o > 0 and h > 0 and low > 0 and c > 0, f"{path}: non-positive price at {ts}")
        validator.check(volume >= 0 and count >= 0, f"{path}: negative volume/count at {ts}")
        by_time[ts] = row
        previous = ts
    validator.stats[f"{coin}_{interval}_candles"] = len(by_time)
    return by_time


def validate_candle_aggregation(
    validator: Validator,
    coin: str,
    one_minute: dict[int, dict[str, Any]],
    five_minute: dict[int, dict[str, Any]],
) -> None:
    checked = 0
    max_volume_error = 0.0
    for ts, five in five_minute.items():
        minute_rows = [one_minute.get(ts + offset * MINUTE_MS) for offset in range(5)]
        if any(row is None for row in minute_rows):
            continue
        rows = [row for row in minute_rows if row is not None]
        checked += 1
        validator.check(close(float(five["o"]), float(rows[0]["o"])), f"{coin}: 1m→5m open mismatch at {ts}")
        validator.check(close(float(five["c"]), float(rows[-1]["c"])), f"{coin}: 1m→5m close mismatch at {ts}")
        validator.check(close(float(five["h"]), max(float(row["h"]) for row in rows)), f"{coin}: 1m→5m high mismatch at {ts}")
        validator.check(close(float(five["l"]), min(float(row["l"]) for row in rows)), f"{coin}: 1m→5m low mismatch at {ts}")
        volume_error = abs(float(five["v"]) - sum(float(row["v"]) for row in rows))
        max_volume_error = max(max_volume_error, volume_error)
        validator.check(volume_error <= 1e-6, f"{coin}: 1m→5m volume mismatch at {ts}: {volume_error}")
        validator.check(int(five["n"]) == sum(int(row["n"]) for row in rows), f"{coin}: 1m→5m trade-count mismatch at {ts}")
    validator.check(checked > 0, f"{coin}: no complete 1m/5m overlap groups")
    validator.stats[f"{coin}_1m_5m_groups_checked"] = checked
    validator.stats[f"{coin}_1m_5m_max_volume_error"] = max_volume_error


def load_binance_candles(
    validator: Validator,
    path: Path,
    first_minute_ms: int,
    last_minute_ms: int,
) -> dict[int, list[Any]]:
    rows = json.loads(path.read_text())
    validator.check(isinstance(rows, list), f"{path}: root is not a list")
    expected = list(range(first_minute_ms, last_minute_ms + MINUTE_MS, MINUTE_MS))
    by_time: dict[int, list[Any]] = {}
    for index, (row, expected_ts) in enumerate(zip(rows, expected)):
        validator.check(isinstance(row, list) and len(row) == 12, f"{path}: malformed row {index}")
        if not isinstance(row, list) or len(row) != 12:
            continue
        ts = int(row[0])
        o, h, low, c = (float(row[position]) for position in (1, 2, 3, 4))
        validator.check(ts == expected_ts, f"{path}: timestamp mismatch at row {index}")
        validator.check(ts not in by_time, f"{path}: duplicate timestamp {ts}")
        validator.check(int(row[6]) == ts + MINUTE_MS - 1, f"{path}: close timestamp mismatch at {ts}")
        validator.check(low <= min(o, c) <= max(o, c) <= h, f"{path}: OHLC mismatch at {ts}")
        validator.check(o > 0 and h > 0 and low > 0 and c > 0, f"{path}: non-positive price at {ts}")
        validator.check(float(row[5]) >= 0 and float(row[7]) >= 0 and int(row[8]) >= 0, f"{path}: negative activity at {ts}")
        by_time[ts] = row
    validator.check(len(rows) == len(expected), f"{path}: row count {len(rows)} != {len(expected)}")
    validator.stats["binance_ZECUSDT_1m_candles"] = len(by_time)
    return by_time


def validate_binance_augmented_panel(
    validator: Validator,
    original_path: Path,
    augmented_path: Path,
    candles: dict[int, list[Any]],
) -> None:
    with gzip.open(original_path, "rt", newline="", encoding="utf-8") as original_handle:
        original_reader = csv.DictReader(original_handle)
        original_rows = list(original_reader)
        original_fields = original_reader.fieldnames or []
    with gzip.open(augmented_path, "rt", newline="", encoding="utf-8") as augmented_handle:
        augmented_reader = csv.DictReader(augmented_handle)
        augmented_rows = list(augmented_reader)
        augmented_fields = augmented_reader.fieldnames or []
    added = [
        "binance_zec_open", "binance_zec_high", "binance_zec_low", "binance_zec_close",
        "binance_zec_volume", "binance_zec_quote_volume", "binance_zec_trade_count",
        "binance_zec_taker_buy_base", "binance_zec_taker_buy_quote",
    ]
    validator.check(augmented_fields == original_fields + added, "augmented panel schema mismatch")
    validator.check(len(augmented_rows) == len(original_rows), "augmented/original panel row counts differ")
    for index, (original, augmented) in enumerate(zip(original_rows, augmented_rows)):
        minute_ms = int(original["minute_ts_ms"])
        validator.check(all(augmented[name] == original[name] for name in original_fields), f"augmented panel changed source columns at row {index}")
        candle = candles.get(minute_ms)
        validator.check(candle is not None, f"augmented panel missing Binance candle at {minute_ms}")
        if candle is None:
            continue
        mapping = {
            "binance_zec_open": candle[1], "binance_zec_high": candle[2],
            "binance_zec_low": candle[3], "binance_zec_close": candle[4],
            "binance_zec_volume": candle[5], "binance_zec_quote_volume": candle[7],
            "binance_zec_trade_count": candle[8], "binance_zec_taker_buy_base": candle[9],
            "binance_zec_taker_buy_quote": candle[10],
        }
        for name, expected in mapping.items():
            if name == "binance_zec_trade_count":
                validator.check(int(augmented[name]) == int(expected), f"augmented {name} mismatch at {minute_ms}")
            else:
                validator.check(close(float(augmented[name]), float(expected)), f"augmented {name} mismatch at {minute_ms}")
    validator.stats["binance_augmented_panel_rows"] = len(augmented_rows)


def validate_volatility_windows(
    validator: Validator,
    path: Path,
    candles: dict[int, list[Any]],
) -> None:
    payload = json.loads(path.read_text())
    windows = payload.get("windows") or []
    validator.check(len(windows) == 4, f"volatility window count {len(windows)} != 4")
    bounds: list[tuple[int, int]] = []
    for expected_rank, window in enumerate(windows, 1):
        points = window.get("points") or []
        validator.check(window.get("rank") == expected_rank, f"volatility rank mismatch at {expected_rank}")
        validator.check(len(points) == 241, f"window {expected_rank}: point count {len(points)} != 241")
        if not points:
            continue
        validator.check(window["start"] == iso_ms(int(points[0][0])), f"window {expected_rank}: start label mismatch")
        validator.check(window["end"] == iso_ms(int(points[-1][0])), f"window {expected_rank}: end label mismatch")
        bounds.append((int(points[0][0]), int(points[-1][0])))
        bases = [points[0][column] for column in range(5, 9)]
        for index, point in enumerate(points):
            ts = int(point[0])
            validator.check(ts == int(points[0][0]) + index * MINUTE_MS, f"window {expected_rank}: minute gap at row {index}")
            candle = candles.get(ts)
            validator.check(candle is not None and close(float(point[7]), float(candle[1])), f"window {expected_rank}: Binance raw mismatch at {ts}")
            for indexed_column, raw_column, base in zip(range(1, 5), range(5, 9), bases):
                if point[raw_column] is None or base is None:
                    validator.check(point[indexed_column] is None, f"window {expected_rank}: expected null index at {ts}")
                else:
                    validator.check(close(float(point[indexed_column]), float(point[raw_column]) / float(base) * 100), f"window {expected_rank}: indexed value mismatch at {ts}")
    for index, left in enumerate(bounds):
        for right in bounds[index + 1:]:
            validator.check(left[1] < right[0] or right[1] < left[0], f"volatility windows overlap: {left} and {right}")
    validator.stats["volatility_windows"] = len(windows)


def load_source_trades(
    validator: Validator,
    pattern: str,
    start_us: int,
    end_us: int,
) -> dict[tuple[int, str], dict[str, Any]]:
    paths = sorted(glob.glob(pattern))
    validator.check(bool(paths), f"no source files match {pattern}")
    trades: dict[tuple[int, str], dict[str, Any]] = {}
    seen_ids: set[str] = set()
    side_counts: Counter[str] = Counter()
    prior_ts_us: int | None = None
    for path in paths:
        with gzip.open(path, "rt", newline="", encoding="utf-8") as handle:
            reader = csv.DictReader(handle)
            validator.check(
                reader.fieldnames == ["exchange", "symbol", "timestamp", "local_timestamp", "id", "side", "price", "amount"],
                f"{path}: unexpected header {reader.fieldnames}",
            )
            for row in reader:
                ts_us = int(row["timestamp"])
                if not (start_us <= ts_us < end_us):
                    continue
                key = (ts_us, row["id"])
                price = float(row["price"])
                amount = float(row["amount"])
                validator.check(key not in trades, f"duplicate source trade key {key}")
                validator.check(row["id"] not in seen_ids, f"duplicate source trade id {row['id']}")
                validator.check(row["exchange"] == "birdeye-solana", f"source exchange mismatch at {key}")
                validator.check(row["symbol"] == "ZCATUSD", f"source symbol mismatch at {key}")
                validator.check(row["local_timestamp"] == row["timestamp"], f"source clocks differ at {key}")
                validator.check(row["side"] in ("buy", "sell"), f"invalid source side at {key}")
                validator.check(price > 0 and amount > 0, f"non-positive source value at {key}")
                # Birdeye timestamps are only precise to one second. Multiple
                # trades in the same second have no meaningful ID ordering, so
                # require monotonic timestamps without imposing a false
                # lexicographic order on unrelated trade IDs.
                validator.check(prior_ts_us is None or ts_us >= prior_ts_us, f"source trades not ordered at {key}")
                trades[key] = {"side": row["side"], "price": price, "amount": amount}
                seen_ids.add(row["id"])
                side_counts[row["side"]] += 1
                prior_ts_us = ts_us
    validator.stats["source_trade_rows"] = len(trades)
    validator.stats["source_buy_rows"] = side_counts["buy"]
    validator.stats["source_sell_rows"] = side_counts["sell"]
    validator.stats["source_amount_sum"] = sum(row["amount"] for row in trades.values())
    validator.stats["source_notional_sum"] = sum(row["price"] * row["amount"] for row in trades.values())
    return trades


def expected_candle(
    minute_ms: int,
    one_minute: dict[int, dict[str, Any]],
    five_minute: dict[int, dict[str, Any]],
) -> tuple[dict[str, Any] | None, str | None, int | None]:
    if minute_ms in one_minute:
        return one_minute[minute_ms], "1m", 0
    bucket = (minute_ms // (5 * MINUTE_MS)) * (5 * MINUTE_MS)
    if bucket in five_minute:
        return five_minute[bucket], "5m", minute_ms - bucket
    return None, None, None


def validate_joined_trades(
    validator: Validator,
    path: Path,
    source: dict[tuple[int, str], dict[str, Any]],
    zec_1m: dict[int, dict[str, Any]],
    zec_5m: dict[int, dict[str, Any]],
    eth_1m: dict[int, dict[str, Any]],
    eth_5m: dict[int, dict[str, Any]],
) -> None:
    seen: set[tuple[int, str]] = set()
    source_counts: Counter[str] = Counter()
    previous_ts = -1
    with gzip.open(path, "rt", newline="", encoding="utf-8") as handle:
        reader = csv.DictReader(handle)
        validator.stats["trade_join_columns"] = len(reader.fieldnames or [])
        for row in reader:
            ts_us = int(row["trade_ts_us"])
            key = (ts_us, row["trade_id"])
            minute_ms = (ts_us // 1000 // MINUTE_MS) * MINUTE_MS
            validator.check(ts_us >= previous_ts, f"joined trades not ordered at {key}")
            validator.check(key in source, f"joined trade absent from source: {key}")
            validator.check(key not in seen, f"duplicate joined trade: {key}")
            validator.check(row["trade_ts_utc"] == iso_us(ts_us), f"joined UTC mismatch at {key}")
            validator.check(int(row["minute_ts_ms"]) == minute_ms, f"joined minute mismatch at {key}")
            validator.check(row["minute_utc"] == iso_ms(minute_ms), f"joined minute UTC mismatch at {key}")
            if key in source:
                raw = source[key]
                validator.check(row["side"] == raw["side"], f"joined side mismatch at {key}")
                validator.check(close(float(row["zcat_price_usd"]), raw["price"]), f"joined ZCAT price mismatch at {key}")
                validator.check(close(float(row["zcat_amount"]), raw["amount"]), f"joined ZCAT amount mismatch at {key}")
                validator.check(close(float(row["zcat_notional_usd"]), raw["price"] * raw["amount"]), f"joined notional mismatch at {key}")

            for prefix, one, five in (("zec", zec_1m, zec_5m), ("eth", eth_1m, eth_5m)):
                candle, interval, lag = expected_candle(minute_ms, one, five)
                validator.check(candle is not None, f"joined {prefix.upper()} candle missing at {key}")
                if candle is None:
                    continue
                validator.check(row[f"{prefix}_source_interval"] == interval, f"joined {prefix} interval mismatch at {key}")
                validator.check(int(row[f"{prefix}_candle_ts_ms"]) == int(candle["t"]), f"joined {prefix} candle timestamp mismatch at {key}")
                validator.check(int(row[f"{prefix}_candle_lag_ms"]) == lag, f"joined {prefix} lag mismatch at {key}")
                validator.check(close(float(row[f"{prefix}_hl_match_price"]), float(candle["o"])), f"joined {prefix} match price mismatch at {key}")
                for output_name, candle_name in (("open", "o"), ("high", "h"), ("low", "l"), ("close", "c"), ("volume", "v")):
                    validator.check(close(float(row[f"{prefix}_{output_name}"]), float(candle[candle_name])), f"joined {prefix} {output_name} mismatch at {key}")
                validator.check(int(row[f"{prefix}_trade_count"]) == int(candle["n"]), f"joined {prefix} trade count mismatch at {key}")
                source_counts[f"{prefix}_{interval}"] += 1

            zcat_price = float(row["zcat_price_usd"])
            validator.check(close(float(row["zcat_price_zec"]), zcat_price / float(row["zec_hl_match_price"])), f"joined ZCAT/ZEC ratio mismatch at {key}")
            validator.check(close(float(row["zcat_price_eth"]), zcat_price / float(row["eth_hl_match_price"])), f"joined ZCAT/ETH ratio mismatch at {key}")
            expected_method = f"zec:{row['zec_source_interval']}_open|eth:{row['eth_source_interval']}_open"
            validator.check(row["hl_match_method"] == expected_method, f"joined match method mismatch at {key}")
            seen.add(key)
            previous_ts = ts_us
    validator.check(seen == set(source), f"joined/source key sets differ: joined={len(seen)} source={len(source)}")
    validator.stats["trade_join_rows"] = len(seen)
    validator.stats["trade_join_source_counts"] = dict(sorted(source_counts.items()))


def validate_panel(
    validator: Validator,
    path: Path,
    source: dict[tuple[int, str], dict[str, Any]],
    start_ms: int,
    end_ms: int,
    zec_1m: dict[int, dict[str, Any]],
    zec_5m: dict[int, dict[str, Any]],
    eth_1m: dict[int, dict[str, Any]],
    eth_5m: dict[int, dict[str, Any]],
) -> None:
    buckets: dict[int, list[tuple[tuple[int, str], dict[str, Any]]]] = defaultdict(list)
    for key, trade in source.items():
        minute_ms = (key[0] // 1000 // MINUTE_MS) * MINUTE_MS
        buckets[minute_ms].append((key, trade))
    for trades in buckets.values():
        trades.sort(key=lambda item: item[0])

    first_minute = (start_ms // MINUTE_MS) * MINUTE_MS
    last_minute = ((end_ms - 1) // MINUTE_MS) * MINUTE_MS
    expected_minutes = list(range(first_minute, last_minute + 1, MINUTE_MS))
    zcat_ffill: float | None = None
    total_trades = 0
    total_amount = 0.0
    total_notional = 0.0
    source_counts: Counter[str] = Counter()
    with gzip.open(path, "rt", newline="", encoding="utf-8") as handle:
        reader = csv.DictReader(handle)
        rows = list(reader)
    validator.stats["minute_panel_columns"] = len(reader.fieldnames or [])
    validator.check(len(rows) == len(expected_minutes), f"panel row count mismatch: {len(rows)} != {len(expected_minutes)}")
    for index, (row, minute_ms) in enumerate(zip(rows, expected_minutes)):
        validator.check(int(row["minute_ts_ms"]) == minute_ms, f"panel minute mismatch at row {index}")
        validator.check(row["minute_utc"] == iso_ms(minute_ms), f"panel UTC mismatch at row {index}")
        minute_trades = buckets.get(minute_ms, [])
        prices = [trade["price"] for _, trade in minute_trades]
        amount = sum(trade["amount"] for _, trade in minute_trades)
        notional = sum(trade["price"] * trade["amount"] for _, trade in minute_trades)
        if prices:
            zcat_ffill = prices[-1]
            expected_values = {
                "zcat_open_usd": prices[0], "zcat_high_usd": max(prices),
                "zcat_low_usd": min(prices), "zcat_close_usd": prices[-1],
            }
            for name, expected in expected_values.items():
                validator.check(as_float(row, name) is not None and close(float(row[name]), expected), f"panel {name} mismatch at {minute_ms}")
        else:
            for name in ("zcat_open_usd", "zcat_high_usd", "zcat_low_usd", "zcat_close_usd"):
                validator.check(row[name] == "", f"panel {name} should be blank at {minute_ms}")
        actual_ffill = as_float(row, "zcat_close_ffill_usd")
        validator.check(
            (zcat_ffill is None and actual_ffill is None) or (zcat_ffill is not None and actual_ffill is not None and close(actual_ffill, zcat_ffill)),
            f"panel ZCAT ffill mismatch at {minute_ms}",
        )
        validator.check(close(float(row["zcat_amount"]), amount), f"panel ZCAT amount mismatch at {minute_ms}")
        validator.check(close(float(row["zcat_notional_usd"]), notional), f"panel ZCAT notional mismatch at {minute_ms}")
        validator.check(int(row["zcat_trade_count"]) == len(minute_trades), f"panel ZCAT count mismatch at {minute_ms}")
        validator.check(int(row["zcat_buy_count"]) == sum(trade["side"] == "buy" for _, trade in minute_trades), f"panel buy count mismatch at {minute_ms}")
        validator.check(int(row["zcat_sell_count"]) == sum(trade["side"] == "sell" for _, trade in minute_trades), f"panel sell count mismatch at {minute_ms}")

        for prefix, one, five in (("zec", zec_1m, zec_5m), ("eth", eth_1m, eth_5m)):
            candle, interval, lag = expected_candle(minute_ms, one, five)
            validator.check(candle is not None, f"panel {prefix.upper()} candle missing at {minute_ms}")
            if candle is None:
                continue
            validator.check(row[f"{prefix}_source_interval"] == interval, f"panel {prefix} interval mismatch at {minute_ms}")
            validator.check(int(row[f"{prefix}_candle_ts_ms"]) == int(candle["t"]), f"panel {prefix} candle timestamp mismatch at {minute_ms}")
            validator.check(int(row[f"{prefix}_candle_lag_ms"]) == lag, f"panel {prefix} lag mismatch at {minute_ms}")
            validator.check(close(float(row[f"{prefix}_match_price"]), float(candle["o"])), f"panel {prefix} match price mismatch at {minute_ms}")
            for output_name, candle_name in (("open", "o"), ("high", "h"), ("low", "l"), ("close", "c"), ("volume", "v")):
                validator.check(close(float(row[f"{prefix}_{output_name}"]), float(candle[candle_name])), f"panel {prefix} {output_name} mismatch at {minute_ms}")
            validator.check(int(row[f"{prefix}_trade_count"]) == int(candle["n"]), f"panel {prefix} trade count mismatch at {minute_ms}")
            source_counts[f"{prefix}_{interval}"] += 1

        if zcat_ffill is None:
            validator.check(row["zcat_ffill_price_zec"] == "" and row["zcat_ffill_price_eth"] == "", f"panel ratios should be blank at {minute_ms}")
        else:
            validator.check(close(float(row["zcat_ffill_price_zec"]), zcat_ffill / float(row["zec_match_price"])), f"panel ZCAT/ZEC ratio mismatch at {minute_ms}")
            validator.check(close(float(row["zcat_ffill_price_eth"]), zcat_ffill / float(row["eth_match_price"])), f"panel ZCAT/ETH ratio mismatch at {minute_ms}")
        total_trades += len(minute_trades)
        total_amount += amount
        total_notional += notional

    validator.check(total_trades == len(source), f"panel trade total mismatch: {total_trades} != {len(source)}")
    validator.check(close(total_amount, validator.stats["source_amount_sum"], rel=1e-10, absolute=1e-6), "panel/source amount totals differ")
    validator.check(close(total_notional, validator.stats["source_notional_sum"], rel=1e-10, absolute=1e-6), "panel/source notional totals differ")
    validator.stats["minute_panel_rows"] = len(rows)
    validator.stats["minute_panel_active_zcat_minutes"] = len(buckets)
    validator.stats["minute_panel_source_counts"] = dict(sorted(source_counts.items()))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", required=True)
    parser.add_argument("--source-glob", default="data/raw/birdeye-solana_trades_*_ZCATUSD.csv.gz")
    parser.add_argument("--report", required=True)
    args = parser.parse_args()

    bundle = Path(args.bundle)
    metadata = json.loads((bundle / "metadata.json").read_text())
    start = parse_utc(metadata["range"]["start_inclusive"])
    end = parse_utc(metadata["range"]["end_exclusive"])
    start_ms = int(start.timestamp() * 1000)
    end_ms = int(end.timestamp() * 1000)
    validator = Validator()

    zec_1m = load_candles(validator, bundle / "hl_ZEC_1m.json", "ZEC", "1m", MINUTE_MS)
    zec_5m = load_candles(validator, bundle / "hl_ZEC_5m.json", "ZEC", "5m", 5 * MINUTE_MS)
    eth_1m = load_candles(validator, bundle / "hl_ETH_1m.json", "ETH", "1m", MINUTE_MS)
    eth_5m = load_candles(validator, bundle / "hl_ETH_5m.json", "ETH", "5m", 5 * MINUTE_MS)
    validate_candle_aggregation(validator, "ZEC", zec_1m, zec_5m)
    validate_candle_aggregation(validator, "ETH", eth_1m, eth_5m)

    source = load_source_trades(validator, args.source_glob, start_ms * 1000, end_ms * 1000)
    validate_joined_trades(
        validator, bundle / "zcat_trades_with_hl_zec_eth.csv.gz", source,
        zec_1m, zec_5m, eth_1m, eth_5m,
    )
    validate_panel(
        validator, bundle / "zcat_zec_eth_1m.csv.gz", source, start_ms, end_ms,
        zec_1m, zec_5m, eth_1m, eth_5m,
    )

    binance_path = bundle / "binance_ZECUSDT_1m.json"
    if binance_path.exists():
        first_minute_ms = (start_ms // MINUTE_MS) * MINUTE_MS
        last_minute_ms = ((end_ms - 1) // MINUTE_MS) * MINUTE_MS
        binance = load_binance_candles(
            validator, binance_path, first_minute_ms, last_minute_ms,
        )
        validate_binance_augmented_panel(
            validator,
            bundle / "zcat_zec_eth_1m.csv.gz",
            bundle / "zcat_zec_hl_binance_eth_1m.csv.gz",
            binance,
        )
        validate_volatility_windows(
            validator, bundle / "volatility_windows.json", binance,
        )
        binance_report = json.loads((bundle / "binance_validation.json").read_text())
        validator.check(binance_report.get("status") == "pass", "Binance source report did not pass")
        validator.check(binance_report.get("fetches_match_exactly") is True, "Binance independent fetches differ")
        validator.check(binance_report.get("missing_joined_minutes") == 0, "Binance source report has missing minutes")

    validator.check(metadata["zcat"]["trade_rows"] == len(source), "metadata source trade count mismatch")
    validator.check(metadata["validation"]["trade_aligned"]["rows"] == len(source), "metadata joined trade count mismatch")
    validator.check(metadata["validation"]["trade_aligned"]["missing_zec"] == 0, "metadata reports missing ZEC")
    validator.check(metadata["validation"]["trade_aligned"]["missing_eth"] == 0, "metadata reports missing ETH")

    report = {
        "validated_at": dt.datetime.now(tz=dt.timezone.utc).isoformat().replace("+00:00", "Z"),
        "status": "pass" if validator.error_count == 0 else "fail",
        "checks": {
            "error_count": validator.error_count,
            "sample_errors": validator.errors,
        },
        "stats": validator.stats,
    }
    report_path = Path(args.report)
    report_path.parent.mkdir(parents=True, exist_ok=True)
    report_path.write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    return 0 if validator.error_count == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
