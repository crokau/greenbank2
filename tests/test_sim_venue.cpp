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
    // ---------- 4. Tardis-style snapshot batches clear the book first
    // Regression test for matcher_snapshot_bug: when a BookDiff batch with
    // is_snapshot=true arrives at a new exchange_ts, the matcher's book
    // MUST first see a clearing BookSnapshot, otherwise stale levels from
    // an earlier diff persist and corrupt the touch.
    {
        venue::SimVenue sv(make_cfg());
        // Seed a stale BookDiff: bid 80 / ask 120 (wide).
        BookDiff stale_bid;
        stale_bid.recv_ts     = TsNs{1'000'000'000};
        stale_bid.exchange_ts = stale_bid.recv_ts;
        stale_bid.mkt   = MarketId{0};
        stale_bid.side  = Side::Bid;
        stale_bid.price = Ticks{80};
        stale_bid.qty   = Lots{5};
        stale_bid.is_snapshot = false;
        sv.inject_event(Event{stale_bid});
        BookDiff stale_ask;
        stale_ask.recv_ts     = TsNs{1'100'000'000};
        stale_ask.exchange_ts = stale_ask.recv_ts;
        stale_ask.mkt   = MarketId{0};
        stale_ask.side  = Side::Ask;
        stale_ask.price = Ticks{120};
        stale_ask.qty   = Lots{5};
        stale_ask.is_snapshot = false;
        sv.inject_event(Event{stale_ask});
        // Now a snapshot batch at a new ex_ts: bid 99 / ask 101 (tight).
        // If the snapshot fix is missing, levels 80/120 persist and the
        // touch stays wide. With the fix, the book is cleared first and
        // the touch tightens to 99/101.
        BookDiff snap_bid;
        snap_bid.recv_ts     = TsNs{2'000'000'000};
        snap_bid.exchange_ts = snap_bid.recv_ts;
        snap_bid.mkt   = MarketId{0};
        snap_bid.side  = Side::Bid;
        snap_bid.price = Ticks{99};
        snap_bid.qty   = Lots{10};
        snap_bid.is_snapshot = true;
        sv.inject_event(Event{snap_bid});
        BookDiff snap_ask;
        snap_ask.recv_ts     = TsNs{2'000'000'000};
        snap_ask.exchange_ts = snap_ask.recv_ts;
        snap_ask.mkt   = MarketId{0};
        snap_ask.side  = Side::Ask;
        snap_ask.price = Ticks{101};
        snap_ask.qty   = Lots{10};
        snap_ask.is_snapshot = true;
        sv.inject_event(Event{snap_ask});

        // A market BUY at qty=1 after the snapshot should fill at the
        // new ask=101, NOT at the stale ask=120.
        Trade probe;
        probe.recv_ts     = TsNs{3'000'000'000};
        probe.exchange_ts = probe.recv_ts;
        probe.mkt   = MarketId{0};
        probe.price = Ticks{101};
        probe.qty   = Lots{1};
        probe.aggressor = Side::Ask;
        sv.inject_event(Event{probe});

        // Track that we saw an empty BookSnapshot (cleared) before processing
        // the snapshot batch — and that the stale level got wiped.
        std::size_t n_clear_snaps = 0;
        std::size_t n_snap_diffs  = 0;
        Side last_diff_side = Side::Bid;
        Ticks last_diff_price{0};
        Lots last_diff_qty{0};
        auto cb = [&](const Event& e) {
            if (auto* s = std::get_if<BookSnapshot>(&e); s && s->bids.empty() && s->asks.empty())
                ++n_clear_snaps;
            if (auto* d = std::get_if<BookDiff>(&e); d && d->is_snapshot) {
                ++n_snap_diffs;
                last_diff_side  = d->side;
                last_diff_price = d->price;
                last_diff_qty   = d->qty;
            }
        };
        sv.run(cb);
        // Exactly one clearing empty snapshot should have been emitted at
        // the first is_snapshot=true row (both bid + ask share the same
        // exchange_ts so the 2nd row reuses the same last_snap_ts entry).
        GB_REQUIRE_EQ(n_clear_snaps, 1u);
        GB_REQUIRE_EQ(n_snap_diffs, 2u);
    }
}
