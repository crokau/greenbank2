// venue/hl_price_watch.cpp — HL BBO subscriber implementation.

#include "hl_price_watch.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>

#include "third_party/mini_json.hpp"

namespace gb::venue::hlwatch {

namespace {

std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
        system_clock::now().time_since_epoch()).count();
}

std::int64_t px_to_cents(const mj::Value& v) noexcept {
    double d = 0.0;
    if (v.is_string()) {
        try { d = std::stod(v.as_string()); } catch (...) { return 0; }
    } else if (v.is_number()) {
        try { d = v.as_double(); } catch (...) { return 0; }
    } else {
        return 0;
    }
    return static_cast<std::int64_t>(std::llround(d * 100.0));
}

} // namespace

HlPriceWatch::HlPriceWatch(Config cfg) : cfg_(std::move(cfg)) {}
HlPriceWatch::~HlPriceWatch() { stop(); }

void HlPriceWatch::start() {
    stop_     = false;
    worker_   = std::thread([this] { thread_main();   });
    watchdog_ = std::thread([this] { watchdog_main(); });
}

void HlPriceWatch::stop() noexcept {
    stop_ = true;
    ws_.close();
    if (worker_.joinable())   worker_.join();
    if (watchdog_.joinable()) watchdog_.join();
}

// Watchdog: if no WS frame has arrived for `stall_timeout_ms`, force-close the
// connection so the recv loop returns and thread_main reconnects. This handles
// cases where the BIO_read socket-timeout sometimes doesn't fire and recv_text
// blocks indefinitely after the subscribe ACK.
void HlPriceWatch::watchdog_main() {
    while (!stop_) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (stop_) break;
        const auto last = last_frame_ns_.load(std::memory_order_relaxed);
        if (last == 0) continue;   // never connected; let thread_main retry
        const auto idle_ms = (now_ns() - last) / 1'000'000LL;
        if (idle_ms > cfg_.stall_timeout_ms) {
            std::fprintf(stderr,
                "[hl_watch] WATCHDOG stall idle_ms=%lld > %d; force-close\n",
                static_cast<long long>(idle_ms), cfg_.stall_timeout_ms);
            // Mark as if-never-seen so the watchdog doesn't fire again until
            // post-reconnect frames re-arm it.
            last_frame_ns_.store(0, std::memory_order_relaxed);
            ws_.close();
        }
    }
}

void HlPriceWatch::thread_main() {
    int backoff_ms = 500;
    while (!stop_) {
        if (!ws_.connect(cfg_.host, cfg_.port, cfg_.path)) {
            std::fprintf(stderr, "[hl_watch] connect failed: %s; retry %dms\n",
                          ws_.last_error().c_str(), backoff_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, 30'000);
            continue;
        }
        backoff_ms = 500;
        std::string sub =
            R"({"method":"subscribe","subscription":{"type":"bbo","coin":")"
            + cfg_.coin + R"("}})";
        ws_.send_text(sub);
        std::fprintf(stderr, "[hl_watch] subscribed bbo coin=%s\n", cfg_.coin.c_str());
        // Arm the watchdog clock so a hung post-subscribe recv triggers a
        // reconnect after stall_timeout_ms.
        last_frame_ns_.store(now_ns(), std::memory_order_relaxed);

        std::string buf;
        while (!stop_ && ws_.recv_text(buf)) {
            const auto seen = frame_count_.fetch_add(1, std::memory_order_relaxed) + 1;
            last_frame_ns_.store(now_ns(), std::memory_order_relaxed);
            if (seen == 1) {
                std::fprintf(stderr,
                    "[hl_watch] first frame (%zu bytes): %.180s\n",
                    buf.size(), buf.c_str());
            } else if ((seen % 5000) == 0) {
                std::fprintf(stderr,
                    "[hl_watch] frames=%llu bid_c=%lld ask_c=%lld\n",
                    static_cast<unsigned long long>(seen),
                    static_cast<long long>(bid_cents_.load(std::memory_order_relaxed)),
                    static_cast<long long>(ask_cents_.load(std::memory_order_relaxed)));
            }
            try { dispatch_frame(buf); }
            catch (const std::exception& e) {
                std::fprintf(stderr, "[hl_watch] parse: %s\n", e.what());
            }
        }
        std::fprintf(stderr, "[hl_watch] disconnected: %s\n",
                      ws_.last_error().c_str());
    }
}

// HL bbo frame: {"channel":"bbo","data":{"coin":"BTC","time":...,
//   "bbo":[{"px":"73892.5","sz":"...","n":N},{"px":"73893.0",...}]}}
// First element = bid, second = ask. Either can be null on a one-sided book.
void HlPriceWatch::dispatch_frame(const std::string& json) {
    auto v = mj::parse(json);
    if (!v.is_object()) return;
    const std::string ch = v["channel"].is_string() ? v["channel"].as_string() : "";
    if (ch != "bbo") return;
    const auto& data = v["data"];
    if (!data.is_object()) return;
    const auto& bbo = data["bbo"];
    if (!bbo.is_array() || bbo.size() < 2) return;
    const auto bid_c = px_to_cents(bbo[0]["px"]);
    const auto ask_c = px_to_cents(bbo[1]["px"]);
    if (bid_c > 0) bid_cents_.store(bid_c, std::memory_order_relaxed);
    if (ask_c > 0) ask_cents_.store(ask_c, std::memory_order_relaxed);
    last_update_ns_.store(now_ns(), std::memory_order_relaxed);
}

} // namespace gb::venue::hlwatch
