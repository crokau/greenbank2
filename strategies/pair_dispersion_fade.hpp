// greenbank2/strategies/pair_dispersion_fade.hpp — β-hedged pair fade.
//
// Findings underlying this strategy live in
// greenbank2/research/quick_study/ (Python sandbox on Binance 1m klines).
// Headline candidate (LTC/DOGE) post 4-fold walk-forward + corr-regime
// filter validated on the second half of OOS: NW HAC t = 4.97, daily-Sharpe
// 19, 35 bps net / trade.
//
// Mechanics
// ---------
// Three markets:
//   idx 0 = TRIGGER (BTC) — drives the BTC z-score filter; NOT traded.
//   idx 1 = LEG_A          — the higher-β / overshooting leg.
//   idx 2 = LEG_B          — the lower-β / "tier-mate".
//
// 1-minute bars are synthesised from book mid at each minute boundary.
// All rolling stats live in ring buffers indexed by minute index.
//
// Signal (causal):
//   r_X = log(mid_X(t)) − log(mid_X(t-1m))
//   β_X = expanding OLS of r_X on r_BTC, computed from cum-sums up to t-1
//   δ_t = Σ_{last K_SIG bars} ( r_A − (β_A/β_B) · r_B )
//   μ_24, σ_24 = rolling mean/std of δ over the last L_Z bars, ending at t-1
//   z_t = (δ_t − μ_24) / σ_24
//   bz_t = same construction on Σ_{last K_BTC bars} r_BTC
//   ρ_t = rolling 24h corr(r_A, r_B), ending at t-1
//
// Fire when:
//   |z_t|  ≥ p_.z_thresh   AND
//   |bz_t| ≥ p_.btc_z_thresh   AND
//   ρ_t   ≤ p_.corr_max
//
// Trade:
//   trade_dir = −sign(z_t)
//   Leg A: market order in direction `trade_dir`     (long if z < 0)
//   Leg B: market order in direction `−trade_dir`    (short if z < 0)
//   Sizing: leg A at p_.usd_per_leg; leg B at p_.usd_per_leg · |β_A/β_B|
//
// Exit after p_.max_hold_ns. Both legs flatten together. Brackets use the
// same Pending* state machine as kyle_basket (see [[greenbank-kyle-bracket-
// deferred-state]]). Inventory reconciliation via util::emit_flatten on
// stale-clear (see [[greenbank2-inventory-reconciliation-pattern]]).

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "../core/action.hpp"
#include "../core/book.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class PairDispersionFade {
public:
    static constexpr std::size_t kNumMarkets = 3;
    static constexpr std::size_t kBtc = 0;
    static constexpr std::size_t kLegA = 1;
    static constexpr std::size_t kLegB = 2;

    // Ring-buffer sizes (in minutes). Powers of 2 not required since we mod
    // by .size(), but kept reasonable so the strategy fits in cache.
    static constexpr std::size_t kHistMins   = 10080;  // 7-day rolling window
                                                       // (extended from 1440 to allow MA-momentum lean)
    static constexpr std::size_t kBtcLagMins = 60;     // BTC roll-window

    struct Params {
        // Signal lookback (minutes) for the pair dispersion sum δ.
        std::size_t k_sig         = 30;
        // BTC rolling window for the trigger z-score.
        std::size_t k_btc         = 60;
        // Rolling window for μ/σ used to z-score δ and BTC-roll.
        std::size_t z_window      = kHistMins;
        // Rolling window for ρ(A, B).
        std::size_t corr_window   = kHistMins;
        // Trigger thresholds.
        double      z_thresh      = 3.0;
        double      btc_z_thresh  = 1.5;
        double      corr_max      = 0.74;
        // Mean-reversion exit: close open position when |z| drops below this
        // threshold (matches Python `exit_thresh=0.5` semantics). 0.0 = disabled
        // (positions exit only on max_hold timeout).
        double      exit_z_thresh = 0.0;
        // Upper z-cap on entry: skip entries when |z| exceeds this (genuine
        // breakouts are unlikely to mean-revert in 30 min). 0.0 = disabled.
        double      entry_z_max   = 0.0;
        // Absolute spread-move filter, complementing the z-score gate:
        //   trigger requires |δ_now × 1e4| in [entry_spread_min_bps,
        //   entry_spread_max_bps]
        // Z = δ / σ. In low-vol regimes σ is small, so a tiny absolute move
        // can still produce z=5 — but the move isn't worth trading after
        // ~18 bps of round-trip fees. The min floor filters these out; the
        // max ceiling skips genuine breakouts. 0.0 = that side disabled.
        double      entry_spread_min_bps = 0.0;
        double      entry_spread_max_bps = 0.0;
        // Stop-loss on z escalation: exit when z moves further against us
        // beyond this threshold. Matches Python `stop_thresh=8.0`. 0.0 = off.
        double      stop_z_thresh = 0.0;
        // Regime self-monitor (Khandani-Lo 2007): if the avg bps/trade over
        // the last `regime_window` completed round-trips is below
        // `regime_min_bps`, pause new entries. 0 window = disabled. This is
        // the strategy's own kill-switch when realized alpha decays.
        std::size_t regime_window  = 0;
        double      regime_min_bps = 0.0;
        // Time-decay: if the buffer is "stuck" (no new pushes) for this many
        // ns, clear it so a probe trade can fire and the filter can re-assess.
        // Without this, once paused the buffer never gets fresh data and the
        // filter stays paused forever. Default 7 days. 0 = disabled.
        std::int64_t regime_stale_ns = 7LL * 24 * 3600 * 1'000'000'000;
        // Adaptive max-hold: scale base max_hold_ns linearly with recent
        // realized PnL (in bps) over the last `hold_scale_window` trades.
        // avg_bps <= lo_bps  → max_hold *= hold_scale_min  (cut losses fast)
        // avg_bps >= hi_bps  → max_hold *= hold_scale_max  (let winners run)
        // Linear interpolation in between. 0 window = disabled.
        std::size_t hold_scale_window = 0;
        double      hold_scale_lo_bps = -5.0;
        double      hold_scale_hi_bps = 15.0;
        double      hold_scale_min    = 0.33;   // 0.33× → ~10 min on a 30-min base
        double      hold_scale_max    = 2.0;    // 2.0× → ~60 min on a 30-min base
        // Trailing stop: arm when peak running PnL (bps of leg-A notional)
        // reaches `lock_trigger_bps`. Once armed, exit when running PnL
        // drops `lock_stop_bps` BELOW the running peak (giveback).
        // After exit, the pair is on cooldown for `lock_cooldown_ns` before
        // new entries are allowed.
        // 0 trigger = disabled.
        double       lock_trigger_bps  = 0.0;
        double       lock_stop_bps     = 20.0;   // giveback from peak
        std::int64_t lock_cooldown_ns  = 60LL * 60 * 1'000'000'000;  // 1h
        // Skip entries on Saturday (UTC). Empirically Saturday is the
        // quietest day (~0.77× of weekday median vol), so the strategy's z=5
        // events on Saturday are likelier to be noise than real dislocation.
        bool        skip_saturday = false;
        // Hour-of-day sizing weight. If both peak_start and peak_end are
        // ≥ 0, entries in [peak_start, peak_end] UTC get a multiplier of
        // 1.0; entries outside that window get hod_offpeak_weight (≤ 1.0).
        // This is multiplied onto whatever vol-scaling produces — so it
        // can only REDUCE size, never amplify.
        // -1 = disabled (multiplier always 1.0).
        int         hod_peak_start_utc   = -1;
        int         hod_peak_end_utc     = -1;   // inclusive
        double      hod_offpeak_weight   = 1.0;
        // Hard per-trade USD loss cap. If running NET PnL (USD, including
        // fees-to-date) drops below -max_loss_usd while a position is open,
        // flatten both legs reduce-only immediately. 0 = disabled.
        // This caps tail risk independent of the z-based stop_z_thresh,
        // and is denominated in *base* USD (baseline usd_per_leg = $100),
        // so it tightens automatically when vol-scaling sizes up.
        double      max_loss_usd  = 0.0;
        // Hard per-trade USD take-profit. If running NET PnL (USD, fees
        // included) rises above +max_gain_usd while a position is open,
        // flatten both legs reduce-only immediately. 0 = disabled.
        // Mirror of max_loss_usd; pair the two for a ±$X bracket.
        double      max_gain_usd  = 0.0;
        // Polarity flip: when rolling N-trade avg PnL (bps) on the CURRENT
        // polarity drops below `flip_min_bps`, multiply trade direction by
        // −1 and reset the flip buffer. This converts the strategy from
        // mean-revert (fade z=5) to trend-follow (ride z=5) when MR stops
        // paying — and back again if the flipped trades also fail.
        // 0 window = disabled.
        std::size_t flip_window   = 0;
        double      flip_min_bps  = -10.0;   // need consistent losses to flip
        // MA-momentum lean filter — per-leg bullish/bearish based on sign of
        // sum of last `lean_window_bars` minute returns (= sign of cumulative
        // return over that window, equivalent to current close vs lean_window
        // start). Per-trade alignment score = sign(lean_A * side_A) +
        // sign(lean_B * side_B), where side_A = direction, side_B = -direction.
        // If alignment < `lean_min_align`, skip the entry.
        //   lean_window_bars = 0 → disabled (default).
        //   lean_min_align in {-2, -1, 0, +1, +2}: -2 = never skip,
        //     0 = skip only when both legs anti-align (recommended default),
        //     +2 = require both legs to align with momentum.
        std::size_t lean_window_bars = 0;
        int         lean_min_align   = -2;
        // Lean mode: 0 = binary skip (existing — drop entries below
        // `lean_min_align`); 1 = size multiplier (scale usd_per_leg by
        // {-2:0.0, -1:0.25, 0:0.5, +1:0.75, +2:1.0}). Default 0.
        int         lean_mode_size   = 0;
        // Force a per-leg lean to bullish regardless of MA (e.g., ZECUSDT/
        // HYPEUSDT). Default off.
        bool        lean_force_bull_a = false;
        bool        lean_force_bull_b = false;
        // Sizing.
        double      usd_per_leg   = 500.0;
        bool        beta_hedge    = true;
        // Vol-scaled sizing: at entry, scale usd_per_leg by
        //   mult = clip(current_pair_vol_ann / reference_pair_vol_ann,
        //               0, vol_scaling_cap).
        // current_pair_vol_ann = max(annualized 24h std of leg-A returns,
        //                            same for leg-B).
        // reference = vol_scaling_ref_override if > 0 else running EMA over
        // ~10-day half-life (no lookahead).
        // Trades where mult < vol_scaling_floor are skipped (vol-floor
        // suppression — empirically these are loss-making in low-vol regimes).
        // Disabled by default (vol_scaling_enabled = false → mult is always
        // 1.0 and no trades are skipped on this basis).
        bool        vol_scaling_enabled  = false;
        double      vol_scaling_floor    = 0.5;
        double      vol_scaling_cap      = 3.0;
        // Annualized-vol reference. 0.0 = use the online EMA.
        double      vol_scaling_ref_override = 0.0;
        // Warmup bars before vol-scaling becomes active (so the EMA is a
        // meaningful reference). During warmup, multiplier = 1.0.
        std::size_t vol_scaling_warmup_min   = 4320;   // 3 days
        // Hold + stale-clear.
        std::int64_t max_hold_ns      = 60LL * 60 * 1'000'000'000;
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
        std::int64_t trigger_cooldown_ns = 0;
        // Slip-cap on the market orders (bps).
        double      slip_cap_bps  = 50.0;
        // Override for warmup gate. SIZE_MAX = use the auto formula.
        std::size_t min_book_updates_override = SIZE_MAX;
        std::size_t min_trades_override       = SIZE_MAX;
        // Per-trade CSV diagnostic export. Empty = disabled. Header row
        // written on first open; subsequent rows appended.
        // Schema: pair_label,entry_ts_ns,exit_ts_ns,direction,
        //   entry_z,entry_bz,entry_corr,entry_ratio,entry_btc_rv,
        //   entry_hour_utc,entry_px_a_ticks,exit_px_a_ticks,qty_a_lots,
        //   tick_size_a,lot_size_a,fee_a_usd,
        //   entry_px_b_ticks,exit_px_b_ticks,qty_b_lots,tick_size_b,
        //   lot_size_b,fee_b_usd
        std::string trade_log_csv = "";
        std::string pair_label    = "";
    };

    static constexpr std::string_view name() noexcept { return "pair_dispersion_fade"; }

    PairDispersionFade() = default;
    explicit PairDispersionFade(Params p) : p_(std::move(p)) {
        // Ring-buffer reads use `(bar_idx_ - 1 - k) % kHistMins`. If
        // z_window > kHistMins or corr_window > kHistMins, the modulo wraps
        // and we read overwritten history. Clamp at construction so a
        // misconfigured JSON can't silently corrupt the signal.
        if (p_.z_window    > kHistMins) p_.z_window    = kHistMins;
        if (p_.corr_window > kHistMins) p_.corr_window = kHistMins;
    }

    Params&       params() noexcept       { return p_; }
    const Params& params() const noexcept { return p_; }
    std::size_t   trades_entered() const noexcept { return trades_entered_; }
    // Diagnostic — exposed for the unit test.
    struct DebugCounters {
        std::size_t book_updates_seen    = 0;
        std::size_t book_no_bid_ask      = 0;
        std::size_t book_inner_called    = 0;
        std::size_t bars_pushed          = 0;
        std::size_t triggers_evaluated   = 0;
        std::size_t reject_warmup        = 0;
        std::size_t reject_open          = 0;
        std::size_t reject_drift         = 0;
        std::size_t reject_beta          = 0;
        std::size_t reject_sigma_delta   = 0;
        std::size_t reject_sigma_btc     = 0;
        std::size_t reject_z             = 0;
        std::size_t reject_bz            = 0;
        std::size_t reject_corr          = 0;
        std::size_t reject_book          = 0;
        std::size_t reject_qty           = 0;
        double      last_z               = 0.0;
        double      last_bz              = 0.0;
        double      last_corr            = 0.0;
        double      last_ratio           = 0.0;
    };
    const DebugCounters& debug() const noexcept { return dbg_; }
    std::int64_t bar_idx_debug() const noexcept { return bar_idx_; }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        // (z_window + k_sig) minutes × 3 markets ≈ minimum updates to
        // accumulate the needed bars. Overrideable for tests + back-tests
        // where MD cadence is different from prod.
        w.min_book_updates = (p_.min_book_updates_override != SIZE_MAX)
                             ? p_.min_book_updates_override
                             : (p_.z_window + p_.k_sig) * 3;
        w.min_trades       = (p_.min_trades_override != SIZE_MAX)
                             ? p_.min_trades_override
                             : 1000;
        return w;
    }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        ++dbg_.book_updates_seen;   // really "events seen" — repurposed
        switch (ev.index()) {
            case 0: break;                            // Trade — not used
            case 1: {
                const auto& x = *std::get_if<BookDiff>(&ev);
                ++dbg_.book_inner_called;
                on_book_update(x.recv_ts, x.mkt, out, view);
                break;
            }
            case 2: {
                const auto& x = *std::get_if<BookSnapshot>(&ev);
                ++dbg_.book_inner_called;
                on_book_update(x.ts, x.mkt, out, view);
                break;
            }
            case 7: on_fill(*std::get_if<Fill>(&ev)); break;
            case 8: on_ack (*std::get_if<Ack >(&ev)); break;
            case 9: on_tick(std::get_if<Tick>(&ev)->ts, out, view); break;
            default: break;
        }
    }

