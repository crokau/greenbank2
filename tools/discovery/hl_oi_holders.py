#!/usr/bin/env python3
# tools/discovery/hl_oi_holders.py — rank top open-interest holders for any HL market.
"""
Hyperliquid exposes no batch "give me top holders for coin X" endpoint, and the
public S3 archive (`s3://hyperliquid-archive`) only publishes L2 book data —
no trades, no node_fills, NO per-trader info. So address discovery is forced
to use the /info `recentTrades` endpoint, which returns the latest ~10-100
trades per market with both counterparty addresses.

  1. ADDRESS DISCOVERY — poll /info recentTrades for the target market (and
     optionally other markets on the same dex that share traders) until we
     have enough unique addresses.

  2. POSITION QUERY    — for each address, POST /info clearinghouseState
     (with the appropriate `dex` parameter for HIP-3 dexs like Ventuals)
     and read the assetPosition for the target coin.

  3. AGGREGATE + RANK  — sort by |size|, print table, optionally dump CSV.

Subcommands:
  markets            — list HL markets (main perps + all HIP-3 dexs + spot).
  addresses-recent   — discover addresses from /info recentTrades.
  holders            — given a coin + address file, query positions and rank.
  top                — end-to-end: market resolve → discover → holders.

Deps: stdlib only for /info path. /info is public, no auth required.
"""

from __future__ import annotations

import argparse
import csv
import json
import sys
import time
import urllib.error
import urllib.request
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from datetime import date, datetime, timedelta
from pathlib import Path

try:
    import boto3
    import botocore
    import lz4.frame
    HAS_S3 = True
except ImportError:
    HAS_S3 = False


INFO_URL = "https://api.hyperliquid.xyz/info"
# Two HL public S3 buckets:
#   s3://hyperliquid-archive     → L2 book data only (no trades/fills)
#   s3://hl-mainnet-node-data    → node_fills_by_block, node_trades, replica_cmds
# Address discovery needs the SECOND bucket, since the first publishes book only.
BUCKET_BOOK  = "hyperliquid-archive"
BUCKET_FILLS = "hl-mainnet-node-data"
REGION = "ap-northeast-1"

REPO_ROOT = Path(__file__).resolve().parents[2]


# ---------- /info client ----------------------------------------------------


def info_post(payload: dict, retries: int = 6) -> dict:
    """POST to /info with exponential backoff on 429/5xx/transport errors."""
    body = json.dumps(payload).encode("utf-8")
    headers = {"Content-Type": "application/json", "User-Agent": "gb2-oi-holders/1"}
    last_err: Exception | None = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(INFO_URL, data=body, headers=headers)
            with urllib.request.urlopen(req, timeout=30) as resp:
                return json.loads(resp.read())
        except urllib.error.HTTPError as e:
            last_err = e
            if e.code in (429, 500, 502, 503, 504):
                time.sleep(min(2 ** attempt, 30))
                continue
            raise
        except (urllib.error.URLError, TimeoutError) as e:
            last_err = e
            time.sleep(min(2 ** attempt, 30))
    raise RuntimeError(f"info_post failed after {retries} retries: {last_err}")


def fetch_meta(dex: str | None = None) -> tuple[dict, list[dict]]:
    """Return (perp_meta, asset_ctxs) for the given dex. dex=None → main HL perps.
    dex="vntl" → Ventuals; dex="xyz" → XYZ markets; etc. See `perp_dexs()`."""
    payload = {"type": "metaAndAssetCtxs"}
    if dex:
        payload["dex"] = dex
    res = info_post(payload)
    return res[0], res[1]


def fetch_spot_meta() -> tuple[dict, list[dict]]:
    res = info_post({"type": "spotMetaAndAssetCtxs"})
    if isinstance(res, list) and len(res) == 2:
        return res[0], res[1]
    return res, []


def perp_dexs() -> list[dict | None]:
    """Returns list of HIP-3 perp dexs. Index 0 = main HL (None); others have
    {name, fullName, deployer, ...}. Use the `name` as the `dex` parameter."""
    return info_post({"type": "perpDexs"})


