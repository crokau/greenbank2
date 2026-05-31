// venue/hl_native_oe.cpp — HL order-execution: msgpack + sign + POST + user-events.
//
// Outbound flow per submit():
//   1. Build action: {"type":"order", "orders":[{...}], "grouping":"na"}
//   2. MsgPack-encode the action (key order matters; matches HL rust SDK)
//   3. connection_id = keccak256(msgpack ‖ nonce_be8 ‖ vault_addr20 (zeros))
//   4. digest        = EIP-712 v4 over Agent{ source, connection_id }
//                       where source = "a" (mainnet) | "b" (testnet)
//   5. (r,s,v)       = secp256k1_sign_recoverable(digest, priv)
//   6. POST { action, nonce, signature:{r,s,v}, vaultAddress:null } to /exchange
//   7. Parse response → Ack event
//
// Inbound flow (user-events WS):
//   Subscribe to "userEvents" with the wallet address. HL streams fills,
//   funding, liquidations, etc. We translate to Fill / Ack events.

#include "hl_native_oe.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

#include <curl/curl.h>

#include "../core/log.hpp"
#include "hl_signer.hpp"
#include "third_party/keccak256.hpp"
#include "third_party/mini_json.hpp"

namespace gb::venue::hlnative {

namespace {

std::int64_t now_ms() noexcept {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}
std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

// Format a price/size as HL expects: fixed decimals, no trailing zeros if
// integer-valued (the HL python SDK rounds + strips). For our purposes:
// always print with `decimals` digits after the point, then strip trailing
// zeros + dangling dot.
std::string fmt_dec(double x, int decimals) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(decimals) << x;
    std::string s = os.str();
    if (s.find('.') != std::string::npos) {
        while (!s.empty() && s.back() == '0') s.pop_back();
        if (!s.empty() && s.back() == '.')   s.pop_back();
    }
    return s;
}

// HL perp prices must satisfy BOTH: ≤ 5 significant figures AND ≤ px_decimals
// places after the point. `fmt_dec` only enforced the latter; a price whose
// integer part already has ≥5 digits (e.g. SILVER above 100.000) would carry 6
// sig figs and get rejected. Round to 5 sig figs first, then format.
std::string fmt_px(double x, int px_decimals) {
    if (x > 0.0) {
        const double mag    = std::floor(std::log10(x));   // exponent of leading digit
        const int    dec5   = static_cast<int>(4 - mag);   // decimals that give 5 sig figs
        const int    dec    = std::min(px_decimals, std::max(0, dec5));
        const double factor = std::pow(10.0, dec);
        x = std::round(x * factor) / factor;
        return fmt_dec(x, dec);
    }
    return fmt_dec(x, px_decimals);
}

// -----------------------------------------------------------------------------
// Minimal MsgPack encoder for HL action shape.
// Spec subset:
//   nil      0xc0
//   false    0xc2     true     0xc3
//   fixint    0x00..0x7f       int8/16/32/64
//   fixstr   0xa0|len (len≤31) str8/16/32
//   fixmap   0x80|len (len≤15) map16/32
//   fixarr   0x90|len (len≤15) arr16/32
// We never emit floats — prices/sizes are strings.
// -----------------------------------------------------------------------------
struct Mp {
    std::vector<std::uint8_t> b;
    void u8(std::uint8_t x) { b.push_back(x); }
    void be16(std::uint16_t x) { b.push_back(x >> 8); b.push_back(x & 0xff); }
    void be32(std::uint32_t x) {
        for (int i = 3; i >= 0; --i) b.push_back((x >> (i * 8)) & 0xff);
    }
    void be64(std::uint64_t x) {
        for (int i = 7; i >= 0; --i) b.push_back((x >> (i * 8)) & 0xff);
    }
    void bool_(bool v) { u8(v ? 0xc3 : 0xc2); }
    void int_(std::int64_t v) {
        if (v >= 0 && v <= 0x7f)       { u8(static_cast<std::uint8_t>(v)); return; }
        if (v >= -32 && v < 0)         { u8(static_cast<std::uint8_t>(0xe0 | (v & 0x1f))); return; }
        if (v >= 0 && v <= 0xff)       { u8(0xcc); u8(static_cast<std::uint8_t>(v)); return; }
        if (v >= 0 && v <= 0xffff)     { u8(0xcd); be16(static_cast<std::uint16_t>(v)); return; }
        if (v >= 0 && v <= 0xffffffffLL){ u8(0xce); be32(static_cast<std::uint32_t>(v)); return; }
        if (v >= 0)                    { u8(0xcf); be64(static_cast<std::uint64_t>(v)); return; }
        if (v >= -128)                 { u8(0xd0); u8(static_cast<std::uint8_t>(v)); return; }
        if (v >= -32768)               { u8(0xd1); be16(static_cast<std::uint16_t>(v)); return; }
        if (v >= -2147483648LL)        { u8(0xd2); be32(static_cast<std::uint32_t>(v)); return; }
        u8(0xd3); be64(static_cast<std::uint64_t>(v));
    }
    void str(std::string_view s) {
        if (s.size() <= 31) {
            u8(static_cast<std::uint8_t>(0xa0 | s.size()));
        } else if (s.size() <= 0xff) {
            u8(0xd9); u8(static_cast<std::uint8_t>(s.size()));
        } else if (s.size() <= 0xffff) {
            u8(0xda); be16(static_cast<std::uint16_t>(s.size()));
        } else {
            u8(0xdb); be32(static_cast<std::uint32_t>(s.size()));
        }
        b.insert(b.end(), s.begin(), s.end());
    }
    void map_hdr(std::size_t n) {
        if (n <= 15)     u8(static_cast<std::uint8_t>(0x80 | n));
        else if (n <= 0xffff) { u8(0xde); be16(static_cast<std::uint16_t>(n)); }
        else                  { u8(0xdf); be32(static_cast<std::uint32_t>(n)); }
    }
    void arr_hdr(std::size_t n) {
        if (n <= 15)     u8(static_cast<std::uint8_t>(0x90 | n));
        else if (n <= 0xffff) { u8(0xdc); be16(static_cast<std::uint16_t>(n)); }
        else                  { u8(0xdd); be32(static_cast<std::uint32_t>(n)); }
    }
};

// Encode the HL "order" action body to msgpack with HL's expected key order.
// Outer: {"type":"order","orders":[{a,b,p,s,r,t}, ...],"grouping":"na"}.
// `t` is { "limit": { "tif": "Ioc" } } — Market intents use IOC.
struct OrderItem {
    int          a;            // asset idx
    bool         b;            // is_buy
    std::string  p;            // price as decimal string ("0" allowed for market)
    std::string  s;            // size as decimal string
    bool         r;            // reduce_only
    std::string  tif;          // "Ioc" | "Gtc" | "Alo"
};

std::vector<std::uint8_t> msgpack_order_action(const std::vector<OrderItem>& items) {
    Mp m;
    m.map_hdr(3);                       // {type, orders, grouping}
    m.str("type");      m.str("order");
    m.str("orders");
    m.arr_hdr(items.size());
    for (const auto& o : items) {
        m.map_hdr(6);                   // {a, b, p, s, r, t}
        m.str("a"); m.int_(o.a);
        m.str("b"); m.bool_(o.b);
        m.str("p"); m.str(o.p);
        m.str("s"); m.str(o.s);
        m.str("r"); m.bool_(o.r);
        m.str("t");
            m.map_hdr(1);
            m.str("limit");
                m.map_hdr(1);
                m.str("tif"); m.str(o.tif);
    }
    m.str("grouping"); m.str("na");
    return std::move(m.b);
}

// connection_id = keccak256(msgpack(action) ‖ nonce_be8 ‖ vault_sentinel)
//   vault=None:  sentinel = 0x00 (single byte)
//   vault=addr:  sentinel = 0x01 ‖ addr20
// Matches `hyperliquid_python_sdk.utils.signing.action_hash`.
hlsign::Bytes32 connection_id(const std::vector<std::uint8_t>& action_mp,
                                std::uint64_t nonce_ms) {
    std::vector<std::uint8_t> buf = action_mp;
    for (int i = 7; i >= 0; --i)
        buf.push_back(static_cast<std::uint8_t>((nonce_ms >> (i * 8)) & 0xff));
    buf.push_back(0x00);                  // vault=None sentinel
    return crypto::keccak256(buf.data(), buf.size());
}

size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* s = static_cast<std::string*>(userdata);
    s->append(ptr, ptr + size * nmemb);
    return size * nmemb;
}

} // anon namespace

