# CLAUDE.md — Bootstrap context for any Claude session in greenbank2

> Read this before doing anything. It is the contract for how work is done
> in greenbank2. The non-negotiables here override any default behavior.

---

## Mission

greenbank2 is a **single-binary quantitative trading core**. Backtest and
live trading run the *same* C++20 code; only the `Venue` swaps. Strategy
authors can't tell whether they're in sim or live.

The user is **Lachlan**, a quantitative trader. Talk to him as a peer; he
doesn't need surface-level explanations.

---

## Non-negotiables (the laws — don't break without explicit user approval)

1. **One binary.** `gb run --venue {sim|hyperliquid|binance|mock} --strategy <name>`.
   No alternative entry points. The launcher script wraps env handling but
   never bypasses `gb`.

2. **No floats in keys.** Every comparison, map key, accumulator in the
   matcher uses integer ticks/lots/ns. Floats only at terminal
   bookkeeping (PnL in USD, fees in bps).

3. **No virtual dispatch in the hot path.** `Strategy`, `Venue`,
   `RiskCheck` are C++20 concepts (templates). The only virtual call is
   the outer venue switch in `apps/run.cpp`.

4. **Two-clock invariant on every market-data event.** `Trade` and
   `BookDiff` carry BOTH:
     - `recv_ts`     — our gateway's receipt timestamp. Strategy/matcher
                       clock. Event ordering is by `recv_ts`.
     - `exchange_ts` — venue's stamp. Adverse-selection and jitter
                       analysis MUST use this clock.
   Every writer (live `Recorder`, `gb_ingest` from Tardis) populates
   BOTH fields distinctly. `SimVenue` re-emits both on load. The only
   place they legitimately equal is locally-synthesised events (matcher
   self-uncross, in-test fixtures). Enforced by
   `tests/test_two_clock_parity.cpp`. **This is the load-bearing
   invariant for live ↔ Tardis comparison — do not regress.**

5. **No phantom fills in live venues.** `HyperliquidVenue::submit()` and
   `BinanceVenue::submit()` only write to the OE socket. A `Fill` Event
   is emitted ONLY when a `TAG_FILL` record arrives from the gateway.
   v1's `LiveExecutor` synthesised zero-fills on dispatch and that
   triggered phantom bracket exits in prod. Don't reintroduce.

6. **Replay determinism is a unit test.** Same `(config, seed,
   recording)` → byte-identical audit log. Enforced by
   `tests/test_replay_determinism.cpp`.

7. **State-from-events.** Persisting every primitive (Trade, BookDiff,
   BookSnapshot, OI, Funding, MarkPrice, Liquidation, Ack, Fill) is
   sufficient to reconstruct venue state at any moment. The book is
   recovered by folding diffs + snapshots through `core/book.hpp`.

8. **Pessimistic queue model.** `Matcher`'s FIFO queue only advances on
   public trades. Cancels do not advance us in queue (we don't know whose
   cancel it was). Strategies that look good in backtest because of
   optimistic fill assumptions die in production.

9. **No allocation in steady-state hot loops.** Pre-size containers,
   reuse buffers. Recorder/wire/matcher operate on POD records.

10. **One strategy per file.** Strategies live in `strategies/<name>.hpp`
    and stay self-contained. `kyle_basket` is what we trade today. New
    strategies are added as new headers, not by extending old ones.

---

## Repository layout

    greenbank2/
    ├── CLAUDE.md               # YOU ARE HERE
    ├── DESIGN.md               # architecture spec (read this for full detail)
    ├── README.md               # quickstart + CLI
    ├── CMakeLists.txt          # build system (`gb`, `gb_ingest`, `gb2_tests`)
    │
    ├── core/                   # header-only: types, Event, Action, Book,
    │                           #   LatencyModel, concepts (Strategy/Venue/...)
    ├── signal/                 # RealizedVol, LargeTradeMomentum
    ├── poms/                   # POMS + audit log + risk checks
    ├── strategies/             # kyle_basket.hpp (only live strategy)
    │
    ├── venue/                  # SimVenue, MockVenue, HyperliquidVenue,
    │                           #   BinanceVenue, Recorder, Matcher,
    │                           #   wire protocol, canonical .gbn schema
    │
    ├── tools/ingest/           # gb_ingest: Tardis CSV.gz → canonical .gbn
    │                           #   (writes the SAME schema as live Recorder)
    │
    ├── apps/run.cpp            # `gb` binary entry
    └── tests/                  # 1093 unit assertions across 16 suites

