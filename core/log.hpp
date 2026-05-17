// greenbank2/core/log.hpp — leveled, categorised logger.
//
// Off by default. Turn on via env or `--log` CLI flag:
//
//     GB_LOG=info                          # global → info+
//     GB_LOG=debug                         # global → debug+
//     GB_LOG=strategy=debug,venue=info     # per-category
//     GB_LOG=trace,md=off                  # global TRACE, mute md spam
//
// Categories (free strings; pick one in the call site):
//
//     strategy   strategy decisions: entries, exits, warm transitions
//     poms       POMS state: heartbeat, fill bookkeeping, warm gate
//     risk       risk-check rejects (mirrors audit log at INFO)
//     venue      venue connect / disconnect / submit (not per-event)
//     md         market data flow — Trades, BookDiffs. TRACE only.
//     signal     signal value transitions
//     order      OrderIntent / Cancel emission + Ack / Fill receipt
//
// Output format:
//     [2026-05-17T18:23:45.123Z] [INFO ] [strategy] message
//
// Thread-safe via internal mutex. fprintf-style with a 1 KB per-thread buffer.
// No allocation when the level is disabled (the macro short-circuits before
// formatting).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace gb::log {

enum class Level : std::uint8_t {
    Trace = 0, Debug = 1, Info = 2, Warn = 3, Error = 4, Off = 5
};

inline const char* level_name(Level l) noexcept {
    switch (l) {
        case Level::Trace: return "TRACE";
        case Level::Debug: return "DEBUG";
        case Level::Info:  return "INFO ";
        case Level::Warn:  return "WARN ";
        case Level::Error: return "ERROR";
        case Level::Off:   return "OFF  ";
    }
    return "?    ";
}

inline Level parse_level(std::string_view s) noexcept {
    if (s == "trace") return Level::Trace;
    if (s == "debug") return Level::Debug;
    if (s == "info")  return Level::Info;
    if (s == "warn")  return Level::Warn;
    if (s == "error") return Level::Error;
    if (s == "off")   return Level::Off;
    return Level::Info;
}

class Logger {
public:
    using Sink = std::function<void(std::string_view)>;

    static Logger& instance() noexcept {
        static Logger inst;
        return inst;
    }

    void set_global_level(Level l) noexcept { global_.store(l); }
    Level global_level() const noexcept     { return global_.load(); }

    void set_category_level(std::string_view cat, Level l) noexcept {
        std::lock_guard<std::mutex> g(mu_);
        cat_levels_[std::string(cat)] = l;
    }

    Level level_for(std::string_view cat) const noexcept {
        std::lock_guard<std::mutex> g(mu_);
        auto it = cat_levels_.find(std::string(cat));
        return (it == cat_levels_.end()) ? global_.load() : it->second;
    }

    bool enabled(Level msg_lvl, std::string_view cat) const noexcept {
        return static_cast<std::uint8_t>(msg_lvl) >=
               static_cast<std::uint8_t>(level_for(cat));
    }

    // Spec string: "level" | "cat=level,cat=level,..." | mix
    void configure(std::string_view spec) noexcept {
        std::string buf(spec);
        // Split on comma. Each piece is either "level" (sets global) or
        // "cat=level" (sets category).
        std::size_t i = 0;
        while (i < buf.size()) {
            std::size_t j = buf.find(',', i);
            if (j == std::string::npos) j = buf.size();
            std::string_view piece(buf.data() + i, j - i);
            // trim whitespace
            while (!piece.empty() && piece.front() == ' ') piece.remove_prefix(1);
            while (!piece.empty() && piece.back()  == ' ') piece.remove_suffix(1);
            if (!piece.empty()) {
                auto eq = piece.find('=');
                if (eq == std::string_view::npos) {
                    set_global_level(parse_level(piece));
                } else {
                    auto cat = piece.substr(0, eq);
                    auto lv  = piece.substr(eq + 1);
                    set_category_level(cat, parse_level(lv));
                }
            }
            i = j + 1;
        }
    }

