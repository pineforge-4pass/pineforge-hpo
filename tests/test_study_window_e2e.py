#!/usr/bin/env python3
"""A study over chosen days with the real engine, held against the engine's own reports.

It needs a full build with the engine and is run by hand:

    python3 tests/test_study_window_e2e.py --native build/bin/pineforge-hpo-native --output DIR

Names of cases behind that, such as `pruner folder`, run only these.

A study of twelve grid trials over a window has to give what twelve reports over the same window
give, every figure to the last bit and every trade. The report asks for its earlier bars with
--preroll-bars. The study gets the file that the report's own plan keeps, and bars behind the end on
top, which it has to leave out. This is asked with hourly bars on a chart of hours and on one of
four hours, of

- an average of 200 bars, with 5,000 earlier bars, with none, and with more than the file has;
- a signal on the last bar ahead of the window, whose order the engine drops;
- a strategy that would hold a position over the start if it could trade earlier;
- one that asks for the bars of days, for the day so far and for the day before;
- a window that begins and ends inside of a chart bar;
- one that asks for finer bars of the chart and for the days of another symbol;

and then with a pruner, with return blocks, with the returns of the months in New York, for a study
in a folder, for one that goes on with an older result, and with one worker and with eight.

It prints one line for each case. The files stay in a new folder in DIR, the compiled strategies in
DIR/cache.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
import json
import math
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from zoneinfo import ZoneInfo

from test_return_stats_e2e import FIELDS, YEAR_MS, bar_returns, mirror
from test_walk_forward_e2e import (
    BOTH_WAYS, ENGINE, FIRST, HEADER, HOUR, ROOT, figures_of, price_rows, report_script, require,
    run, same, without, write_prices,
)

from pineforge_hpo.cli import prepare_run

PLANNER = ENGINE / "build/lib/libpineforge_window_plan.so"
# 250 days of hours, then the 30 days that the studies are about, then some that nobody may use.
START = FIRST + 6000 * HOUR
END = START + 720 * HOUR
ROWS = price_rows(23, FIRST, 6000 + 720 + 100, HOUR)
MORE_THAN_THERE_ARE = 100_000
SEARCH = {
    "Length": {"kind": "integer", "low": 4, "high": 24, "step": 4},
    "Stop": {"kind": "real", "low": 1.0, "high": 2.5, "step": 1.5},
}
TRIALS = 12

STOP = """distance = input.float(2.0, "Stop", minval=0.5, maxval=8.0)
if strategy.position_size > 0
    strategy.exit("Long stop", "Long", stop=strategy.position_avg_price * (1 - distance / 100))
"""
SLOW_AVERAGE = HEADER + STOP + """slow = ta.sma(close, 200)
average = ta.sma(close, length)
if close > slow and close > average
    strategy.entry("Long", strategy.long)
if close < average
    strategy.close("Long")
"""
LAST_BAR = HEADER + STOP + """signal = input.int(0, "Signal hour")
passed = int(time / 3600000) - signal
if passed >= 0 and passed % 48 == 0
    strategy.entry("Long", strategy.long)
if strategy.position_size > 0 and passed % 48 >= length
    strategy.close("Long")
"""
DAYS = HEADER + STOP + """today = request.security(syminfo.tickerid, "1D", close)
yesterday = request.security(syminfo.tickerid, "1D", close[1], lookahead=barmerge.lookahead_on)
average = ta.sma(close, length)
if close > yesterday and close > average and today != yesterday
    strategy.entry("Long", strategy.long)
if close < yesterday or close < average and close < today
    strategy.close("Long")
"""
OTHER_BARS = HEADER + STOP + """hours = request.security_lower_tf(syminfo.tickerid, "60", close)
other = request.security("TEST:OTHER", "1D", close)
average = ta.sma(other, length)
if hours.size() == 4 and hours.last() > hours.first() and other > average
    strategy.entry("Long", strategy.long)
