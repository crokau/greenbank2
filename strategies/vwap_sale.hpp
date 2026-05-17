// greenbank2/strategies/vwap_sale.hpp — time-sliced market sale of a target qty.
//
// Use case: "sell down 100 BTC over the next 4 hours, evenly". The strategy
// splits the target into N equal slices and emits one Market OrderIntent per
// slice at the slice cadence. Each slice is reduce_only so the venue won't
// flip us long if inventory has already gone flat.
//
// Inventory control is built in two layers:
//   (1) **strategy-side**: the strategy tracks its own running cumulative_sold_
//       and stops emitting once it has hit (or rounded past) the target.
//   (2) **POMS-side**: pair this strategy with risk::InventoryFloor / Ceiling
//       (poms/risk.hpp) so the venue layer hard-rejects anything that would
//       push inventory outside the [-target, 0] band even if the strategy is
//       wrong.
//
// Single market by default (mkt = 0); the per-symbol_idx in run.cpp ties it
// to whatever symbol the runner names market 0. For multi-asset campaigns,
// instantiate one VwapSale per market or extend the Params with a market list.
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"

namespace gb::strategies {

class VwapSale {
public:
    struct Params {
        MarketId       mkt{0};                       // which market to sell
        double         target_usd       = 1000.0;    // total notional in USD (positive)
        Side           direction = Side::Ask;        // Ask = selling; Bid = buying
        std::int64_t   duration_ns      = 4LL * 3600 * 1'000'000'000;   // 4h default
        std::int64_t   slice_period_ns  = 60LL * 1'000'000'000;          // 1m per slice
        std::int64_t   startup_grace_ns = 30LL * 1'000'000'000;          // 30s warm-up
        double         slip_cap_bps     = 50.0;
    };

    static constexpr std::string_view name() noexcept { return "vwap_sale"; }

    VwapSale() = default;
    explicit VwapSale(Params p) : p_(p) {
        if (p_.slice_period_ns <= 0) p_.slice_period_ns = 60LL * 1'000'000'000;
        // Number of slices = ceil(duration / slice_period); each slice rounds
        // down so the last slice may carry a residual.
        const std::int64_t n =
            (p_.duration_ns + p_.slice_period_ns - 1) / p_.slice_period_ns;
        n_slices_ = (n > 0) ? static_cast<std::int64_t>(n) : 1;
        // target_lots_ and slice_qty_ are sized LAZILY on the first emit
        // opportunity once we have a live book — we need a live mid+tick+lot
        // to convert USD → lots correctly per market.
    }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        // VWAP needs a book to mid-quote against; require at least one
        // book update on the target market before acting.
        if (p_.mkt.v < w.min_book_updates_per_market.size())
            w.min_book_updates_per_market[p_.mkt.v] = 1;
        return w;
    }

    // ---- test accessors -----------------------------------------------------
    Lots         cumulative_sent()  const noexcept { return sent_; }
    std::int64_t slices_emitted()   const noexcept { return slices_done_; }
    bool         finished()         const noexcept {
        return sized_ && sent_.v >= target_lots_.v;
    }
    Lots         target_lots()      const noexcept { return target_lots_; }
    const Params& params()          const noexcept { return p_; }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        std::visit([&](const auto& x) noexcept {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Trade>)
                maybe_emit(x.recv_ts, out, view);
            else if constexpr (std::is_same_v<T, BookDiff>)
                maybe_emit(x.recv_ts, out, view);
            else if constexpr (std::is_same_v<T, BookSnapshot>)
                maybe_emit(x.ts, out, view);
            else if constexpr (std::is_same_v<T, Tick>)
                maybe_emit(x.ts, out, view);
            else if constexpr (std::is_same_v<T, Fill>)
                on_fill(x);
            else { (void)x; }
        }, ev);
    }

