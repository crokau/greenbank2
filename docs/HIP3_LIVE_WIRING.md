# HIP-3 dex support in the existing HL consumer

The HL native venue ([venue/hl_native_md.hpp](../venue/hl_native_md.hpp),
[venue/hl_native_oe.hpp](../venue/hl_native_oe.hpp), etc.) already handles
WebSocket subscriptions, order placement, and user-events for Hyperliquid.
HIP-3 dexs (Ventuals `vntl`, XYZ Markets `xyz`, …) are *the same protocol*
talking to the same `wss://api.hyperliquid.xyz/ws` — they just want a `dex`
field on the subscription / order payload.

## The change

Thread an optional `dex` string through `Config::MarketSpec` (or wherever
per-market params are passed in `hl_native_md.hpp` / `hl_native_oe.hpp`)
and append it to:

- The l2Book / trades subscription JSON:
  `{"type":"l2Book","coin":"vntl:SPACEX","dex":"vntl"}`
- The exchange place-order payload (HIP-3 markets reject without `dex`).
- The `userEvents` subscription (so fills come back tagged with the right dex).
- The `clearinghouseState` REST poll URL/body.

Empty/missing `dex` → main HL behavior (backwards-compatible).

## Per-dex margin

Each HIP-3 dex is its own clearinghouse. `clearinghouseState(user=X, dex=vntl)`
returns a different account-value than `clearinghouseState(user=X)`. POMS
already supports multiple Venue instances → simplest path is one
`HLNativeVenue` per dex; no POMS changes.

## That's it

The pair config and the data feeds (this PR) are enough to backtest in sim
today. To go live: add the `dex` field thread-through as above, run live
with `--submit_disabled=true` for a session to verify dex-tagged fills come
back correctly, then drop the strict-cap config.
