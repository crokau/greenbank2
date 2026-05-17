// greenbank2/core/concepts.hpp — Strategy / Venue / RiskCheck.
//
// Three concepts is everything. Adding a 4th category should require a
// design-doc change. The WarmupSpec value below is a deliberate choice to
// make warm-up a first-class concern, not a per-strategy ad-hoc check.
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "action.hpp"
#include "event.hpp"
#include "types.hpp"

namespace gb {

class PomsView;   // poms/poms.hpp

// ---------------------------------------------------------------------------
// WarmupSpec — what a Strategy needs before POMS lets its Actions through.
//
// During warm-up, the Strategy still receives every Event and updates its
// state; only the emission gate is closed. This lets each strategy declare
// its own preconditions (signal samples, vol-window, etc.) without leaking
// the check into POMS.
// ---------------------------------------------------------------------------
struct WarmupSpec {
    // Wall-clock from the first Event the strategy sees.
    std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;   // 30 min

    // Total event-count thresholds across all subscribed markets.
    std::size_t  min_trades        = 0;
    std::size_t  min_book_updates  = 0;
    std::size_t  min_oi_updates    = 0;
    std::size_t  min_funding       = 0;

    // Per-market overrides (16 is the upper bound for any realistic basket).
    std::array<std::size_t, 16> min_book_updates_per_market{};
    std::array<std::size_t, 16> min_trades_per_market{};
};

// ---------------------------------------------------------------------------
// ActionEmitter: channel a Strategy pushes Actions into. POMS provides the
// production impl; tests use a vector-backed mock.
// ---------------------------------------------------------------------------
template <class E>
concept ActionEmitter = requires(E& e, const Action& a) {
    { e.emit(a) };
};

// ---------------------------------------------------------------------------
// Strategy: ONE method.
// ---------------------------------------------------------------------------
template <class S>
concept Strategy = requires(S& s) {
    { S::name() } -> std::convertible_to<std::string_view>;
    { s.warmup() } -> std::same_as<WarmupSpec>;
    // on_event(Event const&, ActionEmitter auto&, PomsView const&) is
    // verified at the call site by instantiation; the concept can't bind
    // it generically because ActionEmitter is its own template parameter.
};

// ---------------------------------------------------------------------------
// Venue: event source + action sink. The single virtual boundary lives in
// apps/run.cpp where the CLI picks one — after that everything is templated.
// ---------------------------------------------------------------------------
template <class V>
concept Venue = requires(V& v, const Action& a) {
    { v.submit(a) };               // sync (sim) or fire-and-forget (live)
    { v.shutdown() };              // idempotent; called at exit
    { V::name() } -> std::convertible_to<std::string_view>;
    // .run(handler) where handler accepts a const Event& — also verified
    // at call site.
};

// ---------------------------------------------------------------------------
// RiskCheck: predicate on (intent, PomsView). POMS folds across a
// std::tuple<Checks...>; reject on first false. on_fill / on_ack let a
// check maintain its own running totals (cum notional, daily loss, etc.).
// ---------------------------------------------------------------------------
template <class R>
concept RiskCheck = requires(R& r, const OrderIntent& o,
                              const PomsView& view, std::string& why,
                              const Fill& f, const Ack& a) {
    { r.check(o, view, why) } -> std::same_as<bool>;
    { r.on_fill(f, view) };
    { r.on_ack(a,  view) };
    { R::name() } -> std::convertible_to<std::string_view>;
};

} // namespace gb