private:
    enum class Pos : std::int8_t {
        Flat = 0, Long = +1, Short = -1, PendingEntry = +2, PendingExit = +3,
    };

    struct Bracket {
        Pos          pos          = Pos::Flat;
        Pos          intended     = Pos::Flat;
        Lots         qty{};
        TsNs         entry_ts{};
        TsNs         pending_since{};
        TsNs         max_hold_until{};
        std::uint32_t entry_cid   = 0;
        std::uint32_t exit_cid    = 0;
    };

    // Per-pair-trade diagnostic snapshot — one row per trade in the CSV.
    struct TradeRecord {
        std::int64_t entry_ts_ns = 0;
        std::int64_t exit_ts_ns  = 0;
        double      z = 0, bz = 0, corr = 0, ratio = 0, btc_rv = 0;
        int         hour_utc  = 0;
        int         direction = 0;
        // Per-leg fill captures.
        std::int64_t entry_px_a_ticks = 0, exit_px_a_ticks = 0;
        std::int64_t entry_px_b_ticks = 0, exit_px_b_ticks = 0;
        Lots         qty_a{}, qty_b{};
        double       tick_a = 1.0, lot_a = 1.0;
        double       tick_b = 1.0, lot_b = 1.0;
        double       fee_a_usd = 0.0, fee_b_usd = 0.0;
        bool         entry_a_filled = false, entry_b_filled = false;
        bool         exit_a_filled  = false, exit_b_filled  = false;
        bool         in_use = false;
    };

    static constexpr std::int64_t kPendingStaleNs = 5LL * 60 * 1'000'000'000;

    // ---- bar synthesis --------------------------------------------------
    // The contract: at every minute boundary we push exactly one return per
    // market = log( mid_at_end_of_minute_M / mid_at_end_of_minute_M-1 ).
    // mid_now_[m] tracks the LATEST mid observed within the current minute;
    // when we cross a boundary we close out using mid_now_ BEFORE clobbering
    // it with the new minute's first sample. Anything else allows
    // forward-looking contamination.
    // Returns true iff at least one bar was pushed (caller should fire
    // the trigger after a push).
    bool on_book_update_inner(TsNs ts, std::size_t mkt_idx, double mid_d) noexcept {
        if (!(mid_d > 0.0)) return false;
        constexpr std::int64_t kMinutesPerDay = 1440;
        const std::int64_t minute = ts.v / 60'000'000'000LL;
        const std::int64_t day    = minute / kMinutesPerDay;

        // First call ever: anchor & remember.
        if (minute_last_ == std::int64_t{INT64_MIN}) {
            minute_last_   = minute;
            mid_now_[mkt_idx] = mid_d;
            mid_now_day_[mkt_idx] = day;
            return false;
        }

        bool pushed = false;
        if (minute > minute_last_) {
            close_minute_(static_cast<std::size_t>(minute - minute_last_));
            minute_last_ = minute;
            pushed = true;
        }

        mid_now_[mkt_idx]     = mid_d;
        mid_now_day_[mkt_idx] = day;
        return pushed;
    }

    // close_minute_ runs at the boundary. `skipped` is the number of minute-
    // ticks we've crossed (≥1; usually 1). For multi-minute skips we forward-
    // fill r=0 to keep ring buffers aligned in time.
    //
    // **Day-boundary protection**: per-day synthbook files are independent,
    // and the overnight close→open price jump (which CAN'T be traded) would
    // otherwise show up as a huge 1-minute log-return → z-score explodes →
    // strategy fires on an untradeable phantom signal at hour 0 UTC.
    //
    // We track `mid_prev_day_` per market (the UTC day of the snapshot in
    // mid_prev_) and force r=0 whenever the closing minute's day != the
    // snapshot's day. This prevents BOTH the day-0 bar AND the day-1 bar
    // (where the gap would otherwise sneak in via lagged mid_prev_) from
    // emitting overnight-gap returns.
    void close_minute_(std::size_t skipped) noexcept {
        constexpr std::int64_t kMinutesPerDay = 1440;
        for (std::size_t step = 0; step < skipped; ++step) {
            const std::int64_t this_min = minute_last_ + static_cast<std::int64_t>(step) + 1;
            const std::int64_t this_day = this_min / kMinutesPerDay;
            const bool last_step = (step + 1 == skipped);
            std::array<double, kNumMarkets> r{};
            for (std::size_t m = 0; m < kNumMarkets; ++m) {
                const double prev = mid_prev_[m];
                const double now  = mid_now_[m];
                const bool same_day = (mid_prev_day_[m] == this_day);
                if (prev > 0.0 && now > 0.0 && last_step && same_day) {
                    r[m] = std::log(now / prev);
                } else {
                    r[m] = 0.0;
                }
            }
            push_bar_(r);
            if (last_step) {
                // Snap mid_prev_ ONLY for markets whose mid_now_ was updated
                // in this day; otherwise leave mid_prev_ stale so the next
                // bar still detects the day-boundary discontinuity for that
                // market (forward-fills r=0 until fresh same-day data arrives).
                for (std::size_t m = 0; m < kNumMarkets; ++m) {
                    if (mid_now_day_[m] == this_day) {
                        mid_prev_[m]     = mid_now_[m];
                        mid_prev_day_[m] = this_day;
                    }
                }
            }
        }
    }

    void push_bar_(const std::array<double, kNumMarkets>& r) noexcept {
        // Ring write.
        const std::size_t i = static_cast<std::size_t>(bar_idx_ % kHistMins);
        rA_[i] = r[kLegA];
        rB_[i] = r[kLegB];
        rBTC_[i] = r[kBtc];

        // Expanding accumulators for β (sums of squares + products).
        // BTC-relative (kept for downstream BTC roll-z trigger filter).
        n_obs_ += 1;
        s_AB_  += r[kLegA] * r[kBtc];
        s_BB_  += r[kBtc]  * r[kBtc];
        s_CB_  += r[kLegB] * r[kBtc];     // C means "other leg"
        // Direct A-on-B accumulators — Python equivalence: cum(rA·rB), cum(rB²)
        // used by expanding_beta_AB_ to produce β(A | B), which is what the
        // reference Python backtest hedges with.
        s_rA_rB_ += r[kLegA] * r[kLegB];
        s_rB_rB_ += r[kLegB] * r[kLegB];
        // Don't compute β here — compute it at trigger time so the value
        // used is the one through bar t-1 (already enforced by the order in
        // which trigger evaluates relative to push).

        // Rolling sums for the K_SIG and K_BTC windows.
        // We need cumulative sums over a sliding window — simplest is to
        // recompute by stepping back through the ring up to K bars. K is
        // small (30, 60) so this is cheap.

        bar_idx_ += 1;

        // Vol-scaled sizing bookkeeping. Update the per-pair vol EMA after
        // bar_idx_ has been incremented so the std uses the bar just pushed.
        if (p_.vol_scaling_enabled) {
            update_pair_vol_();
        }
    }

    // Standard deviation of `buf` over the most-recent `W` bars (causal).
    // Returns 0.0 if we don't have W bars yet. Sample-based (n divisor).
    double leg_std_(const std::array<double, kHistMins>& buf,
                     std::size_t W) const noexcept {
        if (static_cast<std::size_t>(bar_idx_) < W) return 0.0;
        if (W == 0) return 0.0;
        double sum = 0.0;
        double sum_sq = 0.0;
        for (std::size_t k = 0; k < W; ++k) {
            const std::size_t idx = static_cast<std::size_t>(
                (bar_idx_ - 1 - k) % kHistMins);
            const double r = buf[idx];
            sum    += r;
            sum_sq += r * r;
        }
        const double n    = static_cast<double>(W);
        const double mean = sum / n;
        const double var  = sum_sq / n - mean * mean;
        return (var > 0.0) ? std::sqrt(var) : 0.0;
    }

    // Recompute current pair vol (annualized) from last kHistMins bars and
    // update the EMA. Called from push_bar_ when vol_scaling_enabled.
    void update_pair_vol_() noexcept {
        static constexpr double kMinPerYear = 365.0 * 24.0 * 60.0;
        if (static_cast<std::size_t>(bar_idx_) < kHistMins) return;
        const double std_a = leg_std_(rA_, kHistMins);
        const double std_b = leg_std_(rB_, kHistMins);
        const double pair  = std::max(std_a, std_b) * std::sqrt(kMinPerYear);
        if (!(pair > 0.0)) return;
        vol_current_pair_ = pair;
        // EMA with effective half-life ~ vol_scaling_warmup_min bars
        // (smoothing time = a few days at 1-min cadence).
        const double half_life =
            std::max<std::size_t>(p_.vol_scaling_warmup_min, 60);
        const double alpha = 1.0 - std::exp(-std::log(2.0) / half_life);
        if (vol_pair_ema_ <= 0.0) vol_pair_ema_ = pair;
        else                       vol_pair_ema_ =
            alpha * pair + (1.0 - alpha) * vol_pair_ema_;
        ++vol_warmup_count_;
    }

    // Compute size multiplier for the *next* entry. Returns 1.0 when vol-
    // scaling is disabled or we don't have a reference yet. Returns 0.0 to
    // signal "skip this entry" when mult < floor.
    double vol_size_multiplier_() const noexcept {
        if (!p_.vol_scaling_enabled)                 return 1.0;
        if (vol_current_pair_ <= 0.0)                return 1.0;
        const double ref = (p_.vol_scaling_ref_override > 0.0)
                            ? p_.vol_scaling_ref_override
                            : vol_pair_ema_;
        if (ref <= 0.0)                              return 1.0;
        if (vol_warmup_count_ < p_.vol_scaling_warmup_min) return 1.0;
        double mult = vol_current_pair_ / ref;
        if (mult < p_.vol_scaling_floor)             return 0.0;
        if (mult > p_.vol_scaling_cap)               mult = p_.vol_scaling_cap;
        return mult;
    }

    // Sliding-window sum of the last `K` bars of buffer `buf` ending at the
    // most-recent push (i.e. the most-recent K bars). Returns 0.0 if we
    // haven't pushed enough bars yet.
    double sum_last_(const std::array<double, kHistMins>& buf, std::size_t K) const noexcept {
        if (static_cast<std::size_t>(bar_idx_) < (K)) return 0.0;
        double s = 0.0;
        for (std::size_t k = 0; k < K; ++k) {
            const std::size_t idx = static_cast<std::size_t>((bar_idx_ - 1 - k) % kHistMins);
            s += buf[idx];
        }
        return s;
    }

    // Welford-style mean+std over the last `W` bars of buffer `buf` ENDING AT
    // bar (bar_idx_ - 2), i.e. excluding the most recently pushed bar so the
    // statistic is causal w.r.t. the current minute.
    void window_mu_sigma_(const std::array<double, kHistMins>& buf, std::size_t W,
                          double& mu_out, double& sd_out) const noexcept {
        mu_out = 0.0; sd_out = 0.0;
        if (static_cast<std::size_t>(bar_idx_) < (W + 1)) return;
        double s = 0.0, ss = 0.0;
        for (std::size_t k = 0; k < W; ++k) {
            const std::size_t idx = static_cast<std::size_t>((bar_idx_ - 2 - k) % kHistMins);
            const double x = buf[idx];
            s  += x;
            ss += x * x;
        }
        mu_out = s / static_cast<double>(W);
        const double var = std::max(0.0, ss / static_cast<double>(W) - mu_out * mu_out);
        sd_out = std::sqrt(var);
    }

    // Pearson corr over the last W bars (causal — ends at bar_idx_-2).
    double window_corr_(std::size_t W) const noexcept {
        if (static_cast<std::size_t>(bar_idx_) < (W + 1)) return 0.0;
        double sA = 0.0, sB = 0.0, sAA = 0.0, sBB = 0.0, sAB = 0.0;
        for (std::size_t k = 0; k < W; ++k) {
            const std::size_t idx = static_cast<std::size_t>((bar_idx_ - 2 - k) % kHistMins);
            const double a = rA_[idx], b = rB_[idx];
            sA += a; sB += b;
            sAA += a * a; sBB += b * b;
            sAB += a * b;
        }
        const double n  = static_cast<double>(W);
        const double mA = sA / n, mB = sB / n;
        const double varA = std::max(0.0, sAA / n - mA * mA);
        const double varB = std::max(0.0, sBB / n - mB * mB);
        if (varA <= 0.0 || varB <= 0.0) return 0.0;
        return (sAB / n - mA * mB) / std::sqrt(varA * varB);
    }

    // Causal expanding β through bar t-1. We need the accumulators reflecting
    // bars [0 .. t-2]. Since push_bar_ already added bar (t-1) to s_*, we
    // subtract bar (t-1) off here. Conceptually identical to "shift(1)" in
    // the Python pipeline.
    double expanding_beta_(double leg_r_last, double btc_r_last) const noexcept {
        if (n_obs_ < 200) return 1.0;
        const double sAB_prev = s_AB_  - leg_r_last * btc_r_last;
        const double sBB_prev = s_BB_  - btc_r_last * btc_r_last;
        if (!(sBB_prev > 0.0)) return 1.0;
        return sAB_prev / sBB_prev;
    }

    // Causal expanding β(A on B) through bar t-1 — direct A-on-B, no BTC.
    // Mirrors Python expanding_beta_aOnb(rA, rB): cum(rA·rB) / cum(rB²) with
    // shift(1). push_bar_ already added bar (t-1)'s contribution, so subtract
    // it off here to get accumulators through (t-2).
    double expanding_beta_AB_(double rA_last, double rB_last) const noexcept {
        if (n_obs_ < 200) return 1.0;
        const double s_ab_prev = s_rA_rB_ - rA_last * rB_last;
        const double s_bb_prev = s_rB_rB_ - rB_last * rB_last;
        if (!(s_bb_prev > 0.0)) return 1.0;
        return s_ab_prev / s_bb_prev;
    }

    // The dispersion δ_K over the last K bars, using a single ratio = β_A/β_B
    // sampled at bar t-1.
    double compute_delta_(double ratio) const noexcept {
        if (static_cast<std::size_t>(bar_idx_) < (p_.k_sig)) return 0.0;
        double s = 0.0;
        for (std::size_t k = 0; k < p_.k_sig; ++k) {
            const std::size_t idx = static_cast<std::size_t>((bar_idx_ - 1 - k) % kHistMins);
            s += rA_[idx] - ratio * rB_[idx];
        }
        return s;
    }

    // ---- emission --------------------------------------------------------
    template <ActionEmitter E>
    void emit_market_(MarketId mkt, TsNs ts, Side side, Lots qty,
                      std::uint32_t cid, bool reduce_only, E& out) noexcept {
        OrderIntent oi;
        oi.ts           = ts;
        oi.mkt          = mkt;
        oi.type         = OrderType::Market;
        oi.side         = side;
        oi.qty          = qty;
        oi.price        = Ticks{0};
        oi.slip_cap_bps = p_.slip_cap_bps;
        oi.reduce_only  = reduce_only;
        oi.client_id    = cid;
        out.emit(Action{oi});
    }

    bool any_open_() const noexcept {
        return brk_[kLegA].pos != Pos::Flat || brk_[kLegB].pos != Pos::Flat;
    }

    template <ActionEmitter E, class View>
    void clear_stale_pending_(TsNs now, E& out, const View& view) noexcept {
        for (std::size_t i = kLegA; i <= kLegB; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::PendingEntry && b.pos != Pos::PendingExit) continue;
            if (now.v - b.pending_since.v < kPendingStaleNs) continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const Lots inv = view.inventory(mkt);
            if (inv.v != 0) {
                const std::uint32_t cid = ++next_cid_;
                util::emit_flatten(mkt, now, view, out, cid);
                GB_LOG_WARN("strategy",
                    "pair: stale Pending%s on mkt=%zu (cid=%u/%u) inv=%lld → flatten cid=%u",
                    (b.pos == Pos::PendingEntry ? "Entry" : "Exit"),
                    i, b.entry_cid, b.exit_cid,
                    static_cast<long long>(inv.v), cid);
                b.pos           = Pos::PendingExit;
                b.intended      = (inv.v > 0) ? Pos::Long : Pos::Short;
                b.qty           = Lots{(inv.v > 0) ? inv.v : -inv.v};
                b.entry_cid     = 0;
                b.exit_cid      = cid;
                b.pending_since = now;
            } else {
                b.pos       = Pos::Flat;
                b.intended  = Pos::Flat;
                b.entry_cid = 0;
                b.exit_cid  = 0;
            }
        }
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v >= kNumMarkets) return;
        auto& b = brk_[f.mkt.v];
        if (f.client_id == b.entry_cid && b.entry_cid != 0 && b.pos == Pos::PendingEntry) {
            b.pos = b.intended;
            // Capture entry fill for the diagnostic CSV.
            if (cur_rec_.in_use) {
                // Stamp the entry timestamp from the *first* entry fill so
                // CSV hold-time is fill-to-fill, symmetric with exit_ts_ns.
                if (cur_rec_.entry_ts_ns == 0) {
                    cur_rec_.entry_ts_ns = f.ts.v;
                }
                if (f.mkt.v == kLegA) {
                    cur_rec_.entry_px_a_ticks = f.price.v;
                    cur_rec_.fee_a_usd       += f.fee_usd;
                    cur_rec_.entry_a_filled  = true;
                } else if (f.mkt.v == kLegB) {
                    cur_rec_.entry_px_b_ticks = f.price.v;
                    cur_rec_.fee_b_usd       += f.fee_usd;
                    cur_rec_.entry_b_filled  = true;
                }
            }
            return;
        }
        if (f.client_id == b.exit_cid && b.exit_cid != 0) {
            // Capture exit fill.
            if (cur_rec_.in_use) {
                if (f.mkt.v == kLegA) {
                    cur_rec_.exit_px_a_ticks = f.price.v;
                    cur_rec_.fee_a_usd      += f.fee_usd;
                    cur_rec_.exit_a_filled   = true;
                } else if (f.mkt.v == kLegB) {
                    cur_rec_.exit_px_b_ticks = f.price.v;
                    cur_rec_.fee_b_usd      += f.fee_usd;
                    cur_rec_.exit_b_filled   = true;
                }
            }
            b.pos       = Pos::Flat;
            b.intended  = Pos::Flat;
            b.entry_cid = 0;
            b.exit_cid  = 0;
            // If both legs have fully exited, emit a CSV row and reset.
            if (cur_rec_.in_use && cur_rec_.exit_a_filled && cur_rec_.exit_b_filled) {
                cur_rec_.exit_ts_ns = f.ts.v;
                // Push completed-trade NET return-in-bps to the regime
                // self-monitor buffer (Khandani-Lo style strategy kill-switch).
                push_regime_pnl_();
                write_trade_row_();
                cur_rec_ = TradeRecord{};
            }
        }
    }

    void write_trade_row_() noexcept {
        if (p_.trade_log_csv.empty()) return;
        if (!trade_log_fp_) {
            trade_log_fp_ = std::fopen(p_.trade_log_csv.c_str(), "ab");
            if (!trade_log_fp_) return;
            // Write header iff file is empty.
            std::fseek(trade_log_fp_, 0, SEEK_END);
            if (std::ftell(trade_log_fp_) == 0) {
                std::fprintf(trade_log_fp_,
                    "pair_label,entry_ts_ns,exit_ts_ns,direction,"
                    "entry_z,entry_bz,entry_corr,entry_ratio,entry_btc_rv,"
                    "entry_hour_utc,"
                    "entry_px_a_ticks,exit_px_a_ticks,qty_a_lots,"
                    "tick_size_a,lot_size_a,fee_a_usd,"
                    "entry_px_b_ticks,exit_px_b_ticks,qty_b_lots,"
                    "tick_size_b,lot_size_b,fee_b_usd\n");
            }
        }
        const auto& r = cur_rec_;
        std::fprintf(trade_log_fp_,
            "%s,%lld,%lld,%d,"
            "%.6f,%.6f,%.6f,%.6f,%.8f,"
            "%d,"
            "%lld,%lld,%lld,%.10g,%.10g,%.6f,"
            "%lld,%lld,%lld,%.10g,%.10g,%.6f\n",
            p_.pair_label.c_str(),
            static_cast<long long>(r.entry_ts_ns),
            static_cast<long long>(r.exit_ts_ns),
            r.direction,
            r.z, r.bz, r.corr, r.ratio, r.btc_rv,
            r.hour_utc,
            static_cast<long long>(r.entry_px_a_ticks),
            static_cast<long long>(r.exit_px_a_ticks),
            static_cast<long long>(r.qty_a.v),
            r.tick_a, r.lot_a, r.fee_a_usd,
            static_cast<long long>(r.entry_px_b_ticks),
            static_cast<long long>(r.exit_px_b_ticks),
            static_cast<long long>(r.qty_b.v),
            r.tick_b, r.lot_b, r.fee_b_usd);
        std::fflush(trade_log_fp_);
    }

    // ---- Khandani-Lo regime self-monitor ---------------------------------
    void push_regime_pnl_() noexcept {
        // Buffer needed if regime filter, adaptive hold, OR polarity flip
        // wants recent realized PnL.
        const std::size_t buf_cap =
            std::max(p_.regime_window, p_.hold_scale_window);
        if (buf_cap == 0 && p_.flip_window == 0) return;
        // Compute net trade return in bps of A-leg notional. Uses cur_rec_
        // which still holds the just-completed round-trip's prices & fees.
        const auto& r = cur_rec_;
        const double tickA = r.tick_a, tickB = r.tick_b;
        const double a_pnl_usd = static_cast<double>(r.direction) *
            (r.exit_px_a_ticks - r.entry_px_a_ticks) * tickA *
            static_cast<double>(r.qty_a.v) * r.lot_a;
        const double b_pnl_usd = -static_cast<double>(r.direction) *
            (r.exit_px_b_ticks - r.entry_px_b_ticks) * tickB *
            static_cast<double>(r.qty_b.v) * r.lot_b;
        const double net_usd = a_pnl_usd + b_pnl_usd - r.fee_a_usd - r.fee_b_usd;
        const double notional_a_usd =
            r.entry_px_a_ticks * tickA *
            static_cast<double>(r.qty_a.v) * r.lot_a;
        if (!(notional_a_usd > 0.0)) return;
        const double bps = net_usd / notional_a_usd * 1e4;
        // Ring buffer sized to whichever consumer needs more history.
        if (buf_cap > 0) {
            if (regime_buf_.size() < buf_cap) {
                regime_buf_.push_back(bps);
            } else {
                regime_buf_[regime_head_] = bps;
            }
            regime_head_ = (regime_head_ + 1) % buf_cap;
            regime_last_push_ = TsNs{cur_rec_.exit_ts_ns};
        }

        // Polarity-flip: push to flip buffer, check if avg < threshold → flip.
        if (p_.flip_window > 0) {
            if (flip_buf_.size() < p_.flip_window) {
                flip_buf_.push_back(bps);
            } else {
                flip_buf_[flip_head_] = bps;
            }
            flip_head_ = (flip_head_ + 1) % p_.flip_window;
            if (flip_buf_.size() == p_.flip_window) {
                double s = 0.0;
                for (double x : flip_buf_) s += x;
                const double avg = s / static_cast<double>(p_.flip_window);
                if (avg < p_.flip_min_bps) {
                    polarity_sign_ = -polarity_sign_;
                    flip_buf_.clear();
                    flip_head_ = 0;
                    ++flip_count_;
                }
            }
        }
    }

    // Returns true if regime monitor signals "OK to trade" (or is disabled).
    // Pass the current bar timestamp so we can age out a stuck buffer — once
    // the buffer hasn't received a new trade for `regime_stale_ns`, clear it
    // and let the strategy probe whether conditions improved.
    bool regime_ok_(TsNs now) noexcept {
        if (p_.regime_window == 0) return true;
        const std::size_t K = p_.regime_window;
        if (regime_buf_.size() < K) return true;  // warmup
        // Time-decay: if buffer hasn't been updated in stale_ns, soft-reset.
        if (p_.regime_stale_ns > 0 && regime_last_push_.v != 0 &&
            (now.v - regime_last_push_.v) > p_.regime_stale_ns) {
            regime_buf_.clear();
            regime_head_ = 0;
            return true;   // allow probe trade
        }
        // Sum the most-recent K entries (works whether buffer holds exactly
        // K or more — when adaptive-hold uses a larger window than regime).
        const std::size_t bufsz = regime_buf_.size();
        double s = 0.0;
        for (std::size_t k = 1; k <= K; ++k) {
            const std::size_t idx = (regime_head_ + bufsz - k) % bufsz;
            s += regime_buf_[idx];
        }
        const double avg_bps = s / static_cast<double>(K);
        return avg_bps >= p_.regime_min_bps;
    }

    // Adaptive max-hold: scale by recent-bps average over the last K trades.
    // Returns a multiplier on p_.max_hold_ns. Returns 1.0 (no scaling) if
    // disabled or in warmup.
    double hold_scale_() const noexcept {
        if (p_.hold_scale_window == 0) return 1.0;
        const std::size_t K = std::min(p_.hold_scale_window, regime_buf_.size());
        if (K == 0) return 1.0;
        // Use the most-recent K entries from the ring (regime_buf_).
        // Ring has head at regime_head_; entries are at positions
        // (head-1, head-2, ..., head-K) mod buf.size().
        double s = 0.0;
        const std::size_t bufsz = regime_buf_.size();
        for (std::size_t k = 1; k <= K; ++k) {
            const std::size_t idx = (regime_head_ + bufsz - k) % bufsz;
            s += regime_buf_[idx];
        }
        const double avg = s / static_cast<double>(K);
        // Linear interpolation between (lo_bps, scale_min) and (hi_bps, scale_max).
        const double lo = p_.hold_scale_lo_bps, hi = p_.hold_scale_hi_bps;
        const double smin = p_.hold_scale_min, smax = p_.hold_scale_max;
        if (!(hi > lo)) return 1.0;
        double t = (avg - lo) / (hi - lo);
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        return smin + t * (smax - smin);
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

    // Compute running net PnL (in bps of leg-A notional) for the currently
    // open round-trip using book mid prices. Returns NaN if not both legs
    // are fully entered yet.
    template <class View>
    double running_pnl_bps_(const View& view,
                             double* out_net_usd = nullptr) const noexcept {
        if (!cur_rec_.in_use) return std::numeric_limits<double>::quiet_NaN();
        if (!cur_rec_.entry_a_filled || !cur_rec_.entry_b_filled)
            return std::numeric_limits<double>::quiet_NaN();
        const auto& bookA = view.book(MarketId{kLegA});
        const auto& bookB = view.book(MarketId{kLegB});
        const auto baA = bookA.best_ask(); const auto bbA = bookA.best_bid();
        const auto baB = bookB.best_ask(); const auto bbB = bookB.best_bid();
        if (!baA || !bbA || !baB || !bbB)
            return std::numeric_limits<double>::quiet_NaN();
        const double tickA = view.tick_size(MarketId{kLegA});
        const double tickB = view.tick_size(MarketId{kLegB});
        const double midA_ticks = 0.5 * (baA->v + bbA->v);
        const double midB_ticks = 0.5 * (baB->v + bbB->v);
        const double a_pnl_usd =
            static_cast<double>(cur_rec_.direction) *
            (midA_ticks - cur_rec_.entry_px_a_ticks) * tickA *
            static_cast<double>(cur_rec_.qty_a.v) * cur_rec_.lot_a;
        const double b_pnl_usd =
            -static_cast<double>(cur_rec_.direction) *
            (midB_ticks - cur_rec_.entry_px_b_ticks) * tickB *
            static_cast<double>(cur_rec_.qty_b.v) * cur_rec_.lot_b;
        const double net_usd = a_pnl_usd + b_pnl_usd
                              - cur_rec_.fee_a_usd - cur_rec_.fee_b_usd;
        if (out_net_usd) *out_net_usd = net_usd;
        const double notional_a_usd =
            cur_rec_.entry_px_a_ticks * tickA *
            static_cast<double>(cur_rec_.qty_a.v) * cur_rec_.lot_a;
        if (!(notional_a_usd > 0.0))
            return std::numeric_limits<double>::quiet_NaN();
        return net_usd / notional_a_usd * 1e4;
    }

    // Fire reduce-only market exits on both legs.
    template <ActionEmitter E>
    void flatten_both_(TsNs now, E& out) noexcept {
        for (std::size_t i = kLegA; i <= kLegB; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::Long && b.pos != Pos::Short) continue;
            const Side side = (b.pos == Pos::Long) ? Side::Ask : Side::Bid;
            b.exit_cid      = ++next_cid_;
            b.pos           = Pos::PendingExit;
            b.pending_since = now;
            emit_market_(MarketId{static_cast<std::uint32_t>(i)}, now,
                         side, b.qty, b.exit_cid, /*reduce_only=*/true, out);
        }
    }

    // ---- exits ----------------------------------------------------------
    template <ActionEmitter E, class View>
    void check_brackets_(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending_(now, out, view);
        // Hard per-trade USD loss cap (checked before trailing/z-based exits
        // so it triggers on the same book update that breached). Caps tail
        // risk independent of z dynamics — fires whenever realized + unrealized
        // PnL has dropped below -max_loss_usd while both legs are in.
        if (p_.max_loss_usd > 0.0 && any_open_()) {
            double net_usd = 0.0;
            const double rb = running_pnl_bps_(view, &net_usd);
            if (std::isfinite(rb) && net_usd <= -p_.max_loss_usd) {
                flatten_both_(now, out);
                return;
            }
        }
        // Hard per-trade USD take-profit (mirror of max_loss_usd above).
        if (p_.max_gain_usd > 0.0 && any_open_()) {
            double net_usd = 0.0;
            const double rb = running_pnl_bps_(view, &net_usd);
            if (std::isfinite(rb) && net_usd >= p_.max_gain_usd) {
                flatten_both_(now, out);
                return;
            }
        }
        // Trailing stop: track peak running PnL; once peak reaches
        // lock_trigger_bps, arm. If running PnL drops `lock_stop_bps`
        // below the peak (giveback), flatten and set per-pair cooldown.
        if (p_.lock_trigger_bps > 0.0 && any_open_()) {
            const double rb = running_pnl_bps_(view);
            if (std::isfinite(rb)) {
                if (rb > lock_peak_bps_) lock_peak_bps_ = rb;
                if (!lock_armed_ && lock_peak_bps_ >= p_.lock_trigger_bps) {
                    lock_armed_ = true;
                }
                if (lock_armed_ && (lock_peak_bps_ - rb) >= p_.lock_stop_bps) {
                    flatten_both_(now, out);
                    if (p_.lock_cooldown_ns > 0) {
                        lock_cooldown_until_ = TsNs{now.v + p_.lock_cooldown_ns};
                    }
                    return;
                }
            }
        }
        for (std::size_t i = kLegA; i <= kLegB; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::Long && b.pos != Pos::Short) continue;
            if (now.v < b.max_hold_until.v) continue;
            const Side side = (b.pos == Pos::Long) ? Side::Ask : Side::Bid;
            b.exit_cid      = ++next_cid_;
            b.pos           = Pos::PendingExit;
            b.pending_since = now;
            emit_market_(MarketId{static_cast<std::uint32_t>(i)}, now, side, b.qty,
                         b.exit_cid, /*reduce_only=*/true, out);
        }
    }

    // ---- book updates → bar synthesis -----------------------------------
    template <ActionEmitter E, class View>
    void on_book_update(TsNs ts, MarketId mkt, E& out, const View& view) noexcept {
        if (mkt.v >= kNumMarkets) return;
        const auto& book = view.book(mkt);
        const auto bb = book.best_bid();
        const auto ba = book.best_ask();
        if (!bb || !ba) { ++dbg_.book_no_bid_ask; return; }
        const double tick = view.tick_size(mkt);
        const double mid  = 0.5 * (bb->v + ba->v) * tick;
        const bool pushed = on_book_update_inner(ts, mkt.v, mid);
        if (pushed) ++dbg_.bars_pushed;
        check_brackets_(ts, out, view);
        if (pushed) maybe_trigger_(ts, view, out);
    }

    // ---- Tick — wall-clock heartbeat for hold expiry --------------------
    template <ActionEmitter E, class View>
    void on_tick(TsNs ts, E& out, const View& view) noexcept {
        check_brackets_(ts, out, view);
        // The trigger check is wired to fire AT MOST once per minute boundary
        // and we drive it from book updates (where we know we have fresh
        // mids). The Tick is just used for hold expiry & diagnostics.
        if (ts.v - last_diag_ts_.v >= 3600LL * 1'000'000'000LL && bar_idx_ > 0) {
            last_diag_ts_ = ts;
            GB_LOG_INFO("strategy",
                "pair hb bar_idx=%lld n_obs=%lld pos_A=%d pos_B=%d trades=%zu",
                static_cast<long long>(bar_idx_),
                static_cast<long long>(n_obs_),
                static_cast<int>(brk_[kLegA].pos),
                static_cast<int>(brk_[kLegB].pos),
                trades_entered_);
        }
    }

    // ---- trigger --------------------------------------------------------
    template <ActionEmitter E, class View>
    void maybe_trigger_(TsNs now, const View& view, E& out) noexcept {
        ++dbg_.triggers_evaluated;
        // Need enough history.
        if (static_cast<std::size_t>(bar_idx_) < p_.z_window + p_.k_sig) {
            ++dbg_.reject_warmup; return;
        }
        // Drift check only when both legs Flat (a leg in Long/Short/Pending*
        // is handled by check_brackets_ / z-exit below).
        if (!any_open_()) {
            bool drift = false;
            for (std::size_t i = kLegA; i <= kLegB; ++i) {
                if (brk_[i].pos != Pos::Flat) continue;
                const MarketId mkt{static_cast<std::uint32_t>(i)};
                if (view.inventory(mkt).v == 0) continue;
                const std::uint32_t cid = ++next_cid_;
                util::emit_flatten(mkt, now, view, out, cid);
                const auto inv = view.inventory(mkt);
                brk_[i].pos           = Pos::PendingExit;
                brk_[i].intended      = (inv.v > 0) ? Pos::Long : Pos::Short;
                brk_[i].exit_cid      = cid;
                brk_[i].qty           = Lots{(inv.v > 0) ? inv.v : -inv.v};
                brk_[i].pending_since = now;
                drift = true;
            }
            if (drift) return;
        }

        // Cooldown (entry only — exits below are unaffected).
        const bool cooldown_active =
            last_trigger_ts_.v != 0 &&
            now.v - last_trigger_ts_.v < p_.trigger_cooldown_ns;

        // ---- compute signal ----
        // Last bar's returns (the one just pushed) for β-shift.
        const std::size_t last = static_cast<std::size_t>((bar_idx_ - 1) % kHistMins);
        const double r_A_last   = rA_[last];
        const double r_B_last   = rB_[last];
        const double r_BTC_last = rBTC_[last];

        // Direct β(A on B) — Python equivalence. The earlier formulation
        // β(A,BTC)/β(B,BTC) is not generally equal to β(A|B) unless A and B
        // are perfectly BTC-driven; the screening Python uses A-on-B directly.
        const double ratio = p_.beta_hedge ? expanding_beta_AB_(r_A_last, r_B_last) : 1.0;
        if (!(ratio > 0.0)) { ++dbg_.reject_beta; return; }
        dbg_.last_ratio = ratio;
        (void)r_BTC_last;

        const double delta_now = compute_delta_(ratio);
        double mu_d = 0.0, sd_d = 0.0;
        delta_stats_(ratio, mu_d, sd_d);
        if (!(sd_d > 0.0)) { ++dbg_.reject_sigma_delta; return; }
        const double z = (delta_now - mu_d) / sd_d;
        dbg_.last_z = z;

        const double btc_roll_now = sum_last_(rBTC_, p_.k_btc);
        double mu_b = 0.0, sd_b = 0.0;
        btc_roll_stats_(mu_b, sd_b);
        if (!(sd_b > 0.0)) { ++dbg_.reject_sigma_btc; return; }
        const double bz = (btc_roll_now - mu_b) / sd_b;
        dbg_.last_bz = bz;

        const double rho = window_corr_(p_.corr_window);
        dbg_.last_corr = rho;

        // ---- open-position exits: stop-loss OR target ----
        if (any_open_()) {
            // entry_dir from leg-A intended pos: +1 = long A short B, -1 = short A long B
            int entry_dir = 0;
            if (brk_[kLegA].intended == Pos::Long)  entry_dir = +1;
            else if (brk_[kLegA].intended == Pos::Short) entry_dir = -1;

            // Determine if this trade is RIDE (entry_dir same sign as entry_z)
            // or FADE (entry_dir opposite sign). FADE wins on revert,
            // RIDE wins on spread extension. Exit logic must invert for ride.
            const bool is_ride =
                cur_rec_.in_use &&
                ((entry_dir > 0 && cur_rec_.z > 0.0) ||
                 (entry_dir < 0 && cur_rec_.z < 0.0));

            bool stop_hit, target_hit;
            if (is_ride) {
                // RIDE: target = |z| grew further beyond stop_z_thresh in
                // entry direction (lock in trend); stop = |z| reverted near
                // exit_z_thresh (spread came back, ride is wrong).
                target_hit = (p_.stop_z_thresh > 0.0 &&
                              static_cast<double>(entry_dir) * z > p_.stop_z_thresh);
                stop_hit   = (p_.exit_z_thresh > 0.0 &&
                              std::abs(z) < p_.exit_z_thresh);
            } else {
                // FADE: existing semantics — stop on adverse z growth,
                // target on revert toward zero.
                stop_hit   = (entry_dir != 0 && p_.stop_z_thresh > 0.0 &&
                              (-entry_dir) * z > p_.stop_z_thresh);
                target_hit = (p_.exit_z_thresh > 0.0 &&
                              std::abs(z) < p_.exit_z_thresh);
            }
            if (stop_hit || target_hit) {
                for (std::size_t i = kLegA; i <= kLegB; ++i) {
                    auto& b = brk_[i];
                    if (b.pos != Pos::Long && b.pos != Pos::Short) continue;
                    const Side side = (b.pos == Pos::Long) ? Side::Ask : Side::Bid;
                    b.exit_cid      = ++next_cid_;
                    b.pos           = Pos::PendingExit;
                    b.pending_since = now;
                    emit_market_(MarketId{static_cast<std::uint32_t>(i)}, now,
                                 side, b.qty, b.exit_cid,
                                 /*reduce_only=*/true, out);
                }
            }
            ++dbg_.reject_open;
            return;
        }
        if (cooldown_active) return;

        // Time-of-day / day-of-week gates.
        // Compute once here so HoD weighting and Saturday skip share state.
        int utc_hour = 0, utc_wday = 0;
        {
            const std::time_t t_sec = static_cast<std::time_t>(now.v / 1'000'000'000LL);
            std::tm tm_utc{};
            gmtime_r(&t_sec, &tm_utc);
            utc_hour = tm_utc.tm_hour;
            utc_wday = tm_utc.tm_wday;   // 0 = Sun, 6 = Sat
        }
        if (p_.skip_saturday && utc_wday == 6) {
            ++dbg_.reject_qty; return;
        }

        if (std::abs(z)  < p_.z_thresh)     { ++dbg_.reject_z;    return; }
        // Upper z-cap: skip entries on extreme-tail z (likely breakouts, not
        // reversions). When entry_z_max=0 (default) the gate is off.
        if (p_.entry_z_max > 0.0 && std::abs(z) > p_.entry_z_max) {
            ++dbg_.reject_z; return;
        }
        // Absolute spread-move bounds: the z-score is relative to recent
        // σ, but tiny absolute moves don't pay fees regardless of z.
        // Skip entries when |δ_now| is below the floor or above the ceiling.
        const double abs_delta_bps = std::abs(delta_now) * 1e4;
        if (p_.entry_spread_min_bps > 0.0 && abs_delta_bps < p_.entry_spread_min_bps) {
            ++dbg_.reject_z; return;
        }
        if (p_.entry_spread_max_bps > 0.0 && abs_delta_bps > p_.entry_spread_max_bps) {
            ++dbg_.reject_z; return;
        }
        if (std::abs(bz) < p_.btc_z_thresh) { ++dbg_.reject_bz;   return; }
        if (rho > p_.corr_max)              { ++dbg_.reject_corr; return; }
        // Khandani-Lo regime kill-switch: pause if recent realized PnL has
        // decayed below threshold. Buffer ages out on stale to allow re-probe.
        if (!regime_ok_(now))               { ++dbg_.reject_corr; return; }
        // Post-trailing-stop cooldown: pair sits out new entries until
        // lock_cooldown_until_ passes.
        if (lock_cooldown_until_.v > 0 && now.v < lock_cooldown_until_.v) {
            ++dbg_.reject_corr; return;
        }

        // Polarity-flip: multiply the natural fade direction by the current
        // polarity. polarity_sign_=+1 → fade (mean-revert); -1 → ride (trend).
        const int trade_dir = ((z > 0.0) ? -1 : +1) * polarity_sign_;

        // ---- MA-momentum lean filter ----
        // Bullish/bearish per leg = sign of cumulative return over the last
        // `lean_window_bars` (forced bullish if lean_force_bull_X). Align with
        // trade direction: side_A=+dir, side_B=-dir.
        //   Mode 0 (binary skip): drop if alignment < lean_min_align.
        //   Mode 1 (size mult):   scale usd_per_leg by {-2:0.0, -1:0.25,
        //                          0:0.5, +1:0.75, +2:1.0}.
        double lean_size_mult = 1.0;
        if (p_.lean_window_bars > 0) {
            const std::size_t W = std::min<std::size_t>(p_.lean_window_bars,
                                                          kHistMins);
            if (static_cast<std::size_t>(bar_idx_) >= W) {
                double sumA = 0.0, sumB = 0.0;
                for (std::size_t k = 0; k < W; ++k) {
                    const std::size_t idx =
                        static_cast<std::size_t>((bar_idx_ - 1 - k) % kHistMins);
                    sumA += rA_[idx];
                    sumB += rB_[idx];
                }
                int lean_A = (sumA > 0) ? +1 : (sumA < 0) ? -1 : 0;
                int lean_B = (sumB > 0) ? +1 : (sumB < 0) ? -1 : 0;
                if (p_.lean_force_bull_a) lean_A = +1;
                if (p_.lean_force_bull_b) lean_B = +1;
                const int side_A =  trade_dir;
                const int side_B = -trade_dir;
                int align_A = 0, align_B = 0;
                if (lean_A != 0) align_A = (lean_A * side_A > 0) ? +1 : -1;
                if (lean_B != 0) align_B = (lean_B * side_B > 0) ? +1 : -1;
                const int align = align_A + align_B;
                if (p_.lean_mode_size != 0) {
                    static constexpr double kSizeTbl[5] = {0.0, 0.25, 0.5, 0.75, 1.0};
                    lean_size_mult = kSizeTbl[align + 2];   // align in {-2..+2}
                    if (lean_size_mult <= 0.0) { ++dbg_.reject_corr; return; }
                } else {
                    if (align < p_.lean_min_align) { ++dbg_.reject_corr; return; }
                }
            }
        }

        const auto& book_A = view.book(MarketId{kLegA});
        const auto& book_B = view.book(MarketId{kLegB});
        auto px_A = (trade_dir > 0) ? book_A.best_ask() : book_A.best_bid();
        auto px_B = (trade_dir > 0) ? book_B.best_bid() : book_B.best_ask();
        if (!px_A || !px_B) { ++dbg_.reject_book; return; }

        const double tickA = view.tick_size(MarketId{kLegA});
        const double tickB = view.tick_size(MarketId{kLegB});
        const double lotA  = view.lot_size (MarketId{kLegA});
        const double lotB  = view.lot_size (MarketId{kLegB});
        const double pxA_usd = px_A->v * tickA;
        const double pxB_usd = px_B->v * tickB;
        if (!(pxA_usd > 0.0 && pxB_usd > 0.0 && lotA > 0.0 && lotB > 0.0)) return;

        // Vol-scaling: scale notional by current pair vol vs reference.
        // Multiplier 0.0 means "skip this trade" (vol below floor).
        const double vol_mult = vol_size_multiplier_();
        if (vol_mult <= 0.0) {
            ++vol_skipped_count_;
            ++dbg_.reject_qty;
            return;
        }
        // Hour-of-day weight: ≤ 1.0, multiplies onto vol_mult. Peak window
        // gets 1.0, off-peak gets hod_offpeak_weight. Disabled if either
        // bound is < 0.
        double hod_weight = 1.0;
        if (p_.hod_peak_start_utc >= 0 && p_.hod_peak_end_utc >= 0) {
            const bool in_peak = (utc_hour >= p_.hod_peak_start_utc &&
                                  utc_hour <= p_.hod_peak_end_utc);
            hod_weight = in_peak ? 1.0 : p_.hod_offpeak_weight;
        }
        const double size_mult  = vol_mult * hod_weight * lean_size_mult;
        const double notional_A = p_.usd_per_leg * size_mult;
        const double notional_B = p_.beta_hedge
                                  ? p_.usd_per_leg * size_mult * std::abs(ratio)
                                  : p_.usd_per_leg * size_mult;
        const std::int64_t qty_A_lots =
            static_cast<std::int64_t>(std::llround(notional_A / (pxA_usd * lotA)));
        const std::int64_t qty_B_lots =
            static_cast<std::int64_t>(std::llround(notional_B / (pxB_usd * lotB)));
        if (qty_A_lots < 1 || qty_B_lots < 1) { ++dbg_.reject_qty; return; }

        const Pos posA  = (trade_dir > 0) ? Pos::Long  : Pos::Short;
        const Pos posB  = (trade_dir > 0) ? Pos::Short : Pos::Long;
        const Side sideA = (trade_dir > 0) ? Side::Bid : Side::Ask;
        const Side sideB = (trade_dir > 0) ? Side::Ask : Side::Bid;

        // Stamp brackets BEFORE emitting so an immediate Ack/Fill is matched.
        auto& brA = brk_[kLegA];
        auto& brB = brk_[kLegB];
        // Adaptive max-hold: scale base by recent realized PnL window.
        const double hscale = hold_scale_();
        const std::int64_t hold_ns =
            static_cast<std::int64_t>(p_.max_hold_ns * hscale);

        brA.qty            = Lots{qty_A_lots};
        brA.entry_cid      = ++next_cid_;
        brA.pos            = Pos::PendingEntry;
        brA.intended       = posA;
        brA.pending_since  = now;
        brA.max_hold_until = TsNs{now.v + hold_ns};
        brA.exit_cid       = 0;

        brB.qty            = Lots{qty_B_lots};
        brB.entry_cid      = ++next_cid_;
        brB.pos            = Pos::PendingEntry;
        brB.intended       = posB;
        brB.pending_since  = now;
        brB.max_hold_until = TsNs{now.v + hold_ns};
        brB.exit_cid       = 0;

        // Snapshot entry conditions for the per-trade CSV.
        if (!p_.trade_log_csv.empty()) {
            // BTC realized vol over the last z_window minutes (causal — uses
            // up to bar t-1).
            double btc_rv = 0.0;
            if (static_cast<std::size_t>(bar_idx_) > p_.z_window) {
                double ss = 0.0;
                for (std::size_t k = 0; k < p_.z_window; ++k) {
                    const std::size_t idx = static_cast<std::size_t>(
                        (bar_idx_ - 2 - k) % kHistMins);
                    ss += rBTC_[idx] * rBTC_[idx];
                }
                btc_rv = std::sqrt(ss / static_cast<double>(p_.z_window));
            }
            const std::time_t t_sec = static_cast<std::time_t>(now.v / 1'000'000'000LL);
            std::tm tm_utc{};
            gmtime_r(&t_sec, &tm_utc);

            cur_rec_ = TradeRecord{};
            cur_rec_.in_use     = true;
            lock_armed_         = false;        // reset trailing-lock per trade
            lock_peak_bps_      = -1e18;
            // entry_ts_ns is populated from the FIRST entry fill in on_fill().
            // Leaving it 0 here ensures the CSV's hold-time
            // (exit_ts_ns - entry_ts_ns) measures fill-to-fill, symmetric
            // with exit_ts_ns (which is set on the second exit fill).
            cur_rec_.entry_ts_ns = 0;
            cur_rec_.z          = z;
            cur_rec_.bz         = bz;
            cur_rec_.corr       = rho;
            cur_rec_.ratio      = ratio;
            cur_rec_.btc_rv     = btc_rv;
            cur_rec_.hour_utc   = tm_utc.tm_hour;
            cur_rec_.direction  = trade_dir;
            cur_rec_.qty_a      = brA.qty;
            cur_rec_.qty_b      = brB.qty;
            cur_rec_.tick_a     = tickA;
            cur_rec_.tick_b     = tickB;
            cur_rec_.lot_a      = lotA;
            cur_rec_.lot_b      = lotB;
            // Defensive: stamp the *trigger-time* book quote as a fallback
            // so the CSV never has 0 entry prices even if a fill is lost in
            // a future state-machine change. The real fill price overwrites
            // these in on_fill.
            cur_rec_.entry_px_a_ticks = px_A->v;
            cur_rec_.entry_px_b_ticks = px_B->v;
        }

        emit_market_(MarketId{kLegA}, now, sideA, brA.qty, brA.entry_cid, false, out);
        emit_market_(MarketId{kLegB}, now, sideB, brB.qty, brB.entry_cid, false, out);

        ++trades_entered_;
        last_trigger_ts_ = now;

        GB_LOG_INFO("strategy",
            "pair trigger@%lld: z=%.3f bz=%.3f rho=%.3f ratio=%.4f "
            "dir=%+d qA=%lld qB=%lld",
            static_cast<long long>(now.v), z, bz, rho, ratio, trade_dir,
            static_cast<long long>(qty_A_lots),
            static_cast<long long>(qty_B_lots));
    }

    // Two helpers that walk back through the ring buffers to build μ/σ of
    // δ and BTC-roll respectively, ENDING at bar_idx_ - 2. They are O(z_window
    // × k_sig) and O(z_window × k_btc) per call, called once per book update
    // after a minute boundary. Total cost: ~50k ops per minute. Trivial.
    void delta_stats_(double ratio, double& mu, double& sd) const noexcept {
        mu = 0.0; sd = 0.0;
        if (static_cast<std::size_t>(bar_idx_) < (p_.z_window + p_.k_sig + 1)) return;
        double s = 0.0, ss = 0.0;
        for (std::size_t k = 0; k < p_.z_window; ++k) {
            // window-of-K_SIG sum ending at (bar_idx_ - 2 - k)
            double w = 0.0;
            for (std::size_t j = 0; j < p_.k_sig; ++j) {
                const std::size_t idx =
                    static_cast<std::size_t>((bar_idx_ - 2 - k - j) % kHistMins);
                w += rA_[idx] - ratio * rB_[idx];
            }
            s  += w;
            ss += w * w;
        }
        mu = s / static_cast<double>(p_.z_window);
        sd = std::sqrt(std::max(0.0, ss / static_cast<double>(p_.z_window) - mu * mu));
    }

    void btc_roll_stats_(double& mu, double& sd) const noexcept {
        mu = 0.0; sd = 0.0;
        if (static_cast<std::size_t>(bar_idx_) < (p_.z_window + p_.k_btc + 1)) return;
        double s = 0.0, ss = 0.0;
        for (std::size_t k = 0; k < p_.z_window; ++k) {
            double w = 0.0;
            for (std::size_t j = 0; j < p_.k_btc; ++j) {
                const std::size_t idx =
                    static_cast<std::size_t>((bar_idx_ - 2 - k - j) % kHistMins);
                w += rBTC_[idx];
            }
            s  += w;
            ss += w * w;
        }
        mu = s / static_cast<double>(p_.z_window);
        sd = std::sqrt(std::max(0.0, ss / static_cast<double>(p_.z_window) - mu * mu));
    }

    // The book-update path drives both bar synthesis and (when a minute just
    // ticked over) the trigger evaluation. We fire the trigger from the same
    // call site so the strategy is fully synchronous w.r.t. fresh data.
    // Note: on_book_update was already declared above; this is the version
    // that ALSO runs the trigger evaluator. Kept separate so the unit tests
    // can drive bar synthesis directly without needing a real View.
    // (See on_book_update above.)

    // ---- members --------------------------------------------------------
    Params p_;

    // Mid sampling.
    std::array<double, kNumMarkets> mid_prev_{};
    std::array<double, kNumMarkets> mid_now_{};
    // UTC day-index of mid_prev_/mid_now_ for each market. Day = minute/1440.
    // Used to suppress the overnight-gap return that would otherwise corrupt
    // bar synthesis at day boundaries.
    std::array<std::int64_t, kNumMarkets> mid_prev_day_{};
    std::array<std::int64_t, kNumMarkets> mid_now_day_{};
    std::int64_t minute_last_   = INT64_MIN;

    // 1-minute log-return ring buffers (per market).
    std::array<double, kHistMins> rA_{};
    std::array<double, kHistMins> rB_{};
    std::array<double, kHistMins> rBTC_{};
    std::int64_t bar_idx_ = 0;

    // Expanding β accumulators.
    std::int64_t n_obs_ = 0;
    double       s_AB_  = 0.0;
    double       s_BB_  = 0.0;
    double       s_CB_  = 0.0;
    double       s_rA_rB_ = 0.0;     // sum(rA·rB)  for direct β(A|B)
    double       s_rB_rB_ = 0.0;     // sum(rB²)    for direct β(A|B)
    // Vol-scaled sizing — online EMA of max(annualized 24h vol of leg A,
    // annualized 24h vol of leg B). Updated each bar push. Used as the
    // reference when vol_scaling_ref_override == 0.
    double       vol_pair_ema_      = 0.0;
    std::size_t  vol_warmup_count_  = 0;
    // Most-recent computed pair_vol (annualized) — set when push_bar_ has
    // enough history to compute std over a kHistMins-wide window. Cached so
    // enter_pair_() can reuse without recomputing.
    double       vol_current_pair_  = 0.0;
    // Tracks how many entries we skipped because mult < floor.
    std::size_t  vol_skipped_count_ = 0;
    // Khandani-Lo realized-PnL self-monitor (ring buffer of bps per trade)
    std::vector<double> regime_buf_;
    std::size_t         regime_head_ = 0;
    TsNs                regime_last_push_{0};  // ts of last push for stale check
    // Trailing-stop state (per open trade — reset on entry).
    bool                lock_armed_       = false;     // peak hit lock_trigger_bps
    double              lock_peak_bps_    = -1e18;     // running max of running_pnl_bps
    TsNs                lock_cooldown_until_{0};       // no entries until this ts
    // Polarity-flip state
    int                 polarity_sign_    = +1;        // +1 normal, -1 flipped
    std::vector<double> flip_buf_;
    std::size_t         flip_head_        = 0;
    std::size_t         flip_count_       = 0;         // diagnostic

    // Brackets (one per traded market — kLegA, kLegB; kBtc is unused).
    std::array<Bracket, kNumMarkets> brk_{};

    // Misc.
    TsNs           last_trigger_ts_{0};
    TsNs           last_diag_ts_{0};
    std::uint32_t  next_cid_ = 1;
    std::size_t    trades_entered_ = 0;
    DebugCounters  dbg_{};

    // Per-trade CSV state.
    TradeRecord    cur_rec_{};
    mutable std::FILE* trade_log_fp_ = nullptr;

public:
    ~PairDispersionFade() {
        if (trade_log_fp_) { std::fclose(trade_log_fp_); trade_log_fp_ = nullptr; }
    }
    // Non-copyable, movable (since FILE* ownership).
    PairDispersionFade(const PairDispersionFade&) = delete;
    PairDispersionFade& operator=(const PairDispersionFade&) = delete;
    PairDispersionFade(PairDispersionFade&& o) noexcept
        : p_(std::move(o.p_)), mid_prev_(o.mid_prev_), mid_now_(o.mid_now_),
          mid_prev_day_(o.mid_prev_day_), mid_now_day_(o.mid_now_day_),
          minute_last_(o.minute_last_),
          rA_(o.rA_), rB_(o.rB_), rBTC_(o.rBTC_), bar_idx_(o.bar_idx_),
          n_obs_(o.n_obs_), s_AB_(o.s_AB_), s_BB_(o.s_BB_), s_CB_(o.s_CB_),
          s_rA_rB_(o.s_rA_rB_), s_rB_rB_(o.s_rB_rB_),
          regime_buf_(std::move(o.regime_buf_)), regime_head_(o.regime_head_),
          regime_last_push_(o.regime_last_push_),
          polarity_sign_(o.polarity_sign_),
          flip_buf_(std::move(o.flip_buf_)), flip_head_(o.flip_head_),
          flip_count_(o.flip_count_),
          brk_(o.brk_),
          last_trigger_ts_(o.last_trigger_ts_), last_diag_ts_(o.last_diag_ts_),
          next_cid_(o.next_cid_), trades_entered_(o.trades_entered_),
          dbg_(o.dbg_), cur_rec_(o.cur_rec_), trade_log_fp_(o.trade_log_fp_)
    {
        o.trade_log_fp_ = nullptr;
    }
};

}  // namespace gb::strategies
