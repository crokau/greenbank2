// tools/ingest/main.cpp — Tardis CSV.gz → canonical .gbn (v2 schema).
//
//   gb_ingest --input <file.csv.gz> --output <file.gbn> --kind {trade|book}
//             --market "binance-futures:BTCUSDT"
//             [--tick-num 1 --tick-den 10 --lot-num 1 --lot-den 1000]
//
// The output is bit-identical in schema to what the live HL Recorder writes
// (gb::venue::canon::TradeRec / BookRec). This is what makes the Tardis-fed
// sim and the live-recording sim interchangeable: same .gbn, same SimVenue
// loader, same Strategy code path.
//
// Both `exchange_ts_ns` and `recv_ts_ns` are preserved end-to-end (Tardis
// `timestamp` → exchange_ts, `local_timestamp` → recv_ts).

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>

#include "../../core/util/tid_dedup.hpp"
#include "../../venue/canonical.hpp"
#include "gz_reader.hpp"
#include "tardis_csv.hpp"

namespace {

constexpr std::int64_t US_TO_NS = 1000;

struct Quantization {
    std::int64_t tick_num = 1;
    std::int64_t tick_den = 10;     // 0.1   (binance-futures BTCUSDT default)
    std::int64_t lot_num  = 1;
    std::int64_t lot_den  = 1000;   // 0.001 (BTC default)
};

inline std::int64_t price_to_ticks(double px, const Quantization& q) {
    return static_cast<std::int64_t>(
        std::llround(px * static_cast<double>(q.tick_den)
                          / static_cast<double>(q.tick_num)));
}
inline std::int64_t qty_to_lots(double qty, const Quantization& q) {
    return static_cast<std::int64_t>(
        std::llround(qty * static_cast<double>(q.lot_den)
                           / static_cast<double>(q.lot_num)));
}

struct Args {
    std::string  input;
    std::string  output;
    std::string  kind;
    std::string  market = "binance-futures:BTCUSDT";
    Quantization q{};
};

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "gb_ingest: %s\n", msg.c_str());
    std::exit(2);
}

Args parse_args(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        const std::string k = argv[i];
        auto need_val = [&](const char* name) {
            if (i + 1 >= argc) die(std::string("missing value for ") + name);
            return std::string(argv[++i]);
        };
        if      (k == "--input")    a.input    = need_val("--input");
        else if (k == "--output")   a.output   = need_val("--output");
        else if (k == "--kind")     a.kind     = need_val("--kind");
        else if (k == "--market")   a.market   = need_val("--market");
        else if (k == "--tick-num") a.q.tick_num = std::stoll(need_val("--tick-num"));
        else if (k == "--tick-den") a.q.tick_den = std::stoll(need_val("--tick-den"));
        else if (k == "--lot-num")  a.q.lot_num  = std::stoll(need_val("--lot-num"));
        else if (k == "--lot-den")  a.q.lot_den  = std::stoll(need_val("--lot-den"));
        else die("unknown arg: " + k);
    }
    if (a.input.empty())  die("--input required");
    if (a.output.empty()) die("--output required");
    if (a.kind != "trade" && a.kind != "book") die("--kind must be trade or book");
    return a;
}

// Header writer + record-count patcher. Matches what the live Recorder does
// (greenbank2/venue/recorder.hpp::open_channel + patch_one) so output .gbn
// files are byte-equivalent between live and Tardis paths.
class CanonicalWriter {
public:
    CanonicalWriter(const std::string& path,
                     std::uint32_t schema_id,
                     std::uint32_t record_size,
                     const Quantization& q,
                     std::string_view market_name)
    : path_(path), record_size_(record_size) {
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) throw std::runtime_error("fopen failed: " + path);
        gb::venue::canon::GBNHeader h{};
        h.magic         = gb::venue::canon::MAGIC;
        h.version       = gb::venue::canon::VERSION;
        h.schema_id     = schema_id;
        h.record_size   = record_size;
        h.record_count  = 0;
        h.tick_size_num = q.tick_num;
        h.tick_size_den = q.tick_den;
        h.lot_size_num  = q.lot_num;
        h.lot_size_den  = q.lot_den;
        const std::size_t n = std::min(market_name.size(), sizeof(h.market_name) - 1);
        std::memcpy(h.market_name, market_name.data(), n);
        if (std::fwrite(&h, sizeof(h), 1, f_) != 1)
            throw std::runtime_error("write header failed");
    }
    CanonicalWriter(const CanonicalWriter&)            = delete;
    CanonicalWriter& operator=(const CanonicalWriter&) = delete;
    ~CanonicalWriter() { try { close(); } catch (...) {} }

    void write(const void* rec) {
        if (std::fwrite(rec, record_size_, 1, f_) != 1)
            throw std::runtime_error("write record failed");
        ++count_;
    }

    void close() {
        if (!f_) return;
        std::fflush(f_);
        if (std::fseek(f_, offsetof(gb::venue::canon::GBNHeader, record_count),
                        SEEK_SET) != 0)
            throw std::runtime_error("fseek failed");
        const std::uint64_t c = count_;
        if (std::fwrite(&c, sizeof(c), 1, f_) != 1)
            throw std::runtime_error("patch record_count failed");
        std::fclose(f_);
        f_ = nullptr;
    }

    std::uint64_t count() const noexcept { return count_; }

