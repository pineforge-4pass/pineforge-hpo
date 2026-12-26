#!/usr/bin/env python3
"""The walk-forward command against the same work done by hand.

The rows of every window are cut out of the price file here. A plain study runs over the training,
its best parameters run over the test, and the totals are counted again from the joined rows.
"""

from __future__ import annotations

import functools
import hashlib
import json
import math
import operator
import os
from pathlib import Path
import random
import re
import shutil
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

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "python"))
from pineforge_hpo.walkforward import walkforward  # noqa: E402

HOUR = 3_600_000
DAY = 24 * HOUR
YEAR = 365.25 * DAY
FIRST = 1_704_067_200_000  # 2024-01-01T00:00:00Z

# In days. Four windows take 132 of them, and the last three belong to none.
TRAINING, GAP, TEST, ALL = 30, 2, 25, 135
MODES = ("rolling", "anchored")
WINDOWS = (1, 2, 3, 4)


def training_days(mode, window):
    """The first day of a window's training and the day after its last one."""
    moved = TEST * (window - 1)
    return (moved if mode == "rolling" else 0), moved + TRAINING


def test_days(window):
    first_day = TEST * (window - 1) + TRAINING + GAP
    return first_day, first_day + TEST


# The price only rises on the last three days of the second and of the fourth test. So the strategy
# is in a position when they end.
RISING = {test_days(window)[1] - back for window in (2, 4) for back in (1, 2, 3)}


def price_rows(seed):
    """Prices by chance, a row for each hour. A row opens where the one before it has closed."""
    chance = random.Random(seed).random
    rows = []
    price = 100.0
    for hour in range(24 * ALL):
        change = 1.001 + 0.002 * chance() if hour // 24 in RISING else 0.99 + 0.0202 * chance()
        close = round(price * change, 2)
        high = round(max(price, close) * (1 + 0.004 * chance()), 2)
        low = round(min(price, close) * (1 - 0.004 * chance()), 2)
        rows.append(f"{FIRST + hour * HOUR},{price},{high},{low},{close},1")
        price = close
    return rows


ROWS = price_rows(1)
OTHER_ROWS = price_rows(2)

COMMON = (
    "--input-tf 60 --script-tf 240 --chart-timezone UTC --seed 17 --workers 2"
    " --objective metrics.all.net_profit --fixed-input Fee 0.001"
).split()
WALK = (
    *("--wf-mode", "both", "--wf-train", f"{TRAINING}d", "--wf-gap", f"{GAP}d"),
    *("--wf-test", f"{TEST}d", "--window-plan", str(PLANNER.resolve())),
    *("--window-plan-sha256", hashlib.sha256(PLANNER.read_bytes()).hexdigest()),
)
GRID = "--sampler grid --int-dim Length 2 12 2 --real-dim Share 0.25 1 0.25"
SPACE = "--int-dim Length 2 16 1 --real-dim Share 0.25 1 continuous"
RANDOM = f"--sampler random --max-trials 12 {SPACE}"
TPE = f"--sampler tpe --tpe-startup-trials 6 --max-trials 16 {SPACE}"
PATIENCE = f"--sampler random --max-trials 200 --no-improvement-trials 5 {SPACE}"
SECOND_TRAINING = f"train:{FIRST + training_days('rolling', 2)[1] * DAY - HOUR}"
FAILING = f"{GRID} --fixed-input FailRun {SECOND_TRAINING} --fixed-input FailLength 4"
# The options of a search, its warm-up bars before every training, and what the study of the second
# window has to show then.
SEARCHES = (
    (GRID, 0, '"stop_reason": "search_space_exhausted"'),
    (GRID, 12, '"applied_runtime": {"trade_start_ms": '),
    (RANDOM, 0, '"stop_reason": "trial_budget_reached"'),
    (f"--sampler sobol --max-trials 16 {SPACE}", 0, '"sobol": '),
    (TPE, 0, '"tpe_sampler_state": '),
    (f"{TPE} --pruner median", 0, '"status": "pruned"'),
    (PATIENCE, 0, '"stop_reason": "no_improvement"'),
    (FAILING, 0, '"status": "engine_error"'),
)


def read_rows(file):
    return [json.loads(row) for row in file.read_text(encoding="utf-8").splitlines()]


def window_folder(folder, mode, window):
    return folder / mode / f"window-{window:04}"


def files_of(folder):
    """The files of a folder, without the seconds that the windows took."""
    return {
        str(file.relative_to(folder)): re.sub(
            r'"seconds": [^,}]+', "", file.read_text(encoding="utf-8")
        )
        for file in folder.rglob("*")
        if file.is_file()
    }


