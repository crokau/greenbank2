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
#include <memory>
#include <queue>
#include <stdexcept>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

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

// --------------------------------------------------------------------------
// MmapFile — tiny RAII wrapper around mmap. Read-only.
// --------------------------------------------------------------------------
struct MmapFile {
    void*       base    = nullptr;
    std::size_t size    = 0;
    int         fd      = -1;

    MmapFile() = default;
    MmapFile(const MmapFile&)            = delete;
    MmapFile& operator=(const MmapFile&) = delete;
    MmapFile(MmapFile&& o) noexcept
        : base(o.base), size(o.size), fd(o.fd) {
        o.base = nullptr; o.size = 0; o.fd = -1;
    }
    ~MmapFile() {
        if (base && base != MAP_FAILED) ::munmap(base, size);
        if (fd >= 0) ::close(fd);
    }

    // Returns false if the file is missing; throws on other errors.
    bool open(const std::string& path) {
        fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) return false;
        struct stat st{};
        if (::fstat(fd, &st) != 0) {
            ::close(fd); fd = -1;
            throw std::runtime_error("sim_venue: fstat failed: " + path);
        }
        size = static_cast<std::size_t>(st.st_size);
        if (size == 0) {
            base = nullptr;
            return true;
        }
        base = ::mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
        if (base == MAP_FAILED) {
            ::close(fd); fd = -1;
            throw std::runtime_error("sim_venue: mmap failed: " + path);
        }
        // Hint the kernel for sequential access — cuts cold-cache cost
        // dramatically on multi-GB files.
        ::madvise(base, size, MADV_SEQUENTIAL);
        return true;
    }
};

// --------------------------------------------------------------------------
// MdCursor — streaming reader over one .gbn channel for one market.
//
// Holds an mmap'd file + a current record offset; advance() steps one record;
// current_event() materialises an Event lazily. Used by the k-way merger
// below so we can dispatch hundreds of millions of records without loading
// them all into RAM (the old `vector<Sortable> all` approach OOM'd at 22 GB
// of staged input).
// --------------------------------------------------------------------------
class MdCursor {
public:
    enum class Kind : std::uint8_t { Trade = 0, Book = 1, Meta = 2, Lifecycle = 3 };

    MdCursor(MmapFile&& mf, MarketId mkt, Kind kind,
              double /*tick*/, double /*lot*/,
              std::uint32_t expect_schema, std::uint32_t expect_record_size)
        : mf_(std::move(mf)), mkt_(mkt), kind_(kind) {
        if (!mf_.base) { done_ = true; return; }
        if (mf_.size < sizeof(canon::GBNHeader))
            throw std::runtime_error("sim_venue: short file (no header)");
        std::memcpy(&hdr_, mf_.base, sizeof(hdr_));
        if (hdr_.magic != canon::MAGIC)
            throw std::runtime_error("sim_venue: bad magic in mmap'd file");
        if (hdr_.schema_id != expect_schema || hdr_.record_size != expect_record_size)
            throw std::runtime_error("sim_venue: schema mismatch in mmap'd file");
        rec_count_ = hdr_.record_count;
        if (rec_count_ == 0) { done_ = true; return; }
        rec_base_ = reinterpret_cast<const std::uint8_t*>(mf_.base) + sizeof(canon::GBNHeader);
        load_current_ts();
    }
    MdCursor(const MdCursor&)            = delete;
    MdCursor& operator=(const MdCursor&) = delete;
    MdCursor(MdCursor&& o)               = default;

    bool   done() const noexcept { return done_; }
    TsNs   ts()   const noexcept { return cur_ts_; }
    MarketId mkt() const noexcept { return mkt_; }
    Kind   kind() const noexcept { return kind_; }