if hours.size() == 4 and hours.last() < hours.first() or other < average
    strategy.close("Long")
"""
STRATEGIES = {"average": SLOW_AVERAGE, "last": LAST_BAR, "both-ways": BOTH_WAYS, "days": DAYS,
              "other-bars": OTHER_BARS}
# What trades.jsonl of a walk-forward has besides the engine's report.
NAMES = ("window", "entry_id", "entry_comment", "exit_id", "exit_comment")


def in_parallel(work, items) -> list:
    with ThreadPoolExecutor(len(os.sched_getaffinity(0))) as pool:
        return list(pool.map(work, items))


def prepare(args, name, strategy, *, fixed=None, dataset=None, feeds=None, syminfo=None):
    """Makes a folder with a strategy and its study file. Gives the folder, the study's command and
    the compiled strategy."""
    folder = args.folder / name
    folder.mkdir()
    source = folder / "strategy.pine"
    source.write_text(STRATEGIES[strategy], encoding="utf-8")
    example = ROOT / "examples/walk_forward/study.json"
    study = json.loads(example.read_text(encoding="utf-8"))
    study["strategies"][0].update(source=str(source), search_space=SEARCH, fixed_inputs=fixed or {})
    study["datasets"][0].update(ohlcv="study.csv", **(dataset or {}))
    study["objective"]["constraints"] = []
    study.update(sampler={"kind": "grid", "seed": 17, "trials": TRIALS}, walk_forward=None)
    if feeds:
        study["symbol_feeds"] = str(feeds)
    file = folder / "study.json"
    file.write_text(json.dumps(study, indent=2), encoding="utf-8")
    write_prices(folder / "study.csv", ROWS)
    command, artifact = prepare_run(
        file, ENGINE, args.output / "cache", native=args.native, syminfo=syminfo)
    return folder, command, artifact


class Window:
    """A study over a window, and the means to ask the engine for the report of each trial."""

    def __init__(self, args, name, strategy, *, earlier, script_tf="60", start=START, end=END,
                 zone="UTC", fixed=None, rows=ROWS, input_tf="60", finer=None, feeds=None,
                 syminfo=None):
        self.args, self.name, self.earlier = args, name, earlier
        self.start, self.end, self.fixed = start, end, fixed or {}
        dataset = {"input_tf": input_tf, "script_tf": script_tf, "chart_timezone": zone,
                   "window_start_ms": start, "window_end_ms": end}
        others = []  # the report's options for bars that a window cuts nothing of
        if finer:
            dataset.update(aux_security_feed=str(finer), aux_security_input_tf="60")
            others += ["--aux-security-feed", finer, "--aux-security-input-tf", "60"]
        others += ["--symbol-feeds", feeds] if feeds else []
        others += ["--syminfo", syminfo] if syminfo else []
        self.folder, self.command, artifact = prepare(
            args, name, strategy, fixed=fixed, dataset=dataset, feeds=feeds, syminfo=syminfo)
        plugin = Path(artifact["plugin"])
        self.report_command = [
            sys.executable,
            report_script(args.folder, PLANNER),
            *("--so", plugin, "--generated-cpp", artifact["generated_cpp"], "--transpiled", "true"),
            *("--input-tf", input_tf, "--script-tf", script_tf, "--chart-tz", zone, *others),
            "--report-policy", "selected-window/v1",
            "--fed-start-ms", min(start, int(rows[0].split(",")[0])),
        ]
        # The engine takes no row behind the end, and its plan says which of the others it uses.
        self.prices = write_prices(self.folder / "report.csv", rows, end_ms=end)
        self.plan = self.ask({}, "--validate-window-only")["report_window"]
        write_prices(self.folder / "study.csv", rows, self.plan["preroll"]["trim_start_ms"])
        self.names = sorted(figures_of(self.ask({"Length": 4, "Stop": 1.0})))

    def ask(self, parameters, *options, prices=None, start=None, end=None) -> dict:
        """The engine's own report."""
        return json.loads(run([
            *self.report_command, "--ohlcv", prices or self.prices,
            "--window-start-ms", self.start if start is None else start,
            "--window-end-ms", self.end if end is None else end,
            *("--preroll-bars", self.earlier), "--inputs", json.dumps({**self.fixed, **parameters}),
            *options,
        ]))

    def reports(self, trials, **how) -> list[dict]:
        """That of each trial."""
        return in_parallel(lambda trial: self.ask(trial["parameters"], **how), trials)

    def study(self, *options) -> dict:
        return json.loads(run([*self.command, *options]))

    def refused(self, *options, sentence) -> None:
        """Requires the refusal of a run that would go on with another window."""
        words = [str(word) for word in (*self.command, *options)]
        done = subprocess.run(words, capture_output=True, text=True, check=False)
        require(done.returncode == 4 and sentence in done.stderr,
                f"{self.name}: exit code {done.returncode} and not 4 with `{sentence}`: "
                f"{done.stderr}")

    def record(self, *names) -> list[str]:
        return [word for name in (*self.names, *names) for word in ("--record-metric", name)]

    def trades(self) -> list[list[dict]]:
        """What each trial has traded. A result has only figures, so this asks a program that runs
        the study's own trials and keeps the trades."""
        told = run([self.args.probe, "study-trades", *self.command[1:]])
        return [without(json.loads(line), *NAMES) for line in told.splitlines()]

    def compare(self) -> tuple[list[dict], list[dict]]:
        """Holds all trials against their reports, and gives both."""
        trials = self.study(*self.record())["trials"]
        same(f"{self.name}, trials", [trial["status"] for trial in trials], ["ok"] * TRIALS)
        reports = self.reports(trials)
        for trial, report, trades in zip(trials, reports, self.trades(), strict=True):
            what = f"{self.name}, {trial['parameters']}"
            same(f"{what}, figures", trial["metrics"], figures_of(report))
            same(f"{what}, trades", trades, without(report["trades"], "entry_incarnation"))
            # Flat, and with the first capital.
            same(f"{what}, start", report["equity_curve"][0],
                 {"time_ms": self.start, "equity": 10000.0, "open_profit": 0.0})
            require(all(trade["entry_time"] >= self.start for trade in trades),
                    f"{what}: a trade ahead of the window")
        return trials, reports

    def told(self, reports) -> str:
        counts, counted = self.plan["counts"], reports[0]["diagnostics"]
        earlier = self.plan["preroll"]["used_script_bars"]
        return (f"{TRIALS} trials are {TRIALS} reports, {len(self.names)} figures each and "
                f"{sum(len(report['trades']) for report in reports)} trades; "
                f"{counts['preroll_input_bars']} + {counts['window_input_bars']} rows ahead of the "
                f"window and in it count as {counted['input_bars_processed']}, {earlier} + "
                f"{counts['window_script_bars']} chart bars as {counted['script_bars_processed']}")


