// tests/test_types.cpp — strong-type arithmetic + comparisons.
#include "../core/types.hpp"
#include "test_harness.hpp"

using namespace gb;

void run_types() {
    {
        Ticks a{100}, b{50};
        GB_REQUIRE_EQ((a + b).v, 150);
        GB_REQUIRE_EQ((a - b).v, 50);
        GB_REQUIRE(a > b);
        GB_REQUIRE(b < a);
        GB_REQUIRE(a == Ticks{100});
        a += Ticks{10};
        GB_REQUIRE_EQ(a.v, 110);
        a -= Ticks{10};
        GB_REQUIRE_EQ(a.v, 100);
    }
    {
        Lots q{20};
        GB_REQUIRE_EQ((q + Lots{5}).v, 25);
        GB_REQUIRE(q != Lots{0});
    }
    {
        TsNs t1{1'000'000}, t2{500'000};
        GB_REQUIRE(t1 > t2);
        GB_REQUIRE_EQ((t1 - t2).v, 500'000);
    }
    {
        // Side helpers.
        GB_REQUIRE(opposite(Side::Bid) == Side::Ask);
        GB_REQUIRE(opposite(Side::Ask) == Side::Bid);
        GB_REQUIRE_EQ(sign_of(Direction::Long),  +1);
        GB_REQUIRE_EQ(sign_of(Direction::Short), -1);
        GB_REQUIRE_EQ(sign_of(Direction::Flat),   0);
    }
    {
        // Default-constructed strong types.
        Ticks t;       GB_REQUIRE_EQ(t.v, 0);
        Lots  l;       GB_REQUIRE_EQ(l.v, 0);
        TsNs  ts;      GB_REQUIRE_EQ(ts.v, 0);
        MarketId m;    GB_REQUIRE_EQ(m.v, 0u);
    }
}
