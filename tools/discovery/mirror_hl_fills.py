#!/usr/bin/env python3
# tools/discovery/mirror_hl_fills.py — mirror HL fills archive to local disk.
#
# Pulls s3://hl-mainnet-node-data/node_fills_by_block/hourly/YYYYMMDD/H.lz4
# to <out>/YYYYMMDD/H.lz4 with the same path structure. Raw lz4 — no
# decompression, no parsing, no filtering. Future analysis (vntl harvester,
# top-holder query, single-coin filtering, etc.) reads from the local mirror
# instead of re-paying S3 egress.
#
# Resume: any local file with size >= remote size is skipped. Partial files
# (smaller than remote) are re-downloaded. Use --force to overwrite all.
#
# Daily sync usage: pass --start <yesterday> --end <today> via a cron wrapper.
# See scripts/sync_hl_fills.sh.

from __future__ import annotations

import argparse
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from datetime import date, datetime, timedelta
from pathlib import Path

import boto3
import botocore


BUCKET = "hl-mainnet-node-data"
REGION = "ap-northeast-1"
S3_PREFIX = "node_fills_by_block/hourly"
REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OUT = REPO_ROOT / "data" / "raw" / "hl_node_fills"


def s3_client():
    return boto3.client("s3", region_name=REGION)


def s3_key(d: date, hour: int) -> str:
    return f"{S3_PREFIX}/{d.strftime('%Y%m%d')}/{hour}.lz4"


def local_path(out_root: Path, d: date, hour: int) -> Path:
    return out_root / d.strftime("%Y%m%d") / f"{hour}.lz4"


def fetch_one(d: date, hour: int, out_root: Path, force: bool) -> tuple[str, int]:
    """Return (status, bytes). status ∈ {'skip', 'got', 'miss', 'err:<msg>'}."""
    out = local_path(out_root, d, hour)
    out.parent.mkdir(parents=True, exist_ok=True)
    key = s3_key(d, hour)
    c = s3_client()

    # Cheap head_object to know expected size for resume check.
    try:
        head = c.head_object(Bucket=BUCKET, Key=key, RequestPayer="requester")
    except botocore.exceptions.ClientError as e:
        if e.response["Error"]["Code"] in ("404", "NoSuchKey"):
            return ("miss", 0)
        return (f"err:{e.response['Error']['Code']}", 0)

    expected = head["ContentLength"]
    if not force and out.exists() and out.stat().st_size == expected:
        return ("skip", expected)

    try:
        obj = c.get_object(Bucket=BUCKET, Key=key, RequestPayer="requester")
        data = obj["Body"].read()
    except botocore.exceptions.ClientError as e:
        return (f"err:{e.response['Error']['Code']}", 0)

    if len(data) != expected:
        return (f"err:size_mismatch_{len(data)}_vs_{expected}", 0)

    tmp = out.with_suffix(".lz4.tmp")
    tmp.write_bytes(data)
    tmp.rename(out)
    return ("got", len(data))


def date_range(start: date, end: date):
    d = start
    while d <= end:
        yield d
        d += timedelta(days=1)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--start", required=True, help="YYYY-MM-DD inclusive")
    ap.add_argument("--end", required=True, help="YYYY-MM-DD inclusive")
    ap.add_argument("--out", default=str(DEFAULT_OUT),
                    help=f"mirror root (default: {DEFAULT_OUT})")
    ap.add_argument("--parallel", type=int, default=12)
    ap.add_argument("--force", action="store_true",
                    help="re-download even if local file matches remote size")
    args = ap.parse_args()

    out_root = Path(args.out)
    start = datetime.strptime(args.start, "%Y-%m-%d").date()
    end = datetime.strptime(args.end, "%Y-%m-%d").date()

    jobs: list[tuple[date, int]] = []
    for d in date_range(start, end):
        for h in range(24):
            jobs.append((d, h))

    sys.stderr.write(
        f"mirror plan: {len(jobs)} hourly files, {args.parallel} workers, → {out_root}\n"
    )
    sys.stderr.flush()

    t0 = time.time()
    got = skip = miss = err = 0
    got_bytes = 0

    with ThreadPoolExecutor(max_workers=args.parallel) as ex:
        futs = {ex.submit(fetch_one, d, h, out_root, args.force): (d, h)
                for (d, h) in jobs}
        done = 0
        for fut in as_completed(futs):
            d, h = futs[fut]
            try:
                status, nb = fut.result()
            except Exception as e:
                err += 1
                sys.stderr.write(f"  EXC {d} {h:02d}: {type(e).__name__}: {e}\n")
                continue
            done += 1
            if status == "got":
                got += 1; got_bytes += nb
            elif status == "skip":
                skip += 1
            elif status == "miss":
                miss += 1
            else:
                err += 1
                sys.stderr.write(f"  ERR {d} {h:02d}: {status}\n")

            if done % 25 == 0:
                el = time.time() - t0
                mb_per_s = got_bytes / el / 1e6 if el else 0
                eta_min = (len(jobs) - done) / (done / el) / 60 if done else 0
                sys.stderr.write(
                    f"  [{done}/{len(jobs)}] got={got} skip={skip} miss={miss} err={err}  "
                    f"{got_bytes/1e9:.2f}GB at {mb_per_s:.1f}MB/s  ETA={eta_min:.1f}m\n"
                )
                sys.stderr.flush()

    el = time.time() - t0
    sys.stderr.write(
        f"\nDONE: {got} new ({got_bytes/1e9:.2f}GB), {skip} already-present, "
        f"{miss} missing, {err} errors in {el/60:.1f}m\n"
    )


if __name__ == "__main__":
    main()
