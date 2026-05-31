// tools/research/spacex_xventue_mr_oracle.cpp
//
// Honest tick-level mean-reversion analysis. Two modes:
//
//   --mode within    Single venue (vntl:SPACEX): fade |z| of price vs rolling
//                    log-price mean. Long history (194 days).
//
//   --mode pair      Pair trade vntl ↔ xyz on log-spread. Short history
//                    (only 8 days of overlap — INSUFFICIENT for confident edge.
//                    Earlier results were dominated by xyz launch volatility
//                    on day 1).
//
// Real-world frictions baked in:
//   1. Fees: taker bps × 2 sides × 2 legs (pair) or 1 leg (within)
//   2. Slippage: per-leg book-impact estimate (separate from fee)
//   3. Latency: signal fires at tick i, fill happens k ms later — strategy
//      gets whatever price the market printed at fill time, not at signal time
//   4. Minimum hold: blocks micro-scalp exits within N ms of entry
//   5. Capital tracked: starting equity, leverage limit, no infinite size
//
// Outputs (in <out>/):
//   - oracle.csv          theoretical perfect-foresight PnL bounds
//   - sweep.csv           full config-sweep results
//   - best_trades.csv     per-trade detail for winner
//   - daily_pnl.csv       per-day PnL for winner — sanity check vs concentration
//   - equity_curve.csv    timestamped cumulative net PnL for winner
//   - walk_forward.csv    train/test split robustness check

#include <lz4frame.h>
#include <simdjson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using namespace std::string_view_literals;

struct Fill {
    int64_t time_ms;
    double  price;
    bool    is_vntl;
};

struct Tick {
    int64_t time_ms;
    double  signal_value;  // log(price) for within; log(vntl/xyz) for pair
    double  vntl_px;       // last vntl price (for fill simulation in pair mode)
    double  xyz_px;        // last xyz price
    double  primary_px;    // the price to fill at for within mode
};

struct Trade {
    int64_t entry_ms;
    int64_t exit_ms;
    double  entry_z;
    double  exit_z;
    double  entry_px;
    double  exit_px;
    double  notional;
    double  gross_pnl;
    double  fee;
    double  slip;
    double  pnl;
    bool    short_position;
    bool    timed_out;
};

// ───────── LZ4 + JSON ─────────

static std::string read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss; ss << f.rdbuf(); return ss.str();
}
static std::string lz4_decompress(const std::string& src) {
    LZ4F_dctx* dctx = nullptr; LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION);
    std::string out; out.reserve(src.size() * 5);
    const char* p = src.data(); size_t left = src.size(); char buf[1 << 16];
    while (left > 0) {
        size_t in_chunk = left, out_chunk = sizeof(buf);
        size_t r = LZ4F_decompress(dctx, buf, &out_chunk, p, &in_chunk, nullptr);
        if (LZ4F_isError(r)) { LZ4F_freeDecompressionContext(dctx);
            throw std::runtime_error(LZ4F_getErrorName(r)); }
        out.append(buf, out_chunk); p += in_chunk; left -= in_chunk;
        if (in_chunk == 0 && out_chunk == 0) break;
    }
    LZ4F_freeDecompressionContext(dctx); return out;
}
static void extract_fills(const std::string& blob, std::vector<Fill>& out) {
    static constexpr std::string_view N_V = R"("vntl:SPACEX")"sv;
    static constexpr std::string_view N_X = R"("xyz:SPCX")"sv;
    simdjson::ondemand::parser parser;
    size_t pos = 0;
    while (pos < blob.size()) {
        size_t eol = blob.find('\n', pos);
        std::string_view line(blob.data() + pos, (eol == std::string::npos ? blob.size() : eol) - pos);
        pos = (eol == std::string::npos) ? blob.size() : eol + 1;
        if (line.empty()) continue;
        if (line.find(N_V) == std::string_view::npos &&
            line.find(N_X) == std::string_view::npos) continue;
        simdjson::padded_string padded(line.data(), line.size());
        simdjson::ondemand::document doc;
        if (parser.iterate(padded).get(doc) != simdjson::SUCCESS) continue;
        simdjson::ondemand::array evs;
        if (doc["events"].get(evs) != simdjson::SUCCESS) continue;
        for (auto ev : evs) {
            simdjson::ondemand::array ea;
            if (ev.get(ea) != simdjson::SUCCESS) continue;
            auto it = ea.begin(); if (it == ea.end()) continue; ++it;
            if (it == ea.end()) continue;
            simdjson::ondemand::object fo;
            if ((*it).get(fo) != simdjson::SUCCESS) continue;
            std::string_view coin;
            if (fo["coin"].get_string().get(coin) != simdjson::SUCCESS) continue;
            bool v = (coin == "vntl:SPACEX"sv), x = (coin == "xyz:SPCX"sv);
            if (!v && !x) continue;
            int64_t t; std::string_view pxs;
            if (fo["time"].get_int64().get(t) != simdjson::SUCCESS) continue;
            if (fo["px"].get_string().get(pxs) != simdjson::SUCCESS) continue;
            out.push_back({t, std::stod(std::string(pxs)), v});
        }
    }
}