---

## Build & test

    cmake -S . -B build/default
    cmake --build build/default --parallel
    ./build/default/gb2_tests     # expect: NNNN passed, 0 failed

Sanitizers:

    cmake -B build/asan -DGB_ASAN=ON
    cmake --build build/asan --parallel && ./build/asan/gb2_tests

## Run (config-driven)

All runs go through `scripts/greenbank`. A named config in `configs/`
declares venue, strategy params, risk caps, market list, and (for sim)
the Tardis date range. The launcher does the rest:

    scripts/greenbank list                      # available configs
    scripts/greenbank run sim_basket_30day      # backtest
    scripts/greenbank run live_basket_hl_dryrun # real HL feed, fake fills
    scripts/greenbank run live_basket_hl_strict # prod, real money

The launcher invokes `build/default/gb` under the hood — direct CLI use
is still supported but configs are the canonical entry point. When the
user references a "strategy run by name" (e.g. `strat_1.1`), they mean
a config file. Cloning + tweaking a config is the standard way to define
a new run; the per-run audit log embeds the config name.

Config schema: see `configs/README.md`.

---

## Data flow — live ↔ Tardis equivalence

    Tardis CSV.gz  ──▶ gb_ingest  ──┐
                                     │
                                     ▼
                               .gbn files   ──▶  SimVenue  ──▶  Strategy
                                                                   ▲
                                Recorder   ◀── HyperliquidVenue ◀──┘
                                (writes      (gateway.py talks
                                 same schema  to HL websocket)
                                 as ingest)

The C++ wire format (`venue/wire.hpp`) is byte-locked to
`gateway/gateway.py`'s `struct.Struct` formats via `static_assert`. The
on-disk `.gbn` schema (`venue/canonical.hpp`) is identical whether the
writer is `Recorder` (live) or `gb_ingest` (Tardis). Both writers
preserve `exchange_ts` and `recv_ts` distinctly (non-negotiable #4).

---

## What NOT to do (lessons from v1)

- Don't synthesise a `Fill` on `submit()` — that's the phantom-fill bug.
- Don't collapse `exchange_ts` and `recv_ts` into one field — that
  destroys the adverse-selection signal and breaks two-clock parity.
- Don't add a backwards-compat alias for the old `Trade.ts` / `BookDiff.ts`.
  Renaming was explicit so every reader picks a clock consciously.
- Don't fill resting limits at order price on every public cross
  (optimistic fills). Use the queue-position model.
- Don't model cancels as decrementing queue position.
- Don't write `.gbn` from the hot loop. Recorder buffers via `FILE*`,
  patches header on close.

---

## Cloud workflow — local edits, cloud data

Code edits happen **locally first**, then sync to AWS. Data lives **only**
in the cloud. The laptop is the source-of-truth for code; the EC2 box is
the compute + storage layer.

- AWS host: `ec2-35-173-131-12.compute-1.amazonaws.com`, user `ubuntu`,
  key `~/.ssh/trader1.pem`, code path `~/greenbank2/`.
- Instance: r7i.2xlarge — 8 vCPU Sapphire Rapids, 61 GB RAM, 2.9 TB disk.
- One-way rsync, laptop → AWS:
  ```
  rsync -az --delete \
    -e "ssh -i ~/.ssh/trader1.pem" \
    --exclude=data --exclude=build --exclude=results --exclude=.venv \
    --exclude=.git --exclude='*.csv' --exclude='*.png' \
    ~/Documents/GitHub/greenbank2/ \
    ubuntu@ec2-35-173-131-12.compute-1.amazonaws.com:~/greenbank2/
  ```
- **Never reverse-sync code from AWS back to the laptop.** Cloud-only
  build patches (e.g. gcc-15 fixes) belong in the local CMakeLists.txt.
- **Never bulk-sync the cloud `data/` or `results/` directories.** To
  inspect a specific CSV/PNG, scp the single file you want.

---

## Working with Lachlan

- He's deeply technical. Explain at the level of "queue-position model
  with FIFO consumption and no-cancel-advance" not "the matcher
  simulates how orders interact".
- Terse, structured responses with concrete file paths and code refs.
- Don't ask permission for routine work. DO ask before destructive or
  shared-state operations (force-pushes, deletes, sends).
- Save memories that future-you needs: surprising findings, validated
  decisions, project-level facts that aren't in the code. Don't save
  things derivable from `git log` or current code state.
