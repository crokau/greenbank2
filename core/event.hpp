// greenbank2/core/event.hpp — every event a strategy might want to see.
//
// The Event variant is the union of every market-data + lifecycle primitive
// the system handles. A strategy pattern-matches on the variants it cares
// about and ignores the rest (visiting on the variant with `if constexpr` is
// the standard pattern — see strategies/kyle_basket.hpp).
//
// **State-from-events contract:** persisting every event of every type below
// is sufficient to replay the venue's full observable state at any past
// moment. The book is recovered by folding BookDiff + BookSnapshot through
// core/book.hpp::apply. Derivative state (OI, funding, mark) is recovered by
// taking the most recent of each per market.
#pragma once

#include <cstdint>
#include <variant>
#include <vector>

#include "types.hpp"

namespace gb {

struct Level { Ticks price; Lots qty; };

// Public-tape primitives. Every venue produces these for every subscribed market.
//
// **Two-clock invariant — live ↔ sim parity contract.**
// Every market-data event carries BOTH timestamps so that a Tardis-fed sim
// and a live HL run are bit-equivalent in shape:
//   - `recv_ts`     — when our gateway received the event. The strategy and
//                     matcher order events by this clock.
//   - `exchange_ts` — when the venue stamped the event. Adverse-selection
//                     and latency-jitter analysis MUST use this clock.
// The Recorder (live path) and gb_ingest (Tardis path) both write distinct
// values into canon::TradeRec / canon::BookRec, and SimVenue re-emits both
// on load. Local synthesis (matcher self-uncross) sets the two equal.
struct Trade {
    TsNs           recv_ts;        // strategy/matcher clock
    TsNs           exchange_ts;    // venue stamp
    MarketId       mkt;
    Ticks          price;
    Lots           qty;
    Side           aggressor;     // Bid = aggressor sold (hit bid); Ask = lifted ask
    std::uint64_t  id;             // venue-assigned; 0 if unknown
};

struct BookDiff {
    TsNs     recv_ts;
    TsNs     exchange_ts;
    MarketId mkt;
    Side     side;
    Ticks    price;
    Lots     qty;           // 0 = delete level
    // True iff this row was sourced from an is_snapshot=1 record (Tardis
    // re-snapshot of full book). Used by SimVenue to detect snapshot
    // boundaries and emit a clearing BookSnapshot before the batch so
    // stale levels from the prior book state don't persist. Default false
    // for hand-constructed BookDiffs and live recorder output (only
    // ingest/MdCursor sets it).
    bool     is_snapshot = false;
};

// Full L2 state at a point in time. Venues emit on (re)connect / on demand
// so a sim run starting mid-stream can prime the book without N diff events.
struct BookSnapshot {
    TsNs               ts;
    MarketId           mkt;
    std::vector<Level> bids;     // ascending price
    std::vector<Level> asks;     // ascending price
};

// Derivative-market metadata.
struct OpenInterest {
    TsNs     ts;
    MarketId mkt;
    double   contracts;       // unitless; convert to USD via mark price
};

struct Funding {
    TsNs     ts;
    MarketId mkt;
    double   rate;             // current funding rate
    double   predicted;        // forward estimate; 0 if not provided
    TsNs     next_funding;     // ts of next settlement
};

struct MarkPrice {
    TsNs     ts;
    MarketId mkt;
    Ticks    price;
};

struct Liquidation {
    TsNs     ts;
    MarketId mkt;
    Side     side;             // side of the forced exit (not the original position)
    Ticks    price;
    Lots     qty;
};

// Order lifecycle (these are emitted by the venue back to the strategy
// in response to a previously-submitted Action).
struct Fill {
    TsNs           ts;
    MarketId       mkt;
    OrderId        oid;
    std::uint32_t  client_id;       // mirrors OrderIntent.client_id
    Ticks          price;
    Lots           qty;
    Side           side;             // side of the order that filled
    bool           maker;
    double         fee_usd;
};

struct Ack {
    TsNs           ts;
    MarketId       mkt;
    OrderId        oid;
    std::uint32_t  client_id;
    AckState       state;
    std::uint16_t  reason;           // venue-specific code; 0 = none
};

// Wall-clock heartbeat. Venue-paced (1s typical). Lets strategies do
// time-based logic without ever reading the clock themselves — the venue
// is the single source of "what time is it now".
struct Tick { TsNs ts; };

using Event = std::variant<
    Trade, BookDiff, BookSnapshot,
    OpenInterest, Funding, MarkPrice, Liquidation,
    Fill, Ack, Tick
>;

// ---- free helpers ----

// Strategy/matcher clock — recv_ts for Trade/BookDiff (two-clock events),
// `ts` for single-clock events.
inline TsNs event_ts(const Event& e) noexcept {
    return std::visit([](const auto& x) noexcept -> TsNs {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Trade> || std::is_same_v<T, BookDiff>)
            return x.recv_ts;
        else
            return x.ts;
    }, e);
}

// Venue-stamp clock — exchange_ts for two-clock events, `ts` otherwise.
// Use this for adverse-selection / latency-jitter analysis.
inline TsNs event_exchange_ts(const Event& e) noexcept {
    return std::visit([](const auto& x) noexcept -> TsNs {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Trade> || std::is_same_v<T, BookDiff>)
            return x.exchange_ts;
        else
            return x.ts;
    }, e);
}

inline MarketId event_market(const Event& e) noexcept {
    return std::visit([](const auto& x) noexcept -> MarketId {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Tick>) return MarketId{0};
        else                                   return x.mkt;
    }, e);
}

// Order-stable kind tag for HeapMerge tie-breaking and audit-log readability.
enum class EventKind : std::uint8_t {
    BookSnapshot = 0, BookDiff = 1, Trade = 2, MarkPrice = 3,
    OpenInterest = 4, Funding = 5, Liquidation = 6,
    Ack = 7, Fill = 8, Tick = 9,
};

inline EventKind event_kind(const Event& e) noexcept {
    return std::visit([](const auto& x) noexcept -> EventKind {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Trade>)        return EventKind::Trade;
        else if constexpr (std::is_same_v<T, BookDiff>)     return EventKind::BookDiff;
        else if constexpr (std::is_same_v<T, BookSnapshot>) return EventKind::BookSnapshot;
        else if constexpr (std::is_same_v<T, OpenInterest>) return EventKind::OpenInterest;
        else if constexpr (std::is_same_v<T, Funding>)      return EventKind::Funding;
        else if constexpr (std::is_same_v<T, MarkPrice>)    return EventKind::MarkPrice;
        else if constexpr (std::is_same_v<T, Liquidation>)  return EventKind::Liquidation;
        else if constexpr (std::is_same_v<T, Fill>)         return EventKind::Fill;
        else if constexpr (std::is_same_v<T, Ack>)          return EventKind::Ack;
        else                                                  return EventKind::Tick;
    }, e);
}

} // namespace gb
