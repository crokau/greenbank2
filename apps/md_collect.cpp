// apps/md_collect.cpp — pure market-data collector (no OE, no strategy).
//
// Subscribes to HL public WS for the requested markets and records every
// Event to canonical .gbn files via the same Recorder used by the live
// venues. Files are written under <root>/YYYY-MM-DD/ and rotated at
// 00:00 UTC without dropping events.
//
// Usage:
//   gb md-collect \
//       --markets BTC,ETH,SOL,XRP,DOGE,BNB,LTC \
//       --ticks   1,0.1,0.01,0.0001,0.00001,0.01,0.01 \
//       --lots    0.00001,0.0001,0.01,1,1,0.01,0.01 \
//       --record-root /home/ubuntu/greenbank2-data/hl \
//       [--testnet] [--duration-sec N] [--no-rotate-utc]
//
// Output layout — one chronological flat tree plus a per-symbol mirror.
// Recorder writes the flat files; on rotation we hardlink each finalized
// file into the per-symbol tree so SimVenue's multi-file mode finds them
// without a copy.
//
//   <root>/raw/<DAY>T<SESSION>_<SYMBOL>_{trades,book,meta,lifecycle}.gbn
//   <root>/by-symbol/<SYMBOL>/<DAY>T<SESSION>_<SYMBOL>_{trades,book,meta,lifecycle}.gbn   (hardlink → raw)
//   <root>/manifests/<DAY>T<SESSION>.json
//
// At UTC midnight the dispatcher closes the day's Recorder (header patched),
// hardlinks the four-files-per-symbol into <by-symbol>, and opens the next
// day's Recorder. To replay: `gb run --venue sim --source <root>/by-symbol
// --markets BTC,ETH,...`.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sys/stat.h>

#include "../core/event.hpp"
#include "../core/types.hpp"
#include "../venue/hl_native_md.hpp"
#include "../venue/recorder.hpp"

namespace fs = std::filesystem;

namespace {

struct MdCollectFlags {
    std::string markets;
    std::string ticks;
    std::string lots;
    std::string record_root;
    bool        testnet      = false;
    long long   duration_sec = 0;     // 0 = run forever (until signal)
    bool        rotate_utc   = true;
};

std::atomic<bool> g_stop{false};

void on_signal(int) noexcept { g_stop.store(true); }

std::vector<std::string> split_csv(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') { out.push_back(std::move(cur)); cur.clear(); }
        else          { cur.push_back(c); }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

bool parse_flags(int argc, char** argv, int start, MdCollectFlags& f) {
    auto need = [&](int& i) -> const char* {
        if (i + 1 >= argc) { std::fprintf(stderr, "flag %s requires value\n",
                                            argv[i]); return nullptr; }
        return argv[++i];
    };
    for (int i = start; i < argc; ++i) {
        std::string_view a = argv[i];
        if      (a == "--markets")        { auto v = need(i); if (!v) return false; f.markets = v; }
        else if (a == "--ticks")          { auto v = need(i); if (!v) return false; f.ticks = v; }
        else if (a == "--lots")           { auto v = need(i); if (!v) return false; f.lots = v; }
        else if (a == "--record-root")    { auto v = need(i); if (!v) return false; f.record_root = v; }
        else if (a == "--testnet")        { f.testnet = true; }
        else if (a == "--duration-sec")   { auto v = need(i); if (!v) return false; f.duration_sec = std::atoll(v); }
        else if (a == "--no-rotate-utc")  { f.rotate_utc = false; }
        else if (a == "--help" || a == "-h") {
            std::fprintf(stderr,
                "usage: gb md-collect --markets CSV --ticks CSV --lots CSV "
                "--record-root DIR [--testnet] [--duration-sec N] "
                "[--no-rotate-utc]\n");
            std::exit(0);
        }
        else { std::fprintf(stderr, "unknown flag: %s\n", argv[i]); return false; }
    }
    return true;
}

// UTC date as YYYY-MM-DD (allocates).
std::string utc_date() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d",
                    tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    return buf;
}

// UTC time as HHMMSS for the session prefix (so a restart mid-day doesn't
// collide with the previous session's files).
std::string utc_session_id() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&t, &tm);
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d%02d%02d",
                    tm.tm_hour, tm.tm_min, tm.tm_sec);
    return buf;
}

