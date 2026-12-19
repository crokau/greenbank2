// greenbank2/poms/poms.hpp — the Position & Order Management orchestrator.
//
// `Poms<Venue, Strategy, Checks...>` owns:
//   * the AuditLog (text, v1-compatible),
//   * per-market Book state,
//   * inventory / cash / mtm / starting_mtm,
//   * last_md_ts per market,
//   * warm-up counters,
//   * the std::tuple<Checks...> risk gate.
//
// Public surface:
//   Poms(venue, strat, audit, checks...)        — construction
//   run()                                       — drives venue.run(on_event)
//   on_event(Event const&)                      — PUBLIC: venue calls back
//
// The strategy is given a callback (an `ActionEmitter`-shaped lambda) that
// pushes any Action it wants to take into POMS. POMS folds the checks; on
// pass it audits + forwards to the venue; on reject it audits and drops.
//
// During warm-up (wall-clock grace AND event-count thresholds) emitted
// Actions are suppressed at the POMS boundary — the strategy still sees
// every Event and updates its internal state.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../core/action.hpp"
#include "../core/book.hpp"
#include "../core/concepts.hpp"
#include "../core/event.hpp"
#include "../core/log.hpp"
#include "../core/types.hpp"
#include "audit.hpp"

namespace gb {

// ---------------------------------------------------------------------------
// PomsView — the read-only handle that strategies + risk checks consult.
//
// Held by const-reference; valid only for the duration of a single event
// dispatch. We keep it as a non-template struct (despite the risk-check
// methods templating on `View` for ergonomics) so it can also be passed to
// strategies which expect `const PomsView&` per the Strategy concept.
// ---------------------------------------------------------------------------
class PomsView {
public:
    PomsView() = default;
    // Adapter constructed by Poms<...>::make_view().
    PomsView(const Book*          books,
             std::size_t          n_books,
             const std::int64_t*  inventory,
             const std::int64_t*  last_md_ns,
             double               cash,
             double               mtm,
             double               starting_mtm,
             std::size_t          submits_today,
             double               notional_today_usd,
             double               tick_size_default,
             double               lot_size_default,
             const double*        tick_per_market,
             const double*        lot_per_market) noexcept
        : books_(books), n_books_(n_books),
          inv_(inventory), last_md_(last_md_ns),
          cash_(cash), mtm_(mtm), starting_mtm_(starting_mtm),
          submits_today_(submits_today),
          notional_today_(notional_today_usd),
          tick_default_(tick_size_default),
          lot_default_(lot_size_default),
          tick_pm_(tick_per_market),
          lot_pm_(lot_per_market) {}

    const Book& book(MarketId m) const noexcept {
        return books_[m.v < n_books_ ? m.v : 0];
    }
    Lots inventory(MarketId m) const noexcept {
        return Lots{m.v < n_books_ ? inv_[m.v] : 0};
    }
    TsNs last_md_ts(MarketId m) const noexcept {
        return TsNs{m.v < n_books_ ? last_md_[m.v] : 0};
    }
    // Per-market quantisation — what the strategy/risk-check needs to size
    // an order in USD. Falls back to the global default when the runner
    // didn't configure this market explicitly.
    double tick_size(MarketId m) const noexcept {
        if (tick_pm_ && m.v < n_books_) {
            const double t = tick_pm_[m.v];
            if (t > 0.0) return t;
        }
        return tick_default_;
    }
    double lot_size(MarketId m) const noexcept {
        if (lot_pm_ && m.v < n_books_) {
            const double l = lot_pm_[m.v];
            if (l > 0.0) return l;
        }
        return lot_default_;
    }
    double cash()               const noexcept { return cash_; }
    double mtm()                const noexcept { return mtm_; }
    double starting_mtm()       const noexcept { return starting_mtm_; }
    std::size_t submits_today() const noexcept { return submits_today_; }
    double notional_today_usd() const noexcept { return notional_today_; }

    // USD of a fill — used by MaxNotionalToday.
    double fill_usd(const Fill& f) const noexcept {
        return static_cast<double>(f.price.v) * tick_size(f.mkt)
             * static_cast<double>(f.qty.v)   * lot_size(f.mkt);
    }

private:
    const Book*          books_         = nullptr;
    std::size_t          n_books_       = 0;
    const std::int64_t*  inv_           = nullptr;
    const std::int64_t*  last_md_       = nullptr;
    double               cash_          = 0.0;
    double               mtm_           = 0.0;
    double               starting_mtm_  = 0.0;
    std::size_t          submits_today_ = 0;
    double               notional_today_= 0.0;
    double               tick_default_  = 1.0;
    double               lot_default_   = 1.0;
    const double*        tick_pm_       = nullptr;
    const double*        lot_pm_        = nullptr;
};

// ---------------------------------------------------------------------------
// Poms — the templated orchestrator.
//
// V is a Venue (sim/mock/live). S is a Strategy. C... is a pack of RiskChecks.
// Construction: Poms(venue, strat, audit, checks...).
// ---------------------------------------------------------------------------
template <class V, class S, class... C>
class Poms {
public:
    static constexpr std::size_t kMaxMarkets   = 16;
    static constexpr std::int64_t kHeartbeatNs = 1'000'000'000;   // 1 Hz

    Poms(V& venue, S strat, AuditLog& audit, C... checks)
        : venue_(&venue), strat_(std::move(strat)), audit_(&audit),
          checks_(std::move(checks)...),
          warm_spec_(strat_.warmup()) {}

    // Drive the venue. Venue calls our on_event with every Event it sees.
    void run() {
        auto cb = [this](const Event& e) { this->on_event(e); };
        venue_->run(cb);
    }

