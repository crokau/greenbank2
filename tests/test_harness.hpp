// greenbank2/tests/test_harness.hpp — counter-based asserts. Port of v1.
#pragma once
#include <cstdio>

namespace gb::test {

struct Counters { int passed = 0; int failed = 0; };
inline Counters& counters() { static Counters c; return c; }

#define GB_REQUIRE(expr)                                                          \
    do {                                                                          \
        if (!(expr)) {                                                            \
            ++::gb::test::counters().failed;                                      \
            std::fprintf(stderr, "FAIL %s:%d  %s\n", __FILE__, __LINE__, #expr);  \
        } else {                                                                  \
            ++::gb::test::counters().passed;                                      \
        }                                                                         \
    } while (0)

#define GB_REQUIRE_EQ(a, b)                                                       \
    do {                                                                          \
        const auto _a = (a); const auto _b = (b);                                 \
        if (!(_a == _b)) {                                                        \
            ++::gb::test::counters().failed;                                      \
            std::fprintf(stderr, "FAIL %s:%d  %s == %s\n",                        \
                         __FILE__, __LINE__, #a, #b);                             \
        } else {                                                                  \
            ++::gb::test::counters().passed;                                      \
        }                                                                         \
    } while (0)

} // namespace gb::test

void run_types();
void run_event_action();
void run_book();
void run_latency();
void run_signal_realized_vol();
void run_signal_large_trade_momentum();
void run_poms_risk();
void run_poms_mtm_mark();
void run_strategy_kyle_basket();
void run_strategy_pair_dispersion_fade();
void run_sim_venue();
void run_replay_determinism();
void run_wire();
void run_recorder();
void run_hl_venue();
void run_binance_venue();
void run_replay_lifecycle();
void run_two_clock_parity();
void run_strategy_vwap_sale();
void run_hl_signer();
void run_hl_native_oe();
void run_risex_signer();
void run_risex_signer_bench();
void run_log();
void run_portfolio();
void run_tid_dedup();
