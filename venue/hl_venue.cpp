// greenbank2/venue/hl_venue.cpp — HyperliquidVenue implementation.
//
// poll() loop over 2N gateway sockets + 1 self-pipe wake fd. Per record:
//   1. read tag + payload via sockio::read_frame
//   2. wire::decode(tag, payload, market_id)
//   3. optional recorder_.record(event)
//   4. handler(event)
//
// Heartbeat: poll timeout is reduced when the next heartbeat tick is due so
// we emit Tick{ts=now()} on cadence even when sockets are silent.
//
// The CRITICAL invariant: a Fill is only ever emitted because a TAG_FILL
// arrived. There is no path that synthesises one. Tested in
// tests/test_hl_venue.cpp.

#include "hl_venue.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <stdexcept>
#include <unistd.h>

namespace gb::venue {

namespace {

std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
        steady_clock::now().time_since_epoch()).count();
}

[[noreturn]] void fail_socket(const std::string& kind,
                                const std::string& path, int err) {
    std::string msg = "HyperliquidVenue: failed to connect ";
    msg += kind;
    msg += " socket at ";
    msg += path;
    msg += " (errno=";
    msg += std::to_string(err);
    msg += "). Start the gateways first via scripts/v2_prod_basket_hl.sh.";
    throw std::runtime_error(msg);
}

} // namespace

HyperliquidVenue::HyperliquidVenue(Config cfg) : cfg_(std::move(cfg)) {
    if (cfg_.markets.empty()) {
        throw std::invalid_argument("HyperliquidVenue: no markets configured");
    }
    markets_.reserve(cfg_.markets.size());
    for (const auto& m : cfg_.markets) {
        PerMarket pm;
        pm.id     = m.id;
        pm.symbol = m.symbol;

        const std::string md_path = m.socket_prefix + ".md.sock";
        const std::string oe_path = m.socket_prefix + ".oe.sock";
        pm.md_fd = sockio::connect_unix(md_path);
        if (pm.md_fd < 0) fail_socket("MD", md_path, errno);
        pm.oe_fd = sockio::connect_unix(oe_path);
        if (pm.oe_fd < 0) {
            ::close(pm.md_fd);
            fail_socket("OE", oe_path, errno);
        }

        by_market_[m.id.v] = markets_.size();
        markets_.push_back(std::move(pm));
    }

    wake_ = sockio::make_self_pipe();
    if (!wake_.valid()) {
        for (auto& pm : markets_) {
            if (pm.md_fd >= 0) ::close(pm.md_fd);
            if (pm.oe_fd >= 0) ::close(pm.oe_fd);
        }
        throw std::runtime_error("HyperliquidVenue: pipe() failed");
    }

    if (cfg_.record_to.has_value()) {
        std::vector<Recorder::SymbolSpec> specs;
        specs.reserve(cfg_.markets.size());
        for (const auto& m : cfg_.markets) {
            specs.push_back({m.symbol, m.tick_size, m.lot_size});
        }
        recorder_.emplace(*cfg_.record_to, std::span<const Recorder::SymbolSpec>(specs));
    }
}

HyperliquidVenue::~HyperliquidVenue() {
    shutdown();
    for (auto& pm : markets_) {
        if (pm.md_fd >= 0) { ::close(pm.md_fd); pm.md_fd = -1; }
        if (pm.oe_fd >= 0) { ::close(pm.oe_fd); pm.oe_fd = -1; }
    }
}

void HyperliquidVenue::shutdown() noexcept {
    if (shutting_down_) return;
    shutting_down_ = true;
    wake_.wake();
    wake_.close();
    if (recorder_) recorder_->close();
}

void HyperliquidVenue::emit_event(const Event& e) {
    if (recorder_) recorder_->record(e);
    if (handler_)  handler_(handler_ctx_, e);
}

void HyperliquidVenue::on_md_record(PerMarket& pm, std::uint8_t tag,
                                       std::span<const std::byte> payload) {
    auto ev = wire::decode(tag, payload, pm.id);
    if (!ev) return;
    emit_event(*ev);
}

