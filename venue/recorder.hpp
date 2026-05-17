// greenbank2/venue/recorder.hpp — per-(market, kind) .gbn writer.
//
// One Recorder object per live venue. It opens three buffered files per
// market:
//   <prefix>_<symbol>_trades.gbn   (TradeRec)
//   <prefix>_<symbol>_book.gbn     (BookRec)
//   <prefix>_<symbol>_meta.gbn     (MetaRec)
//
// Header layout is gb::venue::canon::GBNHeader (128 bytes). The record_count
// field is patched on close — the live writer doesn't know how many records
// it will see, so we count as we go and fseek the header at the end.
//
// Constructor is given parallel symbol/tick/lot arrays. Pre-allocate so no
// allocation happens during steady-state record() calls.
//
// Header-only; the file pointers are owned by std::unique_ptr<File> RAII
// wrappers so a venue can hold a `std::optional<Recorder>` without trouble.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "../core/event.hpp"
#include "../core/types.hpp"
#include "canonical.hpp"

namespace gb::venue {

class Recorder {
public:
    struct SymbolSpec {
        std::string symbol;
        double      tick_size = 1.0;
        double      lot_size  = 1.0;
    };

    // RAII FILE* wrapper.
    struct FileCloser {
        void operator()(std::FILE* f) const noexcept {
            if (f) std::fclose(f);
        }
    };
    using FilePtr = std::unique_ptr<std::FILE, FileCloser>;

    struct Channel {
        FilePtr        fp;
        std::uint64_t  count   = 0;
        std::uint32_t  schema  = 0;
        std::uint32_t  rec_sz  = 0;
    };

    // Disable copy. Move is fine.
    Recorder(const Recorder&)            = delete;
    Recorder& operator=(const Recorder&) = delete;
    Recorder(Recorder&&)                 = default;
    Recorder& operator=(Recorder&&)      = default;

    // Build a Recorder writing under `out_prefix`. One file per symbol per
    // channel; `mkt_index` is the position in `symbols` that a market id will
    // resolve to (i.e. `record()` finds the channel by MarketId.v).
    Recorder(std::string                       out_prefix,
             std::span<const SymbolSpec>       symbols)
        : prefix_(std::move(out_prefix)) {
        channels_.reserve(symbols.size());
        for (const auto& s : symbols) {
            PerMarket pm;
            pm.spec   = s;
            pm.trades = open_channel(s, canon::SCHEMA_TRADE,
                                      sizeof(canon::TradeRec), "trades");
            pm.book   = open_channel(s, canon::SCHEMA_BOOK,
                                      sizeof(canon::BookRec),  "book");
            pm.meta   = open_channel(s, canon::SCHEMA_META,
                                      sizeof(canon::MetaRec),  "meta");
            pm.lifecycle = open_channel(s, canon::SCHEMA_LIFECYCLE,
                                          sizeof(canon::LifecycleRec), "lifecycle");
            channels_.push_back(std::move(pm));
        }
    }

    ~Recorder() { flush_and_patch(); }

