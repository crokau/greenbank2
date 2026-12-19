// tools/risex_harvest/main.cpp — RISEx public REST trade history → canonical .gbn.
//
// Walks /v1/markets/id/{market_id}/trade-history backward in time, builds a
// gb::Trade for each row, and feeds them through the standard Recorder so the
// resulting .gbn is byte-identical (per symbol) to what the live MdClient
// would record over WS. SimVenue can then replay either source with no
// special-case code — the same equivalence we have for HL.
//
// What this CAN backfill:
//   - Trades (public market trades, with block_timestamp = exchange_ts, no
//     server recv_ts available historically; we fill recv_ts == exchange_ts
//     since this is offline ingest, mirroring the gb_ingest convention.)
//
// What this CANNOT backfill (RISEx has no public archive):
//   - L2 book state. RISEx does not expose historical orderbook snapshots.
//     Books only exist in live WS recordings (md-collect / Recorder running
//     in real time).
//   - Per-account fills (those need auth + are per-account, not market-wide).
//
// Usage:
//   risex_harvest \
//      --market-id 1 \
//      --symbol BTC \
//      --start-ns 1779000000000000000 \
//      --end-ns   1780000000000000000 \
//      --step-price 0.1  --step-size 0.000001 \
//      --out data/risex/BTC
//
// Output: data/risex/BTC.trades.gbn  (plus empty book/meta/lifecycle files
//         created by Recorder — discarded by downstream consumers).

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <curl/curl.h>

#include "../../core/event.hpp"
#include "../../venue/recorder.hpp"
#include "../../venue/third_party/mini_json.hpp"

using namespace gb;

namespace {

std::size_t curl_write_cb(char* p, std::size_t s, std::size_t n, void* ud) {
    static_cast<std::string*>(ud)->append(p, s * n);
    return s * n;
}

bool do_get(CURL* h, const std::string& url, std::string& body, long& status) {
    body.clear();
    struct curl_slist* hdrs = curl_slist_append(nullptr, "Accept: application/json");
    curl_easy_setopt(h, CURLOPT_URL,           url.c_str());
    curl_easy_setopt(h, CURLOPT_HTTPGET,       1L);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER,    hdrs);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(h, CURLOPT_WRITEDATA,     &body);
    curl_easy_setopt(h, CURLOPT_TIMEOUT,       15L);
    CURLcode rc = curl_easy_perform(h);
    curl_slist_free_all(hdrs);
    if (rc != CURLE_OK) {
        std::fprintf(stderr, "[harvest] curl: %s\n", curl_easy_strerror(rc));
        return false;
    }
    curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
    return true;
}

double parse_d(const venue::mj::Value& v, double dflt = 0.0) {
    if (v.is_string()) { try { return std::stod(v.as_string()); } catch (...) {} }
    if (v.is_number()) { try { return v.as_double();          } catch (...) {} }
    return dflt;
}

std::int64_t parse_i64(const venue::mj::Value& v) {
    if (v.is_string()) {
        try { return std::stoll(v.as_string()); } catch (...) { return 0; }
    }
    if (v.is_number()) {
        try { return v.as_int64(); } catch (...) { return 0; }
    }
    return 0;
}

// Trade id format: "0x<24-byte maker_oid>-0x<24-byte taker_oid>". Take taker
// trailing 8 bytes as a fold-down id for the Trade.id u64 field.
std::uint64_t taker_id_u64(std::string_view id) {
    auto p = id.find('-');
    if (p == std::string_view::npos) return 0;
    std::string_view taker = id.substr(p + 1);
    if (taker.size() >= 2 && taker[0] == '0' && (taker[1] == 'x' || taker[1] == 'X'))
        taker.remove_prefix(2);
    // Take the last 16 hex chars = 8 bytes.
    std::string_view tail = taker.substr(taker.size() >= 16 ? taker.size() - 16 : 0);
    std::uint64_t v = 0;
    for (char c : tail) {
        v <<= 4;
        if      (c >= '0' && c <= '9') v |= (c - '0');
        else if (c >= 'a' && c <= 'f') v |= 10 + c - 'a';
        else if (c >= 'A' && c <= 'F') v |= 10 + c - 'A';
        else return 0;
    }
    return v;
}

} // namespace

