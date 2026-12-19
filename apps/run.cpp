// greenbank2/apps/run.cpp — the only binary.
//
// CLI:
//   gb run --venue {sim|hyperliquid|binance|mock} --strategy {kyle_basket} [flags]
//   gb md-collect --markets ... --record-root DIR [flags]
//   gb dashboard [--prefix PREFIX]
//   gb compare   --live PREFIX --sim PREFIX
//
// Only `sim` is wired end-to-end in v2 today; HL / binance print a guidance
// message and exit 2 until the live venues land.

int md_collect_main(int argc, char** argv);   // apps/md_collect.cpp

#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <atomic>
#include <chrono>
#include <csignal>
#include <thread>

#include "../core/log.hpp"
#include "../core/types.hpp"
#include "../poms/audit.hpp"
#include "../poms/manifest.hpp"
#include "../poms/poms.hpp"
#include "../poms/risk.hpp"
#include "../strategies/funding_carry.hpp"
#include "../strategies/kyle_basket.hpp"
#include "../strategies/mean_revert_basket.hpp"
#include "../strategies/pair_dispersion_fade.hpp"
#include "../strategies/portfolio.hpp"
#include "../strategies/vwap_sale.hpp"
#include "../strategies/momentum_solo.hpp"
#include "../strategies/safety.hpp"
#include "../strategies/volume_generator.hpp"
#include "../strategies/volume_generator_rise.hpp"
#include "../venue/binance_venue.hpp"
#include "../venue/hl_native_venue.hpp"
#include "../venue/hl_price_watch.hpp"
#include "../venue/risex_native_venue.hpp"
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
    std::string log_spec     = "";        // overrides GB_LOG env if non-empty
    bool        no_heartbeat        = false;  // skip 1Hz heartbeat audit lines
    bool        latency_default_sim = false;  // opt back into 5ms lognormal MD/place/cancel/fill
    // Explicit per-component latency in nanoseconds. -1 = use whatever the
    // latency-default-sim or zero default would have given. Set ≥ 0 to
    // override with a constant. Useful to model slow CEX routing (~1-2s).
    long long   latency_md_ns       = -1;
    long long   latency_place_ns    = -1;
    long long   latency_cancel_ns   = -1;
    long long   latency_fill_ns     = -1;
    // Starting balances: cash in USD, positions as CSV "market_idx:lots,…"
    double      starting_cash       = 0.0;
    std::string starting_positions  = "";
    // Per-market fees in bps, CSVs parallel to --markets. Defaults left to
    // MarketSpec built-in values (2.0 maker / 4.5 taker = Binance perp non-VIP).
    std::string maker_bps_csv       = "";
    std::string taker_bps_csv       = "";
    // Path for the JSON summary that POMS writes after run completes.
    std::string summary_out         = "";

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
    // Per-leg notional in USD. Each market is sized to ~this many dollars
    // at entry time using the live mid + per-market tick/lot — gives the
    // basket equal-risk legs across BTC/ETH/SOL/XRP/DOGE/BNB regardless of
    // how their per-coin lot sizes differ.
    double      usd_per_leg         = 500.0;
    // CSV of per-market usd_per_leg, parallel to --markets. Empty = use
    // the scalar usd_per_leg above for every market. Values of 0 in the
    // CSV mean "fall back to scalar for that one market".
    std::string usd_per_leg_csv     = "";
    double      basket_k_sl         = 2.0;
    double      basket_k_tp         = 4.0;
    long long   basket_max_hold_ns  = 24LL * 3600 * 1'000'000'000;
    long long   trigger_cooldown_ns = 24LL * 3600 * 1'000'000'000;
    long long   startup_grace_ns    = 30LL * 60 * 1'000'000'000;

    // PairDispersionFade-specific.
    long long   pair_k_sig          = 30;
    long long   pair_k_btc          = 60;
    long long   pair_z_window       = 1440;
    long long   pair_corr_window    = 1440;
    double      pair_z_thresh       = 3.0;
    double      pair_btc_z_thresh   = 1.5;
    double      pair_corr_max       = 0.74;
    double      pair_exit_z_thresh  = 0.0;
    double      pair_entry_z_max    = 0.0;
    double      pair_stop_z_thresh  = 0.0;
    long long   pair_regime_window  = 0;
    double      pair_regime_min_bps = 0.0;
    long long   pair_regime_stale_ns = 7LL * 24 * 3600 * 1'000'000'000;
    long long   pair_hold_scale_window = 0;
    double      pair_hold_scale_lo_bps = -5.0;
    double      pair_hold_scale_hi_bps = 15.0;
    double      pair_hold_scale_min    = 0.33;
    double      pair_hold_scale_max    = 2.0;
    double      pair_lock_trigger_bps  = 0.0;
    double      pair_lock_stop_bps     = 20.0;
    long long   pair_lock_cooldown_ns  = 60LL * 60 * 1'000'000'000;
    long long   pair_flip_window       = 0;
    double      pair_flip_min_bps      = -10.0;
    long long   pair_lean_window_bars  = 0;
    long long   pair_lean_min_align    = -2;
    long long   pair_lean_mode_size    = 0;
    bool        pair_lean_force_bull_a = false;
    bool        pair_lean_force_bull_b = false;
    long long   pair_max_hold_ns    = 60LL * 60 * 1'000'000'000;
    double      pair_max_loss_usd   = 0.0;
    double      pair_max_gain_usd   = 0.0;
    double      pair_entry_spread_min_bps = 0.0;
    double      pair_entry_spread_max_bps = 0.0;
    bool        pair_skip_saturday  = false;
    long long   pair_hod_peak_start = -1;
    long long   pair_hod_peak_end   = -1;
    double      pair_hod_offpeak_weight = 1.0;
    bool        pair_beta_hedge     = true;
    // Vol-scaled sizing: scale usd_per_leg by max(24h vol leg A, leg B) /
    // reference, clipped to [floor, cap]. Skip entry below floor.
    bool        pair_vol_scaling_enabled = false;
    double      pair_vol_scaling_floor   = 0.5;
    double      pair_vol_scaling_cap     = 3.0;
    double      pair_vol_scaling_ref_override = 0.0;
    long long   pair_vol_scaling_warmup_min   = 4320;   // ~3 days
    std::string pair_trade_log_csv  = "";
    std::string pair_label          = "";

    std::uint64_t seed              = 42;

    // momentum_solo-specific (when --strategy momentum_solo).
    double      ms_long_thresh     = +0.10;
    double      ms_short_thresh    = -0.10;
    double      ms_usd_per_position = 1000.0;
    double      ms_k_sl            = 2.0;
    double      ms_k_tp            = 4.0;
    double      ms_sl_bps_floor    = 25.0;
    double      ms_tp_bps_floor    = 50.0;
    long long   ms_max_hold_ns     = 8LL * 3600 * 1'000'000'000;
    long long   ms_trigger_cooldown_ns = 1LL * 3600 * 1'000'000'000;

    // VWAP-specific (when --strategy vwap_sale).
    double      vwap_target_usd    = 0.0;        // total USD notional to liquidate
    std::string vwap_direction     = "sell";     // "sell" | "buy"
    long long   vwap_duration_ns   = 4LL * 3600 * 1'000'000'000;
    long long   vwap_slice_ns      = 60LL * 1'000'000'000;
    long long   vwap_mkt_idx       = 0;
    long long   vwap_inv_floor     = LLONG_MIN / 2;
    long long   vwap_inv_ceil      = LLONG_MAX / 2;
    bool        vwap_inv_band_set  = false;

    // volume_generator-specific (when --strategy volume_generator). Defaults
    // mirror VolumeGenerator::Params; the tuner overrides via these flags.
    long long   vg_fv_halflife_ns    = 1'000'000'000;
    long long   vg_trend_halflife_ns = 600LL * 1'000'000'000;
    double      vg_theta_fade        = 0.0;
    double      vg_theta_trend       = 0.0;
    long long   vg_band_delta_ticks  = 1;
    long long   vg_grid_spacing_ticks= 1;
    long long   vg_grid_levels       = 3;
    double      vg_base_qty_lots      = 1.0;
    double      vg_participation_cap  = 0.10;
    long long   vg_flow_halflife_ns   = 60LL * 1'000'000'000;
    double      vg_sigma_warn_bps      = 0.0;
    double      vg_sigma_max_bps       = 0.0;
    double      vg_dd_warn_frac        = 0.0;
    double      vg_dd_max_frac         = 0.0;
    long long   vg_max_inventory_lots  = 1000;
    long long   vg_requote_period_ns   = 1'000'000'000;
    long long   vg_min_trades_per_mkt  = 50;
    bool        vg_session_filter      = false;
    long long   vg_session_start_hr    = 10;
    long long   vg_session_end_hr      = 18;
    bool        vg_weekdays_only       = false;
    long long   vg_quote_hour_mask     = 0;
    long long   vg_skip_dow_mask       = 0;
    long long   vg_winddown_hour_mask  = 0;
    long long   vg_hard_inventory_lots = 0;
    long long   vg_flatten_chunk_lots   = 0;
    std::string vg_live_overrides_path  = "";
    long long   vg_live_overrides_poll_ms = 1000;
    // Fade tiers (Jane St "increase fade on losing days"). Off by default.
    bool        vg_fade_enabled         = false;
    long long   vg_fade_override_tier   = -1;
    std::string vg_fade_thresholds_csv  = "";   // 3 vals: tier1/tier2/tier3 daily PnL USD triggers (negative)
    std::string vg_fade_size_mult_csv   = "";
    std::string vg_fade_skew_mult_csv   = "";
    std::string vg_fade_band_add_csv    = "";
    std::string vg_fade_cooldown_mult_csv = "";
    // Per-market overrides (CSV parallel to --markets). Empty = use scalar.
    std::string vg_band_per_market         = "";
    std::string vg_grid_spacing_per_market = "";
    std::string vg_base_qty_per_market     = "";
    std::string vg_min_notional_per_market = "";
    double      vg_winddown_size_gain_mult = 2.0;
    double      vg_winddown_participation_mult = 0.5;
    long long   vg_fill_cooldown_ns    = 0;
    double      vg_inv_skew            = 0.0;
    double      vg_dir_pref            = 0.0;
    double      vg_inv_size_gain       = 0.0;
    double      vg_trend_pull_bps      = 0.0;
    double      vg_trend_one_sided_bps = 0.0;
    bool        vg_hold_quotes         = false;
    long long   vg_requote_band_ticks  = 0;
    long long   vg_hard_exit_max_walks = 0;
    double      vg_ofi_blend           = 0.0;
    double      vg_ofi_pull            = 0.0;

    // ---- per-market rolling-PnL adaptive sizing (#A8). Defaults mirror the
    // strategy Params defaults so the unconditional build-site assignments are
    // a no-op when the operator doesn't pass the flags. ----
    bool        vg_pnl_size_enabled    = false;
    double      vg_pnl_size_gain       = 0.0;
    long long   vg_pnl_size_fast_hl_ns = 7200000000000LL;
    long long   vg_pnl_size_slow_hl_ns = 43200000000000LL;
    double      vg_pnl_size_ref_usd    = 50.0;
    double      vg_pnl_size_mult_min   = 0.25;
    double      vg_pnl_size_mult_max   = 3.0;

    // ---- time-of-week + vol band regime (#A10). Defaults mirror the strategy
    // Params so the unconditional build-site assignment is a no-op when unset. ----
    bool        vg_band_regime_enabled = false;
    bool        vg_band_hour_schedule_off = false;
    double      vg_band_vol_ref        = 200.0;
    double      vg_band_vol_clamp_lo   = 0.6;
    double      vg_band_vol_clamp_hi   = 1.6;
    double      vg_band_regime_mult_min = 0.4;
    double      vg_band_regime_mult_max = 2.5;

    // ---- adaptive displacement back-off gate (#A13). Defaults mirror strategy
    // Params so the unconditional build-site assignment is a no-op when unset. ----
    bool        vg_disp_gate_enabled      = false;
    double      vg_disp_anchor_halflife_ns = 1.8e12;
    double      vg_disp_typ_halflife_ns    = 1.8e12;
    double      vg_disp_ratio_thresh       = 3.0;
    double      vg_disp_gain               = 1.0;
    double      vg_disp_mult_max           = 4.0;
    double      vg_disp_recover_per_sec    = 0.0015;
    double      vg_disp_persist_ns         = 0.0;

    // ---- vol-adaptive requote cadence (#A11). Defaults mirror strategy. ----
    bool        vg_requote_vol_enabled  = false;
    long long   vg_requote_period_min_ns = 1000000000LL;
    long long   vg_requote_period_max_ns = 30000000000LL;
    double      vg_requote_vol_ref       = 200.0;

    // ---- take-profit-via-taker (#A12). Defaults mirror strategy. ----
    bool        vg_tp_taker_enabled    = false;
    double      vg_tp_take_profit_bps  = 15.0;
    long long   vg_tp_min_inv_lots     = 1;
    long long   vg_tp_chunk_lots       = 0;
    long long   vg_tp_cooldown_ns      = 1000000000LL;

    // ---- HL cross-venue defence (volume_generator_rise only) -------------
    bool         vg_hl_pull_enabled       = false;
    std::string  vg_hl_coin               = "BTC";
    double       vg_hl_divergence_bps     = 8.0;
    long long    vg_hl_pull_hold_ns       = 2'000'000'000LL;
    long long    vg_hl_basis_halflife_ns  = 60'000'000'000LL;
    long long    vg_hl_basis_warmup_ns    = 30'000'000'000LL;

    // Live-venue flags (Python-gateway path).
    std::string markets        = "";       // comma-separated symbols
    std::string gateway_bases  = "";       // comma-separated prefixes (per market)
    std::string ticks          = "";       // comma-separated tick sizes
    std::string lots           = "";       // comma-separated lot sizes
    long long   heartbeat_ms   = 5'000;

    // Native-HL venue flags (no gateway sidecar).
    std::string native_asset_idxs   = "";   // csv of HL universe indices
    std::string native_sz_decimals  = "";   // csv (parallel to markets)
    std::string native_px_decimals  = "";   // csv (parallel to markets)
    std::string native_priv_env     = "GB_HL_PRIVATE_KEY";
    std::string native_addr_env     = "GB_HL_WALLET_ADDRESS";
    bool        native_testnet      = false;
    bool        native_no_trade     = false;   // paper mode: sign+log, never POST
    bool        native_post_only    = false;   // limit orders use ALO (post-only)
    long long   native_account_poll_ms      = 0;     // 0 = disabled
    double      native_account_drift_warn_usd = 10.0;
    long long   native_submit_min_interval_ms = 0;   // 0 = disabled, 500 = ≤2/s
    std::string native_builder_address  = "";        // HL builder code (#A9); "" = off
    long long   native_builder_fee_bps10 = 0;        // tenths of a bp; 25 = 2.5 bps

    // Native-RISEx venue flags.
    std::string risex_market_ids    = "";   // csv of RISEx numeric market_ids (parallel to markets)
    std::string risex_priv_env      = "RISEX_SIGNER_PRIV";
    std::string risex_addr_env      = "RISEX_SIGNER_ADDR";
    std::string risex_account_env   = "RISEX_ACCOUNT";

    // ---- Safety strategy extras (volume_generator + hard overlays). ----
    double      safety_daily_mtm_stop_usd      = 0.0;
    double      safety_velocity_trigger_bps    = 0.0;
    long long   safety_velocity_window_ns      = 30LL * 1'000'000'000;
    double      safety_hard_inv_cap_usd        = 0.0;
    long long   safety_cooldown_after_stop_ns  = 60LL * 60 * 1'000'000'000;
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

