// greenbank2/strategies/kyle_basket.hpp — vol-scaled SL/TP basket on 6 perps
// triggered by the BTC large_trade_momentum signal at hourly cadence.
//
// One header, one struct. Pattern-matches on the Event variant; updates
// signals + per-market vol; emits market OrderIntents through ActionEmitter.
//
// SL/TP logic is inlined (v1 SlTpPolicy was 200 LoC of class for what's 4
// `if`s; the spec calls for it inline).
//
// Convention:
//   * Market 0 = BTC. Trades drive the Kyle signal.
//   * Markets 0..5 each own one RealizedVol estimator.
//   * Entry is a Market OrderIntent on every market with a warm vol estimate.
//   * Exit is a Market OrderIntent in the opposite direction when SL/TP/MaxHold trips.

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/book.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "../signal/large_trade_momentum.hpp"
#include "../signal/realized_vol.hpp"

namespace gb::strategies {

class KyleBasket {
public:
    static constexpr std::size_t kNumMarkets = 6;
    static constexpr std::size_t kBtcIdx     = 0;

    struct Params {
        double       long_thresh    = +0.05625;
        double       short_thresh   = -0.09886;
        // Per-leg notional in USD. Each market gets sized to roughly this
        // many dollars at entry time using the live best-mid + the per-
        // market tick/lot exposed via PomsView. Equal-risk basket by
        // construction — no more 4-order-of-magnitude spread across legs.
        double       usd_per_leg    = 500.0;
        // Same shape for exits: we round-trip exactly the entry qty, so the
        // strategy stores the entry-time quantity in Bracket below.
        double       k_sl           = 2.0;
        double       k_tp           = 4.0;
        std::int64_t max_hold_ns    = 24LL * 3600 * 1'000'000'000;
        std::int64_t hour_ns        = 3600LL * 1'000'000'000;
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
    };

    static constexpr std::string_view name() noexcept { return "kyle_basket"; }

    KyleBasket() = default;
    explicit KyleBasket(Params p) : p_(p) {}

    Params&       params() noexcept       { return p_; }
    const Params& params() const noexcept { return p_; }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        w.min_trades       = 1000;
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            w.min_book_updates_per_market[i] = 100;
        }
        return w;
    }

    // Read-only accessors for tests.
    const signal::LargeTradeMomentum& signal() const noexcept { return sig_; }
    const signal::RealizedVol&        vol(std::size_t i) const noexcept { return rv_[i]; }
    std::size_t                       baskets_entered() const noexcept { return baskets_; }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        std::visit([&](const auto& x) noexcept {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Trade>)              on_trade(x, out, view);
            else if constexpr (std::is_same_v<T, BookDiff>)      on_book_update(x.recv_ts, x.mkt, out, view);
            else if constexpr (std::is_same_v<T, BookSnapshot>)  on_book_update(x.ts, x.mkt, out, view);
            else if constexpr (std::is_same_v<T, Tick>)          on_tick(x.ts, out, view);
            else if constexpr (std::is_same_v<T, Fill>)          on_fill(x);
            else { (void)x; }
        }, ev);
    }

