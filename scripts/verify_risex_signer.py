#!/usr/bin/env python3
"""verify_risex_signer.py — generate reference EIP-712 vectors for RISEx.

Computes, for a fixed test vector, the expected encoded payloads,
struct-hashes, digests, and EIP-2098 compact signatures that the C++
signer (venue/risex_signer.cpp) must reproduce byte-for-byte.

Run:
    python3 scripts/verify_risex_signer.py

Output is JSON on stdout. The C++ unit test embeds these constants and
asserts byte-equal.

Requires:
    pip install eth-account eth-abi eth-utils
"""
from __future__ import annotations

import json
import sys

try:
    from eth_account import Account
    from eth_account.messages import encode_typed_data
    from eth_abi.packed import encode_packed
    from eth_abi import encode as abi_encode
    from eth_utils import keccak, to_bytes
except ImportError as e:
    print(f"missing dep: {e}\n"
          f"  pip install eth-account eth-abi eth-utils", file=sys.stderr)
    sys.exit(2)


# ---- Fixed test vector (do NOT change after the C++ test is wired up) -----

TEST_PRIV = "0x4646464646464646464646464646464646464646464646464646464646464646"
TEST_ACCOUNT = "0x742d35Cc6634C0532925a3b844Bc454e4438f44e"
TEST_SIGNER  = "0xCa35b7d915458EF540aDe6068dFe2F44E8fa733c"

DOMAIN = {
    # NB: live /v1/auth/eip712-domain returns name="RISEx" (not "RiseXAuthorization"
    # as the docs example shows). Verified against api.testnet.rise.trade 2026-05-31.
    "name": "RISEx",
    "version": "1",
    "chainId": 11155931,                                            # Rise testnet
    "verifyingContract": "0x6da86f486b5e6536358f5b122dbe184522ca0ee3", # auth contract
}

# ---- Payloads --------------------------------------------------------------

PLACE_ORDER = {
    "market_id": 1,                                                  # BTC/USDC
    "size_steps": 10_000,                                            # 0.01 BTC at step 1e-6 (interpretation TBD; integer matches REST)
    "price_ticks": 500_000,                                          # 50,000 USDC at step 0.1
    "side": 0,                                                       # Long
    "post_only": True,
    "reduce_only": False,
    "stp_mode": 1,                                                   # ExpireTaker
    "order_type": 1,                                                 # Limit
    "tif": 0,                                                        # GTC
    "expiry": 1_800_000_000,                                          # ~2027
}

CANCEL_ORDER = {
    "market_id": 1,
    "order_id_hex": "0x000000380000000900000000000000640000000000000000",   # 24 bytes
}

LEVERAGE = {
    "market_id": 1,
    "leverage_wei": 10 * 10**18,                                     # 10x
}

PERMIT = {
    "account": TEST_ACCOUNT,
    "payload_hash_hex": None,            # filled per encode
    "nonce_anchor": 42,
    "nonce_bitmap_index": 7,
    "deadline": 1_700_000_000,
    "permission": 1,                     # All
}

REGISTER = {
    "signer": TEST_SIGNER,
    "message": "Please sign in with your wallet to access RISEx.",
    "expiration": 1_700_000_000,
    "nonce_anchor": 42,
    "nonce_bitmap_index": 7,
}


# ---- Encoders --------------------------------------------------------------

def encode_place(po: dict) -> bytes:
    flags = 0
    if po["side"] == 1: flags |= 0x01
    if po["post_only"]: flags |= 0x02
    if po["reduce_only"]: flags |= 0x04
    flags |= (po["stp_mode"] & 0x03) << 3
    return encode_packed(
        ["uint64", "uint128", "uint128", "uint8", "uint8", "uint8", "uint32"],
        [po["market_id"], po["size_steps"], po["price_ticks"],
         flags, po["order_type"], po["tif"], po["expiry"]],
    )


def encode_cancel(co: dict) -> bytes:
    mid = co["market_id"].to_bytes(8, "big")
    oid = bytes.fromhex(co["order_id_hex"].removeprefix("0x"))
    assert len(oid) == 24, "order_id must be 24 bytes"
    return mid + oid


def encode_leverage(lv: dict) -> bytes:
    return abi_encode(["uint256", "uint128"], [lv["market_id"], lv["leverage_wei"]])


# ---- EIP-712 ---------------------------------------------------------------

