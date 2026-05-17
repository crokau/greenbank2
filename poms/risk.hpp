// greenbank2/poms/risk.hpp — independent RiskCheck primitives.
//
// One struct per concern. Each provides:
//   * static name()                                           — for audit log
//   * check(intent, view, reason)  -> bool                    — gate
//   * on_fill(fill, view)                                     — bookkeeping
//   * on_ack(ack, view)                                       — bookkeeping
//
// They are zero-cost: POMS folds across std::tuple<Checks...> with `(... && c)`
// short-circuit. Adding a new check is a new struct, no central registry.
//
// The `PomsView` interface they consume is declared in poms/poms.hpp. We
// forward-declare it here and dereference at the call site through templates
// so this header doesn't need to pull in the full POMS template.
#pragma once

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <string>
#include <string_view>

#include "../core/action.hpp"
#include "../core/types.hpp"

namespace gb {

// Risk-check methods are templated on the View type — they accept any duck-
// typed struct exposing book(MarketId), inventory(MarketId), last_md_ts(MarketId),
// mtm(), starting_mtm(), fill_usd(Fill). The production view is gb::PomsView
// (see poms/poms.hpp); tests use a lightweight stub.
namespace risk {

// ---------------------------------------------------------------------------
// KillSwitch — file-existence kill. If the file at `path` exists, every
// outbound intent is rejected. Ops engages it by `touch /tmp/greenbank.kill`.
// ---------------------------------------------------------------------------
struct KillSwitch {
    std::string path;

    static constexpr std::string_view name() noexcept { return "kill_switch"; }

