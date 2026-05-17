# greenbank2

> Quantitative trading core. One binary, one strategy interface, one POMS.
> Backtest and live trading run the **same** C++ code; only the Venue is
> swapped. Strategy authors don't know if they're sim or live.

## Build

```bash
cmake -S . -B build/default
cmake --build build/default --parallel
./build/default/gb2_tests             # 1093 passed, 0 failed
```

## Run

All runs are config-driven. A config is a JSON file under `configs/`;
the `greenbank` launcher loads it and handles everything (data prep for
sim, gateway spawning for live, flag assembly for `gb`):

```bash
scripts/greenbank list                          # available configs
scripts/greenbank validate live_basket_hl_strict
scripts/greenbank run      sim_basket_30day     # backtest 30 days of Tardis
scripts/greenbank run      live_basket_hl_dryrun  # real HL feed, fake fills
scripts/greenbank run      live_basket_hl_strict  # PROD: real money
scripts/greenbank prep     sim_basket_30day --dry-run   # show data prep plan
```

Three example configs ship in `configs/`:

| Config | Venue | Purpose |
|---|---|---|
| `sim_basket_30day` | sim | 30-day Tardis backtest of the basket strategy |
| `live_basket_hl_dryrun` | hyperliquid | real HL feed, gateway synthesises fills (no orders sent) |
| `live_basket_hl_strict` | hyperliquid | production, strict caps ($25 daily loss, $1500 notional) |

Clone a config to define a new run — `cp sim_basket_30day.json sim_basket_q1.json`,
edit `date_end`, run. Config schema documented in [configs/README.md](configs/README.md).

### Direct `gb` use (no config)

The launcher invokes `gb` under the hood; you can also call it directly
if you want full flag control:

```bash
./build/default/gb run --venue sim --strategy kyle_basket \
    --source data/canonical/some_run_dir \
    --audit-log /tmp/sim.audit --max-position 80
```

### Push-button VWAP demo (no network, no data)

The fastest way to watch the pipeline run end-to-end:

```bash
./build/default/gb_demo_vwap                 # default: info+
./build/default/gb_demo_vwap --log debug     # see every submit + ack
./build/default/gb_demo_vwap --log trace     # also dump MD trades
./build/default/gb_demo_vwap --log strategy=debug,risk=warn
```

Drives the `vwap_sale` strategy through a synthetic in-process feed: SELL 50
lots over 10 slices (60s apart). Watch warm-up gate, slice firing, fills,
inventory drain from 50 → 0, and the InventoryBand safety net all in stderr.

### Logging

All binaries (`gb`, `gb_demo_vwap`) respect the same logger:

| Level   | What you see                                          |
|---------|-------------------------------------------------------|
| `off`   | nothing                                               |
| `error` | fatal-only                                            |
| `warn`  | + risk-check rejects, venue disconnects               |
| `info`  | + fills, strategy decisions, warm-up transitions      |
| `debug` | + every order submit, every ack                       |
| `trace` | + every market-data Trade event (very noisy)          |

Spec syntax (CLI `--log` or `GB_LOG` env):

```bash
gb run --venue sim ... --log info
gb run --venue sim ... --log "strategy=debug,risk=info,md=off"
GB_LOG=debug gb run ...
```

Per-category override beats the global level. Categories: `strategy`,
`order`, `poms`, `risk`, `venue`, `md`, `signal`.

### Kill switch

```bash
touch /tmp/greenbank.kill         # blocks every new submit (any mode)
rm    /tmp/greenbank.kill
```

## Architectural pitch

See `DESIGN.md`. TL;DR:

- **Strategy** is a header. One method: `on_event(Event, ActionEmitter&)`.
- **Venue** is the polymorphic boundary. `SimVenue` reads `.gbn` files,
  `HyperliquidVenue` talks to the Python gateway sidecar, `MockVenue` is
  for tests.
- **POMS** wires them: `Poms<Venue, Strategy, RiskChecks...>`. Concepts +
  templates; zero virtual calls in the hot path.

## Adding a strategy

See `strategies/README.md`. ~30 lines for a basic one.

## Backtest = live, byte-for-byte

`SimVenue` has two modes, picked by `SourceKind`:

* `Simulate` — feeds historical MD through the in-process matcher.
  Ack + Fill are counterfactual (what *would* have happened if we'd
  submitted these orders against this tape). Use for strategy R&D.
* `Replay`   — feeds historical MD **plus** the recorded `lifecycle.gbn`.
  Ack + Fill are emitted as-is; strategy submits are discarded. Use for
  the live↔sim audit diff and post-hoc debugging.

`Replay` mode is what makes "perfect replay" a contract rather than an
aspiration: the strategy sees EXACTLY the fills, fees, and ack states it
saw live. The parity is enforced by `test_replay_lifecycle.cpp` — any
record→read asymmetry trips the test immediately.

## Migration

v1 binaries (`gb_run_live`, `gb_run_basket`, etc.) keep working until v2
reaches feature parity. Migration table in `DESIGN.md`. Do not delete
v1 code until v2 has handled a live session end-to-end and the compare
script reports < 5% PnL divergence between the two on the same recording.
