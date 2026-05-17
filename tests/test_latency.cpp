// tests/test_latency.cpp — distribution sampling, determinism by seed.
#include <cmath>
#include <vector>

#include "../core/latency.hpp"
#include "test_harness.hpp"

using namespace gb;

void run_latency() {
    {
        auto d = LatencyDist::constant(1'000);
        std::mt19937_64 rng(1);
        for (int i = 0; i < 100; ++i) {
            GB_REQUIRE_EQ(d.sample(rng), 1'000);
        }
    }
    {
        auto d = LatencyDist::lognormal(std::log(1'000'000.0), 0.3);
        std::mt19937_64 a(42), b(42);
        std::vector<std::int64_t> ra, rb;
        for (int i = 0; i < 256; ++i) {
            ra.push_back(d.sample(a));
            rb.push_back(d.sample(b));
        }
        for (std::size_t i = 0; i < ra.size(); ++i) {
            GB_REQUIRE_EQ(ra[i], rb[i]);   // determinism
            GB_REQUIRE(ra[i] > 0);          // lognormal is positive
        }
        // Sanity bound: well below 1 second after exp(log(1e6) + a few sigma).
        for (auto v : ra) GB_REQUIRE(v < 100'000'000);
    }
    {
        // Different seeds → different sequences.
        auto d = LatencyDist::lognormal(std::log(1e6), 0.5);
        std::mt19937_64 a(1), b(2);
        bool any_diff = false;
        for (int i = 0; i < 16; ++i) {
            if (d.sample(a) != d.sample(b)) { any_diff = true; break; }
        }
        GB_REQUIRE(any_diff);
    }
    {
        // Zero defaults.
        auto m = LatencyModel::zero();
        std::mt19937_64 rng(0);
        GB_REQUIRE_EQ(m.md.sample(rng),    0);
        GB_REQUIRE_EQ(m.place.sample(rng), 0);
    }
}