TYPES_VW = {
    "EIP712Domain": [
        {"name": "name",              "type": "string"},
        {"name": "version",           "type": "string"},
        {"name": "chainId",           "type": "uint256"},
        {"name": "verifyingContract", "type": "address"},
    ],
    "VerifyWitness": [
        {"name": "account",     "type": "address"},
        {"name": "hash",        "type": "bytes32"},
        {"name": "nonceAnchor", "type": "uint48"},
        {"name": "nonceBitmap", "type": "uint8"},
        {"name": "deadline",    "type": "uint32"},
        {"name": "permission",  "type": "uint8"},
    ],
}

TYPES_RS = {
    "EIP712Domain": TYPES_VW["EIP712Domain"],
    "RegisterSigner": [
        {"name": "signer",      "type": "address"},
        {"name": "message",     "type": "string"},
        {"name": "expiration",  "type": "uint32"},
        {"name": "nonceAnchor", "type": "uint48"},
        {"name": "nonceBitmap", "type": "uint8"},
    ],
}


def sign_vw(payload_hash: bytes) -> dict:
    msg = {
        "account":     PERMIT["account"],
        "hash":        payload_hash,
        "nonceAnchor": PERMIT["nonce_anchor"],
        "nonceBitmap": PERMIT["nonce_bitmap_index"],
        "deadline":    PERMIT["deadline"],
        "permission":  PERMIT["permission"],
    }
    signable = encode_typed_data(
        domain_data=DOMAIN,
        message_types={"VerifyWitness": TYPES_VW["VerifyWitness"]},
        message_data=msg,
    )
    signed = Account.from_key(TEST_PRIV).sign_message(signable)
    return {
        "digest":  signable.body.hex(),       # the 32-byte struct-hash post-prefix; see below
        "header":  signable.header.hex(),
        "version": signable.version.hex(),
        "r":       signed.r.to_bytes(32, "big").hex(),
        "s":       signed.s.to_bytes(32, "big").hex(),
        "v":       signed.v,
        "sig65":   signed.signature.hex(),
    }


def sign_rs() -> dict:
    msg = {
        "signer":      REGISTER["signer"],
        "message":     REGISTER["message"],
        "expiration":  REGISTER["expiration"],
        "nonceAnchor": REGISTER["nonce_anchor"],
        "nonceBitmap": REGISTER["nonce_bitmap_index"],
    }
    signable = encode_typed_data(
        domain_data=DOMAIN,
        message_types={"RegisterSigner": TYPES_RS["RegisterSigner"]},
        message_data=msg,
    )
    signed = Account.from_key(TEST_PRIV).sign_message(signable)
    return {
        "r": signed.r.to_bytes(32, "big").hex(),
        "s": signed.s.to_bytes(32, "big").hex(),
        "v": signed.v,
    }


# ---- Manual EIP-712 digest computation (for cross-check) ------------------

def manual_domain_separator() -> bytes:
    th = keccak(
        b"EIP712Domain(string name,string version,"
        b"uint256 chainId,address verifyingContract)"
    )
    return keccak(
        th
        + keccak(DOMAIN["name"].encode())
        + keccak(DOMAIN["version"].encode())
        + DOMAIN["chainId"].to_bytes(32, "big")
        + bytes(12) + bytes.fromhex(DOMAIN["verifyingContract"].removeprefix("0x"))
    )


def manual_vw_struct_hash(payload_hash: bytes) -> bytes:
    th = keccak(
        b"VerifyWitness(address account,bytes32 hash,"
        b"uint48 nonceAnchor,uint8 nonceBitmap,"
        b"uint32 deadline,uint8 permission)"
    )
    buf = (
        th
        + bytes(12) + bytes.fromhex(PERMIT["account"].removeprefix("0x"))
        + payload_hash
        + PERMIT["nonce_anchor"].to_bytes(32, "big")
        + PERMIT["nonce_bitmap_index"].to_bytes(32, "big")
        + PERMIT["deadline"].to_bytes(32, "big")
        + PERMIT["permission"].to_bytes(32, "big")
    )
    return keccak(buf)


def manual_digest_vw(payload_hash: bytes) -> bytes:
    return keccak(b"\x19\x01" + manual_domain_separator() + manual_vw_struct_hash(payload_hash))


