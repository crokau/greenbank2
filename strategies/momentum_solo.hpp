// greenbank2/strategies/momentum_solo.hpp — single-asset momentum trigger.
//
// Strips kyle_basket down to one market: same LargeTradeMomentum signal,
// but computed on THIS asset (not BTC as cross-trigger), and trades only
// this asset with SL/TP brackets. Designed to pair with volume_generator
// running on the same asset — kyle takes momentum, VG provides chop
// liquidity, POMS-level caps prevent stacking.
//
// Lifecycle:
//   Flat → signal crosses threshold → emit market intent → PendingEntry
//   PendingEntry → fill → Long/Short, record entry_px and bracket levels
//   Long/Short → SL/TP/max_hold/signal_flip → emit reduce-only market → PendingExit
//   PendingExit → fill → Flat
//
// Risk-aware sizing: usd_per_position translated to lots via mid + tick/lot.
// Reduce-only exits via util::emit_flatten.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "../signal/large_trade_momentum.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class MomentumSolo {
public:
    struct Params {
        double       long_thresh    = +0.10;
        double       short_thresh   = -0.10;
        double       usd_per_position = 1000.0;
        double       k_sl           = 2.0;       // SL = entry ± k_sl * vol_bps
        double       k_tp           = 4.0;       // TP = entry ± k_tp * vol_bps
        double       sl_bps_floor   = 25.0;      // min SL distance in bps
        double       tp_bps_floor   = 50.0;      // min TP distance in bps
        std::int64_t max_hold_ns    = 8LL * 3600 * 1'000'000'000;
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
        std::int64_t trigger_cooldown_ns = 1LL * 3600 * 1'000'000'000;  // 1h
        std::int64_t pending_stale_ns    = 5LL * 60 * 1'000'000'000;    // 5min force-clear
        std::int64_t pctile_window_ns = 24LL * 3600 * 1'000'000'000;
        std::int64_t signal_window_ns = 30LL * 60 * 1'000'000'000;
        double       pctile          = 0.90;
    };

    static constexpr std::string_view name() noexcept { return "momentum_solo"; }

    MomentumSolo() : sig_() {}
    explicit MomentumSolo(Params p) : p_(p),
        sig_(p.pctile_window_ns, p.signal_window_ns, p.pctile) {}

    Params&       params() noexcept       { return p_; }
    const Params& params() const noexcept { return p_; }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        w.min_trades       = 1000;
        w.min_book_updates = 0;
        return w;
    }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        switch (ev.index()) {
            case 0: on_trade(*std::get_if<Trade>(&ev), out, view); break;
            case 7: on_fill(*std::get_if<Fill>(&ev)); break;
            case 8: on_ack(*std::get_if<Ack>(&ev)); break;
            case 9: on_tick(std::get_if<Tick>(&ev)->ts, out, view); break;
            default: break;
        }
    }

