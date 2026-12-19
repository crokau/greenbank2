// venue/risex_native_user.hpp — RISEx private WS channels (orders + fills).
//
// Authenticates with EIP-712 Register type (one-shot on connect), then
// subscribes to:
//   - orders   → Ack events (state changes: placed, cancelled, expired)
//   - fills    → Fill events (executions, with fee + maker/taker tag)
//
// Also maintains a (composite_order_id → resting_order_id) cache that the OE
// cancel path can consult to skip the /v1/orders/open round-trip. The cache
// is populated from orders-channel snapshot + updates as resting orders are
// reported by the server.

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../core/event.hpp"
#include "../core/types.hpp"
#include "hl_native_ws.hpp"
#include "risex_signer.hpp"

namespace gb::venue::risex {

class UserClient {
public:
    using Sink = std::function<void(const Event&)>;

    struct MarketRef {
        MarketId      id{};
        std::uint64_t market_id{};
        double        step_size  = 1.0;
        double        step_price = 1.0;
    };

    struct Config {
        std::string             host = "ws.rise.trade";
        std::string             port = "443";
        std::string             path = "/ws";
        Bytes20                 account;
        Bytes20                 signer_addr;
        Bytes32                 signer_priv;
        Domain                  domain;
        std::vector<MarketRef>  markets;
        Sink                    sink;
    };

    explicit UserClient(Config cfg);
    ~UserClient();
    UserClient(const UserClient&)            = delete;
    UserClient& operator=(const UserClient&) = delete;

    void start();
    void stop() noexcept;

    // Cache lookup for OE cancel-fast-path: composite_order_id (lower-case
    // hex, 0x-prefixed) → resting_order_id. Returns 0 on miss.
    std::uint64_t resting_for(std::string_view composite_order_id) const noexcept;

    bool connected() const noexcept { return ws_.connected(); }
    bool authed()    const noexcept { return authed_.load(); }

private:
    void thread_main();
    bool authenticate();
    void subscribe_all();
    void dispatch_frame(const std::string& json);
    void cache_put(std::string composite, std::uint64_t resting);
    void cache_drop(const std::string& composite);
    void emit(const Event& e) { if (cfg_.sink) cfg_.sink(e); }
    const MarketRef* lookup_market(std::uint64_t mid) const noexcept;

    Config                                          cfg_;
    ws::WsClient                                    ws_;
    std::thread                                     worker_;
    std::atomic<bool>                               stop_{false};
    std::atomic<bool>                               authed_{false};

    mutable std::mutex                              cache_mu_;
    std::unordered_map<std::string, std::uint64_t>  resting_cache_;
};

} // namespace gb::venue::risex
