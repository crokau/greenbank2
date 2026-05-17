# GreenBank v2 — Symmetric sim + live, one codebase

## Mission

A backtest that runs DIFFERENT code from production is a backtest that lies.
v2 fixes this by making the *exact same* strategy + risk + POMS code run
in both modes; only the **Venue** (where events come from and where
actions go) is swapped at compile time.

Written in the spirit of Jane Street's Async + OCaml core: rigorous,
small, every component is an obvious specialisation of one of three
concepts. No clever frameworks. No surprise allocations. No file I/O
inside a strategy.

## Non-negotiables

1. **Strategies are pure functions of state.** A strategy receives
   `Event` and emits `Action`. It never opens a socket, never sleeps,
   never reads a clock. The Venue tells it what time it is via `Tick`
   events.
2. **State-from-events is the contract.** Given the event log, you can
   reconstruct the exact venue state at any moment. The venue therefore
   emits *every* primitive: trades, book diffs, book snapshots, open
   interest, funding rate, mark price, liquidations, ticks.
3. **One binary.** `gb run --venue {sim|hl|binance|mock} --strategy <name>`.
   The build links every venue + every strategy; the CLI picks.
4. **Templated dispatch.** `Venue`, `Strategy`, `RiskCheck` are C++20
   concepts. Zero virtual calls in the hot path. The only virtual
   boundary is `apps/run.cpp`'s entry switch.
5. **Replay determinism is a unit test.** A sim run from a recorded
   event log MUST produce a byte-identical audit log on every run.
6. **Simulated latency is first-class.** SimVenue applies a
   `LatencyModel` to every Action it accepts (`place`, `cancel`, `ack`)
   and every Event it emits to the strategy (`md_latency`). Per-market,
   configurable distribution (constant, lognormal). Backtests model
   adverse selection because the strategy sees stale prices.
7. **Warm-up + grace period are first-class.** Every strategy declares
   what it needs before it'll act:
     * `min_warm_events` per data primitive it subscribes to,
     * `startup_grace_ns` wall-clock from first event.
   POMS enforces both before forwarding any Action. Strategies don't
   have to remember to check.
8. **One strategy in tree.** `kyle_basket` is what we trade today.
   Future strategies land as new headers, one each. The dead v1 zoo
   (`kyle_continuous`, `kyle_eventdriven`, `kyle_lt_momentum`,
   `fixed_hold`, `obi_threshold`, `confluence`) is **out of scope** in
   v2 and gets a delete-list in `MIGRATION.md`.
9. **≤ 3,000 LoC** total across `core/`, `poms/`, `venue/`, `signal/`,
   `strategies/`, `apps/`, `tests/`. v1 is ~7k LoC of which ~3k is dead.
   v2 covers the same functional surface in less than half.
10. **Two-clock invariant on every market-data event.** `Trade` and
    `BookDiff` carry BOTH `recv_ts` (our gateway's receipt timestamp —
    the strategy/matcher clock) AND `exchange_ts` (the venue's stamp —
    used for adverse-selection / latency-jitter analysis). The live
    Recorder writes both distinctly; `gb_ingest` writes both from
    Tardis's `local_timestamp` and `timestamp`; `SimVenue` re-emits
    both on load. This is what makes the Tardis-fed sim and the
    live-recording sim bit-equivalent in event shape — they're the
    same `Event` variants out of the same `SimVenue` loader. Enforced
    by `tests/test_two_clock_parity.cpp`; if a writer regresses to
    "stamp the same value into both fields", the test trips first.
    The only place the two clocks legitimately equal each other is
    locally-synthesised events (matcher self-uncross, in-test fixtures).

## Module map

