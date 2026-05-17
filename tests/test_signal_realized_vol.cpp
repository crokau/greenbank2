// tests/test_signal_realized_vol.cpp — Welford rolling-vol correctness.
#include <cmath>

#include "../core/book.hpp"
#include "../signal/realized_vol.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {
void set_mid(Book& b, std::int64_t mid) {
    b.clear();
    b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{mid - 1}, Lots{1}});
    b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{mid + 1}, Lots{1}});
}
} // namespace

void run_signal_realized_vol() {
    {
        // Cold: zero vol, not warm.
        signal::RealizedVol rv;
        Book b;
        rv.update(TsNs{0}, b);
        GB_REQUIRE(!rv.warm());
        GB_REQUIRE_EQ(rv.vol_bps_daily(), 0.0);
    }
    {
        // Constant mid → zero variance → tiny vol (numerical floor).
        signal::RealizedVol rv;
        Book b;
        for (int i = 0; i < 100; ++i) {
            set_mid(b, 1'000);
            rv.update(TsNs{i * 60LL * 1'000'000'000LL}, b);
        }
        GB_REQUIRE(rv.warm());
        GB_REQUIRE(rv.vol_bps_daily() < 1e-6);
    }
    {
        // Two-step jump: 1000 → 1001 each minute → vol > 0.
        signal::RealizedVol rv;
        Book b;
        for (int i = 0; i < 50; ++i) {
            const std::int64_t mid = 1'000 + (i % 2);    // alternates
            set_mid(b, mid);
            rv.update(TsNs{i * 60LL * 1'000'000'000LL}, b);
        }
        GB_REQUIRE(rv.warm());
        GB_REQUIRE(rv.vol_bps_daily() > 0.0);
    }
    {
        // Minimum samples: explicit 5 → warms in 5 closed minutes (need 6 cross-overs).
        signal::RealizedVol rv(5);
        Book b;
        for (int i = 0; i < 6; ++i) {
            set_mid(b, 1'000 + i);
            rv.update(TsNs{i * 60LL * 1'000'000'000LL}, b);
        }
        GB_REQUIRE(rv.warm());
        GB_REQUIRE(rv.count() >= 5);
    }
    {
        // Hand-built variance sanity. Two returns of +/-r → σ ≈ |r|.
        signal::RealizedVol rv(2);
        Book b;
        // mid = 100 at t=0, 101 at t=60s, 100 at t=120s
        set_mid(b, 100); rv.update(TsNs{0}, b);
        set_mid(b, 101); rv.update(TsNs{60'000'000'000LL}, b);
        set_mid(b, 100); rv.update(TsNs{120'000'000'000LL}, b);
        const double v = rv.vol_bps_daily();
        // returns = +ln(1.01) ≈ +0.00995, −ln(1.01) ≈ −0.00995
        // sample std = 0.00995 * sqrt(2) ≈ 0.01407, daily-scaled × sqrt(1440) × 1e4
        const double expected = 0.00995 * std::sqrt(2.0) * std::sqrt(1440.0) * 1e4;
        GB_REQUIRE(std::fabs(v - expected) / expected < 0.05);
    }
}