    // Compute + return the end-of-run summary stats as a JSON string. Called
    // from the runner after run() returns. Includes:
    //   - Wall stats: starting/ending mtm, total PnL ($ and %)
    //   - Activity: # intents, fills, rejects, baskets-equivalent
    //   - Friction: total fees, total funding (signed: + = received)
    //   - Risk: peak mtm, trough mtm, max drawdown, daily Sharpe ratio
    //   - Hygiene: residual inventory per market (should be ~0 if reconciliation
    //     is doing its job)
    //
    // Designed to be the canonical comparison surface for "with feature X vs
    // without feature X" strategy analysis.
    std::string summary_json() {
        // Snap mtm to end-of-run using the cached mid (handles EOD-empty book).
        recompute_mtm();
        // Push the final (in-progress) day so daily_* series are COMPLETE —
        // on_event only pushes on a day CHANGE, so the last day is otherwise
        // omitted and daily-PnL sums under-count the run total. Guard against
        // double-call.
        if (!daily_finalized_ && cur_day_ != -1) {
            daily_mtm_.push_back(mtm_);
            daily_notional_.push_back(cur_day_notional_);
            daily_day_idx_.push_back(cur_day_);
            if (cur_hour_ != -1) {
                hour_mtm_.push_back(mtm_);
                hour_notional_.push_back(cur_hour_notional_);
                hour_idx_.push_back(cur_hour_);
            }
            daily_finalized_ = true;
        }
        const double total_pnl_usd = mtm_ - starting_mtm_;
        const double total_pnl_pct = starting_mtm_ != 0.0
            ? 100.0 * total_pnl_usd / starting_mtm_ : 0.0;
        // Daily return Sharpe (annualised) + 95% CI + outlier-dependence
        // checks. The CI uses Lo (2002): SE(Ŝ) ≈ √((1 + Ŝ²/2) / N). With
        // ~90 days and Ŝ~4 this CI is ±0.6 — bigger than people expect, so
        // we emit it so the user can't accidentally read the point estimate
        // as gospel.
        double sharpe        = 0.0;
        double sharpe_ci_lo  = 0.0;
        double sharpe_ci_hi  = 0.0;
        double daily_pnl_mean = 0.0, daily_pnl_med = 0.0;
        double daily_pnl_min = 0.0, daily_pnl_max = 0.0;
        double pct_days_pos   = 0.0;
        double top_day_share  = 0.0;  // |max day PnL| / Σ|daily PnL|
        if (daily_mtm_.size() >= 2) {
            // Daily ABSOLUTE PnL (mtm[i] - mtm[i-1]) and percentage returns.
            std::vector<double> pnl;
            std::vector<double> rets;
            pnl.reserve(daily_mtm_.size() - 1);
            rets.reserve(daily_mtm_.size() - 1);
            for (std::size_t i = 1; i < daily_mtm_.size(); ++i) {
                const double d = daily_mtm_[i] - daily_mtm_[i - 1];
                pnl.push_back(d);
                const double prev = daily_mtm_[i - 1];
                if (prev != 0.0) rets.push_back(d / prev);
            }
            if (!pnl.empty()) {
                daily_pnl_min = *std::min_element(pnl.begin(), pnl.end());
                daily_pnl_max = *std::max_element(pnl.begin(), pnl.end());
                std::size_t pos = 0;
                double sum = 0.0, sum_abs = 0.0, max_abs = 0.0;
                for (double v : pnl) {
                    sum     += v;
                    sum_abs += std::abs(v);
                    if (std::abs(v) > max_abs) max_abs = std::abs(v);
                    if (v > 0) ++pos;
                }
                daily_pnl_mean = sum / static_cast<double>(pnl.size());
                pct_days_pos   = 100.0 * static_cast<double>(pos)
                               / static_cast<double>(pnl.size());
                if (sum_abs > 0.0) top_day_share = 100.0 * max_abs / sum_abs;
                // Median (O(n log n); fine at end-of-run)
                std::vector<double> sorted = pnl;
                std::sort(sorted.begin(), sorted.end());
                daily_pnl_med = sorted[sorted.size() / 2];
            }
            if (rets.size() >= 2) {
                double mean = 0.0;
                for (double r : rets) mean += r;
                mean /= static_cast<double>(rets.size());
                double var = 0.0;
                for (double r : rets) { const double d = r - mean; var += d * d; }
                var /= static_cast<double>(rets.size() - 1);
                if (var > 0.0) {
                    const double daily = mean / std::sqrt(var);
                    sharpe = daily * std::sqrt(365.0);
                    // SE on the ANNUALISED Sharpe — both num + denom scale by √365.
                    const double n = static_cast<double>(rets.size());
                    const double se = std::sqrt((1.0 + sharpe * sharpe / 2.0) / n);
                    sharpe_ci_lo = sharpe - 1.96 * se;
                    sharpe_ci_hi = sharpe + 1.96 * se;
                }
            }
        }
        // Compose JSON. Use printf-style for stability vs an iostream.
        char buf[4096];
        int n = std::snprintf(buf, sizeof(buf),
            "{"
            "\"starting_mtm\":%.4f,"
            "\"final_mtm\":%.4f,"
            "\"total_pnl_usd\":%.4f,"
            "\"total_pnl_pct\":%.4f,"
            "\"final_cash\":%.4f,"
            "\"peak_mtm\":%.4f,"
            "\"trough_mtm\":%.4f,"
            "\"max_drawdown_usd\":%.4f,"
            "\"max_drawdown_pct\":%.4f,"
            "\"daily_sharpe_ann\":%.4f,"
            "\"daily_sharpe_ci_lo\":%.4f,"
            "\"daily_sharpe_ci_hi\":%.4f,"
            "\"daily_pnl_mean\":%.4f,"
            "\"daily_pnl_median\":%.4f,"
            "\"daily_pnl_min\":%.4f,"
            "\"daily_pnl_max\":%.4f,"
            "\"pct_days_positive\":%.2f,"
            "\"top_day_pnl_share_pct\":%.2f,"
            "\"days_sampled\":%zu,"
            "\"intents\":%zu,"
            "\"rejects\":%zu,"
            "\"fills\":%zu,"
            "\"fills_buy\":%zu,"
            "\"fills_sell\":%zu,"
            "\"total_fees_usd\":%.4f,"
            "\"total_funding_usd\":%.4f,"
            "\"total_notional_traded_usd\":%.4f,"
            "\"trades_observed\":%zu,"
            "\"book_updates_observed\":%zu,"
            "\"funding_events_observed\":%zu,"
            "\"residual_inventory\":[",
            starting_mtm_,
            mtm_,
            total_pnl_usd,
            total_pnl_pct,
            cash_,
            mtm_peak_,
            mtm_trough_,
            max_drawdown_usd_,
            starting_mtm_ != 0.0 ? 100.0 * max_drawdown_usd_ / starting_mtm_ : 0.0,
            sharpe,
            sharpe_ci_lo,
            sharpe_ci_hi,
            daily_pnl_mean,
            daily_pnl_med,
            daily_pnl_min,
            daily_pnl_max,
            pct_days_pos,
            top_day_share,
            daily_mtm_.size(),
            intents_total_,
            rejects_total_,
            fills_total_,
            fills_buy_,
            fills_sell_,
            total_fees_usd_,
            total_funding_usd_,
            total_notional_traded_,
            trade_events_,
            book_events_,
            funding_events_);
        std::string out(buf, n);
        for (std::size_t i = 0; i < kMaxMarkets; ++i) {
            if (i > 0) out += ",";
            char b2[64];
            std::snprintf(b2, sizeof(b2), "%lld", static_cast<long long>(inv_[i]));
            out += b2;
        }
        out += "],\"per_market_pnl\":[";
        // Per-market dollar PnL = realised (cash_per_mkt - fees + funding)
        // + unrealised (inv × current mid). Uses the same mid-fallback as
        // recompute_mtm so per-market sum reconciles with total_pnl_usd.
        for (std::size_t i = 0; i < kMaxMarkets; ++i) {
            if (i > 0) out += ",";
            double unreal = 0.0;
            if (inv_[i] != 0) {
                std::int64_t mid_v = 0;
                if (auto mid = books_[i].mid_ticks()) mid_v = mid->v;
                else if (last_mid_ticks_[i] != 0)      mid_v = last_mid_ticks_[i];
                if (mid_v != 0) {
                    const double tick = tick_per_market_[i] > 0.0
                        ? tick_per_market_[i] : tick_size_default_;
                    const double lot  = lot_per_market_ [i] > 0.0
                        ? lot_per_market_ [i] : lot_size_default_;
                    unreal = static_cast<double>(inv_[i])
                           * static_cast<double>(mid_v) * tick * lot;
                }
            }
            const double pnl = cash_per_mkt_[i] - fees_per_mkt_[i]
                             + funding_per_mkt_[i] + unreal;
            char b3[64];
            std::snprintf(b3, sizeof(b3), "%.4f", pnl);
            out += b3;
        }
        out += "],\"per_market_fills\":[";
        for (std::size_t i = 0; i < kMaxMarkets; ++i) {
            if (i > 0) out += ",";
            char b4[32];
            std::snprintf(b4, sizeof(b4), "%zu", fills_per_mkt_[i]);
            out += b4;
        }
        // Raw daily mtm samples so the caller can render an equity curve /
        // daily PnL bars without reverse-engineering them from the audit log.
        // One entry per UTC day the sim had any event on.
        out += "],\"daily_mtm\":[";
        for (std::size_t i = 0; i < daily_mtm_.size(); ++i) {
            if (i > 0) out += ",";
            char b5[32];
            std::snprintf(b5, sizeof(b5), "%.4f", daily_mtm_[i]);
            out += b5;
        }
        out += "],\"daily_notional\":[";
        for (std::size_t i = 0; i < daily_notional_.size(); ++i) {
            if (i > 0) out += ",";
            char b5b[32];
            std::snprintf(b5b, sizeof(b5b), "%.4f", daily_notional_[i]);
            out += b5b;
        }
        out += "],\"daily_day_idx\":[";
        for (std::size_t i = 0; i < daily_day_idx_.size(); ++i) {
            if (i > 0) out += ",";
            char b5c[32];
            std::snprintf(b5c, sizeof(b5c), "%lld", static_cast<long long>(daily_day_idx_[i]));
            out += b5c;
        }
        out += "],\"hour_mtm\":[";
        for (std::size_t i = 0; i < hour_mtm_.size(); ++i) {
            if (i > 0) out += ",";
            char hb[32]; std::snprintf(hb, sizeof(hb), "%.4f", hour_mtm_[i]); out += hb;
        }
        out += "],\"hour_notional\":[";
        for (std::size_t i = 0; i < hour_notional_.size(); ++i) {
            if (i > 0) out += ",";
            char hb[32]; std::snprintf(hb, sizeof(hb), "%.4f", hour_notional_[i]); out += hb;
        }
        out += "],\"hour_idx\":[";
        for (std::size_t i = 0; i < hour_idx_.size(); ++i) {
            if (i > 0) out += ",";
            char hb[32]; std::snprintf(hb, sizeof(hb), "%lld", static_cast<long long>(hour_idx_[i])); out += hb;
        }
        // Per-strategy realised PnL (cash - fees) and fill counts. For a
        // single-strategy run only index 0 is populated; for a portfolio
        // run, sid maps to the Portfolio sub-strategy slot.
        out += "],\"per_strategy_pnl\":[";
        for (std::size_t i = 0; i < kMaxStrategies; ++i) {
            if (i > 0) out += ",";
            char b6[64];
            std::snprintf(b6, sizeof(b6), "%.4f",
                cash_per_strategy_[i] - fees_per_strategy_[i]);
            out += b6;
        }
        out += "],\"per_strategy_fills\":[";
        for (std::size_t i = 0; i < kMaxStrategies; ++i) {
            if (i > 0) out += ",";
            char b7[32];
            std::snprintf(b7, sizeof(b7), "%zu", fills_per_strategy_[i]);
            out += b7;
        }
        out += "]}";
        return out;
    }

