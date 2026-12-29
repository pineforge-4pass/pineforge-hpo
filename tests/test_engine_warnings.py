#!/usr/bin/env python3
"""What the engine warns of in the runs of a study: the screen has it at once, and the result, the
study's folder and `study info` count the trials that had it.

Usage: test_engine_warnings.py NATIVE STRATEGY [unittest arguments].
STRATEGY is the test strategy of walk-forward. It warns of what its input Warn has.
"""

from __future__ import annotations

import json
from pathlib import Path
import random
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
ALL_SETS = "This holds for every set of the search."
BEST = "This holds for 1 of 4 sets, the best one among them."
OTHER = "This holds for 1 of 4 sets, but not for the best one."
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
        self.write_prices((64, 80, 112, 96, 64, 48) * 5, opening=48)
        self.plain, said = self.search()
        self.assertEqual(said, [])
        self.assertNotIn("engine_warnings", self.plain)
        self.best = self.plain["best_trial_id"]
        self.assertGreater(self.plain["best_value"], 0)

    def search(self, *options, expected=0, script_tf=240, lengths=LENGTHS,
               objective="metrics.all.net_profit") -> tuple[dict, list[str]]:
        """A result, and what the runner says on standard error."""
        done = subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", STRATEGY, "--ohlcv", self.bars,
                "--objective", objective, "--sampler", "grid",
                "--int-dim", "Length", lengths[0], lengths[-1], 1,
                "--input-tf", 240, "--script-tf", script_tf, "--workers", 2, *options)],
            capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, expected, done.stderr)
        own = "pineforge-hpo-native: "
        lines = done.stderr.splitlines()
        self.assertTrue(all(line.startswith(own) for line in lines), done.stderr)
        return json.loads(done.stdout), [line.removeprefix(own) for line in lines]

    def test_symbol_index_names_are_checked_before_scoring(self):
        for option in ("--symbol-feeds", "--symbol-feeds-spec"):
            for field, suggestion in (("own_feed", "own_feeds"), ("symbls", "symbols"),
                                      ("memo", None), ("own_feeds", None)):
                with self.subTest(option=option, field=field):
                    # A misspelling must not turn into an attempt to open this file.
                    index = {"symbols": {}, field: {} if field == "own_feeds" else {"D": "absent.csv"}}
                    document = index if option == "--symbol-feeds" else {"symbol_feeds": index}
                    path = self.root / "index.json"
                    path.write_text(json.dumps(document), encoding="utf-8")
                    result, said = self.search(option, path)
                    self.assertEqual(result["trials"], self.plain["trials"])
                    self.assertEqual(result["best_trial_id"], self.best)
                    if field == "own_feeds":
                        self.assertEqual(said, [])
                        continue
                    self.assertEqual(len(said), 1, said)
                    self.assertIn("symbol_feeds", said[0])
                    self.assertIn(f'"{field}"', said[0])
                    if suggestion:
                        self.assertIn(f'Did you mean "{suggestion}"?', said[0])
                    else:
                        self.assertNotIn("Did you mean", said[0])

    def test_missing_result_directory_precedes_trial_warnings(self) -> None:
        destination = self.root / "reports" / "result.json"
        options = (*told(MISSING), "--output", destination)
        result, said = self.search(*options, expected=1)
        self.assertFalse(result["ok"])
        self.assertEqual(result["failure"]["code"], "hpo_output_io_failed")
        self.assertEqual(result["failure"]["exit_code"], 1)
        self.assertEqual(said, [f"cannot open output file: {destination}"])
        self.assertFalse(destination.parent.exists())

        destination.parent.mkdir()
        result, said = self.search(*options)
        self.assertEqual(json.loads(destination.read_bytes()), result)
        self.assertEqual(result["best_trial_id"], self.best)
        self.assertEqual(said.count(SAID[MISSING["code"]]), 1)

    def test_new_study_keeps_its_own_files(self) -> None:
        for i, (option, name) in enumerate((
            ("--output", "state-1.json"), ("--output", "rows-0-0.pfr"),
            ("--output", ""), ("--trials-file", "state-1.json.tmp"),
            ("--scheduler-stats", "tried-0-0.bits"),
        )):
            for overwrite in ((), ("--overwrite",)):
                with self.subTest(option=option, name=name, overwrite=overwrite):
                    folder = self.root / f"study-{i}-{len(overwrite)}"
                    target = folder / name
                    result, said = self.search("--study-dir", folder, "--max-trials", 1,
                                               option, target, *overwrite, expected=1)
                    self.assertEqual(result["failure"]["code"], "hpo_cli_usage")
                    self.assertIn(option, said[0])
                    self.assertFalse(folder.exists())

        folder = self.root / "new"
        link = self.root / "result.json"
        link.symlink_to("new/state-1.json")
        result, said = self.search("--study-dir", folder, "--max-trials", 1,
                                   "--output", link, "--overwrite", expected=1)
        self.assertEqual(result["failure"]["code"], "hpo_cli_usage")
        self.assertFalse(folder.exists())
        self.assertTrue(link.is_symlink())
        path = folder / "result.json"
        first, _ = self.search("--study-dir", folder, "--max-trials", 1, "--output", path)
        self.assertEqual(json.loads(path.read_bytes()), first)
        continued, _ = self.search("--study-dir", folder)
        self.assertEqual(continued["best_trial_id"], self.best)

    def test_dangling_result_link_precedes_trial_warnings(self) -> None:
        link = self.root / "result.json"
        link.symlink_to("missing/result.json")
        options = (*told(MISSING), "--output", link)
        result, said = self.search(*options, expected=1)
        self.assertEqual(result["failure"]["code"], "hpo_output_io_failed")
        self.assertEqual(said, [f"cannot open output file: {link}"])
        self.assertTrue(link.is_symlink())
        (self.root / "missing").mkdir()
        result, _ = self.search(*options)
        self.assertEqual(json.loads(link.read_bytes()), result)
        self.assertTrue(link.is_symlink())

    def test_every_trial_failed_with_the_same_chart_error(self) -> None:
        for mode in ("all", "none"):
            with self.subTest(mode=mode):
                result, said = self.search("--trials-out", mode, script_tf="12x", expected=2)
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
                self.assertIn("no 12x chart", said[0].lower())
                self.assertRegex(said[0], rf"\b{len(LENGTHS)}\b")

    def test_the_most_common_error_counts_only_its_own_trials(self) -> None:
        result, said = self.search("--fixed-input", "FailRun", f"train:{self.last_bar}",
                                   "--fixed-input", "FailLength", LENGTHS[0],
                                   "--trials-out", "none", script_tf="12x", expected=2)
        self.assertEqual(result["summary"]["counts_by_status"], {"engine_error": len(LENGTHS)})
        self.assertEqual(len(said), 1, said)
        self.assertIn("no 12x chart", said[0].lower())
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

    def check_no_close(self, result, said):
        self.assertEqual(len(said), 1, said)
        self.assertIn(f"best trial {result['best_trial_id']} closed no trades", said[0])
        self.assertIn('"metrics.all.num_trades >= 1"', said[0])

    def test_a_trade_outside_the_retained_winner_counts(self) -> None:
        self.assertTrue(any(trial["total_trades"] for trial in self.plain["trials"]))
        result, said = self.search("--direction", "minimize", "--trials-out", "best-k",
                                   "--best-k", 1, objective="metrics.equity.max_equity_drawdown")
        self.assertEqual(result["trials_completed"], len(LENGTHS))
        self.assertEqual([trial["total_trades"] for trial in result["trials"]], [0])
        self.check_no_close(result, said)
        closed = "metrics.all.num_trades"
        required, words = self.search("--direction", "minimize", "--constraint", closed + " >= 1",
                                      "--record-metric", closed,
                                      objective="metrics.equity.max_equity_drawdown")
        winner = min((r for r in required["trials"] if r["metrics"][closed] >= 1),
                     key=lambda r: (r["objective"], r["trial_id"]))
        self.assertEqual(required["best_trial_id"], winner["trial_id"])
        self.assertNotEqual(result["best_trial_id"], required["best_trial_id"])
        self.assertEqual(words, [])

    def test_trades_in_scored_but_infeasible_trials_count(self) -> None:
        result, said = self.search("--constraint", "metrics.all.num_trades < 1",
                                   "--trials-out", "none", "--best-k", 1)
        self.assertEqual(result["summary"]["counts_by_status"],
                         {"ok": 1, "constraint_violation": len(LENGTHS) - 1})
        self.assertEqual(result["best_value"], 0)
        self.check_no_close(result, said)

    def test_equal_scores_require_different_settings_and_include_earlier_parts(self):
        # Two moving averages buy on the same bar. A single trial alone is no tie.
        prices = [100, 100, 100, 112, 144, 120, 100, 100]
        self.write_prices(prices)
        for continuation in ("--study-dir", "--warm-start"):
            with self.subTest(continuation=continuation):
                path = self.root / continuation
                args = (continuation, path) if continuation == "--study-dir" else ()
                part, before = self.search(*args, "--max-trials", 1, lengths=(2, 3))
                self.assertEqual(len(part["trials"]), 1)
                self.assertNotIn("same score", " ".join(before))
                if not args:
                    path.write_text(json.dumps(part), encoding="utf-8")
                result, after = self.search(continuation, path, "--max-trials", 1,
                                            lengths=(2, 3))
                first, last = part["trials"][0], result["trials"][-1]
                self.assertNotEqual(first["parameters"], last["parameters"])
                self.assertEqual(first["objective"], last["objective"])
                self.assertGreater(first["total_trades"], 0)
                self.assertEqual(result["best_trial_id"], first["trial_id"])
                self.assertEqual(sum("same score" in line and "fixed_inputs" in line
                                     for line in after), 1, after)

    def write_prices(self, prices, *, opening=None, last_open=None):
        rows = ["timestamp,open,high,low,close,volume"]
        if opening is None:
            opening = prices[0]
        for index, close in enumerate(prices):
            if last_open is not None and index == len(prices) - 1:
                opening = last_open
            self.last_bar = 1704067200000 + index * 14400000
            rows.append(f"{self.last_bar},{opening},{max(opening, close)},{min(opening, close)},{close},1")
            opening = close
        self.bars.write_text("\n".join(rows) + "\n", encoding="utf-8")

    def test_winner_counts_include_a_position_even_at_its_entry_price(self):
        closed = "metrics.all.num_trades"
        floating = "metrics.equity.open_pl"
        for cycles, last in ((2, 80), (4, 64)):
            for leave_open in (False, True):
                with self.subTest(cycles=cycles, last=last, leave_open=leave_open):
                    prices = (48,) + (64, 128, 96, 48) * cycles
                    self.write_prices(prices + ((64, last) if leave_open else ()))
                    result, said = self.search("--strategy-override", "initial_capital", 1024,
                                               "--record-metric", closed, "--record-metric", floating,
                                               lengths=(2, 3))
                    best = max(result["trials"], key=lambda row: row["objective"])
                    self.assertEqual(result["best_trial_id"], best["trial_id"])
                    self.assertEqual(best["parameters"]["Length"], 2)
                    self.assertEqual(best["metrics"][closed], cycles)
                    self.assertEqual(best["total_trades"], cycles + int(leave_open))
                    balance = 1024 * 1.5 ** cycles
                    self.assertEqual(best["metrics"][floating],
                                     balance * (last - 64) / 64 if leave_open else 0)
                    if leave_open:
                        self.assertEqual(said, [f"the best trial {best['trial_id']}: "
                                               f"{cycles + 1} trades, {cycles} closed, "
                                               "1 still open at the end"])
                    else:
                        self.assertEqual(said, [])

    def test_input_notice_requires_three_matching_pairs_and_no_counterexample(self):
        start = [100, 100, 100, 112, 144, 120, 100]
        for shares, extra in ((2, False), (3, False), (3, True)):
            with self.subTest(shares=shares, extra_trade=extra):
                # A last fill at its entry price changes only the number of trades.
                self.write_prices(start + ([104, 96, 88] if extra else [100]),
                                  last_open=104 if extra else None)
                result, said = self.search("--real-dim", "Share", 0.25, 0.25 * shares, 0.25,
                                           lengths=(2, 3))
                rows = result["trials"]
                self.assertEqual(len(rows), 2 * shares)
                self.assertEqual(len({r["objective"] for r in rows}), shares)
                for i in range(1, shares + 1):
                    pair = [r for r in rows if r["parameters"]["Share"] == 0.25 * i]
                    self.assertEqual({r["parameters"]["Length"] for r in pair}, {2, 3})
                    self.assertEqual(pair[0]["objective"], pair[1]["objective"])
                    self.assertEqual(pair[0]["total_trades"] != pair[1]["total_trades"], extra)
                names = [line.split(" made no difference")[0] for line in said
                         if " made no difference" in line]
                self.assertEqual(names, ["Length"] if shares >= 3 and not extra else [])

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
                self.assertEqual(said[-1], MISSING["args"]["hint"] + " " +
                                 (BEST if trial == 0 else OTHER))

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

    def test_converter_notice_is_counted_once_and_heads_the_report(self) -> None:
        hint = "This strategy was written by an older converter"
        warning = {"code": "converter_version_differs", "args": {"hint": hint}}
        for options in ((), ("--schedule", "rolling")):
            with self.subTest(options=options):
                result, said = self.search(*options, *told(warning))
                self.assertEqual(result["best_trial_id"], self.best)
                self.assertEqual(result["engine_warnings"], [entry(warning, len(LENGTHS), 0, True)])
                self.assertEqual(result["read_first"], [hint])
                self.assertEqual(said, [hint + ". " + ALL_SETS])

    def test_a_stopped_grid_is_counted_by_its_settings(self) -> None:
        # The budget allows for more trials than the grid has settings.
        path = self.root / "result.json"
        stop = ("--max-trials", 1000, "--no-improvement-trials", 1, "--output", path)
        result, said = self.search(*stop, lengths=(1, 40))
        done = result["trials_completed"]
        self.assertEqual(result["stop_reason"], "no_improvement")
        self.assertLess(done, 40)
        notice = [line for line in said if line.startswith("Search stopped: ")]
        self.assertEqual(len(notice), 1, said)
        self.assertIn(f"Completed {done} of 40 trials. ", notice[0])
        self.assertIn(f" --max-trials {40 - done} to skip settings already tried.", notice[0])

    def test_each_warning_is_said_once_and_counted(self) -> None:
        result, said = self.search(*told(DEFAULTS, MISSING))
        self.assertEqual(
            result["engine_warnings"],
            [entry(MISSING, 4, 0, True), entry(DEFAULTS, 4, 0, True)])
        self.assertEqual(sorted(said[:-2]), sorted(SAID.values()))
        self.assertEqual(said[-2:], [w["args"]["hint"] + " " + ALL_SETS
                                     for w in (MISSING, DEFAULTS)])
        # No value moves, and no choice.
        for name in ("trials", "best_trial_id", "best_value", "stop_reason"):
            self.assertEqual(result[name], self.plain[name], name)

    def test_the_best_trial_is_named_where_it_has_one(self) -> None:
        other = next(trial for trial in range(4) if trial != self.best)
        for trial, words in ((self.best, BEST), (other, OTHER)):
            with self.subTest(trial=trial):
                only = ("--fixed-input", "WarnLength", LENGTHS[trial])
                result, said = self.search(*told(MISSING), *only)
                self.assertEqual(result["engine_warnings"],
                                 [entry(MISSING, 1, trial, trial == self.best)])
                self.assertEqual(said, [
                    SAID["request_bars_not_loaded"],
                    MISSING["args"]["hint"] + " " + words])

    def test_market_advice_is_spoken_once_and_saved_without_losing_counts(self) -> None:
        for case, hint in enumerate((
                "Nobody named the market of this file. Choose a market profile.",
                "The market file gives hours but no kind of market. Give the kind in type.",
                "Nobody named this market's days off. List the dates in session_holidays.")):
            with self.subTest(hint=hint):
                folder = self.root / f"market-{case}"
                market = {"code": "market_not_named", "args": {"hint": hint}}
                summary = hint.split(". ", 1)[0] + ". " + ALL_SETS
                result, said = self.search(*told(DEFAULTS, MISSING, market),
                                           "--study-dir", folder)
                self.assertEqual(result.get("read_first"), [hint])
                self.assertEqual(said, [
                    "warning: " + hint, SAID["request_bars_not_loaded"],
                    summary, MISSING["args"]["hint"] + " " + ALL_SETS])
                self.assertEqual(result["engine_warnings"],
                                 [entry(w, 4, 0, True) for w in (market, MISSING, DEFAULTS)])
                for key in ("trials", "best_trial_id", "best_value"):
                    self.assertEqual(result[key], self.plain[key])
                info = json.loads(subprocess.check_output(
                    [NATIVE, "study", "info", folder], text=True))
                self.assertEqual(info["read_first"], [hint])
                self.assertEqual(info["engine_warnings"],
                                 [entry(w, "4", "0", True) for w in (market, MISSING, DEFAULTS)])
                alone, screen = self.search(*told(market))
                self.assertEqual(alone.get("read_first"), [hint])
                self.assertEqual(screen, ["warning: " + hint, summary])

    def test_market_on_all_sets_and_another_warning_on_the_winner(self) -> None:
        market = {"code": "market_not_named",
                  "args": {"hint": "Nobody named the market of this file. Pick one."}}
        for trial in (self.best, (self.best + 1) % len(LENGTHS)):
            with self.subTest(warned=trial):
                result, said = self.search(
                    *told(market, MISSING), "--fixed-input", "WarnLength", LENGTHS[trial],
                    "--fixed-input", "WarnOtherwise", json.dumps([market]))
                self.assertEqual(result["best_trial_id"], self.best)
                self.assertEqual(result["engine_warnings"], [
                    entry(market, 4, 0, True), entry(MISSING, 1, trial, trial == self.best)])
                self.assertEqual(said[-2:], [
                    "Nobody named the market of this file. " + ALL_SETS,
                    MISSING["args"]["hint"] + " " + (BEST if trial == self.best else OTHER)])
                self.assertEqual(said.count("warning: " + market["args"]["hint"]), 1)

    def test_market_advice_precedes_outside_hours_in_report_and_on_screen(self) -> None:
        outside = {"code": "bars_outside_named_hours",
                   "args": {"hint": "Some bars open outside these hours."}}
        market = {"code": "market_not_named",
                  "args": {"hint": "The market file gives hours but no kind of market."}}
        refused = {"code": "value_not_taken", "args": {"hint": "The price step was refused."}}
        for prior in ([], [refused]):
            with self.subTest(prior=prior):
                result, said = self.search(*told(outside, market, *prior))
                order = [*prior, market, outside]
                self.assertEqual(result["read_first"], [w["args"]["hint"] for w in order])
                self.assertEqual(said[:len(order)], [
                    "warning: " + ("" if w == market else w["code"] + ": ") + w["args"]["hint"]
                    for w in order])

    def test_market_advice_follows_rejected_settings(self) -> None:
        hint = "Nobody named the market of this file. Choose a market profile."
        refused = "The step 0.25 was not taken. The step is 0.01."
        market = {"code": "market_not_named", "args": {"hint": hint}}
        ignored = {"code": "value_not_taken", "args": {"hint": refused}}
        result, said = self.search(*told(market, ignored, DEFAULTS))
        self.assertEqual(result["read_first"], [refused, hint])
        self.assertEqual(said, [
            "warning: value_not_taken: " + refused, "warning: " + hint,
            "Nobody named the market of this file. " + ALL_SETS,
            "The step 0.25 was not taken. " + ALL_SETS])
        self.assertEqual(result["engine_warnings"],
                         [entry(w, 4, 0, True) for w in (market, DEFAULTS, ignored)])

    def test_summary_uses_first_sentence_once_per_kind_and_real_counts(self) -> None:
        hint = "Prices at 0.025 were rounded. See the prices."
        warning = {"code": "price_step", "args": {"hint": hint}}
        another = {"code": "price_step", "args": {"hint": "Different step."}}
        result, said = self.search(*told(warning, another), "--trials-out", "none")
        self.assertEqual(result["engine_warnings"],
                         [entry(warning, 4, 0, True, [warning["args"], another["args"]])])
        self.assertEqual(said[-1], "Prices at 0.025 were rounded. " + ALL_SETS)
        self.assertEqual(sum(ALL_SETS in line for line in said), 1)
        self.assertEqual(result["best_trial_id"], self.best)
        self.assertEqual(result["best_value"], self.plain["best_value"])
        # Advice that goes on from its code means nothing without it.
        half = {"code": "symbol_facts_by_default",
                "args": {"hint": "give them in the market file, or by hand. Or don't."}}
        _, said = self.search(*told(half), "--trials-out", "none")
        self.assertEqual(said[-1], "symbol_facts_by_default: give them in the market file, "
                                   "or by hand. " + ALL_SETS)
        clean, quiet = self.search("--trials-out", "none")
        self.assertNotIn("engine_warnings", clean)
        self.assertEqual(quiet, [])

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
        self.assertEqual(len(said), 8 + 1 + 2)
        self.assertEqual(said[-2:], [
            "One more warning, without words of its own: a_bar. " + ALL_SETS,
            MISSING["args"]["hint"] + " " + ALL_SETS])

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
            scored = whole["trials"][:part + 1]
            winner = max(scored, key=lambda row: row["objective"])
            self.assertEqual(result["best_trial_id"], winner["trial_id"])
            if all(row["total_trades"] == 0 for row in scored):
                self.assertEqual(notices[-1], "no scored trial made a trade")
                notices = notices[:-1]
            if winner["trial_id"] < part:
                self.assertEqual(len(notices), 1, said)
                self.assertIn(f"best trial {winner['trial_id']} from an earlier part", notices[0])
                self.assertIn(f"best new trial {part}:", notices[0])
            else:
                self.assertEqual(notices,
                                 [SAID["request_bars_not_loaded"]] if part == self.best else [])
            self.assertEqual("engine_warnings" in result, had_one)
        self.assertEqual(result["engine_warnings"], whole["engine_warnings"])
        self.assertEqual(said[-1], MISSING["args"]["hint"] + " " + BEST)
        info = json.loads(subprocess.run(
            [str(NATIVE), "study", "info", str(folder[1])],
            capture_output=True, text=True, check=True).stdout)
        self.assertEqual(info["engine_warnings"], [entry(MISSING, "1", str(self.best), True)])
        self.assertNotIn("read_first", info)