def written_about(folder, mode, window):
    """Everything that a walk-forward has written about one of its windows."""
    joined = [read_rows(folder / mode / name) for name in ("curve.jsonl", "trades.jsonl")]
    own_rows = [[row for row in rows if row["window"] == window] for rows in joined]
    return files_of(window_folder(folder, mode, window)), own_rows


def added(values):
    """The sum in the given order. From Python 3.12 on sum() rounds in a way of its own."""
    return functools.reduce(operator.add, values, 0.0)


def yearly_ratios(accounts, times_a_year):
    """The Sharpe and the Sortino ratio of an account that is looked at so many times a year."""
    returns = [now / before - 1 for before, now in zip(accounts, accounts[1:])]
    count = len(returns)
    mean = added(returns) / count
    free = 0.02 / times_a_year
    apart = [value - mean for value in returns]
    below = [min(value - free, 0.0) for value in returns]
    spread = math.sqrt(added(value * value for value in apart) / (count - 1))
    shortfall = math.sqrt(added(value * value for value in below) / count)
    yearly = math.sqrt(times_a_year)
    return (mean - free) / spread * yearly, (mean - free) / shortfall * yearly


def window_sums(points, trades):
    """What the rows of one window add up to."""
    closed = [row["pnl"] for row in trades if not row["open_at_end"]]
    left_open = [row for row in trades if row["open_at_end"]]
    costs = added(row["entry_commission"] for row in left_open)
    open_profit = added((row["exit_price"] - row["entry_price"]) * row["qty"] for row in left_open)
    last = points[-1]
    return {
        "net_profit": added(closed) - costs,
        "open_profit": open_profit,
        "gross_profit": added(pnl for pnl in closed if pnl > 0),
        "gross_loss": added([*(-pnl for pnl in closed if pnl < 0), costs]),
        # The curve shows a bar with a fill at the fill's price. What is left open counts at the
        # last close.
        "capital_after": last["equity"] + (open_profit - last["open_profit"]),
        "peak": max(row["equity"] - max(row["open_profit"], 0.0) for row in points),
    }


