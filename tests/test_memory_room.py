"""Studies that run short of memory: test_memory_room.py NATIVE STRATEGY OLDER_STRATEGY [CASE...]

A trial that ends because memory or disk space ran out runs once more alone. If it ends the
same way again, the result counts and names it and the study exits 3. Runs share the free
memory when they could need more, and read other symbols' bars where they are. OLDER_STRATEGY
is a library whose engine can't limit the memory of a run.

A trial that lacks memory on a thread first runs again in a process of its own. Whether a run
has a thread or a process depends on how long the runs before it took, so two cases below allow
one run more, and the note that memory is short.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import resource
import subprocess
import sys
import tempfile

SHORT = re.compile(
    r"pineforge-hpo-native: memory is short\. Trials run at most \d+ at a time, each with "
    r"\d+ MiB\. What one needs beyond that goes to files(?:, or it runs again alone)?\. The "
    r"results stay the same, but the study takes longer; with more memory(?: or fewer workers)? "
    r"it is faster\n"
)
# No strategy here trades, and a study that isn't cut short says so at its end.
NO_TRADE = "pineforge-hpo-native: no scored trial made a trade\n"
# What a study that is cut short says: how far it came, and how many trials are left.
STOPPED = re.compile(
    r"pineforge-hpo-native: Search stopped: [^\n]+\. Completed (\d+) of 8 trials\. Best so far: "
    r"trial \d+, score \d+\. Continue with --study-dir [^\n]+ --max-trials (\d+)\.\n"
)
SMALLEST_LIMIT = 437_664
# The strategy of tests/test_engine_adapter.cpp refuses a run without these settings.
OLDER_STRATEGY_OPTIONS = (
    *("--script-tf", "5", "--bar-magnifier", "true"),
    *("--magnifier-samples", "6", "--magnifier-distribution", "triangle"),
)


def require(condition, message):
    if not condition:
        raise AssertionError(message)


class Studies:
    def __init__(self, native, strategy, older, directory):
        self.native, self.strategy, self.older = native, strategy, older
        self.directory = directory
        self.chart = directory / "chart.csv"
        self.chart.write_text(
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,100,102,99,101,10\n"
            "1700000060000,101,103,100,102,11\n"
        )

    def run(
        self,
        case,
        *options,
        exit_code=0,
        workers=2,
        strategy=None,
        private_memory=None,
        stderr=subprocess.PIPE,
        **environment,
    ):
        """Eight trials, Length 1 to 8 in this order; returns the result and standard error, without
        the line that no trial made a trade."""

        def bound():
            resource.setrlimit(resource.RLIMIT_DATA, (private_memory, private_memory))

        inherited = {
            name: value
            for name, value in os.environ.items()
            if name not in ("PINEFORGE_MEMORY_LIMIT_BYTES", "PF_SCRATCH_ARENA_FD")
        }
        completed = subprocess.run(
            [
                *(self.native, "run", "--strategy", strategy or self.strategy),
                *("--ohlcv", self.chart, "--input-tf", "1", "--script-tf", "1"),
                *("--objective", "net_profit", "--sampler", "grid"),
                *("--int-dim", "Length", "1", "8", "1", "--max-trials", "8"),
                *("--fixed-input", "Case", case, "--workers", str(workers)),
                *options,
            ],
            stdout=subprocess.PIPE,
            stderr=stderr,
            text=True,
            env={**inherited, **environment},
            preexec_fn=bound if private_memory else None,
        )
        require(
            completed.returncode == exit_code,
            f"{case}: exit {completed.returncode} for {exit_code}: "
            f"{completed.stderr}{completed.stdout[:2000]}",
        )
        errors = completed.stderr
        return json.loads(completed.stdout), errors and errors.replace(NO_TRADE, "", 1)


def beside(studies):
    """The best settings lack memory beside another trial and win when they run alone."""
    for schedule in ("batches", "rolling"):
        for limits in ((), ("--trial-timeout-seconds", "60", "--max-wall-seconds", "90")):
            trials_file = studies.directory / f"trials-{schedule}-{len(limits)}.jsonl"
            result, errors = studies.run(
                "beside",
                *("--schedule", schedule, "--trials-file", trials_file, *limits),
            )
            require(
                (result["best_trial_id"], result["best_value"]) == (2, 100.0),
                f"another winner: {result['best_trial_id']}, {result['trials'][2]}",
            )
            require(
                all(trial["status"] == "ok" for trial in result["trials"])
                and "trials_out_of_room" not in result
                and SHORT.sub("", errors, count=1) == "",
                f"a study that had room in the end says otherwise: {errors}",
            )
            rows = [json.loads(line) for line in trials_file.read_text().splitlines()]
            require([row["trial_id"] for row in rows] == list(range(8)), "rows are missing")
    # The user's limit is for one run beside another. Alone a run has the room of both.
    result, _ = studies.run("beside", PINEFORGE_MEMORY_LIMIT_BYTES="50000000")
    require(result["best_value"] == 100_000_100.0, f"alone: {result['best_value']}")


def waits(studies):
    """The time that a trial waits while others run alone is not its own time."""
    # Two trials of two seconds run alone, one after the other, and the next one waits for both.
    result, errors = studies.run(
        "waits", "--batch-size", "8", "--trial-timeout-seconds", "3", workers=3
    )
    require(
        [trial["status"] for trial in result["trials"]] == ["ok"] * 8 and errors == "",
        f"{result['stop_reason']}: {[trial['status'] for trial in result['trials']]}, {errors}",
    )


def refused(studies):
    """Where the system refuses memory, a run alone gets what those beside it gave back."""
    if sys.platform != "linux":
        return
    # Each of the eight runs keeps 64 MiB. The program and its threads take less than 100 MiB.
    result, errors = studies.run("refused", workers=8, private_memory=320 << 20)
    require(
        [trial["status"] for trial in result["trials"]] == ["ok"] * 8
        and SHORT.fullmatch(errors),
        f"{[trial['status'] for trial in result['trials']]}, {errors}",
    )
    # This pipe gives each write by itself. The note is one, so the log of a run beside it can't
    # get between its words.
    reader, writer = os.pipe2(os.O_DIRECT)
    studies.run("refused", workers=8, private_memory=320 << 20, stderr=writer)
    os.close(writer)
    first = os.read(reader, 1 << 16).decode()
    require(SHORT.fullmatch(first), f"the first write is not the whole note: {first}")
    os.close(reader)


def never(studies):
    """A trial that lacks room also when it runs alone is named, and the study exits 3."""
    for retention in ("all", "best-k", "none"):
        output = studies.directory / f"never-{retention}.json"
        result, errors = studies.run(
            "never", "--trials-out", retention, "--output", output, exit_code=3
        )
        require(json.loads(output.read_text()) == result, "the file differs from the output")
        require(
            result["trials_out_of_room"] == 3
            and result["out_of_room_trial_ids"] == [1, 2, 3]
            and result["trials_completed"] == 8
            and result["ok"] is True,
            f"the result does not name the trials: {result}",
        )
        require(
            SHORT.sub("", errors, count=1)
            == "pineforge-hpo-native: 3 of 8 trials ended because memory or disk space "
            "ran out; they are not ranked\n",
            f"standard error: {errors!r}",
        )
        # Twice each, but for a limit that every run has for itself and a failure of the script.
        # The one that lacks memory has a third run if its first one was on a thread.
        require(
            result["best_value"] in (2211.0, 2311.0),
            f"runs of the four: {result['best_value']}",
        )
    # One worker had all the room at once, so a second run would find nothing new. A process
    # does, for the lists that the engine puts into files there.
    result, _ = studies.run("never", workers=1, exit_code=3)
    require(
        result["best_value"] in (1111.0, 1211.0),
        f"runs of the four: {result['best_value']}",
    )
    # A failed trial that ends the study is the second run's.
    result, _ = studies.run("never", "--fail-fast", exit_code=3)
    require(
        result["stop_reason"] == "trial_failed" and result["trials_completed"] == 2,
        f"--fail-fast: {result['stop_reason']}, {result['trials_completed']}",
    )


def limit(studies):
    """The limit reaches every run: the user's, a share of the free memory, or none."""

    def limits(**environment):
        result, errors = studies.run("limit", **environment)
        values = {trial["net_profit"] for trial in result["trials"]}
        require(len(values) == 1, f"the runs have different limits: {values}")
        return int(values.pop()), errors

    require(limits() == (0, ""), "a limit without a reason")
    require(limits(PINEFORGE_MEMORY_LIMIT_BYTES="") == (0, ""), "empty is not a limit")
    given = limits(PINEFORGE_MEMORY_LIMIT_BYTES="50000000", PFH_TEST_STORE_BYTES="1")
    require(given == (50_000_000, ""), f"the user's limit: {given}")
    raised, errors = limits(PINEFORGE_MEMORY_LIMIT_BYTES="1000")
    require(
        raised == SMALLEST_LIMIT and str(SMALLEST_LIMIT) in errors and "1000" in errors,
        f"below the smallest limit: {raised}, {errors!r}",
    )
    # A library of an older engine has no such limit. Its study runs as before and says so.
    for options, older in (
        ((), {"PFH_TEST_OLDER_ENGINE": "1"}),
        (OLDER_STRATEGY_OPTIONS, {"strategy": studies.older}),
    ):
        result, errors = studies.run(
            "limit", *options, PINEFORGE_MEMORY_LIMIT_BYTES="50000000", **older
        )
        require(
            result["trials_completed"] == 8
            and errors == "pineforge-hpo-native: PINEFORGE_MEMORY_LIMIT_BYTES has no effect: "
            "the engine of this strategy library can't limit the memory of a run\n",
            f"an older engine: {result['trials_completed']}, {errors!r}",
        )
    # A study with room keeps the engine's usual sizes. Without room each run gets its part.
    require(limits(PFH_TEST_STORE_BYTES="1") == (0, ""), "a study with room got a limit")
    if Path("/proc/meminfo").exists():
        memory = os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE")
        share, errors = limits(PFH_TEST_STORE_BYTES=str(1 << 50))
        require(
            SMALLEST_LIMIT <= share <= memory // 2 and errors == "",
            f"the share of one of two workers: {share} of {memory}, {errors!r}",
        )
    refused, errors = studies.run(
        "limit", exit_code=1, PINEFORGE_MEMORY_LIMIT_BYTES="64M"
    )
    require(
        refused["failure"]["code"] == "hpo_cli_usage"
        and "PINEFORGE_MEMORY_LIMIT_BYTES" in errors,
        f"64M: {refused}, {errors!r}",
    )


