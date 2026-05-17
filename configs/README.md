# configs/

One JSON file per named runnable configuration. Drive via:

```bash
scripts/greenbank list                        # see all configs
scripts/greenbank validate live_basket_hl_strict
scripts/greenbank run      live_basket_hl_strict
scripts/greenbank prep     sim_basket_30day   # sim only: just stage data
```

A config is the single source of truth for a strategy run — venue, strategy
params, risk caps, market list, data source. Cloning a config (e.g.
`sim_basket_30day.json` → `sim_basket_60day.json`, edit `date_end`) is the
standard way to define a new run; tag the resulting run with the config
name in the audit log so it's easy to find later.

## Schema

```jsonc
{
  "description": "human-readable one-liner",

  // Required, top-level
  "venue":    "sim" | "hyperliquid" | "binance",
  "strategy": "kyle_basket",          // only one wired today
  "seed":     42,                      // RNG seed for SimVenue latency

  // Required: strategy-specific params (passed to `gb run --<flag>`)
  // kyle_basket sizes each leg to ~usd_per_leg USD using the live mid +
  // per-market tick/lot — equal-risk legs across BTC/ETH/SOL/XRP/DOGE/BNB
  // regardless of how their per-coin lot sizes differ.
  // vwap_sale uses vwap_target_usd for total notional (one market only).
  "strategy_params": {
    "long_thresh":      0.05625,
    "short_thresh":    -0.09886,
    "usd_per_leg":      250,           // per-leg notional in USD (kyle_basket)
    "k_sl":             2.0,           // SL multiplier on 24h vol_bps
    "k_tp":             4.0,           // TP multiplier on 24h vol_bps
    "max_hold_ns":      86400000000000,
    "startup_grace_ns": 1800000000000

    // OR, for vwap_sale:
    // "vwap_target_usd": 1000,        // total USD to liquidate
    // "vwap_direction":  "sell",
    // "vwap_duration_ns": 14400000000000,
    // "vwap_slice_ns":    60000000000,
    // "vwap_mkt_idx":     0
  },

  // Required: risk caps (each becomes a --max-* / --price-dev-bps flag)
  "risk": {
    "max_position":        80,         // lots, per market
    "max_daily_loss":      25,         // USD
    "max_notional_today":  1500,       // USD
    "max_orders_session":  100,
    "max_order_rate":      5,          // orders / second
    "max_spread_ticks":    10,
    "price_dev_bps":       100,
    "signal_staleness_ns": 300000000000
  },

  "kill_file": "/tmp/greenbank.kill",  // file presence halts new submits
  "audit_log": "auto",                  // "auto" → data/results/<sub>/<TS>_<name>.audit
  "manifest":  "auto",                  // "auto" → ..._<name>.params.json

  // Required when venue=sim
  "sim": {
    "tardis_exchange": "binance-futures",
    "date_start":      "2026-04-15",   // inclusive
    "date_end":        "2026-05-15",   // inclusive
    "raw_dir":         "data/raw",
    "data_dir":        "data/canonical",
    "download_script": "../GreenBank/scripts/download_tardis.sh",
    "markets": [
      {"symbol": "BTCUSDT", "tick": 0.1, "lot": 0.001},
      ...
    ]
  },

  // Required when venue ∈ {hyperliquid, binance}
  "live": {
    "gateway_path":      "../GreenBank/gateway/gateway.py",
    "python":            "../GreenBank/.venv/bin/python",
    "gateway_mode":      "live" | "dry-run",
    "mainnet_confirmed": true,          // required when mode=live
    "backfill_trades":   3000,
    "heartbeat_ms":      1000,
    "record_to":         "auto",        // optional; "auto" → data/results/live/<TS>_<name>
    "ready_timeout_s":   60,
    "markets": [
      {"symbol": "BTCUSDT", "tick": 1.0, "lot": 0.00001},
      ...
    ]
  }
}
```

## Path resolution

Relative paths in a config resolve from the repo root
(`/Users/order66/Documents/GitHub/greenbank2/`). So
`"../GreenBank/gateway/gateway.py"` lands at the v1 GreenBank tree.

## What "auto" means

- `audit_log: "auto"`   → `data/results/<sim|live>/<TS>_<name>.audit`
- `manifest:  "auto"`   → `data/results/<sim|live>/<TS>_<name>.params.json`
- `record_to: "auto"`   → `data/results/live/<TS>_<name>` (Recorder appends `_<sym>_<channel>.gbn`)

`<TS>` is `YYYY-MM-DDTHHMM` UTC at launch.

## What the launcher does, exactly

`scripts/greenbank run <name>`:

1. Loads + validates `configs/<name>.json`.
2. **sim**: for each (market, date) pair, downloads from Tardis if not
   already on disk, ingests CSV→.gbn (per day), then concatenates the
   per-day .gbn files into one `symbol_<i>_<channel>.gbn` per market in
   a staging dir. Invokes `gb run --venue sim --source <staging>`.
3. **live**: spawns one `gateway.py` per market, waits for all `<prefix>.md.sock`
   and `<prefix>.oe.sock` pairs to appear, then invokes
   `gb run --venue hyperliquid --gateway-bases <csv-of-prefixes> ...`.
   On exit (clean or signal) terminates the gateways and unlinks sockets.
