"""Searches whose runs set the time zone: test_time_zone_runs.py NATIVE STRATEGY OTHER [CASE...]

A script with `timestamp` sets the time zone of its whole process. Two such runs on threads of one
process read each other's zone and get other trades, and nothing says so. So each has a process of
its own, however short it is, and where there is none one runs at a time. A study that goes on with
trials of a version that didn't know this says what they can be worth.

STRATEGY is time_zone_strategy.cpp, in which two runs in one process meet for certain. OTHER is a
strategy that doesn't set the zone.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

LINUX = sys.platform.startswith("linux")
# Only Linux has them, and there not beside the thread sanitizer's own thread.
PROCESSES = LINUX and "PFH_TEST_ON_THREADS" not in os.environ
WORKERS = 16
SETTINGS = 48
ONE_AT_A_TIME = (
    "the script uses timestamp, and here a run can't have a process of its own"
)
OLDER = "the script uses timestamp, and older trials "
MOST = "report.script_bars_processed"
IN_PROCESS = "report.magnifier_sample_ticks_total"


def require(condition, message):
    if not condition:
        raise AssertionError(message)


class Studies:
    def __init__(self, native, strategy, other, directory):
        self.native, self.strategy, self.other = native, strategy, other
        self.directory = directory
        self.chart = directory / "chart.csv"
        first = 1_704_067_200_000  # 1 January 2024, bars of two hours
        self.chart.write_text(
            "timestamp,open,high,low,close,volume\n"
            + "".join(
                f"{first + bar * 7_200_000},100,102,99,{100 + bar % 7},10\n"
                for bar in range(100)
            )
        )

    def run(self, *options, workers=WORKERS, settings=SETTINGS, strategy=None, **more):
        environment = {**os.environ, **more.pop("environment", {})}
        return subprocess.run(
            [
                *(self.native, "run", "--strategy", strategy or self.strategy),
                *("--ohlcv", str(self.chart), "--input-tf", "120", "--script-tf"),
                *("120", "--objective", "net_profit", "--sampler", "grid"),
                *("--int-dim", "Length", "1", str(settings), "1"),
                *("--record-metric", MOST, "--record-metric", IN_PROCESS),
                *("--workers", str(workers), *options),
            ],
            capture_output=True,
            text=True,
            env=environment,
            **more,
        )

    def rows(self, *options, **more):
        """{Length: net profit}, how many runs were in one process, in how many processes of
        their own they were, and what the runner said."""
        completed = self.run(*options, **more)
        require(
            completed.returncode == 0,
            f"exit {completed.returncode}: {completed.stderr}{completed.stdout[:2000]}",
        )
        trials = json.loads(completed.stdout)["trials"]
        return (
            {row["parameters"]["Length"]: row["net_profit"] for row in trials},
            max(row["metrics"][MOST] for row in trials),
            sum(row["metrics"][IN_PROCESS] for row in trials),
            completed.stderr,
        )

    def right(self, *options, **more):
        """The same search with one worker: no run has another one beside it."""
        profits, most, _, said = self.rows(*options, workers=1, **more)
        require(most == 1, f"one worker, and {most} runs at once")
        require(ONE_AT_A_TIME not in said, f"one worker needs no word: {said}")
        return profits


def compare(name, right, found, *, own_processes, said_once):
    profits, most, in_processes, said = found
    wrong = [length for length in right if profits.get(length) != right[length]]
    require(
        not wrong and len(profits) == len(right),
        f"{name}: {len(wrong)} of {len(right)} trials other than alone, such as Length "
        f"{wrong[0] if wrong else None}",
    )
    require(most == 1, f"{name}: {most} runs at once in one process")
    require(
        in_processes == (len(right) if own_processes else 0),
        f"{name}: {in_processes} of {len(right)} runs in a process of their own",
    )
    require(
        said.count(ONE_AT_A_TIME) == (1 if said_once else 0),
        f"{name}: one at a time is said {said.count(ONE_AT_A_TIME)} times: {said}",
    )


def searches(studies):
    """Twenty searches with sixteen workers: each trial is as it is alone. The runs take a few
    milliseconds, so other strategies go over to threads."""
    right = studies.right()
    for number in range(20):
        compare(
            f"search {number + 1}",
            right,
            studies.rows(),
            own_processes=PROCESSES,
            said_once=not PROCESSES,
        )


def ways(studies):
    """The same for a study in a folder and for the other schedule."""
    right = studies.right()
    for name, options in (
        ("folder", ("--study-dir", str(studies.directory / "study"))),
        ("rolling", ("--schedule", "rolling")),
        ("batches", ("--batch-size", "5", "--batch-lag", "1")),
    ):
        found = studies.rows(*options)
        compare(name, right, found, own_processes=PROCESSES, said_once=not PROCESSES)


def none_left(studies):
    """The system gives no process when the first runs ask for theirs, all at once."""
    if not PROCESSES or os.geteuid() == 0:
        print("none_left: NOT PLAYED: it takes processes and a user without privileges")
        return
    right = studies.right()
    for number in range(5):
        found = studies.rows(environment={"PFH_TEST_NO_PROCESSES": "1"})
        name = f"search {number + 1}"
        compare(name, right, found, own_processes=False, said_once=True)


def jailed(studies):
    """No process from the beginning, with short runs and with long ones."""
    if not LINUX:
        print(
            "jailed: NOT PLAYED: --seccomp needs Linux; `searches` has this case here"
        )
        return
    right = studies.right()
    for number in range(5):
        found = studies.rows("--seccomp")
        name = f"search {number + 1}"
        compare(name, right, found, own_processes=False, said_once=True)
    long_runs = ("--fixed-input", "Pause", "183")
    right = studies.right(*long_runs, settings=8)
    found = studies.rows(*long_runs, "--seccomp", settings=8)
    compare("long runs", right, found, own_processes=False, said_once=True)


def older(studies):
    """What is said of trials that another version has made, also where none is left to make."""
    some = json.loads(studies.run("--max-trials", "10").stdout)
    every = json.loads(studies.run().stdout)
    require(some["strategies"], "a result names what made its trials")
    path = studies.directory / "older.json"

    def said(versions, *options, code=0, result=some):
        document = dict(result)
        if versions is None:
            del document["strategies"]
        else:
            first = result["strategies"][0]
            document["strategies"] = [
                {**first, "pineforge_hpo_version": version, "from_id": str(number)}
                for number, version in enumerate(versions)
            ]
        path.write_text(json.dumps(document))
        completed = studies.run("--warm-start", str(path), *options)
        require(
            completed.returncode == code,
            f"{versions}: exit {completed.returncode}: {completed.stderr}",
        )
        return completed.stderr

    new = ("--max-trials", "5")
    for versions, made in (
        (["2.0.3"], "were made with pineforge-hpo 2.0.3."),
        (
            ["1.16.0", "2.0.2", "2.0.2"],
            "were made with pineforge-hpo 1.16.0 and 2.0.2.",
        ),
        (["2.0.3+special", "2.0.4"], "were made with pineforge-hpo 2.0.3+special."),
        (["unknown"], "were made with pineforge-hpo unknown."),
        (None, "don't say which pineforge-hpo made them."),
    ):
        words = said(versions, *new)
        require(words.count(OLDER + made) == 1, f"{versions}: {words}")
    for versions in (["2.0.4"], ["2.0.10"], ["2.1.0", "3.0.0"]):
        words = said(versions, *new)
        require(OLDER not in words, f"{versions}: {words}")
    # The other strategy's trials may stand beside each other.
    alone = studies.run("--max-trials", "10", strategy=studies.other)
    require(alone.returncode == 0, alone.stderr)
    document = json.loads(alone.stdout)
    document["strategies"][0]["pineforge_hpo_version"] = "2.0.3"
    path.write_text(json.dumps(document))
    words = studies.run("--warm-start", str(path), *new, strategy=studies.other).stderr
    require("timestamp" not in words, words)

    # Every set is tried: there is no new trial, and the old ones stand.
    words = said(["2.0.3"], code=5, result=every)
    place = words.find(OLDER)
    require(0 <= place < words.find("every parameter vector was tried"), words)

    # A folder keeps what it has taken over, and says so with each part.
    folder = ("--study-dir", str(studies.directory / "taken"))
    require(said(["2.0.3"], *folder, *new).count(OLDER) == 1, "taking over")
    for trials, code in ((10, 0), (SETTINGS - 25, 0), (1, 5)):
        completed = studies.run(*folder, "--max-trials", str(trials))
        require(completed.returncode == code, completed.stderr)
        require(completed.stderr.count(OLDER) == 1, f"exit {code}: {completed.stderr}")


def names(studies):
    """How a library is known: by the names of the converter's locks, wherever they lie in it.
    The runner speaks of the older trials before it finds that these files are no libraries."""
    path = studies.directory / "older.json"
    result = json.loads(studies.run("--max-trials", "10").stdout)
    del result["strategies"]
    path.write_text(json.dumps(result))
    part = 1 << 20
    timestamp, hour = b"_pf_ts_mu", b"_pf_tz_mu"
    marks = {
        **{part + shift: timestamp for shift in range(-len(timestamp) - 1, 2)},
        **{0: timestamp, 1: hour, 2 * part - 4: hour, 3 * part - 9: timestamp},
    }
    library = studies.directory / "library"
    for place, mark in marks.items():
        content = bytearray(b"_pf_t" * (3 * part // 5 + 1))[: 3 * part]
        content[place : place + len(mark)] = mark
        library.write_bytes(content)
        words = studies.run("--warm-start", str(path), strategy=str(library)).stderr
        wanted = (
            "timestamp" if mark == timestamp else "hour or the like with a time zone"
        )
        require(
            f"the script uses {wanted}, and older trials " in words,
            f"{mark!r} at {place}: {words}",
        )
    for content in (
        b"",
        b"_pf_t",
        b"_pf_ts_m",
        b"_pf_tx_mu",
        b"_pf_t" * part,
        b"pf_ts_mu",
    ):
        library.write_bytes(content)
        words = studies.run("--warm-start", str(path), strategy=str(library)).stderr
        require("the script uses" not in words, f"{content[:12]!r}: {words}")


def main():
    native, strategy, other, *chosen = sys.argv[1:]
    cases = {
        case.__name__: case
        for case in (searches, ways, none_left, jailed, older, names)
    }
    failures = 0
    for name in chosen or cases:
        with tempfile.TemporaryDirectory(prefix="pfh-zones-") as directory:
            try:
                cases[name](Studies(native, strategy, other, Path(directory)))
                print(f"{name}: ok", flush=True)
            except AssertionError as error:
                failures += 1
                print(f"{name}: FAILED: {error}", flush=True)
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