def manual_rs_struct_hash() -> bytes:
    th = keccak(
        b"RegisterSigner(address signer,string message,"
        b"uint32 expiration,uint48 nonceAnchor,uint8 nonceBitmap)"
    )
    buf = (
        th
        + bytes(12) + bytes.fromhex(REGISTER["signer"].removeprefix("0x"))
        + keccak(REGISTER["message"].encode())
        + REGISTER["expiration"].to_bytes(32, "big")
        + REGISTER["nonce_anchor"].to_bytes(32, "big")
        + REGISTER["nonce_bitmap_index"].to_bytes(32, "big")
    )
    return keccak(buf)


def manual_digest_rs() -> bytes:
    return keccak(b"\x19\x01" + manual_domain_separator() + manual_rs_struct_hash())


# ---- Compact (EIP-2098) signature ----------------------------------------

def compact(r_hex: str, s_hex: str, v: int) -> str:
    r = bytes.fromhex(r_hex)
    s = bytearray(bytes.fromhex(s_hex))
    # v ∈ {27, 28}. Recid = v - 27. Set top bit of s if recid == 1 (odd y).
    if v == 28:
        s[0] |= 0x80
    return (r + bytes(s)).hex()


# ---- Main ------------------------------------------------------------------

def main():
    out = {}

    # Encoded payloads
    place_bytes  = encode_place(PLACE_ORDER)
    cancel_bytes = encode_cancel(CANCEL_ORDER)
    lev_bytes    = encode_leverage(LEVERAGE)
    out["encode_place_hex"]    = place_bytes.hex()
    out["encode_cancel_hex"]   = cancel_bytes.hex()
    out["encode_leverage_hex"] = lev_bytes.hex()
    assert len(place_bytes)  == 47, f"place encoding must be 47 bytes, got {len(place_bytes)}"
    assert len(cancel_bytes) == 32, f"cancel encoding must be 32 bytes, got {len(cancel_bytes)}"
    assert len(lev_bytes)    == 64, f"leverage encoding must be 64 bytes, got {len(lev_bytes)}"

    # Manual domain separator + struct + digest
    ds = manual_domain_separator()
    out["domain_separator_hex"] = ds.hex()

    place_payload_hash  = keccak(place_bytes)
    cancel_payload_hash = keccak(cancel_bytes)
    lev_payload_hash    = keccak(lev_bytes)
    out["place_payload_hash_hex"]    = place_payload_hash.hex()
    out["cancel_payload_hash_hex"]   = cancel_payload_hash.hex()
    out["leverage_payload_hash_hex"] = lev_payload_hash.hex()

    out["vw_struct_hash_place_hex"]  = manual_vw_struct_hash(place_payload_hash).hex()
    out["vw_digest_place_hex"]       = manual_digest_vw(place_payload_hash).hex()
    out["vw_digest_cancel_hex"]      = manual_digest_vw(cancel_payload_hash).hex()
    out["vw_digest_leverage_hex"]    = manual_digest_vw(lev_payload_hash).hex()

    out["rs_struct_hash_hex"] = manual_rs_struct_hash().hex()
    out["rs_digest_hex"]      = manual_digest_rs().hex()

    # eth-account signature (cross-check that our manual digest matches what
    # eth-account would have produced — if so, the digests above are sound).
    eth_vw_place = sign_vw(place_payload_hash)
    out["eth_sign_vw_place"] = {
        "r": eth_vw_place["r"], "s": eth_vw_place["s"], "v": eth_vw_place["v"],
        "compact": compact(eth_vw_place["r"], eth_vw_place["s"], eth_vw_place["v"]),
    }

    eth_rs = sign_rs()
    out["eth_sign_rs"] = {
        "r": eth_rs["r"], "s": eth_rs["s"], "v": eth_rs["v"],
        "compact": compact(eth_rs["r"], eth_rs["s"], eth_rs["v"]),
    }

    # Echo the test vector so the C++ test can reproduce it verbatim.
    out["inputs"] = {
        "priv": TEST_PRIV,
        "account": TEST_ACCOUNT,
        "signer_addr": TEST_SIGNER,
        "domain": DOMAIN,
        "place_order": PLACE_ORDER,
        "cancel_order": CANCEL_ORDER,
        "leverage": LEVERAGE,
        "permit": {k: v for k, v in PERMIT.items() if k != "payload_hash_hex"},
        "register": REGISTER,
    }

    print(json.dumps(out, indent=2))


if __name__ == "__main__":
    main()
