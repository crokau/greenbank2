// greenbank2/venue/sim_venue.cpp — implementation of SimVenue.
//
// Heap-merges trade.gbn / book.gbn / meta.gbn for every (market, symbol),
// orders by (ts, market_id, kind), and feeds the matcher + handler. Latency
// distributions stagger MD emission, Action acceptance, and Fill notification
// on three independent heaps.
//
// Determinism contract: the RNG is seeded from cfg_.seed and drawn from in a
// fixed order — MD emission first, then per-action place/cancel, then fill
// for any consequent fill. Replaying the same Config produces the same
// audit log byte-for-byte.

#include "sim_venue.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace gb::venue {

namespace {

template <class Rec>
std::vector<Rec> read_records(const std::string& path, std::uint32_t expect_schema,
                              std::uint32_t expect_record_size) {
    std::vector<Rec> out;
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;        // missing channel = empty stream, not an error
    canon::GBNHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, f) != 1) {
        std::fclose(f);
        throw std::runtime_error("sim_venue: short read on header: " + path);
    }
    if (hdr.magic != canon::MAGIC) {
        std::fclose(f);
        throw std::runtime_error("sim_venue: bad magic: " + path);
    }
    if (hdr.schema_id != expect_schema || hdr.record_size != expect_record_size) {
        std::fclose(f);
        throw std::runtime_error("sim_venue: schema/record_size mismatch: " + path);
    }
    out.resize(hdr.record_count);
    if (hdr.record_count > 0 &&
        std::fread(out.data(), sizeof(Rec), hdr.record_count, f) != hdr.record_count) {
        std::fclose(f);
        throw std::runtime_error("sim_venue: short read on records: " + path);
    }
    std::fclose(f);
    return out;
}

} // namespace

SimVenue::SimVenue(Config cfg)
    : cfg_(std::move(cfg)), rng_(cfg_.seed) {
    if (cfg_.markets.size() != cfg_.market_specs.size()) {
        throw std::invalid_argument(
            "sim_venue: markets and market_specs must be parallel");
    }
    matchers_.reserve(cfg_.markets.size());
    for (std::size_t i = 0; i < cfg_.markets.size(); ++i) {
        MarketSpec s = cfg_.market_specs[i];
        s.id = cfg_.markets[i];
        matchers_.emplace_back(s);
        mkt_to_idx_[s.id.v] = i;
    }
    if (!cfg_.source_dir.empty()) load_recordings();
}

Matcher& SimVenue::matcher_for(MarketId m) {
    auto it = mkt_to_idx_.find(m.v);
    if (it == mkt_to_idx_.end()) {
        throw std::out_of_range("sim_venue: unknown market id");
    }
    return matchers_[it->second];
}