    Event current_event() const {
        if (kind_ == Kind::Trade) {
            canon::TradeRec r;
            std::memcpy(&r, rec_base_ + cur_ * sizeof(canon::TradeRec), sizeof(r));
            Trade t;
            t.recv_ts     = TsNs{r.recv_ts_ns};
            t.exchange_ts = TsNs{r.exchange_ts_ns};
            t.mkt         = mkt_;
            t.price       = Ticks{r.price_ticks};
            t.qty         = Lots{r.qty_lots};
            t.aggressor   = (r.aggressor == 0) ? Side::Bid : Side::Ask;
            t.id          = r.id;
            return Event{t};
        } else if (kind_ == Kind::Book) {
            canon::BookRec r;
            std::memcpy(&r, rec_base_ + cur_ * sizeof(canon::BookRec), sizeof(r));
            BookDiff d;
            d.recv_ts     = TsNs{r.recv_ts_ns};
            d.exchange_ts = TsNs{r.exchange_ts_ns};
            d.mkt         = mkt_;
            d.side        = (r.side == 0) ? Side::Bid : Side::Ask;
            d.price       = Ticks{r.price_ticks};
            d.qty         = Lots{r.qty_lots};
            // Forward the snapshot flag so SimVenue can insert a clearing
            // BookSnapshot at the start of each snapshot batch. Without
            // this, Tardis snapshot rows merge into the existing book and
            // stale levels persist forever.
            d.is_snapshot = (r.is_snapshot != 0);
            return Event{d};
        } else if (kind_ == Kind::Meta) {
            canon::MetaRec r;
            std::memcpy(&r, rec_base_ + cur_ * sizeof(canon::MetaRec), sizeof(r));
            const TsNs ts{r.recv_ts_ns};
            switch (r.kind) {
                case 1: return Event{OpenInterest{ts, mkt_, r.a}};
                case 2: return Event{Funding{ts, mkt_, r.a, r.b, TsNs{r.next_ts_ns}}};
                case 3: return Event{MarkPrice{ts, mkt_, Ticks{r.price_ticks}}};
                case 4: return Event{Liquidation{ts, mkt_,
                                                   (r.side == 0) ? Side::Bid : Side::Ask,
                                                   Ticks{r.price_ticks},
                                                   Lots{static_cast<std::int64_t>(r.b)}}};
            }
            return Event{Tick{ts}};   // fallback; shouldn't happen on valid input
        } else {  // Lifecycle: Ack or Fill, used by SourceKind::Replay
            canon::LifecycleRec r;
            std::memcpy(&r, rec_base_ + cur_ * sizeof(canon::LifecycleRec), sizeof(r));
            const TsNs ts{r.recv_ts_ns};
            if (r.kind == static_cast<std::uint8_t>(canon::LifecycleKind::Ack)) {
                Ack a;
                a.ts        = ts;
                a.mkt       = mkt_;
                a.oid       = OrderId{r.order_id};
                a.client_id = r.client_id;
                a.state     = static_cast<AckState>(r.state);
                a.reason    = r.reason;
                return Event{a};
            }
            Fill f;
            f.ts        = ts;
            f.mkt       = mkt_;
            f.oid       = OrderId{r.order_id};
            f.client_id = r.client_id;
            f.price     = Ticks{r.price_ticks};
            f.qty       = Lots{r.qty_lots};
            f.side      = (r.side == 0) ? Side::Bid : Side::Ask;
            f.maker     = r.maker != 0;
            f.fee_usd   = r.fee_usd;
            return Event{f};
        }
    }

    void advance() noexcept {
        ++cur_;
        if (cur_ >= rec_count_) { done_ = true; return; }
        load_current_ts();
    }

private:
    void load_current_ts() noexcept {
        // recv_ts_ns is at offset 8 of every record schema (after exchange_ts_ns).
        std::int64_t recv;
        std::size_t rsz = 0;
        switch (kind_) {
            case Kind::Trade:     rsz = sizeof(canon::TradeRec);     break;
            case Kind::Book:      rsz = sizeof(canon::BookRec);      break;
            case Kind::Meta:      rsz = sizeof(canon::MetaRec);      break;
            case Kind::Lifecycle: rsz = sizeof(canon::LifecycleRec); break;
        }
        std::memcpy(&recv, rec_base_ + cur_ * rsz + 8, sizeof(recv));
        cur_ts_ = TsNs{recv};
    }

    MmapFile               mf_;
    canon::GBNHeader       hdr_{};
    const std::uint8_t*    rec_base_   = nullptr;
    std::uint64_t          rec_count_  = 0;
    std::uint64_t          cur_        = 0;
    TsNs                   cur_ts_{0};
    MarketId               mkt_{};
    Kind                   kind_       = Kind::Trade;
    bool                   done_       = false;
};

} // namespace

// --------------------------------------------------------------------------
// MdReader — streaming k-way merge across per-(market, channel) MdCursors.
// next(out, out_ts) returns the chronologically-next event across all open
// cursors. O(K log K) per call where K = number of files (≤ 3 × markets).
// --------------------------------------------------------------------------
class MdReader {
public:
    void add(std::unique_ptr<MdCursor> c) {
        if (!c || c->done()) return;
        cursors_.push_back(std::move(c));
        const std::size_t idx = cursors_.size() - 1;
        heap_.push({cursors_[idx]->ts(),
                     cursors_[idx]->mkt().v,
                     static_cast<std::uint8_t>(cursors_[idx]->kind()),
                     idx});
    }

    bool next(Event& out, TsNs& out_ts) {
        if (heap_.empty()) return false;
        auto top = heap_.top();
        heap_.pop();
        auto& c = *cursors_[top.cursor_idx];
        out    = c.current_event();
        out_ts = c.ts();
        c.advance();
        if (!c.done()) {
            heap_.push({c.ts(),
                         c.mkt().v,
                         static_cast<std::uint8_t>(c.kind()),
                         top.cursor_idx});
        }
        return true;
    }

