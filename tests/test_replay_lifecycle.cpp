// tests/test_replay_lifecycle.cpp — proves the 1-for-1 live↔sim parity contract.
//
// The Recorder writes Ack + Fill events to <prefix>_<sym>_lifecycle.gbn.
// SimVenue in SourceKind::Replay loads that file and emits the same Ack/
// Fill events into the strategy — bypassing the matcher entirely. The
// strategy in Replay mode sees EXACTLY what live saw: same fill prices,
// same fees, same ack states, same order ids.
//
// This is what makes "perfect replay" a real guarantee instead of an
// aspiration — any divergence between live and replay is a record→read
// asymmetry caught right here.
#include <cstdio>
#include <filesystem>
#include <string>
#include <unistd.h>
#include <vector>

#include "test_harness.hpp"

#include "../core/event.hpp"
#include "../core/types.hpp"
#include "../venue/recorder.hpp"
#include "../venue/sim_venue.hpp"

using namespace gb;
using namespace gb::venue;

namespace {

std::string make_tmp_prefix() {
    auto p = std::filesystem::temp_directory_path() /
             ("gb2_lifecycle_parity_" + std::to_string(::getpid()));
    std::filesystem::create_directories(p);
    return (p / "rec").string();
}

bool ack_equal(const Ack& a, const Ack& b) noexcept {
    return a.ts.v == b.ts.v && a.mkt.v == b.mkt.v &&
           a.oid.v == b.oid.v && a.client_id == b.client_id &&
           a.state == b.state && a.reason == b.reason;
}
bool fill_equal(const Fill& a, const Fill& b) noexcept {
    return a.ts.v == b.ts.v && a.mkt.v == b.mkt.v &&
           a.oid.v == b.oid.v && a.client_id == b.client_id &&
           a.price.v == b.price.v && a.qty.v == b.qty.v &&
           a.side == b.side && a.maker == b.maker && a.fee_usd == b.fee_usd;
}

} // anon

void run_replay_lifecycle() {
    const std::string prefix = make_tmp_prefix();

    // ---- Synthetic life of an order: Submit → Resting Ack → 2 Fills → Done.
    const MarketId M0{0};
    Ack a1{TsNs{100}, M0, OrderId{42}, /*client_id*/777, AckState::Resting,  0};
    Fill f1{TsNs{200}, M0, OrderId{42}, 777, Ticks{10001}, Lots{50}, Side::Ask, /*maker*/false, 0.025};
    Fill f2{TsNs{300}, M0, OrderId{42}, 777, Ticks{10002}, Lots{30}, Side::Ask, false,         0.015};
    Ack a2{TsNs{400}, M0, OrderId{42}, 777, AckState::Done, 0};

    // Also seed at least one Trade + one BookDiff so the SimVenue replay has
    // the supporting MD streams (otherwise the matcher trips trying to look
    // up a market — though in Replay mode it's bypassed, the loader still
    // opens the per-market trade/book files).
    Trade t1{TsNs{50}, TsNs{45}, M0, Ticks{10000}, Lots{1}, Side::Ask, 1};
    BookDiff b1{TsNs{50}, TsNs{45}, M0, Side::Bid, Ticks{10000}, Lots{100}};
    BookDiff b2{TsNs{50}, TsNs{45}, M0, Side::Ask, Ticks{10001}, Lots{100}};

    // ---- Write everything through the Recorder.
    {
        std::vector<Recorder::SymbolSpec> syms = {{"TST", 0.1, 0.001}};
        Recorder rec(prefix, std::span<const Recorder::SymbolSpec>{syms});
        rec.record(Event{t1});
        rec.record(Event{b1});
        rec.record(Event{b2});
        rec.record(Event{a1});
        rec.record(Event{f1});
        rec.record(Event{f2});
        rec.record(Event{a2});
    }   // Recorder dtor closes + patches headers

    // ---- Confirm the lifecycle.gbn file exists and is non-empty.
    const std::string lf = prefix + "_TST_lifecycle.gbn";
    GB_REQUIRE(std::filesystem::exists(lf));
    GB_REQUIRE(std::filesystem::file_size(lf) >
               sizeof(canon::GBNHeader));   // header + at least one record

    // ---- Re-read via SimVenue::Replay; capture every event handed to the
    // handler. Skip Ticks (heartbeat noise).
    SimVenue::Config cfg{};
    cfg.source_dir   = std::filesystem::path(prefix).parent_path().string();
    cfg.markets      = {M0};
    cfg.symbols      = {"rec_TST"};   // matches prefix's basename
    cfg.market_specs = { MarketSpec{M0, 0.1, 0.001, 2.0, 4.5} };
    cfg.source_kind  = SimVenue::SourceKind::Replay;
    cfg.latency      = LatencyModel::zero();
    cfg.no_sleep     = true;

    std::vector<Ack>  acks_seen;
    std::vector<Fill> fills_seen;
    auto handler = [&](const Event& e) {
        if (auto* a = std::get_if<Ack>(&e))  acks_seen.push_back(*a);
        if (auto* f = std::get_if<Fill>(&e)) fills_seen.push_back(*f);
    };

    {
        SimVenue v(cfg);
        v.run(handler);
    }

    // ---- The parity assertions: every Ack & Fill replays bit-equal.
    GB_REQUIRE_EQ(acks_seen.size(),  static_cast<std::size_t>(2));
    GB_REQUIRE_EQ(fills_seen.size(), static_cast<std::size_t>(2));
    GB_REQUIRE(ack_equal(acks_seen[0],  a1));
    GB_REQUIRE(ack_equal(acks_seen[1],  a2));
    GB_REQUIRE(fill_equal(fills_seen[0], f1));
    GB_REQUIRE(fill_equal(fills_seen[1], f2));

    // ---- Negative case: in Simulate mode, the matcher generates fills from
    // strategy actions — the recorded lifecycle.gbn must NOT be consumed.
    SimVenue::Config cfg2 = cfg;
    cfg2.source_kind = SimVenue::SourceKind::Simulate;
    std::vector<Ack>  acks_sim;
    std::vector<Fill> fills_sim;
    auto handler2 = [&](const Event& e) {
        if (auto* a = std::get_if<Ack>(&e))  acks_sim.push_back(*a);
        if (auto* f = std::get_if<Fill>(&e)) fills_sim.push_back(*f);
    };
    {
        SimVenue v(cfg2);
        v.run(handler2);
    }
    GB_REQUIRE_EQ(acks_sim.size(),  static_cast<std::size_t>(0));
    GB_REQUIRE_EQ(fills_sim.size(), static_cast<std::size_t>(0));

    // cleanup
    std::filesystem::remove_all(std::filesystem::path(prefix).parent_path());
}
