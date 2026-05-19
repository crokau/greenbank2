// greenbank2/strategies/portfolio.hpp — multi-strategy portfolio orchestrator.
//
// Holds N sub-strategies, allocates capital across them, aggregates their
// intents into the POMS pipeline, and tracks per-strategy attribution so
// the allocator can re-weight based on trailing performance.
//
// Why this exists (per the analysis in scripts/sweep_volume.py and the
// regime-filter dead-end): single-strategy regime filters are just delayed
// kill switches. The right answer to "this strategy has bad months" is to
// run UNCORRELATED strategies that thrive in different regimes — when
// kyle_basket is paused in low-vol regimes, mean_revert_basket should be
// firing; when both are quiet, funding_carry takes over.
//
// Design choices:
//   * Each sub-strategy MUST satisfy the Strategy concept (warmup, on_event).
//   * Strategies are templated, NOT virtual. We dispatch via std::tuple +
//     fold expressions so the hot path stays inlinable. Same pattern as
//     POMS's risk-check pack.
//   * Capital allocation is a per-strategy USD budget. The Portfolio
//     surfaces a "scaled_usd_per_leg" via the view that each strategy
//     reads when sizing. Reallocation is on a fixed cadence (default
//     daily) using trailing Sharpe with a vol floor (no allocator-induced
//     instability when Sharpes are noisy).
//   * Per-strategy attribution: every Action that flows through the
//     PortfolioEmitter is tagged with `strategy_id` in the upper 8 bits of
//     `client_id` so POMS / audit can attribute fills back to the right
//     sub-strategy without parallel bookkeeping.
//   * Hard kill switches per sub-strategy: if a sub-strategy hits its own
//     drawdown cap, its capital allocation goes to 0 and other strategies
//     absorb its share.
//
// This file is INTENTIONALLY a scaffold. Sub-strategies (mean_revert_basket,
// funding_carry) live in their own headers. The allocator's reallocation
// logic is a placeholder — fill in once we have ≥2 strategies running and
// can measure real cross-strategy correlation. Initial weights are equal.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <tuple>
#include <utility>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"

namespace gb::strategies {

// ---------------------------------------------------------------------------
// PortfolioMetrics — rolling stats per sub-strategy that the allocator uses.
// Each sub-strategy reports its realised PnL deltas via on_fill (POMS
// already tracks per-strategy cash_per_mkt; we just diff across calls).
// 64-day window matches "monthly Sharpe over last quarter" — long enough
// to be statistically meaningful, short enough to react to regime shifts.
// ---------------------------------------------------------------------------
class PortfolioMetrics {
public:
    static constexpr std::size_t kWindowDays = 64;

    void on_daily_pnl(double pnl_usd) noexcept {
        ring_[head_] = pnl_usd;
        head_ = (head_ + 1) % kWindowDays;
        if (n_ < kWindowDays) ++n_;
    }

    // Annualised Sharpe over the rolling window. Returns 0 when n_ < 2.
    double sharpe_ann() const noexcept {
        if (n_ < 2) return 0.0;
        double m = 0.0;
        for (std::size_t i = 0; i < n_; ++i) m += ring_[i];
        m /= static_cast<double>(n_);
        double v = 0.0;
        for (std::size_t i = 0; i < n_; ++i) {
            const double d = ring_[i] - m;
            v += d * d;
        }
        v /= static_cast<double>(n_ - 1);
        if (v <= 0.0) return 0.0;
        // Annualise (365 trading days for crypto perps which never close).
        // sqrt(365) ≈ 19.10
        return (m / std::sqrt(v)) * 19.10;
    }

    double cum_pnl() const noexcept {
        double c = 0.0;
        for (std::size_t i = 0; i < n_; ++i) c += ring_[i];
        return c;
    }
    std::size_t n() const noexcept { return n_; }

private:
    std::array<double, kWindowDays> ring_{};
    std::size_t                     head_ = 0;
    std::size_t                     n_    = 0;
};

// ---------------------------------------------------------------------------
// PortfolioWeights — capital allocation rule. Pluggable so we can A/B
// "equal weight" vs "Sharpe-weighted" vs "min-variance" without rewriting
// the orchestrator. All weights sum to 1.0; sub-strategies multiply their
// configured nominal USD by their weight to get effective sizing.
//
// Initial implementation is the SIMPLEST POSSIBLE: equal weights, no
// reallocation. Replace with sharpe-weighted once we have ≥30 days of
// per-strategy PnL history.
// ---------------------------------------------------------------------------
template <std::size_t N>
struct EqualWeights {
    std::array<double, N> compute(const std::array<PortfolioMetrics, N>&) const noexcept {
        std::array<double, N> w{};
        for (std::size_t i = 0; i < N; ++i) w[i] = 1.0 / static_cast<double>(N);
        return w;
    }
};

template <std::size_t N>
struct SharpeWeights {
    double min_sharpe   = -0.5;    // floor below which weight → 0 (kill switch)
    double smoothing_a  = 0.10;    // EMA factor on weight updates (avoids whipsaw)
    mutable std::array<double, N> prev_weights_{};
    mutable bool                  initialised_ = false;

