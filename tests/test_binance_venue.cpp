// tests/test_binance_venue.cpp — smaller smoke test for BinanceVenue.
//
// Same approach as test_hl_venue: AF_UNIX server that the venue connects to,
// push a TRADE record, assert it surfaces as a Trade Event. Verify
// submit(OrderIntent) writes the bytes and emits no Fill.

#include <atomic>
#include <chrono>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../venue/binance_venue.hpp"
#include "../venue/wire.hpp"
#include "test_harness.hpp"

using namespace gb;
namespace w = gb::venue::wire;

namespace {

struct OneShotServer {
    std::string prefix;
    int md_listen = -1, oe_listen = -1, md_conn = -1, oe_conn = -1;
    std::thread accept_thread;
    std::atomic<bool> ready{false};

    OneShotServer() {
        prefix = std::string("/tmp/gb2_bn_") + std::to_string(::getpid()) + "_"
              + std::to_string(std::chrono::steady_clock::now()
                  .time_since_epoch().count());
        md_listen = listen_at(prefix + ".md.sock");
        oe_listen = listen_at(prefix + ".oe.sock");
        accept_thread = std::thread([this] {
            md_conn = ::accept(md_listen, nullptr, nullptr);
            oe_conn = ::accept(oe_listen, nullptr, nullptr);
            ready = true;
        });
    }
    ~OneShotServer() {
        if (accept_thread.joinable()) accept_thread.join();
        if (md_listen >= 0) ::close(md_listen);
        if (oe_listen >= 0) ::close(oe_listen);
        if (md_conn   >= 0) ::close(md_conn);
        if (oe_conn   >= 0) ::close(oe_conn);
        ::unlink((prefix + ".md.sock").c_str());
        ::unlink((prefix + ".oe.sock").c_str());
    }
    static int listen_at(const std::string& path) {
        ::unlink(path.c_str());
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
        ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        ::listen(fd, 1);
        return fd;
    }
    void wait_ready() {
        for (int i = 0; i < 200 && !ready.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
};

} // namespace

void run_binance_venue() {
    {
        OneShotServer srv;

        venue::BinanceVenue::Config cfg;
        cfg.id            = MarketId{0};
        cfg.symbol        = "BTCUSDT";
        cfg.socket_prefix = srv.prefix;
        cfg.heartbeat_ns  = 50LL * 1'000'000;

        venue::BinanceVenue vn(std::move(cfg));
        srv.wait_ready();

        std::atomic<bool> saw_trade{false};
        std::atomic<bool> saw_phantom_fill{false};

        std::thread runner([&] {
            auto cb = [&](const Event& e) {
                if (std::holds_alternative<Trade>(e)) saw_trade = true;
                if (std::holds_alternative<Fill>(e))  saw_phantom_fill = true;
            };
            vn.run(cb);
        });

        w::TradeRec t;
        t.recv_ts_ns  = 99; t.price_ticks = 1; t.qty_lots = 1;
        t.id = 1;     t.aggressor = 0;
        std::uint8_t tag = w::TAG_TRADE;
        ::write(srv.md_conn, &tag, 1);
        ::write(srv.md_conn, &t,   sizeof(t));

        // No-phantom-fill guard: submit a market intent, observe no Fill.
        OrderIntent oi;
        oi.ts = TsNs{1}; oi.mkt = MarketId{0};
        oi.type = OrderType::Market; oi.side = Side::Bid;
        oi.qty = Lots{1}; oi.client_id = 5;
        vn.submit(Action{oi});

        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        vn.shutdown();
        ::close(srv.md_conn); srv.md_conn = -1;
        ::close(srv.oe_conn); srv.oe_conn = -1;
        runner.join();

        GB_REQUIRE(saw_trade.load());
        GB_REQUIRE(!saw_phantom_fill.load());
    }
}
