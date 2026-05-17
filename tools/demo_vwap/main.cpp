// tools/demo_vwap/main.cpp — push-button VWAP demo (no network, no Tardis).
//
// Drives the VwapSale strategy through MockVenue with a synthetic Trade /
// BookSnapshot / Tick stream, with logging enabled so you can watch:
//   - the warm-up gate flipping
//   - each slice as it fires
//   - inventory bookkeeping per fill
//   - the inventory-band risk check sitting underneath
//
// Usage:
//     gb_demo_vwap                          # default: info+
//     gb_demo_vwap --log debug              # see every order submit
//     gb_demo_vwap --log strategy=debug,risk=info
//     GB_LOG=trace gb_demo_vwap             # also dump MD ticks
//
// This binary requires nothing from the network — it's the fastest way to
// see the full pipeline end-to-end.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../../core/action.hpp"
#include "../../core/event.hpp"
#include "../../core/log.hpp"
#include "../../poms/audit.hpp"
#include "../../poms/poms.hpp"
#include "../../poms/risk.hpp"
#include "../../strategies/vwap_sale.hpp"
#include "../../venue/mock_venue.hpp"

using namespace gb;

namespace {

// Synthesise a "live" feed: a synthetic starting-position Fill (so we have
// inventory to sell), one BookSnapshot, then alternating Trades + Ticks at
// 1-second cadence for 10 minutes. Enough to fire 10 VWAP slices.
void build_synthetic_feed(std::vector<Event>& evs,
                            std::int64_t base_ts,
                            int duration_s,
                            std::int64_t starting_inv_lots) {
    // Pretend we already had a buy fill earlier — gives POMS a +N starting
    // inventory the VWAP can drain down to 0.
    if (starting_inv_lots > 0) {
        Fill seed;
        seed.ts        = TsNs{base_ts};
        seed.mkt       = MarketId{0};
        seed.oid       = OrderId{1};
        seed.client_id = 0;       // synthetic, not from any strategy intent
        seed.price     = Ticks{60'000};
        seed.qty       = Lots{starting_inv_lots};
        seed.side      = Side::Bid;   // BUY filled → long
        seed.maker     = false;
        seed.fee_usd   = 0.0;
        evs.push_back(Event{seed});
    }

    BookSnapshot s;
    s.ts  = TsNs{base_ts};
    s.mkt = MarketId{0};
    s.bids.push_back({Ticks{60'000}, Lots{100}});
    s.asks.push_back({Ticks{60'001}, Lots{100}});
    evs.push_back(Event{s});

    for (int i = 1; i <= duration_s; ++i) {
        const std::int64_t ts = base_ts + i * 1'000'000'000LL;
        // Tick every second
        Tick t; t.ts = TsNs{ts};
        evs.push_back(Event{t});
        // A trade every 10 seconds, slightly varying price
        if (i % 10 == 0) {
            Trade tr;
            tr.recv_ts     = TsNs{ts};
            tr.exchange_ts = TsNs{ts};
            tr.mkt         = MarketId{0};
            tr.price       = Ticks{60'000 + (i % 5)};
            tr.qty         = Lots{1};
            tr.aggressor   = Side::Ask;
            tr.id          = static_cast<std::uint64_t>(i);
            evs.push_back(Event{tr});
        }
    }
}

// MockVenue captures Actions but never produces Fills — for the demo we
// synthesise a Fill right after each captured intent so the strategy sees
// its position drain. We do this by wrapping MockVenue.
class EchoFillVenue {
public:
    static constexpr std::string_view name() noexcept { return "echo_fill"; }

    template <class H>
    void run(H& on_event) {
        for (const auto& e : events) {
            on_event(e);
            // After dispatching the event, flush any pending Fills.
            while (!pending_fills_.empty()) {
                Event f = pending_fills_.front();
                pending_fills_.erase(pending_fills_.begin());
                on_event(f);
            }
        }
    }

    void submit(const Action& a) {
        captured.push_back(a);
        // Synthesise a Fill at best-book price.
        if (const auto* oi = std::get_if<OrderIntent>(&a)) {
            Fill f;
            f.ts        = oi->ts;
            f.mkt       = oi->mkt;
            f.oid       = OrderId{static_cast<std::uint64_t>(captured.size())};
            f.client_id = oi->client_id;
            f.price     = (oi->side == Side::Bid) ? Ticks{60'001} : Ticks{60'000};
            f.qty       = oi->qty;
            f.side      = oi->side;
            f.maker     = false;
            f.fee_usd   = 0.0005 * static_cast<double>(f.qty.v);
            pending_fills_.push_back(Event{f});
        }
    }
    void shutdown() noexcept {}

    std::vector<Event>  events;
    std::vector<Action> captured;
    std::vector<Event>  pending_fills_;
};

} // namespace

int main(int argc, char** argv) {
    // CLI: just --log SPEC (everything else hard-coded for demo).
    std::string log_spec = "info,order=info,strategy=info,risk=info,poms=info";
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--log") && i + 1 < argc) {
            log_spec = argv[++i];
        } else if (!std::strcmp(argv[i], "-h") || !std::strcmp(argv[i], "--help")) {
            std::fputs(
                "usage: gb_demo_vwap [--log SPEC]\n"
                "  SPEC: 'info' | 'debug' | 'strategy=debug,risk=warn' | ...\n"
                "  default: info,order=info,strategy=info,risk=info,poms=info\n",
                stderr);
            return 0;
        }
    }
    gb::log::Logger::instance().configure(log_spec);

    GB_LOG_INFO("poms", "==== gb_demo_vwap starting ====");
    GB_LOG_INFO("poms", "target: SELL $3,000,000 of mkt=0 over 10 slices (10 min)");

    EchoFillVenue vn;
    const std::int64_t base = 1'700'000'000'000'000'000LL;   // ~2023-11-14 UTC, ns
    build_synthetic_feed(vn.events, base, /*duration_s=*/12 * 60,
                          /*starting_inv_lots=*/50);

    strategies::VwapSale::Params sp;
    sp.mkt              = MarketId{0};
    // Demo book is at $60k/lot with tick/lot=1 → target_usd $3M = 50 lots.
    sp.target_usd       = 3'000'000;
    sp.direction        = Side::Ask;       // SELL
    sp.duration_ns      = 10LL * 60 * 1'000'000'000;
    sp.slice_period_ns  = 60LL * 1'000'000'000;
    sp.startup_grace_ns = 0;
    strategies::VwapSale strat(sp);

    AuditLog audit;
    // Audit log to /tmp by default; user can ignore it for the demo.
    audit.open("/tmp/gb_demo_vwap.audit");

    // InventoryBand: must stay in [0, 50]. After 10 SELL slices of 5 lots
    // each: 50→45→...→0 → never breaches floor. Good demo of the safety net.
    auto poms = make_poms(vn, std::move(strat), audit,
        risk::KillSwitch{"/tmp/__nope__"},
        risk::MaxPosition{Lots{100}},
        risk::MaxOrdersPerSession{static_cast<std::size_t>(1000)},
        risk::MaxOrderRate{static_cast<std::size_t>(100)},
        risk::InventoryBand{}.set(MarketId{0}, /*floor=*/0, /*ceil=*/50)
    );
    poms.run();

    GB_LOG_INFO("poms",
        "==== done: %zu captured intents, audit at /tmp/gb_demo_vwap.audit ====",
        vn.captured.size());
    std::fprintf(stderr,
        "\nFinal inventory: %lld lots (target: 0)\n"
        "Final cash:      $%.2f\n",
        static_cast<long long>(poms.inventory(MarketId{0}).v),
        poms.cash());
    return 0;
}
