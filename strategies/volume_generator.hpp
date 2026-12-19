// greenbank2/strategies/volume_generator.hpp — grid passive market-maker
// ("volume generator"). Posts a symmetric ladder of resting limit orders around
// a trade-tape-derived fair value, skews it with fade/trend signals + inventory,
// caps quoted size to a fraction of market flow (participation), and gates on
// realized-vol and drawdown ladders. Multi-market: one instance quotes up to
// kMaxMarkets independently (sweep runs per-asset or pooled).
//
// TRADES-ONLY by design. Fair value, trend and realized-vol are computed from
// the public trade tape; the strategy never requires an L2 book (xyz builder-dex
// data is trade-level). If a (synthetic) book is present it is used only to seed
// fair value before the first trade. Resting limits fill via the Matcher's
// pessimistic queue model when a public print reaches the level — there is no
// fill-at-touch.
//
// Lifecycle contract (see venue/matcher.hpp):
//   place_limit -> Ack(Resting, oid)   ;   public print -> Fill(maker)
//   cancel(oid) -> Ack(Cancel)         ;   full fill frees the slot (no Done ack)
// We track our orders in fixed per-market slots keyed by client_id, learn the
// oid from the Resting ack, and cancel-by-oid. Orders placed but not yet acked
// are cancelled the moment their ack arrives (no leaked quotes).
//
// Inventory: POMS owns the authoritative position (view.inventory). We never
// trust local intent state for sizing — bid/ask size scale with inventory and a
// hard max_inventory cap stops adding to a side; dd_max flattens via a reduce-
// only market order (strategies/util/inventory.hpp).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"
#include "util/live_overrides.hpp"

namespace gb::strategies {

class VolumeGenerator {
public:
    static constexpr std::size_t kMaxMarkets   = 16;
    static constexpr std::size_t kMaxLevels    = 8;   // per side
    // Slots must hold both old (being-cancelled) and new ladders during a
    // requote, plus pending acks: 2 sides * levels * 2 generations + pad.
    static constexpr std::size_t kSlotsPerMkt  = 2 * kMaxLevels * 2 + 4;
    static constexpr std::uint32_t kCidBase    = 100'000;  // our cids start here

    struct Params {
        // Which markets this instance quotes. n_markets is set by the runner;
        // every market 0..n_markets-1 is quoted with the SAME params (pooled).
        std::size_t  n_markets = 1;

        // ---- fair value + signals (trade tape) ----
        // NOTE: fv must track the price closely or resting quotes go stale and
        // get adversely filled. A 60s EWMA lagged badly (~12bp/vol bleed); 1s
        // tracks the micro-price. Tunable, but keep it short.
        std::int64_t fv_halflife_ns    = 1'000'000'000;           // 1s EWMA (fair value)
        std::int64_t trend_halflife_ns = 600LL * 1'000'000'000;   // slow EWMA (trend ref)
        double       theta_fade        = 0.0;   // ticks of center shift per tick of trend, AGAINST the move
        double       theta_trend       = 0.0;   // ticks of center shift per tick of trend, WITH the move

        // ---- quoting ladder ----
        std::int64_t band_delta_ticks   = 1;    // innermost quote distance from center (fallback if no per-market)
        std::int64_t grid_spacing_ticks = 1;    // spacing between ladder levels (fallback)
        std::size_t  grid_levels        = 3;    // levels per side
        double       base_qty_lots      = 1.0;  // base size per level
        // Per-market overrides — index i applies to market i in the CLI markets list.
        // 0 = use the scalar above. Markets differ in
        // tick sizes and volatility. Specify bands per market to avoid
        // post-only rejections on tight spreads.
        std::array<std::int64_t, kMaxMarkets> band_delta_ticks_per_market{};
        std::array<std::int64_t, kMaxMarkets> grid_spacing_ticks_per_market{};
        std::array<double,       kMaxMarkets> base_qty_lots_per_market{};
        // Per-market minimum notional in USD — HL builder dex enforces $10 min.
        // If a computed quote's notional (qty × lot × price) falls below this
        // (e.g. via inv_size_gain shrink on a high-px low-lot market like NVDA),
        // the qty is bumped up to meet the floor instead of submitting an order
        // that will be rejected. 0 = no floor (default).
        std::array<double,       kMaxMarkets> min_notional_usd_per_market{};

        // ---- participation ----
        double       participation_cap  = 0.10; // max quoted lots/side per requote as frac of flow
        std::int64_t flow_halflife_ns   = 60LL * 1'000'000'000;  // EWMA window for market flow

        // ---- realized-vol gate (daily bps; 0 = disabled) ----
        double       sigma_warn_bps     = 0.0;  // widen + halve size above this
        double       sigma_max_bps      = 0.0;  // stop quoting above this

        // ---- drawdown gate (fraction of peak mtm; 0 = disabled) ----
        double       dd_warn_frac       = 0.0;  // halve size above this
        double       dd_max_frac        = 0.0;  // flatten + halt above this

        // ---- inventory ----
        std::int64_t max_inventory_lots = 1'000; // per market, abs (SOFT cap — gates new quotes only)
        // HARD cap: when |inv| exceeds this, cancel all + emit a market order
        // to flatten. 0 = disabled. Should be set ~1.3-1.5x the soft cap so it
        // only fires after the soft cap has already been blown through.
        std::int64_t hard_inventory_lots = 0;
        // Chunk size for hard-cap flatten. When > 0 and inventory exceeds this,
        // each quote cycle emits at most max_chunk_lots of the unwind instead
        // of the full position. Reduces marginal margin requirement per submit
        // and avoids margin rejections on large positions.
        // 0 = no chunking (emit full flatten in one order).
        std::int64_t flatten_chunk_lots = 0;

        // ---- walking-limit hard exit (#A7) ----
        // When the HARD cap trips, market-flatten on an illiquid kurtotic book
        // is the worst possible execution: we pay max slippage exactly when
        // the book is thinnest (the hard cap fires precisely on adverse-
        // selection clusters that ate through the SOFT cap). Replace the
        // panic-market with N cycles of aggressive post-only limits at TOUCH
        // on the reduce side (best-ask if long, best-bid if short). Each
        // requote cycle cancels the prior limit and re-places at the new
        // touch — if the book moves toward us we fill at the original or
        // better price; if it moves away we follow. After
        // hard_exit_max_walks unsuccessful cycles, fall back to market.
        // 0 = disabled (original emit_flatten behaviour). Recommended: 5-10
        // walks for a 10s requote cadence = 50-100 s of passive attempts
        // before giving up to market.
        std::int64_t hard_exit_max_walks = 0;

        // Live-reload throttle. Strategy stat()s live_overrides_path at most
        // once per this interval (1 s default; 0 disables stat throttling).
        // Path itself is set via set_live_overrides_path() on the strategy.
        std::int64_t live_overrides_poll_ns = 1'000'000'000LL;

        // ---- cadence / warmup ----
        std::int64_t requote_period_ns  = 1'000'000'000;          // 1 Hz
        std::int64_t startup_grace_ns   = 30LL * 60 * 1'000'000'000;
        std::size_t  min_trades_per_mkt = 50;

        // ---- session filter (#1): only quote inside an active UTC window /
        // weekdays. xyz markets are equity/RWA perps; off-hours tape is thin
        // and toxic. Outside the window we cancel all and stand down. ----
        bool         session_filter   = false;
        int          session_start_sec = 10 * 3600;   // 10:00 UTC
        int          session_end_sec   = 18 * 3600;   // 18:00 UTC
        bool         weekdays_only     = false;
        // Time-of-week filters (#1b): quote_hour_mask bit h set = trade UTC hour
        // h (0 = all hours). skip_dow_mask bit d set = skip that day, Mon=0..Sun=6.
        std::uint32_t quote_hour_mask  = 0;
        std::uint8_t  skip_dow_mask    = 0;

        // ---- session wind-down (#1c): during the final hour(s) of the session,
        // bias hard toward inventory flattening WITHOUT crossing the book.
        // winddown_hour_mask bit h set = treat UTC hour h as wind-down. The two
        // multipliers scale inv_size_gain (bigger reduce-side quote) and
        // participation_cap (smaller new-exposure budget) during those hours.
        // 0 = off. Use to bound overnight gap risk near the session boundary. ----
        std::uint32_t winddown_hour_mask         = 0;
        double        winddown_size_gain_mult    = 2.0;
        double        winddown_participation_mult = 0.5;

        // ---- anti-pickoff cooldown (#5): after a fill on a side, pause
        // re-posting THAT side for this long (0 = off). ----
        std::int64_t fill_cooldown_ns = 0;

        // ---- inventory skew (#6): drive inventory to neutral. inv_skew =
        // bands of center lean per unit (inv/cap); inv_size_gain = extra size
        // multiple on the reducing side per unit (inv/cap). Both 0 = symmetric. ----
        double       inv_skew      = 0.0;
        double       inv_size_gain = 0.0;

        // ---- directional preference (#A14): shift the inventory NEUTRAL point
        // from flat (0) to dir_pref * max_inventory. +0.02 = "prefer to hold ~2%
        // of max long"; -0.20 = "prefer ~20% of max short". The existing inv-skew
        // center-lean + reducing-side sizing then drive inventory toward THAT
        // target instead of zero — so bids/asks are skewed to accumulate the
        // preferred side. Default 0.0 = neutral = exact no-op. Hard caps unchanged.
        double       dir_pref      = 0.0;   // [-1,1], fraction of max_inventory

