// tests/test_two_clock_parity.cpp — the load-bearing assertion for the
// two-clock invariant (see core/event.hpp Trade/BookDiff comment).
//
// Builds Trade + BookDiff events with DISTINCT exchange_ts vs recv_ts,
// writes them through the Recorder, re-reads via SimVenue::Replay, and
// asserts both clocks survive bit-equal. If the live-recording path ever
// regresses to "stamp recv_ts into both fields", this test trips first.
//
// This is the same shape that gb_ingest produces from a Tardis CSV.gz —
// so the Tardis-fed sim and the live-recording sim both come back through
// SimVenue with the two clocks intact. Live ↔ Tardis stays 1-for-1.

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
             ("gb2_two_clock_parity_" + std::to_string(::getpid()));
    std::filesystem::create_directories(p);
    return (p / "rec").string();
}

} // anon

void run_two_clock_parity() {
    const std::string prefix = make_tmp_prefix();
    const MarketId M0{0};

    // recv_ts strictly greater than exchange_ts — the realistic shape (the
    // venue stamped earlier than our gateway received it).
    Trade    t1{TsNs{200}, TsNs{180}, M0, Ticks{10000}, Lots{1}, Side::Ask, 7};
    Trade    t2{TsNs{300}, TsNs{270}, M0, Ticks{10001}, Lots{2}, Side::Bid, 8};
    BookDiff b1{TsNs{210}, TsNs{190}, M0, Side::Bid, Ticks{9999},  Lots{50}};
    BookDiff b2{TsNs{310}, TsNs{280}, M0, Side::Ask, Ticks{10002}, Lots{60}};

    {
        std::vector<Recorder::SymbolSpec> syms = {{"TST", 0.1, 0.001}};
        Recorder rec(prefix, std::span<const Recorder::SymbolSpec>{syms});
        rec.record(Event{t1});
        rec.record(Event{b1});
        rec.record(Event{t2});
        rec.record(Event{b2});
    }

    SimVenue::Config cfg{};
    cfg.source_dir   = std::filesystem::path(prefix).parent_path().string();
    cfg.markets      = {M0};
    cfg.symbols      = {"rec_TST"};
    cfg.market_specs = { MarketSpec{M0, 0.1, 0.001, 2.0, 4.5} };
    cfg.source_kind  = SimVenue::SourceKind::Simulate;
    cfg.latency      = LatencyModel::zero();
    cfg.no_sleep     = true;

    std::vector<Trade>    trades_seen;
    std::vector<BookDiff> books_seen;
    auto handler = [&](const Event& e) {
        if (auto* t = std::get_if<Trade>(&e))    trades_seen.push_back(*t);
        if (auto* d = std::get_if<BookDiff>(&e)) books_seen.push_back(*d);
    };

    {
        SimVenue v(cfg);
        v.run(handler);
    }

    // Distinct clocks round-trip bit-equal.
    GB_REQUIRE_EQ(trades_seen.size(), static_cast<std::size_t>(2));
    GB_REQUIRE_EQ(books_seen.size(),  static_cast<std::size_t>(2));

    GB_REQUIRE_EQ(trades_seen[0].recv_ts.v,     t1.recv_ts.v);
    GB_REQUIRE_EQ(trades_seen[0].exchange_ts.v, t1.exchange_ts.v);
    GB_REQUIRE(trades_seen[0].recv_ts.v != trades_seen[0].exchange_ts.v);

    GB_REQUIRE_EQ(trades_seen[1].recv_ts.v,     t2.recv_ts.v);
    GB_REQUIRE_EQ(trades_seen[1].exchange_ts.v, t2.exchange_ts.v);

    GB_REQUIRE_EQ(books_seen[0].recv_ts.v,     b1.recv_ts.v);
    GB_REQUIRE_EQ(books_seen[0].exchange_ts.v, b1.exchange_ts.v);
    GB_REQUIRE(books_seen[0].recv_ts.v != books_seen[0].exchange_ts.v);

    GB_REQUIRE_EQ(books_seen[1].recv_ts.v,     b2.recv_ts.v);
    GB_REQUIRE_EQ(books_seen[1].exchange_ts.v, b2.exchange_ts.v);

    // event_ts vs event_exchange_ts helpers report the two clocks separately.
    Event ev{t1};
    GB_REQUIRE_EQ(event_ts(ev).v,          200);
    GB_REQUIRE_EQ(event_exchange_ts(ev).v, 180);
    GB_REQUIRE(event_ts(ev).v != event_exchange_ts(ev).v);

    std::filesystem::remove_all(std::filesystem::path(prefix).parent_path());
}