```
greenbank2/
├── DESIGN.md                you are here
├── README.md                quickstart
├── MIGRATION.md             v1 → v2 file map; which v1 dirs to delete
├── CMakeLists.txt
│
├── core/                    value types + concepts (header-only)
│   ├── types.hpp            Ticks, Lots, TsNs, Side, MarketId, Direction
│   ├── event.hpp            Trade, BookDiff, BookSnapshot, OpenInterest,
│   │                        Funding, MarkPrice, Liquidation, Fill, Ack, Tick
│   ├── action.hpp           OrderIntent, Cancel
│   ├── book.hpp             L2 book primitive
│   ├── latency.hpp          LatencyDist (constant, lognormal); LatencyModel
│   └── concepts.hpp         Strategy, Venue, RiskCheck, ActionEmitter
│
├── poms/                    position & order management (header-only)
│   ├── poms.hpp             Poms<Venue, Strategy, Risks...>
│   ├── risk.hpp             every RiskCheck — one struct each
│   ├── audit.hpp            text audit log (line-format compatible with v1)
│   └── manifest.hpp         JSON sidecar writer (v1 schema)
│
├── venue/                   the polymorphic boundary
│   ├── venue.hpp            (see core/concepts.hpp — Venue concept)
│   ├── matcher.hpp          integer-tick queue-position matcher
│   ├── sim_venue.{hpp,cpp}  replays event log + matcher + latency model
│   ├── mock_venue.hpp       test-only; inject events, capture actions
│   ├── hl_venue.{hpp,cpp}   Hyperliquid live (gateway.py sidecar)
│   └── binance_venue.{hpp,cpp}   Binance USDM live
│
├── signal/                  reusable signal primitives
│   ├── realized_vol.hpp     24h rolling Welford
│   └── large_trade_momentum.hpp  Kyle 1985 large-trader footprint
│
├── strategies/
│   ├── README.md            "how to add a strategy" — 30-line recipe
│   └── kyle_basket.hpp      THE strategy (vol-scaled SL/TP basket on 6 perps)
│
├── apps/
│   └── run.cpp              the only binary
│
├── gateway/                 unchanged: existing Python sidecar (Binance + HL)
│
└── tests/
    ├── test_harness.hpp     GB_REQUIRE / GB_REQUIRE_EQ
    ├── test_main.cpp
    ├── test_types.cpp
    ├── test_event_action.cpp
    ├── test_book.cpp
    ├── test_latency.cpp
    ├── test_signal_realized_vol.cpp
    ├── test_signal_large_trade_momentum.cpp
    ├── test_poms_risk.cpp
    ├── test_strategy_kyle_basket.cpp
    ├── test_sim_venue.cpp
    └── test_replay_determinism.cpp
```

## Event primitives

Every venue produces the union. Strategies pattern-match on the variants
they care about; the rest is ignored.

```cpp
struct Trade        { TsNs ts; MarketId mkt; Ticks price; Lots qty; Side aggressor; std::uint64_t id; };
struct BookDiff     { TsNs ts; MarketId mkt; Side side; Ticks price; Lots qty; };      // qty=0 deletes
struct BookSnapshot { TsNs ts; MarketId mkt; std::vector<Level> bids, asks; };
struct OpenInterest { TsNs ts; MarketId mkt; double oi; };
struct Funding      { TsNs ts; MarketId mkt; double rate; double predicted; TsNs next; };
struct MarkPrice    { TsNs ts; MarketId mkt; Ticks price; };
struct Liquidation  { TsNs ts; MarketId mkt; Side side; Ticks price; Lots qty; };
struct Fill         { TsNs ts; MarketId mkt; OrderId oid; std::uint32_t client_id;
                      Ticks price; Lots qty; Side side; bool maker; double fee_usd; };
struct Ack          { TsNs ts; MarketId mkt; OrderId oid; std::uint32_t client_id;
                      AckState state; std::uint16_t reason; };
struct Tick         { TsNs ts; };   // venue-paced heartbeat (1s)

using Event = std::variant<Trade, BookDiff, BookSnapshot, OpenInterest,
                            Funding, MarkPrice, Liquidation, Fill, Ack, Tick>;
```

State-from-events: replay every event of type `BookDiff` and `BookSnapshot`
through `core/book.hpp::apply()` and you reconstruct the book exactly.
Replay every `OpenInterest` / `Funding` / `MarkPrice` and you have the
derivative state. The runner persists *everything* it observes so you can
literally re-run "what would the strategy have done at 14:00:00.123456789".

## Action primitives

```cpp
struct OrderIntent {
    TsNs           ts;             // decision time
    MarketId       mkt;
    OrderType      type;           // Market or Limit
    Side           side;
    Lots           qty;
    Ticks          price;          // limit only
    double         slip_cap_bps;   // HL market orders need a cap; sims ignore
    bool           reduce_only;
    std::uint32_t  client_id;      // strategy-chosen; opaque to venue; mirrored in Ack/Fill
};
struct Cancel { TsNs ts; MarketId mkt; OrderId oid; };
using Action = std::variant<OrderIntent, Cancel>;
```

