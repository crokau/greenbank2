// strategies/util/live_overrides.hpp — operator-driven hot-reload of strategy
// params without restart. Strategies opt in by:
//   1) Holding a `LiveOverrides` instance.
//   2) Calling `try_reload()` from a low-frequency call site (heartbeat /
//      requote — every N seconds is plenty; the mtime check is one stat()
//      and a string compare).
//   3) For each hot-mutable Params field, reading via
//      `apply_<type>(key, current, on_change)` and updating Params on change.
//
// **No automatic field discovery.** A field is hot-mutable only if the
// strategy explicitly opts in. This is deliberate — most Params fields are
// load-bearing (changing band size mid-cycle without cancelling/replacing
// quotes would leave stale levels at the old band) and need bespoke fixup
// code, not a blind assign. Hot-reload is for *operator knobs*: pause
// quoting, scale base_qty, change skew, lift hard cap.
//
// The override file is a flat JSON object whose keys mirror Params names:
//
//     {
//       "version":           7,
//       "hold_quotes":       true,
//       "base_qty_lots":     65,
//       "inv_skew":          0.5,
//       "hard_inventory_lots": 600
//     }
//
// The `version` key is mandatory: when version is unchanged the strategy
// short-circuits — even if mtime moved (touch). When version increases, the
// strategy applies every recognised key and logs each (old → new) change.
// Unrecognised keys are ignored with a single WARN line — so a typo is
// visible but doesn't crash the bot.
//
// File mtime is used as a cheap "is there anything new?" filter; version is
// the source of truth for "did this state actually change?" — operators can
// regenerate the same file (e.g. atomic write via temp + rename) without
// inducing spurious reloads.
//
// Updates take effect at the next requote without restarting the process.

#pragma once

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <sys/stat.h>

#include "../../core/log.hpp"
#include "../../venue/third_party/mini_json.hpp"

namespace gb::strategies::util {

class LiveOverrides {
public:
    LiveOverrides() = default;
    explicit LiveOverrides(std::string path) : path_(std::move(path)) {}

    void set_path(std::string p) { path_ = std::move(p); last_mtime_ns_ = 0; last_version_ = 0; }
    const std::string& path() const noexcept { return path_; }
    bool enabled() const noexcept { return !path_.empty(); }

    // Cheap stat()+parse. Returns the parsed object iff:
    //   (a) the path is set
    //   (b) the file exists and mtime changed since last call
    //   (c) the file's `version` field is strictly greater than last_version_
    // Returns nullopt otherwise. Throws on JSON parse error — caller catches.
    std::optional<venue::mj::Value> try_reload() {
        if (path_.empty()) return std::nullopt;
        struct stat st{};
        if (::stat(path_.c_str(), &st) != 0) return std::nullopt;
        const std::int64_t mtime_ns =
            static_cast<std::int64_t>(st.st_mtime) * 1'000'000'000LL
#ifdef __APPLE__
            + static_cast<std::int64_t>(st.st_mtimespec.tv_nsec);
#else
            + static_cast<std::int64_t>(st.st_mtim.tv_nsec);
#endif
        if (mtime_ns == last_mtime_ns_) return std::nullopt;
        last_mtime_ns_ = mtime_ns;

        std::ifstream f(path_);
        if (!f.is_open()) return std::nullopt;
        std::ostringstream ss; ss << f.rdbuf();
        const std::string body = ss.str();
        if (body.empty()) return std::nullopt;
        venue::mj::Value v;
        try {
            v = venue::mj::parse(body);
        } catch (const std::exception& e) {
            GB_LOG_WARN("strat", "live_overrides[%s]: JSON parse error: %s",
                         path_.c_str(), e.what());
            return std::nullopt;
        }
        if (!v.is_object()) {
            GB_LOG_WARN("strat", "live_overrides[%s]: top-level must be object", path_.c_str());
            return std::nullopt;
        }
        const auto& ver = v["version"];
        if (!ver.is_number()) {
            GB_LOG_WARN("strat", "live_overrides[%s]: missing/invalid 'version' field", path_.c_str());
            return std::nullopt;
        }
        const std::int64_t version = ver.as_int64();
        if (version <= last_version_) return std::nullopt;
        GB_LOG_INFO("strat", "live_overrides[%s]: version %lld → %lld, applying",
                     path_.c_str(),
                     (long long)last_version_, (long long)version);
        last_version_ = version;
        return v;
    }

    // Field-level apply helpers. Each reads `key` from the JSON object; if
    // present and of the right type AND different from `current`, updates
    // `current` in place, logs the (old → new) pair, and returns true.
    static bool apply_int64(const venue::mj::Value& obj, const char* key,
                             std::int64_t& current) {
        const auto& v = obj[key];
        if (!v.is_number()) return false;
        const std::int64_t nx = v.as_int64();
        if (nx == current) return false;
        GB_LOG_INFO("strat", "live_overrides: %s %lld → %lld",
                     key, (long long)current, (long long)nx);
        current = nx;
        return true;
    }
    static bool apply_double(const venue::mj::Value& obj, const char* key,
                              double& current) {
        const auto& v = obj[key];
        if (!v.is_number()) return false;
        const double nx = v.as_double();
        if (nx == current) return false;
        GB_LOG_INFO("strat", "live_overrides: %s %.6g → %.6g",
                     key, current, nx);
        current = nx;
        return true;
    }
    static bool apply_bool(const venue::mj::Value& obj, const char* key,
                            bool& current) {
        const auto& v = obj[key];
        if (!v.is_bool()) return false;
        const bool nx = v.as_bool();
        if (nx == current) return false;
        GB_LOG_INFO("strat", "live_overrides: %s %s → %s",
                     key, current ? "true" : "false", nx ? "true" : "false");
        current = nx;
        return true;
    }

private:
    std::string  path_;
    std::int64_t last_mtime_ns_  = 0;
    std::int64_t last_version_   = 0;
};

} // namespace gb::strategies::util
