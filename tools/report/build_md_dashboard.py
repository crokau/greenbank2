#!/usr/bin/env python3
"""Live dashboard for the md-collect data collector.

Reads the latest session manifest + each symbol's most-recent .gbn files
and renders a single HTML page showing:
  - session status (started, uptime, markets)
  - per-symbol live state (last trade, latest book mid, freshness)
  - file growth + disk usage
  - per-stream event rate (last 60 s)

The page emits `<meta http-equiv="refresh" content="5">` so the browser
re-fetches every 5 s, and a background tmux loop rebuilds the HTML at the
same cadence.

Usage:
    python3 build_md_dashboard.py --root /home/ubuntu/greenbank2-data/hl \
                                    --out runs/md_dashboard

Stream record layouts (from venue/canonical.hpp):
  - trades.gbn:   48 B header-style trade records (TradeRec)
  - book.gbn:     book diffs (variable; we just count file size for rate)
  - meta.gbn:     funding/mark/OI updates
  - lifecycle.gbn: order/fill events (empty in pure-MD mode)
"""
from __future__ import annotations
import argparse
import json
import os
import struct
import sys
import time
from datetime import datetime, timezone
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / 'tools' / 'trade_labeler'))
from gbn_reader import read_trades_gbn  # noqa: E402


REFRESH_SECONDS = 5
RATE_WINDOW_S = 60


def latest_manifest(root: Path) -> dict | None:
    mdir = root / 'manifests'
    if not mdir.exists(): return None
    files = sorted(mdir.glob('*.json'))
    if not files: return None
    try:
        return json.loads(files[-1].read_text())
    except Exception:
        return None


def stream_files(symbol_dir: Path, stream: str) -> list[Path]:
    return sorted(symbol_dir.glob(f'*_{stream}.gbn'))


def session_files(raw_dir: Path, session_id: str, symbol: str,
                    stream: str) -> list[Path]:
    """Files for the active session in raw/, named
    `<day>T<session_id>_<symbol>_<stream>.gbn`."""
    if not raw_dir.exists() or not session_id:
        return []
    return sorted(raw_dir.glob(f'*T{session_id}_{symbol}_{stream}.gbn'))


def file_size_total(files: list[Path]) -> int:
    return sum(f.stat().st_size for f in files if f.exists())


def newest_mtime(files: list[Path]) -> float:
    if not files: return 0
    return max(f.stat().st_mtime for f in files)


HEADER_FMT = "<IIII Q qqqq 32s 40s"
HEADER_SIZE = struct.calcsize(HEADER_FMT)
TRADE_REC_FMT = "<qqqqQB7s"
TRADE_REC_SIZE = struct.calcsize(TRADE_REC_FMT)  # 48


def latest_trade_summary(files: list[Path]) -> dict | None:
    """Read the last trade record by file-size offset.

    Live recorder writes header_n=0 while collecting and only patches the
    final count on close, so we can't trust header_n. Compute records by
    body size and seek directly to the last 48-byte record."""
    if not files: return None
    f = files[-1]
    try:
        size = f.stat().st_size
        if size < HEADER_SIZE + TRADE_REC_SIZE:
            return {'n': 0, 'last_px': None, 'last_qty': None, 'last_ts_ns': 0,
                    'tick': 0, 'lot': 0}
        with open(f, 'rb') as fp:
            raw = fp.read(HEADER_SIZE)
            (_magic, _ver, _schema, _rec_sz, _hdr_n, tn, td, ln, ld,
              _name, _) = struct.unpack(HEADER_FMT, raw)
            tick = tn / td
            lot  = ln / ld
            body_bytes = size - HEADER_SIZE
            n_records  = body_bytes // TRADE_REC_SIZE
            if n_records == 0:
                return {'n': 0, 'last_px': None, 'last_qty': None,
                        'last_ts_ns': 0, 'tick': tick, 'lot': lot}
            # Seek to the LAST record
            fp.seek(HEADER_SIZE + (n_records - 1) * TRADE_REC_SIZE)
            rec_bytes = fp.read(TRADE_REC_SIZE)
            (exch_ts, recv_ts, price_ticks, qty_lots,
              _id, aggressor, _pad) = struct.unpack(TRADE_REC_FMT, rec_bytes)
            return {
                'n':              int(n_records),
                'last_ts_ns':     int(exch_ts),
                'last_recv_ns':   int(recv_ts),
                'last_px':        float(price_ticks) * tick,
                'last_qty':       float(qty_lots)    * lot,
                'last_aggressor': int(aggressor),
                'tick':           tick,
                'lot':            lot,
            }
    except Exception as e:
        return {'error': str(e)[:80]}


def rate_per_sec(files: list[Path], window_s: int = RATE_WINDOW_S) -> float:
    """Rough bytes-per-second over the last `window_s` of writes."""
    cutoff = time.time() - window_s
    bytes_in_window = 0
    for f in files:
        try:
            st = f.stat()
            if st.st_mtime >= cutoff:
                # Crude approximation: file written within window, count its size
                # delta against window. Better would be to track sizes over time.
                bytes_in_window += st.st_size
        except FileNotFoundError:
            continue
    return bytes_in_window / window_s


