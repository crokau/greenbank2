// greenbank2/strategies/kyle_basket.hpp — vol-scaled SL/TP basket on 6 perps
// triggered by the BTC large_trade_momentum signal at hourly cadence.
//
// One header, one struct. Pattern-matches on the Event variant; updates
// signals + per-market vol; emits market OrderIntents through ActionEmitter.
//
// SL/TP logic is inlined (v1 SlTpPolicy was 200 LoC of class for what's 4
// `if`s; the spec calls for it inline).
//
// Convention:
//   * Market 0 = BTC. Trades drive the Kyle signal.
//   * Markets 0..5 each own one RealizedVol estimator.
//   * Entry is a Market OrderIntent on every market with a warm vol estimate.
//   * Exit is a Market OrderIntent in the opposite direction when SL/TP/MaxHold trips.

#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>
#include <variant>

#include "../core/action.hpp"
#include "../core/book.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"
#include "../signal/large_trade_momentum.hpp"
#include "../signal/realized_vol.hpp"
#include "util/inventory.hpp"

namespace gb::strategies {

class KyleBasket {
public:
    static constexpr std::size_t kNumMarkets = 6;
    static constexpr std::size_t kBtcIdx     = 0;

    struct Params {
        double       long_thresh    = +0.05625;
        double       short_thresh   = -0.09886;
        // Per-leg notional in USD. Each market gets sized to roughly this
        // many dollars at entry time using the live best-mid + the per-
        // market tick/lot exposed via PomsView. Equal-risk basket by
        // construction — no more 4-order-of-magnitude spread across legs.
        double       usd_per_leg    = 500.0;
        // Same shape for exits: we round-trip exactly the entry qty, so the
        // strategy stores the entry-time quantity in Bracket below.
        double       k_sl           = 2.0;
        double       k_tp           = 4.0;
        std::int64_t max_hold_ns    = 24LL * 3600 * 1'000'000'000;
        std::int64_t hour_ns        = 3600LL * 1'000'000'000;
        std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;
        // Hard cooldown after any trigger fires — minimum wall-clock time
        // before the strategy will fire again even if the bracket has
        // already exited. v1's btc_trigger_sl_tp_vol.py used 24h here;
        // without it the strategy fires 3× more often than v1 (every hour
        // when flat + signal warm) and the fee drag dominates.
        // Set to 0 to disable (fire whenever flat + hourly + warm).
        std::int64_t trigger_cooldown_ns = 24LL * 3600 * 1'000'000'000;
        // Per-market USD-per-leg override. Index 0..kNumMarkets-1 parallels
        // the CLI --markets order. A value of 0 means "use the scalar
        // usd_per_leg above". Lets the runner inverse-vol-scale each leg
        // so dollar volatility per leg is roughly equal across the basket
        // (smaller $ on DOGE/SOL, larger $ on BTC/ETH). Without this every
        // leg gets the same dollar size, and a single big DOGE move
        // dominates portfolio risk vs the lower-vol majors.
        std::array<double, kNumMarkets> usd_per_leg_per_market{};
    };

    static constexpr std::string_view name() noexcept { return "kyle_basket"; }

    KyleBasket() = default;
    explicit KyleBasket(Params p) : p_(p) {}

    Params&       params() noexcept       { return p_; }
    const Params& params() const noexcept { return p_; }

    WarmupSpec warmup() const noexcept {
        WarmupSpec w{};
        w.startup_grace_ns = p_.startup_grace_ns;
        w.min_trades       = 1000;
        // Global book-update floor: stays correct regardless of how many
        // markets are actually active. Per-market overrides would dead-
        // lock when the basket runs against a subset (3-token vs 6-token)
        // because inactive markets never accumulate updates.
        w.min_book_updates = 600;
        return w;
    }

    // Read-only accessors for tests.
    const signal::LargeTradeMomentum& signal() const noexcept { return sig_; }
    const signal::RealizedVol&        vol(std::size_t i) const noexcept { return rv_[i]; }
    std::size_t                       baskets_entered() const noexcept { return baskets_; }

