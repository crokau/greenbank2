// venue/risex_native_venue.hpp — pure-C++ RISEx Venue.
//
// Combines MdClient (orderbook + trades) + OeClient (REST place/cancel,
// signing, bitmap-nonce) + UserClient (WS orders/fills, resting-id cache)
// + Recorder (optional .gbn dump).
//
// Phantom-fill invariant: submit() only POSTs the signed action; a Fill
// Event is emitted ONLY when an actual fill arrives on the user-channel.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "recorder.hpp"
#include "risex_native_md.hpp"
#include "risex_native_oe.hpp"
#include "risex_native_user.hpp"

namespace gb::venue::risex {

class RisexNativeVenue {
public:
    struct MarketSpec {
        MarketId      id;
        std::string   symbol;               // for Recorder filename
        std::uint64_t market_id;            // RISEx numeric
        double        step_size;
        double        step_price;
        double        min_order_size = 0.0; // optional pre-trade size check
    };

    struct Config {
        std::vector<MarketSpec>     markets;
        std::string                 account_hex;
        std::string                 signer_priv_hex;
        std::string                 signer_addr_hex;
        std::string                 rest_host = "api.rise.trade";
        std::string                 ws_host   = "ws.rise.trade";
        bool                        no_trade  = false;
        bool                        post_only = false;
        std::optional<std::string>  record_to;
        std::int64_t                heartbeat_ns = 1'000'000'000LL;
    };

    static constexpr std::string_view name() noexcept { return "risex_native"; }

    explicit RisexNativeVenue(Config cfg);
    ~RisexNativeVenue();
    RisexNativeVenue(const RisexNativeVenue&)            = delete;
    RisexNativeVenue& operator=(const RisexNativeVenue&) = delete;

    // Venue concept.
    void submit(const Action& a);
    void shutdown() noexcept;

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

private:
    void enqueue(const Event& e);
    void run_dispatch();
    void heartbeat_loop();
    const MarketSpec* lookup_by_mkt(MarketId m) const noexcept;
    const MarketSpec* lookup_by_market_id(std::uint64_t m) const noexcept;

    Config                          cfg_;
    std::unique_ptr<OeClient>       oe_;
    std::unique_ptr<MdClient>       md_;
    std::unique_ptr<UserClient>     user_;
    std::optional<Recorder>         rec_;

    // Composite order_id ↔ resting_order_id ↔ MarketId+client_id bookkeeping.
    // We get composite + resting from REST place response; UserClient also
    // populates its own resting-id cache from WS orders channel. We keep a
    // reverse map (OrderId.v = resting_id → composite_oid_hex) so that
    // Action::Cancel{oid} can resolve back to the REST cancel body.
    struct OrderRec {
        std::string   composite_oid;
        std::uint64_t market_id;
        std::uint32_t client_id;
        Ticks         price{};
        Lots          qty{};
        gb::Side      side{gb::Side::Bid};
    };
    std::mutex                                          oids_mu_;
    std::unordered_map<std::uint64_t, OrderRec>         resting_to_rec_;
    // Dedupe: oids we've already emitted a Fill for. Prevents double-emit
    // if the WS user-channel ever recovers and races the REST poller.
    std::unordered_set<std::uint64_t>                   filled_oids_;

    std::queue<Event>                                   q_;
    std::mutex                                          q_mu_;
    std::condition_variable                             q_cv_;

    std::thread                                         heartbeat_thr_;
    std::thread                                         poll_thr_;
    std::atomic<bool>                                   stop_{false};

    // REST poller: hits /v1/orders/open per market every ~1.5s, diffs against
    // resting_to_rec_, emits Fill+Filled-Ack for oids that have disappeared.
    // Required because the RISEx WS user-channel push is unreliable (recv loop
    // blocks after subscribe ACKs — verified live 2026-05-31). The poller is
    // the single source of truth for fill detection; WS Fills get deduped via
    // filled_oids_ in the venue sink.
    void poll_loop();

    // Type-erased handler.
    void (*handler_)(void*, const Event&) = nullptr;
    void*  handler_ctx_                   = nullptr;
};

} // namespace gb::venue::risex