def clearinghouse_state(address: str, dex: str | None = None) -> dict:
    payload = {"type": "clearinghouseState", "user": address}
    if dex:
        payload["dex"] = dex
    return info_post(payload)


def recent_trades(coin: str, dex: str | None = None) -> list[dict]:
    """Public per-market trade feed. Each entry has `users: [buyer, seller]` —
    use as an alternative address-discovery source when S3 is not accessible."""
    payload = {"type": "recentTrades", "coin": coin}
    if dex:
        payload["dex"] = dex
    res = info_post(payload)
    return res if isinstance(res, list) else []


def spot_clearinghouse_state(address: str) -> dict:
    return info_post({"type": "spotClearinghouseState", "user": address})


def extract_position(state: dict, coin: str) -> dict | None:
    """Perp: return the assetPosition.position dict for `coin`, or None."""
    for ap in state.get("assetPositions", []):
        pos = ap.get("position") or {}
        if pos.get("coin") == coin:
            return pos
    return None


def extract_spot_balance(state: dict, token: str) -> dict | None:
    """Spot: return balance dict {coin, total, hold, ...} for `token`, or None."""
    for b in state.get("balances", []):
        if b.get("coin") == token:
            return b
    return None


# ---------- Market resolution -----------------------------------------------


@dataclass
class MarketInfo:
    coin: str               # canonical name as it appears in /info (e.g. "vntl:ANTHROPIC")
    kind: str               # "perp" or "spot"
    dex: str | None         # HIP-3 dex name (None = main HL perps)
    oi_coins: float         # perp: OI in coin; spot: 0
    mark_px: float          # USD mark
    extra: str = ""         # human-readable note (dex fullName or token fullName)


def resolve_market(coin: str) -> MarketInfo | None:
    """Find `coin` across main HL perps → all HIP-3 perp dexs → spot tokens.

    Accepts coin in either prefixed form ("vntl:ANTHROPIC") or bare
    ("ANTHROPIC", "BTC"). For HIP-3 dexs, prefer the prefixed form to
    disambiguate (multiple dexs can list the same ticker)."""
    # Main HL perps (no dex prefix).
    if ":" not in coin:
        pmeta, pctxs = fetch_meta(dex=None)
        for asset, ctx in zip(pmeta["universe"], pctxs):
            if asset["name"] == coin:
                return MarketInfo(coin, "perp", None,
                                  float(ctx.get("openInterest", 0) or 0),
                                  float(ctx.get("markPx", 0) or 0))

    # HIP-3 perp dexs.
    for d in perp_dexs():
        if not d:
            continue
        dname = d["name"]
        try:
            dmeta, dctxs = fetch_meta(dex=dname)
        except Exception:
            continue
        for asset, ctx in zip(dmeta.get("universe", []), dctxs):
            an = asset["name"]
            # match either full "vntl:ANTHROPIC" or bare "ANTHROPIC" if coin had no prefix
            if an == coin or (":" not in coin and an.split(":", 1)[-1] == coin):
                return MarketInfo(an, "perp", dname,
                                  float(ctx.get("openInterest", 0) or 0),
                                  float(ctx.get("markPx", 0) or 0),
                                  extra=d.get("fullName") or "")

    # Spot fallback (Wagyu-style tokens against USDC).
    smeta, sctxs = fetch_spot_meta()
    tok_by_name = {t["name"]: t for t in smeta.get("tokens", [])}
    bare = coin.split(":", 1)[-1] if ":" in coin else coin
    if bare not in tok_by_name:
        return None
    tok = tok_by_name[bare]
    name_by_idx = {t["index"]: t["name"] for t in smeta["tokens"]}
    mark = 0.0
    for i, u in enumerate(smeta["universe"]):
        names = [name_by_idx.get(j, "") for j in u["tokens"]]
        if len(names) >= 2 and names[0] == bare and names[1] == "USDC":
            if i < len(sctxs):
                ctx = sctxs[i]
                mark = float(ctx.get("markPx") or ctx.get("midPx") or 0)
            break
    return MarketInfo(bare, "spot", None, 0.0, mark,
                      extra=tok.get("fullName") or "")


# ---------- S3 layer --------------------------------------------------------


