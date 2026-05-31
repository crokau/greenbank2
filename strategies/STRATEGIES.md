# strategies/STRATEGIES.md — production strategy registry

Tagged production-ready strategy configurations. Each entry pins a specific
**(strategy header, parameter set, market list, venue)** to a stable tag, so
backtests and live runs can be referenced unambiguously and audit logs are
traceable to a versioned spec.

Header files (`strategies/*.hpp`) are reusable templates. Tags are concrete
deployments of those templates with specific params + markets + venue.

| Tag       | Name             | Header               | Status         | Config                                                              | Backtest (86d) |
| --------- | ---------------- | -------------------- | -------------- | ------------------------------------------------------------------- | -------------- |
| STRAT-001 | `vg-perm-v1`     | `volume_generator`   | Production-ready | [`configs/live_vg_perm_v1_hl_xyz.json`](../configs/live_vg_perm_v1_hl_xyz.json) | +$3,792 / $48.5M / +0.78 bp/vol |

---

## STRAT-001 — vg-perm-v1

**Purpose:** passive maker on HL builder-dex perpetuals — earn bid-ask spread
on resting orders while OFI gates protect against toxic flow and the time
filter restricts trading to US-session hours.

**Header:** [`strategies/volume_generator.hpp`](volume_generator.hpp)

**Markets:** `xyz:SILVER`, `xyz:BRENTOIL`, `xyz:NVDA` (HL builder-dex `xyz`,
asset_idxs in config; NVDA idx still TBD on first launch).

**Defining parameters:**
- OFI **Permissive** — blend 0.3 / pull 0.5 (trust mid more, cancel only on
  heavy book skew)
- Time filter **10-22 UTC** (12-hour window, mask 4193280)
- Hold-quotes ON (preserve FIFO queue)
- 3 levels per side, 15 ticks band, 1s requote
- 0.5s fv halflife, 8 bp trend pull, 90s fill cooldown
- Soft inventory cap 900 lots, hard cap 1350 (auto-flatten)

**Backtest provenance (post-matcher-fix, 30 ms latency, real-book Tardis L2):**
- 86 days (Mar 4 – May 28 2026)
- PnL: **+$3,792** on **$48.5M** vol = **+0.78 bp/vol**
- Sharpe (daily, ann): ~+1.1
- maxDD: ~$4-5k on $1M cash
- Per-market: SILVER -$582 (drag), BRENTOIL +$2,521 (winner), NVDA +$1,853 (winner)

**Caveats — read before risking capital:**
- NVDA was newly added in the test that produced these numbers; only 1 backtest
  window. Could be regime-specific. Validate with OOS month before scaling.
- The matcher-snapshot fix landed 2026-05-30 — backtest numbers prior to that
  are inflated and should be ignored ([[greenbank2-matcher-snapshot-bug]]).
- 60+ of the 86 days were near-zero PnL or modest drawdown. Most of the edge
  came in May. Plan capital for "wait through 1-2 months of grind for the
  payoff window."
- Top-3 days dominate per-month PnL (see audit chart). Strategy is event-driven,
  not a steady grinder.

**Live ramp schedule (per config notes):**
- Week 1: base_qty 65 (half-live size) — wire validation
- Week 2: 130 (live default)
- Week 3: 260 (2x)
- Week 4: 390 (3x = max for $10k cap)
- Stop ramp on any weekly DD > $300

**Kill triggers (per config notes):**
1. Hard inventory cap breach → auto cancel-all + market-flatten
2. `/tmp/gb.kill` file presence → halt
3. SIGTERM → graceful shutdown (flushes recorder, writes summary)
4. Realized loss > 10% of starting capital → manual override required to resume

**Related memory:** [[greenbank2-live-native-venue-status]],
[[greenbank2-matcher-snapshot-bug]], [[greenbank2-volgen-findings]],
[[greenbank2-silver-brent-volgen-pkg]].
