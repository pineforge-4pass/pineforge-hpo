"""Expected result metadata for the two native byte comparisons and the row-space pin."""

import csv
import hashlib
import json
import struct


def scoring_line(plugin, chart, *, timezone="", fixed=None):
    def encoded(value):
        return json.dumps(value, separators=(",", ":"), sort_keys=True).encode()

    with chart.open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    digest = hashlib.sha256(b"pineforge:ohlcv:barc-le:v1\0")
    for row in rows:
        prices = [float(row[name]) for name in ("open", "high", "low", "close", "volume")]
        digest.update(struct.pack("<5dq", *prices, int(row["timestamp"])))
    settings = {
        "chart_bars": {
            "bars": str(len(rows)), "first_ms": int(rows[0]["timestamp"]),
            "last_ms": int(rows[-1]["timestamp"]), "sha256": digest.hexdigest(),
        },
        "input_timeframe": "1", "script_timeframe": "5", "chart_timezone": timezone,
        "session_calendar": [], "symbol_facts": {}, "trade_start": None, "window": None,
        "finer_bars": None, "symbol_feeds": None, "fixed_inputs": fixed or {},
        "strategy_overrides": {},
        "evaluation_policy": {"division_by_zero": "reject", "non_finite": "reject"},
        "bar_magnifier": {"distribution": "triangle", "on": True, "samples": 6},
    }
    record = {name: hashlib.sha256(encoded(value)).hexdigest() for name, value in settings.items()}
    record["script"] = {"library_sha256": hashlib.sha256(plugin.read_bytes()).hexdigest()}
    return b'  "scoring_identity": ' + encoded(record) + b",\n"