private:
    enum class Pos : std::int8_t { Flat = 0, Long = +1, Short = -1 };

    struct Bracket {
        Pos          pos          = Pos::Flat;
        Ticks        entry_px{};
        Ticks        sl_px{};
        Ticks        tp_px{};
        Lots         qty{};             // entry size (so exit can match exactly)
        TsNs         entry_ts{};
        TsNs         max_hold_until{};
        std::uint32_t entry_cid   = 0;
        std::uint32_t exit_cid    = 0;
    };

    // ------------------------------------------------------------------ events
    template <ActionEmitter E, class View>
    void on_trade(const Trade& t, E& out, const View& view) noexcept {
        if (t.mkt.v == kBtcIdx) sig_.on_trade(t);
        if (t.mkt.v < kNumMarkets) {
            rv_[t.mkt.v].update(t.recv_ts, view.book(t.mkt));
        }
        check_brackets(t.recv_ts, out, view);
    }

    template <ActionEmitter E, class View>
    void on_book_update(TsNs ts, MarketId mkt, E& out, const View& view) noexcept {
        if (mkt.v < kNumMarkets) {
            rv_[mkt.v].update(ts, view.book(mkt));
        }
        check_brackets(ts, out, view);
    }

    template <ActionEmitter E, class View>
    void on_tick(TsNs ts, E& out, const View& view) noexcept {
        check_brackets(ts, out, view);
        maybe_trigger(ts, out, view);

        // Diagnostic heartbeat — every hour of sim time emit a snapshot of
        // the strategy's internal state so backtests that never trigger can
        // be debugged (otherwise we get an empty audit log + no clue why).
        // Gated to INFO so it costs nothing when logging is off.
        if (ts.v - last_diag_ts_.v >= 3600LL * 1'000'000'000LL) {
            last_diag_ts_ = ts;
            std::array<int, kNumMarkets> rv_warm_bits{};
            for (std::size_t i = 0; i < kNumMarkets; ++i)
                rv_warm_bits[i] = rv_[i].warm() ? 1 : 0;
            GB_LOG_INFO("strategy",
                "kyle hb t=%lld sig_warm=%d sig=%.4f rv_warm=[%d%d%d%d%d%d] "
                "pctile_n=%zu signal_n=%zu",
                static_cast<long long>(ts.v),
                static_cast<int>(sig_.warm()),
                sig_.value(),
                rv_warm_bits[0], rv_warm_bits[1], rv_warm_bits[2],
                rv_warm_bits[3], rv_warm_bits[4], rv_warm_bits[5],
                sig_.pctile_count(), sig_.signal_count());
        }
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v >= kNumMarkets) return;
        auto& b = brk_[f.mkt.v];
        // If the fill matches our pending entry client_id, we're now in.
        // If it matches our pending exit client_id (or we're flat-bound),
        // mark flat.
        if (b.pos == Pos::Flat) return;
        if (f.client_id == b.exit_cid && b.exit_cid != 0) {
            b.pos      = Pos::Flat;
            b.exit_cid = 0;
        }
        // entry fills don't change position state -- we set Long/Short
        // when we *send* the entry intent (optimistic; a reject would
        // leave us stuck but POMS audits so ops sees it).
    }

    bool any_open() const noexcept {
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (brk_[i].pos != Pos::Flat) return true;
        }
        return false;
    }

    // ----------------------------------------------------------------- exits
    template <ActionEmitter E, class View>
    void check_brackets(TsNs now, E& out, const View& view) noexcept {
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            auto& b = brk_[i];
            if (b.pos == Pos::Flat) continue;
            if (b.exit_cid != 0) continue;     // exit already in flight
            const auto& book = view.book(MarketId{static_cast<std::uint32_t>(i)});
            if (b.pos == Pos::Long) {
                if (auto bb = book.best_bid()) {
                    const std::int64_t px = bb->v;
                    const bool sl = px <= b.sl_px.v;
                    const bool tp = px >= b.tp_px.v;
                    // SL-first on collision (matches Python sim).
                    if (sl || tp) { emit_exit(i, now, Side::Ask, out); continue; }
                }
            } else {  // Short
                if (auto ba = book.best_ask()) {
                    const std::int64_t px = ba->v;
                    const bool sl = px >= b.sl_px.v;
                    const bool tp = px <= b.tp_px.v;
                    if (sl || tp) { emit_exit(i, now, Side::Bid, out); continue; }
                }
            }
            if (now.v >= b.max_hold_until.v) {
                const Side exit_side = (b.pos == Pos::Long) ? Side::Ask : Side::Bid;
                emit_exit(i, now, exit_side, out);
            }
        }
    }

    template <ActionEmitter E>
    void emit_exit(std::size_t i, TsNs ts, Side side, E& out) noexcept {
        auto& b = brk_[i];
        b.exit_cid = ++next_cid_;
        OrderIntent oi;
        oi.ts          = ts;
        oi.mkt         = MarketId{static_cast<std::uint32_t>(i)};
        oi.type        = OrderType::Market;
        oi.side        = side;
        oi.qty         = b.qty;
        oi.price       = Ticks{0};
        oi.slip_cap_bps = 50.0;
        oi.reduce_only = true;
        oi.client_id   = b.exit_cid;
        out.emit(Action{oi});
    }

    // ---------------------------------------------------------------- entries
    template <ActionEmitter E, class View>
    void maybe_trigger(TsNs now, E& out, const View& view) noexcept {
        if (any_open())            return;
        if (!sig_.warm())          return;
        // First post-warm-up trigger: fire immediately; subsequent triggers
        // wait for the next hour boundary.
        if (now.v < next_hour_decision_.v) return;
        next_hour_decision_.v = ((now.v / p_.hour_ns) + 1) * p_.hour_ns;

        const double v = sig_.value();
        int dir = 0;
        if (v >= p_.long_thresh)  dir = +1;
        else if (v <= p_.short_thresh) dir = -1;
        else { GB_LOG_DEBUG("strategy",
                "trigger@%lld: sig=%.4f in dead-zone [%.4f, %.4f] — skip",
                static_cast<long long>(now.v), v,
                p_.short_thresh, p_.long_thresh); return; }

        GB_LOG_INFO("strategy",
            "trigger@%lld: dir=%+d sig=%.4f — evaluating legs",
            static_cast<long long>(now.v), dir, v);

        bool any_entered = false;
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (!rv_[i].warm()) {
                GB_LOG_DEBUG("strategy", "  leg %zu: skip — rv not warm", i);
                continue;
            }
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const auto& book = view.book(mkt);
            auto px_opt = (dir > 0) ? book.best_ask() : book.best_bid();
            if (!px_opt) {
                GB_LOG_DEBUG("strategy", "  leg %zu: skip — no best %s",
                    i, (dir > 0 ? "ask" : "bid"));
                continue;
            }
            const double tick       = view.tick_size(mkt);
            const double lot        = view.lot_size(mkt);
            const double entry_px_d = static_cast<double>(px_opt->v);
            const double entry_px_usd = entry_px_d * tick;
            const double vol_bps    = rv_[i].vol_bps_daily();
            if (!(vol_bps > 0.0)) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — vol_bps=%.10g (rv warm=%d count=%zu)",
                    i, vol_bps, static_cast<int>(rv_[i].warm()),
                    rv_[i].count());
                continue;
            }
            if (!(entry_px_usd > 0.0) || !(lot > 0.0)) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — bad px/lot (px_usd=%.4f lot=%.6f)",
                    i, entry_px_usd, lot);
                continue;
            }

            // USD sizing: qty_lots = round(usd_per_leg / (price × lot_size)).
            // Floor at 1 lot — if the leg would be sub-1-lot, skip it (legs
            // that small are dominated by fees + rounding error).
            const double qty_d = p_.usd_per_leg / (entry_px_usd * lot);
            const std::int64_t qty_lots =
                static_cast<std::int64_t>(std::llround(qty_d));
            if (qty_lots < 1) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — qty would be %.4f lots (<1) "
                    "px_usd=%.4f lot=%.6f usd_per_leg=%.2f",
                    i, qty_d, entry_px_usd, lot, p_.usd_per_leg);
                continue;
            }

            const double sl_frac = (p_.k_sl * vol_bps) / 1e4;
            const double tp_frac = (p_.k_tp * vol_bps) / 1e4;
            Ticks sl_px{}, tp_px{};
            if (dir > 0) {
                sl_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 - sl_frac)))};
                tp_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 + tp_frac)))};
            } else {
                sl_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 + sl_frac)))};
                tp_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 - tp_frac)))};
            }
            auto& b = brk_[i];
            b.entry_cid      = ++next_cid_;
            b.entry_px       = *px_opt;
            b.sl_px          = sl_px;
            b.tp_px          = tp_px;
            b.qty            = Lots{qty_lots};
            b.entry_ts       = now;
            b.max_hold_until = TsNs{now.v + p_.max_hold_ns};
            b.pos            = (dir > 0) ? Pos::Long : Pos::Short;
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
            any_entered = true;
        }
        if (any_entered) ++baskets_;
    }

    // ----------------------------------------------------------- members
    Params                                     p_;
    signal::LargeTradeMomentum                 sig_{};
    std::array<signal::RealizedVol, kNumMarkets> rv_{};
    std::array<Bracket,             kNumMarkets> brk_{};
    TsNs                                       next_hour_decision_{0};
    TsNs                                       last_diag_ts_{0};
    std::uint32_t                              next_cid_ = 1;
    std::size_t                                baskets_  = 0;
};

} // namespace gb::strategies
