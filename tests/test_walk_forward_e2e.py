#!/usr/bin/env python3
"""The walk-forward command with the real engine, held against the same work done by hand.

It needs a full build with the engine and is run by hand:

    python3 tests/test_walk_forward_e2e.py --native build/bin/pineforge-hpo-native --output DIR

Names of cases behind that, such as `one_window daily_chart`, run only these.

The rows of every window are cut out of the price file here. A plain study over the training has to
give the files of the window's search, byte for byte. The engine's own report of the best
parameters, made from the prices up to the test's end and with the money that the window started
with, has to have the window's figures, curve and trades, every number to the last bit. This is
asked of

- a strategy that trades both ways, with the grid, random, Sobol and TPE samplers in both modes;
- one window alone, in UTC and in New York, where the figures over all tests have to be those of
  the engine's report too, with the Sharpe and Sortino ratios and the yearly growth;
- a strategy that trades on the daily bars of another symbol, and one that reads finer bars of the
  chart's own;
- one with an average of thirty days on a chart of five minutes, which needs all the bars before
  its tests;
- the first one on a market with days off and short days, whose windows are cut over those days;
- there also over the turn of a year, where every chart bar has to be in one test only;
- on a daily chart, where every day of the tests has to be in one test only;
- on charts of weeks and of months made from the days of a market that lists its trading days,
  where the same is asked of every week and every month;
- on a daily and a four-hour chart of a market that opens on the evening before, as futures do;
- and wherever a chart bar could get lost between two tests: a holiday that trades and counts for
  the next day, rows that bear a date alone or the time of the close, rows outside the hours, a
  closing price in a row of its own, a bar without its first row, and a last bar whose end no row
  shows, because hours are missing or a day off isn't listed. These have windows without a trade, too.

That makes about 400 runs. Their files stay in a new folder in DIR, the compiled strategies in
DIR/cache.
"""

from __future__ import annotations

import argparse
from datetime import date, datetime, timedelta
import functools
import json
import math
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
from zoneinfo import ZoneInfo

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
ENGINE = ROOT / "external/pineforge-engine"
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "external/pineforge-codegen-oss"))
from pineforge_hpo.cli import prepare_run  # noqa: E402

MINUTE = 60_000
HOUR = 60 * MINUTE
DAY = 24 * HOUR
FIRST = 1_704_067_200_000  # 2024-01-01T00:00:00Z
NOVEMBER = FIRST - 61 * DAY  # 2023-11-01T00:00:00Z
SHANGHAI = ZoneInfo("Asia/Shanghai")
# The holidays of the market in Shanghai, the first and the last day of each. Two of them take a
# whole week.
HOLIDAYS = (
    ("2022-10-03", "2022-10-07"),
    ("2023-01-02", "2023-01-02"),
    ("2023-01-23", "2023-01-27"),
    ("2023-04-05", "2023-04-05"),
    ("2023-05-01", "2023-05-03"),
    ("2023-06-22", "2023-06-23"),
    ("2023-09-29", "2023-10-06"),
    ("2024-01-01", "2024-01-01"),
    ("2024-02-09", "2024-02-16"),
    ("2024-04-04", "2024-04-05"),
    ("2024-05-01", "2024-05-03"),
    ("2024-06-10", "2024-06-10"),
    ("2024-09-16", "2024-09-17"),
    ("2024-10-01", "2024-10-07"),
)

HEADER = """//@version=6
strategy(
    "Walk-forward by hand",
    initial_capital=10000,
    default_qty_type=strategy.percent_of_equity,
    default_qty_value=50,
    commission_type=strategy.commission.percent,
    commission_value=0.1)
length = input.int(8, "Length", minval=2, maxval=40)
"""
BOTH_WAYS = HEADER + """distance = input.float(2.0, "Stop", minval=0.5, maxval=8.0)
average = ta.sma(close, length)
if ta.crossover(close, average)
    strategy.entry("Long", strategy.long)
if ta.crossunder(close, average)
    strategy.entry("Short", strategy.short)
if strategy.position_size > 0
    strategy.exit("Long stop", "Long", stop=strategy.position_avg_price * (1 - distance / 100))
if strategy.position_size < 0
    strategy.exit("Short stop", "Short", stop=strategy.position_avg_price * (1 + distance / 100))
"""
ON_ANOTHER_SYMBOL = HEADER + """other = request.security("TEST:OTHER", "1D", close)
average = ta.sma(other, length)
if other > average and strategy.position_size <= 0
    strategy.entry("Long", strategy.long)
if other < average and strategy.position_size > 0
    strategy.close("Long")
"""
ON_FINER_BARS = HEADER + """hours = request.security_lower_tf(syminfo.tickerid, "60", close)
average = ta.sma(close, length)
if hours.size() == 4 and hours.first() > average and strategy.position_size <= 0
    strategy.entry("Long", strategy.long)
if hours.size() == 4 and hours.first() < average and strategy.position_size > 0
    strategy.close("Long")
"""

WITH_A_SLOW_AVERAGE = HEADER + """slow = request.security(syminfo.tickerid, "1D", ta.sma(close, 30))
average = ta.sma(close, length)
if ta.crossover(close, average) and close > slow
    strategy.entry("Long", strategy.long)
if ta.crossunder(close, average)
    strategy.close("Long")
"""
STEPS = {
    "Length": {"kind": "integer", "low": 4, "high": 24, "step": 4},
    "Stop": {"kind": "real", "low": 1.0, "high": 4.0, "step": 1.5},
}
SPACE = {
    "Length": {"kind": "integer", "low": 2, "high": 40, "step": 1},
    "Stop": {"kind": "real", "low": 0.5, "high": 8.0},
}
# The search space and the sampler of a study.
SEARCHES = {
    "grid": (STEPS, {"kind": "grid", "seed": 17, "trials": 18}),
    "random": (SPACE, {"kind": "random", "seed": 17, "trials": 20}),
    "sobol": (SPACE, {"kind": "sobol", "seed": 17, "trials": 16}),
    "tpe": (SPACE, {"kind": "tpe", "seed": 17, "trials": 20, "config": {"startup_trials": 8}}),
}

# The engine's report keeps two names from before 1.0.
OLD_NAMES = {"sharpe_tv": "sharpe_monthly", "sortino_tv": "sortino_monthly"}
# What the figures over all tests take from a report that is alone.
FIGURES_OF_ALL = {
    "metrics.all": (
        *("num_trades", "num_wins", "num_losses", "num_even"),
        *("gross_profit", "gross_loss", "profit_factor"),
    ),
    "metrics.equity": (
        *("max_equity_drawdown", "max_equity_drawdown_pct", "sharpe_monthly", "sortino_monthly"),
        *("sharpe_bar", "sortino_bar", "cagr"),
    ),
}


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def same(what, found, expected):
    """Requires equal values, and names the first member or row that differs."""
    if isinstance(found, dict) and isinstance(expected, dict) and found.keys() == expected.keys():
        for name, value in expected.items():
            same(f"{what}, {name}", found[name], value)
    elif isinstance(found, list) and isinstance(expected, list) and len(found) == len(expected):
        for row, value in enumerate(expected):
            same(f"{what}, row {row + 1}", found[row], value)
    else:
        require(found == expected, f"{what}: {found!r:.500} where {expected!r:.500} is expected")


