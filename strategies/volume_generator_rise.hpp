// greenbank2/strategies/volume_generator_rise.hpp — RISEx-specific grid maker.
//
// Exact copy of volume_generator.hpp with ONE behavioural change: the EWMA
// fair value updates from BookDiff events (live top-of-book mid) in addition
// to Trades. Necessary on RISEx because the book regularly moves WITHOUT
// trades crossing — quotes get posted / cancelled by other makers, mid
// shifts, but our trade-only EWMA stays stuck where the last print landed
// and our quotes sit dozens of ticks away from real top of book.
//
// Original volume_generator.hpp is preserved verbatim for HL/Tardis configs.
// Pick this version by name "volume_generator_rise" in the launcher.
//
// === ORIGINAL HEADER COMMENT (preserved for reference) ===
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
#include <functional>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class VolumeGeneratorRise {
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
        std::int64_t band_delta_ticks   = 1;    // innermost quote distance from center
        std::int64_t grid_spacing_ticks = 1;    // spacing between ladder levels
        std::size_t  grid_levels        = 3;    // levels per side
        double       base_qty_lots      = 1.0;  // base size per level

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

        // ---- order-flow imbalance / microprice (#A4, real book only):
        // ofi_blend in [0,1] blends the quote center toward the microprice
        // (size-weighted mid: P_bid*Q_ask + P_ask*Q_bid)/(Q_bid+Q_ask), which
        // LEADS the next tick. ofi_pull in (0,1]: when top-of-book imbalance
        // exceeds it, drop the toxic side (heavy bids -> drop ask, etc.).
        double       ofi_blend = 0.0;
        double       ofi_pull  = 0.0;

        // ---- cross-venue defence (HL watch): track EWMA of the HL-vs-RISEx
        // basis (which is normally non-zero — funding / illiquidity premium),
        // then trigger when the INSTANTANEOUS spread deviates from that EWMA
        // by more than `hl_divergence_bps`. Cancel all RISEx quotes for
        // `hl_pull_hold_ns` to avoid being run over by the imminent arb.
        // step_price_usd converts RISEx ticks → USD for bps math.
        bool         hl_pull_enabled         = false;
        double       hl_divergence_bps       = 10.0;
        std::int64_t hl_pull_hold_ns         = 2'000'000'000;   // 2s
        double       step_price_usd          = 0.1;             // BTC: 1 tick = $0.10
        std::int64_t hl_basis_halflife_ns    = 60'000'000'000LL; // 60s EWMA
        std::int64_t hl_basis_warmup_ns      = 30'000'000'000LL; // 30s before any pull fires
    };

    static constexpr std::string_view name() noexcept { return "volume_generator_rise"; }

    VolumeGeneratorRise() = default;
    explicit VolumeGeneratorRise(Params p) : p_(p) {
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
            } else if constexpr (std::is_same_v<T, BookDiff>) {
                // RISE-ONLY: pull fv toward the live top-of-book mid on every
                // BookDiff. Trade-only EWMA misses book moves that happen
                // without crossings, which is common on RISEx.
                update_fv_from_book(x.mkt, x.recv_ts.v, view);
            } else if constexpr (std::is_same_v<T, Tick>) {
                track_dd(view);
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

    // Bind a function that returns HL mid-price in USD cents (×100). Strategy
    // calls this every requote tick; 0 = no data. Set BEFORE running.
    void set_hl_mid_source(std::function<std::int64_t()> fn) {
        hl_mid_cents_ = std::move(fn);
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
        // market flow (time-decayed lots), for participation cap
        double       flow_lots   = 0.0;
        std::int64_t last_flow_ts= 0;
        // requote cadence + last quoted center
        std::int64_t last_requote_ts = 0;
        std::int64_t last_fill_bid_ts= 0;    // anti-pickoff cooldown (#5)
        std::int64_t last_fill_ask_ts= 0;
        std::int64_t quoted_center   = 0;    // ticks; 0 = nothing quoted
        std::int64_t hl_pull_until_ns = 0;   // HL cross-venue defence cooldown
        bool         hl_pull_bad_side_is_ask = false;
        // EWMA of (HL_mid_USD - RISEx_fv_USD). Captures the steady-state basis
        // (illiquidity premium / funding) so we only trigger on REAL dislocations.
        double       hl_basis_ewma_usd = 0.0;
        bool         hl_basis_has      = false;
        std::int64_t hl_basis_first_ts = 0;   // when first observed (warmup gate)
        std::int64_t hl_basis_last_ts  = 0;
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

    // RISE-ONLY: same EWMA shape as on_trade but driven by the live top-of-
    // book mid instead of trade prices. Keeps fv current when the book moves
    // without crossings.
    template <class View>
    void update_fv_from_book(MarketId mkt, std::int64_t now_ns, const View& view) noexcept {
        if (mkt.v >= p_.n_markets) return;
        auto& s = mk_[mkt.v];
        auto mid_opt = view.book(mkt).mid_ticks();
        // DEBUG: log every 500th call so we can see whether handler fires and
        // what mid it observes. Remove after we know.
        static thread_local int dbg_count = 0;
        if ((++dbg_count % 500) == 0) {
            std::fprintf(stderr, "[vg-rise] bd#%d mkt=%u mid=%s fv=%.1f\n",
                          dbg_count, mkt.v,
                          mid_opt ? std::to_string(mid_opt->v).c_str() : "null",
                          s.fv);
        }
        if (!mid_opt) return;
        const double mid = static_cast<double>(mid_opt->v);
        if (!s.have_fv) {
            s.fv = s.fv_slow = s.cur_close = mid;
            s.last_fv_ts = s.last_flow_ts = now_ns;
            s.have_fv = true;
            return;
        }
        const double dt = static_cast<double>(now_ns - s.last_fv_ts);
        if (dt <= 0) return;
        const double wf = std::exp(-kLn2 * dt / static_cast<double>(p_.fv_halflife_ns));
        const double ws = std::exp(-kLn2 * dt / static_cast<double>(p_.trend_halflife_ns));
        s.fv      = wf * s.fv      + (1.0 - wf) * mid;
        s.fv_slow = ws * s.fv_slow + (1.0 - ws) * mid;
        s.last_fv_ts = now_ns;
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
        update_flow(s, now, static_cast<double>(t.qty.v));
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
        return p_.fill_cooldown_ns <= 0 || (now_ns - last_fill_ts) >= p_.fill_cooldown_ns;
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
        if (now.v - s.last_requote_ts < p_.requote_period_ns) return;
        s.last_requote_ts = now.v;

        // ---- HL cross-venue defence: track EWMA of HL-RISEx basis (steady-
        // state premium from funding / illiquidity), trigger only when the
        // instantaneous basis deviates from EWMA by > hl_divergence_bps.
        if (p_.hl_pull_enabled && hl_mid_cents_) {
            const std::int64_t hl_mid_c = hl_mid_cents_();
            if (hl_mid_c > 0 && s.fv > 0.0) {
                const double rise_usd = s.fv * p_.step_price_usd;
                const double hl_usd   = static_cast<double>(hl_mid_c) / 100.0;
                const double basis    = hl_usd - rise_usd;
                if (!s.hl_basis_has) {
                    s.hl_basis_ewma_usd = basis;
                    s.hl_basis_has      = true;
                    s.hl_basis_first_ts = now.v;
                    s.hl_basis_last_ts  = now.v;
                } else {
                    const double dt_ns = static_cast<double>(now.v - s.hl_basis_last_ts);
                    const double theta = 1.0 - std::exp(
                        -dt_ns * std::log(2.0) / static_cast<double>(p_.hl_basis_halflife_ns));
                    s.hl_basis_ewma_usd += theta * (basis - s.hl_basis_ewma_usd);
                    s.hl_basis_last_ts   = now.v;
                }
                const bool warmed_up = (now.v - s.hl_basis_first_ts) >= p_.hl_basis_warmup_ns;
                if (warmed_up) {
                    const double dev_usd = basis - s.hl_basis_ewma_usd;
                    const double bps = std::abs(dev_usd) / rise_usd * 1e4;
                    if (bps > p_.hl_divergence_bps) {
                        // HL is the price-discovery venue. When HL diverges
                        // FROM the steady-state basis:
                        //   dev_usd > 0  → HL ripped UP → our ASKS on RISEx
                        //                   are now too cheap (arber will lift
                        //                   them). Cancel ASKS. Keep BIDS —
                        //                   they'll fill at a relative discount.
                        //   dev_usd < 0  → HL crashed → our BIDS are now too
                        //                   expensive. Cancel BIDS. Keep ASKS.
                        const Side bad_side = (dev_usd > 0) ? Side::Ask : Side::Bid;
                        cancel_side(out, now, mkt, s, bad_side);
                        s.hl_pull_until_ns        = now.v + p_.hl_pull_hold_ns;
                        s.hl_pull_bad_side_is_ask = (bad_side == Side::Ask);
                        // Continue to the quoting block: it'll re-quote only
                        // the good side (the bad side is suppressed below).
                    }
                }
            }
        }
        // NOTE: we no longer blanket-skip when pulled. cancel_side already
        // killed the bad side; the per-side quoting block below honours
        // hl_pull_until_ns + hl_pull_bad_side_is_ask to avoid replacing the
        // pulled side until the cooldown expires.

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
        // flatten via a market order — bounds tail exposure. Set to 0 to
        // disable. Should be > max_inventory_lots (the soft cap).
        const Lots inv_now = view.inventory(mkt);
        if (p_.hard_inventory_lots > 0 &&
            std::abs(inv_now.v) >= p_.hard_inventory_lots) {
            cancel_all(out, now, mkt, s);
            const std::uint32_t cid = next_cid();
            util::emit_flatten(mkt, now, view, out, cid);
            return;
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

        std::int64_t band = p_.band_delta_ticks + (warn_sigma ? p_.band_delta_ticks : 0);

        // ---- inventory-skew market making (#6): always pull back to neutral.
        // f in [-1,1] = signed inventory vs cap. The center leans AGAINST the
        // position (long -> lower center -> ask closer/bid further) and the
        // reducing side is sized UP while the adding side is sized DOWN, both
        // scaling with |f| -> the bigger the position, the harder we unload.
        const Lots inv = view.inventory(mkt);
        const double f = (p_.max_inventory_lots > 0)
            ? std::clamp(static_cast<double>(inv.v) /
                         static_cast<double>(p_.max_inventory_lots), -1.0, 1.0)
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
        const double inv_skew_ticks = -p_.inv_skew * f * static_cast<double>(band);
        std::int64_t center = llround(fv_ref + trend_skew + inv_skew_ticks);
        if (center < 1) center = 1;
        s.quoted_center = center;

        // ---- size budget (participation) + inventory size skew ----
        const bool winddown = in_winddown(now.v);
        const double eff_part_cap = winddown
            ? p_.participation_cap * p_.winddown_participation_mult
            : p_.participation_cap;
        const double eff_size_gain = winddown
            ? p_.inv_size_gain * p_.winddown_size_gain_mult
            : p_.inv_size_gain;
        double size_scale = 1.0;
        if (warn_sigma) size_scale *= 0.5;
        if (warn_dd)    size_scale *= 0.5;
        const double per_side_budget = (eff_part_cap > 0.0)
            ? eff_part_cap * s.flow_lots
            : 1e18;
        const double base = std::max(1.0, p_.base_qty_lots * size_scale);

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
        // HL cross-venue defence: while the pull cooldown is active, suppress
        // ONLY the bad side. The good side keeps quoting — it'll fill into
        // the (now favourable) post-divergence book.
        if (s.hl_pull_until_ns && now.v < s.hl_pull_until_ns) {
            if (s.hl_pull_bad_side_is_ask) can_ask = false;
            else                            can_bid = false;
        }

        const std::size_t levels = p_.grid_levels;
        const double budget_per_level = (levels > 0) ? per_side_budget / static_cast<double>(levels) : 0.0;

        std::array<std::int64_t, 2 * kMaxLevels> des_px{};
        std::array<Side, 2 * kMaxLevels>         des_sd{};
        std::size_t nd = 0;
        for (std::size_t i = 0; i < levels; ++i) {
            const std::int64_t off = band + static_cast<std::int64_t>(i) * p_.grid_spacing_ticks;
            if (can_bid) {
                const std::int64_t q = qty_for(base * bid_scale, budget_per_level);
                const std::int64_t px = center - off;
                if (q > 0 && px >= 1) {
                    des_px[nd] = px; des_sd[nd] = Side::Bid; ++nd;
                    if (!(p_.hold_quotes && has_live(s, Side::Bid, px)))
                        place(out, mkt, now, Side::Bid, Ticks{px}, Lots{q}, s);
                }
            }
            if (can_ask) {
                const std::int64_t q = qty_for(base * ask_scale, budget_per_level);
                const std::int64_t px = center + off;
                if (q > 0) {
                    des_px[nd] = px; des_sd[nd] = Side::Ask; ++nd;
                    if (!(p_.hold_quotes && has_live(s, Side::Ask, px)))
                        place(out, mkt, now, Side::Ask, Ticks{px}, Lots{q}, s);
                }
            }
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
    void cancel_side(E& out, TsNs now, MarketId mkt, MktState& s, Side side) noexcept {
        for (auto& sl : s.slots) {
            if (sl.side != side) continue;
            if (sl.state == SlotState::Resting)      emit_cancel(out, now, mkt, sl);
            else if (sl.state == SlotState::Pending) sl.want_cancel = true;
        }
    }

    template <ActionEmitter E>
    void place(E& out, MarketId mkt, TsNs now, Side side, Ticks px, Lots qty, MktState& s) noexcept {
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
    std::function<std::int64_t()>           hl_mid_cents_;   // optional HL feed
};

} // namespace gb::strategies
