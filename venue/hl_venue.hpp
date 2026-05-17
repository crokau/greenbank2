// greenbank2/venue/hl_venue.hpp — Hyperliquid multi-market live Venue.
//
// One HyperliquidVenue owns N (market, gateway_socket_prefix) pairs. For each
// market it connects to:
//   <prefix>.md.sock   (gateway → venue: trades + book diffs + meta)
//   <prefix>.oe.sock   (bidirectional: order intents out, acks + fills in)
//
// run(handler) multiplexes 2N sockets with poll(), decodes each framed
// record via wire.hpp, optionally appends to a Recorder, and dispatches to
// the templated handler.
//
// **No phantom fills.** v1's LiveExecutor synthesized a zero-Fill on
// dispatch — that fired the strategy's bracket-exit logic against orders
// that never actually filled. v2 only ever emits a Fill when a TAG_FILL
// record genuinely arrives on the OE socket.
//
// submit(Action) encodes via wire.hpp and writes to the matching market's
// OE socket. Returns void; fills come back as async Events.
//
// Heartbeat: cfg.heartbeat_ns sets the cadence at which a Tick event is
// emitted regardless of socket activity. POMS uses this to drive 1-Hz
// audit-log heartbeats and time-based strategy logic.
//
// Construction fails fast (throws) if any expected socket isn't there — the
// orchestrator script is responsible for starting the gateways first.
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "recorder.hpp"
#include "socket_io.hpp"
#include "wire.hpp"

namespace gb::venue {

class HyperliquidVenue {
public:
    struct MarketSpec {
        MarketId    id{};
        std::string symbol;
        std::string socket_prefix;     // .md.sock and .oe.sock are appended
        double      tick_size = 1.0;
        double      lot_size  = 1.0;
    };

    struct Config {
        std::vector<MarketSpec>    markets;
        std::optional<std::string> record_to;
        std::int64_t               heartbeat_ns = 5LL * 1'000'000'000;
    };

    static constexpr std::string_view name() noexcept { return "hyperliquid"; }

    explicit HyperliquidVenue(Config cfg);
    ~HyperliquidVenue();

    HyperliquidVenue(const HyperliquidVenue&)            = delete;
    HyperliquidVenue& operator=(const HyperliquidVenue&) = delete;

    // Blocking. Returns when any socket EOFs or shutdown() is called.
    template <class H>
    void run(H& handler) {
        handler_       = +[](void* ctx, const Event& e) {
            (*static_cast<H*>(ctx))(e);
        };
        handler_ctx_   = static_cast<void*>(&handler);
        run_dispatch();
        handler_       = nullptr;
        handler_ctx_   = nullptr;
    }

    // Encode the action and write it to the matching market's OE socket.
    // For Cancel: routes by Cancel.mkt. Returns immediately; no synthesis.
    void submit(const Action& a);

    // Idempotent. Closes the self-pipe wake fd to break the poll loop.
    void shutdown() noexcept;

private:
    using HandlerFn = void (*)(void*, const Event&);

    struct PerMarket {
        MarketId    id{};
        std::string symbol;
        int         md_fd = -1;
        int         oe_fd = -1;
    };

    void run_dispatch();
    void on_md_record(PerMarket& pm, std::uint8_t tag,
                       std::span<const std::byte> payload);
    void on_oe_record(PerMarket& pm, std::uint8_t tag,
                       std::span<const std::byte> payload);
    void emit_event(const Event& e);

    Config                                          cfg_;
    std::vector<PerMarket>                          markets_;
    std::unordered_map<std::uint32_t, std::size_t>  by_market_;
    std::optional<Recorder>                         recorder_;
    sockio::SelfPipe                                wake_;
    HandlerFn                                       handler_     = nullptr;
    void*                                           handler_ctx_ = nullptr;
    bool                                            shutting_down_ = false;
};

} // namespace gb::venue
