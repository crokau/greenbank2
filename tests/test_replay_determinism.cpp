// tests/test_replay_determinism.cpp — same Config + seed → identical
// audit log byte-for-byte.

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../core/event.hpp"
#include "../core/latency.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/kyle_basket.hpp"
#include "../venue/sim_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

void inject_basket_warmup(venue::SimVenue& sv, std::int64_t base_ts) {
    for (std::uint32_t m = 0; m < 6; ++m) {
        BookSnapshot s;
        s.ts = TsNs{base_ts};
        s.mkt = MarketId{m};
        s.bids.push_back({Ticks{1000 + std::int64_t(m)*100 - 1}, Lots{10}});
        s.asks.push_back({Ticks{1000 + std::int64_t(m)*100 + 1}, Lots{10}});
        sv.inject_event(Event{s});
    }
    const std::int64_t signal_window_ns = 30LL * 60 * 1'000'000'000;
    const std::int64_t step = signal_window_ns / 1500;
    for (int i = 0; i < 1500; ++i) {
        Trade t;
        t.recv_ts     = TsNs{base_ts + i * step};
        t.exchange_ts = t.recv_ts;
        t.mkt = MarketId{0};
        t.price = Ticks{1000};
        t.qty = Lots{100};
        t.aggressor = Side::Ask;
        t.id = static_cast<std::uint64_t>(i);
        sv.inject_event(Event{t});
    }
    for (int i = 1; i <= 150; ++i) {
        const std::int64_t ts = base_ts + i * 60LL * 1'000'000'000;
        for (std::uint32_t m = 0; m < 6; ++m) {
            BookDiff d;
            d.recv_ts     = TsNs{ts};
            d.exchange_ts = TsNs{ts};
            d.mkt = MarketId{m};
            d.side = Side::Bid;
            d.price = Ticks{1000 + std::int64_t(m)*100 - 1 + (i % 2)};
            d.qty = Lots{10};
            sv.inject_event(Event{d});
        }
    }
}

std::string slurp(const std::string& p) {
    std::ifstream f(p);
    std::stringstream ss; ss << f.rdbuf();
    return ss.str();
}

venue::SimVenue::Config base_cfg() {
    venue::SimVenue::Config c;
    c.markets.clear();
    c.symbols.clear();
    c.market_specs.clear();
    for (std::uint32_t m = 0; m < 6; ++m) {
        c.markets.push_back(MarketId{m});
        c.symbols.push_back("X" + std::to_string(m));
        venue::MarketSpec s{};
        s.id = MarketId{m};
        s.tick_size = 1.0;
        s.lot_size  = 1.0;
        s.maker_bps = 0.0;
        s.taker_bps = 0.0;
        c.market_specs.push_back(s);
    }
    c.latency = LatencyModel::zero();
    c.seed = 12345;
    c.source_dir = "";
    return c;
}

std::string run_one(const std::string& audit_path) {
    venue::SimVenue sv(base_cfg());
    inject_basket_warmup(sv, 0);

    AuditLog audit;
    std::remove(audit_path.c_str());
    audit.open(audit_path);

    strategies::KyleBasket::Params sp;
    sp.startup_grace_ns = 0;
    sp.long_thresh      = -100.0;
    sp.short_thresh     = -200.0;
    sp.usd_per_leg      = 5000.0;  // mid≈1000, lot=1 → ~5 lots/leg
    sp.hour_ns          = 60LL * 1'000'000'000;
    strategies::KyleBasket strat(sp);

    auto poms = make_poms(sv, std::move(strat), audit,
        risk::MaxPosition{Lots{1000000}}
    );
    poms.run();
    audit.close();
    return slurp(audit_path);
}

} // namespace

void run_replay_determinism() {
    const std::string a_path = "/tmp/gb2_det_a.audit";
    const std::string b_path = "/tmp/gb2_det_b.audit";
    const auto a = run_one(a_path);
    const auto b = run_one(b_path);
    GB_REQUIRE(a.size() > 0u);
    GB_REQUIRE_EQ(a, b);
    std::remove(a_path.c_str());
    std::remove(b_path.c_str());
}