def _s3():
    if not HAS_S3:
        raise RuntimeError("S3 discovery needs `pip install boto3 lz4`")
    return boto3.client("s3", region_name=REGION)


def s3_key_fills(d: date, hour: int) -> str:
    # hl-mainnet-node-data layout. Each line is a block:
    #   {"local_time":..., "block_time":..., "block_number":..., "events":[
    #     [address, {coin, px, sz, side, time, dir, oid, hash, ...}], ...]}
    return f"node_fills_by_block/hourly/{d.strftime('%Y%m%d')}/{hour}.lz4"


def fetch_lz4(client, key: str, bucket: str = BUCKET_FILLS) -> bytes | None:
    try:
        obj = client.get_object(Bucket=bucket, Key=key, RequestPayer="requester")
        return obj["Body"].read()
    except botocore.exceptions.ClientError as e:
        if e.response["Error"]["Code"] in ("404", "NoSuchKey"):
            return None
        raise


# ---------- Aggregation -----------------------------------------------------


@dataclass
class Holding:
    address: str
    szi: float            # perp: signed coins; spot: token balance (always positive)
    notional_usd: float
    entry_px: float       # perp only; 0 for spot
    unrealized_pnl: float # perp only; 0 for spot
    kind: str = "perp"    # "perp" | "spot"


def query_holders(coin: str, addresses: list[str], kind: str = "perp",
                  dex: str | None = None, mark_px: float = 0.0,
                  parallel: int = 4, progress_every: int = 100) -> list[Holding]:
    out: list[Holding] = []
    seen = 0
    total = len(addresses)

    def one_perp(addr: str) -> Holding | None:
        state = clearinghouse_state(addr, dex=dex)
        pos = extract_position(state, coin)
        if pos is None:
            return None
        szi = float(pos.get("szi", 0))
        if szi == 0:
            return None
        return Holding(
            address=addr, szi=szi,
            notional_usd=float(pos.get("positionValue", 0) or 0),
            entry_px=float(pos.get("entryPx", 0) or 0),
            unrealized_pnl=float(pos.get("unrealizedPnl", 0) or 0),
            kind="perp",
        )

    def one_spot(addr: str) -> Holding | None:
        state = spot_clearinghouse_state(addr)
        bal = extract_spot_balance(state, coin)
        if bal is None:
            return None
        total_bal = float(bal.get("total", 0) or 0)
        if total_bal == 0:
            return None
        return Holding(
            address=addr, szi=total_bal,
            notional_usd=total_bal * mark_px,
            entry_px=0.0, unrealized_pnl=0.0, kind="spot",
        )

    one = one_spot if kind == "spot" else one_perp
    with ThreadPoolExecutor(max_workers=parallel) as ex:
        futs = {ex.submit(one, a): a for a in addresses}
        for fut in as_completed(futs):
            seen += 1
            if seen % progress_every == 0:
                sys.stderr.write(f"  queried {seen}/{total}, {len(out)} with position\n")
            try:
                h = fut.result()
            except Exception as e:
                sys.stderr.write(f"ERR {futs[fut]}: {e}\n")
                continue
            if h:
                out.append(h)
    return out


# ---------- CLI handlers ----------------------------------------------------


