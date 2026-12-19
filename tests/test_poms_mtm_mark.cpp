// tests/test_poms_mtm_mark.cpp — regression guard for Finding #1.
//
// Contract: POMS must re-mark held inventory to the latest mid on every
// price-moving event (book/trade) and on the 1 Hz Tick — NOT only on fills /
// funding. Before the fix, mtm_ (and peak/trough/max-drawdown, and the
// view.mtm() that strategy dd-gates + MaxDailyLoss read) stayed frozen between
// fills, so a position bleeding via price moves was invisible until the next
// fill.
//
// This test holds a starting position, feeds book diffs that move the mid with
// ZERO fills (the strategy emits nothing), and asserts the mark tracks price in
// both directions. On the pre-fix code mtm() never moves off its initial value
// and these assertions fail.

#include <vector>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/latency.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../venue/sim_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

// Minimal Strategy that never emits an Action. Satisfies the Strategy concept.
struct NullStrategy {
    static constexpr std::string_view name() noexcept { return "null"; }
    WarmupSpec warmup() const noexcept { return WarmupSpec{}; }
    template <ActionEmitter E, class View>
    void on_event(const Event&, E&, const View&) noexcept {}
};

venue::SimVenue::Config make_cfg() {
    venue::SimVenue::Config c;
    c.source_dir = "";
    c.markets    = {MarketId{0}};
    c.symbols    = {"X"};
    venue::MarketSpec ms{};
    ms.id = MarketId{0};
    ms.tick_size = 1.0;
    ms.lot_size  = 1.0;
    ms.maker_bps = 0.0;
    ms.taker_bps = 0.0;
    c.market_specs   = {ms};
    c.latency        = LatencyModel::zero();
    c.seed           = 1;
    c.tick_period_ns = 1'000'000'000;
    return c;
}

// One-level book snapshot at a given bid/ask, stamped at ts.
BookSnapshot snap_at(std::int64_t ts, std::int64_t bid, std::int64_t ask) {
    BookSnapshot s;
    s.ts  = TsNs{ts};
    s.mkt = MarketId{0};
    s.bids.push_back({Ticks{bid}, Lots{10}});
    s.asks.push_back({Ticks{ask}, Lots{10}});
    return s;
}

} // namespace

void run_poms_mtm_mark() {
    venue::SimVenue sv(make_cfg());
    AuditLog audit;   // not opened → record() is a no-op; we only read mtm()

    auto poms = make_poms(sv, NullStrategy{}, audit);
    poms.set_market_spec(MarketId{0}, 1.0, 1.0);
    poms.set_starting_cash(0.0);                 // mtm == inventory value only
    poms.set_starting_position(MarketId{0}, Lots{10});   // long 10 lots

    // Mid 100 → 90 → 110, several seconds apart so Ticks interleave too.
    sv.inject_event(Event{snap_at(1'000'000'000, 99,  101)});   // mid 100
    sv.inject_event(Event{snap_at(4'000'000'000, 89,   91)});   // mid  90
    sv.inject_event(Event{snap_at(7'000'000'000, 109, 111)});   // mid 110
    poms.run();

    // After the run the strategy never traded: inventory is still +10, cash 0.
    // The mark must reflect the FINAL mid (110): 10 lots × 110 = 1100.
    // Pre-fix: mtm() == 0 (never recomputed off the starting cash). Post-fix it
    // tracks the book.
    const double final_mtm = poms.mtm();
    GB_REQUIRE(final_mtm > 1099.0 && final_mtm < 1101.0);   // == 1100
    GB_REQUIRE_EQ(poms.inventory(MarketId{0}).v, 10);
    GB_REQUIRE(poms.cash() == 0.0);

    // The intermediate dip to mid 90 (mtm 900) must have been captured as a
    // drawdown from the 1000 peak — surfaced via the summary's max_drawdown.
    const std::string js = poms.summary_json();
    // Crude but dependency-free: the drawdown field must be present and the
    // value immediately after it must be non-zero (≈100 = 10 lots × 10 ticks).
    const std::string key = "\"max_drawdown_usd\":";
    const auto p = js.find(key);
    GB_REQUIRE(p != std::string::npos);
    if (p != std::string::npos) {
        const double dd = std::atof(js.c_str() + p + key.size());
        GB_REQUIRE(dd > 90.0);   // captured the ~100 dip; pre-fix this is 0
    }
}
