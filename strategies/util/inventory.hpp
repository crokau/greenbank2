// greenbank2/strategies/util/inventory.hpp — reusable inventory-reconciliation
// primitives. Every strategy that takes positions needs to reconcile its
// intent-state against POMS's authoritative `inv_[mkt]` array, otherwise
// dropped intents, rejected Acks, or stale state-machine transitions silently
// leak inventory and stack runaway exposure.
//
// **Contract: POMS owns inventory, strategies own intent.**
//   - POMS::inv_[mkt] is the only authoritative position for any market.
//   - Strategies maintain INTENT state (PendingEntry, PendingExit, etc.) for
//     in-flight orders, but should NEVER assume the intent state matches
//     reality without consulting `view.inventory(mkt)`.
//   - On any state transition that could leave inventory orphaned (force-
//     clear, reject, timeout), the strategy MUST call emit_flatten if
//     view.inventory(mkt) ≠ 0.
//
// Inventory orphans were the root cause of the 6-month basket run leaving
// ~$96k of accumulated phantom exposure: stale-clear reset Bracket.pos to
// Flat without checking that POMS still had a real position. The same class
// of bug will hit any future strategy unless this pattern is used.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <optional>

#include "../../core/action.hpp"
#include "../../core/concepts.hpp"
#include "../../core/event.hpp"
#include "../../core/types.hpp"

namespace gb::strategies::util {

// Side+qty needed to bring an inventory back to zero. nullopt iff inv == 0.
struct FlattenOrder {
    Side side;       // Ask = sell to flatten a long; Bid = buy to flatten a short
    Lots qty;        // always > 0 when present
};

// Computes the order needed to flatten an inventory. Pure function — no
// side effects. Use this to decide whether action is needed before emitting.
template <class View>
inline std::optional<FlattenOrder>
flatten_intent(MarketId mkt, const View& view) noexcept {
    const Lots inv = view.inventory(mkt);
    if (inv.v == 0) return std::nullopt;
    return FlattenOrder{
        .side = (inv.v > 0) ? Side::Ask : Side::Bid,
        .qty  = Lots{(inv.v > 0) ? inv.v : -inv.v},
    };
}

// Emits a reduce-only market order to flatten any non-zero inventory on
// `mkt`. Returns the client_id of the emitted order, or 0 if no flatten
// was needed.
//
// Callers should:
//   1. Bump their per-strategy `next_cid_` counter and pass the new value as `cid`.
//   2. Use the returned cid to update their bracket/intent state so a
//      subsequent on_fill matches it cleanly.
//   3. Set their intent state to PendingExit (or equivalent) and restart
//      any stale-clear timer — the flatten itself can also fail and needs
//      the same lifecycle treatment as a regular exit intent.
//
// slip_cap_bps defaults to 100 (1%) — generous because we want the flatten
// to actually execute, not bounce on price-deviation checks during a moving
// market.
template <ActionEmitter E, class View>
inline std::uint32_t
emit_flatten(MarketId      mkt,
              TsNs          ts,
              const View&   view,
              E&            out,
              std::uint32_t cid,
              double        slip_cap_bps = 100.0,
              std::int64_t  max_chunk_lots = 0) noexcept {
    const auto f = flatten_intent(mkt, view);
    if (!f) return 0;
    // Chunking: when max_chunk_lots > 0 and the flatten qty exceeds it, emit
    // only that chunk now. Caller re-invokes on next tick to drain the rest.
    // Rationale (2026-06-02 incident): a full-size flatten on an over-sized
    // position can be rejected for insufficient free margin (the close itself
    // briefly requires margin) or post-only/rate-limit cascades. Smaller
    // chunks reduce the marginal margin requirement per submit and let the
    // unwind make progress instead of stalling on a single rejected order.
    Lots q = f->qty;
    if (max_chunk_lots > 0 && q.v > max_chunk_lots) q.v = max_chunk_lots;
    OrderIntent oi;
    oi.ts            = ts;
    oi.mkt           = mkt;
    oi.type          = OrderType::Market;
    oi.side          = f->side;
    oi.qty           = q;
    oi.price         = Ticks{0};
    oi.slip_cap_bps  = slip_cap_bps;
    oi.reduce_only   = true;
    oi.client_id     = cid;
    out.emit(Action{oi});
    return cid;
}

} // namespace gb::strategies::util
