# SpaceX fuller-revert — go-live runbook

Same binary, same strategy header, same risk-check tuple as the backtest. Only
the `venue` field in the config changes (`sim` → `hyperliquid_native`).

---

## 0. Pre-flight (do this once)

```sh
cmake -S . -B build/default
cmake --build build/default --parallel
./build/default/gb2_tests        # expect: NNNN passed, 0 failed
```

Re-verify the backtest still produces the audited number:

```sh
./build/default/gb_spacex_mr --config configs/sim_spacex_fuller_revert.json
# expect: net=+$1623.53, 1 round-trip, residual_inventory=[0...]
# report:    results/spacex_fuller_revert/report.html
```

---

## 1. HIP-3 dex metadata (mandatory before go-live)

Builder-deployed perp dexs (vntl, xyz) have **their own asset universes**.
The `asset_idx`, `sz_decimals`, `px_decimals` in
`configs/live_spacex_fuller_revert_hl.json` are placeholders.

Look them up the morning of launch:

```sh
# vntl universe
curl -sS -X POST https://api.hyperliquid.xyz/info \
  -H 'Content-Type: application/json' \
  -d '{"type":"meta","dex":"vntl"}' | jq '.universe[] | select(.name=="SPACEX")'

# xyz universe
curl -sS -X POST https://api.hyperliquid.xyz/info \
  -H 'Content-Type: application/json' \
  -d '{"type":"meta","dex":"xyz"}' | jq '.universe[] | select(.name=="SPCX")'
```

Copy `asset_idx`, `szDecimals`, `pxDecimals` for each market into the live
config. New HIP-3 perp launches can reshuffle indices, so verify on every
deploy.

---

## 2. Credentials

```sh
# Set in your shell or a systemd EnvironmentFile; never commit:
export HL_NATIVE_PRIV=0x<32-byte-hex-of-api-wallet-private-key>
export HL_NATIVE_ADDR=0x<20-byte-hex-of-master-or-sub-account>
```

The `gb_spacex_mr` launcher reads the variable names from
`live.priv_env` / `live.addr_env` in the config. The wallet must be an HL
API wallet authorised on the master account that holds the margin.

---

## 3. Risk gates (already enforced by the launcher)

| Cap | Value | Effect |
|---|---:|---|
| `max_position` | 100,000 lots | per-market position cap |
| `max_daily_loss` | $5,000 | (reserved — wire after first live week) |
| `max_orders_session` | 500 | hard order count |
| `max_order_rate` | 5 / window | rate-limits the gateway |
| `max_spread_ticks` | 20 | refuse to fire if vntl book spread > $0.20 |
| `notional_cap` (strategy) | $200,000 | per-trade USD cap |
| `slip_cap_bps` | 50 | refuse fill if price moves > 50bps from intent |
| `kill_file` | `/tmp/greenbank.kill` | `touch` it → next heartbeat halts trading |

The launcher uses the **full** risk tuple in live (incl. `MaxSpreadTicks` —
which is disabled in sim because trade-only `.gbn` data has empty books).

---

## 4. Dry-run (testnet — recommended for first deploy)

```sh
HL_NATIVE_PRIV=0x... HL_NATIVE_ADDR=0x... \
./build/default/gb_spacex_mr \
  --config configs/live_spacex_fuller_revert_hl.json \
  --log info
```

Set `live.is_mainnet=false` in the config first to point at the HL testnet
endpoint. Watch:
- POMS warmup completes (`WARM: ... — actions enabled`)
- z-score updates appear in strategy logs
- A test `submit` round-trips through an `ack` and a `fill` from the gateway
- The audit log (`results/live_spacex_fuller_revert/audit.jsonl`) contains
  both `intent` and `fill` lines with sane prices/quantities

---

## 5. Go live

1. Flip `live.is_mainnet=true` in the config.
2. Fund the API wallet's master account with enough USDC for
   `notional_cap × 2` plus margin for the carry leg if you ever set
   `base_inventory_usd > 0`.
3. Start:

```sh
HL_NATIVE_PRIV=0x... HL_NATIVE_ADDR=0x... \
./build/default/gb_spacex_mr \
  --config configs/live_spacex_fuller_revert_hl.json \
  --log info
```

4. In a second terminal, watch:

```sh
tail -F results/live_spacex_fuller_revert/audit.jsonl
```

---

## 6. Kill / pause

```sh
touch /tmp/greenbank.kill      # POMS halts before the next intent
```

The launcher exits on SIGTERM cleanly — fills already in flight will land
into the audit log as they arrive from the gateway.

---

## 7. Daily check

```sh
# Confirm no drift between sim and live audit format:
diff <(head -1 results/spacex_fuller_revert/audit.jsonl | cut -f2) \
     <(head -1 results/live_spacex_fuller_revert/audit.jsonl | cut -f2)

# Per-day report:
tools/research/spacex_backtest_report.py results/live_spacex_fuller_revert
```

---

## Known caveats — what we tested vs what we haven't

| Component | Status |
|---|---|
| Strategy header (venue-agnostic) | ✅ tested in sim; same code runs live |
| Launcher venue switch | ✅ builds + runs both venues from one binary |
| Risk-check tuple (incl. MaxSpreadTicks live-only) | ✅ wired |
| `HyperliquidNativeVenue` for **vanilla HL perps** (BTC, ETH, etc.) | ✅ exists in the venue lib |
| `HyperliquidNativeVenue` routing to **HIP-3 builder dexs** (vntl, xyz) | ⚠️ **Unverified** — the venue subscribes by coin name. Confirm that `coin:"@vntl:SPACEX"` is the correct subscription string on HL's websocket and that signed `exchange` POSTs route correctly to the HIP-3 dex. If not, `venue/hl_native_md.cpp` and `venue/hl_native_oe.cpp` need small extensions for the HIP-3 dex prefix. |
| Live fills observed end-to-end | ❌ not yet — first deploy is a testnet dry-run |

The framework is bound. The single remaining unknown is whether the bare HL
native venue understands the HIP-3 dex coin-name convention — that's the
first thing to validate on the testnet dry-run.
