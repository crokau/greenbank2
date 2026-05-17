// greenbank2/apps/run.cpp — the only binary.
//
// CLI:
//   gb run --venue {sim|hyperliquid|binance|mock} --strategy {kyle_basket} [flags]
//   gb dashboard [--prefix PREFIX]
//   gb compare   --live PREFIX --sim PREFIX
//
// Only `sim` is wired end-to-end in v2 today; HL / binance print a guidance
// message and exit 2 until the live venues land.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "../core/types.hpp"
#include "../poms/audit.hpp"
#include "../poms/manifest.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/kyle_basket.hpp"
#include "../venue/binance_venue.hpp"
#include "../venue/hl_venue.hpp"
#include "../venue/matcher.hpp"
#include "../venue/sim_venue.hpp"

namespace {

struct Flags {
    std::string venue        = "sim";
    std::string strategy     = "kyle_basket";
    std::string source       = "";
    std::string audit_log    = "/tmp/greenbank2.audit";
    std::string manifest     = "";
    std::string record_to    = "";
    std::string kill_file    = "/tmp/greenbank.kill";

    // Risk caps.
    long long   max_position        = 1000;
    double      max_daily_loss      = 1e9;
    double      max_notional_today  = 1e10;
    long long   max_orders_session  = 1'000'000;
    long long   max_order_rate      = 100;
    long long   max_spread_ticks    = 1'000'000;
    double      price_dev_bps       = 100.0;
    long long   signal_staleness_ns = 5LL * 60 * 1'000'000'000;

    // Strategy params.
    double      long_thresh         = +0.05625;
    double      short_thresh        = -0.09886;
    long long   qty_lots            = 80;
    double      basket_k_sl         = 2.0;
    double      basket_k_tp         = 4.0;
    long long   basket_max_hold_ns  = 24LL * 3600 * 1'000'000'000;
    long long   startup_grace_ns    = 30LL * 60 * 1'000'000'000;

    std::uint64_t seed              = 42;

    // Live-venue flags.
    std::string markets        = "";       // comma-separated symbols
    std::string gateway_bases  = "";       // comma-separated prefixes (per market)
    std::string ticks          = "";       // comma-separated tick sizes
    std::string lots           = "";       // comma-separated lot sizes
    long long   heartbeat_ms   = 5'000;
};

inline std::vector<std::string> split_csv(std::string_view s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') { out.push_back(std::move(cur)); cur.clear(); }
        else          { cur.push_back(c); }
    }
    if (!cur.empty()) out.push_back(std::move(cur));
    return out;
}

bool match(std::string_view a, std::string_view b) noexcept { return a == b; }

void usage() {
    std::fprintf(stderr,
        "usage:\n"
        "  gb run --venue {sim|hyperliquid|binance|mock} --strategy kyle_basket [flags]\n"
        "  gb dashboard [--prefix PREFIX]\n"
        "  gb compare --live PREFIX --sim PREFIX\n"
        "\n"
        "Common flags:\n"
        "  --source DIR              .gbn source dir (sim only)\n"
        "  --audit-log PATH          POMS audit log; '-' = stdout\n"
        "  --manifest PATH           write run manifest JSON\n"
        "  --record-to DIR           dump every event to .gbn (live; not in sim)\n"
        "  --kill-file PATH          POMS kill switch\n"
        "  --seed N                  RNG seed for sim latency (default 42)\n"
        "\n"
        "Risk caps:\n"
        "  --max-position N          per-market position cap, lots\n"
        "  --max-daily-loss USD      session loss cap\n"
        "  --max-notional-today USD  session traded-notional cap\n"
        "\n"
        "Strategy:\n"
        "  --qty-lots N              entry size\n"
        "  --long-thresh F           BTC kyle signal long threshold\n"
        "  --short-thresh F          BTC kyle signal short threshold\n"
        "  --basket-k-sl F           SL multiplier on 24h vol\n"
        "  --basket-k-tp F           TP multiplier on 24h vol\n"
        "  --basket-max-hold-ns N    max bracket hold time, ns\n"
        "\n"
        "Live (hyperliquid / binance):\n"
        "  --markets LIST            comma-separated symbols (e.g. BTCUSDT,ETHUSDT,...)\n"
        "  --gateway-bases LIST      comma-separated socket prefixes parallel to markets\n"
        "  --ticks LIST              per-market tick sizes (parallel)\n"
        "  --lots  LIST              per-market lot sizes  (parallel)\n"
        "  --heartbeat-ms N          venue heartbeat cadence (ms)\n"
    );
}