    bool empty() const noexcept { return heap_.empty(); }

private:
    struct HeapEntry {
        TsNs            ts;
        std::uint32_t   mkt;
        std::uint8_t    kind;
        std::size_t     cursor_idx;
    };
    struct Greater {
        bool operator()(const HeapEntry& a, const HeapEntry& b) const noexcept {
            if (a.ts.v   != b.ts.v)   return a.ts.v   > b.ts.v;
            if (a.mkt    != b.mkt)    return a.mkt    > b.mkt;
            return a.kind > b.kind;
        }
    };

    std::vector<std::unique_ptr<MdCursor>>                     cursors_;
    std::priority_queue<HeapEntry, std::vector<HeapEntry>, Greater> heap_;
};

SimVenue::~SimVenue() = default;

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

    // Streaming: build an MdReader that mmap's each per-market per-channel
    // .gbn file and exposes a k-way merged stream. The reader holds only
    // ~K cursors (≤ 3 × markets) — no all-events-into-RAM, so multi-GB
    // backtests no longer OOM.
    md_reader_ = std::make_unique<MdReader>();
    namespace fs = std::filesystem;
    for (std::size_t i = 0; i < cfg_.markets.size(); ++i) {
        const MarketId mkt = cfg_.markets[i];
        const std::string base = cfg_.source_dir + "/" + cfg_.symbols[i];
        const double tick = (i < cfg_.market_specs.size()) ? cfg_.market_specs[i].tick_size : 1.0;
        const double lot  = (i < cfg_.market_specs.size()) ? cfg_.market_specs[i].lot_size  : 1.0;

        auto make_cursor = [&](const std::string& path,
                                 MdCursor::Kind kind,
                                 std::uint32_t schema,
                                 std::uint32_t rsz) -> std::unique_ptr<MdCursor> {
            MmapFile mf;
            if (!mf.open(path)) return nullptr;
            return std::make_unique<MdCursor>(std::move(mf), mkt, kind, tick, lot,
                                                 schema, rsz);
        };

        // Try single-file staged layout first: <source_dir>/<SYMBOL>_<suffix>.gbn.
        // Falls back to multi-file canonical layout: <source_dir>/<SYMBOL>/*<patterns>.
        // Multi-file mode lets gb run consume the per-day canonical cache
        // directly without a concat staging step that would double disk.
        auto try_channel = [&](MdCursor::Kind kind,
                                 std::uint32_t schema,
                                 std::uint32_t rsz,
                                 std::initializer_list<const char*> patterns) {
            // Single-file form: each pattern is a suffix, e.g. "_trades.gbn".
            for (const char* p : patterns) {
                std::string path = base + p;
                if (fs::exists(path)) {
                    md_reader_->add(make_cursor(path, kind, schema, rsz));
                    return;
                }
            }
            // Multi-file form: scan <base>/ for any name ending in any pattern.
            // E.g. data/canonical/BTCUSDT/2025-11-15_trades.gbn matches "_trades.gbn".
            if (!fs::exists(base) || !fs::is_directory(base)) return;
            std::vector<fs::path> matches;
            for (const auto& ent : fs::directory_iterator(base)) {
                if (!ent.is_regular_file()) continue;
                const std::string name = ent.path().filename().string();
                for (const char* pat : patterns) {
                    const std::string s = pat;
                    if (name.size() >= s.size() &&
                        name.compare(name.size() - s.size(), s.size(), s) == 0) {
                        matches.push_back(ent.path());
                        break;
                    }
                }
            }
            std::sort(matches.begin(), matches.end());  // chronological by date prefix
            for (const auto& p : matches) {
                md_reader_->add(make_cursor(p.string(), kind, schema, rsz));
            }
        };

        try_channel(MdCursor::Kind::Trade, canon::SCHEMA_TRADE,
                      sizeof(canon::TradeRec), {"_trades.gbn"});
        // Book channel: real L2 (_book.gbn), per-trade synthetic
        // (_synthbook.gbn), and sparse/average synthetic (_synthbook_avg.gbn)
        // all share schema, so we accept any of these suffixes.
        try_channel(MdCursor::Kind::Book, canon::SCHEMA_BOOK,
                      sizeof(canon::BookRec),
                      {"_book.gbn", "_synthbook.gbn", "_synthbook_avg.gbn"});
        try_channel(MdCursor::Kind::Meta, canon::SCHEMA_META,
                      sizeof(canon::MetaRec), {"_meta.gbn"});
        if (cfg_.source_kind == SourceKind::Replay) {
            try_channel(MdCursor::Kind::Lifecycle, canon::SCHEMA_LIFECYCLE,
                          sizeof(canon::LifecycleRec), {"_lifecycle.gbn"});
        }
    }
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

    // Fast path: when MD latency is identically zero (typical for backtests),
    // events don't need to round-trip through md_heap_ — we can dispatch them
    // directly after draining pending actions/fills. This is a ~7× speedup
    // because the heap push+pop per event was the dominant cost
    // (profile-confirmed: 99% of time in run_dispatch).
    const bool md_zero_latency = cfg_.latency.md.is_zero();

    auto dispatch_md_now = [&](const Event& ev) {
        // Switch on variant index is a direct jump-table — measurably faster
        // than std::visit's generic lambda template instantiation per type.
        // Indices match core/event.hpp: Trade=0, BookDiff=1, BookSnapshot=2,
        // OpenInterest=3, Funding=4, MarkPrice=5, Liquidation=6, Fill=7,
        // Ack=8, Tick=9. Only the market-side cases need matcher routing;
        // the rest are pass-through to emit().
        switch (ev.index()) {
            case 0: {  // Trade
                const Trade& e = *std::get_if<Trade>(&ev);
                auto it = mkt_to_idx_.find(e.mkt.v);
                if (it != mkt_to_idx_.end()) {
                    auto fills = matchers_[it->second].on_trade(e);
                    for (auto& f : fills) {
                        const std::int64_t d = cfg_.latency.fill.sample(rng_);
                        fill_heap_.push({TsNs{e.recv_ts.v + d}, ++seq_, Event{f}});
                    }
                }
                break;
            }
            case 1: {  // BookDiff
                const BookDiff& e = *std::get_if<BookDiff>(&ev);
                auto it = mkt_to_idx_.find(e.mkt.v);
                if (it != mkt_to_idx_.end()) matchers_[it->second].on_book_diff(e);
                break;
            }
            case 2: {  // BookSnapshot
                const BookSnapshot& e = *std::get_if<BookSnapshot>(&ev);
                auto it = mkt_to_idx_.find(e.mkt.v);
                if (it != mkt_to_idx_.end()) matchers_[it->second].on_book_snapshot(e);
                break;
            }
            default: break;
        }
        emit(ev);
    };

    // Two input paths:
    //   1. staged_ — in-process events injected via inject_event() (tests).
    //   2. md_reader_ — streaming k-way merge over mmap'd .gbn files (real
    //      backtests). Read one event at a time so multi-GB datasets don't
    //      blow up RAM.
    // Per-market tracker: last exchange_ts at which we emitted a clearing
    // BookSnapshot. A new snapshot batch is detected as the first BookDiff
    // with is_snapshot=true whose exchange_ts differs from this marker. We
    // emit an empty BookSnapshot before forwarding the row so the matcher's
    // book starts clean for the new batch — without this, stale levels from
    // earlier in the session persist forever and taker fills walk past the
    // real TOB to outer-edge prices. Tardis xyz: data is 100% snapshot rows
    // at 540 ms cadence; without this fix NVDA mid drifts -218 bp/day.
    std::unordered_map<std::uint32_t, std::int64_t> last_snap_ts;

    auto pump_one = [&](const Event& src) {
        const TsNs src_ts = event_ts(src);
        drain_due(src_ts);
        schedule_tick_up_to(src_ts);
        if (md_zero_latency) {
            // Drain any newly-scheduled ticks at <= src_ts that we just
            // queued via schedule_tick_up_to, so source events still come
            // after their preceding ticks.
            drain_due(src_ts);
            dispatch_md_now(src);
        } else {
            schedule_md(src);
        }
    };

    // Snapshot-aware wrapper: applies the matcher_snapshot_bug fix uniformly
    // to both injection paths (staged_ from inject_event AND md_reader_ from
    // .gbn). Previously the fix lived only on the md_reader loop, so tests
    // and other in-process callers got merged-snapshot semantics that drift
    // from production.
    auto pump_snap_aware = [&](const Event& src) {
        if (auto* d = std::get_if<BookDiff>(&src); d && d->is_snapshot) {
            auto& last = last_snap_ts[d->mkt.v];
            if (last != d->exchange_ts.v) {
                last = d->exchange_ts.v;
                BookSnapshot clear;
                clear.ts  = d->exchange_ts;
                clear.mkt = d->mkt;
                // Empty bids/asks → on_book_snapshot wipes the book.
                pump_one(Event{clear});
            }
        }
        pump_one(src);
    };

    for (const auto& src : staged_) pump_snap_aware(src);

    if (md_reader_) {
        Event ev; TsNs ts;
        while (md_reader_->next(ev, ts)) pump_snap_aware(ev);
    }
    // Drain to infinity.
    drain_due(TsNs{INT64_MAX});
}

} // namespace gb::venue
