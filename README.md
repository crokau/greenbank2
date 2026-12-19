# Greenbank2

Greenbank2 is an event-driven C++20 trading engine for historical backtesting, session replay and live execution. Venue adapters supply market data and handle orders.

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

## Order management and risk controls

The [Position and Order Management System (POMS)](poms/poms.hpp) maintains each market's order book and inventory. Strategies read this state and submit order intents through POMS. Each fill updates cash and inventory, and price changes revalue open positions.

Strategies are at different stages of development and use different combinations of the controls below.

### 1. Pre-trade risk controls

The [launcher](apps/run.cpp) combines [risk checks](poms/risk.hpp) that share a C++20 [`RiskCheck` interface](core/concepts.hpp). POMS runs the configured checks before routing each new order to the venue. It stops at the first failed check and logs the reason.

| Control | Purpose |
| --- | --- |
| Kill switch | Blocks new orders while the configured kill file exists. |
| Maximum position | Limits the projected long or short position in each market. |
| Maximum daily loss | Blocks orders when the mark-to-market loss since session start reaches the limit. |
| Order rate limit | Limits submissions over a rolling one-second window. |
| Session order limit | Caps the number of order submissions per session. |
| Maximum spread | Rejects orders when the bid–ask spread exceeds the limit in ticks. |
| Price deviation | Rejects limit prices too far from the midpoint, measured in basis points. |
| Maximum notional | Blocks new orders once cumulative fill value reaches the session's USD limit. |
| Signal staleness | Rejects orders when market data is missing or too old. |
| Inventory bands | Checks projected inventory against a floor and ceiling for each market. |
| Market state | Requires both a bid and an ask in the order book. |

### 2. Strategy-level controls

| Control | Purpose |
| --- | --- |
| Inventory skew | Adjusts quote prices and sizes to reduce accumulated exposure. |
| Hard inventory limit | Withdraws quotes and attempts to unwind the position at the limit. |
| Volatility protection | Widens spreads, reduces size or withdraws quotes as volatility rises. |
| Trend protection | Suspends quoting on one or both sides during strong price moves. |
| Fill cooldown | Pauses quoting on the filled side to slow inventory accumulation. |
| Participation cap | Limits quote size relative to recent traded volume. |
| Cross-exchange price protection | Withdraws RISEx quotes when the price gap to Hyperliquid moves too far from its rolling average. |
| Drawdown protection | Suspends quoting and attempts to flatten positions at the drawdown limit. |

### 3. Operational controls

| Control | Purpose |
| --- | --- |
| Trade deduplication | Filters repeated trade IDs from incoming market data. |
| Rate-limit backoff | Pauses submissions when the exchange throttles requests. |
| Position recovery | Polls Hyperliquid account state and restores existing positions at startup. |
| Shutdown cancellation | Requests cancellation of tracked Hyperliquid orders on graceful shutdown. |
| [Dead man's switch](scripts/hl_dms.py) | Renews an exchange-side cancellation deadline while the engine is running. |
| [Audit log](poms/audit.hpp) | Records submissions, acknowledgements, fills and risk rejections. |
| Paper trading | Signs and logs Hyperliquid orders locally without sending them to the exchange. |

## Check the simulator

[SimVenue](venue/sim_venue.cpp) can match new orders against historical data or replay recorded acknowledgements and fills. Matching estimates what might have happened. Replay reproduces recorded execution for debugging.

Market data carries both exchange and receive timestamps so the simulator can reconstruct which updates were available at decision time.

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