// Flat prefix: <root>/raw/<DAY>T<SESSION>. The Recorder appends
// "_<symbol>_<kind>.gbn", producing <root>/raw/<DAY>T<SESSION>_<SYM>_<kind>.gbn.
std::string raw_prefix(const std::string& root,
                        const std::string& day,
                        const std::string& session_id) {
    fs::create_directories(fs::path(root) / "raw");
    return (fs::path(root) / "raw" / (day + "T" + session_id)).string();
}

// After Recorder.close(), hardlink each finalized file under
// <root>/by-symbol/<SYM>/<basename>. SimVenue's multi-file mode reads
// <source>/<SYM>/*_<kind>.gbn — this places the files exactly there.
void hardlink_by_symbol(const std::string& root,
                          const std::string& day,
                          const std::string& session_id,
                          const std::vector<std::string>& syms) {
    static const char* kinds[] = {"trades", "book", "meta", "lifecycle"};
    const std::string ts = day + "T" + session_id;
    for (const auto& sym : syms) {
        const fs::path sdir = fs::path(root) / "by-symbol" / sym;
        fs::create_directories(sdir);
        for (const char* k : kinds) {
            const std::string fname = ts + "_" + sym + "_" + k + ".gbn";
            const fs::path src = fs::path(root) / "raw" / fname;
            const fs::path dst = sdir / fname;
            if (!fs::exists(src)) continue;
            if (fs::exists(dst))  continue;        // idempotent
            std::error_code ec;
            fs::create_hard_link(src, dst, ec);
            if (ec) {
                std::fprintf(stderr, "md-collect: hardlink %s → %s failed: %s\n",
                              src.c_str(), dst.c_str(), ec.message().c_str());
            }
        }
    }
}

void write_manifest(const std::string& root, const std::string& day,
                     const std::string& session_id,
                     const std::vector<std::string>& syms,
                     const std::vector<double>& ticks,
                     const std::vector<double>& lots,
                     bool testnet,
                     std::int64_t start_unix,
                     std::int64_t stop_unix) {
    const fs::path mdir = fs::path(root) / "manifests";
    fs::create_directories(mdir);
    const fs::path mfp = mdir / (day + "T" + session_id + ".json");
    std::FILE* fp = std::fopen(mfp.c_str(), "wb");
    if (!fp) return;
    std::fprintf(fp,
        "{\n"
        "  \"session_id\": \"%s\",\n"
        "  \"day\": \"%s\",\n"
        "  \"venue\": \"hyperliquid%s\",\n"
        "  \"schema_version\": 2,\n"
        "  \"start_unix\": %lld,\n"
        "  \"stop_unix\": %lld,\n"
        "  \"markets\": [\n",
        session_id.c_str(), day.c_str(),
        testnet ? "_testnet" : "",
        static_cast<long long>(start_unix),
        static_cast<long long>(stop_unix));
    for (std::size_t i = 0; i < syms.size(); ++i) {
        std::fprintf(fp,
            "    {\"symbol\": \"%s\", \"tick\": %.10g, \"lot\": %.10g}%s\n",
            syms[i].c_str(), ticks[i], lots[i],
            (i + 1 == syms.size()) ? "" : ",");
    }
    std::fprintf(fp, "  ]\n}\n");
    std::fclose(fp);
}

} // namespace

