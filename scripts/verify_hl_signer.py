#!/usr/bin/env python3
"""verify_hl_signer.py — confirm C++ HL signer ≡ eth-account.

Drives the C++ signer (via a tiny self-test binary or by reading test fixtures
emitted by the test binary) and compares against a reference signature computed
by `eth-account` + the canonical HL action-hash formula.

Run BEFORE pointing the native HL venue at mainnet money:
    python3 scripts/verify_hl_signer.py

If everything matches → exit 0.
If any vector diverges → exit 1, prints which (vector_idx, field) failed.

Requires (pip install): eth-account, msgpack
"""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

try:
    from eth_account import Account
    from eth_account.messages import encode_typed_data
    from eth_utils import keccak
    import msgpack
except ImportError as e:
    print(f"missing dep: {e}\n"
          f"  pip install eth-account msgpack eth-utils", file=sys.stderr)
    sys.exit(2)

REPO = Path(__file__).resolve().parent.parent


# ---- Reference implementation (lifted from hyperliquid-python-sdk) --------

def hl_action_hash(action: dict, vault_address: str | None, nonce: int) -> bytes:
    data = msgpack.packb(action)
    data += nonce.to_bytes(8, "big")
    if vault_address is None:
        data += b"\x00"
    else:
        data += b"\x01"
        data += bytes.fromhex(vault_address.removeprefix("0x"))
    return keccak(data)


def hl_sign_action(priv_hex: str, action: dict, nonce: int,
                    is_mainnet: bool, vault: str | None = None) -> dict:
    conn_id = hl_action_hash(action, vault, nonce)
    source  = "a" if is_mainnet else "b"
    typed = {
        "domain": {
            "name": "Exchange",
            "version": "1",
            "chainId": 1337,
            "verifyingContract": "0x0000000000000000000000000000000000000000",
        },
        "types": {
            "EIP712Domain": [
                {"name": "name",              "type": "string"},
                {"name": "version",           "type": "string"},
                {"name": "chainId",           "type": "uint256"},
                {"name": "verifyingContract", "type": "address"},
            ],
            "Agent": [
                {"name": "source",       "type": "string"},
                {"name": "connectionId", "type": "bytes32"},
            ],
        },
        "primaryType": "Agent",
        "message": {"source": source, "connectionId": conn_id},
    }
    msg = encode_typed_data(full_message=typed)
    sig = Account.sign_message(msg, private_key=priv_hex)
    return {
        "r": hex(sig.r)[2:].rjust(64, "0"),
        "s": hex(sig.s)[2:].rjust(64, "0"),
        "v": sig.v,
    }


# ---- C++ side: invoke a tiny inline helper binary -------------------------

CXX_HELPER_SRC = R"""
// Builds inline. Reads (priv_hex, source, conn_hex_64) on stdin, one per line,
// prints "r_hex s_hex v" on stdout. Used by verify_hl_signer.py only.
#include <cstdio>
#include <iostream>
#include <string>
#include "../venue/hl_signer.hpp"
using namespace gb::venue;

int main() {
    std::string priv_hex, source, conn_hex;
    if (!std::getline(std::cin, priv_hex)) return 1;
    if (!std::getline(std::cin, source))   return 1;
    if (!std::getline(std::cin, conn_hex)) return 1;
    auto priv   = hlsign::hex32(priv_hex);
    auto conn   = hlsign::hex32(conn_hex);
    auto digest = hlsign::hash_hl_agent(source, conn);
    auto sig    = hlsign::sign_digest(digest, priv);
    auto hex = [](const std::array<std::uint8_t, 32>& b) {
        static const char* H = "0123456789abcdef";
        std::string s; s.reserve(64);
        for (auto x : b) { s.push_back(H[x>>4]); s.push_back(H[x&0xf]); }
        return s;
    };
    std::printf("%s %s %u\n", hex(sig.r).c_str(), hex(sig.s).c_str(),
                 static_cast<unsigned>(sig.v));
    return 0;
}
"""


