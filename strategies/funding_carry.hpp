// greenbank2/strategies/funding_carry.hpp — third strategy in the
// portfolio. Fires when funding rates are extreme, regardless of price.
//
// MECHANICS (Binance perp):
//   * Funding is paid every 8h at 00:00 / 08:00 / 16:00 UTC.
//   * Longs pay shorts when funding rate > 0; shorts pay longs when < 0.
//   * Position notional × rate = funding paid/received that window.
//
// EDGE: when funding is extreme (|rate| > threshold), positioning is
// already skewed and the rate persists. Taking the receiving side captures
// the carry. The trade is profitable as long as price moves against you
// by less than the funding received during the hold window.
//
// SIGNAL: track latest funding_rate per market. On Tick, if |rate| >
// threshold for any market AND no position open, enter:
//   * rate > +thresh → SHORT the perp (receive funding from longs)
//   * rate < -thresh → LONG the perp  (receive funding from shorts)
//
// EXIT: at the next funding settlement (current_ts + 8h - epsilon), or
// adverse stop at max_loss_bps, or position_held > max_hold_ns.
//
// SIZING: view.usd_per_leg() from the Portfolio allocator.
//
// COMPLEMENT TO kyle_basket + mean_revert_basket: funding extremes
// usually appear AFTER big price moves (positioning skew). Kyle catches
// the move itself; mean_revert catches range-bound oscillation; this
// catches the lingering positioning imbalance. Different windows of
// market behaviour → low correlation.

#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class FundingCarry {
public:
    static constexpr std::size_t kNumMarkets = 6;

    struct Params {
        // 8h-rate thresholds. 1 bp = 0.0001. Binance funding ranges roughly
        // [-50bp, +50bp]/8h with regime tails reaching ±100bp. 5bp is a
        // conservative "extreme" trigger.
        double       funding_thresh = 0.0005;  // |rate| > 5bp/8h
        std::int64_t max_hold_ns    = 8LL * 3600 * 1'000'000'000;  // ~1 window
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
        // Adverse price stop in bps. If price moves against you by more
        // than this much, exit before the funding payment lands.
        double       max_loss_bps   = 50.0;  // 0.5% stop
        double       usd_per_leg    = 250.0;
        std::array<bool, kNumMarkets> trade_mkt = {true, true, true, true, true, true};
    };

    static constexpr std::string_view name() noexcept { return "funding_carry"; }

    FundingCarry() = default;
    explicit FundingCarry(Params p) : p_(p) {}

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        w.min_trades       = 100;
        w.min_book_updates = 100;
        w.min_funding      = 3;
        return w;
    }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        switch (ev.index()) {
            case 4: {  // Funding
                const auto& fnd = *std::get_if<Funding>(&ev);
                if (fnd.mkt.v < kNumMarkets) {
                    last_rate_[fnd.mkt.v]       = fnd.rate;
                    last_rate_ts_ns_[fnd.mkt.v] = fnd.ts.v;
                    ++funding_seen_[fnd.mkt.v];
                }
                break;
            }
            case 7: on_fill(*std::get_if<Fill>(&ev)); break;
            case 8: on_ack (*std::get_if<Ack >(&ev)); break;
            case 9: on_tick(std::get_if<Tick>(&ev)->ts, out, view); break;
            default: break;  // book + trades don't drive this strategy
        }
    }