// Apply a CSV of per-market values to a fixed-size array on
// strategies::VolumeGenerator::Params (or anything else with the same shape).
// Empty CSV → no-op (scalar fallback in the strategy stays in effect).
// Empty cell → 0 (also falls back to scalar in the strategy).
template <class Arr, class Conv>
inline void fill_per_market(Arr& dst, const std::string& csv, Conv conv) {
    if (csv.empty()) return;
    const auto items = split_csv(csv);
    for (std::size_t i = 0; i < items.size() && i < dst.size(); ++i) {
        if (items[i].empty()) { dst[i] = {}; continue; }
        dst[i] = conv(items[i].c_str());
    }
}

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
        "  --log SPEC                logging: 'info' | 'strategy=debug,risk=warn' | etc.\n"
        "                             (also reads GB_LOG env if set)\n"
        "\n"
        "Risk caps:\n"
        "  --max-position N          per-market position cap, lots\n"
        "  --max-daily-loss USD      session loss cap\n"
        "  --max-notional-today USD  session traded-notional cap\n"
        "\n"
        "Strategy:\n"
        "  --usd-per-leg USD         per-leg notional (kyle_basket; default $500)\n"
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
        else if (match(a, "--log"))               { auto v = need(a); if (!v) return false; f.log_spec  = v; }
        else if (match(a, "--no-heartbeat"))      { f.no_heartbeat = true; }
        else if (match(a, "--latency-default-sim")) { f.latency_default_sim = true; }
        else if (match(a, "--latency-md-ns"))     { auto v = need(a); if (!v) return false; f.latency_md_ns     = std::atoll(v); }
        else if (match(a, "--latency-place-ns"))  { auto v = need(a); if (!v) return false; f.latency_place_ns  = std::atoll(v); }
        else if (match(a, "--latency-cancel-ns")) { auto v = need(a); if (!v) return false; f.latency_cancel_ns = std::atoll(v); }
        else if (match(a, "--latency-fill-ns"))   { auto v = need(a); if (!v) return false; f.latency_fill_ns   = std::atoll(v); }
        else if (match(a, "--starting-cash"))       { auto v = need(a); if (!v) return false; f.starting_cash = std::atof(v); }
        else if (match(a, "--starting-positions"))  { auto v = need(a); if (!v) return false; f.starting_positions = v; }
        else if (match(a, "--maker-bps"))           { auto v = need(a); if (!v) return false; f.maker_bps_csv = v; }
        else if (match(a, "--taker-bps"))           { auto v = need(a); if (!v) return false; f.taker_bps_csv = v; }
        else if (match(a, "--summary-out"))         { auto v = need(a); if (!v) return false; f.summary_out = v; }
        else if (match(a, "--max-position"))      { auto v = need(a); if (!v) return false; f.max_position = std::atoll(v); }
        else if (match(a, "--max-daily-loss"))    { auto v = need(a); if (!v) return false; f.max_daily_loss = std::atof(v); }
        else if (match(a, "--max-notional-today")){ auto v = need(a); if (!v) return false; f.max_notional_today = std::atof(v); }
        else if (match(a, "--max-orders-session")){ auto v = need(a); if (!v) return false; f.max_orders_session = std::atoll(v); }
        else if (match(a, "--max-order-rate"))    { auto v = need(a); if (!v) return false; f.max_order_rate = std::atoll(v); }
        else if (match(a, "--max-spread-ticks"))  { auto v = need(a); if (!v) return false; f.max_spread_ticks = std::atoll(v); }
        else if (match(a, "--price-dev-bps"))     { auto v = need(a); if (!v) return false; f.price_dev_bps = std::atof(v); }
        else if (match(a, "--signal-staleness-ns")) { auto v = need(a); if (!v) return false; f.signal_staleness_ns = std::atoll(v); }
        else if (match(a, "--usd-per-leg"))       { auto v = need(a); if (!v) return false; f.usd_per_leg = std::atof(v); }
        else if (match(a, "--ms-long-thresh"))    { auto v = need(a); if (!v) return false; f.ms_long_thresh = std::atof(v); }
        else if (match(a, "--ms-short-thresh"))   { auto v = need(a); if (!v) return false; f.ms_short_thresh = std::atof(v); }
        else if (match(a, "--ms-usd"))            { auto v = need(a); if (!v) return false; f.ms_usd_per_position = std::atof(v); }
        else if (match(a, "--ms-k-sl"))           { auto v = need(a); if (!v) return false; f.ms_k_sl = std::atof(v); }
        else if (match(a, "--ms-k-tp"))           { auto v = need(a); if (!v) return false; f.ms_k_tp = std::atof(v); }
        else if (match(a, "--ms-max-hold-ns"))    { auto v = need(a); if (!v) return false; f.ms_max_hold_ns = std::atoll(v); }
        else if (match(a, "--ms-trigger-cooldown-ns")) { auto v = need(a); if (!v) return false; f.ms_trigger_cooldown_ns = std::atoll(v); }
        else if (match(a, "--long-thresh"))       { auto v = need(a); if (!v) return false; f.long_thresh = std::atof(v); }
        else if (match(a, "--short-thresh"))      { auto v = need(a); if (!v) return false; f.short_thresh = std::atof(v); }
        else if (match(a, "--basket-k-sl"))       { auto v = need(a); if (!v) return false; f.basket_k_sl = std::atof(v); }
        else if (match(a, "--basket-k-tp"))       { auto v = need(a); if (!v) return false; f.basket_k_tp = std::atof(v); }
        else if (match(a, "--basket-max-hold-ns")){ auto v = need(a); if (!v) return false; f.basket_max_hold_ns = std::atoll(v); }
        else if (match(a, "--trigger-cooldown-ns")){ auto v = need(a); if (!v) return false; f.trigger_cooldown_ns = std::atoll(v); }
        else if (match(a, "--usd-per-leg-csv"))   { auto v = need(a); if (!v) return false; f.usd_per_leg_csv = v; }
        else if (match(a, "--startup-grace-ns"))  { auto v = need(a); if (!v) return false; f.startup_grace_ns = std::atoll(v); }
        else if (match(a, "--pair-k-sig"))        { auto v = need(a); if (!v) return false; f.pair_k_sig         = std::atoll(v); }
        else if (match(a, "--pair-k-btc"))        { auto v = need(a); if (!v) return false; f.pair_k_btc         = std::atoll(v); }
        else if (match(a, "--pair-z-window"))     { auto v = need(a); if (!v) return false; f.pair_z_window      = std::atoll(v); }
        else if (match(a, "--pair-corr-window"))  { auto v = need(a); if (!v) return false; f.pair_corr_window   = std::atoll(v); }
        else if (match(a, "--pair-z-thresh"))     { auto v = need(a); if (!v) return false; f.pair_z_thresh      = std::atof(v);  }
        else if (match(a, "--pair-btc-z-thresh")) { auto v = need(a); if (!v) return false; f.pair_btc_z_thresh  = std::atof(v);  }
        else if (match(a, "--pair-corr-max"))     { auto v = need(a); if (!v) return false; f.pair_corr_max      = std::atof(v);  }
        else if (match(a, "--pair-exit-z-thresh")){ auto v = need(a); if (!v) return false; f.pair_exit_z_thresh = std::atof(v);  }
        else if (match(a, "--pair-entry-z-max"))  { auto v = need(a); if (!v) return false; f.pair_entry_z_max   = std::atof(v);  }
        else if (match(a, "--pair-stop-z-thresh")){ auto v = need(a); if (!v) return false; f.pair_stop_z_thresh = std::atof(v);  }
        else if (match(a, "--pair-regime-window")){ auto v = need(a); if (!v) return false; f.pair_regime_window = std::atoll(v); }
        else if (match(a, "--pair-regime-min-bps")){auto v = need(a); if (!v) return false; f.pair_regime_min_bps= std::atof(v);  }
        else if (match(a, "--pair-regime-stale-ns")){auto v = need(a); if (!v) return false; f.pair_regime_stale_ns= std::atoll(v); }
        else if (match(a, "--pair-hold-scale-window")){auto v = need(a); if (!v) return false; f.pair_hold_scale_window= std::atoll(v); }
        else if (match(a, "--pair-hold-scale-lo-bps")){auto v = need(a); if (!v) return false; f.pair_hold_scale_lo_bps= std::atof(v); }
        else if (match(a, "--pair-hold-scale-hi-bps")){auto v = need(a); if (!v) return false; f.pair_hold_scale_hi_bps= std::atof(v); }
        else if (match(a, "--pair-hold-scale-min"))   {auto v = need(a); if (!v) return false; f.pair_hold_scale_min   = std::atof(v); }
        else if (match(a, "--pair-hold-scale-max"))   {auto v = need(a); if (!v) return false; f.pair_hold_scale_max   = std::atof(v); }
        else if (match(a, "--pair-lock-trigger-bps")) {auto v = need(a); if (!v) return false; f.pair_lock_trigger_bps = std::atof(v); }
        else if (match(a, "--pair-lock-stop-bps"))    {auto v = need(a); if (!v) return false; f.pair_lock_stop_bps    = std::atof(v); }
        else if (match(a, "--pair-lock-cooldown-ns")) {auto v = need(a); if (!v) return false; f.pair_lock_cooldown_ns = std::atoll(v); }
        else if (match(a, "--pair-flip-window"))      {auto v = need(a); if (!v) return false; f.pair_flip_window      = std::atoll(v); }
        else if (match(a, "--pair-flip-min-bps"))     {auto v = need(a); if (!v) return false; f.pair_flip_min_bps     = std::atof(v);  }
        else if (match(a, "--pair-lean-window-bars")) {auto v = need(a); if (!v) return false; f.pair_lean_window_bars = std::atoll(v); }
        else if (match(a, "--pair-lean-min-align"))   {auto v = need(a); if (!v) return false; f.pair_lean_min_align   = std::atoll(v); }
        else if (match(a, "--pair-lean-mode-size"))   {auto v = need(a); if (!v) return false; f.pair_lean_mode_size   = std::atoll(v); }
        else if (match(a, "--pair-lean-force-bull-a")){ f.pair_lean_force_bull_a = true; }
        else if (match(a, "--pair-lean-force-bull-b")){ f.pair_lean_force_bull_b = true; }
        else if (match(a, "--pair-max-hold-ns"))  { auto v = need(a); if (!v) return false; f.pair_max_hold_ns   = std::atoll(v); }
        else if (match(a, "--pair-max-loss-usd")) { auto v = need(a); if (!v) return false; f.pair_max_loss_usd  = std::atof(v);  }
        else if (match(a, "--pair-max-gain-usd")) { auto v = need(a); if (!v) return false; f.pair_max_gain_usd  = std::atof(v);  }
        else if (match(a, "--pair-entry-spread-min-bps")) { auto v = need(a); if (!v) return false; f.pair_entry_spread_min_bps = std::atof(v); }
        else if (match(a, "--pair-entry-spread-max-bps")) { auto v = need(a); if (!v) return false; f.pair_entry_spread_max_bps = std::atof(v); }
        else if (match(a, "--pair-skip-saturday")){ f.pair_skip_saturday = true; }
        else if (match(a, "--pair-hod-peak-start")){auto v = need(a); if (!v) return false; f.pair_hod_peak_start = std::atoll(v); }
        else if (match(a, "--pair-hod-peak-end"))  {auto v = need(a); if (!v) return false; f.pair_hod_peak_end   = std::atoll(v); }
        else if (match(a, "--pair-hod-offpeak-weight")){auto v = need(a); if (!v) return false; f.pair_hod_offpeak_weight = std::atof(v); }
        else if (match(a, "--pair-no-beta-hedge")){ f.pair_beta_hedge = false; }
        else if (match(a, "--pair-vol-scaling"))  { f.pair_vol_scaling_enabled = true; }
        else if (match(a, "--pair-vol-floor"))    { auto v = need(a); if (!v) return false; f.pair_vol_scaling_floor = std::atof(v); }
        else if (match(a, "--pair-vol-cap"))      { auto v = need(a); if (!v) return false; f.pair_vol_scaling_cap   = std::atof(v); }
        else if (match(a, "--pair-vol-ref"))      { auto v = need(a); if (!v) return false; f.pair_vol_scaling_ref_override = std::atof(v); }
        else if (match(a, "--pair-vol-warmup-min")) { auto v = need(a); if (!v) return false; f.pair_vol_scaling_warmup_min = std::atoll(v); }
        else if (match(a, "--pair-trade-log"))    { auto v = need(a); if (!v) return false; f.pair_trade_log_csv = v; }
        else if (match(a, "--pair-label"))        { auto v = need(a); if (!v) return false; f.pair_label          = v; }
        else if (match(a, "--seed"))              { auto v = need(a); if (!v) return false; f.seed = std::strtoull(v, nullptr, 10); }
        else if (match(a, "--markets"))           { auto v = need(a); if (!v) return false; f.markets = v; }
        else if (match(a, "--gateway-bases"))     { auto v = need(a); if (!v) return false; f.gateway_bases = v; }
        else if (match(a, "--ticks"))             { auto v = need(a); if (!v) return false; f.ticks = v; }
        else if (match(a, "--lots"))              { auto v = need(a); if (!v) return false; f.lots = v; }
        else if (match(a, "--heartbeat-ms"))      { auto v = need(a); if (!v) return false; f.heartbeat_ms = std::atoll(v); }
        // VWAP
        else if (match(a, "--vwap-target-usd"))   { auto v = need(a); if (!v) return false; f.vwap_target_usd = std::atof(v); }
        else if (match(a, "--vwap-direction"))    { auto v = need(a); if (!v) return false; f.vwap_direction   = v; }
        else if (match(a, "--vwap-duration-ns"))  { auto v = need(a); if (!v) return false; f.vwap_duration_ns = std::atoll(v); }
        else if (match(a, "--vwap-slice-ns"))     { auto v = need(a); if (!v) return false; f.vwap_slice_ns    = std::atoll(v); }
        else if (match(a, "--vwap-mkt-idx"))      { auto v = need(a); if (!v) return false; f.vwap_mkt_idx     = std::atoll(v); }
        else if (match(a, "--inv-floor"))         { auto v = need(a); if (!v) return false; f.vwap_inv_floor   = std::atoll(v); f.vwap_inv_band_set = true; }
        else if (match(a, "--inv-ceil"))          { auto v = need(a); if (!v) return false; f.vwap_inv_ceil    = std::atoll(v); f.vwap_inv_band_set = true; }
        else if (match(a, "--vg-fv-halflife-ns"))   { auto v = need(a); if (!v) return false; f.vg_fv_halflife_ns    = std::atoll(v); }
        else if (match(a, "--vg-trend-halflife-ns")){ auto v = need(a); if (!v) return false; f.vg_trend_halflife_ns = std::atoll(v); }
        else if (match(a, "--vg-theta-fade"))       { auto v = need(a); if (!v) return false; f.vg_theta_fade        = std::atof(v); }
        else if (match(a, "--vg-theta-trend"))      { auto v = need(a); if (!v) return false; f.vg_theta_trend       = std::atof(v); }
        else if (match(a, "--vg-band-delta-ticks")) { auto v = need(a); if (!v) return false; f.vg_band_delta_ticks  = std::atoll(v); }
        else if (match(a, "--vg-grid-spacing-ticks")){auto v = need(a); if (!v) return false; f.vg_grid_spacing_ticks= std::atoll(v); }
        else if (match(a, "--vg-grid-levels"))      { auto v = need(a); if (!v) return false; f.vg_grid_levels       = std::atoll(v); }
        else if (match(a, "--vg-base-qty-lots"))    { auto v = need(a); if (!v) return false; f.vg_base_qty_lots     = std::atof(v); }
        else if (match(a, "--vg-participation-cap")){ auto v = need(a); if (!v) return false; f.vg_participation_cap = std::atof(v); }
        else if (match(a, "--vg-flow-halflife-ns")) { auto v = need(a); if (!v) return false; f.vg_flow_halflife_ns  = std::atoll(v); }
        else if (match(a, "--vg-sigma-warn-bps"))   { auto v = need(a); if (!v) return false; f.vg_sigma_warn_bps    = std::atof(v); }
        else if (match(a, "--vg-sigma-max-bps"))    { auto v = need(a); if (!v) return false; f.vg_sigma_max_bps     = std::atof(v); }
        else if (match(a, "--vg-dd-warn-frac"))     { auto v = need(a); if (!v) return false; f.vg_dd_warn_frac      = std::atof(v); }
        else if (match(a, "--vg-dd-max-frac"))      { auto v = need(a); if (!v) return false; f.vg_dd_max_frac       = std::atof(v); }
        else if (match(a, "--vg-max-inventory-lots")){auto v = need(a); if (!v) return false; f.vg_max_inventory_lots= std::atoll(v); }
        else if (match(a, "--vg-requote-period-ns")){ auto v = need(a); if (!v) return false; f.vg_requote_period_ns = std::atoll(v); }
        else if (match(a, "--vg-min-trades-per-mkt")){auto v = need(a); if (!v) return false; f.vg_min_trades_per_mkt= std::atoll(v); }
        else if (match(a, "--vg-session-filter"))   { f.vg_session_filter = true; }
        else if (match(a, "--vg-session-start-hr")) { auto v = need(a); if (!v) return false; f.vg_session_start_hr  = std::atoll(v); }
        else if (match(a, "--vg-session-end-hr"))   { auto v = need(a); if (!v) return false; f.vg_session_end_hr    = std::atoll(v); }
        else if (match(a, "--vg-weekdays-only"))    { f.vg_weekdays_only = true; }
        else if (match(a, "--vg-quote-hour-mask"))  { auto v = need(a); if (!v) return false; f.vg_quote_hour_mask = std::atoll(v); }
        else if (match(a, "--vg-skip-dow-mask"))    { auto v = need(a); if (!v) return false; f.vg_skip_dow_mask   = std::atoll(v); }
        else if (match(a, "--vg-winddown-hour-mask")) { auto v = need(a); if (!v) return false; f.vg_winddown_hour_mask = std::atoll(v); }
        else if (match(a, "--vg-hard-inventory-lots")) { auto v = need(a); if (!v) return false; f.vg_hard_inventory_lots = std::atoll(v); }
        else if (match(a, "--vg-flatten-chunk-lots")) { auto v = need(a); if (!v) return false; f.vg_flatten_chunk_lots = std::atoll(v); }
        else if (match(a, "--vg-live-overrides"))     { auto v = need(a); if (!v) return false; f.vg_live_overrides_path = v; }
        else if (match(a, "--vg-live-overrides-poll-ms")) { auto v = need(a); if (!v) return false; f.vg_live_overrides_poll_ms = std::atoll(v); }
        else if (match(a, "--vg-fade"))                 { f.vg_fade_enabled = true; }
        else if (match(a, "--vg-fade-override-tier"))   { auto v = need(a); if (!v) return false; f.vg_fade_override_tier = std::atoll(v); }
        else if (match(a, "--vg-fade-thresholds-usd"))  { auto v = need(a); if (!v) return false; f.vg_fade_thresholds_csv = v; }
        else if (match(a, "--vg-fade-size-mult"))       { auto v = need(a); if (!v) return false; f.vg_fade_size_mult_csv = v; }
        else if (match(a, "--vg-fade-skew-mult"))       { auto v = need(a); if (!v) return false; f.vg_fade_skew_mult_csv = v; }
        else if (match(a, "--vg-fade-band-add"))        { auto v = need(a); if (!v) return false; f.vg_fade_band_add_csv = v; }
        else if (match(a, "--vg-fade-cooldown-mult"))   { auto v = need(a); if (!v) return false; f.vg_fade_cooldown_mult_csv = v; }
        else if (match(a, "--vg-band-per-market"))    { auto v = need(a); if (!v) return false; f.vg_band_per_market = v; }
        else if (match(a, "--vg-grid-spacing-per-market")) { auto v = need(a); if (!v) return false; f.vg_grid_spacing_per_market = v; }
        else if (match(a, "--vg-base-qty-per-market")) { auto v = need(a); if (!v) return false; f.vg_base_qty_per_market = v; }
        else if (match(a, "--vg-min-notional-per-market")) { auto v = need(a); if (!v) return false; f.vg_min_notional_per_market = v; }
        else if (match(a, "--safety-daily-mtm-stop-usd"))   { auto v = need(a); if (!v) return false; f.safety_daily_mtm_stop_usd      = std::atof(v); }
        else if (match(a, "--safety-velocity-trigger-bps")) { auto v = need(a); if (!v) return false; f.safety_velocity_trigger_bps    = std::atof(v); }
        else if (match(a, "--safety-velocity-window-ns"))   { auto v = need(a); if (!v) return false; f.safety_velocity_window_ns      = std::atoll(v); }
        else if (match(a, "--safety-hard-inv-cap-usd"))     { auto v = need(a); if (!v) return false; f.safety_hard_inv_cap_usd        = std::atof(v); }
        else if (match(a, "--safety-cooldown-after-stop-ns")) { auto v = need(a); if (!v) return false; f.safety_cooldown_after_stop_ns = std::atoll(v); }
        else if (match(a, "--vg-winddown-size-gain-mult")) { auto v = need(a); if (!v) return false; f.vg_winddown_size_gain_mult = std::atof(v); }
        else if (match(a, "--vg-winddown-participation-mult")) { auto v = need(a); if (!v) return false; f.vg_winddown_participation_mult = std::atof(v); }
        else if (match(a, "--vg-fill-cooldown-ns")) { auto v = need(a); if (!v) return false; f.vg_fill_cooldown_ns  = std::atoll(v); }
        else if (match(a, "--vg-inv-skew"))         { auto v = need(a); if (!v) return false; f.vg_inv_skew          = std::atof(v); }
        else if (match(a, "--vg-dir-pref"))         { auto v = need(a); if (!v) return false; f.vg_dir_pref          = std::atof(v); }
        else if (match(a, "--vg-inv-size-gain"))    { auto v = need(a); if (!v) return false; f.vg_inv_size_gain     = std::atof(v); }
        else if (match(a, "--vg-trend-pull-bps"))   { auto v = need(a); if (!v) return false; f.vg_trend_pull_bps    = std::atof(v); }
        else if (match(a, "--vg-trend-one-sided-bps")){auto v = need(a); if (!v) return false; f.vg_trend_one_sided_bps = std::atof(v); }
        else if (match(a, "--vg-hold-quotes"))      { f.vg_hold_quotes = true; }
        else if (match(a, "--vg-requote-band-ticks")){auto v = need(a); if (!v) return false; f.vg_requote_band_ticks = std::atoll(v); }
        else if (match(a, "--vg-hard-exit-max-walks")){auto v = need(a); if (!v) return false; f.vg_hard_exit_max_walks = std::atoll(v); }
        else if (match(a, "--vg-ofi-blend"))        { auto v = need(a); if (!v) return false; f.vg_ofi_blend = std::atof(v); }
        else if (match(a, "--vg-ofi-pull"))         { auto v = need(a); if (!v) return false; f.vg_ofi_pull  = std::atof(v); }
        else if (match(a, "--vg-pnl-size"))             { f.vg_pnl_size_enabled = true; }
        else if (match(a, "--vg-pnl-size-gain"))        { auto v = need(a); if (!v) return false; f.vg_pnl_size_gain = std::atof(v); }
        else if (match(a, "--vg-pnl-size-fast-hl-ns"))  { auto v = need(a); if (!v) return false; f.vg_pnl_size_fast_hl_ns = std::atoll(v); }
        else if (match(a, "--vg-pnl-size-slow-hl-ns"))  { auto v = need(a); if (!v) return false; f.vg_pnl_size_slow_hl_ns = std::atoll(v); }
        else if (match(a, "--vg-pnl-size-ref-usd"))     { auto v = need(a); if (!v) return false; f.vg_pnl_size_ref_usd = std::atof(v); }
        else if (match(a, "--vg-pnl-size-mult-min"))    { auto v = need(a); if (!v) return false; f.vg_pnl_size_mult_min = std::atof(v); }
        else if (match(a, "--vg-pnl-size-mult-max"))    { auto v = need(a); if (!v) return false; f.vg_pnl_size_mult_max = std::atof(v); }
        else if (match(a, "--vg-band-regime"))          { f.vg_band_regime_enabled = true; }
        else if (match(a, "--vg-band-hour-schedule-off")) { f.vg_band_hour_schedule_off = true; }
        else if (match(a, "--vg-band-vol-ref"))         { auto v = need(a); if (!v) return false; f.vg_band_vol_ref = std::atof(v); }
        else if (match(a, "--vg-band-vol-clamp-lo"))    { auto v = need(a); if (!v) return false; f.vg_band_vol_clamp_lo = std::atof(v); }
        else if (match(a, "--vg-band-vol-clamp-hi"))    { auto v = need(a); if (!v) return false; f.vg_band_vol_clamp_hi = std::atof(v); }
        else if (match(a, "--vg-band-regime-mult-min")) { auto v = need(a); if (!v) return false; f.vg_band_regime_mult_min = std::atof(v); }
        else if (match(a, "--vg-band-regime-mult-max")) { auto v = need(a); if (!v) return false; f.vg_band_regime_mult_max = std::atof(v); }
        else if (match(a, "--vg-disp-gate"))            { f.vg_disp_gate_enabled = true; }
        else if (match(a, "--vg-disp-anchor-hl-ns"))    { auto v = need(a); if (!v) return false; f.vg_disp_anchor_halflife_ns = std::atof(v); }
        else if (match(a, "--vg-disp-typ-hl-ns"))       { auto v = need(a); if (!v) return false; f.vg_disp_typ_halflife_ns = std::atof(v); }
        else if (match(a, "--vg-disp-ratio-thresh"))    { auto v = need(a); if (!v) return false; f.vg_disp_ratio_thresh = std::atof(v); }
        else if (match(a, "--vg-disp-gain"))            { auto v = need(a); if (!v) return false; f.vg_disp_gain = std::atof(v); }
        else if (match(a, "--vg-disp-mult-max"))        { auto v = need(a); if (!v) return false; f.vg_disp_mult_max = std::atof(v); }
        else if (match(a, "--vg-disp-recover-per-sec")) { auto v = need(a); if (!v) return false; f.vg_disp_recover_per_sec = std::atof(v); }
        else if (match(a, "--vg-disp-persist-ns"))      { auto v = need(a); if (!v) return false; f.vg_disp_persist_ns = std::atof(v); }
        else if (match(a, "--vg-requote-vol"))          { f.vg_requote_vol_enabled = true; }
        else if (match(a, "--vg-requote-period-min-ns")){ auto v = need(a); if (!v) return false; f.vg_requote_period_min_ns = std::atoll(v); }
        else if (match(a, "--vg-requote-period-max-ns")){ auto v = need(a); if (!v) return false; f.vg_requote_period_max_ns = std::atoll(v); }
        else if (match(a, "--vg-requote-vol-ref"))      { auto v = need(a); if (!v) return false; f.vg_requote_vol_ref = std::atof(v); }
        else if (match(a, "--vg-tp-taker"))             { f.vg_tp_taker_enabled = true; }
        else if (match(a, "--vg-tp-take-profit-bps"))   { auto v = need(a); if (!v) return false; f.vg_tp_take_profit_bps = std::atof(v); }
        else if (match(a, "--vg-tp-min-inv-lots"))      { auto v = need(a); if (!v) return false; f.vg_tp_min_inv_lots = std::atoll(v); }
        else if (match(a, "--vg-tp-chunk-lots"))        { auto v = need(a); if (!v) return false; f.vg_tp_chunk_lots = std::atoll(v); }
        else if (match(a, "--vg-tp-cooldown-ns"))       { auto v = need(a); if (!v) return false; f.vg_tp_cooldown_ns = std::atoll(v); }
        else if (match(a, "--vg-hl-pull"))          { f.vg_hl_pull_enabled = true; }
        else if (match(a, "--vg-hl-coin"))          { auto v = need(a); if (!v) return false; f.vg_hl_coin = v; }
        else if (match(a, "--vg-hl-divergence-bps")){ auto v = need(a); if (!v) return false; f.vg_hl_divergence_bps = std::atof(v); }
        else if (match(a, "--vg-hl-pull-hold-ns"))  { auto v = need(a); if (!v) return false; f.vg_hl_pull_hold_ns   = std::atoll(v); }
        else if (match(a, "--vg-hl-basis-halflife-ns")){auto v = need(a); if (!v) return false; f.vg_hl_basis_halflife_ns = std::atoll(v); }
        else if (match(a, "--vg-hl-basis-warmup-ns")){ auto v = need(a); if (!v) return false; f.vg_hl_basis_warmup_ns   = std::atoll(v); }
        // Native HL
        else if (match(a, "--native-asset-idxs")) { auto v = need(a); if (!v) return false; f.native_asset_idxs  = v; }
        else if (match(a, "--native-sz-decimals")){ auto v = need(a); if (!v) return false; f.native_sz_decimals = v; }
        else if (match(a, "--native-px-decimals")){ auto v = need(a); if (!v) return false; f.native_px_decimals = v; }
        else if (match(a, "--native-priv-env"))   { auto v = need(a); if (!v) return false; f.native_priv_env    = v; }
        else if (match(a, "--native-addr-env"))   { auto v = need(a); if (!v) return false; f.native_addr_env    = v; }
        else if (match(a, "--native-testnet"))    { f.native_testnet = true; }
        else if (match(a, "--native-no-trade"))   { f.native_no_trade = true; }
        else if (match(a, "--native-post-only"))  { f.native_post_only = true; }
        else if (match(a, "--native-account-poll-ms")) { auto v = need(a); if (!v) return false; f.native_account_poll_ms = std::atoll(v); }
        else if (match(a, "--native-account-drift-warn-usd")) { auto v = need(a); if (!v) return false; f.native_account_drift_warn_usd = std::atof(v); }
        else if (match(a, "--native-submit-min-interval-ms")) { auto v = need(a); if (!v) return false; f.native_submit_min_interval_ms = std::atoll(v); }
        else if (match(a, "--native-builder-address")) { auto v = need(a); if (!v) return false; f.native_builder_address = v; }
        else if (match(a, "--native-builder-fee-bps10")) { auto v = need(a); if (!v) return false; f.native_builder_fee_bps10 = std::atoll(v); }
        else if (match(a, "--risex-market-ids"))  { auto v = need(a); if (!v) return false; f.risex_market_ids  = v; }
        else if (match(a, "--risex-priv-env"))    { auto v = need(a); if (!v) return false; f.risex_priv_env    = v; }
        else if (match(a, "--risex-addr-env"))    { auto v = need(a); if (!v) return false; f.risex_addr_env    = v; }
        else if (match(a, "--risex-account-env")) { auto v = need(a); if (!v) return false; f.risex_account_env = v; }
        else if (match(a, "--help") || match(a, "-h")) { usage(); std::exit(0); }
        else { std::fprintf(stderr, "unknown flag: %s\n", argv[i]); return false; }
    }
    return true;
}

