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

// Validate a formatted price string against HL's rules. Returns true if the
// string is safe to submit. Used as a pre-submit guard to fail fast on prices
// that would otherwise consume the exchange request budget.
// Catches: empty, negative, NaN/inf, >5 sig figs, >px_decimals decimals,
// pathological scientific-notation outputs from fmt_dec edge cases.
bool fmt_px_valid(const std::string& s, int px_decimals) {
    if (s.empty() || s == "0" || s[0] == '-') return false;
    if (s.find('e') != std::string::npos || s.find('E') != std::string::npos) return false;
    int sig_digits = 0;
    int decimals_seen = 0;
    bool past_dot = false;
    bool seen_nonzero = false;
    for (char c : s) {
        if (c == '.') { if (past_dot) return false; past_dot = true; continue; }
        if (c < '0' || c > '9') return false;
        if (past_dot) ++decimals_seen;
        if (c != '0') seen_nonzero = true;
        if (seen_nonzero) ++sig_digits;
    }
    if (!seen_nonzero) return false;
    if (sig_digits > 5) return false;
    if (decimals_seen > px_decimals) return false;
    return true;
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

// builder_addr must be LOWERCASE (HL's action hash is case-sensitive). When
// non-empty + fee>0, the action gets a 4th top-level key {"builder":{"b","f"}}
// AFTER "grouping" — matching the HL python SDK's insertion order, which the
// signature verification depends on.
std::vector<std::uint8_t> msgpack_order_action(const std::vector<OrderItem>& items,
                                               const std::string& builder_addr = "",
                                               int builder_fee = 0) {
    const bool has_builder = !builder_addr.empty() && builder_fee > 0;
    Mp m;
    m.map_hdr(has_builder ? 4 : 3);     // {type, orders, grouping[, builder]}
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
    if (has_builder) {
        m.str("builder");
        m.map_hdr(2);                   // {b, f}
        m.str("b"); m.str(builder_addr);
        m.str("f"); m.int_(builder_fee);
    }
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
        // Builder fee (#A9): HL reports the builder-code fee separately. Fold it
        // into fee_usd (it's a real cost leaving the account) and log it so the
        // operator can confirm the builder code is actually being applied.
        const double builder_fee = f["builderFee"].is_string()
            ? std::stod(f["builderFee"].as_string()) : 0.0;
        ev.fee_usd += builder_fee;
        GB_LOG_INFO("venue", "hl_native_oe FILL %s %s sz=%g px=%g fee=%g builderFee=%g tid=%llu (%s)",
                    ev.side == Side::Bid ? "BUY" : "SELL", coin.c_str(), sz, px,
                    ev.fee_usd, builder_fee,
                    static_cast<unsigned long long>(tid), ch.c_str());
        if (cfg_.sink) cfg_.sink(Event{ev});
    }
}

