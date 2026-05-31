#!/usr/bin/env bash
# scripts/download_hyperliquid.sh — thin wrapper around fetch_hyperliquid.py.
# Mirrors the download_tardis.sh interface so configs can swap sources cleanly.
#
#   scripts/download_hyperliquid.sh [START_DATE] [END_DATE]
#
# Env knobs:
#   COINS              space-separated HL coins (default: BTC)
#   KINDS              space-separated archive kinds (default: trades l4Book)
#   SYMBOL_SUFFIX      appended to coin in output symbol (default: USDT)
#   PARALLEL           concurrent S3 GETs (default: 8)
#   PYTHON             python interpreter (default: .venv/bin/python or python3)
#
# AWS credentials must be on the standard chain (IAM role on EC2, or
# ~/.aws/credentials locally). The bucket is requester-pays — you pay.

set -euo pipefail

_root="$(cd "$(dirname "$0")/.." && pwd)"
if [[ -f "$_root/.env" ]]; then
    # shellcheck disable=SC1091
    source "$_root/.env"
fi

START_DATE="${1:-$(date -u +%Y-%m-%d)}"
END_DATE="${2:-$START_DATE}"

COINS="${COINS:-BTC}"
KINDS="${KINDS:-trades l4Book}"
SYMBOL_SUFFIX="${SYMBOL_SUFFIX:-USDT}"
PARALLEL="${PARALLEL:-8}"

if [[ -z "${PYTHON:-}" ]]; then
    if [[ -x "$_root/.venv/bin/python" ]]; then
        PYTHON="$_root/.venv/bin/python"
    else
        PYTHON="python3"
    fi
fi

# shellcheck disable=SC2086
exec "$PYTHON" "$_root/tools/ingest/fetch_hyperliquid.py" prepare \
    --coins $COINS \
    --start "$START_DATE" \
    --end "$END_DATE" \
    --kinds $KINDS \
    --symbol-suffix "$SYMBOL_SUFFIX" \
    --parallel "$PARALLEL"