int main(int argc, char** argv) {
    std::uint64_t market_id  = 1;
    std::string   symbol     = "BTC";
    std::int64_t  start_ns   = 0;
    std::int64_t  end_ns     = 0;
    double        step_price = 0.1;
    double        step_size  = 0.000001;
    std::string   out_prefix = "data/risex/BTC";
    std::string   rest_host  = "api.testnet.rise.trade";
    int           page_limit = 500;

    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto eat = [&](const char* key, auto& out) -> bool {
            if (a == key && i + 1 < argc) { out = argv[++i]; return true; }
            return false;
        };
        std::string v;
        if      (eat("--market-id",  v)) market_id  = std::strtoull(v.c_str(), nullptr, 10);
        else if (eat("--symbol",     v)) symbol     = v;
        else if (eat("--start-ns",   v)) start_ns   = std::strtoll(v.c_str(), nullptr, 10);
        else if (eat("--end-ns",     v)) end_ns     = std::strtoll(v.c_str(), nullptr, 10);
        else if (eat("--step-price", v)) step_price = std::stod(v);
        else if (eat("--step-size",  v)) step_size  = std::stod(v);
        else if (eat("--out",        v)) out_prefix = v;
        else if (eat("--host",       v)) rest_host  = v;
        else if (eat("--limit",      v)) page_limit = std::atoi(v.c_str());
    }
    if (end_ns == 0) {
        end_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
    }
    if (start_ns == 0) start_ns = end_ns - 24LL * 3600 * 1'000'000'000LL;

    std::fprintf(stderr,
        "[harvest] market_id=%llu symbol=%s start_ns=%lld end_ns=%lld out=%s\n",
        static_cast<unsigned long long>(market_id), symbol.c_str(),
        static_cast<long long>(start_ns), static_cast<long long>(end_ns),
        out_prefix.c_str());

    // Recorder with a single market mapped to MarketId{0}.
    venue::Recorder::SymbolSpec spec{
        .symbol    = symbol,
        .tick_size = step_price,
        .lot_size  = step_size,
    };
    std::array<venue::Recorder::SymbolSpec, 1> specs{spec};
    venue::Recorder rec(out_prefix, std::span<const venue::Recorder::SymbolSpec>(specs));

    curl_global_init(CURL_GLOBAL_DEFAULT);
    CURL* h = curl_easy_init();
    curl_easy_setopt(h, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);
    curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "gb2-risex-harvest/1.0");

    std::int64_t cursor_ns = end_ns;
    std::size_t  total     = 0;
    int          empties   = 0;

    while (cursor_ns > start_ns) {
        std::string url =
            "https://" + rest_host + "/v1/markets/id/" + std::to_string(market_id)
            + "/trade-history?limit=" + std::to_string(page_limit)
            + "&end_time=" + std::to_string(cursor_ns);
        std::string body; long status = 0;
        if (!do_get(h, url, body, status) || status != 200) {
            std::fprintf(stderr, "[harvest] HTTP %ld at end_time=%lld: %s\n",
                          status, static_cast<long long>(cursor_ns), body.c_str());
            break;
        }

        std::int64_t oldest_in_batch = cursor_ns;
        std::size_t  count_in_batch  = 0;
        try {
            auto v = venue::mj::parse(body);
            const auto& tr = v["data"]["trades"];
            if (!tr.is_array() || tr.size() == 0) {
                if (++empties >= 3) {
                    std::fprintf(stderr, "[harvest] 3 empty pages; stopping early\n");
                    break;
                }
                cursor_ns -= 3600LL * 1'000'000'000LL;       // skip back 1h
                continue;
            }
            empties = 0;
            for (std::size_t i = 0; i < tr.size(); ++i) {
                const auto& t   = tr[i];
                const std::int64_t ts_ns = parse_i64(t["time"]);
                if (ts_ns < start_ns) continue;
                if (ts_ns < oldest_in_batch) oldest_in_batch = ts_ns;
                ++count_in_batch;

                const double px = parse_d(t["price"]);
                const double sz = parse_d(t["size"]);
                const std::string ms = t["maker_side"].is_string()
                    ? t["maker_side"].as_string() : "";
                const std::string id = t["id"].is_string() ? t["id"].as_string() : "";

                Trade ev;
                ev.recv_ts     = TsNs{ts_ns};
                ev.exchange_ts = TsNs{ts_ns};
                ev.mkt         = MarketId{0};
                ev.price       = Ticks{static_cast<std::int64_t>(std::llround(px / step_price))};
                ev.qty         = Lots {static_cast<std::int64_t>(std::llround(sz / step_size))};
                // maker BUY → taker sold → aggressor hit Bid.
                // maker SELL → taker bought → aggressor lifted Ask.
                ev.aggressor   = (ms == "BUY") ? Side::Bid : Side::Ask;
                ev.id          = taker_id_u64(id);
                rec.record(Event{ev});
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[harvest] parse: %s on %.*s\n",
                          e.what(), 120, body.c_str());
            break;
        }
        total += count_in_batch;
        std::fprintf(stderr,
            "[harvest] page: cursor=%lld got=%zu oldest=%lld total=%zu\n",
            static_cast<long long>(cursor_ns), count_in_batch,
            static_cast<long long>(oldest_in_batch), total);

        // Advance cursor: step just before the oldest ts we got, to avoid
        // duplicating. Stop if we made no progress (page didn't cover any
        // new ground — common when start_ns predates available history).
        if (oldest_in_batch >= cursor_ns) {
            std::fprintf(stderr, "[harvest] no time progress; stopping\n");
            break;
        }
        cursor_ns = oldest_in_batch - 1;

        // Modest rate-limit cushion (REST is cheap but we don't want to
        // hammer the public testnet endpoint).
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }

    curl_easy_cleanup(h);
    std::fprintf(stderr, "[harvest] DONE: wrote %zu trades to %s.trades.gbn\n",
                  total, out_prefix.c_str());
    return 0;
}