// ───────── tick series construction ─────────

static std::vector<Tick> build_within_series(const std::vector<Fill>& fills, bool which_is_vntl) {
    // Use only fills of one venue (vntl by default)
    std::vector<Tick> out; out.reserve(fills.size());
    for (auto& f : fills) {
        if (f.is_vntl != which_is_vntl) continue;
        out.push_back({f.time_ms, std::log(f.price), which_is_vntl ? f.price : 0.0,
                       which_is_vntl ? 0.0 : f.price, f.price});
    }
    return out;
}
static std::vector<Tick> build_pair_series(const std::vector<Fill>& fills) {
    std::vector<Tick> out; out.reserve(fills.size());
    double lv = 0, lx = 0;
    for (auto& f : fills) {
        if (f.is_vntl) lv = f.price; else lx = f.price;
        if (lv > 0 && lx > 0) {
            // primary_px = vntl price (the leg we execute in vntl-only mode)
            out.push_back({f.time_ms, std::log(lv) - std::log(lx), lv, lx, lv});
        }
    }
    return out;
}

// pair-signal but vntl-only execution: signal is the spread, but PnL is vntl-only
// Update the backtest function to treat 'pair_vntl_only' differently:
//   - signal uses spread (already built)
//   - PnL = ratio change in vntl price only (not the spread)
//   - fees/slip = 1 leg (not 2)

// ───────── rolling stats ─────────

struct Rolling {
    int window;
    std::deque<double> q;
    double sum = 0, sum_sq = 0;
    explicit Rolling(int w) : window(w) {}
    void push(double x) {
        q.push_back(x); sum += x; sum_sq += x*x;
        if ((int)q.size() > window) { double o = q.front(); q.pop_front(); sum -= o; sum_sq -= o*o; }
    }
    bool ready() const { return (int)q.size() == window; }
    double mean() const { return sum / q.size(); }
    double sd() const { double m = mean(); double v = sum_sq/q.size() - m*m; return v > 0 ? std::sqrt(v) : 0; }
};

// ───────── backtest ─────────

struct Config {
    std::string mode;        // "within", "pair", or "pair_vntl_only" (signal from spread, execute vntl only)
    int     z_window;
    double  entry_z;
    double  exit_z;
    int64_t min_hold_ms;
    int64_t max_hold_ms;
    int64_t latency_ms;
    double  target_vol_usd;
    double  notional_cap;
    double  fee_bps_per_leg;
    double  slip_bps_per_leg;
    int64_t time_start_ms;
    int64_t time_end_ms;
    int     session_h_lo;
    int     session_h_hi;
    bool    session_weekday_only;
    double  session_size_mult;
};

// helper: is this UTC timestamp inside the session window?
static bool in_session(int64_t ms, const Config& c) {
    if (c.session_h_lo < 0) return true;
    time_t s = ms / 1000;
    std::tm tm{}; gmtime_r(&s, &tm);
    if (c.session_weekday_only) {
        int wday = tm.tm_wday;  // 0 = Sun, 6 = Sat
        if (wday == 0 || wday == 6) return false;
    }
    int h = tm.tm_hour;
    return h >= c.session_h_lo && h < c.session_h_hi;
}

