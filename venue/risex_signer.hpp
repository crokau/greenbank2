// venue/risex_signer.hpp — EIP-712 typed-data signing for RISEx.
//
// RISEx authorises every state-mutating call with two EIP-712 primitives:
//
//   RegisterSigner(
//       address signer,
//       string  message,
//       uint32  expiration,
//       uint48  nonceAnchor,
//       uint8   nonceBitmap)
//
//   VerifyWitness(
//       address account,
//       bytes32 hash,             // keccak256 of the per-call payload
//       uint48  nonceAnchor,
//       uint8   nonceBitmap,
//       uint32  deadline,
//       uint8   permission)       // 1 = All, 2 = Perps, 3 = Spot, 4 = MoveFund
//
// `RegisterSigner` is one-time: the account owner signs once with their
// wallet to authorise a server-side signer key. After that every order /
// cancel / margin / leverage call only needs a `VerifyWitness` signature
// from the signer key (no wallet involvement).
//
// The per-call payload is encoded three ways depending on the endpoint:
//
//   1. place_order  — 47-byte packed binary (see encode_place_order)
//   2. cancel_order — 32-byte packed binary (see encode_cancel_order)
//   3. anything else — Solidity abi.encode of the typed params
//
// Domain: name="RiseXAuthorization", version="1", chainId={11155931 testnet
// / mainnet TBD}, verifyingContract = the `auth` address from
// /v1/system/config. The verifying contract changes between testnet and
// mainnet, so the domain separator is computed at runtime once `init()`
// has fetched the system config.
//
// Speed: domain separator + every type hash are cached as 32-byte
// constants after init(). Per-call cost is one keccak of the payload, one
// keccak of the struct, one keccak of the digest, one secp256k1 sign.
//
// This header is deliberately allocation-free in the hot path. All
// scratch buffers live on the caller's stack or are pre-sized.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "hl_signer.hpp"               // Signature, typed_data_v4_digest, sign_digest, hex helpers
#include "third_party/keccak256.hpp"

