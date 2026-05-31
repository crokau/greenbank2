# quick_study — Binance-kline sandbox

Self-contained Python research sandbox. **No Tardis, no L2, no greenbank2
C++ deps.** Pulls free public 1-minute klines from Binance USDⓂ-futures and
runs high-level cross-asset studies on top.

Purpose: test big-edge directional hypotheses fast (1m bars, 90 days,
~150–250 perps). If something works here it earns the right to a
proper Tardis L2 backtest in the main repo.

## Layout

    quick_study/
      data/
        1m/<SYMBOL>.parquet      # OHLCV + taker-buy breakdown per symbol
        universe.parquet         # active USDT-perp universe (one row per sym)
      scripts/
        build_universe.py        # pulls exchangeInfo + 24h tickers → universe
        fetch_klines.py          # paginated, idempotent 1m kline downloader
      metrics/                   # phase 2 (ATR, RV, β to BTC, …)
      results/                   # phase 3/4 outputs (pairs, lag tables)
      notebooks/

## Phase 1 — data

    .venv/bin/python research/quick_study/scripts/build_universe.py
    .venv/bin/python research/quick_study/scripts/fetch_klines.py

`fetch_klines.py` is idempotent: re-runs only fill the gap between the
end of the local cache and `--end`. Safe to ctrl-C and resume.

Venv: reuses `/Users/order66/Documents/GitHub/GreenBank/.venv`
(Python 3.9, pandas 2.3, pyarrow 21, requests).
