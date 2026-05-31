#!/usr/bin/env bash
# scripts/sync_hl_fills.sh — daily incremental sync of HL fills mirror.
#
# Default behavior: fetch yesterday + today (covers timezone edge where
# the archive lags real-time and the latest hour may still be pending).
# Run from cron daily; safe to re-run multiple times (mirror skips
# files that already match the remote size).
#
# Usage:
#   scripts/sync_hl_fills.sh                       # yesterday → today
#   scripts/sync_hl_fills.sh 2026-05-20            # one specific date
#   scripts/sync_hl_fills.sh 2026-05-20 2026-05-24 # range
#
# Suggested crontab entry (every hour, UTC):
#   0 * * * * cd ~/greenbank2 && scripts/sync_hl_fills.sh >> /tmp/hl_sync.log 2>&1
#
# Env:
#   PYTHON     interpreter (default: ../GreenBank/.venv/bin/python or python3)
#   PARALLEL   concurrent S3 GETs (default: 8 — tuned for daily sync, not full backfill)
#   OUT        mirror root (default: data/raw/hl_node_fills relative to repo)

set -euo pipefail

_root="$(cd "$(dirname "$0")/.." && pwd)"

# gdate on mac (coreutils) supports -d "yesterday"; macOS native does not
if command -v gdate >/dev/null 2>&1; then
    DATE_CMD=gdate
else
    DATE_CMD=date
fi

if [[ "$DATE_CMD" == "gdate" ]] || [[ "$(uname)" == "Linux" ]]; then
    YESTERDAY=$($DATE_CMD -u -d "yesterday" +%Y-%m-%d)
    TODAY=$($DATE_CMD -u +%Y-%m-%d)
else
    # macOS native date
    YESTERDAY=$(date -u -v-1d +%Y-%m-%d)
    TODAY=$(date -u +%Y-%m-%d)
fi

START="${1:-$YESTERDAY}"
END="${2:-$TODAY}"
PARALLEL="${PARALLEL:-8}"
OUT="${OUT:-$_root/data/raw/hl_node_fills}"

if [[ -z "${PYTHON:-}" ]]; then
    if [[ -x "$_root/../GreenBank/.venv/bin/python" ]]; then
        PYTHON="$_root/../GreenBank/.venv/bin/python"
    elif [[ -x "$_root/.venv/bin/python" ]]; then
        PYTHON="$_root/.venv/bin/python"
    else
        PYTHON="python3"
    fi
fi

echo "[$(date -u +%Y-%m-%dT%H:%M:%SZ)] sync $START → $END  (parallel=$PARALLEL  out=$OUT)"

exec "$PYTHON" "$_root/tools/discovery/mirror_hl_fills.py" \
    --start "$START" \
    --end "$END" \
    --out "$OUT" \
    --parallel "$PARALLEL"
