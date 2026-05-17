// tests/test_poms_risk.cpp — green path + reject path for every RiskCheck.
//
// Uses a stub View that exposes the fields each check reads (book, inventory,
// last_md_ts, mtm, starting_mtm, fill_usd). The risk-check templates accept
// any duck-typed View — checks don't care about the concrete POMS type.
#include <array>
#include <cstdio>
#include <filesystem>
#include <string>

#include "../core/action.hpp"
#include "../core/book.hpp"
#include "../core/event.hpp"
#include "../poms/risk.hpp"
#include "test_harness.hpp"

using namespace gb;

namespace {

struct StubView {
    std::array<Book,           16> books{};
    std::array<std::int64_t,   16> inv{};
    std::array<std::int64_t,   16> md_ts_ns{};
    double cash_v = 0.0;
    double mtm_v  = 0.0;
    double starting_mtm_v = 0.0;
    std::size_t submits = 0;
    double notional = 0.0;

    const Book&  book(MarketId m) const noexcept { return books[m.v]; }
    Lots         inventory(MarketId m) const noexcept { return Lots{inv[m.v]}; }
    TsNs         last_md_ts(MarketId m) const noexcept { return TsNs{md_ts_ns[m.v]}; }
    double       cash() const noexcept { return cash_v; }
    double       mtm()  const noexcept { return mtm_v; }
    double       starting_mtm() const noexcept { return starting_mtm_v; }
    std::size_t  submits_today() const noexcept { return submits; }
    double       notional_today_usd() const noexcept { return notional; }
    double       fill_usd(const Fill& f) const noexcept {
        return static_cast<double>(f.price.v) * static_cast<double>(f.qty.v);
    }
};

OrderIntent mk_intent(Side side, Lots qty, Ticks px, TsNs ts = TsNs{1000},
                       OrderType ot = OrderType::Limit) {
    OrderIntent i;
    i.ts = ts;
    i.mkt = MarketId{0};
    i.type = ot;
    i.side = side;
    i.qty = qty;
    i.price = px;
    i.client_id = 1;
    return i;
}

void prime_book(StubView& v, std::int64_t bid, std::int64_t ask) {
    v.books[0].clear();
    v.books[0].apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Bid, Ticks{bid}, Lots{10}});
    v.books[0].apply(BookDiff{TsNs{0}, TsNs{0}, MarketId{0}, Side::Ask, Ticks{ask}, Lots{10}});
}

} // namespace