        // ---- momentum pull (#7): when |fv - fv_slow| (short-term momentum,
        // bps) exceeds this, PULL quotes entirely (don't provide liquidity into
        // a directional sweep — the toxic regime). 0 = off. Uses trend_halflife
        // as the slow reference, so set that to ~15-60s when enabling. ----
        double       trend_pull_bps = 0.0;

        // ---- one-sided momentum quoting (#8): when momentum exceeds this,
        // suppress only the TOXIC side (the side aggressors are hitting): in an
        // up-move drop the ask (don't sell into the rise), in a down-move drop
        // the bid (don't buy the falling knife). Keeps volume on the favorable
        // side. 0 = off. Uses the same fv_slow reference as the pull. ----
        double       trend_one_sided_bps = 0.0;

        // ---- hold quotes (#A1): keep FIFO queue priority. Instead of cancel-
        // all-replace every requote (which resets us to the BACK of the queue
        // and means we only ever fill on toxic sweeps), keep resting levels
        // whose price is unchanged and only diff (cancel stale, place missing).
        bool         hold_quotes = false;

        // ---- quote economy (#A5, hold_quotes only): skip the cancel/replace
        // cycle entirely when the new ladder center is within this many ticks
        // of the last actually-placed center. Saves HL request-quota burn
        // (1 req per USDC traded) and preserves FIFO queue priority across
        // small FV drifts. 0 = disabled (re-evaluate every tick, current
        // behaviour). Recommended ~band_delta_ticks/2: large enough to absorb
        // microstructure noise, small enough that real moves still trigger
        // re-quoting.
        std::int64_t requote_band_ticks = 0;

        // ---- order-flow imbalance / microprice (#A4, real book only):
        // ofi_blend in [0,1] blends the quote center toward the microprice
        // (size-weighted mid: P_bid*Q_ask + P_ask*Q_bid)/(Q_bid+Q_ask), which
        // LEADS the next tick. ofi_pull in (0,1]: when top-of-book imbalance
        // exceeds it, drop the toxic side (heavy bids -> drop ask, etc.).
        double       ofi_blend = 0.0;
        double       ofi_pull  = 0.0;

        // ---- Loss-day fade (Jane St "increase fade on losing days"). Off by
        // default. When enabled, the strategy chooses a fade tier 0..3 each
        // heartbeat from the running daily PnL (vs ev0 baseline) and applies
        // the tier's multipliers to its size/skew/band/cooldown. Tier 0 is
        // baseline (no change); tier 3 is the strongest defensive posture.
        // Both `fade_enabled` and `fade_override_tier` are hot-reloadable
        // via the LiveOverrides file so the operator can engage fade mid-
        // flight without a restart.
        bool         fade_enabled = false;
        // Daily PnL trigger (USD). Tier N engages when daily PnL <= -threshold[N].
        // Thresholds are in USD. Size them for the configured risk budget.
        std::array<double, 3> fade_tier_thresholds_usd = { -30.0, -75.0, -150.0 };
        // Multipliers applied AT quote time. Tier 0 is implicit no-op (mul=1).
        // Tier indices: 0 → tier1 mults, 1 → tier2, 2 → tier3.
        std::array<double, 3> fade_tier_size_mult       = { 0.75, 0.50, 0.25 };  // base_qty
        std::array<double, 3> fade_tier_skew_mult       = { 1.50, 2.50, 4.00 };  // inv_skew, inv_size_gain
        std::array<std::int64_t, 3> fade_tier_band_add  = { 5,    15,   30   };  // ticks added to band_delta
        std::array<double, 3> fade_tier_cooldown_mult   = { 1.50, 2.50, 5.00 };  // fill_cooldown_ns
        // Tier 3 (strongest) can pause all new quoting. Existing quotes stay
        // resting (queue position preserved) but no new ones are added.
        bool         fade_tier3_hold_quotes = true;

        // Manual override of the fade tier. -1 = use auto (compute from PnL).
        // 0..3 = force that tier regardless of PnL (3 = max). Hot-reloadable
        // so the operator can engage/disengage fade from the overrides file
        // even when fade_enabled itself is true (auto mode).
        int          fade_override_tier = -1;

        // ---- per-market rolling-PnL adaptive sizing (#A8). Each market's base
        // size rides its OWN realized-PnL momentum: when a market's MTM PnL is
        // accelerating up, size it up; when fading, size it down. Lets a capital
        // budget flow toward whichever markets are actually earning (BRENT) and
        // starve the ones that aren't (SILVER/NVDA) — without a manual retune.
        //
        // Mechanism: the strategy tracks per-market MTM PnL internally
        // (cash_raw + inv*fv, minus fees), keeps a fast & slow EWMA of it, and
        // forms momentum = fast - slow (USD). The size multiplier is
        //   clamp(1 + gain * tanh(momentum / ref_usd), mult_min, mult_max)
        // applied at quote time alongside fade_size_mult (they compose).
        //
        // ⚠ This is PRO-CYCLICAL (sizes up winners) — it amplifies drawdown at
        // regime turns. Keep `gain` modest and `mult_max` capped; the loss-day
        // `fade` above is the defensive counter-half. Default OFF (gain 0 /
        // disabled) → byte-identical to pre-feature behaviour (A/B safe).
        bool         pnl_size_enabled = false;
        double       pnl_size_gain    = 0.0;     // 0 = no effect
        std::int64_t pnl_size_fast_halflife_ns = 7200000000000LL;   // 2h
        std::int64_t pnl_size_slow_halflife_ns = 43200000000000LL;  // 12h
        double       pnl_size_ref_usd  = 50.0;   // momentum scale for tanh
        double       pnl_size_mult_min = 0.25;
        double       pnl_size_mult_max = 3.0;

        // ---- time-of-week + realized-vol band regime (#A10). When enabled, the
        // per-market band (and grid spacing) is multiplied by a HARDCODED
        // UTC-hour schedule (kBandHourMultUtc) — proactive: wide around the NY
        // equity open, tight overnight, so we are never LATE to a known vol
        // window — TIMES a gentle realized-vol factor that reacts to surprises:
        // widen on unexpected off-hours vol, and calm back down when a
        // scheduled-wide window turns out quiet. A mix of clock + live vol.
        //   eff_mult = clamp(schedule[hour] * vol_mult, mult_min, mult_max)
        //   vol_mult = clamp(sigma_bps_daily / band_vol_ref, vol_clamp_lo, hi)
        // band_vol_ref <= 0 (or no vol data yet) → schedule only. Default OFF →
        // band unchanged (A/B safe; 86d reproduction unaffected).
        bool         band_regime_enabled  = false;
        double       band_vol_ref         = 200.0;   // "normal" daily-bps vol
        double       band_vol_clamp_lo     = 0.6;     // vol factor floor
        double       band_vol_clamp_hi     = 1.6;     // vol factor ceiling
        double       band_regime_mult_min  = 0.4;     // overall band floor mult
        double       band_regime_mult_max  = 2.5;     // overall band ceil mult
        // Disable the hourly multiplier to let measured volatility alone
        // determine the band. This avoids widening quotes on quiet days.
        bool         band_hour_schedule_off = false;

        // ---- adaptive DISPLACEMENT back-off gate (#A13). Keyed on how far fv
        // has DISPLACED from a slow anchor relative to the asset's TYPICAL
        // wander, NOT on realized vol (sigma can FALL during a smooth, fast
        // crash, so a vol gate misses it). Fast-on / slow-off ratchet: when a
        // big displacement appears the back-off multiplier jumps up instantly
        // (widening band + spacing so we stop getting filled INTO the move /
        // trend-faded), then decays back to 1.0 SLOWLY so we don't re-engage
        // mid-trend. Default OFF → no-op (A/B safe).
        bool         disp_gate_enabled       = false;
        double       disp_anchor_halflife_ns = 1.8e12;  // slow anchor EWMA halflife
        double       disp_typ_halflife_ns    = 1.8e12;  // typical-displacement EWMA halflife
        double       disp_ratio_thresh       = 3.0;     // displacement/typical ratio to start backing off
        double       disp_gain               = 1.0;     // back-off per unit ratio above threshold
        double       disp_mult_max           = 4.0;     // ceiling on the back-off multiplier
        double       disp_recover_per_sec    = 0.0015;  // slow-off recovery rate toward 1.0 per second
        // Persistence filter (the v3 fix): the back-off ARMS only after the
        // displacement has stayed above disp_ratio_thresh CONTINUOUSLY for this
        // long. A transient rangey swing pops over threshold then reverts before
        // persist elapses → never arms (no back-off, keeps fading the chop). A
        // SUSTAINED move (a real trend / the crash) stays over → arms → backs
        // off. 0 = no persistence (engage instantly, original #A13 behaviour).
        double       disp_persist_ns         = 0.0;

        // ---- vol-adaptive requote cadence (#A11). "Low-capacity mode": stay in
        // the market always, but in LOW realized vol update/re-quote LESS often
        // (long period → cheap, keeps FIFO queue, barely touches request quota);
        // when vol picks up in a SUSTAINED way (sigma is an EWMA, so not a single
        // spike) shorten the period to track the moving market.
        //   eff_period = clamp(requote_period_ns × (requote_vol_ref / sigma_bps),
        //                      requote_period_min_ns, requote_period_max_ns)
        // Disabled (default) or during warmup (sigma=0) → static requote_period_ns.
        // Keep _max_ns < liveness watchdog STALL (120s) so the per-cycle heartbeat
        // still fires often enough.
        bool         requote_vol_enabled   = false;
        std::int64_t requote_period_min_ns = 1'000'000'000;    // 1s floor (high vol)
        std::int64_t requote_period_max_ns = 30'000'000'000;   // 30s ceil (dead mkt)
        double       requote_vol_ref       = 200.0;            // vol where period=base