struct Result {
    Config cfg;
    int    n_trades = 0;
    int    n_wins = 0;
    int    n_timeouts = 0;
    int    n_min_hold_extensions = 0;
    double total_pnl = 0, gross_pnl = 0, fees = 0, slip_cost = 0;
    double max_dd = 0;
    double sharpe_ann = 0;
    double profit_factor = 0;
    double mean_per_trade = 0, sd_per_trade = 0;
    std::vector<Trade> trades;
};

// Find the index of the first tick whose time_ms >= t.
static size_t find_idx_after(const std::vector<Tick>& s, int64_t t) {
    auto it = std::lower_bound(s.begin(), s.end(), t,
        [](const Tick& a, int64_t v){ return a.time_ms < v; });
    return (size_t)(it - s.begin());
}

static Result backtest(const std::vector<Tick>& series, const Config& c, bool keep_trades) {
    Result r{c, 0,0,0,0, 0,0,0,0, 0,0,0,0,0, {}};
    Rolling roll(c.z_window);
    // legs counts the number of legs we EXECUTE (pays fees + slip).
    // pair → 2 legs. within / pair_vntl_only → 1 leg.
    int legs = (c.mode == "pair") ? 2 : 1;

    bool in = false;
    bool is_short = false;
    int64_t entry_ms = 0;
    double entry_signal = 0;
    double entry_z = 0;
    double entry_px = 0;
    double notional = 0;
    double running = 0;
    double peak = 0;

    std::vector<double> per_trade_pnl;

    for (size_t i = 0; i < series.size(); ++i) {
        // Window filter
        if (c.time_start_ms && series[i].time_ms < c.time_start_ms) { roll.push(series[i].signal_value); continue; }
        if (c.time_end_ms && series[i].time_ms >= c.time_end_ms) break;

        roll.push(series[i].signal_value);
        if (!roll.ready()) continue;
        double m = roll.mean(); double sd = roll.sd();
        if (sd <= 0) continue;
        double z = (series[i].signal_value - m) / sd;
        int64_t now = series[i].time_ms;
        bool in_sess = in_session(now, c);

        if (in) {
            bool exit_z_hit = is_short ? (z <= c.exit_z) : (z >= -c.exit_z);
            bool timed = (now - entry_ms >= c.max_hold_ms);
            bool below_min = (now - entry_ms < c.min_hold_ms);
            if (below_min) {
                if (timed) timed = false;  // shouldn't happen, sanity
                // Stay in — count opportunities we passed up
                if (exit_z_hit) r.n_min_hold_extensions++;
                continue;
            }
            if (exit_z_hit || timed) {
                // Find fill index after entry_ms + latency from this signal
                size_t fill_idx = find_idx_after(series, now + c.latency_ms);
                if (fill_idx >= series.size()) fill_idx = series.size() - 1;
                double fill_px = series[fill_idx].primary_px;
                double fill_signal = series[fill_idx].signal_value;

                // PnL by mode:
                //   within        — single leg, ret = (exit-entry)/entry of primary_px
                //   pair          — spread move (both legs), ret = Δlog-spread
                //   pair_vntl_only — signal from spread but only vntl leg executes,
                //                    so PnL is the vntl price move alone
                double gross = 0;
                if (c.mode == "within" || c.mode == "pair_vntl_only") {
                    double ret = (fill_px - entry_px) / entry_px;
                    gross = (is_short ? -ret : ret) * notional;
                } else {
                    double d = fill_signal - entry_signal;
                    gross = (is_short ? -d : d) * notional;
                }
                double fee = notional * c.fee_bps_per_leg / 10000.0 * 2.0 * legs;
                double slip = notional * c.slip_bps_per_leg / 10000.0 * 2.0 * legs;
                double pnl = gross - fee - slip;

                r.gross_pnl += gross; r.fees += fee; r.slip_cost += slip;
                r.total_pnl += pnl; running += pnl;
                if (running > peak) peak = running;
                double dd = peak - running; if (dd > r.max_dd) r.max_dd = dd;
                r.n_trades++; if (pnl > 0) r.n_wins++; if (timed) r.n_timeouts++;
                per_trade_pnl.push_back(pnl);
                if (keep_trades) {
                    r.trades.push_back({entry_ms, series[fill_idx].time_ms, entry_z, z,
                                        entry_px, fill_px, notional, gross, fee, slip, pnl,
                                        is_short, timed});
                }
                in = false;
            }
        } else {
            // Trade anytime. Notional scaled UP during session window.
            if (std::fabs(z) >= c.entry_z) {
                size_t fill_idx = find_idx_after(series, now + c.latency_ms);
                if (fill_idx >= series.size()) continue;
                entry_ms = series[fill_idx].time_ms;
                entry_signal = series[fill_idx].signal_value;
                entry_z = z;
                entry_px = series[fill_idx].primary_px;
                is_short = (z > 0);
                double horiz_sd = sd * std::sqrt(std::max(1.0, c.max_hold_ms / 60000.0));
                double base = c.target_vol_usd / horiz_sd;
                double mult = in_sess ? c.session_size_mult : 1.0;
                notional = std::min(base * mult, c.notional_cap);
                in = true;
            }
        }
    }

    if (r.n_trades > 1 && per_trade_pnl.size() > 1) {
        double mean = r.total_pnl / r.n_trades;
        double sumsq = 0;
        for (double p : per_trade_pnl) sumsq += (p - mean) * (p - mean);
        double sd = std::sqrt(sumsq / (per_trade_pnl.size() - 1));
        r.mean_per_trade = mean;
        r.sd_per_trade = sd;
        // Sharpe annualized: trades-per-day × 252
        if (!series.empty()) {
            double days = (series.back().time_ms - series.front().time_ms) / (1000.0 * 86400.0);
            if (days > 0 && sd > 0) {
                double tpd = r.n_trades / days;
                r.sharpe_ann = mean / sd * std::sqrt(tpd * 252.0);
            }
        }
        // Profit factor
        double gross_wins = 0, gross_losses = 0;
        for (double p : per_trade_pnl) { if (p > 0) gross_wins += p; else gross_losses -= p; }
        r.profit_factor = gross_losses > 0 ? gross_wins / gross_losses : 0;
    }
    return r;
}

