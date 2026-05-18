// greenbank2/signal/large_trade_momentum.hpp — Kyle (1985) large-trader
// footprint signal. Port of v1; same algorithm, same numerics, but expressed
// against the v2 Event variant.
//
// Strategy: trailing 24h percentile of trade sizes defines "large". For each
// large trade contribute sign(aggressor) * size to a rolling 30-min signed
// sum; signal_value = signed_large_sum / total_volume_in_window  ∈ [-1, +1].
//
// `warm()` requires BOTH:
//   (1) pctile_window_.size() > 1000   — usable percentile threshold
//   (2) signal_window_.size() >= 100 AND span >= 0.5 × signal_window_ns_
//
// Diagnostic from live ops 2026-05-17: without (2), Tardis backfill warms (1)
// but signal_window evicts every old trade the instant the first live trade
// arrives, so signal can saturate to ±1.0 off 1–2 prints.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>
#include <vector>

#include "../core/book.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"

namespace gb::signal {

class LargeTradeMomentum {
public:
    LargeTradeMomentum(std::int64_t pctile_window_ns = 24LL * 3600 * 1'000'000'000,
                       std::int64_t signal_window_ns = 30LL  * 60   * 1'000'000'000,
                       double       pctile           = 0.90)
        : pctile_window_ns_(pctile_window_ns),
          signal_window_ns_(signal_window_ns),
          pctile_(pctile) {
        // Pre-size the ring buffers. 24h × ~5M trades/day for BTC → 5M entries
        // in the percentile window is the upper bound; round up to a power of
        // two for fast modular indexing. The signal window (30 min) is ~10×
        // smaller. Both buffers will allocate ~80 MB combined for BTC.
        pctile_cap_ = next_pow2(kPctileMaxEntries);
        pctile_mask_ = pctile_cap_ - 1;
        pctile_ring_.resize(pctile_cap_);
        sig_cap_ = next_pow2(kSignalMaxEntries);
        sig_mask_ = sig_cap_ - 1;
        sig_ring_.resize(sig_cap_);
    }

    static constexpr std::string_view name() noexcept {
        return "large_trade_momentum";
    }

    void on_trade(const Trade& ev) {
        const auto ts = ev.recv_ts;   // strategy/matcher clock (see core/event.hpp)
        // -- pctile window: push back, evict expired from front --
        pctile_ring_[pctile_tail_ & pctile_mask_] = {ts, ev.qty};
        ++pctile_tail_;
        const std::int64_t pctile_cutoff = ts.v - pctile_window_ns_;
        while (pctile_head_ < pctile_tail_ &&
               pctile_ring_[pctile_head_ & pctile_mask_].ts.v < pctile_cutoff) {
            ++pctile_head_;
        }

        // 90th percentile of a 24h trade-size window is slow-moving — sorting
        // millions of entries per print costs trillions of ops/day. Recompute
        // every kThresholdStride trades; classification lag is bounded by the
        // stride and the threshold itself barely moves over that window.
        if ((++trades_since_recompute_) >= kThresholdStride ||
            last_threshold_ == std::numeric_limits<std::int64_t>::max()) {
            last_threshold_          = compute_threshold();
            trades_since_recompute_  = 0;
        }

        const bool    is_large   = (ev.qty.v >= last_threshold_);
        const std::int64_t signed_qty =
            ev.qty.v * (ev.aggressor == Side::Ask ? +1 : -1);
        const std::int64_t signed_large = is_large ? signed_qty : 0;
        sig_ring_[sig_tail_ & sig_mask_] = {ts, ev.qty, signed_large};
        ++sig_tail_;
        total_volume_ += ev.qty.v;
        signed_large_ += signed_large;
        const std::int64_t sig_cutoff = ts.v - signal_window_ns_;
        while (sig_head_ < sig_tail_ &&
               sig_ring_[sig_head_ & sig_mask_].ts.v < sig_cutoff) {
            const auto& front = sig_ring_[sig_head_ & sig_mask_];
            total_volume_ -= front.qty.v;
            signed_large_ -= front.signed_large;
            ++sig_head_;
        }
        last_value_ = total_volume_ > 0
            ? static_cast<double>(signed_large_) /
              static_cast<double>(total_volume_)
            : 0.0;

        const std::size_t pctile_size = pctile_tail_ - pctile_head_;
        const std::size_t sig_size    = sig_tail_ - sig_head_;
        const bool pctile_warm = pctile_size > 1000;
        bool signal_warm = false;
        if (sig_size >= kMinSignalSamples) {
            const std::int64_t span =
                sig_ring_[(sig_tail_ - 1) & sig_mask_].ts.v -
                sig_ring_[sig_head_ & sig_mask_].ts.v;
            const std::int64_t need = static_cast<std::int64_t>(
                signal_window_ns_ * kMinSignalSpanFrac);
            signal_warm = span >= need;
        }
        warm_ = pctile_warm && signal_warm;
    }

