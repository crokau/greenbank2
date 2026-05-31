#!/usr/bin/env python3
"""HL dead-man's switch sidecar.

Posts `scheduleCancel` to HL every INTERVAL seconds with deadline = now + DEADLINE_SEC.
If this script dies (or the gb process it monitors dies), HL auto-cancels all orders
at the deadline.

Usage:
  hl_dms.py --interval 15 --deadline 60 --watch-process gb \
            --key-env-var GB_HL_PRIVKEY [--dry-run]

Monitors the watched process: if it's gone for one cycle, we stop renewing the
deadline (HL will cancel on its own). When the process is back, we resume.
"""
from __future__ import annotations
import argparse, json, os, subprocess, sys, time, urllib.request
import hashlib
from typing import Optional

# Minimal HL signing — we just need scheduleCancel which is a simple action.
# Reuses the eth_account library if available, else manual ECDSA.
try:
    from eth_account import Account
    from eth_account.messages import encode_typed_data
    HAVE_ETH = True
except ImportError:
    HAVE_ETH = False

HL_API = "https://api.hyperliquid.xyz/exchange"

def sign_schedule_cancel(privkey_hex: str, time_ms: int, nonce: int) -> dict:
    """Sign scheduleCancel action per HL EIP-712 spec.
    Returns the dict to POST as the request body."""
    if not HAVE_ETH:
        raise RuntimeError("pip install eth-account")
    action = {"type": "scheduleCancel", "time": time_ms}
    # HL uses EIP-712 typed data signing. The schema:
    msg = {
        "domain": {
            "chainId": 1337,
            "name": "Exchange",
            "verifyingContract": "0x0000000000000000000000000000000000000000",
            "version": "1",
        },
        "types": {
            "EIP712Domain": [
                {"name": "name", "type": "string"},
                {"name": "version", "type": "string"},
                {"name": "chainId", "type": "uint256"},
                {"name": "verifyingContract", "type": "address"},
            ],
            "Agent": [
                {"name": "source", "type": "string"},
                {"name": "connectionId", "type": "bytes32"},
            ],
        },
        "primaryType": "Agent",
        "message": {
            "source": "a",  # 'a' = mainnet, 'b' = testnet
            "connectionId": _action_hash(action, nonce),
        },
    }
    enc = encode_typed_data(full_message=msg)
    signed = Account.sign_message(enc, private_key=privkey_hex)
    return {
        "action": action,
        "nonce": nonce,
        "signature": {"r": "0x" + signed.r.to_bytes(32, "big").hex(),
                      "s": "0x" + signed.s.to_bytes(32, "big").hex(),
                      "v": signed.v},
        "vaultAddress": None,
    }

def _action_hash(action: dict, nonce: int) -> bytes:
    """Connection id = keccak256(msgpack(action) || nonce_be8 || 0x00 || 0x0000000000000000000000000000000000000000)"""
    import msgpack
    from eth_utils import keccak
    payload = msgpack.packb(action, use_bin_type=False)
    payload += nonce.to_bytes(8, "big")
    payload += b"\x00"  # no vault
    return keccak(payload)

def post(body: dict, timeout: int = 10) -> Optional[dict]:
    req = urllib.request.Request(HL_API,
        data=json.dumps(body).encode(),
        headers={"Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return json.loads(r.read())
    except Exception as e:
        return {"error": str(e)}

def process_alive(name: str) -> bool:
    try:
        out = subprocess.run(["pgrep", "-x", name], capture_output=True, timeout=2)
        return out.returncode == 0
    except Exception:
        return False

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--interval", type=int, default=15,
                    help="seconds between renewals")
    ap.add_argument("--deadline", type=int, default=60,
                    help="seconds-from-now to set HL auto-cancel deadline")
    ap.add_argument("--watch-process", default="gb",
                    help="process name to watch (only renew while alive)")
    ap.add_argument("--key-env-var", default="GB_HL_PRIVKEY",
                    help="env var holding the 0x-prefixed private key")
    ap.add_argument("--dry-run", action="store_true",
                    help="just print, do not POST")
    args = ap.parse_args()

    pk = os.environ.get(args.key_env_var)
    if not pk and not args.dry_run:
        print(f"missing {args.key_env_var}", file=sys.stderr); sys.exit(1)

    was_alive = False
    last_renew = 0
    while True:
        alive = process_alive(args.watch_process)
        if alive and not was_alive:
            print(f"[dms] {args.watch_process} ALIVE — starting renewals", flush=True)
        if not alive and was_alive:
            print(f"[dms] {args.watch_process} DEAD — stopping renewals; HL will auto-cancel at deadline", flush=True)
        was_alive = alive

        if alive and (time.time() - last_renew) >= args.interval:
            deadline_ms = int((time.time() + args.deadline) * 1000)
            nonce = int(time.time() * 1000)
            if args.dry_run:
                print(f"[dms] would renew: deadline={deadline_ms}", flush=True)
            else:
                body = sign_schedule_cancel(pk, deadline_ms, nonce)
                resp = post(body)
                status = (resp or {}).get("status", "ERR")
                if status != "ok":
                    print(f"[dms] renew FAILED: {resp}", flush=True)
                else:
                    print(f"[dms] renewed: deadline={deadline_ms}", flush=True)
            last_renew = time.time()
        time.sleep(1)

if __name__ == "__main__":
    main()