// ---------------------------------------------------------------------------

OeClient::OeClient(Config cfg) : cfg_(std::move(cfg)) {
    priv_ = hlsign::hex32(cfg_.priv_hex);
    addr_ = hlsign::hex20(cfg_.addr_hex);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    curl_ = curl_easy_init();
    if (!curl_) throw std::runtime_error("curl_easy_init failed");
}

OeClient::~OeClient() {
    stop();
    if (curl_) curl_easy_cleanup(static_cast<CURL*>(curl_));
}

bool OeClient::connected() const noexcept { return user_ws_.connected(); }

void OeClient::start() {
    stop_ = false;
    worker_ = std::thread([this] { thread_main(); });
}
void OeClient::stop() noexcept {
    stop_ = true;
    user_ws_.close();
    if (worker_.joinable()) worker_.join();
}

void OeClient::thread_main() {
    int backoff_ms = 500;
    while (!stop_) {
        if (!user_ws_.connect(cfg_.ws_host, cfg_.ws_port, cfg_.ws_path)) {
            GB_LOG_WARN("venue", "hl_native_oe: WS connect failed: %s\n",
                          user_ws_.last_error().c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, 30'000);
            continue;
        }
        backoff_ms = 500;
        GB_LOG_INFO("venue", "hl_native_oe userEvents WS connected to %s%s",
                     cfg_.ws_host.c_str(), cfg_.ws_path.c_str());
        subscribe_user_events();
        std::string frame;
        while (!stop_ && user_ws_.recv_text(frame)) {
            try { dispatch_ws_frame(frame); }
            catch (const std::exception& e) {
                GB_LOG_WARN("venue", "hl_native_oe: WS parse: %s\n", e.what());
            }
        }
    }
}

void OeClient::subscribe_user_events() {
    // HL fill streams need the user address in lower-case 0x-hex. Subscribe to
    // BOTH userEvents and userFills: userEvents alone was observed not to deliver
    // builder-dex (HIP-3) fills in prod. Fills are deduped by trade id in
    // dispatch_ws_frame, so double-subscribing is safe.
    std::string addr = hlsign::hex_encode(
        std::span<const std::uint8_t>(addr_.data(), addr_.size()));
    for (const char* type : {"userEvents", "userFills"}) {
        std::string sub =
            std::string(R"({"method":"subscribe","subscription":{"type":")")
            + type + R"(","user":")" + addr + R"("}})";
        user_ws_.send_text(sub);
    }
    GB_LOG_INFO("venue", "hl_native_oe subscribed userEvents+userFills for %s",
                 addr.c_str());
}