        // Optional take-profit exit. Cross the spread with a reduce-only
        // order once the favorable move exceeds tp_take_profit_bps.
        // The default keeps the strategy passive.
        bool         tp_taker_enabled    = false;
        double       tp_take_profit_bps  = 15.0;    // favorable move (fv vs entry) to fire
        std::int64_t tp_min_inv_lots     = 1;       // only TP if |inv| >= this
        std::int64_t tp_chunk_lots       = 0;       // 0 = flatten full; else per-take chunk
        std::int64_t tp_cooldown_ns      = 1'000'000'000;  // min spacing between takes/mkt
    };

    // Hardcoded UTC-hour band multiplier (EDT season; NY = UTC-4). Front-runs
    // the NY equity open: UTC 12-14 = NY 08-10 ramps to the 2.0× peak, tapering
    // to a 0.6× overnight floor. This is the "force hardcoded" schedule — edit
    // these 24 values to retune. NOTE: shift one hour LATER in NY-terms for EST
    // (Nov-Mar) — i.e. these buckets are EDT; in winter the same NY clock-time
    // lands one UTC hour later, so move each weight +1 index.
    static constexpr std::array<double, 24> kBandHourMultUtc = {
    //   0    1    2    3    4    5    6    7    8    9   10   11   (UTC)
    // NY20  21   22   23    0    1    2    3    4    5    6    7   (NY EDT)
        0.6, 0.6, 0.6, 0.6, 0.6, 0.6, 0.6, 0.7, 0.8, 0.9, 0.9, 0.9,
    //  12   13   14   15   16   17   18   19   20   21   22   23   (UTC)
    // NY 8   9   10   11   12   13   14   15   16   17   18   19   (NY EDT)
        1.5, 2.0, 2.0, 2.0, 1.5, 1.3, 1.3, 1.2, 0.9, 0.8, 0.7, 0.6 };

    static constexpr std::string_view name() noexcept { return "volume_generator"; }

    VolumeGenerator() = default;
    explicit VolumeGenerator(Params p) : p_(p) {
        if (p_.n_markets > kMaxMarkets) p_.n_markets = kMaxMarkets;
        if (p_.grid_levels > kMaxLevels) p_.grid_levels = kMaxLevels;
        if (p_.grid_levels < 1) p_.grid_levels = 1;
    }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        for (std::size_t i = 0; i < p_.n_markets && i < w.min_trades_per_market.size(); ++i)
            w.min_trades_per_market[i] = p_.min_trades_per_mkt;
        return w;
    }

    const Params& params() const noexcept { return p_; }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        std::visit([&](const auto& x) noexcept {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, Trade>) {
                on_trade(x, view);
                maybe_requote(x.recv_ts, x.mkt, out, view);
            } else if constexpr (std::is_same_v<T, BookSnapshot>) {
                seed_from_book(x.mkt, view);
            } else if constexpr (std::is_same_v<T, Tick>) {
                try_apply_live_overrides(x.ts.v);
                track_dd(view);
                update_fade_tier(view);
                for (std::size_t m = 0; m < p_.n_markets; ++m)
                    maybe_requote(x.ts, MarketId{static_cast<std::uint32_t>(m)}, out, view);
            } else if constexpr (std::is_same_v<T, Ack>) {
                on_ack(x, out);
            } else if constexpr (std::is_same_v<T, Fill>) {
                on_fill(x);
            } else {
                (void)x;
            }
        }, ev);
    }

