// apps/spacex_mr_run.cpp — single launcher for SpaceX cross-venue MR,
// runs either against canonical .gbn data (--venue sim) or against the
// live Hyperliquid native venue (--venue hyperliquid_native).
//
// SAME CODE TO LIVE: the strategy header + POMS + risk-check tuple are
// constructed once and bound to whichever venue the config selects.
// Strategy authors cannot tell which venue is underneath.
//
// Usage:
//     ./build/default/gb_spacex_mr --config configs/sim_spacex_xventue_mr.json
//     ./build/default/gb_spacex_mr --config configs/live_spacex_fuller_revert_hl.json
//
// Live mode requires the env vars referenced by the config's `live.priv_env`
// and `live.addr_env` to be set (default: HL_NATIVE_PRIV / HL_NATIVE_ADDR).

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "../core/log.hpp"
#include "../poms/audit.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/spacex_xventue_mr.hpp"
#include "../venue/hl_native_venue.hpp"
#include "../venue/sim_venue.hpp"
#include "../venue/third_party/mini_json.hpp"

namespace fs = std::filesystem;
using namespace gb;
using strategies::SpacexXventueMr;
namespace mj = gb::venue::mj;

namespace {

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "gb_spacex_mr: %s\n", msg.c_str());
    std::exit(2);
}

bool has(const mj::Value& v, const char* key) {
    return v.is_object() && v.as_object().count(key) > 0;
}

std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) die("cannot open config: " + p.string());
    std::ostringstream ss; ss << f.rdbuf(); return ss.str();
}

// Parse strategy_params block into SpacexXventueMr::Params.
SpacexXventueMr::Params parse_params(const mj::Value& sp) {
    SpacexXventueMr::Params p{};
    std::string mode = has(sp, "mode") ? sp["mode"].as_string() : "vntl_only";
    p.mode = (mode == "paired") ? SpacexXventueMr::Mode::Paired
                                : SpacexXventueMr::Mode::VntlOnly;
    if (has(sp,"z_window"))             p.z_window           = static_cast<std::size_t>(sp["z_window"].as_int64());
    if (has(sp,"entry_z"))              p.entry_z            = sp["entry_z"].as_double();
    if (has(sp,"exit_z"))               p.exit_z             = sp["exit_z"].as_double();
    if (has(sp,"base_inventory_usd"))   p.base_inventory_usd = sp["base_inventory_usd"].as_double();
    if (has(sp,"target_vol_usd"))       p.target_vol_usd     = sp["target_vol_usd"].as_double();
    if (has(sp,"notional_cap"))         p.notional_cap       = sp["notional_cap"].as_double();
    if (has(sp,"session_size_mult"))    p.session_size_mult  = sp["session_size_mult"].as_double();
    if (has(sp,"session_h_lo"))         p.session_h_lo       = static_cast<int>(sp["session_h_lo"].as_int64());
    if (has(sp,"session_h_hi"))         p.session_h_hi       = static_cast<int>(sp["session_h_hi"].as_int64());
    if (has(sp,"session_weekday_only")) p.session_weekday_only = sp["session_weekday_only"].as_bool();
    if (has(sp,"min_hold_ns"))          p.min_hold_ns        = sp["min_hold_ns"].as_int64();
    if (has(sp,"max_hold_ns"))          p.max_hold_ns        = sp["max_hold_ns"].as_int64();
    if (has(sp,"stale_clear_ns"))       p.stale_clear_ns     = sp["stale_clear_ns"].as_int64();
    if (has(sp,"startup_grace_ns"))     p.startup_grace_ns   = sp["startup_grace_ns"].as_int64();
    if (has(sp,"slip_cap_bps"))         p.slip_cap_bps       = sp["slip_cap_bps"].as_double();
    if (has(sp,"trade_log_csv"))        p.trade_log_csv      = sp["trade_log_csv"].as_string();
    return p;
}

