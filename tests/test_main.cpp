// greenbank2/tests/test_main.cpp — drives every test suite, reports counters.
#include <cstdio>

#include "test_harness.hpp"

int main() {
    run_types();
    run_event_action();
    run_book();
    run_latency();
    run_signal_realized_vol();
    run_signal_large_trade_momentum();
    run_poms_risk();
    run_poms_mtm_mark();
    run_strategy_kyle_basket();
    run_strategy_pair_dispersion_fade();
    run_sim_venue();
    run_replay_determinism();
    run_wire();
    run_recorder();
    run_hl_venue();
    run_binance_venue();
    run_replay_lifecycle();
    run_two_clock_parity();
    run_strategy_vwap_sale();
    run_hl_signer();
    run_hl_native_oe();
    run_risex_signer();
    run_risex_signer_bench();
    run_log();
    run_portfolio();
    run_tid_dedup();
    auto& c = gb::test::counters();
    std::fprintf(stderr, "gb2_tests: %d passed, %d failed\n", c.passed, c.failed);
    return c.failed == 0 ? 0 : 1;
}