def average(args):
    """An average of 200 bars, with 5,000 earlier bars. Without them it trades later."""
    window = Window(args, "average", "average", earlier=5000)
    trials, reports = window.compare()
    same("average, earlier bars", window.plan["preroll"]["used_script_bars"], 5000)
    bare = write_prices(window.folder / "bare.csv", ROWS, START, END)
    soon = START + 199 * HOUR  # up to here the window alone hasn't 200 bars
    for report, cold in zip(reports, window.reports(trials, prices=bare), strict=True):
        require(any(trade["entry_time"] < soon for trade in report["trades"]),
                "average: no trade in the first days")
        require(all(trade["entry_time"] >= soon for trade in cold["trades"]),
                "average: the first days don't need the earlier bars")
    return window.told(reports) + "; without the earlier bars no trial trades in the first 8 days"


def no_earlier_bar(args):
    """The same without an earlier bar."""
    window = Window(args, "no-earlier-bar", "average", earlier=0)
    same("no earlier bar, rows ahead", window.plan["counts"]["preroll_input_bars"], 0)
    return window.told(window.compare()[1])


def more_than_there_are(args):
    """The same with more earlier bars asked for than the file has."""
    window = Window(args, "more-than-there-are", "average", earlier=MORE_THAN_THERE_ARE)
    same("more than there are, rows ahead", window.plan["counts"]["preroll_input_bars"], 6000)
    return window.told(window.compare()[1])