def joined_sums(windows, curve, trades):
    """The sums of every window, and the summary of all of them.

    One thing is not in the rows: how far the account falls inside a bar. So the largest fall
    within a window is taken from the window's figures. From one window into another it is counted
    from the rows.
    """
    parts = []
    falls = []
    peak = 0.0
    for window in windows:
        points = [row for row in curve if row["window"] == window["window"]]
        own_trades = [row for row in trades if row["window"] == window["window"]]
        part = window_sums(points, own_trades)
        parts.append(part)
        own_fall = "metrics.equity.max_equity_drawdown"
        falls.append((window["metrics"][own_fall], window["metrics"][own_fall + "_pct"]))
        if peak > 0:
            below = [peak - row["equity"] for row in points]
            falls += [(fall, fall / peak * 100) for fall in below]
        peak = max(peak, part["peak"], part["capital_after"])

    pnls = [row["pnl"] for row in trades if not row["open_at_end"]]
    start, end = curve[0]["equity"], parts[-1]["capital_after"]
    net_profit = added(part["net_profit"] + part["open_profit"] for part in parts)
    gross_profit = added(part["gross_profit"] for part in parts)
    gross_loss = added(part["gross_loss"] for part in parts)
    years = (curve[-1]["time_ms"] - curve[0]["time_ms"]) / YEAR
    bars = yearly_ratios([row["equity"] for row in curve], (len(curve) - 1) / years)
    # The last account of every month.
    ends = {time.gmtime(row["time_ms"] // 1000)[:2]: row["equity"] for row in curve}
    months = yearly_ratios(list(ends.values()), 12.0)
    return parts, {
        "start_capital": start,
        "end_capital": end,
        "net_profit": net_profit,
        "net_profit_pct": net_profit / start * 100,
        "max_equity_drawdown": max(fall for fall, _ in falls),
        "max_equity_drawdown_pct": max(percent for _, percent in falls),
        "num_trades": len(pnls),
        "num_wins": sum(pnl > 0 for pnl in pnls),
        "num_losses": sum(pnl < 0 for pnl in pnls),
        "num_even": pnls.count(0),
        "open_trades": len(trades) - len(pnls),
        "gross_profit": gross_profit,
        "gross_loss": gross_loss,
        "profit_factor": gross_profit / gross_loss,
        "sharpe_monthly": months[0],
        "sortino_monthly": months[1],
        "sharpe_bar": bars[0],
        "sortino_bar": bars[1],
        "cagr": (math.pow(end / start, 1 / years) - 1) * 100,
    }


class WalkForwardProof(unittest.TestCase):
    def setUp(self):
        RUNS.mkdir(parents=True, exist_ok=True)
        self.directory = Path(tempfile.mkdtemp(prefix="proof-", dir=RUNS))
        self.addCleanup(shutil.rmtree, self.directory, ignore_errors=True)

    def native(self, command, rows, *options):
        """Runs a command over these rows of prices and gives what it prints."""
        prices = self.directory / "prices.csv"
        lines = ["timestamp,open,high,low,close,volume", *rows]
        prices.write_text("\n".join(lines) + "\n", encoding="utf-8")
        files = ("--strategy", str(STRATEGY), "--ohlcv", str(prices))
        completed = subprocess.run(
            [str(NATIVE), command, *files, *COMMON, *options],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stderr)
        return completed.stdout

    def walk(self, rows, *options):
        """Runs a walk-forward in both modes and gives its folder and its modes."""
        folder = Path(tempfile.mkdtemp(prefix="walk-", dir=self.directory))
        text = self.native("walk-forward", rows, *WALK, *options, "--output-dir", str(folder))
        return folder, json.loads(text)["modes"]

    def train_by_hand(self, mode, window, warmup_bars, search):
        """Gives the result document and the trial rows of a plain study over a training."""
        first_day, end_day = training_days(mode, window)
        begin = max(24 * first_day - 4 * warmup_bars, 0)
        trade_start = ("--trade-start-ms", str(FIRST + first_day * DAY)) if warmup_bars else ()
        study = self.directory / "study.json"
        trials = self.directory / "trials.jsonl"
        outputs = ("--output", str(study), "--trials-file", str(trials))
        self.native("run", ROWS[begin : 24 * end_day], *search, *trade_start, *outputs)
        return study.read_bytes(), trials.read_bytes()

    def trade_by_hand(self, window):
        """Gives the trial of a window's best parameters over its test and all the rows before it.

        It starts with the window's money and has every figure that the window has.
        """
        first_day, end_day = test_days(window["window"])
        best = window["best_trial"]["parameters"]
        length, share = repr(best["Length"]), repr(best["Share"])
        study = self.native(
            "run",
            ROWS[: 24 * end_day],
            *("--int-dim", "Length", length, length, "1"),
            *("--real-dim", "Share", share, share, "1"),
            *("--trade-start-ms", str(FIRST + first_day * DAY)),
            *("--strategy-override", "initial_capital", repr(window["capital_before"])),
            *(word for name in window["metrics"] for word in ("--record-metric", name)),
        )
        (trial,) = json.loads(study)["trials"]
        return trial

    def compare(self, folder, mode, window, warmup_bars, search):
        """Holds a window against its plain study and against the run of its best parameters."""
        study, trials = self.train_by_hand(mode, window["window"], warmup_bars, search)
        there = window_folder(folder, mode, window["window"])
        self.assertEqual((there / "study.json").read_bytes(), study)
        self.assertEqual((there / "trials.jsonl").read_bytes(), trials)
        found = json.loads(study)
        best = {trial["trial_id"]: trial for trial in found["trials"]}[found["best_trial_id"]]
        self.assertEqual(window["best_trial"], {name: best[name] for name in window["best_trial"]})

        tested = self.trade_by_hand(window)
        self.assertEqual(window["metrics"], tested["metrics"])
        self.assertEqual(window["objective"], tested["objective"])
        self.assertEqual(window["profit"]["test"], tested["net_profit"])

    def test_every_window_is_a_study_and_a_run_of_its_own(self):
        for options, warmup_bars, sign in SEARCHES:
            with self.subTest(search=options, warmup_bars=warmup_bars):
                search = options.split()
                warmup = ("--wf-train-warmup-bars", str(warmup_bars))
                folder, modes = self.walk(ROWS, *search, *warmup)
                for mode, result in modes.items():
                    numbers = tuple(window["window"] for window in result["windows"])
                    self.assertEqual(numbers, WINDOWS)
                    for window in result["windows"]:
                        with self.subTest(mode=mode, window=window["window"]):
                            self.compare(folder, mode, window, warmup_bars, search)
                    second = window_folder(folder, mode, 2) / "study.json"
                    self.assertTrue(sign in second.read_text(encoding="utf-8"), sign)

    def test_totals_are_those_of_the_joined_rows(self):
        folder, modes = self.walk(ROWS, *RANDOM.split())
        for mode, result in modes.items():
            with self.subTest(mode=mode):
                windows = result["windows"]
                curve = read_rows(folder / mode / "curve.jsonl")
                trades = read_rows(folder / mode / "trades.jsonl")
                parts, summary = joined_sums(windows, curve, trades)
                self.assertEqual(result["summary"], summary)

                self.assertEqual([windows[1]["open_trades"], windows[3]["open_trades"]], [1, 1])
                study_capital = capital = curve[0]["equity"]
                for window, part in zip(windows, parts, strict=True):
                    self.assertEqual(window["capital_before"], capital)
                    capital = part["capital_after"]
                    self.assertEqual(window["capital_after"], capital)

                spans = [training_days(mode, window) for window in WINDOWS]
                training = added(window["best_trial"]["net_profit"] for window in windows)
                training /= sum(end - begin for begin, end in spans)
                test = added(part["net_profit"] for part in parts) / (len(WINDOWS) * TEST)
                self.assertEqual(result["profit"]["training_per_day"], training)
                self.assertEqual(result["profit"]["test_per_day"], test)
                share = test / training if training > 0 else None
                self.assertEqual(result["profit"]["test_to_training_money"], share)

                # The same in percent of what each side began with.
                training = added(
                    window["best_trial"]["net_profit"] / study_capital * 100 for window in windows
                )
                training /= sum(end - begin for begin, end in spans)
                test = added(
                    part["net_profit"] / window["capital_before"] * 100
                    for window, part in zip(windows, parts, strict=True)
                )
                test /= len(WINDOWS) * TEST
                self.assertEqual(result["profit"]["training_pct_per_day"], training)
                self.assertEqual(result["profit"]["test_pct_per_day"], test)
                share = test / training if training > 0 else None
                self.assertEqual(result["profit"]["test_to_training"], share)

    def test_choice_and_stability_are_those_of_the_analysis_module(self):
        search = RANDOM.split()
        _, modes = self.walk(ROWS, *search)
        values = [window["best_trial"]["objective"] for window in modes["rolling"]["windows"]]
        # No trial of the window with the lowest value is feasible now.
        limit = ("--constraint", f"metrics.all.net_profit > {min(values)!r}")
        folder, modes = self.walk(ROWS, *search, *limit)
        without = modes["rolling"]["stability"]["windows_without_selection"]
        self.assertEqual(without, [values.index(min(values)) + 1])
        for mode, result in modes.items():
            with self.subTest(mode=mode):
                studies = {
                    str(window): window_folder(folder, mode, window) / "study.json"
                    for window in WINDOWS
                }
                analysis = walkforward(
                    list(studies), studies, metric="objective", direction="maximize"
                )
                for window, there in zip(result["windows"], analysis["per_window"], strict=True):
                    best = window["best_trial"]
                    chosen = best and {
                        "trial_id": best["trial_id"],
                        "value": best["objective"],
                        "parameters": best["parameters"],
                    }
                    self.assertEqual(chosen, there["selected"])
                stability = analysis["stability"]
                for name in ("windows", "windows_without_selection"):
                    stability[name] = [int(label) for label in stability[name]]
                self.assertEqual(result["stability"], stability)

    def test_later_prices_change_nothing_in_a_window(self):
        search = RANDOM.split()
        folder, _ = self.walk(ROWS, *search)
        for last_same in WINDOWS:
            end = 24 * test_days(last_same)[1]
            other, _ = self.walk(ROWS[:end] + OTHER_ROWS[end:], *search)
            for mode in MODES:
                for window in WINDOWS:
                    with self.subTest(last_same=last_same, mode=mode, window=window):
                        same = written_about(folder, mode, window) == written_about(
                            other, mode, window
                        )
                        self.assertEqual(same, window <= last_same)

    def test_prices_of_the_gap_change_nothing(self):
        # It takes one window: a second one trains on the first one's gap. And it takes a test
        # without warm-up bars, because these lie in the gap.
        rows = ROWS[: 24 * test_days(1)[1]]
        begin, end = 24 * TRAINING, 24 * (TRAINING + GAP)
        options = (*RANDOM.split(), "--wf-warmup-bars", "0")
        folder, _ = self.walk(rows, *options)
        there = files_of(folder)
        other, _ = self.walk(rows[:begin] + OTHER_ROWS[begin:end] + rows[end:], *options)
        here = files_of(other)
        # The digest of all prices shows that they are others.
        digest = re.compile(r'"price_values_sha256": "([0-9a-f]{64})"')
        document = "walk-forward.json"
        digests = {digest.search(files[document])[1] for files in (there, here)}
        self.assertEqual(len(digests), 2)
        for files in (there, here):
            files[document] = digest.sub("", files[document])
        self.assertEqual(sorted(there), sorted(here))
        self.assertEqual([name for name in there if there[name] != here[name]], [])


if __name__ == "__main__":
    unittest.main()
