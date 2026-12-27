#!/usr/bin/env python3
"""The walk-forward command, over prices whose trades can be counted by hand."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest

sys.dont_write_bytecode = True
NATIVE, STRATEGY, RUNS = (Path(value).resolve() for value in sys.argv[1:4])
del sys.argv[1:4]

PLANNER = Path(os.environ.get("PFH_WINDOW_PLAN_LIB") or "unset")
if not PLANNER.is_file():
    print("walk-forward UNAVAILABLE: PFH_WINDOW_PLAN_LIB is unset or missing")
    sys.exit(1 if os.environ.get("PFH_REQUIRE_WINDOW_PLAN") == "1" else 0)

# Whether every run begins in a process of its own. With the checker for threads that depends on
# the checker, which may have threads of its own, so nothing is said there.
OWN_PROCESSES = os.environ.get("PFH_RUNS_HAVE_PROCESSES") == "1"

HOUR = 3_600_000
CHART_BAR = 4 * HOUR
DAY = 24 * HOUR
FIRST = 1_704_067_200_000  # 2024-01-01T00:00:00Z

# The closes of a day's six chart bars; every bar opens where the one before it closed, the first
# one at 48. With Length 2 the strategy buys at the close of a bar that ends above the one before
# it, and sells at the first close that does not.
DAYS = {
    "g": (64, 80, 112, 96, 64, 48),  # good: in at 64, out at 96
    "d": (64, 80, 112, 96, 64, 48),  # the same with a dip to 32 while the strategy is in
    "b": (64, 48, 48, 48, 48, 48),  # bad: in at 64, out at 48
    "f": (48, 48, 48, 48, 48, 48),  # flat: no trade
    "u": (64, 72, 80, 88, 92, 96),  # up: in at 64 and not out; prices are doubled from here on
}
# What such a day makes of the account. Every account in these tests is exact in binary.
FACTORS = {"g": 1.5, "d": 1.5, "b": 0.75, "f": 1.0, "u": 1.5}
CAPITAL = 1024.0

OPTIONS = (
    "--input-tf 60 --script-tf 240 --chart-timezone UTC --seed 17 --workers 2"
    " --objective metrics.all.net_profit --sampler grid --int-dim Length 1 2 1"
    " --strategy-override initial_capital 1024 --wf-train 10d --wf-test 5d"
).split()
PLANNER_OPTIONS = (
    "--window-plan",
    str(PLANNER.resolve()),
    "--window-plan-sha256",
    hashlib.sha256(PLANNER.read_bytes()).hexdigest(),
)
ONE_WINDOW = "g" * 15
FOUR_WINDOWS = "g" * 30
SECOND_TEST = f"test:{FIRST + 15 * DAY}"
SECOND_TRAINING = f"train:{FIRST + 15 * DAY - HOUR}"
OUT_OF_ROOM = (
    "pineforge-hpo-native: memory or disk space ran out in 1 window; trials that ended so are "
    "not ranked, and a test that ended so is not traded\n"
)


def after(capital, days):
    for day in days:
        capital *= FACTORS[day]
    return capital


def write_prices(file, days):
    rows = ["timestamp,open,high,low,close,volume"]
    price = 48
    level = 1
    for day in days:
        for bar, close in enumerate(DAYS[day]):
            step = (close * level - price) // 4
            for _ in range(4):
                time_ms = FIRST + (len(rows) - 1) * HOUR
                high = max(price, price + step)
                low = min(price, price + step)
                if (day, bar) == ("d", 1):
                    low = 32 * level
                rows.append(f"{time_ms},{price},{high},{low},{price + step},1")
                price += step
        if day == "u":
            level *= 2
    file.write_text("\n".join(rows) + "\n", encoding="utf-8")


def command_of(folder, days, *options, planner=PLANNER_OPTIONS):
    prices = folder.with_suffix(".csv")
    write_prices(prices, days)
    command = [str(NATIVE), "walk-forward", "--strategy", str(STRATEGY)]
    command += ["--ohlcv", str(prices), "--output-dir", str(folder)]
    return [*command, *OPTIONS, *planner, *options]


def run(folder, days, *options, planner=PLANNER_OPTIONS, **process):
    command = command_of(folder, days, *options, planner=planner)
    streams = {"stdout": subprocess.PIPE, "stderr": subprocess.PIPE}
    return subprocess.run(command, text=True, check=False, **{**streams, **process})


def read_rows(file):
    return [json.loads(row) for row in file.read_text(encoding="utf-8").splitlines()]


def window_folder(folder, mode, window):
    return folder / mode / f"window-{window:04}"


def span(first_day, end_day):
    """Whole days of the price file, as the result describes them."""
    start_ms = FIRST + first_day * DAY
    end_ms = FIRST + end_day * DAY
    return {
        "start_ms": start_ms,
        "end_ms": end_ms,
        "rows": 24 * (end_day - first_day),
        "first_row_ms": start_ms if start_ms < end_ms else None,
        "last_row_ms": end_ms - HOUR if start_ms < end_ms else None,
    }


def part(first_day, end_day, warmup_asked, warmup_given):
    """A window's training or test, as the result describes it."""
    return {
        **span(first_day, end_day),
        "chart_bars": 6 * (end_day - first_day),
        "warmup_bars_asked": warmup_asked,
        "warmup_bars": warmup_given,
    }


def contents(folder):
    """A folder's files, without the seconds that the windows took."""
    return {
        str(file.relative_to(folder)): re.sub(
            r'"seconds": [^,}]+', "", file.read_text(encoding="utf-8")
        )
        for file in folder.rglob("*")
        if file.is_file()
    }


def processes_in(folder):
    """The processes with this folder in their command, on Linux."""
    found = []
    for entry in Path("/proc").glob("[0-9]*"):
        try:
            words = (entry / "cmdline").read_bytes()
        except OSError:  # it has gone meanwhile
            continue
        if os.fsencode(folder) in words and entry.name != str(os.getpid()):
            found.append(words.decode(errors="replace"))
    return found


def children_of(process):
    """The processes that this one has split off, on Linux."""
    found = []
    for stat in Path("/proc").glob("[0-9]*/stat"):
        try:
            parent = stat.read_text(encoding="utf-8").rsplit(")", 1)[1].split()[1]
        except OSError:  # it has gone meanwhile
            continue
        if int(parent) == process:
            found.append(int(stat.parent.name))
    return found


def new_directory():
    RUNS.mkdir(parents=True, exist_ok=True)
    return Path(tempfile.mkdtemp(prefix="walk-", dir=RUNS))