HOUR = 3_600_000
WEEK = 168 * HOUR
MONDAY = 1704067200000  # 1 January 2024, 0:00 UTC
NOT_TOLD = ("Nobody told this market's trading hours and days off, so days, weeks and sessions are "
            "counted as if it never closed. With them told another setting can win. Give "
            "\"session\", \"timezone\" and \"session_holidays\" in the --syminfo file.")


def opens(weeks, hours, step=HOUR) -> list[int]:
    """The openings of bars in these hours of each week, which are counted from Monday, 0:00 UTC."""
    return [stamp for week in range(weeks) for stamp in range(
                MONDAY + week * WEEK, MONDAY + (week + 1) * WEEK, step)
            if (stamp - MONDAY - week * WEEK) // HOUR in hours]


SHARE = {day * 24 + hour for day in range(5) for hour in range(14, 21)}
CURRENCY = set(range(118)) | {166, 167}  # until Friday, 22:00, and from Sunday, 22:00 on
ALWAYS = set(range(168))


class MarketHoursTests(unittest.TestCase):
    """The optimizer's own warning: this market closes, and nobody told when."""

    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_market_hours_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def search(self, stamps, timeframe, *options) -> tuple[dict, list[str]]:
        bars = self.root / "bars.csv"
        rows = ["timestamp,open,high,low,close,volume"]
        for number, stamp in enumerate(stamps):
            price = 64 + number * 7 % 32
            rows.append(f"{stamp},{price},{price + 2},{price - 2},{price + 1},1")
        bars.write_text("\n".join(rows) + "\n", encoding="utf-8")
        done = subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", STRATEGY, "--ohlcv", bars,
                "--objective", "metrics.all.net_profit", "--sampler", "grid",
                "--int-dim", "Length", 1, 4, 1, "--input-tf", timeframe, "--script-tf", timeframe,
                "--workers", 2, *options)], capture_output=True, text=True, check=True)
        own = "pineforge-hpo-native: "
        return json.loads(done.stdout), [
            line.removeprefix(own) for line in done.stderr.splitlines()]

    def test_a_market_that_closes(self) -> None:
        days = [stamp for stamp in opens(6, {0, 24, 48, 72, 96}, 24 * HOUR)]
        for name, stamps, timeframe in (
                ("a share's hours", opens(4, SHARE), 60),
                ("a share's quarters of an hour", opens(3, SHARE, HOUR // 4), 15),
                ("a share's four hours", opens(4, {hour for hour in SHARE if hour % 24 in (14, 18)}),
                 240),
                ("a currency", opens(4, CURRENCY), 60),
                ("a share's days", days, "1D"),
                ("days that are stamped at the opening", [ms + 14 * HOUR for ms in days], "1D")):
            with self.subTest(name):
                result, said = self.search(stamps, timeframe)
                self.assertEqual(said[0], "warning: " + NOT_TOLD)
                self.assertEqual(sum(NOT_TOLD.split(". ")[0] in line for line in said), 2, said)
                self.assertIn(NOT_TOLD.split(". ")[0] + ". " + ALL_SETS, said)
                self.assertEqual(result["read_first"], [NOT_TOLD])
                self.assertEqual(result["engine_warnings"], [
                    entry({"code": "market_hours_not_told", "args": {"hint": NOT_TOLD}}, 4, 0, True)])

    def test_silent_where_nothing_shows_that_the_market_closes(self) -> None:
        coin = opens(10, ALWAYS)
        draw = random.Random(3)
        thin = [ms for ms in coin if draw.random() < 0.5]
        for name, stamps, timeframe in (
                ("a coin", coin, 60), ("a coin's days", opens(6, ALWAYS, 24 * HOUR), "1D"),
                ("a coin's four hours", opens(6, ALWAYS, 4 * HOUR), 240),
                ("four hours that are said to be one", opens(6, ALWAYS, 4 * HOUR), 60),
                ("days that are said to be hours", opens(6, ALWAYS, 24 * HOUR), 60),
                ("two weeks without a row", [ms for ms in coin if not 3 <= (ms - MONDAY) // WEEK < 5],
                 60),
                ("thin trading", thin, 60),
                ("an hour of maintenance each day",
                 opens(10, {hour for hour in ALWAYS if hour % 24 != 4}), 60),
                ("less than two weeks of a share", opens(1, SHARE) + opens(2, SHARE)[35:42], 60)):
            with self.subTest(name):
                result, said = self.search(stamps, timeframe)
                self.assertNotIn("read_first", result)
                self.assertNotIn("engine_warnings", result)
                self.assertFalse([line for line in said if "Nobody" in line], said)

    def test_silent_where_the_hours_are_told(self) -> None:
        market = self.root / "market.json"
        for told_hours, facts in ((True, {"session": "0930-1600:23456", "timezone": "America/New_York"}),
                                  (True, {"session": "24x7"}), (False, {"timezone": "America/New_York"})):
            with self.subTest(facts=facts):
                market.write_text(json.dumps(facts), encoding="utf-8")
                result, said = self.search(opens(4, SHARE), 60, "--syminfo", market)
                self.assertEqual("read_first" in result, not told_hours)
                self.assertEqual(any("Nobody" in line for line in said), not told_hours)

    def test_beside_what_the_engine_says(self) -> None:
        own = {"code": "market_hours_not_told", "args": {"hint": NOT_TOLD}}
        result, said = self.search(opens(4, SHARE), 60, *told(DEFAULTS, MISSING))
        self.assertEqual(result["engine_warnings"],
                         [entry(one, 4, 0, True) for one in (own, MISSING, DEFAULTS)])
        # The engine's own list of facts keeps its line: it also names the step of the prices.
        self.assertEqual(said[0], "warning: " + NOT_TOLD)
        self.assertEqual(sorted(said[1:3]), sorted(SAID.values()))
        # An engine that names the market itself says more, and the optimizer steps back.
        hint = "Nobody named the market of this file. Pick one."
        market = {"code": "market_not_named", "args": {"hint": hint}}
        result, _ = self.search(opens(4, SHARE), 60, *told(market))
        self.assertEqual(result["read_first"], [hint])
        self.assertEqual(result["engine_warnings"], [entry(market, 4, 0, True)])

    def test_a_folder_keeps_it(self) -> None:
        folder = self.root / "study"
        for _ in range(2):
            result, said = self.search(opens(4, SHARE), 60, "--study-dir", folder,
                                       "--max-trials", 2)
            self.assertEqual(said[0], "warning: " + NOT_TOLD)
        self.assertEqual(result["read_first"], [NOT_TOLD])
        info = json.loads(subprocess.check_output([NATIVE, "study", "info", folder], text=True))
        self.assertEqual(info["read_first"], [NOT_TOLD])
        self.assertEqual(info["engine_warnings"][0]["trials"], "4")


if __name__ == "__main__":
    unittest.main()
