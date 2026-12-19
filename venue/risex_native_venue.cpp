// venue/risex_native_venue.cpp — RISEx Venue assembly.

#include "risex_native_venue.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <curl/curl.h>

#include "../core/log.hpp"
#include "hl_signer.hpp"
#include "third_party/mini_json.hpp"

namespace gb::venue::risex {

namespace {

std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
        system_clock::now().time_since_epoch()).count();
}

std::size_t poll_write_cb(char* p, std::size_t s, std::size_t n, void* ud) {
    auto* str = static_cast<std::string*>(ud);
    str->append(p, s * n);
    return s * n;
}

bool poll_get(CURL* h, const std::string& url, std::string& body, long& status) {
    body.clear();
    struct curl_slist* hdrs = curl_slist_append(nullptr, "Accept: application/json");
    curl_easy_setopt(h, CURLOPT_URL,            url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPGET,        1L);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,     hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION,  poll_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,      &body);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, nullptr);
    curl_easy_setopt(h, CURLOPT_HEADERDATA,     nullptr);
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) return false;
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    return true;
}

} // namespace

RisexNativeVenue::RisexNativeVenue(Config cfg) : cfg_(std::move(cfg)) {
    // ----- OE (REST signer / place / cancel / nonce / target) -----
    OeConfig oe_cfg{};
    oe_cfg.rest_host    = cfg_.rest_host;
    oe_cfg.account      = gb::venue::hlsign::hex20(cfg_.account_hex);
    oe_cfg.signer_addr  = gb::venue::hlsign::hex20(cfg_.signer_addr_hex);
    oe_cfg.signer_priv  = gb::venue::hlsign::hex32(cfg_.signer_priv_hex);
    oe_cfg.no_trade     = cfg_.no_trade;
    for (const auto& m : cfg_.markets) {
        oe_cfg.markets.push_back({m.id, m.market_id, m.step_size, m.step_price});
    }
    oe_ = std::make_unique<OeClient>(std::move(oe_cfg));
    if (!oe_->init()) {
        std::fprintf(stderr, "[risex_venue] OE init failed: %s\n",
                      oe_->last_error().c_str());
        throw std::runtime_error("risex_venue OE init failed: " + oe_->last_error());
    }
    GB_LOG_INFO("venue", "risex_venue OE initialised target=ok");

    // ----- Recorder (optional) -----
    if (cfg_.record_to) {
        std::vector<Recorder::SymbolSpec> specs;
        specs.reserve(cfg_.markets.size());
        for (const auto& m : cfg_.markets) {
            specs.push_back({m.symbol, m.step_price, m.step_size});
        }
        rec_.emplace(*cfg_.record_to, std::span<const Recorder::SymbolSpec>(specs));
    }

    // ----- MD client -----
    MdClient::Config md_cfg{};
    md_cfg.host = cfg_.ws_host;
    for (const auto& m : cfg_.markets) {
        md_cfg.markets.push_back({m.id, m.market_id, m.step_size, m.step_price});
    }
    md_cfg.sink = [this](const Event& e) {
        if (rec_) rec_->record(e);
        enqueue(e);
    };
    md_ = std::make_unique<MdClient>(std::move(md_cfg));
    md_->start();

    // ----- User (private WS) -----
    UserClient::Config u_cfg{};
    u_cfg.host        = cfg_.ws_host;
    u_cfg.account     = gb::venue::hlsign::hex20(cfg_.account_hex);
    u_cfg.signer_addr = gb::venue::hlsign::hex20(cfg_.signer_addr_hex);
    u_cfg.signer_priv = gb::venue::hlsign::hex32(cfg_.signer_priv_hex);
    u_cfg.domain      = oe_->domain();
    for (const auto& m : cfg_.markets) {
        u_cfg.markets.push_back({m.id, m.market_id, m.step_size, m.step_price});
    }
    u_cfg.sink = [this](const Event& e) {
        // Dedupe Fills by resting_oid: the REST poller is the authoritative
        // source. If WS user-channel ever fires a Fill the poller has already
        // emitted for, drop the duplicate.
        if (const Fill* f = std::get_if<Fill>(&e)) {
            std::lock_guard lk(oids_mu_);
            if (!filled_oids_.insert(f->oid.v).second) return;
        }
        enqueue(e);
        // Note: we don't Recorder::record Acks/Fills — those are audit-log
        // events, not part of the canonical market-data .gbn.
    };
    user_ = std::make_unique<UserClient>(std::move(u_cfg));
    user_->start();

    // ----- 1 Hz heartbeat -----
    heartbeat_thr_ = std::thread([this] { heartbeat_loop(); });

    // ----- REST fills poller -----
    poll_thr_ = std::thread([this] { poll_loop(); });
}

RisexNativeVenue::~RisexNativeVenue() { shutdown(); }

