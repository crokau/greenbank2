// greenbank2/strategies/safety.hpp — VolumeGenerator with hard safety overlays.
//
// The base VG has SOFT inventory cap (gates new quotes but doesn't flatten) and
// a session-long dd_max (peak-to-trough since strategy start, no daily reset,
// no cooldown). Safety adds three HARD overlays addressing the bad-day pattern
// observed in the m1 backtest (Apr 29 lost $9k almost entirely as carry MTM on
// inventory built the prior day):
//
//   1. **Daily MTM stop** — track intraday P&L from each UTC day's open.
//      If it drops below −daily_mtm_stop_usd, market-flatten every non-zero
//      market + halt all quoting until cooldown_after_stop_ns expires or the
//      next UTC day boundary, whichever comes first. Resets at midnight UTC.
//
//   2. **Velocity-triggered flatten** — if mid price moves more than
//      velocity_trigger_bps in any rolling window of velocity_window_ns AND we
//      hold non-zero inventory on that market, fire a market flatten and enter
//      cooldown. Triggers on the "price falling fast and we're long" scenario
//      that the soft inv cap doesn't catch.
//
//   3. **Hard inventory cap** — if |inventory_usd| > hard_inv_cap_usd on any
//      market, market-flatten that market (no halt — we want to keep quoting,
//      just shed the exposure). The existing `--vg-max-inventory-lots` is soft.
//
// Strategy composes VolumeGenerator. on_event() runs safety gates first; if any
// trigger fires it issues flatten orders directly and (for gates 1 and 2) sets
// halt_until_ns_ to suppress VG quoting until cooldown ends.
//
// Conservative defaults are 0 (off) for every gate so the strategy behaves
// identically to VG until a knob is set.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"
#include "volume_generator.hpp"

namespace gb::strategies {

class Safety {
public:
    struct Params : VolumeGenerator::Params {
        // Gate 1 — daily MTM stop
        double       daily_mtm_stop_usd      = 0.0;       // 0 = off
        // Gate 2 — velocity-triggered flatten
        double       velocity_trigger_bps    = 0.0;       // 0 = off
        std::int64_t velocity_window_ns      = 30LL * 1'000'000'000;  // 30s
        // Gate 3 — hard per-market inventory cap (USD)
        double       hard_inv_cap_usd        = 0.0;       // 0 = off
        // Cooldown after gate 1 or 2 fires
        std::int64_t cooldown_after_stop_ns  = 60LL * 60 * 1'000'000'000;  // 1h
    };

    explicit Safety(Params p) : p_(p), vg_(static_cast<VolumeGenerator::Params>(p)) {}

    const Params& params() const noexcept { return p_; }

    // Required by POMS — delegate to underlying VG.
    WarmupSpec warmup() const noexcept { return vg_.warmup(); }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        const std::int64_t ts_ns = event_ts_ns(ev);
        const double mtm = view.mtm();

        // Update per-market velocity samplers from price-bearing events.
        std::visit([&](const auto& x) noexcept {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Trade>)
                update_velocity_sample(x.mkt, x.recv_ts.v, view);
            else if constexpr (std::is_same_v<T, BookDiff>)
                update_velocity_sample(x.mkt, x.recv_ts.v, view);
            else if constexpr (std::is_same_v<T, Tick>) {
                for (std::size_t m = 0; m < p_.n_markets; ++m)
                    update_velocity_sample(MarketId{static_cast<std::uint32_t>(m)},
                                            x.ts.v, view);
            }
            (void)x;
        }, ev);

        run_safety_gates(ts_ns, mtm, view, out);

        if (ts_ns < halt_until_ns_) return;  // halted, skip VG
        vg_.on_event(ev, out, view);
    }