private:
    std::string   path_;
    std::FILE*    f_ = nullptr;
    std::uint32_t record_size_ = 0;
    std::uint64_t count_ = 0;
};

void ingest_trades(const Args& a) {
    gb::tools::ingest::GzLineReader gz(a.input.c_str());
    CanonicalWriter w(a.output, gb::venue::canon::SCHEMA_TRADE,
                       sizeof(gb::venue::canon::TradeRec), a.q, a.market);
    // Tardis CSVs occasionally contain duplicated rows (same tid) at the
    // edges of their daily files; the 2026-06-04 capture exposed the same
    // failure mode in live recordings (~100 dup tids per market per day on
    // WS reconnect). Filter both at the canonical-write boundary so all
    // downstream sim consumers see a clean tid stream.
    gb::util::TidDedup dedup;

    std::string_view line;
    bool first = true;
    std::uint64_t in = 0, out = 0, bad = 0, dup = 0;
    while (gz.next_line(line)) {
        if (first) { first = false; continue; }   // header
        ++in;
        try {
            auto raw = gb::tools::ingest::tardis::parse_trade(line);
            if (!dedup.note(raw.id)) { ++dup; continue; }
            gb::venue::canon::TradeRec r{};
            r.exchange_ts_ns = raw.ts_us      * US_TO_NS;
            r.recv_ts_ns     = raw.recv_ts_us * US_TO_NS;
            r.price_ticks    = price_to_ticks(raw.price, a.q);
            r.qty_lots       = qty_to_lots(raw.amount, a.q);
            r.id             = raw.id;
            r.aggressor      = (raw.aggressor == gb::Side::Ask) ? 1 : 0;
            w.write(&r);
            ++out;
        } catch (const std::exception& e) {
            if (++bad <= 5)
                std::fprintf(stderr, "row %llu: %s\n",
                             static_cast<unsigned long long>(in), e.what());
        }
    }
    w.close();
    std::fprintf(stderr,
                 "trades: %llu in -> %llu out (%llu bad, %llu dup)\n",
                 static_cast<unsigned long long>(in),
                 static_cast<unsigned long long>(out),
                 static_cast<unsigned long long>(bad),
                 static_cast<unsigned long long>(dup));
}

void ingest_book(const Args& a) {
    gb::tools::ingest::GzLineReader gz(a.input.c_str());
    CanonicalWriter w(a.output, gb::venue::canon::SCHEMA_BOOK,
                       sizeof(gb::venue::canon::BookRec), a.q, a.market);

    std::string_view line;
    bool first = true;
    std::uint64_t in = 0, out = 0, bad = 0;
    while (gz.next_line(line)) {
        if (first) { first = false; continue; }
        ++in;
        try {
            auto raw = gb::tools::ingest::tardis::parse_book(line);
            gb::venue::canon::BookRec r{};
            r.exchange_ts_ns = raw.ts_us      * US_TO_NS;
            r.recv_ts_ns     = raw.recv_ts_us * US_TO_NS;
            r.price_ticks    = price_to_ticks(raw.price, a.q);
            r.qty_lots       = qty_to_lots(raw.amount, a.q);
            r.side           = (raw.side == gb::Side::Ask) ? 1 : 0;
            r.is_snapshot    = raw.is_snapshot ? 1 : 0;
            w.write(&r);
            ++out;
        } catch (const std::exception& e) {
            if (++bad <= 5)
                std::fprintf(stderr, "row %llu: %s\n",
                             static_cast<unsigned long long>(in), e.what());
        }
    }
    w.close();
    std::fprintf(stderr, "book: %llu in -> %llu out (%llu bad)\n",
                 static_cast<unsigned long long>(in),
                 static_cast<unsigned long long>(out),
                 static_cast<unsigned long long>(bad));
}

} // namespace

int main(int argc, char** argv) try {
    auto a  = parse_args(argc, argv);
    auto t0 = std::chrono::steady_clock::now();
    if (a.kind == "trade") ingest_trades(a);
    else                    ingest_book(a);
    auto t1 = std::chrono::steady_clock::now();
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count();
    std::fprintf(stderr, "done in %lld ms\n", static_cast<long long>(ms));
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "fatal: %s\n", e.what());
    return 1;
}