private:
    enum class Pos : std::int8_t { Flat=0, Long=+1, Short=-1, PendingEntry=+2, PendingExit=+3 };

    template <class E, class View>
    void on_trade(const Trade& t, E& out, const View& view) {
        sig_.on_trade(t);
        last_price_ticks_ = t.price.v;
        // Maintain rough rolling EWMA of |log return| in bps for SL/TP sizing.
        if (last_log_px_ != 0.0) {
            const double px = static_cast<double>(t.price.v);
            const double r_bp = std::abs(std::log(px / last_log_px_)) * 1e4;
            const double alpha = 0.001;
            ret_ewma_bp_ = (1.0 - alpha) * ret_ewma_bp_ + alpha * r_bp;
        }
        last_log_px_ = static_cast<double>(t.price.v);
        maybe_act(t.recv_ts, out, view);
    }

    template <class E, class View>
    void on_tick(TsNs now, E& out, const View& view) {
        maybe_act(now, out, view);
    }

    template <class E, class View>
    void maybe_act(TsNs now, E& out, const View& view) {
        clear_stale_pending(now);
        if (pos_ == Pos::Flat || pos_ == Pos::PendingEntry || pos_ == Pos::PendingExit) {
            if (pos_ == Pos::Flat) maybe_trigger(now, out, view);
        } else {
            check_brackets(now, out, view);
        }
    }

    template <class E, class View>
    void maybe_trigger(TsNs now, E& out, const View& view) {
        if (!sig_.warm()) return;
        if (last_trigger_ts_.v != 0 && now.v - last_trigger_ts_.v < p_.trigger_cooldown_ns) return;
        const double v = sig_.value();
        int dir = 0;
        if (v >= p_.long_thresh)  dir = +1;
        else if (v <= p_.short_thresh) dir = -1;
        else return;

        const MarketId mkt{0};
        const auto& bk = view.book(mkt);
        auto bb = bk.best_bid(); auto ba = bk.best_ask();
        if (!bb || !ba) return;
        const double mid_ticks = 0.5 * (bb->v + ba->v);
        const double tick = view.tick_size(mkt);
        const double lot  = view.lot_size(mkt);
        const double mid_usd = mid_ticks * tick;
        if (mid_usd <= 0 || lot <= 0) return;
        const std::int64_t qty_lots = static_cast<std::int64_t>(std::llround(p_.usd_per_position / (mid_usd * lot)));
        if (qty_lots <= 0) return;

        const std::uint32_t cid = ++next_cid_;
        OrderIntent oi;
        oi.ts        = now;
        oi.mkt       = mkt;
        oi.type      = OrderType::Market;
        oi.side      = (dir > 0) ? Side::Bid : Side::Ask;
        oi.qty       = Lots{qty_lots};
        oi.price     = Ticks{0};
        oi.slip_cap_bps = 50.0;
        oi.client_id = cid;
        out.emit(Action{oi});

        pos_           = Pos::PendingEntry;
        intended_dir_  = dir;
        entry_qty_     = Lots{qty_lots};
        entry_cid_     = cid;
        pending_since_ = now;
        last_trigger_ts_ = now;
        // Size SL/TP off current vol estimate
        const double vol_bp = std::max(p_.sl_bps_floor, ret_ewma_bp_ * 30.0);  // scale up
        sl_bp_ = std::max(p_.sl_bps_floor, p_.k_sl * vol_bp);
        tp_bp_ = std::max(p_.tp_bps_floor, p_.k_tp * vol_bp);
        entry_px_ticks_ = static_cast<std::int64_t>(std::llround(mid_ticks));
        GB_LOG_INFO("strategy",
            "momentum_solo TRIGGER dir=%+d sig=%.4f qty=%lld cid=%u sl=%.1fbp tp=%.1fbp",
            dir, v, (long long)qty_lots, cid, sl_bp_, tp_bp_);
    }

    template <class E, class View>
    void check_brackets(TsNs now, E& out, const View& view) {
        const MarketId mkt{0};
        const auto& bk = view.book(mkt);
        auto bb = bk.best_bid(); auto ba = bk.best_ask();
        if (!bb || !ba) return;
        const double mid_ticks = 0.5 * (bb->v + ba->v);
        if (entry_px_ticks_ == 0) return;
        const double diff_bp = (mid_ticks - entry_px_ticks_) / static_cast<double>(entry_px_ticks_) * 1e4;
        const int dir = (pos_ == Pos::Long) ? +1 : -1;
        const double pnl_bp = diff_bp * dir;
        const bool hit_sl = pnl_bp <= -sl_bp_;
        const bool hit_tp = pnl_bp >=  tp_bp_;
        const bool stale  = (now.v - entry_ts_.v) >= p_.max_hold_ns;
        // Signal flip exit
        const double v = sig_.value();
        const bool sig_flip = (dir > 0 && v <= p_.short_thresh) || (dir < 0 && v >= p_.long_thresh);
        if (!(hit_sl || hit_tp || stale || sig_flip)) return;

        const std::uint32_t cid = ++next_cid_;
        util::emit_flatten(mkt, now, view, out, cid);
        pos_           = Pos::PendingExit;
        exit_cid_      = cid;
        pending_since_ = now;
        GB_LOG_INFO("strategy",
            "momentum_solo EXIT reason=%s pnl_bp=%.2f cid=%u",
            hit_sl?"SL":hit_tp?"TP":stale?"STALE":"SIG_FLIP", pnl_bp, cid);
    }

    void on_fill(const Fill& f) {
        if (pos_ == Pos::PendingEntry && f.client_id == entry_cid_) {
            pos_ = (intended_dir_ > 0) ? Pos::Long : Pos::Short;
            entry_ts_ = f.ts;
            // Use actual fill price for bracket reference
            entry_px_ticks_ = f.price.v;
        } else if (pos_ == Pos::PendingExit && f.client_id == exit_cid_) {
            pos_ = Pos::Flat;
            intended_dir_ = 0;
            entry_qty_ = Lots{0};
            entry_px_ticks_ = 0;
        }
    }

    void on_ack(const Ack&) noexcept { /* track-by-cid via fills */ }

    void clear_stale_pending(TsNs now) {
        if (pos_ != Pos::PendingEntry && pos_ != Pos::PendingExit) return;
        if (now.v - pending_since_.v < p_.pending_stale_ns) return;
        GB_LOG_WARN("strategy", "momentum_solo pending stale (%s) — force clear",
            pos_ == Pos::PendingEntry ? "entry" : "exit");
        pos_ = Pos::Flat;
        intended_dir_ = 0;
        entry_qty_ = Lots{0};
        entry_px_ticks_ = 0;
    }

    Params p_;
    signal::LargeTradeMomentum sig_;
    Pos                        pos_           = Pos::Flat;
    int                        intended_dir_  = 0;
    Lots                       entry_qty_     = Lots{0};
    std::int64_t               entry_px_ticks_= 0;
    TsNs                       entry_ts_      {0};
    TsNs                       pending_since_ {0};
    TsNs                       last_trigger_ts_{0};
    std::uint32_t              entry_cid_     = 0;
    std::uint32_t              exit_cid_      = 0;
    std::uint32_t              next_cid_      = 50'000;
    std::int64_t               last_price_ticks_ = 0;
    double                     last_log_px_   = 0.0;
    double                     ret_ewma_bp_   = 5.0;     // seed at typical small-move
    double                     sl_bp_         = 25.0;
    double                     tp_bp_         = 50.0;
};

} // namespace gb::strategies
