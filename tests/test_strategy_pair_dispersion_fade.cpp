// tests/test_strategy_pair_dispersion_fade.cpp — drive PairDispersionFade
// through MockVenue with synthetic 1m bars; verify (a) no trigger before
// ring buffers are warm, (b) trigger fires on a manufactured dispersion
// shock with two opposing OrderIntents emitted on the two legs.

#include <array>
#include <cmath>
#include <cstdio>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/pair_dispersion_fade.hpp"
#include "../venue/mock_venue.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

// Push a one-level BookSnapshot for `mkt` at ts with the requested mid (in
// ticks). Snapshot resets the book each time so test mids can move freely
// without leaving stale levels behind.
void push_book(std::vector<Event>& evs, std::int64_t ts, std::uint32_t mkt,
               std::int64_t mid_ticks) {
    BookSnapshot s;
    s.ts = TsNs{ts};
    s.mkt = MarketId{mkt};
    s.bids.push_back({Ticks{mid_ticks - 1}, Lots{10}});
    s.asks.push_back({Ticks{mid_ticks + 1}, Lots{10}});
    evs.push_back(Event{s});
}

// Build N minutes of small-noise 1m bars on all 3 markets. The bars are
// flat (mid sequence stays close to start price) so the z-score history
// is filled with low-magnitude dispersion values. Returns the last ts.
std::int64_t build_warmup(std::vector<Event>& evs, std::int64_t base_ts,
                          int n_minutes, std::array<std::int64_t, 3> mids) {
    const std::int64_t one_min = 60LL * 1'000'000'000;
    std::int64_t ts = base_ts;
    for (int i = 0; i < n_minutes; ++i) {
        // Tiny ±1 tick wobble per minute on each market so r != 0.
        for (std::uint32_t m = 0; m < 3; ++m) {
            const std::int64_t bump = (((i * 3) + static_cast<int>(m)) % 2 == 0) ? 0 : 2;
            push_book(evs, ts, m, mids[m] + bump);
        }
        ts += one_min;
    }
    return ts;
}

}  // namespace