    template <ActionEmitter E, class View>
    void on_event(const Event& ev, E& out, const View& view) noexcept {
        // Direct switch on variant index. Indices: Trade=0, BookDiff=1,
        // BookSnapshot=2, OpenInterest=3, Funding=4, MarkPrice=5, Liquidation=6,
        // Fill=7, Ack=8, Tick=9. Skips std::visit's lambda template overhead.
        switch (ev.index()) {
            case 0: on_trade(*std::get_if<Trade>(&ev), out, view); break;
            case 1: {
                const auto& x = *std::get_if<BookDiff>(&ev);
                on_book_update(x.recv_ts, x.mkt, out, view);
                break;
            }
            case 2: {
                const auto& x = *std::get_if<BookSnapshot>(&ev);
                on_book_update(x.ts, x.mkt, out, view);
                break;
            }
            case 7: on_fill(*std::get_if<Fill>(&ev)); break;
            case 8: on_ack(*std::get_if<Ack>(&ev)); break;
            case 9: on_tick(std::get_if<Tick>(&ev)->ts, out, view); break;
            default: break;  // OI/Funding/Mark/Liq — strategy doesn't care
        }
    }

private:
    // Bracket lifecycle:
    //   Flat → (emit entry intent) → PendingEntry, entry_cid set
    //         on entry fill   → Long/Short
    //         on too-stale OR explicit clear → Flat (intent was lost; retry next hour)
    //   Long/Short → (SL/TP/max_hold trips, emit exit intent) → PendingExit, exit_cid set
    //         on exit fill   → Flat
    //         on too-stale  → Flat (force-clear; we'll trust POMS audit to catch venue desync)
    //
    // Key invariant: b.pos = Long/Short ONLY when the venue has confirmed the
    // entry fill. Before that we're in PendingEntry — we believe we MIGHT
    // have a position but won't enter new ones on the same market.
    // any_open() treats PendingEntry as "open" so we don't double-fire entries.
    enum class Pos : std::int8_t {
        Flat         = 0,
        Long         = +1,
        Short        = -1,
        PendingEntry = +2,    // entry intent emitted, awaiting fill
        PendingExit  = +3,    // exit intent emitted, awaiting fill
    };

    struct Bracket {
        Pos          pos          = Pos::Flat;
        Pos          intended     = Pos::Flat;  // Long/Short — what we WANT (used when pos==PendingEntry)
        Ticks        entry_px{};
        Ticks        sl_px{};
        Ticks        tp_px{};
        Lots         qty{};             // entry size (so exit can match exactly)
        TsNs         entry_ts{};
        TsNs         pending_since{};    // when we entered Pending* — used for stale-out
        TsNs         max_hold_until{};
        std::uint32_t entry_cid   = 0;
        std::uint32_t exit_cid    = 0;
    };

    // If we've been in PendingEntry/PendingExit for longer than this without
    // a confirming fill, force-clear back to Flat. The intent was almost
    // certainly dropped (POMS warmup window, venue down, etc.). Without this
    // the strategy permanently locks itself out.
    static constexpr std::int64_t kPendingStaleNs = 5LL * 60 * 1'000'000'000;  // 5 min

    // ------------------------------------------------------------------ events
    template <ActionEmitter E, class View>
    void on_trade(const Trade& t, E& out, const View& view) noexcept {
        if (t.mkt.v == kBtcIdx) sig_.on_trade(t);
        // RealizedVol + bracket SL/TP are driven by book state (best bid/ask),
        // which only changes on book events. Skipping the per-trade calls is
        // a 5-10× speedup on backtests because trades outnumber book updates
        // by ~100× (e.g. ~5M trades/day vs ~86k book updates/day at avg-book
        // 1Hz). Brackets still check on every book event below, so SL/TP gets
        // evaluated at book-update granularity (1s with avg-book mode).
        (void)out; (void)view;
    }

    template <ActionEmitter E, class View>
    void on_book_update(TsNs ts, MarketId mkt, E& out, const View& view) noexcept {
        if (mkt.v < kNumMarkets) {
            rv_[mkt.v].update(ts, view.book(mkt));
        }
        check_brackets(ts, out, view);
    }

