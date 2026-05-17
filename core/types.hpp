// greenbank2/core/types.hpp — strong-typed primitives used everywhere.
// Header-only. Zero dependencies beyond <cstdint> / <compare>.
#pragma once

#include <compare>
#include <cstdint>

namespace gb {

// Strong-typed integer wrapper. Cross-type arithmetic is a compile error.
#define GB_STRONG_INT(NAME, T)                                      \
    struct NAME {                                                   \
        T v{};                                                      \
        constexpr explicit NAME(T x = 0) noexcept : v{x} {}         \
        constexpr auto operator<=>(const NAME&) const = default;    \
        constexpr NAME operator+(NAME o) const noexcept { return NAME{v + o.v}; } \
        constexpr NAME operator-(NAME o) const noexcept { return NAME{v - o.v}; } \
        constexpr NAME& operator+=(NAME o) noexcept { v += o.v; return *this; } \
        constexpr NAME& operator-=(NAME o) noexcept { v -= o.v; return *this; } \
    }

GB_STRONG_INT(Ticks,    std::int64_t);    // price in integer ticks
GB_STRONG_INT(Lots,     std::int64_t);    // size in integer lots
GB_STRONG_INT(TsNs,     std::int64_t);    // timestamp, nanoseconds since epoch
GB_STRONG_INT(MarketId, std::uint32_t);   // 0..N-1 indexing into a fixed market table
GB_STRONG_INT(OrderId,  std::uint64_t);   // venue-assigned

#undef GB_STRONG_INT

enum class Side : std::uint8_t { Bid = 0, Ask = 1 };

constexpr Side opposite(Side s) noexcept {
    return s == Side::Bid ? Side::Ask : Side::Bid;
}

// Direction is what a strategy *means* by an entry, decoupled from the
// passive vs aggressive side. A long position is +1, short is -1.
enum class Direction : std::int8_t { Short = -1, Flat = 0, Long = +1 };

constexpr int sign_of(Direction d) noexcept { return static_cast<int>(d); }

enum class OrderType : std::uint8_t { Market = 0, Limit = 1 };
enum class AckState  : std::uint8_t {
    Pending  = 0,
    Resting  = 1,    // accepted as a working limit
    Filled   = 2,    // fully filled (terminal)
    Cancel   = 3,    // user-cancelled (terminal)
    Reject   = 4,    // venue/risk rejected (terminal)
    Done     = 5,    // generic terminal sentinel
};

inline constexpr TsNs US_TO_NS{1000};

} // namespace gb
