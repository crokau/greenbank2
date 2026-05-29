// venue/hl_native_venue.hpp — pure-C++ HL Venue (no Python gateway).
//
// Combines:
//   - MdClient   (WS subscriptions, JSON → Event)
//   - OeClient   (REST signed POST, user-events WS, signing via hl_signer)
//   - Recorder   (optional .gbn dump of every Event)
//   - heartbeat  (1 Hz Tick into the handler)
//
// Satisfies the `Venue` concept (core/concepts.hpp): run(handler), submit(Action),
// shutdown(), name().
//
// **Phantom-fill invariant**: submit() only POSTs the signed action to /exchange.
// A `Fill` Event is ONLY emitted when an actual fill arrives on the userEvents
// WS frame. No synthesis on dispatch.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "hl_native_md.hpp"
#include "hl_native_oe.hpp"
#include "recorder.hpp"

namespace gb::venue::hlnative {

class HyperliquidNativeVenue {
public:
    struct MarketSpec {
        MarketId    id{};
        std::string symbol;        // HL coin name, e.g. "BTC"
        int         asset_idx;     // HL universe index
        int         sz_decimals;
        int         px_decimals;
        double      tick_size = 1.0;
        double      lot_size  = 1.0;
    };

    struct Config {
        std::vector<MarketSpec>     markets;
        std::string                 priv_hex;     // 0x-prefixed 32-byte hex
        std::string                 addr_hex;     // 0x-prefixed wallet hex
        bool                        is_mainnet = true;
        bool                        no_trade   = false;  // paper mode: never POST orders
        bool                        post_only  = false;  // limit orders use ALO not GTC
        std::optional<std::string>  record_to;
        std::int64_t                heartbeat_ns = 1'000'000'000LL;   // 1 Hz
    };

    static constexpr std::string_view name() noexcept { return "hyperliquid_native"; }

    explicit HyperliquidNativeVenue(Config cfg);
    ~HyperliquidNativeVenue();
    HyperliquidNativeVenue(const HyperliquidNativeVenue&)            = delete;
    HyperliquidNativeVenue& operator=(const HyperliquidNativeVenue&) = delete;

    // Blocking. Drains the internal queue, dispatching to `handler` until
    // shutdown() is called. MD + OE threads run independently; this thread
    // is the single consumer.
    template <class H>
    void run(H& handler) {
        handler_     = +[](void* ctx, const Event& e) {
            (*static_cast<H*>(ctx))(e);
        };
        handler_ctx_ = static_cast<void*>(&handler);
        run_dispatch();
        handler_     = nullptr;
        handler_ctx_ = nullptr;
    }

    // Queue an Action for the OE thread. POST happens async (off the dispatch
    // thread); the resulting Ack arrives via the same Event queue.
    void submit(const Action& a);

    void shutdown() noexcept;

private:
    using HandlerFn = void (*)(void*, const Event&);

    void on_event(const Event& e);     // sink callback from md_/oe_
    void run_dispatch();
    void emit_now(const Event& e);

    Config                          cfg_;
    std::unique_ptr<MdClient>       md_;
    std::unique_ptr<OeClient>       oe_;
    std::optional<Recorder>         recorder_;

    std::mutex                      q_mu_;
    std::queue<Event>               q_;
    std::atomic<bool>               shutting_down_{false};
    HandlerFn                       handler_     = nullptr;
    void*                           handler_ctx_ = nullptr;

    std::int64_t                    last_hb_ns_  = 0;
};

} // namespace gb::venue::hlnative