    template <ActionEmitter E, class View>
    void on_tick(TsNs ts, E& out, const View& view) noexcept {
        check_brackets(ts, out, view);
        maybe_trigger(ts, out, view);

        // Diagnostic heartbeat — every hour of sim time emit a snapshot of
        // the strategy's internal state so backtests that never trigger can
        // be debugged (otherwise we get an empty audit log + no clue why).
        // Gated to INFO so it costs nothing when logging is off.
        if (ts.v - last_diag_ts_.v >= 3600LL * 1'000'000'000LL) {
            last_diag_ts_ = ts;
            std::array<int, kNumMarkets> rv_warm_bits{};
            for (std::size_t i = 0; i < kNumMarkets; ++i)
                rv_warm_bits[i] = rv_[i].warm() ? 1 : 0;
            GB_LOG_INFO("strategy",
                "kyle hb t=%lld sig_warm=%d sig=%.4f rv_warm=[%d%d%d%d%d%d] "
                "pctile_n=%zu signal_n=%zu",
                static_cast<long long>(ts.v),
                static_cast<int>(sig_.warm()),
                sig_.value(),
                rv_warm_bits[0], rv_warm_bits[1], rv_warm_bits[2],
                rv_warm_bits[3], rv_warm_bits[4], rv_warm_bits[5],
                sig_.pctile_count(), sig_.signal_count());
        }
    }

    void on_fill(const Fill& f) noexcept {
        if (f.mkt.v >= kNumMarkets) return;
        auto& b = brk_[f.mkt.v];
        // Entry confirmation: PendingEntry → Long/Short.
        if (f.client_id == b.entry_cid && b.entry_cid != 0 &&
            b.pos == Pos::PendingEntry) {
            b.pos = b.intended;          // Long or Short
            GB_LOG_DEBUG("strategy",
                "mkt=%u entry confirmed: pos=%s qty=%lld@%lld (cid=%u)",
                f.mkt.v,
                (b.pos == Pos::Long ? "Long" : "Short"),
                static_cast<long long>(b.qty.v),
                static_cast<long long>(f.price.v), f.client_id);
            return;
        }
        // Exit confirmation: PendingExit → Flat.
        if (f.client_id == b.exit_cid && b.exit_cid != 0) {
            GB_LOG_DEBUG("strategy",
                "mkt=%u exit confirmed: pos=Flat (cid=%u)",
                f.mkt.v, f.client_id);
            b.pos       = Pos::Flat;
            b.intended  = Pos::Flat;
            b.entry_cid = 0;
            b.exit_cid  = 0;
        }
    }

    bool any_open() const noexcept {
        // ANY non-Flat state counts (Long, Short, PendingEntry, PendingExit).
        // PendingEntry counted so we don't double-fire entries during the
        // confirmation window.
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (brk_[i].pos != Pos::Flat) return true;
        }
        return false;
    }