// Build an InventoryBand from CLI flags. If --inv-floor/--inv-ceil weren't
// passed, the band stays unconfigured (== passes every check).
gb::risk::InventoryBand build_inv_band(const Flags& f) {
    gb::risk::InventoryBand ib;
    if (f.vwap_inv_band_set) {
        ib.set(gb::MarketId{static_cast<std::uint32_t>(f.vwap_mkt_idx)},
                f.vwap_inv_floor, f.vwap_inv_ceil);
    }
    return ib;
}

// Write the end-of-run summary stats JSON to --summary-out (if set) plus a
// human-readable digest to stderr. The summary is the canonical comparison
// surface for "with feature X / without feature X" strategy analysis.
template <class P>
void write_summary(P& poms, const Flags& f) {
    const std::string json = poms.summary_json();
    if (!f.summary_out.empty()) {
        if (std::FILE* fp = std::fopen(f.summary_out.c_str(), "wb")) {
            std::fwrite(json.data(), 1, json.size(), fp);
            std::fputc('\n', fp);
            std::fclose(fp);
        }
    }
    // Always emit the digest to stderr so backtests print stats by default.
    std::fprintf(stderr, "\n=== run summary ===\n%s\n", json.c_str());
}

// Apply the --ticks and --lots CSV flags to every market 0..N-1 in POMS so
// strategies + risk checks size in USD correctly. Silently no-ops when the
// flags are empty (then the global default of 1.0/1.0 is used everywhere).
// Also propagates the --no-heartbeat flag and starting balances.
template <class P>
void apply_market_specs(P& poms, const Flags& f) {
    using namespace gb;
    auto ticks = split_csv(f.ticks);
    auto lots  = split_csv(f.lots);
    const std::size_t n = std::min(ticks.size(), lots.size());
    for (std::size_t i = 0; i < n; ++i) {
        poms.set_market_spec(MarketId{static_cast<std::uint32_t>(i)},
                              std::atof(ticks[i].c_str()),
                              std::atof(lots [i].c_str()));
    }
    if (f.no_heartbeat) poms.disable_audit_heartbeats();
    // Starting balances: --starting-cash sets the opening cash; --starting-
    // positions is a CSV of "lots@market_idx" pairs (already converted from
    // user-facing base units by the launcher). Both must be applied AFTER
    // set_market_spec so mtm computations use the right tick/lot.
    if (f.starting_cash != 0.0) poms.set_starting_cash(f.starting_cash);
    if (!f.starting_positions.empty()) {
        auto items = split_csv(f.starting_positions);
        for (const auto& it : items) {
            // Format: "<market_idx>:<lots>[:<entry_px>]". The optional entry
            // price is supplied by the live boot-seed (run_hyperliquid_native)
            // so POMS books the cost basis; sim seeds omit it (basis-free).
            const auto c1 = it.find(':');
            if (c1 == std::string::npos) continue;
            const std::uint32_t idx = static_cast<std::uint32_t>(
                std::atoi(it.substr(0, c1).c_str()));
            const auto c2 = it.find(':', c1 + 1);
            long long qty   = 0;
            double    entry = 0.0;
            if (c2 == std::string::npos) {
                qty = std::atoll(it.substr(c1 + 1).c_str());
            } else {
                qty   = std::atoll(it.substr(c1 + 1, c2 - c1 - 1).c_str());
                entry = std::atof(it.substr(c2 + 1).c_str());
            }
            poms.set_starting_position(MarketId{idx}, Lots{qty}, entry);
        }
    }
}