def without(rows, *names):
    """The rows without the members of these names."""
    return [{name: row[name] for name in row if name not in names} for row in rows]


def prices_at(seed, times):
    """Prices by chance. A row opens where the one before it has closed."""
    chance = random.Random(seed).random
    rows = []
    price = 100.0
    for time_ms in times:
        close = round(price * (0.99 + 0.0202 * chance()), 2)
        high = round(max(price, close) * (1 + 0.004 * chance()), 2)
        low = round(min(price, close) * (1 - 0.004 * chance()), 2)
        rows.append(f"{time_ms},{price},{high},{low},{close},1")
        price = close
    return rows


def price_rows(seed, first_ms, count, step_ms):
    """Prices without a pause."""
    return prices_at(seed, range(first_ms, first_ms + count * step_ms, step_ms))


def write_prices(file, rows, begin_ms=0, end_ms=math.inf):
    """Writes the rows that open between two times as a price file, and gives the file."""
    kept = [row for row in rows if begin_ms <= int(row.split(",", 1)[0]) < end_ms]
    lines = ["timestamp,open,high,low,close,volume", *kept]
    file.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return file


def run(command, code=0):
    """Runs a program to its end and gives what it prints."""
    words = [str(word) for word in command]
    done = subprocess.run(words, capture_output=True, text=True, check=False)
    told = f"{done.stdout[-2000:]}\n{done.stderr[-2000:]}"
    require(done.returncode == code, f"exit code {done.returncode} of {' '.join(words)}\n{told}")
    return done.stdout


@functools.cache
def report_script(folder, planner):
    """Copies the engine's report script and gives its path.

    The script looks for the planner's library in a folder beside its own.
    """
    shutil.copytree(ENGINE / "docker", folder / "engine/bin")
    (folder / "engine/lib").mkdir()
    shutil.copyfile(planner, folder / "engine/lib/libpineforge_window_plan.so")
    return folder / "engine/bin/run_json.py"


def figures_of(report):
    """The figures of the engine's report, under the names that an objective uses for them."""
    figures = {
        f"metrics.{group}.{OLD_NAMES.get(name, name)}": value
        for group, members in report["metrics"].items()
        for name, value in members.items()
    }
    figures["report.total_trades"] = len(report["trades"])
    figures["report.net_profit"] = report["summary"]["net_pnl"]
    for name in ("input_bars_processed", "script_bars_processed", "magnifier_sample_ticks_total"):
        figures[f"report.{name}"] = report["diagnostics"][name]
    return figures