class BothModesTests(unittest.TestCase):
    """One command with four windows in both modes."""

    @classmethod
    def setUpClass(cls):
        directory = new_directory()
        cls.addClassCleanup(shutil.rmtree, directory, ignore_errors=True)
        cls.folder = directory / "both"
        progress = directory / "progress.jsonl"
        days = "gggggggggg bbbbu bbbbb ggggg ggggg ff".replace(" ", "")
        with progress.open("wb") as sink:
            number = sink.fileno()
            options = ("--wf-mode", "both", "--progress-fd", str(number))
            completed = run(cls.folder, days, *options, pass_fds=[number])
        if completed.returncode != 0:
            raise AssertionError(completed.stderr)
        cls.printed = completed.stdout
        cls.document = json.loads(cls.printed)
        cls.modes = cls.document["modes"]
        cls.progress = read_rows(progress)

    def test_windows_follow_each_other(self):
        for mode in ("rolling", "anchored"):
            windows = self.modes[mode]["windows"]
            self.assertEqual([window["window"] for window in windows], [1, 2, 3, 4])
            for window in windows:
                test_day = 5 * window["window"] + 5
                first_day = test_day - 10 if mode == "rolling" else 0
                self.assertEqual(window["training"], part(first_day, test_day, 0, 0))
                self.assertEqual(
                    window["test"], part(test_day, test_day + 5, None, 6 * test_day)
                )

    def test_result_says_what_of_the_file_is_used(self):
        self.assertEqual(
            self.document["data"],
            {
                "rows": 32 * 24,
                "first_row_ms": FIRST,
                "last_row_ms": FIRST + 32 * DAY - HOUR,
                "input_timeframe": "60",
                "chart_timeframe": "240",
                "chart_timezone": "UTC",
                "used": span(0, 32),
                "complete_until_ms": FIRST + 32 * DAY,
                "unused_before": span(0, 0),
                "unused_after": span(30, 32),
            },
        )

    def test_folder_has_every_window_and_nothing_else(self):
        names = ["anchored", "rolling", "walk-forward.json"]
        self.assertEqual(sorted(os.listdir(self.folder)), names)
        document = self.folder / "walk-forward.json"
        self.assertEqual(document.read_text(encoding="utf-8"), self.printed)
        for mode, result in self.modes.items():
            windows = [f"window-{number:04}" for number in range(1, 5)]
            names = ["curve.jsonl", "trades.jsonl", *windows]
            self.assertEqual(sorted(os.listdir(self.folder / mode)), names)
            for window in result["windows"]:
                folder = window_folder(self.folder, mode, window["window"])
                names = ["study.json", "test.json", "trials.jsonl"]
                self.assertEqual(sorted(os.listdir(folder)), names)
                self.assertEqual(read_rows(folder / "test.json"), [window])
                trials = read_rows(folder / "trials.jsonl")
                self.assertEqual([trial["trial_id"] for trial in trials], [0, 1])
                study = json.loads((folder / "study.json").read_text(encoding="utf-8"))
                best = window["best_trial"]
                self.assertEqual(study["best_trial_id"], best["trial_id"])
                self.assertEqual(study["best_value"], best["objective"])

    def test_best_trial_of_each_training_is_the_one_tested(self):
        # The strategy loses on the days 10 to 19. They are all that the third rolling training
        # sees, so it takes the length that never trades.
        for mode, lengths in (("rolling", [2, 2, 1, 2]), ("anchored", [2, 2, 2, 2])):
            result = self.modes[mode]
            for window, length in zip(result["windows"], lengths, strict=True):
                self.assertEqual(window["best_trial"]["parameters"], {"Length": length})
                trades = window["metrics"]["report.total_trades"]
                self.assertEqual(trades, 5 if length == 2 else 0)
            self.assertEqual(
                result["stability"],
                {
                    "windows": [1, 2, 3, 4],
                    "windows_without_selection": [],
                    "dimensions": {
                        "Length": {
                            "kind": "integer",
                            "values": lengths,
                            "distinct": len(set(lengths)),
                            "minimum": min(lengths),
                            "maximum": max(lengths),
                        }
                    },
                },
            )

    def test_account_is_handed_from_window_to_window(self):
        for mode, third in (("rolling", "fffff"), ("anchored", "ggggg")):
            capital = CAPITAL
            tests = ("bbbbu", "bbbbb", third, "ggggg")
            for window, days in zip(self.modes[mode]["windows"], tests, strict=True):
                self.assertEqual(window["status"], "traded")
                self.assertEqual(window["capital_before"], capital)
                capital = after(capital, days)
                self.assertEqual(window["capital_after"], capital)
                self.assertEqual(window["open_trades"], days.count("u"))
            self.assertEqual(self.modes[mode]["summary"]["end_capital"], capital)

    def test_figures_of_the_joined_account(self):
        first = after(CAPITAL, "bbbbu")
        second = after(first, "bbbbb")
        end = after(second, "ggggg")
        gross_profit = end - second
        # The position that is open at the first window's end has made its profit too, but it is
        # no closed trade.
        gross_loss = CAPITAL - after(CAPITAL, "bbbb") + first - second
        summary = self.modes["rolling"]["summary"]
        expected = {
            "start_capital": CAPITAL,
            "end_capital": end,
            "net_profit": end - CAPITAL,
            "net_profit_pct": (end - CAPITAL) / CAPITAL * 100,
            "max_equity_drawdown": CAPITAL - second,
            "max_equity_drawdown_pct": (CAPITAL - second) / CAPITAL * 100,
            "num_trades": 14,
            "num_wins": 5,
            "num_losses": 9,
            "num_even": 0,
            "open_trades": 1,
            "gross_profit": gross_profit,
            "gross_loss": gross_loss,
            "profit_factor": gross_profit / gross_loss,
        }
        self.assertEqual({name: summary[name] for name in expected}, expected)

    def test_joined_curve(self):
        for mode, result in self.modes.items():
            curve = read_rows(self.folder / mode / "curve.jsonl")
            start = FIRST + 10 * DAY
            # It starts with the capital at the first test's start. The chart bars follow.
            times = [start, *range(start, start + 20 * DAY, CHART_BAR)]
            self.assertEqual([point["time_ms"] for point in curve], times)
            self.assertEqual(curve[0]["equity"], CAPITAL)
            for window in result["windows"]:
                points = [row for row in curve if row["window"] == window["window"]]
                self.assertEqual(len(points), window["curve_points"])
                self.assertEqual(points[-1]["equity"], window["capital_after"])

    def test_joined_trades(self):
        trades = read_rows(self.folder / "rolling" / "trades.jsonl")
        places = [(trade["window"], trade["n"]) for trade in trades]
        windows = (1, 2, 4)
        self.assertEqual(places, [(w, n) for w in windows for n in range(1, 6)])
        self.assertEqual(
            trades[4],
            {
                "window": 1,
                "n": 5,
                "side": "long",
                "entry_time": FIRST + 14 * DAY + CHART_BAR,
                "exit_time": FIRST + 15 * DAY - CHART_BAR,
                "entry_price": 64,
                "exit_price": 96,
                "qty": after(CAPITAL, "bbbb") / 64,
                "pnl": after(CAPITAL, "bbbb") / 2,
                "pnl_pct": 50,
                "max_runup": 0,
                "max_drawdown": 0,
                "commission": 0,
                "entry_bar_index": 14 * 6 + 1,
                "exit_bar_index": 15 * 6 - 1,
                "open_at_end": True,
                "entry_commission": 0,
                "entry_id": "up",
                "entry_comment": 'above the "average"',
                "exit_id": "",
                "exit_comment": "",
            },
        )

    def test_modes_are_compared_figure_by_figure(self):
        for block in ("summary", "profit"):
            rolling = self.modes["rolling"][block]
            anchored = self.modes["anchored"][block]
            expected = {}
            for name in rolling:
                pair = (rolling[name], anchored[name])
                expected[name] = {
                    "rolling": pair[0],
                    "anchored": pair[1],
                    "rolling_minus_anchored": None if None in pair else pair[0] - pair[1],
                }
            self.assertEqual(self.document["comparison"][block], expected)

    def test_progress_rows_name_their_window(self):
        rows = [
            (row.get("event", "trial"), row["window"], row["windows"], row["mode"])
            for row in self.progress
        ]
        expected = []
        for window in range(1, 5):
            for mode in ("rolling", "anchored"):
                # Both modes have the same first training, which runs once.
                trials = 0 if (window, mode) == (1, "anchored") else 2
                events = ["window_started", *["trial"] * trials, "window_finished"]
                expected += [(event, window, 4, mode) for event in events]
        self.assertEqual(rows, expected)
        first = window_folder(self.folder, "rolling", 1) / "study.json"
        again = window_folder(self.folder, "anchored", 1) / "study.json"
        self.assertEqual(again.read_bytes(), first.read_bytes())


