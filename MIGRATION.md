# v1 → v2 migration

What gets DELETED, what gets KEPT, and what gets REPLACED. Do not delete
v1 code until v2 has handled a live HL session end-to-end and the EOD
compare reports < 5% PnL divergence on the same recording.

## Replacement map

| v1 path | v2 replacement |
|---|---|
| `apps/run_live/main.cpp` | `apps/run.cpp` (`--venue hyperliquid --strategy kyle_basket`) |
| `apps/run_basket/main.cpp` | `apps/run.cpp` (`--venue hyperliquid --strategy kyle_basket`) |
| `apps/run_strategy/main.cpp` | DELETE — single-market is `kyle_basket` with `markets=[BTC]` |
| `apps/run_signal/main.cpp` | `apps/run.cpp` (`--venue sim`) — sim mode IS the signal report |
| `apps/run_multi/main.cpp` | DELETE — same as above |
| `apps/run_confluence/main.cpp` | DELETE — confluence strategy not in use |
| `apps/run_fixed_hold/main.cpp` | DELETE — fixed_hold strategy not in use |
| `core/include/greenbank/feed/*` | `venue/sim_venue.{hpp,cpp}` (only sim needs feeds) — DONE in v2 |
| `core/include/greenbank/execute/*` | `venue/{sim,hl,binance}_venue.{hpp,cpp}` — DONE in v2 (`hl_venue`, `binance_venue`, plus `wire.hpp` / `socket_io.hpp` / `recorder.hpp`) |
| `core/include/greenbank/match/*` | `venue/matcher.hpp` (only sim needs a matcher) |
| `core/include/greenbank/poms/*` | `poms/{poms,risk,audit,manifest}.hpp` |
| `core/include/greenbank/exec_policy/*` | inlined into each strategy that uses brackets |
| `core/include/greenbank/strategy/*` | `core/concepts.hpp` (Strategy concept) |
| `core/include/greenbank/replay/*` | absorbed into `SimVenue::run()` |
| `core/include/greenbank/event/canonical.hpp` | re-declared as `venue/canonical.hpp` (PODs only) |
| `core/include/greenbank/book/*` | `core/book.hpp` |
| `core/include/greenbank/signal/{realized_vol,large_trade_momentum}.hpp` | `signal/{realized_vol,large_trade_momentum}.hpp` (ported, cleaner) |
| `core/include/greenbank/signal/{obi,sampler}.hpp` | DELETE — OBI/sampler unused; add back if needed |
| `core/include/greenbank/signal/signal.hpp` | DELETE — concept moved to `core/concepts.hpp` |
| `strategies/basket_btc_trigger/` | `strategies/kyle_basket.hpp` |
| `strategies/kyle_continuous/` | DELETE — superseded by `kyle_basket`'s per-market bracket |
| `strategies/kyle_eventdriven/` | DELETE — superseded by `kyle_basket` (with `hour_ns` set small) |
| `strategies/kyle_lt_momentum/` | DELETE — `kyle_basket` with markets=[BTC] is the single-market case |
| `strategies/fixed_hold/` | DELETE — not in use |
| `strategies/confluence/` | DELETE — not in use |
| `strategies/obi_threshold/` | DELETE — book-strategy archive; reintroduce if a new strat needs it |
| `tests/unit/test_*` (v1 tests) | rewritten under `greenbank2/tests/` against v2 concepts |

## What stays in v1 tree

* `gateway/` — the Python sidecar. v2 venues consume the same wire protocol.
* `research/scripts/{compare_live_sim,live_dashboard,eod_drift_dashboard,telegram_alerter}.py` — operator scripts. The audit-log line format is preserved by v2 so they keep working.
* `data/` — recordings + downloads.
* `doc/runbooks/*.md` — operator runbooks. Add an `09_v2_quickstart.md` when v2 is the default.
* `.env`, `.gitignore` — repo plumbing.

## Cutover protocol

1. **v2 sim parity:** run `gb run --venue sim --source <recent_recording_dir>` and assert basket entry decisions match what v1 made on the same source (within tolerance for floating-point drift in vol-bps; the basket TRIGGERS should be the same minute).
2. **v2 paper trade:** run `gb run --venue hyperliquid` with `--executor sim` (paper mode reading live MD but never sending real orders) for 7 consecutive days. Daily EOD compare against the v1 production audit on the same window must show < 1% PnL divergence.
3. **v2 live with tiny caps:** swap the prod cron to `gb run --venue hyperliquid --strategy kyle_basket` with $25 daily-loss cap. Watch the drift dashboard for 7 days.
4. **Delete v1:** once cutover holds for 14 days, execute the delete list above. Estimate: ~3,500 LoC removed. The repo is then v2 only.

## Order of files to NOT delete first

Even after cutover, delete in this order to keep the build green between
steps:

1. v1 binaries first: `apps/run_signal`, `run_multi`, `run_confluence`, `run_fixed_hold`, `run_strategy` (none feed live trading).
2. v1 unused strategies next: `strategies/{confluence,fixed_hold,obi_threshold}`.
3. v1 redundant Kyle variants: `strategies/{kyle_continuous,kyle_eventdriven,kyle_lt_momentum}`.
4. v1 active strategy LAST: `strategies/basket_btc_trigger` only when v2 has handled prod for 14 days clean.
5. v1 apps that fed live trading LAST: `apps/{run_live,run_basket}` only when no cron script invokes them.
6. v1 core last of all: only delete `core/include/greenbank/*` once nothing builds against it.
