// venue/risex_signer.cpp — V3 EIP-712 + ABI encoders for RISEx.
//
// The published docs at developer.rise.trade describe a V1 protocol that no
// longer matches the deployed mainnet contracts. The `risex-client` npm SDK
// is the authoritative reference for V3 — type strings, encoders, and
// signature serialisation (base64 not hex) come from there.

#include "risex_signer.hpp"

#include <cstring>

#include "hl_signer.hpp"               // typed_data_v4_digest, sign_digest, hex helpers
#include "third_party/keccak256.hpp"

namespace gb::venue::risex {

namespace {

// ---------------------------------------------------------------------------
// EIP-712 type strings → type hashes (cached on first call).
// ---------------------------------------------------------------------------
const Bytes32& domain_typehash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("EIP712Domain(string name,string version,"
                         "uint256 chainId,address verifyingContract)"));
    return h;
}

const Bytes32& verify_witness_typehash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("VerifyWitness(address account,address target,"
                         "bytes32 hash,uint48 nonceAnchor,"
                         "uint8 nonceBitmap,uint32 deadline)"));
    return h;
}

const Bytes32& register_signer_typehash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("RegisterSigner(address account,address signer,"
                         "string message,uint32 expiration,"
                         "uint48 nonceAnchor,uint8 nonceBitmap)"));
    return h;
}

const Bytes32& verify_signer_typehash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("VerifySigner(address account,"
                         "uint48 nonceAnchor,uint8 nonceBitmap)"));
    return h;
}

const Bytes32& ws_auth_typehash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("Register(address signer,string message,uint64 nonce)"));
    return h;
}

// ---------------------------------------------------------------------------
// Per-action type hashes (V3 protocol uses these inside abi.encode).
// ---------------------------------------------------------------------------
const Bytes32& action_place_order_hash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("RISE_PERPS_PLACE_ORDER_V1"));
    return h;
}

const Bytes32& action_cancel_order_hash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("RISE_PERPS_CANCEL_ORDER_V1"));
    return h;
}

const Bytes32& action_cancel_all_orders_hash() {
    static const Bytes32 h = gb::venue::crypto::keccak256(
        std::string_view("RISE_PERPS_CANCEL_ALL_ORDERS_V1"));
    return h;
}

// ---------------------------------------------------------------------------
// Big-endian encoders.
// ---------------------------------------------------------------------------
inline void write_u64_be(std::uint8_t* out, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) out[7 - i] = static_cast<std::uint8_t>(v >> (i * 8));
}

inline void write_u128_be(std::uint8_t* out, __uint128_t v) noexcept {
    for (int i = 0; i < 16; ++i) out[15 - i] = static_cast<std::uint8_t>(v >> (i * 8));
}

inline void write_u256_from_u64(std::uint8_t out[32], std::uint64_t v) noexcept {
    std::memset(out, 0, 24);
    write_u64_be(out + 24, v);
}

inline void write_u256_from_u128(std::uint8_t out[32], __uint128_t v) noexcept {
    std::memset(out, 0, 16);
    write_u128_be(out + 16, v);
}

inline void write_i256_from_i128(std::uint8_t out[32], __int128_t v) noexcept {
    std::uint8_t sign = (v < 0) ? 0xff : 0x00;
    std::memset(out, sign, 16);
    write_u128_be(out + 16, static_cast<__uint128_t>(v));
}

inline void write_addr_padded(std::uint8_t out[32], const Bytes20& addr) noexcept {
    std::memset(out, 0, 12);
    std::memcpy(out + 12, addr.data(), 20);
}

// Pack the 8-bit order_flags field per V3 layout.
inline std::uint8_t pack_order_flags(const PlaceOrder& po) noexcept {
    std::uint8_t f = 0;
    if (po.side == Side::Short)             f |= 0x01;
    if (po.post_only)                       f |= 0x02;
    if (po.reduce_only)                     f |= 0x04;
    f |= (static_cast<std::uint8_t>(po.stp_mode) & 0x03) << 3;
    f |= (static_cast<std::uint8_t>(po.order_type) & 0x01) << 5;
    f |= (static_cast<std::uint8_t>(po.tif) & 0x03) << 6;
    return f;
}

// Build the 88-bit orderData word per V3 bit-layout (packed into a uint128 →
// padded to uint256 on the wire).
inline __uint128_t build_order_data(const PlaceOrder& po) noexcept {
    constexpr std::uint8_t HEADER_VERSION = 1;
    __uint128_t data = 0;
    data |= (static_cast<__uint128_t>(po.market_id  & 0xFFFFu))         << 70;
    data |= (static_cast<__uint128_t>(po.size_steps & 0xFFFFFFFFu))     << 38;
    data |= (static_cast<__uint128_t>(po.price_ticks & 0xFFFFFFu))      << 14;
    data |= (static_cast<__uint128_t>(pack_order_flags(po)))            <<  6;
    data |= (static_cast<__uint128_t>(HEADER_VERSION & 0x1F))           <<  1;
    return data;
}