void OeClient::dispatch_ws_frame(const std::string& json) {
    auto v = mj::parse(json);
    if (!v.is_object()) return;
    const std::string ch = v["channel"].is_string() ? v["channel"].as_string() : "";
    if (ch != "userEvents" && ch != "userFills") return;
    const auto& data = v["data"];
    if (!data.is_object()) return;
    // userFills opens with a snapshot of historical fills — skip it, else we
    // replay old fills as new on connect and corrupt inventory (phantom fills).
    if (ch == "userFills" && data["isSnapshot"].is_bool() && data["isSnapshot"].as_bool())
        return;
    const auto& fills = data["fills"];
    if (!fills.is_array()) return;
    for (std::size_t i = 0; i < fills.size(); ++i) {
        const auto& f = fills[i];
        // Dedup across the two streams by HL trade id (single WS thread → no lock).
        const std::uint64_t tid = f["tid"].is_number()
            ? static_cast<std::uint64_t>(f["tid"].as_int64()) : 0;
        if (tid != 0 && !seen_fill_tids_.insert(tid).second) continue;
        const std::string coin = f["coin"].is_string() ? f["coin"].as_string() : "";
        // Map coin → MarketId via configured markets.
        MarketId mkt{0}; bool found = false; double tick = 1.0, lot = 1.0;
        for (const auto& m : cfg_.markets) {
            if (m.symbol == coin) { mkt = m.id; tick = m.tick_size; lot = m.lot_size;
                                      found = true; break; }
        }
        if (!found) continue;
        Fill ev;
        ev.ts        = TsNs{now_ns()};
        ev.mkt       = mkt;
        ev.oid       = OrderId{static_cast<std::uint64_t>(
            f["oid"].is_number() ? f["oid"].as_int64() : 0)};
        ev.client_id = static_cast<std::uint32_t>(
            f["cloid"].is_string() ? std::stoull(f["cloid"].as_string(), nullptr, 16) & 0xffffffff : 0);
        double px = f["px"].is_string() ? std::stod(f["px"].as_string()) : 0.0;
        double sz = f["sz"].is_string() ? std::stod(f["sz"].as_string()) : 0.0;
        ev.price   = Ticks{static_cast<std::int64_t>(std::llround(px / tick))};
        ev.qty     = Lots{static_cast<std::int64_t>(std::llround(sz / lot))};
        ev.side    = (f["side"].is_string() && f["side"].as_string() == "B")
                     ? Side::Bid : Side::Ask;
        ev.maker   = f["liquidation"].is_bool() ? false : true;   // crude default
        ev.fee_usd = f["fee"].is_string() ? std::stod(f["fee"].as_string()) : 0.0;
        GB_LOG_INFO("venue", "hl_native_oe FILL %s %s sz=%g px=%g tid=%llu (%s)",
                    ev.side == Side::Bid ? "BUY" : "SELL", coin.c_str(), sz, px,
                    static_cast<unsigned long long>(tid), ch.c_str());
        if (cfg_.sink) cfg_.sink(Event{ev});
    }
}

