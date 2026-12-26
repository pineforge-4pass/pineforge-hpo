#!/usr/bin/env python3
"""The runner refuses other units in price files and converts the start of trading to milliseconds.

Usage: test_price_times.py NATIVE STRATEGY [unittest arguments].
STRATEGY is the test strategy of walk-forward.
"""

from __future__ import annotations

from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


NATIVE = Path(sys.argv.pop(1)).resolve()
STRATEGY = Path(sys.argv.pop(1)).resolve()

FIRST = 1704067200000  # Monday, 1 January 2024, in milliseconds
LENGTHS = {"15": 900_000, "240": 14_400_000, "1D": 86_400_000}
# How a unit writes a time, and what the refusal says.
UNITS = {
    "seconds": (lambda ms: ms // 1000, "multiply {} by 1000"),
    "microseconds": (lambda ms: ms * 1000, "divide {} by 1000"),
    "nanoseconds": (lambda ms: ms * 1_000_000, "divide {} by 1000000"),
}


def refusal(stamp: int, unit: str) -> str:
    those = "all times" if unit == "seconds" else "all times like this one"
    return (f": timestamp {stamp} looks like {unit}, and a price file has milliseconds; "
            + UNITS[unit][1].format(those))


def times(timeframe: str, count: int = 40, first: int = FIRST) -> list[int]:
    """The opening times of bars, those of days without the weekends."""
    stamps = [first + number * LENGTHS[timeframe] for number in range(count)]
    return [one for number, one in enumerate(stamps) if timeframe != "1D" or number % 7 < 5]


class PriceTimesTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_price_times_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def write(self, stamps: list[int], name: str = "bars.csv", closes=None) -> Path:
        path = self.root / name
        rows = ["timestamp,open,high,low,close,volume" + (",time_close" if closes else "")]
        for number, stamp in enumerate(stamps):
            price = 100 + number % 7
            close = f",{closes[number]}" if closes else ""
            rows.append(f"{stamp},{price},{price + 2},{price - 2},{price + 1},1{close}")
        path.write_text("\n".join(rows) + "\n", encoding="utf-8")
        return path

    def run_study(self, timeframe: str, *options, refused: str | None = None,
                  code=None) -> subprocess.CompletedProcess[str]:
        """Runs one trial. `refused` is what standard error has to end with then."""
        done = subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", STRATEGY, "--objective", "metrics.all.net_profit",
                "--sampler", "grid", "--int-dim", "Length", 2, 2, 1, "--input-tf", timeframe,
                "--script-tf", timeframe, "--workers", 1, *options)],
            capture_output=True, text=True, check=False)
        if refused is None:
            self.assertEqual(done.returncode, 0, done.stderr)
        else:
            self.assertEqual(done.returncode, 1, done.stdout)
            self.assertTrue(done.stderr.endswith(refused + "\n"), done.stderr)
            self.assertEqual(json.loads(done.stdout)["failure"]["code"], code)
        return done

    def test_a_chart_in_another_unit(self) -> None:
        for timeframe in LENGTHS:
            right = times(timeframe)
            self.run_study(timeframe, "--ohlcv", self.write(right))
            for unit, (write, _) in UNITS.items():
                with self.subTest(timeframe=timeframe, unit=unit):
                    path = self.write([write(stamp) for stamp in right])
                    self.run_study(timeframe, "--ohlcv", path, code="hpo_dataset_invalid",
                                   refused=f"{path} line 2" + refusal(write(right[0]), unit))

    def test_the_first_wrong_row_is_named(self) -> None:
        # The newer part of a file comes from somebody who writes microseconds.
        stamps = times("15")
        stamps[20:] = [stamp * 1000 for stamp in stamps[20:]]
        path = self.write(stamps)
        self.run_study("15", "--ohlcv", path, code="hpo_dataset_invalid",
                       refused=f"{path} line 22" + refusal(stamps[20], "microseconds"))

    def test_made_up_bars_beside_1970_are_no_seconds(self) -> None:
        for first in (0, 1000, 60_000):
            with self.subTest(first=first):
                self.run_study("15", "--ohlcv", self.write(times("15", first=first)))

    def test_a_binary_chart_in_another_unit(self) -> None:
        right = times("15")
        for unit, (write, _) in {None: (lambda ms: ms, ""), **UNITS}.items():
            with self.subTest(unit=unit):
                stamps = [write(stamp) for stamp in right]
                path = self.root / f"{unit}.bin"
                path.write_bytes(b"".join(
                    struct.pack("<5dq", 100, 102, 99, 101, 1, stamp) for stamp in stamps))
                Path(f"{path}.json").write_text(json.dumps({
                    "format": "pf_bar_t/v1", "record_size": 48, "symbol": "TEST", "tf": "15",
                    "count": len(stamps), "first_ts": stamps[0], "last_ts": stamps[-1],
                    "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}), encoding="utf-8")
                self.run_study("15", "--ohlcv-bin", path, code="hpo_dataset_invalid", refused=None
                               if unit is None else f"{path} bar 1" + refusal(stamps[0], unit))

    def test_the_finer_bars_of_the_chart(self) -> None:
        chart = self.write(times("240"))
        for unit, (write, _) in UNITS.items():
            with self.subTest(unit=unit):
                stamps = [write(stamp) for stamp in times("15")]
                path = self.write(stamps, "finer.csv")
                self.run_study("240", "--ohlcv", chart, "--aux-security-feed", path,
                               "--aux-security-input-tf", "15", code="hpo_dataset_invalid",
                               refused=f"{path} line 2" + refusal(stamps[0], unit))

    def test_the_bars_of_another_symbol(self) -> None:
        chart = self.write(times("240"))
        index = self.root / "index.json"
        for timeframe in ("15", "1D"):
            for unit, (write, _) in UNITS.items():
                for with_closes in (False, True):
                    with self.subTest(timeframe=timeframe, unit=unit, closes=with_closes):
                        right = times(timeframe)
                        stamps = [write(stamp) for stamp in right]
                        closes = [write(stamp + LENGTHS[timeframe]) for stamp in right]
                        path = self.write(stamps, "other.csv", closes if with_closes else None)
                        index.write_text(json.dumps(
                            {"symbols": {"OTHER:Y": {"feeds": {timeframe: path.name}}}}),
                            encoding="utf-8")
                        self.run_study(
                            "240", "--ohlcv", chart, "--symbol-feeds", index,
                            code="hpo_study_spec_invalid",
                            refused=f"feed OTHER:Y@{timeframe} ({path}) line 2"
                            + refusal(stamps[0], unit))

    def trade_start(self, chart: Path, given: int, expected: int, unit: str | None = None):
        done = self.run_study("240", "--ohlcv", chart, "--trade-start-ms", given)
        result = json.loads(done.stdout)
        self.assertTrue(result["ok"])
        self.assertEqual(result["trials_completed"], 1)
        (trial,) = result["trials"]
        self.assertEqual(trial["status"], "ok")
        self.assertIsNotNone(trial["objective"])
        self.assertEqual(result["best_value"], trial["objective"])
        self.assertEqual(result["applied_runtime"]["trade_start_ms"], expected)
        notices = [line for line in done.stderr.splitlines() if "trade_start_ms" in line]
        if unit == "before":
            self.assertEqual(notices, [
                f"pineforge-hpo-native: trade_start_ms {given} is neither a day nor a time "
                "within the prices. As milliseconds it lies before the first bar, so it has no effect."
            ])
        else:
            self.assertEqual(notices, [] if unit is None else [
                f"pineforge-hpo-native: Converted trade_start_ms {given} ({unit}) to {expected} ms."
            ])
        return trial["total_trades"], trial["net_profit"]

    def test_the_start_of_trading(self) -> None:
        start = int(datetime(2024, 1, 12, tzinfo=timezone.utc).timestamp()) * 1000
        chart = self.write(times("240", count=28, first=start - 16 * LENGTHS["240"]))
        reference = self.trade_start(chart, start, start)
        self.assertEqual(reference[0], 2)
        self.assertEqual(self.trade_start(chart, 0, 0)[0], 4)
        with self.subTest(unit="date"):
            self.assertEqual(self.trade_start(chart, 20240112, start, "UTC date"), reference)
        for unit, (write, _) in UNITS.items():
            with self.subTest(unit=unit):
                self.assertEqual(self.trade_start(chart, write(start), start, unit), reference)
        for unit, scale in (("microseconds", 1000), ("nanoseconds", 1_000_000)):
            with self.subTest(fractional=unit):
                self.assertEqual(self.trade_start(chart, start * scale + 1, start + 1, unit),
                                 self.trade_start(chart, start + 1, start + 1))

    def test_trade_start_milliseconds_keep_their_meaning(self) -> None:
        chart = self.write(times("240"))
        for start in (-5, 0, FIRST - LENGTHS["1D"], FIRST + 100 * LENGTHS["1D"]):
            with self.subTest(start=start):
                self.trade_start(chart, start, start)
        self.trade_start(chart, LENGTHS["240"], LENGTHS["240"], "before")
        near_epoch = self.write(times("240", first=0))
        self.trade_start(near_epoch, 20251201, 20251201)

    def test_trade_start_requires_a_real_calendar_day(self) -> None:
        leap_day = int(datetime(2024, 2, 29, tzinfo=timezone.utc).timestamp()) * 1000
        chart = self.write(times("240", first=leap_day - 3 * LENGTHS["1D"]))
        with self.subTest(date=20240229):
            self.assertEqual(self.trade_start(chart, 20240229, leap_day, "UTC date"),
                             self.trade_start(chart, leap_day, leap_day))
        # An integer that cannot name a day in this chart retains its meaning as milliseconds.
        no_start = self.run_study("240", "--ohlcv", chart)
        (reference,) = json.loads(no_start.stdout)["trials"]
        self.assertEqual(reference["status"], "ok")
        self.assertGreater(reference["total_trades"], 0)
        for date in (20240112, 20270101, 20230229, 20240431, 20240010, 20241301, 20240100):
            with self.subTest(date=date):
                self.assertEqual(self.trade_start(chart, date, date, "before"),
                                 (reference["total_trades"], reference["net_profit"]))


if __name__ == "__main__":
    unittest.main()
