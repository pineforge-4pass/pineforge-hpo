#!/usr/bin/env python3
"""What the engine warns of in the runs of a study: the screen has it at once, and the result, the
study's folder and `study info` count the trials that had it.

Usage: test_engine_warnings.py NATIVE STRATEGY [unittest arguments].
STRATEGY is the test strategy of walk-forward. It warns of what its input Warn has.
"""

from __future__ import annotations

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


NATIVE = Path(sys.argv.pop(1)).resolve()
STRATEGY = Path(sys.argv.pop(1)).resolve()

LENGTHS = (1, 2, 3, 4)  # those of the trials 0 to 3
MISSING = {
    "code": "request_bars_not_loaded",
    "args": {"hint": "Hand \"1\" in, or a finer one.", "input_tf": "240", "requested_tf": "1",
             "sec_id": 0},
}
DEFAULTS = {
    "code": "symbol_facts_by_default",
    "args": {"facts": {"mintick": 0.01, "session": "24x7"}, "hint": "Give them."},
}
# With such hours every figure of a run can be wrong.
CUT = {
    "code": "session_cut_at_midnight",
    "args": {"hint": "Each half counts as a day.", "session": "1500-0000,0000-0500",
             "write": "1500-0500"},
}
UNAVAILABLE = {"code": "run_warnings_unavailable", "args": {}}
SAID = {
    "request_bars_not_loaded":
        "warning: request_bars_not_loaded: Hand \"1\" in, or a finer one. "
        "(input_tf: 240, requested_tf: 1, sec_id: 0)",
    "symbol_facts_by_default":
        "warning: symbol_facts_by_default: Give them. "
        "(facts: {\"mintick\":0.01,\"session\":\"24x7\"})",
}
CUT_SAID = ("warning: session_cut_at_midnight: Each half counts as a day. "
            "(session: 1500-0000,0000-0500, write: 1500-0500)")


def told(*warnings) -> tuple:
    """The input with a list as the engine writes it: sorted names and no blanks."""
    text = json.dumps(warnings, separators=(",", ":"), sort_keys=True)
    return ("--fixed-input", "Warn", text)


def entry(warning, trials, first, best, args=None) -> dict:
    return {"code": warning["code"], "trials": trials, "first_trial_id": first,
            "best_trial": best, "args": args or [warning["args"]]}


class EngineWarningsTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_engine_warnings_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.bars = self.root / "bars.csv"
        rows = ["timestamp,open,high,low,close,volume"]
        price = 48
        for index, close in enumerate((64, 80, 112, 96, 64, 48) * 5):
            high, low = max(price, close), min(price, close)
            rows.append(f"{1704067200000 + index * 14400000},{price},{high},{low},{close},1")
            price = close
        self.bars.write_text("\n".join(rows) + "\n", encoding="utf-8")
        self.plain, said = self.search()
        self.assertEqual(said, [])
        self.assertNotIn("engine_warnings", self.plain)
        self.best = self.plain["best_trial_id"]
        self.assertGreater(self.plain["best_value"], 0)

    def search(self, *options) -> tuple[dict, list[str]]:
        """A result, and what the runner says on standard error."""
        done = subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", STRATEGY, "--ohlcv", self.bars,
                "--objective", "metrics.all.net_profit", "--sampler", "grid",
                "--int-dim", "Length", LENGTHS[0], LENGTHS[-1], 1,
                "--input-tf", 240, "--script-tf", 240, "--workers", 2, *options)],
            capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, 0, done.stderr)
        own = "pineforge-hpo-native: "
        lines = done.stderr.splitlines()
        self.assertTrue(all(line.startswith(own) for line in lines), done.stderr)
        return json.loads(done.stdout), [line.removeprefix(own) for line in lines]

    def test_each_warning_is_said_once_and_counted(self) -> None:
        result, said = self.search(*told(DEFAULTS, MISSING))
        self.assertEqual(
            result["engine_warnings"],
            [entry(MISSING, 4, 0, True), entry(DEFAULTS, 4, 0, True)])
        self.assertEqual(sorted(said[:-1]), sorted(SAID.values()))
        self.assertEqual(
            said[-1],
            "the best trial and 3 others of 4 ran with what the engine warns of: "
            "request_bars_not_loaded, symbol_facts_by_default")
        # No value moves, and no choice.
        for name in ("trials", "best_trial_id", "best_value", "stop_reason"):
            self.assertEqual(result[name], self.plain[name], name)

    def test_the_best_trial_is_named_where_it_has_one(self) -> None:
        other = next(trial for trial in range(4) if trial != self.best)
        for trial, words in ((self.best, "the best trial"), (other, "1 of 4 trials")):
            with self.subTest(trial=trial):
                only = ("--fixed-input", "WarnLength", LENGTHS[trial])
                result, said = self.search(*told(MISSING), *only)
                self.assertEqual(result["engine_warnings"],
                                 [entry(MISSING, 1, trial, trial == self.best)])
                self.assertEqual(said, [
                    SAID["request_bars_not_loaded"],
                    words + " ran with what the engine warns of: request_bars_not_loaded"])

    def test_a_warning_against_all_figures_is_read_first(self) -> None:
        # Another symbol can have such hours, too, and the chart's are told once more.
        other = {**CUT, "args": {**CUT["args"], "hint": "So does each half there."}}
        result, said = self.search(*told(MISSING, CUT, other, CUT))
        self.assertEqual(list(result)[:2], ["schema_version", "read_first"])
        self.assertEqual(result["read_first"],
                         ["Each half counts as a day.", "So does each half there."])
        # For the rest it is a warning like every other one.
        self.assertEqual(result["engine_warnings"], [
            entry(MISSING, 4, 0, True),
            entry(CUT, 4, 0, True, [CUT["args"], other["args"], CUT["args"]])])
        self.assertIn(CUT_SAID, said)
        for name in ("trials", "best_trial_id", "best_value"):
            self.assertEqual(result[name], self.plain[name], name)
        without, _ = self.search(*told(MISSING))
        self.assertNotIn("read_first", without)
        # One trial of an earlier part had it, and the study's best trial stands beside that.
        parts = (*told(CUT), "--fixed-input", "WarnLength", LENGTHS[0],
                 "--study-dir", self.root / "study", "--max-trials", 2)
        self.search(*parts)
        result, said = self.search(*parts)
        self.assertEqual(result["read_first"], ["Each half counts as a day."])
        self.assertNotIn(CUT_SAID, said)

    def test_a_long_list_keeps_the_first_ones_of_each_code(self) -> None:
        many = [{"code": "a_bar", "args": {"text": f"\"]}},{{ {number}"}} for number in range(1500)]
        result, said = self.search(*told(*many[:9], MISSING, *many[9:]))
        first, last = result["engine_warnings"]
        self.assertEqual(first, entry(many[0], 4, 0, True,
                                      [warning["args"] for warning in many[:8]]))
        self.assertEqual(last, entry(MISSING, 4, 0, True))
        self.assertEqual(len(said), 8 + 1 + 1)

    def test_a_list_that_nobody_can_read_is_no_empty_one(self) -> None:
        for text in ("[{]", "[{\"args\":{}}]", "[{\"args\":7,\"code\":\"a\"}]",
                     json.dumps([UNAVAILABLE])):
            with self.subTest(text=text):
                result, _ = self.search("--fixed-input", "Warn", text)
                self.assertEqual(result["engine_warnings"], [entry(UNAVAILABLE, 4, 0, True)])

    def test_a_study_in_parts_counts_them_as_one_made_at_once(self) -> None:
        # The better trial comes in the second part, so the first one has another best trial.
        warn = (*told(MISSING), "--fixed-input", "WarnLength", LENGTHS[self.best])
        whole, _ = self.search(*warn)
        folder = ("--study-dir", self.root / "study")
        for part in range(4):
            result, said = self.search(*warn, *folder, "--max-trials", 1)
            had_one = part >= self.best
            self.assertEqual(said[:-1] if had_one else said,
                             [SAID["request_bars_not_loaded"]] if part == self.best else [])
            self.assertEqual("engine_warnings" in result, had_one)
        self.assertEqual(result["engine_warnings"], whole["engine_warnings"])
        self.assertEqual(said[-1], "the best trial ran with what the engine warns of: "
                                   "request_bars_not_loaded")
        info = json.loads(subprocess.run(
            [str(NATIVE), "study", "info", str(folder[1])],
            capture_output=True, text=True, check=True).stdout)
        self.assertEqual(info["engine_warnings"], [entry(MISSING, "1", str(self.best), True)])


if __name__ == "__main__":
    unittest.main()
