# GreenBank v2

> Quantitative trading core. One binary, one strategy interface, one
> POMS. Backtest and live trading run the **same** C++ code; only the
> Venue is swapped. Strategy authors don't know if they're sim or live.

## Status

Scaffold + design lives at `greenbank2/DESIGN.md`. Active branch:
`v2/scaffold-2026-05-17`. The legacy tree (`core/`, `apps/`,
`strategies/`, `gateway/`) keeps the prod stack running while v2 is
filled in around it.

## Quickstart

```bash
# Build
cmake -B greenbank2/build -S greenbank2 && cmake --build greenbank2/build --parallel

# Replay yesterday's recording through the new sim
greenbank2/build/gb run --venue sim \
    --strategy kyle_basket \
    --source data/recordings/2026-05-16_*.gbn \
    --audit-log /tmp/sim.audit

# Compare them tomorrow
greenbank2/build/gb compare --live data/live/today.audit \
    --sim /tmp/sim.audit
```

## Running live on HL

The orchestrator script spawns six `gateway.py` processes (unchanged from
v1) and then launches `gb run --venue hyperliquid` against them:

```bash
scripts/v2_prod_basket_hl.sh
```

Override caps via env (`GB_PROD_DAILY_LOSS_USD=10`, etc. — see the script
header). The kill switch (`touch /tmp/greenbank.kill`) halts every new
submit. The v2 venue never synthesises a Fill; the strategy only sees one
when the gateway forwards a real TAG_FILL — this is the deliberate fix for
v1's phantom-fill regression.

Flags for `gb run --venue hyperliquid`:

```
--markets         BTCUSDT,ETHUSDT,SOLUSDT,XRPUSDT,DOGEUSDT,BNBUSDT
--gateway-bases   /tmp/gb_hl_<TS>_BTCUSDT_<PID>,...   (one per market)
--ticks           1.0,0.1,0.001,0.0001,0.00001,0.01
--lots            0.00001,0.0001,0.01,1.0,1.0,0.001
--record-to       data/results/live/<PREFIX>
--audit-log       data/results/live/<PREFIX>.audit
--heartbeat-ms    1000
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
