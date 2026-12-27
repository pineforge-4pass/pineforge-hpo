#!/usr/bin/env python3
"""Studies that keep their own folder, made by the native runner with the test strategy.

Usage: test_study_dir.py NATIVE PLUGIN WINDOWED [unittest arguments].
WINDOWED is the test strategy of walk-forward, for the one study here that has a window.

Most of these tests ask for one law: a study that was made in any number of parts has the same
trials as one that was made at once, whatever has ended its parts. `study export` gives its rows
as `--trials-file` does, so the two are compared byte for byte.
"""

from __future__ import annotations

import contextlib
import fcntl
import hashlib
import itertools
import json
import os
from pathlib import Path
import random
import resource
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest


NATIVE = Path(sys.argv.pop(1)).resolve()
PLUGIN = Path(sys.argv.pop(1)).resolve()
WINDOWED = Path(sys.argv.pop(1)).resolve()

# Whether every run begins in a process of its own. With the checker for threads that depends on
# the checker, which may have threads of its own, so nothing is said there.
OWN_PROCESSES = os.environ.get("PFH_RUNS_HAVE_PROCESSES") == "1"

# With batches of 8 most of these parts end inside of a batch, and one ends with its last trial.
PARTS = (1, 3, 7, 64, 5, 3, 1000, 1, 16)
TRIALS = sum(PARTS)

# The test strategy scores Length, and it fails if `fail` is true. The other parameters only make
# the space larger: 8,000 points, or more than anybody can count.
SCORED = ("--int-dim", "Length", 1, 100, 1, "--bool-dim", "fail")
COUNTED = ("--int-dim", "Beta", 1, 40, 1, *SCORED)
UNCOUNTED = ("--real-dim", "Alpha", 0, 1, "continuous", *SCORED)

# A study in a folder has this switch unless it is told otherwise. A single run has none.
SWITCH = ("--tpe-history-switch", 1000)
GRID = ("--sampler", "grid", *COUNTED)
RANDOM = ("--sampler", "random", *UNCOUNTED)
TPE = ("--sampler", "tpe", *SWITCH, *UNCOUNTED)
ONCE = ("--sampler", "tpe", "--candidate-policy", "without_replacement", *SWITCH, *COUNTED)
SOBOL = ("--sampler", "sobol", *COUNTED)
PRUNER = ("--pruner", "median", "--pruner-rungs", "0.25,0.5")

# Some trials take longer, so that later ones overtake them.
UNEVEN = ("--fixed-input", "SequenceDelayMs", "2,0,0,0,0,0,0,0,0")
# All trials take so long that a run can be stopped in the middle.
SLOW = ("--fixed-input", "DelayMs", 2)

# What a result says about its own run and not about the whole study.
OF_THE_RUN = ("study_folder", "tpe_sampler_state", "sobol")


def of_the_study(result: dict) -> dict:
    return {name: value for name, value in result.items() if name not in OF_THE_RUN}


def names(entries: list[dict]) -> set[str]:
    return {entry["name"] for entry in entries}


def damage(path: Path) -> None:
    whole = path.read_bytes()
    path.write_bytes(whole[:-1] + bytes([whole[-1] ^ 1]))


def children_of(process: int) -> list[int]:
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


class StudyDirTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_study_dir_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.folder = self.root / "study"
        self.bars = self.write_bars("bars.csv", 64)

    def write_bars(self, name: str, count: int) -> Path:
        path = self.root / name
        path.write_text(
            "timestamp,open,high,low,close,volume\n"
            + "".join(f"{1700000000000 + index * 60000},100,102,99,101,10\n"
                      for index in range(count)),
            encoding="utf-8",
        )
        return path

    # ---- runs ----

    def argv(self, *options) -> list[str]:
        return [str(item) for item in (
            NATIVE, "run", "--strategy", PLUGIN, "--ohlcv", self.bars,
            "--objective", "metrics.all.net_profit",
            "--constraint", "metrics.all.num_trades >= 10",
            "--record-metric", "metrics.all.profit_factor",
            "--input-tf", 1, "--script-tf", 5, "--bar-magnifier", "true",
            "--magnifier-samples", 6, "--magnifier-distribution", "triangle",
            "--fixed-input", "BatchPrefixTest", 1, "--fixed-input", "BatchPrefixJitter", 0,
            *options,
        )]

    def result(self, *options, expected=None, pass_fds=()) -> dict:
        """The result of a run, whose exit code has to fit it or to be `expected`."""
        done = subprocess.run(self.argv(*options), capture_output=True, text=True, check=False,
                              pass_fds=pass_fds)
        self.assertIn(done.returncode, (0, 2) if expected is None else (expected,), done.stderr)
        result = json.loads(done.stdout)
        if expected is None:
            self.assertEqual(done.returncode, 0 if result["ok"] else 2, done.stderr)
        return result

    def part(self, trials: int, *options, **how) -> dict:
        return self.result("--study-dir", self.folder, "--max-trials", trials, *options, **how)

    def told_part(self, trials: int, *options, expected=None) -> tuple[dict, list[dict]]:
        """The result of a part, and the commits that it tells on --progress-fd."""
        progress = self.root / "progress.jsonl"
        with progress.open("wb") as stream:
            part = self.part(trials, *options, "--progress-fd", stream.fileno(),
                             expected=expected, pass_fds=(stream.fileno(),))
        lines = [json.loads(line) for line in progress.read_text().splitlines()]
        return part, [line["study_commit"] for line in lines if "study_commit" in line]

    def at_once(self, trials: int, *options) -> tuple[dict, bytes]:
        """The result and the rows of a run without a folder."""
        rows = self.root / "at-once.jsonl"
        result = self.result("--max-trials", trials, "--trials-file", rows, *options)
        return result, rows.read_bytes()

    def refused(self, code: str, *options, exit_code: int = 1) -> tuple[dict, str]:
        """The arguments and the text of a refusal."""
        done = subprocess.run(self.argv(*options), capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, exit_code, done.stderr)
        failure = json.loads(done.stdout)["failure"]
        self.assertEqual(failure["code"], code, done.stderr)
        return failure["args"], done.stderr

    # ---- the folder ----

    def study(self, action: str, *options) -> bytes:
        done = subprocess.run(
            [str(item) for item in (NATIVE, "study", action, self.folder, *options)],
            capture_output=True, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout

    def told(self, action: str, *options) -> dict:
        return json.loads(self.study(action, *options))

    def trials(self) -> int:
        """How many trials the study has. A part can have been killed before it began one."""
        if not (self.folder / "study.json").exists():
            return 0
        return int(self.told("info")["trials"])

    def study_file(self) -> dict:
        return json.loads((self.folder / "study.json").read_text(encoding="utf-8"))

    def rewrite(self, old: str, new: str) -> None:
        """Changes study.json as another version would have written it, with the right sum."""
        path = self.folder / "study.json"
        text = path.read_text(encoding="utf-8").replace(old, new)
        front = "".join(text.splitlines(keepends=True)[:-1])
        text = f'{front}"sha256":"{hashlib.sha256(front.encode()).hexdigest()}"}}\n'
        path.write_text(text, encoding="utf-8")

    def assert_rows(self, rows: bytes, wanted: bytes) -> None:
        if rows == wanted:
            return
        for place, (row, other) in enumerate(
                itertools.zip_longest(rows.splitlines(), wanted.splitlines())):
            if row != other:
                self.fail(f"row {place} is {row!r} instead of {other!r}")
        self.fail("the rows have other line ends")

    def assert_whole(self) -> None:
        """The folder holds what study.json names, undamaged, and nothing else."""
        self.assertEqual(self.told("check")["missing"], [])
        self.assertEqual(names(self.study_file()["files"]) | {"study.json"},
                         set(os.listdir(self.folder)))

    # ---- the law ----

    def write_candidates(self) -> Path:
        chance = random.Random(5)
        path = self.root / "candidates.jsonl"
        path.write_text("".join(
            json.dumps({"Beta": chance.randint(1, 9), "Length": chance.randint(1, 100),
                        "fail": chance.random() < 0.1}, separators=(",", ":")) + "\n"
            for _ in range(TRIALS)), encoding="utf-8")
        return path

    def test_parts_give_the_trials_of_one_run(self) -> None:
        listed = ("--sampler", "candidates", "--candidates", self.write_candidates(), *COUNTED)
        samplers = {
            "grid": GRID, "random": RANDOM, "tpe": TPE, "each-point-once": ONCE,
            "sobol": SOBOL, "candidates": listed,
            "random-pruned": (*RANDOM, *PRUNER), "tpe-pruned": (*TPE, *PRUNER),
        }
        part_rows = self.root / "part.jsonl"
        for (name, sampler), lag in itertools.product(samplers.items(), (0, 1)):
            with self.subTest(sampler=name, lag=lag):
                options = (*sampler, *UNEVEN, "--seed", 11, "--batch-size", 8,
                           "--batch-lag", lag, "--trials-out", "best-k")
                whole, wanted = self.at_once(TRIALS, *options, "--workers", 3)
                self.folder = self.root / f"{name}-{lag}"
                rows = b""
                for place, trials in enumerate(PARTS):
                    # How many trials run at the same time belongs to the part.
                    part = self.part(trials, *options, "--workers", 1 + place % 4,
                                     "--trials-file", part_rows)
                    rows += part_rows.read_bytes()
                    self.assertTrue(part["study_folder"]["exact"])
                self.assert_rows(rows, wanted)
                self.assert_rows(self.study("export"), wanted)
                self.assertEqual(of_the_study(part), of_the_study(whole))
                self.assert_whole()

    def finish_with_kills(self, options: tuple, chance: random.Random) -> None:
        """Kills part after part until only a few trials are missing. Later parts live longer, so
        that a slow computer gets there too."""
        few = 10
        kills = 0
        for number in range(1, 500):
            missing = TRIALS - few - self.trials()
            if missing == 0:
                break
            process = subprocess.Popen(
                self.argv("--study-dir", self.folder, "--max-trials", missing,
                          "--study-commit-seconds", 0, *options),
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            try:
                _, errors = process.communicate(timeout=chance.uniform(0.0, 0.02 * number))
                self.assertIn(process.returncode, (0, 2), errors)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()
                kills += 1
        else:
            self.fail("the study never got its trials")
        self.assertGreater(kills, 5)
        # The last part comes to its end. So it has removed what the killed ones left behind.
        self.part(few, *options)
        self.assert_whole()

    def test_killed_parts_lose_nothing(self) -> None:
        for name, sampler, lag in (("tpe", (*TPE, *PRUNER), 1), ("once", ONCE, 0)):
            with self.subTest(sampler=name):
                options = (*sampler, *SLOW, "--seed", 12, "--batch-size", 8, "--batch-lag", lag,
                           "--workers", 3)
                _, wanted = self.at_once(TRIALS, *options)
                self.folder = self.root / name
                self.finish_with_kills(options, random.Random(1 + lag))
                self.assert_rows(self.study("export"), wanted)

    def test_rolling_parts_run_every_trial_once(self) -> None:
        # A grid doesn't look at results. So its rows are those of any other schedule.
        _, wanted = self.at_once(TRIALS, *GRID, *SLOW, "--batch-size", 8, "--workers", 3)
        rolling = ("--schedule", "rolling", "--workers", 3)
        self.finish_with_kills((*GRID, *SLOW, *rolling), random.Random(3))
        self.assert_rows(self.study("export"), wanted)

        self.folder = self.root / "once"
        self.finish_with_kills((*ONCE, *SLOW, *rolling), random.Random(4))
        rows = [json.loads(line) for line in self.study("export").splitlines()]
        self.assertEqual([row["trial_id"] for row in rows], list(range(TRIALS)))
        points = {json.dumps(row["parameters"], sort_keys=True) for row in rows}
        self.assertEqual(len(points), TRIALS)

        # The log of a result speaks of the trials of its own part.
        part = self.part(10, *ONCE, *SLOW, *rolling)
        self.assertEqual(sorted(part["completion_order"]), list(range(TRIALS, TRIALS + 10)))
        self.assertEqual(len(part["completed_before"]), 10)
        self.assertEqual(part["study_folder"]["first_proposed_id"], str(TRIALS))
        self.assertFalse(part["study_folder"]["exact"])

    def test_a_part_that_ends_early_loses_nothing(self) -> None:
        options = (*TPE, *SLOW, "--seed", 13, "--batch-size", 8, "--batch-lag", 1,
                   "--workers", 3)
        _, wanted = self.at_once(TRIALS, *options)
        part = self.part(TRIALS, *options, "--max-wall-seconds", 0.25)
        self.assertEqual(part["stop_reason"], "deadline")

        output = self.root / "result.json"
        reader, writer = os.pipe()
        process = subprocess.Popen(
            self.argv("--study-dir", self.folder, "--max-trials", TRIALS - self.trials(),
                      "--study-commit-seconds", 0, "--progress-fd", writer, "--output", output,
                      *options),
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, pass_fds=(writer,))
        os.close(writer)
        with os.fdopen(reader, encoding="utf-8") as progress:
            for line in progress:
                if "trial_id" in json.loads(line):
                    break
            process.send_signal(signal.SIGTERM)
            for line in progress:
                pass
        _, errors = process.communicate()
        self.assertIn(process.returncode, (0, 2), errors)
        self.assertEqual(json.loads(output.read_text())["stop_reason"], "cancelled")

        self.assertLess(self.trials(), TRIALS)
        self.part(TRIALS - self.trials(), *options)
        self.assert_rows(self.study("export"), wanted)

    def test_patience_counts_through_all_parts(self) -> None:
        # The first trial whose Length is a multiple of four is the best one.
        options = ("--sampler", "grid", "--int-dim", "Length", 1, 100, 1,
                   "--fixed-input", "SequenceScore", "5,1,1,1", "--batch-size", 4,
                   "--workers", 2, "--no-improvement-trials", 20)
        whole, wanted = self.at_once(100, *options)
        self.assertEqual(whole["stop_reason"], "no_improvement")
        for _ in range(10):
            part = self.part(7, *options)
            if part["stop_reason"] != "trial_budget_reached":
                break
        self.assertEqual(part["stop_reason"], "no_improvement")
        self.assertEqual(part["early_stop"]["trigger_trial_id"],
                         whole["early_stop"]["trigger_trial_id"])
        self.assert_rows(self.study("export"), wanted)
        # A study that has stopped goes on if somebody asks for more.
        self.assertEqual(self.part(5, *options)["study_folder"]["trials"], "5")

    def test_a_space_ends_with_its_last_point(self) -> None:
        options = ("--sampler", "tpe", "--candidate-policy", "exhaustive", *SWITCH,
                   "--int-dim", "Length", 1, 60, 1, "--batch-size", 8, "--workers", 3)
        whole, wanted = self.at_once(60, *options)
        for _ in range(3):
            part = self.part(25, *options)
        self.assertEqual(part["study_folder"]["trials"], "10")
        self.assertEqual(part["stop_reason"], "search_space_exhausted")
        self.assertTrue(part["exhaustive_equivalent"])
        self.assertEqual(part["best_trial_id"], whole["best_trial_id"])
        self.assert_rows(self.study("export"), wanted)
        self.refused("hpo_space_exhausted", "--study-dir", self.folder, "--max-trials", 5,
                     *options, exit_code=5)

    def test_an_older_study_is_taken_over_once(self) -> None:
        course = ("--batch-size", 8, "--workers", 3)
        older = self.root / "older.jsonl"
        self.result("--sampler", "random", *COUNTED, "--seed", 5, "--max-trials", 40,
                    "--trials-file", older, *course)
        other = self.root / "other.jsonl"
        other.write_bytes(older.read_bytes().splitlines(keepends=True)[0])

        def without_switch(rows: bytes) -> list[dict]:
            # Only the rows of a TPE study have this member.
            found = [json.loads(line) for line in rows.splitlines()]
            for row in found:
                row.pop("tpe_history_switch", None)
            return found

        for name, sampler in (("grid", GRID), ("random", ("--sampler", "random", *COUNTED)),
                              ("tpe", ("--sampler", "tpe", *SWITCH, *COUNTED)), ("once", ONCE)):
            with self.subTest(sampler=name):
                options = (*sampler, "--seed", 21, *course)
                whole, wanted = self.at_once(60, *options, "--warm-start", older)
                self.folder = self.root / name
                self.part(21, *options, "--warm-start", older)
                self.part(20, *options)
                part = self.part(19, *options, "--warm-start", older)
                self.assert_rows(self.study("export", "--from", 40), wanted)
                self.assertEqual(without_switch(self.study("export", "--to", 39)),
                                 without_switch(older.read_bytes()))
                self.assertEqual(part["trials_completed"], 100)
                self.assertEqual(part["unique_candidates_attempted"],
                                 whole["unique_candidates_attempted"])
                args, message = self.refused(
                    "hpo_study_identity_mismatch", "--study-dir", self.folder, "--max-trials", 5,
                    *options, "--warm-start", other, exit_code=4)
                self.assertEqual(args, {"member": "warm_start"})
                self.assertIn(str(other), message)

    def test_part_includes_the_whole_winning_row_when_it_is_in_an_earlier_part(self) -> None:
        lengths = (12, 20, 0, 14, 16, 21)
        choices = [arg for length in lengths
                   for arg in ("--categorical-int-choice", "Length", length)]
        grid = ("--sampler", "grid", *choices)
        first = self.part(2, *grid)
        self.assertNotIn("best_trial", first)
        second = self.part(3, *grid, expected=0)
        self.assertEqual([row["trial_id"] for row in second["trials"]], [2, 3, 4])
        self.assertEqual(second["best_trial_id"], 1)
        self.assertEqual(second["best_value"], first["best_value"])
        self.assertEqual(second["best_trial"], self.told("info")["best"][0])
        self.assertEqual(second["best_trial"]["parameters"], {"Length": 20})
        last = self.part(1, *grid)
        self.assertEqual(last["best_trial_id"], 5)
        self.assertNotIn("best_trial", last)

    def test_binary_history_keeps_missing_counts_unknown(self) -> None:
        # The first two trials include the winner. The next trial really made no trades.
        lengths = (12, 20, 0, 14, 16, 11)
        choices = [arg for length in lengths
                   for arg in ("--categorical-int-choice", "Length", length)]
        grid = ("--sampler", "grid", *choices)
        whole, lines = self.at_once(len(lengths), *grid)
        original = whole["trials"]
        inherited = {row["trial_id"] for row in original[:2]}
        self.assertIn(whole["best_trial_id"], inherited)
        self.assertEqual(original[2]["total_trades"], 0)

        def counts(row: dict) -> tuple:
            backtest = row.get("backtest") or {}
            return (row.get("total_trades"), backtest.get("input_bars_processed"),
                    backtest.get("script_bars_processed"))

        self.assertTrue(all(value > 0 for row in original[:2] for value in counts(row)))
        parent = self.root / "parent.jsonl"
        parent.write_bytes(b"".join(lines.splitlines(keepends=True)[:2]))
        spec = self.root / "spec.json"
        space = whole["space"]
        spec.write_text(json.dumps({
            "strategies": [{"search_space": space["parameters"]}],
            "objective": {"kind": "expression", **space["objective"]},
        }), encoding="utf-8")
        binary = self.root / "parent.warm"
        done = subprocess.run([NATIVE, "warm-encode", "--spec", spec, "--input", parent,
                               "--output", binary], capture_output=True)
        self.assertEqual(done.returncode, 0, done.stderr)

        def check(part: dict, size: int) -> bytes:
            self.assertEqual(part["best_trial_id"], whole["best_trial_id"])
            self.assertEqual(part["best_value"], whole["best_value"])
            self.assertEqual(part["summary"]["best_k"], part["trials"])
            ranked = sorted((row for row in original[:size] if row["feasible"]),
                            key=lambda row: -row["objective"])
            exported = self.study("export")
            for name, rows, wanted in (
                ("best-k", part["trials"], ranked[:2]),
                ("info", self.told("info")["best"], ranked),
                ("export", [json.loads(line) for line in exported.splitlines()], original[:size]),
            ):
                with self.subTest(trials=size, output=name):
                    self.assertCountEqual([(row["trial_id"], row["objective"]) for row in rows],
                                          [(row["trial_id"], row["objective"]) for row in wanted])
                    for row in rows:
                        trial = row["trial_id"]
                        actual = counts(row)
                        if trial in inherited:
                            self.assertEqual(actual, (None, None, None), f"trial {trial}")
                            for field in original[trial]["backtest"]:
                                self.assertIsNone((row.get("backtest") or {}).get(field), field)
                        else:
                            self.assertTrue(all(type(value) is int for value in actual), actual)
                            self.assertEqual(actual, counts(original[trial]), f"trial {trial}")
                            self.assertEqual(row["backtest"], original[trial]["backtest"])
            return exported

        options = (*grid, "--trials-out", "best-k", "--best-k", 2)
        check(self.part(2, *options, "--warm-start", binary), 4)
        resumed = self.part(1, *options)
        older = self.root / "older.jsonl"
        older.write_bytes(check(resumed, 5))
        self.folder = self.root / "next"
        check(self.part(1, *options, "--warm-start", older), 6)

    def test_a_partial_report_keeps_the_fields_it_has(self) -> None:
        grid = ("--sampler", "grid", "--int-dim", "Length", 10, 20, 1)
        whole, _ = self.at_once(2, *grid)
        first, second = whole["trials"]
        first["total_trades"] = None
        del first["backtest"]["needs_aggregation"]
        second["backtest"] = {"needs_aggregation": False, "magnifier_sample_ticks_total": 0}
        older = self.root / "older.jsonl"
        older.write_text("".join(json.dumps(row) + "\n" for row in (first, second)))
        self.part(1, *grid, "--warm-start", older)
        self.part(1, *grid)
        rows = [json.loads(line) for line in self.study("export", "--to", 1).splitlines()]
        self.assertEqual(len(rows), 2)
        for row, parent in zip(rows, (first, second)):
            self.assertEqual(row.get("total_trades"), parent["total_trades"])
            known = {key: value for key, value in row["backtest"].items() if value is not None}
            self.assertEqual(known, parent["backtest"])
        self.assertIs(rows[1]["backtest"]["needs_aggregation"], False)

    def test_warm_start_after_report_counts_round_trip_through_json(self) -> None:
        lengths = (12, 0, 20, 14, 16, 11)
        choices = [arg for length in lengths
                   for arg in ("--categorical-int-choice", "Length", length)]
        options = ("--sampler", "grid", *choices, *PRUNER, "--batch-size", 4,
                   "--strategy-override", "initial_capital", 100500)
        self.part(4, *options)
        exported = self.study("export")
        continued = self.part(2, *options)
        older = self.root / "older.jsonl"
        warm = (*options, "--max-trials", 2, "--warm-start", older)

        def reports() -> list[dict]:
            rows = [json.loads(line) for line in exported.splitlines()]
            rows[1]["backtest"].update(needs_aggregation=False, magnifier_sample_ticks_total=0)
            rows[3]["total_trades"] = None
            rows[3]["backtest"].update(needs_aggregation=None, input_bars_processed=None)
            return rows

        self.assertEqual([row["total_trades"] for row in reports()], [12, 0, 20, None])
        self.assertEqual(continued["best_trial_id"], 2)
        self.assertEqual([row["status"] for row in continued["trials"]], ["ok", "pruned"])
        for damaged in (False, True):
            with self.subTest(damaged=damaged):
                rows, wanted = reports(), reports()
                if damaged:
                    rows[2]["total_trades"] = 2**32 - 1
                    wanted[2]["total_trades"] = None
                    for index, section, name, value in (
                        (0, "backtest", "script_tf_ratio", -2),
                        (2, "backtest", "input_bars_processed", -1),
                        (2, "backtest", "needs_aggregation", 0),
                        (3, "backtest", "script_bars_processed", 1.5),
                        (3, "backtest", "script_tf_seconds", "n/a"),
                        (3, "pruning", "magnifier_sample_ticks_total", 2**63),
                    ):
                        rows[index][section][name] = value
                        wanted[index][section][name] = None
                    literals = (("input_bars_processed", "1.0000000000000001", None),
                                ("script_bars_processed", "1e-400", None),
                                ("magnifier_sample_ticks_total", "1e30", None))
                else:
                    for row in rows:
                        if row["total_trades"] is not None:
                            row["total_trades"] = float(row["total_trades"])
                        for name, value in row["backtest"].items():
                            if type(value) is int:
                                row["backtest"][name] = float(value)
                        pruning = row["pruning"]
                        pruning["bars_processed_total"] = float(pruning["bars_processed_total"])
                    literals = (("input_bars_processed", "9007199254740993.0", 2**53 + 1),
                                ("script_bars_processed", "92233720368547758070e-1", 2**63 - 1),
                                ("magnifier_sample_ticks_total", "7.2e+1", 72))
                lines = [json.dumps(row, allow_nan=False) for row in rows]
                for name, literal, expected in literals:
                    field = f'"{name}": {rows[0]["backtest"][name]}'
                    self.assertIn(field, lines[0])
                    lines[0] = lines[0].replace(field, f'"{name}": {literal}', 1)
                    wanted[0]["backtest"][name] = expected
                older.write_text("\n".join(lines) + "\n", encoding="utf-8")
                plain = self.result(*warm, expected=0)
                self.assertEqual(plain["trials"], continued["trials"])
                for name in ("trial_id", "parameters", "status", "feasible", "objective",
                             "constraint_values", "metrics", "net_profit"):
                    self.assertEqual([row[name] for row in plain["warm_start_trials"]],
                                     [row[name] for row in wanted])

                self.folder = self.root / ("damaged" if damaged else "converted")
                done = subprocess.run(self.argv(*warm, "--study-dir", self.folder),
                                      capture_output=True, text=True, check=False)
                self.assertEqual(done.returncode, 0, done.stderr)
                part = json.loads(done.stdout)
                for name in ("best_trial_id", "best_value", "trials"):
                    self.assertEqual(part[name], continued[name])
                saved = [json.loads(line) for line in self.study("export", "--to", 3).splitlines()]
                for actual, expected in zip(saved, wanted, strict=True):
                    self.assertEqual(json.dumps(actual, sort_keys=True),
                                     json.dumps(expected, sort_keys=True))
                notices = [line for line in done.stderr.splitlines()
                           if line.startswith("pineforge-hpo-native: ") and
                           "engine and codegen" not in line]
                missing = ("pineforge-hpo-native: the older trials don't say which prices, "
                           "timeframe and inputs were used")
                warning = ("pineforge-hpo-native: Some report counts or flags in the older "
                           "trials could not be read. The study marks those fields as unknown.")
                self.assertCountEqual(notices, [missing] + ([warning] if damaged else []) + [
                    'pineforge-hpo-native: best trial 2 from an earlier part: score 120.5, '
                    'settings {"Length":20}; best new trial 4: score 116.5'
                ])
                self.assertEqual(part["best_trial"], self.told("info")["best"][0])
                for field in ("trial_id", "parameters", "objective", "total_trades", "backtest"):
                    self.assertEqual(part["best_trial"][field], saved[2][field])

        for name, value in (("trial_id", 0.0), ("objective", "n/a"), ("feasible", 1)):
            with self.subTest(field=name):
                row = reports()[0]
                row[name] = value
                older.write_text(json.dumps(row, allow_nan=False) + "\n", encoding="utf-8")
                self.refused("hpo_warm_start_rejected", *warm, "--study-dir", self.root / name,
                             exit_code=4)

    def test_what_an_older_study_can_hand_over(self) -> None:
        course = ("--batch-size", 8, "--workers", 3)
        first, second = self.root / "first.json", self.root / "second.json"

        def hand_over(older: Path, *options) -> str | dict:
            """The new study, or the message of the refusal."""
            self.folder = self.root / f"after-{older.name}"
            self.assertFalse(self.folder.exists())
            taken = ("--study-dir", self.folder, "--max-trials", 4, *options, *course,
                     "--warm-start", older)
            done = subprocess.run(self.argv(*taken), capture_output=True, text=True, check=False)
            if done.returncode not in (0, 2):
                self.assertEqual(done.returncode, 4, done.stderr)
                return done.stderr
            return json.loads(done.stdout)["study_folder"]

        # Sobol takes the whole result of a study in one part, and nothing else.
        self.part(16, *SOBOL, *course, "--output", first)
        self.part(8, *SOBOL, *course, "--output", second)
        lines = self.root / "sobol.jsonl"
        lines.write_bytes(self.study("export"))
        self.assertEqual(hand_over(first, *SOBOL)["first_id"], "16")
        for older in (second, lines):
            self.assertIn("warm-start incompatible", hand_over(older, *SOBOL))

        # The others take the lines of `study export`, if each names its space.
        for kind in ("full", "hash", "none"):
            self.folder = self.root / f"grid-{kind}"
            for _ in range(2):
                self.part(8, *GRID, *course, "--row-space", kind)
            lines = self.root / f"grid-{kind}.jsonl"
            lines.write_bytes(self.study("export"))
            found = hand_over(lines, *GRID)
            if kind == "full":
                self.assertEqual(found["first_id"], "16")
                self.assert_rows(self.study("export", "--to", 15), lines.read_bytes())
            else:
                self.assertIn("missing recorded space", found)

    def test_an_older_study_can_have_other_constraints_first(self) -> None:
        one, other = "metrics.all.num_trades >= 50", "metrics.all.num_trades <= 20"
        course = (*GRID, "--batch-size", 8, "--workers", 3)
        for kind in ("full", "hash", "none"):
            with self.subTest(row_space=kind):
                older = self.root / f"{kind}.json"
                result = self.result(*course, "--constraint", one, "--constraint", other,
                                     "--row-space", kind, "--max-trials", 160, "--output", older)
                self.folder = self.root / kind
                self.part(4, *course, "--constraint", other, "--constraint", one,
                          "--warm-start", older)
                rows = [json.loads(line) for line in self.study("export").splitlines()]
                self.assertEqual(
                    [row["constraint_values"] for row in rows[:160]],
                    [[row["constraint_values"][place] for place in (0, 2, 1)]
                     for row in result["trials"]])

    def test_without_a_pruner_the_rungs_say_nothing(self) -> None:
        options = (*TPE, *UNEVEN, "--batch-size", 8, "--batch-lag", 1, "--workers", 3)
        _, wanted = self.at_once(50, *options)
        for trials, rungs in ((13, "0.25,0.5"), (20, "0.5"), (17, "0.1,0.2,0.3")):
            self.part(trials, *options, "--pruner", "none", "--pruner-rungs", rungs)
        self.assert_rows(self.study("export"), wanted)

    def return_blocks(self) -> bool:
        """Whether the build knows its numeric identity. Without one there are no return blocks."""
        done = subprocess.run(
            self.argv(*GRID, "--max-trials", 1, "--pbo-blocks", 2,
                      "--fixed-input", "CurveEquity", "1,2,3,4,5"),
            capture_output=True, text=True, check=False)
        failure = json.loads(done.stdout).get("failure")
        if failure is None:
            return True
        self.assertEqual(failure["code"], "hpo_toolchain_unavailable", done.stderr)
        self.assertNotEqual(os.environ.get("PFH_REQUIRE_RETURN_STATS_IDENTITY"), "1", done.stderr)
        return False

    def test_return_blocks_of_parts(self) -> None:
        if not self.return_blocks():
            self.skipTest("the build has no numeric identity")
        # The curves have the same times. The second one falls to nothing, so it has no moments.
        curves = "1,2,1.5,1.5,1.875,2.5,2,2.25,3;1,2,0,1,2,3,4,5,6;3,2.9,3.1,3.3,3,2.7,2.9,3.1,3.7"
        options = (*GRID, *UNEVEN, "--batch-size", 8, "--batch-lag", 1, "--pbo-blocks", 4,
                   "--fixed-input", "SequenceCurveEquity", curves, "--trials-out", "best-k",
                   "--best-k", 5)
        whole, wanted = self.at_once(60, *options, "--workers", 3)
        self.assertEqual(whole["return_blocks"]["S"], 4)
        # In the part of a single trial that one fails, so only the study knows the blocks.
        for trials in (13, 1, 46):
            part = self.part(trials, *options, "--workers", 3)
            self.assertEqual(part["return_blocks"], whole["return_blocks"])
        self.assertEqual(of_the_study(part), of_the_study(whole))
        self.assert_rows(self.study("export"), wanted)
        self.assert_whole()

    # ---- trials that take too long ----

    def test_a_trial_that_takes_too_long_does_not_hold_the_study(self) -> None:
        # The trial with the id 4 never ends by itself.
        options = ("--sampler", "grid", "--int-dim", "Length", 1, 20, 1, "--batch-size", 4,
                   "--workers", 2, "--fixed-input", "HangAtLength", 5)
        part = self.part(20, *options, "--trial-timeout-seconds", 1, expected=3)
        self.assertEqual(part["stop_reason"], "trial_timeout")
        self.part(20 - self.trials(), *options)
        rows = [json.loads(line) for line in self.study("export").splitlines()]
        self.assertEqual([row["trial_id"] for row in rows], list(range(20)))
        self.assertEqual([row["trial_id"] for row in rows if row["status"] == "trial_timeout"],
                         [4])

    def test_a_trial_that_ends_right_behind_its_limit(self) -> None:
        # Nobody takes the progress rows when the last trial runs out of time. So the runner still
        # waits to write that trial's row when the trial ends by itself.
        options = ("--sampler", "grid", "--int-dim", "Length", 1, 2, 1, "--workers", 1,
                   "--fixed-input", "DelayAtLength", 2, "--fixed-input", "DelayAtLengthMs", 1500)
        reader, writer = os.pipe()
        process = subprocess.Popen(
            self.argv("--study-dir", self.folder, "--max-trials", 2, *options,
                      "--trial-timeout-seconds", 1, "--progress-fd", writer),
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, pass_fds=(writer,))
        try:
            with os.fdopen(reader, encoding="utf-8") as progress:
                while "trial_id" not in json.loads(progress.readline()):
                    pass
                # The runner has made the pipe refuse what has no room, for both ends of it.
                for size in (4096, 1):
                    with contextlib.suppress(BlockingIOError):
                        while True:
                            os.write(writer, b"\n" * size)
                printed, errors = process.communicate()
        finally:
            os.close(writer)
            process.kill()
            process.wait()
        self.assertEqual(process.returncode, 3, errors)
        self.assertEqual(json.loads(printed)["stop_reason"], "trial_timeout")
        rows = [json.loads(line) for line in self.study("export").splitlines()]
        self.assertEqual([row["trial_id"] for row in rows], [0, 1])
        self.assertEqual(rows[1]["status"], "trial_timeout")

    def test_a_trial_that_the_wall_limit_cuts_off_runs_again(self) -> None:
        options = ("--sampler", "grid", "--int-dim", "Length", 1, 20, 1, "--batch-size", 4,
                   "--workers", 2, "--fixed-input", "DelayAtLength", 5,
                   "--fixed-input", "DelayAtLengthMs", 3000)
        _, wanted = self.at_once(20, *options)
        part = self.part(20, *options, "--max-wall-seconds", 2, "--wall-grace-seconds", 0,
                         expected=3)
        self.assertEqual(part["stop_reason"], "deadline")
        self.assertNotIn("trial_timeout", self.study_file()["trials_by_status"])
        part = self.part(20 - self.trials(), *options)
        self.assertEqual(part["study_folder"]["first_id"], "4")
        self.assert_rows(self.study("export"), wanted)

    # ---- what the user reads ----

    def test_result_and_progress_name_the_files(self) -> None:
        options = (*ONCE, "--batch-size", 8, "--workers", 3)
        progress = self.root / "progress.jsonl"
        with progress.open("wb") as stream:
            part = self.part(40, *options, "--study-commit-seconds", 0,
                             "--progress-fd", stream.fileno(), pass_fds=(stream.fileno(),))
        lines = [json.loads(line) for line in progress.read_text().splitlines()]
        self.assertEqual([line["trial_id"] for line in lines if "trial_id" in line],
                         list(range(40)))
        commits = [line["study_commit"] for line in lines if "study_commit" in line]
        self.assertGreater(len(commits), 2)
        standing: set[str] = set()
        for commit in commits:
            standing |= names(commit["files_added"])
            standing -= set(commit["files_replaced"])
        self.assertEqual(standing, names(self.study_file()["files"]))
        self.assertEqual((commits[-1]["next_id"], commits[-1]["trials"]), ("40", "40"))

        about = part["study_folder"]
        self.assertEqual(about["study_id"], self.study_file()["study_id"])
        counts = ("first_id", "last_id", "first_proposed_id", "trials", "all_trials")
        self.assertEqual([about[name] for name in counts], ["0", "39", "0", "40", "40"])
        self.assertEqual((names(about["files_added"]), about["files_replaced"]), (standing, []))

        # The next part speaks of its own files and rows, and of the best trial of them all.
        state = self.study_file()["files"][-1]["name"]
        second = self.part(10, *options)
        about = second["study_folder"]
        self.assertEqual([about[name] for name in counts], ["40", "49", "40", "10", "50"])
        self.assertIn(state, about["files_replaced"])
        self.assertEqual([trial["trial_id"] for trial in second["trials"]], list(range(40, 50)))
        self.assertEqual(second["trials_completed"], 50)
        self.assertGreaterEqual(second["best_value"], part["best_value"])

    def test_a_part_needs_only_the_files_of_its_plan(self) -> None:
        options = (*ONCE, "--seed", 5, "--batch-size", 8, "--workers", 3)
        _, wanted = self.at_once(180, *options)
        for _ in range(20):
            self.part(4, *options, "--no-join")
        plan = self.told("plan", "--trials", 100)
        needed = names(plan["needed"])
        self.assertEqual({name.split("-")[0] for name in needed}, {"rows", "state", "tried"})
        joined = {name for join in plan["joins"] for name in join["files"]}
        self.assertGreaterEqual(len(joined), 16)
        self.assertLessEqual(joined, needed)
        self.assertEqual(plan["first_new_id"], "80")
        self.assertLess(len(needed), len(self.study_file()["files"]))

        # The part runs in a folder that holds nothing else.
        rest = self.folder
        self.folder = self.root / "elsewhere"
        self.folder.mkdir()
        for name in ("study.json", *needed):
            shutil.copy(rest / name, self.folder / name)
        _, commits = self.told_part(100, *options, "--keep-replaced")
        self.assert_within(plan, commits)
        self.assert_rows(self.study("export", "--from", 80),
                         b"".join(wanted.splitlines(keepends=True)[80:]))

        # With the files that it didn't need the study is whole.
        for path in rest.iterdir():
            if not (self.folder / path.name).exists():
                shutil.copy(path, self.folder / path.name)
        self.assertEqual(self.told("check")["missing"], [])
        self.assert_rows(self.study("export"), wanted)

    def assert_within(self, plan: dict, commits: list[dict]) -> None:
        """What a part has told of its commits stays below every bound of its plan."""
        most = {name: int(value) for name, value in plan["at_most"].items()}
        about = (self.folder / "study.json").stat().st_size
        self.assertLessEqual(len(commits), most["commits"])
        self.assertLessEqual(sum(len(commit["files_added"]) for commit in commits),
                             most["new_files"])
        written = 0
        for commit in commits:
            sizes = {entry["name"]: int(entry["bytes"]) for entry in commit["files_added"]}
            written += about + sum(sizes.values())
            # Rows don't count for each commit, and neither do points that were only joined.
            joined = any(name.endswith(".points") for name in commit["files_replaced"])
            state = sum(size for name, size in sizes.items() if name.startswith("state-"))
            points = sum(size for name, size in sizes.items() if name.startswith("tried-")
                         and not (joined and name.endswith(".points")))
            self.assertLessEqual(state, most["state_bytes"])
            self.assertLessEqual(about + state + points, most["each_commit_bytes"])
        self.assertLessEqual(written, most["written_bytes"])

    def test_a_plan_bounds_what_its_part_does(self) -> None:
        often = ("--study-commit-seconds", 0)
        small_files = ("--no-join", *often)
        one_by_one = ("--batch-size", 1, "--workers", 1)
        eight = ("--batch-size", 8, "--workers", 3)
        # Two batches of rows wait behind the first trial of the second part, and each row is long.
        values = [f"{owner}{name}" for owner in ("", "report.") for name in (
            "total_trades", "net_profit", "input_bars_processed", "script_bars_processed",
            "magnifier_sample_ticks_total")]
        values += [f"metrics.{name}" for name in (
            "all.num_trades", "all.net_profit", "longs.num_trades", "longs.net_profit",
            "shorts.num_trades", "shorts.net_profit", "equity.sharpe_monthly",
            "equity.sortino_monthly", "equity.max_equity_drawdown", "equity.open_pl")]
        slow = ("--sampler", "grid", "--int-dim", "Length", 1, 5000, 1, "--batch-size", 512,
                "--batch-lag", 1, "--workers", 8, "--fixed-input", "DelayAtLength", 1025,
                "--fixed-input", "DelayAtLengthMs", 1500,
                *(word for value in values for word in ("--record-metric", value)))
        # A space whose tried points are kept as numbers.
        large = ("--sampler", "tpe", "--candidate-policy", "without_replacement", *SWITCH,
                 "--int-dim", "Beta", 1, 10_000_000, 1, *SCORED)
        for name, options, first, how, trials in (
            ("a slow trial", slow, 1024, (), 1024),
            ("many due joins", (*GRID, *one_by_one), 200, small_files, 1),
            ("points as bits", (*ONCE, *eight), 4, (), 100),
            ("points as numbers", (*large, *one_by_one), 60, small_files, 100),
            ("rolling", (*TPE, *PRUNER, "--schedule", "rolling", "--workers", 3), 4, (), 100),
        ):
            with self.subTest(part=name):
                self.folder = self.root / name
                self.part(first, *options, *how)
                plan = self.told("plan", "--trials", trials, *often)
                _, commits = self.told_part(trials, *options, *often)
                self.assertGreaterEqual(len(commits), 1)
                self.assert_within(plan, commits)

    def test_a_row_file_that_is_gone_is_named(self) -> None:
        for _ in range(3):
            about = self.part(5, *GRID, "--no-join")["study_folder"]
            self.assertEqual(about["files_missing"], [])
        (self.folder / "rows-5-9.pfr").unlink()
        done = subprocess.run(self.argv("--study-dir", self.folder, "--max-trials", 5, *GRID),
                              capture_output=True, text=True, check=False)
        self.assertIn(done.returncode, (0, 2), done.stderr)
        result = json.loads(done.stdout)
        self.assertEqual(result["trials_completed"], 20)
        self.assertEqual(result["study_folder"]["files_missing"], ["rows-5-9.pfr"])
        told = "1 of 4 row files are not in the study folder, the first one is rows-5-9.pfr"
        self.assertEqual(done.stderr.count(told), 1, done.stderr)

    # ---- files that are kept elsewhere ----

    def fetch(self, store: Path, names_too) -> None:
        """Begins a folder with the study of `store` and these files of it."""
        self.folder.mkdir()
        for name in ("study.json", *names_too):
            shutil.copy(store / name, self.folder)

    def small_parts(self, options: tuple) -> None:
        """61 trials, each in a file of its own. The first files have 64 KiB together, so the plan
        joins them. The joined file is much smaller. With the others it is due once more."""
        for _ in range(61):
            self.part(1, *options, "--no-join")

    def test_a_join_waits_for_its_files(self) -> None:
        options = (*GRID, "--batch-size", 8, "--workers", 3)
        _, wanted = self.at_once(69, *options)
        self.small_parts(options)
        store = self.folder
        plan = self.told("plan", "--trials", 8)
        first = plan["joins"][0]["files"]
        joined = f"rows-0-{len(first) - 1}.pfr"
        needed = names(plan["needed"])
        for name, fetched in (("planned", needed), ("without the rows", needed - set(first))):
            with self.subTest(fetched=name):
                self.folder = self.root / name
                self.fetch(store, fetched)
                _, commits = self.told_part(8, *options)
                told = set().union(*(names(commit["files_added"]) for commit in commits))
                self.assertEqual(joined in told, name == "planned")
                rows = wanted.splitlines(keepends=True)
                self.assert_rows(self.study("export", "--from", 61), b"".join(rows[61:]))

                # A later plan names the join. Asked for it alone, the program names the file.
                due = self.told("plan", "--trials", 8)["joins"][0]["files"]
                self.assertEqual(due[0], joined if name == "planned" else first[0])
                missing = [name for name in due if not (self.folder / name).exists()]
                done = subprocess.run([NATIVE, "study", "join", self.folder],
                                      capture_output=True, text=True, check=False)
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertEqual(json.loads(done.stdout)["failure"]["code"],
                                 "hpo_study_file_missing")
                self.assertIn(missing[0], done.stderr)

                for entry in self.study_file()["files"]:
                    if not (self.folder / entry["name"]).exists():
                        shutil.copy(store / entry["name"], self.folder)
                self.study("join")
                self.assertLess(len(self.study_file()["files"]), 16)
                self.assert_whole()
                self.assert_rows(self.study("export"), wanted)

    def test_a_join_is_told_though_the_part_fails(self) -> None:
        options = (*GRID, "--batch-size", 8, "--workers", 3)
        self.small_parts(options)
        planned = {name for join in self.told("plan", "--trials", 8)["joins"]
                   for name in join["files"]}
        state = self.study_file()["files"][-1]["name"]
        damage(self.folder / state)
        part, commits = self.told_part(8, *options, expected=1)
        self.assertEqual(part["failure"]["code"], "hpo_study_file_damaged")
        # The joins were committed. Their files are gone, and whoever keeps them has to know.
        self.assertEqual(set(commits[0]["files_replaced"]), planned)
        standing: set[str] = set()
        for commit in commits:
            standing |= names(commit["files_added"])
            standing -= set(commit["files_replaced"])
        self.assertLessEqual(standing, set(os.listdir(self.folder)))

    def test_a_damaged_row_file_does_not_end_the_study(self) -> None:
        options = (*GRID, "--batch-size", 8, "--workers", 3)
        _, wanted = self.at_once(69, *options)
        self.small_parts(options)
        bad = "rows-60-60.pfr"
        damage(self.folder / bad)
        done = subprocess.run(
            self.argv("--study-dir", self.folder, "--max-trials", 8, "--study-commit-seconds", 0,
                      *options),
            capture_output=True, text=True, check=False)
        self.assertIn(done.returncode, (0, 2), done.stderr)
        self.assertEqual(json.loads(done.stdout)["trials_completed"], 69)
        self.assertEqual(done.stderr.count(f"a file of the study is damaged: {bad}"), 1,
                         done.stderr)
        self.assertIn(bad, names(self.study_file()["files"]))
        rows = wanted.splitlines(keepends=True)
        self.assert_rows(self.study("export", "--to", 59), b"".join(rows[:60]))
        suffix = self.study("export", "--from", 61)
        self.assert_rows(suffix, b"".join(rows[61:]))
        output = self.root / "recent.jsonl"
        output.write_bytes(suffix)
        alias = self.root / "linked.jsonl"
        os.link(output, alias)
        message = self.failed_export(alias, "hpo_study_file_damaged")
        self.assertIn(bad, message)
        self.assertTrue(alias.samefile(output))
        self.assert_rows(output.read_bytes(), suffix)

    def test_the_steps_for_files_that_are_kept_elsewhere(self) -> None:
        options = (*GRID, "--batch-size", 8, "--workers", 3)
        parts, trials = 20, 120
        _, wanted = self.at_once(61 + parts * trials, *options)
        self.small_parts(options)
        store = self.folder

        def take(entries: list[dict]) -> None:
            for entry in entries:
                try:
                    os.replace(self.folder / entry["name"], store / entry["name"])
                except FileNotFoundError:
                    pass  # it was taken already, or joined in the meantime

        for number in range(parts):
            self.folder = self.root / f"part-{number}"
            self.fetch(store, ())
            for name in names(self.told("plan", "--trials", trials)["needed"]):
                shutil.copy(store / name, self.folder)
            output = self.root / f"part-{number}.json"
            reader, writer = os.pipe()
            process = subprocess.Popen(
                self.argv("--study-dir", self.folder, "--max-trials", trials,
                          "--study-commit-seconds", 0, "--progress-fd", writer,
                          "--output", output, *options),
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, pass_fds=(writer,))
            os.close(writer)
            replaced: set[str] = set()
            with os.fdopen(reader, encoding="utf-8") as progress:
                for line in progress:
                    commit = json.loads(line).get("study_commit")
                    if commit:
                        take(commit["files_added"])
                        replaced |= set(commit["files_replaced"])
            _, errors = process.communicate()
            self.assertEqual(process.returncode, 0, f"part {number}: {errors!r}")
            about = json.loads(output.read_text())["study_folder"]
            take([entry for entry in about["files_added"] if not (store / entry["name"]).exists()])
            shutil.copy(self.folder / "study.json", store)
            for name in replaced | set(about["files_replaced"]):
                (store / name).unlink(missing_ok=True)

        self.folder = store
        self.assert_whole()
        self.assertLess(len(self.study_file()["files"]), 100)
        self.assert_rows(self.study("export"), wanted)

    def test_a_history_without_a_switch_is_said_to_grow(self) -> None:
        options = ("--sampler", "tpe", *UNCOUNTED)
        self.part(20, *options)
        self.assertEqual(self.study_file()["identity"]["sampler_settings"]["history_switch"],
                         "1000")
        self.assertIsNone(self.told("plan", "--trials", 1000)["state_grows"])
        self.folder = self.root / "never"
        self.part(20, *options, "--tpe-history-switch", "never")
        plan = self.told("plan", "--trials", 1000)
        self.assertGreater(int(plan["state_grows"]["bytes_after"]),
                           1000 * int(plan["state_grows"]["bytes_each_trial"]))

    def test_points_of_a_very_large_space_are_not_counted(self) -> None:
        part = self.part(5, "--sampler", "random", "--int-dim", "Beta", 1, 10000000, 1, *SCORED)
        self.assertIsNone(part["unique_candidates_attempted"])
        self.assertIn("100,000,000", part["study_folder"]["uncounted_reason"])

    # ---- refusals ----

    def test_a_run_with_other_settings_is_refused_by_name(self) -> None:
        def written(name: str, content) -> Path:
            path = self.root / name
            path.write_text(content if isinstance(content, str) else json.dumps(content))
            return path

        def facts(**members) -> tuple:
            return ("--syminfo", written(f"{'-'.join(members)}.json", members))

        bars = "timestamp,open,high,low,close,volume\n1700000000000,3,4,2,3,1\n"
        listed = self.write_candidates()
        other_list = written("other.jsonl", listed.read_text().replace('"Beta":1,', '"Beta":2,'))
        days = {"schema": "pineforge-symbol-calendar/v1", "symbol": "X:A", "source": "test",
                "sessions": [[1893594600000, 1893618000000]]}
        feeds = {"symbols": {"X:B": {"syminfo": {"tickerid": "X:B", "type": "crypto"},
                                     "feeds": {"1": str(written("b.csv", bars))}}}}
        finer = ("--aux-security-feed", written("finer.csv", bars),
                 "--aux-security-input-tf", "15S")
        older = self.root / "older.jsonl"
        self.result(*GRID, "--max-trials", 2, "--trials-file", older)

        # Each setting by itself. The schedule takes the two of its batches along.
        tpe = ("--sampler", "tpe", *SWITCH, *COUNTED)
        studies = {
            "grid": ((*GRID, "--seed", 11), [
                ("search_space", ("--int-dim", "More", 1, 2, 1), ('"More"',)),
                ("objective", ("--objective", "metrics.all.profit_factor"),
                 ("metrics.all.net_profit", "metrics.all.profit_factor")),
                ("direction", ("--direction", "minimize"), ('"maximize"', '"minimize"')),
                ("constraints", ("--constraint", "metrics.all.num_trades >= 5"), (">= 5",)),
                ("recorded_metrics", ("--record-metric", "metrics.all.num_trades"), ()),
                ("evaluation_policy", ("--division-by-zero", "ieee"), ('"reject"', '"ieee"')),
                ("evaluation_policy", ("--non-finite", "allow"), ('"reject"', '"allow"')),
                ("sampler", ("--sampler", "random"), ('"grid"', '"random"')),
                ("seed", ("--seed", 12), ('"11"', '"12"')),
                ("batch_size", ("--batch-size", 4), ('"1"', '"4"')),
                ("batch_lag", ("--batch-lag", 1), ('"0"', '"1"')),
                ("schedule", ("--schedule", "rolling"), ('"batches"', '"rolling"')),
                ("pruner", PRUNER, ('"none"', '"median"')),
                ("chart_bars", ("--ohlcv", self.write_bars("more.csv", 65)), ('"64"', '"65"')),
                ("input_timeframe", ("--input-tf", 5), ('"1"', '"5"')),
                ("script_timeframe", ("--script-tf", 15), ('"5"', '"15"')),
                ("chart_timezone", ("--chart-timezone", "Asia/Taipei"), ('"Asia/Taipei"',)),
                ("symbol_facts", facts(mintick=0.25), ("0.25",)),
                ("symbol_facts", facts(timezone="UTC"), ('"UTC"',)),
                ("symbol_facts", facts(sector="Energy"), ('"Energy"',)),
                ("symbol_facts", facts(currency_rates=[
                    {"from": "EUR", "to": "JPY", "times": [1700000000000], "rates": [160.25]}]),
                 ("160.25",)),
                ("session_calendar", ("--session-calendar", written("days.json", days)),
                 ("1893594600000",)),
                ("trade_start", ("--trade-start-ms", 7000), ("7000",)),
                ("finer_bars", finer, ('"15S"',)),
                ("fixed_inputs", ("--fixed-input", "Extra", 1), ("nothing", '"1"')),
                ("strategy_overrides", ("--strategy-override", "initial_capital", 5000),
                 ("nothing", '"5000"')),
                ("bar_magnifier", ("--bar-magnifier", "false"), ("true", "false")),
                ("bar_magnifier", ("--magnifier-samples", 7), ("6", "7")),
                ("bar_magnifier", ("--magnifier-distribution", "uniform"),
                 ('"triangle"', '"uniform"')),
                ("warm_start", ("--warm-start", older), (str(older),)),
            ]),
            "tpe": (tpe, [("candidate_policy", ("--candidate-policy", "without_replacement"),
                           ('"sampler_default"', '"without_replacement"'))] + [
                ("sampler_settings", (f"--tpe-{name}", value), (name.replace("-", "_"),))
                for name, value in (
                    ("startup-trials", 11), ("ei-candidates", 23), ("gamma-fraction", 0.2),
                    ("gamma-cap", 24), ("prior-weight", 2), ("constant-liar", "false"),
                    ("history-switch", 999), ("scale-ei-candidates", 7),
                    ("bad-reservoir-size", 447))]),
            # Feeds of other symbols need the chart's own bars as input.
            "sobol": ((*SOBOL, "--script-tf", 1), [
                ("sampler_settings", ("--sobol-scramble", "none"), ('"digital_shift"', '"none"')),
                ("symbol_feeds", ("--symbol-feeds", written("feeds.json", feeds)), ('"X:B"',)),
            ]),
            "candidates": (("--sampler", "candidates", "--candidates", listed, *COUNTED), [
                ("candidate_list", ("--candidates", other_list), ("sha256",))]),
            # The last one, since a study without a window doesn't mention any.
            "window": ((*GRID, "--strategy", WINDOWED, "--window-start-ms", 1700000600000,
                        "--window-end-ms", 1700003000000), [
                ("window", ("--window-start-ms", 1700000660000),
                 ("window.start_ms", "1700000600000", "1700000660000")),
                ("window", ("--window-end-ms", 1700003060000),
                 ("window.end_ms", "1700003000000", "1700003060000")),
            ]),
        }
        covered = set()
        if self.return_blocks():
            studies["grid"][1].append(("pbo_blocks", ("--pbo-blocks", 2), ('"0"', '"2"')))
        else:
            covered.add("pbo_blocks")
        for name, (options, changes) in studies.items():
            self.folder = self.root / f"study-{name}"
            self.part(5, *options)
            before = (self.folder / "study.json").read_bytes()
            for member, change, values in changes:
                with self.subTest(study=name, member=member, change=change[0]):
                    expected = {member}
                    if member == "schedule":
                        expected |= {"batch_lag", "batch_size"}
                    args, message = self.refused(
                        "hpo_study_identity_mismatch", "--study-dir", self.folder,
                        "--max-trials", 5, *options, *change, exit_code=4)
                    self.assertEqual(args, {"member": min(expected)})
                    different = {line.split(":")[0].split(".")[0].strip()
                                 for line in message.splitlines() if line.startswith("  ")}
                    if member != "warm_start":  # that one has a message of its own
                        self.assertEqual(different, expected, message)
                    for value in values:
                        self.assertIn(value, message)
                    covered.add(member)
            with self.subTest(study=name):
                self.assertEqual((self.folder / "study.json").read_bytes(), before)
        # Whoever adds a member adds a line above.
        self.assertEqual(covered, set(self.study_file()["identity"]))

    def test_another_build_of_the_strategy_has_to_be_accepted(self) -> None:
        self.part(5, *GRID, "--artifact-key", "first")
        second = (*GRID, "--artifact-key", "second")
        args, message = self.refused("hpo_study_identity_mismatch", "--study-dir", self.folder,
                                     "--max-trials", 5, *second, exit_code=4)
        self.assertEqual(args, {"member": "strategy"})
        self.assertIn("--accept-new-strategy", message)
        about = self.part(5, *second, "--accept-new-strategy")["study_folder"]
        self.assertEqual((about["exact"], about["inexact_from"]), (False, "5"))
        self.assertEqual([(item["artifact_key"], item["from_id"])
                          for item in self.study_file()["strategies"]],
                         [("first", "0"), ("second", "5")])

    def test_the_version_that_made_each_trial_is_named(self) -> None:
        def versions() -> list[tuple]:
            return [(item["pineforge_hpo_version"], item["from_id"])
                    for item in self.study_file()["strategies"]]

        first = (*GRID, "--artifact-key", "first")
        version = self.part(5, *first)["pineforge_hpo_version"]
        self.part(5, *first)
        self.assertEqual(versions(), [(version, "0")])
        self.rewrite(f'"pineforge_hpo_version":"{version}"', '"pineforge_hpo_version":"1.99.0"')
        about = self.part(5, *first)["study_folder"]
        self.assertEqual(versions(), [("1.99.0", "0"), (version, "10")])
        # Another version alone isn't another strategy.
        self.assertEqual((about["exact"], about["inexact_from"]), (True, None))
        second = (*GRID, "--artifact-key", "second", "--accept-new-strategy")
        about = self.part(5, *second)["study_folder"]
        self.assertEqual((about["exact"], about["inexact_from"]), (False, "15"))

    def test_a_folder_takes_one_run_at_a_time(self) -> None:
        self.part(5, *GRID)
        holder = os.open(self.folder, os.O_RDONLY)
        try:
            fcntl.flock(holder, fcntl.LOCK_EX)
            _, message = self.refused("hpo_study_locked", "--study-dir", self.folder,
                                      "--max-trials", 5, *GRID)
            self.assertIn(str(self.folder), message)
            # A lock that ends within a second is waited for: a part that was killed can leave one
            # for a moment.
            waiting = subprocess.Popen(
                self.argv("--study-dir", self.folder, "--max-trials", 5, *GRID),
                stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            time.sleep(0.2)
        finally:
            os.close(holder)
        _, errors = waiting.communicate()
        self.assertIn(waiting.returncode, (0, 2), errors)
        self.part(5, *GRID)
        self.assertEqual(self.trials(), 15)

    def test_a_killed_part_gives_the_folder_back(self) -> None:
        # What it has split off for its runs can outlive it, here for longer than it would by
        # itself.
        options = (*GRID, *SLOW)
        part = subprocess.Popen(
            self.argv("--study-dir", self.folder, "--max-trials", 8000, *options),
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            while not (self.folder / "study.json").exists():
                self.assertIsNone(part.poll(), "the part has ended")
                time.sleep(0.01)
            helpers = children_of(part.pid)
            if OWN_PROCESSES:
                self.assertEqual(len(helpers), 1)
            for helper in helpers:
                os.kill(helper, signal.SIGSTOP)
        finally:
            part.kill()
            part.wait()
        try:
            self.part(5, *options)
        finally:
            for helper in helpers:
                os.kill(helper, signal.SIGCONT)

    def test_an_output_never_takes_a_file_of_the_study(self) -> None:
        self.part(20, *ONCE)
        before = {path.name: path.read_bytes() for path in self.folder.iterdir()}
        rows = self.study("export")
        link, hard = self.root / "link.json", self.root / "hard.json"
        link.symlink_to(self.folder / "study.json")
        os.link(self.folder / "study.json", hard)
        names_of_ours = [self.folder / name for name in before]
        for path in (*names_of_ours, self.folder / "rows-20-24.pfr", self.folder / "study.json.tmp",
                     link, hard):
            for option in ("--output", "--trials-file", "--scheduler-stats"):
                with self.subTest(option=option, file=path.name):
                    _, message = self.refused("hpo_cli_usage", "--study-dir", self.folder,
                                              "--max-trials", 5, *ONCE, option, path)
                    self.assertIn(f"{option} must not name a file of the study itself", message)
            with self.subTest(option="export", file=path.name):
                done = subprocess.run([str(NATIVE), "study", "export", str(self.folder), "--output",
                                       str(path)], capture_output=True, text=True, check=False)
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn("--output must not name a file of the study itself", done.stderr)
        self.assertEqual({path.name: path.read_bytes() for path in self.folder.iterdir()}, before)
        # Other names do in the same folder, and where there is no study an output stays as it is.
        inside = self.folder / "export.jsonl"
        self.study("export", "--output", inside)
        self.assertEqual(inside.read_bytes(), rows)
        done = subprocess.run([str(NATIVE), "study", "export", str(self.root), "--output",
                               str(inside)], capture_output=True, check=False)
        self.assertEqual(done.returncode, 1)
        self.assertEqual(inside.read_bytes(), rows)
        self.part(5, *ONCE, "--output", self.folder / "result.json")
        self.assertEqual(json.loads((self.folder / "result.json").read_text())["trials_completed"],
                         25)

    def failed_export(self, output: Path, code: str, *, preexec_fn=None) -> str:
        before = set(self.root.rglob("*"))
        done = subprocess.run([NATIVE, "study", "export", self.folder, "--output", output],
                              cwd=self.root, capture_output=True, text=True,
                              preexec_fn=preexec_fn)
        self.assertEqual(done.returncode, 1, done.stderr)
        self.assertEqual(json.loads(done.stdout)["failure"]["code"], code, done.stderr)
        self.assertEqual(set(self.root.rglob("*")), before)
        return done.stderr

    def test_archived_rows_leave_the_previous_export_intact(self) -> None:
        _, wanted = self.at_once(10, *GRID)
        rows = wanted.splitlines(keepends=True)
        self.assertEqual(len(rows), 10)
        self.part(5, *GRID)
        output = self.root / "trials.jsonl"
        self.study("export", "--output", output)
        previous = output.read_bytes()
        self.assert_rows(previous, b"".join(rows[:5]))

        store = self.folder
        needed = names(self.told("plan", "--trials", 5)["needed"])
        self.folder = self.root / "resumed"
        self.fetch(store, needed)
        self.part(5, *GRID)
        archived = "rows-0-4.pfr"
        self.assertEqual(self.told("check")["missing"], [archived])
        self.assert_rows(self.study("export", "--from", 5), b"".join(rows[5:]))
        message = self.failed_export(output, "hpo_study_file_missing")
        self.assertIn(archived, message)
        self.assert_rows(output.read_bytes(), previous)
        self.failed_export(self.root / "new.jsonl", "hpo_study_file_missing")
        duplicate = self.root / "linked.jsonl"
        duplicate.write_bytes(previous)
        alias = self.root / "alias.jsonl"
        os.link(duplicate, alias)
        message = self.failed_export(alias, "hpo_study_file_missing")
        self.assertIn(archived, message)
        self.assertTrue(duplicate.samefile(alias))
        self.assert_rows(duplicate.read_bytes(), previous)

        shutil.copy(store / archived, self.folder)
        self.study("export", "--output", output)
        self.assert_rows(output.read_bytes(), wanted)

    def test_a_write_failure_leaves_the_previous_export_intact(self) -> None:
        self.part(10, *GRID)
        wanted = self.study("export")
        output = self.root / "trials.jsonl"
        self.study("export", "--to", 4, "--output", output)
        previous = output.read_bytes()
        self.assertEqual(len(previous.splitlines()), 5)
        self.assertGreater(len(wanted), len(previous) + 1)

        link = self.root / "latest"
        link.symlink_to(output.name)
        duplicate = self.root / "linked.jsonl"
        duplicate.write_bytes(previous)
        hard = self.root / "alias.jsonl"
        os.link(duplicate, hard)
        for path, handler in ((output, signal.SIG_IGN), (output, signal.SIG_DFL),
                              (link, signal.SIG_DFL), (hard, signal.SIG_DFL)):
            with self.subTest(path=path.name, handler=handler):
                def limit_writes() -> None:
                    signal.signal(signal.SIGXFSZ, handler)
                    _, maximum = resource.getrlimit(resource.RLIMIT_FSIZE)
                    resource.setrlimit(resource.RLIMIT_FSIZE, (len(wanted) - 1, maximum))

                message = self.failed_export(path, "hpo_output_io_failed", preexec_fn=limit_writes)
                self.assertNotIn("in place", message)
                self.assertTrue(link.is_symlink())
                self.assert_rows(output.read_bytes(), previous)
                self.assertTrue(hard.samefile(duplicate))
                self.assert_rows(hard.read_bytes(), previous)
        self.study("export", "--output", output)
        self.assert_rows(output.read_bytes(), wanted)

    def test_export_respects_the_destination(self) -> None:
        self.part(5, *GRID)
        wanted = self.study("export")
        output = self.root / "trials.jsonl"
        neighbor = self.root / "trials.jsonl.tmp"
        neighbor.write_bytes(b"another file")
        subprocess.run([NATIVE, "study", "export", self.folder, "--to", "1", "--output", output],
                       umask=0o027, check=True)
        self.assertEqual(output.stat().st_mode & 0o777, 0o640)
        previous = output.read_bytes()
        self.assert_rows(previous, b"".join(wanted.splitlines(keepends=True)[:2]))
        output.chmod(0o444)
        self.failed_export(output, "hpo_output_io_failed")
        self.failed_export(self.root, "hpo_output_io_failed")
        self.assert_rows(output.read_bytes(), previous)
        output.chmod(0o600)
        self.study("export", "--output", output)
        self.assert_rows(output.read_bytes(), wanted)
        self.assertEqual(output.stat().st_mode & 0o777, 0o600)
        self.assertEqual(neighbor.read_bytes(), b"another file")

    def refresh_export(self, output: Path, wanted: bytes, *options: str) -> str:
        before = set(self.root.rglob("*"))
        done = subprocess.run([NATIVE, "study", "export", self.folder, "--output", output, *options],
                              cwd=self.root, capture_output=True, text=True)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(done.stdout, "")
        self.assert_rows(output.read_bytes(), wanted)
        self.assertEqual(set(self.root.rglob("*")), before)
        return done.stderr

    def test_export_follows_a_relative_symbolic_link(self) -> None:
        self.part(5, *GRID)
        wanted = self.study("export")
        reports = self.root / "reports"
        reports.mkdir()
        target = reports / "trials.jsonl"
        previous = self.study("export", "--to", 1)
        self.assertNotEqual(previous, wanted)
        target.write_bytes(previous)
        neighbor = self.root / target.name
        neighbor.write_bytes(previous)
        link = reports / "latest"
        link.symlink_to(target.name)
        with target.open("rb") as original:
            message = self.refresh_export(link, wanted)
            self.assert_rows(original.read(), previous)
        self.assertTrue(link.is_symlink())
        self.assertEqual(os.readlink(link), target.name)
        self.assert_rows(target.read_bytes(), wanted)
        self.assert_rows(neighbor.read_bytes(), previous)
        self.assertEqual(message, "")

    def test_export_creates_the_destination_of_a_symbolic_link(self) -> None:
        self.part(5, *GRID)
        wanted = self.study("export")
        reports = self.root / "reports"
        reports.mkdir()
        target = reports / "trials.jsonl"
        link = self.root / "latest"
        link.symlink_to(target.relative_to(self.root))
        before = set(self.root.rglob("*"))
        self.assertFalse(target.exists())
        self.study("export", "--output", link)
        self.assertEqual(set(self.root.rglob("*")), before | {target})
        self.assertTrue(link.is_symlink())
        self.assert_rows(target.read_bytes(), wanted)

    def test_export_refuses_a_link_to_a_future_study_file(self) -> None:
        self.part(5, *GRID)
        future = self.folder / "rows-5-9.pfr"
        link = self.root / "future"
        link.symlink_to(future.relative_to(self.root))
        self.assertFalse(future.exists())
        message = self.failed_export(link, "hpo_cli_usage")
        self.assertIn("--output must not name a file of the study itself", message)
        self.assertTrue(link.is_symlink())
        self.assertFalse(future.exists())

    def assert_in_place_warning(self, message: str) -> None:
        self.assertEqual(len(message.splitlines()), 1, message)
        self.assertRegex(message, r"(?i)interrupt|stop|break|fail")
        self.assertRegex(message, r"(?i)half[- ]written|partial|partly written|incomplete")

    def test_export_updates_both_hard_links(self) -> None:
        self.part(10, *GRID)
        wanted = self.study("export", "--to", 4)
        output = self.root / "trials.jsonl"
        self.study("export", "--output", output)
        self.assertGreater(output.stat().st_size, len(wanted))
        hard = self.root / "hard"
        os.link(output, hard)
        with output.open("rb") as original:
            message = self.refresh_export(hard, wanted, "--to", "4")
            self.assert_rows(original.read(), wanted)
        self.assertTrue(hard.samefile(output))
        self.assert_rows(output.read_bytes(), wanted)
        self.assert_in_place_warning(message)

    def test_export_updates_a_writable_file_in_a_read_only_directory(self) -> None:
        self.part(5, *GRID)
        wanted = self.study("export")
        reports = self.root / "reports"
        reports.mkdir()
        output = reports / "trials.jsonl"
        output.write_bytes(self.study("export", "--to", 1))
        reports.chmod(0o555)
        try:
            self.assertFalse(os.access(reports, os.W_OK), "run as an unprivileged user")
            self.assertTrue(os.access(output, os.W_OK))
            with output.open("rb") as original:
                message = self.refresh_export(output, wanted)
                self.assert_rows(original.read(), wanted)
            self.assert_in_place_warning(message)
        finally:
            reports.chmod(0o700)

    def test_export_writes_to_a_pipe_without_replacing_it(self) -> None:
        self.part(1, *GRID)
        wanted = self.study("export")
        self.assertEqual(len(wanted.splitlines()), 1)
        pipe = self.root / "pipe"
        os.mkfifo(pipe)
        with os.fdopen(os.open(pipe, os.O_RDONLY | os.O_NONBLOCK), "rb") as reader:
            subprocess.run([NATIVE, "study", "export", self.folder, "--output", pipe],
                           check=True)
            self.assertTrue(pipe.is_fifo())
            self.assert_rows(reader.read(), wanted)

    def test_a_needed_file_is_named_before_the_first_trial(self) -> None:
        self.part(20, *ONCE)
        rows = self.root / "never.jsonl"
        needed = names(self.told("plan", "--trials", 5)["needed"])
        self.assertEqual({name.split("-")[0] for name in needed}, {"state", "tried"})
        for name in sorted(needed):
            path = self.folder / name
            whole = path.read_bytes()
            for code, content in (
                ("hpo_study_file_missing", None),
                ("hpo_study_file_damaged", whole[:-1] + bytes([whole[-1] ^ 1])),
            ):
                with self.subTest(file=name, code=code):
                    path.unlink(missing_ok=True)
                    if content is not None:
                        path.write_bytes(content)
                    _, message = self.refused(code, "--study-dir", self.folder,
                                              "--max-trials", 5, *ONCE, "--trials-file", rows)
                    self.assertIn(name, message)
                    self.assertFalse(rows.exists())
            path.write_bytes(whole)
        self.part(5, *ONCE)

    def test_options_that_do_not_fit_together(self) -> None:
        for option in (("--study-commit-seconds", 5), ("--keep-replaced",), ("--no-join",),
                       ("--accept-new-strategy",)):
            with self.subTest(option=option[0]):
                _, message = self.refused("hpo_cli_usage", *GRID, "--max-trials", 5, *option)
                self.assertIn(option[0] + " requires --study-dir", message)
        args, message = self.refused(
            "hpo_study_spec_invalid", "--study-dir", self.folder, "--max-trials", 5,
            "--sampler", "dlib_global", *UNCOUNTED)
        self.assertEqual(args, {"reason": "sampler"})
        self.assertIn("the library gives no way to take its model out and put it back", message)
        self.assertFalse(self.folder.exists())


if __name__ == "__main__":
    unittest.main()
