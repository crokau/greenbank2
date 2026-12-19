// core/util/tid_dedup.hpp — bounded LRU dedup of exchange trade ids.
//
// Used by:
//   - venue/hl_native_md.cpp   to drop trades that HL replays after WS
//                              reconnect (~100 dup tids per market per
//                              day on 2026-06-04).
//   - tools/ingest/             to defend against Tardis CSV containing
//                              duplicated rows.
//
// Not thread-safe. Single-producer (the WS dispatch loop, or the ingest
// streaming reader). Cap chosen far above any realistic reconnect-replay
// window — 8K entries comfortably exceeds a minute of trade history at
// HL builder-dex rates of ≤1 trade/sec/market.
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace gb::util {

class TidDedup {
public:
    explicit TidDedup(std::size_t cap = 8192) : cap_(cap == 0 ? 1 : cap) {
        ring_.reserve(cap_);
    }

    // Returns true iff this `tid` is novel (in which case it is now
    // recorded as seen). Returns false on a recently-seen tid; callers
    // should drop the corresponding trade event.
    //
    // tid == 0 is treated as a missing/unknown sentinel and never dedup'd
    // (always returns true) — HL emits 0 for some ws frame edge cases.
    bool note(std::uint64_t tid) {
        if (tid == 0) return true;
        if (seen_.find(tid) != seen_.end()) return false;
        if (ring_.size() < cap_) {
            ring_.push_back(tid);
        } else {
            seen_.erase(ring_[head_]);
            ring_[head_] = tid;
            head_ = (head_ + 1) % cap_;
        }
        seen_.insert(tid);
        return true;
    }

    std::size_t size() const noexcept { return seen_.size(); }
    std::size_t capacity() const noexcept { return cap_; }

private:
    std::size_t cap_;
    std::size_t head_ = 0;
    std::vector<std::uint64_t>        ring_;
    std::unordered_set<std::uint64_t> seen_;
};

} // namespace gb::util