## The three concepts

```cpp
template <class S> concept Strategy = requires(S& s, const Event& e, ActionEmitter& out, const PomsView& v) {
    { s.on_event(e, out, v) };                            // ONE method
    { S::name() } -> std::convertible_to<std::string_view>;
    { s.warmup() } -> std::same_as<WarmupSpec>;           // declares its warm-up
};

template <class V> concept Venue = requires(V& v, const Action& a) {
    { v.submit(a) };                                       // sync (sim) or async (live)
    { v.shutdown() };
    { V::name() } -> std::convertible_to<std::string_view>;
    // .run(handler) checked at call site (handler is templated)
};

template <class R> concept RiskCheck = requires(R& r, const OrderIntent& o,
                                                  const PomsView& view, std::string& why,
                                                  const Fill& f, const Ack& a) {
    { r.check(o, view, why) } -> std::same_as<bool>;
    { r.on_fill(f, view) };
    { r.on_ack(a,  view) };
    { R::name() } -> std::convertible_to<std::string_view>;
};
```

`WarmupSpec` is a small struct the strategy returns by value:

```cpp
struct WarmupSpec {
    std::int64_t startup_grace_ns = 30LL * 60 * 1'000'000'000;   // wall-clock
    std::size_t  min_trades       = 0;     // total across all markets
    std::size_t  min_books        = 0;
    std::size_t  min_oi_updates   = 0;
    std::size_t  min_funding      = 0;
    // Per-market overrides if the strategy needs them.
    std::array<std::size_t, 16> min_books_per_market{};   // 16 = generous upper bound
};
```

POMS counts each event as it flows past, exposes a `warm()` getter, and
suppresses every Action the strategy emits until both `now - first_event >=
startup_grace_ns` and every event-count threshold is met. Strategies still
update their internal state during warm-up; only the emission gate is
closed.

## Simulated latency

```cpp
// core/latency.hpp
struct LatencyDist {
    enum class Kind { Constant, Lognormal };
    Kind kind;
    std::int64_t constant_ns;
    double       mu_ns;       // lognormal
    double       sigma;
    std::int64_t sample(std::mt19937_64& rng) const noexcept;
};

struct LatencyModel {
    LatencyDist md;            // venue → strategy: how stale is our view?
    LatencyDist place;         // strategy → venue: ack delay for orders
    LatencyDist cancel;        // strategy → venue: cancel delay
    LatencyDist fill;           // venue → strategy: fill notification delay
};
```

SimVenue holds one `LatencyModel` per market. On `submit(OrderIntent)`,
it schedules the order's effective arrival time = now + place.sample().
On a Trade that fills a resting limit, it schedules the Fill emission =
now + fill.sample(). On every BookDiff entering the strategy path, it
queues a copy at now + md.sample() and emits it then. The matcher
processes the order book in "venue time" but the strategy's view lags
by md_latency — exactly the adverse-selection scenario that v1's
research/leaked_alpha numbers ignored.

Live venues set every distribution to constant=0; sim runs with realistic
values. Same code path.

## Reproducible state-at-time-T

Every live session writes:

```
<prefix>.audit                   POMS audit log (text, line-format)
<prefix>.params.json             manifest (strategy + risk + market params)
<prefix>_<sym>_trades.gbn        per-market trade tape
<prefix>_<sym>_book.gbn          per-market book diff/snapshot stream
<prefix>_<sym>_meta.gbn          per-market OI/funding/mark/liquidations
<prefix>_<sym>_lifecycle.gbn     per-market Ack + Fill stream
```

A SimVenue can replay any subset; the strategy is fed exactly the same
event sequence the live runner saw. The EOD compare script (already
shipped under `research/scripts/compare_live_sim.py`) reads both audit
logs and diffs by `client_id`.

### The 1-for-1 parity contract

"Live and backtest are 1-for-1" is not aspirational — it is enforced
by four layers of tests that together pin down byte-equality:

1. **Wire round-trip** (`test_wire.cpp`) — `decode(encode(x)) == x` for
   every `Event` and `Action` variant that crosses the Unix socket. The
   trade/book decoders specifically assert that distinct exchange_ts and
   recv_ts on the wire produce distinct values on the Event side.
2. **Two-clock parity** (`test_two_clock_parity.cpp`) — `Trade` and
   `BookDiff` events with distinct `exchange_ts` vs `recv_ts` written
   through `Recorder` come back bit-equal via `SimVenue`. This pins the
   live ↔ Tardis equivalence: gb_ingest writes the same two-clock shape
   from Tardis CSV, so both paths feed the strategy identically. See
   non-negotiable #10.
3. **Record/replay** (`test_replay_lifecycle.cpp`) — `Ack` and `Fill`
   events written through `Recorder` come back bit-equal when re-read
   via `SimVenue` with `SourceKind::Replay`. The matcher is bypassed;
   the strategy receives the actual recorded fills, fees, and ack states.
4. **Audit parity** — same strategy + same recorded events + same
   `SourceKind::Replay` produces the same `<prefix>.audit` as the live
   session that wrote the recordings.

The data-source equivalence diagram:

```
   Tardis CSV.gz  ──▶ gb_ingest  ──┐
                                    │
                                    ▼
                              .gbn files   ──▶  SimVenue  ──▶  Strategy
                              canon::                              (one
                              TradeRec,    ◀──  Recorder  ◀──── code
                              BookRec,                          path)
                              MetaRec,                            ▲
                              LifecycleRec                        │
                                                                  │
                                               gateway.py ──▶ HyperliquidVenue
                                               (HL websocket)
```

Whether the strategy is fed by SimVenue (Tardis or live-recording) or
by HyperliquidVenue (real-time), it observes the same `Event` variants
with the same two timestamps. There is no path that asymmetrically
populates one clock and not the other.

`SimVenue::SourceKind`:

* `Simulate` — Ack + Fill generated by the matcher from strategy Actions
  (counterfactual backtest on historical MD).
* `Replay`   — Ack + Fill loaded from `lifecycle.gbn` and emitted as-is;
  strategy Actions are discarded. This is the "perfect replay" path
  used for the live↔sim audit diff and for post-hoc debugging.

## CLI

```
gb run --venue VENUE --strategy STRAT [flags...]

  VENUE   = sim | hyperliquid | binance | mock
  STRAT   = kyle_basket

  sim:    --source DIR              dir containing *_{trades,book,meta}.gbn
          --speed 0|max             0 = no sleep (max throughput); max = wall-clock
          --latency-model FILE      JSON config; default = sim_latency_default.json
          --tardis-backfill DATE    pre-feed Tardis tape before live cutover

  live:   --record-to DIR           dump every event to .gbn
          --gateway-bases LIST      Unix socket prefixes, one per market
          --kill-file PATH          /tmp/greenbank.kill default

gb dashboard [--prefix PREFIX | --live]
gb compare   --live PREFIX --sim PREFIX
gb backtest  --bars FILE --grid PARAM_FILE
```

## Migration

`MIGRATION.md` (sibling to this) lists v1 → v2 file mapping and the v1
directories to delete after v2 reaches feature parity:

* `strategies/{kyle_continuous,kyle_eventdriven,kyle_lt_momentum,fixed_hold,obi_threshold,confluence}` — DELETE.
* `apps/{run_live,run_strategy,run_multi,run_confluence,run_fixed_hold,run_signal,run_basket}` — DELETE (replaced by `gb run`).
* `core/include/greenbank/{replay,exec_policy,feed,strategy,execute}/*` — DELETE (absorbed into v2 venue/poms/strategies).

What stays in v1 tree (forever or until parallel migration):

* `gateway/gateway.py` — sidecar, interface contract unchanged.
* `research/scripts/*` — operator scripts that read the audit log
  format unchanged.
* `data/` — recordings stay where they are.

## What we do NOT do

* No DSL for strategies. They're plain C++ headers; you read them with `cat`.
* No dependency injection container. POMS is one templated class.
* No plug-in registry. Strategies wire into `apps/run.cpp` via one `if`
  branch each (≤ 30 strats and you start to feel it; we'll cross that
  bridge then).
* No reflection. Concept satisfaction is checked at compile time.
* No exceptions in the hot path (only at boot for fatal-config errors).