void run_strategy_pair_dispersion_fade() {
    // --------------------------------------------------------- pre-warmup: no trigger
    // 60 bars of history (way below z_window=100). No trigger possible.
    {
        venue::MockVenue mock;
        build_warmup(mock.events, /*base*/ 0, /*minutes*/ 60, {10000, 5000, 200});

        AuditLog audit; audit.open("/dev/null");

        strategies::PairDispersionFade::Params sp;
        sp.startup_grace_ns = 0;
        sp.z_window = 100; sp.k_sig = 10; sp.k_btc = 10; sp.corr_window = 100;
        sp.z_thresh = 1.0; sp.btc_z_thresh = 0.5; sp.corr_max = 1.0;
        sp.usd_per_leg = 100000.0; sp.beta_hedge = false;
        sp.max_hold_ns = 60LL * 60 * 1'000'000'000;
        sp.min_book_updates_override = 100;
        sp.min_trades_override = 0;
        strategies::PairDispersionFade strat(sp);

        auto poms = make_poms(mock, std::move(strat), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        poms.run();
        // No OrderIntents because we never accumulated enough history.
        for (const auto& a : mock.captured) {
            GB_REQUIRE(!std::holds_alternative<OrderIntent>(a));
        }
    }

    // --------------------------------------------------------- post-warmup + shock
    // 140 bars of quiet warm-up, then a "shock": BTC has a large positive
    // move and LEG_A (idx 1) overshoots LEG_B (idx 2) by a wide margin
    // across the next k_sig bars → δ is huge positive → z >> 1 → fade
    // (short A, long B).
    {
        venue::MockVenue mock;
        const std::int64_t one_min = 60LL * 1'000'000'000;
        std::int64_t ts = build_warmup(mock.events, 0, 140, {10000, 5000, 200});

        // Shock minute: bump BTC by +20 ticks (huge BTC z), leg A by +50,
        // leg B by +1.  δ_K should spike enormously positive.
        for (int step = 0; step < 15; ++step) {
            push_book(mock.events, ts, 0, 10000 + 20 * (step + 1));   // BTC
            push_book(mock.events, ts, 1,  5000 + 50 * (step + 1));   // Leg A overshoots
            push_book(mock.events, ts, 2,   200 +  1 * (step + 1));   // Leg B small
            ts += one_min;
        }

        AuditLog audit; audit.open("/dev/null");

        strategies::PairDispersionFade::Params sp;
        sp.startup_grace_ns = 0;
        sp.z_window = 100; sp.k_sig = 10; sp.k_btc = 10; sp.corr_window = 100;
        sp.z_thresh = 1.5; sp.btc_z_thresh = 0.5; sp.corr_max = 1.0;
        sp.usd_per_leg = 100000.0; sp.beta_hedge = false;
        sp.max_hold_ns = 60LL * 60 * 1'000'000'000;
        sp.min_book_updates_override = 100;
        sp.min_trades_override = 0;
        strategies::PairDispersionFade strat(sp);

        auto poms = make_poms(mock, std::move(strat), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        poms.run();

        // We should see at least one pair of opposing OrderIntents on
        // markets 1 (leg A) and 2 (leg B).
        int n_intents_legA = 0, n_intents_legB = 0;
        for (const auto& a : mock.captured) {
            if (!std::holds_alternative<OrderIntent>(a)) continue;
            const auto& oi = std::get<OrderIntent>(a);
            if (oi.mkt.v == 1) ++n_intents_legA;
            if (oi.mkt.v == 2) ++n_intents_legB;
        }
        const auto& strat_in_poms = poms.strategy();
        if (strat_in_poms.trades_entered() == 0u) {
            const auto& d = strat_in_poms.debug();
            std::fprintf(stderr,
                "DBG: bar_idx=%lld book_seen=%zu no_bidask=%zu inner=%zu "
                "bars=%zu eval=%zu warmup=%zu beta=%zu sd_d=%zu sd_b=%zu "
                "z=%zu bz=%zu corr=%zu book=%zu qty=%zu "
                "last(z=%.3f bz=%.3f corr=%.3f ratio=%.4f)\n",
                static_cast<long long>(strat_in_poms.bar_idx_debug()),
                d.book_updates_seen, d.book_no_bid_ask, d.book_inner_called,
                d.bars_pushed, d.triggers_evaluated, d.reject_warmup,
                d.reject_beta, d.reject_sigma_delta, d.reject_sigma_btc,
                d.reject_z, d.reject_bz, d.reject_corr,
                d.reject_book, d.reject_qty,
                d.last_z, d.last_bz, d.last_corr, d.last_ratio);
        }
        GB_REQUIRE(n_intents_legA >= 1);
        GB_REQUIRE(n_intents_legB >= 1);
        GB_REQUIRE(strat_in_poms.trades_entered() >= 1u);
    }

    // --------------------------------------------------------- corr-filter veto
    // Same shock as above but corr_max = -1.0 (impossible → always reject).
    // No trigger should fire.
    {
        venue::MockVenue mock;
        const std::int64_t one_min = 60LL * 1'000'000'000;
        std::int64_t ts = build_warmup(mock.events, 0, 140, {10000, 5000, 200});
        for (int step = 0; step < 15; ++step) {
            push_book(mock.events, ts, 0, 10000 + 20 * (step + 1));
            push_book(mock.events, ts, 1,  5000 + 50 * (step + 1));
            push_book(mock.events, ts, 2,   200 +  1 * (step + 1));
            ts += one_min;
        }

        AuditLog audit; audit.open("/dev/null");
        strategies::PairDispersionFade::Params sp;
        sp.startup_grace_ns = 0;
        sp.z_window = 100; sp.k_sig = 10; sp.k_btc = 10; sp.corr_window = 100;
        sp.z_thresh = 1.5; sp.btc_z_thresh = 0.5; sp.corr_max = -1.0;
        sp.usd_per_leg = 100000.0; sp.beta_hedge = false;
        sp.max_hold_ns = 60LL * 60 * 1'000'000'000;
        sp.min_book_updates_override = 100;
        sp.min_trades_override = 0;
        strategies::PairDispersionFade strat(sp);
        auto poms = make_poms(mock, std::move(strat), audit,
            risk::MaxPosition{Lots{1000000}}
        );
        poms.run();
        GB_REQUIRE_EQ(poms.strategy().trades_entered(), 0u);
    }
}
