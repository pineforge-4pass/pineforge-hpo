#!/usr/bin/env python3
"""Native-process contracts; the test plugin controls only the external engine ABI."""

from __future__ import annotations

import ast
import contextlib
import json
import os
from pathlib import Path
import re
import select
import signal
import subprocess
import sys
import tempfile
import threading
import time

from test_native_cli import invoke, require


def check_progress(result: dict, lines: list[dict]) -> None:
    expected = {trial["trial_id"]: trial for trial in result["trials"]}
    require(len(lines) == len(expected), "progress missing or duplicated terminal trials")
    require(len({trial["trial_id"] for trial in lines}) == len(lines), "duplicate progress IDs")
    require(all(expected.get(trial["trial_id"]) == trial for trial in lines),
            "progress objects differ from final trial objects")
    require(all({"failure_code", "failure_args", "failure_origin"}.issubset(trial)
                for trial in lines), "terminal records lack failure metadata")


def process(native: Path, plugin: Path, csv: Path, progress: int | None, *extra: str,
            sampler: str = "grid", workers: int = 4, max_trials: int = 120) -> subprocess.Popen:
    progress_options = ["--progress-fd", str(progress)] if progress is not None else []
    command = [str(native), "run", "--strategy", str(plugin), "--ohlcv", str(csv),
               "--objective", "metrics.all.net_profit", "--sampler", sampler,
               "--seed", "37", "--max-trials", str(max_trials), "--workers", str(workers),
               "--input-tf", "1", "--script-tf", "5", "--chart-timezone", "Asia/Taipei",
               "--bar-magnifier", "true", "--magnifier-samples", "6",
               "--magnifier-distribution", "triangle", "--int-dim", "Length", "14", "133",
               "1", *progress_options, *extra]
    return subprocess.Popen(command, pass_fds=() if progress is None else (progress,), text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)


def interrupted(native: Path, plugin: Path, csv: Path, directory: Path,
                sampler: str, signum: int | None) -> None:
    read_fd, write_fd = os.pipe()
    final = directory / "stopped.json"
    extra = ["--fixed-input", "DelayMs", "80", "--output", str(final)]
    if signum is None:
        extra.extend(("--max-wall-seconds", "0.25"))
    child = process(native, plugin, csv, write_fd, *extra, sampler=sampler)
    os.close(write_fd)
    try:
        with os.fdopen(read_fd) as progress:
            require(bool(select.select([progress], [], [])[0]), "no live progress line")
            first = json.loads(progress.readline())
            require(child.poll() is None, "progress was buffered until study exit")
            if signum is not None:
                child.send_signal(signum)
            stdout, stderr = child.communicate()
            lines = [first, *(json.loads(line) for line in progress)]
        require(child.returncode == 0, f"stop failed: {stderr}")
        result = json.loads(stdout)
        require(result == json.loads(final.read_text()), "stopped output file differs")
        require(result["stop_reason"] == ("deadline" if signum is None else "cancelled"),
                "wrong cooperative stop reason")
        require(0 < result["trials_completed"] < 120, "batch did not stop mid-run")
        require(all(trial["status"] != "pending" for trial in result["trials"]),
                "unstarted candidates were reported")
        check_progress(result, lines)
        notices = [line for line in stderr.splitlines() if "Search stopped:" in line]
        require(len(notices) == 1, f"expected one closing notice: {stderr}")
        notice = notices[0]
        cause = "time limit" if signum is None else signal.Signals(signum).name
        require(cause in notice, f"wrong stop cause: {notice}")
        require(f"Completed {len(lines)} of 120 trials." in notice, notice)
        winner = max((row for row in result["trials"] if row["feasible"]),
                     key=lambda row: (row["objective"], -row["trial_id"]))
        require(f"Best so far: trial {winner['trial_id']}, score " in notice, notice)
        if sampler == "dlib_global":
            require("--warm-start" not in notice, notice)
        else:
            require(f"--warm-start '{final}' --max-trials {120 - len(lines)} " in notice,
                    notice)
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()