std::uint64_t OeClient::submit(const OrderIntent& oi) {
    // Find the market spec.
    const OeMarket* m = nullptr;
    for (const auto& mm : cfg_.markets) if (mm.id.v == oi.mkt.v) { m = &mm; break; }
    if (!m) return 0;

    // For market orders, HL uses IOC limit at a price aggressive enough to
    // cross. We just pass through whatever the strategy set, with a `slip_cap_bps`
    // bump applied to the best opposite. Strategy is expected to set price=0 for
    // market intents; the OeClient bumps from the latest mark/best price.
    // For now we send the strategy's `price` field literally — the launcher
    // is expected to call submit_with_price() once the price-derivation layer
    // is wired. For tests this matches the contract.
    const double px = static_cast<double>(oi.price.v) * m->tick_size;
    const double sz = static_cast<double>(oi.qty.v)   * m->lot_size;
    // tif: Market intents cross (IOC). Limit intents rest as GTC by default, or
    // as ALO (post-only / add-liquidity-only) when post_only is set — required
    // for a pure-maker strategy whose entire edge is FIFO queue position, since
    // GTC would silently take liquidity if a quote is priced through the touch.
    const char* tif = (oi.type == OrderType::Market) ? "Ioc"
                    : (cfg_.post_only               ? "Alo" : "Gtc");
    OrderItem item{
        /*a=*/ m->asset_idx,
        /*b=*/ oi.side == Side::Bid,
        /*p=*/ fmt_px(px, m->px_decimals),
        /*s=*/ fmt_dec(sz, m->sz_decimals),
        /*r=*/ oi.reduce_only,
        /*tif=*/ tif,
    };
    auto action_mp = msgpack_order_action({item});
    const std::uint64_t nonce = static_cast<std::uint64_t>(now_ms());
    auto conn = connection_id(action_mp, nonce);
    auto digest = hlsign::hash_hl_agent(cfg_.is_mainnet ? "a" : "b", conn);
    auto sig    = hlsign::sign_digest(digest, priv_);

    // Paper mode: exercise the full encode + sign path (so price/size/asset/
    // signing are all validated against the real intent), but never hit the
    // wire. Log the would-be order, emit a synthetic Resting Ack with a local
    // oid so the strategy's quote-slot lifecycle proceeds, and return. A Fill is
    // NEVER synthesised — paper orders genuinely never fill (non-negotiable #5).
    if (cfg_.no_trade) {
        const std::uint64_t oid = no_trade_oid_.fetch_add(1);
        GB_LOG_INFO("venue",
            "hl_native_oe[no-trade] WOULD %s %s sz=%s @ %s (a=%d tif=%s) oid=%llu",
            item.b ? "BUY" : "SELL", m->symbol.c_str(), item.s.c_str(),
            item.p.c_str(), item.a, tif, (unsigned long long)oid);
        Ack a;
        a.ts        = TsNs{now_ns()};
        a.mkt       = oi.mkt;
        a.oid       = OrderId{oid};
        a.client_id = oi.client_id;
        a.state     = AckState::Resting;
        if (cfg_.sink) cfg_.sink(Event{a});
        return oid;
    }

    // Build JSON body manually (no nlohmann dep).
    std::ostringstream body;
    body << R"({"action":{"type":"order","orders":[{)";
    body << R"("a":)" << item.a << R"(,)";
    body << R"("b":)" << (item.b ? "true" : "false") << R"(,)";
    body << R"("p":")" << item.p << R"(",)";
    body << R"("s":")" << item.s << R"(",)";
    body << R"("r":)" << (item.r ? "true" : "false") << R"(,)";
    body << R"("t":{"limit":{"tif":")" << item.tif << R"("}})";
    body << R"(}],"grouping":"na"})";
    body << R"(,"nonce":)" << nonce;
    body << R"(,"signature":{)";
    body << R"("r":")" << hlsign::hex_encode(std::span(sig.r.data(), 32)) << R"(",)";
    body << R"("s":")" << hlsign::hex_encode(std::span(sig.s.data(), 32)) << R"(",)";
    body << R"("v":)" << static_cast<int>(sig.v);
    body << R"(},"vaultAddress":null})";
    const std::string body_str = body.str();

    const std::string url = std::string("https://") + cfg_.rest_host + cfg_.rest_path;
    std::string resp;
    auto* h = static_cast<CURL*>(curl_);
    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS,    body_str.c_str());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,    hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,     &resp);
    curl_easy_setopt(h, CURLOPT_TIMEOUT,       10L);
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) {
        GB_LOG_WARN("venue", "hl_native_oe: curl error: %s\n", curl_easy_strerror(rc));
        return 0;
    }

    // Parse response: {"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":<int>}}|{"filled":{...}}|{"error":"..."}]}}}
    std::uint64_t oid = 0;
    try {
        auto rv = mj::parse(resp);
        const auto& statuses = rv["response"]["data"]["statuses"];
        if (statuses.is_array() && statuses.size() > 0) {
            const auto& st = statuses[0];
            if (st["resting"].is_object())
                oid = static_cast<std::uint64_t>(st["resting"]["oid"].as_int64());
            else if (st["filled"].is_object())
                oid = static_cast<std::uint64_t>(st["filled"]["oid"].as_int64());
            // Emit an Ack reflecting the resting/filled/error outcome.
            Ack a;
            a.ts        = TsNs{now_ns()};
            a.mkt       = oi.mkt;
            a.oid       = OrderId{oid};
            a.client_id = oi.client_id;
            if (st["error"].is_string()) {
                a.state = AckState::Reject;
                a.reason = 1;
                GB_LOG_WARN("venue", "hl_native_oe REJECT: %s | resp=%.*s",
                            st["error"].as_string().c_str(),
                            std::min<int>(300, (int)resp.size()), resp.data());
            } else if (st["filled"].is_object()) {
                a.state = AckState::Filled;
            } else if (st["resting"].is_object()) {
                a.state = AckState::Resting;
                // Track as open for cancel_all_open() on shutdown.
                if (oid != 0) {
                    std::lock_guard<std::mutex> g(open_mu_);
                    // Look up asset_idx via the market spec.
                    for (const auto& mm : cfg_.markets) {
                        if (mm.id.v == oi.mkt.v) { open_orders_[oid] = mm.asset_idx; break; }
                    }
                }
            } else {
                a.state = AckState::Done;
            }
            if (cfg_.sink) cfg_.sink(Event{a});
        } else {
            GB_LOG_WARN("venue", "hl_native_oe: unexpected response: %.*s\n",
                          std::min<int>(200, (int)resp.size()), resp.data());
        }
    } catch (const std::exception& e) {
        GB_LOG_WARN("venue", "hl_native_oe: parse failed: %s on %.*s\n",
                      e.what(), std::min<int>(200, (int)resp.size()), resp.data());
    }
    return oid;
}

