// tests/test_risex_signer.cpp — sanity smoke for the V3 signer API.
//
// The V1 byte-vector tests are dead (V1 protocol is no longer deployed).
// Full V3 cross-validation against `risex-client` reference vectors is a
// follow-up; for now we just exercise the API surface so a header refactor
// can't break the build silently.

#include <array>
#include <cstdio>
#include <span>

#include "../venue/risex_signer.hpp"
#include "../venue/hl_signer.hpp"
#include "../venue/third_party/keccak256.hpp"
#include "test_harness.hpp"

using namespace gb::venue;

void run_risex_signer() {
    const risex::Bytes32 priv = hlsign::hex32(
        "0x4646464646464646464646464646464646464646464646464646464646464646");
    const risex::Bytes20 acct = hlsign::hex20(
        "0x742d35Cc6634C0532925a3b844Bc454e4438f44e");
    const risex::Bytes20 tgt  = hlsign::hex20(
        "0xaadde0cea454f2bcb26f46ed54c5709b7bb34a7e");

    const risex::Domain dom = {
        .name              = "RISEx",
        .version           = "1",
        .chain_id          = 4153ULL,
        .verifying_contract = hlsign::hex20("0x0d919daa3f12ae715744eb648c00066c5dbd66f0"),
    };

    // Place-order hash: deterministic, non-zero.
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

    const auto h1 = risex::hash_place_order(po);
    const auto h2 = risex::hash_place_order(po);
    GB_REQUIRE(h1 == h2);     // deterministic
    bool any_nz = false;
    for (auto b : h1) if (b) { any_nz = true; break; }
    GB_REQUIRE(any_nz);

    // Cancel-order hash: differs for different resting_order_id.
    const auto c1 = risex::hash_cancel_order({1, 100});
    const auto c2 = risex::hash_cancel_order({1, 101});
    GB_REQUIRE(!(c1 == c2));

    // Cancel-all hash: differs for different market.
    const auto a1 = risex::hash_cancel_all(1);
    const auto a2 = risex::hash_cancel_all(2);
    GB_REQUIRE(!(a1 == a2));

    // VerifyWitness sign → 64-byte compact, both r and s non-zero.
    risex::Permit p{};
    p.account            = acct;
    p.target             = tgt;
    p.payload_hash       = h1;
    p.nonce_anchor       = 42;
    p.nonce_bitmap_index = 7;
    p.deadline           = 1'700'000'000U;

    const auto sig = risex::sign_verify_witness(dom, p, priv);
    const auto cs  = risex::to_compact(sig);
    bool r_nz = false, s_nz = false;
    for (int i = 0;  i < 32; ++i) if (cs[i])      { r_nz = true; break; }
    for (int i = 32; i < 64; ++i) if (cs[i] & 0x7F) { s_nz = true; break; }
    GB_REQUIRE(r_nz);
    GB_REQUIRE(s_nz);

    // RegisterSigner sign → non-zero.
    risex::RegisterRequest rr{};
    rr.account             = acct;
    rr.signer              = hlsign::hex20("0xCa35b7d915458EF540aDe6068dFe2F44E8fa733c");
    rr.message             = "Registering signer for RISEx";
    rr.expiration          = 1'700'000'000U;
    rr.nonce_anchor        = 42;
    rr.nonce_bitmap_index  = 0;
    const auto rs_sig = risex::sign_register_signer(dom, rr, priv);
    GB_REQUIRE(rs_sig.v == 27 || rs_sig.v == 28);

    // VerifySigner sign.
    risex::VerifySignerRequest vsr{};
    vsr.account             = acct;
    vsr.nonce_anchor        = 42;
    vsr.nonce_bitmap_index  = 0;
    const auto vs_sig = risex::sign_verify_signer(dom, vsr, priv);
    GB_REQUIRE(vs_sig.v == 27 || vs_sig.v == 28);
}