void HyperliquidVenue::on_oe_record(PerMarket& pm, std::uint8_t tag,
                                       std::span<const std::byte> payload) {
    if (tag == wire::TAG_HEARTBEAT) return;   // gateway liveness — ignore.
    auto ev = wire::decode(tag, payload, pm.id);
    if (!ev) return;
    emit_event(*ev);
}

void HyperliquidVenue::submit(const Action& a) {
    const MarketId mkt = std::visit([](const auto& x) noexcept {
        return x.mkt;
    }, a);
    const std::uint32_t client_id = std::visit([](const auto& x) noexcept -> std::uint32_t {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, OrderIntent>) return x.client_id;
        else                                            return 0u;
    }, a);

    auto it = by_market_.find(mkt.v);
    if (it == by_market_.end()) return;       // unknown market — drop silently
    auto& pm = markets_[it->second];
    if (pm.oe_fd < 0) return;

    std::byte buf[1 + sizeof(wire::OrderIntentRec)];
    const std::size_t n = wire::encode(a, client_id,
                                          std::span<std::byte>(buf, sizeof(buf)));
    if (n == 0) return;
    (void)sockio::write_frame(pm.oe_fd, std::span<const std::byte>(buf, n));
    // NOTE: we deliberately do NOT emit a Fill, Ack, or anything else here.
    // The strategy gets exactly what the gateway sends back. See
    // tests/test_hl_venue.cpp::no_phantom_fill_on_submit.
}

void HyperliquidVenue::run_dispatch() {
    const std::size_t N = markets_.size();
    std::vector<pollfd> pfds;
    pfds.reserve(2 * N + 1);

    auto rebuild_pfds = [&]() {
        pfds.clear();
        for (const auto& pm : markets_) {
            pfds.push_back({pm.md_fd, POLLIN, 0});
            pfds.push_back({pm.oe_fd, POLLIN, 0});
        }
        pfds.push_back({wake_.rd, POLLIN, 0});
    };
    rebuild_pfds();

    std::vector<std::byte> buf;
    buf.reserve(64);

    std::int64_t last_hb_ns = now_ns();

    while (!shutting_down_) {
        const std::int64_t now = now_ns();
        const std::int64_t since_hb = now - last_hb_ns;
        const std::int64_t until_next = cfg_.heartbeat_ns - since_hb;
        const int timeout_ms = (until_next <= 0)
            ? 0
            : static_cast<int>((until_next / 1'000'000) + 1);

        int rc = ::poll(pfds.data(), pfds.size(), timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        // Heartbeat tick if due.
        if (now_ns() - last_hb_ns >= cfg_.heartbeat_ns) {
            last_hb_ns = now_ns();
            Tick t{TsNs{last_hb_ns}};
            emit_event(Event{t});
        }

        if (rc == 0) continue;

        bool eof_seen = false;
        for (std::size_t i = 0; i < N; ++i) {
            // MD socket.
            auto& md_pfd = pfds[2 * i];
            if (md_pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
                int tag = sockio::read_frame(markets_[i].md_fd, buf);
                if (tag < 0) { eof_seen = true; continue; }
                on_md_record(markets_[i],
                              static_cast<std::uint8_t>(tag),
                              std::span<const std::byte>(buf.data(), buf.size()));
            }
            // OE socket.
            auto& oe_pfd = pfds[2 * i + 1];
            if (oe_pfd.revents & (POLLIN | POLLHUP | POLLERR)) {
                int tag = sockio::read_frame(markets_[i].oe_fd, buf);
                if (tag < 0) { eof_seen = true; continue; }
                on_oe_record(markets_[i],
                              static_cast<std::uint8_t>(tag),
                              std::span<const std::byte>(buf.data(), buf.size()));
            }
        }

        // Self-pipe wake — drain and exit if shutdown was requested.
        const auto& wake_pfd = pfds.back();
        if (wake_pfd.revents & POLLIN) {
            char drop[64];
            (void)::read(wake_.rd, drop, sizeof(drop));
        }

        if (eof_seen) break;
    }

    if (recorder_) recorder_->flush();
}

} // namespace gb::venue