def wall_timeout_contract(native: Path, plugin: Path, csv: Path, directory: Path) -> None:
    wall_seconds = 4
    grace_seconds = 1
    process_bound_seconds = 30
    wall_options = ("--max-wall-seconds", str(wall_seconds),
                    "--wall-grace-seconds", str(grace_seconds))

    def run(name: str, *extra: str, progress: int | None = None,
            max_trials: int = 2) -> tuple[int, dict, float]:
        final = directory / f"{name}.json"
        started = time.monotonic()
        child = process(native, plugin, csv, progress, *extra, "--output", str(final),
                        workers=2, max_trials=max_trials)
        try:
            stdout, stderr = child.communicate(timeout=process_bound_seconds)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
        elapsed = time.monotonic() - started
        require(elapsed < process_bound_seconds,
                f"{name} exceeded the process wall bound: {elapsed}: {stderr}")
        result = json.loads(stdout)
        require(result == json.loads(final.read_text()), f"{name} final output file differs")
        return child.returncode, result, elapsed

    def check_timeout(result: dict, unfinished_lengths: set[int]) -> None:
        require(result["stop_reason"] == "deadline", "wrong hard wall stop reason")
        timeouts = [trial for trial in result["trials"] if trial["status"] == "trial_timeout"]
        require(len(timeouts) == len(unfinished_lengths) and
                {trial["parameters"]["Length"] for trial in timeouts} == unfinished_lengths,
                "wall watchdog did not record every in-flight trial")
        require(all(trial["failure_code"] == "hpo_trial_timeout" and
                    trial["failure_origin"] == "hpo" and trial["failure_args"] == {} and
                    not trial["feasible"] and trial["objective"] is None for trial in timeouts),
                "wall timeout lacks typed unfinished-trial metadata")
        completed = [trial for trial in result["trials"] if trial["status"] == "ok"]
        require(len(completed) == 1 and completed[0]["parameters"]["Length"] == 14,
                "wall watchdog discarded or changed the completed trial")
        require(result["best_trial_id"] == completed[0]["trial_id"] and
                result["best_value"] == completed[0]["objective"],
                "wall watchdog discarded the completed best result")
        require(result["trials_completed"] == len(result["trials"]) == 1 + len(timeouts) and
                len({trial["trial_id"] for trial in result["trials"]}) == len(result["trials"]),
                "wall timeout duplicated trials or reported unstarted candidates")
        require(not result["exhaustive_equivalent"], "unfinished trials claimed exhaustive success")

    baseline_code, baseline, _ = run("wall-baseline", "--fixed-input", "HangAtLength", "-1")
    control_code, control, _ = run("wall-control", "--fixed-input", "HangAtLength", "-1",
                                  *wall_options)
    require(baseline_code == control_code == 0, "returning wall control changed the old exit code")
    require(control == baseline and all(trial["status"] == "ok" for trial in control["trials"]),
            "returning wall control changed output or fabricated an overrun record")
    grace_code, grace_only, _ = run("grace-only", "--fixed-input", "HangAtLength", "-1",
                                  "--wall-grace-seconds", "0")
    require(grace_code == baseline_code and grace_only == baseline,
            "wall grace alone changed a study without a wall cap")

    # No progress stream, trials file or per-trial timeout can start the watchdog here.
    code, result, elapsed = run("wall-timeout", "--fixed-input", "HangAtLength", "15",
                               *wall_options)
    require(code == 3, f"hung trial did not exit 3 at the study wall cap: {code}")
    require(elapsed >= wall_seconds + grace_seconds,
            f"wall watchdog ignored the configured grace: {elapsed}")
    # HangAtLength never returns; exit 3 proves the hung worker was not joined.
    check_timeout(result, {15})

    with (directory / "wall-progress.jsonl").open("w+") as progress:
        code, result, elapsed = run(
            "wall-multiple", "--fixed-input", "HangAtLength", "15",
            "--fixed-input", "DelayAtLength", "16", "--fixed-input", "DelayAtLengthMs", "60000",
            "--batch-size", "4", "--max-wall-seconds", str(wall_seconds),
            "--wall-grace-seconds", "0",
            progress=progress.fileno(), max_trials=4)
        require(code == 3, "zero-grace wall cap did not exit 3 with multiple in-flight trials")
        require(elapsed >= wall_seconds, "zero-grace watchdog expired before the study cap")
        # Length 14 finishes, 15 hangs, 16 sleeps past the bound, and 17 remains unclaimed.
        check_timeout(result, {15, 16})
        progress.seek(0)
        check_progress(result, [json.loads(line) for line in progress])

    for invalid in ("-0.1", "nan", "inf", "not-a-number"):
        rejected = invoke(native, plugin, csv, "--wall-grace-seconds", invalid)
        require(rejected.returncode == 1 and
                json.loads(rejected.stdout)["failure"]["code"] == "hpo_cli_usage",
                f"invalid wall grace was not rejected: {invalid}")


