// venue/hl_native_md.hpp — HL market-data adapter (WS-driven).
//
// Subscribes to per-coin `l2Book`, `trades`, and `activeAssetCtx` channels,
// parses HL's JSON frames, and emits `gb::Event` instances. Runs on a
// background thread; the HyperliquidNativeVenue owns it and consumes events
// via a callback.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../core/event.hpp"
#include "../core/types.hpp"
#include "hl_native_ws.hpp"

namespace gb::venue::hlnative {

struct MdMarket {
    MarketId    id{};
    std::string symbol;     // HL coin name, e.g. "BTC" (not "BTCUSDT")
    double      tick_size = 1.0;
    double      lot_size  = 1.0;
};

class MdClient {
public:
    using Sink = std::function<void(const Event&)>;

    struct Config {
        std::string             host    = "api.hyperliquid.xyz";
        std::string             port    = "443";
        std::string             path    = "/ws";
        std::vector<MdMarket>   markets;
        Sink                    sink;
    };

    explicit MdClient(Config cfg);
    ~MdClient();
    MdClient(const MdClient&)            = delete;
    MdClient& operator=(const MdClient&) = delete;

    // Spawn the WS thread. Returns immediately. Reconnects on disconnect
    // with exponential backoff.
    void start();
    // Stop the WS thread and close the connection.
    void stop() noexcept;

    bool connected() const noexcept { return ws_.connected(); }

    class Impl;
private:
    void thread_main();
    void subscribe_all();
    void dispatch_frame(const std::string& json);
    void emit(const Event& e) { if (cfg_.sink) cfg_.sink(e); }

    Config                  cfg_;
    ws::WsClient            ws_;
    std::thread             worker_;
    std::atomic<bool>       stop_{false};
    std::unique_ptr<Impl>   impl_;       // running book mirror
};

} // namespace gb::venue::hlnative
