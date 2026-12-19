// venue/hl_native_md.cpp — parse HL WS frames → Event.
//
// HL frame shapes (April 2025 schema):
//
//   l2Book:
//     {"channel":"l2Book","data":{
//       "coin":"BTC","time":<ms>,
//       "levels":[[{"px":"...","sz":"...","n":N}, ...],   // bids
//                 [{"px":"...","sz":"...","n":N}, ...]]}} // asks
//   trades:
//     {"channel":"trades","data":[
//        {"coin":"BTC","side":"B"|"A","px":"...","sz":"...",
//         "time":<ms>,"hash":"0x...","tid":<int>}, ...]}
//   activeAssetCtx:
//     {"channel":"activeAssetCtx","data":{
//       "coin":"BTC","ctx":{"funding":"...","openInterest":"...",
//                            "markPx":"...","oraclePx":"...",
//                            "premium":"...","prevDayPx":"...",
//                            "dayNtlVlm":"...","midPx":"..."}}}
//
// We map:
//   trades       → Trade events (per element of the array)
//   l2Book level → BookDiff per level (qty=0 means delete; HL sends full
//                  snapshots so we synthesise diffs against our running mirror)
//   ctx          → MarkPrice + OpenInterest events. The `funding` field on
//                  ctx is the CURRENT-HOUR predicted rate, pushed every
//                  ~1s — NOT a settlement event. POMS::apply_funding treats
//                  each Funding event as a payment of `position_usd × rate`,
//                  so emitting per-tick funding here over-charges by ~3500×
//                  per hour. Real HL funding settles hourly via the
//                  userFunding REST endpoint; if/when we wire that in, emit
//                  Funding from there with the actual settled usdc amount.
//
// l2Book sub-strategy: for the first frame on a coin, emit a BookSnapshot.
// For subsequent frames, compare against the cached state and emit one
// BookDiff per changed level. Keeps the .gbn recording small.

#include "hl_native_md.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <unordered_map>

#include "../core/util/tid_dedup.hpp"

#include "../core/log.hpp"
#include "third_party/mini_json.hpp"

namespace gb::venue::hlnative {

namespace {

// Wall-clock nanoseconds since the Unix epoch. Used for both recv_ts
// (so it's directly comparable to Tardis `local_timestamp`) and for
// exchange_ts on HL frames that don't carry their own timestamp (the
// activeAssetCtx channel — funding / OI / mark — has no `time` field).
std::int64_t now_ns() noexcept {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(
        system_clock::now().time_since_epoch()).count();
}

double parse_d(const mj::Value& v, double dflt = 0.0) noexcept {
    if (v.is_string()) {
        try { return std::stod(v.as_string()); } catch (...) { return dflt; }
    }
    if (v.is_number()) {
        try { return v.as_double(); } catch (...) { return dflt; }
    }
    return dflt;
}

std::int64_t parse_i(const mj::Value& v, std::int64_t dflt = 0) noexcept {
    if (v.is_number()) {
        try { return v.as_int64(); } catch (...) { return dflt; }
    }
    if (v.is_string()) {
        try { return std::stoll(v.as_string()); } catch (...) { return dflt; }
    }
    return dflt;
}

// Convert HL string price/size to integer ticks/lots given the market spec.
inline std::int64_t to_ticks(double px, double tick) noexcept {
    return static_cast<std::int64_t>(std::llround(px / tick));
}
inline std::int64_t to_lots(double sz, double lot) noexcept {
    return static_cast<std::int64_t>(std::llround(sz / lot));
}

} // namespace

class MdClient::Impl {
public:
    struct SideMirror { std::map<std::int64_t, std::int64_t> levels; };  // ticks → lots
    std::unordered_map<std::string, std::pair<SideMirror, SideMirror>> books_;
    std::unordered_map<std::string, bool>                              primed_;