def build_helper() -> Path:
    """Compile the C++ helper if missing. Returns path to the binary."""
    binary = REPO / "build" / "default" / "_verify_signer_helper"
    src    = REPO / "build" / "default" / "_verify_signer_helper.cpp"
    if binary.exists() and src.exists() and src.read_text() == CXX_HELPER_SRC:
        return binary
    src.parent.mkdir(parents=True, exist_ok=True)
    src.write_text(CXX_HELPER_SRC)
    # We need gb2_venue + secp256k1 + crypto. Easiest path: a manual compile
    # against the already-built static lib.
    cmd = [
        "c++", "-std=c++20", "-O2",
        "-I", str(REPO),
        str(src),
        str(REPO / "build" / "default" / "libgb2_venue.a"),
        "-lsecp256k1",
        "-L", "/opt/homebrew/lib",
        "-I", "/opt/homebrew/include",
        "-lssl", "-lcrypto",
        "-lcurl",
        "-o", str(binary),
    ]
    subprocess.run(cmd, check=True)
    return binary


def cxx_sign(binary: Path, priv_hex: str, source: str, conn_hex: str) -> dict:
    out = subprocess.run([str(binary)], input=f"{priv_hex}\n{source}\n{conn_hex}\n",
                           text=True, capture_output=True, check=True).stdout.strip()
    r, s, v = out.split()
    return {"r": r, "s": s, "v": int(v)}


# ---- Test vectors --------------------------------------------------------

PRIV = "0x4646464646464646464646464646464646464646464646464646464646464646"

# Three increasing-realism actions. Vector 3 mirrors a real $20 BTC market sell.
VECTORS = [
    {
        "name":   "tiny order, mainnet",
        "action": {
            "type": "order",
            "orders": [{
                "a": 0, "b": False, "p": "60000", "s": "0.0001",
                "r": False, "t": {"limit": {"tif": "Ioc"}},
            }],
            "grouping": "na",
        },
        "nonce":      1717179000123,
        "is_mainnet": True,
    },
    {
        "name":   "cancel, mainnet",
        "action": {
            "type": "cancel",
            "cancels": [{"a": 1, "o": 9876543210}],
        },
        "nonce":      1717179001456,
        "is_mainnet": True,
    },
    {
        "name":   "$20 BTC market sell (reduce-only), mainnet",
        "action": {
            "type": "order",
            "orders": [{
                "a": 0, "b": False, "p": "60000", "s": "0.00033",
                "r": True, "t": {"limit": {"tif": "Ioc"}},
            }],
            "grouping": "na",
        },
        "nonce":      1717180000789,
        "is_mainnet": True,
    },
]


def main() -> int:
    helper = build_helper()
    print(f"helper: {helper}")
    ok = True
    for i, vec in enumerate(VECTORS):
        ref = hl_sign_action(PRIV, vec["action"], vec["nonce"],
                               vec["is_mainnet"])
        # Recompute the connection_id ourselves to drive the C++ side.
        conn_hex = hl_action_hash(vec["action"], None, vec["nonce"]).hex()
        cpp = cxx_sign(helper, PRIV, "a" if vec["is_mainnet"] else "b", conn_hex)
        match = (ref["r"] == cpp["r"] and
                  ref["s"] == cpp["s"] and
                  ref["v"] == cpp["v"])
        tag = "OK" if match else "MISMATCH"
        print(f"[{tag}] vec {i}: {vec['name']}")
        if not match:
            ok = False
            for k in ("r", "s", "v"):
                if str(ref[k]) != str(cpp[k]):
                    print(f"    {k}: ref={ref[k]}  cpp={cpp[k]}")
    if not ok:
        print("\nFAILED — do NOT point the native HL venue at mainnet until "
              "the signer matches eth-account.", file=sys.stderr)
        return 1
    print("\nAll vectors match. C++ signer is byte-equivalent to eth-account.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
