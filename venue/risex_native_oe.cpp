// venue/risex_native_oe.cpp — RISEx REST OE client (place/cancel + nonce mgmt).

#include "risex_native_oe.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>

#include <curl/curl.h>

#include "../core/log.hpp"
#include "hl_signer.hpp"               // hex helpers
#include "third_party/mini_json.hpp"

namespace gb::venue::risex {

// ---------------------------------------------------------------------------
// NonceTracker.
// ---------------------------------------------------------------------------
void NonceTracker::load(std::uint64_t anchor,
                         std::uint16_t next_index,
                         const std::array<std::uint8_t, 32>& bitmap) noexcept {
    std::lock_guard lk(mu_);
    anchor_     = anchor;
    bitmap_     = bitmap;
    next_index_ = next_index;
    stale_      = false;
}

void NonceTracker::invalidate() noexcept {
    std::lock_guard lk(mu_);
    stale_ = true;
}

std::pair<std::uint64_t, std::uint8_t> NonceTracker::reserve() {
    std::lock_guard lk(mu_);
    if (stale_) throw std::runtime_error("nonce state stale; refresh required");

    // Walk forward from next_index_ until we find a zero bit (free) or hit
    // 208 (anchor full → advance). Bit index → bitmap byte / bit:
    //   byte_idx = idx / 8, bit_in_byte = idx % 8.
    // Per docs, big-endian bitmap (`bit=1 consumed`).
    while (next_index_ < 208) {
        const std::uint16_t idx = next_index_;
        const std::uint8_t  byte = bitmap_[idx >> 3];
        const std::uint8_t  bit  = static_cast<std::uint8_t>(1u << (idx & 7));
        if ((byte & bit) == 0) {
            bitmap_[idx >> 3] = static_cast<std::uint8_t>(byte | bit);
            ++next_index_;
            return {anchor_, static_cast<std::uint8_t>(idx)};
        }
        ++next_index_;
    }

    // Anchor exhausted — advance, reset bitmap. We assume the API mints a
    // fresh empty bitmap for the next anchor (this matches the docs note:
    // "advance to nonce_anchor+1 with bitmap_index=0").
    ++anchor_;
    bitmap_.fill(0);
    next_index_   = 1;
    bitmap_[0] |= 0x01;
    return {anchor_, 0};
}

// ---------------------------------------------------------------------------
// Curl wrapper.
// ---------------------------------------------------------------------------
struct OeClient::Curl {
    CURL* h = nullptr;
    Curl() {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        h = curl_easy_init();
        if (!h) throw std::runtime_error("curl_easy_init failed");
        // HTTP/2 keepalive on Cloudflare-fronted hosts.
        curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
        curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(h, CURLOPT_TIMEOUT,   10L);
        curl_easy_setopt(h, CURLOPT_USERAGENT,
                          "gb2-risex/1.0 (libcurl)");
    }
    ~Curl() {
        if (h) curl_easy_cleanup(h);
    }
};

namespace {

std::size_t curl_write_cb(char* ptr, std::size_t size, std::size_t nmemb, void* ud) {
    auto* s = static_cast<std::string*>(ud);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

std::size_t curl_header_cb(char* buf, std::size_t size, std::size_t n, void* ud) {
    auto* s = static_cast<std::string*>(ud);
    s->append(buf, size * n);
    return size * n;
}

// Extract X-Address-Quota-{Remaining,Earned} from a capture buffer of HTTP
// headers; emit "[risex_oe] quota_remaining=… earned=…" to stderr.
void log_quota(const std::string& hdrs) {
    auto find_header = [&](std::string_view name) -> std::string {
        // Headers are case-insensitive per RFC; CF tends to lowercase them.
        for (std::size_t i = 0; i < hdrs.size(); ) {
            std::size_t e = hdrs.find('\n', i);
            if (e == std::string::npos) e = hdrs.size();
            std::string_view line(hdrs.data() + i, e - i);
            i = e + 1;
            if (line.size() < name.size() + 1) continue;
            bool match = true;
            for (std::size_t k = 0; k < name.size(); ++k) {
                char a = line[k]; char b = name[k];
                if (a >= 'A' && a <= 'Z') a = a - 'A' + 'a';
                if (b >= 'A' && b <= 'Z') b = b - 'A' + 'a';
                if (a != b) { match = false; break; }
            }
            if (!match) continue;
            std::size_t p = name.size();
            while (p < line.size() && (line[p] == ':' || line[p] == ' ' || line[p] == '\t')) ++p;
            std::string_view val = line.substr(p);
            while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' '))
                val.remove_suffix(1);
            return std::string(val);
        }
        return {};
    };
    std::string rem = find_header("X-Address-Quota-Remaining");
    std::string earn = find_header("X-Address-Quota-Earned");
    if (!rem.empty() || !earn.empty()) {
        std::fprintf(stderr, "[risex_oe] quota_remaining=%s earned=%s\n",
                      rem.empty() ? "?" : rem.c_str(),
                      earn.empty() ? "?" : earn.c_str());
    }
}

std::string hex_addr(const Bytes20& a) {
    return gb::venue::hlsign::hex_encode(std::span<const std::uint8_t>(a));
}

std::string hex_bytes(std::span<const std::uint8_t> b) {
    return gb::venue::hlsign::hex_encode(b);
}

// Standard base64 (RFC 4648) with `=` padding. The live RISEx /v1/orders/place
// `permit.signature` field is decoded as base64 — NOT hex as the docs example
// claims. Verified 2026-05-31: our hex chars `f3 78` were decoded server-side
// to bytes `7F 7E FC`, which is base64 of `f378` (f=31, 3=55, 7=59, 8=60).
std::string base64_encode(std::span<const std::uint8_t> data) {
    static const char kT[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (std::size_t i = 0; i < data.size(); i += 3) {
        std::uint32_t n = static_cast<std::uint32_t>(data[i]) << 16;
        if (i + 1 < data.size()) n |= static_cast<std::uint32_t>(data[i + 1]) << 8;
        if (i + 2 < data.size()) n |= static_cast<std::uint32_t>(data[i + 2]);
        out.push_back(kT[(n >> 18) & 63]);
        out.push_back(kT[(n >> 12) & 63]);
        out.push_back((i + 1 < data.size()) ? kT[(n >> 6) & 63] : '=');
        out.push_back((i + 2 < data.size()) ? kT[n & 63]        : '=');
    }
    return out;
}

bool do_get(CURL* h, const std::string& url, std::string& body, long& http_status) {
    body.clear();
    struct curl_slist* hdrs = curl_slist_append(nullptr, "Accept: application/json");
    curl_easy_setopt(h, CURLOPT_URL,            url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPGET,        1L);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,     hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION,  curl_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,      &body);
    // CRITICAL: clear the header callback that a previous do_post() may have
    // left pointing at a now-freed std::string. Without this, libcurl writes
    // response headers to dangling memory → heap corruption → eventual
    // double-free (tcache 2). Verified on RISEx NonceUsed retry path.
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, nullptr);
    curl_easy_setopt(h, CURLOPT_HEADERDATA,     nullptr);
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) {
        std::fprintf(stderr, "[risex_oe] GET %s: %s\n",
                      url.c_str(), curl_easy_strerror(rc));
        return false;
    }
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &http_status);
    return true;
}

