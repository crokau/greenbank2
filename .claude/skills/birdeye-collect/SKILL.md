---
name: birdeye-collect
description: Collect historical Solana (or other Birdeye chain) DEX trades for a token and stage them as Tardis-format CSV.gz + canonical .gbn for the greenbank2 backtester. Triggers when the user asks to pull / fetch / get / download / backfill Birdeye data, add a Solana token to the dataset, or stage SPL/EVM token data for sim.
---

# birdeye-collect

You are pulling per-token DEX trades from Birdeye's `/defi/v3/token/txs` and
dropping Tardis-format CSV.gz into `data/raw/` so that `gb_ingest` can consume
it like any other Tardis day. The heavy lifting lives in
[tools/birdeye/collect.py](../../tools/birdeye/collect.py); this skill just
drives it.

Output layout mirrors the other venues:
- `data/raw/birdeye-<chain>_trades_<DATE>_<SYMBOL>USD.csv.gz`
- `data/canonical/<SYMBOL>USD/<DATE>_trades.gbn`

## Parse the user's request

Extract from the prompt:

- **token(s)**: either one `(address, symbol)` pair, or a list. Solana
  addresses are base58 (44 chars), EVM are `0x` hex. If only a symbol is
  given, ask for the contract address — there are many "BONK"s.
- **chain**: default `solana`. Birdeye supports solana, ethereum, base, bsc,
  arbitrum, polygon, avalanche, optimism, hyperevm, sui, aptos, monad,
  zksync, mantle, megaeth, fogo.
- **range**: `--since YYYY-MM-DD` if user gave a floor; otherwise rely on
  auto-stop after `--max-empty-windows` consecutive empty windows
  (default 8 × 6h = 48h of no activity → token genesis).
- **api key**: `$BIRDEYE_API_KEY` env var. If unset, ask.

State the parsed values in one line before running so the user can correct.

## Decide whether to probe first

Probe before a long backfill if any of these are true:

- The user hasn't pulled Birdeye data on this machine before
  (`ls data/canonical 2>/dev/null | grep -q USD$` returns nothing for any
  Birdeye-style symbol).
- The user explicitly says "probe" / "small window first" / "test".

Probe command (1 hour, recent):

```bash
BIRDEYE_API_KEY=$BIRDEYE_API_KEY python3 tools/birdeye/collect.py \
    --address <ADDR> --symbol <TICKER> --chain <CHAIN> \
    --out-dir /tmp/birdeye_probe \
    --until now --since $(($(date -u +%s) - 3600)) \
    --rps 1.0 --window-hours 1 --max-empty-windows 1
```

Inspect the emitted CSV with `gunzip -c /tmp/birdeye_probe/*.csv.gz | head -3`
and confirm: 8-column header, `side` ∈ {buy, sell}, `price` matches the
token's expected USD price, `amount` is in token units (not USD). If
anything looks off, **stop and report** — wrong quantization on a long
backfill burns quota for nothing.

## Run the collection

Single token:

```bash
BIRDEYE_API_KEY=$BIRDEYE_API_KEY python3 tools/birdeye/collect.py \
    --address <ADDR> --symbol <TICKER> --chain <CHAIN> \
    --out-dir data/raw \
    --canonical-dir data/canonical \
    --ingest-bin build/default/gb_ingest \
    --rps 1.0 --window-hours 6 --max-empty-windows 8 \
    --summary-out runs/birdeye_<TICKER>_$(date -u +%Y%m%d).json
```

Multi-token: build a `tokens.json` (list of `{"address","symbol"}` objects)
and pass `--tokens tokens.json` instead of `--address`/`--symbol`.

If `build/default/gb_ingest` doesn't exist, either build it first
(`cmake --build build/default --target gb_ingest`) or drop `--ingest-bin`
and only land CSV.gz — the conversion can be run later.

The script is idempotent at the day-file level (each day rewrites
atomically). Safe to re-run overlapping windows.

## Report results

After the run finishes, summarise:

- One line per token: rows pulled, day-files written, elapsed seconds,
  oldest day-file date (= effective historical floor for this token).
- Flag any token where `windows_at_cap > 0` — that means the dense-window
  fallback fired (>10k trades per 6h). The script handles it but it slows
  the run; consider larger `--window-hours` for sparse tokens, smaller
  for dense ones.
- Remind the user the .gbn files live in `data/canonical/<TICKER>USD/`
  and the next step is a sim config referencing
  `market: "birdeye-<chain>:<TICKER>USD"`.

## Things to NOT do

- **Do not bulk-sync `data/` between laptop and EC2.** Per CLAUDE.md cloud
  workflow, run this skill on the machine that will use the data (usually
  EC2). On EC2, override `--out-dir /home/ubuntu/greenbank2-data/birdeye/raw`
  and `--canonical-dir /home/ubuntu/greenbank2-data/birdeye/canonical`.
- **Do not infinite-retry on 403.** Birdeye returns 403 (not 429) for
  quota-exhausted keys. The collector raises immediately — that's correct.
  If you see it, lower `--rps`, wait a couple of minutes, retry. Do not
  add a retry-on-403 loop.
- **Do not raise `--rps` above the user's tier limit.** Default 1.0 rps is
  conservative. Starter ≈ 15 rps, Premium higher. Confirm tier before
  bumping; an over-rps run hits 403 partway through and you lose the run.
- **Do not commit `data/raw/` or `data/canonical/` files.** Both are in
  `.gitignore`; keep it that way.
- **Do not invent a `--since` default.** If the user wants "everything",
  rely on auto-stop. If they have a floor in mind, ask.

## Two-clock note

Birdeye REST gives only `block_unix_time` (1-second resolution). The
collector writes `timestamp == local_timestamp`. Strategies that read
`Trade.exchange_ts - Trade.recv_ts` for adverse-selection signal will see
zero spread on this data. Flag in any sim config mixing Birdeye + live
HL/Binance Tardis feeds. Two-clock invariant is preserved structurally
(both fields are populated and distinct types) — just numerically
degenerate.

## Quota / cost warning

Birdeye is request-billed, not byte-billed. One token × one dense day ≈
20k trades ≈ 400 requests at 50 trades/page. A 30-day backfill of a
moderately active token is ~12k requests. Most paid tiers bundle
1M+ requests/month so a single-token year is cheap. A 50-token full-history
sweep might tip a tier — surface that estimate to the user before kicking
off.

## Related

- Collector: [tools/birdeye/collect.py](../../tools/birdeye/collect.py)
- Tardis CSV schema: [tools/ingest/tardis_csv.hpp](../../tools/ingest/tardis_csv.hpp)
- Ingest binary source: [tools/ingest/main.cpp](../../tools/ingest/main.cpp)
- Canonical .gbn schema: [venue/canonical.hpp](../../venue/canonical.hpp)
- Sibling skill: [fetch-hyperliquid](../fetch-hyperliquid/SKILL.md)