void SimVenue::load_recordings() {
    if (cfg_.symbols.size() != cfg_.markets.size()) return;   // tests
    // Read every channel, convert to Events, push into staged_ in (ts, mkt,
    // kind) order via a stable sort.
    struct Sortable {
        TsNs        ts;
        std::uint32_t mkt;
        std::uint8_t  kind;
        Event       ev;
    };
    std::vector<Sortable> all;

    for (std::size_t i = 0; i < cfg_.markets.size(); ++i) {
        const MarketId mkt = cfg_.markets[i];
        const std::string base = cfg_.source_dir + "/" + cfg_.symbols[i];

        auto trades = read_records<canon::TradeRec>(
            base + "_trades.gbn", canon::SCHEMA_TRADE, sizeof(canon::TradeRec));
        for (const auto& r : trades) {
            Trade t;
            t.recv_ts     = TsNs{r.recv_ts_ns};
            t.exchange_ts = TsNs{r.exchange_ts_ns};
            t.mkt         = mkt;
            t.price       = Ticks{r.price_ticks};
            t.qty         = Lots{r.qty_lots};
            t.aggressor   = (r.aggressor == 0) ? Side::Bid : Side::Ask;
            t.id          = r.id;
            all.push_back({t.recv_ts, mkt.v,
                            static_cast<std::uint8_t>(EventKind::Trade), Event{t}});
        }

        auto books = read_records<canon::BookRec>(
            base + "_book.gbn", canon::SCHEMA_BOOK, sizeof(canon::BookRec));
        for (const auto& r : books) {
            if (r.is_snapshot) {
                // .gbn stores snapshots as a stream of per-level rows with
                // is_snapshot=1; we collapse contiguous snapshot rows by ts
                // below. For the v2 PoC we just push each level as a diff
                // (apply() handles ordering). A future writer should batch.
                BookDiff d;
                d.recv_ts     = TsNs{r.recv_ts_ns};
                d.exchange_ts = TsNs{r.exchange_ts_ns};
                d.mkt         = mkt;
                d.side        = (r.side == 0) ? Side::Bid : Side::Ask;
                d.price       = Ticks{r.price_ticks};
                d.qty         = Lots{r.qty_lots};
                all.push_back({d.recv_ts, mkt.v,
                                static_cast<std::uint8_t>(EventKind::BookSnapshot), Event{d}});
            } else {
                BookDiff d;
                d.recv_ts     = TsNs{r.recv_ts_ns};
                d.exchange_ts = TsNs{r.exchange_ts_ns};
                d.mkt         = mkt;
                d.side        = (r.side == 0) ? Side::Bid : Side::Ask;
                d.price       = Ticks{r.price_ticks};
                d.qty         = Lots{r.qty_lots};
                all.push_back({d.recv_ts, mkt.v,
                                static_cast<std::uint8_t>(EventKind::BookDiff), Event{d}});
            }
        }

        // Meta is optional and may not yet be produced by v1 recorders.
        auto metas = read_records<canon::MetaRec>(
            base + "_meta.gbn", canon::SCHEMA_META, sizeof(canon::MetaRec));
        for (const auto& r : metas) {
            const TsNs ts{r.recv_ts_ns};
            switch (static_cast<canon::MetaKind>(r.kind)) {
                case canon::MetaKind::OpenInterest: {
                    OpenInterest oi{ts, mkt, r.a};
                    all.push_back({ts, mkt.v, static_cast<std::uint8_t>(EventKind::OpenInterest), Event{oi}});
                    break;
                }
                case canon::MetaKind::Funding: {
                    Funding fd{ts, mkt, r.a, r.b, TsNs{r.next_ts_ns}};
                    all.push_back({ts, mkt.v, static_cast<std::uint8_t>(EventKind::Funding), Event{fd}});
                    break;
                }
                case canon::MetaKind::MarkPrice: {
                    MarkPrice mp{ts, mkt, Ticks{r.price_ticks}};
                    all.push_back({ts, mkt.v, static_cast<std::uint8_t>(EventKind::MarkPrice), Event{mp}});
                    break;
                }
                case canon::MetaKind::Liquidation: {
                    Liquidation lq{ts, mkt,
                        (r.side == 0) ? Side::Bid : Side::Ask,
                        Ticks{r.price_ticks}, Lots{static_cast<std::int64_t>(r.b)}};
                    all.push_back({ts, mkt.v, static_cast<std::uint8_t>(EventKind::Liquidation), Event{lq}});
                    break;
                }
            }
        }

        // Lifecycle (Ack + Fill). Only loaded in Replay mode — Simulate
        // generates these from the matcher and doesn't want to double-emit.
        // Missing file is fine (older recordings don't have one).
        if (cfg_.source_kind == SourceKind::Replay) {
            auto lifes = read_records<canon::LifecycleRec>(
                base + "_lifecycle.gbn", canon::SCHEMA_LIFECYCLE,
                sizeof(canon::LifecycleRec));
            for (const auto& r : lifes) {
                const TsNs ts{r.recv_ts_ns};
                if (r.kind == static_cast<std::uint8_t>(canon::LifecycleKind::Ack)) {
                    Ack a;
                    a.ts = ts; a.mkt = mkt;
                    a.oid       = OrderId{r.order_id};
                    a.client_id = r.client_id;
                    a.state     = static_cast<AckState>(r.state);
                    a.reason    = r.reason;
                    all.push_back({ts, mkt.v, static_cast<std::uint8_t>(EventKind::Ack), Event{a}});
                } else if (r.kind == static_cast<std::uint8_t>(canon::LifecycleKind::Fill)) {
                    Fill f;
                    f.ts = ts; f.mkt = mkt;
                    f.oid       = OrderId{r.order_id};
                    f.client_id = r.client_id;
                    f.price     = Ticks{r.price_ticks};
                    f.qty       = Lots{r.qty_lots};
                    f.side      = (r.side == 0) ? Side::Bid : Side::Ask;
                    f.maker     = r.maker != 0;
                    f.fee_usd   = r.fee_usd;
                    all.push_back({ts, mkt.v, static_cast<std::uint8_t>(EventKind::Fill), Event{f}});
                }
            }
        }
    }

    std::stable_sort(all.begin(), all.end(), [](const Sortable& a, const Sortable& b) {
        if (a.ts.v != b.ts.v) return a.ts.v < b.ts.v;
        if (a.mkt  != b.mkt)  return a.mkt  < b.mkt;
        return a.kind < b.kind;
    });
    staged_.reserve(all.size());
    for (auto& s : all) staged_.push_back(std::move(s.ev));
}

