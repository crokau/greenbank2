// greenbank2/signal/realized_vol.hpp — 24h rolling Welford realized vol on
// 1-min log returns of the mid. Port of v1 core/include/greenbank/signal/
// realized_vol.hpp, expressed against v2 types.
//
// API:
//   update(TsNs, const Book&)   -- feed an event; only mid-bearing books count
//   vol_bps_daily()             -- σ × sqrt(1440) × 1e4  (daily-vol equivalent)
//   warm()                      -- count_ >= min_samples_
//   count()                     -- closed-return count in the window
//
// O(1) per update. No allocation in steady state.
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "../core/book.hpp"
#include "../core/types.hpp"

namespace gb::signal {

class RealizedVol {
public:
    static constexpr std::size_t  kWindowMin = 1440;          // 24h of 1-min bars
    static constexpr std::int64_t kMinNs     = 60LL * 1'000'000'000LL;

    // Default min_samples = 15: enough Welford observations for a noisy-but-
    // usable σ, far less than the 24h history that vol_bps_daily scales to.
    RealizedVol() noexcept : min_samples_(15) {}
    explicit RealizedVol(std::size_t min_samples) noexcept
        : min_samples_(min_samples) {}

    void update(TsNs rt, const Book& bk) noexcept {
        auto mid_opt = bk.mid_ticks();
        if (!mid_opt) return;
        const double mid = static_cast<double>(mid_opt->v);
        if (mid <= 0.0) return;

        const std::int64_t minute = rt.v / kMinNs;
        if (!have_minute_) {
            cur_minute_  = minute;
            cur_close_   = mid;
            have_minute_ = true;
            return;
        }

        if (minute == cur_minute_) {
            cur_close_ = mid;
            return;
        }

        // Close every elapsed minute. A no-update minute yields zero return
        // (matches Python ret.fillna(0)).
        for (std::int64_t m = cur_minute_ + 1; m <= minute; ++m) {
            const double new_close = (m == minute) ? mid : cur_close_;
            const double r = (cur_close_ > 0.0)
                ? std::log(new_close / cur_close_) : 0.0;
            push_return(r);
            cur_close_ = new_close;
        }
        cur_minute_ = minute;
    }

    double vol_bps_daily() const noexcept {
        if (count_ < 2) return 0.0;
        const double var = m2_ / static_cast<double>(count_ - 1);
        if (var <= 0.0) return 0.0;
        return std::sqrt(var) * std::sqrt(static_cast<double>(kWindowMin)) * 1e4;
    }

    bool        warm()  const noexcept { return count_ >= min_samples_; }
    std::size_t count() const noexcept { return count_; }

private:
    void welford_add(double x) noexcept {
        ++count_;
        const double d  = x - mean_;
        mean_ += d / static_cast<double>(count_);
        const double d2 = x - mean_;
        m2_   += d * d2;
    }
    void welford_remove(double x) noexcept {
        if (count_ <= 1) { count_ = 0; mean_ = 0.0; m2_ = 0.0; return; }
        const double old_mean = mean_;
        const double n_old    = static_cast<double>(count_);
        const double n_new    = n_old - 1.0;
        mean_ = (n_old * old_mean - x) / n_new;
        m2_  -= (x - old_mean) * (x - mean_);
        if (m2_ < 0.0) m2_ = 0.0;
        --count_;
    }
    void push_return(double r) noexcept {
        if (n_ring_ == kWindowMin) {
            const double evicted = ring_[ring_head_];
            welford_remove(evicted);
        }
        ring_[ring_head_] = r;
        ring_head_ = (ring_head_ + 1) % kWindowMin;
        if (n_ring_ < kWindowMin) ++n_ring_;
        welford_add(r);
    }

    std::array<double, kWindowMin> ring_{};
    std::size_t   ring_head_   = 0;
    std::size_t   n_ring_      = 0;
    std::size_t   count_       = 0;
    double        mean_        = 0.0;
    double        m2_          = 0.0;
    std::int64_t  cur_minute_  = 0;
    double        cur_close_   = 0.0;
    bool          have_minute_ = false;
    std::size_t   min_samples_ = 15;
};

} // namespace gb::signal
