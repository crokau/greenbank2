// tests/test_strategy_vwap_sale.cpp — VwapSale time-slicing + finish-on-target.

#include <cstdio>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/vwap_sale.hpp"
#include "../venue/mock_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

// Seed market 0 with a 2-sided book. Mid = 100 ticks (with default tick/lot
// of 1.0, that means mid_usd = $100, lot = 1 unit → target_usd of $X →
// X lots).
void seed_book(std::vector<Event>& evs, std::int64_t ts) {
    BookSnapshot s;
    s.ts = TsNs{ts};
    s.mkt = MarketId{0};
    s.bids.push_back({Ticks{99},  Lots{100}});
    s.asks.push_back({Ticks{101}, Lots{100}});
    evs.push_back(Event{s});
}

// Heartbeat ticks at the given cadence.
void heartbeats(std::vector<Event>& evs, std::int64_t base_ts,
                 std::int64_t step_ns, int n) {
    for (int i = 1; i <= n; ++i) {
        Tick t; t.ts = TsNs{base_ts + i * step_ns};
        evs.push_back(Event{t});
    }
}

} // namespace

void run_strategy_vwap_sale() {
    // ---- 1. Time-sliced emission: target 100, 10 slices of 10 over 10 min
    {
        venue::MockVenue mv;
        const std::int64_t base = 1'000'000'000'000;
        seed_book(mv.events, base);
        // 12 minutes of 1-Hz ticks so the strategy fires 10 slices.
        heartbeats(mv.events, base, 1'000'000'000LL, 12 * 60);

        strategies::VwapSale::Params p;
        p.mkt              = MarketId{0};
        p.target_usd       = 10'000;   // mid=100, lot=1 → 100 lots
        p.direction        = Side::Ask;
        p.duration_ns      = 10LL * 60 * 1'000'000'000;   // 10 min
        p.slice_period_ns  = 60LL * 1'000'000'000;         // 1 min
        p.startup_grace_ns = 0;
        strategies::VwapSale strat(p);

        AuditLog audit;
        auto poms = make_poms(mv, std::move(strat), audit,
            risk::KillSwitch{"/tmp/__nope__"});
        poms.run();

        // 10 slices of 10 lots = 100 captured intents.
        std::size_t intents = 0, total_qty = 0;
        bool all_reduce_only = true, all_ask = true, all_market = true;
        for (const auto& a : mv.captured) {
            if (const auto* oi = std::get_if<OrderIntent>(&a)) {
                ++intents;
                total_qty += static_cast<std::size_t>(oi->qty.v);
                if (!oi->reduce_only) all_reduce_only = false;
                if (oi->side != Side::Ask) all_ask = false;
                if (oi->type != OrderType::Market) all_market = false;
            }
        }
        GB_REQUIRE_EQ(intents,   std::size_t(10));
        GB_REQUIRE_EQ(total_qty, std::size_t(100));
        GB_REQUIRE(all_reduce_only);
        GB_REQUIRE(all_ask);
        GB_REQUIRE(all_market);
    }

    // ---- 2. Residual on last slice: target 105 / 10 slices → 9×10 + 1×15
    {
        venue::MockVenue mv;
        const std::int64_t base = 1'000'000'000'000;
        seed_book(mv.events, base);
        heartbeats(mv.events, base, 1'000'000'000LL, 12 * 60);

        strategies::VwapSale::Params p;
        p.mkt              = MarketId{0};
        p.target_usd       = 10'500;   // mid=100, lot=1 → 105 lots
        p.direction        = Side::Ask;
        p.duration_ns      = 10LL * 60 * 1'000'000'000;
        p.slice_period_ns  = 60LL * 1'000'000'000;
        p.startup_grace_ns = 0;
        strategies::VwapSale strat(p);

        AuditLog audit;
        auto poms = make_poms(mv, std::move(strat), audit,
            risk::KillSwitch{"/tmp/__nope__"});
        poms.run();

        // Last slice carries the residual: exact target.
        std::size_t total_qty = 0, max_qty = 0;
        for (const auto& a : mv.captured)
            if (const auto* oi = std::get_if<OrderIntent>(&a)) {
                total_qty += static_cast<std::size_t>(oi->qty.v);
                max_qty = std::max(max_qty, static_cast<std::size_t>(oi->qty.v));
            }
        GB_REQUIRE_EQ(total_qty, std::size_t(105));
        GB_REQUIRE_EQ(max_qty,   std::size_t(15));   // the residual-carrying slice
    }

    // ---- 3. Stops at target: extra runtime past duration → no more intents
    {
        venue::MockVenue mv;
        const std::int64_t base = 1'000'000'000'000;
        seed_book(mv.events, base);
        // 30 min of ticks; strategy should only fire in the first 10 min.
        heartbeats(mv.events, base, 1'000'000'000LL, 30 * 60);

        strategies::VwapSale::Params p;
        p.mkt              = MarketId{0};
        p.target_usd       = 2'000;    // mid=100, lot=1 → 20 lots
        p.direction        = Side::Ask;
        p.duration_ns      = 10LL * 60 * 1'000'000'000;
        p.slice_period_ns  = 60LL * 1'000'000'000;
        p.startup_grace_ns = 0;
        strategies::VwapSale strat(p);

        AuditLog audit;
        auto poms = make_poms(mv, std::move(strat), audit,
            risk::KillSwitch{"/tmp/__nope__"});
        poms.run();

        std::size_t total_qty = 0;
        for (const auto& a : mv.captured)
            if (const auto* oi = std::get_if<OrderIntent>(&a))
                total_qty += static_cast<std::size_t>(oi->qty.v);
        GB_REQUIRE_EQ(total_qty, std::size_t(20));
    }
}
