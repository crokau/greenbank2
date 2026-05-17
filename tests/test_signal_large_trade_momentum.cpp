// tests/test_signal_large_trade_momentum.cpp — Kyle signal correctness +
// the stricter warm criterion (>1000 pctile samples AND span ≥ 0.5 × window).
#include "../core/event.hpp"
#include "../signal/large_trade_momentum.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {
Trade mk(std::int64_t ts, std::int64_t qty, Side ag) {
    Trade t;
    t.recv_ts = TsNs{ts};
    t.exchange_ts = TsNs{ts};
    t.mkt = MarketId{0};
    t.price = Ticks{100};
    t.qty = Lots{qty};
    t.aggressor = ag;
    t.id = 0;
    return t;
}
} // namespace

void run_signal_large_trade_momentum() {
    {
        // Cold path: no trades → not warm, zero value.
        signal::LargeTradeMomentum s;
        GB_REQUIRE(!s.warm());
        GB_REQUIRE_EQ(s.value(), 0.0);
    }
    {
        // 1000 small trades + a span > 0.5 × signal_window_ns_ ⇒ percentile warm,
        // but signal_window samples >= 100 with adequate span still required.
        signal::LargeTradeMomentum s;
        // Push 1500 trades over 30 minutes, all small.
        const std::int64_t signal_window_ns = 30LL * 60 * 1'000'000'000;
        const std::int64_t step = signal_window_ns / 1500;
        for (int i = 0; i < 1500; ++i) {
            s.on_trade(mk(i * step, 1, Side::Ask));
        }
        // pctile_count > 1000 AND span > 0.5 × signal_window_ns_
        GB_REQUIRE(s.pctile_count() > 1000);
        GB_REQUIRE(s.warm());
    }
    {
        // Stricter warm: 1500 pctile samples but signal_window full of ancient
        // trades that get evicted → not warm.
        signal::LargeTradeMomentum s;
        // signal_window is 30 min by default; we exercise it implicitly below.
        // 1500 trades during the FIRST minute, then jump time forward by 2h.
        for (int i = 0; i < 1500; ++i) {
            s.on_trade(mk(i, 1, Side::Ask));   // ts 0..1499 ns
        }
        // Pump a single trade 2 hours later — older signal-window entries
        // evict; new window has 1 sample.
        s.on_trade(mk(2LL * 3600 * 1'000'000'000, 100, Side::Ask));
        GB_REQUIRE(s.signal_count() <= 50);
        GB_REQUIRE(!s.warm());                // failed by signal_window span
    }
    {
        // Signed-large accumulation. Spread trades over > 15 min so warm
        // criteria (span ≥ 0.5 × signal_window_ns) is satisfied.
        signal::LargeTradeMomentum s;
        const std::int64_t signal_window_ns = 30LL * 60 * 1'000'000'000;
        const std::int64_t span_ns          = signal_window_ns;     // full window
        const std::int64_t step             = span_ns / 1500;
        // 1500 small trades, ALL Ask aggressor.
        for (int i = 0; i < 1500; ++i) s.on_trade(mk(i * step, 1, Side::Ask));
        // 200 large trades, Bid aggressor (= negative contribution), spread
        // across the trailing 15 min.
        const std::int64_t bid_start = 16LL * 60 * 1'000'000'000;
        const std::int64_t bid_step  = (14LL * 60 * 1'000'000'000) / 200;
        for (int i = 0; i < 200; ++i) {
            s.on_trade(mk(bid_start + i * bid_step, 100, Side::Bid));
        }
        GB_REQUIRE(s.warm());
        GB_REQUIRE(s.value() < 0.0);
    }
}
