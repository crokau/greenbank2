// venue/hl_native_oe.hpp — HL order-execution adapter (signed REST POST).
//
// One OeClient per process. Holds the wallet credentials, an action-counter,
// and a libcurl handle. `submit(OrderIntent)` blocks until the REST round-trip
// completes, parses the response, and emits an Ack (Reject or Resting/Filled)
// via the sink. Fills come back on the user-events WS stream which this
// adapter also subscribes to so the strategy gets a complete lifecycle view.
//
// The CRITICAL invariant: a `Fill` Event is ONLY emitted when HL's user-events
// WS frame reports an actual fill. We never synthesise one from the REST
// response alone — that was v1's phantom-fill bug.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "hl_native_ws.hpp"

namespace gb::venue::hlnative {

struct OeMarket {
    MarketId    id{};
    std::string symbol;     // HL coin name (e.g. "BTC")
    int         asset_idx;  // HL universe index (per /info `meta` call); see runbook
    int         sz_decimals;
    int         px_decimals;
    double      tick_size = 1.0;
    double      lot_size  = 1.0;
};

class OeClient {
public:
    using Sink = std::function<void(const Event&)>;

    struct Config {
        std::string             rest_host = "api.hyperliquid.xyz";
        std::string             rest_path = "/exchange";
        std::string             ws_host   = "api.hyperliquid.xyz";
        std::string             ws_port   = "443";
        std::string             ws_path   = "/ws";
        std::string             priv_hex;        // 0x-prefixed 32-byte hex
        std::string             addr_hex;        // 0x-prefixed 20-byte wallet hex
        bool                    is_mainnet = true;   // source="a" if true, "b" if testnet
        bool                    no_trade   = false;  // paper mode: sign+log, never POST, never fill
        bool                    post_only  = false;  // limit orders use ALO (post-only) not GTC
        std::vector<OeMarket>   markets;
        Sink                    sink;
        // Pace exchange submissions to reduce bursts. A zero interval
        // disables local pacing for tests and paper trading.
        std::int64_t            submit_min_interval_ns = 0;
        // ---- HL builder code (#A9). When builder_address is non-empty, every
        // order action carries a top-level {"builder":{"b":<addr>,"f":<fee>}}.
        // fee is in TENTHS OF A BASIS POINT (HL convention): 25 = 2.5 bps. The
        // account must have approveBuilderFee'd this builder for >= that fee
        // first (one-time, done off-band). builder_address MUST be lowercase —
        // the signed action hash is case-sensitive and the SDK lowercases it.
        std::string             builder_address;       // "" = no builder code
        int                     builder_fee_tenths_bps = 0;
    };

    explicit OeClient(Config cfg);
    ~OeClient();
    OeClient(const OeClient&)            = delete;
    OeClient& operator=(const OeClient&) = delete;

    // Start the userEvents WS subscription thread. REST is on-demand only.
    void start();
    void stop() noexcept;

    // Synchronous REST submit. Encodes the action, signs, POSTs, parses the
    // ACK, emits an `Ack` event via the sink. Returns the HL-assigned order
    // id (0 if rejected).
    std::uint64_t submit(const OrderIntent& oi);

    // Cancel by venue order id. Emits an Ack.
    bool cancel(const Cancel& c);

    // Bulk cancel ALL orders this OE has seen Resting acks for. Sends one
    // signed action with all (asset, oid) pairs in the cancels[] array.
    // Called from the venue's shutdown() path so leftover orders on the
    // exchange don't persist after the bot exits. Best-effort: HL will
    // silently no-op for oids already filled/cancelled.
    void cancel_all_open();

    // Snapshot of exchange-side account state, fetched by polling
    // /info clearinghouseState. All fields zero when the poll fails.
    // Compare exchange balances, orders and positions against local state
    // on every heartbeat. A fill without a resting acknowledgement can
    // otherwise leave an open position invisible to the strategy.
    struct PositionRow {
        std::string  coin;             // HL coin name including dex prefix
        double       szi      = 0.0;   // signed size (positive=long)
        double       entry_px = 0.0;
    };
    struct AccountSnapshot {
        bool   valid = false;
        double account_value_usd      = 0.0;   // total mtm incl. unrealized
        double margin_used_usd        = 0.0;
        double withdrawable_usd       = 0.0;
        std::int64_t ts_ns            = 0;     // when we received it
        int          open_orders_count = 0;
        std::vector<PositionRow> positions;
    };
    // Synchronous /info POSTs (clearinghouseState perps + spot + dex=xyz,
    // openOrders, positions inline in clearinghouseState). Serialized via
    // http_mu_; 5 s curl timeout. Returns invalid snapshot on any error.
    AccountSnapshot poll_account_state() noexcept;

    bool connected() const noexcept;

private:
    void thread_main();
    void subscribe_user_events();
    void dispatch_ws_frame(const std::string& json);

    Config                              cfg_;
    ws::WsClient                        user_ws_;
    std::thread                         worker_;
    std::atomic<bool>                   stop_{false};
    std::mutex                          http_mu_;          // serialize curl handle
    void*                               curl_ = nullptr;   // CURL* opaque
    // Adaptive rate-limit backoff. Set when an HL response indicates rate-
    // limit exhaustion ("Too many"/"rate limit"/"exceeded"). submit() short-
    // circuits any attempt before this wall-clock ns and emits a Reject ack
    // so the strategy can reason about the cycle (don't keep retrying). The
    // backoff doubles up to a cap on consecutive throttle hits; resets on
    // the next clean submit.
    std::atomic<std::int64_t>           next_ok_submit_ns_{0};
    std::atomic<int>                    consecutive_rl_hits_{0};
    // Pre-emptive submit-pacing: timestamp of the last actual /exchange POST.
    // Used by the cfg_.submit_min_interval_ns gate to space submits below
    // HL's silent rate-limit cap. Distinct from next_ok_submit_ns_ which is
    // the REACTIVE backoff (set only after a rate-limit reject).
    std::atomic<std::int64_t>           last_submit_ns_{0};
    std::array<std::uint8_t, 32>        priv_{};
    std::array<std::uint8_t, 20>        addr_{};
    std::atomic<std::uint64_t>          next_cloid_{1};
    std::atomic<std::uint64_t>          no_trade_oid_{1};   // synthetic oids in paper mode
    std::unordered_set<std::uint64_t>   seen_fill_tids_;    // dedup fills across userEvents/userFills (WS thread only)
    // Open orders tracked for cancel_all_open(). Keyed by oid → asset_idx.
    // Populated on Resting ack, cleared on Cancel ack or full Fill.
    std::mutex                          open_mu_;
    std::unordered_map<std::uint64_t,std::uint32_t> open_orders_;
};

} // namespace gb::venue::hlnative