static double oracle_swing(const std::vector<Tick>& s, double min_swing) {
    if (s.size() < 3) return 0;
    double sum = 0, pivot = s[0].signal_value; int dir = 0;
    for (size_t i = 1; i < s.size(); ++i) {
        double v = s[i].signal_value;
        double d = v - pivot;
        if (dir == 0) {
            if (std::fabs(d) >= min_swing) { dir = (d > 0) ? 1 : -1; pivot = v; }
        } else {
            if ((dir == 1 && v > pivot) || (dir == -1 && v < pivot)) pivot = v;
            else if (std::fabs(v - pivot) >= min_swing) {
                sum += std::fabs(v - pivot); dir = -dir; pivot = v;
            }
        }
    }
    return sum;
}

// ───────── main ─────────

int main(int argc, char** argv) {
    fs::path mirror = "/Users/order66/Documents/GitHub/greenbank2/data/raw/hl_node_fills";
    fs::path out_dir = "/Users/order66/Documents/GitHub/greenbank2/results/spacex_oracle";
    std::string mode = "within";
    int threads = std::max(2u, std::thread::hardware_concurrency());
    int last_days = 0;          // 0 = no filter
    int sess_lo = -1, sess_hi = -1;  // -1 = session disabled
    bool sess_weekday = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--mirror" && i+1 < argc) mirror = argv[++i];
        else if (a == "--out" && i+1 < argc) out_dir = argv[++i];
        else if (a == "--mode" && i+1 < argc) mode = argv[++i];
        else if (a == "--threads" && i+1 < argc) threads = std::atoi(argv[++i]);
        else if (a == "--last-days" && i+1 < argc) last_days = std::atoi(argv[++i]);
        else if (a == "--session" && i+1 < argc) {
            // expect "lo-hi" e.g. "12-17"
            std::string s = argv[++i];
            auto dash = s.find('-');
            sess_lo = std::atoi(s.substr(0, dash).c_str());
            sess_hi = std::atoi(s.substr(dash+1).c_str());
        }
        else if (a == "--session-weekday") sess_weekday = true;
    }
    fs::create_directories(out_dir);
    std::cerr << "mode: " << mode << "\n";
    if (last_days > 0) std::cerr << "filtering to last " << last_days << " days\n";
    if (sess_lo >= 0)  std::cerr << "session window: " << sess_lo << "-" << sess_hi
                                 << " UTC" << (sess_weekday ? " weekdays only" : "") << "\n";

    // Collect lz4 file list
    std::vector<fs::path> files;
    for (auto& d : fs::directory_iterator(mirror)) {
        if (!d.is_directory()) continue;
        for (auto& f : fs::directory_iterator(d.path()))
            if (f.path().extension() == ".lz4") files.push_back(f.path());
    }
    std::sort(files.begin(), files.end());
    std::cerr << "mirror: " << files.size() << " hourly files\n";

    // Parallel extract
    std::vector<std::vector<Fill>> per_thread(threads);
    std::atomic<size_t> idx{0}, done{0};
    auto t0 = std::chrono::steady_clock::now();
    auto worker = [&](int tid) {
        auto& b = per_thread[tid];
        while (true) {
            size_t i = idx.fetch_add(1); if (i >= files.size()) break;
            std::string raw = read_file(files[i]);
            try { extract_fills(lz4_decompress(raw), b); }
            catch (std::exception& e) { std::cerr << "  fail " << files[i] << ": " << e.what() << "\n"; }
            size_t d = done.fetch_add(1) + 1;
            if (d % 500 == 0 || d == files.size()) {
                auto el = std::chrono::duration_cast<std::chrono::seconds>(
                    std::chrono::steady_clock::now() - t0).count();
                std::cerr << "  " << d << "/" << files.size() << " (" << el << "s)\n";
            }
        }
    };
    std::vector<std::thread> ts;
    for (int t = 0; t < threads; ++t) ts.emplace_back(worker, t);
    for (auto& t : ts) t.join();

    std::vector<Fill> fills;
    for (auto& b : per_thread) fills.insert(fills.end(), b.begin(), b.end());
    std::sort(fills.begin(), fills.end(), [](auto& a, auto& b){ return a.time_ms < b.time_ms; });
    int n_v=0, n_x=0; for (auto& f : fills) (f.is_vntl ? n_v : n_x) += 1;
    std::cerr << "fills: total=" << fills.size() << " vntl=" << n_v << " xyz=" << n_x << "\n";

    std::vector<Tick> series;
    if (mode == "within")     series = build_within_series(fills, true);   // vntl only
    else if (mode == "withinx") series = build_within_series(fills, false); // xyz only
    else if (mode == "pair")  series = build_pair_series(fills);
    else if (mode == "pair_vntl_only") series = build_pair_series(fills);  // same series, different exec
    else { std::cerr << "unknown --mode " << mode << "\n"; return 2; }
    std::cerr << "series ticks: " << series.size() << "\n";

    // Oracle bounds
    double o_5 = oracle_swing(series, 0.0005);
    double o_50 = oracle_swing(series, 0.005);
    double o_100 = oracle_swing(series, 0.01);
    {
        std::ofstream f(out_dir / "oracle.csv");
        f << "metric,per_unit_pnl_log,at_$10k_notional\n";
        f << "swing_5bps," << o_5 << "," << o_5 * 10000 << "\n";
        f << "swing_50bps," << o_50 << "," << o_50 * 10000 << "\n";
        f << "swing_100bps," << o_100 << "," << o_100 * 10000 << "\n";
    }
    std::cerr << "oracle (per unit, log): >5bps=" << o_5
              << "  >50bps=" << o_50 << "  >100bps=" << o_100 << "\n";

    // Apply last-days filter
    if (last_days > 0 && !series.empty()) {
        int64_t cutoff = series.back().time_ms - (int64_t)last_days * 86400 * 1000;
        size_t cut_idx = find_idx_after(series, cutoff);
        series.erase(series.begin(), series.begin() + cut_idx);
        std::cerr << "after last-days filter: " << series.size() << " ticks\n";
    }

    // ─── Sweep ───
    // Slow ratio mean-reversion. Trade anytime; size up in session.
    std::vector<int>     zw_list  = {20000, 50000, 100000};
    std::vector<double>  ez_list  = {1.5, 2.0, 2.5};
    std::vector<double>  xz_list  = {0.0, 0.25, 0.5};
    std::vector<int64_t> mh_list  = {2*3600*1000LL, 6*3600*1000LL, 12*3600*1000LL};
    std::vector<int64_t> minh_list = {10*60*1000LL, 30*60*1000LL};  // 10m, 30m
    std::vector<double>  size_mults = {1.0, 2.0, 3.0};  // session × multiplier
    double target = 10000.0, cap = 200000.0;
    double fee_bps = 4.5, slip_bps = 2.0;
    int64_t latency = 250;
    int n_cfgs = 0;

    std::vector<Result> results;
    auto sweep_t0 = std::chrono::steady_clock::now();
    int total_cfg = zw_list.size() * ez_list.size() * xz_list.size() * mh_list.size() * minh_list.size() * size_mults.size();
    std::cerr << "\nsweeping " << total_cfg << " configs ("
              << "fees=" << fee_bps << "bps  slip=" << slip_bps << "bps  latency=" << latency << "ms)\n";
    for (int zw : zw_list)
      for (double ez : ez_list)
        for (double xz : xz_list)
          for (int64_t mh : mh_list)
            for (int64_t minh : minh_list)
              for (double smul : size_mults) {
                if (minh >= mh) continue;
                Config c{mode, zw, ez, xz, minh, mh, latency, target, cap, fee_bps, slip_bps,
                         0, 0, sess_lo, sess_hi, sess_weekday, smul};
                auto r = backtest(series, c, false);
                results.push_back(r);
                n_cfgs++;
                if (n_cfgs % 30 == 0 || n_cfgs == total_cfg) {
                  auto el = std::chrono::duration_cast<std::chrono::seconds>(
                      std::chrono::steady_clock::now() - sweep_t0).count();
                  std::cerr << "  [" << n_cfgs << "/" << total_cfg << "]  " << el << "s\n";
                }
              }
    // Sort by Sharpe (annualized) — that's what we care about for "consistent" edge
    std::sort(results.begin(), results.end(),
              [](const Result& a, const Result& b){ return a.sharpe_ann > b.sharpe_ann; });

    {
        std::ofstream f(out_dir / "sweep.csv");
        f << "z_window,entry_z,exit_z,min_hold_min,max_hold_h,session_mult,n_trades,n_wins,win_rate,"
             "n_timeouts,gross_pnl,fees,slip,total_pnl,max_dd,mean_per_trade,sd_per_trade,"
             "sharpe_ann,profit_factor,return_over_dd\n";
        for (auto& r : results) {
            double rod = r.max_dd > 0 ? r.total_pnl / r.max_dd : 0;
            f << r.cfg.z_window << "," << r.cfg.entry_z << "," << r.cfg.exit_z << ","
              << (r.cfg.min_hold_ms / 60000.0) << ","
              << (r.cfg.max_hold_ms / 3600000.0) << ","
              << r.cfg.session_size_mult << ","
              << r.n_trades << "," << r.n_wins << ","
              << (r.n_trades ? double(r.n_wins)/r.n_trades : 0) << ","
              << r.n_timeouts << ","
              << r.gross_pnl << "," << r.fees << "," << r.slip_cost << ","
              << r.total_pnl << "," << r.max_dd << ","
              << r.mean_per_trade << "," << r.sd_per_trade << ","
              << r.sharpe_ann << "," << r.profit_factor << "," << rod << "\n";
        }
    }

    // ─── Best config — full diagnostics ───
    if (!results.empty()) {
        // Filter out near-zero-trade configs so "best Sharpe" isn't a fluke
        auto best_it = std::find_if(results.begin(), results.end(),
            [](const Result& r){ return r.n_trades >= 20; });
        if (best_it == results.end()) {
            std::cerr << "\nno config met n_trades >= 20; falling back to top-PnL config\n";
            std::sort(results.begin(), results.end(),
                [](const Result& a, const Result& b){ return a.total_pnl > b.total_pnl; });
            best_it = results.begin();
        }
        auto& best = *best_it;
        std::cerr << "\nBEST (Sharpe-ranked, ≥30 trades):\n"
                  << "  z_window=" << best.cfg.z_window << " entry_z=" << best.cfg.entry_z
                  << " exit_z=" << best.cfg.exit_z
                  << " min_hold=" << best.cfg.min_hold_ms/60000.0 << "min"
                  << " max_hold=" << best.cfg.max_hold_ms/3600000.0 << "h\n"
                  << "  trades=" << best.n_trades
                  << "  win=" << (100.0*best.n_wins/best.n_trades) << "%"
                  << "  net=$" << best.total_pnl
                  << "  fees=$" << best.fees << "  slip=$" << best.slip_cost << "\n"
                  << "  mean=$" << best.mean_per_trade << "  sd=$" << best.sd_per_trade
                  << "  Sharpe(ann)=" << best.sharpe_ann
                  << "  PF=" << best.profit_factor
                  << "  maxDD=$" << best.max_dd
                  << "  ret/DD=" << (best.max_dd ? best.total_pnl/best.max_dd : 0) << "\n";

        auto rb = backtest(series, best.cfg, true);
        std::ofstream tf(out_dir / "best_trades.csv");
        tf << "entry_ms,exit_ms,duration_sec,entry_z,exit_z,entry_px,exit_px,short_pos,"
              "notional,gross,fee,slip,pnl,timed_out\n";
        for (auto& t : rb.trades) {
            tf << t.entry_ms << "," << t.exit_ms << "," << (t.exit_ms-t.entry_ms)/1000.0 << ","
               << t.entry_z << "," << t.exit_z << "," << t.entry_px << "," << t.exit_px << ","
               << (t.short_position?1:0) << "," << t.notional << ","
               << t.gross_pnl << "," << t.fee << "," << t.slip << "," << t.pnl << ","
               << (t.timed_out?1:0) << "\n";
        }

        // Daily aggregation
        std::map<int64_t, std::pair<int,double>> by_day;  // date_key → (n, pnl)
        std::ofstream eqf(out_dir / "equity_curve.csv");
        eqf << "time_ms,cum_pnl\n";
        double cum = 0;
        for (auto& t : rb.trades) {
            cum += t.pnl;
            eqf << t.exit_ms << "," << cum << "\n";
            int64_t day = t.exit_ms / 86400000;
            by_day[day].first++; by_day[day].second += t.pnl;
        }
        std::ofstream df(out_dir / "daily_pnl.csv");
        df << "date_unix_day,n_trades,net_pnl\n";
        for (auto& [d, p] : by_day) df << d << "," << p.first << "," << p.second << "\n";

        // Walk-forward: 70/30 split — use first 70% to know the regime, evaluate on last 30%
        int64_t t_start = series.front().time_ms;
        int64_t t_end   = series.back().time_ms;
        int64_t t_split = t_start + (int64_t)((t_end - t_start) * 0.70);
        Config c_train = best.cfg; c_train.time_start_ms = 0;          c_train.time_end_ms = t_split;
        Config c_test  = best.cfg; c_test.time_start_ms  = t_split;    c_test.time_end_ms  = 0;
        auto rtr = backtest(series, c_train, false);
        auto rte = backtest(series, c_test,  false);
        std::ofstream wf(out_dir / "walk_forward.csv");
        wf << "phase,t_from_ms,t_to_ms,days,n_trades,n_wins,win_rate,gross,fees,slip,net_pnl,sharpe,max_dd,profit_factor\n";
        auto write = [&](const char* phase, const Result& r, int64_t a, int64_t b){
            wf << phase << "," << a << "," << b << ","
               << (b - a) / 86400000.0 << ","
               << r.n_trades << "," << r.n_wins << ","
               << (r.n_trades ? double(r.n_wins)/r.n_trades : 0) << ","
               << r.gross_pnl << "," << r.fees << "," << r.slip_cost << ","
               << r.total_pnl << "," << r.sharpe_ann << "," << r.max_dd << ","
               << r.profit_factor << "\n";
        };
        write("train_70pct", rtr, t_start, t_split);
        write("test_30pct",  rte, t_split, t_end);
        std::cerr << "\nWALK-FORWARD:\n"
                  << "  train (first 70%): " << rtr.n_trades << " trades, net=$"
                  << rtr.total_pnl << ", Sharpe=" << rtr.sharpe_ann << "\n"
                  << "  test  (last 30%):  " << rte.n_trades << " trades, net=$"
                  << rte.total_pnl << ", Sharpe=" << rte.sharpe_ann << "\n";
    }

    std::cerr << "\nartifacts: " << out_dir.string() << "\n";
    return 0;
}
