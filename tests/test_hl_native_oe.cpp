// tests/test_hl_native_oe.cpp — exercise OeClient's submit-time gates
// without hitting the network. Paper mode (no_trade=true) lets us run
// submit() end-to-end short of the curl POST; the gates fire before that.

#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../venue/hl_native_oe.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

// 32-byte dummy private key; values don't matter for the gates we test
// (signing happens, but we never broadcast).
const std::string kDummyPriv =
    "0xdeadbeefdeadbeefdeadbeefdeadbeef"
    "deadbeefdeadbeefdeadbeefdeadbeef";
const std::string kDummyAddr =
    "0x0000000000000000000000000000000000000001";

venue::hlnative::OeClient::Config base_cfg() {
    venue::hlnative::OeClient::Config c{};
    c.priv_hex = kDummyPriv;
    c.addr_hex = kDummyAddr;
    c.is_mainnet = false;
    c.no_trade = true;
    c.post_only = false;
    venue::hlnative::OeMarket m;
    m.id = MarketId{0};
    m.symbol = "TEST";
    m.asset_idx = 110000;
    m.sz_decimals = 2;
    m.px_decimals = 3;
    m.tick_size = 0.001;
    m.lot_size = 0.01;
    c.markets.push_back(m);
    return c;
}

OrderIntent make_intent(std::uint32_t cid) {
    OrderIntent oi;
    oi.ts = TsNs{1};
    oi.mkt = MarketId{0};
    oi.type = OrderType::Limit;
    oi.side = Side::Bid;
    oi.qty = Lots{100};        // 100 lots × 0.01 = 1.0 unit
    oi.price = Ticks{74000};   // 74000 × 0.001 = 74.000
    oi.slip_cap_bps = 0;
    oi.reduce_only = false;
    oi.client_id = cid;
    return oi;
}

} // namespace

void run_hl_native_oe() {
    using namespace gb::venue::hlnative;
    // ---------- 1. Disabled gate (submit_min_interval_ns=0): two rapid
    // submits both produce Resting acks (paper synth).
    {
        auto cfg = base_cfg();
        cfg.submit_min_interval_ns = 0;
        std::vector<Ack> acks;
        cfg.sink = [&](const Event& e) {
            if (auto* a = std::get_if<Ack>(&e)) acks.push_back(*a);
        };
        OeClient oe(std::move(cfg));
        oe.submit(make_intent(1));
        oe.submit(make_intent(2));
        GB_REQUIRE_EQ(acks.size(), 2u);
        GB_REQUIRE(acks[0].state == AckState::Resting);
        GB_REQUIRE(acks[1].state == AckState::Resting);
    }
    // ---------- 2. Gate at 100ms: second back-to-back submit is rejected
    // with reason=0xBAF; after sleep the third goes through.
    {
        auto cfg = base_cfg();
        cfg.submit_min_interval_ns = 100'000'000;   // 100 ms
        std::vector<Ack> acks;
        cfg.sink = [&](const Event& e) {
            if (auto* a = std::get_if<Ack>(&e)) acks.push_back(*a);
        };
        OeClient oe(std::move(cfg));
        oe.submit(make_intent(10));
        oe.submit(make_intent(11));   // immediate — should reject
        GB_REQUIRE_EQ(acks.size(), 2u);
        GB_REQUIRE(acks[0].state == AckState::Resting);
        GB_REQUIRE(acks[1].state == AckState::Reject);
        GB_REQUIRE_EQ(acks[1].reason, 0xBAFu);
        GB_REQUIRE_EQ(acks[1].client_id, 11u);

        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        oe.submit(make_intent(12));
        GB_REQUIRE_EQ(acks.size(), 3u);
        GB_REQUIRE(acks[2].state == AckState::Resting);
    }
}