# Every member of a market that the engine's own report hands to a strategy: a value, and what the
# fake then sees. A member the report learns must be added here, and to the optimizer: a trial and
# the report of its settings trade the same market.
SYMBOL_MEMBERS = {
    "qty_step": (0.5, "qty_step "),
    "mincontract": (0.5, "mincontract "),
    "series_origin_ms": (1700000000000, "series_origin_ms "),
    "country": ("TW", "country=TW "),
    "session_kind": ("extended", "session_kind=extended "),
    "regular_hours": ("0845-1345:23456", "regular_hours=0845-1345:23456 "),
    "extended_hours": ("0845-1345:23456", "extended_hours=0845-1345:23456 "),
    "tickerid": ("TEST:DEMO", "tickerid=TEST:DEMO ticker=DEMO "),
    "pro_name": ("TEST:DEMO1!", "pro_name=TEST:DEMO1! "),
    "_pineforge_runner_syminfo": ({"type": "futures", "strings": {"currency": "TWD"}},
                                  "type=futures currency=TWD "),
    "syminfo_metadata": ({"employees": 7}, "employees "),
    "mintick": (0.25, "mintick "),
    "pointvalue": (2, "pointvalue "),
    "timezone": ("UTC", "timezone "),
    "session": ("24x7", "session "),
    "session_corrections": ([[20291224, "0845-1200"]], "correction 20291224 0845-1200 "),
    "session_holidays": ([20291225], "holiday 20291225 "),
    "variable_tick_size": ("0.25 10 0.5", "tick_table 0.25 10 0.5"),
    "currency_rates": ([{"from": "EUR", "to": "JPY", "times": [1700000000000, 1700086400000],
                         "rates": [160.25, 161]}, {"from": "GBP", "to": "USD", "times": [],
                                                   "rates": []}],
                       "rates EUR JPY 1700000000000=160.25 1700086400000=161 rates GBP USD "),
    # Every other text and number is a field of the market, handed over under its name.
    "description": ("ACME Corp", "description=ACME Corp "),
    "trading_hours": ("regular", "trading_hours=regular "),
    "employees": (1500, "employees "),
}

# Facts of a record that set nothing, with the price step beside them.
NOTHING_MORE = {"mintick": 0.25, "flag": True, "gone": None, "empty": "", "list": [1],
                "object": {"a": 1}, "name\u0000": "x", "text": "a\u0000b"}

# Records whose ticker stands in their ID, or in both, and what the fake sees in front of that ID.
TICKER_IDS = (
    ({"tickerid": "DEMO"}, ""),
    ({"tickerid": "TEST:DEMO:X"}, ""),
    ({"tickerid": "TEST:"}, ""),
    ({"tickerid": '={"session":"extended","symbol":"TEST:DEMO"}'}, ""),
    ({"tickerid": '={"inputs":{},"symbol":{"session":"extended","symbol":"TEST:DEMO"}}'}, ""),
    ({"tickerid": '={"session":"extended"}'}, ""),
    ({"tickerid": "TEST:2330", "ticker": 2330}, "ticker "),
    ({"tickerid": "TEST:DEMO", "ticker": "OWN"}, "ticker=OWN "),
)

# What is no list of rates, by the report's reading of it. A value that the file leaves out, null
# or an empty list hands nothing over.
NOT_CURRENCY_RATES = (
    "{}", '"EURJPY"', "true", "[[]]", '[{"from": "EUR", "to": "JPY"}]',
    '[{"from": 1, "to": "JPY", "times": [], "rates": []}]',
    '[{"from": "EUR", "to": "JPY", "times": [1], "rates": []}]',
    '[{"from": "EUR", "to": "JPY", "times": [1.0], "rates": [1]}]',
    '[{"from": "EUR", "to": "JPY", "times": [true], "rates": [1]}]',
    '[{"from": "EUR", "to": "JPY", "times": [9223372036854775808], "rates": [1]}]',
    '[{"from": "EUR", "to": "JPY", "times": [1], "rates": ["1"]}]',
    '[{"from": "EUR", "to": "JPY", "times": [1], "rates": [true]}]',
    '[{"from": "EUR", "to": "JPY", "times": [1], "rates": [1e999]}]',
    '[{"from": "E\\u0000R", "to": "JPY", "times": [], "rates": []}]')