class Case:
    """A walk-forward that has run, and the means to do each of its windows by hand."""

    def __init__(self, args, name, strategy, search, walk, rows, *, input_tf="60", zone="UTC",
                 syminfo=None, session_calendar=None, report_syminfo=None, symbol_feeds=None,
                 script_tf="240", constraint=None, code=0, hours=None):
        self.name = name
        self.rows_are_bars = input_tf == script_tf
        self.rows = rows
        self.times = [int(row.split(",", 1)[0]) for row in rows]
        self.folder = args.folder / name
        self.folder.mkdir()
        source = self.folder / "strategy.pine"
        source.write_text(strategy, encoding="utf-8")
        prices = write_prices(self.folder / "prices.csv", rows)
        example = ROOT / "examples/walk_forward/study.json"
        study = json.loads(example.read_text(encoding="utf-8"))
        study["strategies"][0].update(source=str(source), search_space=search[0])
        study["datasets"][0].update(ohlcv=str(prices), input_tf=input_tf, script_tf=script_tf,
                                    chart_timezone=zone)
        study.update(sampler=search[1], walk_forward=None)
        if hours:
            study["datasets"][0].update(aux_security_feed=str(hours), aux_security_input_tf="60")
        if constraint:
            study["objective"]["constraints"] = [constraint]
        if symbol_feeds:
            study["symbol_feeds"] = str(symbol_feeds)

        def prepare(**options):
            file = self.folder / "study.json"
            file.write_text(json.dumps(study, indent=2), encoding="utf-8")
            return prepare_run(
                file, ENGINE, args.output / "cache", native=args.native, syminfo=syminfo,
                session_calendar=session_calendar, **options
            )

        self.study_command, artifact = prepare()
        study["walk_forward"] = walk
        command, _ = prepare(output_dir=self.folder / "walk")
        self.modes = json.loads(run(command, code))["modes"]

        plugin = Path(artifact["plugin"])
        self.report_command = [
            sys.executable,
            report_script(args.folder, command[command.index("--window-plan") + 1]),
            *("--so", plugin, "--generated-cpp", artifact["generated_cpp"], "--transpiled", "true"),
            *("--request-feed-inventory", plugin.parent / "request_feed_inventory.json"),
            *("--input-tf", input_tf, "--script-tf", script_tf, "--chart-tz", zone),
            *("--report-policy", "selected-window/v1"),
            *(("--syminfo", report_syminfo or syminfo) if syminfo else ()),
            *(("--symbol-feeds", symbol_feeds) if symbol_feeds else ()),
            *(("--aux-security-feed", hours, "--aux-security-input-tf", "60") if hours else ()),
        ]

    def joined(self, file, window):
        """The rows of a window in one of the two joined files."""
        path = self.folder / "walk" / window["mode"] / file
        rows = [json.loads(row) for row in path.read_text(encoding="utf-8").splitlines()]
        return [row for row in rows if row["window"] == window["window"]]

    def train_by_hand(self, window, folder):
        """Runs the plain study over a window's training."""
        part = window["training"]
        prices = write_prices(folder / "training.csv", self.rows, part["first_row_ms"],
                              part["last_row_ms"] + 1)
        command = list(self.study_command)
        command[command.index("--ohlcv") + 1] = prices
        outputs = ("--output", folder / "study.json", "--trials-file", folder / "trials.jsonl")
        run([*command, *outputs])

    def trade_by_hand(self, window, folder):
        """Gives the engine's own report of a window's best parameters over its test."""
        test = window["test"]
        first_ms = self.modes[window["mode"]]["windows"][0]["training"]["first_row_ms"]
        end = self.times.index(test["last_row_ms"]) + 1
        rows, start_ms = self.rows[:end], test["start_ms"]
        # A row behind the close belongs to the bar before it, and its time can be the test's end.
        end_ms = max(test["end_ms"], test["last_row_ms"] + 1)
        before_ms = self.times[self.times.index(test["first_row_ms"]) - 1] + 1
        if self.rows_are_bars:
            # The planner counts such a row with its bar, but a run counts it by its own time.
            start_ms = max(start_ms, before_ms)
        asked = test["warmup_bars_asked"]
        if asked is not None and asked < 2:
            try:
                self.report(folder, rows, first_ms, start_ms, end_ms, window)
            except AssertionError:
                # So few rows show an earlier evening for the opening of the test's first bar than
                # the whole file, and the tool counts that bar as one before the test. The window
                # has to begin at that evening, which a run over the test's own rows tells.
                own = self.report(folder, rows, test["first_row_ms"], before_ms, end_ms)
                start_ms = own["equity_curve"][1]["time_ms"]
                require(start_ms < test["start_ms"], f"{self.name}: the tool fails without a reason")
        for later in self.times[end - 1:]:
            if later != test["last_row_ms"]:
                # No row shows the end of the last chart bar. A row with the last price and the time
                # of the next one does, or if that isn't enough, one with the time of a later one.
                close = rows[end - 1].split(",")[4]
                rows = [*rows[:end], f"{later},{close},{close},{close},{close},0"]
                end_ms = max(test["end_ms"], later + 1)
            report = self.report(folder, rows, first_ms, start_ms, end_ms, window)
            # The curve has the account at the start and then a point for every bar.
            if len(report["equity_curve"]) == test["chart_bars"] + 1:
                return report
        raise AssertionError(f"{self.name}: no report has {test['chart_bars']} bars")

    def report(self, folder, rows, first_ms, start_ms, end_ms, window=None):
        """The engine's own report over these rows, with the best parameters of a window, its account
        and its warm-up, or with none of them."""
        prices = write_prices(folder / "test.csv", rows, first_ms)
        inputs, overrides, warmup = {}, {}, 0
        if window:
            inputs = window["best_trial"]["parameters"]
            overrides = {"initial_capital": window["capital_before"]}
            asked = window["test"]["warmup_bars_asked"]
            warmup = len(rows) if asked is None else asked  # there are no more bars than rows
        text = run([
            *self.report_command,
            *("--ohlcv", prices, "--fed-start-ms", min(first_ms, start_ms)),
            *("--window-start-ms", start_ms, "--window-end-ms", end_ms),
            *("--preroll-bars", warmup, "--inputs", json.dumps(inputs)),
            *("--overrides", json.dumps(overrides)),
        ])
        (folder / "report.json").write_text(text, encoding="utf-8")
        return json.loads(text)

    def bars_of_the_whole_file(self):
        """When the chart bars open that one run over the whole file runs, by the engine's report."""
        start_ms = self.times[0] - 40 * DAY
        report = self.report(self.folder, self.rows, self.times[0], start_ms, self.times[-1] + 1)
        return [point["time_ms"] for point in report["equity_curve"][1:]]

    def compare(self, window):
        """Does a window by hand, compares everything, and gives the engine's report."""
        mode, number = window["mode"], window["window"]
        what = f"{self.name}, {mode} window {number}"
        same(f"{what}, status", window["status"], "traded")
        by_hand = self.folder / f"{mode}-{number}"
        by_hand.mkdir()

        self.train_by_hand(window, by_hand)
        there = self.folder / "walk" / mode / f"window-{number:04}"
        for name in ("study.json", "trials.jsonl"):
            equal = (there / name).read_bytes() == (by_hand / name).read_bytes()
            require(equal, f"{what}: {there / name} isn't {by_hand / name}")
        study = json.loads((by_hand / "study.json").read_text(encoding="utf-8"))
        best = {trial["trial_id"]: trial for trial in study["trials"]}[study["best_trial_id"]]
        found = window["best_trial"]
        same(f"{what}, best trial", found, {name: best[name] for name in found})

        report = self.trade_by_hand(window, by_hand)
        figures, points = figures_of(report), report["equity_curve"]
        same(f"{what}, figures", window["metrics"], figures)
        # The account at the start of a later test stands on the joined curve already.
        curve = without(self.joined("curve.jsonl", window), "window")
        same(f"{what}, curve", curve, points if number == 1 else points[1:])
        # The names of the orders aren't in the engine's report, and its number of an entry isn't
        # in ours.
        names = ("window", "entry_id", "entry_comment", "exit_id", "exit_comment")
        trades = without(self.joined("trades.jsonl", window), *names)
        same(f"{what}, trades", trades, without(report["trades"], "entry_incarnation"))
        # A bar with a fill has the fill's price on the curve. What is open counts at the close.
        open_profit = figures["metrics.equity.open_pl"] - points[-1]["open_profit"]
        same(f"{what}, capital", window["capital_after"], points[-1]["equity"] + open_profit)
        return report

    def count_bars(self, opens):
        """Requires that of the chart bars that open at these times each one from the first test's
        start to the last one's end is in one test, as planned and as run, and counts them."""
        windows = self.modes["rolling"]["windows"]
        # The joined curve has the account at the first test's start, then a point for every bar.
        times = [row["time_ms"] for window in windows for row in self.joined("curve.jsonl", window)]
        begin, end = windows[0]["test"]["start_ms"], windows[-1]["test"]["end_ms"]
        same(f"{self.name}, the bars of the tests", times[1:],
             [open_ms for open_ms in opens if begin <= open_ms < end])
        counted = sum(window["test"]["chart_bars"] for window in windows)
        same(f"{self.name}, the planned bars of the tests", counted, len(times) - 1)
        return counted

    def compare_all(self):
        """Compares every window of every mode, four each, and gives the trades of all."""
        trades = []
        for mode, result in self.modes.items():
            same(f"{self.name}, {mode} windows", len(result["windows"]), 4)
            for window in result["windows"]:
                self.compare(window)
                trades += self.joined("trades.jsonl", window)
        return trades


def every_sampler(args):
    """Every sampler, both modes, and a strategy that trades both ways."""
    walk = {"mode": "both", "train": {"days": 30}, "gap": {"days": 2}, "test": {"days": 25}}
    rows = price_rows(1, FIRST, 24 * 135, HOUR)
    for name, search in SEARCHES.items():
        trades = Case(args, name, BOTH_WAYS, search, walk, rows).compare_all()
        entries = sorted({(row["side"], row["entry_id"]) for row in trades})
        same(f"{name}, entries", entries, [("long", "Long"), ("short", "Short")])
        exits = {row["exit_id"] for row in trades}
        require({"Long stop", "Short stop"} <= exits, f"{name}: not every stop was hit: {exits}")
        still_open = sum(row["open_at_end"] for row in trades)
        require(still_open, f"{name}: no test ends with an open position")
        print(
            f"PASS {name}: the 8 windows of both modes are what a plain study and the engine's "
            f"report give, {len(trades)} trades, {still_open} of them open at a test's end",
            flush=True,
        )