def cmd_markets(args):
    rows: list[tuple[str, str, float, float, float, str]] = []  # (kind,name,oi,mark,sort_val,note)
    if args.kind in ("perp", "both"):
        # Main HL perps
        meta, ctxs = fetch_meta(dex=None)
        for asset, ctx in zip(meta["universe"], ctxs):
            oi = float(ctx.get("openInterest", 0) or 0)
            mk = float(ctx.get("markPx", 0) or 0)
            rows.append(("perp", asset["name"], oi, mk, oi * mk, "main HL"))
        # HIP-3 dexs (Ventuals, XYZ, Felix, etc.)
        for d in perp_dexs():
            if not d:
                continue
            dname = d["name"]
            try:
                dmeta, dctxs = fetch_meta(dex=dname)
            except Exception as e:
                sys.stderr.write(f"  skip dex {dname}: {e}\n")
                continue
            for asset, ctx in zip(dmeta.get("universe", []), dctxs):
                oi = float(ctx.get("openInterest", 0) or 0)
                mk = float(ctx.get("markPx", 0) or 0)
                rows.append((f"perp/{dname}", asset["name"], oi, mk, oi * mk,
                             d.get("fullName") or ""))
    if args.kind in ("spot", "both"):
        smeta, sctxs = fetch_spot_meta()
        name_by_idx = {t["index"]: t["name"] for t in smeta["tokens"]}
        full_by_name = {t["name"]: (t.get("fullName") or "") for t in smeta["tokens"]}
        for i, u in enumerate(smeta["universe"]):
            names = [name_by_idx.get(j, "") for j in u["tokens"]]
            if len(names) < 2 or names[1] != "USDC":
                continue
            base = names[0]
            ctx = sctxs[i] if i < len(sctxs) else {}
            mark = float(ctx.get("markPx") or ctx.get("midPx") or 0)
            day_vol = float(ctx.get("dayNtlVlm") or 0)
            rows.append(("spot", base, 0.0, mark, day_vol, full_by_name.get(base, "")))
    if args.grep:
        needle = args.grep.upper()
        rows = [r for r in rows if needle in r[1].upper() or needle in r[5].upper()]
        if not rows:
            sys.stderr.write(f"no market matches {args.grep!r}\n")
            return 1
    rows.sort(key=lambda r: -r[4])
    print(f"{'KIND':<11} {'TICKER':<22} {'OI/DAY-VLM ($)':>16} {'MARK':>14}  NOTE")
    for kind, name, _oi, mark, val, note in rows[:args.limit]:
        print(f"{kind:<11} {name:<22} {val:>16,.0f} {mark:>14,.6f}  {note}")
    return 0


def cmd_peek_fills(args):
    d = datetime.strptime(args.date, "%Y-%m-%d").date()
    client = _s3()
    key = s3_key_fills(d, args.hour)
    sys.stderr.write(f"GET s3://{BUCKET_FILLS}/{key}\n")
    blob = fetch_lz4(client, key)
    if blob is None:
        sys.stderr.write("not found\n")
        return 1
    data = lz4.frame.decompress(blob)
    lines = [ln for ln in data.split(b"\n") if ln]
    for line in lines[:args.n]:
        print(line.decode("utf-8", errors="replace"))
    sys.stderr.write(f"({len(lines)} lines, {len(blob)}B compressed)\n")
    return 0


def cmd_addresses(args):
    client = _s3()
    start = datetime.strptime(args.start, "%Y-%m-%d").date()
    end = datetime.strptime(args.end, "%Y-%m-%d").date()
    # HIP-3 coins like "vntl:ANTHROPIC" appear in fills with the prefix. We
    # match exactly — the node_fills_by_block schema uses the dex-prefixed form.
    coin_target = args.coin
    seen: set[str] = set()
    d = start
    while d <= end:
        for h in range(24):
            key = s3_key_fills(d, h)
            blob = fetch_lz4(client, key)
            if blob is None:
                continue
            try:
                data = lz4.frame.decompress(blob)
            except Exception as e:
                sys.stderr.write(f"decompress fail {key}: {e}\n")
                continue
            n_in_hour = 0
            for line in data.split(b"\n"):
                if not line:
                    continue
                try:
                    rec = json.loads(line)
                except json.JSONDecodeError:
                    continue
                # block-wrapped: {"local_time":..., "events":[[addr, fill], ...]}
                for ev in rec.get("events", []) or []:
                    if not (isinstance(ev, list) and len(ev) >= 2):
                        continue
                    addr = ev[0]
                    fill = ev[1]
                    if not isinstance(fill, dict):
                        continue
                    if coin_target and fill.get("coin") != coin_target:
                        continue
                    if isinstance(addr, str):
                        seen.add(addr.lower())
                        n_in_hour += 1
            sys.stderr.write(
                f"  {d} {h:02d}: +{n_in_hour} matching fills, {len(seen)} unique users\n"
            )
        d += timedelta(days=1)
    if args.output:
        Path(args.output).write_text("\n".join(sorted(seen)) + "\n")
        sys.stderr.write(f"wrote {len(seen)} addresses to {args.output}\n")
    else:
        for u in sorted(seen):
            print(u)
    return 0