void RisexNativeVenue::shutdown() noexcept {
    bool expected = false;
    if (!stop_.compare_exchange_strong(expected, true)) return;
    if (md_)   md_->stop();
    if (user_) user_->stop();
    if (heartbeat_thr_.joinable()) heartbeat_thr_.join();
    if (poll_thr_.joinable())      poll_thr_.join();
    q_cv_.notify_all();
    if (rec_) rec_->close();
}

void RisexNativeVenue::heartbeat_loop() {
    auto next = std::chrono::steady_clock::now()
                + std::chrono::nanoseconds(cfg_.heartbeat_ns);
    while (!stop_) {
        std::this_thread::sleep_until(next);
        if (stop_) break;
        Tick t;
        t.ts = TsNs{now_ns()};
        enqueue(Event{t});
        next += std::chrono::nanoseconds(cfg_.heartbeat_ns);
    }
}

const RisexNativeVenue::MarketSpec*
RisexNativeVenue::lookup_by_mkt(MarketId m) const noexcept {
    for (const auto& s : cfg_.markets) if (s.id.v == m.v) return &s;
    return nullptr;
}

const RisexNativeVenue::MarketSpec*
RisexNativeVenue::lookup_by_market_id(std::uint64_t mid) const noexcept {
    for (const auto& s : cfg_.markets) if (s.market_id == mid) return &s;
    return nullptr;
}

void RisexNativeVenue::enqueue(const Event& e) {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        q_.push(e);
    }
    q_cv_.notify_one();
}

void RisexNativeVenue::run_dispatch() {
    while (!stop_) {
        std::unique_lock<std::mutex> lk(q_mu_);
        q_cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
        while (!q_.empty()) {
            Event e = std::move(q_.front());
            q_.pop();
            lk.unlock();
            if (handler_) handler_(handler_ctx_, e);
            lk.lock();
        }
    }
}

void RisexNativeVenue::submit(const Action& a) {
    std::visit([this](const auto& act) {
        using T = std::decay_t<decltype(act)>;
        if constexpr (std::is_same_v<T, OrderIntent>) {
            const MarketSpec* m = lookup_by_mkt(act.mkt);
            if (!m) {
                std::fprintf(stderr, "[risex_venue] submit: unknown MarketId %u\n",
                              act.mkt.v);
                return;
            }
            PlaceOrder po{};
            po.market_id   = static_cast<std::uint16_t>(m->market_id);
            po.size_steps  = static_cast<std::uint32_t>(act.qty.v);
            po.price_ticks = static_cast<std::uint32_t>(act.price.v);
            po.side        = (act.side == gb::Side::Bid) ? Side::Long : Side::Short;
            po.stp_mode    = StpMode::ExpireMaker;
            po.order_type  = (act.type == gb::OrderType::Market) ? risex::OrderType::Market
                                                                  : risex::OrderType::Limit;
            po.post_only   = cfg_.post_only;
            po.reduce_only = act.reduce_only;
            po.tif         = (act.type == gb::OrderType::Market) ? TimeInForce::IOC
                                                                  : TimeInForce::GTC;
            po.client_order_id = act.client_id;

            auto r = oe_->place_order(po);
            // RISEx places are synchronous: by the time the REST 200 returns,
            // the order is sequenced + on the book (block already mined). The
            // orders-channel WS push that historically promoted Pending→Resting
            // is currently unreliable (recv loop blocks after subscribes — see
            // hl_native_ws), so we emit Resting directly from REST success and
            // use sc_order_id (wide id) as the OrderId. The (sc_oid, market_id,
            // client_id) → composite_oid map drives cancel resolution.
            Ack ack;
            ack.ts        = TsNs{now_ns()};
            ack.mkt       = act.mkt;
            ack.client_id = act.client_id;
            ack.reason    = 0;
            if (r.ok) {
                ack.state = AckState::Resting;
                const std::uint64_t sc_oid = std::strtoull(r.sc_order_id.c_str(), nullptr, 10);
                ack.oid   = OrderId{sc_oid};
                std::lock_guard lk(oids_mu_);
                resting_to_rec_[sc_oid] = OrderRec{
                    r.order_id, m->market_id, act.client_id,
                    act.price, act.qty, act.side};
            } else {
                ack.state = AckState::Reject;
                ack.oid   = OrderId{0};
            }
            enqueue(Event{ack});
        }
        else if constexpr (std::is_same_v<T, Cancel>) {
            const MarketSpec* m = lookup_by_mkt(act.mkt);
            if (!m) return;
            OrderRec rec;
            {
                std::lock_guard lk(oids_mu_);
                auto it = resting_to_rec_.find(act.oid.v);
                if (it == resting_to_rec_.end()) {
                    Ack ack;
                    ack.ts        = TsNs{now_ns()};
                    ack.mkt       = act.mkt;
                    ack.oid       = act.oid;
                    ack.client_id = 0;
                    ack.state     = AckState::Reject;
                    ack.reason    = 1;
                    enqueue(Event{ack});
                    return;
                }
                rec = it->second;
            }
            // First try WS-cached true resting_id (fast path).
            std::uint64_t resting = user_->resting_for(rec.composite_oid);
            CancelResult r;
            if (resting != 0) {
                r = oe_->cancel_order(rec.market_id, resting, rec.composite_oid);
            } else {
                r = oe_->cancel_by_order_id(rec.market_id, rec.composite_oid);
            }
            Ack ack;
            ack.ts        = TsNs{now_ns()};
            ack.mkt       = act.mkt;
            ack.oid       = act.oid;
            ack.client_id = rec.client_id;
            ack.state     = r.ok ? AckState::Cancel : AckState::Reject;
            ack.reason    = r.ok ? 0 : 2;
            enqueue(Event{ack});
            if (r.ok) {
                std::lock_guard lk(oids_mu_);
                resting_to_rec_.erase(act.oid.v);
            }
        }
    }, a);
}