int md_collect_main(int argc, char** argv) {
    using namespace gb;

    MdCollectFlags f;
    if (!parse_flags(argc, argv, 2, f)) return 1;

    auto syms  = split_csv(f.markets);
    auto t_str = split_csv(f.ticks);
    auto l_str = split_csv(f.lots);
    if (syms.empty()
        || syms.size() != t_str.size() || syms.size() != l_str.size()) {
        std::fprintf(stderr,
            "gb md-collect: --markets, --ticks, --lots must be non-empty and "
            "equal-length CSVs\n");
        return 1;
    }
    if (f.record_root.empty()) {
        std::fprintf(stderr, "gb md-collect: --record-root is required\n");
        return 1;
    }

    std::vector<double> ticks, lots;
    ticks.reserve(t_str.size());
    lots .reserve(l_str.size());
    for (std::size_t i = 0; i < syms.size(); ++i) {
        ticks.push_back(std::atof(t_str[i].c_str()));
        lots .push_back(std::atof(l_str[i].c_str()));
    }

    fs::create_directories(f.record_root);

    // Signal-driven shutdown so headers always get patched.
    std::signal(SIGINT,  on_signal);
    std::signal(SIGTERM, on_signal);

    // State protected by recorder_mu_: one Recorder for the active day +
    // day/session ids. The MdClient sink fires from a background WS thread
    // so all writes happen behind this mutex.
    std::mutex                       recorder_mu;
    std::optional<venue::Recorder>   rec;
    std::string                      cur_day;
    std::string                      cur_session_id;
    std::int64_t                     cur_start_unix = 0;

    auto open_day = [&](const std::string& day) {
        cur_session_id  = utc_session_id();
        cur_start_unix  = std::time(nullptr);
        std::vector<venue::Recorder::SymbolSpec> specs;
        specs.reserve(syms.size());
        for (std::size_t i = 0; i < syms.size(); ++i) {
            specs.push_back({syms[i], ticks[i], lots[i]});
        }
        const std::string prefix = raw_prefix(f.record_root, day, cur_session_id);
        rec.emplace(prefix, std::span<const venue::Recorder::SymbolSpec>(specs));
        cur_day = day;
        write_manifest(f.record_root, day, cur_session_id, syms, ticks, lots,
                        f.testnet, cur_start_unix, /*stop=*/0);
        std::fprintf(stderr, "md-collect: opened day %s session %s root=%s\n",
                      day.c_str(), cur_session_id.c_str(), f.record_root.c_str());
    };

    auto close_day = [&]() {
        if (!rec) return;
        rec->close();
        rec.reset();
        hardlink_by_symbol(f.record_root, cur_day, cur_session_id, syms);
        const std::int64_t stop_unix = std::time(nullptr);
        write_manifest(f.record_root, cur_day, cur_session_id, syms, ticks, lots,
                        f.testnet, cur_start_unix, stop_unix);
        std::fprintf(stderr, "md-collect: closed day %s session %s\n",
                      cur_day.c_str(), cur_session_id.c_str());
    };

    open_day(utc_date());

    // MdClient configuration. Testnet uses a different host; mainnet uses
    // the default in MdClient::Config.
    venue::hlnative::MdClient::Config md_cfg{};
    if (f.testnet) {
        md_cfg.host = "api.hyperliquid-testnet.xyz";
    }
    for (std::size_t i = 0; i < syms.size(); ++i) {
        md_cfg.markets.push_back(venue::hlnative::MdMarket{
            MarketId{static_cast<std::uint32_t>(i)},
            syms[i], ticks[i], lots[i]});
    }
    md_cfg.sink = [&](const Event& e) {
        std::lock_guard<std::mutex> g(recorder_mu);
        if (rec) rec->record(e);
    };

    venue::hlnative::MdClient md(std::move(md_cfg));
    md.start();

    const auto deadline_unix = (f.duration_sec > 0)
        ? std::time(nullptr) + f.duration_sec
        : std::time_t{0};

    // Main loop: poll for rotation + signal + deadline + periodic flush.
    // Runs every 500ms. Events flow through the sink lambda on the WS thread.
    // The 30s flush makes file growth visible to ops monitoring without
    // hammering the disk on every record.
    std::int64_t last_flush_unix = std::time(nullptr);
    while (!g_stop.load()) {
        if (deadline_unix != 0 && std::time(nullptr) >= deadline_unix) break;
        if (f.rotate_utc) {
            const std::string today = utc_date();
            if (today != cur_day) {
                std::lock_guard<std::mutex> g(recorder_mu);
                close_day();
                open_day(today);
            }
        }
        const std::int64_t now_unix = std::time(nullptr);
        if (now_unix - last_flush_unix >= 30) {
            std::lock_guard<std::mutex> g(recorder_mu);
            if (rec) rec->flush();
            last_flush_unix = now_unix;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }

    std::fprintf(stderr, "md-collect: stopping\n");
    md.stop();
    {
        std::lock_guard<std::mutex> g(recorder_mu);
        close_day();
    }
    std::fprintf(stderr, "md-collect: done\n");
    return 0;
}