def bars(studies):
    """Every run reads the other symbol's bars where the study keeps them."""
    (studies.directory / "other.csv").write_text(studies.chart.read_text())
    index = studies.directory / "index.json"
    name = "BINANCE:ETHUSDT"
    facts = {"tickerid": name, "type": "crypto", "mintick": 0.01}
    symbol = {"syminfo": facts, "feeds": {"1": "other.csv"}}
    index.write_text(json.dumps({"symbols": {name: symbol}}))
    result, _ = studies.run("bars", "--symbol-feeds", index)
    require(
        [trial["net_profit"] for trial in result["trials"]] == [1.0] * 8,
        "the bars of another symbol were copied",
    )


def folder_refused(studies):
    """The same as `refused` for a study in a folder of its own."""
    if sys.platform != "linux":
        return
    result, errors = studies.run(
        "refused",
        *("--study-dir", studies.directory / "folder-refused"),
        workers=8,
        private_memory=320 << 20,
    )
    require(
        [trial["status"] for trial in result["trials"]] == ["ok"] * 8
        and SHORT.fullmatch(errors),
        f"{[trial['status'] for trial in result['trials']]}, {errors}",
    )


def folder(studies):
    """A study in a folder of its own has the same memory, and every part names these trials."""
    for schedule in ("batches", "rolling"):
        result, errors = studies.run(
            "beside",
            *("--schedule", schedule),
            *("--study-dir", studies.directory / f"folder-beside-{schedule}"),
        )
        require(
            (result["best_trial_id"], result["best_value"]) == (2, 100.0)
            and "trials_out_of_room" not in result
            and SHORT.sub("", errors, count=1) == "",
            f"{schedule}: another winner: {result['best_trial_id']}, {errors}",
        )
    result, errors = studies.run(
        "limit",
        *("--study-dir", studies.directory / "folder-limit"),
        PINEFORGE_MEMORY_LIMIT_BYTES="50000000",
    )
    require(
        [trial["net_profit"] for trial in result["trials"]] == [50_000_000.0] * 8
        and errors == "",
        f"the user's limit: {[trial['net_profit'] for trial in result['trials']]}, {errors}",
    )
    # The trials that never have room are all in the first of two parts. The study names them in
    # both, since the best trial is that of the whole study. Only the first one ends with 3.
    study = studies.directory / "folder-never"
    for part, code in ((1, 3), (2, 0)):
        result, errors = studies.run(
            "never", "--study-dir", study, "--max-trials", "4", exit_code=code
        )
        require(
            result["trials_out_of_room"] == 3
            and result["out_of_room_trial_ids"] == [1, 2, 3]
            and result["trials_completed"] == 4 * part,
            f"part {part} does not name the trials: {result}",
        )
        require(
            SHORT.sub("", errors, count=1)
            == f"pineforge-hpo-native: 3 of {4 * part} trials ended because memory or "
            "disk space ran out; they are not ranked\n",
            f"standard error of part {part}: {errors!r}",
        )
    info = json.loads(
        subprocess.run(
            [studies.native, "study", "info", study], stdout=subprocess.PIPE, check=True
        ).stdout
    )
    require(
        (info["trials_out_of_room"], info["out_of_room_trial_ids"]) == ("3", ["1", "2", "3"]),
        f"study info: {info['trials_out_of_room']}, {info['out_of_room_trial_ids']}",
    )


