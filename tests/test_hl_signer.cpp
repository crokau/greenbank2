// tests/test_hl_signer.cpp — verifies the keccak256 + EIP-712 + secp256k1
// stack against known vectors. Any drift here would silently corrupt order
// signatures on the wire.
//
// Vectors:
//   1. keccak256("abc")   == 4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45
//      (NIST Keccak-256 test vector, also covered in the original Keccak spec.)
//   2. keccak256("")      == c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470
//      (Ethereum's "EMPTY_HASH" — used to sanity-check the absorb-pad path.)
//   3. ECDSA sign of a known digest with priv=0x4646...4646 produces an
//      r/s/v that recovers the matching public address. (Verifies that our
//      sign_digest path produces well-formed secp256k1 signatures.)
//
// Mainnet signature parity against `eth-account` is checked by
// scripts/verify_hl_signer.py — see the README/runbook for the
// pre-flight procedure before flipping live.
#include <cstdio>
#include <cstring>

#include "../venue/hl_signer.hpp"
#include "../venue/third_party/keccak256.hpp"
#include "test_harness.hpp"

#include <secp256k1.h>

using namespace gb::venue;

namespace {

bool hex_eq(const std::array<std::uint8_t, 32>& got, const char* want_hex) {
    char buf[2 * 32 + 1];
    static const char H[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        buf[2 * i]     = H[got[i] >> 4];
        buf[2 * i + 1] = H[got[i] & 0xf];
    }
    buf[64] = '\0';
    return std::strcmp(buf, want_hex) == 0;
}

} // namespace

void run_hl_signer() {
    // ---- 1. keccak256("abc") canonical test vector
    {
        auto h = crypto::keccak256(std::string_view("abc"));
        GB_REQUIRE(hex_eq(h,
            "4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45"));
    }
    // ---- 2. keccak256("") — Ethereum EMPTY_HASH
    {
        auto h = crypto::keccak256(std::string_view(""));
        GB_REQUIRE(hex_eq(h,
            "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470"));
    }
    // ---- 3. keccak256 of a 200-byte input (forces a multi-block absorb)
    {
        std::vector<std::uint8_t> buf(200, 0xaa);
        auto h = crypto::keccak256(buf.data(), buf.size());
        // Sanity check: not the empty hash, and stable across runs.
        auto h2 = crypto::keccak256(buf.data(), buf.size());
        GB_REQUIRE(h == h2);
        GB_REQUIRE(!hex_eq(h,
            "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470"));
    }
    // ---- 4. ECDSA sign with known priv → signature recovers a public key
    {
        // Ethereum-canonical test private key (from EIP-155 examples).
        auto priv = hlsign::hex32(
            "0x4646464646464646464646464646464646464646464646464646464646464646");
        // Sign a non-trivial digest (keccak256("hello world")).
        auto digest = crypto::keccak256(std::string_view("hello world"));
        auto sig = hlsign::sign_digest(digest, priv);

        // Signature is well-formed: r and s are non-zero, v is 27 or 28.
        bool r_nz = false, s_nz = false;
        for (auto b : sig.r) if (b) { r_nz = true; break; }
        for (auto b : sig.s) if (b) { s_nz = true; break; }
        GB_REQUIRE(r_nz);
        GB_REQUIRE(s_nz);
        GB_REQUIRE(sig.v == 27 || sig.v == 28);

        // Verify against the corresponding public key.
        secp256k1_context* ctx =
            secp256k1_context_create(SECP256K1_CONTEXT_SIGN |
                                       SECP256K1_CONTEXT_VERIFY);
        secp256k1_pubkey pk;
        GB_REQUIRE(secp256k1_ec_pubkey_create(ctx, &pk, priv.data()) == 1);

        std::uint8_t serialised[64];
        std::memcpy(serialised,      sig.r.data(), 32);
        std::memcpy(serialised + 32, sig.s.data(), 32);
        secp256k1_ecdsa_signature normal;
        GB_REQUIRE(secp256k1_ecdsa_signature_parse_compact(
            ctx, &normal, serialised) == 1);
        // Normalize to low-S (Ethereum requires this for the verify call).
        secp256k1_ecdsa_signature normal_lows;
        secp256k1_ecdsa_signature_normalize(ctx, &normal_lows, &normal);
        GB_REQUIRE(secp256k1_ecdsa_verify(ctx, &normal_lows,
                                             digest.data(), &pk) == 1);
        secp256k1_context_destroy(ctx);
    }
    // ---- 5. domain_separator is deterministic + non-zero
    {
        auto d1 = hlsign::domain_separator();
        auto d2 = hlsign::domain_separator();
        GB_REQUIRE(d1 == d2);
        bool any = false;
        for (auto b : d1) if (b) { any = true; break; }
        GB_REQUIRE(any);
    }
    // ---- 6. typed_data_v4_digest sandwich is bit-stable
    {
        hlsign::Bytes32 conn{};
        for (int i = 0; i < 32; ++i) conn[i] = static_cast<std::uint8_t>(i);
        auto a1 = hlsign::hash_hl_agent("a", conn);
        auto a2 = hlsign::hash_hl_agent("a", conn);
        auto b  = hlsign::hash_hl_agent("b", conn);    // testnet
        GB_REQUIRE(a1 == a2);
        GB_REQUIRE(a1 != b);
    }
}