private:
    enum class HaltReason : std::uint8_t { None, Daily, Velocity };

    struct VelocitySample { std::int64_t ts_ns = 0; double mid = 0.0; };

    static std::int64_t event_ts_ns(const Event& ev) noexcept {
        std::int64_t t = 0;
        std::visit([&](const auto& x) noexcept {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Trade>)            t = x.recv_ts.v;
            else if constexpr (std::is_same_v<T, BookDiff>)    t = x.recv_ts.v;
            else if constexpr (std::is_same_v<T, BookSnapshot>) t = x.ts.v;
            else if constexpr (std::is_same_v<T, Tick>)        t = x.ts.v;
            else if constexpr (std::is_same_v<T, Ack>)         t = x.ts.v;
            else if constexpr (std::is_same_v<T, Fill>)        t = x.ts.v;
            else if constexpr (std::is_same_v<T, MarkPrice>)   t = x.ts.v;
            else if constexpr (std::is_same_v<T, Funding>)     t = x.ts.v;
            (void)x;
        }, ev);
        return t;
    }

    template <class View>
    void update_velocity_sample(MarketId mkt, std::int64_t ts_ns,
                                 const View& view) noexcept {
        if (mkt.v >= kMaxMarkets) return;
        const auto& bk = view.book(mkt);
        const auto m = bk.mid_ticks();
        if (!m) return;
        const double mid = static_cast<double>(m->v) * view.tick_size(mkt);
        auto& vs = vsamp_[mkt.v];
        if (vs.ts_ns == 0) { vs.ts_ns = ts_ns; vs.mid = mid; return; }
        // Keep the oldest sample inside the velocity_window_ns; rotate when
        // it ages past the window.
        if (ts_ns - vs.ts_ns > p_.velocity_window_ns) {
            vs.ts_ns = ts_ns; vs.mid = mid;
        }
    }

    template <class View>
    double velocity_bps(MarketId mkt, const View& view) const noexcept {
        if (mkt.v >= kMaxMarkets) return 0.0;
        const auto& vs = vsamp_[mkt.v];
        if (vs.ts_ns == 0 || vs.mid <= 0.0) return 0.0;
        const auto& bk = view.book(mkt);
        const auto m = bk.mid_ticks();
        if (!m) return 0.0;
        const double cur = static_cast<double>(m->v) * view.tick_size(mkt);
        return (cur - vs.mid) / vs.mid * 1e4;  // signed bps
    }

    template <ActionEmitter E, class View>
    void run_safety_gates(std::int64_t ts_ns, double mtm,
                           const View& view, E& out) noexcept {
        // --- Day boundary: reset day-open mtm + auto-resume daily halts ---
        const std::int64_t day = ts_ns / 86'400'000'000'000LL;
        if (day != cur_day_) {
            cur_day_      = day;
            day_open_mtm_ = mtm;
            if (halt_reason_ == HaltReason::Daily) {
                halt_until_ns_ = 0;
                halt_reason_   = HaltReason::None;
            }
        }
        // Lift expired non-daily halts.
        if (halt_until_ns_ > 0 && ts_ns >= halt_until_ns_
            && halt_reason_ != HaltReason::Daily) {
            halt_until_ns_ = 0;
            halt_reason_   = HaltReason::None;
        }
        // If still halted, skip remaining gates.
        if (ts_ns < halt_until_ns_) return;

        // --- Gate 1: daily MTM stop ---
        if (p_.daily_mtm_stop_usd > 0.0) {
            const double dpnl = mtm - day_open_mtm_;
            if (dpnl <= -p_.daily_mtm_stop_usd) {
                trigger_halt(ts_ns, view, out, HaltReason::Daily, "daily-mtm-stop");
                return;
            }
        }
        // --- Gate 2: velocity-triggered flatten ---
        if (p_.velocity_trigger_bps > 0.0) {
            for (std::size_t m = 0; m < p_.n_markets; ++m) {
                const MarketId mkt{static_cast<std::uint32_t>(m)};
                const Lots inv = view.inventory(mkt);
                if (inv.v == 0) continue;
                const double v = velocity_bps(mkt, view);
                // Adverse: long + price falling, or short + price rising.
                const bool adverse = (inv.v > 0 && v < -p_.velocity_trigger_bps)
                                  || (inv.v < 0 && v >  p_.velocity_trigger_bps);
                if (adverse) {
                    util::emit_flatten(mkt, TsNs{ts_ns}, view, out, next_cid());
                    halt_until_ns_ = ts_ns + p_.cooldown_after_stop_ns;
                    halt_reason_   = HaltReason::Velocity;
                    GB_LOG_WARN("safety",
                        "velocity-flatten mkt=%u inv=%lld vel_bps=%.2f cooldown_until=%lld",
                        mkt.v, static_cast<long long>(inv.v), v,
                        static_cast<long long>(halt_until_ns_));
                    return;  // do not stack more flattens this event
                }
            }
        }
        // --- Gate 3: hard inventory cap (USD), no halt, just flatten that market ---
        // Per-market cooldown: after emitting a flatten, don't re-emit for that
        // market until N seconds pass OR inventory is observed at 0.
        // Without this, the gate fires emit_flatten on every event, piling
        // thousands of in-flight market orders before any can land.
        static constexpr std::int64_t kInvCapCooldownNs = 30LL * 1'000'000'000;  // 30s
        if (p_.hard_inv_cap_usd > 0.0) {
            for (std::size_t m = 0; m < p_.n_markets; ++m) {
                const MarketId mkt{static_cast<std::uint32_t>(m)};
                const Lots inv = view.inventory(mkt);
                if (inv.v == 0) {
                    last_flatten_ns_[m] = 0;  // clear cooldown once flat
                    continue;
                }
                if (ts_ns - last_flatten_ns_[m] < kInvCapCooldownNs) continue;
                const auto& bk = view.book(mkt);
                const auto mid_t = bk.mid_ticks();
                if (!mid_t) continue;
                const double inv_usd = std::abs(
                    static_cast<double>(inv.v) *
                    static_cast<double>(mid_t->v) *
                    view.tick_size(mkt) *
                    view.lot_size(mkt));
                if (inv_usd > p_.hard_inv_cap_usd) {
                    util::emit_flatten(mkt, TsNs{ts_ns}, view, out, next_cid());
                    last_flatten_ns_[m] = ts_ns;
                }
            }
        }
    }

    template <ActionEmitter E, class View>
    void trigger_halt(std::int64_t ts_ns, const View& view, E& out,
                       HaltReason reason, const char* tag) noexcept {
        halt_until_ns_ = ts_ns + p_.cooldown_after_stop_ns;
        halt_reason_   = reason;
        for (std::size_t m = 0; m < p_.n_markets; ++m) {
            util::emit_flatten(MarketId{static_cast<std::uint32_t>(m)},
                                TsNs{ts_ns}, view, out, next_cid());
        }
        GB_LOG_WARN("safety", "halt %s until_ns=%lld",
                     tag, static_cast<long long>(halt_until_ns_));
    }

    std::uint32_t next_cid() noexcept {
        if (next_cid_ < kSafetyCidBase) next_cid_ = kSafetyCidBase;
        return ++next_cid_;
    }
    static constexpr std::uint32_t kSafetyCidBase = 0xF0000000u;
    static constexpr std::size_t   kMaxMarkets    = 16;

    Params           p_;
    VolumeGenerator  vg_;

    std::int64_t                          cur_day_       = -1;
    double                                day_open_mtm_  = 0.0;
    std::int64_t                          halt_until_ns_ = 0;
    HaltReason                            halt_reason_   = HaltReason::None;
    std::uint32_t                         next_cid_      = kSafetyCidBase;
    std::array<VelocitySample, kMaxMarkets> vsamp_{};
    std::array<std::int64_t, kMaxMarkets>   last_flatten_ns_{};  // gate 3 cooldown
};

} // namespace gb::strategies
