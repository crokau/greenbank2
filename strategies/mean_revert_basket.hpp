// greenbank2/strategies/mean_revert_basket.hpp — counter-strategy to
// kyle_basket. Designed to fire in the regimes where kyle_basket dies
// (low vol, range-bound, mean-reverting).
//
// SIGNAL: per-market EWMA mid + EWMA stddev of (mid - EWMA). When mid
// deviates from EWMA by more than k_entry × σ, fade the deviation:
//   * mid >> EWMA → SELL (expect mean reversion DOWN)
//   * mid << EWMA → BUY  (expect mean reversion UP)
//
// EXIT: mid returns within k_exit × σ of EWMA (target hit), OR adverse
// stop at k_sl × σ from entry, OR max_hold reached.
//
// SIZING: reads view.usd_per_leg() so the Portfolio allocator's weight
// controls the bet size. Falls back to p_.usd_per_leg scalar if the view
// doesn't expose per-leg sizing (e.g. test mocks).
//
// COMPLEMENT TO kyle_basket: kyle_basket trades the BTC large-trade
// momentum (long when flow is upward, short when downward). This trades
// AGAINST short-term price deviations. Together they should have low
// correlation: kyle fires on directional flow, mean-revert fires on
// non-directional oscillation.
//
// Uses the same Bracket / inventory-reconciliation pattern as
// kyle_basket (see [[greenbank2-inventory-reconciliation-pattern]]).

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/book.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class MeanRevertBasket {
public:
    static constexpr std::size_t kNumMarkets = 6;

    struct Params {
        double       entry_sigma   = 2.0;
        double       exit_sigma    = 0.5;
        double       stop_sigma    = 1.5;
        // EWMA decay τ for the mid estimator. 1h gives a meaningful "recent
        // mean" without over-smoothing during regime shifts.
        std::int64_t ewma_tau_ns   = 3600LL * 1'000'000'000;
        // Independent decay for the vol estimator. Longer = smoother σ.
        std::int64_t vol_tau_ns    = 4LL * 3600 * 1'000'000'000;   // 4h
        std::int64_t max_hold_ns   = 4LL * 3600 * 1'000'000'000;
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
        // Min ticks of deviation to enter (avoids firing on rounding noise
        // when σ is tiny on quiet assets).
        std::int64_t min_dev_ticks = 2;
        // Default per-leg USD. Overridden by view.usd_per_leg() when
        // running under a Portfolio allocator.
        double       usd_per_leg   = 250.0;
        // 8-bit market mask — 0 means "don't trade this market" (used to
        // restrict the basket to specific assets without recompiling).
        std::array<bool, kNumMarkets> trade_mkt = {true, true, true, true, true, true};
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
        switch (ev.index()) {
            case 1: {  // BookDiff
                const auto& d = *std::get_if<BookDiff>(&ev);
                on_book_update(d.recv_ts, d.mkt, out, view);
                break;
            }
            case 2: {  // BookSnapshot
                const auto& d = *std::get_if<BookSnapshot>(&ev);
                on_book_update(d.ts, d.mkt, out, view);
                break;
            }
            case 7: on_fill(*std::get_if<Fill>(&ev)); break;
            case 8: on_ack (*std::get_if<Ack >(&ev)); break;
            case 9: on_tick(std::get_if<Tick>(&ev)->ts, out, view); break;
            default: break;
        }
    }

private:
    enum class Pos : std::int8_t { Flat=0, Long=+1, Short=-1, PendingEntry=+2, PendingExit=+3 };
    struct Bracket {
        Pos          pos          = Pos::Flat;
        Pos          intended     = Pos::Flat;
        Ticks        entry_px{};
        Ticks        sl_px{};
        Ticks        tp_px{};        // mean-revert "take profit" = back to EWMA
        Lots         qty{};
        TsNs         entry_ts{};
        TsNs         pending_since{};
        TsNs         max_hold_until{};
        std::uint32_t entry_cid = 0;
        std::uint32_t exit_cid  = 0;
    };
    static constexpr std::int64_t kPendingStaleNs = 5LL * 60 * 1'000'000'000;

    // -------------------------------------------------------------- estimators
    void update_ewma(std::size_t i, std::int64_t mid_ticks, TsNs ts) noexcept {
        if (last_book_ts_ns_[i] == 0) {
            ewma_mid_ticks_[i] = static_cast<double>(mid_ticks);
            ewma_var_[i]       = 0.0;
            last_book_ts_ns_[i] = ts.v;
            return;
        }
        const std::int64_t dt = ts.v - last_book_ts_ns_[i];
        if (dt <= 0) return;
        last_book_ts_ns_[i] = ts.v;
        // EWMA decay: weight = 1 - exp(-dt/τ)
        const double w_mid = 1.0 - std::exp(-static_cast<double>(dt) /
                                              static_cast<double>(p_.ewma_tau_ns));
        const double w_var = 1.0 - std::exp(-static_cast<double>(dt) /
                                              static_cast<double>(p_.vol_tau_ns));
        const double mid_d = static_cast<double>(mid_ticks);
        const double dev   = mid_d - ewma_mid_ticks_[i];
        ewma_mid_ticks_[i] += w_mid * dev;
        ewma_var_[i]       += w_var * (dev * dev - ewma_var_[i]);
        if (ewma_samples_[i] < kWarmSamples) ++ewma_samples_[i];
    }
    static constexpr std::size_t kWarmSamples = 500;
    bool est_warm(std::size_t i) const noexcept {
        return ewma_samples_[i] >= kWarmSamples && ewma_var_[i] > 0.0;
    }
    double sigma_ticks(std::size_t i) const noexcept {
        return std::sqrt(ewma_var_[i]);
    }

    // -------------------------------------------------------------- events
    template <ActionEmitter E, class View>
    void on_book_update(TsNs ts, MarketId mkt, E& out, const View& view) noexcept {
        if (mkt.v >= kNumMarkets) return;
        const auto& book = view.book(mkt);
        auto mid_opt = book.mid_ticks();
        if (!mid_opt) return;
        update_ewma(mkt.v, mid_opt->v, ts);
        check_brackets(ts, out, view);
    }

    template <ActionEmitter E, class View>
    void on_tick(TsNs ts, E& out, const View& view) noexcept {
        check_brackets(ts, out, view);
        maybe_trigger(ts, out, view);
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v >= kNumMarkets) return;
        auto& b = brk_[f.mkt.v];
        if (f.client_id == b.entry_cid && b.pos == Pos::PendingEntry) {
            b.pos = b.intended;
            return;
        }
        if (f.client_id == b.exit_cid && b.exit_cid != 0) {
            b.pos      = Pos::Flat;
            b.intended = Pos::Flat;
            b.entry_cid = 0;
            b.exit_cid  = 0;
        }
    }

    void on_ack(const Ack& a) noexcept {
        if (a.state != AckState::Reject) return;
        if (a.mkt.v >= kNumMarkets) return;
        auto& b = brk_[a.mkt.v];
        if (a.client_id == b.entry_cid && b.pos == Pos::PendingEntry) {
            b.pos = Pos::Flat; b.intended = Pos::Flat; b.entry_cid = 0;
        } else if (a.client_id == b.exit_cid && b.pos == Pos::PendingExit) {
            b.pos = b.intended; b.exit_cid = 0;
        }
    }

    // -------------------------------------------------------------- trigger
    template <ActionEmitter E, class View>
    void maybe_trigger(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending(now, out, view);
        // Per-market independent triggers — unlike kyle_basket, each market
        // mean-reverts on its own schedule, so no shared cooldown.
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (!p_.trade_mkt[i])           continue;
            if (brk_[i].pos != Pos::Flat)   continue;
            if (!est_warm(i))               continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            // Pre-trigger drift check (same pattern as kyle_basket).
            const auto inv = view.inventory(mkt);
            if (inv.v != 0) {
                const std::uint32_t cid = ++next_cid_;
                util::emit_flatten(mkt, now, view, out, cid);
                brk_[i].pos = Pos::PendingExit;
                brk_[i].intended = (inv.v > 0) ? Pos::Long : Pos::Short;
                brk_[i].exit_cid = cid;
                brk_[i].qty = Lots{(inv.v > 0) ? inv.v : -inv.v};
                brk_[i].pending_since = now;
                continue;
            }
            const auto& book = view.book(mkt);
            auto mid_opt = book.mid_ticks();
            if (!mid_opt) continue;
            const std::int64_t mid = mid_opt->v;
            const double sigma = sigma_ticks(i);
            const double dev = static_cast<double>(mid) - ewma_mid_ticks_[i];
            const double dev_sigmas = (sigma > 0.0) ? dev / sigma : 0.0;
            if (std::abs(dev) < static_cast<double>(p_.min_dev_ticks)) continue;
            if (std::abs(dev_sigmas) < p_.entry_sigma)                 continue;
            // dev > 0 → mid above mean → SHORT (fade up-move)
            // dev < 0 → mid below mean → LONG (fade down-move)
            const int dir = (dev > 0) ? -1 : +1;
            emit_entry(i, now, dir, mid, sigma, out, view);
        }
    }

    template <ActionEmitter E, class View>
    void emit_entry(std::size_t i, TsNs now, int dir,
                     std::int64_t mid_ticks, double sigma,
                     E& out, const View& view) noexcept {
        const MarketId mkt{static_cast<std::uint32_t>(i)};
        const double tick  = view.tick_size(mkt);
        const double lot   = view.lot_size(mkt);
        const double mid_usd = static_cast<double>(mid_ticks) * tick;
        if (!(mid_usd > 0.0) || !(lot > 0.0)) return;
        const double upl   = view_usd_per_leg(view);
        const double qty_d = upl / (mid_usd * lot);
        const std::int64_t qty_lots = static_cast<std::int64_t>(std::llround(qty_d));
        if (qty_lots < 1) return;
        // SL = entry +/- stop_sigma × σ; TP = ewma (revert to mean).
        const double mid_d  = static_cast<double>(mid_ticks);
        const double sl_off = sigma * p_.stop_sigma;
        const double tp_target = ewma_mid_ticks_[i] +
                                 ((dir > 0) ? +sigma * p_.exit_sigma : -sigma * p_.exit_sigma);
        const std::int64_t sl_ticks = static_cast<std::int64_t>(std::llround(
            (dir > 0) ? mid_d - sl_off : mid_d + sl_off));
        const std::int64_t tp_ticks = static_cast<std::int64_t>(std::llround(tp_target));
        auto& b = brk_[i];
        b.pos            = Pos::PendingEntry;
        b.intended       = (dir > 0) ? Pos::Long : Pos::Short;
        b.entry_px       = Ticks{mid_ticks};
        b.sl_px          = Ticks{sl_ticks};
        b.tp_px          = Ticks{tp_ticks};
        b.qty            = Lots{qty_lots};
        b.entry_ts       = now;
        b.max_hold_until = TsNs{now.v + p_.max_hold_ns};
        b.pending_since  = now;
        b.entry_cid      = ++next_cid_;
        b.exit_cid       = 0;
        OrderIntent oi;
        oi.ts          = now;
        oi.mkt         = mkt;
        oi.type        = OrderType::Market;
        oi.side        = (dir > 0) ? Side::Bid : Side::Ask;
        oi.qty         = b.qty;
        oi.price       = Ticks{0};
        oi.slip_cap_bps = 50.0;
        oi.reduce_only = false;
        oi.client_id   = b.entry_cid;
        out.emit(Action{oi});
        GB_LOG_DEBUG("strategy",
            "mr_entry mkt=%zu dir=%+d qty=%lld mid=%lld ewma=%.1f sigma=%.2f sl=%lld tp=%lld",
            i, dir, static_cast<long long>(qty_lots), static_cast<long long>(mid_ticks),
            ewma_mid_ticks_[i], sigma, static_cast<long long>(sl_ticks),
            static_cast<long long>(tp_ticks));
    }

    template <ActionEmitter E, class View>
    void check_brackets(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending(now, out, view);
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::Long && b.pos != Pos::Short) continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const auto& book = view.book(mkt);
            if (b.pos == Pos::Long) {
                if (auto bb = book.best_bid()) {
                    const std::int64_t px = bb->v;
                    if (px <= b.sl_px.v || px >= b.tp_px.v) {
                        emit_exit(i, now, Side::Ask, out);
                        continue;
                    }
                }
            } else {
                if (auto ba = book.best_ask()) {
                    const std::int64_t px = ba->v;
                    if (px >= b.sl_px.v || px <= b.tp_px.v) {
                        emit_exit(i, now, Side::Bid, out);
                        continue;
                    }
                }
            }
            if (now.v >= b.max_hold_until.v) {
                emit_exit(i, now, (b.pos == Pos::Long) ? Side::Ask : Side::Bid, out);
            }
        }
    }

    template <ActionEmitter E>
    void emit_exit(std::size_t i, TsNs ts, Side side, E& out) noexcept {
        auto& b = brk_[i];
        b.exit_cid = ++next_cid_;
        b.pos = Pos::PendingExit;
        b.pending_since = ts;
        OrderIntent oi;
        oi.ts = ts; oi.mkt = MarketId{static_cast<std::uint32_t>(i)};
        oi.type = OrderType::Market; oi.side = side; oi.qty = b.qty;
        oi.price = Ticks{0}; oi.slip_cap_bps = 50.0;
        oi.reduce_only = true; oi.client_id = b.exit_cid;
        out.emit(Action{oi});
    }

    template <ActionEmitter E, class View>
    void clear_stale_pending(TsNs now, E& out, const View& view) noexcept {
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::PendingEntry && b.pos != Pos::PendingExit) continue;
            if (now.v - b.pending_since.v < kPendingStaleNs) continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const auto inv = view.inventory(mkt);
            if (inv.v != 0) {
                const std::uint32_t cid = ++next_cid_;
                util::emit_flatten(mkt, now, view, out, cid);
                b.pos = Pos::PendingExit;
                b.intended = (inv.v > 0) ? Pos::Long : Pos::Short;
                b.entry_cid = 0;
                b.exit_cid = cid;
                b.qty = Lots{(inv.v > 0) ? inv.v : -inv.v};
                b.pending_since = now;
            } else {
                b.pos = Pos::Flat; b.intended = Pos::Flat;
                b.entry_cid = 0; b.exit_cid = 0;
            }
        }
    }

    // SFINAE: prefer view.usd_per_leg() (PortfolioView), fall back to scalar.
    template <class V>
    static auto view_usd_per_leg_impl(const V& v, int) -> decltype(v.usd_per_leg()) {
        return v.usd_per_leg();
    }
    template <class V>
    double view_usd_per_leg_impl(const V&, ...) const noexcept {
        return p_.usd_per_leg;
    }
    template <class V>
    double view_usd_per_leg(const V& v) const noexcept {
        return view_usd_per_leg_impl(v, 0);
    }

    Params                                       p_{};
    std::array<double, kNumMarkets>              ewma_mid_ticks_{};
    std::array<double, kNumMarkets>              ewma_var_{};
    std::array<std::size_t, kNumMarkets>         ewma_samples_{};
    std::array<std::int64_t, kNumMarkets>        last_book_ts_ns_{};
    std::array<Bracket, kNumMarkets>             brk_{};
    std::uint32_t                                next_cid_ = 1;
};

} // namespace gb::strategies
