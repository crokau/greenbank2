// tests/test_strategy_kyle_basket.cpp — drive KyleBasket through MockVenue;
// verify grace-period suppression and post-warm-up entry.
//
// Synthetic 6-market event stream:
//   * 1500 BTC trades with a strong positive Kyle bias over a 30-min span.
//   * Repeated mid prints to warm each market's RealizedVol.
//   * Hour-boundary Ticks to drive maybe_trigger.
//
// Two scenarios:
//   1. startup_grace = huge → POMS suppresses every emitted intent.
//   2. startup_grace = 0 + min_trades met → at least one basket fires.

#include <array>
#include <cstdio>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/kyle_basket.hpp"
#include "../venue/mock_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

void build_warmup_events(std::vector<Event>& evs, std::int64_t base_ts) {
    // Seed each of 6 markets with a 2-sided book.
    for (std::uint32_t m = 0; m < 6; ++m) {
        BookSnapshot s;
        s.ts = TsNs{base_ts};
        s.mkt = MarketId{m};
        s.bids.push_back({Ticks{1000 + std::int64_t(m) * 100 - 1}, Lots{10}});
        s.asks.push_back({Ticks{1000 + std::int64_t(m) * 100 + 1}, Lots{10}});
        evs.push_back(Event{s});
    }
    // 1500 BTC trades over 30 minutes, ALL ask-aggressor (positive signal).
    const std::int64_t signal_window_ns = 30LL * 60 * 1'000'000'000;
    const std::int64_t step = signal_window_ns / 1500;
    for (int i = 0; i < 1500; ++i) {
        Trade t;
        t.recv_ts     = TsNs{base_ts + i * step};
        t.exchange_ts = t.recv_ts;
        t.mkt = MarketId{0};
        t.price = Ticks{1000};
        t.qty = Lots{100};                  // big — well above any pctile
        t.aggressor = Side::Ask;
        t.id = static_cast<std::uint64_t>(i);
        evs.push_back(Event{t});
    }
    // Walk each market's mid forward 1 tick every minute for >100 minutes so
    // RealizedVol estimators warm AND each market crosses min_book_updates.
    // Move BOTH sides so the mid changes and vol > 0.
    for (int i = 1; i <= 150; ++i) {
        const std::int64_t ts = base_ts + i * 60LL * 1'000'000'000;
        const std::int64_t bump = (i % 2 == 0) ? 0 : 2;     // mid swings ±1
        for (std::uint32_t m = 0; m < 6; ++m) {
            const std::int64_t base_bid = 1000 + std::int64_t(m) * 100 - 1;
            const std::int64_t base_ask = 1000 + std::int64_t(m) * 100 + 1;
            BookDiff db;
            db.recv_ts = TsNs{ts}; db.exchange_ts = TsNs{ts};
            db.mkt = MarketId{m}; db.side = Side::Bid;
            db.price = Ticks{base_bid + bump}; db.qty = Lots{10};
            evs.push_back(Event{db});
            BookDiff da;
            da.recv_ts = TsNs{ts}; da.exchange_ts = TsNs{ts};
            da.mkt = MarketId{m}; da.side = Side::Ask;
            da.price = Ticks{base_ask + bump}; da.qty = Lots{10};
            evs.push_back(Event{da});
            // Also delete the prior bid/ask to keep the book one-level.
            BookDiff db_del;
            db_del.recv_ts = TsNs{ts}; db_del.exchange_ts = TsNs{ts};
            db_del.mkt = MarketId{m}; db_del.side = Side::Bid;
            db_del.price = Ticks{base_bid + (bump == 0 ? 2 : 0)}; db_del.qty = Lots{0};
            evs.push_back(Event{db_del});
            BookDiff da_del;
            da_del.recv_ts = TsNs{ts}; da_del.exchange_ts = TsNs{ts};
            da_del.mkt = MarketId{m}; da_del.side = Side::Ask;
            da_del.price = Ticks{base_ask + (bump == 0 ? 2 : 0)}; da_del.qty = Lots{0};
            evs.push_back(Event{da_del});
        }
    }
    // Final hour-boundary Tick to drive maybe_trigger.
    Tick tick;
    tick.ts = TsNs{base_ts + 2LL * 3600 * 1'000'000'000};
    evs.push_back(Event{tick});
}

} // namespace

void run_strategy_kyle_basket() {
    // -------------------------------------------------- grace-period suppresses
    {
        venue::MockVenue mock;
        build_warmup_events(mock.events, 0);
        AuditLog audit; audit.open("/dev/null");

        strategies::KyleBasket::Params sp;
        sp.startup_grace_ns = INT64_MAX / 4;     // never warm
        sp.usd_per_leg = 5000.0;  // mid≈1000, lot=1 → ~5 lots/leg in this fixture
        strategies::KyleBasket strat(sp);

        auto poms = make_poms(mock, std::move(strat), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        poms.run();
        GB_REQUIRE_EQ(mock.captured.size(), 0u);
    }
    // -------------------------------------------------- post-grace at least 1 basket
    {
        venue::MockVenue mock;
        build_warmup_events(mock.events, 0);
        AuditLog audit; audit.open("/dev/null");

        strategies::KyleBasket::Params sp;
        sp.startup_grace_ns = 0;
        sp.long_thresh = -100.0;     // always trigger long
        sp.short_thresh = -200.0;
        sp.usd_per_leg = 5000.0;  // mid≈1000, lot=1 → ~5 lots/leg in this fixture
        sp.hour_ns = 60LL * 1'000'000'000;
        strategies::KyleBasket strat(sp);

        auto poms = make_poms(mock, std::move(strat), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        poms.run();
        // At minimum the BTC market should have received a basket entry.
        GB_REQUIRE(mock.captured.size() >= 1u);
        // First captured action should be an OrderIntent on some market.
        GB_REQUIRE(std::holds_alternative<OrderIntent>(mock.captured.front()));
    }
}