inline std::uint8_t compute_header_flags(const PlaceOrder& po) noexcept {
    std::uint8_t f = po.is_erc1271 ? V3_FLAG_PERMIT_ERC1271 : V3_FLAG_PERMIT;
    if (po.builder_id      != 0) f |= V3_FLAG_BUILDER;
    if (po.client_order_id != 0) f |= V3_FLAG_CLIENT_ID;
    if (po.ttl_units       != 0) f |= V3_FLAG_TTL;
    return f;
}

} // namespace

// ---------------------------------------------------------------------------
// Domain separator.
// ---------------------------------------------------------------------------
Bytes32 domain_separator(const Domain& d) noexcept {
    const Bytes32 name_hash    = gb::venue::crypto::keccak256(d.name);
    const Bytes32 version_hash = gb::venue::crypto::keccak256(d.version);

    std::uint8_t buf[32 * 5] = {};
    std::memcpy(buf + 32 * 0, domain_typehash().data(), 32);
    std::memcpy(buf + 32 * 1, name_hash.data(),         32);
    std::memcpy(buf + 32 * 2, version_hash.data(),      32);
    write_u256_from_u64 (buf + 32 * 3, d.chain_id);
    write_addr_padded   (buf + 32 * 4, d.verifying_contract);
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

// ---------------------------------------------------------------------------
// Action hashes (the bytes32 fed into VerifyWitness.hash).
// ---------------------------------------------------------------------------
Bytes32 hash_place_order(const PlaceOrder& po) noexcept {
    const std::uint8_t  hflags   = compute_header_flags(po);
    const __uint128_t   data88   = build_order_data(po);

    // abi.encode(bytes32 actionTypeHash, uint8 headerFlags, uint256 orderData,
    //             uint16 builder_id, uint64 client_order_id, uint16 ttl_units)
    std::uint8_t buf[32 * 6] = {};
    std::memcpy(buf + 32 * 0, action_place_order_hash().data(), 32);
    write_u256_from_u64 (buf + 32 * 1, hflags);
    write_u256_from_u128(buf + 32 * 2, data88);
    write_u256_from_u64 (buf + 32 * 3, po.builder_id);
    write_u256_from_u64 (buf + 32 * 4, po.client_order_id);
    write_u256_from_u64 (buf + 32 * 5, po.ttl_units);
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

Bytes32 hash_cancel_order(const CancelOrder& co) noexcept {
    std::uint8_t buf[32 * 3] = {};
    std::memcpy(buf + 32 * 0, action_cancel_order_hash().data(), 32);
    write_u256_from_u64(buf + 32 * 1, co.market_id);
    write_u256_from_u64(buf + 32 * 2, co.resting_order_id);
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

Bytes32 hash_cancel_all(std::uint64_t market_id) noexcept {
    std::uint8_t buf[32 * 2] = {};
    std::memcpy(buf + 32 * 0, action_cancel_all_orders_hash().data(), 32);
    write_u256_from_u64(buf + 32 * 1, market_id);
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

// ---------------------------------------------------------------------------
// Generic ABI encoders kept for non-order actions.
// ---------------------------------------------------------------------------
void encode_update_leverage(std::uint64_t market_id,
                              __uint128_t   leverage_wei,
                              std::span<std::uint8_t, 64> out) noexcept {
    write_u256_from_u64 (out.data(),      market_id);
    write_u256_from_u128(out.data() + 32, leverage_wei);
}

void encode_update_margin_mode(std::uint64_t market_id,
                                 std::uint8_t  margin_mode,
                                 std::span<std::uint8_t, 64> out) noexcept {
    write_u256_from_u64(out.data(),      market_id);
    write_u256_from_u64(out.data() + 32, static_cast<std::uint64_t>(margin_mode));
}

void encode_update_isolated_margin(std::uint64_t market_id,
                                     __int128_t    amount_wei,
                                     std::span<std::uint8_t, 64> out) noexcept {
    write_u256_from_u64 (out.data(),      market_id);
    write_i256_from_i128(out.data() + 32, amount_wei);
}

// ---------------------------------------------------------------------------
// VerifyWitness hash + sign (V3: now binds `target`, no `permission`).
// ---------------------------------------------------------------------------
Bytes32 hash_verify_witness(const Permit& p) noexcept {
    std::uint8_t buf[32 * 7] = {};
    std::memcpy(buf + 32 * 0, verify_witness_typehash().data(), 32);
    write_addr_padded   (buf + 32 * 1, p.account);
    write_addr_padded   (buf + 32 * 2, p.target);
    std::memcpy(buf + 32 * 3, p.payload_hash.data(),            32);
    write_u256_from_u64 (buf + 32 * 4, p.nonce_anchor);
    write_u256_from_u64 (buf + 32 * 5, static_cast<std::uint64_t>(p.nonce_bitmap_index));
    write_u256_from_u64 (buf + 32 * 6, static_cast<std::uint64_t>(p.deadline));
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

Signature sign_verify_witness(const Domain&  d,
                                const Permit&  p,
                                const Bytes32& signer_priv) {
    const Bytes32 domain = domain_separator(d);
    const Bytes32 strukt = hash_verify_witness(p);
    const Bytes32 digest = gb::venue::hlsign::typed_data_v4_digest(domain, strukt);
    return gb::venue::hlsign::sign_digest(digest, signer_priv);
}

// ---------------------------------------------------------------------------
// RegisterSigner hash + sign (V3: now includes account as first field).
// ---------------------------------------------------------------------------
Bytes32 hash_register_signer(const RegisterRequest& r) noexcept {
    const Bytes32 message_hash = gb::venue::crypto::keccak256(r.message);

    std::uint8_t buf[32 * 7] = {};
    std::memcpy(buf + 32 * 0, register_signer_typehash().data(), 32);
    write_addr_padded   (buf + 32 * 1, r.account);
    write_addr_padded   (buf + 32 * 2, r.signer);
    std::memcpy(buf + 32 * 3, message_hash.data(),               32);
    write_u256_from_u64 (buf + 32 * 4, static_cast<std::uint64_t>(r.expiration));
    write_u256_from_u64 (buf + 32 * 5, r.nonce_anchor);
    write_u256_from_u64 (buf + 32 * 6, static_cast<std::uint64_t>(r.nonce_bitmap_index));
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

Signature sign_register_signer(const Domain&          d,
                                 const RegisterRequest& r,
                                 const Bytes32&         account_priv) {
    const Bytes32 domain = domain_separator(d);
    const Bytes32 strukt = hash_register_signer(r);
    const Bytes32 digest = gb::venue::hlsign::typed_data_v4_digest(domain, strukt);
    return gb::venue::hlsign::sign_digest(digest, account_priv);
}

// ---------------------------------------------------------------------------
// VerifySigner — signer proves possession of its own key.
// ---------------------------------------------------------------------------
Bytes32 hash_verify_signer(const VerifySignerRequest& r) noexcept {
    std::uint8_t buf[32 * 4] = {};
    std::memcpy(buf + 32 * 0, verify_signer_typehash().data(), 32);
    write_addr_padded   (buf + 32 * 1, r.account);
    write_u256_from_u64 (buf + 32 * 2, r.nonce_anchor);
    write_u256_from_u64 (buf + 32 * 3, static_cast<std::uint64_t>(r.nonce_bitmap_index));
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

Signature sign_verify_signer(const Domain&              d,
                              const VerifySignerRequest& r,
                              const Bytes32&             signer_priv) {
    const Bytes32 domain = domain_separator(d);
    const Bytes32 strukt = hash_verify_signer(r);
    const Bytes32 digest = gb::venue::hlsign::typed_data_v4_digest(domain, strukt);
    return gb::venue::hlsign::sign_digest(digest, signer_priv);
}

// ---------------------------------------------------------------------------
// WS auth (Register type).
// ---------------------------------------------------------------------------
Bytes32 hash_ws_auth(const WsAuthRequest& r) noexcept {
    const Bytes32 message_hash = gb::venue::crypto::keccak256(WS_AUTH_MESSAGE);

    std::uint8_t buf[32 * 4] = {};
    std::memcpy(buf + 32 * 0, ws_auth_typehash().data(), 32);
    write_addr_padded   (buf + 32 * 1, r.signer);
    std::memcpy(buf + 32 * 2, message_hash.data(),       32);
    write_u256_from_u64 (buf + 32 * 3, r.nonce);
    return gb::venue::crypto::keccak256(buf, sizeof(buf));
}

Signature sign_ws_auth(const Domain&        d,
                         const WsAuthRequest& r,
                         const Bytes32&       signer_priv) {
    const Bytes32 domain = domain_separator(d);
    const Bytes32 strukt = hash_ws_auth(r);
    const Bytes32 digest = gb::venue::hlsign::typed_data_v4_digest(domain, strukt);
    return gb::venue::hlsign::sign_digest(digest, signer_priv);
}

// ---------------------------------------------------------------------------
// EIP-2098 compact signature.
// ---------------------------------------------------------------------------
std::array<std::uint8_t, 64> to_compact(const Signature& s) noexcept {
    std::array<std::uint8_t, 64> out{};
    std::memcpy(out.data(),      s.r.data(), 32);
    std::memcpy(out.data() + 32, s.s.data(), 32);
    if (s.v == 28) out[32] |= 0x80;
    return out;
}

} // namespace gb::venue::risex
