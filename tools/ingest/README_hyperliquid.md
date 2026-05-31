# Hyperliquid S3 → Tardis CSV ingest

HL publishes data across **two** public S3 buckets (both `ap-northeast-1`,
both requester-pays):

| Bucket | What's in it |
|---|---|
| `s3://hyperliquid-archive` | L2 book snapshots/diffs at `market_data/YYYYMMDD/H/l2Book/COIN.lz4`. No trades, no fills, no addresses. |
| `s3://hl-mainnet-node-data` | `node_fills_by_block/hourly/YYYYMMDD/H.lz4` — every fill (with addresses), every coin including HIP-3 dexs (vntl, xyz, flx, …). Also `replica_cmds`, `explorer_blocks`, `misc_events_by_block`. |

`fetch_hyperliquid.py` consumes the **first** bucket (L2 book → Tardis L2 CSV).
For trades/fills, use [`harvest_vntl.py`](harvest_vntl.py) — it streams the
second bucket and writes Tardis-format trades CSV.gz plus an address pool.

Both flows emit into `data/raw/` so `gb_ingest` consumes them like any other
Tardis day.

## Output layout

Drops into `data/raw/` alongside any existing Tardis files:

    hyperliquid_trades_2025-05-15_BTCUSDT.csv.gz
    hyperliquid_incremental_book_L2_2025-05-15_BTCUSDT.csv.gz

CSV columns match `tools/ingest/tardis_csv.hpp` byte-for-byte:

    trades: exchange,symbol,timestamp,local_timestamp,id,side,price,amount
    L2:     exchange,symbol,timestamp,local_timestamp,is_snapshot,side,price,amount

`exchange` is the literal string `hyperliquid`, `symbol` is `COIN + suffix`
(default suffix `USDT`, so `BTC → BTCUSDT`).

## Prereqs

    pip install boto3 lz4

AWS creds on the standard chain. On the EC2 box just attach an IAM role with
`s3:GetObject` + `s3:ListBucket` on `arn:aws:s3:::hyperliquid-archive/*`;
locally use `~/.aws/credentials`. **Requester-pays — set a billing alarm.**

## Usage

The repository-canonical entrypoint is `scripts/download_hyperliquid.sh`,
matching the existing `scripts/download_tardis.sh` interface:

    # default: BTC, trades + l4Book, today
    scripts/download_hyperliquid.sh 2025-05-15 2025-05-20

    # multi-coin via env
    COINS="BTC ETH SOL" scripts/download_hyperliquid.sh 2025-05-15 2025-05-20

The wrapper just calls the Python tool. For finer control invoke it directly:

    .venv/bin/python tools/ingest/fetch_hyperliquid.py prepare \
        --coins BTC ETH SOL \
        --start 2025-05-15 --end 2025-05-20 \
        --kinds trades l4Book \
        --parallel 16

Subcommands:

| cmd       | purpose                                                     |
|-----------|-------------------------------------------------------------|
| `peek`    | download one hour, print first N raw JSON lines             |
| `fetch`   | download all hourly lz4s into `data/raw/hl_cache/...`       |
| `convert` | cached lz4s → Tardis CSV.gz in `data/raw/`                  |
| `prepare` | `fetch` + `convert` (what the shell wrapper calls)          |

After running, hand off to `gb_ingest` like any other Tardis day:

    ./build/default/gb_ingest \
        --input  data/raw/hyperliquid_trades_2025-05-15_BTCUSDT.csv.gz \
        --output data/canonical/BTCUSDT/2025-05-15_hl_trades.gbn \
        --kind   trade \
        --market "hyperliquid:BTCUSDT" \
        --tick-num 1 --tick-den 10 --lot-num 1 --lot-den 100000

## IMPORTANT — first-time decoder verification

The two functions `decode_hl_trade()` and `decode_hl_book()` in
`fetch_hyperliquid.py` are written against HL's *documented* JSON schema. If
the actual archive format differs in a field name or nesting, **those two
functions are the only place to edit**.

Before trusting a long backfill, run:

    .venv/bin/python tools/ingest/fetch_hyperliquid.py peek \
        --coin BTC --date 2025-05-15 --hour 0 --kind l4Book -n 3
    .venv/bin/python tools/ingest/fetch_hyperliquid.py peek \
        --coin BTC --date 2025-05-15 --hour 0 --kind trades -n 3

Compare what gets printed against the expected fields documented in
`fetch_hyperliquid.py` (search for `Assumptions`). Adjust the decoder if needed.
Output is byte-stable across versions of `boto3`/`lz4`.

## Two-clock invariant (CLAUDE.md §4)

HL's public archive carries only one timestamp per record. We set
`recv_ts := exchange_ts`, so jitter / adverse-selection analysis on
HL-sourced sim is degenerate. This is logged in the manifest of any run
that uses HL-sourced canonical data. Live HL recording via the gateway
DOES produce a real `recv_ts` distinct from `exchange_ts` — that path is
unaffected.

## Cost notes

Requester-pays bills you for GETs + cross-region egress. One coin × one day
of `l4Book` is roughly 100–300 MB compressed. A 30-coin × 30-day backfill is
on the order of a few $ all-in. Set an AWS Budgets alarm at e.g. $20/mo
before kicking off long runs.