    void configure_from_env(const char* var = "GB_LOG") noexcept {
        const char* s = std::getenv(var);
        if (s && *s) configure(s);
    }

    void set_sink(Sink s) noexcept {
        std::lock_guard<std::mutex> g(mu_);
        sink_ = std::move(s);
    }

    // Format-write. Caller has already gated on enabled().
    void emitf(Level lvl, std::string_view cat, const char* fmt, ...) noexcept {
        thread_local char buf[2048];
        std::va_list ap;
        va_start(ap, fmt);
        int n = std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        if (n < 0) return;
        if (static_cast<std::size_t>(n) >= sizeof(buf)) n = sizeof(buf) - 1;

        char header[80];
        write_header(header, sizeof(header), lvl, cat);

        std::lock_guard<std::mutex> g(mu_);
        if (sink_) {
            // Use a stringstream-ish concat via stack buf.
            std::string out;
            out.reserve(std::strlen(header) + static_cast<std::size_t>(n) + 1);
            out.append(header);
            out.append(buf, static_cast<std::size_t>(n));
            out.push_back('\n');
            sink_(out);
        } else {
            std::fputs(header, stderr);
            std::fwrite(buf, 1, static_cast<std::size_t>(n), stderr);
            std::fputc('\n', stderr);
        }
    }

private:
    Logger() {
        sink_ = nullptr;
        configure_from_env();
    }

    static void write_header(char* dst, std::size_t cap, Level lvl,
                              std::string_view cat) noexcept {
        using namespace std::chrono;
        auto now = system_clock::now();
        auto sec = time_point_cast<seconds>(now);
        auto ms  = duration_cast<milliseconds>(now - sec).count();
        std::time_t tt = system_clock::to_time_t(sec);
        std::tm tm_utc{};
#if defined(_WIN32)
        gmtime_s(&tm_utc, &tt);
#else
        gmtime_r(&tt, &tm_utc);
#endif
        std::snprintf(dst, cap,
                       "[%04d-%02d-%02dT%02d:%02d:%02d.%03lldZ] [%s] [%.*s] ",
                       tm_utc.tm_year + 1900, tm_utc.tm_mon + 1, tm_utc.tm_mday,
                       tm_utc.tm_hour, tm_utc.tm_min, tm_utc.tm_sec,
                       static_cast<long long>(ms),
                       level_name(lvl),
                       static_cast<int>(cat.size()), cat.data());
    }

    mutable std::mutex                              mu_;
    std::atomic<Level>                              global_{Level::Off};
    std::unordered_map<std::string, Level>          cat_levels_;
    Sink                                            sink_;
};

// Macros: gate on enabled() so we never format when off. The format args
// are evaluated only if the gate passes.
#define GB_LOG_AT(level, cat, ...)                                           \
    do {                                                                     \
        auto& _gb_l = ::gb::log::Logger::instance();                         \
        if (_gb_l.enabled((level), (cat)))                                   \
            _gb_l.emitf((level), (cat), __VA_ARGS__);                        \
    } while (0)

#define GB_LOG_TRACE(cat, ...) GB_LOG_AT(::gb::log::Level::Trace, cat, __VA_ARGS__)
#define GB_LOG_DEBUG(cat, ...) GB_LOG_AT(::gb::log::Level::Debug, cat, __VA_ARGS__)
#define GB_LOG_INFO(cat, ...)  GB_LOG_AT(::gb::log::Level::Info,  cat, __VA_ARGS__)
#define GB_LOG_WARN(cat, ...)  GB_LOG_AT(::gb::log::Level::Warn,  cat, __VA_ARGS__)
#define GB_LOG_ERROR(cat, ...) GB_LOG_AT(::gb::log::Level::Error, cat, __VA_ARGS__)

} // namespace gb::log
