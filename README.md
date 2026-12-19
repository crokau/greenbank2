# Greenbank2

Greenbank2 is a C++20 trading engine for testing a strategy against historical data and running it against exchange feeds. The strategy sees the same event types in both modes. A venue adapter supplies the data and handles orders.

## Run the offline demo

The demo feeds a synthetic order book and trades into a VWAP strategy. It starts with 50 lots, submits ten sell orders and ends with zero inventory. It requires no account, credentials or market data.

Build with CMake 3.24 or newer, a C++20 compiler, OpenSSL, libsecp256k1, libcurl, zlib, LZ4 and simdjson. On macOS with Homebrew, install the dependencies with `brew install cmake openssl@3 pkgconf secp256k1 curl zlib lz4 simdjson`.

```sh
cmake -S . -B build/default -DCMAKE_BUILD_TYPE=Release
cmake --build build/default --parallel
ctest --test-dir build/default --output-on-failure
./build/default/gb_demo_vwap --log debug
```

The demo writes the order audit to `/tmp/gb_demo_vwap.audit`. The tests use local Unix sockets for mock gateways. If CMake cannot find Homebrew OpenSSL, add `-DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"` to the configure command.

## Trace an order

1. The [venue](venue/mock_venue.hpp) delivers an event. Market data carries both exchange and receive timestamps so the simulator can model what was observable at decision time.
2. The [position and order manager](poms/poms.hpp) updates the book and inventory, then passes the [strategy](strategies/vwap_sale.hpp) a read-only view of the state.
3. The strategy emits an order intent. The manager evaluates [risk checks](poms/risk.hpp) before forwarding it. C++20 [concepts](core/concepts.hpp) define the interfaces for venues, strategies and checks.
4. Acknowledgements and fills return as separate events. The manager applies fills to inventory and cash. Price changes also revalue open positions between fills.

## Check the simulator

[SimVenue](venue/sim_venue.cpp) can match new orders against historical data or replay recorded acknowledgements and fills. Matching estimates what might have happened. Replay reproduces recorded execution for debugging.

| Test | What it checks |
| --- | --- |
| [Determinism](tests/test_replay_determinism.cpp) | Repeated simulations with the same inputs and seed produce identical audit logs. |
| [Order lifecycle](tests/test_replay_lifecycle.cpp) | Recorded acknowledgements and fills survive a write and replay round trip. |
| [Position valuation](tests/test_poms_mtm_mark.cpp) | A position gains or loses value as the book moves, even with no new fills. |
| [Trade deduplication](tests/test_tid_dedup.cpp) | Repeated trade IDs are filtered within a bounded history. |

## Configuration and data

Use Python 3 to inspect the included profiles. These commands only list or validate configuration files.

```sh
python3 scripts/greenbank list
python3 scripts/greenbank validate sim_basket_1day
```

Historical runs require local market data. The launcher accepts existing canonical `.gbn` recordings or uses [gb_ingest](tools/ingest/main.cpp) to convert Tardis CSV files. To inspect the expected input paths, run `python3 scripts/greenbank prep sim_basket_1day --dry-run`. New recordings and run output are ignored by Git. Historical simulation reports remain in `runs/`.

**Exchange connections.** Native Hyperliquid examples set `no_trade` to `true`. They still need a network connection and credentials. Legacy basket examples use the gateway in dry-run mode. The engine and the example systemd unit in `deploy/gb.service` can submit real orders when run with credentials. Use the offline demo above to evaluate the code. The experimental RISEx adapter has [reference settings](configs/reference/) in a separate format that the Python launcher does not load.

## Research tools

- [Trade analysis](tools/round_trip_report.py) pairs opening and closing fills using FIFO. [Run comparison](tools/compare_runs.py) compares two backtest audits.
- [Trader discovery](tools/discovery/trader_scan.py) reads a local LZ4 archive of Hyperliquid fills. The analysis scripts use the `lz4` command, pandas and NumPy.
- [Market data collection](tools/birdeye/collect.py) reads a Birdeye key from the environment. The [research scripts](tools/research/) align token trades with exchange candles and check for look-ahead in the resulting dataset.