    // Force-clear any bracket that's been Pending* longer than kPendingStaleNs.
    // Run before maybe_trigger and check_brackets so a lost intent doesn't
    // permanently lock the strategy out (e.g. POMS warmup race, venue drops).
    //
    // **Inventory reconciliation**: if POMS still shows non-zero inventory on
    // the market, the entry filled but we lost the on_fill/Ack callback (or
    // the exit intent was dropped) — emit a reduce-only flatten market order
    // and convert the bracket to PendingExit. The flatten itself can fail,
    // so we restart the kPendingStaleNs clock; subsequent stale-clears will
    // re-attempt until the position is genuinely back to zero. Without this
    // path, force-clear silently leaked inventory and turned every drift
    // event into a stuck position that the next trigger would accumulate
    // ON TOP of (root cause of the 6-month run's $96k of phantom exposure).
    template <ActionEmitter E, class View>
    void clear_stale_pending(TsNs now, E& out, const View& view) noexcept {
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            auto& b = brk_[i];
            if (b.pos != Pos::PendingEntry && b.pos != Pos::PendingExit) continue;
            if (now.v - b.pending_since.v < kPendingStaleNs) continue;

            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const Lots inv = view.inventory(mkt);
            if (inv.v != 0) {
                // Real inventory hanging — issue a flatten with a fresh cid
                // and convert this bracket back to PendingExit so on_fill
                // matches the new cid. Restart the stale-clock so the
                // flatten has its own 5-min window to land.
                const std::uint32_t flatten_cid = ++next_cid_;
                util::emit_flatten(mkt, now, view, out, flatten_cid);
                GB_LOG_WARN("strategy",
                    "stale Pending%s on mkt=%zu (cid=%u/%u age=%.1fmin) — "
                    "POMS inv=%lld → flatten cid=%u",
                    (b.pos == Pos::PendingEntry ? "Entry" : "Exit"),
                    i, b.entry_cid, b.exit_cid,
                    (now.v - b.pending_since.v) / 60e9,
                    static_cast<long long>(inv.v),
                    flatten_cid);
                b.pos           = Pos::PendingExit;
                b.intended      = (inv.v > 0) ? Pos::Long : Pos::Short;
                b.entry_cid     = 0;
                b.exit_cid      = flatten_cid;
                b.qty           = Lots{(inv.v > 0) ? inv.v : -inv.v};
                b.pending_since = now;
            } else {
                // No leftover inventory — safe to just reset.
                GB_LOG_WARN("strategy",
                    "stale Pending%s on mkt=%zu (cid=%u/%u age=%.1fmin) — "
                    "no inv, clearing to Flat",
                    (b.pos == Pos::PendingEntry ? "Entry" : "Exit"),
                    i, b.entry_cid, b.exit_cid,
                    (now.v - b.pending_since.v) / 60e9);
                b.pos       = Pos::Flat;
                b.intended  = Pos::Flat;
                b.entry_cid = 0;
                b.exit_cid  = 0;
            }
        }
    }

    // React to POMS rejecting an intent so we don't have to wait the full
    // kPendingStaleNs window. Two cases:
    //   • Entry rejected (warmup, risk-cap, etc.) — no fills ever happened,
    //     just reset to Flat. Next trigger will re-attempt.
    //   • Exit rejected — the position is still real; revert to the
    //     intended-side state and let check_brackets re-attempt on the
    //     next book event.
    void on_ack(const Ack& a) noexcept {
        if (a.state != AckState::Reject) return;
        if (a.mkt.v >= kNumMarkets) return;
        auto& b = brk_[a.mkt.v];
        if (a.client_id == b.entry_cid && b.pos == Pos::PendingEntry) {
            GB_LOG_WARN("strategy",
                "mkt=%u entry intent rejected (cid=%u reason=%u) — back to Flat",
                a.mkt.v, a.client_id, a.reason);
            b.pos        = Pos::Flat;
            b.intended   = Pos::Flat;
            b.entry_cid  = 0;
        } else if (a.client_id == b.exit_cid && b.pos == Pos::PendingExit) {
            GB_LOG_WARN("strategy",
                "mkt=%u exit intent rejected (cid=%u reason=%u) — "
                "restoring %s, will retry",
                a.mkt.v, a.client_id, a.reason,
                (b.intended == Pos::Long ? "Long" : "Short"));
            b.pos       = b.intended;     // revert to confirmed position
            b.exit_cid  = 0;
        }
    }

    // ----------------------------------------------------------------- exits
    template <ActionEmitter E, class View>
    void check_brackets(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending(now, out, view);
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            auto& b = brk_[i];
            // Only act on confirmed Long/Short positions. PendingEntry isn't
            // a real position yet; PendingExit already has an exit in flight.
            if (b.pos != Pos::Long && b.pos != Pos::Short) continue;
            const auto& book = view.book(MarketId{static_cast<std::uint32_t>(i)});
            if (b.pos == Pos::Long) {
                if (auto bb = book.best_bid()) {
                    const std::int64_t px = bb->v;
                    const bool sl = px <= b.sl_px.v;
                    const bool tp = px >= b.tp_px.v;
                    // SL-first on collision (matches Python sim).
                    if (sl || tp) { emit_exit(i, now, Side::Ask, out); continue; }
                }
            } else {  // Short
                if (auto ba = book.best_ask()) {
                    const std::int64_t px = ba->v;
                    const bool sl = px >= b.sl_px.v;
                    const bool tp = px <= b.tp_px.v;
                    if (sl || tp) { emit_exit(i, now, Side::Bid, out); continue; }
                }
            }
            if (now.v >= b.max_hold_until.v) {
                const Side exit_side = (b.pos == Pos::Long) ? Side::Ask : Side::Bid;
                emit_exit(i, now, exit_side, out);
            }
        }
    }

    template <ActionEmitter E>
    void emit_exit(std::size_t i, TsNs ts, Side side, E& out) noexcept {
        auto& b = brk_[i];
        b.exit_cid       = ++next_cid_;
        b.pos            = Pos::PendingExit;
        b.pending_since  = ts;
        OrderIntent oi;
        oi.ts          = ts;
        oi.mkt         = MarketId{static_cast<std::uint32_t>(i)};
        oi.type        = OrderType::Market;
        oi.side        = side;
        oi.qty         = b.qty;
        oi.price       = Ticks{0};
        oi.slip_cap_bps = 50.0;
        oi.reduce_only = true;
        oi.client_id   = b.exit_cid;
        out.emit(Action{oi});
    }

    // ---------------------------------------------------------------- entries
    template <ActionEmitter E, class View>
    void maybe_trigger(TsNs now, E& out, const View& view) noexcept {
        clear_stale_pending(now, out, view);
        if (any_open())            return;

        // **Pre-trigger drift check.** Even with stale-clear reconciliation
        // there's a narrow window where a bracket reads Flat but POMS still
        // has inventory (intent dropped before we ever saw the Pending* state).
        // Belt-and-braces: scan every market, and if any has inventory while
        // bracket says Flat, emit a flatten and DEFER entry by one tick. We
        // never want to stack a new basket on top of accidental inventory.
        bool drift = false;
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (brk_[i].pos != Pos::Flat) continue;
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const auto inv = view.inventory(mkt);
            if (inv.v == 0) continue;
            const std::uint32_t cid = ++next_cid_;
            util::emit_flatten(mkt, now, view, out, cid);
            GB_LOG_WARN("strategy",
                "drift on mkt=%zu: bracket Flat but POMS inv=%lld → flatten cid=%u",
                i, static_cast<long long>(inv.v), cid);
            brk_[i].pos           = Pos::PendingExit;
            brk_[i].intended      = (inv.v > 0) ? Pos::Long : Pos::Short;
            brk_[i].exit_cid      = cid;
            brk_[i].qty           = Lots{(inv.v > 0) ? inv.v : -inv.v};
            brk_[i].pending_since = now;
            drift = true;
        }
        if (drift) return;  // never enter a basket while a flatten is in flight

        if (!sig_.warm())          return;
        // First post-warm-up trigger: fire immediately; subsequent triggers
        // wait for the next hour boundary.
        if (now.v < next_hour_decision_.v) return;
        next_hour_decision_.v = ((now.v / p_.hour_ns) + 1) * p_.hour_ns;
        // Hard cooldown after the previous trigger (v1 parity). Without this
        // the strategy fires every hour the signal is hot + basket is flat —
        // ~3× more trades than v1 over a 6-month window, with fee drag that
        // dominates the alpha. Set p_.trigger_cooldown_ns = 0 to disable.
        if (last_trigger_ts_.v != 0 &&
            now.v - last_trigger_ts_.v < p_.trigger_cooldown_ns) return;

        const double v = sig_.value();
        int dir = 0;
        if (v >= p_.long_thresh)  dir = +1;
        else if (v <= p_.short_thresh) dir = -1;
        else { GB_LOG_DEBUG("strategy",
                "trigger@%lld: sig=%.4f in dead-zone [%.4f, %.4f] — skip",
                static_cast<long long>(now.v), v,
                p_.short_thresh, p_.long_thresh); return; }

        GB_LOG_INFO("strategy",
            "trigger@%lld: dir=%+d sig=%.4f — evaluating legs",
            static_cast<long long>(now.v), dir, v);

        bool any_entered = false;
        for (std::size_t i = 0; i < kNumMarkets; ++i) {
            if (!rv_[i].warm()) {
                GB_LOG_DEBUG("strategy", "  leg %zu: skip — rv not warm", i);
                continue;
            }
            const MarketId mkt{static_cast<std::uint32_t>(i)};
            const auto& book = view.book(mkt);
            auto px_opt = (dir > 0) ? book.best_ask() : book.best_bid();
            if (!px_opt) {
                GB_LOG_DEBUG("strategy", "  leg %zu: skip — no best %s",
                    i, (dir > 0 ? "ask" : "bid"));
                continue;
            }
            const double tick       = view.tick_size(mkt);
            const double lot        = view.lot_size(mkt);
            const double entry_px_d = static_cast<double>(px_opt->v);
            const double entry_px_usd = entry_px_d * tick;
            const double vol_bps    = rv_[i].vol_bps_daily();
            if (!(vol_bps > 0.0)) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — vol_bps=%.10g (rv warm=%d count=%zu)",
                    i, vol_bps, static_cast<int>(rv_[i].warm()),
                    rv_[i].count());
                continue;
            }
            if (!(entry_px_usd > 0.0) || !(lot > 0.0)) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — bad px/lot (px_usd=%.4f lot=%.6f)",
                    i, entry_px_usd, lot);
                continue;
            }

            // USD sizing: qty_lots = round(usd_per_leg / (price × lot_size)).
            // Per-market override:
            //   > 0  → use as the per-leg USD for this market
            //   = 0  → fall back to p_.usd_per_leg (the scalar default)
            //   < 0  → DO NOT enter this market at all (signal-source-only)
            //
            // The < 0 sentinel lets us keep BTC plumbed in for the
            // large-trade-momentum signal while not actually trading it.
            // Floor at 1 lot — if the leg would be sub-1-lot, skip it
            // (legs that small are dominated by fees + rounding error).
            if (p_.usd_per_leg_per_market[i] < 0.0) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — usd_per_leg_per_market[%zu]<0 (signal-only)",
                    i, i);
                continue;
            }
            const double upl = (p_.usd_per_leg_per_market[i] > 0.0)
                ? p_.usd_per_leg_per_market[i]
                : p_.usd_per_leg;
            const double qty_d = upl / (entry_px_usd * lot);
            const std::int64_t qty_lots =
                static_cast<std::int64_t>(std::llround(qty_d));
            if (qty_lots < 1) {
                GB_LOG_DEBUG("strategy",
                    "  leg %zu: skip — qty would be %.4f lots (<1) "
                    "px_usd=%.4f lot=%.6f usd_per_leg=%.2f",
                    i, qty_d, entry_px_usd, lot, upl);
                continue;
            }

            const double sl_frac = (p_.k_sl * vol_bps) / 1e4;
            const double tp_frac = (p_.k_tp * vol_bps) / 1e4;
            Ticks sl_px{}, tp_px{};
            if (dir > 0) {
                sl_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 - sl_frac)))};
                tp_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 + tp_frac)))};
            } else {
                sl_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 + sl_frac)))};
                tp_px = Ticks{static_cast<std::int64_t>(std::llround(entry_px_d * (1.0 - tp_frac)))};
            }
            auto& b = brk_[i];
            b.entry_cid      = ++next_cid_;
            b.entry_px       = *px_opt;
            b.sl_px          = sl_px;
            b.tp_px          = tp_px;
            b.qty            = Lots{qty_lots};
            b.entry_ts       = now;
            b.max_hold_until = TsNs{now.v + p_.max_hold_ns};
            // Optimistic state is now PendingEntry; b.pos flips to Long/Short
            // only when the venue confirms the entry fill.
            b.pos            = Pos::PendingEntry;
            b.intended       = (dir > 0) ? Pos::Long : Pos::Short;
            b.pending_since  = now;
            b.exit_cid       = 0;
            OrderIntent oi;
            oi.ts          = now;
            oi.mkt         = mkt;
            oi.type        = OrderType::Market;
            oi.side        = (dir > 0) ? Side::Bid : Side::Ask;
            oi.qty         = b.qty;
            oi.price       = Ticks{0};
            oi.slip_cap_bps = 50.0;
            oi.reduce_only = false;
            oi.client_id   = b.entry_cid;
            out.emit(Action{oi});
            any_entered = true;
        }
        if (any_entered) {
            ++baskets_;
            last_trigger_ts_ = now;   // arms the cooldown
        }
    }

    // ----------------------------------------------------------- members
    Params                                     p_;
    signal::LargeTradeMomentum                 sig_{};
    std::array<signal::RealizedVol, kNumMarkets> rv_{};
    std::array<Bracket,             kNumMarkets> brk_{};
    TsNs                                       next_hour_decision_{0};
    TsNs                                       last_diag_ts_{0};
    // Wall-clock of the last entered basket; gates trigger_cooldown_ns
    // in maybe_trigger. Updated only when at least one leg entered.
    TsNs                                       last_trigger_ts_{0};
    std::uint32_t                              next_cid_ = 1;
    std::size_t                                baskets_  = 0;
};

} // namespace gb::strategies
