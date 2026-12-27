#!/usr/bin/env python3
"""A study over chosen days of its price file, made by the native runner.

Usage: test_study_window.py NATIVE STRATEGY OTHER [unittest arguments].
STRATEGY is the test strategy of walk-forward, which can run a window of its chart. OTHER is a
strategy library that can't. test_study_window_e2e.py asks the real engine.
"""

from __future__ import annotations

import json
import os
from datetime import datetime, timezone
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


NATIVE = Path(sys.argv.pop(1)).resolve()
STRATEGY = Path(sys.argv.pop(1)).resolve()
OTHER = Path(sys.argv.pop(1)).resolve()

HOUR = 3_600_000
FIRST = 1704067200000  # Monday, 1 January 2024
ROWS = 40
LAST = FIRST + (ROWS - 1) * HOUR
# Ten earlier bars, twenty chosen ones and ten behind them.
START, END = FIRST + 10 * HOUR, FIRST + 30 * HOUR
WINDOW = ("--window-start-ms", START, "--window-end-ms", END)
LATER = ("--window-start-ms", START, "--window-end-ms", END + HOUR)
SOBOL = ("--sampler", "sobol", "--max-trials", 2)


class StudyWindowTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_study_window_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.bars = self.write_bars(ROWS)

    def write_bars(self, count: int) -> Path:
        """The first bars of the file."""
        path = self.root / f"bars-{count}.csv"
        rows = ["timestamp,open,high,low,close,volume"]
        price = 48
        for number in range(count):
            close = (64, 80, 112, 96, 64, 48, 72)[number % 7]
            rows.append(f"{FIRST + number * HOUR},{price},{max(price, close)},"
                        f"{min(price, close)},{close},1")
            price = close
        path.write_text("\n".join(rows) + "\n", encoding="utf-8")
        return path

    def run_native(self, *options, strategy=STRATEGY) -> subprocess.CompletedProcess:
        return subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", strategy, "--ohlcv", self.bars,
                "--objective", "metrics.all.net_profit", "--sampler", "grid",
                "--int-dim", "Length", 2, 5, 1, "--input-tf", 60, "--script-tf", 60,
                "--workers", 2, *options)],
            capture_output=True, text=True, check=False)

    def study(self, *options) -> dict:
        done = self.run_native(*options)
        self.assertEqual(done.returncode, 0, done.stderr)
        return json.loads(done.stdout)

    def kept(self, name: str, *options) -> Path:
        """The file of a study's result."""
        path = self.root / name
        self.study(*options, "--output", path)
        return path

    def refused(self, *options, code: str, sentence: str, exit_code=1, strategy=STRATEGY) -> None:
        done = self.run_native(*options, strategy=strategy)
        self.assertEqual(done.returncode, exit_code, done.stdout)
        self.assertEqual(json.loads(done.stdout)["failure"]["code"], code, done.stderr)
        self.assertIn(sentence, done.stderr)

    def test_every_run_has_the_window_and_the_bars_up_to_its_end(self) -> None:
        mark = self.root / "runs.txt"
        chosen = self.study(*WINDOW, "--fixed-input", "MemoryMark", mark)
        self.assertEqual(chosen["applied_runtime"],
                         {"window": {"start_ms": START, "end_ms": END}})
        # The strategy writes down what each of its runs was: a window's by its start.
        self.assertEqual([line.split()[0] for line in mark.read_text().splitlines()],
                         [f"test:{START}"] * 4)
        self.assertEqual([trial["backtest"]["input_bars_processed"] for trial in chosen["trials"]],
                         [30] * 4)
        self.assertTrue(any(trial["total_trades"] for trial in chosen["trials"]))
        # Bars at or behind the end have no part in it.
        self.assertEqual(self.study(*WINDOW, "--ohlcv", self.write_bars(30))["trials"],
                         self.study(*WINDOW)["trials"])
        self.assertNotIn("applied_runtime", self.study())

    def test_a_file_without_an_earlier_bar_will_do(self) -> None:
        done = self.run_native("--window-start-ms", FIRST, "--window-end-ms", END)
        # What the search says of its winner, and nothing of the bars.
        self.assertEqual((done.returncode, done.stderr), (
            0, "pineforge-hpo-native: the best trial 1: 5 trades, 4 closed, 1 still open at the "
               "end\n"))
        for trial in json.loads(done.stdout)["trials"]:
            self.assertEqual(trial["backtest"]["input_bars_processed"], 30)

    def june_prices(self):
        # The chart begins on Monday 3 June and ends on Friday 28 June.
        june = datetime(2024, 6, 1, tzinfo=timezone.utc)
        start = int(june.timestamp()) * 1000
        days = [day for day in range(30) if june.replace(day=day + 1).weekday() < 5]
        lines = self.bars.read_text().splitlines()
        stamps = [start + (24 * day + hour) * HOUR for day in days for hour in (9, 10)]
        self.assertEqual(len(stamps), len(lines) - 1)
        rows = [f"{stamp},{line.split(',', 1)[1]}" for stamp, line in zip(stamps, lines[1:])]
        self.bars.write_text("\n".join([lines[0], *rows]) + "\n")
        return start, start + 30 * 24 * HOUR

    def test_window_units_outside_the_file(self) -> None:
        start, end = self.june_prices()
        october = int(datetime(2024, 10, 1, tzinfo=timezone.utc).timestamp()) * 1000
        distant = int(datetime(2099, 12, 31, tzinfo=timezone.utc).timestamp()) * 1000
        for left, right, expected_end in (
            (20240601, 20240701, end),
            (start, 20240701, end),
            (20240601, end, end),
            (start // 1000, end // 1000, end),
            (start * 1000 - 1, end * 1000 + 1, end),
            (start * 1_000_000 - 1, end * 1_000_000 + 1, end),
            (20240601, 20241001, october),
            (start // 1000, october // 1000, october),
            (start, 20991231, distant),
        ):
            with self.subTest(left=left, right=right):
                twin = self.study("--window-start-ms", start, "--window-end-ms", expected_end)
                self.assertEqual(len(twin["trials"]), 4)
                self.assertGreater(len({t["objective"] for t in twin["trials"]}), 1)
                run = self.run_native("--window-start-ms", left, "--window-end-ms", right)
                self.assertEqual(run.returncode, 0, run.stderr)
                actual = json.loads(run.stdout)
                self.assertEqual(actual["applied_runtime"]["window"],
                                 {"start_ms": start, "end_ms": expected_end})
                self.assertEqual(actual["trials"], twin["trials"])
                for field, raw, ms in (("window_start_ms", left, start),
                                       ("window_end_ms", right, expected_end)):
                    notices = [line for line in run.stderr.splitlines() if field in line]
                    self.assertEqual(len(notices), int(raw != ms), run.stderr)
                    for line in notices:
                        self.assertIn(str(raw), line)
                        self.assertIn(str(ms), line)

    def test_date_window_continues_from_result_and_folder(self) -> None:
        start, end = self.june_prices()
        dates = ("--window-start-ms", 20240601, "--window-end-ms", 20240701)
        millis = ("--window-start-ms", start, "--window-end-ms", end)
        rows = self.root / "whole.jsonl"
        whole = self.study(*millis)
        self.study(*millis, "--trials-file", rows)
        parent = self.kept("june.json", *dates, "--max-trials", 2)
        rest = self.study(*dates, "--max-trials", 2, "--warm-start", parent)
        self.assertEqual(len(rest["trials"]), 2)
        self.assertEqual(rest["trials"], whole["trials"][2:])
        folder = self.root / "june"
        for bounds in (dates, millis):
            self.study(*bounds, "--max-trials", 2, "--study-dir", folder)
        result = subprocess.run([NATIVE, "study", "export", folder], capture_output=True, check=True)
        self.assertTrue(result.stdout)
        self.assertEqual(result.stdout, rows.read_bytes())

    def test_formatted_window_continues_as_milliseconds(self) -> None:
        start, end = self.june_prices()
        dates = ("--window-start-ms", "2024-06-01", "--window-end-ms", "2024-07-01T00:00")
        millis = ("--window-start-ms", start, "--window-end-ms", end)
        whole = self.study(*millis)
        self.assertEqual(len(whole["trials"]), 4)
        parent = self.kept("formatted.json", *dates, "--max-trials", 2)
        saved = json.loads(parent.read_text())["applied_runtime"]["window"]
        self.assertEqual(saved, {"start_ms": start, "end_ms": end})
        rest = self.study(*millis, "--max-trials", 2, "--warm-start", parent)
        self.assertEqual(rest["trials"], whole["trials"][2:])
        folder = self.root / "formatted"
        self.study(*millis, "--max-trials", 2, "--study-dir", folder)
        self.study(*dates, "--max-trials", 2, "--study-dir", folder)
        rows = self.root / "reference.jsonl"
        self.study(*millis, "--trials-file", rows)
        result = subprocess.run([NATIVE, "study", "export", folder], capture_output=True, check=True)
        self.assertTrue(result.stdout)
        self.assertEqual(result.stdout, rows.read_bytes())

    def test_far_end_survives_continuation(self) -> None:
        end = (1 << 63) - 1
        bounds = ("--window-start-ms", START, "--window-end-ms", end)
        baseline = self.study("--window-start-ms", START, "--window-end-ms", LAST + HOUR)
        self.assertEqual(len(baseline["trials"]), 4)
        parent = self.kept("far.json", *bounds, "--max-trials", 2)
        self.assertEqual(json.loads(parent.read_text())["applied_runtime"]["window"]["end_ms"], end)
        resumed = self.study(*bounds, "--max-trials", 2, "--warm-start", parent)
        self.assertEqual(resumed["trials"], baseline["trials"][2:])
        self.refused("--window-start-ms", START, "--window-end-ms", LAST + HOUR,
                     "--max-trials", 2, "--warm-start", parent, exit_code=4,
                     code="hpo_warm_start_rejected", sentence=f"to {end} and this run has")

    def test_mixed_window_order_after_conversion(self) -> None:
        start, end = self.june_prices()
        for left, right in ((20240701, start), (end, 20240601),
                            ("2024-07-01T00:00", "2024-06-01")):
            with self.subTest(left=left, right=right):
                run = self.run_native("--window-start-ms", left, "--window-end-ms", right)
                self.assertNotEqual(run.returncode, 0)
                self.assertIn("before", run.stderr)
                for stamp in (left, right, end, start):
                    self.assertIn(str(stamp), run.stderr)

    def test_the_parts_of_a_pruner_are_parts_of_the_window(self) -> None:
        # All four trials are in the first batch, so none of them is pruned.
        pruned = self.study(*WINDOW, "--pruner", "median", "--pruner-rungs", "0.25,0.5",
                            "--batch-size", 4)
        # Ten earlier bars and then 5, 10 and all 20 of the window.
        parts = [self.study(*WINDOW, "--ohlcv", self.write_bars(count)) for count in (15, 20)]
        for number, trial in enumerate(pruned["trials"]):
            rungs = trial.pop("pruning")
            self.assertEqual(rungs["bars_processed_total"], 15 + 20 + 30)
            self.assertEqual(rungs["rung_scores"],
                             [part["trials"][number]["objective"] for part in parts])
        self.assertEqual(pruned["trials"], self.study(*WINDOW)["trials"])

    def test_the_months_begin_with_the_window(self) -> None:
        # The curve's first point stands at the window's start, here two years before any bar.
        names = ("returns.monthly.count", "returns.monthly.status")
        done = self.run_native(
            "--window-start-ms", FIRST - 730 * 24 * HOUR, "--window-end-ms", END,
            *(word for name in names for word in ("--record-metric", name)),
            "--chart-timezone", "America/New_York")
        if "identity is unbound" in done.stderr:
            self.assertNotEqual(os.environ.get("PFH_REQUIRE_RETURN_STATS_IDENTITY"), "1")
            self.skipTest("this build computes no return statistics")
        self.assertEqual(done.returncode, 0, done.stderr)
        for trial in json.loads(done.stdout)["trials"]:
            # New York sees that point in December 2021, five bars in December 2023 and the others
            # in January: two returns, too few for the other figures (1). A point in a month that
            # nobody has listed gives the status 6.
            self.assertEqual([trial["metrics"][name] for name in names], [2, 1])

    def test_refusals_name_the_numbers(self) -> None:
        usage, spec = "hpo_cli_usage", "hpo_study_spec_invalid"
        nothing = ("no bar of the chart lies in the window from {} to {}; the chart's first bar "
                   f"opens at {FIRST} and its last one at {LAST}")
        for options, code, sentence in (
            (WINDOW[:2], usage, f"--window-start-ms {START} needs --window-end-ms"),
            (WINDOW[2:], usage, f"--window-end-ms {END} needs --window-start-ms"),
            (("--window-start-ms", END, "--window-end-ms", END), usage,
             f"--window-start-ms {END} must lie before --window-end-ms {END}"),
            (("--window-start-ms", END, "--window-end-ms", START), usage,
             f"--window-start-ms {END} must lie before --window-end-ms {START}"),
            (("--window-start-ms", "June", "--window-end-ms", END), usage,
             "--window-start-ms requires an integer, got `June`"),
            (("--window-start-ms", "2024-02-30", "--window-end-ms", END), usage,
             "--window-start-ms requires an integer, got `2024-02-30`"),
            (("--trade-start-ms", "2024-01-12T25:00"), usage,
             "--trade-start-ms requires an integer, got `2024-01-12T25:00`"),
            ((*WINDOW, "--trade-start-ms", START), usage,
             f"--trade-start-ms {START} can't be combined with --window-start-ms {START}"),
            (("--window-start-ms", FIRST - 9 * HOUR, "--window-end-ms", FIRST), spec,
             nothing.format(FIRST - 9 * HOUR, FIRST)),
            (("--window-start-ms", LAST + 1, "--window-end-ms", LAST + HOUR), spec,
             nothing.format(LAST + 1, LAST + HOUR)),
        ):
            with self.subTest(options=options):
                self.refused(*options, code=code, sentence=sentence)
        self.refused(*WINDOW, strategy=OTHER, code="hpo_plugin_invalid",
                     sentence="this strategy library can't run a window of its chart")

    def test_a_study_goes_on_with_its_own_window_only(self) -> None:
        whole = self.study(*WINDOW)
        parent = self.kept("parent.json", *WINDOW, "--max-trials", 2)
        rest = self.study(*WINDOW, "--max-trials", 2, "--warm-start", parent)
        self.assertEqual(rest["trials"], whole["trials"][2:])
        plain = self.kept("plain.json", "--max-trials", 2)
        sobol = self.kept("sobol.json", *SOBOL, *WINDOW)
        self.study(*SOBOL, *WINDOW, "--warm-start", sobol)
        changed = self.run_native(*SOBOL, *LATER, "--chart-timezone", "Asia/Taipei",
                                  "--warm-start", sobol)
        self.assertEqual(changed.returncode, 4, changed.stderr)
        self.assertIn("window", changed.stderr)
        self.assertIn("chart_timezone", changed.stderr)
        self.assertIn("new study", changed.stderr)
        self.assertNotIn("trials file", changed.stderr)

        def words(options) -> str:
            return f"the window from {options[1]} to {options[3]}" if options else "no window"

        for file, sampler, theirs, ours in (
            (parent, (), WINDOW, LATER), (parent, (), WINDOW, ()), (plain, (), (), WINDOW),
            (sobol, SOBOL, WINDOW, LATER),
        ):
            with self.subTest(file=file.name, ours=ours):
                self.refused(
                    "--max-trials", 2, *sampler, *ours, "--warm-start", file, exit_code=4,
                    code="hpo_warm_start_rejected",
                    sentence=f"the older trials had {words(theirs)} and this run has {words(ours)}")

        # Rows alone don't say it, and a result without a window goes on as ever.
        rows = self.root / "rows.jsonl"
        self.study(*WINDOW, "--max-trials", 2, "--trials-file", rows)
        self.study(*LATER, "--max-trials", 2, "--warm-start", rows)
        self.study("--max-trials", 2, "--warm-start", plain)


if __name__ == "__main__":
    unittest.main()
