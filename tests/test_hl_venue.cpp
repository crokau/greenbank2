// tests/test_hl_venue.cpp — HyperliquidVenue with socketpair() fake gateway.
//
// We can't bring up real .md.sock / .oe.sock pairs in a unit test, so we
// build the venue object then surgically replace its file descriptors with
// the read ends of socketpair(2). The test side keeps the write ends and
// injects framed records, then asserts the venue emits the right Events.
//
// Critical assertion: submit(OrderIntent) MUST NOT emit a Fill. That was
// v1's phantom-fill regression and the entire point of v2's live-venue
// rewrite. We also verify that a real Fill arrives only when we push a
// TAG_FILL record over the OE socket.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../venue/hl_venue.hpp"
#include "../venue/wire.hpp"
#include "test_harness.hpp"

using namespace gb;
namespace w = gb::venue::wire;

namespace {

// Hand-make a HyperliquidVenue without going through its constructor (which
// would attempt to connect real sockets). We achieve this via a friend-class
// shim that re-implements the minimal init the test needs.
//
// Simpler approach: bind/listen on a real AF_UNIX socket pair using
// socketpair(); since HyperliquidVenue::connect_unix uses ::connect, we
// instead start a tiny accept-loop server in a thread that hands the
// connected fd back to the test.
//
// Even simpler: just use socketpair(2) to build the (md_test, md_venue) and
// (oe_test, oe_venue) fd pairs, then construct a HyperliquidVenue Config
// pointed at a never-resolved path — and inject the fds via a back-door
// constructor we add for tests. The non-test ctor stays the source of truth
// for "real" connect logic.
//
// The chosen path: expose a small `__test_make_with_fds(...)` helper in this
// .cpp that bypasses the connect, but lives behind a TEST guard. We don't
// want to pollute the header, so we use a sibling free function with the
// same private-member access via a friend declaration. To keep this
// strictly self-contained, the test uses a different approach: it sets up a
// minimal accept-server, then constructs HyperliquidVenue against the
// server's path. This exercises the real connect path.

struct AcceptServer {
    std::string path_prefix;
    int         md_listen = -1;
    int         oe_listen = -1;
    int         md_conn   = -1;
    int         oe_conn   = -1;
    std::thread accept_thread;
    std::atomic<bool> ready{false};

    AcceptServer() {
        path_prefix = std::string("/tmp/gb2_hl_test_") +
            std::to_string(::getpid()) + "_" +
            std::to_string(std::chrono::steady_clock::now()
                .time_since_epoch().count());

        md_listen = listen_at(path_prefix + ".md.sock");
        oe_listen = listen_at(path_prefix + ".oe.sock");

        accept_thread = std::thread([this] {
            md_conn = ::accept(md_listen, nullptr, nullptr);
            oe_conn = ::accept(oe_listen, nullptr, nullptr);
            ready = true;
        });
    }

