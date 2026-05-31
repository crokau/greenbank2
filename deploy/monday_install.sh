#!/usr/bin/env bash
# Monday morning install: stop current bot, install systemd units, start services.
# Run on the box. Assumes:
#   - new gb binary already built at ~/greenbank2/build/default/gb
#   - sidecars at ~/greenbank2/scripts/{hl_dms,hl_funding_track,metrics_ship}.py
#   - systemd unit files at ~/greenbank2/deploy/{gb,gb-dms,gb-funding,gb-metrics}.service
#   - ~/gb_hl.env has GB_HL_PRIVKEY and GB_HL_ADDRESS
#   - python3 + eth_account + msgpack + eth_utils installed (`pip install eth-account msgpack eth-utils`)

set -euo pipefail

STATE=/home/ubuntu/gb-state
mkdir -p "$STATE"
chmod 700 "$STATE"

# 1) Kill the current bot
if [[ -f /tmp/gb.kill ]]; then echo "/tmp/gb.kill already set"; fi
touch /tmp/gb.kill
echo "kill-file set; waiting for current bot to exit ..."
for i in $(seq 1 30); do
  pgrep -x gb >/dev/null || { echo "current bot exited"; break; }
  sleep 1
done
if pgrep -x gb >/dev/null; then
  echo "WARN: current bot still running, sending SIGTERM"
  pkill -x gb || true
  sleep 3
  pkill -9 -x gb || true
fi

# 2) Copy systemd unit files to system location (requires sudo)
sudo cp ~/greenbank2/deploy/gb.service           /etc/systemd/system/gb.service
sudo cp ~/greenbank2/deploy/gb-dms.service       /etc/systemd/system/gb-dms.service
sudo cp ~/greenbank2/deploy/gb-funding.service   /etc/systemd/system/gb-funding.service
sudo cp ~/greenbank2/deploy/gb-metrics.service   /etc/systemd/system/gb-metrics.service
sudo systemctl daemon-reload

# 3) Tighten secrets
chmod 600 /home/ubuntu/gb_hl.env

# 4) Enable + start
sudo systemctl enable  gb.service gb-dms.service gb-funding.service gb-metrics.service
sudo systemctl start   gb.service gb-dms.service gb-funding.service gb-metrics.service

# 5) Verify
sleep 5
sudo systemctl status gb.service       --no-pager | head -8
sudo systemctl status gb-dms.service   --no-pager | head -8
sudo systemctl status gb-funding.service --no-pager | head -8
sudo systemctl status gb-metrics.service --no-pager | head -8
echo
echo "DONE. Monitor with: sudo journalctl -u gb -f"
echo "Kill with:           sudo systemctl stop gb.service gb-dms.service gb-funding.service gb-metrics.service"
echo "Kill via file:       touch /home/ubuntu/gb-state/gb.kill   (bot will see + exit; systemd restarts unless mask'd)"
