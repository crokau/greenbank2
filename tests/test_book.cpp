// tests/test_book.cpp — apply diffs, snapshots, best_bid/ask/mid, no-uncross.
#include "../core/book.hpp"
#include "test_harness.hpp"

using namespace gb;

void run_book() {
    {
        Book b;
        GB_REQUIRE(b.empty());
        GB_REQUIRE(!b.best_bid().has_value());
        GB_REQUIRE(!b.mid_ticks().has_value());
    }
    {
        Book b;
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{99}, Lots{5}});
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{101}, Lots{4}});
        GB_REQUIRE_EQ(b.best_bid()->v, 99);
        GB_REQUIRE_EQ(b.best_ask()->v, 101);
        GB_REQUIRE_EQ(b.mid_ticks()->v, 100);
    }
    {
        // Multi-level book.
        Book b;
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{98}, Lots{1}});
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{99}, Lots{2}});
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{101}, Lots{3}});
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{102}, Lots{4}});
        GB_REQUIRE_EQ(b.best_bid()->v, 99);
        GB_REQUIRE_EQ(b.best_ask()->v, 101);
        // Delete the top bid.
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{99}, Lots{0}});
        GB_REQUIRE_EQ(b.best_bid()->v, 98);
    }
    {
        // No-uncross semantics: writing a bid >= ask does NOT delete the ask.
        // v1's `uncross_other_side` was a misguided workaround; v2 trusts the
        // stream and lets the strategy observe the crossed state.
        Book b;
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{100}, Lots{1}});
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{101}, Lots{1}});
        GB_REQUIRE_EQ(b.best_bid()->v, 101);
        GB_REQUIRE_EQ(b.best_ask()->v, 100);   // still present
    }
    {
        // Snapshot resets state.
        Book b;
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{50}, Lots{1}});
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{60}, Lots{1}});
        BookSnapshot snap;
        snap.ts = TsNs{1};
        snap.mkt = MarketId{0};
        snap.bids.push_back({Ticks{200}, Lots{2}});
        snap.asks.push_back({Ticks{210}, Lots{2}});
        b.apply(snap);
        GB_REQUIRE_EQ(b.best_bid()->v, 200);
        GB_REQUIRE_EQ(b.best_ask()->v, 210);
        GB_REQUIRE_EQ(b.bids().size(), 1u);
        GB_REQUIRE_EQ(b.asks().size(), 1u);
    }
    {
        // qty_at lookup.
        Book b;
        b.apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{99}, Lots{42}});
        GB_REQUIRE_EQ(b.qty_at(Side::Bid, Ticks{99}).v, 42);
        GB_REQUIRE_EQ(b.qty_at(Side::Ask, Ticks{99}).v, 0);
    }
}