void run_poms_risk() {
    // ------------------------------------------------------ KillSwitch
    {
        const std::string path = "/tmp/gb2_killtest.kill";
        std::filesystem::remove(path);
        risk::KillSwitch ks{path};
        StubView v;
        std::string why;
        GB_REQUIRE(ks.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        // Engage.
        std::FILE* f = std::fopen(path.c_str(), "w"); std::fputc('x', f); std::fclose(f);
        why.clear();
        GB_REQUIRE(!ks.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("kill") != std::string::npos);
        std::filesystem::remove(path);
    }
    // ------------------------------------------------------ MaxPosition
    {
        risk::MaxPosition mp{Lots{100}};
        StubView v;
        std::string why;
        // Currently flat; +50 OK.
        GB_REQUIRE(mp.check(mk_intent(Side::Bid, Lots{50}, Ticks{100}), v, why));
        // Currently +60; +50 → +110 > 100 reject.
        v.inv[0] = 60;
        why.clear();
        GB_REQUIRE(!mp.check(mk_intent(Side::Bid, Lots{50}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("max position") != std::string::npos);
    }
    // ------------------------------------------------------ MaxNotionalToday
    {
        risk::MaxNotionalToday mnt{};
        mnt.cap_usd = 1000.0;
        StubView v;
        std::string why;
        GB_REQUIRE(mnt.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        Fill f;
        f.price = Ticks{100}; f.qty = Lots{10};   // notional = 1000
        mnt.on_fill(f, v);
        why.clear();
        GB_REQUIRE(!mnt.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("notional") != std::string::npos);
    }
    // ------------------------------------------------------ MaxDailyLoss
    {
        risk::MaxDailyLoss mdl{};
        mdl.cap_usd = 100.0;
        StubView v;
        v.starting_mtm_v = 0.0;
        v.mtm_v          = -50.0;
        std::string why;
        GB_REQUIRE(mdl.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        v.mtm_v = -200.0;
        why.clear();
        GB_REQUIRE(!mdl.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("daily-loss") != std::string::npos);
    }
    // ------------------------------------------------------ MaxOrderRate
    {
        risk::MaxOrderRate mor{};
        mor.per_sec = 3;
        StubView v;
        std::string why;
        GB_REQUIRE(mor.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}, TsNs{1'000}), v, why));
        GB_REQUIRE(mor.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}, TsNs{2'000}), v, why));
        GB_REQUIRE(mor.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}, TsNs{3'000}), v, why));
        why.clear();
        GB_REQUIRE(!mor.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}, TsNs{4'000}), v, why));
        GB_REQUIRE(why.find("rate") != std::string::npos);
        // Slide window forward 1 sec — old entries expire.
        GB_REQUIRE(mor.check(mk_intent(Side::Bid, Lots{1}, Ticks{100},
                                       TsNs{1'500'000'000}), v, why));
    }
    // ------------------------------------------------------ MaxOrdersPerSession
    {
        risk::MaxOrdersPerSession mops{};
        mops.cap = 2;
        StubView v;
        std::string why;
        GB_REQUIRE(mops.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(mops.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        why.clear();
        GB_REQUIRE(!mops.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("session") != std::string::npos);
    }
    // ------------------------------------------------------ MaxSpreadTicks
    {
        risk::MaxSpreadTicks mst{};
        mst.cap = 5;
        StubView v;
        std::string why;
        prime_book(v, 100, 103);     // spread = 3 ≤ 5, OK
        GB_REQUIRE(mst.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        prime_book(v, 100, 110);     // spread = 10 > 5, reject
        why.clear();
        GB_REQUIRE(!mst.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("spread") != std::string::npos);
    }
    // ------------------------------------------------------ PriceDeviation
    {
        risk::PriceDeviation pd{};
        pd.bps = 100.0;   // 1%
        StubView v;
        std::string why;
        prime_book(v, 99, 101);    // mid = 100
        GB_REQUIRE(pd.check(mk_intent(Side::Bid, Lots{1}, Ticks{99}), v, why));
        why.clear();
        GB_REQUIRE(!pd.check(mk_intent(Side::Bid, Lots{1}, Ticks{200}), v, why));
        GB_REQUIRE(why.find("deviation") != std::string::npos);
    }
    // ------------------------------------------------------ SignalStaleness
    {
        risk::SignalStaleness ss{};
        ss.max_ns = 1'000'000;
        StubView v;
        std::string why;
        v.md_ts_ns[0] = 1'000;
        GB_REQUIRE(ss.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}, TsNs{500'000}), v, why));
        why.clear();
        GB_REQUIRE(!ss.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}, TsNs{5'000'000}), v, why));
        GB_REQUIRE(why.find("stale") != std::string::npos);
    }
    // ------------------------------------------------------ MarketState
    {
        risk::MarketState ms;
        StubView v;
        std::string why;
        // empty book → reject
        GB_REQUIRE(!ms.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("one-sided") != std::string::npos);
        prime_book(v, 99, 101);
        why.clear();
        GB_REQUIRE(ms.check(mk_intent(Side::Bid, Lots{1}, Ticks{100}), v, why));
    }
    // ------------------------------------------------------ InventoryBand
    {
        // Configure mkt 0 to require inventory ∈ [0, 100] (long-only, capped).
        risk::InventoryBand ib;
        ib.set(MarketId{0}, /*floor=*/0, /*ceil=*/100);
        StubView v;
        std::string why;
        // Currently flat: buying 50 → after=50 ∈ [0,100] ✓
        v.inv[0] = 0;
        GB_REQUIRE(ib.check(mk_intent(Side::Bid, Lots{50}, Ticks{100}), v, why));
        // Currently flat: selling 1 → after=-1 < floor=0 ✗
        why.clear();
        GB_REQUIRE(!ib.check(mk_intent(Side::Ask, Lots{1}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("floor") != std::string::npos);
        // Long 80: buying 21 → after=101 > ceil=100 ✗
        v.inv[0] = 80;
        why.clear();
        GB_REQUIRE(!ib.check(mk_intent(Side::Bid, Lots{21}, Ticks{100}), v, why));
        GB_REQUIRE(why.find("ceiling") != std::string::npos);
        // Long 50, selling 50 → after=0 = floor ✓ (boundary inclusive)
        v.inv[0] = 50;
        why.clear();
        GB_REQUIRE(ib.check(mk_intent(Side::Ask, Lots{50}, Ticks{100}), v, why));
        // Unconfigured market should always pass.
        risk::InventoryBand none;
        why.clear();
        GB_REQUIRE(none.check(mk_intent(Side::Bid, Lots{1'000'000'000}, Ticks{100}), v, why));
    }
}