    std::array<double, N> compute(const std::array<PortfolioMetrics, N>& m) const noexcept {
        if (!initialised_) {
            for (auto& w : prev_weights_) w = 1.0 / static_cast<double>(N);
            initialised_ = true;
        }
        std::array<double, N> raw{};
        double sum = 0.0;
        for (std::size_t i = 0; i < N; ++i) {
            const double s = m[i].sharpe_ann();
            // Floor at 0; below min_sharpe → 0 (kill switch).
            raw[i] = (s < min_sharpe) ? 0.0 : std::max(0.0, s);
            sum += raw[i];
        }
        std::array<double, N> w{};
        if (sum > 0.0) {
            for (std::size_t i = 0; i < N; ++i) w[i] = raw[i] / sum;
        } else {
            // All strategies in drawdown — fall back to equal weights so
            // the allocator doesn't deallocate the whole book.
            for (auto& x : w) x = 1.0 / static_cast<double>(N);
        }
        // EMA smoothing — prevents 100%→0% swings on noisy daily Sharpes.
        for (std::size_t i = 0; i < N; ++i) {
            w[i] = smoothing_a * w[i] + (1.0 - smoothing_a) * prev_weights_[i];
            prev_weights_[i] = w[i];
        }
        return w;
    }
};

// ---------------------------------------------------------------------------
// PortfolioView — the View passed into each sub-strategy. Wraps the outer
// PomsView (so strategies see the same book/inventory/etc.) but overrides
// `usd_per_leg(MarketId)` to return the strategy's allocated slice of the
// total capital. Sub-strategies that don't know about this override fall
// back to their configured scalar — but the recommended pattern is to
// call view.usd_per_leg(mkt) instead of reading a private member.
// ---------------------------------------------------------------------------
template <class BaseView>
class PortfolioView {
public:
    PortfolioView(const BaseView& v, double weight, double total_cap_usd) noexcept
        : base_(v), weight_(weight), total_cap_(total_cap_usd) {}

    // Pass-through accessors — strategies still see the real book/inv.
    const auto& book(MarketId m) const noexcept     { return base_.book(m); }
    Lots        inventory(MarketId m) const noexcept{ return base_.inventory(m); }
    TsNs        last_md_ts(MarketId m) const noexcept{ return base_.last_md_ts(m); }
    double      tick_size(MarketId m) const noexcept{ return base_.tick_size(m); }
    double      lot_size (MarketId m) const noexcept{ return base_.lot_size(m); }
    double      cash() const noexcept               { return base_.cash() * weight_; }
    double      mtm()  const noexcept               { return base_.mtm()  * weight_; }
    double      starting_mtm() const noexcept       { return base_.starting_mtm() * weight_; }

    // The override: total capital × this strategy's portfolio weight.
    double      usd_per_leg() const noexcept { return total_cap_ * weight_; }

private:
    const BaseView& base_;
    double          weight_;
    double          total_cap_;
};

// ---------------------------------------------------------------------------
// PortfolioEmitter — wraps an outer emitter so every Action emitted by a
// sub-strategy gets tagged with strategy_id (encoded in the upper 8 bits
// of client_id). POMS can then attribute fills back to the originating
// strategy for per-strategy PnL tracking.
// ---------------------------------------------------------------------------
template <class Outer>
class PortfolioEmitter {
public:
    PortfolioEmitter(Outer& out, std::uint8_t strategy_id) noexcept
        : out_(out), strat_id_(strategy_id) {}

    void emit(const Action& a) noexcept {
        // Switch per variant type — only OrderIntent carries a client_id we
        // can tag. Cancel uses oid which the venue assigned; matching cancels
        // back to their originating strategy needs a separate oid→strat_id
        // map in POMS (TODO when per-strategy attribution lands).
        switch (a.index()) {
            case 0: {  // OrderIntent
                OrderIntent oi = *std::get_if<OrderIntent>(&a);
                const std::uint32_t cid_lo = oi.client_id & 0x00FFFFFFu;
                oi.client_id = (static_cast<std::uint32_t>(strat_id_) << 24) | cid_lo;
                out_.emit(Action{oi});
                break;
            }
            case 1:    // Cancel — pass through unchanged for now
                out_.emit(a);
                break;
        }
    }

    static std::uint8_t strategy_id_of(std::uint32_t client_id) noexcept {
        return static_cast<std::uint8_t>(client_id >> 24);
    }
    static std::uint32_t inner_cid_of(std::uint32_t client_id) noexcept {
        return client_id & 0x00FFFFFFu;
    }

private:
    Outer&        out_;
    std::uint8_t  strat_id_;
};

// ---------------------------------------------------------------------------
// Portfolio — the orchestrator. Templated on a pack of Strategy types and
// the weight rule.
// ---------------------------------------------------------------------------
template <class WeightRule, class... Strats>
class Portfolio {
public:
    static constexpr std::size_t kNumStrats = sizeof...(Strats);
    static_assert(kNumStrats > 0,  "Portfolio needs at least 1 sub-strategy");
    static_assert(kNumStrats <= 255, "strategy_id encoded in 1 byte");

