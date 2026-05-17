// tests/test_event_action.cpp — Event/Action variants and free helpers.
#include "../core/action.hpp"
#include "../core/event.hpp"
#include "test_harness.hpp"

using namespace gb;

void run_event_action() {
    {
        // Two-clock event: recv_ts then exchange_ts. event_ts() returns recv_ts.
        Trade tr{TsNs{1000}, TsNs{900}, MarketId{2}, Ticks{100}, Lots{5}, Side::Ask, 7};
        Event e{tr};
        GB_REQUIRE_EQ(event_ts(e).v, 1000);
        GB_REQUIRE_EQ(event_exchange_ts(e).v, 900);
        GB_REQUIRE_EQ(event_market(e).v, 2u);
        GB_REQUIRE(event_kind(e) == EventKind::Trade);
    }
    {
        BookDiff d{TsNs{2000}, TsNs{1950}, MarketId{0}, Side::Bid, Ticks{99}, Lots{10}};
        Event e{d};
        GB_REQUIRE_EQ(event_ts(e).v, 2000);
        GB_REQUIRE_EQ(event_exchange_ts(e).v, 1950);
        GB_REQUIRE(event_kind(e) == EventKind::BookDiff);
    }
    {
        Tick t{TsNs{3000}};
        Event e{t};
        GB_REQUIRE_EQ(event_ts(e).v, 3000);
        GB_REQUIRE_EQ(event_market(e).v, 0u);
        GB_REQUIRE(event_kind(e) == EventKind::Tick);
    }
    {
        BookSnapshot s;
        s.ts  = TsNs{4000};
        s.mkt = MarketId{1};
        s.bids.push_back({Ticks{99}, Lots{1}});
        s.asks.push_back({Ticks{101}, Lots{1}});
        Event e{s};
        GB_REQUIRE(event_kind(e) == EventKind::BookSnapshot);
        GB_REQUIRE_EQ(event_ts(e).v, 4000);
    }
    {
        // Action variant.
        OrderIntent oi{TsNs{1}, MarketId{0}, OrderType::Limit, Side::Bid,
                       Lots{1}, Ticks{100}, 0.0, false, 42};
        Action a{oi};
        GB_REQUIRE(std::holds_alternative<OrderIntent>(a));
        const auto& got = std::get<OrderIntent>(a);
        GB_REQUIRE_EQ(got.client_id, 42u);
        GB_REQUIRE(got.side == Side::Bid);
        GB_REQUIRE(got.type == OrderType::Limit);
    }
    {
        Ack ack;
        ack.ts = TsNs{5000};
        ack.mkt = MarketId{3};
        ack.state = AckState::Resting;
        Event e{ack};
        GB_REQUIRE(event_kind(e) == EventKind::Ack);
        GB_REQUIRE_EQ(event_market(e).v, 3u);
    }
}
