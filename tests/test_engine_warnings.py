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
            self.last_bar = 1704067200000 + index * 14400000
            rows.append(f"{self.last_bar},{price},{high},{low},{close},1")
            price = close
        self.bars.write_text("\n".join(rows) + "\n", encoding="utf-8")
        self.plain, said = self.search()
        self.assertEqual(said, [])
        self.assertNotIn("engine_warnings", self.plain)
        self.best = self.plain["best_trial_id"]
        self.assertGreater(self.plain["best_value"], 0)

    def search(self, *options, expected=0, script_tf=240,
               objective="metrics.all.net_profit") -> tuple[dict, list[str]]:
        """A result, and what the runner says on standard error."""
        done = subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", STRATEGY, "--ohlcv", self.bars,
                "--objective", objective, "--sampler", "grid",
                "--int-dim", "Length", LENGTHS[0], LENGTHS[-1], 1,
                "--input-tf", 240, "--script-tf", script_tf, "--workers", 2, *options)],
            capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, expected, done.stderr)
        own = "pineforge-hpo-native: "
        lines = done.stderr.splitlines()
        self.assertTrue(all(line.startswith(own) for line in lines), done.stderr)
        return json.loads(done.stdout), [line.removeprefix(own) for line in lines]

    def test_every_trial_failed_with_the_same_chart_error(self) -> None:
        for mode in ("all", "none"):
            with self.subTest(mode=mode):
                result, said = self.search("--trials-out", mode, script_tf="12h", expected=2)
                self.assertFalse(result["ok"])
                self.assertIsNone(result["best_trial_id"])
                self.assertEqual(result["trials_completed"], len(LENGTHS))
                if mode == "all":
                    self.assertEqual({trial["status"] for trial in result["trials"]},
                                     {"engine_error"})
                else:
                    self.assertEqual(result["trials"], [])
                    self.assertEqual(result["summary"]["counts_by_status"],
                                     {"engine_error": len(LENGTHS)})
                self.assertEqual(len(said), 1, said)
                self.assertIn("no 12h chart", said[0].lower())
                self.assertRegex(said[0], rf"\b{len(LENGTHS)}\b")

    def test_the_most_common_error_counts_only_its_own_trials(self) -> None:
        result, said = self.search("--fixed-input", "FailRun", f"train:{self.last_bar}",
                                   "--fixed-input", "FailLength", LENGTHS[0],
                                   "--trials-out", "none", script_tf="12h", expected=2)
        self.assertEqual(result["summary"]["counts_by_status"], {"engine_error": len(LENGTHS)})
        self.assertEqual(len(said), 1, said)
        self.assertIn("no 12h chart", said[0].lower())
        self.assertRegex(said[0], rf"\b{len(LENGTHS) - 1}\b")

    def test_scored_trials_that_miss_the_constraint(self) -> None:
        result, said = self.search("--constraint", "metrics.all.num_trades >= 100",
                                   "--trials-out", "none", expected=2)
        self.assertFalse(result["ok"])
        self.assertIsNone(result["best_value"])
        self.assertEqual(result["summary"]["counts_by_status"],
                         {"constraint_violation": len(LENGTHS)})
        self.assertEqual(len(said), 1, said)
        self.assertRegex(said[0], r"(?i)\bconstraints?\b")
        self.assertRegex(said[0], rf"\b{len(LENGTHS)}\b")

    def test_no_trial_traded_after_a_late_start(self) -> None:
        for mode in ("all", "none"):
            with self.subTest(mode=mode):
                result, said = self.search("--trade-start-ms", 1706745600000,
                                           "--trials-out", mode, "--best-k", 1)
                self.assertTrue(result["ok"])
                self.assertEqual(result["best_trial_id"], 0)
                self.assertEqual(result["best_value"], 0)
                self.assertEqual(result["trials_completed"], len(LENGTHS))
                if mode == "all":
                    self.assertEqual([trial["total_trades"] for trial in result["trials"]],
                                     [0] * len(LENGTHS))
                self.assertEqual(len(said), 1, said)
                self.assertRegex(said[0], r"(?i)\btrad(?:e[ds]?|ing)\b")
                self.assertRegex(said[0], r"(?i)\b(no|none|not|never|without|zero|0)\b")

    def test_a_trade_outside_the_retained_winner_counts(self) -> None:
        self.assertTrue(any(trial["total_trades"] for trial in self.plain["trials"]))
        result, said = self.search("--direction", "minimize", "--trials-out", "best-k",
                                   "--best-k", 1, objective="metrics.equity.max_equity_drawdown")
        self.assertEqual(result["trials_completed"], len(LENGTHS))
        self.assertEqual([trial["total_trades"] for trial in result["trials"]], [0])
        self.assertEqual(said, [])

    def test_trades_in_scored_but_infeasible_trials_count(self) -> None:
        result, said = self.search("--constraint", "metrics.all.num_trades < 1",
                                   "--trials-out", "none", "--best-k", 1)
        self.assertEqual(result["summary"]["counts_by_status"],
                         {"ok": 1, "constraint_violation": len(LENGTHS) - 1})
        self.assertEqual(result["best_value"], 0)
        self.assertEqual(said, [])

    def test_new_trials_alone_do_not_describe_a_warm_start(self) -> None:
        earlier, _ = self.search("--max-trials", 2)
        self.assertTrue(any(row["total_trades"] for row in earlier["trials"]))
        parent = self.root / "earlier.json"
        parent.write_text(json.dumps(earlier), encoding="utf-8")
        refused, notice = self.search("--warm-start", parent, "--max-trials", 2,
                                      "--trade-start-ms", 1706745600000, expected=4)
        self.assertEqual(refused["failure"]["code"], "hpo_warm_start_rejected")
        self.assertIn("trade_start", " ".join(notice))
        # A legacy result carries the trials, but not the date used to score them.
        self.assertIn("trade_start", earlier.pop("scoring_identity"))
        parent.write_text(json.dumps(earlier), encoding="utf-8")
        result, said = self.search("--warm-start", parent, "--max-trials", 2,
                                   "--trade-start-ms", 1706745600000)
        self.assertTrue(result["full_parameter_coverage"])
        self.assertEqual([row["total_trades"] for row in result["trials"]], [0, 0])
        self.assertEqual(result["best_trial_id"], earlier["best_trial_id"])
        self.assertEqual(len(said), 2, said)
        self.assertEqual(said[0], "the older trials don't say which prices, timeframe and inputs were used")
        self.assertIn(f"best trial {earlier['best_trial_id']} from an earlier part", said[1])
        self.assertIn("best new trial 2: score 0", said[1])

    def test_warm_start_names_warnings_of_the_winning_trial_on_a_tie(self) -> None:
        parent = self.root / "parent.json"
        for trial in (0, 2):
            with self.subTest(warning_on=trial):
                options = (*told(MISSING), "--fixed-input", "WarnLength", LENGTHS[trial],
                           "--max-trials", 2, "--trade-start-ms", 1706745600000)
                earlier, _ = self.search(*options)
                parent.write_text(json.dumps(earlier), encoding="utf-8")
                result, said = self.search(*options, "--warm-start", parent)
                self.assertEqual((result["best_trial_id"], result["best_value"]), (0, 0))
                self.assertEqual(result["engine_warnings"], [entry(MISSING, 1, trial, trial == 0)])
                who = "the best trial" if trial == 0 else "1 of 4 trials"
                self.assertEqual(said[-1], who + " ran with what the engine warns of: "
                                 "request_bars_not_loaded")

    def test_grid_notice_compares_the_trial_limit_to_the_whole_grid(self) -> None:
        for limit in (3, len(LENGTHS)):
            with self.subTest(limit=limit):
                result, said = self.search("--max-trials", limit, "--trials-out", "best-k",
                                           "--best-k", 1)
                self.assertEqual(result["trials_completed"], limit)
                self.assertEqual(result["full_parameter_coverage"], limit == len(LENGTHS))
                prefix = self.plain["trials"][:limit]
                self.assertEqual(result["best_value"], max(trial["objective"] for trial in prefix))
                if limit == len(LENGTHS):
                    self.assertEqual(said, [])
                else:
                    self.assertEqual(len(said), 1, said)
                    self.assertRegex(said[0], r"(?i)\bgrid\b")
                    self.assertRegex(said[0], rf"\b{limit}\b")
                    self.assertRegex(said[0], rf"\b{len(LENGTHS)}\b")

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
        info = json.loads(subprocess.run(
            [NATIVE, "study", "info", self.root / "study"],
            capture_output=True, check=True).stdout)
        self.assertEqual(info["read_first"], result["read_first"])
        self.assertLess(list(info).index("read_first"), list(info).index("best"))
        self.assertEqual(info["best"][0]["trial_id"], result["best_trial_id"])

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
            notices = said[:-1] if had_one else said
            winner = max(whole["trials"][:part + 1], key=lambda row: row["objective"])
            self.assertEqual(result["best_trial_id"], winner["trial_id"])
            if winner["trial_id"] < part:
                self.assertEqual(len(notices), 1, said)
                self.assertIn(f"best trial {winner['trial_id']} from an earlier part", notices[0])
                self.assertIn(f"best new trial {part}:", notices[0])
            else:
                self.assertEqual(notices,
                                 [SAID["request_bars_not_loaded"]] if part == self.best else [])
            self.assertEqual("engine_warnings" in result, had_one)
        self.assertEqual(result["engine_warnings"], whole["engine_warnings"])
        self.assertEqual(said[-1], "the best trial ran with what the engine warns of: "
                                   "request_bars_not_loaded")
        info = json.loads(subprocess.run(
            [str(NATIVE), "study", "info", str(folder[1])],
            capture_output=True, text=True, check=True).stdout)
        self.assertEqual(info["engine_warnings"], [entry(MISSING, "1", str(self.best), True)])
        self.assertNotIn("read_first", info)


if __name__ == "__main__":
    unittest.main()