bool parse_flags(int argc, char** argv, int start, Flags& f) {
    for (int i = start; i < argc; ++i) {
        std::string_view a = argv[i];
        auto need = [&](std::string_view) -> const char* {
            if (i + 1 >= argc) { std::fprintf(stderr, "flag %s requires value\n",
                                                argv[i]); return nullptr; }
            return argv[++i];
        };
        if      (match(a, "--venue"))             { auto v = need(a); if (!v) return false; f.venue = v; }
        else if (match(a, "--strategy"))          { auto v = need(a); if (!v) return false; f.strategy = v; }
        else if (match(a, "--source"))            { auto v = need(a); if (!v) return false; f.source = v; }
        else if (match(a, "--audit-log"))         { auto v = need(a); if (!v) return false; f.audit_log = v; }
        else if (match(a, "--manifest"))          { auto v = need(a); if (!v) return false; f.manifest = v; }
        else if (match(a, "--record-to"))         { auto v = need(a); if (!v) return false; f.record_to = v; }
        else if (match(a, "--kill-file"))         { auto v = need(a); if (!v) return false; f.kill_file = v; }
        else if (match(a, "--max-position"))      { auto v = need(a); if (!v) return false; f.max_position = std::atoll(v); }
        else if (match(a, "--max-daily-loss"))    { auto v = need(a); if (!v) return false; f.max_daily_loss = std::atof(v); }
        else if (match(a, "--max-notional-today")){ auto v = need(a); if (!v) return false; f.max_notional_today = std::atof(v); }
        else if (match(a, "--max-orders-session")){ auto v = need(a); if (!v) return false; f.max_orders_session = std::atoll(v); }
        else if (match(a, "--max-order-rate"))    { auto v = need(a); if (!v) return false; f.max_order_rate = std::atoll(v); }
        else if (match(a, "--max-spread-ticks"))  { auto v = need(a); if (!v) return false; f.max_spread_ticks = std::atoll(v); }
        else if (match(a, "--price-dev-bps"))     { auto v = need(a); if (!v) return false; f.price_dev_bps = std::atof(v); }
        else if (match(a, "--signal-staleness-ns")) { auto v = need(a); if (!v) return false; f.signal_staleness_ns = std::atoll(v); }
        else if (match(a, "--qty-lots"))          { auto v = need(a); if (!v) return false; f.qty_lots = std::atoll(v); }
        else if (match(a, "--long-thresh"))       { auto v = need(a); if (!v) return false; f.long_thresh = std::atof(v); }
        else if (match(a, "--short-thresh"))      { auto v = need(a); if (!v) return false; f.short_thresh = std::atof(v); }
        else if (match(a, "--basket-k-sl"))       { auto v = need(a); if (!v) return false; f.basket_k_sl = std::atof(v); }
        else if (match(a, "--basket-k-tp"))       { auto v = need(a); if (!v) return false; f.basket_k_tp = std::atof(v); }
        else if (match(a, "--basket-max-hold-ns")){ auto v = need(a); if (!v) return false; f.basket_max_hold_ns = std::atoll(v); }
        else if (match(a, "--startup-grace-ns"))  { auto v = need(a); if (!v) return false; f.startup_grace_ns = std::atoll(v); }
        else if (match(a, "--seed"))              { auto v = need(a); if (!v) return false; f.seed = std::strtoull(v, nullptr, 10); }
        else if (match(a, "--markets"))           { auto v = need(a); if (!v) return false; f.markets = v; }
        else if (match(a, "--gateway-bases"))     { auto v = need(a); if (!v) return false; f.gateway_bases = v; }
        else if (match(a, "--ticks"))             { auto v = need(a); if (!v) return false; f.ticks = v; }
        else if (match(a, "--lots"))              { auto v = need(a); if (!v) return false; f.lots = v; }
        else if (match(a, "--heartbeat-ms"))      { auto v = need(a); if (!v) return false; f.heartbeat_ms = std::atoll(v); }
        else if (match(a, "--help") || match(a, "-h")) { usage(); std::exit(0); }
        else { std::fprintf(stderr, "unknown flag: %s\n", argv[i]); return false; }
    }
    return true;
}

int run_sim(const Flags& f) {
    using namespace gb;

    AuditLog audit;
    audit.open(f.audit_log);

    if (!f.manifest.empty()) {
        std::ostringstream js;
        js << "{"
           << "\"strategy\":\"" << json_escape(f.strategy) << "\","
           << "\"venue\":\"" << json_escape(f.venue) << "\","
           << "\"source\":\"" << json_escape(f.source) << "\","
           << "\"seed\":" << f.seed << ","
           << "\"long_thresh\":" << f.long_thresh << ","
           << "\"short_thresh\":" << f.short_thresh << ","
           << "\"qty_lots\":" << f.qty_lots << ","
           << "\"k_sl\":" << f.basket_k_sl << ","
           << "\"k_tp\":" << f.basket_k_tp << ","
           << "\"max_position\":" << f.max_position
           << "}";
        write_manifest(f.manifest, js.str());
    }

    venue::SimVenue::Config cfg;
    cfg.source_dir = f.source;
    // Default 6 markets — the canonical basket. Symbols / specs default to
    // 1.0 / 1.0 quantisation when no recording is supplied (used by tests).
    for (std::uint32_t i = 0; i < strategies::KyleBasket::kNumMarkets; ++i) {
        cfg.markets.push_back(MarketId{i});
        cfg.symbols.push_back("symbol_" + std::to_string(i));
        venue::MarketSpec s{};
        s.id = MarketId{i};
        cfg.market_specs.push_back(s);
    }
    cfg.seed = f.seed;
    venue::SimVenue sv(std::move(cfg));

    strategies::KyleBasket::Params sp;
    sp.long_thresh      = f.long_thresh;
    sp.short_thresh     = f.short_thresh;
    sp.qty              = Lots{f.qty_lots};
    sp.k_sl             = f.basket_k_sl;
    sp.k_tp             = f.basket_k_tp;
    sp.max_hold_ns      = f.basket_max_hold_ns;
    sp.startup_grace_ns = f.startup_grace_ns;
    strategies::KyleBasket strat(sp);

    auto poms = make_poms(sv, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxSpreadTicks{f.max_spread_ticks}
    );
    poms.run();
    return 0;
}

