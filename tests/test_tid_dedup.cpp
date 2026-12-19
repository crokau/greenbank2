// tests/test_tid_dedup.cpp — bounded-LRU trade-id dedup behaviour.
#include "../core/util/tid_dedup.hpp"
#include "test_harness.hpp"

using gb::util::TidDedup;

void run_tid_dedup() {
    // ---------- 1. First time is novel, second time is a dup
    {
        TidDedup d(8);
        GB_REQUIRE(d.note(123));
        GB_REQUIRE(!d.note(123));
        GB_REQUIRE(d.note(124));
        GB_REQUIRE(!d.note(124));
    }
    // ---------- 2. tid==0 is the "unknown" sentinel; never dedup'd
    {
        TidDedup d(8);
        GB_REQUIRE(d.note(0));
        GB_REQUIRE(d.note(0));
        GB_REQUIRE(d.note(0));
        GB_REQUIRE_EQ(d.size(), 0u);   // 0 never recorded
    }
    // ---------- 3. Capacity wraps: after cap inserts the oldest is evicted
    {
        TidDedup d(4);
        for (std::uint64_t i = 1; i <= 4; ++i) GB_REQUIRE(d.note(i));
        GB_REQUIRE_EQ(d.size(), 4u);
        // 5th insertion evicts the oldest (tid=1)
        GB_REQUIRE(d.note(5));
        GB_REQUIRE_EQ(d.size(), 4u);
        // 1 is no longer remembered, so it's "novel" again
        GB_REQUIRE(d.note(1));
        // 2..5 are still remembered as dups (2 was the oldest after step 1
        // was re-inserted; now 2 evicted in turn)
        GB_REQUIRE(!d.note(3));
        GB_REQUIRE(!d.note(4));
        GB_REQUIRE(!d.note(5));
    }
    // ---------- 4. Specific WS-reconnect pattern from 2026-06-04:
    // 100 distinct tids, then a burst of the same 100 replayed — all
    // 100 replays must drop.
    {
        TidDedup d(8192);
        for (std::uint64_t i = 1000; i < 1100; ++i) GB_REQUIRE(d.note(i));
        GB_REQUIRE_EQ(d.size(), 100u);
        for (std::uint64_t i = 1000; i < 1100; ++i) GB_REQUIRE(!d.note(i));
        GB_REQUIRE_EQ(d.size(), 100u);
    }
    // ---------- 5. Cap=1 sanity: any insertion evicts the prior one
    {
        TidDedup d(1);
        GB_REQUIRE(d.note(7));
        GB_REQUIRE(!d.note(7));
        GB_REQUIRE(d.note(8));
        GB_REQUIRE(d.note(7));   // 7 was evicted by 8
    }
}
