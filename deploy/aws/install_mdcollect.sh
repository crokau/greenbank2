#!/bin/bash
# deploy/aws/install_mdcollect.sh — install + start the HL MD collector
# as a systemd service on the EC2 box. Idempotent.
#
# Run ON THE AWS BOX (not the laptop) after rsync + build:
#   bash ~/greenbank2/deploy/aws/install_mdcollect.sh

set -euo pipefail

REPO=$HOME/greenbank2
SERVICE=greenbank2-mdcollect.service
DATA_ROOT=$HOME/greenbank2-data/hl

[ -x "$REPO/build/default/gb" ] || { echo "missing $REPO/build/default/gb — build first"; exit 1; }
[ -f "$REPO/deploy/aws/$SERVICE" ] || { echo "missing $REPO/deploy/aws/$SERVICE"; exit 1; }

echo "==> ensuring data root exists: $DATA_ROOT"
mkdir -p "$DATA_ROOT"/{raw,by-symbol,manifests}

echo "==> installing $SERVICE to /etc/systemd/system/"
sudo cp "$REPO/deploy/aws/$SERVICE" "/etc/systemd/system/$SERVICE"

echo "==> systemctl daemon-reload + enable + start"
sudo systemctl daemon-reload
sudo systemctl enable "$SERVICE"
sudo systemctl restart "$SERVICE"

sleep 2
echo "==> status:"
sudo systemctl --no-pager status "$SERVICE" | head -20

echo
echo "==> recent journal entries:"
sudo journalctl -u "$SERVICE" --no-pager -n 20

echo
echo "OK. Tail logs:    sudo journalctl -u $SERVICE -f"
echo "    Files:         ls -lh $DATA_ROOT/raw/ | head"
echo "    Stop:          sudo systemctl stop $SERVICE"
echo "    Disable:       sudo systemctl disable $SERVICE"
