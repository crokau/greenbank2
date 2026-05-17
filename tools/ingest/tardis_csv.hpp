// tools/ingest/tardis_csv.hpp — Tardis-format CSV parsers.
//
// Tardis CSV columns:
//   trades:  exchange,symbol,timestamp,local_timestamp,id,side,price,amount
//   L2:      exchange,symbol,timestamp,local_timestamp,is_snapshot,side,price,amount
//
// `timestamp` and `local_timestamp` are microseconds since UNIX epoch.
//   `timestamp`       → exchange_ts (when venue stamped the event)
//   `local_timestamp` → recv_ts     (when Tardis's collector received it)
// Both are preserved end-to-end so the two-clock invariant (see
// core/event.hpp Trade/BookDiff comment) holds for Tardis-fed sim runs.
//
// `side` for trades is the aggressor's order direction:
//   "buy"  → Side::Ask (buy taker lifted the ask)
//   "sell" → Side::Bid (sell taker hit the bid)
// `side` for L2 is the level's side ("bid" / "ask").
#pragma once

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string_view>
#include <system_error>

#include "../../core/types.hpp"

namespace gb::tools::ingest::tardis {

struct RawTrade {
    std::int64_t  ts_us;          // exchange-side timestamp
    std::int64_t  recv_ts_us;     // Tardis collector receipt timestamp
    std::uint64_t id;
    Side          aggressor;      // Ask = buy taker, Bid = sell taker
    double        price;
    double        amount;
};

struct RawBook {
    std::int64_t ts_us;
    std::int64_t recv_ts_us;
    bool         is_snapshot;
    Side         side;            // Bid or Ask level
    double       price;
    double       amount;
};

namespace detail {

inline std::string_view next_field(std::string_view& s) {
    auto pos = s.find(',');
    if (pos == std::string_view::npos) {
        auto out = s; s = {}; return out;
    }
    auto out = s.substr(0, pos);
    s.remove_prefix(pos + 1);
    return out;
}

template <class T>
T parse_int(std::string_view sv) {
    T x{};
    auto [p, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), x);
    (void)p;
    if (ec != std::errc{}) throw std::runtime_error("int parse failed");
    return x;
}

inline double parse_double(std::string_view sv) {
    // libc++ on macOS still lacks std::from_chars<double>; fall back to strtod
    // against a NUL-terminated buffer on the stack.
    char buf[64];
    if (sv.size() >= sizeof(buf)) throw std::runtime_error("double field too long");
    std::memcpy(buf, sv.data(), sv.size());
    buf[sv.size()] = '\0';
    char* end = nullptr;
    const double v = std::strtod(buf, &end);
    if (end == buf) throw std::runtime_error("double parse failed");
    return v;
}

inline Side parse_trade_aggressor(std::string_view sv) {
    if (sv == "buy")  return Side::Ask;   // buy aggressor lifted the ask
    if (sv == "sell") return Side::Bid;   // sell aggressor hit the bid
    throw std::runtime_error("unknown trade side");
}

inline Side parse_book_side(std::string_view sv) {
    if (sv == "bid") return Side::Bid;
    if (sv == "ask") return Side::Ask;
    throw std::runtime_error("unknown book side");
}

} // namespace detail

inline RawTrade parse_trade(std::string_view line) {
    auto rest = line;
    detail::next_field(rest); // exchange
    detail::next_field(rest); // symbol
    auto ts   = detail::next_field(rest);
    auto rts  = detail::next_field(rest);
    auto id   = detail::next_field(rest);
    auto side = detail::next_field(rest);
    auto px   = detail::next_field(rest);
    auto qty  = detail::next_field(rest);
    return RawTrade{
        detail::parse_int<std::int64_t>(ts),
        detail::parse_int<std::int64_t>(rts),
        detail::parse_int<std::uint64_t>(id),
        detail::parse_trade_aggressor(side),
        detail::parse_double(px),
        detail::parse_double(qty),
    };
}

inline RawBook parse_book(std::string_view line) {
    auto rest = line;
    detail::next_field(rest); // exchange
    detail::next_field(rest); // symbol
    auto ts   = detail::next_field(rest);
    auto rts  = detail::next_field(rest);
    auto snap = detail::next_field(rest);
    auto side = detail::next_field(rest);
    auto px   = detail::next_field(rest);
    auto qty  = detail::next_field(rest);
    return RawBook{
        detail::parse_int<std::int64_t>(ts),
        detail::parse_int<std::int64_t>(rts),
        snap == "true",
        detail::parse_book_side(side),
        detail::parse_double(px),
        detail::parse_double(qty),
    };
}

} // namespace gb::tools::ingest::tardis
