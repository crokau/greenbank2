#!/usr/bin/env python3
# tools/research/synth_book_days.py
# Synthesize per-day book .gbn files for SPACEX + SPCX using the same
# helper scripts/greenbank uses. Targets the 3 newly-ingested days.

import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1].parent / "scripts"))

# Import the function from scripts/greenbank (it's a python file w/o .py ext)
import importlib.util, importlib.machinery
src = Path(__file__).resolve().parents[1].parent / "scripts" / "greenbank"
loader = importlib.machinery.SourceFileLoader("greenbank_launcher", str(src))
spec = importlib.util.spec_from_loader("greenbank_launcher", loader)
gb = importlib.util.module_from_spec(spec); loader.exec_module(gb)

ROOT = Path("/Users/order66/Documents/GitHub/greenbank2")
DAYS = ["2026-05-17", "2026-05-18", "2026-05-19"]
SPREAD_TICKS = 2          # matches config's average_book_spread_ticks=2
MIN_INTERVAL_MS = 1000    # matches config's average_book_period_ms=1000
MIN_INTERVAL_NS = MIN_INTERVAL_MS * 1_000_000

for sym in ("SPACEX", "SPCX"):
    for day in DAYS:
        trades = ROOT / "data" / "canonical" / sym / f"{day}_trades.gbn"
        book   = ROOT / "data" / "canonical" / sym / f"{day}_synthbook.gbn"
        if book.exists():
            print(f"exists: {book}"); continue
        if not trades.exists():
            print(f"MISSING: {trades}"); continue
        print(f"synth: {trades} -> {book}")
        n = gb.synthesize_book_from_trades(
            trades, book,
            big_qty_lots=1_000_000,
            min_interval_ns=MIN_INTERVAL_NS,
            spread_ticks=SPREAD_TICKS,
        )
        print(f"  wrote {n:,} records")
