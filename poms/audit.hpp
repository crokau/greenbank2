// greenbank2/poms/audit.hpp — append-only text audit log.
//
// Tab-separated: <ts_ns>\t<tag>\t<key=val key=val ...>
//
// Wire-compatible with v1's audit format so research/scripts/
// compare_live_sim.py and live_dashboard.py keep parsing the file. Tags:
//   submit, check_pass, check_reject, ack, fill, heartbeat,
//   kill_engaged, note.
//
// open("-") writes to stdout; otherwise opens (append) the file with line
// buffering so tail -F shows fresh lines immediately.
#pragma once

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include "../core/action.hpp"
#include "../core/event.hpp"
#include "../core/types.hpp"

namespace gb {

class AuditLog {
public:
    AuditLog() = default;
    AuditLog(const AuditLog&) = delete;
    AuditLog& operator=(const AuditLog&) = delete;
    ~AuditLog() { close(); }

    // path "-" routes to stdout; otherwise fopen "a".
    // buffered=true (default) → full block buffering (much faster for sim
    // backtests that emit millions of lines). buffered=false → line buffering
    // so `tail -F` shows fresh lines immediately in live mode.
    void open(const std::string& path, bool buffered = true) {
        close();
        if (path == "-") { f_ = stdout; owned_ = false; return; }
        f_ = std::fopen(path.c_str(), "a");
        if (!f_) throw std::runtime_error("AuditLog: cannot open " + path);
        owned_ = true;
        if (buffered) {
            // 1 MiB block buffer; ~40-100× faster than line buffering when
            // emitting millions of audit lines (kyle_basket sim).
            std::setvbuf(f_, nullptr, _IOFBF, 1u << 20);
        } else {
            std::setvbuf(f_, nullptr, _IOLBF, 0);
        }
    }
    void close() noexcept {
        if (f_ && owned_) std::fclose(f_);
        f_ = nullptr; owned_ = false;
    }
    bool is_open() const noexcept { return f_ != nullptr; }
    void flush() noexcept { if (f_) std::fflush(f_); }

    void submit(const OrderIntent& i) {
        line("submit", i.ts,
             "client_id=%u market=%u kind=%s side=%s price=%lld qty=%lld",
             unsigned(i.client_id), unsigned(i.mkt.v),
             type_name(i.type), side_name(i.side),
             ll(i.price.v), ll(i.qty.v));
    }
    void check_pass(std::string_view name, const OrderIntent& i) {
        line("check_pass", i.ts, "client_id=%u check=%.*s",
             unsigned(i.client_id), int(name.size()), name.data());
    }
    void check_reject(std::string_view name, const OrderIntent& i,
                       std::string_view reason) {
        line("check_reject", i.ts,
             "client_id=%u check=%.*s reason=\"%.*s\"",
             unsigned(i.client_id),
             int(name.size()), name.data(),
             int(reason.size()), reason.data());
    }
    void ack(const Ack& a) {
        line("ack", a.ts,
             "client_id=%u order_id=%llu state=%u reason=%u",
             unsigned(a.client_id), ull(a.oid.v),
             unsigned(static_cast<std::uint8_t>(a.state)),
             unsigned(a.reason));
    }
    void fill(const Fill& f) {
        line("fill", f.ts,
             "client_id=%u order_id=%llu side=%s price=%lld qty=%lld maker=%u fee=%.6f",
             unsigned(f.client_id), ull(f.oid.v),
             side_name(f.side), ll(f.price.v), ll(f.qty.v),
             unsigned(f.maker ? 1 : 0), f.fee_usd);
    }
    void heartbeat(TsNs ts, std::int64_t inv_total, double cash, double mtm) {
        line("heartbeat", ts, "inventory=%lld cash=%.4f mtm=%.4f",
             ll(inv_total), cash, mtm);
    }
    void kill_engaged(TsNs ts, std::string_view reason) {
        line("kill_engaged", ts, "reason=\"%.*s\"",
             int(reason.size()), reason.data());
    }
    // `payload` is emitted RAW (already-formatted key=val sequence). Callers
    // use this when they want full control of the body.
    void note(TsNs ts, std::string_view payload) {
        if (!f_) return;
        std::fprintf(f_, "%lld\tnote\t%.*s\n",
                     ll(ts.v), int(payload.size()), payload.data());
    }

private:
    template <class... A>
    void line(const char* tag, TsNs ts, const char* fmt, A&&... args) {
        if (!f_) return;
        std::fprintf(f_, "%lld\t%s\t", ll(ts.v), tag);
        std::fprintf(f_, fmt, std::forward<A>(args)...);
        std::fputc('\n', f_);
    }
    static long long          ll (std::int64_t v) noexcept { return static_cast<long long>(v); }
    static unsigned long long ull(std::int64_t v) noexcept { return static_cast<unsigned long long>(v); }
    static unsigned long long ull(std::uint64_t v) noexcept { return static_cast<unsigned long long>(v); }

    std::FILE* f_     = nullptr;
    bool       owned_ = false;
};

} // namespace gb
