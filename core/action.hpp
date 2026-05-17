// greenbank2/core/action.hpp — what a Strategy emits.
//
// The Strategy never calls the Venue directly. It pushes Actions into an
// ActionEmitter (concept below), which POMS picks up and either drops
// (risk reject) or forwards to the Venue.
#pragma once

#include <cstdint>
#include <variant>

#include "types.hpp"

namespace gb {

struct OrderIntent {
    TsNs           ts;             // decision time
    MarketId       mkt;
    OrderType      type;
    Side           side;
    Lots           qty;
    Ticks          price;          // limit only; ignored for Market
    double         slip_cap_bps;   // HL market orders need a cap; sims ignore
    bool           reduce_only;
    std::uint32_t  client_id;      // strategy-chosen handle for tracking; opaque to venue
};

struct Cancel {
    TsNs     ts;
    MarketId mkt;
    OrderId  oid;       // venue-assigned; strategy got it from a prior Ack
};

using Action = std::variant<OrderIntent, Cancel>;

// Cheap ostream-friendly summary for the audit log + dashboard.
inline const char* type_name(OrderType t) noexcept {
    return t == OrderType::Market ? "market" : "limit";
}
inline const char* side_name(Side s) noexcept {
    return s == Side::Bid ? "bid" : "ask";
}

} // namespace gb