bool do_post(CURL* h, const std::string& url, const std::string& body_str,
              std::string& resp, long& http_status, std::string* resp_hdrs = nullptr) {
    resp.clear();
    if (resp_hdrs) resp_hdrs->clear();
    struct curl_slist* hdrs = curl_slist_append(nullptr, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    curl_easy_setopt(h, CURLOPT_URL,            url.c_str());
    curl_easy_setopt(h, CURLOPT_POST,           1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS,     body_str.c_str());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE,  static_cast<long>(body_str.size()));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,     hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION,  curl_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,      &resp);
    if (resp_hdrs) {
        curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, curl_header_cb);
        curl_easy_setopt(h, CURLOPT_HEADERDATA,     resp_hdrs);
    } else {
        // Clear BOTH options. Setting only HEADERFUNCTION to nullptr leaves
        // HEADERDATA pointing at a previously-passed std::string that may now
        // be freed — libcurl's default handler then writes into freed memory.
        curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, nullptr);
        curl_easy_setopt(h, CURLOPT_HEADERDATA,     nullptr);
    }
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) {
        std::fprintf(stderr, "[risex_oe] POST %s: %s\n",
                      url.c_str(), curl_easy_strerror(rc));
        return false;
    }
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &http_status);
    return true;
}

// Parse a 0x-prefixed 20-byte address from a JSON string field.
Bytes20 parse_addr20(const mj::Value& v) {
    if (!v.is_string()) return Bytes20{};
    try { return gb::venue::hlsign::hex20(v.as_string()); } catch (...) { return Bytes20{}; }
}

