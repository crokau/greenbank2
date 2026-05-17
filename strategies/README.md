# Adding a strategy — 30-line recipe

A strategy is one header. It implements the `gb::Strategy` concept and
defines `on_event(const Event&, ActionEmitter&)` plus a static `name()`.

```cpp
// strategies/my_strat.hpp
#pragma once
#include "../core/concepts.hpp"

namespace gb::strategies {

struct MyStrat {
    struct Params { double thresh = 0.05; Lots qty{1}; };

    static constexpr std::string_view name() noexcept { return "my_strat"; }

    Params p;

    template <ActionEmitter E>
    void on_event(const Event& ev, E& out) noexcept {
        if (const auto* t = std::get_if<Trade>(&ev); t && t->qty.v > 100) {
            out.emit(OrderIntent{
                .ts = t->recv_ts, .mkt = t->mkt,
                .type = OrderType::Market, .side = Side::Bid,
                .qty = p.qty, .price = Ticks{0},
                .slip_cap_bps = 50.0, .reduce_only = false,
                .client_id = next_id(),
            });
        }
    }

  private:
    std::uint32_t next_id() noexcept { return ++id_; }
    std::uint32_t id_ = 0;
};

} // namespace gb::strategies
```

That's it. Wire it into `apps/run.cpp` via one `else if (s == "my_strat")`
branch. Add a test in `tests/test_strategy_my_strat.cpp` that constructs
a `MockVenue`, drives synthetic events through, and asserts the emitted
actions. Done.

## Conventions

- **No I/O, no threads, no allocation in `on_event`.** State is members.
- **client_id is yours to assign** and lets you correlate `Ack` /
  `Fill` events back to the intent later.
- **Risk caps are POMS's job**, not yours. You emit intents; POMS rejects.
- **Wall-clock waits use the `Tick` event.** Don't sleep or read the clock —
  the venue tells you what time it is via Tick events.
- **Replay determinism**: given the same Event sequence, you must emit
  the same Action sequence. No randomness; no environment reads.
