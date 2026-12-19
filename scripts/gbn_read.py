#!/usr/bin/env python3
"""Minimal .gbn reader for research (pure stdlib, no numpy).
Usage:
  gbn_read.py trades  <trades.gbn>            -> ex_ts_ns,recv_ts_ns,px,sz,aggressor(0=sell,1=buy),id
  gbn_read.py bookmid <book.gbn> [--ms N]     -> ex_ts_ns,recv_ts_ns,best_bid,best_ask,mid,bid_sz,ask_sz (downsample N ms)
  gbn_read.py fills   <lifecycle.gbn>         -> ex_ts_ns,recv_ts_ns,oid,px,sz,side(0=bid,1=ask),maker,fee (Fill recs)
  gbn_read.py header  <any.gbn>               -> print header json
Notes: use ex_ts_ns (exchange clock) for markout/adverse-selection. price=ticks*tick, size=lots*lot.
"""
import sys, struct

HDR = struct.Struct("<IIIIQqqqq32s40s")  # 128 bytes
TR  = struct.Struct("<qqqqQB7s")         # TradeRec 48
BK  = struct.Struct("<qqqqBB6s")         # BookRec 40
LC  = struct.Struct("<qqQIqqdBBBBH6s")   # LifecycleRec 64

def header(path):
    with open(path, "rb") as f:
        raw = f.read(128)
    m, ver, schema, recsize, count, tn, td, ln, ld, name, _ = HDR.unpack(raw)
    return dict(magic=hex(m), version=ver, schema=schema, record_size=recsize,
                count=count, tick=tn/td, lot=ln/ld,
                market=name.split(b"\0")[0].decode("utf-8", "replace"))

def _body(path):
    with open(path, "rb") as f:
        f.read(128)
        return f.read()

def trades(path):
    h = header(path); tick, lot = h["tick"], h["lot"]
    o = ["ex_ts_ns,recv_ts_ns,px,sz,aggressor,id"]; n = 0
    for ex, rv, pt, ql, tid, agg, _ in TR.iter_unpack(_body(path)):
        o.append("%d,%d,%.6f,%.4f,%d,%d" % (ex, rv, pt*tick, ql*lot, agg, tid)); n += 1
    sys.stdout.write("\n".join(o) + "\n")
    sys.stderr.write("[trades] %s recs=%d tick=%g lot=%g\n" % (h["market"], n, tick, lot))

def bookmid(path, ms=0):
    h = header(path); tick, lot = h["tick"], h["lot"]
    bids, asks = {}, {}; prev_snap = 0; last_emit = None
    o = ["ex_ts_ns,recv_ts_ns,best_bid,best_ask,mid,bid_sz,ask_sz"]
    for ex, rv, pt, ql, side, snap, _ in BK.iter_unpack(_body(path)):
        if snap and not prev_snap:
            bids.clear(); asks.clear()
        prev_snap = snap
        d = bids if side == 0 else asks
        if ql == 0: d.pop(pt, None)
        else: d[pt] = ql
        if not bids or not asks: continue
        bb = max(bids); ba = min(asks)
        if bb >= ba:
            while bids and asks and max(bids) >= min(asks):
                if len(bids) >= len(asks): bids.pop(max(bids), None)
                else: asks.pop(min(asks), None)
            if not bids or not asks: continue
            bb = max(bids); ba = min(asks)
        if ms and last_emit is not None and (ex - last_emit) < ms*1_000_000: continue
        last_emit = ex
        o.append("%d,%d,%.6f,%.6f,%.6f,%.4f,%.4f" % (ex, rv, bb*tick, ba*tick, (bb+ba)/2*tick, bids[bb]*lot, asks[ba]*lot))
    sys.stdout.write("\n".join(o) + "\n")
    sys.stderr.write("[bookmid] %s recs->emitted=%d\n" % (h["market"], len(o)-1))

MT = struct.Struct("<qqBB6sddqq8s")     # MetaRec 64
def meta(path):
    h = header(path); tick = h["tick"]
    o = ["ex_ts_ns,recv_ts_ns,kind,a,b,mark_px"]; nk = {1:0,2:0,3:0,4:0}
    for ex, rv, kind, side, _p, a, b, nxt, pt, _r in MT.iter_unpack(_body(path)):
        nk[kind] = nk.get(kind,0)+1
        mark = pt*tick if kind in (3,4) else 0.0
        o.append("%d,%d,%d,%.8g,%.8g,%.6f" % (ex, rv, kind, a, b, mark))
    sys.stdout.write("\n".join(o) + "\n")
    sys.stderr.write("[meta] %s OI=%d Funding=%d Mark=%d Liq=%d\n" % (h["market"], nk[1], nk[2], nk[3], nk[4]))

def fills(path):
    h = header(path); tick, lot = h["tick"], h["lot"]
    o = ["ex_ts_ns,recv_ts_ns,oid,px,sz,side,maker,fee"]; n = 0
    for ex, rv, oid, cid, pt, ql, fee, kind, side, maker, state, reason, _ in LC.iter_unpack(_body(path)):
        if kind != 2: continue
        o.append("%d,%d,%d,%.6f,%.4f,%d,%d,%.6f" % (ex, rv, oid, pt*tick, ql*lot, side, maker, fee)); n += 1
    sys.stdout.write("\n".join(o) + "\n")
    sys.stderr.write("[fills] %s fill_recs=%d\n" % (h["market"], n))

if __name__ == "__main__":
    cmd, path = sys.argv[1], sys.argv[2]
    if cmd == "header":
        import json; print(json.dumps(header(path), indent=2))
    elif cmd == "trades": trades(path)
    elif cmd == "bookmid":
        ms = int(sys.argv[sys.argv.index("--ms")+1]) if "--ms" in sys.argv else 0
        bookmid(path, ms)
    elif cmd == "fills": fills(path)
    elif cmd == "meta": meta(path)
    else: sys.exit("unknown cmd " + cmd)