    // Bounded LRU dedup of trade ids. On WS reconnect HL replays buffered
    // trades; without this guard the .gbn ends up with ~100 dup tids per
    // market per day (2026-06-04 capture) which pollutes sim replay with
    // phantom fills.
    util::TidDedup tid_dedup_{};
};

MdClient::MdClient(Config cfg) : cfg_(std::move(cfg)) {}
MdClient::~MdClient() { stop(); }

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
    int  backoff_ms       = 500;
    int  reconnect_count  = 0;
    auto t_disconnect     = std::chrono::steady_clock::now();
    while (!stop_) {
        if (!ws_.connect(cfg_.host, cfg_.port, cfg_.path)) {
            GB_LOG_WARN("venue",
                "hl_native_md connect to %s:%s%s failed: %s; retry in %dms",
                cfg_.host.c_str(), cfg_.port.c_str(), cfg_.path.c_str(),
                ws_.last_error().c_str(), backoff_ms);
            std::this_thread::sleep_for(std::chrono::milliseconds(backoff_ms));
            backoff_ms = std::min(backoff_ms * 2, 30'000);
            continue;
        }
        if (reconnect_count > 0) {
            // Reconnect marker — emit a single, greppable WARN line that
            // post-mortem analysis can use to filter affected windows in
            // the recorder .gbn. The 2026-06-04 incident had 339 s of
            // recv_ts drift around a silent reconnect with no signal in
            // any log; this fixes that observability gap. TidDedup in
            // dispatch_frame already drops the replayed trades, but the
            // book stream can still re-snapshot — analyzers may want to
            // ignore book activity for ~30 s after a reconnect.
            using namespace std::chrono;
            const auto gap_ms = duration_cast<milliseconds>(
                steady_clock::now() - t_disconnect).count();
            GB_LOG_WARN("venue",
                "hl_native_md WS RECONNECT #%d after %lld ms downtime to %s%s",
                reconnect_count, static_cast<long long>(gap_ms),
                cfg_.host.c_str(), cfg_.path.c_str());
        } else {
            GB_LOG_INFO("venue", "hl_native_md connected to %s%s",
                         cfg_.host.c_str(), cfg_.path.c_str());
        }
        backoff_ms = 500;
        subscribe_all();
        std::string buf;
        while (!stop_ && ws_.recv_text(buf)) {
            try { dispatch_frame(buf); }
            catch (const std::exception& e) {
                std::fprintf(stderr, "[hl_native_md] parse error: %s on %.*s\n",
                              e.what(), std::min<int>(120, (int)buf.size()), buf.data());
            }
        }
        GB_LOG_WARN("venue", "hl_native_md WS DISCONNECT: %s",
                     ws_.last_error().c_str());
        t_disconnect    = std::chrono::steady_clock::now();
        reconnect_count += 1;
    }
}

void MdClient::subscribe_all() {
    for (const auto& m : cfg_.markets) {
        // l2Book
        std::string sub = R"({"method":"subscribe","subscription":{"type":"l2Book","coin":")"
                        + m.symbol + R"("}})";
        ws_.send_text(sub);
        // trades
        sub = R"({"method":"subscribe","subscription":{"type":"trades","coin":")"
            + m.symbol + R"("}})";
        ws_.send_text(sub);
        // activeAssetCtx (funding / OI / mark)
        sub = R"({"method":"subscribe","subscription":{"type":"activeAssetCtx","coin":")"
            + m.symbol + R"("}})";
        ws_.send_text(sub);
    }
}