    template <class View>
    bool check(const OrderIntent&, const View&, std::string& why) const {
        std::error_code ec;
        if (std::filesystem::exists(path, ec)) {
            why = "kill file present: " + path;
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MaxPosition — per-market absolute inventory cap (lots).
// ---------------------------------------------------------------------------
struct MaxPosition {
    Lots cap{};

    static constexpr std::string_view name() noexcept { return "max_position"; }

    template <class View>
    bool check(const OrderIntent& i, const View& v, std::string& why) const {
        const std::int64_t signed_qty = (i.side == Side::Bid) ? +i.qty.v : -i.qty.v;
        const std::int64_t cur = v.inventory(i.mkt).v;
        const std::int64_t after = cur + signed_qty;
        if (std::abs(after) > cap.v) {
            why = "would exceed max position (" + std::to_string(cap.v) + ")";
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MaxNotionalToday — cumulative session notional cap (USD), tracked from fills.
// ---------------------------------------------------------------------------
struct MaxNotionalToday {
    double cap_usd = 0.0;
    double cum_usd = 0.0;

    static constexpr std::string_view name() noexcept { return "max_notional_today"; }

    template <class View>
    bool check(const OrderIntent&, const View&, std::string& why) const {
        if (cum_usd >= cap_usd) {
            why = "notional cap reached";
            return false;
        }
        return true;
    }
    template <class View>
    void on_fill(const Fill& f, const View& v) noexcept {
        // |price × qty × tick × lot|. We don't have tick/lot per-market in the
        // view (it isn't observable to a risk check), so we use the view's
        // helper that returns USD for a fill.
        cum_usd += std::abs(v.fill_usd(f));
    }
    template <class View> void on_ack(const Ack&, const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MaxDailyLoss — mtm drawdown cap (USD); tracked from fills + view's mtm.
// ---------------------------------------------------------------------------
struct MaxDailyLoss {
    double cap_usd = 0.0;

    static constexpr std::string_view name() noexcept { return "max_daily_loss"; }

    template <class View>
    bool check(const OrderIntent&, const View& v, std::string& why) const {
        const double loss = -(v.mtm() - v.starting_mtm());
        if (loss >= cap_usd) {
            why = "daily-loss cap reached";
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MaxOrderRate — sliding 1s window of submit-attempt timestamps.
// ---------------------------------------------------------------------------
struct MaxOrderRate {
    std::size_t per_sec = 0;
    static constexpr std::int64_t kOneSecNs = 1'000'000'000LL;

    mutable std::deque<std::int64_t> recent_{};

    static constexpr std::string_view name() noexcept { return "max_order_rate"; }

    template <class View>
    bool check(const OrderIntent& i, const View&, std::string& why) const {
        const std::int64_t now = i.ts.v;
        while (!recent_.empty() && recent_.front() + kOneSecNs < now)
            recent_.pop_front();
        if (recent_.size() >= per_sec) {
            why = "order rate cap reached";
            return false;
        }
        recent_.push_back(now);
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MaxOrdersPerSession — hard count of submitted intents this session.
// ---------------------------------------------------------------------------
struct MaxOrdersPerSession {
    std::size_t cap = 0;
    std::size_t cur = 0;

    static constexpr std::string_view name() noexcept { return "max_orders_per_session"; }

    template <class View>
    bool check(const OrderIntent&, const View&, std::string& why) const {
        if (cur >= cap) {
            why = "session order count cap reached";
            return false;
        }
        ++const_cast<std::size_t&>(cur);
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MaxSpreadTicks — reject if the touch is wider than N ticks.
// ---------------------------------------------------------------------------
struct MaxSpreadTicks {
    std::int64_t cap = 0;

    static constexpr std::string_view name() noexcept { return "max_spread_ticks"; }

    template <class View>
    bool check(const OrderIntent& i, const View& v, std::string& why) const {
        const auto& b = v.book(i.mkt);
        auto bb = b.best_bid(); auto ba = b.best_ask();
        if (!bb || !ba) {
            why = "book one-sided or empty";
            return false;
        }
        const std::int64_t spread = ba->v - bb->v;
        if (spread > cap) {
            why = "spread exceeds cap (" + std::to_string(spread) + " > " +
                  std::to_string(cap) + ")";
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// PriceDeviation — reject limit prices > N bps from mid.
// Market orders are not checked here (slip_cap_bps covers that downstream).
// ---------------------------------------------------------------------------
struct PriceDeviation {
    double bps = 0.0;

    static constexpr std::string_view name() noexcept { return "price_deviation"; }

    template <class View>
    bool check(const OrderIntent& i, const View& v, std::string& why) const {
        if (i.type != OrderType::Limit) return true;
        const auto& b = v.book(i.mkt);
        auto mid = b.mid_ticks();
        if (!mid) {
            why = "no mid available";
            return false;
        }
        const double dev_bps =
            std::abs(static_cast<double>(i.price.v - mid->v)) /
            std::max(1.0, static_cast<double>(mid->v)) * 1e4;
        if (dev_bps > bps) {
            why = "limit price deviation exceeds cap";
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// SignalStaleness — reject when last MD on this market is older than `max_ns`.
// ---------------------------------------------------------------------------
struct SignalStaleness {
    std::int64_t max_ns = 0;

    static constexpr std::string_view name() noexcept { return "signal_staleness"; }

    template <class View>
    bool check(const OrderIntent& i, const View& v, std::string& why) const {
        const TsNs last = v.last_md_ts(i.mkt);
        if (last.v == 0) {
            why = "no MD observed yet";
            return false;
        }
        if (i.ts.v - last.v > max_ns) {
            why = "MD is stale";
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

// ---------------------------------------------------------------------------
// MarketState — reject if the order's market book is empty / one-sided.
// ---------------------------------------------------------------------------
struct MarketState {
    static constexpr std::string_view name() noexcept { return "market_state"; }

    template <class View>
    bool check(const OrderIntent& i, const View& v, std::string& why) const {
        const auto& b = v.book(i.mkt);
        if (!b.best_bid() || !b.best_ask()) {
            why = "book one-sided or empty";
            return false;
        }
        return true;
    }
    template <class View> void on_fill(const Fill&, const View&) noexcept {}
    template <class View> void on_ack (const Ack&,  const View&) noexcept {}
};

} // namespace risk
} // namespace gb