private:
    enum class SlotState : std::uint8_t { Empty, Pending, Resting, CancelReq };
    struct Slot {
        std::uint32_t cid   = 0;
        OrderId       oid{};
        Side          side  = Side::Bid;
        Ticks         price{};
        Lots          remaining{};
        SlotState     state = SlotState::Empty;
        bool          want_cancel = false;   // cancel as soon as the ack lands
    };
    struct MktState {
        std::size_t  trades      = 0;        // for internal warmup mirror
        bool         have_fv     = false;
        double       fv          = 0.0;      // fair value, ticks
        double       fv_slow     = 0.0;      // slow EWMA, ticks
        std::int64_t last_fv_ts  = 0;
        // realized-vol (EWMA of 1-min log returns of fv)
        std::int64_t cur_minute  = 0;
        double       cur_close   = 0.0;
        bool         have_minute = false;
        double       ewma_var    = 0.0;      // variance of 1-min log returns
        bool         have_var    = false;
        // ---- adaptive displacement back-off gate (#A13) ----
        double       anchor_fv     = 0.0;    // slow EWMA anchor of fv (ticks)
        double       typ_disp      = 0.0;    // EWMA of |fv - anchor_fv| (typical wander)
        double       disp_backoff  = 1.0;    // current band/spacing back-off multiplier
        std::int64_t last_disp_ts  = 0;      // last displacement-update event ts
        bool         disp_init      = false; // anchor/typ seeded yet
        std::int64_t disp_above_since = 0;   // ts displacement first crossed thresh (0 = not over) — persistence timer
        // market flow (time-decayed lots), for participation cap
        double       flow_lots   = 0.0;
        std::int64_t last_flow_ts= 0;
        // requote cadence + last quoted center
        std::int64_t last_requote_ts = 0;
        std::int64_t last_fill_bid_ts= 0;    // anti-pickoff cooldown (#5)
        std::int64_t last_fill_ask_ts= 0;
        std::int64_t quoted_center   = 0;    // ticks; 0 = nothing quoted
        // Center at the last cycle that ACTUALLY placed/cancelled. Distinct
        // from quoted_center, which updates every cycle (incl. those gated
        // by requote_band_ticks). Used by the quote-economy gate.
        std::int64_t last_placed_center = 0; // ticks; 0 = never placed
        // Walking-limit hard exit (#A7) — number of unsuccessful passive
        // attempts at touch since hard-cap engaged. Resets when |inv| drops
        // below the soft cap (we successfully unwound) or when we fall back
        // to market.
        std::int64_t hard_exit_walks_done = 0;
        // ---- per-market rolling-PnL adaptive sizing (#A8) ----
        // cash_raw accumulates signed price*qty in integer (ticks*lots): we PAY
        // on a buy (bid fill) and RECEIVE on a sell (ask fill). Converted to USD
        // (× tick × lot) lazily in maybe_requote where the view gives tick/lot.
        std::int64_t cash_raw   = 0;     // Σ (+sell/-buy) price.v * qty.v
        double       fees_usd   = 0.0;   // Σ fee_usd (always a cost)
        double       pnl_fast   = 0.0;   // fast EWMA of MTM PnL (USD)
        double       pnl_slow   = 0.0;   // slow EWMA of MTM PnL (USD)
        bool         have_pnl   = false;
        std::int64_t last_pnl_ts = 0;
        double       pnl_size_mult = 1.0;  // cached multiplier applied at quote
        // ---- take-profit taker (#A12): average-cost basis of the OPEN position.
        // pos_lots signed (lots), pos_vwap in ticks. Updated in on_fill.
        double       pos_lots   = 0.0;
        double       pos_vwap   = 0.0;     // ticks
        std::int64_t last_tp_ts = 0;
        std::array<Slot, kSlotsPerMkt> slots{};
    };

    // ---- signal updates -----------------------------------------------------
    template <class View>
    void seed_from_book(MarketId mkt, const View& view) noexcept {
        if (mkt.v >= p_.n_markets) return;
        auto& s = mk_[mkt.v];
        if (s.have_fv) return;
        if (auto mid = view.book(mkt).mid_ticks()) {
            s.fv = s.fv_slow = static_cast<double>(mid->v);
            s.cur_close = s.fv;
            s.have_fv = true;
        }
    }

    template <class View>
    void on_trade(const Trade& t, const View&) noexcept {
        if (t.mkt.v >= p_.n_markets) return;
        auto& s = mk_[t.mkt.v];
        ++s.trades;
        const double px = static_cast<double>(t.price.v);
        const std::int64_t now = t.recv_ts.v;
        if (!s.have_fv) {
            s.fv = s.fv_slow = s.cur_close = px;
            s.last_fv_ts = s.last_flow_ts = now;
            s.have_fv = true;
        } else {
            const double dt = static_cast<double>(now - s.last_fv_ts);
            if (dt > 0) {
                const double wf = std::exp(-kLn2 * dt / static_cast<double>(p_.fv_halflife_ns));
                const double ws = std::exp(-kLn2 * dt / static_cast<double>(p_.trend_halflife_ns));
                s.fv      = wf * s.fv      + (1.0 - wf) * px;
                s.fv_slow = ws * s.fv_slow + (1.0 - ws) * px;
                s.last_fv_ts = now;
            }
        }
        update_vol(s, now);
        update_disp(s, now);
        update_flow(s, now, static_cast<double>(t.qty.v));
    }

    // Adaptive DISPLACEMENT back-off (#A13). Tracks how far fv has drifted from
    // a slow anchor vs the asset's typical wander; ratchets a back-off mult up
    // fast on a big displacement and decays it down slowly. No-op state-update
    // when the gate is disabled (cheap; keeps state warm but never applied).
    void update_disp(MktState& s, std::int64_t now) noexcept {
        if (!s.disp_init) {
            s.anchor_fv = s.fv;
            s.typ_disp  = 0.0;
            s.disp_init = true;
            s.last_disp_ts = now;
            return;
        }
        const std::int64_t dt = std::max<std::int64_t>(0, now - s.last_disp_ts);
        s.last_disp_ts = now;
        const double aA = 1.0 - std::exp(-static_cast<double>(dt) * kLn2 / p_.disp_anchor_halflife_ns);
        s.anchor_fv += aA * (s.fv - s.anchor_fv);
        const double d = std::fabs(s.fv - s.anchor_fv);
        // Ratio of current displacement to the asset's TYPICAL wander, computed
        // against the prior typ_disp. FREEZE typ_disp while we're in an anomaly
        // so a SUSTAINED move stays anomalous — otherwise the baseline grows to
        // meet the move, the ratio decays, and the gate disengages mid-trend
        // (the 2026-06-16 self-normalisation failure). Warmup: until typ_disp
        // has settled to a real baseline, treat as not-over so it can warm.
        const bool   warmed = s.typ_disp > s.fv * 2e-6;          // ~0.2 bp settled
        const double ratio  = warmed ? d / std::max(s.typ_disp, 1e-9) : 0.0;
        const bool   over   = warmed && (ratio > p_.disp_ratio_thresh);
        if (!over) {
            const double aT = 1.0 - std::exp(-static_cast<double>(dt) * kLn2 / p_.disp_typ_halflife_ns);
            s.typ_disp += aT * (d - s.typ_disp);                  // baseline updates only OUTSIDE an anomaly
        }
        // Persistence gate: ARM (back off) only once the displacement has stayed
        // above threshold continuously for disp_persist_ns — transient swings
        // never arm, sustained moves do.
        if (over) { if (s.disp_above_since == 0) s.disp_above_since = now; }
        else      { s.disp_above_since = 0; }
        const bool armed = over && s.disp_above_since != 0
                         && (now - s.disp_above_since) >= static_cast<std::int64_t>(p_.disp_persist_ns);
        const double target = armed
            ? std::clamp(1.0 + p_.disp_gain * std::max(0.0, ratio - p_.disp_ratio_thresh),
                         1.0, p_.disp_mult_max)
            : 1.0;
        if (target > s.disp_backoff) {
            s.disp_backoff = target;                       // fast-on (only when armed)
        } else {
            const double dtsec = static_cast<double>(dt) / 1e9;
            s.disp_backoff += (1.0 - s.disp_backoff)
                            * std::min(1.0, p_.disp_recover_per_sec * dtsec);  // slow-off
        }
    }

    void update_vol(MktState& s, std::int64_t now) noexcept {
        const std::int64_t minute = now / kMinNs;
        if (!s.have_minute) { s.cur_minute = minute; s.cur_close = s.fv; s.have_minute = true; return; }
        if (minute == s.cur_minute) { s.cur_close = s.fv; return; }
        for (std::int64_t m = s.cur_minute + 1; m <= minute; ++m) {
            const double nc = (m == minute) ? s.fv : s.cur_close;
            const double r  = (s.cur_close > 0.0) ? std::log(nc / s.cur_close) : 0.0;
            if (!s.have_var) { s.ewma_var = r * r; s.have_var = true; }
            else             { s.ewma_var = (1.0 - kVolAlpha) * s.ewma_var + kVolAlpha * r * r; }
            s.cur_close = nc;
        }
        s.cur_minute = minute;
    }

    void update_flow(MktState& s, std::int64_t now, double qty) noexcept {
        const double dt = static_cast<double>(now - s.last_flow_ts);
        if (dt > 0) {
            const double w = std::exp(-kLn2 * dt / static_cast<double>(p_.flow_halflife_ns));
            s.flow_lots *= w;
        }
        s.flow_lots += qty;
        s.last_flow_ts = now;
    }

    static double sigma_bps_daily(const MktState& s) noexcept {
        if (!s.have_var || s.ewma_var <= 0.0) return 0.0;
        return std::sqrt(s.ewma_var) * std::sqrt(static_cast<double>(kWindowMin)) * 1e4;
    }

    // Time-of-week + realized-vol band multiplier (#A10). Hardcoded UTC-hour
    // schedule (proactive) blended with a gentle live-vol factor (reactive).
    // Returns 1.0 (no-op) when disabled. See Params doc for the formula.
    double band_regime_mult(std::int64_t now_ns, const MktState& s) const noexcept {
        if (!p_.band_regime_enabled) return 1.0;
        const int hour = static_cast<int>(((now_ns / 3'600'000'000'000LL) % 24 + 24) % 24);
        double m = p_.band_hour_schedule_off
                 ? 1.0
                 : kBandHourMultUtc[static_cast<std::size_t>(hour)];
        // Live-vol factor: only when we have vol data AND a positive reference,
        // else the schedule stands alone (avoids tightening to the floor during
        // warmup when sigma is still 0).
        const double rv = sigma_bps_daily(s);
        if (p_.band_vol_ref > 0.0 && rv > 0.0) {
            m *= std::clamp(rv / p_.band_vol_ref, p_.band_vol_clamp_lo, p_.band_vol_clamp_hi);
        }
        return std::clamp(m, p_.band_regime_mult_min, p_.band_regime_mult_max);
    }

    // Vol-adaptive requote cadence (#A11). Low realized vol → long period
    // (update rarely, low-capacity idle); sustained vol → short period. Returns
    // the static requote_period_ns when disabled or during warmup (sigma=0).
    std::int64_t eff_requote_period_ns(const MktState& s) const noexcept {
        if (!p_.requote_vol_enabled) return p_.requote_period_ns;
        const double rv = sigma_bps_daily(s);
        if (rv <= 0.0 || p_.requote_vol_ref <= 0.0) return p_.requote_period_ns;
        const double eff = static_cast<double>(p_.requote_period_ns)
                         * (p_.requote_vol_ref / rv);
        return static_cast<std::int64_t>(std::clamp(eff,
            static_cast<double>(p_.requote_period_min_ns),
            static_cast<double>(p_.requote_period_max_ns)));
    }

    // ---- drawdown tracking (portfolio-global) -------------------------------
    template <class View>
    void track_dd(const View& view) noexcept {
        const double m = view.mtm();
        if (!dd_inited_) { peak_mtm_ = m; dd_inited_ = true; }
        if (m > peak_mtm_) peak_mtm_ = m;
    }
    double dd_frac() const noexcept {
        if (!dd_inited_ || peak_mtm_ <= 0.0) return 0.0;
        return (peak_mtm_ - last_mtm_) / peak_mtm_;
    }

    // ---- session filter (#1) ----
    bool in_session(std::int64_t now_ns) const noexcept {
        if (!p_.session_filter && p_.quote_hour_mask == 0 &&
            p_.skip_dow_mask == 0 && !p_.weekdays_only) return true;
        const std::int64_t day = now_ns / 86'400'000'000'000LL;
        const int dow = static_cast<int>(((day % 7) + 3 + 7) % 7);  // Mon=0..Sun=6 (epoch day0=Thu)
        const int hour = static_cast<int>((now_ns / 3'600'000'000'000LL) % 24);
        if (p_.skip_dow_mask && ((p_.skip_dow_mask >> dow) & 1)) return false;
        if (p_.weekdays_only && dow >= 5) return false;             // Sat=5, Sun=6
        if (p_.quote_hour_mask && !((p_.quote_hour_mask >> hour) & 1)) return false;
        if (p_.session_filter) {
            const std::int64_t sod = (now_ns / 1'000'000'000LL) % 86'400;
            return sod >= p_.session_start_sec && sod < p_.session_end_sec;
        }
        return true;
    }
    bool cooled(std::int64_t last_fill_ts, std::int64_t now_ns) const noexcept {
        if (p_.fill_cooldown_ns <= 0) return true;
        // Fade tier lengthens cooldown — be slower to re-enter after a fill
        // when we're on a losing day.
        const double mult = fade_cooldown_mult();
        const std::int64_t cool = static_cast<std::int64_t>(
            static_cast<double>(p_.fill_cooldown_ns) * mult);
        return (now_ns - last_fill_ts) >= cool;
    }
    // True iff current UTC hour is flagged for wind-down behavior.
    bool in_winddown(std::int64_t now_ns) const noexcept {
        if (p_.winddown_hour_mask == 0) return false;
        const int hour = static_cast<int>((now_ns / 3'600'000'000'000LL) % 24);
        return ((p_.winddown_hour_mask >> hour) & 1) != 0;
    }

    // ---- slot helpers -------------------------------------------------------
    static Slot* find_by_cid(MktState& s, std::uint32_t cid) noexcept {
        for (auto& sl : s.slots) if (sl.state != SlotState::Empty && sl.cid == cid) return &sl;
        return nullptr;
    }
    static Slot* find_by_oid(MktState& s, OrderId oid) noexcept {
        if (oid.v == 0) return nullptr;
        for (auto& sl : s.slots)
            if (sl.state != SlotState::Empty && sl.oid.v == oid.v) return &sl;
        return nullptr;
    }
    static Slot* find_empty(MktState& s) noexcept {
        for (auto& sl : s.slots) if (sl.state == SlotState::Empty) return &sl;
        return nullptr;
    }
    std::size_t live_orders(const MktState& s) const noexcept {
        std::size_t n = 0;
        for (const auto& sl : s.slots) if (sl.state != SlotState::Empty) ++n;
        return n;
    }

    // ---- ack / fill ---------------------------------------------------------
    template <ActionEmitter E>
    void on_ack(const Ack& a, E& out) noexcept {
        if (a.mkt.v >= p_.n_markets) return;
        auto& s = mk_[a.mkt.v];
        // Place/resting/reject acks carry our client_id; cancel acks come back
        // with client_id=0 (sim_venue passes 0 to Matcher::cancel) but DO carry
        // the resting oid — so fall back to oid matching.
        Slot* sl = (a.client_id >= kCidBase) ? find_by_cid(s, a.client_id) : nullptr;
        if (!sl) sl = find_by_oid(s, a.oid);
        if (!sl) return;
        switch (a.state) {
            case AckState::Resting:
                sl->oid = a.oid;
                if (sl->want_cancel) { emit_cancel(out, a.ts, a.mkt, *sl); }
                else                 { sl->state = SlotState::Resting; }
                break;
            case AckState::Cancel:
            case AckState::Done:
            case AckState::Reject:
                *sl = Slot{};                          // free slot
                break;
            default: break;
        }
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v >= p_.n_markets) return;
        auto& s = mk_[f.mkt.v];
        // anti-pickoff cooldown (#5): stamp the filled side
        if (f.side == Side::Bid) s.last_fill_bid_ts = f.ts.v;
        else                     s.last_fill_ask_ts = f.ts.v;
        // Match by client_id (sim) OR fall back to oid: native HL fills carry no
        // cloid -> client_id=0, so without the oid fallback the slot is never
        // freed on fill, hold-quotes never replenishes it, and quoting freezes
        // as the ladder empties. (Mirrors on_ack's cancel-ack oid fallback.)
        // Per-market cash/fee accounting for rolling-PnL sizing (#A8). Done
        // BEFORE the slot lookup so it counts every fill (incl. native HL fills
        // we couldn't map to a slot). Integer ticks*lots; USD conversion is lazy.
        // Buy (bid): we pay -> cash_raw decreases. Sell (ask): we receive -> up.
        s.cash_raw += (f.side == Side::Ask ? +1 : -1)
                    * static_cast<std::int64_t>(f.price.v) * static_cast<std::int64_t>(f.qty.v);
        s.fees_usd += f.fee_usd;

        // Average-cost position basis (#A12 take-profit). Adding in the same
        // direction → weighted-avg the entry; reducing → keep basis; flip → reset.
        {
            const double fpx = static_cast<double>(f.price.v);
            const double sgn = (f.side == Side::Bid) ? 1.0 : -1.0;
            const double q   = static_cast<double>(f.qty.v);
            const double new_lots = s.pos_lots + sgn * q;
            const bool adding = (s.pos_lots == 0.0) || ((s.pos_lots > 0.0) == (sgn > 0.0));
            if (adding) {
                const double tot = std::abs(s.pos_lots) + q;
                if (tot > 0.0) s.pos_vwap = (s.pos_vwap * std::abs(s.pos_lots) + fpx * q) / tot;
                s.pos_lots = new_lots;
            } else if (std::abs(sgn * q) < std::abs(s.pos_lots)) {
                s.pos_lots = new_lots;                 // partial reduce — basis unchanged
            } else {
                s.pos_lots = new_lots;                 // full close or flip
                s.pos_vwap = (new_lots != 0.0) ? fpx : 0.0;
            }
        }

        Slot* sl = (f.client_id >= kCidBase) ? find_by_cid(s, f.client_id) : nullptr;
        if (!sl) sl = find_by_oid(s, f.oid);
        if (!sl) return;
        sl->remaining.v -= f.qty.v;
        if (sl->remaining.v <= 0) *sl = Slot{};        // fully filled -> free
    }

    template <ActionEmitter E>
    void emit_cancel(E& out, TsNs now, MarketId mkt, Slot& sl) noexcept {
        Cancel c;
        c.ts  = now;                 // must carry real time; ts=0 corrupts day sampling
        c.mkt = mkt;
        c.oid = sl.oid;
        sl.state = SlotState::CancelReq;
        out.emit(Action{c});
    }

    // ---- quoting ------------------------------------------------------------
    template <ActionEmitter E, class View>
    void maybe_requote(TsNs now, MarketId mkt, E& out, const View& view) noexcept {
        if (mkt.v >= p_.n_markets) return;
        auto& s = mk_[mkt.v];
        last_mtm_ = view.mtm();
        if (!s.have_fv) return;
        // Internal warmup mirror: do NOT place while POMS is still suppressing
        // emissions, otherwise our orders are dropped, never ack, and the slot
        // table leaks until exhausted. Mirror the declared WarmupSpec.
        if (ev0_ts_ == 0) ev0_ts_ = now.v;
        if (!warm_) {
            if (now.v - ev0_ts_ < p_.startup_grace_ns) return;
            for (std::size_t m = 0; m < p_.n_markets; ++m)
                if (mk_[m].trades < p_.min_trades_per_mkt) return;
            warm_ = true;
        }
        if (now.v - s.last_requote_ts < eff_requote_period_ns(s)) return;
        s.last_requote_ts = now.v;

        // Liveness heartbeat (#A6): emit one INFO line per requote cycle so
        // an external watchdog can SIGTERM the bot if the strategy stops
        // ticking (e.g. silent WS death producing zero MD events). Cheap —
        // one line per market per requote period (10 s in current config).
        // Emitted BEFORE the gates below so even a halted session shows as
        // alive; an actually-frozen strategy stops emitting this entirely.
        GB_LOG_INFO("strat", "requote mkt=%u inv=%lld center=%lld fv=%.4f bandmult=%.2f sigma=%.0f dispbo=%.2f",
                    static_cast<unsigned>(mkt.v),
                    static_cast<long long>(view.inventory(mkt).v),
                    static_cast<long long>(s.quoted_center),
                    s.fv,
                    band_regime_mult(now.v, s),
                    sigma_bps_daily(s),
                    s.disp_backoff);

        // Take-profit-via-taker (#A12): if the open position is favorably ITM by
        // tp_take_profit_bps (fv vs avg entry), cross to flatten and lock it —
        // the winning MM exits by crossing on favorable moves rather than sitting
        // on a passive exit that reverts. Reduce-only Market via emit_flatten;
        // runs before the session gate so profit is locked even off-hours.
        if (p_.tp_taker_enabled && s.pos_lots != 0.0 && s.pos_vwap > 0.0 && s.have_fv) {
            const std::int64_t inv = view.inventory(mkt).v;
            if (inv != 0 && std::llabs(inv) >= p_.tp_min_inv_lots
                && now.v - s.last_tp_ts >= p_.tp_cooldown_ns) {
                const double sgn = (s.pos_lots > 0.0) ? 1.0 : -1.0;
                const double fav_bps = (s.fv - s.pos_vwap) / s.pos_vwap * 1e4 * sgn;
                if (fav_bps >= p_.tp_take_profit_bps) {
                    util::emit_flatten(mkt, now, view, out, next_cid(), 100.0, p_.tp_chunk_lots);
                    s.last_tp_ts = now.v;
                }
            }
        }

        // Session filter (#1): outside the active window, cancel + stand down.
        if (!in_session(now.v)) { cancel_all(out, now, mkt, s); s.quoted_center = 0; return; }

        // ---- risk gates ----
        const double sigma = sigma_bps_daily(s);
        const bool halt_sigma = (p_.sigma_max_bps > 0.0 && sigma >= p_.sigma_max_bps);
        const bool warn_sigma = (p_.sigma_warn_bps > 0.0 && sigma >= p_.sigma_warn_bps);
        const double dd = dd_frac();
        const bool halt_dd = (p_.dd_max_frac > 0.0 && dd >= p_.dd_max_frac);
        const bool warn_dd = (p_.dd_warn_frac > 0.0 && dd >= p_.dd_warn_frac);

        // HARD inventory cap (#3): when SOFT cap is blown by enough, force
        // flatten. Two strategies:
        //   - Default (hard_exit_max_walks=0): one-shot market via
        //     emit_flatten. Worst case execution on a kurtotic book.
        //   - Walking-limit (#A7, hard_exit_max_walks>0): post-only limit
        //     at touch on the reduce side, retried every requote cycle.
        //     Fall back to market only after N unsuccessful walks.
        const Lots inv_now = view.inventory(mkt);
        if (p_.hard_inventory_lots > 0 &&
            std::abs(inv_now.v) >= p_.hard_inventory_lots) {
            cancel_all(out, now, mkt, s);
            if (p_.hard_exit_max_walks > 0
                && s.hard_exit_walks_done < p_.hard_exit_max_walks)
            {
                const auto& bk = view.book(mkt);
                const Side reduce_side = (inv_now.v > 0) ? Side::Ask : Side::Bid;
                const auto touch = (reduce_side == Side::Ask)
                                   ? bk.best_ask() : bk.best_bid();
                if (touch) {
                    const std::int64_t abs_inv = std::abs(inv_now.v);
                    const std::int64_t q = (p_.flatten_chunk_lots > 0)
                        ? std::min(p_.flatten_chunk_lots, abs_inv)
                        : abs_inv;
                    place_exit_limit(out, mkt, now, reduce_side,
                                     Ticks{touch->v}, Lots{q}, s);
                    ++s.hard_exit_walks_done;
                    return;
                }
                // Book is empty on the reduce side — degenerate. Fall through
                // to market so we don't sit unable to unwind on a dead book.
            }
            // Max walks exhausted (or walking disabled) — give up to market.
            const std::uint32_t cid = next_cid();
            util::emit_flatten(mkt, now, view, out, cid,
                                /*slip_cap_bps=*/ 100.0,
                                /*max_chunk_lots=*/ p_.flatten_chunk_lots);
            s.hard_exit_walks_done = 0;
            return;
        }
        // Recovered below the soft cap — re-arm the walking-exit counter so
        // the next hard-cap event gets the full passive treatment.
        if (s.hard_exit_walks_done > 0
            && std::abs(inv_now.v) < p_.max_inventory_lots) {
            s.hard_exit_walks_done = 0;
        }

        if (halt_dd) {                                  // flatten + stay flat
            cancel_all(out, now, mkt, s);
            const std::uint32_t cid = next_cid();
            util::emit_flatten(mkt, now, view, out, cid);
            return;
        }
        if (halt_sigma) { cancel_all(out, now, mkt, s); return; }

        // Momentum pull (#7): stand down during strong directional moves.
        if (p_.trend_pull_bps > 0.0 && s.fv > 0.0) {
            const double mom_bps = std::abs(s.fv - s.fv_slow) / s.fv * 1e4;
            if (mom_bps > p_.trend_pull_bps) { cancel_all(out, now, mkt, s); return; }
        }

        // Churn mode pulls the whole ladder every cycle (loses queue position);
        // hold mode (#A1) keeps unchanged levels and diffs after computing the
        // desired ladder below.
        if (!p_.hold_quotes) cancel_all(out, now, mkt, s);

        // Per-market overrides (fall back to scalar if not set).
        std::int64_t mkt_band = (mkt.v < kMaxMarkets && p_.band_delta_ticks_per_market[mkt.v] > 0)
            ? p_.band_delta_ticks_per_market[mkt.v]
            : p_.band_delta_ticks;
        // Fade tier widens the band additively. Tier 0 → +0.
        mkt_band += fade_band_add();
        std::int64_t mkt_spacing = (mkt.v < kMaxMarkets && p_.grid_spacing_ticks_per_market[mkt.v] > 0)
            ? p_.grid_spacing_ticks_per_market[mkt.v]
            : p_.grid_spacing_ticks;
        // Time-of-week + vol band regime (#A10): scale band AND grid spacing by
        // the same multiplier so the whole ladder widens/tightens together.
        if (p_.band_regime_enabled) {
            const double rm = band_regime_mult(now.v, s);
            mkt_band    = std::max<std::int64_t>(1, std::llround(static_cast<double>(mkt_band)    * rm));
            mkt_spacing = std::max<std::int64_t>(1, std::llround(static_cast<double>(mkt_spacing) * rm));
        }
        // Adaptive displacement back-off (#A13) is applied PER-SIDE in the place
        // loop below (asymmetric exit). The ratcheted back-off (s.disp_backoff,
        // fast-on/slow-off) widens ONLY the side that FADES the move, keeping the
        // with-trend / inventory-reducing side at the touch so a position built
        // up before the gate engaged can still unwind. (A symmetric widen here
        // would push the EXIT away too and TRAP the position — the 2026-06-16
        // crash failure mode.) So mkt_band/mkt_spacing stay un-widened here.
        double mkt_base_qty = (mkt.v < kMaxMarkets && p_.base_qty_lots_per_market[mkt.v] > 0.0)
            ? p_.base_qty_lots_per_market[mkt.v]
            : p_.base_qty_lots;
        // Fade tier scales size down.
        mkt_base_qty *= fade_size_mult();
        // Per-market rolling-PnL adaptive sizing (#A8): refresh this market's MTM
        // PnL EWMAs and scale base size by its PnL momentum. No-op when disabled.
        update_pnl_size(now.v, mkt, s, view);
        mkt_base_qty *= s.pnl_size_mult;
        std::int64_t band = mkt_band + (warn_sigma ? mkt_band : 0);

        // ---- inventory-skew market making (#6): always pull back to neutral.
        // f in [-1,1] = signed inventory vs cap. The center leans AGAINST the
        // position (long -> lower center -> ask closer/bid further) and the
        // reducing side is sized UP while the adding side is sized DOWN, both
        // scaling with |f| -> the bigger the position, the harder we unload.
        const Lots inv = view.inventory(mkt);
        // f = signed inventory vs cap, RE-CENTERED on the directional preference
        // (#A14): subtracting dir_pref moves the neutral point so the skew drives
        // inventory toward dir_pref*max_inventory instead of flat. dir_pref=0 → no-op.
        const double f = (p_.max_inventory_lots > 0)
            ? std::clamp(static_cast<double>(inv.v) /
                         static_cast<double>(p_.max_inventory_lots)
                         - std::clamp(p_.dir_pref, -1.0, 1.0), -1.0, 1.0)
            : 0.0;

        // ---- order-flow imbalance / microprice (#A4) ----
        // Realism: subtract OUR OWN resting size at TOB before computing
        // imbalance. Without this, when our bid sits at the best bid we
        // count ourselves as "bid liquidity" and OFI thinks the market is
        // bid-heavy → cancels our ASK → self-feedback loop.
        double fv_ref = s.fv;
        double imb = 0.0;
        if (p_.ofi_blend > 0.0 || p_.ofi_pull > 0.0) {
            const auto& bk = view.book(mkt);
            const auto bb = bk.best_bid(); const auto ba = bk.best_ask();
            if (bb && ba) {
                double own_bq = 0.0, own_aq = 0.0;
                for (const auto& sl : s.slots) {
                    if (sl.state == SlotState::Empty) continue;
                    if (sl.side == Side::Bid && sl.price.v == bb->v)
                        own_bq += static_cast<double>(sl.remaining.v);
                    if (sl.side == Side::Ask && sl.price.v == ba->v)
                        own_aq += static_cast<double>(sl.remaining.v);
                }
                double bq = std::max(0.0, static_cast<double>(bk.qty_at(Side::Bid, *bb).v) - own_bq);
                double aq = std::max(0.0, static_cast<double>(bk.qty_at(Side::Ask, *ba).v) - own_aq);
                if (bq + aq > 0.0) {
                    const double micro = (static_cast<double>(bb->v) * aq
                                        + static_cast<double>(ba->v) * bq) / (bq + aq);
                    fv_ref = (1.0 - p_.ofi_blend) * s.fv + p_.ofi_blend * micro;
                    imb = (bq - aq) / (bq + aq);
                }
            }
        }

        // ---- center: fair value (+ microprice) + trend skew + inventory skew ----
        const double trend = s.fv - s.fv_slow;          // ticks
        const double trend_skew = (p_.theta_trend - p_.theta_fade) * trend;
        // Fade tier amplifies inventory skew.
        const double inv_skew_ticks = -p_.inv_skew * fade_skew_mult() * f * static_cast<double>(band);
        std::int64_t center = llround(fv_ref + trend_skew + inv_skew_ticks);
        if (center < 1) center = 1;
        s.quoted_center = center;

        // ---- quote economy (#A5): if the ladder centre hasn't moved more
        // than requote_band_ticks since we last actually placed, leave the
        // existing ladder alone. Preserves queue priority and saves HL
        // request-quota burn. Gated on hold_quotes so churn-mode (which
        // cancels everything every tick by design) is unaffected. Only
        // engages once we've placed at least once (last_placed_center != 0).
        if (p_.hold_quotes && p_.requote_band_ticks > 0
            && s.last_placed_center != 0
            && std::llabs(center - s.last_placed_center) <= p_.requote_band_ticks)
        {
            return;
        }
        s.last_placed_center = center;

        // ---- size budget (participation) + inventory size skew ----
        const bool winddown = in_winddown(now.v);
        const double eff_part_cap = winddown
            ? p_.participation_cap * p_.winddown_participation_mult
            : p_.participation_cap;
        const double eff_size_gain = (winddown
            ? p_.inv_size_gain * p_.winddown_size_gain_mult
            : p_.inv_size_gain) * fade_skew_mult();
        double size_scale = 1.0;
        if (warn_sigma) size_scale *= 0.5;
        if (warn_dd)    size_scale *= 0.5;
        const double per_side_budget = (eff_part_cap > 0.0)
            ? eff_part_cap * s.flow_lots
            : 1e18;
        const double base = std::max(1.0, mkt_base_qty * size_scale);

        const double lf = std::max(0.0,  f);   // long fraction
        const double sf = std::max(0.0, -f);   // short fraction
        const double bid_scale = std::clamp(1.0 - lf + eff_size_gain * sf,
                                            0.0, 1.0 + eff_size_gain);
        const double ask_scale = std::clamp(1.0 - sf + eff_size_gain * lf,
                                            0.0, 1.0 + eff_size_gain);
        bool can_bid = inv.v <  p_.max_inventory_lots
                     && cooled(s.last_fill_bid_ts, now.v);   // #5
        bool can_ask = inv.v > -p_.max_inventory_lots
                     && cooled(s.last_fill_ask_ts, now.v);   // #5
        // One-sided momentum quoting (#8): drop the toxic side during a move.
        if (p_.trend_one_sided_bps > 0.0 && s.fv > 0.0) {
            const double mom = (s.fv - s.fv_slow) / s.fv * 1e4;   // bps
            if (mom >  p_.trend_one_sided_bps) can_ask = false;   // up-move: don't sell into it
            if (mom < -p_.trend_one_sided_bps) can_bid = false;   // down-move: don't buy the knife
        }
        // OFI side-pull (#A4): heavy bids => price likely up => ask is toxic.
        if (p_.ofi_pull > 0.0) {
            if (imb >  p_.ofi_pull) can_ask = false;
            if (imb < -p_.ofi_pull) can_bid = false;
        }

        const std::size_t levels = p_.grid_levels;
        const double budget_per_level = (levels > 0) ? per_side_budget / static_cast<double>(levels) : 0.0;

        // Per-market minimum notional floor (HL builder dex enforces $10 min).
        // For markets where the natural base size lands close to the floor (e.g.
        // NVDA at base_qty=50 × lot=0.001 × px≈$223 = $11), inv_size_gain shrink
        // can produce sub-floor sizes which HL silently rejects. Bump qty up to
        // the floor instead. Per-market value (0 = no floor).
        const double mkt_min_notional = (mkt.v < kMaxMarkets) ? p_.min_notional_usd_per_market[mkt.v] : 0.0;
        const double mkt_tick = view.tick_size(mkt);
        const double mkt_lot  = view.lot_size(mkt);
        auto enforce_min_qty = [&](std::int64_t q, std::int64_t px_ticks) -> std::int64_t {
            if (mkt_min_notional <= 0.0 || q <= 0 || mkt_lot <= 0.0) return q;
            const double notional = static_cast<double>(q) * mkt_lot
                                   * static_cast<double>(px_ticks) * mkt_tick;
            if (notional >= mkt_min_notional) return q;
            const double per_lot_usd = mkt_lot * static_cast<double>(px_ticks) * mkt_tick;
            if (per_lot_usd <= 0.0) return q;
            const std::int64_t floor_q = static_cast<std::int64_t>(
                std::ceil(mkt_min_notional / per_lot_usd));
            return std::max(q, floor_q);
        };

        std::array<std::int64_t, 2 * kMaxLevels> des_px{};
        std::array<Side, 2 * kMaxLevels>         des_sd{};
        std::size_t nd = 0;
        // Slot-fair placement (#A12). The OE exposes a single ~500ms submit
        // slot: only the FIRST order placed per cycle reliably rests, the rest
        // hit the pre-emptive-pacing throttle (0xBAF). Unconditionally placing
        // bids before asks can starve the ask side,
        // so equal intent can still produce a long bias. Give the side that
        // reduces inventory the first slot. When flat, start with the bid.
        // Asymmetric displacement back-off (#A13): widen ONLY the FADE side.
        // Down-move (fv < slow anchor) → the BID fades the fall (catches the
        // knife / adds to a long) → widen the bid, keep the ask at the touch so
        // a long can unwind. Up-move → widen the ask, keep the bid. No-op when
        // the gate is off or not engaged (disp_backoff == 1).
        std::int64_t bid_band    = band,        ask_band    = band;
        std::int64_t bid_spacing = mkt_spacing,  ask_spacing = mkt_spacing;
        if (p_.disp_gate_enabled && s.disp_backoff > 1.0) {
            const auto widen = [&](std::int64_t v) {
                return std::max<std::int64_t>(1, std::llround(static_cast<double>(v) * s.disp_backoff));
            };
            if (s.fv < s.anchor_fv) { bid_band = widen(bid_band); bid_spacing = widen(bid_spacing); }
            else                    { ask_band = widen(ask_band); ask_spacing = widen(ask_spacing); }
        }
        auto place_bid = [&](std::size_t i) {
            if (!can_bid) return;
            const std::int64_t off = bid_band + static_cast<std::int64_t>(i) * bid_spacing;
            std::int64_t q = qty_for(base * bid_scale, budget_per_level);
            const std::int64_t px = center - off;
            q = enforce_min_qty(q, px);
            if (q > 0 && px >= 1) {
                des_px[nd] = px; des_sd[nd] = Side::Bid; ++nd;
                if (!(p_.hold_quotes && has_live(s, Side::Bid, px)))
                    place(out, mkt, now, Side::Bid, Ticks{px}, Lots{q}, s);
            }
        };
        auto place_ask = [&](std::size_t i) {
            if (!can_ask) return;
            const std::int64_t off = ask_band + static_cast<std::int64_t>(i) * ask_spacing;
            std::int64_t q = qty_for(base * ask_scale, budget_per_level);
            const std::int64_t px = center + off;
            q = enforce_min_qty(q, px);
            if (q > 0) {
                des_px[nd] = px; des_sd[nd] = Side::Ask; ++nd;
                if (!(p_.hold_quotes && has_live(s, Side::Ask, px)))
                    place(out, mkt, now, Side::Ask, Ticks{px}, Lots{q}, s);
            }
        };
        const bool ask_first = inv.v > 0;   // long → reduce by selling → ask gets the slot
        for (std::size_t i = 0; i < levels; ++i) {
            if (ask_first) { place_ask(i); place_bid(i); }
            else           { place_bid(i); place_ask(i); }
        }
        // Hold mode: cancel any resting/pending level NOT in the desired ladder
        // (stale price). Unchanged levels keep their queue position.
        if (p_.hold_quotes) {
            for (auto& sl : s.slots) {
                if (sl.state != SlotState::Resting && sl.state != SlotState::Pending) continue;
                if (sl.want_cancel) continue;
                bool keep = false;
                for (std::size_t k = 0; k < nd; ++k)
                    if (des_sd[k] == sl.side && des_px[k] == sl.price.v) { keep = true; break; }
                if (keep) continue;
                if (sl.state == SlotState::Resting) emit_cancel(out, now, mkt, sl);
                else                                sl.want_cancel = true;
            }
        }
    }

    bool has_live(const MktState& s, Side side, std::int64_t px) const noexcept {
        for (const auto& sl : s.slots)
            if ((sl.state == SlotState::Resting || sl.state == SlotState::Pending)
                && !sl.want_cancel && sl.side == side && sl.price.v == px) return true;
        return false;
    }

    static std::int64_t qty_for(double want_lots, double budget_lots) noexcept {
        double q = want_lots;
        if (budget_lots > 0.0 && q > budget_lots) q = budget_lots;
        return static_cast<std::int64_t>(std::floor(q));
    }

    template <ActionEmitter E>
    void cancel_all(E& out, TsNs now, MarketId mkt, MktState& s) noexcept {
        for (auto& sl : s.slots) {
            if (sl.state == SlotState::Resting)      emit_cancel(out, now, mkt, sl);
            else if (sl.state == SlotState::Pending) sl.want_cancel = true;
        }
    }

    template <ActionEmitter E>
    void place(E& out, MarketId mkt, TsNs now, Side side, Ticks px, Lots qty, MktState& s) noexcept {
        // Fade tier 3: no new quotes. Existing resting stay (we still cancel
        // stale via cancel_all/diff). When PnL recovers, tier drops and we
        // resume placing.
        if (fade_holds_quotes()) return;
        Slot* sl = find_empty(s);
        if (!sl) return;                                // slot table full; skip
        const std::uint32_t cid = next_cid();
        sl->cid = cid; sl->oid = OrderId{}; sl->side = side;
        sl->price = px; sl->remaining = qty;
        sl->state = SlotState::Pending; sl->want_cancel = false;

        OrderIntent oi;
        oi.ts           = now;
        oi.mkt          = mkt;
        oi.type         = OrderType::Limit;
        oi.side         = side;
        oi.qty          = qty;
        oi.price        = px;
        oi.slip_cap_bps = 0.0;
        oi.reduce_only  = false;
        oi.client_id    = cid;
        out.emit(Action{oi});
    }

    // (#A7) Walking-limit hard exit. Like place() but reduce_only=true and
    // NOT gated by fade_holds_quotes — when we're unwinding past the hard
    // cap, fade-tier-3's "no new quotes" rule must not stop us.
    template <ActionEmitter E>
    void place_exit_limit(E& out, MarketId mkt, TsNs now,
                          Side side, Ticks px, Lots qty, MktState& s) noexcept {
        Slot* sl = find_empty(s);
        if (!sl) return;                                // slot table full; skip
        const std::uint32_t cid = next_cid();
        sl->cid = cid; sl->oid = OrderId{}; sl->side = side;
        sl->price = px; sl->remaining = qty;
        sl->state = SlotState::Pending; sl->want_cancel = false;

        OrderIntent oi;
        oi.ts           = now;
        oi.mkt          = mkt;
        oi.type         = OrderType::Limit;
        oi.side         = side;
        oi.qty          = qty;
        oi.price        = px;
        oi.slip_cap_bps = 0.0;
        oi.reduce_only  = true;
        oi.client_id    = cid;
        out.emit(Action{oi});
    }

    std::uint32_t next_cid() noexcept {
        std::uint32_t c = kCidBase + (next_cid_++);
        if (next_cid_ == 0) next_cid_ = 1;              // wrap guard (stays > base)
        return c;
    }

    static constexpr double       kLn2       = 0.6931471805599453;
    static constexpr std::int64_t kMinNs     = 60LL * 1'000'000'000LL;
    static constexpr std::size_t  kWindowMin = 1440;                    // daily-vol scaling
    static constexpr double       kVolAlpha  = 2.0 / (60.0 + 1.0);      // ~60-min EWMA

    Params                                  p_{};
    std::array<MktState, kMaxMarkets>       mk_{};
    std::uint32_t                           next_cid_  = 1;
    std::int64_t                            ev0_ts_    = 0;
    bool                                    warm_      = false;
    double                                  peak_mtm_  = 0.0;
    double                                  last_mtm_  = 0.0;
    bool                                    dd_inited_ = false;
    util::LiveOverrides                     live_overrides_{};
    std::int64_t                            last_overrides_check_ns_ = 0;
    // Loss-day fade: 0 = no fade (baseline); 1..3 = increasing defense.
    // Recomputed on each Tick from daily PnL when p_.fade_enabled.
    int                                     fade_tier_ = 0;
    double                                  ev0_mtm_   = 0.0;
    bool                                    ev0_mtm_set_ = false;

    // Operator-driven hot reload. Strategy stat()s the file at most once per
    // p_.live_overrides_poll_ns. When the file's `version` field increments,
    // every recognised key is applied. Critical knobs only — see the list
    // in apply_live_overrides() for which Params fields are hot-mutable.
    // Recompute the current fade tier from daily PnL. Called from heartbeat
    // path. Manual override (p_.fade_override_tier >= 0) wins over auto.
    template <class View>
    void update_fade_tier(const View& view) noexcept {
        if (!p_.fade_enabled && p_.fade_override_tier < 0) {
            if (fade_tier_ != 0) {
                GB_LOG_INFO("strat", "fade tier %d → 0 (fade disabled)", fade_tier_);
                fade_tier_ = 0;
            }
            return;
        }
        if (p_.fade_override_tier >= 0) {
            const int t = std::min(3, p_.fade_override_tier);
            if (t != fade_tier_) {
                GB_LOG_INFO("strat", "fade tier %d → %d (manual override)", fade_tier_, t);
                fade_tier_ = t;
            }
            return;
        }
        const double mtm = view.mtm();
        if (!ev0_mtm_set_) { ev0_mtm_ = mtm; ev0_mtm_set_ = true; }
        const double daily_pnl = mtm - ev0_mtm_;
        int new_tier = 0;
        for (int i = 0; i < 3; ++i) {
            if (daily_pnl <= p_.fade_tier_thresholds_usd[i]) new_tier = i + 1;
        }
        if (new_tier != fade_tier_) {
            GB_LOG_INFO("strat", "fade tier %d → %d (daily pnl=%.2f, thresholds=%.0f/%.0f/%.0f)",
                         fade_tier_, new_tier, daily_pnl,
                         p_.fade_tier_thresholds_usd[0],
                         p_.fade_tier_thresholds_usd[1],
                         p_.fade_tier_thresholds_usd[2]);
            fade_tier_ = new_tier;
        }
    }

    // Per-market rolling-PnL adaptive sizing (#A8). Refreshes the market's MTM
    // PnL EWMAs from its accumulated cash + current inventory marked at fv, then
    // sets s.pnl_size_mult from the fast-vs-slow momentum. No-op when disabled,
    // leaving s.pnl_size_mult at its 1.0 default (A/B identical).
    template <class View>
    void update_pnl_size(std::int64_t now, MarketId mkt, MktState& s, const View& view) noexcept {
        if (!p_.pnl_size_enabled || p_.pnl_size_gain == 0.0) return;
        if (!s.have_fv) return;
        const double tick = view.tick_size(mkt);
        const double lot  = view.lot_size(mkt);
        if (tick <= 0.0 || lot <= 0.0) return;
        // MTM PnL (USD) = (realized cash + inventory marked at fv) * tick * lot - fees.
        const std::int64_t inv = view.inventory(mkt).v;     // lots
        const double mtm_usd =
            (static_cast<double>(s.cash_raw) + static_cast<double>(inv) * s.fv) * tick * lot
            - s.fees_usd;
        if (!s.have_pnl) {
            s.pnl_fast = s.pnl_slow = mtm_usd;
            s.have_pnl = true;
            s.last_pnl_ts = now;
            s.pnl_size_mult = 1.0;
            return;
        }
        const double dt = static_cast<double>(now - s.last_pnl_ts);
        if (dt > 0.0) {
            const double wf = std::exp(-kLn2 * dt / static_cast<double>(p_.pnl_size_fast_halflife_ns));
            const double ws = std::exp(-kLn2 * dt / static_cast<double>(p_.pnl_size_slow_halflife_ns));
            s.pnl_fast = wf * s.pnl_fast + (1.0 - wf) * mtm_usd;
            s.pnl_slow = ws * s.pnl_slow + (1.0 - ws) * mtm_usd;
            s.last_pnl_ts = now;
        }
        const double ref = (p_.pnl_size_ref_usd > 0.0) ? p_.pnl_size_ref_usd : 1.0;
        const double momentum = s.pnl_fast - s.pnl_slow;   // USD; >0 = PnL rising
        const double mult = 1.0 + p_.pnl_size_gain * std::tanh(momentum / ref);
        s.pnl_size_mult = std::clamp(mult, p_.pnl_size_mult_min, p_.pnl_size_mult_max);
    }

    // Multiplier accessors. Tier 0 returns the identity; tiers 1..3 read
    // from the configured arrays. Out-of-range safe.
    double fade_size_mult() const noexcept {
        if (fade_tier_ <= 0 || fade_tier_ > 3) return 1.0;
        return p_.fade_tier_size_mult[fade_tier_ - 1];
    }
    double fade_skew_mult() const noexcept {
        if (fade_tier_ <= 0 || fade_tier_ > 3) return 1.0;
        return p_.fade_tier_skew_mult[fade_tier_ - 1];
    }
    std::int64_t fade_band_add() const noexcept {
        if (fade_tier_ <= 0 || fade_tier_ > 3) return 0;
        return p_.fade_tier_band_add[fade_tier_ - 1];
    }
    double fade_cooldown_mult() const noexcept {
        if (fade_tier_ <= 0 || fade_tier_ > 3) return 1.0;
        return p_.fade_tier_cooldown_mult[fade_tier_ - 1];
    }
    bool fade_holds_quotes() const noexcept {
        return fade_tier_ == 3 && p_.fade_tier3_hold_quotes;
    }

    void try_apply_live_overrides(std::int64_t now_ns) noexcept {
        if (!live_overrides_.enabled()) return;
        if (p_.live_overrides_poll_ns > 0 &&
            now_ns - last_overrides_check_ns_ < p_.live_overrides_poll_ns) return;
        last_overrides_check_ns_ = now_ns;
        auto maybe = live_overrides_.try_reload();
        if (!maybe) return;
        const auto& o = *maybe;
        // Curated hot-mutable list. Adding a field here is opt-in; the bias
        // is toward operator-knobs (pause, scale, skew) over deep-state
        // changes (grid_levels, fv_halflife) that would need a re-init.
        util::LiveOverrides::apply_bool(o,   "hold_quotes",        p_.hold_quotes);
        util::LiveOverrides::apply_double(o, "participation_cap",  p_.participation_cap);
        util::LiveOverrides::apply_double(o, "base_qty_lots",      p_.base_qty_lots);
        util::LiveOverrides::apply_int64(o,  "band_delta_ticks",   p_.band_delta_ticks);
        util::LiveOverrides::apply_int64(o,  "grid_spacing_ticks", p_.grid_spacing_ticks);
        util::LiveOverrides::apply_double(o, "inv_skew",           p_.inv_skew);
        util::LiveOverrides::apply_double(o, "inv_size_gain",      p_.inv_size_gain);
        util::LiveOverrides::apply_int64(o,  "max_inventory_lots", p_.max_inventory_lots);
        util::LiveOverrides::apply_int64(o,  "hard_inventory_lots",p_.hard_inventory_lots);
        util::LiveOverrides::apply_int64(o,  "flatten_chunk_lots", p_.flatten_chunk_lots);
        util::LiveOverrides::apply_int64(o,  "fill_cooldown_ns",   p_.fill_cooldown_ns);
        util::LiveOverrides::apply_double(o, "theta_fade",         p_.theta_fade);
        util::LiveOverrides::apply_double(o, "theta_trend",        p_.theta_trend);
        util::LiveOverrides::apply_double(o, "trend_pull_bps",     p_.trend_pull_bps);
        util::LiveOverrides::apply_double(o, "ofi_blend",          p_.ofi_blend);
        util::LiveOverrides::apply_double(o, "ofi_pull",           p_.ofi_pull);
        // Fade knobs — the operator-facing intervention surface.
        util::LiveOverrides::apply_bool(o,   "fade_enabled",       p_.fade_enabled);
        std::int64_t fot = static_cast<std::int64_t>(p_.fade_override_tier);
        if (util::LiveOverrides::apply_int64(o, "fade_override_tier", fot))
            p_.fade_override_tier = static_cast<int>(fot);
        std::int64_t qhm = static_cast<std::int64_t>(p_.quote_hour_mask);
        if (util::LiveOverrides::apply_int64(o, "quote_hour_mask", qhm))
            p_.quote_hour_mask = static_cast<std::uint32_t>(qhm);
        std::int64_t whm = static_cast<std::int64_t>(p_.winddown_hour_mask);
        if (util::LiveOverrides::apply_int64(o, "winddown_hour_mask", whm))
            p_.winddown_hour_mask = static_cast<std::uint32_t>(whm);
    }

public:
    // Operator-facing setup: enables hot reload from a JSON file. Safe to
    // call before run(). The strategy stats() the file on heartbeats and
    // applies any recognised changes whose `version` is newer than last seen.
    void set_live_overrides_path(std::string p) { live_overrides_.set_path(std::move(p)); }
};

} // namespace gb::strategies
