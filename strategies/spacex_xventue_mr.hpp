// greenbank2/strategies/spacex_xventue_mr.hpp — cross-venue mean reversion
// between Hyperliquid HIP-3 SpaceX perps on vntl (Ventuals) and xyz (XYZ
// Markets) dexs.
//
// MISSION
// -------
// Two oracle-driven synthetics that reference the same underlying (SpaceX
// secondary-market valuation) but update via independent oracle paths.
// The log-ratio log(vntl/xyz) drifts around a slow-moving equilibrium —
// not strictly cointegrated, but error-correction analysis shows vntl does
// 2-8× the work in mean reversion (γ_v ≈ -1.0 at 12h, γ_x ≈ +0.12).
//
// Two modes:
//   Mode::VntlOnly  (default — captures all γ_v signal, halves slippage)
//     Signal from spread, execute vntl only. No xyz hedge.
//   Mode::Paired
//     β-hedged pair, both legs execute. Used for benchmarking only.
//
// STRUCTURE
// ---------
// Markets (config-bound):
//   kVntl = 0  → vntl:SPACEX  (the reverting leg, the one we trade)
//   kXyz  = 1  → xyz:SPCX     (the reference oracle, no execution in VntlOnly)
//
// Per-tick processing (each Trade event on either market):
//   1. Update last-traded price for the market that printed.
//   2. If both legs have a price, compute spread = log(vntl) − log(xyz)
//      and push into a ring buffer of length Z_WINDOW.
//   3. When buffer is full, compute rolling μ, σ → z = (spread − μ)/σ.
//   4. Check entry/exit conditions and emit Action::Submit if triggered.
//
// Inventory model (Jane Street style):
//   - Strategy maintains its own intent state (Flat / Long / Short).
//   - POMS owns authoritative position via view.inventory(mkt).
//   - Stale-clear (no fill in N seconds) flattens via util::emit_flatten if
//     view.inventory ≠ 0 (per [[greenbank2-inventory-reconciliation-pattern]]).
//
// Frictions baked in:
//   - Vol-scaled notional: size ≈ target_vol_usd / (σ × √horizon)
//   - Min-hold: anti-noise floor; strategy ignores exit signals before it
//   - Max-hold: timeout exit
//   - Latency: SimVenue's LatencyModel handles signal-to-fill delay
//
// Determinism: same .gbn input + same Params + same seed → byte-identical
// audit log. Enforced by tests/test_replay_determinism.cpp.

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class SpacexXventueMr {
public:
    static constexpr std::size_t kNumMarkets = 2;
    static constexpr std::size_t kVntl = 0;   // vntl:SPACEX — the reverting leg
    static constexpr std::size_t kXyz  = 1;   // xyz:SPCX   — reference oracle

    enum class Mode : std::uint8_t {
        VntlOnly = 0,   // recommended — execute vntl only
        Paired   = 1,   // execute both legs (benchmark)
    };

    struct Params {
        Mode         mode = Mode::VntlOnly;

        // Signal — rolling stats over Z_WINDOW spread ticks.
        std::size_t  z_window     = 20'000;
        double       entry_z      = 1.5;
        double       exit_z       = 0.5;       // close when |z| ≤ exit_z

        // Inventory — base position held continuously to earn funding carry.
        // Positive base_inventory_usd → short vntl + long xyz (carry-positive
        // at current +47%/yr funding). Set 0 to disable inventory layer.
        double       base_inventory_usd = 0.0;

        // Sizing for trade overlay (modulation around base inventory).
        double       target_vol_usd = 10'000.0;  // per-trade $ vol target
        double       notional_cap   = 200'000.0;
        // Session multiplier — entries during 12-17 UTC weekday get size × mult.
        double       session_size_mult = 1.0;
        int          session_h_lo       = -1;     // -1 = disabled
        int          session_h_hi       = 17;
        bool         session_weekday_only = true;

        // Timing.
        std::int64_t min_hold_ns      = 10LL * 60 * 1'000'000'000;       // 10 min
        std::int64_t max_hold_ns      = 12LL * 3600 * 1'000'000'000;     // 12h
        std::int64_t stale_clear_ns   = 5LL * 60 * 1'000'000'000;        // 5 min
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;       // 30 min

        // Risk.
        double       slip_cap_bps = 50.0;

        // Per-trade diagnostic CSV. Empty = disabled.
        // Schema:
        //   ts_entry,ts_exit,duration_s,side,entry_z,exit_z,
        //   entry_px_vntl,exit_px_vntl,entry_px_xyz,exit_px_xyz,
        //   notional_usd,gross_pnl_usd,fee_usd,net_pnl_usd,timed_out
        std::string  trade_log_csv = "";
    };

    static constexpr std::string_view name() noexcept { return "spacex_xventue_mr"; }

    SpacexXventueMr() = default;
    explicit SpacexXventueMr(Params p) : p_(std::move(p)) {
        // Clamp z_window to ring buffer capacity.
        if (p_.z_window > kRingCapacity) p_.z_window = kRingCapacity;
        if (p_.z_window < 100) p_.z_window = 100;
    }

    Params&       params()       noexcept { return p_; }
    const Params& params() const noexcept { return p_; }

    // Diagnostic accessors (for tests + dashboard).
    std::size_t trades_entered() const noexcept { return n_trades_; }
    std::size_t signal_fires()   const noexcept { return n_signal_fires_; }
    std::size_t spread_ticks()   const noexcept { return n_pushed_; }
    double      last_z()         const noexcept { return last_z_; }
    bool        in_position()    const noexcept { return state_ == State::Long || state_ == State::Short; }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        // The strategy enforces its own warmup gate via count_ >= z_window
        // (in the signal path). Keep POMS-side warmup minimal so it doesn't
        // double-gate: just a small total-trades floor so the very first
        // events don't bypass risk checks.
        w.min_trades = 100;
        return w;
    }

    // ── event dispatch ──────────────────────────────────────────────────────

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        std::visit([&](const auto& x) noexcept {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Trade>)              on_trade(x, out, view);
            else if constexpr (std::is_same_v<T, BookDiff>)      on_book(x.recv_ts, x.mkt, out, view);
            else if constexpr (std::is_same_v<T, BookSnapshot>)  on_book(x.ts,      x.mkt, out, view);
            else if constexpr (std::is_same_v<T, Tick>)          on_tick(x.ts, out, view);
            else if constexpr (std::is_same_v<T, Fill>)          on_fill(x);
            else if constexpr (std::is_same_v<T, Ack>)           on_ack(x);
            else { (void)x; }
        }, ev);
    }

