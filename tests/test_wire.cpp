// tests/test_wire.cpp — encode/decode round-trip + bit-exact byte layout.
//
// The wire protocol is the trust boundary with the Python gateway. Any drift
// in size or field offset silently breaks live trading, so we assert exact
// sizes (already done at compile time in wire.hpp) AND exact bytes for a
// hand-built record of each tag.

#include <cstring>
#include <span>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../venue/wire.hpp"
#include "test_harness.hpp"

using namespace gb;
namespace w = gb::venue::wire;

namespace {

// Round-trip an OrderIntent through encode -> decode-as-OrderAck is invalid;
// OrderIntent is venue-bound only. We instead check the encoded bytes match
// a hand-built record.
void check_intent_encoding() {
    OrderIntent oi;
    oi.ts          = TsNs{1'234'567};
    oi.mkt         = MarketId{3};
    oi.type        = OrderType::Limit;
    oi.side        = Side::Ask;
    oi.qty         = Lots{42};
    oi.price       = Ticks{99'999};
    oi.client_id   = 7;

    std::byte buf[1 + sizeof(w::OrderIntentRec)]{};
    const std::size_t n =
        w::encode(Action{oi}, oi.client_id,
                    std::span<std::byte>(buf, sizeof(buf)));
    GB_REQUIRE_EQ(n, std::size_t(1 + sizeof(w::OrderIntentRec)));
    GB_REQUIRE_EQ(static_cast<unsigned>(buf[0]), unsigned(w::TAG_ORDER_INTENT));

    w::OrderIntentRec r{};
    std::memcpy(&r, buf + 1, sizeof(r));
    GB_REQUIRE_EQ(r.intent_id,      std::uint64_t(7));
    GB_REQUIRE_EQ(r.market,         std::uint32_t(3));
    GB_REQUIRE_EQ(unsigned(r.kind),  0u);   // place_limit
    GB_REQUIRE_EQ(unsigned(r.side),  1u);   // ask
    GB_REQUIRE_EQ(r.price_ticks,    std::int64_t(99'999));
    GB_REQUIRE_EQ(r.qty_lots,       std::int64_t(42));
    GB_REQUIRE_EQ(r.decision_ts_ns, std::int64_t(1'234'567));
    GB_REQUIRE_EQ(r.cancel_target,  std::uint64_t(0));
}

void check_market_intent_encoding() {
    OrderIntent oi;
    oi.ts        = TsNs{99};
    oi.mkt       = MarketId{1};
    oi.type      = OrderType::Market;
    oi.side      = Side::Bid;
    oi.qty       = Lots{10};
    oi.client_id = 22;

    std::byte buf[1 + sizeof(w::OrderIntentRec)]{};
    const std::size_t n =
        w::encode(Action{oi}, oi.client_id,
                    std::span<std::byte>(buf, sizeof(buf)));
    GB_REQUIRE_EQ(n, std::size_t(1 + sizeof(w::OrderIntentRec)));
    w::OrderIntentRec r{};
    std::memcpy(&r, buf + 1, sizeof(r));
    GB_REQUIRE_EQ(unsigned(r.kind), 1u);     // place_market
    GB_REQUIRE_EQ(unsigned(r.side), 0u);     // bid
    GB_REQUIRE_EQ(r.qty_lots, std::int64_t(10));
}

void check_cancel_encoding() {
    Cancel c;
    c.ts  = TsNs{77};
    c.mkt = MarketId{2};
    c.oid = OrderId{555};

    std::byte buf[1 + sizeof(w::OrderIntentRec)]{};
    const std::size_t n =
        w::encode(Action{c}, /*client_id*/ 88,
                    std::span<std::byte>(buf, sizeof(buf)));
    GB_REQUIRE_EQ(n, std::size_t(1 + sizeof(w::OrderIntentRec)));
    w::OrderIntentRec r{};
    std::memcpy(&r, buf + 1, sizeof(r));
    GB_REQUIRE_EQ(unsigned(r.kind), 2u);       // cancel
    GB_REQUIRE_EQ(r.cancel_target, std::uint64_t(555));
    GB_REQUIRE_EQ(r.intent_id,      std::uint64_t(88));
}

void check_trade_decode() {
    // Both clocks distinct on the wire → both clocks distinct in the Event.
    // This is the load-bearing assertion behind the live↔sim parity contract.
    w::TradeRec r{};
    r.exchange_ts_ns = 100;
    r.recv_ts_ns     = 123;
    r.price_ticks    = 4500;
    r.qty_lots       = 7;
    r.id             = 999;
    r.aggressor      = 1;
    std::byte payload[sizeof(r)];
    std::memcpy(payload, &r, sizeof(r));
    auto ev = w::decode(w::TAG_TRADE,
                          std::span<const std::byte>(payload, sizeof(r)),
                          MarketId{2});
    GB_REQUIRE(ev.has_value());
    auto* t = std::get_if<Trade>(&*ev);
    GB_REQUIRE(t != nullptr);
    GB_REQUIRE_EQ(t->recv_ts.v,     std::int64_t(123));
    GB_REQUIRE_EQ(t->exchange_ts.v, std::int64_t(100));
    GB_REQUIRE_EQ(t->mkt.v, std::uint32_t(2));
    GB_REQUIRE_EQ(t->price.v, std::int64_t(4500));
    GB_REQUIRE_EQ(t->qty.v, std::int64_t(7));
    GB_REQUIRE(t->aggressor == Side::Ask);
}

void check_book_decode() {
    w::BookRec r{};
    r.exchange_ts_ns = 180;
    r.recv_ts_ns     = 200;
    r.price_ticks    = 100;
    r.qty_lots       = 0;     // delete level
    r.side           = 0;     // bid
    r.is_snapshot    = 0;
    std::byte payload[sizeof(r)];
    std::memcpy(payload, &r, sizeof(r));
    auto ev = w::decode(w::TAG_BOOK,
                          std::span<const std::byte>(payload, sizeof(r)),
                          MarketId{5});
    GB_REQUIRE(ev.has_value());
    auto* d = std::get_if<BookDiff>(&*ev);
    GB_REQUIRE(d != nullptr);
    GB_REQUIRE_EQ(d->recv_ts.v,     std::int64_t(200));
    GB_REQUIRE_EQ(d->exchange_ts.v, std::int64_t(180));
    GB_REQUIRE(d->side == Side::Bid);
    GB_REQUIRE_EQ(d->qty.v, std::int64_t(0));
    GB_REQUIRE_EQ(d->price.v, std::int64_t(100));
}

void check_ack_decode() {
    w::OrderAckRec r{};
    r.intent_id          = 11;
    r.exchange_order_id  = 42;
    r.state              = 1;
    r.rejected           = 0;
    r.reason_code        = 0;
    r.recv_ts_ns         = 333;
    std::byte payload[sizeof(r)];
    std::memcpy(payload, &r, sizeof(r));
    auto ev = w::decode(w::TAG_ORDER_ACK,
                          std::span<const std::byte>(payload, sizeof(r)),
                          MarketId{0});
    GB_REQUIRE(ev.has_value());
    auto* a = std::get_if<Ack>(&*ev);
    GB_REQUIRE(a != nullptr);
    GB_REQUIRE(a->state == AckState::Resting);
    GB_REQUIRE_EQ(a->oid.v, std::uint64_t(42));
    GB_REQUIRE_EQ(a->client_id, std::uint32_t(11));
}

void check_fill_decode() {
    w::FillRec r{};
    r.ts_ns        = 444;
    r.order_id     = 42;
    r.market       = 0;
    r.side         = 1;     // ask
    r.price_ticks  = 5000;
    r.qty_lots     = 3;
    r.was_maker    = 0;
    r.fee_usd      = 0.15;
    std::byte payload[sizeof(r)];
    std::memcpy(payload, &r, sizeof(r));
    auto ev = w::decode(w::TAG_FILL,
                          std::span<const std::byte>(payload, sizeof(r)),
                          MarketId{0});
    GB_REQUIRE(ev.has_value());
    auto* f = std::get_if<Fill>(&*ev);
    GB_REQUIRE(f != nullptr);
    GB_REQUIRE(f->side == Side::Ask);
    GB_REQUIRE_EQ(f->qty.v, std::int64_t(3));
    GB_REQUIRE_EQ(f->price.v, std::int64_t(5000));
    GB_REQUIRE(!f->maker);
}

void check_payload_sizes() {
    GB_REQUIRE_EQ(w::payload_size(w::TAG_TRADE),        std::size_t(48));
    GB_REQUIRE_EQ(w::payload_size(w::TAG_BOOK),         std::size_t(40));
    GB_REQUIRE_EQ(w::payload_size(w::TAG_ORDER_INTENT), std::size_t(55));
    GB_REQUIRE_EQ(w::payload_size(w::TAG_ORDER_ACK),    std::size_t(40));
    GB_REQUIRE_EQ(w::payload_size(w::TAG_FILL),         std::size_t(56));
    GB_REQUIRE_EQ(w::payload_size(w::TAG_HEARTBEAT),    std::size_t(8));
    GB_REQUIRE_EQ(w::payload_size(w::TAG_META),         std::size_t(64));
    GB_REQUIRE_EQ(w::payload_size(0xFF),                std::size_t(0));
}

void check_unknown_decode() {
    std::byte junk[16]{};
    auto ev = w::decode(0xAB, std::span<const std::byte>(junk, sizeof(junk)),
                          MarketId{0});
    GB_REQUIRE(!ev.has_value());
}

void check_meta_decode() {
    w::MetaRec r{};
    r.recv_ts_ns = 1;
    r.kind       = 3;  // mark price
    r.price_ticks = 12345;
    std::byte payload[sizeof(r)];
    std::memcpy(payload, &r, sizeof(r));
    auto ev = w::decode(w::TAG_META,
                          std::span<const std::byte>(payload, sizeof(r)),
                          MarketId{4});
    GB_REQUIRE(ev.has_value());
    auto* m = std::get_if<MarkPrice>(&*ev);
    GB_REQUIRE(m != nullptr);
    GB_REQUIRE_EQ(m->price.v, std::int64_t(12345));
}

} // namespace

void run_wire() {
    check_payload_sizes();
    check_intent_encoding();
    check_market_intent_encoding();
    check_cancel_encoding();
    check_trade_decode();
    check_book_decode();
    check_ack_decode();
    check_fill_decode();
    check_meta_decode();
    check_unknown_decode();
}