private:
    enum class Pos : std::int8_t { Flat=0, Long=+1, Short=-1, PendingEntry=+2, PendingExit=+3 };
    struct Bracket {
        Pos          pos = Pos::Flat;
        Pos          intended = Pos::Flat;
        Ticks        entry_px{};
        Lots         qty{};
        TsNs         entry_ts{};
        TsNs         max_hold_until{};
        TsNs         pending_since{};
        std::uint32_t entry_cid = 0;
        std::uint32_t exit_cid  = 0;
        double       rate_at_entry = 0.0;
    };
    static constexpr std::int64_t kPendingStaleNs = 5LL * 60 * 1'000'000'000;

    template <ActionEmitter E, class View>
    void on_tick(TsNs now, E& out, const View& view) noexcept {
        check_brackets(now, out, view);
        maybe_trigger(now, out, view);
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v >= kNumMarkets) return;
        auto& b = brk_[f.mkt.v];
        if (f.client_id == b.entry_cid && b.pos == Pos::PendingEntry) {
            b.pos = b.intended;
            return;
        }
        if (f.client_id == b.exit_cid && b.exit_cid != 0) {
            b.pos = Pos::Flat; b.intended = Pos::Flat;
            b.entry_cid = 0; b.exit_cid = 0;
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

    template <ActionEmitter E, class View>
    void maybe_trigger(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending(now, out, view);
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (!p_.trade_mkt[i])         continue;
            if (brk_[i].pos != Pos::Flat) continue;
            if (funding_seen_[i] < 3)     continue;
            const double rate = last_rate_[i];
            if (std::abs(rate) < p_.funding_thresh) continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            // Drift check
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
            // rate > 0 → longs pay; we want to be SHORT to receive funding.
            // rate < 0 → shorts pay; we want to be LONG to receive funding.
            const int dir = (rate > 0) ? -1 : +1;
            emit_entry(i, now, dir, rate, out, view);
        }
    }

    template <ActionEmitter E, class View>
    void emit_entry(std::size_t i, TsNs now, int dir, double rate,
                     E& out, const View& view) noexcept {
        const MarketId mkt{static_cast<std::uint32_t>(i)};
        const auto& book = view.book(mkt);
        auto mid_opt = book.mid_ticks();
        if (!mid_opt) return;
        const double tick = view.tick_size(mkt);
        const double lot  = view.lot_size(mkt);
        const double mid_usd = static_cast<double>(mid_opt->v) * tick;
        if (!(mid_usd > 0.0) || !(lot > 0.0)) return;
        const double upl   = view_usd_per_leg(view);
        const double qty_d = upl / (mid_usd * lot);
        const std::int64_t qty_lots = static_cast<std::int64_t>(std::llround(qty_d));
        if (qty_lots < 1) return;
        auto& b = brk_[i];
        b.pos            = Pos::PendingEntry;
        b.intended       = (dir > 0) ? Pos::Long : Pos::Short;
        b.entry_px       = Ticks{mid_opt->v};
        b.qty            = Lots{qty_lots};
        b.entry_ts       = now;
        b.max_hold_until = TsNs{now.v + p_.max_hold_ns};
        b.pending_since  = now;
        b.rate_at_entry  = rate;
        b.entry_cid      = ++next_cid_;
        b.exit_cid       = 0;
        OrderIntent oi;
        oi.ts = now; oi.mkt = mkt;
        oi.type = OrderType::Market;
        oi.side = (dir > 0) ? Side::Bid : Side::Ask;
        oi.qty  = b.qty;
        oi.price = Ticks{0};
        oi.slip_cap_bps = 50.0;
        oi.reduce_only  = false;
        oi.client_id    = b.entry_cid;
        out.emit(Action{oi});
        GB_LOG_DEBUG("strategy",
            "carry_entry mkt=%zu dir=%+d qty=%lld rate=%.6f mid=%lld",
            i, dir, static_cast<long long>(qty_lots), rate,
            static_cast<long long>(mid_opt->v));
    }

    template <ActionEmitter E, class View>
    void check_brackets(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending(now, out, view);
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::Long && b.pos != Pos::Short) continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const auto& book = view.book(mkt);
            auto mid_opt = book.mid_ticks();
            // Adverse-move stop (in bps of entry price)
            if (mid_opt) {
                const double tick = view.tick_size(mkt);
                const double ep   = static_cast<double>(b.entry_px.v);
                const double cp   = static_cast<double>(mid_opt->v);
                const double adv_bps = (cp - ep) / ep * 1e4 * ((b.pos == Pos::Long) ? +1.0 : -1.0);
                (void)tick;
                if (adv_bps < -p_.max_loss_bps) {
                    emit_exit(i, now, (b.pos == Pos::Long) ? Side::Ask : Side::Bid, out);
                    continue;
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
                b.entry_cid = 0; b.exit_cid = cid;
                b.qty = Lots{(inv.v > 0) ? inv.v : -inv.v};
                b.pending_since = now;
            } else {
                b.pos = Pos::Flat; b.intended = Pos::Flat;
                b.entry_cid = 0; b.exit_cid = 0;
            }
        }
    }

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

    Params                                  p_{};
    std::array<double, kNumMarkets>         last_rate_{};
    std::array<std::int64_t, kNumMarkets>   last_rate_ts_ns_{};
    std::array<std::size_t, kNumMarkets>    funding_seen_{};
    std::array<Bracket, kNumMarkets>        brk_{};
    std::uint32_t                           next_cid_ = 1;
};

} // namespace gb::strategies
