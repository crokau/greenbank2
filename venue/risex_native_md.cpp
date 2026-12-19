// venue/risex_native_md.cpp — parse RISEx WS frames → Event.
//
// RISEx public-channel JSON envelope:
//   {
//     "channel":  "orderbook" | "trades",
//     "type":     "snapshot" | "update",
//     "market_id": "1",
//     "data":      { ... per-channel payload ... },
//     "block_timestamp": "1703123457000000000",   // exchange_ts (ns)
//     "timestamp":       "1703123457123456789"    // server recv_ts (ns)
//   }
//
// orderbook.data:
//   { "market_id": 1,
//     "bids": [ {"price":"<wei>","quantity":"<wei>", ...}, ... ],
//     "asks": [ ... ] }
//
//   - snapshot → emit one BookSnapshot
//   - update   → emit one BookDiff per level (incremental; qty=0 deletes)
//
// trades.data:
//   { "id": "<maker_oid>:<taker_oid>", "maker_side": 0|1,
//     "price": "50000.5", "size": "1.25", ... }
//
//   - maker_side 0 (maker Long) → taker was Short → aggressor hit Bid
//   - maker_side 1 (maker Short)→ taker was Long  → aggressor lifted Ask
//
// Wei conversion: orderbook prices/sizes are 18-decimal wei strings; we
// parse them into __uint128_t then divide by a precomputed per-market
// divisor to land integer ticks/lots. Trade prices are decimal-formatted
// strings (no wei), parsed as double then quantised.

#include "risex_native_md.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>

#include "../core/log.hpp"
#include "third_party/mini_json.hpp"

namespace gb::venue::risex {

namespace {

std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
        system_clock::now().time_since_epoch()).count();
}

// Parse an arbitrary decimal string into a __uint128_t. Stops at first
// non-digit. Returns 0 on empty / malformed input.
__uint128_t parse_u128_dec(std::string_view s) noexcept {
    __uint128_t v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') break;
        v = v * 10 + static_cast<unsigned>(c - '0');
    }
    return v;
}

double parse_decimal(const mj::Value& v, double dflt = 0.0) noexcept {
    if (v.is_string()) { try { return std::stod(v.as_string()); } catch (...) {} }
    if (v.is_number()) { try { return v.as_double();          } catch (...) {} }
    return dflt;
}

// String *or* number → __uint128_t (used for ns timestamps and wei).
__uint128_t parse_u128_any(const mj::Value& v) noexcept {
    if (v.is_string()) return parse_u128_dec(v.as_string());
    if (v.is_number()) { try { return static_cast<__uint128_t>(v.as_int64()); } catch (...) {} }
    return 0;
}

std::uint64_t parse_u64_any(const mj::Value& v) noexcept {
    return static_cast<std::uint64_t>(parse_u128_any(v));
}

std::int64_t parse_i64_any(const mj::Value& v) noexcept {
    if (v.is_string()) {
        try { return std::stoll(v.as_string()); } catch (...) { return 0; }
    }
    if (v.is_number()) {
        try { return v.as_int64(); } catch (...) { return 0; }
    }
    return 0;
}

} // namespace

MdClient::MdClient(Config cfg) : cfg_(std::move(cfg)) {}
MdClient::~MdClient() { stop(); }

const MdMarket* MdClient::lookup(std::uint64_t market_id) const noexcept {
    for (const auto& m : cfg_.markets) if (m.market_id == market_id) return &m;
    return nullptr;
}

void MdClient::start() {
    stop_ = false;
    worker_ = std::thread([this] { thread_main(); });
}

void MdClient::stop() noexcept {
    stop_ = true;
    ws_.close();
    if (worker_.joinable()) worker_.join();
}

