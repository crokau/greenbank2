// venue/risex_native_user.cpp — RISEx private WS channels.

#include "risex_native_user.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "../core/log.hpp"
#include "hl_signer.hpp"               // hex helpers
#include "third_party/mini_json.hpp"

namespace gb::venue::risex {

namespace {

std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
        system_clock::now().time_since_epoch()).count();
}

std::uint64_t now_secs() noexcept {
    using namespace std::chrono;
    return static_cast<std::uint64_t>(
        duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
}

double parse_decimal(const mj::Value& v, double dflt = 0.0) noexcept {
    if (v.is_string()) { try { return std::stod(v.as_string()); } catch (...) {} }
    if (v.is_number()) { try { return v.as_double();          } catch (...) {} }
    return dflt;
}

std::uint64_t parse_u64(const mj::Value& v) noexcept {
    if (v.is_string()) { try { return std::stoull(v.as_string()); } catch (...) { return 0; } }
    if (v.is_number()) { try { return static_cast<std::uint64_t>(v.as_int64()); } catch (...) { return 0; } }
    return 0;
}

std::int64_t parse_i64(const mj::Value& v) noexcept {
    if (v.is_string()) { try { return std::stoll(v.as_string()); } catch (...) { return 0; } }
    if (v.is_number()) { try { return v.as_int64(); } catch (...) { return 0; } }
    return 0;
}

std::string lc(std::string_view s) {
    std::string o; o.reserve(s.size());
    for (char c : s) o.push_back((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
    return o;
}

std::string hex_addr(const Bytes20& a) {
    return gb::venue::hlsign::hex_encode(std::span<const std::uint8_t>(a));
}

} // namespace

UserClient::UserClient(Config cfg) : cfg_(std::move(cfg)) {}
UserClient::~UserClient() { stop(); }

const UserClient::MarketRef*
UserClient::lookup_market(std::uint64_t mid) const noexcept {
    for (const auto& m : cfg_.markets) if (m.market_id == mid) return &m;
    return nullptr;
}

std::uint64_t UserClient::resting_for(std::string_view composite) const noexcept {
    std::string key = lc(composite);
    std::lock_guard lk(cache_mu_);
    auto it = resting_cache_.find(key);
    return (it == resting_cache_.end()) ? 0 : it->second;
}

void UserClient::cache_put(std::string composite, std::uint64_t resting) {
    std::lock_guard lk(cache_mu_);
    resting_cache_[lc(composite)] = resting;
}

void UserClient::cache_drop(const std::string& composite) {
    std::lock_guard lk(cache_mu_);
    resting_cache_.erase(lc(composite));
}

void UserClient::start() {
    stop_ = false;
    worker_ = std::thread([this] { thread_main(); });
}

void UserClient::stop() noexcept {
    stop_ = true;
    ws_.close();
    if (worker_.joinable()) worker_.join();
}

void UserClient::thread_main() {
    ws_.set_keepalive_payload(R"({"op":"ping"})");
    int backoff_ms = 500;
    while (!stop_) {
        authed_ = false;
        if (!ws_.connect(cfg_.host, cfg_.port, cfg_.path)) {
            GB_LOG_WARN("venue",
                "risex_native_user connect to %s:%s%s failed: %s; retry in %dms",
                cfg_.host.c_str(), cfg_.port.c_str(), cfg_.path.c_str(),
                ws_.last_error().c_str(), backoff_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, 30'000);
            continue;
        }
        backoff_ms = 500;
        if (!authenticate()) {
            GB_LOG_WARN("venue", "risex_native_user auth failed; reconnecting");
            ws_.close();
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }
        subscribe_all();
        std::string buf;
        while (!stop_ && ws_.recv_text(buf)) {
            try { dispatch_frame(buf); }
            catch (const std::exception& e) {
                std::fprintf(stderr, "[risex_native_user] parse: %s on %.*s\n",
                              e.what(), std::min<int>(160, (int)buf.size()), buf.data());
            }
        }
        std::fprintf(stderr, "[user] recv loop EXITED, ws_err=%s\n",
                      ws_.last_error().c_str());
    }
}

bool UserClient::authenticate() {
    WsAuthRequest r{};
    r.signer = cfg_.signer_addr;
    r.nonce  = now_secs();

    const auto sig = sign_ws_auth(cfg_.domain, r, cfg_.signer_priv);
    std::array<std::uint8_t, 65> rsv{};
    std::memcpy(rsv.data(),      sig.r.data(), 32);
    std::memcpy(rsv.data() + 32, sig.s.data(), 32);
    rsv[64] = sig.v;
    // WS auth wants 0x-prefixed hex (the REST permits use base64 — different
    // endpoints, different conventions). Verified against ws.rise.trade.
    const std::string sig_hex = gb::venue::hlsign::hex_encode(
        std::span<const std::uint8_t>(rsv));

    std::ostringstream o;
    o << R"({"method":"auth","params":{)"
      << R"("account":")" << hex_addr(cfg_.account)     << R"(",)"
      << R"("signer":")"  << hex_addr(cfg_.signer_addr) << R"(",)"
      << R"("message":")" << WS_AUTH_MESSAGE            << R"(",)"
      << R"("nonce":)"    << r.nonce                    << R"(,)"
      << R"("signature":")" << sig_hex                  << R"("}})";
    if (!ws_.send_text(o.str())) return false;

    // Server replies with {"method":"auth","status":"success",...} on accept,
    // {"method":"auth","status":"error",...} on reject.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    std::string buf;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!ws_.recv_text(buf)) return false;
        try {
            auto v = mj::parse(buf);
            const std::string method = v["method"].is_string() ? v["method"].as_string() : "";
            const std::string status = v["status"].is_string() ? v["status"].as_string() : "";
            if (method == "auth" && status == "success") {
                authed_ = true;
                std::fprintf(stderr, "[risex_native_user] AUTHED\n");
                return true;
            }
            if (method == "auth" && status == "error") {
                std::fprintf(stderr, "[risex_native_user] auth REJECTED: %s\n",
                              buf.c_str());
                return false;
            }
        } catch (...) {}
    }
    std::fprintf(stderr, "[risex_native_user] auth timeout\n");
    return false;
}

void UserClient::subscribe_all() {
    std::string ids = "[";
    for (std::size_t i = 0; i < cfg_.markets.size(); ++i) {
        if (i) ids.push_back(',');
        ids += std::to_string(cfg_.markets[i].market_id);
    }
    ids.push_back(']');
    std::fprintf(stderr, "[user] subscribing orders+fills market_ids=%s\n", ids.c_str());
    ws_.send_text(R"({"method":"subscribe","params":{"channel":"orders","market_ids":)" + ids + R"(}})");
    ws_.send_text(R"({"method":"subscribe","params":{"channel":"fills","market_ids":)"  + ids + R"(}})");
    std::fprintf(stderr, "[user] subscribes sent, entering recv loop\n");
}

void UserClient::dispatch_frame(const std::string& json) {
    // DEBUG: every frame's first 240 chars (helps catch the actual fills/
    // orders push format vs the subscribe ack).
    static thread_local int dbg_n = 0;
    ++dbg_n;
    if (dbg_n <= 30 || (dbg_n % 50) == 0) {
        std::fprintf(stderr, "[user-frame #%d] %.240s\n", dbg_n, json.c_str());
    }
    auto v = mj::parse(json);
    if (!v.is_object()) return;
    const std::string ch = v["channel"].is_string() ? v["channel"].as_string() : "";

    // ---- orders channel: maintain resting-id cache, emit Ack events ----
    if (ch == "orders") {
        const std::string type = v["type"].is_string() ? v["type"].as_string() : "";
        const auto& data = v["data"];

        auto handle_one = [&](const mj::Value& o) {
            // Field names per /v1/orders/open: order_id (composite hex),
            // wide_order_id, resting_order_id, status. The orders-channel
            // snapshot uses the same shape.
            const std::string composite = o["order_id"].is_string()
                ? o["order_id"].as_string() : "";
            const std::uint64_t resting = parse_u64(o["resting_order_id"]);
            const std::string status = o["status"].is_string()
                ? o["status"].as_string() : "";
            const std::uint64_t mid = parse_u64(o["market_id"]);
            const MarketRef* m = lookup_market(mid);

            if (composite.empty()) return;

            // Open/working: populate cache.
            if (resting != 0 &&
                (status.find("OPEN") != std::string::npos ||
                 status.empty())) {
                cache_put(composite, resting);
            }
            // Cancelled / filled / expired: drop from cache.
            if (status.find("CANCEL") != std::string::npos ||
                status.find("FILLED") != std::string::npos ||
                status.find("EXPIRE") != std::string::npos ||
                status.find("REJECT") != std::string::npos) {
                cache_drop(composite);
            }

            // Emit an Ack for state transitions on subscribed markets.
            if (m && !status.empty()) {
                Ack a;
                a.ts        = TsNs{now_ns()};
                a.mkt       = m->id;
                a.oid       = OrderId{resting};
                a.client_id = 0;
                if      (status.find("OPEN")    != std::string::npos) a.state = AckState::Resting;
                else if (status.find("CANCEL")  != std::string::npos) a.state = AckState::Cancel;
                else if (status.find("FILLED")  != std::string::npos) a.state = AckState::Filled;
                else if (status.find("EXPIRE")  != std::string::npos) a.state = AckState::Cancel;
                else if (status.find("REJECT")  != std::string::npos) a.state = AckState::Reject;
                emit(Event{a});
            }
        };

        if (type == "snapshot" && data.is_array()) {
            for (std::size_t i = 0; i < data.size(); ++i) handle_one(data[i]);
        } else if (data.is_object()) {
            handle_one(data);
        }
        return;
    }

    // ---- fills channel: emit Fill events ----
    if (ch == "fills") {
        const auto& data = v["data"];
        if (!data.is_object()) return;
        // market_id may be at top level OR inside data (the trades channel
        // had this same quirk on RISEx — top-level wins). Try both.
        std::uint64_t mid = parse_u64(v["market_id"]);
        if (mid == 0) mid = parse_u64(data["market_id"]);
        const MarketRef* m = lookup_market(mid);
        if (!m) {
            std::fprintf(stderr, "[risex_native_user] fill skipped: mid=%llu not in markets list\n",
                          static_cast<unsigned long long>(mid));
            return;
        }
        std::fprintf(stderr, "[risex_native_user] FILL received mid=%llu\n",
                      static_cast<unsigned long long>(mid));

        const double px  = parse_decimal(data["price"]);
        const double sz  = parse_decimal(data["size"]);
        const double fee = parse_decimal(data["fee"]);
        const std::string side_s   = data["side"].is_string() ? data["side"].as_string() : "";
        const std::string liq      = data["liquidity_indicator"].is_string()
                                       ? data["liquidity_indicator"].as_string() : "";
        const std::int64_t time_ns = parse_i64(data["time"]);
        const std::uint64_t oid    = parse_u64(data["order_id"]);

        Fill f;
        f.ts        = TsNs{time_ns ? time_ns : now_ns()};
        f.mkt       = m->id;
        f.oid       = OrderId{oid};
        f.client_id = 0;
        f.price     = Ticks{static_cast<std::int64_t>(std::llround(px / m->step_price))};
        f.qty       = Lots {static_cast<std::int64_t>(std::llround(sz / m->step_size))};
        f.side      = (side_s == "BUY") ? gb::Side::Bid : gb::Side::Ask;
        f.maker     = (liq   == "MAKER");
        f.fee_usd   = fee;
        emit(Event{f});
        return;
    }
}

} // namespace gb::venue::risex