    ~AcceptServer() {
        if (accept_thread.joinable()) accept_thread.join();
        if (md_listen >= 0) ::close(md_listen);
        if (oe_listen >= 0) ::close(oe_listen);
        if (md_conn   >= 0) ::close(md_conn);
        if (oe_conn   >= 0) ::close(oe_conn);
        ::unlink((path_prefix + ".md.sock").c_str());
        ::unlink((path_prefix + ".oe.sock").c_str());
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

    // Wait up to ~1s for both sides to accept.
    void wait_ready() {
        for (int i = 0; i < 200 && !ready.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
};

template <class Rec>
void push_record(int fd, std::uint8_t tag, const Rec& r) {
    std::uint8_t hdr = tag;
    ::write(fd, &hdr, 1);
    ::write(fd, &r,   sizeof(r));
}

} // namespace

void run_hl_venue() {
    // ---- 1. Round-trip: push TRADE on MD, expect Trade event
    {
        AcceptServer srv;

        venue::HyperliquidVenue::Config cfg;
        cfg.heartbeat_ns = 50LL * 1'000'000;   // 50 ms
        venue::HyperliquidVenue::MarketSpec m;
        m.id            = MarketId{0};
        m.symbol        = "TEST";
        m.socket_prefix = srv.path_prefix;
        m.tick_size     = 1.0;
        m.lot_size      = 1.0;
        cfg.markets.push_back(std::move(m));

        venue::HyperliquidVenue vn(std::move(cfg));
        srv.wait_ready();

        std::atomic<bool> saw_trade{false};
        std::atomic<bool> saw_phantom_fill{false};

        std::thread runner([&] {
            auto cb = [&](const Event& e) {
                if (std::holds_alternative<Trade>(e)) saw_trade = true;
                if (std::holds_alternative<Fill>(e))  saw_phantom_fill = true;
                if (saw_trade.load()) {
                    // Stop the loop by submitting nothing and shutting down.
                }
            };
            vn.run(cb);
        });

        // Push one trade through the MD socket from the test side.
        w::TradeRec t{};
        t.recv_ts_ns  = 1'000;
        t.price_ticks = 100;
        t.qty_lots    = 5;
        t.id          = 1;
        t.aggressor   = 1;
        push_record(srv.md_conn, w::TAG_TRADE, t);

        // Submit an OrderIntent — the venue MUST NOT manufacture a Fill.
        OrderIntent oi;
        oi.ts = TsNs{1}; oi.mkt = MarketId{0};
        oi.type = OrderType::Market; oi.side = Side::Bid;
        oi.qty = Lots{1}; oi.client_id = 42;
        vn.submit(Action{oi});

        // Give the venue ~150ms to process, then shut down.
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        vn.shutdown();
        // Close the test-side sockets so any read_exact in the venue returns
        // EOF and the run loop falls out.
        ::close(srv.md_conn); srv.md_conn = -1;
        ::close(srv.oe_conn); srv.oe_conn = -1;
        runner.join();

        GB_REQUIRE(saw_trade.load());
        GB_REQUIRE(!saw_phantom_fill.load());   // THE phantom-fill guard
    }

    // ---- 2. Real fill arriving over OE produces a Fill event
    {
        AcceptServer srv;
        venue::HyperliquidVenue::Config cfg;
        cfg.heartbeat_ns = 50LL * 1'000'000;
        venue::HyperliquidVenue::MarketSpec m;
        m.id = MarketId{0}; m.symbol = "T";
        m.socket_prefix = srv.path_prefix;
        m.tick_size = 1.0; m.lot_size = 1.0;
        cfg.markets.push_back(std::move(m));

        venue::HyperliquidVenue vn(std::move(cfg));
        srv.wait_ready();

        std::atomic<int> n_fills{0};
        std::atomic<bool> done{false};

        std::thread runner([&] {
            auto cb = [&](const Event& e) {
                if (std::holds_alternative<Fill>(e)) ++n_fills;
            };
            vn.run(cb);
            done = true;
        });

        w::FillRec fr{};
        fr.ts_ns       = 5'000;
        fr.order_id    = 7;
        fr.market      = 0;
        fr.side        = 0;
        fr.price_ticks = 100;
        fr.qty_lots    = 1;
        fr.was_maker   = 0;
        fr.fee_usd     = 0.0;
        push_record(srv.oe_conn, w::TAG_FILL, fr);

        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        vn.shutdown();
        ::close(srv.md_conn); srv.md_conn = -1;
        ::close(srv.oe_conn); srv.oe_conn = -1;
        runner.join();

        GB_REQUIRE_EQ(n_fills.load(), 1);
    }

    // ---- 3. submit(OrderIntent) writes the right bytes on the OE socket
    {
        AcceptServer srv;
        venue::HyperliquidVenue::Config cfg;
        cfg.heartbeat_ns = 1'000LL * 1'000'000;
        venue::HyperliquidVenue::MarketSpec m;
        m.id = MarketId{0}; m.symbol = "X";
        m.socket_prefix = srv.path_prefix;
        m.tick_size = 1.0; m.lot_size = 1.0;
        cfg.markets.push_back(std::move(m));

        venue::HyperliquidVenue vn(std::move(cfg));
        srv.wait_ready();

        OrderIntent oi;
        oi.ts        = TsNs{777};
        oi.mkt       = MarketId{0};
        oi.type      = OrderType::Limit;
        oi.side      = Side::Ask;
        oi.qty       = Lots{4};
        oi.price     = Ticks{12345};
        oi.client_id = 33;
        vn.submit(Action{oi});

        // Read back from the OE socket and verify.
        std::uint8_t tag = 0;
        GB_REQUIRE_EQ(::read(srv.oe_conn, &tag, 1), ssize_t(1));
        GB_REQUIRE_EQ(unsigned(tag), unsigned(w::TAG_ORDER_INTENT));
        w::OrderIntentRec r{};
        ssize_t got = 0;
        while (got < static_cast<ssize_t>(sizeof(r))) {
            ssize_t n = ::read(srv.oe_conn,
                                reinterpret_cast<char*>(&r) + got,
                                sizeof(r) - got);
            if (n <= 0) break;
            got += n;
        }
        GB_REQUIRE_EQ(got, ssize_t(sizeof(r)));
        GB_REQUIRE_EQ(r.intent_id,      std::uint64_t(33));
        GB_REQUIRE_EQ(r.market,         std::uint32_t(0));
        GB_REQUIRE_EQ(unsigned(r.kind), 0u);
        GB_REQUIRE_EQ(unsigned(r.side), 1u);
        GB_REQUIRE_EQ(r.qty_lots,       std::int64_t(4));
        GB_REQUIRE_EQ(r.price_ticks,    std::int64_t(12345));

        // Make sure shutdown works cleanly.
        vn.shutdown();
        ::close(srv.md_conn); srv.md_conn = -1;
        ::close(srv.oe_conn); srv.oe_conn = -1;
    }
}