template <class Venue>
int run_live_kyle(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::KyleBasket::Params sp;
    sp.long_thresh      = f.long_thresh;
    sp.short_thresh     = f.short_thresh;
    sp.usd_per_leg      = f.usd_per_leg;
    sp.k_sl             = f.basket_k_sl;
    sp.k_tp             = f.basket_k_tp;
    sp.max_hold_ns      = f.basket_max_hold_ns;
    sp.trigger_cooldown_ns = f.trigger_cooldown_ns;
    if (!f.usd_per_leg_csv.empty()) {
        auto v = split_csv(f.usd_per_leg_csv);
        for (std::size_t i = 0; i < v.size() && i < sp.usd_per_leg_per_market.size(); ++i) {
            sp.usd_per_leg_per_market[i] = std::atof(v[i].c_str());
        }
    }
    sp.startup_grace_ns = f.startup_grace_ns;
    strategies::KyleBasket strat(sp);

    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxSpreadTicks{f.max_spread_ticks},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

template <class Venue>
int run_live_vwap(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::VwapSale::Params sp;
    sp.mkt              = MarketId{static_cast<std::uint32_t>(f.vwap_mkt_idx)};
    sp.target_usd       = f.vwap_target_usd;
    sp.direction        = (f.vwap_direction == "buy") ? Side::Bid : Side::Ask;
    sp.duration_ns      = f.vwap_duration_ns;
    sp.slice_period_ns  = f.vwap_slice_ns;
    sp.startup_grace_ns = f.startup_grace_ns;
    strategies::VwapSale strat(sp);

    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxDailyLoss{f.max_daily_loss, f.kill_file},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

template <class Venue>
int run_live_volgen(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::VolumeGenerator::Params sp;
    const std::size_t n_mkt = split_csv(f.markets).size();
    sp.n_markets          = n_mkt ? n_mkt : 1;
    sp.fv_halflife_ns     = f.vg_fv_halflife_ns;
    sp.trend_halflife_ns  = f.vg_trend_halflife_ns;
    sp.theta_fade         = f.vg_theta_fade;
    sp.theta_trend        = f.vg_theta_trend;
    sp.band_delta_ticks   = f.vg_band_delta_ticks;
    sp.grid_spacing_ticks = f.vg_grid_spacing_ticks;
    sp.grid_levels        = static_cast<std::size_t>(f.vg_grid_levels);
    sp.base_qty_lots      = f.vg_base_qty_lots;
    sp.participation_cap  = f.vg_participation_cap;
    sp.flow_halflife_ns   = f.vg_flow_halflife_ns;
    sp.sigma_warn_bps     = f.vg_sigma_warn_bps;
    sp.sigma_max_bps      = f.vg_sigma_max_bps;
    sp.dd_warn_frac       = f.vg_dd_warn_frac;
    sp.dd_max_frac        = f.vg_dd_max_frac;
    sp.max_inventory_lots = f.vg_max_inventory_lots;
    sp.requote_period_ns  = f.vg_requote_period_ns;
    sp.startup_grace_ns   = f.startup_grace_ns;
    sp.min_trades_per_mkt = static_cast<std::size_t>(f.vg_min_trades_per_mkt);
    sp.session_filter     = f.vg_session_filter;
    sp.session_start_sec  = static_cast<int>(f.vg_session_start_hr * 3600);
    sp.session_end_sec    = static_cast<int>(f.vg_session_end_hr * 3600);
    sp.weekdays_only      = f.vg_weekdays_only;
    sp.quote_hour_mask    = static_cast<std::uint32_t>(f.vg_quote_hour_mask);
    sp.skip_dow_mask      = static_cast<std::uint8_t>(f.vg_skip_dow_mask);
    sp.winddown_hour_mask = static_cast<std::uint32_t>(f.vg_winddown_hour_mask);
    sp.hard_inventory_lots = f.vg_hard_inventory_lots;
    sp.flatten_chunk_lots = f.vg_flatten_chunk_lots;
    sp.live_overrides_poll_ns = f.vg_live_overrides_poll_ms * 1'000'000LL;
    fill_per_market(sp.band_delta_ticks_per_market,    f.vg_band_per_market,         [](const char* s){ return std::atoll(s); });
    fill_per_market(sp.grid_spacing_ticks_per_market,  f.vg_grid_spacing_per_market, [](const char* s){ return std::atoll(s); });
    fill_per_market(sp.base_qty_lots_per_market,       f.vg_base_qty_per_market,     [](const char* s){ return std::atof(s); });
    fill_per_market(sp.min_notional_usd_per_market,    f.vg_min_notional_per_market, [](const char* s){ return std::atof(s); });
    sp.winddown_size_gain_mult = f.vg_winddown_size_gain_mult;
    sp.winddown_participation_mult = f.vg_winddown_participation_mult;
    sp.fill_cooldown_ns   = f.vg_fill_cooldown_ns;
    sp.inv_skew           = f.vg_inv_skew;
    sp.dir_pref           = f.vg_dir_pref;
    sp.inv_size_gain      = f.vg_inv_size_gain;
    sp.trend_pull_bps     = f.vg_trend_pull_bps;
    sp.trend_one_sided_bps = f.vg_trend_one_sided_bps;
    sp.hold_quotes        = f.vg_hold_quotes;
    sp.requote_band_ticks = f.vg_requote_band_ticks;
    sp.hard_exit_max_walks = f.vg_hard_exit_max_walks;
    sp.ofi_blend          = f.vg_ofi_blend;
    sp.ofi_pull           = f.vg_ofi_pull;
    sp.pnl_size_enabled          = f.vg_pnl_size_enabled;
    sp.pnl_size_gain             = f.vg_pnl_size_gain;
    sp.pnl_size_fast_halflife_ns = f.vg_pnl_size_fast_hl_ns;
    sp.pnl_size_slow_halflife_ns = f.vg_pnl_size_slow_hl_ns;
    sp.pnl_size_ref_usd          = f.vg_pnl_size_ref_usd;
    sp.pnl_size_mult_min         = f.vg_pnl_size_mult_min;
    sp.pnl_size_mult_max         = f.vg_pnl_size_mult_max;
    sp.band_regime_enabled       = f.vg_band_regime_enabled;
    sp.band_hour_schedule_off    = f.vg_band_hour_schedule_off;
    sp.band_vol_ref              = f.vg_band_vol_ref;
    sp.band_vol_clamp_lo         = f.vg_band_vol_clamp_lo;
    sp.band_vol_clamp_hi         = f.vg_band_vol_clamp_hi;
    sp.band_regime_mult_min      = f.vg_band_regime_mult_min;
    sp.band_regime_mult_max      = f.vg_band_regime_mult_max;
    sp.disp_gate_enabled         = f.vg_disp_gate_enabled;
    sp.disp_anchor_halflife_ns   = f.vg_disp_anchor_halflife_ns;
    sp.disp_typ_halflife_ns      = f.vg_disp_typ_halflife_ns;
    sp.disp_ratio_thresh         = f.vg_disp_ratio_thresh;
    sp.disp_gain                 = f.vg_disp_gain;
    sp.disp_mult_max             = f.vg_disp_mult_max;
    sp.disp_recover_per_sec      = f.vg_disp_recover_per_sec;
    sp.disp_persist_ns           = f.vg_disp_persist_ns;
    sp.requote_vol_enabled       = f.vg_requote_vol_enabled;
    sp.requote_period_min_ns     = f.vg_requote_period_min_ns;
    sp.requote_period_max_ns     = f.vg_requote_period_max_ns;
    sp.requote_vol_ref           = f.vg_requote_vol_ref;
    sp.tp_taker_enabled          = f.vg_tp_taker_enabled;
    sp.tp_take_profit_bps        = f.vg_tp_take_profit_bps;
    sp.tp_min_inv_lots           = f.vg_tp_min_inv_lots;
    sp.tp_chunk_lots             = f.vg_tp_chunk_lots;
    sp.tp_cooldown_ns            = f.vg_tp_cooldown_ns;
    sp.fade_enabled       = f.vg_fade_enabled;
    sp.fade_override_tier = static_cast<int>(f.vg_fade_override_tier);
    fill_per_market(sp.fade_tier_thresholds_usd, f.vg_fade_thresholds_csv,    [](const char* s){ return std::atof(s); });
    fill_per_market(sp.fade_tier_size_mult,      f.vg_fade_size_mult_csv,     [](const char* s){ return std::atof(s); });
    fill_per_market(sp.fade_tier_skew_mult,      f.vg_fade_skew_mult_csv,     [](const char* s){ return std::atof(s); });
    fill_per_market(sp.fade_tier_band_add,       f.vg_fade_band_add_csv,      [](const char* s){ return std::atoll(s); });
    fill_per_market(sp.fade_tier_cooldown_mult,  f.vg_fade_cooldown_mult_csv, [](const char* s){ return std::atof(s); });
    strategies::VolumeGenerator strat(sp);
    if (!f.vg_live_overrides_path.empty())
        strat.set_live_overrides_path(f.vg_live_overrides_path);

    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxDailyLoss{f.max_daily_loss, f.kill_file},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

// RISE-version of run_live_volgen: identical setup, swaps the strategy class.
// VolumeGeneratorRise adds BookDiff-driven fv updates (book may move without
// trades on RISEx). Original strategy is unchanged.
template <class Venue>
int run_live_volgen_rise(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::VolumeGeneratorRise::Params sp;
    const std::size_t n_mkt = split_csv(f.markets).size();
    sp.n_markets          = n_mkt ? n_mkt : 1;
    sp.fv_halflife_ns     = f.vg_fv_halflife_ns;
    sp.trend_halflife_ns  = f.vg_trend_halflife_ns;
    sp.theta_fade         = f.vg_theta_fade;
    sp.theta_trend        = f.vg_theta_trend;
    sp.band_delta_ticks   = f.vg_band_delta_ticks;
    sp.grid_spacing_ticks = f.vg_grid_spacing_ticks;
    sp.grid_levels        = static_cast<std::size_t>(f.vg_grid_levels);
    sp.base_qty_lots      = f.vg_base_qty_lots;
    sp.participation_cap  = f.vg_participation_cap;
    sp.flow_halflife_ns   = f.vg_flow_halflife_ns;
    sp.sigma_warn_bps     = f.vg_sigma_warn_bps;
    sp.sigma_max_bps      = f.vg_sigma_max_bps;
    sp.dd_warn_frac       = f.vg_dd_warn_frac;
    sp.dd_max_frac        = f.vg_dd_max_frac;
    sp.max_inventory_lots = f.vg_max_inventory_lots;
    sp.requote_period_ns  = f.vg_requote_period_ns;
    sp.startup_grace_ns   = f.startup_grace_ns;
    sp.min_trades_per_mkt = static_cast<std::size_t>(f.vg_min_trades_per_mkt);
    sp.session_filter     = f.vg_session_filter;
    sp.session_start_sec  = static_cast<int>(f.vg_session_start_hr * 3600);
    sp.session_end_sec    = static_cast<int>(f.vg_session_end_hr * 3600);
    sp.weekdays_only      = f.vg_weekdays_only;
    sp.quote_hour_mask    = static_cast<std::uint32_t>(f.vg_quote_hour_mask);
    sp.skip_dow_mask      = static_cast<std::uint8_t>(f.vg_skip_dow_mask);
    sp.winddown_hour_mask = static_cast<std::uint32_t>(f.vg_winddown_hour_mask);
    sp.hard_inventory_lots = f.vg_hard_inventory_lots;
    // VolumeGeneratorRise has no per-market / flatten_chunk fields yet —
    // those live on the plain VolumeGenerator. RISEx only ships the BTC market
    // anyway, so the scalar fallback is fine until we port the changes.
    // (dir_pref #A14 is VolumeGenerator-only — not ported to the Rise struct.)
    sp.winddown_size_gain_mult = f.vg_winddown_size_gain_mult;
    sp.winddown_participation_mult = f.vg_winddown_participation_mult;
    sp.fill_cooldown_ns   = f.vg_fill_cooldown_ns;
    sp.inv_skew           = f.vg_inv_skew;
    sp.inv_size_gain      = f.vg_inv_size_gain;
    sp.trend_pull_bps     = f.vg_trend_pull_bps;
    sp.trend_one_sided_bps = f.vg_trend_one_sided_bps;
    sp.hold_quotes        = f.vg_hold_quotes;
    sp.ofi_blend          = f.vg_ofi_blend;
    sp.ofi_pull           = f.vg_ofi_pull;
    sp.hl_pull_enabled       = f.vg_hl_pull_enabled;
    sp.hl_divergence_bps     = f.vg_hl_divergence_bps;
    sp.hl_pull_hold_ns       = f.vg_hl_pull_hold_ns;
    // BTC tick on RISEx is $0.10 (default). Override only if you trade a
    // non-BTC RISEx market with a different USD step.
    sp.step_price_usd        = 0.1;
    sp.hl_basis_halflife_ns  = f.vg_hl_basis_halflife_ns;
    sp.hl_basis_warmup_ns    = f.vg_hl_basis_warmup_ns;
    strategies::VolumeGeneratorRise strat(sp);

    // Optional HL cross-venue price watch. When enabled, runs a background
    // WS thread subscribing to HL's BBO for `f.vg_hl_coin` and exposes the
    // latest mid as cents (×100) to the strategy for divergence detection.
    std::unique_ptr<gb::venue::hlwatch::HlPriceWatch> hl_watch;
    if (f.vg_hl_pull_enabled) {
        gb::venue::hlwatch::HlPriceWatch::Config wc{};
        wc.coin = f.vg_hl_coin.empty() ? std::string("BTC") : f.vg_hl_coin;
        hl_watch = std::make_unique<gb::venue::hlwatch::HlPriceWatch>(std::move(wc));
        hl_watch->start();
        auto* w = hl_watch.get();
        strat.set_hl_mid_source([w] { return w->mid_cents(); });
    }

    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxDailyLoss{f.max_daily_loss, f.kill_file},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

// 3-strategy portfolio: kyle_basket + mean_revert_basket + funding_carry,
// equal-weighted. Per-strategy params come from f (kyle_basket flags) +
// defaults for the others — config schema extensions for per-strategy
// params is a follow-up. Starting capital splits 3-way; each strategy
// sizes its legs at the same scalar $usd_per_leg (kyle's flag value).
template <class Venue>
int run_live_portfolio(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::KyleBasket::Params kp;
    kp.long_thresh         = f.long_thresh;
    kp.short_thresh        = f.short_thresh;
    kp.usd_per_leg         = f.usd_per_leg;
    kp.k_sl                = f.basket_k_sl;
    kp.k_tp                = f.basket_k_tp;
    kp.max_hold_ns         = f.basket_max_hold_ns;
    kp.trigger_cooldown_ns = f.trigger_cooldown_ns;
    if (!f.usd_per_leg_csv.empty()) {
        auto v = split_csv(f.usd_per_leg_csv);
        for (std::size_t i = 0; i < v.size() && i < kp.usd_per_leg_per_market.size(); ++i)
            kp.usd_per_leg_per_market[i] = std::atof(v[i].c_str());
    }
    kp.startup_grace_ns = f.startup_grace_ns;

    strategies::MeanRevertBasket::Params mp;
    mp.usd_per_leg = f.usd_per_leg;
    mp.startup_grace_ns = f.startup_grace_ns;

    strategies::FundingCarry::Params cp;
    cp.usd_per_leg = f.usd_per_leg;
    cp.startup_grace_ns = f.startup_grace_ns;

    auto port = strategies::make_portfolio(
        f.starting_cash > 0 ? f.starting_cash : 100000.0,
        strategies::EqualWeights<3>{},
        strategies::KyleBasket{kp},
        strategies::MeanRevertBasket{mp},
        strategies::FundingCarry{cp}
    );
    auto poms = make_poms(vn, std::move(port), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxSpreadTicks{f.max_spread_ticks},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

template <class Venue>
int run_live_pair(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::PairDispersionFade::Params sp;
    sp.k_sig             = static_cast<std::size_t>(f.pair_k_sig);
    sp.k_btc             = static_cast<std::size_t>(f.pair_k_btc);
    sp.z_window          = static_cast<std::size_t>(f.pair_z_window);
    sp.corr_window       = static_cast<std::size_t>(f.pair_corr_window);
    sp.z_thresh          = f.pair_z_thresh;
    sp.btc_z_thresh      = f.pair_btc_z_thresh;
    sp.corr_max          = f.pair_corr_max;
    sp.exit_z_thresh     = f.pair_exit_z_thresh;
    sp.entry_z_max       = f.pair_entry_z_max;
    sp.stop_z_thresh     = f.pair_stop_z_thresh;
    sp.regime_window     = static_cast<std::size_t>(f.pair_regime_window);
    sp.regime_min_bps    = f.pair_regime_min_bps;
    sp.regime_stale_ns   = f.pair_regime_stale_ns;
    sp.hold_scale_window = static_cast<std::size_t>(f.pair_hold_scale_window);
    sp.hold_scale_lo_bps = f.pair_hold_scale_lo_bps;
    sp.hold_scale_hi_bps = f.pair_hold_scale_hi_bps;
    sp.hold_scale_min    = f.pair_hold_scale_min;
    sp.hold_scale_max    = f.pair_hold_scale_max;
    sp.lock_trigger_bps  = f.pair_lock_trigger_bps;
    sp.lock_stop_bps     = f.pair_lock_stop_bps;
    sp.lock_cooldown_ns  = f.pair_lock_cooldown_ns;
    sp.flip_window       = static_cast<std::size_t>(f.pair_flip_window);
    sp.flip_min_bps      = f.pair_flip_min_bps;
    sp.lean_window_bars  = static_cast<std::size_t>(f.pair_lean_window_bars);
    sp.lean_min_align    = static_cast<int>(f.pair_lean_min_align);
    sp.lean_mode_size    = static_cast<int>(f.pair_lean_mode_size);
    sp.lean_force_bull_a = f.pair_lean_force_bull_a;
    sp.lean_force_bull_b = f.pair_lean_force_bull_b;
    sp.usd_per_leg       = f.usd_per_leg;
    sp.beta_hedge        = f.pair_beta_hedge;
    sp.vol_scaling_enabled       = f.pair_vol_scaling_enabled;
    sp.vol_scaling_floor         = f.pair_vol_scaling_floor;
    sp.vol_scaling_cap           = f.pair_vol_scaling_cap;
    sp.vol_scaling_ref_override  = f.pair_vol_scaling_ref_override;
    sp.vol_scaling_warmup_min    = static_cast<std::size_t>(f.pair_vol_scaling_warmup_min);
    sp.max_hold_ns       = f.pair_max_hold_ns;
    sp.max_loss_usd      = f.pair_max_loss_usd;
    sp.max_gain_usd      = f.pair_max_gain_usd;
    sp.entry_spread_min_bps = f.pair_entry_spread_min_bps;
    sp.entry_spread_max_bps = f.pair_entry_spread_max_bps;
    sp.skip_saturday     = f.pair_skip_saturday;
    sp.hod_peak_start_utc= static_cast<int>(f.pair_hod_peak_start);
    sp.hod_peak_end_utc  = static_cast<int>(f.pair_hod_peak_end);
    sp.hod_offpeak_weight= f.pair_hod_offpeak_weight;
    sp.startup_grace_ns  = f.startup_grace_ns;
    sp.trigger_cooldown_ns = f.trigger_cooldown_ns;
    sp.trade_log_csv     = f.pair_trade_log_csv;
    sp.pair_label        = f.pair_label;
    strategies::PairDispersionFade strat(std::move(sp));

    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxSpreadTicks{f.max_spread_ticks},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

template <class Venue>
int run_live_safety(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::Safety::Params sp;
    const std::size_t n_mkt = split_csv(f.markets).size();
    static_cast<strategies::VolumeGenerator::Params&>(sp) = [&]() {
        strategies::VolumeGenerator::Params v;
        v.n_markets          = n_mkt ? n_mkt : 1;
        v.fv_halflife_ns     = f.vg_fv_halflife_ns;
        v.trend_halflife_ns  = f.vg_trend_halflife_ns;
        v.theta_fade         = f.vg_theta_fade;
        v.theta_trend        = f.vg_theta_trend;
        v.band_delta_ticks   = f.vg_band_delta_ticks;
        v.grid_spacing_ticks = f.vg_grid_spacing_ticks;
        v.grid_levels        = static_cast<std::size_t>(f.vg_grid_levels);
        v.base_qty_lots      = f.vg_base_qty_lots;
        v.participation_cap  = f.vg_participation_cap;
        v.flow_halflife_ns   = f.vg_flow_halflife_ns;
        v.sigma_warn_bps     = f.vg_sigma_warn_bps;
        v.sigma_max_bps      = f.vg_sigma_max_bps;
        v.dd_warn_frac       = f.vg_dd_warn_frac;
        v.dd_max_frac        = f.vg_dd_max_frac;
        v.max_inventory_lots = f.vg_max_inventory_lots;
        v.requote_period_ns  = f.vg_requote_period_ns;
        v.startup_grace_ns   = f.startup_grace_ns;
        v.min_trades_per_mkt = static_cast<std::size_t>(f.vg_min_trades_per_mkt);
        v.session_filter     = f.vg_session_filter;
        v.session_start_sec  = static_cast<int>(f.vg_session_start_hr * 3600);
        v.session_end_sec    = static_cast<int>(f.vg_session_end_hr * 3600);
        v.weekdays_only      = f.vg_weekdays_only;
        v.quote_hour_mask    = static_cast<std::uint32_t>(f.vg_quote_hour_mask);
        v.skip_dow_mask      = static_cast<std::uint8_t>(f.vg_skip_dow_mask);
        v.winddown_hour_mask = static_cast<std::uint32_t>(f.vg_winddown_hour_mask);
        v.hard_inventory_lots = f.vg_hard_inventory_lots;
        v.flatten_chunk_lots = f.vg_flatten_chunk_lots;
        fill_per_market(v.band_delta_ticks_per_market,    f.vg_band_per_market,         [](const char* s){ return std::atoll(s); });
        fill_per_market(v.grid_spacing_ticks_per_market,  f.vg_grid_spacing_per_market, [](const char* s){ return std::atoll(s); });
        fill_per_market(v.base_qty_lots_per_market,       f.vg_base_qty_per_market,     [](const char* s){ return std::atof(s); });
        fill_per_market(v.min_notional_usd_per_market,    f.vg_min_notional_per_market, [](const char* s){ return std::atof(s); });
        v.winddown_size_gain_mult = f.vg_winddown_size_gain_mult;
        v.winddown_participation_mult = f.vg_winddown_participation_mult;
        v.fill_cooldown_ns   = f.vg_fill_cooldown_ns;
        v.inv_skew           = f.vg_inv_skew;
        v.dir_pref           = f.vg_dir_pref;
        v.inv_size_gain      = f.vg_inv_size_gain;
        v.trend_pull_bps     = f.vg_trend_pull_bps;
        v.trend_one_sided_bps = f.vg_trend_one_sided_bps;
        v.hold_quotes        = f.vg_hold_quotes;
        v.requote_band_ticks = f.vg_requote_band_ticks;
        v.hard_exit_max_walks = f.vg_hard_exit_max_walks;
        v.ofi_blend          = f.vg_ofi_blend;
        v.ofi_pull           = f.vg_ofi_pull;
        v.pnl_size_enabled          = f.vg_pnl_size_enabled;
        v.pnl_size_gain             = f.vg_pnl_size_gain;
        v.pnl_size_fast_halflife_ns = f.vg_pnl_size_fast_hl_ns;
        v.pnl_size_slow_halflife_ns = f.vg_pnl_size_slow_hl_ns;
        v.pnl_size_ref_usd          = f.vg_pnl_size_ref_usd;
        v.pnl_size_mult_min         = f.vg_pnl_size_mult_min;
        v.pnl_size_mult_max         = f.vg_pnl_size_mult_max;
        v.band_regime_enabled       = f.vg_band_regime_enabled;
        v.band_hour_schedule_off    = f.vg_band_hour_schedule_off;
        v.band_vol_ref              = f.vg_band_vol_ref;
        v.band_vol_clamp_lo         = f.vg_band_vol_clamp_lo;
        v.band_vol_clamp_hi         = f.vg_band_vol_clamp_hi;
        v.band_regime_mult_min      = f.vg_band_regime_mult_min;
        v.band_regime_mult_max      = f.vg_band_regime_mult_max;
        v.disp_gate_enabled         = f.vg_disp_gate_enabled;
        v.disp_anchor_halflife_ns   = f.vg_disp_anchor_halflife_ns;
        v.disp_typ_halflife_ns      = f.vg_disp_typ_halflife_ns;
        v.disp_ratio_thresh         = f.vg_disp_ratio_thresh;
        v.disp_gain                 = f.vg_disp_gain;
        v.disp_mult_max             = f.vg_disp_mult_max;
        v.disp_recover_per_sec      = f.vg_disp_recover_per_sec;
        v.disp_persist_ns           = f.vg_disp_persist_ns;
        v.requote_vol_enabled       = f.vg_requote_vol_enabled;
        v.requote_period_min_ns     = f.vg_requote_period_min_ns;
        v.requote_period_max_ns     = f.vg_requote_period_max_ns;
        v.requote_vol_ref           = f.vg_requote_vol_ref;
        v.tp_taker_enabled          = f.vg_tp_taker_enabled;
        v.tp_take_profit_bps        = f.vg_tp_take_profit_bps;
        v.tp_min_inv_lots           = f.vg_tp_min_inv_lots;
        v.tp_chunk_lots             = f.vg_tp_chunk_lots;
        v.tp_cooldown_ns            = f.vg_tp_cooldown_ns;
        return v;
    }();
    sp.daily_mtm_stop_usd      = f.safety_daily_mtm_stop_usd;
    sp.velocity_trigger_bps    = f.safety_velocity_trigger_bps;
    sp.velocity_window_ns      = f.safety_velocity_window_ns;
    sp.hard_inv_cap_usd        = f.safety_hard_inv_cap_usd;
    sp.cooldown_after_stop_ns  = f.safety_cooldown_after_stop_ns;
    strategies::Safety strat(sp);
    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        risk::MaxDailyLoss{f.max_daily_loss, f.kill_file},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

template <class Venue>
int run_live_momentum_solo(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    using namespace gb;
    strategies::MomentumSolo::Params sp;
    sp.long_thresh    = f.ms_long_thresh;
    sp.short_thresh   = f.ms_short_thresh;
    sp.usd_per_position = f.ms_usd_per_position;
    sp.k_sl           = f.ms_k_sl;
    sp.k_tp           = f.ms_k_tp;
    sp.sl_bps_floor   = f.ms_sl_bps_floor;
    sp.tp_bps_floor   = f.ms_tp_bps_floor;
    sp.max_hold_ns    = f.ms_max_hold_ns;
    sp.trigger_cooldown_ns = f.ms_trigger_cooldown_ns;
    sp.startup_grace_ns = f.startup_grace_ns;
    strategies::MomentumSolo strat(sp);
    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{f.kill_file},
        risk::MaxPosition{Lots{f.max_position}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(f.max_orders_session)},
        risk::MaxOrderRate{static_cast<std::size_t>(f.max_order_rate)},
        build_inv_band(f)
    );
    apply_market_specs(poms, f);
    poms.run();
    write_summary(poms, f);
    return 0;
}

template <class Venue>
int run_live(Venue& vn, const Flags& f, gb::AuditLog& audit) {
    if (f.strategy == "vwap_sale")             return run_live_vwap(vn, f, audit);
    if (f.strategy == "volume_generator")      return run_live_volgen(vn, f, audit);
    if (f.strategy == "volume_generator_rise") return run_live_volgen_rise(vn, f, audit);
    if (f.strategy == "momentum_solo")         return run_live_momentum_solo(vn, f, audit);
    if (f.strategy == "safety")                return run_live_safety(vn, f, audit);
    if (f.strategy == "portfolio")             return run_live_portfolio(vn, f, audit);
    if (f.strategy == "pair_dispersion_fade")  return run_live_pair(vn, f, audit);
    return run_live_kyle(vn, f, audit);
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
           << "\"usd_per_leg\":" << f.usd_per_leg << ","
           << "\"vwap_target_usd\":" << f.vwap_target_usd << ","
           << "\"k_sl\":" << f.basket_k_sl << ","
           << "\"k_tp\":" << f.basket_k_tp << ","
           << "\"max_position\":" << f.max_position
           << "}";
        write_manifest(f.manifest, js.str());
    }

    venue::SimVenue::Config cfg;
    cfg.source_dir = f.source;
    // Number of markets: take from --markets if given, otherwise 6 (basket).
    auto sym_csv    = split_csv(f.markets);
    auto tick_csv   = split_csv(f.ticks);
    auto lot_csv    = split_csv(f.lots);
    auto maker_csv  = split_csv(f.maker_bps_csv);
    auto taker_csv  = split_csv(f.taker_bps_csv);
    const std::size_t n_mkt = sym_csv.empty()
        ? strategies::KyleBasket::kNumMarkets
        : sym_csv.size();
    for (std::uint32_t i = 0; i < n_mkt; ++i) {
        cfg.markets.push_back(MarketId{i});
        cfg.symbols.push_back(
            i < sym_csv.size() ? sym_csv[i] : ("symbol_" + std::to_string(i)));
        venue::MarketSpec s{};
        s.id        = MarketId{i};
        s.tick_size = i < tick_csv.size() ? std::atof(tick_csv[i].c_str()) : 1.0;
        s.lot_size  = i < lot_csv.size()  ? std::atof(lot_csv [i].c_str()) : 1.0;
        // Per-market fee override (--maker-bps / --taker-bps CSV). Default is
        // 2.0 / 4.5 bps which matches Binance perp non-VIP. For deep strategy
        // analysis you usually want to sweep across VIP tiers — config-driven
        // per-market lets you do this without rebuilding.
        if (i < maker_csv.size()) s.maker_bps = std::atof(maker_csv[i].c_str());
        if (i < taker_csv.size()) s.taker_bps = std::atof(taker_csv[i].c_str());
        cfg.market_specs.push_back(s);
    }
    cfg.seed = f.seed;
    // Backtest default: zero latency. The 5ms lognormal default is realistic
    // for live-style replay but the per-event sampling is a ~7× perf tax that
    // doesn't change strategy outcomes for the vast majority of backtests.
    // Use `--latency-default-sim` to opt back into the lognormal model.
    if (!f.latency_default_sim) cfg.latency = LatencyModel::zero();
    // Per-component overrides (constant ns). Any non-negative value replaces
    // the default model's distribution with a constant. Used to model
    // realistic CEX routing delays (≈ 1–2s).
    if (f.latency_md_ns     >= 0) cfg.latency.md     = LatencyDist::constant(f.latency_md_ns);
    if (f.latency_place_ns  >= 0) cfg.latency.place  = LatencyDist::constant(f.latency_place_ns);
    if (f.latency_cancel_ns >= 0) cfg.latency.cancel = LatencyDist::constant(f.latency_cancel_ns);
    if (f.latency_fill_ns   >= 0) cfg.latency.fill   = LatencyDist::constant(f.latency_fill_ns);
    venue::SimVenue sv(std::move(cfg));

    return run_live(sv, f, audit);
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

std::atomic<bool> g_native_stop{false};
void native_on_signal(int) noexcept { g_native_stop.store(true); }

int run_hyperliquid_native(const Flags& f) {
    using namespace gb;

    auto syms       = split_csv(f.markets);
    auto ticks      = split_csv(f.ticks);
    auto lots       = split_csv(f.lots);
    auto assets     = split_csv(f.native_asset_idxs);
    auto sz_decs    = split_csv(f.native_sz_decimals);
    auto px_decs    = split_csv(f.native_px_decimals);
    if (syms.empty()
        || syms.size() != ticks.size() || syms.size() != lots.size()
        || syms.size() != assets.size()
        || syms.size() != sz_decs.size() || syms.size() != px_decs.size()) {
        std::fprintf(stderr,
            "--venue hyperliquid_native requires --markets, --ticks, --lots, "
            "--native-asset-idxs, --native-sz-decimals, --native-px-decimals "
            "to be non-empty and equal-length comma-separated lists\n");
        return 1;
    }

    const char* priv = std::getenv(f.native_priv_env.c_str());
    const char* addr = std::getenv(f.native_addr_env.c_str());
    if (!priv || !*priv || !addr || !*addr) {
        std::fprintf(stderr,
            "%s and %s must be set in env for --venue hyperliquid_native\n",
            f.native_priv_env.c_str(), f.native_addr_env.c_str());
        return 1;
    }

    AuditLog audit;
    audit.open(f.audit_log);

    venue::hlnative::HyperliquidNativeVenue::Config cfg;
    cfg.priv_hex     = priv;
    cfg.addr_hex     = addr;
    cfg.is_mainnet   = !f.native_testnet;
    cfg.no_trade     = f.native_no_trade;
    cfg.post_only    = f.native_post_only;
    cfg.heartbeat_ns = f.heartbeat_ms * 1'000'000LL;
    cfg.account_poll_ns        = f.native_account_poll_ms * 1'000'000LL;
    cfg.account_drift_warn_usd = f.native_account_drift_warn_usd;
    cfg.submit_min_interval_ns = f.native_submit_min_interval_ms * 1'000'000LL;
    // HL builder code (#A9): lowercase the address (the action hash is
    // case-sensitive; HL's SDK lowercases it before signing).
    {
        std::string b = f.native_builder_address;
        std::transform(b.begin(), b.end(), b.begin(),
                       [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
        cfg.builder_address        = b;
        cfg.builder_fee_tenths_bps = static_cast<int>(f.native_builder_fee_bps10);
        if (!b.empty())
            GB_LOG_INFO("venue", "HL builder code enabled: %s fee=%lld (tenths-bp)",
                        b.c_str(), static_cast<long long>(f.native_builder_fee_bps10));
    }
    if (!f.record_to.empty()) cfg.record_to = f.record_to;
    for (std::size_t i = 0; i < syms.size(); ++i) {
        venue::hlnative::HyperliquidNativeVenue::MarketSpec m;
        m.id          = MarketId{static_cast<std::uint32_t>(i)};
        m.symbol      = syms[i];
        m.asset_idx   = std::atoi(assets[i].c_str());
        m.sz_decimals = std::atoi(sz_decs[i].c_str());
        m.px_decimals = std::atoi(px_decs[i].c_str());
        m.tick_size   = std::atof(ticks[i].c_str());
        m.lot_size    = std::atof(lots[i].c_str());
        cfg.markets.push_back(std::move(m));
    }

    try {
        venue::hlnative::HyperliquidNativeVenue vn(std::move(cfg));
        // Graceful shutdown: SIGINT/SIGTERM only sets an atomic (async-signal-
        // safe); a watcher thread calls shutdown() so the dispatch loop drains,
        // the Recorder patches its header, and write_summary() runs. Without
        // this, a kill leaves recordings unreadable (record_count=0) and no
        // summary — `gb md-collect` has this; `gb run` previously did not.
        g_native_stop.store(false);
        std::signal(SIGINT,  native_on_signal);
        std::signal(SIGTERM, native_on_signal);
        std::thread watcher([&vn] {
            using namespace std::chrono_literals;
            while (!g_native_stop.load()) std::this_thread::sleep_for(200ms);
            vn.shutdown();
        });
        // Boot-seed POMS from the live account so a restart ADOPTS the real
        // exchange position instead of coming up flat (the recurring orphan).
        // Only when no explicit --starting-positions was given on the CLI.
        Flags f2 = f;
        if (f2.starting_positions.empty()) {
            const std::string seeded = vn.seed_positions_csv();
            if (!seeded.empty()) {
                f2.starting_positions = seeded;
                GB_LOG_INFO("venue",
                    "POMS boot-seed from live account: %s", seeded.c_str());
            } else {
                GB_LOG_INFO("venue",
                    "POMS boot-seed: account flat or poll failed - starting at 0");
            }
        }
        const int rc = run_live(vn, f2, audit);
        g_native_stop.store(true);
        if (watcher.joinable()) watcher.join();
        return rc;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "hyperliquid_native failed to start: %s\n", e.what());
        return 1;
    }
}

int run_risex_native(const Flags& f) {
    using namespace gb;

    auto syms       = split_csv(f.markets);
    auto ticks      = split_csv(f.ticks);
    auto lots       = split_csv(f.lots);
    auto mids       = split_csv(f.risex_market_ids);
    if (syms.empty()
        || syms.size() != ticks.size() || syms.size() != lots.size()
        || syms.size() != mids.size()) {
        std::fprintf(stderr,
            "--venue risex_native requires --markets, --ticks, --lots, "
            "--risex-market-ids to be non-empty and equal-length CSV.\n");
        return 1;
    }

    const char* acc  = std::getenv(f.risex_account_env.c_str());
    const char* priv = std::getenv(f.risex_priv_env.c_str());
    const char* addr = std::getenv(f.risex_addr_env.c_str());
    if (!acc || !*acc || !priv || !*priv || !addr || !*addr) {
        std::fprintf(stderr,
            "%s, %s, %s must be set for --venue risex_native\n",
            f.risex_account_env.c_str(), f.risex_priv_env.c_str(),
            f.risex_addr_env.c_str());
        return 1;
    }

    AuditLog audit;
    audit.open(f.audit_log);

    venue::risex::RisexNativeVenue::Config cfg;
    cfg.account_hex     = acc;
    cfg.signer_priv_hex = priv;
    cfg.signer_addr_hex = addr;
    cfg.no_trade        = f.native_no_trade;
    cfg.post_only       = f.native_post_only;
    cfg.heartbeat_ns    = f.heartbeat_ms * 1'000'000LL;
    if (!f.record_to.empty()) cfg.record_to = f.record_to;
    for (std::size_t i = 0; i < syms.size(); ++i) {
        venue::risex::RisexNativeVenue::MarketSpec m;
        m.id         = MarketId{static_cast<std::uint32_t>(i)};
        m.symbol     = syms[i];
        m.market_id  = std::strtoull(mids[i].c_str(), nullptr, 10);
        m.step_price = std::atof(ticks[i].c_str());
        m.step_size  = std::atof(lots[i].c_str());
        cfg.markets.push_back(std::move(m));
    }

    try {
        venue::risex::RisexNativeVenue vn(std::move(cfg));
        g_native_stop.store(false);
        std::signal(SIGINT,  native_on_signal);
        std::signal(SIGTERM, native_on_signal);
        std::thread watcher([&vn] {
            using namespace std::chrono_literals;
            while (!g_native_stop.load()) std::this_thread::sleep_for(200ms);
            vn.shutdown();
        });
        const int rc = run_live(vn, f, audit);
        g_native_stop.store(true);
        if (watcher.joinable()) watcher.join();
        return rc;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "risex_native failed to start: %s\n", e.what());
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
    if (sub == "md-collect") return md_collect_main(argc, argv);
    if (sub != "run") { usage(); return 1; }

    Flags f;
    if (!parse_flags(argc, argv, 2, f)) return 1;

    // Logging: --log overrides GB_LOG env. Empty → whatever env was.
    if (!f.log_spec.empty()) gb::log::Logger::instance().configure(f.log_spec);

    if (f.strategy != "kyle_basket"           &&
        f.strategy != "vwap_sale"             &&
        f.strategy != "volume_generator"      &&
        f.strategy != "volume_generator_rise" &&
        f.strategy != "momentum_solo"         &&
        f.strategy != "safety"                &&
        f.strategy != "portfolio"             &&
        f.strategy != "pair_dispersion_fade") {
        std::fprintf(stderr, "unknown strategy: %s\n", f.strategy.c_str());
        return 2;
    }
    if (f.venue == "hyperliquid")        return run_hyperliquid(f);
    if (f.venue == "hyperliquid_native") return run_hyperliquid_native(f);
    if (f.venue == "risex_native")       return run_risex_native(f);
    if (f.venue == "binance")            return run_binance(f);
    if (f.venue != "sim" && f.venue != "mock") {
        std::fprintf(stderr, "unknown venue: %s\n", f.venue.c_str());
        return 2;
    }
    return run_sim(f);
}
