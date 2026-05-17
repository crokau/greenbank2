// greenbank2/venue/binance_venue.hpp — Binance USDM single-market live Venue.
//
// Same gateway/wire contract as HyperliquidVenue (the gateway is venue-
// agnostic: it speaks the same TAG_TRADE / TAG_BOOK / TAG_FILL protocol
// regardless of which exchange it's adapting on the other side). The
// difference is that we run a single (MD, OE) socket pair instead of N.
//
// Binance is not in current prod use; kept compiling + tested so it's a
// one-flag switch when we want to flip it on.
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "recorder.hpp"
#include "socket_io.hpp"
#include "wire.hpp"

namespace gb::venue {

class BinanceVenue {
public:
    struct Config {
        MarketId                   id{};
        std::string                symbol;
        std::string                socket_prefix;
        double                     tick_size = 1.0;
        double                     lot_size  = 1.0;
        std::optional<std::string> record_to;
        std::int64_t               heartbeat_ns = 5LL * 1'000'000'000;
    };

    static constexpr std::string_view name() noexcept { return "binance"; }

    explicit BinanceVenue(Config cfg);
    ~BinanceVenue();

    BinanceVenue(const BinanceVenue&)            = delete;
    BinanceVenue& operator=(const BinanceVenue&) = delete;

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

    // Same no-phantom-fill guarantee as HyperliquidVenue: encode + write, no
    // local synthesis.
    void submit(const Action& a);
    void shutdown() noexcept;

private:
    using HandlerFn = void (*)(void*, const Event&);

    void run_dispatch();
    void on_record(std::uint8_t tag, std::span<const std::byte> payload);
    void emit_event(const Event& e);

    Config                  cfg_;
    int                     md_fd_ = -1;
    int                     oe_fd_ = -1;
    sockio::SelfPipe        wake_;
    std::optional<Recorder> recorder_;
    HandlerFn               handler_     = nullptr;
    void*                   handler_ctx_ = nullptr;
    bool                    shutting_down_ = false;
};

} // namespace gb::venue