def cmd_holders(args):
    addrs = _load_addresses(args.addresses)
    if not addrs:
        sys.stderr.write(f"no addresses found in {args.addresses}\n")
        return 2
    mi = resolve_market(args.coin)
    if mi is None:
        sys.stderr.write(f"market {args.coin!r} not found in perp or spot meta\n")
        return 2
    sys.stderr.write(
        f"querying {len(addrs)} addresses for {mi.coin} "
        f"({mi.kind}{', dex=' + mi.dex if mi.dex else ''})\n"
    )
    holdings = query_holders(mi.coin, addrs, kind=mi.kind, dex=mi.dex,
                             mark_px=mi.mark_px, parallel=args.parallel)
    _print_ranking(mi.coin, holdings, args.limit, market_oi=mi.oi_coins,
                   mark=mi.mark_px, kind=mi.kind)
    if args.output:
        _write_csv(args.output, holdings)
    return 0


def cmd_top(args):
    sys.stderr.write(f"=== top holders for {args.coin} ===\n")

    mi = resolve_market(args.coin)
    if mi is None:
        # fuzzy hints across main perps, all HIP-3 dexs, and spot tokens
        haystack: list[str] = []
        try:
            pmeta, _ = fetch_meta(dex=None)
            haystack += [a["name"] for a in pmeta["universe"]]
        except Exception:
            pass
        for d in perp_dexs():
            if not d:
                continue
            try:
                dmeta, _ = fetch_meta(dex=d["name"])
                haystack += [a["name"] for a in dmeta.get("universe", [])]
            except Exception:
                continue
        try:
            smeta, _ = fetch_spot_meta()
            haystack += [t["name"] for t in smeta.get("tokens", [])]
        except Exception:
            pass
        cand = [n for n in haystack if args.coin.lower() in n.lower()][:10]
        sys.stderr.write(f"market {args.coin!r} not found. close matches: {cand}\n")
        return 2
    sys.stderr.write(
        f"resolved: {mi.coin}  kind={mi.kind}"
        f"{'  dex=' + mi.dex if mi.dex else ''}"
        f"  mark={mi.mark_px}"
        + (f"  OI={mi.oi_coins:,.2f} (${mi.oi_coins*mi.mark_px:,.0f})"
           if mi.kind == "perp" else f"  ({mi.extra})") + "\n"
    )

    # Cache is keyed by dex (not coin) — Ventuals whales trade across listings,
    # so a single dex-wide address pool reused across markets is what we want.
    # Cache grows monotonically across runs (union, never overwrite).
    cache_name = f"hl_addrs_{mi.dex}.txt" if mi.dex else f"hl_addrs_{mi.coin.replace(':', '_')}.txt"
    cache = Path(args.cache_addresses or f"/tmp/{cache_name}")
    seen: set[str] = set(_load_addresses(str(cache)))
    if seen:
        sys.stderr.write(f"loaded {len(seen)} cached addresses from {cache}\n")

    do_poll = args.refresh_addresses or not seen
    if do_poll:
        targets: list[tuple[str, str | None]] = [(mi.coin, mi.dex)]
        if args.cross_market_dex and mi.dex:
            try:
                dmeta, _ = fetch_meta(dex=mi.dex)
                for a in dmeta.get("universe", []):
                    if a["name"] != mi.coin:
                        targets.append((a["name"], mi.dex))
            except Exception as e:
                sys.stderr.write(f"  cross-market fetch failed: {e}\n")
        for poll_i in range(args.polls):
            for coin_t, dex_t in targets:
                try:
                    trades = recent_trades(coin_t, dex=dex_t)
                except Exception as e:
                    sys.stderr.write(f"  recentTrades({coin_t}) failed: {e}\n")
                    continue
                n0 = len(seen)
                for tr in trades:
                    for u in tr.get("users", []) or []:
                        if u:
                            seen.add(u.lower())
                added = len(seen) - n0
                if added:
                    sys.stderr.write(f"  poll {poll_i+1}: {coin_t} +{added} (total {len(seen)})\n")
            if poll_i + 1 < args.polls:
                time.sleep(args.poll_interval)
        cache.write_text("\n".join(sorted(seen)) + "\n")
        sys.stderr.write(f"wrote {len(seen)} addresses to {cache} (union with prior runs)\n")
    addrs = sorted(seen)
    if not addrs:
        sys.stderr.write("no addresses discovered\n")
        return 2
    sys.stderr.write(f"querying {len(addrs)} addresses ({mi.kind})\n")

    holdings = query_holders(mi.coin, addrs, kind=mi.kind, dex=mi.dex,
                             mark_px=mi.mark_px, parallel=args.parallel)
    _print_ranking(mi.coin, holdings, args.limit, market_oi=mi.oi_coins,
                   mark=mi.mark_px, kind=mi.kind)
    if args.output:
        _write_csv(args.output, holdings)
    return 0


