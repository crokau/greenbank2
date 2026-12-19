// venue/hl_native_ws.hpp — minimal TLS WebSocket client over OpenSSL.
//
// Scope: just enough of RFC 6455 to talk to HL.
//   - Opening handshake: HTTP/1.1 Upgrade + base64(SHA-1("...")) accept check.
//   - Frames: text + ping/pong + close. Server frames are never masked; client
//     frames MUST be masked. Continuation frames are NOT supported (HL sends
//     each JSON message as a single frame).
//   - Max frame: 1 MB. HL frames are << 100 KB in practice.
//
// API:
//     WsClient c;
//     c.connect("api.hyperliquid.xyz", "443", "/ws");
//     c.send_text(R"({"method":"subscribe",...})");
//     std::string msg;
//     while (c.recv_text(msg)) { handle(msg); }
//     c.close();
//
// Blocking. The native venue runs the recv loop on a dedicated thread.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace gb::venue::ws {

struct TlsConn;   // hidden in .cpp; owns BIO* / SSL*

class WsClient {
public:
    WsClient();
    ~WsClient();
    WsClient(const WsClient&)            = delete;
    WsClient& operator=(const WsClient&) = delete;

    // Establish TLS + HTTP-Upgrade handshake. Returns false on any error;
    // call last_error() for detail. host = "api.hyperliquid.xyz", port = "443",
    // path = "/ws".
    bool connect(const std::string& host,
                 const std::string& port,
                 const std::string& path);

    // Send a single text frame (UTF-8 JSON). Returns false on disconnect.
    bool send_text(std::string_view payload);

    // Block until a complete text frame arrives. Returns false on close /
    // error. Out-of-band ping/pong/close frames are handled internally.
    bool recv_text(std::string& out);

    // Best-effort close (sends CLOSE frame, then SSL_shutdown + close).
    void close() noexcept;

    bool connected() const noexcept { return connected_; }
    const std::string& last_error() const noexcept { return err_; }

    // App-level keepalive payload sent on idle recv-timeout. Defaults to
    // HL's `{"method":"ping"}`; RISEx uses `{"op":"ping"}`.
    void set_keepalive_payload(std::string s) { keepalive_payload_ = std::move(s); }

private:
    bool send_frame(std::uint8_t opcode, const std::uint8_t* data, std::size_t len);
    bool recv_frame(std::uint8_t& opcode, std::string& payload);
    bool read_n(std::uint8_t* buf, std::size_t n);
    bool write_n(const std::uint8_t* buf, std::size_t n);
    void set_err(const std::string& s) { err_ = s; }

    std::unique_ptr<TlsConn>      tls_;
    std::atomic<bool>             connected_{false};
    std::string                   err_;
    bool                          timed_out_ = false;             // last read hit the socket recv timeout
    bool                          frame_boundary_timeout_ = false; // idle timeout AT a frame boundary (safe to keepalive)
    std::string                   keepalive_payload_ = R"({"method":"ping"})";
};

} // namespace gb::venue::ws
