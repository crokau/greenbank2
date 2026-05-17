// greenbank2/venue/wire.hpp — pure encode/decode of the gateway wire protocol.
//
// The Python sidecar (gateway/gateway.py) and the C++ live venues talk over
// AF_UNIX SOCK_STREAM sockets. Each record is a 1-byte tag followed by a
// fixed-size POD payload. POD layouts here MUST bit-match
// gateway/gateway.py's struct.Struct fmt strings; the static_asserts below
// fail the build if they drift.
//
// This header is pure: no I/O, no allocation, all helpers `noexcept`. socket
// plumbing lives in socket_io.hpp; venues sit on top.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <variant>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"

namespace gb::venue::wire {

inline constexpr std::uint8_t TAG_TRADE        = 0x01;
inline constexpr std::uint8_t TAG_BOOK         = 0x02;
inline constexpr std::uint8_t TAG_ORDER_INTENT = 0x10;
inline constexpr std::uint8_t TAG_ORDER_ACK    = 0x11;
inline constexpr std::uint8_t TAG_FILL         = 0x12;
inline constexpr std::uint8_t TAG_HEARTBEAT    = 0x20;
inline constexpr std::uint8_t TAG_META         = 0x30;   // v2-only; OI/funding/mark

// ---------------------------------------------------------------------------
// POD layouts. #pragma pack(1) where the gateway uses tight packing; natural
// alignment with explicit pads for Fill (the gateway models the C++ struct
// without #pragma pack on match::Fill). See gateway.py top-of-file comment.
// ---------------------------------------------------------------------------

#pragma pack(push, 1)

// TradeRec — gateway TRADE_FMT "<qqqqQB7s" = 48 bytes.
struct TradeRec {
    std::int64_t  exchange_ts_ns;   //  8
    std::int64_t  recv_ts_ns;       // 16
    std::int64_t  price_ticks;      // 24
    std::int64_t  qty_lots;         // 32
    std::uint64_t id;               // 40
    std::uint8_t  aggressor;        // 41    0=bid (sell-taker), 1=ask (buy-taker)
    std::uint8_t  pad[7];           // 48
};
static_assert(sizeof(TradeRec) == 48, "TradeRec must be 48 bytes (gateway TRADE_FMT)");

// BookRec — gateway BOOK_FMT "<qqqqBB6s" = 40 bytes.
struct BookRec {
    std::int64_t exchange_ts_ns;    //  8
    std::int64_t recv_ts_ns;        // 16
    std::int64_t price_ticks;       // 24
    std::int64_t qty_lots;          // 32    0 = delete level
    std::uint8_t side;              // 33    0=bid, 1=ask
    std::uint8_t is_snapshot;       // 34
    std::uint8_t pad[6];            // 40
};
static_assert(sizeof(BookRec) == 40, "BookRec must be 40 bytes (gateway BOOK_FMT)");

// OrderIntent — gateway INTENT_FMT "<QIBBBqqQq8s" = 55 bytes.
//   intent_id, market, kind, side, _pad0, price, qty, cancel_target,
//   decision_ts, _pad1[8]
struct OrderIntentRec {
    std::uint64_t intent_id;        //  8
    std::uint32_t market;           // 12
    std::uint8_t  kind;             // 13   0=place_limit, 1=place_market, 2=cancel
    std::uint8_t  side;             // 14   0=bid, 1=ask
    std::uint8_t  pad0;             // 15
    std::int64_t  price_ticks;      // 23
    std::int64_t  qty_lots;         // 31
    std::uint64_t cancel_target;    // 39
    std::int64_t  decision_ts_ns;   // 47
    std::uint8_t  pad1[8];          // 55
};
static_assert(sizeof(OrderIntentRec) == 55,
              "OrderIntentRec must be 55 bytes (gateway INTENT_FMT)");

// OrderAck — gateway ACK_FMT "<QQBBH4sqq" = 40 bytes.
//   intent_id, exchange_order_id, state, rejected, reason_code, _pad0[4],
//   recv_ts, exchange_ts
struct OrderAckRec {
    std::uint64_t intent_id;            //  8
    std::uint64_t exchange_order_id;    // 16
    std::uint8_t  state;                // 17
    std::uint8_t  rejected;             // 18
    std::uint16_t reason_code;          // 20
    std::uint8_t  pad0[4];              // 24
    std::int64_t  recv_ts_ns;           // 32
    std::int64_t  exchange_ts_ns;       // 40
};
static_assert(sizeof(OrderAckRec) == 40,
              "OrderAckRec must be 40 bytes (gateway ACK_FMT)");

#pragma pack(pop)

// FillRec — gateway FILL_FMT "<qQIB3xqqB7xd" = 56 bytes.
//   ts(8) order_id(8) market(4) side(1) _pad0[3] price(8) qty(8)
//   was_maker(1) _pad1[7] fee_usd(8)
// Natural alignment; explicit pads model the C++ struct without #pragma pack.
struct FillRec {
    std::int64_t  ts_ns;
    std::uint64_t order_id;
    std::uint32_t market;
    std::uint8_t  side;
    std::uint8_t  pad0[3];
    std::int64_t  price_ticks;
    std::int64_t  qty_lots;
    std::uint8_t  was_maker;
    std::uint8_t  pad1[7];
    double        fee_usd;
};
static_assert(sizeof(FillRec) == 56, "FillRec must be 56 bytes (gateway FILL_FMT)");

// HeartbeatRec — 8 bytes, just an int64 ts.
struct HeartbeatRec { std::int64_t ts_ns; };
static_assert(sizeof(HeartbeatRec) == 8, "HeartbeatRec must be 8 bytes");

#pragma pack(push, 1)
// MetaRec — v2 only; mirrors gb::venue::canon::MetaRec one-for-one.
struct MetaRec {
    std::int64_t exchange_ts_ns;    //  8
    std::int64_t recv_ts_ns;        // 16
    std::uint8_t kind;              // 17   1=OI, 2=Funding, 3=MarkPrice, 4=Liquidation
    std::uint8_t side;              // 18   only for Liquidation
    std::uint8_t pad[6];            // 24
    double       a;                 // 32
    double       b;                 // 40
    std::int64_t next_ts_ns;        // 48
    std::int64_t price_ticks;       // 56
    std::uint8_t reserved[8];       // 64
};
static_assert(sizeof(MetaRec) == 64, "MetaRec must be 64 bytes");
#pragma pack(pop)

// ---------------------------------------------------------------------------
// Per-tag payload size table — used by the framed-reader so it knows how
// many bytes follow the tag byte.
// ---------------------------------------------------------------------------
inline constexpr std::size_t payload_size(std::uint8_t tag) noexcept {
    switch (tag) {
        case TAG_TRADE:        return sizeof(TradeRec);
        case TAG_BOOK:         return sizeof(BookRec);
        case TAG_ORDER_INTENT: return sizeof(OrderIntentRec);
        case TAG_ORDER_ACK:    return sizeof(OrderAckRec);
        case TAG_FILL:         return sizeof(FillRec);
        case TAG_HEARTBEAT:    return sizeof(HeartbeatRec);
        case TAG_META:         return sizeof(MetaRec);
        default:               return 0;
    }
}

// ---------------------------------------------------------------------------
// decode — turn a (tag, payload) into an Event. Returns nullopt for the
// tags that don't map to a strategy-visible Event (heartbeat, OrderIntent,
// or unknown). The caller supplies the MarketId since the gateway doesn't
// embed it on TRADE/BOOK records.
// ---------------------------------------------------------------------------
inline std::optional<Event> decode(std::uint8_t                tag,
                                    std::span<const std::byte> payload,
                                    MarketId                   mkt) noexcept {
    switch (tag) {
        case TAG_TRADE: {
            if (payload.size() < sizeof(TradeRec)) return std::nullopt;
            TradeRec r{};
            std::memcpy(&r, payload.data(), sizeof(r));
            Trade t;
            t.recv_ts     = TsNs{r.recv_ts_ns};
            t.exchange_ts = TsNs{r.exchange_ts_ns};
            t.mkt         = mkt;
            t.price       = Ticks{r.price_ticks};
            t.qty         = Lots{r.qty_lots};
            t.aggressor   = (r.aggressor == 0) ? Side::Bid : Side::Ask;
            t.id          = r.id;
            return Event{t};
        }
        case TAG_BOOK: {
            if (payload.size() < sizeof(BookRec)) return std::nullopt;
            BookRec r{};
            std::memcpy(&r, payload.data(), sizeof(r));
            BookDiff d;
            d.recv_ts     = TsNs{r.recv_ts_ns};
            d.exchange_ts = TsNs{r.exchange_ts_ns};
            d.mkt         = mkt;
            d.side        = (r.side == 0) ? Side::Bid : Side::Ask;
            d.price       = Ticks{r.price_ticks};
            d.qty         = Lots{r.qty_lots};
            return Event{d};
        }
        case TAG_ORDER_ACK: {
            if (payload.size() < sizeof(OrderAckRec)) return std::nullopt;
            OrderAckRec r{};
            std::memcpy(&r, payload.data(), sizeof(r));
            Ack a;
            a.ts        = TsNs{r.recv_ts_ns};
            a.mkt       = mkt;
            a.oid       = OrderId{r.exchange_order_id};
            a.client_id = static_cast<std::uint32_t>(r.intent_id);
            switch (r.state) {
                case 0: a.state = AckState::Pending; break;
                case 1: a.state = (r.rejected ? AckState::Reject
                                              : AckState::Resting); break;
                case 2: a.state = AckState::Filled;  break;
                case 3: a.state = AckState::Done;    break;
                case 4: a.state = AckState::Cancel;  break;
                default: a.state = AckState::Done; break;
            }
            if (r.rejected) a.state = AckState::Reject;
            a.reason = r.reason_code;
            return Event{a};
        }
        case TAG_FILL: {
            if (payload.size() < sizeof(FillRec)) return std::nullopt;
            FillRec r{};
            std::memcpy(&r, payload.data(), sizeof(r));
            Fill f;
            f.ts        = TsNs{r.ts_ns};
            f.mkt       = mkt;
            f.oid       = OrderId{r.order_id};
            // The gateway populates `order_id` with the intent_id on
            // dry-run/market fills, but live limit fills carry the venue's
            // own id. Either way, the strategy correlates by client_id which
            // it embedded in its own OrderIntent — we don't have it on the
            // FillRec, so fall back to the order id (matches v1's convention).
            f.client_id = static_cast<std::uint32_t>(r.order_id);
            f.price     = Ticks{r.price_ticks};
            f.qty       = Lots{r.qty_lots};
            f.side      = (r.side == 0) ? Side::Bid : Side::Ask;
            f.maker     = (r.was_maker != 0);
            f.fee_usd   = r.fee_usd;
            return Event{f};
        }
        case TAG_META: {
            if (payload.size() < sizeof(MetaRec)) return std::nullopt;
            MetaRec r{};
            std::memcpy(&r, payload.data(), sizeof(r));
            const TsNs ts{r.recv_ts_ns};
            switch (r.kind) {
                case 1: return Event{OpenInterest{ts, mkt, r.a}};
                case 2: return Event{Funding{ts, mkt, r.a, r.b, TsNs{r.next_ts_ns}}};
                case 3: return Event{MarkPrice{ts, mkt, Ticks{r.price_ticks}}};
                case 4: return Event{Liquidation{ts, mkt,
                                                  (r.side == 0) ? Side::Bid : Side::Ask,
                                                  Ticks{r.price_ticks},
                                                  Lots{static_cast<std::int64_t>(r.b)}}};
                default: return std::nullopt;
            }
        }
        default:
            return std::nullopt;
    }
}

// ---------------------------------------------------------------------------
// encode — serialise an Action into `out`. Returns the byte count written,
// or 0 on overflow / unsupported. `client_id` is passed in because v2's
// OrderIntent carries it but the wire format stores it in intent_id.
// ---------------------------------------------------------------------------
inline std::size_t encode(const Action&        a,
                           std::uint32_t        client_id,
                           std::span<std::byte> out) noexcept {
    return std::visit([&](const auto& x) -> std::size_t {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, OrderIntent>) {
            constexpr std::size_t need = 1 + sizeof(OrderIntentRec);
            if (out.size() < need) return 0;
            OrderIntentRec r{};
            r.intent_id      = client_id;
            r.market         = x.mkt.v;
            r.kind           = (x.type == OrderType::Market) ? 1 : 0;
            r.side           = (x.side == Side::Bid) ? 0 : 1;
            r.pad0           = 0;
            r.price_ticks    = x.price.v;
            r.qty_lots       = x.qty.v;
            r.cancel_target  = 0;
            r.decision_ts_ns = x.ts.v;
            out[0] = std::byte{TAG_ORDER_INTENT};
            std::memcpy(out.data() + 1, &r, sizeof(r));
            return need;
        } else if constexpr (std::is_same_v<T, Cancel>) {
            constexpr std::size_t need = 1 + sizeof(OrderIntentRec);
            if (out.size() < need) return 0;
            OrderIntentRec r{};
            r.intent_id      = client_id;
            r.market         = x.mkt.v;
            r.kind           = 2;   // cancel
            r.cancel_target  = x.oid.v;
            r.decision_ts_ns = x.ts.v;
            out[0] = std::byte{TAG_ORDER_INTENT};
            std::memcpy(out.data() + 1, &r, sizeof(r));
            return need;
        } else {
            return std::size_t{0};
        }
    }, a);
}

} // namespace gb::venue::wire
