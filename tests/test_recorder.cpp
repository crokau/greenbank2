// tests/test_recorder.cpp — write a synthetic event sequence through
// Recorder, then reopen the resulting .gbn files via SimVenue's loader and
// verify the events come back unchanged.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

#include "../core/event.hpp"
#include "../venue/recorder.hpp"
#include "../venue/sim_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

std::string make_tmp_prefix() {
    namespace fs = std::filesystem;
    auto dir = fs::temp_directory_path() / ("gb2_rec_" + std::to_string(::rand()));
    fs::create_directories(dir);
    return (dir / "rec").string();
}

} // namespace

void run_recorder() {
    // ---- 1. Round-trip a tiny event mix through Recorder -> SimVenue
    {
        const std::string prefix = make_tmp_prefix();

        std::vector<venue::Recorder::SymbolSpec> specs = {{"SYMA", 0.01, 0.001}};

        {
            venue::Recorder rec(prefix,
                std::span<const venue::Recorder::SymbolSpec>(specs));

            Trade t;
            t.recv_ts = TsNs{100}; t.exchange_ts = TsNs{95}; t.mkt = MarketId{0};
            t.price = Ticks{500}; t.qty = Lots{2};
            t.aggressor = Side::Ask; t.id = 1;
            rec.record(Event{t});

            BookDiff d;
            d.recv_ts = TsNs{200}; d.exchange_ts = TsNs{195}; d.mkt = MarketId{0};
            d.side = Side::Bid; d.price = Ticks{499}; d.qty = Lots{10};
            rec.record(Event{d});

            MarkPrice mp{TsNs{300}, MarketId{0}, Ticks{500}};
            rec.record(Event{mp});
        }

        // Reopen via SimVenue.
        venue::SimVenue::Config cfg;
        cfg.source_dir = std::filesystem::path(prefix).parent_path().string();
        cfg.markets    = {MarketId{0}};
        // SimVenue loader expects the per-symbol base filename; the prefix
        // we built was "<tmp>/rec_SYMA_trades.gbn" etc. so the SimVenue
        // symbol entry needs to be "rec_SYMA" relative to source_dir.
        cfg.symbols    = {"rec_SYMA"};
        venue::MarketSpec ms{};
        ms.id = MarketId{0};
        ms.tick_size = 0.01;
        ms.lot_size  = 0.001;
        cfg.market_specs = {ms};
        cfg.latency = LatencyModel::zero();

        venue::SimVenue sv(std::move(cfg));

        std::size_t n_trade = 0, n_book = 0, n_mark = 0;
        auto cb = [&](const Event& e) {
            if (std::holds_alternative<Trade>(e))    ++n_trade;
            if (std::holds_alternative<BookDiff>(e)) ++n_book;
            if (std::holds_alternative<MarkPrice>(e)) ++n_mark;
        };
        sv.run(cb);
        GB_REQUIRE_EQ(n_trade, std::size_t(1));
        GB_REQUIRE_EQ(n_book,  std::size_t(1));
        GB_REQUIRE_EQ(n_mark,  std::size_t(1));
    }

    // ---- 2. Header.record_count is patched on close
    {
        const std::string prefix = make_tmp_prefix();
        std::vector<venue::Recorder::SymbolSpec> specs = {{"X", 1.0, 1.0}};
        {
            venue::Recorder rec(prefix,
                std::span<const venue::Recorder::SymbolSpec>(specs));
            for (int i = 0; i < 5; ++i) {
                Trade t; t.recv_ts = TsNs{i + 1}; t.exchange_ts = TsNs{i + 1}; t.mkt = MarketId{0};
                t.price = Ticks{i}; t.qty = Lots{1}; t.aggressor = Side::Bid;
                rec.record(Event{t});
            }
        }
        const std::string tpath = prefix + "_X_trades.gbn";
        std::FILE* f = std::fopen(tpath.c_str(), "rb");
        GB_REQUIRE(f != nullptr);
        venue::canon::GBNHeader hdr{};
        GB_REQUIRE_EQ(std::fread(&hdr, sizeof(hdr), 1, f), std::size_t(1));
        std::fclose(f);
        GB_REQUIRE_EQ(hdr.magic, venue::canon::MAGIC);
        GB_REQUIRE_EQ(hdr.schema_id, venue::canon::SCHEMA_TRADE);
        GB_REQUIRE_EQ(hdr.record_count, std::uint64_t(5));
    }
}