std::uint64_t OeClient::submit(const OrderIntent& oi) {
    // Find the market spec.
    const OeMarket* m = nullptr;
    for (const auto& mm : cfg_.markets) if (mm.id.v == oi.mkt.v) { m = &mm; break; }
    if (!m) return 0;

    // Adaptive rate-limit backoff. If we're inside a throttle window, skip
    // the round-trip and emit a Reject ack immediately so the strategy can
    // release its pending slot without retrying on the network.
    const std::int64_t now0 = now_ns();
    const std::int64_t gate = next_ok_submit_ns_.load(std::memory_order_relaxed);
    if (now0 < gate) {
        Ack a;
        a.ts        = TsNs{now0};
        a.mkt       = oi.mkt;
        a.client_id = oi.client_id;
        a.state     = AckState::Reject;
        a.reason    = 0xBAE; // sentinel: "throttled by adaptive backoff"
        if (cfg_.sink) cfg_.sink(Event{a});
        return 0;
    }
    // Reserve a submission slot atomically. A local rejection (0xBAF)
    // releases the strategy slot for the next quote cycle.
    if (cfg_.submit_min_interval_ns > 0) {
        const std::int64_t last = last_submit_ns_.load(std::memory_order_relaxed);
        if (last > 0 && now0 - last < cfg_.submit_min_interval_ns) {
            Ack a;
            a.ts        = TsNs{now0};
            a.mkt       = oi.mkt;
            a.client_id = oi.client_id;
            a.state     = AckState::Reject;
            a.reason    = 0xBAF; // sentinel: "throttled by pre-emptive pacing"
            if (cfg_.sink) cfg_.sink(Event{a});
            return 0;
        }
    }
    last_submit_ns_.store(now0, std::memory_order_relaxed);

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
    const std::string px_str = fmt_px(px, m->px_decimals);
    if (!fmt_px_valid(px_str, m->px_decimals)) {
        GB_LOG_WARN("venue",
            "hl_native_oe: REFUSING submit, fmt_px produced invalid '%s' "
            "(px=%.6f px_decimals=%d mkt=%u side=%s qty=%.6f) — would be rejected by HL",
            px_str.c_str(), px, m->px_decimals, oi.mkt.v,
            oi.side == Side::Bid ? "bid" : "ask", sz);
        // Emit a synthetic Reject ack so the strategy can clean up its slot.
        Ack a;
        a.ts        = TsNs{now_ns()};
        a.mkt       = oi.mkt;
        a.client_id = oi.client_id;
        a.state     = AckState::Reject;
        a.reason    = 0xBAD; // sentinel: "invalid price, pre-submit guarded"
        if (cfg_.sink) cfg_.sink(Event{a});
        return false;
    }
    OrderItem item{
        /*a=*/ m->asset_idx,
        /*b=*/ oi.side == Side::Bid,
        /*p=*/ px_str,
        /*s=*/ fmt_dec(sz, m->sz_decimals),
        /*r=*/ oi.reduce_only,
        /*tif=*/ tif,
    };
    auto action_mp = msgpack_order_action({item}, cfg_.builder_address, cfg_.builder_fee_tenths_bps);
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
    body << R"(}],"grouping":"na")";
    // Builder code (#A9): MUST mirror the msgpack key order (after grouping) and
    // values exactly, or HL's signature check on the re-derived action fails.
    if (!cfg_.builder_address.empty() && cfg_.builder_fee_tenths_bps > 0) {
        body << R"(,"builder":{"b":")" << cfg_.builder_address
             << R"(","f":)" << cfg_.builder_fee_tenths_bps << R"(})";
    }
    body << R"(})";                       // close action object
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
        // SLOT-LEAK FIX (2026-06-03 incident): if the REST POST fails (timeout,
        // TLS hiccup, network blip) we MUST still emit a Reject ack — otherwise
        // the strategy's slot stays Pending forever, find_empty() returns null
        // after slots fill, and the bot goes silent. Previously 102/114 of one
        // run's submits got no ack and the bot stopped quoting after 53s.
        GB_LOG_WARN("venue", "hl_native_oe: curl error: %s (emitting synth Reject)",
                     curl_easy_strerror(rc));
        Ack a;
        a.ts        = TsNs{now_ns()};
        a.mkt       = oi.mkt;
        a.client_id = oi.client_id;
        a.state     = AckState::Reject;
        a.reason    = 0xCE2;  // sentinel: "curl error, transport failure"
        if (cfg_.sink) cfg_.sink(Event{a});
        return 0;
    }

    // Parse response: {"status":"ok","response":{"type":"order","data":{"statuses":[{"resting":{"oid":<int>}}|{"filled":{...}}|{"error":"..."}]}}}
    std::uint64_t oid = 0;
    try {
        auto rv = mj::parse(resp);
        // HL has TWO top-level shapes:
        //   success: {"status":"ok","response":{"type":"order","data":{"statuses":[...]}}}
        //   error  : {"status":"err","response":"<string error message>"}
        // The error form is used for whole-request rejects (rate-limit /
        // builder-dex routing / signing failure). We must handle it FIRST,
        // else `response.data.statuses` lookup returns Null and we fall into
        // the "unexpected response" branch instead of recognising the throttle.
        if (rv["status"].is_string() && rv["status"].as_string() == "err") {
            const std::string err = rv["response"].is_string()
                                  ? rv["response"].as_string()
                                  : std::string{};
            Ack a;
            a.ts        = TsNs{now_ns()};
            a.mkt       = oi.mkt;
            a.client_id = oi.client_id;
            a.state     = AckState::Reject;
            a.reason    = 1;
            // Broader RL detector: HL phrasings include "Too many cumulative
            // requests" and "1 request per USDC traded".
            const bool is_rl = err.find("rate limit") != std::string::npos
                            || err.find("rate-limit") != std::string::npos
                            || err.find("Too many") != std::string::npos
                            || err.find("too many") != std::string::npos
                            || err.find("cumulative requests") != std::string::npos
                            || err.find("USDC traded") != std::string::npos
                            || err.find("throttle") != std::string::npos;
            if (is_rl) {
                const int n = ++consecutive_rl_hits_;
                std::int64_t backoff_ms = 500LL * (1LL << std::min(n - 1, 6));
                if (backoff_ms > 30'000LL) backoff_ms = 30'000LL;
                next_ok_submit_ns_.store(
                    now_ns() + backoff_ms * 1'000'000LL,
                    std::memory_order_relaxed);
                a.reason = 0xBAE;
                GB_LOG_WARN("venue",
                    "hl_native_oe RATE-LIMIT (n=%d): backing off %lldms — %.*s",
                    n, (long long)backoff_ms,
                    std::min<int>(200,(int)err.size()), err.data());
            } else {
                GB_LOG_WARN("venue",
                    "hl_native_oe whole-action REJECT: %.*s",
                    std::min<int>(300,(int)err.size()), err.data());
            }
            if (cfg_.sink) cfg_.sink(Event{a});
            return 0;
        }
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
                const std::string& err = st["error"].as_string();
                // Adaptive rate-limit backoff. HL signals throttling via
                // various phrasings; we match conservatively. On hit, set
                // next_ok_submit_ns_ to now+backoff. Backoff doubles every
                // consecutive rate-limit reject, capped at 30 s.
                // Narrow match: "exceeded" alone was catching "Order would
                // exceed available margin" — a margin reject, not a throttle.
                // Stick to literal rate-limit phrasings HL actually returns.
                const bool is_rl = err.find("rate limit") != std::string::npos
                                || err.find("rate-limit") != std::string::npos
                                || err.find("Too many requests") != std::string::npos
                                || err.find("too many requests") != std::string::npos
                                || err.find("throttle") != std::string::npos;
                if (is_rl) {
                    const int n = ++consecutive_rl_hits_;
                    // 500ms * 2^(n-1), cap 30s. n=1 → 500ms; n=6 → 16s; n>=7 → 30s.
                    std::int64_t backoff_ms = 500LL * (1LL << std::min(n - 1, 6));
                    if (backoff_ms > 30'000LL) backoff_ms = 30'000LL;
                    next_ok_submit_ns_.store(
                        now_ns() + backoff_ms * 1'000'000LL,
                        std::memory_order_relaxed);
                    a.reason = 0xBAE; // throttled, surfaces to strategy
                    GB_LOG_WARN("venue",
                        "hl_native_oe RATE-LIMIT (n=%d): backing off %lldms — %s",
                        n, (long long)backoff_ms, err.c_str());
                } else {
                    GB_LOG_WARN("venue", "hl_native_oe REJECT: %s | resp=%.*s",
                                err.c_str(),
                                std::min<int>(300, (int)resp.size()), resp.data());
                }
            } else if (st["filled"].is_object()) {
                a.state = AckState::Filled;
            } else if (st["resting"].is_object()) {
                a.state = AckState::Resting;
                // Clean submission → clear the RL streak.
                consecutive_rl_hits_.store(0, std::memory_order_relaxed);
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
            // Same slot-leak rule as the curl-error path: must emit an ack
            // even if statuses[] is missing/empty, else strategy slot lingers.
            GB_LOG_WARN("venue", "hl_native_oe: unexpected response (synth Reject): %.*s",
                          std::min<int>(200, (int)resp.size()), resp.data());
            Ack a;
            a.ts        = TsNs{now_ns()};
            a.mkt       = oi.mkt;
            a.client_id = oi.client_id;
            a.state     = AckState::Reject;
            a.reason    = 0xC0F;  // sentinel: "unexpected HL response"
            if (cfg_.sink) cfg_.sink(Event{a});
        }
    } catch (const std::exception& e) {
        GB_LOG_WARN("venue", "hl_native_oe: parse failed (synth Reject): %s on %.*s",
                      e.what(), std::min<int>(200, (int)resp.size()), resp.data());
        Ack a;
        a.ts        = TsNs{now_ns()};
        a.mkt       = oi.mkt;
        a.client_id = oi.client_id;
        a.state     = AckState::Reject;
        a.reason    = 0xC0E;  // sentinel: "parse error"
        if (cfg_.sink) cfg_.sink(Event{a});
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

OeClient::AccountSnapshot OeClient::poll_account_state() noexcept {
    AccountSnapshot s;
    if (!curl_) return s;
    std::lock_guard<std::mutex> g(http_mu_);

    auto parse_num = [](const mj::Value& v) -> double {
        if (v.is_number()) return v.as_double();
        if (v.is_string()) {
            try { return std::stod(v.as_string()); }
            catch (...) { return 0.0; }
        }
        return 0.0;
    };

    // Shared one-shot /info POST helper. Returns parsed Value or empty Null.
    auto post_info = [&](const std::string& type) -> std::string {
        std::ostringstream body;
        body << R"({"type":")" << type << R"(","user":")"
             << cfg_.addr_hex << R"("})";
        const std::string body_str = body.str();
        const std::string url = std::string("https://") + cfg_.rest_host + "/info";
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
        curl_easy_setopt(h, CURLOPT_TIMEOUT,       5L);
        CURLcode rc = curl_easy_perform(h);
        curl_slist_free_all(hdrs);
        if (rc != CURLE_OK) {
            GB_LOG_WARN("venue", "hl_native_oe poll_account_state [%s] curl: %s",
                         type.c_str(), curl_easy_strerror(rc));
            return std::string{};
        }
        return resp;
    };

    // 1) Perps (main dex) clearinghouseState.
    double perps_acct = 0.0, perps_margin = 0.0, perps_withdrawable = 0.0;
    {
        const std::string resp = post_info("clearinghouseState");
        if (!resp.empty()) {
            try {
                auto rv = mj::parse(resp);
                const auto& ms = rv["marginSummary"];
                if (ms.is_object()) {
                    perps_acct = parse_num(ms["accountValue"]);
                    perps_margin = parse_num(ms["totalMarginUsed"]);
                }
                perps_withdrawable = parse_num(rv["withdrawable"]);
            } catch (...) {
                GB_LOG_WARN("venue",
                    "hl_native_oe poll_account_state perps parse: %.*s",
                    std::min<int>(300,(int)resp.size()), resp.data());
            }
        }
    }

    // 2) Spot USDC balance. Under HL unified-margin mode the spot USDC is
    // available as collateral for perps. A perps-only snapshot can miss it.
    double spot_usdc = 0.0;
    {
        const std::string resp = post_info("spotClearinghouseState");
        if (!resp.empty()) {
            try {
                auto rv = mj::parse(resp);
                const auto& bals = rv["balances"];
                if (bals.is_array()) {
                    for (std::size_t i = 0; i < bals.size(); ++i) {
                        const auto& b = bals[i];
                        if (b["coin"].is_string() && b["coin"].as_string() == "USDC") {
                            spot_usdc = parse_num(b["total"]);
                            break;
                        }
                    }
                }
            } catch (...) {
                GB_LOG_WARN("venue",
                    "hl_native_oe poll_account_state spot parse: %.*s",
                    std::min<int>(300,(int)resp.size()), resp.data());
            }
        }
    }

    // 3) Builder-dex (xyz) clearinghouseState — separate margin pool for
    // builder-dex assets. Aggregate accountValue + margin_used + scrape
    // assetPositions for inventory reconciliation against POMS.
    double bdex_acct = 0.0, bdex_margin = 0.0;
    auto fetch_dex_clearinghouse = [&](const char* dex) -> std::string {
        std::ostringstream body;
        body << R"({"type":"clearinghouseState","user":")"
             << cfg_.addr_hex << R"(","dex":")" << dex << R"("})";
        const std::string body_str = body.str();
        const std::string url = std::string("https://") + cfg_.rest_host + "/info";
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
        curl_easy_setopt(h, CURLOPT_TIMEOUT,       5L);
        CURLcode rc = curl_easy_perform(h);
        curl_slist_free_all(hdrs);
        return (rc == CURLE_OK) ? resp : std::string{};
    };
    auto scrape_positions = [&](const std::string& resp) {
        if (resp.empty()) return;
        try {
            auto rv = mj::parse(resp);
            const auto& ms = rv["marginSummary"];
            if (ms.is_object()) {
                bdex_acct   = parse_num(ms["accountValue"]);
                bdex_margin = parse_num(ms["totalMarginUsed"]);
            }
            const auto& ap = rv["assetPositions"];
            if (ap.is_array()) {
                for (std::size_t i = 0; i < ap.size(); ++i) {
                    const auto& p = ap[i]["position"];
                    if (!p.is_object()) continue;
                    PositionRow pr;
                    if (p["coin"].is_string())     pr.coin     = p["coin"].as_string();
                    pr.szi      = parse_num(p["szi"]);
                    pr.entry_px = parse_num(p["entryPx"]);
                    if (pr.coin.empty() || pr.szi == 0.0) continue;
                    s.positions.push_back(std::move(pr));
                }
            }
        } catch (...) {
            GB_LOG_WARN("venue",
                "hl_native_oe poll_account_state bdex parse: %.*s",
                std::min<int>(300,(int)resp.size()), resp.data());
        }
    };
    scrape_positions(fetch_dex_clearinghouse("xyz"));

    // 4) Open orders count — catches HL-side orders the bot doesn't know
    // about (orphan rests from missed acks, manual UI orders, leftover
    // post-shutdown orders that cancel_all_open didn't clean up).
    {
        const std::string resp = post_info("openOrders");
        if (!resp.empty()) {
            try {
                auto rv = mj::parse(resp);
                if (rv.is_array()) {
                    s.open_orders_count = static_cast<int>(rv.size());
                }
            } catch (...) {
                GB_LOG_WARN("venue",
                    "hl_native_oe poll_account_state openOrders parse: %.*s",
                    std::min<int>(300,(int)resp.size()), resp.data());
            }
        }
    }

    // Aggregate. Under unified margin, the operational "what can I trade
    // against" is perps + spot USDC + builder-dex equity. We report all three
    // so the heartbeat log makes the breakdown visible.
    s.account_value_usd = perps_acct + spot_usdc + bdex_acct;
    s.margin_used_usd   = perps_margin + bdex_margin;
    s.withdrawable_usd  = perps_withdrawable + spot_usdc;
    s.ts_ns             = now_ns();
    s.valid             = (perps_acct + spot_usdc + bdex_acct) > 0.0
                       || (perps_withdrawable + spot_usdc) > 0.0;
    GB_LOG_INFO("venue",
        "hl_native acct: total=%.2f (perps=%.2f spot_usdc=%.2f bdex=%.2f) "
        "margin_used=%.2f (perps=%.2f bdex=%.2f) open_orders=%d "
        "positions=%zu",
        s.account_value_usd, perps_acct, spot_usdc, bdex_acct,
        s.margin_used_usd, perps_margin, bdex_margin,
        s.open_orders_count, s.positions.size());
    for (const auto& p : s.positions) {
        GB_LOG_INFO("venue",
            "hl_native pos: %s szi=%.4f entry=%.4f",
            p.coin.c_str(), p.szi, p.entry_px);
    }
    return s;
}

} // namespace gb::venue::hlnative