void RisexNativeVenue::poll_loop() {
    CURL* h = curl_easy_init();
    if (!h) {
        std::fprintf(stderr, "[risex_venue] poll_loop: curl_easy_init failed\n");
        return;
    }
    curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(h, CURLOPT_TIMEOUT,        4L);
    curl_easy_setopt(h, CURLOPT_USERAGENT,
                      "gb2-risex-poll/1.0 (libcurl)");

    // /v1/orders/open is a public REST endpoint (no signing). We hit it once
    // per market every ~poll_period_ms; the diff against resting_to_rec_ is
    // the fill signal. RISEx mint→include latency is ~400ms so 1.5s catches
    // fills within ~2s end-to-end.
    constexpr int poll_period_ms = 1500;

    // Cache account_hex lowercased once; /v1/orders/open is case-sensitive on
    // some routers and the canonical form is lower-case.
    std::string account_hex = cfg_.account_hex;
    for (char& c : account_hex)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    if (account_hex.size() < 2 || account_hex[0] != '0' || account_hex[1] != 'x')
        account_hex = "0x" + account_hex;

    auto next = std::chrono::steady_clock::now()
                + std::chrono::milliseconds(poll_period_ms);
    while (!stop_) {
        std::this_thread::sleep_until(next);
        if (stop_) break;
        next = std::chrono::steady_clock::now()
               + std::chrono::milliseconds(poll_period_ms);

        for (const auto& m : cfg_.markets) {
            const std::string url =
                "https://" + cfg_.rest_host
                + "/v1/orders/open?account=" + account_hex
                + "&market_id=" + std::to_string(m.market_id);
            std::string body; long status = 0;
            if (!poll_get(h, url, body, status) || status != 200) {
                // Transient network/HTTP errors are common; don't tear down on them.
                continue;
            }

            std::unordered_set<std::uint64_t> open_oids;
            try {
                auto v = mj::parse(body);
                const auto& arr = v["data"]["orders"];
                if (arr.is_array()) {
                    for (std::size_t i = 0; i < arr.size(); ++i) {
                        const auto& o = arr[i];
                        std::uint64_t r = 0;
                        if (o["resting_order_id"].is_string()) {
                            r = std::strtoull(
                                o["resting_order_id"].as_string().c_str(),
                                nullptr, 10);
                        } else if (o["resting_order_id"].is_number()) {
                            r = static_cast<std::uint64_t>(
                                o["resting_order_id"].as_int64());
                        }
                        if (r) open_oids.insert(r);
                    }
                }
            } catch (...) {
                continue;
            }

            // Diff resting_to_rec_ (for this market) against open_oids.
            // Anything missing is treated as a maker fill. Cancels are
            // pre-erased in the Cancel handler so they don't show up here.
            std::vector<std::pair<std::uint64_t, OrderRec>> filled;
            {
                std::lock_guard lk(oids_mu_);
                for (auto it = resting_to_rec_.begin();
                     it != resting_to_rec_.end(); ) {
                    if (it->second.market_id != m.market_id) { ++it; continue; }
                    if (open_oids.count(it->first) == 0) {
                        if (filled_oids_.insert(it->first).second) {
                            filled.emplace_back(it->first, it->second);
                        }
                        it = resting_to_rec_.erase(it);
                    } else {
                        ++it;
                    }
                }
            }

            for (const auto& [oid, rec] : filled) {
                Fill f;
                f.ts        = TsNs{now_ns()};
                f.mkt       = m.id;
                f.oid       = OrderId{oid};
                f.client_id = rec.client_id;
                f.price     = rec.price;
                f.qty       = rec.qty;
                f.side      = rec.side;
                f.maker     = true;
                f.fee_usd   = 0.0;
                std::fprintf(stderr,
                    "[risex_venue] poll-Fill mkt=%u oid=%llu cid=%u "
                    "side=%s px=%lld qty=%lld\n",
                    m.id.v,
                    static_cast<unsigned long long>(oid),
                    rec.client_id,
                    rec.side == gb::Side::Bid ? "BUY" : "SELL",
                    static_cast<long long>(rec.price.v),
                    static_cast<long long>(rec.qty.v));
                enqueue(Event{f});
            }
        }
    }
    curl_easy_cleanup(h);
}

} // namespace gb::venue::risex
