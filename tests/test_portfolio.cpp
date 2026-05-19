// tests/test_portfolio.cpp — sanity check that the portfolio scaffold
// compiles and runs end-to-end through POMS with multiple sub-strategies.
//
// Real per-strategy attribution tests + reallocation tests come later
// (need real PnL attribution in POMS first; current Portfolio splits PnL
// by weight as a placeholder).

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/funding_carry.hpp"
#include "../strategies/kyle_basket.hpp"
#include "../strategies/mean_revert_basket.hpp"
#include "../strategies/portfolio.hpp"
#include "../venue/mock_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

void run_portfolio() {
    // --- 1. EqualWeights + 3 stubs compile, satisfy Strategy concept ---
    {
        venue::MockVenue mock;
        AuditLog audit; audit.open("/dev/null");

        auto port = strategies::make_portfolio(
            100000.0,
            strategies::EqualWeights<3>{},
            strategies::KyleBasket{},
            strategies::MeanRevertBasket{},
            strategies::FundingCarry{}
        );

        auto poms = make_poms(mock, std::move(port), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        // Sanity: warmup() returns the loosest across sub-strategies.
        auto w = poms.strategy().warmup();
        GB_REQUIRE(w.min_trades >= 1000);  // kyle_basket's floor wins
        GB_REQUIRE(w.startup_grace_ns >= 30LL * 60 * 1'000'000'000);
        // run() with no events is a no-op.
        poms.run();
        GB_REQUIRE_EQ(mock.captured.size(), 0u);
    }

    // --- 2. SharpeWeights compiles + EMA-smooths from prev weights ---
    {
        strategies::SharpeWeights<3> rule;
        std::array<strategies::PortfolioMetrics, 3> m;
        // No history → equal-weight fallback.
        auto w1 = rule.compute(m);
        const double expected = 1.0 / 3.0;
        for (double x : w1) GB_REQUIRE(std::abs(x - expected) < 1e-9);
        // Plant a winning strategy in slot 0, losing in slot 2. Add small
        // jitter so stdev > 0 — PortfolioMetrics::sharpe_ann returns 0
        // when var is exactly 0 (degenerate).
        for (int d = 0; d < 30; ++d) {
            const double jitter = (d % 3 == 0) ? 10.0 : (d % 3 == 1 ? -5.0 : 2.0);
            m[0].on_daily_pnl(+100.0 + jitter);
            m[1].on_daily_pnl(jitter);
            m[2].on_daily_pnl(-50.0 + jitter);
        }
        auto w2 = rule.compute(m);
        // Slot 0 should be heaviest, slot 2 should be near zero (killed by
        // min_sharpe floor), slot 1 in the middle.
        GB_REQUIRE(w2[0] > w2[1]);
        GB_REQUIRE(w2[2] <= w2[1] + 1e-9);
        // EMA: weights only moved 10% of the way from prev (equal) toward
        // the raw target on first non-trivial update.
        GB_REQUIRE(w2[0] < 0.9);   // hasn't fully snapped to raw
    }

    // --- 3. PortfolioEmitter tags client_id with strategy_id ---
    {
        struct CapEmitter {
            std::vector<Action> out;
            void emit(const Action& a) noexcept { out.push_back(a); }
        };
        CapEmitter raw;
        strategies::PortfolioEmitter<CapEmitter> tagged(raw, /*strat_id=*/7);
        OrderIntent oi;
        oi.mkt = MarketId{0}; oi.type = OrderType::Market;
        oi.side = Side::Bid; oi.qty = Lots{1}; oi.price = Ticks{100};
        oi.client_id = 42;
        tagged.emit(Action{oi});
        GB_REQUIRE_EQ(raw.out.size(), 1u);
        const auto& tagged_oi = std::get<OrderIntent>(raw.out[0]);
        GB_REQUIRE_EQ(strategies::PortfolioEmitter<CapEmitter>::strategy_id_of(
                          tagged_oi.client_id), std::uint8_t{7});
        GB_REQUIRE_EQ(strategies::PortfolioEmitter<CapEmitter>::inner_cid_of(
                          tagged_oi.client_id), std::uint32_t{42});
    }

    // --- 4. POMS attributes fills back to the right strategy id ---
    {
        venue::MockVenue mock;
        AuditLog audit; audit.open("/dev/null");
        auto poms = make_poms(mock, strategies::KyleBasket{}, audit,
            risk::MaxPosition{Lots{1000000}}
        );
        // Inject two fills with tagged client_ids: sid=3 buys 10@100,
        // sid=5 sells 5@200. POMS should attribute correctly.
        Fill f1;
        f1.ts = TsNs{1}; f1.mkt = MarketId{0}; f1.oid = OrderId{1};
        f1.client_id = (3u << 24) | 100u; f1.price = Ticks{100};
        f1.qty = Lots{10}; f1.side = Side::Bid; f1.maker = false;
        f1.fee_usd = 0.5;
        Fill f2;
        f2.ts = TsNs{2}; f2.mkt = MarketId{0}; f2.oid = OrderId{2};
        f2.client_id = (5u << 24) | 200u; f2.price = Ticks{200};
        f2.qty = Lots{5}; f2.side = Side::Ask; f2.maker = false;
        f2.fee_usd = 0.4;
        poms.on_event(Event{f1});
        poms.on_event(Event{f2});
        // strategy 3: bought, paid notional (price*qty*tick*lot, all defaults
        // are 1.0 so notional = 100*10 = 1000) → cash_per_strategy[3] = -1000
        // minus fee 0.5 = realised -1000.5
        GB_REQUIRE(std::abs(poms.realised_pnl_per_strategy(3) - (-1000.5)) < 1e-6);
        GB_REQUIRE_EQ(poms.fills_per_strategy(3), 1u);
        // strategy 5: sold, received 200*5 = 1000 → realised +1000 - 0.4 = 999.6
        GB_REQUIRE(std::abs(poms.realised_pnl_per_strategy(5) - 999.6) < 1e-6);
        GB_REQUIRE_EQ(poms.fills_per_strategy(5), 1u);
        // strategy 0 (default/untagged) saw nothing
        GB_REQUIRE(std::abs(poms.realised_pnl_per_strategy(0)) < 1e-6);
    }

    // --- 5. 3-strategy portfolio with REAL strategies compiles + runs ---
    {
        venue::MockVenue mock;
        AuditLog audit; audit.open("/dev/null");
        auto port = strategies::make_portfolio(
            100000.0,
            strategies::EqualWeights<3>{},
            strategies::KyleBasket{},
            strategies::MeanRevertBasket{},
            strategies::FundingCarry{}
        );
        auto poms = make_poms(mock, std::move(port), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        // No events → no-op run.
        poms.run();
        // Per-strategy fills array exists and is zero.
        for (std::size_t i = 0; i < 3; ++i)
            GB_REQUIRE_EQ(poms.fills_per_strategy(i), 0u);
    }
}
