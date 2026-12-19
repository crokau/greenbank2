cmake_minimum_required(VERSION 3.24)
project(greenbank2 CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# Warnings-as-errors plus the usual paranoia set. -Wshadow + -Wpedantic
# already buy us a lot; -Werror keeps drift from sneaking in.
add_compile_options(-Wall -Wextra -Wshadow -Wpedantic)
# Keep -Werror strict on the canonical dev compiler. gcc 15 (Ubuntu noble+)
# introduced new shadow/unused-result diagnostics on third-party code that
# would otherwise retroactively break the build; we still treat warnings
# as errors on Apple clang and older gcc where the original surface was
# clean.
if(CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang" OR
   (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
    CMAKE_CXX_COMPILER_VERSION VERSION_LESS 15))
    add_compile_options(-Werror)
endif()

# Optional Address+UB sanitizer build. `cmake -DGB_ASAN=ON ...`.
option(GB_ASAN "Enable Address + UB sanitizers on all targets" OFF)
if(GB_ASAN)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# Header-only umbrella for everything outside venues. Strategies, POMS,
# signals, value types — all header-only by design (templates only).
add_library(gb2_core INTERFACE)
target_include_directories(gb2_core INTERFACE ${CMAKE_SOURCE_DIR})

# Crypto + network deps for the native HL venue.
find_package(OpenSSL REQUIRED)
find_library(SECP256K1_LIB secp256k1 REQUIRED HINTS /opt/homebrew/lib /usr/local/lib)
find_path   (SECP256K1_INC secp256k1.h REQUIRED HINTS /opt/homebrew/include /usr/local/include)
find_library(CURL_LIB    curl)
find_path   (CURL_INC    curl/curl.h)

# The venues need a TU for any non-trivial impl (network I/O, etc.).
# wire.hpp / recorder.hpp / socket_io.hpp are header-only — listed here for
# IDE / install discoverability; they contribute no objects.
add_library(gb2_venue STATIC
    venue/sim_venue.cpp
    venue/hl_venue.cpp
    venue/binance_venue.cpp
    venue/hl_signer.cpp
    venue/hl_native_ws.cpp
    venue/hl_native_md.cpp
    venue/hl_native_oe.cpp
    venue/hl_native_venue.cpp
    venue/risex_signer.cpp
    venue/risex_native_md.cpp
    venue/risex_native_oe.cpp
    venue/risex_native_user.cpp
    venue/risex_native_venue.cpp
    venue/hl_price_watch.cpp
)
target_sources(gb2_venue PUBLIC
    FILE_SET headers TYPE HEADERS
    BASE_DIRS ${CMAKE_SOURCE_DIR}
    FILES
        venue/wire.hpp
        venue/recorder.hpp
        venue/socket_io.hpp
        venue/hl_venue.hpp
        venue/binance_venue.hpp
        venue/sim_venue.hpp
        venue/mock_venue.hpp
        venue/matcher.hpp
        venue/canonical.hpp
        venue/hl_signer.hpp
        venue/hl_native_ws.hpp
        venue/hl_native_md.hpp
        venue/hl_native_oe.hpp
        venue/hl_native_venue.hpp
        venue/risex_signer.hpp
        venue/risex_native_md.hpp
        venue/risex_native_oe.hpp
        venue/risex_native_user.hpp
        venue/risex_native_venue.hpp
        venue/hl_price_watch.hpp
        venue/third_party/keccak256.hpp
        venue/third_party/mini_json.hpp
)
target_include_directories(gb2_venue PUBLIC ${SECP256K1_INC})
if(CURL_INC)
    target_include_directories(gb2_venue PUBLIC ${CURL_INC})
endif()
target_link_libraries(gb2_venue PUBLIC
    gb2_core OpenSSL::SSL OpenSSL::Crypto ${SECP256K1_LIB})
if(CURL_LIB)
    target_link_libraries(gb2_venue PUBLIC ${CURL_LIB})
endif()

# The one binary.
add_executable(gb apps/run.cpp apps/md_collect.cpp)
target_link_libraries(gb PRIVATE gb2_core gb2_venue)

# Tardis CSV.gz -> canonical .gbn. Output schema is byte-identical to what
# the live Recorder writes, so live↔Tardis comparison is a direct .gbn diff
# fed through the same SimVenue loader.
find_package(ZLIB REQUIRED)
add_executable(gb_ingest tools/ingest/main.cpp)
target_link_libraries(gb_ingest PRIVATE gb2_core gb2_venue ZLIB::ZLIB)

# Push-button VWAP demo — no network, no Tardis. Drives the strategy through
# a synthetic in-process feed with logging on so you can see the pipeline.
add_executable(gb_demo_vwap tools/demo_vwap/main.cpp)
target_link_libraries(gb_demo_vwap PRIVATE gb2_core gb2_venue)

# Production launcher: SpaceX cross-venue mean-reversion. Same strategy code
# would deploy live by swapping SimVenue for HyperliquidVenue in this launcher.
add_executable(gb_spacex_mr apps/spacex_mr_run.cpp)
target_link_libraries(gb_spacex_mr PRIVATE gb2_core gb2_venue)

# RISEx MD smoke test: hit live testnet WS, prove the path works.
add_executable(risex_md_smoke tools/risex_md_smoke/main.cpp)
target_link_libraries(risex_md_smoke PRIVATE gb2_core gb2_venue)

# RISEx historical-trades harvester: public /v1/markets/id/N/trade-history
# → canonical .gbn (same schema as live MdClient writes via Recorder).
add_executable(risex_harvest tools/risex_harvest/main.cpp)
target_link_libraries(risex_harvest PRIVATE gb2_core gb2_venue)

# Research tool: tick-level cross-venue mean-reversion oracle for vntl ↔ xyz.
# Reads raw HL fills mirror (data/raw/hl_node_fills/), computes oracle PnL +
# z-score sweep backtest. Not part of the live-trading pipeline.
find_library(LZ4_LIB lz4 REQUIRED HINTS /opt/homebrew/lib /usr/local/lib)
find_path   (LZ4_INC lz4frame.h REQUIRED HINTS /opt/homebrew/include /usr/local/include)
find_library(SIMDJSON_LIB simdjson REQUIRED HINTS /opt/homebrew/lib /usr/local/lib)
find_path   (SIMDJSON_INC simdjson.h REQUIRED HINTS /opt/homebrew/include /usr/local/include)
add_executable(gb_spacex_oracle tools/research/spacex_xventue_mr_oracle.cpp)
target_include_directories(gb_spacex_oracle PRIVATE ${LZ4_INC} ${SIMDJSON_INC})
target_link_libraries(gb_spacex_oracle PRIVATE ${LZ4_LIB} ${SIMDJSON_LIB})

# Tests
enable_testing()
add_executable(gb2_tests
    tests/test_main.cpp
    tests/test_types.cpp
    tests/test_event_action.cpp
    tests/test_book.cpp
    tests/test_latency.cpp
    tests/test_signal_realized_vol.cpp
    tests/test_signal_large_trade_momentum.cpp
    tests/test_poms_risk.cpp
    tests/test_poms_mtm_mark.cpp
    tests/test_strategy_kyle_basket.cpp
    tests/test_strategy_pair_dispersion_fade.cpp
    tests/test_sim_venue.cpp
    tests/test_replay_determinism.cpp
    tests/test_wire.cpp
    tests/test_recorder.cpp
    tests/test_hl_venue.cpp
    tests/test_binance_venue.cpp
    tests/test_replay_lifecycle.cpp
    tests/test_two_clock_parity.cpp
    tests/test_strategy_vwap_sale.cpp
    tests/test_hl_signer.cpp
    tests/test_hl_native_oe.cpp
    tests/test_risex_signer.cpp
    tests/test_risex_signer_bench.cpp
    tests/test_log.cpp
    tests/test_portfolio.cpp
    tests/test_tid_dedup.cpp
)
target_link_libraries(gb2_tests PRIVATE gb2_core gb2_venue ${SECP256K1_LIB})
add_test(NAME gb2_unit COMMAND gb2_tests)