def one_window(args):
    """With one window the figures over all tests are those of the engine's report."""
    walk = {"mode": "rolling", "train": {"months": 2}, "test": {"months": 4}}
    for zone in ("UTC", "America/New_York"):
        name = "one-window-" + zone.rsplit("/", 1)[-1]
        syminfo = args.folder / f"{name}.json"
        syminfo.write_text(json.dumps({"timezone": zone, "mintick": 0.01}), encoding="utf-8")
        first_ms = int(datetime(2024, 1, 1, tzinfo=ZoneInfo(zone)).timestamp()) * 1000
        rows = price_rows(3, first_ms, 24 * 190, HOUR)
        case = Case(
            args, name, BOTH_WAYS, SEARCHES["grid"], walk, rows, zone=zone, syminfo=syminfo
        )
        (window,) = case.modes["rolling"]["windows"]
        report = case.compare(window)
        figures = figures_of(report)
        start = report["equity_curve"][0]["equity"]
        # The report's net profit is without what is still open.
        net_profit = figures["metrics.all.net_profit"] + figures["metrics.equity.open_pl"]
        expected = {
            "start_capital": start,
            "end_capital": window["capital_after"],
            "net_profit": net_profit,
            "net_profit_pct": net_profit / start * 100,
            "open_trades": sum(row["open_at_end"] for row in report["trades"]),
        }
        for group, names in FIGURES_OF_ALL.items():
            expected.update({figure: figures[f"{group}.{figure}"] for figure in names})
        require(None not in expected.values(), f"{name}: a figure doesn't exist: {expected}")
        same(f"{name}, summary", case.modes["rolling"]["summary"], expected)
        shown = {figure: expected[figure] for figure in ("sharpe_monthly", "sortino_bar", "cagr")}
        print(
            f"PASS {name}: the {len(expected)} figures over all tests are those of the engine's "
            f"report, among them {json.dumps(shown)}",
            flush=True,
        )


def another_symbol(args):
    """A strategy that does nothing without the daily bars of another symbol."""
    write_prices(args.folder / "other-1D.csv", price_rows(5, FIRST - 40 * DAY, 175, DAY))
    facts = {"tickerid": "TEST:OTHER", "type": "crypto", "currency": "USD", "mintick": 0.01,
             "timezone": "UTC", "session": "24x7"}
    other = {"syminfo": facts, "feeds": {"1D": "other-1D.csv"}}
    index = args.folder / "other.json"
    index.write_text(json.dumps({"symbols": {"TEST:OTHER": other}}), encoding="utf-8")
    walk = {"mode": "rolling", "train": {"days": 30}, "gap": {"days": 2}, "test": {"days": 25}}
    search = ({"Length": STEPS["Length"]}, {"kind": "grid", "seed": 17, "trials": 6})
    rows = price_rows(4, FIRST, 6 * 135, 4 * HOUR)
    case = Case(
        args, "another-symbol", ON_ANOTHER_SYMBOL, search, walk, rows, input_tf="240",
        symbol_feeds=index,
    )
    trades = case.compare_all()
    require(trades, "no trade on the bars of the other symbol")
    print(
        f"PASS another symbol: the 4 windows are what a plain study and the engine's report give, "
        f"{len(trades)} trades",
        flush=True,
    )


def finer_bars(args):
    """A strategy on bars of four hours that asks for the first hour of each."""
    rows = price_rows(16, FIRST, 24 * 135, HOUR)
    hours = write_prices(args.folder / "hours.csv", rows)
    bars = []
    for place in range(0, len(rows), 4):
        four = [[float(number) for number in row.split(",")[1:5]] for row in rows[place : place + 4]]
        opens, highs, lows, closes = zip(*four)
        time_ms = FIRST + place * HOUR
        bars.append(f"{time_ms},{opens[0]},{max(highs)},{min(lows)},{closes[-1]},4")
    facts = {"tickerid": "TEST:CHART", "timezone": "UTC", "session": "24x7", "mintick": 0.01}
    syminfo = args.folder / "chart.json"
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    walk = {"mode": "rolling", "train": {"days": 30}, "gap": {"days": 2}, "test": {"days": 25}}
    search = ({"Length": STEPS["Length"]}, {"kind": "grid", "seed": 17, "trials": 6})
    trades = Case(args, "finer-bars", ON_FINER_BARS, search, walk, bars, input_tf="240",
                  syminfo=syminfo, hours=hours).compare_all()
    require(trades, "no trade on the finer bars")
    print(
        f"PASS finer bars: the 4 windows are what a plain study and the engine's report give, "
        f"{len(trades)} trades",
        flush=True,
    )


def market_days(args, name, off, short, seed, first_ms, hours):
    """A market open from 9 to 17 on week days, with days off and days that close at 11. Gives the
    file of these facts and the hourly rows of its open hours."""
    facts = {"timezone": "UTC", "mintick": 0.01, "session": "0900-1700", "session_holidays": off,
             "session_corrections": [[day, "0900-1100"] for day in short]}
    syminfo = args.folder / f"{name}.json"
    syminfo.write_text(json.dumps(facts), encoding="utf-8")

    def open_at(row):
        at = datetime.fromtimestamp(int(row.split(",", 1)[0]) / 1000, ZoneInfo("UTC"))
        day = at.year * 10000 + at.month * 100 + at.day
        return at.weekday() < 5 and day not in off and 9 <= at.hour < (11 if day in short else 17)

    return syminfo, [row for row in price_rows(seed, first_ms, hours, HOUR) if open_at(row)]


def days_off(args):
    """A market with days off and short days: the windows are planned over its days."""
    # Days off and short days stand at the month ends, where the windows are cut.
    off = [20240201, 20240329, 20240501]
    short = [20240131, 20240229, 20240328, 20240430, 20240531]
    syminfo, rows = market_days(args, "days-off", off, short, 6, FIRST, 24 * 192)
    walk = {"mode": "rolling", "train": {"months": 2}, "test": {"months": 1}}
    trades = Case(args, "days-off", BOTH_WAYS, SEARCHES["grid"], walk, rows,
                  syminfo=syminfo).compare_all()
    require(trades, "no trade on the market with days off")
    print(
        f"PASS days off: the 4 windows of a market with days off and short days are what a plain "
        f"study and the engine's report give, {len(trades)} trades",
        flush=True,
    )


