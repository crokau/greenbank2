# Native-HL first-run runbook

This runbook is the ONLY safe procedure for the first time the C++-native HL
venue (`--venue hyperliquid_native`) sends real orders. The Python gateway
path stays available as a fallback the entire time.

## Code paths exercised, by stage

| Stage | What we trust | What we test |
|---|---|---|
| 1. Unit tests | (nothing yet) | keccak vectors, ECDSA sign, EIP-712 hash determinism |
| 2. Signer parity | (#1) | C++ signer ≡ `eth-account` on known vectors |
| 3. Sim backtest | (#2) | VWAP strategy + inventory band end-to-end |
| 4. Testnet smoke | (#3) | Native venue can place + cancel one limit on testnet |
| 5. Mainnet limit | (#4) | One BTC limit far from market, cancel; verify no fill |
| 6. Mainnet round-trip | (#5) | $20 BTC buy + $20 sell; verify position back to 0 |
| 7. Mainnet VWAP | (#6) | 4-slice VWAP at $5/slice = $20 total |
| 8. Production | (#7) | normal strategies, normal sizes |

Each stage must pass before the next. Do not skip.

## 1. Unit tests

```bash
cmake -S . -B build/default
cmake --build build/default --parallel
./build/default/gb2_tests          # expect: 1122 passed, 0 failed
```

If anything fails, stop.

## 2. Signer parity (C++ vs eth-account)

The C++ signer (`venue/hl_signer.{hpp,cpp}` + Keccak-256 in
`venue/third_party/keccak256.hpp`) is unit-tested against canonical Keccak
vectors and against secp256k1 verify (`tests/test_hl_signer.cpp`). That
proves the primitives. The remaining question is whether our HL-specific
EIP-712 + msgpack-action layout matches `eth-account`'s output bit-for-bit.

Install reference deps (one-time, **in your normal Python env**, NOT the
v1 GreenBank .venv unless you want them there):

```bash
pip install eth-account msgpack eth-utils
```

Run the verifier:

```bash
python3 scripts/verify_hl_signer.py
```

Expected output:

```
[OK] vec 0: tiny order, mainnet
[OK] vec 1: cancel, mainnet
[OK] vec 2: $20 BTC market sell (reduce-only), mainnet

All vectors match. C++ signer is byte-equivalent to eth-account.
```

If ANY vector says MISMATCH: **stop**. The C++ signer disagrees with the
reference. Don't proceed.

## 3. Sim backtest (no network)

Confirms the VWAP strategy + inventory-band wire-up end-to-end against
historical data. No real money.

```bash
# Pull one BTCUSDT day from Tardis if you don't already have it:
GB_TARDIS_API_KEY=... ../GreenBank/scripts/download_tardis.sh \
    binance-futures BTCUSDT 2026-05-15

scripts/greenbank run sim_vwap_sell_btc
```

Check the audit log: should see ~240 `submit` lines for VwapSale + zero
`check_reject` from `inventory_band` (because the strategy is also tracking
target itself).

## 4. Testnet smoke (free)

Edit `configs/live_vwap_sell_hl_native.json` and set:

```json
"live_native": { "testnet": true, ... }
```

Set env (use a testnet wallet — get free funds from HL testnet faucet):

```bash
export GB_HL_PRIVATE_KEY=0x...    # testnet wallet
export GB_HL_WALLET_ADDRESS=0x...
```

Run a short campaign and verify orders appear in HL testnet UI:

```bash
scripts/greenbank run live_vwap_sell_hl_native
```

Inspect `data/results/live/<TS>_*.audit` — should see `ack` lines and
eventual `fill` lines from the WS user-events stream. Cross-check against
HL's testnet trade history page.

If the audit log shows REJECT or `parse failed` on the response, the signer
or msgpack encoding is wrong — back to stage 2.

## 5. Mainnet limit (1 trade slot)

Flip `testnet: false`. Edit the config so the strategy places ONE order
that won't fill — use a `limit` strategy or temporarily replace VWAP with
a far-from-market limit. Easiest: manually invoke `gb` with a strategy
override OR use a one-shot `gb_native_smoke` test (not included here;
build it as needed).

For now, the cleanest manual smoke:

```bash
# Use the existing $20 VWAP config but with `vwap_target_lots: 1`
# and a 60s duration so it tries once and stops.
cp configs/live_vwap_sell_hl_native.json configs/_smoke_limit.json
$EDITOR configs/_smoke_limit.json     # vwap_target_lots: 1, duration: 60s
scripts/greenbank run _smoke_limit
```

After 60s: check audit for one `submit` + one `ack` + one `fill` (~$5 of BTC
sold). Verify inventory reduced by 1 lot on HL portfolio page.

This uses **1 trade slot** from your 20-trade budget.

## 6. Mainnet round-trip ($20, 2 slots)

Buy $20 of BTC, then sell $20 back. Confirms both sides of the order book
sign correctly and inventory bookkeeping is accurate.

```bash
# Run the "buy $20" half:
cp configs/live_vwap_sell_hl_native.json configs/_smoke_buy.json
# In _smoke_buy.json: vwap_direction:"buy", vwap_target_lots: 33, max 1 slice
scripts/greenbank run _smoke_buy

# Then sell it back:
scripts/greenbank run live_vwap_sell_hl_native
```

After: HL portfolio should show position at ~0 BTC ± rounding.

Uses **2 trade slots**.

## 7. Mainnet VWAP (4 slots)

Full strategy run with 4 slices of $5 each, total $20. Validates the
slicing cadence + reduce_only + inventory_band hard floor.

```bash
# vwap_target_lots: 33, vwap_slice_ns: 60s, vwap_duration_ns: 240s
scripts/greenbank run live_vwap_sell_hl_native
```

Expected: 4 `submit` lines spaced 60s apart, 4 `ack`, 4 `fill`. Position
back to 0.

Uses **4 trade slots**. Total: 7 of 20 budget consumed; 13 remain for your
own exercise.

## 8. Production

Only after stages 1–7 all pass do you point the native venue at a normal
strategy run. Update your live configs to use `venue: "hyperliquid_native"`
instead of `venue: "hyperliquid"` and retire the Python gateway path.

## Kill switch (works in any stage)

```bash
touch /tmp/greenbank.kill        # blocks every new submit
rm    /tmp/greenbank.kill
```

The `KillSwitch` risk check is the first check in the tuple — file-existence
test on every intent. Open positions are NOT closed; this only stops new
orders.