bool OeClient::cancel(const Cancel& c) {
    // HL cancel action: {"type":"cancel","cancels":[{"a":asset,"o":oid}]}
    const OeMarket* m = nullptr;
    for (const auto& mm : cfg_.markets) if (mm.id.v == c.mkt.v) { m = &mm; break; }
    if (!m) return false;
    if (cfg_.no_trade) {
        GB_LOG_INFO("venue", "hl_native_oe[no-trade] WOULD CANCEL %s oid=%llu",
                     m->symbol.c_str(), (unsigned long long)c.oid.v);
        return true;
    }
    Mp mp;
    mp.map_hdr(2);
    mp.str("type"); mp.str("cancel");
    mp.str("cancels");
        mp.arr_hdr(1);
            mp.map_hdr(2);
            mp.str("a"); mp.int_(m->asset_idx);
            mp.str("o"); mp.int_(static_cast<std::int64_t>(c.oid.v));
    const std::uint64_t nonce = static_cast<std::uint64_t>(now_ms());
    auto conn = connection_id(mp.b, nonce);
    auto digest = hlsign::hash_hl_agent(cfg_.is_mainnet ? "a" : "b", conn);
    auto sig    = hlsign::sign_digest(digest, priv_);

    std::ostringstream body;
    body << R"({"action":{"type":"cancel","cancels":[{)";
    body << R"("a":)" << m->asset_idx << R"(,)";
    body << R"("o":)" << c.oid.v;
    body << R"(}]})";
    body << R"(,"nonce":)" << nonce;
    body << R"(,"signature":{)";
    body << R"("r":")" << hlsign::hex_encode(std::span(sig.r.data(), 32)) << R"(",)";
    body << R"("s":")" << hlsign::hex_encode(std::span(sig.s.data(), 32)) << R"(",)";
    body << R"("v":)" << static_cast<int>(sig.v);
    body << R"(},"vaultAddress":null})";
    const std::string body_str = body.str();

    const std::string url = std::string("https://") + cfg_.rest_host + cfg_.rest_path;
    std::string resp;
    auto* h = static_cast<CURL*>(curl_);
    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS,    body_str.c_str());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,    hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,     &resp);
    curl_easy_setopt(h, CURLOPT_TIMEOUT,       10L);
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) {
        GB_LOG_WARN("venue", "hl_native_oe cancel curl error: %s", curl_easy_strerror(rc));
        return false;
    }
    // Emit a Cancel ack so the strategy frees the slot. Previously the native
    // venue POSTed the cancel but never acked it, so slots stuck in CancelReq
    // exhausted the finite pool and quoting froze. client_id is 0 (the cancel
    // carries no cloid); the strategy matches the slot by oid. If the order had
    // already filled, on_fill freed the slot first and this is a harmless no-op.
    Ack a;
    a.ts        = TsNs{now_ns()};
    a.mkt       = c.mkt;
    a.oid       = c.oid;
    a.client_id = 0;
    a.state     = AckState::Cancel;
    if (cfg_.sink) cfg_.sink(Event{a});
    // Untrack the open order (best effort — fine if not present).
    {
        std::lock_guard<std::mutex> g(open_mu_);
        open_orders_.erase(c.oid.v);
    }
    return true;
}

