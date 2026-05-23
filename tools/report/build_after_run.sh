#!/bin/bash
# Build a report bundle for the most recent run of a config.
#
# Usage:  ./tools/report/build_after_run.sh <config_id>
# Example: ./tools/report/build_after_run.sh sim_serious_DASH_ZEC
#
# Looks up the latest <timestamp>_<config_id>.summary.json,
# pairs it with the matching CSV in results/, and writes
# runs/<config_id>__<timestamp>/.
set -euo pipefail

CONFIG_ID="${1:?usage: build_after_run.sh <config_id>}"
REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
PY="${PYTHON:-python3}"

CFG="$REPO_ROOT/configs/${CONFIG_ID}.json"
[ -f "$CFG" ] || { echo "config not found: $CFG"; exit 1; }

SUM=$(ls -t "$REPO_ROOT"/data/results/sim/*_${CONFIG_ID}.summary.json 2>/dev/null | head -1 || true)
[ -n "$SUM" ] || { echo "no summary for $CONFIG_ID under data/results/sim/"; exit 1; }

# Trade CSV is recorded via strategy_params.pair_trade_log_csv;
# extract it from the config (jq if available, else python).
TRADES=$(${PY} -c "
import json, sys
d = json.load(open('$CFG'))
p = d.get('strategy_params', {}).get('pair_trade_log_csv', '')
print(p)
")
[ -n "$TRADES" ] || { echo "config has no strategy_params.pair_trade_log_csv"; exit 1; }
[[ "$TRADES" = /* ]] || TRADES="$REPO_ROOT/$TRADES"
[ -f "$TRADES" ] || { echo "trades CSV missing: $TRADES"; exit 1; }

# run_id = timestamp from summary filename + config_id
TS=$(basename "$SUM" | sed -E "s/^([0-9T-]+)_${CONFIG_ID}\.summary\.json$/\1/")
RUN_ID="${CONFIG_ID}__${TS}"
OUT="$REPO_ROOT/runs/$RUN_ID"

echo "[report] building $RUN_ID"
echo "[report]   config:  $CFG"
echo "[report]   summary: $SUM"
echo "[report]   trades:  $TRADES"

${PY} "$REPO_ROOT/tools/report/build_run.py" \
    --config  "$CFG" \
    --summary "$SUM" \
    --trades  "$TRADES" \
    --out     "$OUT" \
    --run-id  "$RUN_ID"

${PY} "$REPO_ROOT/tools/report/build_index.py" --root "$REPO_ROOT/runs"

echo "[report] done -> $OUT/index.html"