# ---------- helpers ---------------------------------------------------------


def _load_addresses(path: str) -> list[str]:
    p = Path(path)
    if not p.exists():
        return []
    out: list[str] = []
    for line in p.read_text().splitlines():
        line = line.strip().lower()
        if line.startswith("0x") and len(line) == 42:
            out.append(line)
    return out


def _print_ranking(coin: str, holdings: list[Holding], limit: int,
                   market_oi: float | None = None, mark: float | None = None,
                   kind: str = "perp"):
    holdings.sort(key=lambda h: -abs(h.szi))
    print()
    if kind == "perp":
        print(f"{'#':>3}  {'ADDRESS':<44} {'SIDE':>5} {'SIZE':>14} "
              f"{'NOTIONAL ($)':>16} {'ENTRY':>10} {'uPnL ($)':>12} {'% OI':>7}")
        print("-" * 124)
        for i, h in enumerate(holdings[:limit], 1):
            side = "LONG" if h.szi > 0 else "SHORT"
            pct = f"{abs(h.szi) / market_oi * 100:6.2f}%" if market_oi else "  n/a "
            print(f"{i:>3}  {h.address:<44} {side:>5} {h.szi:>14.4f} "
                  f"{h.notional_usd:>16,.0f} {h.entry_px:>10.4f} "
                  f"{h.unrealized_pnl:>12,.0f} {pct:>7}")
        print()
        long_sz = sum(h.szi for h in holdings if h.szi > 0)
        short_sz = sum(-h.szi for h in holdings if h.szi < 0)
        long_n = sum(1 for h in holdings if h.szi > 0)
        short_n = sum(1 for h in holdings if h.szi < 0)
        print(f"discovered: {long_n} long ({long_sz:,.4f} {coin})  "
              f"{short_n} short ({short_sz:,.4f} {coin})")
        if market_oi:
            captured = (long_sz + short_sz) / (2 * market_oi) * 100
            print(f"market OI : {market_oi:,.4f} {coin}  "
                  f"(captured ≈ {captured:.1f}% in discovered addresses)")
    else:  # spot
        print(f"{'#':>3}  {'ADDRESS':<44} {'BALANCE':>16} {'NOTIONAL ($)':>16}")
        print("-" * 88)
        for i, h in enumerate(holdings[:limit], 1):
            print(f"{i:>3}  {h.address:<44} {h.szi:>16.6f} {h.notional_usd:>16,.0f}")
        print()
        total_bal = sum(h.szi for h in holdings)
        print(f"discovered holders: {len(holdings)}  "
              f"total tracked balance: {total_bal:,.4f} {coin} "
              f"(~${total_bal * (mark or 0):,.0f})")


def _write_csv(path: str, holdings: list[Holding]):
    holdings.sort(key=lambda h: -abs(h.szi))
    with open(path, "w", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["rank", "address", "side", "szi", "notional_usd",
                    "entry_px", "unrealized_pnl"])
        for i, h in enumerate(holdings, 1):
            w.writerow([i, h.address, "long" if h.szi > 0 else "short",
                        h.szi, h.notional_usd, h.entry_px, h.unrealized_pnl])
    sys.stderr.write(f"wrote {len(holdings)} rows to {path}\n")


