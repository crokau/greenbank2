// tests/test_risex_signer_bench.cpp — microbench for the RISEx signer hot path.
//
// The order-submit hot path is: encode_place (47B) → keccak (payload hash)
// → hash_verify_witness (keccak of typed struct) → typed_data_v4_digest
// (keccak) → secp256k1 sign → to_compact. We measure end-to-end "build a
// signed permit from a PlaceOrder" cost since that's what every order pays.
//
// Reports p50 / p99 / max over N iterations. Asserts a generous upper bound
// (200 µs/op) so the bench fires as a regression catch — actual Apple-silicon
// numbers come in well under that.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

#include "../venue/risex_signer.hpp"
#include "../venue/hl_signer.hpp"
#include "../venue/third_party/keccak256.hpp"
#include "test_harness.hpp"

using namespace gb::venue;

void run_risex_signer_bench() {
    const risex::Bytes32 priv = hlsign::hex32(
        "0x4646464646464646464646464646464646464646464646464646464646464646");
    const risex::Bytes20 acct = hlsign::hex20(
        "0x742d35Cc6634C0532925a3b844Bc454e4438f44e");

    const risex::Domain dom = {
        .name              = "RISEx",
        .version           = "1",
        .chain_id          = 4153ULL,
        .verifying_contract = hlsign::hex20("0x0d919daa3f12ae715744eb648c00066c5dbd66f0"),
    };
    const risex::Bytes20 target = hlsign::hex20(
        "0xaadde0cea454f2bcb26f46ed54c5709b7bb34a7e");

    risex::PlaceOrder po{};
    po.market_id   = 1;
    po.size_steps  = 100;
    po.price_ticks = 10;
    po.side        = risex::Side::Long;
    po.stp_mode    = risex::StpMode::ExpireMaker;
    po.order_type  = risex::OrderType::Limit;
    po.post_only   = true;
    po.reduce_only = false;
    po.tif         = risex::TimeInForce::GTC;

    constexpr int N = 2'000;
    std::vector<std::uint64_t> ns_per_op;
    ns_per_op.reserve(N);

    // Warmup (don't time): triggers libsecp256k1 context init.
    for (int i = 0; i < 5; ++i) {
        const auto payload_hash = risex::hash_place_order(po);
        risex::Permit p{};
        p.account            = acct;
        p.target             = target;
        p.payload_hash       = payload_hash;
        p.nonce_anchor       = 42;
        p.nonce_bitmap_index = static_cast<std::uint8_t>(i);
        p.deadline           = 1'700'000'000U;
        (void) risex::to_compact(risex::sign_verify_witness(dom, p, priv));
    }

    using clk = std::chrono::steady_clock;
    for (int i = 0; i < N; ++i) {
        const auto t0 = clk::now();

        const auto payload_hash = risex::hash_place_order(po);

        risex::Permit p{};
        p.account            = acct;
        p.target             = target;
        p.payload_hash       = payload_hash;
        p.nonce_anchor       = 42;
        p.nonce_bitmap_index = static_cast<std::uint8_t>(i & 0xff);
        p.deadline           = 1'700'000'000U;

        const auto sig = risex::sign_verify_witness(dom, p, priv);
        const auto cs  = risex::to_compact(sig);
        asm volatile("" : : "r,m"(cs.data()) : "memory");

        const auto t1 = clk::now();
        ns_per_op.push_back(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
    }

    std::sort(ns_per_op.begin(), ns_per_op.end());
    const auto p50 = ns_per_op[N / 2];
    const auto p99 = ns_per_op[(N * 99) / 100];
    const auto mx  = ns_per_op.back();
    const auto mn  = ns_per_op.front();

    std::fprintf(stderr,
        "[bench] risex sign-permit  N=%d  min=%llu ns  p50=%llu ns  "
        "p99=%llu ns  max=%llu ns\n",
        N,
        static_cast<unsigned long long>(mn),
        static_cast<unsigned long long>(p50),
        static_cast<unsigned long long>(p99),
        static_cast<unsigned long long>(mx));

    // Regression bar: 200 µs/op is generous. Real Apple-silicon p99 is
    // ~50-80 µs/op based on secp256k1 microbench numbers.
    GB_REQUIRE(p99 < 200'000ULL);
}