def year_turn(args):
    """Windows cut over the turn of the year, with days off and short days at the cuts: every
    chart bar of the tests is in one of them, and in one only."""
    off = [20231225, 20240101]
    short = [20231222, 20231229]
    syminfo, rows = market_days(args, "year-turn", off, short, 8, NOVEMBER, 24 * 162)
    walk = {"mode": "rolling", "train": {"months": 1}, "test": {"months": 1}}
    case = Case(args, "year-turn", BOTH_WAYS, SEARCHES["grid"], walk, rows, syminfo=syminfo)
    trades = case.compare_all()
    require(trades, "no trade over the turn of the year")

    windows = case.modes["rolling"]["windows"]
    for before, after in zip(windows, windows[1:]):
        same("year turn, a test begins where the last one ended", after["test"]["start_ms"],
             before["test"]["end_ms"])

    def bar_of(row):
        """The opening of the four-hour bar of a row: the bars open at 9 and at 13."""
        at = int(row.split(",", 1)[0])
        return at - at % DAY + (9 if at % DAY < 13 * HOUR else 13) * HOUR

    # The joined curve has the account at the first test's start, then a point for every bar.
    times = [point["time_ms"] for window in windows for point in case.joined("curve.jsonl", window)]
    begin, end = windows[0]["test"]["start_ms"], windows[-1]["test"]["end_ms"]
    bars = sorted({bar_of(row) for row in rows})
    same("year turn, the bars of the tests", times[1:], [bar for bar in bars if begin <= bar < end])
    print(
        f"PASS year turn: the 4 windows over the turn of the year are what a plain study and the "
        f"engine's report give, each of the {len(times) - 1} chart bars of their tests once",
        flush=True,
    )