// Common run path: bind venue → POMS → risk tuple → strategy. Returns exit code.
template <class Venue>
int run_with_venue(Venue& vn,
                   SpacexXventueMr::Params sp,
                   const std::vector<venue::MarketSpec>& specs,
                   const mj::Value& cfg,
                   bool live,
                   const std::string& audit_path,
                   const std::string& summary_path)
{
    SpacexXventueMr strat(std::move(sp));

    AuditLog audit;
    fs::create_directories(fs::path(audit_path).parent_path());
    audit.open(audit_path);

    // Risk caps. In live we re-enable MaxSpreadTicks (real books). In sim it
    // would reject every intent because we use trade-only .gbn (empty book).
    std::int64_t max_position       = 50'000'000;
    std::size_t  max_orders_session = 100'000;
    std::size_t  max_order_rate     = 100;
    std::int64_t max_spread_ticks   = 1'000'000;
    if (has(cfg, "risk")) {
        const mj::Value& r = cfg["risk"];
        if (has(r,"max_position"))       max_position       = r["max_position"].as_int64();
        if (has(r,"max_orders_session")) max_orders_session = static_cast<std::size_t>(r["max_orders_session"].as_int64());
        if (has(r,"max_order_rate"))     max_order_rate     = static_cast<std::size_t>(r["max_order_rate"].as_int64());
        if (has(r,"max_spread_ticks"))   max_spread_ticks   = r["max_spread_ticks"].as_int64();
    }
    std::string kill_file = has(cfg, "kill_file")
        ? cfg["kill_file"].as_string()
        : std::string("/tmp/greenbank.kill");

    if (live) {
        // Live: full risk-check tuple incl. MaxSpreadTicks against the real book.
        auto poms = make_poms(vn, std::move(strat), audit,
            risk::KillSwitch{kill_file},
            risk::MaxPosition{Lots{max_position}},
            risk::MaxOrdersPerSession{max_orders_session},
            risk::MaxOrderRate{max_order_rate},
            risk::MaxSpreadTicks{max_spread_ticks});
        for (const auto& s : specs)
            poms.set_market_spec(s.id, s.tick_size, s.lot_size);
        GB_LOG_INFO("run", "gb_spacex_mr starting — venue=%s, strategy=spacex_xventue_mr (LIVE)",
                    Venue::name().data());
        poms.run();
        const auto& s = poms.strategy();
        std::fprintf(stderr,
            "\n=== strategy diagnostics ===\n"
            "  spread_ticks   = %zu\n  signal_fires   = %zu\n"
            "  trades_entered = %zu\n  last_z         = %.4f\n",
            s.spread_ticks(), s.signal_fires(), s.trades_entered(), s.last_z());
        const std::string sj = poms.summary_json();
        fs::create_directories(fs::path(summary_path).parent_path());
        { std::ofstream f(summary_path); f << sj; }
        std::fprintf(stderr, "\n=== summary ===\n%s\n", sj.c_str());
        return 0;
    } else {
        // Sim: trade-only .gbn produces empty books, so MaxSpreadTicks is off.
        auto poms = make_poms(vn, std::move(strat), audit,
            risk::KillSwitch{kill_file},
            risk::MaxPosition{Lots{max_position}},
            risk::MaxOrdersPerSession{max_orders_session},
            risk::MaxOrderRate{max_order_rate});
        (void)max_spread_ticks;
        for (const auto& s : specs)
            poms.set_market_spec(s.id, s.tick_size, s.lot_size);
        GB_LOG_INFO("run", "gb_spacex_mr starting — venue=sim, strategy=spacex_xventue_mr");
        poms.run();
        const auto& s = poms.strategy();
        std::fprintf(stderr,
            "\n=== strategy diagnostics ===\n"
            "  spread_ticks   = %zu\n  signal_fires   = %zu\n"
            "  trades_entered = %zu\n  last_z         = %.4f\n",
            s.spread_ticks(), s.signal_fires(), s.trades_entered(), s.last_z());
        const std::string sj = poms.summary_json();
        fs::create_directories(fs::path(summary_path).parent_path());
        { std::ofstream f(summary_path); f << sj; }
        std::fprintf(stderr, "\n=== summary ===\n%s\n", sj.c_str());
        std::fprintf(stderr, "audit log: %s\nsummary:   %s\n",
                     audit_path.c_str(), summary_path.c_str());
        return 0;
    }
}

}   // namespace