def report_symbol_members(source: str) -> set[str]:
    """The members that the report's runner reads from a syminfo object, by its own source."""
    functions = {node.name: node for node in ast.parse(source).body
                 if isinstance(node, ast.FunctionDef)}
    found = []
    for name in ("apply_syminfo", "_session_rows"):
        for node in ast.walk(functions[name]):
            if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)
                    and node.func.attr == "get" and isinstance(node.func.value, ast.Name)
                    and node.func.value.id == "si"):
                found.append(node.args[0])
            elif (isinstance(node, ast.Subscript) and isinstance(node.value, ast.Name)
                    and node.value.id == "si"):
                found.append(node.slice)
            elif isinstance(node, ast.For) and isinstance(node.iter, ast.Tuple):
                # for key in ("a", "b") and for key, setter in (("a", ...), ("b", ...))
                found.extend(row.elts[0] if isinstance(row, ast.Tuple) else row
                             for row in node.iter.elts)
    return {node.value for node in found
            if isinstance(node, ast.Constant) and isinstance(node.value, str)}


def report_ticker_rule(source: str):
    """The function by which the report's runner takes the ticker out of an ID."""
    nodes = [node for node in ast.parse(source).body
             if isinstance(node, ast.FunctionDef) and node.name == "_ticker_of"
             or isinstance(node, ast.Assign) and ast.unparse(node.targets[0]) == "_ID_SYMBOL"]
    names = {"json": json, "re": re, "suppress": contextlib.suppress}
    exec(compile(ast.Module(nodes, []), "run_json.py", "exec"), names)
    return names["_ticker_of"]


