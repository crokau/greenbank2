// greenbank2/strategies/mean_revert_basket.hpp — counter-strategy to
// kyle_basket. Designed to FIRE in the regimes where kyle_basket DOESN'T.
//
// Motivation (diagnostic in scripts/diagnose.py): kyle_basket's BAD months
// are characterised by:
//   * low daily |PnL| (avg $147 vs $250 in good months)
//   * 7× more zero-PnL days (strategy idle from no signal)
//   * win rate flips 55% → 34%
//
// These are LOW-VOLATILITY, QUIET regimes — markets oscillating around a
// mean rather than trending. Mean-reversion strategies traditionally win
// here because price gravitates back to a recent average.
//
// **THIS IS A STUB.** The structure is complete (Strategy concept satisfied,
// compiles, runs no-op through portfolio) so the allocator scaffold has a
// real second strategy to dispatch into. Fill in `on_event` body once we
// pick a specific signal (z-score reversion / Bollinger fade / pair-spread
// mean-revert / etc.). Suggested first cut:
//
//   1. Compute the EWMA of mid over last 1h per market (decay 1/3600s).
//   2. Compute the rolling 1h stdev of mid.
//   3. When |mid - EWMA| > 2σ AND signal opposite to recent direction:
//      enter against the deviation (fade the spike).
//   4. Exit at mid touching EWMA (reverted) or 1h max-hold.
//   5. Pause for k_sl × σ on stop loss (1σ stop on a 2σ entry = 2:1 RR).
//
// Sizing: read usd_per_leg() from the PortfolioView so the allocator's
// weight controls the bet size. Don't hardcode a scalar.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"

namespace gb::strategies {

class MeanRevertBasket {
public:
    static constexpr std::size_t kNumMarkets = 6;

    struct Params {
        double       entry_sigma  = 2.0;    // enter when mid is N σ from EWMA
        double       exit_sigma   = 0.5;    // exit at this much closer to mean
        double       stop_sigma   = 1.0;    // stop when adverse N σ
        std::int64_t ewma_tau_ns  = 3600LL * 1'000'000'000;  // 1h decay
        std::int64_t max_hold_ns  = 4LL * 3600 * 1'000'000'000;
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
        std::int64_t trigger_cooldown_ns = 0;  // no cooldown — mean-revert wants frequent fires
    };

    static constexpr std::string_view name() noexcept { return "mean_revert_basket"; }

    MeanRevertBasket() = default;
    explicit MeanRevertBasket(Params p) : p_(p) {}

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        w.min_trades       = 200;
        w.min_book_updates = 300;
        return w;
    }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        // STUB — see the file header for the intended implementation. For
        // now we silently accept all events and emit nothing. The portfolio
        // scaffold needs this to satisfy the Strategy concept; real signal
        // logic to be added in a follow-up commit.
        (void)ev; (void)out; (void)view;
    }

private:
    Params                                       p_{};
    // Marked maybe_unused while this is a stub — these are the state slots
    // the eventual implementation will use.
    [[maybe_unused]] std::array<double,  kNumMarkets> ewma_mid_{};
    [[maybe_unused]] std::array<double,  kNumMarkets> ewma_var_{};
    [[maybe_unused]] std::array<std::int64_t, kNumMarkets> last_update_ns_{};
};

} // namespace gb::strategies