def fmt_bytes(n: int) -> str:
    for u in ['B', 'KB', 'MB', 'GB']:
        if n < 1024: return f'{n:.1f} {u}'
        n /= 1024
    return f'{n:.1f} TB'


def fmt_age(seconds: float) -> tuple[str, str]:
    """Return (label, css class)."""
    if seconds < 5:
        return f'{seconds:.1f}s ago', 'fresh'
    if seconds < 30:
        return f'{seconds:.0f}s ago', 'ok'
    if seconds < 300:
        return f'{int(seconds // 60)}m ago', 'stale'
    return f'{int(seconds // 60)}m ago', 'dead'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', required=True,
                     help='md-collect record root (contains by-symbol/, '
                          'manifests/, raw/)')
    ap.add_argument('--out',  required=True,
                     help='output dir for index.html (served by nginx)')
    args = ap.parse_args()

    root = Path(args.root)
    out  = Path(args.out); out.mkdir(parents=True, exist_ok=True)

    manifest = latest_manifest(root)
    now      = time.time()
    now_dt   = datetime.now(timezone.utc)

    if manifest:
        markets = [m['symbol'] for m in manifest.get('markets', [])]
        ticks   = {m['symbol']: m['tick'] for m in manifest.get('markets', [])}
        lots    = {m['symbol']: m['lot']  for m in manifest.get('markets', [])}
        session_start = manifest.get('start_unix', 0)
        session_id    = manifest.get('session_id', '?')
        venue         = manifest.get('venue', '?')
    else:
        markets, ticks, lots = [], {}, {}
        session_start = 0; session_id = '?'; venue = '?'

    raw_dir = root / 'raw'
    rows = []
    total_bytes = 0
    total_trades_n = 0
    for sym in markets:
        # Active session writes to raw/; by-symbol/ is for closed sessions.
        trade_fs = session_files(raw_dir, session_id, sym, 'trades')
        book_fs  = session_files(raw_dir, session_id, sym, 'book')
        meta_fs  = session_files(raw_dir, session_id, sym, 'meta')
        if not trade_fs and not book_fs and not meta_fs:
            rows.append({'symbol': sym, 'missing': True})
            continue

        bytes_per_sym = (file_size_total(trade_fs) + file_size_total(book_fs)
                          + file_size_total(meta_fs))
        total_bytes += bytes_per_sym

        last_mtime  = max(newest_mtime(trade_fs), newest_mtime(book_fs),
                           newest_mtime(meta_fs))
        age_s       = max(0.0, now - last_mtime) if last_mtime > 0 else 9999
        age_str, age_cls = fmt_age(age_s)

        trade_info = latest_trade_summary(trade_fs)
        total_trades_n += (trade_info or {}).get('n', 0) or 0

        rows.append({
            'symbol':      sym,
            'tick':        ticks.get(sym),
            'lot':         lots.get(sym),
            'last_mtime':  last_mtime,
            'age_s':       age_s,
            'age_str':     age_str,
            'age_cls':     age_cls,
            'trade':       trade_info,
            'bytes':       bytes_per_sym,
            'trade_bytes': file_size_total(trade_fs),
            'book_bytes':  file_size_total(book_fs),
            'meta_bytes':  file_size_total(meta_fs),
            'rate_Bps':    (rate_per_sec(trade_fs) + rate_per_sec(book_fs)
                            + rate_per_sec(meta_fs)),
        })

    session_uptime_s = now - session_start if session_start else 0
    overall_freshest = min((r.get('age_s', 9999) for r in rows
                              if not r.get('missing')), default=9999)
    overall_cls = ('fresh' if overall_freshest < 5
                   else 'ok' if overall_freshest < 30
                   else 'stale' if overall_freshest < 300 else 'dead')

    # ---- HTML ----
    tr_rows = []
    for r in rows:
        if r.get('missing'):
            tr_rows.append(f'<tr><td>{r["symbol"]}</td>'
                            f'<td colspan="9" class="dead">no data</td></tr>')
            continue
        t = r.get('trade') or {}
        last_px  = t.get('last_px')
        last_qty = t.get('last_qty')
        last_ts  = t.get('last_ts_ns', 0)
        last_iso = (datetime.fromtimestamp(last_ts / 1e9, timezone.utc)
                    .strftime('%H:%M:%S.%f')[:-3]) if last_ts else '—'
        aggressor = t.get('last_aggressor')
        side = '↑BID' if aggressor == 0 else '↓ASK' if aggressor == 1 else '?'
        side_cls = 'pos' if aggressor == 0 else 'neg' if aggressor == 1 else ''
        px_cell  = f'<td>${last_px:,.6f}</td>'  if last_px  else '<td>—</td>'
        qty_cell = f'<td>{last_qty:,.4f}</td>'   if last_qty else '<td>—</td>'
        tr_rows.append(
            f'<tr>'
            f'<td><b>{r["symbol"]}</b></td>'
            f'<td class="{r["age_cls"]}">{r["age_str"]}</td>'
            f'<td>{last_iso} UTC</td>'
            f'{px_cell}'
            f'{qty_cell}'
            f'<td class="{side_cls}">{side}</td>'
            f'<td>{fmt_bytes(r["bytes"])}</td>'
            f'<td>{fmt_bytes(r["trade_bytes"])}</td>'
            f'<td>{fmt_bytes(r["book_bytes"])}</td>'
            f'<td>{fmt_bytes(r["meta_bytes"])}</td>'
            f'<td>{fmt_bytes(int(r["rate_Bps"]))}/s</td>'
            f'</tr>'
        )

    table_body = '\n'.join(tr_rows)
    if not rows:
        table_body = ('<tr><td colspan="11" style="text-align:center;color:#888">'
                       'no manifest found — is md-collect running?</td></tr>')

    uptime_str = (f'{int(session_uptime_s // 3600)}h '
                  f'{int((session_uptime_s % 3600) // 60)}m')
    html = f"""<!doctype html>
<html><head>
<meta charset="utf-8">
<meta http-equiv="refresh" content="{REFRESH_SECONDS}">
<title>md-collect — live dashboard</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1400px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
h1 {{ margin-bottom: 4px; }}
.meta {{ color: #666; margin-bottom: 16px; font-size: 14px; }}
.summary {{ background: #eef; padding: 12px 18px; border-radius: 4px;
            font-size: 14px; margin: 10px 0 20px; }}
table {{ border-collapse: collapse; width: 100%; font-size: 13px;
        font-feature-settings: 'tnum'; }}
th, td {{ border: 1px solid #e0e0e0; padding: 8px 10px; text-align: right; }}
th:first-child, td:first-child {{ text-align: left; }}
th {{ background: #f0f0f0; }}
.fresh {{ color: #2ca02c; font-weight: 600; }}
.ok    {{ color: #1f77b4; }}
.stale {{ color: #f0ad4e; }}
.dead  {{ color: #d62728; font-weight: 600; }}
.pos   {{ color: #2ca02c; }}
.neg   {{ color: #d62728; }}
.status-dot {{ display: inline-block; width: 12px; height: 12px;
              border-radius: 50%; vertical-align: middle; margin-right: 6px; }}
.status-dot.fresh {{ background: #2ca02c; box-shadow: 0 0 6px #2ca02c; }}
.status-dot.ok    {{ background: #1f77b4; }}
.status-dot.stale {{ background: #f0ad4e; }}
.status-dot.dead  {{ background: #d62728; }}
a.back {{ display: inline-block; padding: 6px 12px; background: #f0f0f0;
          border-radius: 4px; text-decoration: none; color: #333; }}
.refresh-note {{ float: right; color: #888; font-size: 12px; }}
</style>
</head><body>
<a class="back" href="../index.html">← all runs</a>
<span class="refresh-note">page auto-refreshes every {REFRESH_SECONDS}s · rendered {now_dt.strftime('%H:%M:%S UTC')}</span>
<h1><span class="status-dot {overall_cls}"></span>md-collect — live dashboard</h1>
<div class="meta">venue: <b>{venue}</b> · session: <code>{session_id}</code> ·
uptime: <b>{uptime_str}</b> · {len(markets)} markets</div>

<div class="summary">
<b>Status:</b> freshest stream {overall_freshest:.1f}s old &nbsp;|&nbsp;
<b>Total on disk:</b> {fmt_bytes(total_bytes)} &nbsp;|&nbsp;
<b>Trades in latest files:</b> {total_trades_n:,}
</div>

<table>
<thead><tr>
<th>symbol</th>
<th>last event</th>
<th>last trade (UTC)</th>
<th>last px</th>
<th>last qty</th>
<th>aggressor</th>
<th>total bytes</th>
<th>trades</th>
<th>book</th>
<th>meta</th>
<th>throughput</th>
</tr></thead>
<tbody>
{table_body}
</tbody>
</table>

<p style="color:#888;font-size:12px;margin-top:30px">
freshness: <span class="fresh">●</span> &lt;5s &nbsp;
<span class="ok">●</span> 5-30s &nbsp;
<span class="stale">●</span> 30s-5m &nbsp;
<span class="dead">●</span> &gt;5m
</p>
</body></html>
"""
    (out / 'index.html').write_text(html)

    # Drop a headline so the top-level runs index lists us
    headline = {
        'run_id':     out.name,
        'config':     'md-collect live dashboard (auto-refresh)',
        'strategy':   'live',
        'scale':      0, 'net_usd': 0, 'net_scaled': 0,
        'sharpe':     0, 'max_dd':  0, 'fills': 0,
        'days':       0, 'trade_rows': total_trades_n,
        'fees':       0,
        'built_at':   now_dt.isoformat(timespec='seconds'),
    }
    (out / 'headline.json').write_text(json.dumps(headline, indent=2))


if __name__ == '__main__':
    main()