void SimVenue::submit(const Action& a) {
    // Replay mode: actions are discarded. The strategy's submit() call still
    // happens (we need the strategy to *think* it's submitting so its
    // internal bracket state stays in sync), but no matcher runs and no
    // synthetic Ack/Fill is emitted — the lifecycle.gbn replay is the
    // source of truth for what actually happened.
    if (cfg_.source_kind == SourceKind::Replay) return;

    // Latency: place/cancel both share place/cancel dist; pick by variant.
    const TsNs ts = std::visit([](const auto& x) { return x.ts; }, a);
    const std::int64_t delay = std::visit([&](const auto& x) -> std::int64_t {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Cancel>) return cfg_.latency.cancel.sample(rng_);
        else                                       return cfg_.latency.place.sample(rng_);
    }, a);
    act_heap_.push({TsNs{ts.v + delay}, ++seq_, a});
}

void SimVenue::process_action_at(const PendingAction& pa) {
    std::visit([&](const auto& act) -> void {
        using T = std::decay_t<decltype(act)>;
        if constexpr (std::is_same_v<T, OrderIntent>) {
            auto& m = matcher_for(act.mkt);
            if (act.type == OrderType::Market) {
                Ack ack;
                ack.ts        = pa.effect_ts;
                ack.mkt       = act.mkt;
                ack.client_id = act.client_id;
                ack.state     = AckState::Filled;
                Fill f = m.place_market(pa.effect_ts, act.side, act.qty, act.client_id);
                ack.oid = f.oid;
                emit(Event{ack});
                if (f.qty.v > 0) {
                    const std::int64_t delay = cfg_.latency.fill.sample(rng_);
                    fill_heap_.push({TsNs{pa.effect_ts.v + delay}, ++seq_, Event{f}});
                }
            } else {   // Limit
                Ack ack = m.place_limit(pa.effect_ts, act.side, act.price,
                                         act.qty, act.client_id);
                emit(Event{ack});
            }
        } else if constexpr (std::is_same_v<T, Cancel>) {
            auto& m = matcher_for(act.mkt);
            Ack ack = m.cancel(pa.effect_ts, act.oid, 0);
            emit(Event{ack});
        }
    }, pa.a);
}

void SimVenue::schedule_md(const Event& src) {
    const TsNs ts = event_ts(src);
    const std::int64_t delay = cfg_.latency.md.sample(rng_);
    md_heap_.push({TsNs{ts.v + delay}, ++seq_, src});
}