def main() -> int:
    native, plugin = (Path(value).resolve() for value in sys.argv[1:3])
    case = sys.argv[3]
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        csv = directory / "bars.csv"
        csv.write_text("timestamp,open,high,low,close,volume\n"
                       "1700000000000,100,102,99,101,10\n"
                       "1700000060000,101,103,100,102,11\n")
        if case == "syminfo":
            engine = Path(os.environ.get("PINEFORGE_ENGINE_ROOT",
                                         root / "external/pineforge-engine"))
            members = report_symbol_members((engine / "docker/run_json.py").read_text())
            require(len(members) >= 16, f"the report's syminfo reader was not understood: {members}")
            require(members <= SYMBOL_MEMBERS.keys(),
                    "the report applies syminfo members that the optimizer does not: "
                    f"{sorted(members - SYMBOL_MEMBERS.keys())}")
            symbol_file = directory / "syminfo.json"
            for member, (value, calls) in SYMBOL_MEMBERS.items():
                symbol_file.write_text(json.dumps({member: value}))
                completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file),
                                   "--fixed-input", "ExpectedSymbolCalls", calls)
                require(completed.returncode == 0,
                        f"syminfo.{member} was not handed over as {calls!r}: "
                        f"{completed.stdout} {completed.stderr}")
            for value in NOT_CURRENCY_RATES:
                symbol_file.write_text('{"currency_rates": %s}' % value)
                completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file))
                require(completed.returncode == 1 and
                        json.loads(completed.stdout)["failure"]["code"] ==
                        "hpo_study_spec_invalid" and
                        "syminfo.currency_rates " in completed.stderr,
                        f"invalid currency rates were not rejected visibly: {value}: "
                        f"{completed.stdout} {completed.stderr}")
            for value in ("null", "[]"):
                symbol_file.write_text('{"mintick": 0.25, "currency_rates": %s}' % value)
                completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file),
                                   "--fixed-input", "ExpectedSymbolCalls", "mintick ")
                require(completed.returncode == 0,
                        f"currency rates left out as {value} were handed over: "
                        f"{completed.stdout} {completed.stderr}")
            # What is neither a text nor a number that can be held is no field. A record's own
            # field comes before the runner's member of the same name, which then wins.
            huge = '{"mintick": 0.25, "big": 1e999, "huge": 1' + "0" * 400 + "}"
            own_first = '{"type": "of-record", "_pineforge_runner_syminfo": {"type": "of-runner"}}'
            for content, calls in ((json.dumps(NOTHING_MORE), "mintick "), (huge, "mintick "),
                                   (own_first, "type=of-record type=of-runner ")):
                symbol_file.write_text(content)
                completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file),
                                   "--fixed-input", "ExpectedSymbolCalls", calls)
                require(completed.returncode == 0,
                        f"a record's other fields were not handed over as {calls!r}: {content}: "
                        f"{completed.stdout} {completed.stderr}")
            # A record without a ticker names it in its ID, by the rule of the report itself.
            ticker_of = report_ticker_rule((engine / "docker/run_json.py").read_text())
            for record, own in TICKER_IDS:
                named = own.startswith("ticker=")
                ticker = "" if named else ticker_of(record["tickerid"])
                calls = (f"{own}tickerid={record['tickerid']} "
                         + (f"ticker={ticker} " if ticker else ""))
                symbol_file.write_text(json.dumps(record))
                completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file),
                                   "--fixed-input", "ExpectedSymbolCalls", calls)
                require(completed.returncode == 0,
                        f"the ticker of {record} was not handed over as {calls!r}: "
                        f"{completed.stdout} {completed.stderr}")
            baseline = json.loads(invoke(native, plugin, csv).stdout)["trials"][0]
            # The fake adds 1000 * qty_step + 10 * mincontract. Each is handed over only when it is
            # given: the engine itself takes the minimum as the step when no step was named.
            lots = (("absent", {}, 0.0), ("null", {"qty_step": None, "mincontract": None}, 0.0),
                    ("minimum", {"mincontract": 0.25}, 2.5), ("step", {"qty_step": 0.25}, 250.0),
                    ("both", {"mincontract": 0.5, "qty_step": 0.125}, 130.0))
            for wrapped in (False, True):
                for label, extra, bonus in lots:
                    syminfo = {"mintick": 0.00001, "pointvalue": 2, "timezone": "UTC",
                               "session": "24x7", "extra": [None, {"ignored": True}], **extra}
                    symbol_file.write_text(json.dumps({"syminfo": syminfo} if wrapped else syminfo))
                    completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file),
                                       "--strategy-override", "initial_capital", "100000")
                    require(completed.returncode == 0, f"syminfo failed: {completed.stderr}")
                    trial = json.loads(completed.stdout)["trials"][0]
                    expected = baseline["net_profit"] + 32.001 + bonus
                    require(abs(trial["net_profit"] - expected) < 1e-9,
                            f"symbol ABI values or order were not forwarded (lot sizes: {label})")
            for content in ('{"mintick": true}', '{"mintick": -1}', '{"timezone": 5}',
                            '{"session": "bad\\u0000value"}', '{"mintick": 1,}', '[]'):
                symbol_file.write_text(content)
                require(invoke(native, plugin, csv, "--syminfo", str(symbol_file)).returncode == 1,
                        f"invalid syminfo accepted: {content}")
            for member in ("qty_step", "mincontract"):
                for value in ("0", "-0.25", '"0.25"', "true", "false", "[0.25]", "{}", "1e999",
                              "-1e999", "1e-400"):
                    for form in ('{"%s": %s}', '{"syminfo": {"%s": %s}}'):
                        content = form % (member, value)
                        symbol_file.write_text(content)
                        completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file))
                        require(completed.returncode == 1 and
                                json.loads(completed.stdout)["failure"]["code"] ==
                                "hpo_study_spec_invalid" and
                                f"syminfo.{member} must be a positive finite number" in
                                completed.stderr,
                                f"invalid lot size was not rejected visibly: {content}: "
                                f"{completed.stderr}")
            # Literal fake scores: Length 14 + capital 100 + chart timezone 1000;
            # an origin adds epoch milliseconds / 10^12. No other symbol setters are requested.
            origins = (("{}", 1114.0, 1e-13),
                       ('{"series_origin_ms": null}', 1114.0, 1e-13),
                       ('{"series_origin_ms": 1700000000000}', 1115.7, 1e-9),
                       ('{"series_origin_ms": 1900000000000}', 1115.9, 1e-9),
                       ('{"series_origin_ms": 1}', 1114.000000000001, 1e-13),
                       ('{"series_origin_ms": 9007199254740991}', 10121.199254740992, 1e-9),
                       ('{"series_origin_ms": 1700000000000.0}', 1115.7, 1e-9),
                       ('{"series_origin_ms": 1.7e12}', 1115.7, 1e-9),
                       ('{"series_origin_ms": 17000000000000e-1}', 1115.7, 1e-9))
            for wrapped in (False, True):
                for content, expected, tolerance in origins:
                    symbol_file.write_text('{"syminfo": ' + content + '}' if wrapped else content)
                    completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file))
                    require(completed.returncode == 0,
                            f"valid series origin failed: {content}: {completed.stderr}")
                    trial = json.loads(completed.stdout)["trials"][0]
                    require(trial["status"] == "ok" and
                            abs(trial["net_profit"] - expected) < tolerance,
                            f"series origin was not forwarded or omitted: {content}: {trial}")
                for value in ("0", "-1", "1.5", '"1"', "true", "false", "[]", "{}",
                              "1e999", "-1e999", "1e-400", "9007199254740992",
                              "9007199254740993", "1700000000000.00001",
                              "1.00000000000000001", "100000000000000001e-17"):
                    content = '{"series_origin_ms": ' + value + '}'
                    symbol_file.write_text('{"syminfo": ' + content + '}' if wrapped else content)
                    completed = invoke(native, plugin, csv, "--syminfo", str(symbol_file))
                    require(completed.returncode == 1,
                            f"invalid series origin accepted: {content}: {completed.stderr}")
                    failure = json.loads(completed.stdout)["failure"]
                    require(failure["code"] == "hpo_study_spec_invalid" and
                            failure["args"] == {"reason": "study"} and
                            failure["origin"] == "hpo" and
                            failure["exit_code"] == 1 and
                            "syminfo.series_origin_ms must be a positive integer" in
                            completed.stderr,
                            f"invalid series origin lost its typed error: {content}: {failure}")
        elif case == "progress":
            with (directory / "progress.jsonl").open("w+") as progress:
                child = process(native, plugin, csv, progress.fileno(),
                                "--categorical-choice", "long_metadata", "x" * 8192, workers=12)
                stdout, stderr = child.communicate()
                require(child.returncode == 0, f"progress run failed: {stderr}")
                progress.seek(0)
                check_progress(json.loads(stdout), [json.loads(line) for line in progress])
        elif case == "final_write_signal":
            progress_path = directory / "progress.jsonl"
            final = directory / "final.json"
            with progress_path.open("w+") as progress:
                child = process(native, plugin, csv, progress.fileno(),
                                "--categorical-choice", "long_metadata", "x" * 8192,
                                "--output", str(final), workers=12)
                try:
                    while progress_path.read_text().count("\n") < 120:
                        require(child.poll() is None, "child exited before terminal progress finished")
                        time.sleep(0.01)
                    require(bool(select.select([child.stdout], [], [])[0]),
                            "final stdout write did not start")
                    time.sleep(0.05)
                    require(child.poll() is None, "large final output did not block on stdout")
                    child.send_signal(signal.SIGTERM)
                    time.sleep(0.05)
                    if child.poll() is None:
                        child.send_signal(signal.SIGTERM)
                    stdout, stderr = child.communicate()
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait()
                require(child.returncode == 0, f"signal interrupted final output: {stderr}")
                require(len(stdout) > 65536, "final result did not exercise pipe backpressure")
                result = json.loads(stdout)
                require(result == json.loads(final.read_text()), "interrupted output file differs")
                progress.seek(0)
                check_progress(result, [json.loads(line) for line in progress])
        elif case == "progress_nonblocking":
            read_fd, write_fd = os.pipe()
            atomic_limit = os.fpathconf(write_fd, "PC_PIPE_BUF")
            os.set_blocking(write_fd, False)
            child = process(native, plugin, csv, write_fd,
                            "--categorical-choice", "metadata", "x" * (atomic_limit + 1),
                            workers=12)
            os.close(write_fd)
            chunks = []

            def drain_progress() -> None:
                with os.fdopen(read_fd) as progress:
                    chunks.append(progress.read())

            time.sleep(0.1)
            reader = threading.Thread(target=drain_progress)
            reader.start()
            try:
                stdout, stderr = child.communicate()
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()
                reader.join()
            require(not reader.is_alive(), "non-blocking progress did not close")
            require(child.returncode == 0, f"non-blocking progress cancelled the run: {stderr}")
            result = json.loads(stdout)
            require(result["trials_completed"] == 120, "non-blocking progress stopped candidates")
            content = "".join(chunks)
            require(content.endswith("\n"), "non-blocking progress ended with a partial record")
            lines = content.splitlines()
            require(all(len(line.encode()) + 1 > atomic_limit for line in lines),
                    "non-blocking progress did not exercise the actual pipe atomic limit")
            check_progress(result, [json.loads(line) for line in lines])
        elif case == "progress_error":
            read_fd, write_fd = os.pipe()
            os.close(read_fd)
            final = directory / "progress-error.json"
            stats = directory / "progress-error-stats.json"
            child = process(native, plugin, csv, write_fd, "--fixed-input", "DelayMs", "20",
                            "--output", str(final), "--scheduler-stats", str(stats), workers=2)
            os.close(write_fd)
            try:
                stdout, stderr = child.communicate()
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()
            require(child.returncode == 1, f"progress I/O failure has wrong exit: {stderr}")
            require("--progress-fd" in stderr, "progress I/O diagnostic missing")
            result = json.loads(stdout)
            require(result["stop_reason"] == "cancelled", "progress I/O final JSON missing")
            require(result["trials_completed"] > 0, "progress I/O discarded completed trials")
            require(result == json.loads(final.read_text()), "progress I/O output file differs")
            require(result["failure"] == {
                "origin": "hpo", "code": "hpo_output_io_failed", "args": {}, "exit_code": 1,
            }, "progress I/O failure metadata differs")
            statistics = json.loads(stats.read_text())
            require(statistics["final_json_bytes"] == len(stdout.encode()),
                    "progress I/O failure lost scheduler result size")
            require(statistics["worker_seconds"] >= 0 and statistics["busy_seconds"] >= 0,
                    "progress I/O failure lost scheduler timing statistics")
        elif case == "cancel":
            for sampler in ("grid", "random", "tpe", "dlib_global"):
                for signum in (signal.SIGTERM, signal.SIGINT):
                    interrupted(native, plugin, csv, directory, sampler, signum)
        elif case == "deadline":
            for sampler in ("grid", "random", "tpe", "dlib_global"):
                interrupted(native, plugin, csv, directory, sampler, None)
            completed = invoke(native, plugin, csv, "--max-wall-seconds", "0.000000001")
            require(completed.returncode == 2, "zero-completion deadline has wrong exit")
            require(json.loads(completed.stdout)["stop_reason"] == "deadline",
                    "zero-completion deadline did not produce final JSON")
        elif case == "metrics":
            completed = invoke(native, plugin, csv, "--record-metric", "metrics.all.profit_factor",
                               "--record-metric", "report.magnifier_sample_ticks_total")
            require(completed.returncode == 0, f"recording metrics failed: {completed.stderr}")
            metrics = json.loads(completed.stdout)["trials"][0]["metrics"]
            require(metrics["metrics.all.profit_factor"] == 2.5 and
                    metrics["report.magnifier_sample_ticks_total"] == 72, "wrong recorded values")
            require(invoke(native, plugin, csv, "--record-metric", "report.no_such_metric").returncode
                    == 1, "unknown recorded metric did not fail initialization")
        elif case == "magnifier":
            trial = json.loads(invoke(native, plugin, csv).stdout)["trials"][0]
            require(trial["backtest"].get("magnifier_sample_ticks_total") == 72,
                    "magnifier tick metering missing from native trial")
        elif case == "timeout":
            final = directory / "timeout.json"
            with (directory / "progress.jsonl").open("w+") as progress:
                child = process(native, plugin, csv, progress.fileno(),
                                "--fixed-input", "HangAtLength", "15", "--trial-timeout-seconds",
                                "0.2", "--output", str(final), workers=2)
                try:
                    stdout, stderr = child.communicate()
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait()
                require(child.returncode == 3, f"hung trial did not exit 3: {stderr}")
                # HangAtLength never returns; process exit proves its worker was not joined.
                result = json.loads(stdout)
                require(result == json.loads(final.read_text()), "timeout final file differs")
                require(all(trial["failure_code"] == "hpo_trial_timeout" and
                            trial["failure_origin"] == "hpo" and trial["failure_args"] == {}
                            for trial in result["trials"] if trial["status"] == "trial_timeout"),
                        "timeout record lacks stable failure metadata")
                require(result["stop_reason"] == "trial_timeout", "wrong timeout stop reason")
                require(sum(trial["status"] == "trial_timeout" for trial in result["trials"]) == 1,
                        "watchdog did not record exactly one timed-out trial")
                require(any(trial["status"] == "ok" for trial in result["trials"]),
                        "watchdog discarded completed trials")
                progress.seek(0)
                check_progress(result, [json.loads(line) for line in progress])
        elif case == "wall_timeout":
            wall_timeout_contract(native, plugin, csv, directory)
        elif case == "timeout_progress_error":
            # One worker runs trial 0 (Length 14) to completion before trial 1 (Length 15, hangs)
            # starts. The test fills the progress pipe before the start and never reads it, so
            # the first progress write stalls; after trial 1 times out, the runner fails the
            # stalled write with hpo_output_io_failed. The order needs no timing window (#154).
            read_fd, write_fd = os.pipe()
            os.set_blocking(write_fd, False)
            for size in (4096, 1):
                try:
                    while True:
                        os.write(write_fd, b"x" * size)
                except BlockingIOError:
                    pass
            final = directory / "timeout-progress-error.json"
            child = process(native, plugin, csv, write_fd, "--fixed-input", "HangAtLength", "15",
                            "--trial-timeout-seconds", "0.2", "--output", str(final),
                            workers=1)
            os.close(write_fd)
            try:
                stdout, stderr = child.communicate()
            finally:
                if child.poll() is None:
                    child.kill()
                    child.wait()
                os.close(read_fd)
            require(child.returncode == 3, f"progress I/O disabled the watchdog: {stderr}")
            result = json.loads(stdout)
            require(result["failure"]["code"] == "hpo_output_io_failed",
                    "progress I/O failure lost its stable code")
            require(result["failure"] == {
                "origin": "hpo", "code": "hpo_output_io_failed", "args": {}, "exit_code": 3,
            },
                    "progress I/O failure changed the timeout exit code")
            require(result["stop_reason"] == "trial_timeout" and
                    sum(trial["status"] == "trial_timeout" for trial in result["trials"]) == 1,
                    "progress I/O changed the timeout terminal table")
            require(any(trial["status"] == "ok" for trial in result["trials"]),
                    "progress I/O discarded completed trials before timeout")
            require(result == json.loads(final.read_text()), "timeout output file differs")
        elif case == "timeout_capacity_wait":
            # Trial 0 (Length 14) hangs, so the ordered progress stream cannot pass it before the
            # timeout. The rolling schedule keeps the second worker busy: trials 1 to 4 fill the
            # progress queue (capacity 2 * workers = 4) and trial 5 completes into a capacity
            # wait that only the timeout of trial 0 ends. The runner must keep trial 5 (#154).
            final = directory / "timeout-capacity-wait.json"
            with (directory / "capacity-progress.jsonl").open("w+") as progress:
                child = process(native, plugin, csv, progress.fileno(),
                                "--fixed-input", "HangAtLength", "14", "--schedule", "rolling",
                                "--trial-timeout-seconds", "10", "--output", str(final),
                                workers=2, max_trials=6)
                try:
                    stdout, stderr = child.communicate()
                except subprocess.TimeoutExpired:
                    child.kill()
                    stdout, stderr = child.communicate()
                    require(False, f"runner did not publish the trial timeout: {stderr}")
                finally:
                    if child.poll() is None:
                        child.kill()
                        child.wait()
                require(child.returncode == 3, f"hung trial did not exit 3: {stderr}")
                result = json.loads(stdout)
                require(result == json.loads(final.read_text()), "capacity timeout file differs")
                require(result["stop_reason"] == "trial_timeout", "wrong timeout stop reason")
                statuses = [trial["status"] for trial in result["trials"]]
                require(statuses.count("trial_timeout") == 1,
                        "watchdog did not record exactly one timed-out trial")
                require(statuses.count("ok") == 5,
                        "timeout dropped a trial finished while waiting for capacity")
                progress.seek(0)
                check_progress(result, [json.loads(line) for line in progress])
        else:
            raise RuntimeError(f"unknown test case: {case}")
    print(f"PASS native runner {case}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
