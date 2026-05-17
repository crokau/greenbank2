// tests/test_sim_venue.cpp — SimVenue end-to-end on synthetic events.
//
// Drives a tiny event sequence directly via inject_event (bypassing .gbn).
// Verifies:
//   * MD events emit in time order.
//   * A market OrderIntent against a primed book produces a Fill.
//   * Ticks interleave at the configured cadence.

#include <vector>

#include "../core/event.hpp"
#include "../core/latency.hpp"
#include "../venue/sim_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

venue::SimVenue::Config make_cfg(LatencyModel lat = LatencyModel::zero(),
                                  std::uint64_t seed = 1) {
    venue::SimVenue::Config c;
    c.source_dir = "";   // skip file load
    c.markets    = {MarketId{0}};
    c.symbols    = {"X"};
    venue::MarketSpec ms{};
    ms.id = MarketId{0};
    ms.tick_size = 1.0;
    ms.lot_size  = 1.0;
    ms.taker_bps = 0.0;
    ms.maker_bps = 0.0;
    c.market_specs = {ms};
    c.latency    = lat;
    c.seed       = seed;
    c.tick_period_ns = 1'000'000'000;
    return c;
}

} // namespace

void run_sim_venue() {
    // ---------- 1. MD events are emitted in order
    {
        venue::SimVenue sv(make_cfg());
        BookSnapshot snap;
        snap.ts = TsNs{1'000'000'000};
        snap.mkt = MarketId{0};
        snap.bids.push_back({Ticks{99}, Lots{10}});
        snap.asks.push_back({Ticks{101}, Lots{10}});
        sv.inject_event(Event{snap});
        Trade t;
        t.recv_ts     = TsNs{2'000'000'000};
        t.exchange_ts = t.recv_ts;
        t.mkt = MarketId{0};
        t.price = Ticks{101};
        t.qty = Lots{1};
        t.aggressor = Side::Ask;
        sv.inject_event(Event{t});

        std::vector<Event> seen;
        auto cb = [&](const Event& e) { seen.push_back(e); };
        sv.run(cb);

        GB_REQUIRE(seen.size() >= 2u);
        // Timestamps non-decreasing.
        for (std::size_t i = 1; i < seen.size(); ++i) {
            GB_REQUIRE(event_ts(seen[i]).v >= event_ts(seen[i - 1]).v);
        }
    }
    // ---------- 2. Market order produces a Fill
    {
        venue::SimVenue sv(make_cfg());
        BookSnapshot snap;
        snap.ts = TsNs{1'000'000'000};
        snap.mkt = MarketId{0};
        snap.bids.push_back({Ticks{99}, Lots{10}});
        snap.asks.push_back({Ticks{101}, Lots{10}});
        sv.inject_event(Event{snap});

        std::vector<Event> seen;
        bool submitted_yet = false;
        auto cb = [&](const Event& e) {
            seen.push_back(e);
            // After we see the snapshot, submit a buy market order.
            if (!submitted_yet && std::holds_alternative<BookSnapshot>(e)) {
                submitted_yet = true;
                OrderIntent oi;
                oi.ts = event_ts(e);
                oi.mkt = MarketId{0};
                oi.type = OrderType::Market;
                oi.side = Side::Bid;
                oi.qty = Lots{2};
                oi.client_id = 7;
                sv.submit(Action{oi});
            }
        };
        sv.run(cb);

        bool saw_fill = false;
        bool saw_ack  = false;
        for (const auto& e : seen) {
            if (auto* f = std::get_if<Fill>(&e); f && f->client_id == 7) {
                GB_REQUIRE_EQ(f->qty.v, 2);
                GB_REQUIRE(f->side == Side::Bid);
                saw_fill = true;
            }
            if (auto* a = std::get_if<Ack>(&e); a && a->client_id == 7) saw_ack = true;
        }
        GB_REQUIRE(saw_fill);
        GB_REQUIRE(saw_ack);
    }
    // ---------- 3. Ticks interleave at cadence
    {
        venue::SimVenue sv(make_cfg());
        BookSnapshot s1; BookSnapshot s2;
        s1.ts = TsNs{1'000'000'000};
        s1.mkt = MarketId{0};
        s1.bids.push_back({Ticks{99}, Lots{1}});
        s1.asks.push_back({Ticks{101}, Lots{1}});
        s2.ts = TsNs{5'000'000'000};   // 4 sec later
        s2.mkt = MarketId{0};
        s2.bids.push_back({Ticks{99}, Lots{1}});
        s2.asks.push_back({Ticks{101}, Lots{1}});
        sv.inject_event(Event{s1});
        sv.inject_event(Event{s2});

        std::size_t n_ticks = 0;
        auto cb = [&](const Event& e) {
            if (std::holds_alternative<Tick>(e)) ++n_ticks;
        };
        sv.run(cb);
        GB_REQUIRE(n_ticks >= 3u);   // 4-sec gap, ticks every 1s.
    }
}