void MdClient::dispatch_frame(const std::string& json) {
    auto v = mj::parse(json);
    if (!v.is_object()) return;
    const std::string ch = v["channel"].is_string() ? v["channel"].as_string() : "";
    if (ch.empty()) return;
    const auto& data = v["data"];

    // Map HL coin name → our MarketId by walking the configured list.
    auto coin_to_mkt = [&](const std::string& coin) -> const MdMarket* {
        for (const auto& m : cfg_.markets) if (m.symbol == coin) return &m;
        return nullptr;
    };

    if (ch == "trades") {
        if (!data.is_array()) return;
        if (!impl_) impl_ = std::make_unique<Impl>();
        for (std::size_t i = 0; i < data.size(); ++i) {
            const auto& t = data[i];
            const std::string coin = t["coin"].is_string() ? t["coin"].as_string() : "";
            const MdMarket* m = coin_to_mkt(coin);
            if (!m) continue;
            const std::uint64_t tid = static_cast<std::uint64_t>(parse_i(t["tid"], 0));
            // Dedup by tid: on WS reconnect HL replays buffered trades.
            // Without this guard the .gbn ends up with ~100 dup tids per
            // market per day (2026-06-04 capture), which pollutes sim
            // replay with phantom fills.
            if (!impl_->tid_dedup_.note(tid)) continue;
            const std::int64_t ex_ts_ns = parse_i(t["time"], 0) * 1'000'000;
            Trade ev;
            ev.recv_ts     = TsNs{now_ns()};
            ev.exchange_ts = TsNs{ex_ts_ns};
            ev.mkt         = m->id;
            ev.price       = Ticks{to_ticks(parse_d(t["px"]), m->tick_size)};
            ev.qty         = Lots{to_lots(parse_d(t["sz"]), m->lot_size)};
            ev.aggressor   = (t["side"].is_string() && t["side"].as_string() == "B")
                              ? Side::Ask : Side::Bid;  // HL "B"=buy taker→ate ask
            ev.id          = tid;
            emit(Event{ev});
        }
        return;
    }

    if (ch == "l2Book") {
        if (!data.is_object()) return;
        const std::string coin = data["coin"].is_string() ? data["coin"].as_string() : "";
        const MdMarket* m = coin_to_mkt(coin);
        if (!m) return;
        const std::int64_t ex_ts_ns = parse_i(data["time"], 0) * 1'000'000;
        const TsNs recv{now_ns()}, exch{ex_ts_ns};
        const auto& levels = data["levels"];
        if (!levels.is_array() || levels.size() < 2) return;

        // First frame for this coin: emit a full BookSnapshot, prime mirror.
        // BookSnapshot has a single `ts` field which the Recorder copies into
        // both exchange_ts_ns and recv_ts_ns. Use HL's `time` (exch) so the
        // snapshot's exchange_ts matches what Tardis publishes for the same
        // frame — recv_ts is best-effort cross-source anyway.
        if (!impl_) impl_ = std::make_unique<Impl>();
        if (!impl_->primed_[coin]) {
            BookSnapshot snap;
            snap.ts = exch;
            snap.mkt = m->id;
            auto load_side = [&](int side_idx, std::vector<gb::Level>& out,
                                  Impl::SideMirror& mirror) {
                mirror.levels.clear();
                if (!levels[side_idx].is_array()) return;
                for (std::size_t i = 0; i < levels[side_idx].size(); ++i) {
                    const auto& lvl = levels[side_idx][i];
                    const std::int64_t p = to_ticks(parse_d(lvl["px"]), m->tick_size);
                    const std::int64_t q = to_lots (parse_d(lvl["sz"]), m->lot_size);
                    out.push_back({Ticks{p}, Lots{q}});
                    mirror.levels[p] = q;
                }
            };
            load_side(0, snap.bids, impl_->books_[coin].first);
            load_side(1, snap.asks, impl_->books_[coin].second);
            impl_->primed_[coin] = true;
            emit(Event{snap});
            return;
        }

        // Subsequent frame: diff against mirror, emit BookDiff per change.
        auto diff_side = [&](int side_idx, gb::Side side, Impl::SideMirror& mirror) {
            std::map<std::int64_t, std::int64_t> incoming;
            if (levels[side_idx].is_array()) {
                for (std::size_t i = 0; i < levels[side_idx].size(); ++i) {
                    const auto& lvl = levels[side_idx][i];
                    incoming[to_ticks(parse_d(lvl["px"]), m->tick_size)] =
                        to_lots(parse_d(lvl["sz"]), m->lot_size);
                }
            }
            // Changes / new
            for (const auto& [p, q] : incoming) {
                auto it = mirror.levels.find(p);
                if (it == mirror.levels.end() || it->second != q) {
                    BookDiff d{recv, exch, m->id, side, Ticks{p}, Lots{q}};
                    emit(Event{d});
                }
            }
            // Deletions: levels in mirror but not in incoming → qty=0
            for (const auto& [p, _] : mirror.levels) {
                if (!incoming.count(p)) {
                    BookDiff d{recv, exch, m->id, side, Ticks{p}, Lots{0}};
                    emit(Event{d});
                }
            }
            mirror.levels = std::move(incoming);
        };
        diff_side(0, Side::Bid, impl_->books_[coin].first);
        diff_side(1, Side::Ask, impl_->books_[coin].second);
        return;
    }

    if (ch == "activeAssetCtx") {
        if (!data.is_object()) return;
        const std::string coin = data["coin"].is_string() ? data["coin"].as_string() : "";
        const MdMarket* m = coin_to_mkt(coin);
        if (!m) return;
        const auto& cx = data["ctx"];
        if (!cx.is_object()) return;
        const TsNs recv{now_ns()};
        // Mark price
        if (cx["markPx"].is_string() || cx["markPx"].is_number()) {
            MarkPrice mp;
            mp.ts = recv; mp.mkt = m->id;
            mp.price = Ticks{to_ticks(parse_d(cx["markPx"]), m->tick_size)};
            emit(Event{mp});
        }
        // Open interest (HL gives it in coin units)
        if (cx["openInterest"].is_string() || cx["openInterest"].is_number()) {
            OpenInterest oi;
            oi.ts = recv; oi.mkt = m->id;
            oi.contracts = parse_d(cx["openInterest"]);
            emit(Event{oi});
        }
        // Funding rate: intentionally NOT emitted from this per-tick channel.
        // ctx.funding is the predicted hourly rate (pushed every ~1s), not a
        // settlement. Emitting it here makes POMS charge funding ~3500× per
        // hour and corrupts mtm/cash. Real settlements come from userFunding
        // (REST poll) — wire there when we need accurate funding accounting.
        return;
    }
    // subscriptionResponse, error, etc. — silently ignored
}

} // namespace gb::venue::hlnative