template <class Venue>
int run_live(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::KyleBasket::Params sp;
    sp.long_thresh      = f.long_thresh;
    sp.short_thresh     = f.short_thresh;
    sp.qty              = Lots{f.qty_lots};
    sp.k_sl             = f.basket_k_sl;
    sp.k_tp             = f.basket_k_tp;
    sp.max_hold_ns      = f.basket_max_hold_ns;
    sp.startup_grace_ns = f.startup_grace_ns;
    strategies::KyleBasket strat(sp);

    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxSpreadTicks{f.max_spread_ticks}
    );
    poms.run();
    return 0;
}

int run_hyperliquid(const Flags& f) {
    using namespace gb;

    auto syms  = split_csv(f.markets);
    auto bases = split_csv(f.gateway_bases);
    auto ticks = split_csv(f.ticks);
    auto lots  = split_csv(f.lots);

    if (syms.empty() || syms.size() != bases.size()
        || syms.size() != ticks.size() || syms.size() != lots.size()) {
        std::fprintf(stderr,
            "--venue hyperliquid requires --markets, --gateway-bases, --ticks, --lots "
            "to be non-empty and equal-length comma-separated lists\n");
        return 1;
    }

    AuditLog audit;
    audit.open(f.audit_log);

    venue::HyperliquidVenue::Config cfg;
    cfg.heartbeat_ns = f.heartbeat_ms * 1'000'000LL;
    if (!f.record_to.empty()) cfg.record_to = f.record_to;
    for (std::size_t i = 0; i < syms.size(); ++i) {
        venue::HyperliquidVenue::MarketSpec m;
        m.id            = MarketId{static_cast<std::uint32_t>(i)};
        m.symbol        = syms[i];
        m.socket_prefix = bases[i];
        m.tick_size     = std::atof(ticks[i].c_str());
        m.lot_size      = std::atof(lots[i].c_str());
        cfg.markets.push_back(std::move(m));
    }

    try {
        venue::HyperliquidVenue vn(std::move(cfg));
        return run_live(vn, f, audit);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "hyperliquid venue failed to start: %s\n", e.what());
        return 1;
    }
}

int run_binance(const Flags& f) {
    using namespace gb;

    auto syms  = split_csv(f.markets);
    auto bases = split_csv(f.gateway_bases);
    auto ticks = split_csv(f.ticks);
    auto lots  = split_csv(f.lots);
    if (syms.size() != 1 || bases.size() != 1
        || ticks.size() != 1 || lots.size() != 1) {
        std::fprintf(stderr,
            "--venue binance requires exactly one entry in each of --markets, "
            "--gateway-bases, --ticks, --lots\n");
        return 1;
    }

    AuditLog audit;
    audit.open(f.audit_log);

    venue::BinanceVenue::Config cfg;
    cfg.id            = MarketId{0};
    cfg.symbol        = syms[0];
    cfg.socket_prefix = bases[0];
    cfg.tick_size     = std::atof(ticks[0].c_str());
    cfg.lot_size      = std::atof(lots[0].c_str());
    cfg.heartbeat_ns  = f.heartbeat_ms * 1'000'000LL;
    if (!f.record_to.empty()) cfg.record_to = f.record_to;

    try {
        venue::BinanceVenue vn(std::move(cfg));
        return run_live(vn, f, audit);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "binance venue failed to start: %s\n", e.what());
        return 1;
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { usage(); return 1; }

    std::string sub = argv[1];
    if (sub == "dashboard") {
        std::fprintf(stderr, "use research/scripts/live_dashboard.py\n");
        return 0;
    }
    if (sub == "compare") {
        std::fprintf(stderr, "use research/scripts/compare_live_sim.py\n");
        return 0;
    }
    if (sub != "run") { usage(); return 1; }

    Flags f;
    if (!parse_flags(argc, argv, 2, f)) return 1;

    if (f.strategy != "kyle_basket") {
        std::fprintf(stderr, "unknown strategy: %s\n", f.strategy.c_str());
        return 2;
    }
    if (f.venue == "hyperliquid") return run_hyperliquid(f);
    if (f.venue == "binance")     return run_binance(f);
    if (f.venue != "sim" && f.venue != "mock") {
        std::fprintf(stderr, "unknown venue: %s\n", f.venue.c_str());
        return 2;
    }
    return run_sim(f);
}