def daily_chart(args):
    """A daily chart over hourly rows, which the planner of engines up to 1.16.0 refused: the
    windows are cut between its days, and each day of the tests is in one of them."""
    off = [20240201, 20240329, 20240501]
    short = [20240131, 20240229, 20240328, 20240430, 20240531]
    syminfo, rows = market_days(args, "daily", off, short, 9, FIRST, 24 * 192)
    walk = {"mode": "rolling", "train": {"months": 2}, "test": {"months": 1}}
    case = Case(args, "daily", BOTH_WAYS, SEARCHES["grid"], walk, rows, syminfo=syminfo,
                script_tf="1D")
    trades = case.compare_all()
    require(trades, "no trade on the daily chart")

    windows = case.modes["rolling"]["windows"]
    times = [point["time_ms"] for window in windows for point in case.joined("curve.jsonl", window)]
    begin, end = windows[0]["test"]["start_ms"], windows[-1]["test"]["end_ms"]
    # A day's bar opens with the session, at 9.
    opens = sorted({int(row.split(",", 1)[0]) // DAY * DAY + 9 * HOUR for row in rows})
    same("daily chart, the days of the tests", [time // DAY for time in times[1:]],
         [day // DAY for day in opens if begin <= day < end])
    print(
        f"PASS daily chart: the 4 windows of a daily chart are what a plain study and the "
        f"engine's report give, each of the {len(times) - 1} days of their tests once",
        flush=True,
    )


def listed_market(args, name, first, last):
    """A market that lists its trading days: every week day between two dates that is no holiday in
    Shanghai, from 9:30 to 15:00. Gives the options that a case needs for it, and the days as
    pairs of their opening and closing times."""
    days = []
    day = date.fromisoformat(first)
    while day <= date.fromisoformat(last):
        if day.weekday() < 5 and not any(a <= day.isoformat() <= b for a, b in HOLIDAYS):
            midnight = datetime(day.year, day.month, day.day, tzinfo=SHANGHAI)
            start_ms = int(midnight.timestamp()) * 1000
            days.append([start_ms + 9 * HOUR + HOUR // 2, start_ms + 15 * HOUR])
        day += timedelta(days=1)
    facts = {"tickerid": "TEST:LISTED", "type": "stock", "timezone": SHANGHAI.key,
             "session": "0930-1500", "mintick": 0.01}
    calendar = {"schema": "pineforge-symbol-calendar/v1", "symbol": facts["tickerid"],
                "sessions": days}
    # The engine's report has no option for a calendar. It reads the days among the facts.
    numbers = {"symbol_calendar_days": len(days)}
    for number, (open_ms, close_ms) in enumerate(days):
        numbers[f"symbol_calendar_open:{number}"] = open_ms
        numbers[f"symbol_calendar_close:{number}"] = close_ms
    options = {"zone": SHANGHAI.key}
    for option, document in (
        ("syminfo", facts),
        ("session_calendar", calendar),
        ("report_syminfo", {**facts, "syminfo_metadata": numbers}),
    ):
        options[option] = args.folder / f"{name}-{option}.json"
        options[option].write_text(json.dumps(document), encoding="utf-8")
    return options, days


def weeks_and_months(args):
    """Charts of weeks and of months made from the days of a market that lists them. The first test
    on the weeks begins in a week without a trading day, and the tests on the months around months
    that open late. Each week and each month of the tests is in one of them."""
    steps = {
        "Length": {"kind": "integer", "low": 2, "high": 5, "step": 1},
        "Stop": {"kind": "real", "low": 2.0, "high": 8.0, "step": 3.0},
    }
    search = (steps, {"kind": "grid", "seed": 17, "trials": 12})
    for name, script_tf, first, last, train, test in (
        ("weeks", "1W", "2023-08-14", "2024-10-31", 6, 2),
        ("months", "1M", "2022-10-10", "2024-11-29", 12, 3),
    ):
        market, days = listed_market(args, name, first, last)
        walk = {"mode": "rolling", "train": {"months": train}, "test": {"months": test}}
        rows = prices_at(10, [open_ms for open_ms, _ in days])
        case = Case(args, name, BOTH_WAYS, search, walk, rows, input_tf="1D", script_tf=script_tf,
                    **market)
        trades = case.compare_all()
        require(trades, f"{name}: no trade")

        # A week or a month opens with its first trading day.
        opens = {}
        for open_ms, _ in days:
            at = datetime.fromtimestamp(open_ms / 1000, SHANGHAI)
            opens.setdefault(at.isocalendar()[:2] if name == "weeks" else (at.year, at.month), open_ms)
        counted = case.count_bars(opens.values())
        print(
            f"PASS {name}: the 4 windows of a chart of {name} made from listed days are what a "
            f"plain study and the engine's report give, each of the {counted} {name} of their "
            f"tests once",
            flush=True,
        )


def evening_openings(args):
    """A market that is open from 17:00 to 16:00 in Chicago, so that a day opens on the evening
    before: a daily chart and one of four hours. Each bar of the tests is in one of them."""
    zone = ZoneInfo("America/Chicago")
    syminfo = args.folder / "evenings.json"
    facts = {"type": "futures", "timezone": zone.key, "session": "1700-1600", "mintick": 0.01}
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    first_ms = int(datetime(2024, 1, 1, 17, tzinfo=zone).timestamp()) * 1000
    open_hours = []  # when each hour opens, its trading day, and its place in that day
    for time_ms in range(first_ms, first_ms + 192 * DAY, HOUR):
        # From 17:00 on it is the next day that trades. Its hours are counted from there.
        at = datetime.fromtimestamp(time_ms / 1000, zone) + timedelta(hours=7)
        if at.weekday() < 5 and at.hour != 23:
            open_hours.append((time_ms, at.date(), at.hour))
    rows = prices_at(11, [time_ms for time_ms, _, _ in open_hours])
    walk = {"mode": "rolling", "train": {"months": 2}, "test": {"months": 1}}
    for name, script_tf, hours in (("evenings-daily", "1D", 24), ("evenings-4h", "240", 4)):
        case = Case(args, name, BOTH_WAYS, SEARCHES["grid"], walk, rows, zone=zone.key,
                    syminfo=syminfo, script_tf=script_tf)
        trades = case.compare_all()
        require(trades, f"{name}: no trade")
        opens = {}
        for time_ms, day, hour in open_hours:
            opens.setdefault((day, hour // hours), time_ms)
        counted = case.count_bars(opens.values())
        print(
            f"PASS {name}: the 4 windows of a market that opens on the evening before are what a "
            f"plain study and the engine's report give, each of the {counted} bars of their tests "
            f"once",
            flush=True,
        )


def no_bar_lost(args, name, opens, *settings, **options):
    """Compares the windows of a case, counts the chart bars of its tests, and does the same tests
    without a trade: the joined curve has each of their bars, too. Without `opens` the bars are those
    of one run over the whole file."""
    case = Case(args, name, BOTH_WAYS, *settings, **options)
    trades = case.compare_all()
    require(trades, f"{name}: no trade")
    opens = list(opens or case.bars_of_the_whole_file())
    counted = case.count_bars(opens)
    # No trial has so many trades, so no window has one to test.
    untraded = Case(args, f"{name}-untraded", BOTH_WAYS, *settings, **options, code=2,
                    constraint="metrics.all.num_trades >= 1000000")
    for window in untraded.modes["rolling"]["windows"]:
        same(f"{name}, status without a trade", window["status"], "no_feasible_trial")
    same(f"{name}, bars without a trade", untraded.count_bars(opens), counted)
    print(
        f"PASS {name}: the 4 windows are what a plain study and the engine's report give, each of "
        f"the {counted} bars of their tests once, with trades and without",
        flush=True,
    )


def holiday_trading(args):
    """Futures trade on Labor Day until noon. That counts for Tuesday, whose bar opens on Sunday,
    and a test begins on the Monday between."""
    zone = ZoneInfo("America/Chicago")
    facts = {"type": "futures", "timezone": zone.key, "session": "1700-1600", "mintick": 0.01,
             "session_holidays": [20240902]}
    syminfo = args.folder / "holiday-trading.json"
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    first_ms = int(datetime(2024, 4, 2, tzinfo=zone).timestamp()) * 1000
    labor_day, tuesday = date(2024, 9, 2), date(2024, 9, 3)
    times, opens = [], {}
    for time_ms in range(first_ms, first_ms + 187 * DAY, HOUR):
        at = datetime.fromtimestamp(time_ms / 1000, zone) + timedelta(hours=7)
        day = at.date()
        if at.weekday() < 5 and at.hour < (19 if day == labor_day else 23):
            times.append(time_ms)
            opens.setdefault(tuesday if day == labor_day else day, time_ms)
    walk = {"mode": "rolling", "train": {"months": 2}, "test": {"months": 1}}
    no_bar_lost(args, "holiday-trading", opens.values(), SEARCHES["grid"], walk,
                prices_at(12, times), zone=zone.key, syminfo=syminfo, script_tf="1D")


def dates_alone(args):
    """Days whose rows are stamped at midnight, on a market that opens at 9:30: charts of days,
    weeks and months."""
    zone = ZoneInfo("America/New_York")
    syminfo = args.folder / "dates-alone.json"
    facts = {"timezone": zone.key, "session": "0930-1600", "mintick": 0.01}
    syminfo.write_text(json.dumps(facts), encoding="utf-8")

    def at(day, minutes=0):
        midnight = datetime(day.year, day.month, day.day, tzinfo=zone)
        return int(midnight.timestamp()) * 1000 + minutes * 60_000

    steps = {
        "Length": {"kind": "integer", "low": 2, "high": 5, "step": 1},
        "Stop": {"kind": "real", "low": 2.0, "high": 8.0, "step": 3.0},
    }
    few_bars = (steps, {"kind": "grid", "seed": 17, "trials": 12})
    for name, script_tf, seed, first, last, train, test, search in (
        ("dates-days", "1D", 14, date(2024, 1, 1), date(2024, 7, 5), 2, 1, SEARCHES["grid"]),
        ("dates-weeks", "1W", 14, date(2023, 1, 2), date(2024, 3, 8), 6, 2, few_bars),
        ("dates-months", "1M", 21, date(2022, 1, 3), date(2024, 1, 5), 12, 3, few_bars),
    ):
        days = [first + timedelta(days=number) for number in range((last - first).days + 1)]
        days = [day for day in days if day.weekday() < 5]
        opens = {}
        for day in days:
            # A day of its own shows its row's time, a longer bar the opening of its first day.
            bar = {"1D": day, "1W": day.isocalendar()[:2], "1M": (day.year, day.month)}[script_tf]
            opens.setdefault(bar, at(day, 0 if script_tf == "1D" else 9 * 60 + 30))
        walk = {"mode": "rolling", "train": {"months": train}, "test": {"months": test},
                "start_ms": at(first.replace(day=1))}
        no_bar_lost(args, name, opens.values(), search, walk, prices_at(seed, map(at, days)),
                    input_tf="1D", zone=zone.key, syminfo=syminfo, script_tf=script_tf)


def dates_elsewhere(args):
    """Weeks and months from days whose rows bear another time than the opening or the midnight of
    the market: UTC's midnight, the close, or the date of a day that opens on the evening before."""
    new_york, chicago = ZoneInfo("America/New_York"), ZoneInfo("America/Chicago")
    steps = {
        "Length": {"kind": "integer", "low": 2, "high": 5, "step": 1},
        "Stop": {"kind": "real", "low": 2.0, "high": 8.0, "step": 3.0},
    }
    search = (steps, {"kind": "grid", "seed": 17, "trials": 12})
    for name, script_tf, seed, zone, session, stamp_zone, hour in (
        ("utc-weeks", "1W", 14, new_york, "0930-1600", ZoneInfo("UTC"), 0),
        ("utc-months", "1M", 21, new_york, "0930-1600", ZoneInfo("UTC"), 0),
        ("closes-weeks", "1W", 14, new_york, "0930-1600", new_york, 16),
        ("evening-weeks", "1W", 14, chicago, "1700-1600", chicago, 0),
        ("evening-months", "1M", 21, chicago, "1700-1600", chicago, 0),
    ):
        weeks = script_tf == "1W"
        first, last = (date(2023, 1, 2), date(2024, 3, 8)) if weeks else (date(2022, 1, 3), date(2024, 1, 5))
        days = [first + timedelta(days=number) for number in range((last - first).days + 1)]
        times = [
            int(datetime(day.year, day.month, day.day, hour, tzinfo=stamp_zone).timestamp()) * 1000
            for day in days if day.weekday() < 5
        ]
        syminfo = args.folder / f"{name}.json"
        kind = "futures" if zone is chicago else "stock"
        facts = {"type": kind, "timezone": zone.key, "session": session, "mintick": 0.01}
        syminfo.write_text(json.dumps(facts), encoding="utf-8")
        start = datetime(first.year, first.month, 1, tzinfo=zone)
        walk = {"mode": "rolling", "train": {"months": 6 if weeks else 12},
                "test": {"months": 2 if weeks else 3}, "start_ms": int(start.timestamp()) * 1000}
        no_bar_lost(args, name, None, search, walk, prices_at(seed, times), input_tf="1D",
                    zone=zone.key, syminfo=syminfo, script_tf=script_tf)


def outside_the_hours(args):
    """Days and four hours from rows of 30 minutes that begin at 4:00 and end at 20:00, on a market
    that is open from 9:30 to 16:00. The file begins behind the first bar's opening."""
    zone = ZoneInfo("America/New_York")
    syminfo = args.folder / "outside.json"
    facts = {"type": "stock", "timezone": zone.key, "session": "0930-1600", "mintick": 0.01}
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    first = datetime(2024, 1, 2, tzinfo=zone)
    times = []
    for number in range(186):
        day = first + timedelta(days=number)
        if day.weekday() < 5:
            times += [int((day + timedelta(minutes=minute)).timestamp()) * 1000
                      for minute in range(240, 1200, 30)]
    walk = {"mode": "rolling", "train": {"months": 2}, "test": {"months": 1},
            "start_ms": int(datetime(2024, 1, 1, tzinfo=zone).timestamp()) * 1000}
    for name, script_tf in (("outside-days", "1D"), ("outside-4h", "240")):
        no_bar_lost(args, name, None, SEARCHES["grid"], walk, prices_at(9, times), input_tf="30",
                    zone=zone.key, syminfo=syminfo, script_tf=script_tf)


def closing_rows(args):
    """A chart of 30 minutes whose rows are its bars, on a market that gives its closing price in a row
    of its own behind the close. Every window begins exactly at such a row, which belongs to the bar
    before it."""
    zone = ZoneInfo("Asia/Taipei")
    syminfo = args.folder / "closing.json"
    facts = {"type": "futures", "timezone": zone.key, "session": "0845-1345E0845-1346", "mintick": 0.01}
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    times = []
    for number in range(91):
        day = datetime(2024, 1, 2, tzinfo=zone) + timedelta(days=number)
        if day.weekday() < 5:
            times += [int((day + timedelta(minutes=525 + 30 * place)).timestamp()) * 1000
                      for place in range(11)]
    walk = {"mode": "rolling", "train": {"bars": 11 * 24 + 10}, "test": {"bars": 11 * 10}}
    no_bar_lost(args, "closing-rows", None, SEARCHES["grid"], walk, prices_at(9, times), input_tf="30",
                zone=zone.key, syminfo=syminfo, script_tf="30")


def nights_before_days_off(args):
    """Taiwanese futures, from 15:00 to 5:00 and from 8:45 to 13:45, on charts of days and weeks. The
    night in front of a day off counts for the day behind it, and nobody lists the days off. The last
    file ends three rows behind such a night, and the last test needs the first of them."""
    zone = ZoneInfo("Asia/Taipei")
    syminfo = args.folder / "nights.json"
    facts = {"type": "futures", "timezone": zone.key, "session": "1500-0500,0845-1345", "mintick": 0.01}
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    off = {"2024-01-01", "2024-02-28", "2024-03-29", "2024-04-04", "2024-04-05", "2024-05-01"}
    off |= {f"2024-02-{day:02}" for day in range(6, 15)}
    steps = {
        "Length": {"kind": "integer", "low": 2, "high": 5, "step": 1},
        "Stop": {"kind": "real", "low": 2.0, "high": 8.0, "step": 3.0},
    }
    few_bars = (steps, {"kind": "grid", "seed": 17, "trials": 12})
    for name, script_tf, search, first, last, off_too in (
        ("nights-days", "1D", SEARCHES["grid"], (2023, 10, 2), (2024, 5, 1), None),
        ("nights-weeks", "1W", few_bars, (2023, 10, 2), (2024, 5, 1), None),
        ("nights-cut", "1W", few_bars, (2023, 7, 3), (2024, 2, 5, 10), "2024-02-02"),
    ):
        first_day, end = datetime(*first, tzinfo=zone), datetime(*last, tzinfo=zone)
        times = []
        for number in range((end - first_day).days + 1):
            day = first_day + timedelta(days=number)
            if day.weekday() < 5 and day.date().isoformat() not in off | {off_too}:
                times += [int((day + timedelta(minutes=minute)).timestamp()) * 1000
                          for minute in (*range(525, 825, 30), *range(900, 1740, 30))]
        times = [time_ms for time_ms in times if time_ms < end.timestamp() * 1000]
        start = first_day.replace(day=1)
        walk = {"mode": "rolling", "train": {"months": 3}, "test": {"months": 1},
                "start_ms": int(start.timestamp()) * 1000}
        no_bar_lost(args, name, None, search, walk, prices_at(9, times), input_tf="30",
                    zone=zone.key, syminfo=syminfo, script_tf=script_tf)


def short_tests(args):
    """Tests of one week with a warm-up of no bar and of one, on hours that leave open on which
    evening a Monday opens. Weeks whose Monday is off can't say it. Alone they show Friday's evening
    where the whole file shows Sunday's, but they belong to their tests all the same."""
    zone = ZoneInfo("America/Chicago")
    syminfo = args.folder / "short.json"
    facts = {"type": "futures", "timezone": zone.key, "session": "1900-0745,0830-1320", "mintick": 0.01}
    syminfo.write_text(json.dumps(facts), encoding="utf-8")
    off = {"2023-11-23", "2023-12-25", "2024-01-01", "2024-01-15", "2024-02-19"}
    weeks = {}  # of every row the week of the day that it counts for
    for number in range(118):
        day = datetime(2023, 10, 1, tzinfo=zone) + timedelta(days=number)
        if day.weekday() < 5 and day.date().isoformat() not in off:
            for minute in (*range(-300, 465, 60), *range(510, 800, 60)):
                time_ms = int((day + timedelta(minutes=minute)).timestamp()) * 1000
                weeks[time_ms] = day.isocalendar()[:2]
    steps = {
        "Length": {"kind": "integer", "low": 2, "high": 5, "step": 1},
        "Stop": {"kind": "real", "low": 2.0, "high": 8.0, "step": 3.0},
    }
    search = (steps, {"kind": "grid", "seed": 17, "trials": 12})
    # Twelve weeks can be too few for a trade. A trial without one will do, too.
    any_trial = "metrics.all.num_trades >= 0"
    for warmup in (0, 1):
        name = f"short-tests-{warmup}"
        walk = {"mode": "rolling", "train": {"weeks": 12}, "test": {"weeks": 1},
                "warmup_bars": warmup,
                "start_ms": int(datetime(2023, 10, 7, tzinfo=zone).timestamp()) * 1000}
        case = Case(args, name, BOTH_WAYS, search, walk, prices_at(9, weeks), zone=zone.key,
                    syminfo=syminfo, script_tf="1W", constraint=any_trial)
        case.compare_all()
        for window in case.modes["rolling"]["windows"]:
            test = window["test"]
            rows = [week for time_ms, week in weeks.items()
                    if test["first_row_ms"] <= time_ms <= test["last_row_ms"]]
            same(f"{name}, window {window['window']}, bars", test["chart_bars"], 1)
            same(f"{name}, window {window['window']}, rows", test["rows"], len(rows))
            require(len(set(rows)) == 1, f"{name}: a test has rows of the weeks {set(rows)}")
            points = case.joined("curve.jsonl", window)[-1:]
            shown = datetime.fromtimestamp(points[0]["time_ms"] / 1000, zone) + timedelta(days=3)
            same(f"{name}, the week on the curve", shown.isocalendar()[:2], rows[0])
        print(f"PASS {name}: each of the 4 tests has its one week, as in the engine's report",
              flush=True)


def slow_average(args):
    """An average of thirty days on a chart of five minutes. It is there from a test's first bar on,
    since every bar before the test warms the strategy up. With 5000 bars, which are 17 days, it is
    missing in the whole of a test of ten days."""
    search = ({"Length": STEPS["Length"]}, {"kind": "grid", "seed": 17, "trials": 6})
    rows = price_rows(15, FIRST, 288 * 100, 5 * MINUTE)
    walk = {"mode": "rolling", "train": {"days": 60}, "test": {"days": 10}}
    counts = []
    for name, warmup in (("slow-average", {}), ("slow-average-5000", {"warmup_bars": 5000})):
        case = Case(args, name, WITH_A_SLOW_AVERAGE, search, {**walk, **warmup}, rows,
                    input_tf="5", script_tf="5")
        counts.append(len(case.compare_all()))
    require(counts[0] > 0, "no trade although the slow average is there")
    same("trades without the slow average", counts[1], 0)
    print(
        f"PASS slow average: the 4 windows are what a plain study and the engine's report give, "
        f"{counts[0]} trades, and none where the average is missing",
        flush=True,
    )


def missing_hours(args):
    """The last hours before a test's end have no row, on a chart of four hours and of days."""
    walk = {"mode": "rolling", "train": {"days": 30}, "test": {"days": 25}}
    for name, script_tf, step_ms, hours in (
        ("missing-hour", "240", 4 * HOUR, 1), ("missing-hours", "1D", DAY, 11),
    ):
        rows = price_rows(13, FIRST, 24 * 135, HOUR)
        del rows[24 * 55 - hours : 24 * 55]
        no_bar_lost(args, name, range(FIRST, FIRST + 135 * DAY, step_ms), SEARCHES["grid"], walk,
                    rows, script_tf=script_tf)


def day_off_at_a_months_end(args):
    """Months made from days. Friday 29 March 2024 is a day off, and a test ends behind it: once
    nobody says so, and once the trading days stand among the symbol's own facts."""
    days, opens = [], {}
    day = date(2023, 1, 2)
    while day <= date(2024, 12, 31):
        if day.weekday() < 5 and day != date(2024, 3, 29):
            midnight = datetime(day.year, day.month, day.day, tzinfo=SHANGHAI)
            start_ms = int(midnight.timestamp()) * 1000
            days.append((start_ms + 9 * HOUR + HOUR // 2, start_ms + 15 * HOUR))
            opens.setdefault((day.year, day.month), days[-1][0])
        day += timedelta(days=1)
    steps = {
        "Length": {"kind": "integer", "low": 2, "high": 5, "step": 1},
        "Stop": {"kind": "real", "low": 2.0, "high": 8.0, "step": 3.0},
    }
    search = (steps, {"kind": "grid", "seed": 17, "trials": 12})
    walk = {"mode": "rolling", "train": {"months": 12}, "test": {"months": 3},
            "start_ms": int(datetime(2023, 1, 1, tzinfo=SHANGHAI).timestamp()) * 1000}
    for name, listed in (("day-off-unlisted", False), ("day-off-listed", True)):
        facts = {"timezone": SHANGHAI.key, "session": "0930-1500", "mintick": 0.01}
        if listed:
            facts["symbol_calendar_days"] = len(days)
            for number, (open_ms, close_ms) in enumerate(days):
                facts[f"symbol_calendar_open:{number}"] = open_ms
                facts[f"symbol_calendar_close:{number}"] = close_ms
        syminfo = args.folder / f"{name}.json"
        syminfo.write_text(json.dumps(facts), encoding="utf-8")
        no_bar_lost(args, name, opens.values(), search, walk,
                    prices_at(15, [open_ms for open_ms, _ in days]), input_tf="1D",
                    zone=SHANGHAI.key, syminfo=syminfo, script_tf="1M")


CASES = {
    case.__name__: case
    for case in (
        *(every_sampler, one_window, another_symbol, finer_bars),
        *(days_off, year_turn, daily_chart, weeks_and_months, evening_openings),
        *(holiday_trading, dates_alone, dates_elsewhere, outside_the_hours, closing_rows),
        *(nights_before_days_off, short_tests, missing_hours, day_off_at_a_months_end),
        slow_average,
    )
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("cases", nargs="*", metavar="CASE", help="one of " + ", ".join(CASES))
    args = parser.parse_args()
    if not CASES.keys() >= set(args.cases):
        parser.error("a CASE is one of " + ", ".join(CASES))
    args.native = args.native.resolve()
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    # A walk-forward goes on with what it finds in its folder, so every start gets a new one.
    args.folder = Path(tempfile.mkdtemp(prefix="walk-forward-", dir=args.output))
    for name in args.cases or CASES:
        CASES[name](args)


if __name__ == "__main__":
    main()
