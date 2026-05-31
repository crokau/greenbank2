---
name: hl-top-oi
description: Rank the top open-interest (perp) or token-balance (spot) holders for any Hyperliquid market — including HIP-3 builder dexs like Ventuals (vntl), XYZ markets (xyz), Felix (flx), HyENA (hyna), etc. Triggers when the user asks for "top holders", "biggest positions", "top OI", "who's long/short X", "leaderboard for HL coin X", or asks about Ventuals / private-company perps like ANTHROPIC, OPENAI, SPACEX.
---

# hl-top-oi

Driver for [tools/discovery/hl_oi_holders.py](../../tools/discovery/hl_oi_holders.py).
Hyperliquid has no batch "give me top holders" endpoint, so the tool runs a
three-stage pipeline: crawl S3 `node_fills` for addresses that touched the
market, query each via `/info`, rank.

Works for:
- **Main HL perps** (BTC, ETH, SOL, HYPE, …) — `clearinghouseState`.
- **HIP-3 builder perp dexs** — Ventuals (`vntl`), XYZ (`xyz`), Felix (`flx`),
  HyENA (`hyna`), Markets by Kinetiq (`km`), ABCDEx (`abcd`), dreamcash (`cash`),
  Paragon (`para`). Each has its own asset universe; tickers are prefixed,
  e.g. `vntl:ANTHROPIC`, `vntl:OPENAI`, `vntl:SPACEX`, `xyz:TSLA`, `xyz:NVDA`.
  Queries pass the `dex` parameter to `/info`.
- **HL spot tokens** (Wagyu-style equity synthetics: TSLA, NVDA, MSTR, GOOGL,
  etc.) — `spotClearinghouseState`.

`resolve_market()` auto-detects which side the coin lives on. Pass the coin
in prefixed form (`vntl:ANTHROPIC`) to disambiguate, or bare (`BTC`) for main
perps — the tool walks main HL → HIP-3 dexs → spot tokens until it finds a match.

## Steps

### 1. Resolve the market name first

Run `markets --grep <user-term>` before doing anything else. The user often
gives a company name ("Anthropic") or product name ("Ventuals") rather than
an exact HL ticker.

```bash
.venv/bin/python tools/discovery/hl_oi_holders.py markets --grep <term>
```

Show the user the matches with kind, ticker, and note column. **If there is
no match, stop and tell them — don't guess.** Known live facts (verified
against /info):

- **Ventuals (vntl dex)** lists `vntl:ANTHROPIC`, `vntl:OPENAI`, `vntl:SPACEX`,
  `vntl:WHEAT`, `vntl:ENERGY`, `vntl:MAG7`, plus sector baskets (INFOTECH,
  SEMIS, NUCLEAR, DEFENSE, ROBOT, BIOTECH, etc.). ANTHROPIC is the largest
  by OI as of last check.
- **XYZ Markets (xyz dex)** lists equity tickers (`xyz:TSLA`, `xyz:NVDA`,
  `xyz:META`, etc.) and commodities/FX (`xyz:GOLD`, `xyz:EUR`, …).
- **HL spot Wagyu tokens** (TSLA, NVDA, OPENAI, SPACEX as spot) coexist
  with the perp listings but trade thinly. The Ventuals perp is where the
  real OI is for ANTHROPIC/OPENAI/SPACEX.

Always prefer the prefixed perp form (`vntl:ANTHROPIC`) over the bare spot
ticker (`OPENAI`) — that's where the open interest lives.

### 2. Pick a discovery window

Need at least one date range over which addresses that traded the market are
extracted from `s3://hyperliquid-archive/node_fills/`. Reasonable defaults:

- **Hot perp markets** (BTC, ETH, SOL, etc.): 1–3 days captures most active addresses.
- **Mid-tier perps**: 7 days.
- **Low-volume / Wagyu spot tokens**: 30+ days. These trade infrequently.

If the user doesn't specify dates, ask. Cost is on them (requester-pays).

### 3. Run `top` end-to-end

```bash
.venv/bin/python tools/discovery/hl_oi_holders.py top \
    --coin <TICKER> \
    --start <YYYY-MM-DD> --end <YYYY-MM-DD> \
    --parallel 4 \
    --limit 50 \
    --output results/hl_holders_<TICKER>_<DATE>.csv
```

Address discovery caches to `/tmp/hl_addrs_<COIN>_<START>_<END>.txt` by
default. Re-runs reuse it; add `--refresh-addresses` to re-crawl.

For deep / historical coverage, use the S3 path against
`s3://hl-mainnet-node-data/node_fills_by_block/hourly/YYYYMMDD/H.lz4`
(verified layout). Each line is a block:

```json
{"local_time":"...", "block_time":"...", "block_number":..., "events":[
  ["0x<addr>", {"coin":"vntl:ANTHROPIC","px":"...","sz":"...","side":"B",
                "time":<ms>,"dir":"...","oid":...,"hash":"...","startPosition":"..."}],
  ...
]}
```

HIP-3 fills (vntl, xyz, flx, …) are included in this same archive with the
prefixed coin name. For the comprehensive Ventuals workflow (every fill since
launch + Tardis-format CSVs + address pool) use
[harvest_vntl.py](../../tools/discovery/harvest_vntl.py) which crawls the
whole archive once and emits both. The `s3` discovery in
[hl_oi_holders.py](../../tools/discovery/hl_oi_holders.py) is the same crawl
narrowed to a single coin.

The other public bucket — `s3://hyperliquid-archive` — only carries
`market_data/.../l2Book/` (book state, no trades, no addresses). Don't waste
time searching it for fill data.

### 4. Report

Surface a brief readable summary:

- For perp: top 10 by |size|, side, notional, % of market OI.
- For spot: top 10 by token balance, USD notional at current mark.
- Total captured fraction of market OI (perp) or total tracked balance (spot).
- File path of the CSV output.

## Hard guardrails

- **Don't fabricate market names.** If `markets --grep` returns nothing,
  tell the user the market doesn't exist on HL. Don't invent tickers.
- **Don't default a date window.** Always ask if missing — discovery is
  S3-billable.
- **Don't claim "OI" for spot markets.** Spot tokens don't have open
  interest; the tool labels them as balance / notional. Use the right word.
- **Don't commit the cached address files** (they live under /tmp by default).
- **Rate-limit awareness.** `/info` is public but will 429 if you ramp
  parallel too high. Stay ≤8 for cold runs; the tool has exponential backoff
  but spamming wastes time.

## Cost note

`node_fills` is one lz4 per HOUR (all coins). One day's worth is ~24 files,
typically a few hundred MB compressed total. A 30-day discovery crawl is on
the order of $1–3 in S3 egress. The /info queries themselves are free.
