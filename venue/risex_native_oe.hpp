// venue/risex_native_oe.hpp — RISEx order-entry client (REST + signing).
//
// What this owns:
//   - The signing key + cached EIP-712 Domain (fetched once at init from
//     /v1/auth/eip712-domain). Verifying contract is the `auth` address
//     from /v1/system/config.
//   - A bitmap nonce reservation (NonceTracker) seeded from
//     /v1/nonce-state/{account}; subsequent reservations are local until
//     we wrap an anchor or the API rejects a nonce.
//   - A libcurl easy handle reused across POSTs (HTTP/2 keepalive on
//     Cloudflare in front of api.{,testnet.}rise.trade).
//
// What this does NOT own (yet):
//   - The private WS channels (orders, fills, positions). These will live
//     in a follow-up risex_native_user.hpp; the venue stitches them into
//     the Event stream alongside the MD events.
//
// The synchronous REST response already carries the venue order_id and
// tx_hash, so place_order() emits an immediate Ack — the same pattern the
// HL native venue uses. Actual fills arrive on the WS fills-channel.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../core/event.hpp"
#include "risex_signer.hpp"

namespace gb::venue::risex {

struct OeMarket {
    MarketId       id{};
    std::uint64_t  market_id{};
    double         step_size  = 1.0;
    double         step_price = 1.0;
};

struct PlaceResult {
    bool         ok = false;
    std::string  order_id;        // venue order_id (composite scOrder-block-log)
    std::string  tx_hash;
    std::string  sc_order_id;     // raw uint192 hex (used to build cancel-order encoding)
    std::string  error;
    int          http_status = 0;
};

struct CancelResult {
    bool         ok = false;
    std::string  tx_hash;
    std::string  error;
    int          http_status = 0;
};

// Tracks bitmap nonces: server returns a 256-bit bitmap and a next-free
// index for an anchor. We walk free bits locally and advance the anchor
// when the bitmap fills (208 max indices per anchor per docs).
class NonceTracker {
public:
    void load(std::uint64_t anchor,
              std::uint16_t next_index,
              const std::array<std::uint8_t, 32>& bitmap) noexcept;

    // Reserve the next free (anchor, bit) pair. Throws if no state loaded.
    std::pair<std::uint64_t, std::uint8_t> reserve();

    // Call when a permit using (anchor, bit) was rejected as "nonce already
    // used" — invalidate our cache so the next reserve forces a refresh.
    void invalidate() noexcept;

    bool stale() const noexcept { return stale_; }

private:
    std::mutex                            mu_;
    std::uint64_t                         anchor_ = 0;
    std::array<std::uint8_t, 32>          bitmap_{};
    std::uint16_t                         next_index_ = 0;
    bool                                  stale_ = true;
};

struct OeConfig {
    // Hosts. Default to MAINNET (api.rise.trade / chain_id 4153). Override
    // to api.testnet.rise.trade for testnet (chain_id 11155931); the venue
    // pulls the actual EIP-712 domain from /v1/auth/eip712-domain at init.
    std::string  rest_host    = "api.rise.trade";
    std::string  rest_port    = "443";
    bool         use_https    = true;

    // Account + signer.
    Bytes20      account{};
    Bytes20      signer_addr{};
    Bytes32      signer_priv{};

    std::vector<OeMarket> markets;

    // Permit deadline (seconds from now). SDK default is 300 s; longer
    // values just increase replay window risk if a permit gets leaked.
    std::uint32_t permit_ttl_secs = 300;

    // If true, never POST orders (paper). Used for smoke / dry-run.
    bool no_trade = false;
};

class OeClient {
public:
    explicit OeClient(OeConfig cfg);
    ~OeClient();
    OeClient(const OeClient&)            = delete;
    OeClient& operator=(const OeClient&) = delete;

    // Synchronous startup: fetches /v1/auth/eip712-domain and primes the
    // nonce tracker. Returns false on any error; call last_error().
    bool init();

    // Place / cancel — synchronous (libcurl POST). The Ack from
    // place_order() is emitted via the sink set in init() (TODO when WS
    // user-channels land); for now the returned PlaceResult is the
    // authoritative response.
    PlaceResult  place_order(const PlaceOrder& po);

    // V3 cancel: needs the uint64 `resting_order_id` (from getOpenOrders or
    // the `sc_order_id` field of a recent place_order response) AND the
    // composite `order_id` string returned by place_order — the REST body
    // requires both even though only resting_order_id is signed.
    CancelResult cancel_order(std::uint64_t market_id,
                                std::uint64_t resting_order_id,
                                std::string_view composite_order_id);

    // Convenience: pulls /v1/orders/open, finds the order by composite
    // order_id, and cancels using the resolved resting_order_id. One extra
    // GET per cancel but no caller bookkeeping needed.
    CancelResult cancel_by_order_id(std::uint64_t market_id,
                                      std::string_view composite_order_id);

    // Register a signer on the account. account_priv signs the RegisterSigner
    // EIP-712 message (this is the only call that needs the account's wallet
    // key — every other call uses the signer's key). One-time per (account,
    // signer) pair; signer expires after `ttl_secs` (default 7d).
    struct RegisterResult {
        bool         ok = false;
        std::string  error;
        int          http_status = 0;
    };
    RegisterResult register_signer(const Bytes32& account_priv,
                                     std::uint32_t  ttl_secs = 7 * 24 * 3600);

    const Domain&     domain()      const noexcept { return domain_; }
    const Bytes20&    target()      const noexcept { return target_; }
    const std::string& last_error() const noexcept { return last_error_; }

    // Resting-id cache stats (telemetry).
    struct CacheStats { std::uint64_t hits = 0; std::uint64_t misses = 0; };
    CacheStats cache_stats() const noexcept;

private:
    struct Curl;                                            // libcurl easy handle
    bool fetch_domain();
    bool fetch_system_config();      // pulls `router` address as the V3 target
    bool fetch_nonce_state();

    // Pull /v1/orders/open?market_id=N and refresh the cache with every
    // open order's (composite_order_id → resting_order_id) mapping. Returns
    // true on HTTP-200 + parsed; false otherwise (last_error_ set).
    bool refresh_open_orders(std::uint64_t market_id);

    std::uint32_t now_secs() const noexcept;

    // Build & sign permit, return the JSON fragment to embed in the body.
    std::string build_permit_json(const Bytes32& payload_hash,
                                    std::uint32_t deadline);

    OeConfig                                       cfg_;
    Domain                                         domain_{};
    Bytes20                                        target_{};
    NonceTracker                                   nonces_;
    std::unique_ptr<Curl>                          curl_;
    std::string                                    last_error_;

    // resting-id cache: composite_order_id (lower-case hex) → resting_order_id.
    // Updated whole-shot whenever refresh_open_orders fires; entries are
    // dropped when cancel_by_order_id confirms the cancel.
    mutable std::mutex                             cache_mu_;
    std::unordered_map<std::string, std::uint64_t> resting_id_cache_;
    std::uint64_t                                  cache_hits_   = 0;
    std::uint64_t                                  cache_misses_ = 0;
};

} // namespace gb::venue::risex