private:
    // Ring buffer for the spread series. 100k slots ≈ ~12h of pair-aligned ticks.
    static constexpr std::size_t kRingCapacity = 100'000;

    enum class State : std::uint8_t {
        Flat = 0,    // no overlay position beyond base inventory
        Long,        // long the spread overlay (long vntl in VntlOnly mode)
        Short,       // short the spread overlay (short vntl in VntlOnly mode)
        PendingEntry,
        PendingExit,
    };

    Params  p_{};

    // Per-market last trade price (lots-quantized via book in production;
    // here we use price-ticks via the venue's tick size).
    std::array<double, kNumMarkets> last_px_{0.0, 0.0};

    // Ring buffer of log-spread values + rolling running stats.
    std::array<double, kRingCapacity> spread_{};
    std::size_t  head_   = 0;
    std::size_t  count_  = 0;        // valid entries (≤ z_window)
    std::size_t  n_pushed_ = 0;      // total push count (diagnostics)
    double       sum_     = 0.0;
    double       sum_sq_  = 0.0;

    // Strategy state.
    State        state_  = State::Flat;
    Side         entry_side_ = Side::Bid;
    TsNs         entry_ts_{0};
    TsNs         pending_since_{0};
    double       entry_px_v_ = 0.0;
    double       entry_px_x_ = 0.0;
    double       entry_z_    = 0.0;
    double       last_z_     = 0.0;
    Lots         pending_qty_{0};
    Lots         filled_qty_v_{0};
    std::size_t  n_trades_       = 0;
    std::size_t  n_signal_fires_ = 0;

    // Per-trade audit CSV state.

    // Client-id allocator (≥ 70'001 to disambiguate from prefills).
    std::uint32_t next_cid_ = 70'000;

    // ── handlers ────────────────────────────────────────────────────────────

    template <ActionEmitter E, class View>
    void on_trade(const Trade& t, E& out, const View& view) noexcept {
        if (t.mkt.v >= kNumMarkets) return;
        const double tick = view.tick_size(t.mkt);
        const double px   = static_cast<double>(t.price.v) * tick;
        if (px <= 0.0) return;
        last_px_[t.mkt.v] = px;
        maybe_update_signal(t.recv_ts);
        maybe_act(t.recv_ts, out, view);
    }

    template <ActionEmitter E, class View>
    void on_book(TsNs now, MarketId mkt, E& out, const View& view) noexcept {
        // Update last px from book mid when available — keeps the signal
        // fresh between trades. This is the standard "book-driven" path
        // that lets the strategy fire on book updates even in quiet markets.
        if (mkt.v >= kNumMarkets) return;
        const auto& book = view.book(mkt);
        auto mid_opt = book.mid_ticks();
        if (!mid_opt) return;
        const double tick = view.tick_size(mkt);
        const double mid_usd = static_cast<double>(mid_opt->v) * tick;
        if (mid_usd <= 0.0) return;
        last_px_[mkt.v] = mid_usd;
        maybe_update_signal(now);
        maybe_act(now, out, view);
    }

    template <ActionEmitter E, class View>
    void on_tick(TsNs now, E& out, const View& view) noexcept {
        // Heartbeat: handles stale-clear + time-out exits.
        maybe_act(now, out, view);
    }

    void on_fill(const Fill& f) noexcept {
        if (f.client_id <= 70'000) return;
        if (f.mkt.v == kVntl) {
            filled_qty_v_.v += (f.side == Side::Bid) ? f.qty.v : -f.qty.v;
        }
        if (state_ == State::PendingEntry && std::abs(filled_qty_v_.v) >= pending_qty_.v) {
            state_ = (entry_side_ == Side::Bid) ? State::Long : State::Short;
            entry_ts_ = f.ts;
            entry_px_v_ = static_cast<double>(f.price.v);  // ticks; converted on close
            GB_LOG_INFO("strategy",
                "spacex_xventue_mr ENTERED %s vntl @ %lld ticks, z=%.2f, qty=%lld",
                (state_ == State::Long ? "LONG" : "SHORT"),
                static_cast<long long>(f.price.v),
                entry_z_,
                static_cast<long long>(filled_qty_v_.v));
        } else if (state_ == State::PendingExit) {
            state_ = State::Flat;
            ++n_trades_;
            // Reset entry-state for the next cycle.
            filled_qty_v_ = Lots{0};
            pending_qty_  = Lots{0};
            GB_LOG_INFO("strategy",
                "spacex_xventue_mr CLOSED #%zu, ready for next signal",
                n_trades_);
        }
    }

    void on_ack(const Ack& a) noexcept {
        // Track venue acceptance; if Ack carries oid we'd cache it for cancels.
        (void)a;
    }

    // ── signal computation ──────────────────────────────────────────────────

    void maybe_update_signal(TsNs /*now*/) noexcept {
        const double v = last_px_[kVntl];
        const double x = last_px_[kXyz];
        if (v <= 0.0 || x <= 0.0) return;
        const double spread = std::log(v) - std::log(x);
        push_spread(spread);
        if (count_ >= p_.z_window) {
            const double mean = sum_ / static_cast<double>(count_);
            const double var  = sum_sq_ / static_cast<double>(count_) - mean * mean;
            const double sd   = var > 0.0 ? std::sqrt(var) : 0.0;
            last_z_ = (sd > 0.0) ? (spread - mean) / sd : 0.0;
        }
    }

    void push_spread(double s) noexcept {
        if (count_ < p_.z_window) {
            spread_[head_] = s;
            sum_ += s; sum_sq_ += s * s;
            head_ = (head_ + 1) % kRingCapacity;
            ++count_;
        } else {
            // Evict the oldest (head − count). We maintain a true circular
            // buffer; head_ points to the NEXT write slot.
            const std::size_t oldest = (head_ + kRingCapacity - count_) % kRingCapacity;
            const double old = spread_[oldest];
            spread_[oldest] = s;
            sum_    += s - old;
            sum_sq_ += s * s - old * old;
            head_ = (head_ + 1) % kRingCapacity;
        }
        ++n_pushed_;
    }

    // ── action emission ─────────────────────────────────────────────────────

    template <ActionEmitter E, class View>
    void maybe_act(TsNs now, E& out, const View& view) noexcept {
        if (count_ < p_.z_window) return;
        const double z = last_z_;

        // ── exits first ─────────────────────────────────────────────────
        if (state_ == State::Long || state_ == State::Short) {
            const auto held_ns = now.v - entry_ts_.v;
            if (held_ns < p_.min_hold_ns) return;
            const bool z_exit =
                (state_ == State::Long  && z >= -p_.exit_z) ||
                (state_ == State::Short && z <=  p_.exit_z);
            const bool timed_out = (held_ns >= p_.max_hold_ns);
            if (z_exit || timed_out) {
                emit_exit(now, out, view, timed_out);
                return;
            }
            return;
        }
        if (state_ == State::PendingEntry || state_ == State::PendingExit) {
            // Stale-clear: if no fill within stale_clear_ns, give up and reconcile.
            if (now.v - pending_since_.v > p_.stale_clear_ns) {
                stale_clear(now, out, view);
            }
            return;
        }

        // ── entries ─────────────────────────────────────────────────────
        if (std::fabs(z) < p_.entry_z) return;
        emit_entry(now, z, out, view);
    }

    template <class View>
    double session_multiplier(TsNs now, const View& /*v*/) const noexcept {
        if (p_.session_h_lo < 0) return 1.0;
        const std::time_t sec = now.v / 1'000'000'000LL;
        std::tm tm{}; gmtime_r(&sec, &tm);
        if (p_.session_weekday_only && (tm.tm_wday == 0 || tm.tm_wday == 6))
            return 1.0;
        const int h = tm.tm_hour;
        return (h >= p_.session_h_lo && h < p_.session_h_hi) ? p_.session_size_mult : 1.0;
    }

    template <ActionEmitter E, class View>
    void emit_entry(TsNs now, double z, E& out, const View& view) noexcept {
        ++n_signal_fires_;
        const Side side = (z > 0) ? Side::Ask : Side::Bid;
        const double mean = sum_ / static_cast<double>(count_);
        const double var  = sum_sq_ / static_cast<double>(count_) - mean * mean;
        const double sd   = var > 0.0 ? std::sqrt(var) : 1e-6;
        const double horizon_s = static_cast<double>(p_.max_hold_ns) / 1e9;
        const double horizon_sd = sd * std::sqrt(std::max(60.0, horizon_s / 60.0));
        double notional = p_.target_vol_usd / horizon_sd;
        notional *= session_multiplier(now, view);
        if (notional > p_.notional_cap) notional = p_.notional_cap;

        const MarketId mkt{static_cast<std::uint32_t>(kVntl)};
        const double tick = view.tick_size(mkt);
        const double lot  = view.lot_size(mkt);
        const auto& book  = view.book(mkt);
        auto mid_opt = book.mid_ticks();
        const double px = mid_opt ? static_cast<double>(mid_opt->v) * tick : last_px_[kVntl];
        if (n_signal_fires_ <= 3 || n_signal_fires_ % 1000 == 0) {
            GB_LOG_INFO("strategy",
                "spacex_xventue_mr signal #%zu z=%+.2f sd=%.4f notional=$%.0f px=%.2f tick=%.4f lot=%.4f",
                n_signal_fires_, z, sd, notional, px, tick, lot);
        }
        if (px <= 0.0 || lot <= 0.0) {
            if (n_signal_fires_ <= 3) GB_LOG_WARN("strategy", "spacex_xventue_mr early-exit px=%.4f lot=%.4f", px, lot);
            return;
        }
        const auto qty_d = notional / (px * lot);
        if (!(qty_d >= 1.0)) {
            if (n_signal_fires_ <= 3) GB_LOG_WARN("strategy", "spacex_xventue_mr qty too small: qty_d=%.3f", qty_d);
            return;
        }
        const Lots qty{static_cast<std::int64_t>(qty_d)};

        OrderIntent oi;
        oi.ts            = now;
        oi.mkt           = mkt;
        oi.type          = OrderType::Market;
        oi.side          = side;
        oi.qty           = qty;
        oi.price         = Ticks{0};
        oi.slip_cap_bps  = p_.slip_cap_bps;
        oi.reduce_only   = false;
        oi.client_id     = ++next_cid_;
        out.emit(Action{oi});

        // For Paired mode also emit the xyz hedge leg in OPPOSITE direction.
        if (p_.mode == Mode::Paired) {
            const MarketId mkt_x{static_cast<std::uint32_t>(kXyz)};
            const double tick_x = view.tick_size(mkt_x);
            const double lot_x  = view.lot_size(mkt_x);
            const auto& book_x  = view.book(mkt_x);
            auto mid_x = book_x.mid_ticks();
            const double px_x = mid_x ? static_cast<double>(mid_x->v) * tick_x : last_px_[kXyz];
            if (px_x > 0.0 && lot_x > 0.0) {
                const Side side_x = (side == Side::Bid) ? Side::Ask : Side::Bid;
                const double qty_xd = notional / (px_x * lot_x);
                if (qty_xd >= 1.0) {
                    OrderIntent ox;
                    ox.ts = now; ox.mkt = mkt_x; ox.type = OrderType::Market;
                    ox.side = side_x; ox.qty = Lots{static_cast<std::int64_t>(qty_xd)};
                    ox.price = Ticks{0}; ox.slip_cap_bps = p_.slip_cap_bps;
                    ox.reduce_only = false; ox.client_id = ++next_cid_;
                    out.emit(Action{ox});
                }
            }
        }

        state_ = State::PendingEntry;
        entry_side_ = side; entry_z_ = z;
        entry_px_v_ = last_px_[kVntl]; entry_px_x_ = last_px_[kXyz];
        pending_since_ = now;
        pending_qty_ = qty;
        filled_qty_v_ = Lots{0};

        GB_LOG_INFO("strategy",
            "spacex_xventue_mr ENTRY z=%+.2f side=%s qty=%lld notional=$%.0f mode=%s",
            z, (side == Side::Bid ? "BID" : "ASK"),
            static_cast<long long>(qty.v), notional,
            (p_.mode == Mode::VntlOnly ? "vntl_only" : "paired"));
    }

    template <ActionEmitter E, class View>
    void emit_exit(TsNs now, E& out, const View& view, bool timed_out) noexcept {
        const Side close_side = (state_ == State::Long) ? Side::Ask : Side::Bid;
        const MarketId mkt{static_cast<std::uint32_t>(kVntl)};
        const Lots inv = view.inventory(mkt);
        const std::int64_t to_close = std::abs(inv.v);
        if (to_close <= 0) {
            // already flat per POMS — reconcile state.
            state_ = State::Flat;
            return;
        }
        OrderIntent oi;
        oi.ts = now; oi.mkt = mkt; oi.type = OrderType::Market;
        oi.side = close_side; oi.qty = Lots{to_close}; oi.price = Ticks{0};
        oi.slip_cap_bps = p_.slip_cap_bps;
        oi.reduce_only = true; oi.client_id = ++next_cid_;
        out.emit(Action{oi});

        if (p_.mode == Mode::Paired) {
            const MarketId mkt_x{static_cast<std::uint32_t>(kXyz)};
            const Lots inv_x = view.inventory(mkt_x);
            if (inv_x.v != 0) {
                OrderIntent ox;
                ox.ts = now; ox.mkt = mkt_x; ox.type = OrderType::Market;
                ox.side = (inv_x.v > 0) ? Side::Ask : Side::Bid;
                ox.qty = Lots{std::abs(inv_x.v)}; ox.price = Ticks{0};
                ox.slip_cap_bps = p_.slip_cap_bps;
                ox.reduce_only = true; ox.client_id = ++next_cid_;
                out.emit(Action{ox});
            }
        }

        state_ = State::PendingExit;
        pending_since_ = now;
        GB_LOG_INFO("strategy",
            "spacex_xventue_mr EXIT %s qty=%lld z=%+.2f timed_out=%d",
            (close_side == Side::Bid ? "BID" : "ASK"),
            static_cast<long long>(to_close), last_z_, static_cast<int>(timed_out));
    }

    template <ActionEmitter E, class View>
    void stale_clear(TsNs now, E& out, const View& view) noexcept {
        // Reconcile against POMS authoritative inventory (per
        // [[greenbank2-inventory-reconciliation-pattern]]).
        for (std::size_t m = 0; m < kNumMarkets; ++m) {
            const MarketId mkt{static_cast<std::uint32_t>(m)};
            const Lots inv = view.inventory(mkt);
            if (auto fo = util::flatten_intent(mkt, view); fo) {
                OrderIntent oi;
                oi.ts = now; oi.mkt = mkt; oi.type = OrderType::Market;
                oi.side = fo->side; oi.qty = fo->qty; oi.price = Ticks{0};
                oi.slip_cap_bps = p_.slip_cap_bps;
                oi.reduce_only = true; oi.client_id = ++next_cid_;
                out.emit(Action{oi});
            }
        }
        state_ = State::Flat;
        filled_qty_v_ = Lots{0};
        pending_qty_  = Lots{0};
        GB_LOG_WARN("strategy", "spacex_xventue_mr stale-clear; reconciled inventory");
    }
};

} // namespace gb::strategies
