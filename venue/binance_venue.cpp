// greenbank2/venue/binance_venue.cpp — single-market gateway venue.
//
// Trimmed cousin of hl_venue.cpp. Same poll loop shape, two sockets instead
// of 2N. Same no-phantom-fill rule.

#include "binance_venue.hpp"

#include <chrono>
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
    std::string msg = "BinanceVenue: failed to connect ";
    msg += kind;
    msg += " socket at ";
    msg += path;
    msg += " (errno=";
    msg += std::to_string(err);
    msg += "). Start gateway/gateway.py first.";
    throw std::runtime_error(msg);
}

} // namespace

BinanceVenue::BinanceVenue(Config cfg) : cfg_(std::move(cfg)) {
    const std::string md_path = cfg_.socket_prefix + ".md.sock";
    const std::string oe_path = cfg_.socket_prefix + ".oe.sock";
    md_fd_ = sockio::connect_unix(md_path);
    if (md_fd_ < 0) fail_socket("MD", md_path, errno);
    oe_fd_ = sockio::connect_unix(oe_path);
    if (oe_fd_ < 0) {
        ::close(md_fd_); md_fd_ = -1;
        fail_socket("OE", oe_path, errno);
    }

    wake_ = sockio::make_self_pipe();
    if (!wake_.valid()) {
        ::close(md_fd_); md_fd_ = -1;
        ::close(oe_fd_); oe_fd_ = -1;
        throw std::runtime_error("BinanceVenue: pipe() failed");
    }

    if (cfg_.record_to.has_value()) {
        Recorder::SymbolSpec spec{cfg_.symbol, cfg_.tick_size, cfg_.lot_size};
        recorder_.emplace(*cfg_.record_to,
                            std::span<const Recorder::SymbolSpec>(&spec, 1));
    }
}

BinanceVenue::~BinanceVenue() {
    shutdown();
    if (md_fd_ >= 0) { ::close(md_fd_); md_fd_ = -1; }
    if (oe_fd_ >= 0) { ::close(oe_fd_); oe_fd_ = -1; }
}

void BinanceVenue::shutdown() noexcept {
    if (shutting_down_) return;
    shutting_down_ = true;
    wake_.wake();
    wake_.close();
    if (recorder_) recorder_->close();
}

void BinanceVenue::emit_event(const Event& e) {
    if (recorder_) recorder_->record(e);
    if (handler_)  handler_(handler_ctx_, e);
}

void BinanceVenue::on_record(std::uint8_t tag,
                                std::span<const std::byte> payload) {
    if (tag == wire::TAG_HEARTBEAT) return;
    auto ev = wire::decode(tag, payload, cfg_.id);
    if (!ev) return;
    emit_event(*ev);
}

void BinanceVenue::submit(const Action& a) {
    if (oe_fd_ < 0) return;
    const std::uint32_t client_id = std::visit([](const auto& x) noexcept -> std::uint32_t {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, OrderIntent>) return x.client_id;
        else                                            return 0u;
    }, a);
    std::byte buf[1 + sizeof(wire::OrderIntentRec)];
    const std::size_t n = wire::encode(a, client_id,
                                          std::span<std::byte>(buf, sizeof(buf)));
    if (n == 0) return;
    (void)sockio::write_frame(oe_fd_, std::span<const std::byte>(buf, n));
}

void BinanceVenue::run_dispatch() {
    pollfd pfds[3];
    pfds[0] = {md_fd_,  POLLIN, 0};
    pfds[1] = {oe_fd_,  POLLIN, 0};
    pfds[2] = {wake_.rd, POLLIN, 0};

    std::vector<std::byte> buf;
    buf.reserve(64);

    std::int64_t last_hb_ns = now_ns();

    while (!shutting_down_) {
        const std::int64_t now = now_ns();
        const std::int64_t since_hb = now - last_hb_ns;
        const std::int64_t until_next = cfg_.heartbeat_ns - since_hb;
        const int timeout_ms = (until_next <= 0) ? 0
            : static_cast<int>((until_next / 1'000'000) + 1);

        int rc = ::poll(pfds, 3, timeout_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (now_ns() - last_hb_ns >= cfg_.heartbeat_ns) {
            last_hb_ns = now_ns();
            Tick t{TsNs{last_hb_ns}};
            emit_event(Event{t});
        }

        if (rc == 0) continue;

        bool eof_seen = false;
        for (int i = 0; i < 2; ++i) {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                int fd = (i == 0) ? md_fd_ : oe_fd_;
                int tag = sockio::read_frame(fd, buf);
                if (tag < 0) { eof_seen = true; continue; }
                on_record(static_cast<std::uint8_t>(tag),
                           std::span<const std::byte>(buf.data(), buf.size()));
            }
        }

        if (pfds[2].revents & POLLIN) {
            char drop[64];
            (void)::read(wake_.rd, drop, sizeof(drop));
        }

        if (eof_seen) break;
    }

    if (recorder_) recorder_->flush();
}

} // namespace gb::venue
