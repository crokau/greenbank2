// greenbank2/core/book.hpp — integer-tick L2 book primitive.
//
// std::map<Ticks, Lots> per side. Diffs upsert / delete; snapshots reset.
// Critically: a diff NEVER aggressively uncrosses the opposite side. v1's
// `uncross_other_side` was a misguided workaround for missing Tardis delete
// events; in v2 we trust the venue's stream — if it's crossed we render it
// crossed and let the strategy / matcher reason about it. Only a
// BookSnapshot resets state.
#pragma once

#include <map>
#include <optional>

#include "event.hpp"
#include "types.hpp"

namespace gb {

class Book {
public:
    void apply(const BookDiff& d) noexcept {
        auto& side = (d.side == Side::Bid) ? bids_ : asks_;
        const bool was_top = !side.empty() &&
            ((d.side == Side::Bid)
                ? d.price.v == side.rbegin()->first.v
                : d.price.v == side.begin()->first.v);
        if (d.qty.v == 0) {
            side.erase(d.price);
        } else {
            side[d.price] = d.qty;
        }
        // Refresh top-of-book cache. Only re-read the map when the top
        // could have changed: top-level mutated, side empty, or new price
        // is better than the current cached top.
        if (was_top || side.empty() || side.size() == 1) {
            refresh_top(d.side);
        } else if (d.qty.v != 0) {
            // New non-top level — only update top if it's now better.
            if (d.side == Side::Bid) {
                if (d.price.v > top_bid_px_.v) {
                    top_bid_px_ = d.price; top_bid_qty_ = d.qty; have_bid_ = true;
                }
            } else {
                if (d.price.v < top_ask_px_.v || !have_ask_) {
                    top_ask_px_ = d.price; top_ask_qty_ = d.qty; have_ask_ = true;
                }
            }
        }
    }

    void apply(const BookSnapshot& s) {
        bids_.clear();
        asks_.clear();
        for (const auto& l : s.bids) {
            if (l.qty.v != 0) bids_[l.price] = l.qty;
        }
        for (const auto& l : s.asks) {
            if (l.qty.v != 0) asks_[l.price] = l.qty;
        }
        refresh_top(Side::Bid);
        refresh_top(Side::Ask);
    }

    std::optional<Ticks> best_bid() const noexcept {
        return have_bid_ ? std::optional<Ticks>{top_bid_px_} : std::nullopt;
    }
    std::optional<Ticks> best_ask() const noexcept {
        return have_ask_ ? std::optional<Ticks>{top_ask_px_} : std::nullopt;
    }
    std::optional<Ticks> mid_ticks() const noexcept {
        if (!have_bid_ || !have_ask_) return std::nullopt;
        return Ticks{(top_bid_px_.v + top_ask_px_.v) / 2};
    }

    Lots qty_at(Side s, Ticks p) const noexcept {
        if (s == Side::Bid && have_bid_ && p.v == top_bid_px_.v) return top_bid_qty_;
        if (s == Side::Ask && have_ask_ && p.v == top_ask_px_.v) return top_ask_qty_;
        const auto& side = (s == Side::Bid) ? bids_ : asks_;
        auto it = side.find(p);
        return (it == side.end()) ? Lots{0} : it->second;
    }

    const std::map<Ticks, Lots>& bids() const noexcept { return bids_; }
    const std::map<Ticks, Lots>& asks() const noexcept { return asks_; }

    bool empty() const noexcept { return bids_.empty() && asks_.empty(); }
    void clear() noexcept {
        bids_.clear(); asks_.clear();
        have_bid_ = have_ask_ = false;
    }

private:
    // Recompute the cached top for one side from the underlying map. O(1)
    // (rbegin/begin on std::map) but still a tree walk; we avoid calling
    // this on every BookDiff by tracking whether the top could have changed.
    void refresh_top(Side s) noexcept {
        if (s == Side::Bid) {
            if (bids_.empty()) { have_bid_ = false; }
            else { auto it = bids_.rbegin();
                   top_bid_px_ = it->first; top_bid_qty_ = it->second;
                   have_bid_ = true; }
        } else {
            if (asks_.empty()) { have_ask_ = false; }
            else { auto it = asks_.begin();
                   top_ask_px_ = it->first; top_ask_qty_ = it->second;
                   have_ask_ = true; }
        }
    }

    std::map<Ticks, Lots> bids_;   // ascending; best is rbegin()
    std::map<Ticks, Lots> asks_;   // ascending; best is begin()
    // Top-of-book cache. Read on every best_bid/best_ask/mid_ticks call from
    // the strategy / matcher / RealizedVol — hits 5-10M times/sec on a busy
    // backtest. std::map::rbegin()/begin() is O(1) amortised but does tree
    // pointer-chasing; reading these scalars is one cache line.
    Ticks top_bid_px_{0};
    Lots  top_bid_qty_{0};
    Ticks top_ask_px_{0};
    Lots  top_ask_qty_{0};
    bool  have_bid_ = false;
    bool  have_ask_ = false;
};

} // namespace gb
