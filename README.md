# Greenbank2

Greenbank2 is an event-driven C++20 trading engine. Backtests, recorded sessions and live exchange feeds share the same strategy interface. A venue adapter supplies market data and handles orders.

[Offline demo](#run-the-offline-demo) · [Order lifecycle](#trace-an-order) · [Risk controls](#risk-controls) · [Tests](#check-the-simulator) · [Configuration](#configuration-and-data)

## Run the offline demo

The demo runs a volume-weighted average price (VWAP) strategy against a synthetic order book. It requires no exchange account, credentials or external market data.

You need CMake 3.24 or newer, a C++20 compiler, OpenSSL, libsecp256k1, libcurl, zlib, LZ4 and simdjson. On macOS, install the Xcode Command Line Tools and the following Homebrew packages.

```sh
brew install cmake openssl@3 pkgconf secp256k1 curl zlib lz4 simdjson
```

From the repository root, build the engine, run the tests and start the demo.

```sh
cmake -S . -B build/default -DCMAKE_BUILD_TYPE=Release
cmake --build build/default --parallel
ctest --test-dir build/default --output-on-failure
./build/default/gb_demo_vwap --log debug
```

The strategy sells 50 lots in ten orders and finishes with **zero inventory**. The demo writes the order audit to `/tmp/gb_demo_vwap.audit`.

The tests use local Unix sockets for mock gateways. If CMake cannot find Homebrew OpenSSL, add `-DOPENSSL_ROOT_DIR="$(brew --prefix openssl@3)"` to the configure command.

## Trace an order

1. The [venue](venue/mock_venue.hpp) delivers an event. Market data carries both exchange and receive timestamps so the simulator can model what was observable at decision time.
2. The [position and order management system (POMS)](poms/poms.hpp) updates the book and inventory, then passes the [strategy](strategies/vwap_sale.hpp) a read-only view of the state.
3. The strategy emits an order intent. POMS evaluates the [pre-trade checks](#risk-controls) before forwarding it. C++20 [concepts](core/concepts.hpp) define the interfaces for venues, strategies and checks.
4. Acknowledgements and fills return as separate events. The manager applies fills to inventory and cash. Price changes also revalue open positions between fills.

## Risk controls

The [launcher](apps/run.cpp) pairs each strategy with a `std::tuple` of [risk checks](poms/risk.hpp). After warm-up, POMS evaluates these checks in sequence before submitting an order. It stops at the first failure and logs the check name and rejection reason. Cancellations follow a separate path.

> [!WARNING]
> **Blocking new orders leaves existing exposure in place.** The kill switch and session loss check can also block orders intended to reduce a position. Neither cancels resting orders or closes positions automatically.

### Pre-trade checks

Every `gb run` strategy applies these checks before submission.

- **Kill switch** — rejects orders while the configured file exists. The default path is `/tmp/greenbank.kill`.
- **Position limit** — adds the proposed quantity to filled inventory for that market. Resting orders reserve no capacity, so simultaneous fills can exceed the limit. An optional inventory band sets a floor and ceiling for one market.
- **Order limits** — cap the number of orders per session and the rate over a rolling one-second window.

Two additional checks depend on the strategy. **Yes** means the check runs. Its threshold comes from the configuration or the launcher's defaults.

| Strategy | Maximum spread | Session loss limit |
| --- | :---: | :---: |
| `kyle_basket`, `pair_dispersion_fade`, `portfolio` | Yes | No |
| `vwap_sale`, `volume_generator`, `volume_generator_rise`, `safety` | No | Yes |
| `momentum_solo` | No | No |

The spread check also rejects orders when either side of the book is empty. The `max_daily_loss` check compares current mark-to-market value with the session's starting value on each order attempt. Its baseline resets on restart.

The launcher accepts `max_notional_today`, `price_dev_bps` and `signal_staleness_ns`, but none of the strategies above enforce those limits. [Unit tests](tests/test_poms_risk.cpp) exercise the checks independently.

### Strategy controls

- **Inventory and quoting** — The [volume generator](strategies/volume_generator.hpp) can skew quotes to reduce inventory, cap participation in recent trade flow and pause one side after a fill. Trend and volatility thresholds can trigger quote cancellations.
- **Position exits** — The volume generator checks inventory and drawdown on eligible quote updates. At the hard inventory threshold, it can try limit orders before requesting a reduce-only market exit. The [safety strategy](strategies/safety.hpp) adds optional exits for daily losses, adverse price moves and excessive inventory value.
- **Cross-venue pricing** — With `--vg-hl-pull` enabled, the [RISEx strategy](strategies/volume_generator_rise.hpp) can withdraw bids or asks when the price difference between RISEx and Hyperliquid moves too far from its running average.

The [Brent half-size profile](configs/greenv1-brent-half.json) illustrates why strategy selection matters. Its `volume_generator` uses a soft inventory threshold of 1,800 lots and a hard threshold of 2,000. **The $200 stop is inactive** because only `safety` reads `daily_mtm_stop_usd`. The [configuration validator](scripts/greenbank) checks file structure without verifying that the strategy uses every setting.

### Exchange safeguards and limitations

| Adapter | Safeguards | Known limitations |
| --- | --- | --- |
| [Hyperliquid](venue/hl_native_venue.cpp) | Filters duplicate trades, backs off after rate limits and attempts to cancel tracked orders on shutdown. | Startup recovery reads positions from the `xyz` market group. A failed query can leave the engine assuming zero inventory. |
| [RISEx](venue/risex_native_venue.cpp) · experimental | Reconnects the market data feed and polls open orders. | Polling can mistake a missing order for a full fill. Shutdown does not cancel all resting orders. |

Hyperliquid also supports a separate [dead man's switch service](deploy/gb-dms.service). While the engine is running, it renews an exchange-side cancellation deadline every 15 seconds. The configured deadline is 60 seconds after the last successful renewal.

> [!CAUTION]
> **Native Hyperliquid market exits can fail before submission.** The [flatten helper](strategies/util/inventory.hpp) emits a reduce-only market order with a zero price. The [execution adapter](venue/hl_native_oe.cpp) rejects that price locally with code `0xBAD`. This affects both long and short exits, including the fallback after limit-order attempts.

## Check the simulator

[SimVenue](venue/sim_venue.cpp) can match new orders against historical data or replay recorded acknowledgements and fills. Matching estimates what might have happened. Replay reproduces recorded execution for debugging.

| Test | What it checks |
| --- | --- |
| [Determinism](tests/test_replay_determinism.cpp) | Repeated simulations with the same inputs and seed produce identical audit logs. |
| [Order lifecycle](tests/test_replay_lifecycle.cpp) | Recorded acknowledgements and fills survive a write and replay round trip. |
| [Position valuation](tests/test_poms_mtm_mark.cpp) | A position gains or loses value as the book moves, even with no new fills. |
| [Risk checks](tests/test_poms_risk.cpp) | Each check accepts or rejects sample orders under controlled conditions. |
| [Order pacing](tests/test_hl_native_oe.cpp) | The Hyperliquid adapter rejects a second submission inside the configured interval. |
| [Trade deduplication](tests/test_tid_dedup.cpp) | Repeated trade IDs are filtered within a bounded history. |

## Configuration and data

Use Python 3 to inspect the included profiles. These commands only list or validate configuration files.

```sh
python3 scripts/greenbank list
python3 scripts/greenbank validate sim_basket_1day
```

Historical runs require local market data. The launcher accepts existing canonical `.gbn` recordings or uses [gb_ingest](tools/ingest/main.cpp) to convert Tardis CSV files. To inspect the expected input paths, run `python3 scripts/greenbank prep sim_basket_1day --dry-run`. New recordings and run output are ignored by Git. Historical simulation reports remain in `runs/`.

### Exchange connections

- Native Hyperliquid examples set `no_trade` to `true`. They still need a network connection and credentials. Legacy basket examples use the gateway in dry-run mode.
- The experimental RISEx adapter has [reference settings](configs/reference/) in a separate format that the Python launcher does not load.
- **The engine and the [example systemd unit](deploy/gb.service) can submit real orders with credentials.** Use the [offline demo](#run-the-offline-demo) to evaluate the code.

## Research tools

- [Trade analysis](tools/round_trip_report.py) pairs opening and closing fills using FIFO. [Run comparison](tools/compare_runs.py) compares two backtest audits.
- [Trader discovery](tools/discovery/trader_scan.py) reads a local LZ4 archive of Hyperliquid fills. The analysis scripts use the `lz4` command, pandas and NumPy.
- [Market data collection](tools/birdeye/collect.py) reads a Birdeye key from the environment. The [research scripts](tools/research/) align token trades with exchange candles and check for look-ahead in the resulting dataset.
