#!/usr/bin/env bash
# strat_silver_brent.sh — packaged volume_generator config for SILVER + BRENTOIL
# (xyz builder-dex perps). This is the only config we've found that is positive
# on REAL order books (hold-quotes / queue-position is the lever).
#
# Headline (real L2, hl_live, 2026-05-26..28):  +0.15 bp/vol, +$21 on $1.41M.
# (churn-equivalent was -0.84 bp; trades-only is ~-1.7 bp — hold only helps with
#  a real book, where FIFO queue position exists to win.)
#
# Key params (the ones that matter, in order of impact):
#   --vg-hold-quotes            keep FIFO queue priority (diff, don't cancel-all)  [the lever]
#   --vg-fv-halflife-ns 0.5s    fast fair value (stale fv = adverse fills)
#   --vg-fill-cooldown-ns 90s   anti-pickoff: pause a side after it's hit
#   --vg-trend-pull-bps 8       pull quotes during strong momentum (toxic flow)
#   vol/spread-weighted sizing  more size where volume is high / spread tight
#   maker 0.3bp / taker 0.8bp   actual xyz fees (NOTE: a maker REBATE would add ~+0.6bp)
#
# Usage:
#   scripts/strat_silver_brent.sh realbook    # real L2 (May 26-28)  [the honest number]
#   scripts/strat_silver_brent.sh trades 2026-04-26 2026-05-25   # trades-only window
set -euo pipefail
cd "$(dirname "$0")/.."
MK="SILVER,BRENTOIL"
COMMON="--vg-fv-halflife-ns 500000000 --vg-requote-period-ns 1000000000 \
 --vg-trend-halflife-ns 30000000000 --vg-trend-pull-bps 8 \
 --vg-fill-cooldown-ns 90000000000 --vg-hold-quotes"
MODE="${1:-realbook}"

# size allocation by volume/spread (recomputed from the chosen window)
WSTART="${2:-2026-04-26}"; WEND="${3:-2026-05-25}"
python3 scripts/compute_size_weights.py --start "$WSTART" --end "$WEND" --markets "$MK" --out /tmp/notional_sb.json

if [ "$MODE" = "realbook" ]; then
  python3 scripts/run_hllive.py --start 2026-05-26 --end 2026-05-28 --markets "$MK" \
    --tag sb_pkg --notional-from /tmp/notional_sb.json --extra "$COMMON"
else
  python3 scripts/run_xyz_month.py --start "$WSTART" --end "$WEND" --markets "$MK" \
    --n-markets 2 --min-coverage 0.5 --cov data/raw_xyz/xyz_month_cov.json \
    --tag sb_pkg --reingest --notional-from /tmp/notional_sb.json \
    --out /tmp/sb_pkg.json --extra "$COMMON"
  python3 scripts/pool.py sb_pkg "SILVER+BRENT trades-only"
fi
