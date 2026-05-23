#!/usr/bin/env python3
"""Scan ~/greenbank2/runs/ for run bundles and write a top-level index.html
with a sortable table of all runs."""
from __future__ import annotations
import argparse
import json
from datetime import datetime
from pathlib import Path


PAGE = """<!doctype html>
<html><head>
<meta charset="utf-8">
<title>greenbank2 — backtest runs</title>
<style>
body {{ font-family: -apple-system,Helvetica,Arial,sans-serif; max-width: 1400px;
        margin: 20px auto; padding: 0 20px; color: #222; }}
h1 {{ margin-bottom: 4px; }}
.meta {{ color: #666; margin-bottom: 16px; }}
table {{ border-collapse: collapse; width: 100%; font-size: 13px; }}
th, td {{ border: 1px solid #e0e0e0; padding: 6px 10px; text-align: right;
        font-feature-settings: 'tnum'; cursor: pointer; }}
th:first-child, td:first-child {{ text-align: left; cursor: default; }}
th {{ background: #f0f0f0; user-select: none; }}
th.sorted-asc::after {{ content: ' ▲'; }}
th.sorted-desc::after {{ content: ' ▼'; }}
tr:hover {{ background: #fafafa; }}
.pos {{ color: #2ca02c; }}
.neg {{ color: #d62728; }}
a {{ color: #1f77b4; text-decoration: none; }}
a:hover {{ text-decoration: underline; }}
.summary {{ background: #eef; padding: 10px 16px; border-radius: 4px;
            margin: 10px 0; font-size: 13px; }}
</style>
</head><body>
<h1>greenbank2 backtest runs</h1>
<div class="meta">refreshed {built_at} · {n_runs} run(s)</div>
<div class="summary">
total runs: {n_runs} · total fills: {total_fills:,} · combined NET @ scale:
<b class="{combined_cls}">${combined:+,.0f}</b>
</div>
{running_block}
<h2>All runs</h2>
<table id="runs">
<thead><tr>
<th>run_id</th>
<th>strategy / pair</th>
<th>scale</th>
<th>net ($)</th>
<th>net @ scale ($)</th>
<th>Sharpe</th>
<th>max DD ($)</th>
<th>fills</th>
<th>days</th>
<th>fees</th>
<th>built</th>
</tr></thead>
<tbody>
{rows}
</tbody></table>

<script>
const tbl = document.getElementById('runs');
const ths = tbl.tHead.rows[0].cells;
for (let i = 1; i < ths.length; i++) {{
    ths[i].addEventListener('click', () => sortBy(i));
}}
function sortBy(col) {{
    const tb   = tbl.tBodies[0];
    const rows = Array.from(tb.rows);
    const asc  = !(ths[col].classList.contains('sorted-asc'));
    rows.sort((a, b) => {{
        const va = parse(a.cells[col].dataset.v || a.cells[col].innerText);
        const vb = parse(b.cells[col].dataset.v || b.cells[col].innerText);
        return asc ? (va > vb ? 1 : -1) : (va < vb ? 1 : -1);
    }});
    rows.forEach(r => tb.appendChild(r));
    for (const th of ths) th.classList.remove('sorted-asc', 'sorted-desc');
    ths[col].classList.add(asc ? 'sorted-asc' : 'sorted-desc');
}}
function parse(s) {{
    const n = parseFloat(s.replace(/[^0-9.eE+-]/g, ''));
    return isNaN(n) ? s : n;
}}
// initial sort: Sharpe desc
sortBy(5); sortBy(5);
</script>
</body></html>
"""


