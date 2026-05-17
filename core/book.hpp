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
        if (d.qty.v == 0) {
            side.erase(d.price);
        } else {
            side[d.price] = d.qty;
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
    }

    std::optional<Ticks> best_bid() const noexcept {
        if (bids_.empty()) return std::nullopt;
        return bids_.rbegin()->first;
    }
    std::optional<Ticks> best_ask() const noexcept {
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->first;
    }
    std::optional<Ticks> mid_ticks() const noexcept {
        auto b = best_bid(); auto a = best_ask();
        if (!b || !a) return std::nullopt;
        return Ticks{(b->v + a->v) / 2};
    }

    Lots qty_at(Side s, Ticks p) const noexcept {
        const auto& side = (s == Side::Bid) ? bids_ : asks_;
        auto it = side.find(p);
        return (it == side.end()) ? Lots{0} : it->second;
    }

    const std::map<Ticks, Lots>& bids() const noexcept { return bids_; }
    const std::map<Ticks, Lots>& asks() const noexcept { return asks_; }

    bool empty() const noexcept { return bids_.empty() && asks_.empty(); }
    void clear() noexcept { bids_.clear(); asks_.clear(); }

private:
    std::map<Ticks, Lots> bids_;   // ascending; best is rbegin()
    std::map<Ticks, Lots> asks_;   // ascending; best is begin()
};

} // namespace gb