    // Dispatch on the Event variant; append to the right file. No-op for
    // events that don't have a recording channel (Tick / Ack / Fill — those
    // are part of the audit log instead).
    void record(const Event& e) noexcept {
        const MarketId m = event_market(e);
        if (m.v >= channels_.size()) return;
        auto& ch = channels_[m.v];

        std::visit([&](const auto& ev) noexcept {
            using T = std::decay_t<decltype(ev)>;
            if constexpr (std::is_same_v<T, Trade>) {
                canon::TradeRec r{};
                r.exchange_ts_ns = ev.exchange_ts.v;
                r.recv_ts_ns     = ev.recv_ts.v;
                r.price_ticks    = ev.price.v;
                r.qty_lots       = ev.qty.v;
                r.id             = ev.id;
                r.aggressor      = (ev.aggressor == Side::Bid) ? 0 : 1;
                write_rec(ch.trades, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, BookDiff>) {
                canon::BookRec r{};
                r.exchange_ts_ns = ev.exchange_ts.v;
                r.recv_ts_ns     = ev.recv_ts.v;
                r.price_ticks    = ev.price.v;
                r.qty_lots       = ev.qty.v;
                r.side           = (ev.side == Side::Bid) ? 0 : 1;
                r.is_snapshot    = 0;
                write_rec(ch.book, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, BookSnapshot>) {
                canon::BookRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.is_snapshot    = 1;
                for (const auto& lvl : ev.bids) {
                    r.side = 0; r.price_ticks = lvl.price.v; r.qty_lots = lvl.qty.v;
                    write_rec(ch.book, &r, sizeof(r));
                }
                for (const auto& lvl : ev.asks) {
                    r.side = 1; r.price_ticks = lvl.price.v; r.qty_lots = lvl.qty.v;
                    write_rec(ch.book, &r, sizeof(r));
                }
            } else if constexpr (std::is_same_v<T, OpenInterest>) {
                canon::MetaRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.kind           = static_cast<std::uint8_t>(canon::MetaKind::OpenInterest);
                r.a              = ev.contracts;
                write_rec(ch.meta, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, Funding>) {
                canon::MetaRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.kind           = static_cast<std::uint8_t>(canon::MetaKind::Funding);
                r.a              = ev.rate;
                r.b              = ev.predicted;
                r.next_ts_ns     = ev.next_funding.v;
                write_rec(ch.meta, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, MarkPrice>) {
                canon::MetaRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.kind           = static_cast<std::uint8_t>(canon::MetaKind::MarkPrice);
                r.price_ticks    = ev.price.v;
                write_rec(ch.meta, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, Liquidation>) {
                canon::MetaRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.kind           = static_cast<std::uint8_t>(canon::MetaKind::Liquidation);
                r.side           = (ev.side == Side::Bid) ? 0 : 1;
                r.price_ticks    = ev.price.v;
                r.b              = static_cast<double>(ev.qty.v);
                write_rec(ch.meta, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, Ack>) {
                canon::LifecycleRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.order_id       = ev.oid.v;
                r.client_id      = ev.client_id;
                r.kind           = static_cast<std::uint8_t>(canon::LifecycleKind::Ack);
                r.state          = static_cast<std::uint8_t>(ev.state);
                r.reason         = ev.reason;
                write_rec(ch.lifecycle, &r, sizeof(r));
            } else if constexpr (std::is_same_v<T, Fill>) {
                canon::LifecycleRec r{};
                r.exchange_ts_ns = ev.ts.v;
                r.recv_ts_ns     = ev.ts.v;
                r.order_id       = ev.oid.v;
                r.client_id      = ev.client_id;
                r.price_ticks    = ev.price.v;
                r.qty_lots       = ev.qty.v;
                r.fee_usd        = ev.fee_usd;
                r.kind           = static_cast<std::uint8_t>(canon::LifecycleKind::Fill);
                r.side           = (ev.side == Side::Bid) ? 0 : 1;
                r.maker          = ev.maker ? 1 : 0;
                write_rec(ch.lifecycle, &r, sizeof(r));
            } else {
                (void)ev;   // Tick — covered by the audit log's heartbeat.
            }
        }, e);
    }

    void flush() noexcept {
        for (auto& pm : channels_) {
            if (pm.trades.fp)    std::fflush(pm.trades.fp.get());
            if (pm.book.fp)      std::fflush(pm.book.fp.get());
            if (pm.meta.fp)      std::fflush(pm.meta.fp.get());
            if (pm.lifecycle.fp) std::fflush(pm.lifecycle.fp.get());
        }
    }

    // Patch every open channel's header.record_count then close. Idempotent.
    void close() noexcept { flush_and_patch(); }

private:
    struct PerMarket {
        SymbolSpec spec;
        Channel    trades;
        Channel    book;
        Channel    meta;
        Channel    lifecycle;   // v2: Ack + Fill records, for byte-equal replay
    };

    Channel open_channel(const SymbolSpec& s, std::uint32_t schema,
                          std::uint32_t rec_sz, const char* kind) const {
        Channel c;
        c.schema = schema;
        c.rec_sz = rec_sz;
        const std::string path = prefix_ + "_" + s.symbol + "_" + kind + ".gbn";
        std::FILE* f = std::fopen(path.c_str(), "wb");
        if (!f) return c;
        c.fp.reset(f);

        canon::GBNHeader hdr{};
        hdr.magic        = canon::MAGIC;
        hdr.version      = canon::VERSION;
        hdr.schema_id    = schema;
        hdr.record_size  = rec_sz;
        hdr.record_count = 0;            // patched on close
        // Tick / lot are stored as exact rationals; we degrade gracefully by
        // representing as `<int>/1` when the value is an integer, else multiply
        // by 1e9 / 1e9 (loses precision below 1e-9, fine for crypto).
        hdr.tick_size_num = static_cast<std::int64_t>(s.tick_size * 1'000'000'000);
        hdr.tick_size_den = 1'000'000'000;
        hdr.lot_size_num  = static_cast<std::int64_t>(s.lot_size  * 1'000'000'000);
        hdr.lot_size_den  = 1'000'000'000;
        std::memset(hdr.market_name, 0, sizeof(hdr.market_name));
        const std::size_t name_n = std::min(sizeof(hdr.market_name) - 1, s.symbol.size());
        std::memcpy(hdr.market_name, s.symbol.data(), name_n);
        std::memset(hdr.reserved, 0, sizeof(hdr.reserved));
        std::fwrite(&hdr, sizeof(hdr), 1, c.fp.get());
        return c;
    }

    void write_rec(Channel& c, const void* data, std::size_t n) noexcept {
        if (!c.fp) return;
        if (std::fwrite(data, n, 1, c.fp.get()) == 1) ++c.count;
    }

    void flush_and_patch() noexcept {
        for (auto& pm : channels_) {
            patch_one(pm.trades);
            patch_one(pm.book);
            patch_one(pm.meta);
            patch_one(pm.lifecycle);
        }
    }
    void patch_one(Channel& c) noexcept {
        if (!c.fp) return;
        std::fflush(c.fp.get());
        const long off =
            offsetof(canon::GBNHeader, record_count);
        if (std::fseek(c.fp.get(), off, SEEK_SET) == 0) {
            std::fwrite(&c.count, sizeof(c.count), 1, c.fp.get());
            std::fflush(c.fp.get());
        }
        c.fp.reset();   // closes the FILE*
    }

    std::string             prefix_;
    std::vector<PerMarket>  channels_;
};

} // namespace gb::venue