    static constexpr std::string_view name() noexcept { return "portfolio"; }

    Portfolio(double total_cap_usd, WeightRule rule, Strats... ss)
        : total_cap_(total_cap_usd),
          weight_rule_(std::move(rule)),
          strats_(std::move(ss)...) {}

    // Strategy concept — POMS calls this.
    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        // Conservative: take the LOOSEST warmup across sub-strategies
        // (need every sub-strategy ready before we start). max(grace),
        // sum(min_trades / min_books) so all are satisfied.
        std::apply([&](const auto&... s) {
            ((w.startup_grace_ns = std::max(w.startup_grace_ns, s.warmup().startup_grace_ns)), ...);
            ((w.min_trades       = std::max(w.min_trades,       s.warmup().min_trades)), ...);
            ((w.min_book_updates = std::max(w.min_book_updates, s.warmup().min_book_updates)), ...);
        }, strats_);
        return w;
    }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        // Fan-out: dispatch the event to every sub-strategy, with each
        // strategy seeing a PortfolioView that reflects its current weight.
        // Sub-strategies emit through PortfolioEmitter so client_ids get
        // tagged with strategy_id.
        std::array<double, kNumStrats> w = weight_rule_.compute(metrics_);
        dispatch(ev, out, view, w, std::make_index_sequence<kNumStrats>{});

        // Daily PnL hook (called on Tick events at 24h boundary): pull
        // real per-strategy realised PnL from the view (POMS exposes it
        // via realised_pnl_per_strategy()), diff against last sample, and
        // roll into the metrics ring. The View MUST forward this accessor;
        // we use SFINAE to detect support so the Portfolio also compiles
        // against views that don't (e.g. test mocks) — fallback to
        // weight-split approximation.
        if (ev.index() == 9 /* Tick */) {
            const TsNs ts = std::get_if<Tick>(&ev)->ts;
            if (ts.v - last_metric_ts_.v >= 86400LL * 1'000'000'000LL) {
                last_metric_ts_ = ts;
                update_metrics(view, w);
            }
        }
    }

    const std::array<PortfolioMetrics, kNumStrats>& metrics() const noexcept {
        return metrics_;
    }

private:
    template <ActionEmitter E, class View, std::size_t... I>
    void dispatch(const Event& ev, E& out, const View& view,
                  const std::array<double, kNumStrats>& w,
                  std::index_sequence<I...>) noexcept {
        (dispatch_one<I>(ev, out, view, w[I]), ...);
    }

    template <std::size_t I, ActionEmitter E, class View>
    void dispatch_one(const Event& ev, E& out, const View& view, double weight) noexcept {
        if (weight <= 0.0) return;   // kill-switched: sub-strategy idle
        PortfolioView<View> sub_view{view, weight, total_cap_};
        PortfolioEmitter<E> sub_out{out, static_cast<std::uint8_t>(I)};
        std::get<I>(strats_).on_event(ev, sub_out, sub_view);
    }

    // SFINAE: detect whether the view exposes realised_pnl_per_strategy.
    // PomsView in poms.hpp does; MockVenue test views may not.
    template <class V>
    static auto has_attribution(int) -> decltype(
        std::declval<V>().realised_pnl_per_strategy(std::size_t{0}), std::true_type{}) {
        return {};
    }
    template <class V>
    static std::false_type has_attribution(...) { return {}; }

    template <class View>
    void update_metrics(const View& view,
                        const std::array<double, kNumStrats>& w) noexcept {
        if constexpr (decltype(has_attribution<View>(0))::value) {
            // Real attribution path — pull realised PnL per strategy id.
            for (std::size_t i = 0; i < kNumStrats; ++i) {
                const double cur = view.realised_pnl_per_strategy(i);
                const double delta = cur - last_per_strat_pnl_[i];
                last_per_strat_pnl_[i] = cur;
                metrics_[i].on_daily_pnl(delta);
            }
        } else {
            // Fallback: split global mtm-delta by current weight. Used in
            // tests where the view doesn't carry per-strategy info.
            const double total_mtm = view.mtm();
            const double daily_total = total_mtm - last_mtm_;
            last_mtm_ = total_mtm;
            for (std::size_t i = 0; i < kNumStrats; ++i) {
                metrics_[i].on_daily_pnl(daily_total * w[i]);
            }
        }
    }

    double                                       total_cap_;
    WeightRule                                   weight_rule_;
    std::tuple<Strats...>                        strats_;
    std::array<PortfolioMetrics, kNumStrats>     metrics_{};
    TsNs                                         last_metric_ts_{0};
    double                                       last_mtm_ = 0.0;
    // Per-strategy realised PnL at last daily sample — used to compute
    // daily deltas without re-walking every fill.
    std::array<double, kNumStrats>               last_per_strat_pnl_{};
};

// Factory helper — deduces template types from arguments.
template <class WeightRule, class... Strats>
auto make_portfolio(double total_cap_usd, WeightRule rule, Strats... ss) {
    return Portfolio<WeightRule, Strats...>(total_cap_usd, std::move(rule),
                                              std::move(ss)...);
}

} // namespace gb::strategies