int main(int argc, char** argv) {
    std::string config_path, log_spec, venue_override;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if      (a == "--config" && i + 1 < argc) config_path    = argv[++i];
        else if (a == "--log"    && i + 1 < argc) log_spec       = argv[++i];
        else if (a == "--venue"  && i + 1 < argc) venue_override = argv[++i];
        else if (a == "-h" || a == "--help") {
            std::fprintf(stderr,
                "usage: gb_spacex_mr --config <path.json> [--venue {sim|hyperliquid_native}] [--log SPEC]\n");
            return 0;
        }
    }
    if (config_path.empty()) die("missing --config");
    if (!log_spec.empty()) gb::log::Logger::instance().configure(log_spec);

    const std::string raw = read_file(config_path);
    mj::Value cfg = mj::parse(raw);
    if (!cfg.is_object()) die("config root must be an object");

    if (!has(cfg, "strategy_params")) die("config missing strategy_params");
    SpacexXventueMr::Params p = parse_params(cfg["strategy_params"]);

    std::string venue = "sim";
    if (has(cfg, "venue")) venue = cfg["venue"].as_string();
    if (!venue_override.empty()) venue = venue_override;

    std::string audit_path = std::string("results/spacex_xventue_mr/audit.jsonl");
    if (has(cfg, "audit_log") && cfg["audit_log"].as_string() != "auto")
        audit_path = cfg["audit_log"].as_string();
    std::string summary_path = std::string("results/spacex_xventue_mr/summary.json");
    if (has(cfg, "summary") && cfg["summary"].as_string() != "auto")
        summary_path = cfg["summary"].as_string();

    if (venue == "sim") {
        if (!has(cfg, "sim")) die("config missing sim block");
        const mj::Value& sim = cfg["sim"];
        venue::SimVenue::Config vc;
        vc.source_dir = has(sim, "data_dir") ? sim["data_dir"].as_string() : "data/canonical";
        vc.seed = has(cfg, "seed") ? cfg["seed"].as_int64() : 42;
        if (!has(sim, "markets")) die("sim.markets missing");
        const mj::Value& markets = sim["markets"];
        if (!markets.is_array() || markets.size() != SpacexXventueMr::kNumMarkets)
            die("strategy expects " + std::to_string(SpacexXventueMr::kNumMarkets) +
                " markets in sim.markets");
        for (std::uint32_t i = 0; i < markets.size(); ++i) {
            const mj::Value& m = markets[i];
            vc.markets.push_back(MarketId{i});
            vc.symbols.push_back(m["symbol"].as_string());
            venue::MarketSpec ms{};
            ms.id        = MarketId{i};
            ms.tick_size = m["tick"].as_double();
            ms.lot_size  = m["lot"].as_double();
            if (has(m, "maker_bps")) ms.maker_bps = m["maker_bps"].as_double();
            if (has(m, "taker_bps")) ms.taker_bps = m["taker_bps"].as_double();
            vc.market_specs.push_back(ms);
        }
        vc.latency = LatencyModel::zero();
        const auto specs = vc.market_specs;
        venue::SimVenue sv(std::move(vc));
        return run_with_venue(sv, std::move(p), specs, cfg, /*live=*/false,
                              audit_path, summary_path);
    }

    if (venue == "hyperliquid_native") {
        if (!has(cfg, "live")) die("live config missing 'live' block");
        const mj::Value& lv = cfg["live"];
        if (!has(lv, "markets")) die("live.markets missing");
        const mj::Value& markets = lv["markets"];
        if (!markets.is_array() || markets.size() != SpacexXventueMr::kNumMarkets)
            die("strategy expects " + std::to_string(SpacexXventueMr::kNumMarkets) +
                " markets in live.markets");

        venue::hlnative::HyperliquidNativeVenue::Config hc;
        std::string priv_env = has(lv, "priv_env") ? lv["priv_env"].as_string() : std::string("HL_NATIVE_PRIV");
        std::string addr_env = has(lv, "addr_env") ? lv["addr_env"].as_string() : std::string("HL_NATIVE_ADDR");
        const char* priv = std::getenv(priv_env.c_str());
        const char* addr = std::getenv(addr_env.c_str());
        if (!priv || !*priv || !addr || !*addr) {
            die(priv_env + " and " + addr_env + " must be set in env for venue=hyperliquid_native");
        }
        hc.priv_hex   = priv;
        hc.addr_hex   = addr;
        hc.is_mainnet = has(lv, "is_mainnet") ? lv["is_mainnet"].as_bool() : true;
        hc.heartbeat_ns = has(lv, "heartbeat_ms")
            ? lv["heartbeat_ms"].as_int64() * 1'000'000LL
            : 1'000'000'000LL;
        if (has(lv, "record_to")) hc.record_to = lv["record_to"].as_string();

        // Also keep a SimVenue-shaped MarketSpec vector for POMS set_market_spec().
        std::vector<venue::MarketSpec> specs;
        for (std::uint32_t i = 0; i < markets.size(); ++i) {
            const mj::Value& m = markets[i];
            venue::hlnative::HyperliquidNativeVenue::MarketSpec ms;
            ms.id          = MarketId{i};
            ms.symbol      = m["symbol"].as_string();
            ms.asset_idx   = static_cast<int>(m["asset_idx"].as_int64());
            ms.sz_decimals = static_cast<int>(m["sz_decimals"].as_int64());
            ms.px_decimals = static_cast<int>(m["px_decimals"].as_int64());
            ms.tick_size   = m["tick"].as_double();
            ms.lot_size    = m["lot"].as_double();
            hc.markets.push_back(ms);

            venue::MarketSpec sm{};
            sm.id = ms.id; sm.tick_size = ms.tick_size; sm.lot_size = ms.lot_size;
            if (has(m, "maker_bps")) sm.maker_bps = m["maker_bps"].as_double();
            if (has(m, "taker_bps")) sm.taker_bps = m["taker_bps"].as_double();
            specs.push_back(sm);
        }

        try {
            venue::hlnative::HyperliquidNativeVenue vn(std::move(hc));
            return run_with_venue(vn, std::move(p), specs, cfg, /*live=*/true,
                                  audit_path, summary_path);
        } catch (const std::exception& e) {
            die(std::string("hyperliquid_native venue failed to start: ") + e.what());
        }
    }

    die("unknown venue: " + venue + " (expected sim | hyperliquid_native)");
}
