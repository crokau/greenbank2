// venue/risex_native_md.hpp — RISEx market-data adapter (WS-driven).
//
// Subscribes to `orderbook` and `trades` channels for the configured markets,
// parses the JSON frames, and emits `gb::Event` instances. Runs on a
// background thread; the venue owns it and consumes events via a callback.
//
// Two-clock invariant: WS frames carry BOTH a `block_timestamp` (the chain's
// block stamp) and a `timestamp` (server-receive stamp, in nanoseconds).
//   exchange_ts ← block_timestamp
//   recv_ts     ← timestamp        (server's, NOT ours — comparable to the
//                                   `local_timestamp` Tardis publishes)
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../core/event.hpp"
#include "../core/types.hpp"
#include "hl_native_ws.hpp"

namespace gb::venue::risex {

// Per-market spec. `step_size` and `step_price` are the human-decimal
// quanta from /v1/markets; we convert the 18-decimal wei strings from the
// WS to integer steps/ticks using these.
struct MdMarket {
    MarketId    id{};
    std::uint64_t market_id{};             // RISEx numeric market_id (1 = BTC/USDC)
    double      step_size  = 1.0;          // e.g. 0.000001 BTC
    double      step_price = 1.0;          // e.g. 0.1 USDC
};

class MdClient {
public:
    using Sink = std::function<void(const Event&)>;

    struct Config {
        std::string             host    = "ws.rise.trade";
        std::string             port    = "443";
        std::string             path    = "/ws";
        std::vector<MdMarket>   markets;
        Sink                    sink;
        // Send {"op":"ping"} every keepalive_ns; default 15 s (RISEx closes
        // idle conns after 10 min so this is a generous safety margin).
        std::int64_t            keepalive_ns = 15LL * 1'000'000'000LL;
    };

    explicit MdClient(Config cfg);
    ~MdClient();
    MdClient(const MdClient&)            = delete;
    MdClient& operator=(const MdClient&) = delete;

    void start();
    void stop() noexcept;

    bool connected() const noexcept { return ws_.connected(); }

private:
    void thread_main();
    void subscribe_all();
    void dispatch_frame(const std::string& json);
    void emit(const Event& e) { if (cfg_.sink) cfg_.sink(e); }

    const MdMarket* lookup(std::uint64_t market_id) const noexcept;

    Config             cfg_;
    ws::WsClient       ws_;
    std::thread        worker_;
    std::atomic<bool>  stop_{false};
};

} // namespace gb::venue::risex
