# AWS deployment

greenbank2 is developed locally and synced to an EC2 box for compute.
Data lives only in the cloud; the laptop is the source-of-truth for code.

## Rule

- **Edit code locally.** Build + test on the laptop first.
- **One-way rsync** laptop → AWS. Never reverse-sync code.
- **Data stays on AWS.** Canonical / raw / sim_stage / results are not
  shipped back. To inspect a CSV or PNG, scp the single file.

## Instance

| | |
|---|---|
| Type | r7i.2xlarge — 8 vCPU Sapphire Rapids, 61 GB RAM, 2.9 TB gp3 EBS |
| User | `ubuntu` |
| Key | `~/.ssh/trader1.pem` |
| Path | `~/greenbank2/` |

Known bottleneck: EBS gp3 sustained read ~140 MB/s. The matcher is single-threaded
and I/O-bound — one backtest takes ~13 min warm. For ~15× speedup, move to r7id
with local NVMe.

## Sync

```bash
rsync -az --delete \
  -e "ssh -i ~/.ssh/trader1.pem" \
  --exclude=data --exclude=build --exclude=results --exclude=.venv \
  --exclude=.git --exclude='*.csv' --exclude='*.png' \
  ~/Documents/GitHub/greenbank2/ \
  ubuntu@<host>:~/greenbank2/
```

Also sync the `.env` once:

```bash
rsync -az -e "ssh -i ~/.ssh/trader1.pem" \
  ~/Documents/GitHub/GreenBank/.env \
  ubuntu@<host>:~/GreenBank/.env

rsync -az -e "ssh -i ~/.ssh/trader1.pem" \
  ~/Documents/GitHub/GreenBank/scripts/ \
  ubuntu@<host>:~/GreenBank/scripts/
```

## Bootstrap a fresh instance

After rsyncing the code:

```bash
ssh -i ~/.ssh/trader1.pem ubuntu@<host>
bash ~/greenbank2/deploy/aws/bootstrap.sh
```

The script installs deps, raises `ulimit -n` (the matcher mmap's many .gbn
files — the default 1024 is not enough), builds `gb`, configures nginx to
serve `~/greenbank2/runs/`, and starts a tmux loop that rebuilds the
runs index every 15s.

## View the UI

```bash
ssh -i ~/.ssh/trader1.pem -L 8080:localhost:80 ubuntu@<host>
# leave that terminal open
open http://localhost:8080/
```

## Run a backtest + auto-build its report

```bash
ssh -i ~/.ssh/trader1.pem ubuntu@<host>
cd ~/greenbank2
python3 scripts/greenbank run sim_serious_DASH_ZEC
bash tools/report/build_after_run.sh sim_serious_DASH_ZEC
```

The report bundle lands under `runs/<config>__<timestamp>/` and the
top-level index auto-refreshes within 15s.

## Tearing down

The data dir (~300 GB+ on this box) is regenerable from Tardis in ~30 min
on AWS network. Before stopping the instance: nothing to preserve except
the per-run report bundles (small — a few MB each). Pull them down with:

```bash
rsync -az -e "ssh -i ~/.ssh/trader1.pem" \
  ubuntu@<host>:~/greenbank2/runs/ \
  ~/Documents/GitHub/greenbank2/runs/
```