def find_running_jobs():
    """Return list of (config_id, runtime, last_log_line) for active runs."""
    import subprocess, re, os
    try:
        out = subprocess.check_output(['pgrep', '-fa',
                                        r'scripts/greenbank run sim_'],
                                       text=True)
    except subprocess.CalledProcessError:
        return []
    jobs = []
    seen = set()
    for line in out.strip().splitlines():
        # Only count the actual python invocations, not the watcher shells
        # that mention the config name in their pgrep/until args.
        if 'python3 scripts/greenbank run' not in line:
            continue
        m = re.search(r'scripts/greenbank run (\S+)', line)
        if not m: continue
        cfg = m.group(1).rstrip('"\'').split()[0]
        if cfg in seen: continue
        seen.add(cfg)
        pid = line.split()[0]
        try:
            etime = subprocess.check_output(
                ['ps', '-p', pid, '-o', 'etime='], text=True).strip()
        except subprocess.CalledProcessError:
            etime = '?'
        log = f'/tmp/{cfg}.log'
        if not os.path.exists(log):
            # dash_zec exception: log path is /tmp/dash_zec.log
            alt = f'/tmp/{cfg.replace("sim_serious_","").lower()}.log'
            if os.path.exists(alt): log = alt
        tail = ''
        try:
            with open(log) as f:
                tail = f.readlines()[-1].strip()[:120]
        except Exception:
            tail = '(no log)'
        jobs.append((cfg, etime, tail))
    return jobs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', required=True, help='runs/ directory')
    args = ap.parse_args()

    root = Path(args.root)
    if not root.exists():
        root.mkdir(parents=True, exist_ok=True)

    headlines = []
    for hf in sorted(root.glob('*/headline.json')):
        try:
            headlines.append(json.loads(hf.read_text()))
            headlines[-1]['_dir'] = hf.parent.name
        except Exception as e:
            print(f'skip {hf}: {e}')

    rows = []
    for h in headlines:
        cls_net   = 'pos' if h.get('net_usd', 0)    >= 0 else 'neg'
        cls_scl   = 'pos' if h.get('net_scaled', 0) >= 0 else 'neg'
        cls_sh    = 'pos' if h.get('sharpe', 0)     >= 0 else 'neg'
        rows.append(
            f'<tr>'
            f'<td><a href="{h["_dir"]}/index.html">{h.get("run_id", h["_dir"])}</a></td>'
            f'<td>{h.get("strategy","")} / {h.get("config","")}</td>'
            f'<td data-v="{h.get("scale",0)}">{h.get("scale", 0)}×</td>'
            f'<td data-v="{h.get("net_usd",0)}" class="{cls_net}">${h.get("net_usd",0):+,.2f}</td>'
            f'<td data-v="{h.get("net_scaled",0)}" class="{cls_scl}">${h.get("net_scaled",0):+,.0f}</td>'
            f'<td data-v="{h.get("sharpe",0)}" class="{cls_sh}">{h.get("sharpe",0):+.2f}</td>'
            f'<td data-v="{h.get("max_dd",0)}">${h.get("max_dd",0):,.0f}</td>'
            f'<td data-v="{h.get("fills",0)}">{h.get("fills",0):,}</td>'
            f'<td data-v="{h.get("days",0)}">{h.get("days",0)}</td>'
            f'<td data-v="{h.get("fees",0)}">${h.get("fees",0):,.0f}</td>'
            f'<td>{h.get("built_at","")}</td>'
            f'</tr>'
        )

    total_fills    = sum(h.get('fills', 0) for h in headlines)
    combined       = sum(h.get('net_scaled', 0) for h in headlines)
    combined_cls   = 'pos' if combined >= 0 else 'neg'

    running = find_running_jobs()
    if running:
        running_rows = ''.join(
            f'<tr><td>{cfg}</td><td>{etime}</td><td><code>{tail}</code></td></tr>'
            for cfg, etime, tail in running)
        running_block = (
            f'<h2>Running now ({len(running)})</h2>'
            f'<table><thead><tr><th>config</th><th>runtime</th>'
            f'<th>last log line</th></tr></thead><tbody>'
            f'{running_rows}</tbody></table>')
    else:
        running_block = ''

    html = PAGE.format(
        rows='\n'.join(rows) or
              '<tr><td colspan="11" style="text-align:center;color:#888">'
              'no runs yet — build one with tools/report/build_run.py</td></tr>',
        n_runs=len(headlines),
        total_fills=total_fills,
        combined=combined,
        combined_cls=combined_cls,
        built_at=datetime.utcnow().isoformat(timespec='seconds') + 'Z',
        running_block=running_block,
    )
    (root / 'index.html').write_text(html)
    print(f'wrote {root/"index.html"} ({len(headlines)} runs)')


if __name__ == '__main__':
    main()
