// venue/hl_signer.cpp — EIP-712 typed-data signing for Hyperliquid.

#include "hl_signer.hpp"

#include <cctype>
#include <cstring>
#include <stdexcept>

#include <secp256k1.h>
#include <secp256k1_recovery.h>

#include "third_party/keccak256.hpp"

namespace gb::venue::hlsign {

namespace {

// EIP-712 type strings → keccak256 → 32-byte type hashes.
//
// DOMAIN_TYPEHASH = keccak256("EIP712Domain(string name,string version,
//                              uint256 chainId,address verifyingContract)")
const Bytes32& domain_typehash() {
    static const Bytes32 h = crypto::keccak256(
        std::string_view("EIP712Domain(string name,string version,"
                         "uint256 chainId,address verifyingContract)"));
    return h;
}

// AGENT_TYPEHASH = keccak256("Agent(string source,bytes32 connectionId)")
const Bytes32& agent_typehash() {
    static const Bytes32 h = crypto::keccak256(
        std::string_view("Agent(string source,bytes32 connectionId)"));
    return h;
}

// Encode a uint256 big-endian into the 32-byte slot.
void write_u256_be(std::uint8_t out[32], std::uint64_t v) noexcept {
    std::memset(out, 0, 32);
    for (int i = 0; i < 8; ++i) out[31 - i] = static_cast<std::uint8_t>(v >> (i * 8));
}

// Left-pad a 20-byte address into a 32-byte slot.
void write_addr_padded(std::uint8_t out[32],
                        const std::array<std::uint8_t, 20>& addr) noexcept {
    std::memset(out, 0, 12);
    std::memcpy(out + 12, addr.data(), 20);
}

secp256k1_context* ctx_sign() {
    static secp256k1_context* c = secp256k1_context_create(SECP256K1_CONTEXT_SIGN);
    return c;
}

std::uint8_t hex_nybble(char c) {
    if (c >= '0' && c <= '9') return static_cast<std::uint8_t>(c - '0');
    char lc = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lc >= 'a' && lc <= 'f') return static_cast<std::uint8_t>(10 + (lc - 'a'));
    throw std::runtime_error("hex_nybble: bad char");
}

} // namespace

Bytes32 hex32(std::string_view hex) {
    std::string_view s = hex;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s.remove_prefix(2);
    if (s.size() != 64) throw std::runtime_error("hex32: need 32 bytes");
    Bytes32 out{};
    for (std::size_t i = 0; i < 32; ++i)
        out[i] = (hex_nybble(s[2 * i]) << 4) | hex_nybble(s[2 * i + 1]);
    return out;
}

std::array<std::uint8_t, 20> hex20(std::string_view hex) {
    std::string_view s = hex;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s.remove_prefix(2);
    if (s.size() != 40) throw std::runtime_error("hex20: need 20 bytes");
    std::array<std::uint8_t, 20> out{};
    for (std::size_t i = 0; i < 20; ++i)
        out[i] = (hex_nybble(s[2 * i]) << 4) | hex_nybble(s[2 * i + 1]);
    return out;
}

std::string hex_encode(std::span<const std::uint8_t> bytes) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(2 + bytes.size() * 2);
    out.append("0x");
    for (auto b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0f]);
    }
    return out;
}

Bytes32 domain_separator() noexcept {
    // EIP-712 domain hash = keccak256(DOMAIN_TYPEHASH ‖ keccak256("Exchange")
    //                                 ‖ keccak256("1") ‖ chainId-pad32
    //                                 ‖ verifyingContract-pad32).
    static const Bytes32 name_hash    = crypto::keccak256(std::string_view("Exchange"));
    static const Bytes32 version_hash = crypto::keccak256(std::string_view("1"));
    std::array<std::uint8_t, 20> zero_addr{};
    zero_addr.fill(0);

    std::uint8_t buf[32 * 5] = {};
    std::memcpy(buf + 32 * 0, domain_typehash().data(), 32);
    std::memcpy(buf + 32 * 1, name_hash.data(),         32);
    std::memcpy(buf + 32 * 2, version_hash.data(),      32);
    write_u256_be   (buf + 32 * 3, HL_CHAIN_ID);
    write_addr_padded(buf + 32 * 4, zero_addr);
    return crypto::keccak256(buf, sizeof(buf));
}

Bytes32 hash_agent(std::string_view source, const Bytes32& connection_id) noexcept {
    const Bytes32 src_hash = crypto::keccak256(source);
    std::uint8_t buf[32 * 3] = {};
    std::memcpy(buf + 32 * 0, agent_typehash().data(), 32);
    std::memcpy(buf + 32 * 1, src_hash.data(),         32);
    std::memcpy(buf + 32 * 2, connection_id.data(),    32);
    return crypto::keccak256(buf, sizeof(buf));
}

Bytes32 typed_data_v4_digest(const Bytes32& domain,
                               const Bytes32& struct_hash) noexcept {
    std::uint8_t buf[2 + 32 + 32];
    buf[0] = 0x19;
    buf[1] = 0x01;
    std::memcpy(buf + 2,      domain.data(),       32);
    std::memcpy(buf + 2 + 32, struct_hash.data(),  32);
    return crypto::keccak256(buf, sizeof(buf));
}

Signature sign_digest(const Bytes32& digest, const Bytes32& priv) {
    secp256k1_context* ctx = ctx_sign();
    if (!ctx) throw std::runtime_error("secp256k1 context init failed");
    if (!secp256k1_ec_seckey_verify(ctx, priv.data()))
        throw std::runtime_error("invalid secp256k1 private key");

    secp256k1_ecdsa_recoverable_signature sig;
    if (!secp256k1_ecdsa_sign_recoverable(ctx, &sig, digest.data(),
                                            priv.data(), nullptr, nullptr))
        throw std::runtime_error("secp256k1 sign failed");

    std::uint8_t serialised[64] = {};
    int recid = 0;
    secp256k1_ecdsa_recoverable_signature_serialize_compact(
        ctx, serialised, &recid, &sig);

    Signature out{};
    std::memcpy(out.r.data(), serialised,      32);
    std::memcpy(out.s.data(), serialised + 32, 32);
    // EIP-155-style: v = 27 + recid (Ethereum legacy convention; HL accepts this).
    out.v = static_cast<std::uint8_t>(27 + recid);
    return out;
}

std::string Signature::to_hex_rsv() const {
    std::uint8_t buf[65];
    std::memcpy(buf,      r.data(), 32);
    std::memcpy(buf + 32, s.data(), 32);
    buf[64] = v;
    return hex_encode(std::span<const std::uint8_t>(buf, 65));
}

} // namespace gb::venue::hlsign