void OeClient::cancel_all_open() {
    // Snapshot the open orders + clear under lock so any new acks landing
    // after this point don't race the bulk cancel.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> targets;
    {
        std::lock_guard<std::mutex> g(open_mu_);
        targets.reserve(open_orders_.size());
        for (const auto& kv : open_orders_) targets.push_back({kv.first, kv.second});
        open_orders_.clear();
    }
    if (targets.empty()) {
        GB_LOG_INFO("venue", "hl_native_oe cancel_all_open: nothing to cancel");
        return;
    }
    GB_LOG_INFO("venue", "hl_native_oe cancel_all_open: cancelling %zu orders",
                 targets.size());
    if (cfg_.no_trade) {
        for (const auto& [oid, asset] : targets) {
            GB_LOG_INFO("venue", "hl_native_oe[no-trade] WOULD CANCEL asset=%u oid=%llu",
                         asset, (unsigned long long)oid);
        }
        return;
    }
    // Build one signed bulk-cancel action. Pattern mirrors single cancel()
    // above — only the cancels[] array length differs.
    Mp mp;
    mp.map_hdr(2);
    mp.str("type"); mp.str("cancel");
    mp.str("cancels");
        mp.arr_hdr(static_cast<std::uint32_t>(targets.size()));
        for (const auto& [oid, asset] : targets) {
            mp.map_hdr(2);
            mp.str("a"); mp.int_(static_cast<std::int64_t>(asset));
            mp.str("o"); mp.int_(static_cast<std::int64_t>(oid));
        }
    const std::uint64_t nonce = static_cast<std::uint64_t>(now_ms());
    auto conn = connection_id(mp.b, nonce);
    auto digest = hlsign::hash_hl_agent(cfg_.is_mainnet ? "a" : "b", conn);
    auto sig    = hlsign::sign_digest(digest, priv_);

    std::ostringstream body;
    body << R"({"action":{"type":"cancel","cancels":[)";
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (i) body << ',';
        body << R"({"a":)" << targets[i].second
             << R"(,"o":)" << targets[i].first << '}';
    }
    body << R"(]})";
    body << R"(,"nonce":)" << nonce;
    body << R"(,"signature":{)";
    body << R"("r":")" << hlsign::hex_encode(std::span(sig.r.data(), 32)) << R"(",)";
    body << R"("s":")" << hlsign::hex_encode(std::span(sig.s.data(), 32)) << R"(",)";
    body << R"("v":)" << static_cast<int>(sig.v);
    body << R"(},"vaultAddress":null})";
    const std::string body_str = body.str();

    const std::string url = std::string("https://") + cfg_.rest_host + cfg_.rest_path;
    std::string resp;
    auto* h = static_cast<CURL*>(curl_);
    struct curl_slist* hdrs = nullptr;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    curl_easy_setopt(h, CURLOPT_URL, url.c_str());
    curl_easy_setopt(h, CURLOPT_POST, 1L);
    curl_easy_setopt(h, CURLOPT_POSTFIELDS,    body_str.c_str());
    curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE, static_cast<long>(body_str.size()));
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,    hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,     &resp);
    curl_easy_setopt(h, CURLOPT_TIMEOUT,       15L);
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) {
        GB_LOG_WARN("venue", "hl_native_oe cancel_all_open curl error: %s",
                     curl_easy_strerror(rc));
        return;
    }
    GB_LOG_INFO("venue", "hl_native_oe cancel_all_open ok: %.*s",
                 std::min<int>(300, (int)resp.size()), resp.data());
}

} // namespace gb::venue::hlnative