namespace gb::venue::risex {

using Bytes32 = std::array<std::uint8_t, 32>;
using Bytes20 = std::array<std::uint8_t, 20>;

// Re-export the HL signature struct — it's a generic (r, s, v) bundle.
using Signature = gb::venue::hlsign::Signature;

// ---------------------------------------------------------------------------
// Enums — match the wire encoding exactly. Do NOT reorder.
// ---------------------------------------------------------------------------
enum class Side       : std::uint8_t { Long = 0, Short = 1 };        // bit 0 of flags
enum class StpMode    : std::uint8_t { ExpireMaker = 0, ExpireTaker = 1, ExpireBoth = 2 };
enum class OrderType  : std::uint8_t { Market = 0, Limit = 1 };
enum class TimeInForce: std::uint8_t { GTC = 0, GTT = 1, FOK = 2, IOC = 3 };
// Permission enum kept for ABI compatibility with future contract versions
// but is NOT signed by the V3 VerifyWitness — see Permit struct below.
enum class Permission : std::uint8_t { None = 0, All = 1, Perps = 2, Spot = 3, MoveFund = 4 };

// V3 protocol header flags (encoder.ts: V3_FLAG_*).
inline constexpr std::uint8_t V3_FLAG_PERMIT         = 0x01;
inline constexpr std::uint8_t V3_FLAG_BUILDER        = 0x02;
inline constexpr std::uint8_t V3_FLAG_CLIENT_ID      = 0x04;
inline constexpr std::uint8_t V3_FLAG_PERMIT_ERC1271 = 0x09;
inline constexpr std::uint8_t V3_FLAG_TTL            = 0x10;

// ---------------------------------------------------------------------------
// Domain — built once from /v1/system/config + /v1/auth/eip712-domain.
// On testnet:  { "RiseXAuthorization", "1", 11155931, 0x6da86f... }
// ---------------------------------------------------------------------------
struct Domain {
    std::string  name;                 // "RiseXAuthorization"
    std::string  version;              // "1"
    std::uint64_t chain_id;            // 11155931 on testnet
    Bytes20      verifying_contract;   // auth contract address
};

// Compute keccak256(EIP712Domain(string name,string version,uint256 chainId,
//                                address verifyingContract) ‖ fields).
Bytes32 domain_separator(const Domain& d) noexcept;

// ---------------------------------------------------------------------------
// V3 payload encoders.
//
// The action hash is keccak256(abi.encode(actionTypeHash, ...)) where each
// `actionTypeHash = keccak256("RISE_PERPS_<ACTION>_V1")`. The witness hash
// passed to VerifyWitness is THIS bytes32 (the payload_hash field below).
//
// **Place order**: 88-bit compressed orderData packed into a uint256, then
//   keccak256(abi.encode(ACTION_PLACE_ORDER_HASH, flags(uint8),
//                         orderData(uint256), builder_id(uint16),
//                         client_order_id(uint64), ttl_units(uint16))).
//
//   orderData layout (88 bits, BE):
//     [87:70]  market_id     (uint16)
//     [69:38]  size_steps    (uint32)
//     [37:14]  price_ticks   (uint24)
//     [13:6]   order_flags   (uint8)
//     [5:1]    headerVersion (uint5, always 1)
//     [0]      reserved
//
//   order_flags layout (uint8):
//     bit 0:  side  (0=Long, 1=Short)
//     bit 1:  post_only
//     bit 2:  reduce_only
//     bits3-4: stp_mode (2 bits)
//     bit 5:  order_type (0=Market, 1=Limit)
//     bits6-7: time_in_force (2 bits)
//
// **Cancel order**: keccak256(abi.encode(ACTION_CANCEL_ORDER_HASH,
//                                          uint256(market_id),
//                                          uint256(resting_order_id))).
//   `resting_order_id` is the uint64 returned by getOpenOrders — NOT the
//   composite `order_id` or `sc_order_id`.
//
// **Cancel-all**: keccak256(abi.encode(ACTION_CANCEL_ALL_ORDERS_HASH,
//                                        uint256(market_id))).
// ---------------------------------------------------------------------------
struct PlaceOrder {
    std::uint16_t market_id;
    std::uint32_t size_steps;
    std::uint32_t price_ticks;     // only low 24 bits used
    Side          side;
    StpMode       stp_mode;
    OrderType     order_type;
    bool          post_only;
    bool          reduce_only;
    TimeInForce   tif;
    std::uint16_t builder_id      = 0;
    std::uint64_t client_order_id = 0;
    std::uint16_t ttl_units       = 0;
    bool          is_erc1271      = false;
};

// Returns the bytes32 witness hash. This is what gets fed into VerifyWitness
// (Permit::payload_hash). Internally: build 88-bit orderData, pick header
// flags, abi.encode, keccak.
Bytes32 hash_place_order(const PlaceOrder& po) noexcept;

struct CancelOrder {
    std::uint64_t market_id;
    std::uint64_t resting_order_id;
};

Bytes32 hash_cancel_order(const CancelOrder& co) noexcept;

Bytes32 hash_cancel_all(std::uint64_t market_id) noexcept;

// abi.encode(uint256 marketId, uint128 leverage) — 64 bytes.
void encode_update_leverage(std::uint64_t market_id,
                             __uint128_t   leverage_wei,
                             std::span<std::uint8_t, 64> out) noexcept;

// abi.encode(uint256 marketId, uint8 marginMode) — 64 bytes (each param padded to 32).
void encode_update_margin_mode(std::uint64_t market_id,
                                std::uint8_t  margin_mode,
                                std::span<std::uint8_t, 64> out) noexcept;

// abi.encode(uint256 marketId, int256 amount) — 64 bytes.
void encode_update_isolated_margin(std::uint64_t market_id,
                                    __int128_t    amount_wei,
                                    std::span<std::uint8_t, 64> out) noexcept;

// ---------------------------------------------------------------------------
// VerifyWitness (V3) — sign a per-call payload as the registered signer.
//
//   type: VerifyWitness(address account,address target,bytes32 hash,
//                       uint48 nonceAnchor,uint8 nonceBitmap,uint32 deadline)
//
//   1. payload_hash  = action-specific bytes32 (hash_place_order / etc.)
//   2. struct_hash   = keccak256(TYPE_HASH_VW ‖ account(pad32) ‖
//                                 target(pad32) ‖ payload_hash ‖
//                                 nonceAnchor(uint48 left-padded to 32) ‖
//                                 nonceBitmap(uint8 left-padded to 32) ‖
//                                 deadline(uint32 left-padded to 32))
//   3. digest        = keccak256(0x19 0x01 ‖ domain_sep ‖ struct_hash)
//   4. sig           = ecdsa_sign(digest, signer_priv)
//
// `target` is the contract being called — typically the `router` address
// from /v1/system/config (falls back to `orders_manager` / `perps_manager`).
// ---------------------------------------------------------------------------
struct Permit {
    Bytes20       account;
    Bytes20       target;               // V3: signed witness now binds target
    Bytes32       payload_hash;
    std::uint64_t nonce_anchor;         // uint48
    std::uint8_t  nonce_bitmap_index;   // bit index 0..255
    std::uint32_t deadline;             // unix seconds
};

Bytes32 hash_verify_witness(const Permit& p) noexcept;

Signature sign_verify_witness(const Domain&  d,
                               const Permit&  p,
                               const Bytes32& signer_priv);

// ---------------------------------------------------------------------------
// RegisterSigner / VerifySigner — one-time signer onboarding.
//
//   RegisterSigner(address account,address signer,string message,
//                  uint32 expiration,uint48 nonceAnchor,uint8 nonceBitmap)
//
//   VerifySigner(address account,uint48 nonceAnchor,uint8 nonceBitmap)
//
// Both signatures are required by /v1/auth/register-signer:
//   - accountSignature: from the account-owner's wallet (RegisterSigner type)
//   - signerSignature:  from the new signer's key       (VerifySigner type)
//
// Auth ops use (anchor+1, bitmap=0) to guarantee a fresh nonce space.
// The wallet-prompt string is "Registering signer for RISEx".
// ---------------------------------------------------------------------------
struct RegisterRequest {
    Bytes20          account;
    Bytes20          signer;
    std::string_view message;       // "Registering signer for RISEx"
    std::uint32_t    expiration;    // unix seconds
    std::uint64_t    nonce_anchor;
    std::uint8_t     nonce_bitmap_index;
};

Bytes32 hash_register_signer(const RegisterRequest& r) noexcept;

Signature sign_register_signer(const Domain&          d,
                                const RegisterRequest& r,
                                const Bytes32&         account_priv);

// VerifySigner — signed by the SIGNER (not the account owner) to prove
// possession of the signer key during register/revoke.
struct VerifySignerRequest {
    Bytes20       account;
    std::uint64_t nonce_anchor;
    std::uint8_t  nonce_bitmap_index;
};

Bytes32 hash_verify_signer(const VerifySignerRequest& r) noexcept;

Signature sign_verify_signer(const Domain&              d,
                              const VerifySignerRequest& r,
                              const Bytes32&             signer_priv);

// ---------------------------------------------------------------------------
// WS auth — unlocks the private orders/fills/positions channels.
//
//   Register(address signer, string message, uint64 nonce)
//
// message is the fixed string "sign in with RISEx" (NOT the RegisterSigner
// message). nonce is a unix-seconds timestamp; server accepts within a 60 s
// window. Signature serialised as base64 (same as REST permits).
// ---------------------------------------------------------------------------
inline constexpr std::string_view WS_AUTH_MESSAGE = "sign in with RISEx";

struct WsAuthRequest {
    Bytes20       signer;
    std::uint64_t nonce;          // unix seconds
};

Bytes32 hash_ws_auth(const WsAuthRequest& r) noexcept;

Signature sign_ws_auth(const Domain&         d,
                        const WsAuthRequest&  r,
                        const Bytes32&        signer_priv);

// ---------------------------------------------------------------------------
// EIP-2098 compact signature serialisation (64 bytes: r ‖ yParityAndS).
// Saves one byte per wire submit vs the 65-byte (r,s,v) form. The REST
// accepts both; we send compact.
// ---------------------------------------------------------------------------
std::array<std::uint8_t, 64> to_compact(const Signature& s) noexcept;

// Hex-encode a compact (64-byte) or full (65-byte) signature with 0x prefix.
inline std::string compact_hex(const Signature& s) {
    auto bytes = to_compact(s);
    return gb::venue::hlsign::hex_encode(std::span<const std::uint8_t>(bytes));
}

} // namespace gb::venue::risex