    // Book events ignored — pure trade signal.
    void on_book(const Book&) noexcept {}

    static constexpr std::size_t kMinSignalSamples  = 100;
    static constexpr double      kMinSignalSpanFrac = 0.50;

    double       value()           const noexcept { return last_value_; }
    bool         warm()            const noexcept { return warm_; }
    std::int64_t threshold_lots()  const noexcept { return last_threshold_; }
    std::size_t  pctile_count()    const noexcept { return pctile_tail_ - pctile_head_; }
    std::size_t  signal_count()    const noexcept { return sig_tail_    - sig_head_; }

private:
    static std::size_t next_pow2(std::size_t n) noexcept {
        std::size_t p = 1;
        while (p < n) p <<= 1;
        return p;
    }

    std::int64_t compute_threshold() {
        const std::size_t n = pctile_tail_ - pctile_head_;
        if (n < 100) return std::numeric_limits<std::int64_t>::max();
        // Stratified sample: nth_element on full window is O(n) but n can be
        // 5-15M for 24h of BTC. Profile showed compute_threshold dominating
        // 83% of total backtest CPU at the old "use everything" path. 50k
        // evenly-spaced samples give a percentile estimate within 0.5% of
        // the full computation for slow-moving distributions like trade size.
        constexpr std::size_t kSampleCap = 50'000;
        const std::size_t sample_n = std::min(n, kSampleCap);
        const std::size_t step = std::max<std::size_t>(1, n / sample_n);
        scratch_.resize(sample_n);
        for (std::size_t i = 0; i < sample_n; ++i) {
            const std::size_t src = (pctile_head_ + i * step) & pctile_mask_;
            scratch_[i] = pctile_ring_[src].qty.v;
        }
        const std::size_t idx =
            std::min(sample_n - 1, static_cast<std::size_t>(sample_n * pctile_));
        std::nth_element(scratch_.begin(), scratch_.begin() + idx, scratch_.end());
        return scratch_[idx];
    }

    struct PctEntry { TsNs ts; Lots qty; };
    struct SigEntry { TsNs ts; Lots qty; std::int64_t signed_large; };

    // 24h × peak BTC trade rate (~150/sec) ≈ 13M entries upper bound; round
    // up to next power of two so head/tail index with cheap & mask. 16M entries
    // × 24 bytes = 384 MB. Practical BTC trade rates run 50-100/sec so this
    // is over-provisioned but avoids any reallocation in steady state.
    static constexpr std::size_t kPctileMaxEntries = 16 * 1024 * 1024;
    static constexpr std::size_t kSignalMaxEntries = 1  * 1024 * 1024;  // 30 min

    std::int64_t          pctile_window_ns_;
    std::int64_t          signal_window_ns_;
    double                pctile_;
    std::vector<PctEntry> pctile_ring_;
    std::vector<SigEntry> sig_ring_;
    std::size_t           pctile_cap_ = 0, pctile_mask_ = 0;
    std::size_t           sig_cap_    = 0, sig_mask_    = 0;
    std::size_t           pctile_head_ = 0, pctile_tail_ = 0;
    std::size_t           sig_head_    = 0, sig_tail_    = 0;
    std::vector<std::int64_t> scratch_;
    std::int64_t          total_volume_   = 0;
    std::int64_t          signed_large_   = 0;
    std::int64_t          last_threshold_ = std::numeric_limits<std::int64_t>::max();
    double                last_value_     = 0.0;
    bool                  warm_           = false;

    // 90th percentile of a 24h trade-size window is slow-moving — bumped
    // from 256 to 4096 after a 30-day basket profile showed nth_element
    // dominating at 78% of CPU even with the smaller stride. Threshold
    // lags by ≤4096 trades (~30s of BTC at peak); negligible classifier drift.
    static constexpr std::size_t kThresholdStride = 4096;
    std::size_t           trades_since_recompute_ = 0;
};

} // namespace gb::signal