    // Public because the venue calls back into us with `on_event(...)`.
    void on_event(const Event& e) {
        // Fast event-ts read: avoids the std::visit in event_ts(). Indices
        // match core/event.hpp's variant ordering.
        const std::size_t idx = e.index();
        TsNs ts;
        switch (idx) {
            case 0: ts = std::get_if<Trade>(&e)->recv_ts; break;
            case 1: ts = std::get_if<BookDiff>(&e)->recv_ts; break;
            case 2: ts = std::get_if<BookSnapshot>(&e)->ts; break;
            case 3: ts = std::get_if<OpenInterest>(&e)->ts; break;
            case 4: ts = std::get_if<Funding>(&e)->ts; break;
            case 5: ts = std::get_if<MarkPrice>(&e)->ts; break;
            case 6: ts = std::get_if<Liquidation>(&e)->ts; break;
            case 7: ts = std::get_if<Fill>(&e)->ts; break;
            case 8: ts = std::get_if<Ack>(&e)->ts; break;
            default: ts = std::get_if<Tick>(&e)->ts; break;
        }
        if (first_event_ts_.v == 0 && ts.v != 0) first_event_ts_ = ts;
        last_ts_ = ts;

        // Daily mtm snapshot for Sharpe + DD analysis. One entry per UTC day.
        // Sampling on every event would balloon the vector; gating by day
        // change keeps memory under ~3KB per year of sim.
        const std::int64_t day_idx = ts.v / (86400LL * 1'000'000'000LL);
        if (day_idx != cur_day_) {
            if (cur_day_ != -1) {
                daily_mtm_.push_back(mtm_);
                daily_notional_.push_back(cur_day_notional_);
                daily_day_idx_.push_back(cur_day_);
                cur_day_notional_ = 0.0;
            }
            cur_day_ = day_idx;
        }
        // Hourly mtm + notional snapshot (UTC hour index) for time-of-day /
        // day-of-week studies. Same gating pattern as daily.
        const std::int64_t hour_idx = ts.v / (3600LL * 1'000'000'000LL);
        if (hour_idx != cur_hour_) {
            if (cur_hour_ != -1) {
                hour_mtm_.push_back(mtm_);
                hour_notional_.push_back(cur_hour_notional_);
                hour_idx_.push_back(cur_hour_);
                cur_hour_notional_ = 0.0;
            }
            cur_hour_ = hour_idx;
        }

        // Update internal state BEFORE the strategy sees it.
        switch (idx) {
            case 0: {  // Trade
                const Trade& ev = *std::get_if<Trade>(&e);
                if (ev.mkt.v < kMaxMarkets) {
                    last_md_ns_[ev.mkt.v] = ts.v;
                    // Mark-to-market fallback: when there is no L2 book (e.g.
                    // trades-only sim), recompute_mtm has no mid_ticks() to
                    // value inventory against. Use the last trade price as the
                    // mid fallback so held inventory IS marked. Harmless when a
                    // book exists since recompute_mtm prefers book mid.
                    last_mid_ticks_[ev.mkt.v] = ev.price.v;
                }
                ++trade_events_;
                if (ev.mkt.v < per_mkt_trades_.size())
                    ++per_mkt_trades_[ev.mkt.v];
                // Re-mark on every price-moving event so peak/trough/drawdown
                // capture intra-fill moves exactly (not just at the 1 Hz Tick
                // or at fills). recompute_mtm early-outs per flat market, so
                // this is near-free when holding no inventory. (Finding #1.)
                recompute_mtm();
                break;
            }
            case 1: {  // BookDiff
                const BookDiff& ev = *std::get_if<BookDiff>(&e);
                if (ev.mkt.v < kMaxMarkets) {
                    books_[ev.mkt.v].apply(ev);
                    last_md_ns_[ev.mkt.v] = ts.v;
                    if (auto mid = books_[ev.mkt.v].mid_ticks())
                        last_mid_ticks_[ev.mkt.v] = mid->v;
                    ++book_events_;
                    if (ev.mkt.v < per_mkt_books_.size())
                        ++per_mkt_books_[ev.mkt.v];
                    recompute_mtm();   // mark on price move (Finding #1)
                }
                break;
            }
            case 2: {  // BookSnapshot
                const BookSnapshot& ev = *std::get_if<BookSnapshot>(&e);
                if (ev.mkt.v < kMaxMarkets) {
                    books_[ev.mkt.v].apply(ev);
                    last_md_ns_[ev.mkt.v] = ts.v;
                    if (auto mid = books_[ev.mkt.v].mid_ticks())
                        last_mid_ticks_[ev.mkt.v] = mid->v;
                    ++book_events_;
                    if (ev.mkt.v < per_mkt_books_.size())
                        ++per_mkt_books_[ev.mkt.v];
                    recompute_mtm();   // mark on price move (Finding #1)
                }
                break;
            }
            case 3: ++oi_events_; break;       // OpenInterest
            case 4: {                            // Funding
                ++funding_events_;
                const Funding& fnd = *std::get_if<Funding>(&e);
                apply_funding(fnd);
                break;
            }
            case 5: {                           // MarkPrice
                const MarkPrice& ev = *std::get_if<MarkPrice>(&e);
                if (ev.mkt.v < kMaxMarkets) mark_px_ticks_[ev.mkt.v] = ev.price.v;
                break;
            }
            case 6: break;                      // Liquidation
            case 7: handle_fill(*std::get_if<Fill>(&e)); break;
            case 8: handle_ack(*std::get_if<Ack>(&e)); break;
            case 9:                               // Tick
                // Re-mark inventory to the latest mid on the venue's 1 Hz
                // heartbeat. Without this, mtm_ (and therefore peak/trough,
                // max-drawdown, the daily equity series, view.mtm() read by
                // strategy dd-gates, and the MaxDailyLoss risk check) only
                // refreshed on fills/funding — a position bleeding via price
                // moves between fills was invisible until the next fill. The
                // Tick clock fires on a deterministic cadence regardless of
                // fill density, so this is the single cheapest place to keep
                // the mark current. (Finding #1.)
                recompute_mtm();
                heartbeat_if_due(ts);
                break;
        }

        // Build the view AFTER state has been updated.
        auto view = make_view();

        // Capture-by-pointer keeps the lambda trivially copyable.
        auto self = this;
        struct Emitter {
            Poms* self;
            const Event* ev;
            void emit(const Action& a) noexcept { self->handle_action(a, *ev); }
        };
        Emitter emit{self, &e};
        strat_.on_event(e, emit, view);
    }

    // Read-only accessors (for tests).
    const S&              strategy()       const noexcept { return strat_; }
    bool                  warm()           const noexcept { return is_warm(); }
    std::size_t           submits_today()  const noexcept { return submits_today_; }
    std::size_t           rejects_today()  const noexcept { return rejects_today_; }
    double                cash()           const noexcept { return cash_; }
    double                mtm()            const noexcept { return mtm_; }
    Lots                  inventory(MarketId m) const noexcept {
        return Lots{m.v < kMaxMarkets ? inv_[m.v] : 0};
    }
    const Book&           book(MarketId m) const noexcept {
        return books_[m.v < kMaxMarkets ? m.v : 0];
    }

    // Tell POMS the quantisation for a specific market. Runner calls this
    // once per market right after constructing the Poms<>. Affects USD
    // sizing in strategies and notional bookkeeping in risk checks / the
    // mtm calc. If never called, falls back to tick_size_default_/lot_default_.
    void set_market_spec(MarketId m, double tick, double lot) noexcept {
        if (m.v >= kMaxMarkets) return;
        tick_per_market_[m.v] = tick;
        lot_per_market_[m.v]  = lot;
    }

    // Skip writing heartbeat lines to the audit log. Backtests don't need
    // them (the audit is the strategy log, not a liveness signal), and at
    // 1 Hz × N days they dominate write throughput.
    void disable_audit_heartbeats() noexcept { audit_heartbeats_disabled_ = true; }

    // Per-strategy accessors for the Portfolio allocator. Realised PnL only
    // (cash flows from fills − fees on that strategy's fills). Unrealised
    // PnL isn't split per-strategy because POMS doesn't know which strategy
    // owns which inventory once positions overlap (cross-strategy hedging
    // is a future concern).
    double realised_pnl_per_strategy(std::size_t sid) const noexcept {
        if (sid >= kMaxStrategies) return 0.0;
        return cash_per_strategy_[sid] - fees_per_strategy_[sid];
    }
    std::size_t fills_per_strategy(std::size_t sid) const noexcept {
        return sid < kMaxStrategies ? fills_per_strategy_[sid] : 0;
    }

    // -------- starting balances (called once at construction, before run) ----
    // The runner sets these from config so a backtest can open with non-zero
    // cash + non-zero positions, e.g. a portfolio rebalancing strategy that
    // starts holding 0.5 BTC + 10 ETH + $50k USD. mtm is recomputed on the
    // first book event that gives the market a mid; until then starting_mtm_
    // reflects cash only.
    void set_starting_cash(double cash_usd) noexcept {
        cash_         = cash_usd;
        starting_mtm_ = cash_usd;
        mtm_          = cash_usd;
        mtm_peak_     = cash_usd;
        mtm_trough_   = cash_usd;
    }
    void set_starting_position(MarketId m, Lots qty, double entry_px = 0.0) noexcept {
        if (m.v >= kMaxMarkets) return;
        inv_[m.v] = qty.v;
        // Live boot-seed: when reconciling against a real exchange position we
        // also book its cost basis into cash, so mtm reflects only the
        // unrealized PnL (mark vs entry) — not the full position notional as
        // phantom free profit (which would mis-drive the daily-mtm stop and the
        // pnl-size sizing). Spot-style: a long spends cash, a short receives it.
        // entry_px<=0 → inventory-only (preserves the sim --starting-positions
        // path, which seeds positions without a basis).
        if (entry_px > 0.0) {
            const double lot = lot_per_market_[m.v] > 0.0
                ? lot_per_market_[m.v] : lot_size_default_;
            cash_ -= static_cast<double>(qty.v) * entry_px * lot;
        }
    }

private:
    // ---------- view assembly ------------------------------------------------
    PomsView make_view() const noexcept {
        return PomsView{
            books_.data(), books_.size(),
            inv_.data(), last_md_ns_.data(),
            cash_, mtm_, starting_mtm_,
            submits_today_, notional_today_,
            tick_size_default_, lot_size_default_,
            tick_per_market_.data(), lot_per_market_.data(),
        };
    }

    // ---------- warm-up gate -------------------------------------------------
    bool is_warm() const noexcept {
        if (first_event_ts_.v == 0) return false;
        if (last_ts_.v - first_event_ts_.v < warm_spec_.startup_grace_ns)
            return false;
        if (trade_events_ < warm_spec_.min_trades) return false;
        if (book_events_  < warm_spec_.min_book_updates) return false;
        if (oi_events_    < warm_spec_.min_oi_updates) return false;
        if (funding_events_ < warm_spec_.min_funding) return false;
        for (std::size_t i = 0; i < per_mkt_books_.size(); ++i) {
            if (per_mkt_books_[i] < warm_spec_.min_book_updates_per_market[i])
                return false;
            if (per_mkt_trades_[i] < warm_spec_.min_trades_per_market[i])
                return false;
        }
        return true;
    }

    // ---------- action plumbing ---------------------------------------------
    void handle_action(const Action& a, const Event&) {
        const bool now_warm = is_warm();
        if (now_warm && !warm_logged_) {
            warm_logged_ = true;
            GB_LOG_INFO("poms",
                "WARM: %zu trades, %zu books, %zu OI, %zu funding — "
                "actions enabled",
                trade_events_, book_events_, oi_events_, funding_events_);
        }
        if (!now_warm) return;   // suppressed during warm-up
        std::visit([this](const auto& act) {
            using T = std::decay_t<decltype(act)>;
            if constexpr (std::is_same_v<T, OrderIntent>) handle_intent(act);
            else if constexpr (std::is_same_v<T, Cancel>) handle_cancel(act);
        }, a);
    }

    void handle_intent(const OrderIntent& i) {
        ++intents_total_;
        auto view = make_view();
        std::string reason;
        std::string_view rejecter;
        bool ok = std::apply([&](auto&... cs) -> bool {
            bool all = true;
            ([&] {
                if (!all) return;
                std::string r;
                if (!cs.check(i, view, r)) {
                    all = false;
                    reason = std::move(r);
                    rejecter = cs.name();
                }
            }(), ...);
            return all;
        }, checks_);

        if (!ok) {
            audit_->check_reject(rejecter, i, reason);
            ++rejects_today_;
            ++rejects_total_;
            GB_LOG_WARN("risk",
                "REJECT [%.*s]: mkt=%u %s %lld@%lld (cid=%u) — %s",
                static_cast<int>(rejecter.size()), rejecter.data(),
                i.mkt.v,
                (i.side == Side::Bid ? "BUY" : "SELL"),
                static_cast<long long>(i.qty.v),
                static_cast<long long>(i.price.v),
                i.client_id,
                reason.c_str());
            return;
        }
        ++submits_today_;
        audit_->submit(i);
        GB_LOG_DEBUG("order",
            "submit: mkt=%u %s %lld@%lld %s cid=%u",
            i.mkt.v,
            (i.side == Side::Bid ? "BUY" : "SELL"),
            static_cast<long long>(i.qty.v),
            static_cast<long long>(i.price.v),
            (i.type == OrderType::Market ? "MKT" : "LMT"),
            i.client_id);
        venue_->submit(Action{i});
    }

    void handle_cancel(const Cancel& c) {
        venue_->submit(Action{c});
    }

    // ---------- lifecycle bookkeeping ---------------------------------------
    void handle_fill(const Fill& f) {
        const double tick = (f.mkt.v < kMaxMarkets && tick_per_market_[f.mkt.v] > 0.0)
                              ? tick_per_market_[f.mkt.v] : tick_size_default_;
        const double lot  = (f.mkt.v < kMaxMarkets && lot_per_market_ [f.mkt.v] > 0.0)
                              ? lot_per_market_ [f.mkt.v] : lot_size_default_;
        const double notional =
            static_cast<double>(f.price.v) * tick
          * static_cast<double>(f.qty.v)   * lot;
        if (f.side == Side::Bid) {
            cash_ -= notional;
            if (f.mkt.v < kMaxMarkets) {
                inv_[f.mkt.v] += f.qty.v;
                cash_per_mkt_[f.mkt.v] -= notional;
            }
            ++fills_buy_;
        } else {
            cash_ += notional;
            if (f.mkt.v < kMaxMarkets) {
                inv_[f.mkt.v] -= f.qty.v;
                cash_per_mkt_[f.mkt.v] += notional;
            }
            ++fills_sell_;
        }
        cash_           -= f.fee_usd;
        notional_today_ += notional;
        ++fills_total_;
        total_fees_usd_ += f.fee_usd;
        total_notional_traded_ += notional;
        cur_day_notional_      += notional;
        cur_hour_notional_     += notional;
        if (f.mkt.v < kMaxMarkets) {
            fees_per_mkt_[f.mkt.v] += f.fee_usd;
            ++fills_per_mkt_[f.mkt.v];
        }
        // Per-strategy attribution: decode strategy id from the upper byte
        // of client_id (see PortfolioEmitter in strategies/portfolio.hpp).
        // Untagged client_ids (single-strategy runs) have sid=0 and the
        // attribution still works — strategy 0 sums everything.
        const std::uint8_t sid = static_cast<std::uint8_t>(f.client_id >> 24);
        if (sid < kMaxStrategies) {
            cash_per_strategy_[sid] += (f.side == Side::Bid) ? -notional : +notional;
            fees_per_strategy_[sid] += f.fee_usd;
            ++fills_per_strategy_[sid];
        }
        recompute_mtm();
        audit_->fill(f);
        GB_LOG_INFO("order",
            "fill: mkt=%u %s %lld@%lld cid=%u fee=$%.4f | inv=%lld cash=$%.2f mtm=$%.2f",
            f.mkt.v,
            (f.side == Side::Bid ? "BUY" : "SELL"),
            static_cast<long long>(f.qty.v),
            static_cast<long long>(f.price.v),
            f.client_id, f.fee_usd,
            static_cast<long long>(f.mkt.v < kMaxMarkets ? inv_[f.mkt.v] : 0),
            cash_, mtm_);

        auto view = make_view();
        std::apply([&](auto&... cs) {
            (cs.on_fill(f, view), ...);
        }, checks_);
    }

    void handle_ack(const Ack& a) {
        audit_->ack(a);
        const char* st = "?";
        switch (a.state) {
            case AckState::Pending: st = "PENDING"; break;
            case AckState::Resting: st = "RESTING"; break;
            case AckState::Filled:  st = "FILLED";  break;
            case AckState::Done:    st = "DONE";    break;
            case AckState::Cancel:  st = "CANCEL";  break;
            case AckState::Reject:  st = "REJECT";  break;
        }
        GB_LOG_DEBUG("order",
            "ack: mkt=%u oid=%llu cid=%u state=%s reason=%u",
            a.mkt.v,
            static_cast<unsigned long long>(a.oid.v),
            a.client_id, st, static_cast<unsigned>(a.reason));
        auto view = make_view();
        std::apply([&](auto&... cs) {
            (cs.on_ack(a, view), ...);
        }, checks_);
    }

    // Apply a Funding payment for `fnd.mkt`. Convention (Binance perp):
    //   payment = position_usd × rate    (longs pay when rate>0)
    //   cash -= payment                  (negative payment = received)
    // Uses mark_price if known, else falls back to current best-mid. If
    // there's no inventory on this market the event is a no-op.
    void apply_funding(const Funding& fnd) noexcept {
        if (fnd.mkt.v >= kMaxMarkets) return;
        const std::int64_t inv = inv_[fnd.mkt.v];
        if (inv == 0) return;
        std::int64_t px_ticks = mark_px_ticks_[fnd.mkt.v];
        if (px_ticks == 0) {
            const auto mid = books_[fnd.mkt.v].mid_ticks();
            if (!mid) return;          // no price reference yet
            px_ticks = mid->v;
        }
        const double tick = tick_per_market_[fnd.mkt.v] > 0.0
            ? tick_per_market_[fnd.mkt.v] : tick_size_default_;
        const double lot  = lot_per_market_ [fnd.mkt.v] > 0.0
            ? lot_per_market_ [fnd.mkt.v] : lot_size_default_;
        const double position_usd =
            static_cast<double>(inv) * static_cast<double>(px_ticks) * tick * lot;
        const double payment = position_usd * fnd.rate;     // signed
        cash_                 -= payment;
        total_funding_usd_    -= payment;                    // positive = received
        funding_per_mkt_[fnd.mkt.v] -= payment;
        recompute_mtm();
        GB_LOG_DEBUG("funding",
            "mkt=%u rate=%.6f inv=%lld px=%lld pos_usd=%.2f payment=%.4f cash=%.2f",
            fnd.mkt.v, fnd.rate,
            static_cast<long long>(inv), static_cast<long long>(px_ticks),
            position_usd, payment, cash_);
    }

    void recompute_mtm() noexcept {
        double m = cash_;
        for (std::size_t i = 0; i < kMaxMarkets; ++i) {
            if (inv_[i] == 0) continue;
            // Prefer the live book mid; fall back to last-known cached mid
            // (covers the EOD synth-book-empty case at end of sim).
            std::int64_t mid_v = 0;
            if (auto mid = books_[i].mid_ticks()) mid_v = mid->v;
            else if (last_mid_ticks_[i] != 0)      mid_v = last_mid_ticks_[i];
            else continue;
            const double tick = tick_per_market_[i] > 0.0
                ? tick_per_market_[i] : tick_size_default_;
            const double lot  = lot_per_market_ [i] > 0.0
                ? lot_per_market_ [i] : lot_size_default_;
            m += static_cast<double>(inv_[i])
               * static_cast<double>(mid_v) * tick * lot;
        }
        mtm_ = m;
        // Running peak / drawdown. Initialise both to first observed mtm
        // when we haven't seen anything yet (covers the no-starting-cash path).
        if (!mtm_extrema_inited_) {
            mtm_peak_   = mtm_;
            mtm_trough_ = mtm_;
            mtm_extrema_inited_ = true;
        }
        if (mtm_ > mtm_peak_)   mtm_peak_   = mtm_;
        if (mtm_ < mtm_trough_) mtm_trough_ = mtm_;
        const double dd = mtm_peak_ - mtm_;
        if (dd > max_drawdown_usd_) max_drawdown_usd_ = dd;
    }

    void heartbeat_if_due(TsNs ts) {
        if (audit_heartbeats_disabled_) return;
        if (ts.v - last_hb_ts_.v < kHeartbeatNs) return;
        last_hb_ts_ = ts;
        std::int64_t total_inv = 0;
        for (std::size_t i = 0; i < kMaxMarkets; ++i) total_inv += inv_[i];
        audit_->heartbeat(ts, total_inv, cash_, mtm_);
    }

    // ---------- members -----------------------------------------------------
    V*                                       venue_;
    S                                        strat_;
    AuditLog*                                audit_;
    std::tuple<C...>                         checks_;
    WarmupSpec                               warm_spec_;

    std::array<Book,          kMaxMarkets>   books_{};
    std::array<std::int64_t,  kMaxMarkets>   inv_{};
    // last_md_ / mark_px_ stored as raw int64 to sidestep std::array<TsNs,N>{}
    // hitting the strong-type explicit-ctor + value-init wall on Apple Clang.
    // Surface accessors wrap with TsNs / Ticks.
    std::array<std::int64_t,  kMaxMarkets>   last_md_ns_{};
    std::array<std::int64_t,  kMaxMarkets>   mark_px_ticks_{};
    // Sticky last-known mid (in ticks). avg-book mode emits a final qty=0
    // delete pair per day so the per-day .gbn files are self-contained;
    // at end-of-sim that leaves the books_ map empty so mid_ticks() returns
    // nullopt and unrealised PnL would silently zero out. Cache the last
    // non-empty mid here and use it as the fallback in mtm + summary calcs.
    std::array<std::int64_t,  kMaxMarkets>   last_mid_ticks_{};
    std::array<std::size_t,   kMaxMarkets>   per_mkt_books_{};
    std::array<std::size_t,   kMaxMarkets>   per_mkt_trades_{};
    // Per-market quantisation; 0.0 means "use the default". Filled in by
    // the runner via set_market_spec() right after construction.
    std::array<double,        kMaxMarkets>   tick_per_market_{};
    std::array<double,        kMaxMarkets>   lot_per_market_{};

    TsNs        first_event_ts_{0};
    TsNs        last_ts_{0};
    TsNs        last_hb_ts_{0};
    std::size_t trade_events_   = 0;
    std::size_t book_events_    = 0;
    std::size_t oi_events_      = 0;
    std::size_t funding_events_ = 0;
    double      cash_           = 0.0;
    double      mtm_            = 0.0;
    double      starting_mtm_   = 0.0;
    std::size_t submits_today_  = 0;
    std::size_t rejects_today_  = 0;
    double      notional_today_ = 0.0;
    bool        warm_logged_    = false;
    bool        audit_heartbeats_disabled_ = false;

    // -------- end-of-run summary metrics -------------------------------------
    // Accumulated alongside the regular state so generating the summary at
    // end of run is O(1). For deep strategy A/B (with/without feature X)
    // these stats are the comparison surface.
    std::size_t fills_total_      = 0;          // every Fill processed
    std::size_t fills_buy_        = 0;
    std::size_t fills_sell_       = 0;
    std::size_t intents_total_    = 0;          // every OrderIntent seen
    std::size_t rejects_total_    = 0;          // every reject Ack
    double      total_fees_usd_   = 0.0;        // sum of f.fee_usd on every Fill
    double      total_funding_usd_= 0.0;        // signed; positive = received
    double      total_notional_traded_ = 0.0;   // |fills|, in USD
    // Per-market attribution — the answer to "is this strategy carried by 1-2
    // assets or broad-based?". cash_per_mkt = (sell_notional - buy_notional)
    // for that market, MINUS fees on that market, PLUS funding received on it.
    // Final PnL per market = cash_per_mkt + inv × current_mid (unrealised).
    std::array<double,        kMaxMarkets>   cash_per_mkt_{};
    std::array<double,        kMaxMarkets>   fees_per_mkt_{};
    std::array<double,        kMaxMarkets>   funding_per_mkt_{};
    std::array<std::size_t,   kMaxMarkets>   fills_per_mkt_{};
    // Per-STRATEGY attribution — used by the Portfolio allocator. Strategy
    // id is encoded by the PortfolioEmitter in the upper byte of client_id
    // (see strategies/portfolio.hpp). For single-strategy runs every client_id
    // has sid=0, so per_strategy_[0] sums everything.
    static constexpr std::size_t kMaxStrategies = 16;
    std::array<double,      kMaxStrategies>  cash_per_strategy_{};
    std::array<double,      kMaxStrategies>  fees_per_strategy_{};
    std::array<std::size_t, kMaxStrategies>  fills_per_strategy_{};
    // Realised PnL per strategy = cash + funding − fees. Funding per
    // strategy isn't tracked yet (Funding events don't carry a client_id
    // to attribute against) — funding payment goes into the global cash_
    // bucket. Acceptable approximation for now since most strategies hold
    // for << 8h and pay near-zero funding.
    double      mtm_peak_         = 0.0;        // running max
    double      mtm_trough_       = 0.0;        // running min (drawdown floor)
    double      max_drawdown_usd_ = 0.0;        // worst peak-to-trough so far
    bool        mtm_extrema_inited_ = false;    // one-shot init on first mtm sample
    // Daily mtm samples for Sharpe. Indexed by floor(ts / 1 day); writes
    // happen on the first event of each new day. ~365 entries for 1y of sim.
    std::int64_t cur_day_         = -1;
    double       cur_day_notional_ = 0.0;
    std::vector<double> daily_mtm_;
    std::vector<double> daily_notional_;   // traded USD per UTC day (parallel to daily_mtm_)
    std::vector<std::int64_t> daily_day_idx_;  // UTC day index per entry (for dating)
    bool         daily_finalized_ = false;     // final-day push guard for summary_json
    std::int64_t cur_hour_         = -1;
    double       cur_hour_notional_ = 0.0;
    std::vector<double> hour_mtm_;
    std::vector<double> hour_notional_;
    std::vector<std::int64_t> hour_idx_;       // UTC hour index per entry

    // Default tick/lot used when computing mtm + notional. The runner is
    // expected to set these per the market table; default 1.0/1.0 matches
    // tests that use pure-tick price space.
public:
    double tick_size_default_ = 1.0;
    double lot_size_default_  = 1.0;
};

// Free-function factory keeps the call site readable.
template <class V, class S, class... C>
Poms<V, S, C...> make_poms(V& v, S s, AuditLog& a, C... cs) {
    return Poms<V, S, C...>(v, std::move(s), a, std::move(cs)...);
}

} // namespace gb
