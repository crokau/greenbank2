// venue/hl_price_watch.hpp — minimal HL BBO subscriber for cross-venue use.
//
// Single coin (BTC by default). Runs a WS thread; exposes the latest bid/ask
// mid as atomic int64 (ticks × 100 for sub-cent precision) plus a recv ts.
// Other strategies (e.g. volume_generator_rise) hold a non-owning const* and
// consult it during their decision loop to detect HL/RISEx divergence.
//
// NOT integrated into the Event stream — too noisy and orthogonal to the
// owning venue. Pure side-channel.
//
// Reliability: a watchdog thread force-closes the WS if no frames arrive for
// `stall_timeout_ms` (default 30 s). The outer thread_main loop then
// reconnects + resubscribes. Without this, hl_native_ws::recv_text() can sit
// inside BIO_read indefinitely if the socket receive timeout never fires.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>

#include "hl_native_ws.hpp"

namespace gb::venue::hlwatch {

class HlPriceWatch {
public:
    struct Config {
        std::string host = "api.hyperliquid.xyz";
        std::string port = "443";
        std::string path = "/ws";
        std::string coin = "BTC";
        int         stall_timeout_ms = 30'000;   // close+reconnect if idle this long
    };

    explicit HlPriceWatch(Config cfg);
    ~HlPriceWatch();
    HlPriceWatch(const HlPriceWatch&)            = delete;
    HlPriceWatch& operator=(const HlPriceWatch&) = delete;

    void start();
    void stop() noexcept;

    // Latest top-of-book bid/ask in USD × 100 (cents). 0 = not yet received.
    std::int64_t bid_cents()  const noexcept { return bid_cents_.load(std::memory_order_relaxed); }
    std::int64_t ask_cents()  const noexcept { return ask_cents_.load(std::memory_order_relaxed); }
    std::int64_t mid_cents()  const noexcept {
        const auto b = bid_cents_.load(std::memory_order_relaxed);
        const auto a = ask_cents_.load(std::memory_order_relaxed);
        return (b && a) ? ((b + a) / 2) : 0;
    }
    // Last update wall-clock ns. 0 = no data yet.
    std::int64_t last_update_ns() const noexcept {
        return last_update_ns_.load(std::memory_order_relaxed);
    }

    bool connected() const noexcept { return ws_.connected(); }

private:
    void thread_main();
    void watchdog_main();
    void dispatch_frame(const std::string& json);

    Config                       cfg_;
    ws::WsClient                 ws_;
    std::thread                  worker_;
    std::thread                  watchdog_;
    std::atomic<bool>            stop_{false};
    std::atomic<std::int64_t>    bid_cents_{0};
    std::atomic<std::int64_t>    ask_cents_{0};
    std::atomic<std::int64_t>    last_update_ns_{0};
    std::atomic<std::int64_t>    last_frame_ns_{0};
    std::atomic<std::uint64_t>   frame_count_{0};
};

} // namespace gb::venue::hlwatch
