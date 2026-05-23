#!/bin/bash
# Bootstrap a fresh Ubuntu EC2 instance into a working greenbank2 box.
#
# Usage (from the laptop):
#   ssh -i ~/.ssh/trader1.pem ubuntu@<host>
#   bash ~/greenbank2/deploy/aws/bootstrap.sh
#
# Assumes ~/greenbank2 has already been rsync'd (code only — no data, no
# build, no results). The script:
#   1. installs build + python + nginx deps
#   2. raises nofile ulimit so the matcher can mmap many .gbn files
#   3. builds gb
#   4. wires up nginx to serve ~/greenbank2/runs/
#   5. sets up a background loop that rebuilds the runs index every 15s
#
# Data (canonical, raw, sim_stage) is intentionally NOT restored here — it
# either lives on the instance from a prior run, or it gets re-ingested from
# Tardis (much faster from AWS than uploading from the laptop).

set -euo pipefail

REPO=$HOME/greenbank2
[ -d "$REPO" ] || { echo "expected $REPO to exist (rsync the code first)"; exit 1; }

echo "==> apt installs"
sudo apt-get update -qq
sudo DEBIAN_FRONTEND=noninteractive apt-get install -y -qq \
    build-essential cmake ninja-build \
    libssl-dev zlib1g-dev libzstd-dev libcurl4-openssl-dev libsecp256k1-dev \
    python3-pip python3-pandas python3-numpy python3-matplotlib \
    nginx htop tmux jq curl wget zstd parallel

echo "==> ulimit: writing /etc/security/limits.d/greenbank.conf"
sudo tee /etc/security/limits.d/greenbank.conf > /dev/null <<'EOF'
ubuntu soft nofile 1048576
ubuntu hard nofile 1048576
* soft nofile 1048576
* hard nofile 1048576
EOF

# Ensure interactive shells also pick up a high soft cap
grep -q "ulimit -Sn" "$HOME/.bashrc" || \
    echo "ulimit -Sn 65536 2>/dev/null || true" >> "$HOME/.bashrc"

echo "==> build gb"
cd "$REPO"
rm -rf build/default
cmake -B build/default -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/default --parallel "$(nproc)"

echo "==> sanity: gb2_tests"
./build/default/gb2_tests | tail -5

echo "==> nginx"
mkdir -p "$REPO/runs" "$REPO/results"
sudo cp "$REPO/deploy/aws/nginx_greenbank2.conf" /etc/nginx/sites-available/greenbank2
sudo ln -sf /etc/nginx/sites-available/greenbank2 /etc/nginx/sites-enabled/greenbank2
sudo rm -f /etc/nginx/sites-enabled/default
sudo chmod o+x "$HOME" "$REPO"
sudo chmod -R o+rX "$REPO/runs"
sudo nginx -t
sudo systemctl restart nginx
sudo systemctl enable nginx

echo "==> background UI refresher (rebuilds runs/index.html every 15s)"
tmux kill-session -t ui_refresh 2>/dev/null || true
tmux new-session -d -s ui_refresh \
    "while true; do cd $REPO && python3 tools/report/build_index.py --root runs >/dev/null 2>&1; sleep 15; done"

echo ""
echo "==> done."
echo "    UI:    ssh -L 8080:localhost:80 ubuntu@<host>   →   http://localhost:8080/"
echo "    Run:   cd ~/greenbank2 && python3 scripts/greenbank run <config>"
echo "           bash tools/report/build_after_run.sh <config>   # build report"
