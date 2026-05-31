---
name: fetch-hyperliquid
description: Download Hyperliquid market data from the public S3 archive and stage it as Tardis-format CSV.gz for the greenbank2 backtester. Triggers when the user asks to pull / fetch / get / download Hyperliquid (or HL) data for one or more coins and a date range, or says things like "prepare HL data for sim" or "stage hyperliquid BTC for backtest".
---

# fetch-hyperliquid

You are pulling data from `s3://hyperliquid-archive` (requester-pays,
`ap-northeast-1`) and dropping Tardis-format CSV.gz into `data/raw/` so that
`gb_ingest` can consume it like any other Tardis day. The heavy lifting lives
in [tools/ingest/fetch_hyperliquid.py](../../tools/ingest/fetch_hyperliquid.py);
this skill just drives it.

## Parse the user's request

Extract these from the prompt:

- **coins**: one or more HL tickers (e.g. `BTC`, `ETH`, `SOL`, `WIF`). Space-separated. If none given, ask.
- **start_date**, **end_date**: `YYYY-MM-DD` (inclusive both ends). If only one date, treat it as a single-day range. If none given, ask — don't default to today silently.
- **kinds** (optional): `trades`, `l4Book`, or both (default: both).
- **symbol_suffix** (optional): default `USDT` (so HL `BTC` → canonical `BTCUSDT`).

Reasonable inference is fine ("BTC and ETH for last week" → coins `BTC ETH`, dates derived from today). State the parsed values in one line before running so the user can correct.

## Decide whether to peek first

Run a **peek** before a long backfill if any of these are true:

- The user hasn't pulled HL data on this machine before (no `data/raw/hl_cache/` directory yet — check with `ls data/raw/hl_cache 2>/dev/null`).
- The user explicitly says "peek" / "first try one hour" / "test".

Peek command (one coin, one hour):

```bash
.venv/bin/python tools/ingest/fetch_hyperliquid.py peek \
    --coin <COIN> --date <YYYY-MM-DD> --hour 0 --kind l4Book -n 3
```

Show the first few JSON lines back to the user and ask them to confirm the schema matches what `decode_hl_trade()` / `decode_hl_book()` in [fetch_hyperliquid.py](../../tools/ingest/fetch_hyperliquid.py) expect (`time`, `levels`, `px`, `sz`, `side`, `tid`). If anything looks off, **stop and report** — those two functions are the single point of edit and a long backfill against a broken decoder wastes S3 egress (which the user pays for).

## Run the prepare step

Once the schema is confirmed (or the user has run this before), use the wrapper:

```bash
COINS="<coin list>" KINDS="<kinds>" SYMBOL_SUFFIX="<suffix>" \
    scripts/download_hyperliquid.sh <start_date> <end_date>
```

If the user wants finer control (custom parallelism, force re-download, custom cache path), call the Python tool directly instead:

```bash
.venv/bin/python tools/ingest/fetch_hyperliquid.py prepare \
    --coins <coins> \
    --start <start_date> --end <end_date> \
    --kinds <kinds> \
    --symbol-suffix <suffix> \
    --parallel 16
```

The tool is idempotent — cached lz4 hours are skipped. Safe to re-run.

## Report results

After the run finishes, summarise:

- One line per coin: how many trade rows, how many book rows, output file paths.
- Flag any day with zero rows (likely the coin wasn't listed yet).
- Remind the user the files are in `data/raw/hyperliquid_*` and the next step is `gb_ingest` (or a sim config that points at `tardis_exchange: hyperliquid`).

## Things to NOT do

- **Do not bulk-sync `data/` between laptop and EC2.** This skill is meant to run on whichever machine will actually use the data (usually the EC2 box, per CLAUDE.md cloud workflow). If you're running it on the laptop and the user expects data on EC2, stop and tell them.
- **Do not skip the peek on first use** — wrong decoder + 30-day backfill = wasted egress dollars.
- **Do not invent a default date range.** Always ask if missing.
- **Do not commit the cached lz4 files.** `data/` is already in `.gitignore`; do not add anything under `data/raw/hl_cache/` to git.

## Two-clock note

HL's public archive carries only one timestamp per record, so the staged CSVs use `recv_ts := exchange_ts`. Adverse-selection / jitter analysis is degenerate on HL-sourced sim. If the user's run depends on that signal, warn them. (Live HL gateway recording is unaffected — that path produces a real distinct `recv_ts`.)

## Cost warning

Requester-pays bucket. One coin × one day ≈ 100–300 MB compressed. A 30-coin × 30-day backfill is small-single-digit dollars; bigger runs grow linearly. If the user requests a backfill larger than ~50 coin-months, surface the rough cost estimate before running.
