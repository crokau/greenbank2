// tools/risex_md_smoke/main.cpp — connect to RISEx testnet WS, print a
// few orderbook + trade events as Event structs. Proves the MD path works
// end-to-end (WS connect → subscribe → JSON parse → Event emit).
//
// Run:
//   ./build/default/risex_md_smoke [seconds=8] [market_id=1]
//
// Hits: wss://ws.testnet.rise.trade/ws (BTC/USDC by default).

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>

#include "../../core/event.hpp"
#include "../../venue/recorder.hpp"
#include "../../venue/risex_native_md.hpp"

using namespace gb;
using namespace gb::venue;

namespace {

std::atomic<int> n_trades{0};
std::atomic<int> n_bookdiffs{0};
std::atomic<int> n_snapshots{0};

void on_event(const Event& e) {
    std::visit([](auto const& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Trade>) {
            const int n = ++n_trades;
            if (n <= 5) {
                std::fprintf(stderr,
                    "[TRADE]   mkt=%u  px=%lld  qty=%lld  aggr=%s  recv=%lld  exch=%lld  id=%llu\n",
                    x.mkt.v,
                    static_cast<long long>(x.price.v),
                    static_cast<long long>(x.qty.v),
                    x.aggressor == Side::Bid ? "Bid" : "Ask",
                    static_cast<long long>(x.recv_ts.v),
                    static_cast<long long>(x.exchange_ts.v),
                    static_cast<unsigned long long>(x.id));
            }
        } else if constexpr (std::is_same_v<T, BookSnapshot>) {
            const int n = ++n_snapshots;
            std::fprintf(stderr,
                "[SNAP %d]  mkt=%u  bids=%zu  asks=%zu  ts=%lld",
                n, x.mkt.v, x.bids.size(), x.asks.size(),
                static_cast<long long>(x.ts.v));
            if (!x.bids.empty()) std::fprintf(stderr,
                "  top_bid=(px=%lld, qty=%lld)",
                static_cast<long long>(x.bids.back().price.v),
                static_cast<long long>(x.bids.back().qty.v));
            if (!x.asks.empty()) std::fprintf(stderr,
                "  top_ask=(px=%lld, qty=%lld)",
                static_cast<long long>(x.asks.front().price.v),
                static_cast<long long>(x.asks.front().qty.v));
            std::fprintf(stderr, "\n");
        } else if constexpr (std::is_same_v<T, BookDiff>) {
            const int n = ++n_bookdiffs;
            if (n <= 10) {
                std::fprintf(stderr,
                    "[DIFF]    mkt=%u  side=%s  px=%lld  qty=%lld  recv=%lld  exch=%lld\n",
                    x.mkt.v,
                    x.side == Side::Bid ? "Bid" : "Ask",
                    static_cast<long long>(x.price.v),
                    static_cast<long long>(x.qty.v),
                    static_cast<long long>(x.recv_ts.v),
                    static_cast<long long>(x.exchange_ts.v));
            }
        }
        // Catch-all so std::visit's exhaustiveness check is satisfied.
        else { (void)x; }
    }, e);
}

} // namespace

int main(int argc, char** argv) {
    int seconds = 8;
    std::uint64_t market_id = 1;
    std::string  record_root;     // optional: when set, also write .gbn

    // Backward-compatible positional args: [seconds] [market_id]; plus
    // optional --record-root DIR for canonical-format recording.
    int positional = 0;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        if (a == "--record-root" && i + 1 < argc) { record_root = argv[++i]; }
        else if (positional == 0) { seconds   = std::atoi(argv[i]); ++positional; }
        else if (positional == 1) { market_id = std::strtoull(argv[i], nullptr, 10); ++positional; }
    }

    const double step_size  = (market_id == 1) ? 0.000001 : 0.001;
    const double step_price = (market_id == 1) ? 0.1      : 0.01;

    // Optional Recorder: writes one .gbn per channel per symbol, same schema
    // as the live HL MdClient records via the standard Recorder pipeline.
    std::optional<venue::Recorder> rec;
    std::mutex                     rec_mu;
    if (!record_root.empty()) {
        std::filesystem::create_directories(record_root);
        const std::string sym    = (market_id == 1) ? "BTC"
                                    : "MKT_" + std::to_string(market_id);
        const std::string prefix = record_root + "/" + sym;
        std::array<venue::Recorder::SymbolSpec, 1> specs{
            venue::Recorder::SymbolSpec{sym, step_price, step_size}};
        rec.emplace(prefix, std::span<const venue::Recorder::SymbolSpec>(specs));
        std::fprintf(stderr, "[smoke] recording → %s.{trades,book,meta,lifecycle}.gbn\n",
                      prefix.c_str());
    }

    risex::MdClient::Config cfg;
    const char* ws_host_env = std::getenv("RISEX_WS_HOST");
    cfg.host = (ws_host_env && *ws_host_env) ? ws_host_env : "ws.rise.trade";
    cfg.port = "443";
    cfg.path = "/ws";
    cfg.markets = {{
        .id         = MarketId{0},
        .market_id  = market_id,
        .step_size  = step_size,
        .step_price = step_price,
    }};
    cfg.sink = [&](const Event& e) {
        on_event(e);
        if (rec) {
            std::lock_guard<std::mutex> g(rec_mu);
            rec->record(e);
        }
    };

    risex::MdClient md(std::move(cfg));
    md.start();

    std::fprintf(stderr, "[smoke] running for %d s on market_id=%llu …\n",
                  seconds, static_cast<unsigned long long>(market_id));
    std::this_thread::sleep_for(std::chrono::seconds(seconds));
    md.stop();

    std::fprintf(stderr,
        "\n[smoke] totals: snapshots=%d  bookdiffs=%d  trades=%d\n",
        n_snapshots.load(), n_bookdiffs.load(), n_trades.load());

    return (n_snapshots.load() > 0 || n_bookdiffs.load() > 0) ? 0 : 1;
}