def folder_stopped(studies):
    """A trial that waits to run alone when its part ends isn't finished: the next part runs it."""
    whole = studies.directory / "stopped-whole.jsonl"
    studies.run("beside", "--trials-file", whole)
    wanted = [json.loads(line) for line in whole.read_text().splitlines()]
    batch, rolling = ("--batch-size", "8"), ("--schedule", "rolling")
    wall = ("--max-wall-seconds", "2")
    # The trial 2 waits as long as the trial 3 runs, and that one ends the part.
    for name, schedule, stop, limits, reason, code, finished in (
        ("signal", batch, "signal", (), "cancelled", 0, [0, 1, 3]),
        ("rolling", rolling, "signal", (), "cancelled", 0, [0, 1, 3]),
        ("deadline", batch, "2200", wall, "deadline", 0, [0, 1, 3]),
        ("grace", batch, "9000", (*wall, "--wall-grace-seconds", "0"), "deadline", 3, [0, 1]),
        ("timeout", batch, "9000", ("--trial-timeout-seconds", "1"), "trial_timeout", 3,
         [0, 1, 3]),
    ):
        study = studies.directory / f"stopped-{name}"
        part_rows = studies.directory / f"stopped-{name}.jsonl"
        options = (*schedule, "--study-dir", study, "--trials-file", part_rows)
        ids = []
        for part, trials in ((1, 8), (2, 8 - len(finished))):
            result, errors = studies.run(
                "beside",
                *(*options, "--max-trials", str(trials)),
                *(limits if part == 1 else ()),
                exit_code=code if part == 1 else 0,
                **({"PFH_TEST_STOP": stop} if part == 1 else {}),
            )
            stopped = STOPPED.search(errors)
            counts = stopped and tuple(map(int, stopped.groups()))
            require(
                "trials_out_of_room" not in result
                and SHORT.sub("", STOPPED.sub("", errors, count=1), count=1) == ""
                and counts == ((len(finished), 8 - len(finished)) if part == 1 else None),
                f"{name}, part {part}: a trial that has had one run of two is counted: {errors}",
            )
            lines = part_rows.read_text().splitlines()
            ids.append([json.loads(line)["trial_id"] for line in lines])
            if part == 1:
                require(
                    result["stop_reason"] == reason and result["trials_completed"] == len(ids[0]),
                    f"{name}: {result['stop_reason']}, {result['trials_completed']}",
                )
        require(ids == [finished, [i for i in range(8) if i not in finished]], f"{name}: {ids}")
        require(
            (result["best_trial_id"], result["best_value"]) == (2, 100.0),
            f"{name}: another winner: {result['best_trial_id']}",
        )
        lines = subprocess.run(
            [studies.native, "study", "export", study], stdout=subprocess.PIPE, check=True
        ).stdout.splitlines()
        rows = [json.loads(line) for line in lines]
        if name == "timeout":
            require(rows[3]["status"] == "trial_timeout", f"the trial 3 ended: {rows[3]}")
            rows[3] = wanted[3]
        require(rows == wanted, f"{name}: other rows than those of one run")


def main():
    native, strategy, older, *names = sys.argv[1:]
    cases = {
        case.__name__: case
        for case in (
            *(beside, waits, refused, never, limit, bars),
            *(folder, folder_refused, folder_stopped),
        )
    }
    failures = 0
    with tempfile.TemporaryDirectory(prefix="pfh-memory-") as directory:
        studies = Studies(native, strategy, older, Path(directory))
        for name in names or cases:
            try:
                cases[name](studies)
                print(f"{name}: ok")
            except AssertionError as error:
                failures += 1
                print(f"{name}: FAILED: {error}")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
