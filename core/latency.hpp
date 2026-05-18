// greenbank2/core/latency.hpp — simulated network/venue latency.
//
// LatencyModel parametrises the four delays that distinguish a sim from a
// live run on the same recorded event stream. SimVenue applies them to
// every Action / Event crossing its boundary; live venues set all of them
// to zero (the OS + venue impose real latency, no need to model it).
//
// Distributions: constant or lognormal. Lognormal in micros (μ in ln(ns),
// σ unitless) matches what you see on real exchange RTTs.
#pragma once

#include <cmath>
#include <cstdint>
#include <random>

namespace gb {

struct LatencyDist {
    enum class Kind : std::uint8_t { Constant, Lognormal };
    Kind         kind        = Kind::Constant;
    std::int64_t constant_ns = 0;
    double       mu_ns       = 0.0;    // lognormal: ln(median in ns)
    double       sigma       = 0.0;

    static constexpr LatencyDist zero() noexcept { return {}; }

    static constexpr LatencyDist constant(std::int64_t ns) noexcept {
        return {Kind::Constant, ns, 0.0, 0.0};
    }

    static LatencyDist lognormal(double mu_ns, double sigma) noexcept {
        return {Kind::Lognormal, 0, mu_ns, sigma};
    }

    // True iff every sample is guaranteed to return 0. Lets the dispatcher
    // bypass the latency heap and dispatch events directly.
    constexpr bool is_zero() const noexcept {
        return kind == Kind::Constant && constant_ns == 0;
    }

    std::int64_t sample(std::mt19937_64& rng) const noexcept {
        if (kind == Kind::Constant) return constant_ns;
        std::lognormal_distribution<double> d{mu_ns, sigma};
        return static_cast<std::int64_t>(d(rng));
    }
};

struct LatencyModel {
    LatencyDist md;       // venue → strategy: how stale is the strategy's view
    LatencyDist place;    // strategy → venue: order-arrival delay
    LatencyDist cancel;   // strategy → venue: cancel-arrival delay
    LatencyDist fill;     // venue → strategy: fill-notification delay

    static constexpr LatencyModel zero() noexcept { return {}; }

    // Reasonable "modest crypto co-located" defaults: 5ms each, lognormal.
    static LatencyModel default_sim() noexcept {
        LatencyModel m;
        m.md     = LatencyDist::lognormal(std::log(5'000'000.0), 0.5);
        m.place  = LatencyDist::lognormal(std::log(5'000'000.0), 0.5);
        m.cancel = LatencyDist::lognormal(std::log(5'000'000.0), 0.5);
        m.fill   = LatencyDist::lognormal(std::log(5'000'000.0), 0.5);
        return m;
    }
};

} // namespace gb