class WalkForwardTests(unittest.TestCase):
    def setUp(self):
        self.directory = new_directory()
        self.addCleanup(shutil.rmtree, self.directory, ignore_errors=True)
        self.folder = self.directory / "results"
        self.mark = self.directory / "mark"

    def tearDown(self):
        """However a command ends, no process of its runs stays behind."""
        end = time.monotonic() + 10
        while (left := processes_in(self.directory)) and time.monotonic() < end:
            time.sleep(0.05)
        self.assertEqual(left, [])

    def walk(self, days, *options, code=0, folder=None):
        """Runs the command and gives the document that it prints and leaves in its folder."""
        folder = folder or self.folder
        completed = run(folder, days, *options)
        self.assertEqual(completed.returncode, code, completed.stderr)
        document = (folder / "walk-forward.json").read_text(encoding="utf-8")
        self.assertEqual(completed.stdout, document)
        return json.loads(document)

    def refused(self, completed, code, sentence):
        self.assertEqual(completed.returncode, 1)
        self.assertIn(sentence, completed.stderr)
        self.assertEqual(json.loads(completed.stdout)["failure"]["code"], code)

    def break_in(self, place, signal):
        """The options for a signal in a run, or in every run whose name begins so.

        A run gets it once. When it comes again it goes on.
        """
        return (
            *("--fixed-input", "BreakRun", place),
            *("--fixed-input", "BreakMark", str(self.mark)),
            *("--fixed-input", "BreakSignal", str(signal)),
        )

    def broken_in_every_window(self, place, signal, code):
        """Breaks the command in each of its windows, and then lets it come to its end.

        Gives the documents that the breaks have left.
        """
        self.mark.unlink(missing_ok=True)
        options = ("--wf-mode", "both", *self.break_in(place, signal))
        broken = self.directory / f"broken-{place[:-1]}-{signal}"
        documents = []
        for _ in range(4):
            completed = run(broken, FOUR_WINDOWS, *options)
            self.assertEqual(completed.returncode, code, completed.stderr)
            text = (broken / "walk-forward.json").read_text(encoding="utf-8")
            documents.append(json.loads(text))
        end = self.walk(FOUR_WINDOWS, *options, folder=broken)
        for document in documents:
            for mode, result in document["modes"].items():
                finished = result["windows"][: result["windows_finished"]]
                # The seconds are the same too: no finished window has run again.
                self.assertEqual(end["modes"][mode]["windows"][: len(finished)], finished)
        # Every run has its line in the mark now, so nothing breaks this one.
        whole = self.directory / f"whole-{place[:-1]}-{signal}"
        self.walk(FOUR_WINDOWS, *options, folder=whole)
        self.assertEqual(contents(broken), contents(whole))
        return documents

    def test_walk_bounds_use_the_same_utc_moments(self):
        start, end = FIRST + DAY, FIRST + 21 * DAY

        def bounds(left, right):
            return "--wf-start-ms", str(left), "--wf-end-ms", str(right)

        baseline = self.walk(FOUR_WINDOWS, *bounds(start, end))
        self.assertEqual(len(baseline["modes"]["rolling"]["windows"]), 2)
        self.assertGreater(baseline["modes"]["rolling"]["summary"]["num_trades"], 0)
        reference = contents(self.folder)
        for index, (left, right) in enumerate((
            (20240102, 20240122),
            ("2024-01-02", "2024-01-22"),
            ("2024-01-02T00:00", "2024-01-22T00:00:00"),
            ("2024-01-02T00:00Z", "2024-01-22T00:00:00Z"),
            (20240102000000, 20240122000000),
            (start // 1000, end // 1000),
            (start * 1000, end * 1000),
            (start * 1_000_000, end * 1_000_000),
        )):
            with self.subTest(left=left, right=right):
                folder = self.directory / f"walk-{index}"
                done = run(folder, FOUR_WINDOWS, *bounds(left, right))
                self.assertEqual(done.returncode, 0, done.stderr)
                request = json.loads(done.stdout)["request"]
                for name, raw, ms in (("start_ms", left, start), ("end_ms", right, end)):
                    self.assertEqual(request[name], ms)
                    lines = [s for s in done.stderr.splitlines() if f"Converted {name} " in s]
                    self.assertEqual(len(lines), 1, done.stderr)
                    self.assertIn(str(raw), lines[0])
                    self.assertIn(str(ms), lines[0])
                self.assertEqual(contents(folder), reference)
                resumed = self.walk(FOUR_WINDOWS, *bounds(start, end), folder=folder)
                self.assertEqual(resumed["modes"], json.loads(done.stdout)["modes"])
                self.assertEqual(contents(folder), reference)

    def test_invalid_utc_spelling_is_not_an_offset_or_a_date(self):
        for raw in ("2024-01-02T09:30+08:00", "2024-01-02T09:30-04:30",
                    "2024-01-02T09:30ZZ", "2024-01-02T09:30Z+08:00", "2024-01-02T09:30Z:00",
                    "2024-02-30T09:30Z", "2024-01-02T25:00Z", "2024-01-02Z", "20240102093000Z"):
            with self.subTest(raw=raw):
                done = run(self.folder, FOUR_WINDOWS, "--wf-start-ms", raw)
                self.refused(done, "hpo_cli_usage", "UTC")
                self.assertIn(raw, done.stderr)
                self.assertFalse(self.folder.exists())

    def test_one_window_has_the_figures_of_its_own_run(self):
        document = self.walk("g" * 10 + "dgggb")
        result = document["modes"]["rolling"]
        summary = result["summary"]
        metrics = result["windows"][0]["metrics"]
        for block, names in (
            ("all", "net_profit net_profit_pct gross_profit gross_loss profit_factor"),
            ("all", "num_trades num_wins num_losses num_even"),
            ("equity", "max_equity_drawdown max_equity_drawdown_pct"),
        ):
            for name in names.split():
                self.assertEqual(summary[name], metrics[f"metrics.{block}.{name}"], name)
        # The dip takes half of the first day's account, and no point of the curve shows it. Later
        # the account comes down from open profits, which are no peak, and the last day takes a
        # quarter of a larger account.
        self.assertEqual(summary["max_equity_drawdown_pct"], 50)
        self.assertEqual(summary["max_equity_drawdown"], after(CAPITAL, "dggg") / 4)

    def test_warmup_bars_only_warm_up(self):
        options = ("--wf-warmup-bars", "1", "--wf-train-warmup-bars", "6")
        document = self.walk("g" * 20, *options)
        first, second = document["modes"]["rolling"]["windows"]
        self.assertEqual(first["training"], part(0, 10, 6, 0))
        self.assertEqual(first["test"], part(10, 15, 1, 1))
        self.assertEqual(second["training"], part(5, 15, 6, 6))
        self.assertEqual(second["test"], part(15, 20, 1, 1))
        # With a bar before it a part trades its first day as every other one. The first training
        # has none before it, and buys on its first day one bar later, at 80.
        training = after(CAPITAL, "g" * 10) - CAPITAL
        self.assertEqual(second["best_trial"]["net_profit"], training)
        self.assertLess(first["best_trial"]["net_profit"], training)
        trades = read_rows(self.folder / "rolling" / "trades.jsonl")
        self.assertEqual({trade["entry_price"] for trade in trades}, {64})
        test = after(CAPITAL, "g" * 10) - after(CAPITAL, "g" * 5)
        training_pct = training / CAPITAL * 100
        test_pct = test / after(CAPITAL, "g" * 5) * 100
        self.assertEqual(
            second["profit"],
            {
                "training": training,
                "training_pct": training_pct,
                "training_days": 10,
                "test": test,
                "test_pct": test_pct,
                "test_days": 5,
                "training_per_day": training / 10,
                "test_per_day": test / 5,
                "training_pct_per_day": training_pct / 10,
                "test_pct_per_day": test_pct / 5,
                "test_to_training": (test_pct / 5) / (training_pct / 10),
                "test_to_training_money": (test / 5) / (training / 10),
            },
        )

    def test_a_test_is_warmed_up_by_every_bar_before_it(self):
        # Before the first test come 5040 chart bars: engines up to 1.16.0 gave 5000 at most.
        days = "f" * 840 + "g" * 10
        for name, options, asked, given in (
            ("unasked", (), None, (5040, 5070)),
            ("asked", ("--wf-warmup-bars", "5041"), 5041, (5040, 5041)),
        ):
            with self.subTest(warmup=name):
                folder = self.directory / name
                document = self.walk(days, "--wf-train", "840d", *options, folder=folder)
                self.assertEqual(document["request"]["warmup_bars"], asked)
                first, second = document["modes"]["rolling"]["windows"]
                self.assertEqual(first["test"], part(840, 845, asked, given[0]))
                self.assertEqual(second["test"], part(845, 850, asked, given[1]))

    def test_share_of_the_training_does_not_grow_with_the_account(self):
        # Every day is the same and every trade has all of the account in it. So all trainings make
        # the same, and all tests make the same of the account that they begin with.
        result = self.walk(FOUR_WINDOWS)["modes"]["rolling"]
        profits = [window["profit"] for window in result["windows"]]
        share = profits[0]["test_to_training"]
        self.assertTrue(0.2 < share < 0.4, share)
        self.assertEqual([profit["test_to_training"] for profit in profits], [share] * 4)
        self.assertAlmostEqual(result["profit"]["test_to_training"], share, places=12)
        # In money the first test's share is the same, and the later ones' grow with the account.
        self.assertAlmostEqual(profits[0]["test_to_training_money"], share, places=12)
        self.assertGreater(profits[3]["test_to_training_money"], 100 * share)

    def test_window_without_a_feasible_trial_keeps_the_account(self):
        days = "gggggggggg fffff fffff ggggg ggggg".replace(" ", "")
        document = self.walk(days, "--constraint", "metrics.all.num_trades >= 1")
        result = document["modes"]["rolling"]
        self.assertEqual(
            [window["status"] for window in result["windows"]],
            ["traded", "traded", "no_feasible_trial", "traded"],
        )
        self.assertEqual(
            result["windows_by_status"], {"no_feasible_trial": 1, "traded": 3}
        )
        self.assertEqual(result["stability"]["windows_without_selection"], [3])
        third = result["windows"][2]
        self.assertIsNone(third["best_trial"])
        self.assertEqual((third["capital_before"], third["capital_after"]), (1024, 1024))
        curve = read_rows(self.folder / "rolling" / "curve.jsonl")
        points = [row["equity"] for row in curve if row["window"] == 3]
        self.assertEqual(points, [CAPITAL] * 30)
        self.assertEqual(result["summary"]["end_capital"], after(CAPITAL, "ggggg"))

    def test_no_feasible_trial_in_any_window_is_exit_code_2(self):
        constraint = ("--constraint", "metrics.all.num_trades >= 1")
        document = self.walk("f" * 20, *constraint, code=2)
        self.assertEqual(document["status"], "complete")
        result = document["modes"]["rolling"]
        self.assertEqual(result["windows_by_status"], {"no_feasible_trial": 2})
        self.assertEqual(result["summary"]["start_capital"], CAPITAL)
        self.assertEqual(result["summary"]["end_capital"], CAPITAL)

    def test_nothing_is_traded_after_a_total_loss(self):
        # With four times the account in it, a position that loses a quarter loses everything.
        days = "gggggggggg bffff fffff fffff fffff".replace(" ", "")
        document = self.walk(days, "--fixed-input", "Share", "4")
        result = document["modes"]["rolling"]
        windows = result["windows"]
        statuses = ["traded", "no_capital", "no_capital", "no_capital"]
        self.assertEqual([window["status"] for window in windows], statuses)
        self.assertEqual([window["capital_after"] for window in windows], [0, 0, 0, 0])
        self.assertEqual(result["summary"]["net_profit_pct"], -100)
        for window in (2, 3, 4):
            folder = window_folder(self.folder, "rolling", window)
            self.assertEqual(os.listdir(folder), ["test.json"])

    def test_refusals_leave_no_folder(self):
        usage = "hpo_cli_usage"
        chart = ("--input-tf", "240", "--script-tf", "60")
        no_trade_start = "every window has its own start of trading"
        no_window = "it cuts windows of its own"
        no_parent = "every window searches from the beginning"
        no_output = "its results go into --output-dir"
        no_trials_file = "the trials of every window go into --output-dir"
        no_study_dir = "every window has a study of its own"
        no_such_chart = "no `60` chart can be built from a price file of `240` bars"
        for options, code, sentence in (
            (("--trade-start-ms", "0"), usage, no_trade_start),
            (("--window-start-ms", "0", "--window-end-ms", "1"), usage, no_window),
            (("--warm-start", "parent.json"), usage, no_parent),
            (("--output", "study.json"), usage, no_output),
            (("--trials-file", "trials.jsonl"), usage, no_trials_file),
            (("--study-dir", str(self.directory / "study")), usage, no_study_dir),
            (("--wf-warmup-bars", "1000000000"), usage, "takes 0 to 999999999 bars"),
            (chart, "hpo_walkforward_plan_refused", no_such_chart),
        ):
            with self.subTest(options=options):
                self.refused(run(self.folder, ONE_WINDOW, *options), code, sentence)
                self.assertFalse(self.folder.exists())
        self.refused(
            run(self.folder, ONE_WINDOW, planner=()),
            "hpo_walkforward_unavailable",
            "walk-forward needs the planner library of the strategy's artifact",
        )
        self.assertFalse(self.folder.exists())

    def test_folder_with_other_files_is_left_alone(self):
        self.folder.mkdir()
        (self.folder / "notes.txt").write_text("mine", encoding="utf-8")
        self.refused(
            run(self.folder, ONE_WINDOW),
            "hpo_cli_usage",
            "holds `notes.txt` and no walk-forward; give a new or an empty folder",
        )
        self.assertEqual(os.listdir(self.folder), ["notes.txt"])

    def test_hidden_files_of_others_stay(self):
        others = self.folder / ".planner-backup"
        others.mkdir(parents=True)
        (others / "notes.txt").write_text("mine", encoding="utf-8")
        self.walk(ONE_WINDOW)
        self.assertEqual((others / "notes.txt").read_text(encoding="utf-8"), "mine")
        self.assertEqual(
            sorted(os.listdir(self.folder)), [".planner-backup", "rolling", "walk-forward.json"]
        )

    def test_folder_takes_the_same_request_only(self):
        first = self.walk(ONE_WINDOW)
        for days, options, difference in (
            (ONE_WINDOW, ("--wf-step", "6d"), 'request.step is "5d" there and "6d" here'),
            (ONE_WINDOW, ("--seed", "18"), "identity.seed is 17 there and 18 here"),
            ("f" * 15, (), "identity.price_values_sha256 is "),
        ):
            with self.subTest(difference=difference):
                self.refused(
                    run(self.folder, days, *options),
                    "hpo_cli_usage",
                    "holds another walk-forward: " + difference,
                )
        # Another number of workers gives the same result where the batches stay as they were.
        self.assertEqual(self.walk(ONE_WINDOW, "--workers", "1", "--batch-size", "2"), first)

    def test_reordered_grid_cannot_reuse_a_different_winner(self):
        share = ("--int-dim", "Share", "1", "2", "1")
        budget = ("--max-trials", "2")
        first = self.walk(ONE_WINDOW, *share, *budget)

        def reversed_grid(folder):
            command = command_of(folder, ONE_WINDOW, *budget)
            index = command.index("--int-dim")
            command[index:index] = share
            return subprocess.run(command, text=True, capture_output=True, check=False)

        fresh = reversed_grid(self.directory / "fresh")
        self.assertEqual(fresh.returncode, 0, fresh.stderr)
        before = first["modes"]["rolling"]["windows"][0]
        after = json.loads(fresh.stdout)["modes"]["rolling"]["windows"][0]
        self.assertNotEqual(before["best_trial"]["parameters"], after["best_trial"]["parameters"])
        self.assertNotEqual(before["objective"], after["objective"])
        resumed = reversed_grid(self.folder)
        self.refused(resumed, "hpo_cli_usage", "holds another walk-forward")
        self.assertIn('["Length","Share"]', resumed.stderr)
        self.assertIn('["Share","Length"]', resumed.stderr)
        self.assertEqual(self.walk(ONE_WINDOW, *share, *budget), first)

    def test_second_command_in_the_same_folder_is_refused(self):
        hang = self.break_in("train:", 0)
        first = subprocess.Popen(
            command_of(self.folder, ONE_WINDOW, *hang),
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.addCleanup(first.wait)
        self.addCleanup(first.kill)
        while not self.mark.exists():
            self.assertIsNone(first.poll(), "the first command has ended")
            time.sleep(0.01)
        self.refused(
            run(self.folder, ONE_WINDOW, *hang),
            "hpo_cli_usage",
            "is in use by another walk-forward",
        )
        # What a killed command has split off for its runs can outlive it, here for longer than it
        # would by itself. The folder is free all the same.
        helpers = children_of(first.pid)
        if OWN_PROCESSES:
            self.assertEqual(len(helpers), 1)
        for helper in helpers:
            os.kill(helper, signal.SIGSTOP)
        first.kill()
        first.wait()
        try:
            self.assertEqual(self.walk(ONE_WINDOW, *hang)["status"], "complete")
        finally:
            for helper in helpers:
                os.kill(helper, signal.SIGCONT)

    def test_rows_of_an_unfinished_window_are_cut_off(self):
        whole = self.directory / "whole"
        for folder in (self.folder, whole):
            self.walk(FOUR_WINDOWS, folder=folder)
        # A break between a window's rows and its test.json leaves the rows. Here there are more of
        # them than the window has when it runs again.
        shutil.rmtree(window_folder(self.folder, "rolling", 4))
        for name in ("curve.jsonl", "trades.jsonl"):
            with (self.folder / "rolling" / name).open("a", encoding="utf-8") as rows:
                rows.write('{"window": 4}\n' * 100)
        self.walk(FOUR_WINDOWS)
        self.assertEqual(contents(self.folder), contents(whole))

    def test_unfinished_window_with_another_file_is_left_alone(self):
        whole = self.directory / "whole"
        for folder in (self.folder, whole):
            self.walk(FOUR_WINDOWS, folder=folder)
        window = window_folder(self.folder, "rolling", 4)
        (window / "test.json").unlink()
        notes = window / "notes.txt"
        notes.write_text("mine", encoding="utf-8")
        names = sorted(os.listdir(window))
        self.refused(
            run(self.folder, FOUR_WINDOWS),
            "hpo_cli_usage",
            f"{window} holds `notes.txt`, which is no file of a walk-forward; move it away",
        )
        self.assertEqual(sorted(os.listdir(window)), names)
        notes.unlink()
        self.walk(FOUR_WINDOWS)
        self.assertEqual(contents(self.folder), contents(whole))

    def test_document_is_not_written_behind_every_window(self):
        options = self.break_in(f"test:{FIRST + 25 * DAY}", 9)
        begin = time.monotonic()
        completed = run(self.folder, FOUR_WINDOWS, *options)
        took = time.monotonic() - begin
        self.assertEqual(completed.returncode, -9, completed.stderr)
        self.assertTrue((window_folder(self.folder, "rolling", 3) / "test.json").exists())
        document = json.loads((self.folder / "walk-forward.json").read_text(encoding="utf-8"))
        self.assertEqual(document["status"], "running")
        # In less than five seconds nobody has written the one from the start anew.
        if took < 5:
            self.assertEqual(document["modes"]["rolling"]["windows_finished"], 0)
        self.assertEqual(self.walk(FOUR_WINDOWS, *options)["status"], "complete")

    def test_document_of_any_length_can_be_gone_on_with(self):
        options = self.break_in(SECOND_TEST, 9)
        completed = run(self.folder, FOUR_WINDOWS, *options)
        self.assertEqual(completed.returncode, -9, completed.stderr)
        # The entries of many windows can make it as long as that.
        with (self.folder / "walk-forward.json").open("r+b") as document:
            document.seek(-2, os.SEEK_END)
            end = document.read()
            self.assertEqual(end, b"}\n")
            document.seek(-2, os.SEEK_END)
            for _ in range(257):
                document.write(b" " * (1 << 20))
            document.write(end)
        self.assertEqual(self.walk(FOUR_WINDOWS, *options)["status"], "complete")

    def test_document_that_nobody_takes_stays_complete(self):
        # A descriptor that is open for reading takes no byte.
        with open(os.devnull, "rb") as nobody:
            completed = run(self.folder, ONE_WINDOW, stdout=nobody)
        self.assertEqual(completed.returncode, 1)
        self.assertIn("failed writing result JSON to stdout", completed.stderr)
        self.assertNotIn("broke off", completed.stderr)
        document = json.loads((self.folder / "walk-forward.json").read_text(encoding="utf-8"))
        self.assertEqual((document["status"], document["failure"]), ("complete", None))

    def test_rolling_schedule_finds_the_same_as_batches(self):
        batches = self.walk(FOUR_WINDOWS, folder=self.directory / "batches")["modes"]["rolling"]
        rolling = self.walk(FOUR_WINDOWS, "--schedule", "rolling")["modes"]["rolling"]
        self.assertEqual(rolling["summary"], batches["summary"])
        self.assertEqual(rolling["stability"], batches["stability"])

    def test_every_window_reads_the_whole_list_of_candidates(self):
        listed = self.directory / "list.jsonl"
        listed.write_text('{"Length": 2}\n{"Length": 1}\n', encoding="utf-8")
        grid, folder = self.directory / "grid", self.directory / "listed"
        self.walk(FOUR_WINDOWS, folder=grid)
        options = ("--sampler", "candidates", "--candidates", str(listed))
        result = self.walk(FOUR_WINDOWS, *options, folder=folder)["modes"]["rolling"]
        self.assertEqual([window["trials_completed"] for window in result["windows"]], [2] * 4)
        for name in ("curve.jsonl", "trades.jsonl"):
            rows = (folder / "rolling" / name).read_bytes()
            self.assertEqual(rows, (grid / "rolling" / name).read_bytes(), name)

    # A window's trainings end with the same row in both modes, and it has one test. So the rolling
    # window is the one that is broken, and the anchored one goes on.
    def test_killed_command_goes_on_to_the_same_result(self):
        for place in ("train:", "test:"):
            with self.subTest(place=place):
                documents = self.broken_in_every_window(place, 9, -9)
                for finished, document in enumerate(documents):
                    self.assertEqual(document["status"], "running")
                    # The document of a command's start doesn't have the window that it finished.
                    told = {max(finished - 1, 0), finished}
                    for mode in ("rolling", "anchored"):
                        self.assertIn(document["modes"][mode]["windows_finished"], told)

    def test_stop_signal_ends_it_behind_the_running_test(self):
        documents = self.broken_in_every_window("test:", 15, 0)
        for window, document in enumerate(documents, start=1):
            self.assertEqual(document["status"], "incomplete")
            self.assertEqual(document["stop_reason"], "cancelled")
            place = {"window": window, "windows": 4, "mode": "anchored", "trial_id": None}
            self.assertEqual(document["stopped_at"], place)

    def test_signal_that_was_ignored_at_the_start_stays_ignored(self):
        for number in (signal.SIGINT, signal.SIGTERM):
            with self.subTest(signal=number.name):
                self.addCleanup(signal.signal, number, signal.signal(number, signal.SIG_IGN))
                self.mark.unlink(missing_ok=True)
                in_every_run = self.break_in("t", int(number))
                folder = self.directory / number.name
                document = self.walk(ONE_WINDOW, *in_every_run, folder=folder)
                self.assertEqual(document["status"], "complete")

    def test_time_for_all_windows_together(self):
        document = self.walk(FOUR_WINDOWS, "--max-wall-seconds", "0.000001", code=3)
        self.assertEqual(document["status"], "incomplete")
        self.assertEqual(document["stop_reason"], "deadline")
        place = {"window": 1, "windows": 4, "mode": "rolling", "trial_id": None}
        self.assertEqual(document["stopped_at"], place)
        self.assertEqual(self.walk(FOUR_WINDOWS)["status"], "complete")

    def test_run_that_never_ends(self):
        for place in (SECOND_TRAINING, SECOND_TEST):
            with self.subTest(place=place):
                self.mark.unlink(missing_ok=True)
                folder = self.directory / f"endless-{place[:4]}"
                options = (*self.break_in(place, 0), "--trial-timeout-seconds", "3")
                document = self.walk(FOUR_WINDOWS, *options, code=3, folder=folder)
                self.assertEqual(document["stop_reason"], "trial_timeout")
                self.assertEqual(document["stopped_at"]["window"], 2)
                self.assertEqual(sorted(os.listdir(folder)), ["rolling", "walk-forward.json"])
                again = self.walk(FOUR_WINDOWS, *options, folder=folder)
                self.assertEqual(again["status"], "complete")

    def test_failed_trial_with_fail_fast(self):
        fail = ("--fixed-input", "FailRun", SECOND_TRAINING)
        length = ("--fixed-input", "FailLength", "2")
        document = self.walk(FOUR_WINDOWS, *fail, *length, "--fail-fast", code=3)
        self.assertEqual(document["status"], "incomplete")
        self.assertEqual(document["stop_reason"], "trial_failed")
        place = {"window": 2, "windows": 4, "mode": "rolling", "trial_id": 1}
        self.assertEqual(document["stopped_at"], place)

    def test_failed_test_run(self):
        fail = ("--fixed-input", "FailRun", SECOND_TEST)
        reason = "the test strategy fails in " + SECOND_TEST
        result = self.walk(FOUR_WINDOWS, *fail)["modes"]["rolling"]
        windows = result["windows"]
        statuses = ["traded", "failed", "traded", "traded"]
        self.assertEqual([window["status"] for window in windows], statuses)
        self.assertIn(reason, windows[1]["failure"]["error"])
        self.assertEqual(windows[1]["capital_after"], windows[0]["capital_after"])
        self.assertEqual(result["summary"]["end_capital"], after(CAPITAL, "g" * 15))

        fast = self.directory / "fast"
        document = self.walk(FOUR_WINDOWS, *fail, "--fail-fast", code=3, folder=fast)
        self.assertEqual(document["stop_reason"], "trial_failed")
        self.assertIn(reason, document["failure"]["error"])
        place = {"window": 2, "windows": 4, "mode": "rolling", "trial_id": 1}
        self.assertEqual(document["stopped_at"], place)

    @unittest.skipUnless(OWN_PROCESSES, "here every run is on a thread of the command")
    def test_run_over_a_test_has_a_process_of_its_own(self):
        mark = self.directory / "places"
        # The last training has no feasible trial, so its test is a run that only counts bars. This
        # one is called like a training, but no training ends with the same row.
        days = "g" * 10 + "f" * 10 + "g" * 5
        options = ("--constraint", "metrics.all.num_trades >= 1")
        result = self.walk(days, *options, "--fixed-input", "PlaceMark", str(mark))
        statuses = [window["status"] for window in result["modes"]["rolling"]["windows"]]
        places = mark.read_text(encoding="utf-8").splitlines()
        for window, status in enumerate(statuses):
            start_ms = FIRST + (10 + 5 * window) * DAY
            name = f"test:{start_ms}"
            if status != "traded":
                name = f"train:{start_ms + 5 * DAY - HOUR}"
            self.assertIn(name, places, f"window {window + 1}, {status}")
        self.assertEqual(statuses, ["traded", "traded", "no_feasible_trial"])

    @unittest.skipUnless(OWN_PROCESSES, "here it would end the command")
    def test_test_run_that_ends_its_process(self):
        result = self.walk(FOUR_WINDOWS, "--fixed-input", "EndRun", SECOND_TEST)
        windows = result["modes"]["rolling"]["windows"]
        statuses = ["traded", "failed", "traded", "traded"]
        self.assertEqual([window["status"] for window in windows], statuses)
        failure = windows[1]["failure"]
        self.assertEqual(failure["origin"], "engine")
        self.assertEqual(failure["code"], "engine_unclassified_error")
        self.assertIn("ended the process of its run, signal 6", failure["error"])
        self.assertEqual(windows[1]["capital_after"], windows[0]["capital_after"])

    @unittest.skipUnless(OWN_PROCESSES, "here it would end the command")
    def test_test_run_whose_process_the_system_kills(self):
        kill = ("--fixed-input", "EndRun", SECOND_TEST, "--fixed-input", "EndSignal", "9")
        once = self.walk(FOUR_WINDOWS, *kill, "--fixed-input", "BreakMark", str(self.mark))
        windows = once["modes"]["rolling"]["windows"]
        self.assertEqual([window["status"] for window in windows], ["traded"] * 4)

        always = self.walk(FOUR_WINDOWS, *kill, code=3, folder=self.directory / "always")
        window = always["modes"]["rolling"]["windows"][1]
        self.assertEqual(window["status"], "out_of_room")
        self.assertEqual(window["failure"]["code"], "out_of_memory")

    def test_trials_that_run_out_of_memory_are_named(self):
        # One of the two trials of the second training never has room.
        options = (
            *("--fixed-input", "FailRun", SECOND_TRAINING),
            *("--fixed-input", "FailLength", "2"),
            *("--fixed-input", "FailCode", "out_of_memory"),
        )
        completed = run(self.folder, FOUR_WINDOWS, *options)
        self.assertEqual(completed.returncode, 3, completed.stderr)
        self.assertEqual(completed.stderr, OUT_OF_ROOM)
        document = json.loads(completed.stdout)
        self.assertEqual(document["status"], "complete")
        result = document["modes"]["rolling"]
        windows = result["windows"]
        self.assertEqual([window["trials_out_of_room"] for window in windows], [0, 1, 0, 0])
        self.assertEqual(result["trials_out_of_room"], 1)
        self.assertEqual(windows[1]["best_trial"]["parameters"], {"Length": 1})
        study = window_folder(self.folder, "rolling", 2) / "study.json"
        named = json.loads(study.read_text(encoding="utf-8"))["out_of_room_trial_ids"]
        self.assertEqual(named, [1])
        # The same command finds every window finished, and says it once more.
        again = run(self.folder, FOUR_WINDOWS, *options)
        self.assertEqual((again.returncode, again.stderr), (3, OUT_OF_ROOM))
        self.assertEqual(again.stdout, completed.stdout)

    def test_what_the_engine_warns_of(self):
        warned = '[{"args":{"hint":"Do this.","sec_id":0},"code":"request_bars_not_loaded"}]'
        entry = {"code": "request_bars_not_loaded", "args": [{"hint": "Do this.", "sec_id": 0}]}
        at_once = (
            "pineforge-hpo-native: warning: request_bars_not_loaded: Do this. (sec_id: 0)\n"
        )
        # Of the test runs one has it, or all have it, or the searches alone.
        for number, (runs, tested, searched, words) in enumerate((
            (SECOND_TEST, [2], [], "1 of 4 tests"),
            ("test:", [1, 2, 3, 4], [], "4 of 4 tests"),
            ("train:", [], [1, 2, 3, 4], None),
        )):
            with self.subTest(runs=runs):
                folder = self.directory / f"warned-{number}"
                options = ("--fixed-input", "Warn", warned, "--fixed-input", "WarnRun", runs)
                completed = run(folder, FOUR_WINDOWS, *options)
                self.assertEqual(completed.returncode, 0, completed.stderr)
                tally = words and f"pineforge-hpo-native: Do this. This holds for {words}.\n"
                self.assertEqual(completed.stderr, at_once + (tally or ""))
                windows = json.loads(completed.stdout)["modes"]["rolling"]["windows"]
                for window in windows:
                    index = window["window"]
                    self.assertEqual(
                        window.get("engine_warnings"), [entry] if index in tested else None
                    )
                    study = window_folder(folder, "rolling", index) / "study.json"
                    search = json.loads(study.read_text(encoding="utf-8"))
                    self.assertEqual(
                        search.get("engine_warnings"),
                        [{**entry, "trials": 2, "best_trial": True, "first_trial_id": 0}]
                        if index in searched
                        else None,
                    )
                # The same command finds every window finished. No run brings a warning, and the
                # tests are counted all the same.
                again = run(folder, FOUR_WINDOWS, *options)
                self.assertEqual((again.stdout, again.stderr), (completed.stdout, tally or ""))

    def test_one_test_warning_uses_the_singular(self):
        warned = '[{"args":{"hint":"Check the hours."},"code":"bars_outside_named_hours"}]'
        completed = run(self.folder, ONE_WINDOW, "--fixed-input", "Warn", warned,
                        "--fixed-input", "WarnRun", "test:")
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(len(json.loads(completed.stdout)["modes"]["rolling"]["windows"]), 1)
        self.assertEqual(completed.stderr.splitlines()[-1],
                         "pineforge-hpo-native: Check the hours. This holds for the test.")

    def test_a_warning_against_all_figures_is_read_first(self):
        # Every figure of a run with such hours can be wrong, and each test has the warning.
        warned = '[{"args":{"hint":"Each half counts as a day."},"code":"session_cut_at_midnight"}]'
        options = ("--fixed-input", "Warn", warned, "--fixed-input", "WarnRun", "test:")
        completed = run(self.folder, FOUR_WINDOWS, *options)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        document = json.loads(completed.stdout)
        self.assertEqual(list(document)[:2], ["schema", "read_first"])
        self.assertEqual(document["read_first"], ["Each half counts as a day."])
        self.assertEqual(completed.stderr.splitlines()[-1],
                         "pineforge-hpo-native: Each half counts as a day. This holds for 4 of 4 tests.")
        # The same command finds every window finished.
        self.assertEqual(run(self.folder, FOUR_WINDOWS, *options).stdout, completed.stdout)

    def test_window_without_points_says_why(self):
        # The last training has no feasible trial, and the run that only counts the bars of its test
        # fails. This one is called like a training, but no training ends with the same row.
        days = "g" * 10 + "f" * 10 + "g" * 5
        counting = f"train:{FIRST + 25 * DAY - HOUR}"
        fail = ("--fixed-input", "FailRun", counting, "--fixed-input", "FailCode")
        cases = [
            ((*fail, "strategy_runtime_error"), "no_feasible_trial", "strategy_runtime_error", 0),
            ((*fail, "out_of_memory"), "out_of_room", "out_of_memory", 3),
        ]
        if OWN_PROCESSES:
            killed = ("--fixed-input", "EndRun", counting, "--fixed-input", "EndSignal", "9")
            cases.append((killed, "out_of_room", "out_of_memory", 3))
        for number, (options, status, code, exit_code) in enumerate(cases):
            with self.subTest(options=options):
                folder = self.directory / f"case-{number}"
                constraint = ("--constraint", "metrics.all.num_trades >= 1")
                completed = run(folder, days, *constraint, *options)
                self.assertEqual(completed.returncode, exit_code, completed.stderr)
                self.assertEqual(completed.stderr, OUT_OF_ROOM if exit_code else "")
                windows = json.loads(completed.stdout)["modes"]["rolling"]["windows"]
                self.assertEqual([window["curve_points"] for window in windows], [31, 30, 0])
                last = windows[2]
                self.assertEqual((last["status"], last["failure"]["code"]), (status, code))
                self.assertEqual(last["capital_after"], windows[1]["capital_after"])

    def test_window_without_room_runs_again_when_its_folder_is_gone(self):
        cause = self.directory / "too-little-memory"
        options = (
            *("--wf-mode", "both", "--fixed-input", "FailCode", "out_of_memory"),
            *("--fixed-input", "FailRun", SECOND_TEST, "--fixed-input", "FailWhile", str(cause)),
        )
        whole = self.directory / "whole"
        self.walk(FOUR_WINDOWS, *options, folder=whole)
        cause.touch()
        self.walk(FOUR_WINDOWS, *options, code=3)
        cause.unlink()
        # With more memory the finished windows stay as they are.
        self.walk(FOUR_WINDOWS, *options, code=3)
        for mode in ("rolling", "anchored"):
            shutil.rmtree(window_folder(self.folder, mode, 2))
        self.walk(FOUR_WINDOWS, *options)
        self.assertEqual(contents(self.folder), contents(whole))

    def test_test_run_that_runs_out_of_memory(self):
        fail = ("--fixed-input", "FailRun", SECOND_TEST)
        options = (*fail, "--fixed-input", "FailCode", "out_of_memory")
        result = self.walk(FOUR_WINDOWS, *options, code=3)["modes"]["rolling"]
        windows = result["windows"]
        statuses = ["traded", "out_of_room", "traded", "traded"]
        self.assertEqual([window["status"] for window in windows], statuses)
        self.assertEqual(result["windows_by_status"], {"out_of_room": 1, "traded": 3})
        self.assertEqual(windows[1]["failure"]["code"], "out_of_memory")
        self.assertEqual(windows[1]["capital_after"], windows[0]["capital_after"])
        self.assertEqual(result["summary"]["end_capital"], after(CAPITAL, "g" * 15))

        fast = self.directory / "fast"
        document = self.walk(FOUR_WINDOWS, *options, "--fail-fast", code=3, folder=fast)
        self.assertEqual(document["stop_reason"], "trial_failed")
        self.assertEqual(document["failure"]["code"], "out_of_memory")

    def test_memory_limit_of_every_run(self):
        # The third window has no feasible trial. The run over its test, which only counts its
        # bars, is called like the training that ends with the same row.
        days = "gggggggggg fffff fffff ggggg ggggg".replace(" ", "")
        mark = self.directory / "memory"
        options = ("--constraint", "metrics.all.num_trades >= 1")
        options = (*options, "--fixed-input", "MemoryMark", str(mark))
        given = {**os.environ, "PINEFORGE_MEMORY_LIMIT_BYTES": "50000000"}
        completed = run(self.folder, days, *options, env=given)
        self.assertEqual((completed.returncode, completed.stderr), (0, ""))
        limits = {}
        for line in mark.read_text(encoding="utf-8").splitlines():
            name, limit = line.split(" ")
            limits.setdefault(name, set()).add(int(limit))
        # A trial has the limit beside another one. What runs alone has that of both workers.
        beside, alone = {50_000_000}, {100_000_000}
        expected = {f"train:{FIRST + day * DAY - HOUR}": beside for day in (10, 15, 20)}
        expected[f"train:{FIRST + 25 * DAY - HOUR}"] = beside | alone
        expected.update({f"test:{FIRST + day * DAY}": alone for day in (10, 15, 25)})
        self.assertEqual(limits, expected)

        # A limit that is too small is spoken of once, not in every window.
        small = {**os.environ, "PINEFORGE_MEMORY_LIMIT_BYTES": "1000"}
        completed = run(self.directory / "small", FOUR_WINDOWS, env=small)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertEqual(completed.stderr.count("PINEFORGE_MEMORY_LIMIT_BYTES"), 1)
        self.assertIn("the smallest limit of a run is 437664 bytes", completed.stderr)

    def test_reader_of_the_progress_rows_that_is_gone(self):
        read_end, write_end = os.pipe()
        os.close(read_end)
        options = ("--progress-fd", str(write_end))
        completed = run(self.folder, ONE_WINDOW, *options, pass_fds=[write_end])
        os.close(write_end)
        code = "hpo_output_io_failed"
        self.refused(completed, code, "window 1 of 1 (rolling) broke off")
        document = (self.folder / "walk-forward.json").read_text(encoding="utf-8")
        self.assertEqual(json.loads(document)["status"], "incomplete")
        self.assertEqual(json.loads(document)["failure"]["code"], code)
        self.assertEqual(self.walk(ONE_WINDOW)["status"], "complete")


if __name__ == "__main__":
    unittest.main()
