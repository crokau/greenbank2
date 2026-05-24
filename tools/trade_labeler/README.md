# trade_labeler

Tinder-style web UI for hand-labeling **optimal trade candidates** discovered
from the canonical `.gbn` trade files in `data/canonical/`. Built so we can
accumulate good/bad labels for later ML training.

Covers all 17 markets currently in `data/canonical/`: PUMPUSDT, BTCUSDT,
1000BONK/FLOKI/SHIB, ADA, AVAX, DASH, LDO, LTC, SAND, SUI, VET, VIRTUAL,
XLM, XRP, ZEC.

## How candidates are found

1. Read every `*_trades.gbn` for the asset, aggregate to 1-minute OHLCV bars.
2. Run a zigzag pivot scan with a minimum deflection (default **2%**) — each
   peak↔trough leg is a candidate trade (long if trough→peak, short if reverse).
3. Filter by minimum PnL%, minimum/maximum duration (default 5min–7d).
4. Sub-sample to the top-N by PnL, then re-sort chronologically.

This is intentionally simple — the point is to surface visually plausible
"best trades" the model could one day try to predict. The human label is the
ground truth.

## Run it

```bash
cd tools/trade_labeler
/Users/order66/Documents/GitHub/GreenBank/.venv/bin/python server.py --port 5057
```

Open <http://localhost:5057>.

The Flask backend uses the GreenBank venv (`numpy`/`pandas`/`flask`). The UI
loads Plotly from CDN.

### Generate candidates

Either from the UI ("Discover trades" button) or CLI:

```bash
/Users/order66/Documents/GitHub/GreenBank/.venv/bin/python discover.py \
    --asset PUMPUSDT --min-move 2.0 --min-pnl 2.0 --max-trades 300
```

Expect ~30s per asset (one full pass through every daily `.gbn` file).

## Keyboard shortcuts

| Key      | Action          |
|----------|-----------------|
| `→`      | label **good**  |
| `←`      | label **bad**   |
| `↓`      | label **skip**  |
| `U`      | undo last label |

## Output

Labels are appended to `labels/<ASSET>.jsonl`, one JSON row per decision:

```json
{"asset":"PUMPUSDT","idx":12,"label":"good","trade":{...},"ts_labeled":"..."}
```

Combine across assets with:

```bash
cat labels/*.jsonl > all_labels.jsonl
```

## Layout

```
trade_labeler/
├── gbn_reader.py      # parse .gbn → minute bars
├── discover.py        # zigzag pivot scan → candidate trades
├── server.py          # Flask backend (REST + index.html)
├── templates/
│   └── index.html     # Plotly chart, arrow-key bindings
├── cache/             # per-asset bars.parquet + trades.json (generated)
└── labels/            # per-asset labels.jsonl (generated)
```