// Parse server's bitmap hex (uint256 BE with LEADING ZEROS TRIMMED, e.g.
// "0x1fff...ff" for the low 119 bits set). We store little-endian so that
// NonceTracker can use `bitmap[idx>>3]` directly with `(1<<(idx&7))`.
std::array<std::uint8_t, 32> parse_bitmap32(const mj::Value& v) {
    std::array<std::uint8_t, 32> out{};
    if (!v.is_string()) return out;
    std::string_view s = v.as_string();
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s.remove_prefix(2);
    auto nyb = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + c - 'a';
        if (c >= 'A' && c <= 'F') return 10 + c - 'A';
        return -1;
    };
    // Left-pad with zeros to 64 hex chars (truncate from left if longer).
    std::string padded(64, '0');
    if (s.size() <= 64)
        std::memcpy(padded.data() + (64 - s.size()), s.data(), s.size());
    else
        std::memcpy(padded.data(), s.data() + (s.size() - 64), 64);
    // Parse 32 BE bytes, then byte-reverse into little-endian bitmap.
    for (int i = 0; i < 32; ++i) {
        int hi = nyb(padded[2*i]);
        int lo = nyb(padded[2*i + 1]);
        if (hi < 0 || lo < 0) return std::array<std::uint8_t, 32>{};
        out[31 - i] = static_cast<std::uint8_t>((hi << 4) | lo);
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// OeClient.
// ---------------------------------------------------------------------------
OeClient::OeClient(OeConfig cfg) : cfg_(std::move(cfg)), curl_(std::make_unique<Curl>()) {}
OeClient::~OeClient() = default;

std::uint32_t OeClient::now_secs() const noexcept {
    return static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

bool OeClient::fetch_domain() {
    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host
        + "/v1/auth/eip712-domain";
    std::string body; long status = 0;
    if (!do_get(curl_->h, url, body, status) || status != 200) {
        last_error_ = "fetch_domain: HTTP " + std::to_string(status) + " " + body;
        return false;
    }
    try {
        auto v = mj::parse(body);
        const auto& d = v["data"];
        if (!d.is_object()) { last_error_ = "fetch_domain: missing data"; return false; }
        domain_.name    = d["name"].is_string() ? d["name"].as_string() : "";
        domain_.version = d["version"].is_string() ? d["version"].as_string() : "";
        const std::string cid = d["chain_id"].is_string() ? d["chain_id"].as_string() : "0";
        domain_.chain_id = static_cast<std::uint64_t>(std::stoull(cid));
        domain_.verifying_contract = parse_addr20(d["verifying_contract"]);
    } catch (const std::exception& e) {
        last_error_ = std::string("fetch_domain parse: ") + e.what();
        return false;
    }
    GB_LOG_INFO("venue",
        "risex_oe: domain name=%s version=%s chainId=%llu vc=%s",
        domain_.name.c_str(), domain_.version.c_str(),
        static_cast<unsigned long long>(domain_.chain_id),
        hex_addr(domain_.verifying_contract).c_str());
    return true;
}

bool OeClient::fetch_nonce_state() {
    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host
        + "/v1/nonce-state/" + hex_addr(cfg_.account);
    std::string body; long status = 0;
    if (!do_get(curl_->h, url, body, status) || status != 200) {
        last_error_ = "fetch_nonce_state: HTTP " + std::to_string(status) + " " + body;
        return false;
    }
    try {
        auto v = mj::parse(body);
        const auto& d = v["data"];
        if (!d.is_object()) { last_error_ = "fetch_nonce_state: missing data"; return false; }
        const std::uint64_t anchor =
            d["nonce_anchor"].is_string()
                ? std::stoull(d["nonce_anchor"].as_string())
                : static_cast<std::uint64_t>(d["nonce_anchor"].as_int64());
        const std::uint16_t idx =
            d["current_bitmap_index"].is_number()
                ? static_cast<std::uint16_t>(d["current_bitmap_index"].as_int64())
                : 0;
        const auto bitmap = parse_bitmap32(d["bitmap"]);
        nonces_.load(anchor, idx, bitmap);
    } catch (const std::exception& e) {
        last_error_ = std::string("fetch_nonce_state parse: ") + e.what();
        return false;
    }
    return true;
}

bool OeClient::fetch_system_config() {
    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host
        + "/v1/system/config";
    std::string body; long status = 0;
    if (!do_get(curl_->h, url, body, status) || status != 200) {
        last_error_ = "fetch_system_config: HTTP " + std::to_string(status) + " " + body;
        return false;
    }
    try {
        auto v = mj::parse(body);
        const auto& a = v["data"]["addresses"];
        if (!a.is_object()) { last_error_ = "fetch_system_config: missing addresses"; return false; }
        // V3 target preference: router > orders_manager > perps_manager (per
        // risex-client ExchangeClient.init()).
        const mj::Value* pick = nullptr;
        if      (a["router"].is_string())          pick = &a["router"];
        else if (a["orders_manager"].is_string())  pick = &a["orders_manager"];
        else if (a["perps_manager"].is_string())   pick = &a["perps_manager"];
        if (!pick) { last_error_ = "fetch_system_config: no router/orders_manager/perps_manager"; return false; }
        target_ = gb::venue::hlsign::hex20(pick->as_string());
    } catch (const std::exception& e) {
        last_error_ = std::string("fetch_system_config parse: ") + e.what();
        return false;
    }
    GB_LOG_INFO("venue", "risex_oe: V3 target=%s",
                 hex_addr(target_).c_str());
    return true;
}

bool OeClient::init() {
    if (!fetch_domain())        return false;
    if (!fetch_system_config()) return false;
    if (!fetch_nonce_state())   return false;
    return true;
}

std::string OeClient::build_permit_json(const Bytes32& payload_hash,
                                          std::uint32_t deadline) {
    const auto [anchor, bit] = nonces_.reserve();

    Permit p{};
    p.account            = cfg_.account;
    p.target             = target_;
    p.payload_hash       = payload_hash;
    p.nonce_anchor       = anchor;
    p.nonce_bitmap_index = bit;
    p.deadline           = deadline;

    const auto sig = sign_verify_witness(domain_, p, cfg_.signer_priv);

    // Send full 65-byte r+s+v form (compact 64-byte form works in principle
    // per docs, but the live RISEx decoder mis-counts compact submissions —
    // tested 2026-05-31 against api.rise.trade).
    std::array<std::uint8_t, 65> rsv{};
    std::memcpy(rsv.data(),      sig.r.data(), 32);
    std::memcpy(rsv.data() + 32, sig.s.data(), 32);
    rsv[64] = sig.v;

    std::ostringstream o;
    o << R"({)"
      << R"("account":")"            << hex_addr(cfg_.account)         << R"(",)"
      << R"("signer":")"             << hex_addr(cfg_.signer_addr)      << R"(",)"
      << R"("nonce_anchor":")"       << anchor                          << R"(",)"
      << R"("nonce_bitmap_index":)"  << static_cast<int>(bit)           << R"(,)"
      << R"("deadline":)"            << deadline                        << R"(,)"
      << R"("signature":")"          << base64_encode(std::span<const std::uint8_t>(rsv)) << R"("})";
    return o.str();
}

PlaceResult OeClient::place_order(const PlaceOrder& po) {
    PlaceResult res{};
    if (cfg_.no_trade) { res.error = "no_trade mode"; return res; }

    const Bytes32 payload_hash = hash_place_order(po);
    const int side_int = (po.side == Side::Long) ? 0 : 1;
    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host + "/v1/orders/place";

    // One retry on NonceUsed: invalidate local tracker, refresh from server,
    // re-sign with a fresh nonce, POST again. This handles bitmap drift when
    // multiple clients or restarts have consumed nonces our cache doesn't know about.
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (nonces_.stale()) {
            if (!fetch_nonce_state()) { res.error = "fetch_nonce_state: " + last_error_; return res; }
        }
        const std::uint32_t deadline = now_secs() + cfg_.permit_ttl_secs;
        const std::string   permit   = build_permit_json(payload_hash, deadline);

        std::ostringstream body;
        body << R"({)"
             << R"("market_id":)"      << po.market_id
             << R"(,"size_steps":)"    << po.size_steps
             << R"(,"price_ticks":)"   << po.price_ticks
             << R"(,"side":)"          << side_int
             << R"(,"post_only":)"     << (po.post_only   ? "true" : "false")
             << R"(,"reduce_only":)"   << (po.reduce_only ? "true" : "false")
             << R"(,"stp_mode":)"      << static_cast<int>(po.stp_mode)
             << R"(,"order_type":)"    << static_cast<int>(po.order_type)
             << R"(,"time_in_force":)" << static_cast<int>(po.tif)
             << R"(,"builder_id":)"    << po.builder_id
             << R"(,"client_order_id":")" << po.client_order_id << R"(")"
             << R"(,"ttl_units":)"     << po.ttl_units
             << R"(,"permit":)"        << permit
             << R"(})";

        std::string resp; long status = 0; std::string resp_hdrs;
        const std::string body_str = body.str();
        if (!do_post(curl_->h, url, body_str, resp, status, &resp_hdrs)) {
            res.error = "curl_easy_perform failed";
            return res;
        }
        log_quota(resp_hdrs);
        res.http_status = static_cast<int>(status);

        res.ok = false;
        res.error.clear();
        try {
            auto v = mj::parse(resp);
            if (status == 200 && v["data"].is_object()) {
                const auto& d = v["data"];
                if (d["order_id"].is_string())    res.order_id    = d["order_id"].as_string();
                if (d["tx_hash"].is_string())     res.tx_hash     = d["tx_hash"].as_string();
                if (d["sc_order_id"].is_string()) res.sc_order_id = d["sc_order_id"].as_string();
                res.ok = !res.order_id.empty();
            } else {
                res.error = resp;
            }
        } catch (const std::exception& e) {
            res.error = std::string("response parse: ") + e.what() + " body=" + resp;
        }

        if (res.ok) return res;

        // Retry only on NonceUsed (server's bitmap was ahead of ours).
        if (attempt == 0 && res.error.find("NonceUsed") != std::string::npos) {
            std::fprintf(stderr, "[risex_oe] NonceUsed — refresh + retry\n");
            nonces_.invalidate();
            continue;
        }
        std::fprintf(stderr, "[risex_oe] PLACE FAIL http=%ld err=%s\n",
                      status, res.error.c_str());
        return res;
    }
    return res;
}

OeClient::RegisterResult OeClient::register_signer(const Bytes32& account_priv,
                                                      std::uint32_t  ttl_secs) {
    RegisterResult res{};
    if (nonces_.stale()) {
        if (!fetch_nonce_state()) { res.error = "fetch_nonce_state: " + last_error_; return res; }
    }
    // Reserve an (anchor, bit) for this RegisterSigner permit.
    const auto [anchor, bit] = nonces_.reserve();

    const std::uint32_t expiration = now_secs() + ttl_secs;
    const std::string  message     = "Please sign in with your wallet to access RISEx.";

    RegisterRequest r{};
    r.signer             = cfg_.signer_addr;
    r.message            = message;
    r.expiration         = expiration;
    r.nonce_anchor       = anchor;
    r.nonce_bitmap_index = bit;

    const auto sig     = sign_register_signer(domain_, r, account_priv);
    const auto compact = to_compact(sig);

    std::ostringstream body;
    body << R"({)"
         << R"("account":")"           << hex_addr(cfg_.account)        << R"(",)"
         << R"("signer":")"            << hex_addr(cfg_.signer_addr)    << R"(",)"
         << R"("message":")"           << message                       << R"(",)"
         << R"("nonce_anchor":")"      << anchor                        << R"(",)"
         << R"("nonce_bitmap":)"       << static_cast<int>(bit)         << R"(,)"
         << R"("expiration":")"        << expiration                    << R"(",)"
         << R"("account_signature":")" << hex_bytes(std::span<const std::uint8_t>(compact)) << R"("})";

    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host
        + "/v1/auth/register-signer";
    std::string resp; long status = 0;
    if (!do_post(curl_->h, url, body.str(), resp, status)) {
        res.error = "curl_easy_perform failed";
        return res;
    }
    res.http_status = static_cast<int>(status);
    if (status == 200) {
        res.ok = true;
    } else {
        try {
            auto v = mj::parse(resp);
            res.error = v["error"]["message"].is_string()
                ? v["error"]["message"].as_string()
                : (v["message"].is_string() ? v["message"].as_string() : resp);
        } catch (...) { res.error = resp; }
    }
    return res;
}

namespace {

// Lower-case a hex string for cache key normalization.
std::string lc(std::string_view s) {
    std::string out; out.reserve(s.size());
    for (char c : s) out.push_back((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c);
    return out;
}

} // namespace

OeClient::CacheStats OeClient::cache_stats() const noexcept {
    std::lock_guard lk(cache_mu_);
    return CacheStats{cache_hits_, cache_misses_};
}

bool OeClient::refresh_open_orders(std::uint64_t market_id) {
    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host
        + "/v1/orders/open?account=" + hex_addr(cfg_.account)
        + "&market_id=" + std::to_string(market_id);
    std::string body; long status = 0;
    if (!do_get(curl_->h, url, body, status) || status != 200) {
        last_error_ = "fetch open_orders: HTTP " + std::to_string(status);
        return false;
    }
    try {
        auto v = mj::parse(body);
        const auto& orders = v["data"]["orders"];
        if (!orders.is_array()) {
            last_error_ = "open_orders: missing data.orders";
            return false;
        }
        std::lock_guard lk(cache_mu_);
        for (std::size_t i = 0; i < orders.size(); ++i) {
            const auto& o = orders[i];
            if (!o["order_id"].is_string()) continue;
            std::uint64_t resting = 0;
            if      (o["resting_order_id"].is_string())
                resting = std::strtoull(o["resting_order_id"].as_string().c_str(), nullptr, 10);
            else if (o["resting_order_id"].is_number())
                resting = static_cast<std::uint64_t>(o["resting_order_id"].as_int64());
            if (resting) resting_id_cache_[lc(o["order_id"].as_string())] = resting;
        }
    } catch (const std::exception& e) {
        last_error_ = std::string("open_orders parse: ") + e.what();
        return false;
    }
    return true;
}

CancelResult OeClient::cancel_by_order_id(std::uint64_t market_id,
                                            std::string_view composite_order_id) {
    CancelResult res{};
    const std::string key = lc(composite_order_id);

    auto lookup_cached = [&]() -> std::uint64_t {
        std::lock_guard lk(cache_mu_);
        auto it = resting_id_cache_.find(key);
        return (it == resting_id_cache_.end()) ? 0 : it->second;
    };

    std::uint64_t resting = lookup_cached();
    if (resting) {
        std::lock_guard lk(cache_mu_);
        ++cache_hits_;
    } else {
        {
            std::lock_guard lk(cache_mu_);
            ++cache_misses_;
        }
        // Cache miss: refresh from /v1/orders/open (this also primes the
        // cache with every other open order so the rest of the batch hits).
        if (!refresh_open_orders(market_id)) { res.error = last_error_; return res; }
        resting = lookup_cached();
        if (!resting) {
            res.error = "order not found in open orders (already cancelled/filled?)";
            return res;
        }
    }

    res = cancel_order(market_id, resting, composite_order_id);
    if (res.ok) {
        // Best-effort: drop from cache so a same-key re-cancel can't accidentally
        // re-submit. We don't TTL-expire other entries; a future cancel against
        // a stale id will fall back to refresh on the contract reject path.
        std::lock_guard lk(cache_mu_);
        resting_id_cache_.erase(key);
    }
    return res;
}

CancelResult OeClient::cancel_order(std::uint64_t market_id,
                                      std::uint64_t resting_order_id,
                                      std::string_view composite_order_id) {
    CancelResult res{};
    if (cfg_.no_trade) { res.error = "no_trade mode"; return res; }
    if (nonces_.stale()) {
        if (!fetch_nonce_state()) { res.error = "fetch_nonce_state: " + last_error_; return res; }
    }

    // V3 cancel: payload_hash = keccak256(abi.encode(ACTION_CANCEL_ORDER_HASH,
    //                                                  uint256(market_id),
    //                                                  uint256(resting_order_id)))
    CancelOrder co{};
    co.market_id        = market_id;
    co.resting_order_id = resting_order_id;
    const auto payload_hash = hash_cancel_order(co);

    const std::uint32_t deadline = now_secs() + cfg_.permit_ttl_secs;
    const std::string permit = build_permit_json(payload_hash, deadline);

    std::ostringstream body;
    body << R"({)"
         << R"("market_id":)"   << market_id
         << R"(,"order_id":")"  << composite_order_id << R"(")"
         << R"(,"permit":)"     << permit
         << R"(})";

    const std::string url =
        (cfg_.use_https ? "https://" : "http://") + cfg_.rest_host + "/v1/orders/cancel";
    std::string resp; long status = 0;
    if (!do_post(curl_->h, url, body.str(), resp, status)) {
        res.error = "curl_easy_perform failed";
        return res;
    }
    res.http_status = static_cast<int>(status);

    try {
        auto v = mj::parse(resp);
        if (status == 200 && v["data"].is_object()) {
            const auto& d = v["data"];
            if (d["tx_hash"].is_string()) res.tx_hash = d["tx_hash"].as_string();
            res.ok = d["success"].is_bool() ? d["success"].as_bool() : !res.tx_hash.empty();
        } else {
            res.error = v["message"].is_string() ? v["message"].as_string() : resp;
        }
    } catch (const std::exception& e) {
        res.error = std::string("response parse: ") + e.what() + " body=" + resp;
    }
    return res;
}

} // namespace gb::venue::risex
