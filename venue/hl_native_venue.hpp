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
        // Account-state reconciliation: when > 0, the dispatch thread polls
        // /info clearinghouseState every account_poll_ns and logs the
        // exchange-side accountValue / margin_used. The strategy heartbeat
        // path compares this against POMS-internal MTM and screams when
        // they drift more than `account_drift_warn_usd` USD. 0 = disabled.
        std::int64_t                account_poll_ns        = 0;
        double                      account_drift_warn_usd = 10.0;
        // Pre-emptive submit pacing. See OeClient::Config::submit_min_interval_ns
        // — typical value 500 ms (= 500'000'000) for HL builder-dex to keep
        // below the ≤2/s account-wide silent cap. 0 = disabled.
        std::int64_t                submit_min_interval_ns = 0;
        // HL builder code (#A9). builder_address "" = disabled. fee is in tenths
        // of a bp (25 = 2.5 bps). Lowercased + forwarded to OeClient::Config.
        std::string                 builder_address;
        int                         builder_fee_tenths_bps = 0;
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

    // Live boot-seed: synchronously poll the exchange account and return a
    // "<idx>:<lots>:<entry_px>" CSV of current non-zero positions (mapped via
    // cfg_.markets symbol), suitable for --starting-positions so POMS comes up
    // holding the real position instead of flat (no orphan after a restart).
    // Empty when flat or the poll fails. Safe to call after construction (oe_
    // is started in the ctor); must be called before run().
    std::string seed_positions_csv();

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
    std::int64_t                    last_acct_poll_ns_ = 0;
};

} // namespace gb::venue::hlnative