def last_bar(args, name="last-bar", hours=1, script_tf="60"):
    """The last earlier bar signals. Since 2.0.0 the engine drops what a script orders ahead of a
    window, also this last order, and docs/study-spec.md says so."""
    signal = {"Signal hour": START // HOUR - hours}
    window = Window(args, name, "last", earlier=300, script_tf=script_tf, fixed=signal)
    trials, reports = window.compare()
    first_open = float(ROWS[6000].split(",")[1])
    # With a window that begins a bar earlier the same signal is filled at this window's first open.
    for report, longer in zip(
        reports, window.reports(trials, start=START - hours * HOUR), strict=True
    ):
        entry = longer["trades"][0]
        same(f"{name}, the signal", (entry["entry_time"], round(entry["entry_price"], 2)),
             (START, first_open))
        require(report["trades"][0]["entry_time"] > START,
                f"{name}: the engine places the order of the last earlier bar now")
    return (window.told(reports) + "; the order of the last earlier bar is dropped in both, and "
            "with a window that begins a bar earlier it is filled at this first open")


def over_the_start(args, name="over-the-start", script_tf="60"):
    """A strategy that is always in the market begins flat all the same."""
    window = Window(args, name, "both-ways", earlier=300, script_tf=script_tf)
    trials, reports = window.compare()
    # With a window that begins 100 hours earlier the same trials hold a position at that time.
    early = window.reports(trials, start=START - 100 * HOUR)
    held = sum(any(trade["entry_time"] < START < trade["exit_time"] for trade in report["trades"])
               for report in early)
    require(held, f"{name}: no trial would hold a position over the start")
    return window.told(reports) + f"; {held} of them would hold a position over the start"


def days(args, name="days", script_tf="60"):
    """Bars of days that the script asks for, in both forms."""
    window = Window(args, name, "days", earlier=500, script_tf=script_tf)
    _, reports = window.compare()
    require(all(report["trades"] for report in reports), f"{name}: a trial without a trade")
    return window.told(reports)


def four_hours(args):
    """The average on bars of four hours made of hours."""
    window = Window(args, "four-hours", "average", earlier=300, script_tf="240")
    same("four hours, earlier bars", window.plan["preroll"]["used_script_bars"], 300)
    return window.told(window.compare()[1])


def four_hours_last_bar(args):
    return last_bar(args, "four-hours-last-bar", 4, "240")


def four_hours_over_the_start(args):
    return over_the_start(args, "four-hours-over-the-start", "240")


def four_hours_days(args):
    return days(args, "four-hours-days", "240")


def inside_a_bar(args):
    """A window that begins and ends an hour or two behind the opening of a chart bar."""
    window = Window(args, "inside-a-bar", "both-ways", earlier=300, script_tf="240",
                    start=START + HOUR, end=END + 2 * HOUR)
    _, reports = window.compare()
    opens = [report["equity_curve"][1]["time_ms"] for report in reports]
    same("inside a bar, first bars", opens, [START + 4 * HOUR] * TRIALS)
    lasts = [report["equity_curve"][-1]["time_ms"] for report in reports]
    same("inside a bar, last bars", lasts, [END - 4 * HOUR] * TRIALS)
    return window.told(reports) + "; the bars that the bounds cut aren't in the window"


def other_bars(args):
    """Finer bars of the chart and the days of another symbol, which reach from long before the file
    of the study to behind its window. The window cuts nothing of them."""
    folder = args.folder / "other-bars-files"
    folder.mkdir()
    finer = write_prices(folder / "hours.csv", ROWS)
    fours = []
    for place in range(0, len(ROWS), 4):
        four = [[float(number) for number in row.split(",")[1:5]] for row in ROWS[place:place + 4]]
        opens, highs, lows, closes = zip(*four)
        fours.append(f"{FIRST + place * HOUR},{opens[0]},{max(highs)},{min(lows)},{closes[-1]},4")
    write_prices(folder / "other-1D.csv", price_rows(5, FIRST, 6820 // 24, 24 * HOUR))
    facts = {"timezone": "UTC", "session": "24x7", "mintick": 0.01}
    feeds = folder / "other.json"
    feeds.write_text(json.dumps({"symbols": {"TEST:OTHER": {
        "syminfo": {**facts, "tickerid": "TEST:OTHER", "type": "crypto", "currency": "USD"},
        "feeds": {"1D": "other-1D.csv"}}}}), encoding="utf-8")
    syminfo = folder / "chart.json"
    syminfo.write_text(json.dumps({**facts, "tickerid": "TEST:CHART"}), encoding="utf-8")
    window = Window(args, "other-bars", "other-bars", earlier=300, rows=fours, input_tf="240",
                    script_tf="240", finer=finer, feeds=feeds, syminfo=syminfo)
    _, reports = window.compare()
    require(all(report["trades"] for report in reports), "other bars: a trial without a trade")
    return window.told(reports)


def pruner(args):
    """The parts of a pruner are parts of the window, and what isn't pruned stays the same."""
    window = Window(args, "pruner", "average", earlier=5000)
    whole = window.study(*window.record())["trials"]
    trials = window.study(*window.record(), "--pruner", "median", "--pruner-rungs", "0.25,0.5",
                          "--batch-size", "4")["trials"]
    parts = []
    for fraction in (0.25, 0.5):
        end = START + math.ceil(fraction * 720) * HOUR
        prices = write_prices(window.folder / f"part-{fraction}.csv", ROWS, end_ms=end)
        # Where the window of the part itself ends makes no difference.
        parts.append(window.reports(trials, prices=prices))
        same(f"pruner, part {fraction}, trades",
             [report["trades"] for report in window.reports(trials, prices=prices, end=end)],
             [report["trades"] for report in parts[-1]])
    pruned = 0
    for number, trial in enumerate(trials):
        rungs = trial.pop("pruning")
        scores = [figures_of(part[number])["metrics.all.net_profit"] for part in parts]
        same(f"pruner, trial {number}, rungs", rungs["rung_scores"],
             scores[: rungs["rungs_completed"]])
        lengths = [5000 + 180, 5000 + 360, 5000 + 720]
        if trial["status"] == "pruned":
            pruned += 1
            lengths = lengths[: rungs["rungs_completed"]]
            same(f"pruner, trial {number}, score", trial["objective"], rungs["rung_scores"][-1])
        else:
            same(f"pruner, trial {number}", trial, whole[number])
        same(f"pruner, trial {number}, bars", rungs["bars_processed_total"], sum(lengths))
    require(0 < pruned < TRIALS, f"pruner: {pruned} of {TRIALS} trials pruned")
    return (f"{TRIALS - pruned} trials are those of the study without it, {pruned} are pruned, and "
            f"every rung's score is the report's over that part of the window")


def blocks_of(equities, count) -> dict:
    """The bar returns of a curve in so many blocks, added up in the order of docs/pbo.md."""
    intervals = len(equities) - 1
    opens = [-(-block * intervals // count) for block in range(count + 1)]
    out = {"count": [], "sum": [], "m2": []}
    for begin, end in zip(opens, opens[1:]):
        returns = [equities[k + 1] / equities[k] - 1.0 for k in range(begin, end)]
        total = squares = 0.0
        for value in returns:
            total += value
        mean = total / len(returns)
        for value in returns:
            squares += (value - mean) * (value - mean)
        for name, value in (("count", len(returns)), ("sum", total), ("m2", squares)):
            out[name].append(value)
    return {"opens": opens, "row": {"status": "ok", **out}}


def return_blocks(args):
    """Blocks of the window's own curve, which has a point at the start and one for every bar."""
    window = Window(args, "return-blocks", "both-ways", earlier=300)
    result = window.study("--pbo-blocks", "8")
    reports = window.reports(result["trials"])
    for trial, report in zip(result["trials"], reports, strict=True):
        curve = report["equity_curve"]
        blocks = blocks_of([point["equity"] for point in curve], 8)
        same(f"return blocks, {trial['parameters']}", trial["block_returns"], blocks["row"])
        layout = {name: result["return_blocks"][name] for name in ("S", "K", "boundary_time_ms")}
        same("return blocks, layout", layout, {
            "S": 8, "K": 720, "boundary_time_ms": [curve[k]["time_ms"] for k in blocks["opens"]]})
    return f"the 8 blocks of {TRIALS} trials are those of the reports' curves, 720 returns each"


def months(args):
    """The returns of six months as New York counts them, and those of the bars."""
    zone = ZoneInfo("America/New_York")
    window = Window(args, "months", "both-ways", earlier=300, zone=zone.key,
                    start=FIRST + 1500 * HOUR, end=FIRST + 6000 * HOUR)
    names = [f"returns.{series}.{field}" for series in ("bar", "monthly") for field in FIELDS]
    trials = window.study(*window.record(*names))["trials"]
    for trial, report in zip(trials, window.reports(trials), strict=True):
        curve = [(point["time_ms"], point["equity"]) for point in report["equity_curve"]]
        ends = {}  # what each month ends with
        for time_ms, equity in curve:
            at = datetime.fromtimestamp(time_ms / 1000, zone)
            ends[at.year, at.month] = (time_ms, equity)
        years = (curve[-1][0] - curve[0][0]) / YEAR_MS
        expected = figures_of(report)
        for series, points, period in (
            ("bar", curve, (len(curve) - 1) / years), ("monthly", list(ends.values()), 12.0)
        ):
            returns, skipped = bar_returns(points)
            figures = {**mirror(returns, period), "skipped": skipped, "status": 0}
            expected.update({f"returns.{series}.{field}": figures[field] for field in FIELDS})
        same(f"months, {trial['parameters']}", trial["metrics"], expected)
    count = trials[0]["metrics"]["returns.monthly.count"]
    require(count >= 5, f"months: only {count} monthly returns")
    return f"the {len(names)} return figures of {TRIALS} trials are those of the reports' curves"


def full_calendar(args):
    """The first instant after 2099 is a valid exclusive end, even on a long chart."""
    day = 24 * HOUR
    end = 4_102_444_800_000
    results = []
    for name, first in (("recent", FIRST), ("long", 0)):
        rows = price_rows(23, first, (FIRST - first) // day + 366, day)
        window = Window(args, name, "average", earlier=0, start=0, end=end,
                        input_tf="1D", script_tf="1D", rows=rows)
        done = subprocess.run(window.command, capture_output=True, text=True, check=False)
        require(done.returncode == 0, done.stderr)
        require("window_start_ms" not in done.stderr and "window_end_ms" not in done.stderr,
                done.stderr)
        same(name, json.loads(done.stdout)["applied_runtime"]["window"],
             {"start_ms": 0, "end_ms": end})
        trials, reports = window.compare()
        for report in reports:
            same(name, report["diagnostics"]["input_bars_processed"], len(rows))
        require(any(t["entry_time"] >= FIRST for r in reports for t in r["trades"]),
                f"{name}: no trade reached 2024")
        if first == FIRST:
            for later in (9_999_999_999_999, (1 << 63) - 1):
                # Keep the engine report's ordinary end as a control. Both ends
                # cover the same bars, including the last one in December.
                extended = window.study(*window.record(), "--window-end-ms", later)
                same(name, extended["applied_runtime"]["window"]["end_ms"], later)
                same(f"{name}, all bars through {later}", extended["trials"], trials)
        results.append(window.told(reports))
    return "; ".join(results)


def folder(args):
    """A study that is stopped and goes on ends as one that never was, with its own window only."""
    window = Window(args, "folder", "average", earlier=5000)
    rows = window.folder / "at-once.jsonl"
    window.study(*window.record(), "--trials-file", rows)
    study_dir = ("--study-dir", window.folder / "study")
    parts = [window.study(*window.record(), *study_dir, "--max-trials", count) for count in (5, 7)]
    same("folder, trials", [part["trials_completed"] for part in parts], [5, TRIALS])
    export = run([args.native, "study", "export", window.folder / "study"])
    require(export == rows.read_text(encoding="utf-8"), "folder: the rows aren't those of one run")
    window.refused(*window.record(), *study_dir, "--window-end-ms", END - HOUR,
                   sentence=f"window.end_ms: the study has {END}, this run has {END - HOUR}")
    return "5 and then 7 trials are the 12 of one run, byte for byte; another window is refused"


def older_result(args):
    """The same for a result that a new study goes on with."""
    window = Window(args, "older-result", "average", earlier=5000)
    whole = window.study(*window.record())["trials"]
    parent = window.folder / "parent.json"
    window.study(*window.record(), "--max-trials", 5, "--output", parent)
    warm = ("--max-trials", 7, "--warm-start", parent)
    same("older result, trials", window.study(*window.record(), *warm)["trials"], whole[5:])
    window.refused(*warm, "--window-end-ms", END - HOUR,
                   sentence=f"the older trials had the window from {START} to {END} and this run "
                   f"has the window from {START} to {END - HOUR}")
    return "7 trials behind 5 are those of one run; an older result with another window is refused"


def workers(args):
    """Any number of workers gives the same bytes."""
    window = Window(args, "workers", "average", earlier=5000)
    one, eight = (
        run([*window.command, *window.record(), "--batch-size", "4", "--workers", str(count)])
        for count in (1, 8)
    )
    require(one == eight, "workers: the results of one worker and of eight differ")
    return f"one worker and eight give the same {len(one)} bytes"


CASES = {
    case.__name__: case
    for case in (
        *(average, no_earlier_bar, more_than_there_are, last_bar, over_the_start, days),
        *(four_hours, four_hours_last_bar, four_hours_over_the_start, four_hours_days),
        *(inside_a_bar, other_bars, pruner, return_blocks, months, full_calendar, folder,
          older_result, workers),
    )
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--probe", type=Path,
                        help="pineforge_hpo_test_study_split of the same build")
    parser.add_argument("cases", nargs="*", metavar="CASE", help="one of " + ", ".join(CASES))
    args = parser.parse_args()
    if not CASES.keys() >= set(args.cases):
        parser.error("a CASE is one of " + ", ".join(CASES))
    args.native = args.native.resolve()
    probe = args.probe or args.native.with_name("pineforge_hpo_test_study_split")
    args.probe = probe.resolve()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    args.folder = Path(tempfile.mkdtemp(prefix="study-window-", dir=args.output))
    # Compiling takes the most time, so all strategies do it side by side.
    report_script(args.folder, PLANNER)
    in_parallel(lambda name: prepare(args, f"compile-{name}", name), STRATEGIES)
    failed = 0
    for name in args.cases or CASES:
        try:
            print(f"PASS {name}: {CASES[name](args)}", flush=True)
        except AssertionError as error:
            failed += 1
            print(f"FAIL {name}: {error}", flush=True)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