# ---------- main ------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    mk = sub.add_parser("markets", help="list HL markets (perp + spot, including Wagyu/Ventuals-style)")
    mk.add_argument("--grep", help="case-insensitive substring filter on ticker or fullName")
    mk.add_argument("--kind", choices=["perp", "spot", "both"], default="both")
    mk.add_argument("--limit", type=int, default=200)
    mk.set_defaults(func=cmd_markets)

    rt = sub.add_parser("addresses-recent",
                        help="discover addresses from /info recentTrades (no S3 needed)")
    rt.add_argument("--coin", required=True,
                    help="full HL coin name, e.g. vntl:ANTHROPIC or BTC")
    rt.add_argument("--polls", type=int, default=1,
                    help="number of recentTrades polls to accumulate")
    rt.add_argument("--poll-interval", type=float, default=5.0,
                    help="seconds between polls (only if --polls > 1)")
    rt.add_argument("--output", help="write addresses to file (else stdout)")

    def cmd_addresses_recent(args):
        mi = resolve_market(args.coin)
        if mi is None:
            sys.stderr.write(f"unknown market {args.coin!r}\n")
            return 2
        seen: set[str] = set()
        last_tid: int | None = None
        for i in range(args.polls):
            trades = recent_trades(mi.coin, dex=mi.dex)
            new_in_poll = 0
            for tr in trades:
                tid = tr.get("tid")
                for u in tr.get("users", []) or []:
                    if u and u.lower() not in seen:
                        seen.add(u.lower())
                        new_in_poll += 1
                if last_tid is None or (tid and tid > last_tid):
                    last_tid = tid
            sys.stderr.write(f"  poll {i+1}/{args.polls}: +{new_in_poll} new, {len(seen)} unique\n")
            if i + 1 < args.polls:
                time.sleep(args.poll_interval)
        if args.output:
            Path(args.output).write_text("\n".join(sorted(seen)) + "\n")
            sys.stderr.write(f"wrote {len(seen)} addresses to {args.output}\n")
        else:
            for u in sorted(seen):
                print(u)
        return 0
    rt.set_defaults(func=cmd_addresses_recent)

    pf = sub.add_parser("peek-fills", help="dump first N lines of one node_fills hour")
    pf.add_argument("--date", required=True, help="YYYY-MM-DD")
    pf.add_argument("--hour", type=int, default=0)
    pf.add_argument("-n", type=int, default=5)
    pf.set_defaults(func=cmd_peek_fills)

    ad = sub.add_parser("addresses", help="extract unique addresses from node_fills")
    ad.add_argument("--coin", help="filter by coin (e.g. ANTHROPIC); omit for all")
    ad.add_argument("--start", required=True, help="YYYY-MM-DD inclusive")
    ad.add_argument("--end", required=True, help="YYYY-MM-DD inclusive")
    ad.add_argument("--output", help="write one address per line; stdout if omitted")
    ad.set_defaults(func=cmd_addresses)

    hd = sub.add_parser("holders", help="rank positions for a given address file")
    hd.add_argument("--coin", required=True)
    hd.add_argument("--addresses", required=True, help="file with one 0x address per line")
    hd.add_argument("--parallel", type=int, default=4)
    hd.add_argument("--limit", type=int, default=50)
    hd.add_argument("--output", help="full CSV of all holdings")
    hd.set_defaults(func=cmd_holders)

    tp = sub.add_parser("top", help="end-to-end: discover + rank")
    tp.add_argument("--coin", required=True)
    tp.add_argument("--polls", type=int, default=1,
                    help="number of /info recentTrades polls (per market)")
    tp.add_argument("--poll-interval", type=float, default=10.0,
                    help="seconds between polls when --polls > 1")
    tp.add_argument("--cross-market-dex", action="store_true",
                    help="also poll all OTHER markets on the same HIP-3 dex "
                         "(broadens address set — same whales trade across listings)")
    tp.add_argument("--parallel", type=int, default=4)
    tp.add_argument("--limit", type=int, default=50)
    tp.add_argument("--output", help="full CSV of all holdings")
    tp.add_argument("--cache-addresses",
                    help="path to cache the discovered address list (default /tmp)")
    tp.add_argument("--refresh-addresses", action="store_true",
                    help="re-discover even if cache exists")
    tp.set_defaults(func=cmd_top)

    args = ap.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