void MdClient::thread_main() {
    ws_.set_keepalive_payload(R"({"op":"ping"})");
    int backoff_ms = 500;
    while (!stop_) {
        if (!ws_.connect(cfg_.host, cfg_.port, cfg_.path)) {
            GB_LOG_WARN("venue",
                "risex_native_md connect to %s:%s%s failed: %s; retry in %dms",
                cfg_.host.c_str(), cfg_.port.c_str(), cfg_.path.c_str(),
                ws_.last_error().c_str(), backoff_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, 30'000);
            continue;
        }
        GB_LOG_INFO("venue", "risex_native_md connected to %s%s",
                     cfg_.host.c_str(), cfg_.path.c_str());
        backoff_ms = 500;
        subscribe_all();
        std::string buf;
        while (!stop_ && ws_.recv_text(buf)) {
            try { dispatch_frame(buf); }
            catch (const std::exception& e) {
                std::fprintf(stderr, "[risex_native_md] parse error: %s on %.*s\n",
                              e.what(), std::min<int>(160, (int)buf.size()), buf.data());
            }
        }
        GB_LOG_WARN("venue", "risex_native_md disconnected: %s",
                     ws_.last_error().c_str());
    }
}

void MdClient::subscribe_all() {
    if (cfg_.markets.empty()) return;
    // Build a single market_ids array used by both channels.
    std::string ids = "[";
    for (std::size_t i = 0; i < cfg_.markets.size(); ++i) {
        if (i) ids.push_back(',');
        ids += std::to_string(cfg_.markets[i].market_id);
    }
    ids.push_back(']');

    ws_.send_text(R"({"method":"subscribe","params":{"channel":"orderbook","market_ids":)"
                   + ids + R"(}})");
    ws_.send_text(R"({"method":"subscribe","params":{"channel":"trades","market_ids":)"
                   + ids + R"(}})");
}

void MdClient::dispatch_frame(const std::string& json) {
    auto v = mj::parse(json);
    if (!v.is_object()) return;

    // Server responses to subscribe / errors / pongs don't carry a `data`
    // field we care about — ignore quietly.
    const std::string ch = v["channel"].is_string() ? v["channel"].as_string() : "";
    if (ch.empty()) return;

    const auto& data = v["data"];
    const std::int64_t recv = static_cast<std::int64_t>(parse_u128_any(v["timestamp"]));
    const std::int64_t exch = static_cast<std::int64_t>(parse_u128_any(v["block_timestamp"]));
    const std::int64_t recv_ts_ns = recv ? recv : now_ns();
    const std::int64_t exch_ts_ns = exch ? exch : recv_ts_ns;

    if (ch == "orderbook") {
        if (!data.is_object()) return;
        const std::uint64_t mid = parse_u64_any(data["market_id"]);
        const MdMarket* m = lookup(mid);
        if (!m) return;

        const std::string type = v["type"].is_string() ? v["type"].as_string() : "";

        // Live WS sends decimal-formatted strings ("74926.4"), not wei —
        // contrary to what the docs orderbook-channel page implied. Verified
        // against /v1/orderbook and live ws frames 2026-05-31.
        auto level_to_tick_lot = [&](const mj::Value& lvl,
                                       std::int64_t& tick, std::int64_t& lot) {
            const double px = parse_decimal(lvl["price"]);
            const double qq = parse_decimal(lvl["quantity"]);
            tick = static_cast<std::int64_t>(std::llround(px / m->step_price));
            lot  = static_cast<std::int64_t>(std::llround(qq / m->step_size));
        };

        if (type == "snapshot") {
            BookSnapshot snap;
            snap.ts  = TsNs{exch_ts_ns};
            snap.mkt = m->id;
            if (data["bids"].is_array()) {
                for (std::size_t i = 0; i < data["bids"].size(); ++i) {
                    std::int64_t t = 0, l = 0;
                    level_to_tick_lot(data["bids"][i], t, l);
                    snap.bids.push_back({Ticks{t}, Lots{l}});
                }
            }
            if (data["asks"].is_array()) {
                for (std::size_t i = 0; i < data["asks"].size(); ++i) {
                    std::int64_t t = 0, l = 0;
                    level_to_tick_lot(data["asks"][i], t, l);
                    snap.asks.push_back({Ticks{t}, Lots{l}});
                }
            }
            emit(Event{snap});
            return;
        }

        // Update: one BookDiff per level. quantity == 0 means delete.
        const TsNs recv_t{recv_ts_ns}, exch_t{exch_ts_ns};
        if (data["bids"].is_array()) {
            for (std::size_t i = 0; i < data["bids"].size(); ++i) {
                std::int64_t t = 0, l = 0;
                level_to_tick_lot(data["bids"][i], t, l);
                BookDiff d{recv_t, exch_t, m->id, Side::Bid, Ticks{t}, Lots{l}};
                emit(Event{d});
            }
        }
        if (data["asks"].is_array()) {
            for (std::size_t i = 0; i < data["asks"].size(); ++i) {
                std::int64_t t = 0, l = 0;
                level_to_tick_lot(data["asks"][i], t, l);
                BookDiff d{recv_t, exch_t, m->id, Side::Ask, Ticks{t}, Lots{l}};
                emit(Event{d});
            }
        }
        return;
    }

    if (ch == "trades") {
        if (!data.is_object()) return;
        // Trades channel puts market_id at the TOP LEVEL of the frame, not
        // inside `data` (orderbook puts it both places). Also it carries
        // `worker_timestamp` (ns) instead of block_timestamp/timestamp.
        // Verified live ws.rise.trade 2026-05-31.
        const std::uint64_t mid = parse_u64_any(v["market_id"]);
        const MdMarket* m = lookup(mid);
        if (!m) return;

        // trades.data uses decimal-string price/size, NOT wei.
        const double px = parse_decimal(data["price"]);
        const double sz = parse_decimal(data["size"]);
        const std::int64_t maker_side = parse_i64_any(data["maker_side"]);

        const std::int64_t wts = static_cast<std::int64_t>(parse_u128_any(v["worker_timestamp"]));
        const std::int64_t trade_exch_ts = wts ? wts : exch_ts_ns;

        Trade ev;
        ev.recv_ts     = TsNs{recv_ts_ns};
        ev.exchange_ts = TsNs{trade_exch_ts};
        ev.mkt         = m->id;
        ev.price       = Ticks{static_cast<std::int64_t>(std::llround(px / m->step_price))};
        ev.qty         = Lots {static_cast<std::int64_t>(std::llround(sz / m->step_size))};
        // maker_side 0 = maker Long → taker Short → aggressor hit the Bid.
        // maker_side 1 = maker Short → taker Long → aggressor lifted the Ask.
        ev.aggressor   = (maker_side == 0) ? Side::Bid : Side::Ask;
        ev.id          = static_cast<std::uint64_t>(
                            parse_u64_any(data["taker_order_id"]));
        emit(Event{ev});
        return;
    }

    // Other channels (oracle, ticker, funding) — TODO.
}

} // namespace gb::venue::risex