private:
    // Convert target_usd → target_lots using the live mid + per-market
    // tick/lot. Returns false if we can't size yet (no two-sided book).
    template <class View>
    bool size_from_book(const View& view) noexcept {
        if (sized_) return true;
        const auto& book = view.book(p_.mkt);
        auto mid_opt = book.mid_ticks();
        if (!mid_opt) return false;
        const double tick = view.tick_size(p_.mkt);
        const double lot  = view.lot_size(p_.mkt);
        const double mid_usd = static_cast<double>(mid_opt->v) * tick;
        if (!(mid_usd > 0.0) || !(lot > 0.0)) return false;
        const double tot_d = p_.target_usd / (mid_usd * lot);
        target_lots_ = Lots{static_cast<std::int64_t>(std::llround(tot_d))};
        if (target_lots_.v < 1) target_lots_ = Lots{1};
        slice_qty_ = Lots{target_lots_.v / n_slices_};
        if (slice_qty_.v < 1) slice_qty_ = Lots{1};
        sized_ = true;
        GB_LOG_INFO("strategy",
            "vwap sized: target $%.2f @ mid %.4f → %lld lots over %lld slices "
            "(%lld lots/slice)",
            p_.target_usd, mid_usd,
            static_cast<long long>(target_lots_.v),
            static_cast<long long>(n_slices_),
            static_cast<long long>(slice_qty_.v));
        return true;
    }

    template <ActionEmitter E, class View>
    void maybe_emit(TsNs now, E& out, const View& view) noexcept {
        if (sized_ && finished()) return;
        // Sizing happens lazily once a book is available.
        if (!size_from_book(view)) return;
        if (first_ts_.v == 0) {
            first_ts_     = now;
            next_slice_ts_= now;
            return;       // first event sets the clock; don't fire on tick 0
        }
        if (now.v < next_slice_ts_.v) return;

        // Last slice carries the residual so we always land EXACTLY on target.
        const std::int64_t remaining = target_lots_.v - sent_.v;
        Lots q = (slices_done_ + 1 >= n_slices_)
            ? Lots{remaining}
            : Lots{std::min<std::int64_t>(slice_qty_.v, remaining)};
        if (q.v <= 0) return;

        // Sanity: only emit if there's a book to price-cap against.
        const auto& book = view.book(p_.mkt);
        if (p_.direction == Side::Ask  && !book.best_bid()) return;
        if (p_.direction == Side::Bid  && !book.best_ask()) return;

        OrderIntent oi;
        oi.ts            = now;
        oi.mkt           = p_.mkt;
        oi.type          = OrderType::Market;
        oi.side          = p_.direction;
        oi.qty           = q;
        oi.price         = Ticks{0};
        oi.slip_cap_bps  = p_.slip_cap_bps;
        oi.reduce_only   = true;          // critical for inventory control
        oi.client_id     = ++next_cid_;
        out.emit(Action{oi});

        sent_.v          += q.v;
        ++slices_done_;
        next_slice_ts_.v += p_.slice_period_ns;

        GB_LOG_INFO("strategy",
            "vwap slice %lld/%lld: mkt=%u %s %lld lots (cid=%u) | "
            "sent=%lld/%lld",
            static_cast<long long>(slices_done_),
            static_cast<long long>(n_slices_),
            p_.mkt.v,
            (p_.direction == Side::Bid ? "BUY" : "SELL"),
            static_cast<long long>(q.v),
            oi.client_id,
            static_cast<long long>(sent_.v),
            static_cast<long long>(target_lots_.v));
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v != p_.mkt.v) return;
        // Only count fills attributable to OUR intents — POMS may also forward
        // fills for orders we didn't place (e.g. a leftover position from a
        // prior strategy or a manual prefill). Our cids start at 70001 and
        // never go below 70000.
        if (f.client_id <= 70'000) return;
        filled_.v += f.qty.v;
        GB_LOG_INFO("strategy",
            "vwap fill: mkt=%u %s %lld@%lld (cid=%u maker=%d fee=$%.4f) | "
            "filled=%lld/%lld",
            f.mkt.v,
            (f.side == Side::Bid ? "BUY" : "SELL"),
            static_cast<long long>(f.qty.v),
            static_cast<long long>(f.price.v),
            f.client_id,
            static_cast<int>(f.maker),
            f.fee_usd,
            static_cast<long long>(filled_.v),
            static_cast<long long>(target_lots_.v));
    }

    Params         p_{};
    bool           sized_          = false;   // target_lots_ filled in yet?
    Lots           target_lots_{0};            // sized at first book event
    Lots           slice_qty_{0};
    std::int64_t   n_slices_       = 0;
    TsNs           first_ts_{0};
    TsNs           next_slice_ts_{0};
    Lots           sent_{0};               // qty we've TOLD the venue about
    Lots           filled_{0};             // qty the venue has actually filled
    std::int64_t   slices_done_    = 0;
    std::uint32_t  next_cid_       = 70'000;
};

} // namespace gb::strategies
