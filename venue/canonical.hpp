// greenbank2/venue/canonical.hpp — v2's redeclaration of the .gbn POD layout.
//
// Intentionally byte-identical to v1's core/include/greenbank/event/canonical.hpp
// so existing recordings replay correctly. We re-declare in v2 (rather than
// #include v1) per the project rule: v2 must not depend on v1 headers.
#pragma once

#include <cstdint>

namespace gb::venue::canon {

inline constexpr std::uint32_t MAGIC          = 0x314E4247; // "GBN1"
inline constexpr std::uint32_t VERSION        = 1;
inline constexpr std::uint32_t SCHEMA_TRADE     = 1;
inline constexpr std::uint32_t SCHEMA_BOOK      = 2;
inline constexpr std::uint32_t SCHEMA_META      = 3;   // v2-introduced; oi/funding/mark/liq
inline constexpr std::uint32_t SCHEMA_LIFECYCLE = 4;   // v2-introduced; Ack + Fill (per-market)

#pragma pack(push, 1)
struct GBNHeader {
    std::uint32_t magic;            //   4
    std::uint32_t version;          //   8
    std::uint32_t schema_id;        //  12
    std::uint32_t record_size;      //  16
    std::uint64_t record_count;     //  24
    std::int64_t  tick_size_num;    //  32
    std::int64_t  tick_size_den;    //  40
    std::int64_t  lot_size_num;     //  48
    std::int64_t  lot_size_den;     //  56
    std::uint8_t  market_name[32];  //  88
    std::uint8_t  reserved[40];     // 128
};
static_assert(sizeof(GBNHeader) == 128, "GBNHeader must be 128 bytes");

struct TradeRec {
    std::int64_t  exchange_ts_ns;
    std::int64_t  recv_ts_ns;
    std::int64_t  price_ticks;
    std::int64_t  qty_lots;
    std::uint64_t id;
    std::uint8_t  aggressor;        // 0=bid (sell taker), 1=ask (buy taker)
    std::uint8_t  pad[7];
};
static_assert(sizeof(TradeRec) == 48, "TradeRec must be 48 bytes");

struct BookRec {
    std::int64_t exchange_ts_ns;
    std::int64_t recv_ts_ns;
    std::int64_t price_ticks;
    std::int64_t qty_lots;          // 0 = delete level
    std::uint8_t side;              // 0=bid, 1=ask
    std::uint8_t is_snapshot;
    std::uint8_t pad[6];
};
static_assert(sizeof(BookRec) == 40, "BookRec must be 40 bytes");

// v2-only meta channel: OI / funding / mark / liquidations multiplexed.
struct MetaRec {
    std::int64_t exchange_ts_ns;    //  8
    std::int64_t recv_ts_ns;        // 16
    std::uint8_t kind;              // 17   1=OI, 2=Funding, 3=MarkPrice, 4=Liquidation
    std::uint8_t side;              // 18   only for Liquidation
    std::uint8_t pad[6];            // 24
    double       a;                 // 32   OI: contracts; Funding: rate; Mark: ignored; Liq: price
    double       b;                 // 40   Funding: predicted; Liq: qty; else 0
    std::int64_t next_ts_ns;        // 48   Funding only
    std::int64_t price_ticks;       // 56   MarkPrice / Liquidation
    std::uint8_t reserved[8];       // 64
};
static_assert(sizeof(MetaRec) == 64, "MetaRec must be 64 bytes");

// v2 lifecycle channel: Ack + Fill, per-market. Recording these is what
// makes a live session re-playable byte-for-byte through SimVenue::Replay
// — the matcher is bypassed and recorded fills are emitted as-is.
struct LifecycleRec {
    std::int64_t  exchange_ts_ns;   //   8
    std::int64_t  recv_ts_ns;       //  16
    std::uint64_t order_id;         //  24
    std::uint32_t client_id;        //  28
    std::int64_t  price_ticks;      //  36   Ack: 0; Fill: fill price
    std::int64_t  qty_lots;         //  44   Ack: 0; Fill: fill qty
    double        fee_usd;          //  52   Ack: 0; Fill: fee
    std::uint8_t  kind;             //  53   LifecycleKind
    std::uint8_t  side;             //  54   Fill: 0=bid,1=ask
    std::uint8_t  maker;            //  55   Fill: 0/1
    std::uint8_t  state;            //  56   Ack: AckState enum
    std::uint16_t reason;           //  58   Ack: reason code
    std::uint8_t  pad[6];           //  64
};
static_assert(sizeof(LifecycleRec) == 64, "LifecycleRec must be 64 bytes");
#pragma pack(pop)

enum class MetaKind : std::uint8_t {
    OpenInterest = 1, Funding = 2, MarkPrice = 3, Liquidation = 4,
};

enum class LifecycleKind : std::uint8_t {
    Ack = 1, Fill = 2,
};

} // namespace gb::venue::canon