void SimVenue::schedule_tick_up_to(TsNs ts) {
    if (last_tick_ts_.v == 0) {
        last_tick_ts_ = TsNs{(ts.v / cfg_.tick_period_ns) * cfg_.tick_period_ns};
    }
    while (last_tick_ts_.v + cfg_.tick_period_ns <= ts.v) {
        last_tick_ts_.v += cfg_.tick_period_ns;
        md_heap_.push({last_tick_ts_, ++seq_, Event{Tick{last_tick_ts_}}});
    }
}

void SimVenue::run_dispatch() {
    // Walk staged_ in order; schedule each into md_heap_ with MD latency.
    // Interleave Ticks at cfg_.tick_period_ns. At each step, drain anything
    // due (MD heap, action heap, fill heap) into the strategy and matcher.
    //
    // Ordering rule when timestamps tie: act_heap_ first (so orders take
    // effect before the strategy sees stale MD that motivated them — match
    // v1's "matcher always processes before strategy"), then md_heap_, then
    // fill_heap_. The `seq_` counter is the tiebreaker among same-kind
    // entries.

    auto next_action_ts = [&]() -> std::int64_t {
        return act_heap_.empty() ? INT64_MAX : act_heap_.top().effect_ts.v;
    };
    auto next_md_ts = [&]() -> std::int64_t {
        return md_heap_.empty() ? INT64_MAX : md_heap_.top().deliver_ts.v;
    };
    auto next_fill_ts = [&]() -> std::int64_t {
        return fill_heap_.empty() ? INT64_MAX : fill_heap_.top().deliver_ts.v;
    };

    auto drain_due = [&](TsNs upto) {
        // Drain everything with effect/deliver <= upto, action-first on ties.
        while (true) {
            const bool empty_all = act_heap_.empty() && md_heap_.empty()
                                   && fill_heap_.empty();
            if (empty_all) return;
            const std::int64_t na = next_action_ts();
            const std::int64_t nm = next_md_ts();
            const std::int64_t nf = next_fill_ts();
            const std::int64_t lim = upto.v;
            if (na > lim && nm > lim && nf > lim) return;
            if (!act_heap_.empty() && na <= nm && na <= nf && na <= lim) {
                auto top = act_heap_.top(); act_heap_.pop();
                process_action_at(top);
                continue;
            }
            if (!md_heap_.empty() && nm <= nf && nm <= lim) {
                auto top = md_heap_.top(); md_heap_.pop();
                // Feed matcher first (matches v1 semantics).
                std::visit([&](const auto& ev) {
                    using T = std::decay_t<decltype(ev)>;
                    if constexpr (std::is_same_v<T, BookDiff>) {
                        if (mkt_to_idx_.count(ev.mkt.v))
                            matcher_for(ev.mkt).on_book_diff(ev);
                    } else if constexpr (std::is_same_v<T, BookSnapshot>) {
                        if (mkt_to_idx_.count(ev.mkt.v))
                            matcher_for(ev.mkt).on_book_snapshot(ev);
                    } else if constexpr (std::is_same_v<T, Trade>) {
                        if (mkt_to_idx_.count(ev.mkt.v)) {
                            auto fills = matcher_for(ev.mkt).on_trade(ev);
                            for (auto& f : fills) {
                                const std::int64_t d = cfg_.latency.fill.sample(rng_);
                                fill_heap_.push({TsNs{ev.recv_ts.v + d}, ++seq_, Event{f}});
                            }
                        }
                    }
                }, top.ev);
                emit(top.ev);
                continue;
            }
            if (!fill_heap_.empty() && nf <= lim) {
                auto top = fill_heap_.top(); fill_heap_.pop();
                emit(top.ev);
                continue;
            }
            return;
        }
    };

    for (const auto& src : staged_) {
        const TsNs src_ts = event_ts(src);
        // Drain anything already due before we schedule the new event — keeps
        // emitted order monotone non-decreasing within the (ts, seq) ordering.
        drain_due(src_ts);
        schedule_tick_up_to(src_ts);
        // Schedule the source event itself with MD latency.
        schedule_md(src);
    }
    // Drain to infinity.
    drain_due(TsNs{INT64_MAX});
}

} // namespace gb::venue
