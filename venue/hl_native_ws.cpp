// venue/hl_native_ws.cpp — TLS WebSocket over OpenSSL. Minimal RFC 6455.

#include "hl_native_ws.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

#include <sys/socket.h>
#include <sys/time.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

namespace gb::venue::ws {

struct TlsConn {
    SSL_CTX* ctx = nullptr;
    BIO*     bio = nullptr;
    SSL*     ssl = nullptr;
    ~TlsConn() {
        if (bio) BIO_free_all(bio);
        if (ctx) SSL_CTX_free(ctx);
    }
};

namespace {

constexpr std::size_t kMaxFrameBytes = 1u << 20;   // 1 MiB

const char kWsAccept[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";  // RFC 6455

std::string base64(const std::uint8_t* data, std::size_t len) {
    static const char kT[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3) {
        std::uint32_t n = data[i] << 16;
        if (i + 1 < len) n |= data[i + 1] << 8;
        if (i + 2 < len) n |= data[i + 2];
        out.push_back(kT[(n >> 18) & 63]);
        out.push_back(kT[(n >> 12) & 63]);
        out.push_back((i + 1 < len) ? kT[(n >> 6) & 63] : '=');
        out.push_back((i + 2 < len) ? kT[n & 63]        : '=');
    }
    return out;
}

std::string sha1_b64(const std::string& s) {
    std::uint8_t md[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(s.data()), s.size(), md);
    return base64(md, SHA_DIGEST_LENGTH);
}

std::string random_key_b64() {
    std::uint8_t k[16];
    std::random_device rd;
    for (auto& b : k) b = static_cast<std::uint8_t>(rd());
    return base64(k, 16);
}

std::string openssl_err() {
    char buf[256] = {};
    unsigned long e = ERR_get_error();
    if (e == 0) return "(no openssl error)";
    ERR_error_string_n(e, buf, sizeof(buf));
    return std::string(buf);
}

} // namespace

WsClient::WsClient()  : tls_(std::make_unique<TlsConn>()) {}
WsClient::~WsClient() { close(); }

bool WsClient::connect(const std::string& host,
                        const std::string& port,
                        const std::string& path) {
    // ---- TLS setup
    SSL_library_init();
    SSL_load_error_strings();
    OpenSSL_add_all_algorithms();

    tls_->ctx = SSL_CTX_new(TLS_client_method());
    if (!tls_->ctx) { set_err("SSL_CTX_new: " + openssl_err()); return false; }
    SSL_CTX_set_min_proto_version(tls_->ctx, TLS1_2_VERSION);
    // Use system trust store; on macOS we rely on /etc/ssl/cert.pem.
    SSL_CTX_set_default_verify_paths(tls_->ctx);

    tls_->bio = BIO_new_ssl_connect(tls_->ctx);
    if (!tls_->bio) { set_err("BIO_new_ssl_connect: " + openssl_err()); return false; }
    BIO_get_ssl(tls_->bio, &tls_->ssl);
    if (!tls_->ssl) { set_err("BIO_get_ssl: " + openssl_err()); return false; }
    SSL_set_mode(tls_->ssl, SSL_MODE_AUTO_RETRY);
    SSL_set_tlsext_host_name(tls_->ssl, host.c_str());

    // SNI / hostname check
    X509_VERIFY_PARAM* vp = SSL_get0_param(tls_->ssl);
    X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    X509_VERIFY_PARAM_set1_host(vp, host.c_str(), 0);
    SSL_set_verify(tls_->ssl, SSL_VERIFY_PEER, nullptr);

    BIO_set_conn_hostname(tls_->bio, (host + ":" + port).c_str());
    if (BIO_do_connect(tls_->bio) <= 0) {
        set_err("connect " + host + ":" + port + " failed: " + openssl_err());
        return false;
    }
    if (BIO_do_handshake(tls_->bio) <= 0) {
        set_err("TLS handshake failed: " + openssl_err());
        return false;
    }

    // ---- WebSocket upgrade
    std::string key = random_key_b64();
    std::string req;
    req += "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + key + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n\r\n";
    if (BIO_write(tls_->bio, req.data(), static_cast<int>(req.size()))
        != static_cast<int>(req.size())) {
        set_err("upgrade write failed: " + openssl_err());
        return false;
    }

    // Read HTTP response header (up to \r\n\r\n) then verify status + accept.
    std::string hdr;
    while (hdr.size() < 8192 && hdr.find("\r\n\r\n") == std::string::npos) {
        char b[1024];
        int n = BIO_read(tls_->bio, b, sizeof(b));
        if (n <= 0) { set_err("upgrade read failed"); return false; }
        hdr.append(b, b + n);
    }
    if (hdr.compare(0, 12, "HTTP/1.1 101") != 0) {
        set_err("upgrade rejected: " + hdr.substr(0, std::min<std::size_t>(120, hdr.size())));
        return false;
    }
    const std::string want = sha1_b64(key + kWsAccept);
    if (hdr.find(want) == std::string::npos) {
        set_err("bad Sec-WebSocket-Accept");
        return false;
    }
    // Socket recv timeout so an idle stream (e.g. the order/userFills WS with no
    // fills) wakes recv_text periodically to send a keepalive ping instead of
    // sitting until HL drops the connection (~60s). MD survives on its own
    // because book frames arrive constantly; the user stream can go quiet.
    int fd = -1;
    if (BIO_get_fd(tls_->bio, &fd) >= 0 && fd >= 0) {
        struct timeval tv{};
        tv.tv_sec = 20;   // < HL's ~60s idle close; we ping well before that
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    connected_ = true;
    set_err("");
    return true;
}

bool WsClient::write_n(const std::uint8_t* buf, std::size_t n) {
    while (n) {
        int w = BIO_write(tls_->bio, buf, static_cast<int>(n));
        if (w <= 0) { connected_ = false; return false; }
        buf += w; n -= static_cast<std::size_t>(w);
    }
    return true;
}

bool WsClient::read_n(std::uint8_t* buf, std::size_t n) {
    timed_out_ = false;
    while (n) {
        int r = BIO_read(tls_->bio, buf, static_cast<int>(n));
        if (r <= 0) {
            // Distinguish an idle socket recv-timeout (retryable) from a real
            // disconnect. On timeout we keep the connection and let the caller
            // send a keepalive ping; on a hard error we drop it.
            if (BIO_should_retry(tls_->bio)) timed_out_ = true;
            else                             connected_ = false;
            return false;
        }
        buf += r; n -= static_cast<std::size_t>(r);
    }
    return true;
}

// Build & send a single masked frame (FIN=1).
bool WsClient::send_frame(std::uint8_t opcode,
                            const std::uint8_t* data, std::size_t len) {
    if (!connected_) return false;
    std::vector<std::uint8_t> hdr;
    hdr.reserve(16);
    hdr.push_back(0x80 | (opcode & 0x0f));   // FIN | opcode
    // Payload-len with mask bit set (clients MUST mask).
    if (len < 126) {
        hdr.push_back(0x80 | static_cast<std::uint8_t>(len));
    } else if (len <= 0xffff) {
        hdr.push_back(0x80 | 126);
        hdr.push_back(static_cast<std::uint8_t>((len >> 8) & 0xff));
        hdr.push_back(static_cast<std::uint8_t>(len & 0xff));
    } else {
        hdr.push_back(0x80 | 127);
        for (int i = 7; i >= 0; --i)
            hdr.push_back(static_cast<std::uint8_t>((len >> (i * 8)) & 0xff));
    }
    std::uint8_t mask[4];
    static thread_local std::mt19937 rng{std::random_device{}()};
    for (int i = 0; i < 4; ++i) mask[i] = static_cast<std::uint8_t>(rng() & 0xff);
    hdr.insert(hdr.end(), mask, mask + 4);
    if (!write_n(hdr.data(), hdr.size())) return false;

    // Masked payload — write in chunks to avoid copying the whole thing.
    constexpr std::size_t kChunk = 8192;
    std::vector<std::uint8_t> chunk(kChunk);
    for (std::size_t off = 0; off < len; off += kChunk) {
        std::size_t take = std::min(kChunk, len - off);
        for (std::size_t i = 0; i < take; ++i)
            chunk[i] = data[off + i] ^ mask[(off + i) & 3];
        if (!write_n(chunk.data(), take)) return false;
    }
    return true;
}

bool WsClient::send_text(std::string_view payload) {
    return send_frame(0x1, reinterpret_cast<const std::uint8_t*>(payload.data()),
                       payload.size());
}

// Receive a frame, returning its opcode + payload. Handles unmasking.
bool WsClient::recv_frame(std::uint8_t& opcode, std::string& payload) {
    payload.clear();
    std::uint8_t h[2];
    // Reading the 2-byte header is the only point we're at a clean frame
    // boundary; an idle timeout here is safe to treat as a keepalive tick.
    if (!read_n(h, 2)) { frame_boundary_timeout_ = timed_out_; return false; }
    frame_boundary_timeout_ = false;
    // const bool fin     = (h[0] & 0x80) != 0;
    opcode             = h[0] & 0x0f;
    const bool masked  = (h[1] & 0x80) != 0;
    std::uint64_t len  = h[1] & 0x7f;
    if (len == 126) {
        std::uint8_t ext[2];
        if (!read_n(ext, 2)) return false;
        len = (std::uint64_t(ext[0]) << 8) | ext[1];
    } else if (len == 127) {
        std::uint8_t ext[8];
        if (!read_n(ext, 8)) return false;
        len = 0;
        for (int i = 0; i < 8; ++i) len = (len << 8) | ext[i];
    }
    if (len > kMaxFrameBytes) { set_err("frame too big"); return false; }

    std::uint8_t mask[4] = {};
    if (masked && !read_n(mask, 4)) return false;

    payload.resize(static_cast<std::size_t>(len));
    if (len && !read_n(reinterpret_cast<std::uint8_t*>(payload.data()),
                        static_cast<std::size_t>(len))) return false;
    if (masked) {
        for (std::size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<char>(static_cast<std::uint8_t>(payload[i]) ^ mask[i & 3]);
    }
    return true;
}

bool WsClient::recv_text(std::string& out) {
    while (connected_) {
        std::uint8_t op;
        std::string buf;
        if (!recv_frame(op, buf)) {
            // Idle socket recv-timeout at a frame boundary: send HL's app-level
            // keepalive ping and keep the connection (server replies pong).
            if (frame_boundary_timeout_ && connected_) {
                send_text(R"({"method":"ping"})");
                continue;
            }
            return false;
        }
        switch (op) {
            case 0x0:   // continuation (not supported here)
            case 0x1:   // text
                out = std::move(buf);
                return true;
            case 0x2:   // binary — HL doesn't send these for MD
                out = std::move(buf);
                return true;
            case 0x8:   // close
                connected_ = false;
                set_err("server sent CLOSE");
                return false;
            case 0x9:   // ping
                send_frame(0xA, reinterpret_cast<const std::uint8_t*>(buf.data()),
                            buf.size());
                continue;
            case 0xA:   // pong
                continue;
            default:
                set_err("unknown WS opcode");
                connected_ = false;
                return false;
        }
    }
    return false;
}

void WsClient::close() noexcept {
    if (!connected_) return;
    connected_ = false;
    std::uint8_t empty[] = {0x03, 0xe8};   // close code 1000 ("normal")
    send_frame(0x8, empty, sizeof(empty));
    if (tls_->ssl) SSL_shutdown(tls_->ssl);
}

} // namespace gb::venue::ws
