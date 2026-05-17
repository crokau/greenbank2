// greenbank2/venue/mock_venue.hpp — test-only Venue.
//
// Inject Events by populating `events`. Captured Actions go into
// `captured`. No latency, no matching, no I/O. Satisfies the `Venue`
// concept (sub-section "the polymorphic boundary" in DESIGN.md).
#pragma once

#include <string_view>
#include <vector>

#include "../core/action.hpp"
#include "../core/event.hpp"

namespace gb::venue {

class MockVenue {
public:
    static constexpr std::string_view name() noexcept { return "mock"; }

    template <class H>
    void run(H& on_event) {
        for (const auto& e : events) on_event(e);
    }
    void submit(const Action& a)         { captured.push_back(a); }
    void shutdown() noexcept             {}

    std::vector<Event>  events;
    std::vector<Action> captured;
};

} // namespace gb::venue
