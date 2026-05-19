// greenbank2/strategies/funding_carry.hpp — second counter-strategy.
//
// Funding-rate carry: in quiet/low-vol regimes (the regimes kyle_basket
// dies in), funding extremes PERSIST because there's no price momentum to
// grind them out. The trade is dead simple:
//
//   * funding_rate_8h > +threshold: shorts get paid to hold short positions
//     (longs pay funding to shorts). Short the perp; collect the funding;
//     hedge price risk with offsetting spot if available.
//   * funding_rate_8h < -threshold: opposite direction.
//
// The alpha is FUNDING received per 8h × hold time. Price risk is small if
// you exit before the next funding window AND the price doesn't move much
// against you. Works best when realized vol < funding rate / 2 (i.e. you'd
// rarely lose more in price moves than you earn in funding).
//
// This is uncorrelated with kyle_basket because:
//   1. kyle_basket trades on PRICE FLOW; this trades on FUNDING.
//   2. kyle_basket needs vol; this prefers low vol.
//   3. funding extremes appear when positioning is skewed (after rallies/
//      crashes that kyle_basket already chased), not during the move.
//
// **THIS IS A STUB.** Same shape as MeanRevertBasket — compiles, emits
// nothing, slots into the portfolio. Real implementation needs the
// Funding event stream (which we already inject via the launcher's
// synthetic funding meta files) and per-asset funding-rate tracking.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"

namespace gb::strategies {

class FundingCarry {
public:
    static constexpr std::size_t kNumMarkets = 6;

    struct Params {
        // Per-8h funding rate thresholds. 1bp = 0.0001. Binance perp funding
        // ranges roughly [-50bp, +50bp] per 8h with extremes hitting ±100bp.
        double       funding_long_thresh  = -0.0005;  // -5bp/8h → go long
        double       funding_short_thresh = +0.0005;  // +5bp/8h → go short
        std::int64_t max_hold_ns          = 8LL * 3600 * 1'000'000'000;  // 1 funding window
        std::int64_t startup_grace_ns     = 30LL * 60 * 1'000'000'000;
    };

    static constexpr std::string_view name() noexcept { return "funding_carry"; }

    FundingCarry() = default;
    explicit FundingCarry(Params p) : p_(p) {}

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        w.min_trades       = 100;
        w.min_book_updates = 100;
        // Need at least a few funding events to know current rate.
        w.min_funding      = 3;
        return w;
    }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        // STUB: real impl would case on ev.index() == 4 (Funding) to track
        // the latest per-asset funding rate, then on Tick fire entries when
        // |rate| > threshold and exit before the next funding window.
        (void)ev; (void)out; (void)view;
    }

private:
    Params                                    p_{};
    [[maybe_unused]] std::array<double, kNumMarkets> last_funding_rate_{};
    [[maybe_unused]] std::array<std::int64_t, kNumMarkets> last_funding_ts_ns_{};
};

} // namespace gb::strategies
