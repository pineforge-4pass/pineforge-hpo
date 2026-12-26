"""Runs in processes of their own: test_worker_processes.py NATIVE STRATEGY [CASE...]

A study begins with each run in a process. What ends such a process ends one trial and not the
study. Short runs that all fit into memory go on with threads, which are faster, and come back
when one finds no room. Whoever is killed, no process and no work file of the study stays behind.
"""

from __future__ import annotations

import ctypes
import json
import os
from pathlib import Path
import resource
import signal
import subprocess
import sys
import tempfile
import time

from test_memory_room import NO_TRADE, SHORT, require

WORKERS = 4
# As the command does: it starts the runner and says who it is.
COMMAND = """
import os, subprocess, sys
environment = {**os.environ, "PINEFORGE_HPO_PARENT": str(os.getpid())}
subprocess.run(sys.argv[1:], env=environment)
"""
# A program that starts the runner and stays between it and the command.
BETWEEN = ("/bin/sh", "-c", '"$@"; exit $?', "between")
PR_SET_CHILD_SUBREAPER = 36
PR_SET_THP_DISABLE = 41


class Studies:
    def __init__(self, native, strategy, directory):
        self.native, self.strategy, self.directory = native, strategy, directory
        self.chart = directory / "chart.csv"
        self.chart.write_text(
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,100,102,99,101,10\n"
            "1700000060000,101,103,100,102,11\n"
        )
        self.work_files = directory / "work-files"
        self.work_files.mkdir()
        self.environment = {**os.environ, "TMPDIR": str(self.work_files)}

    def command(self, case, trials, workers=WORKERS, *options):
        """Length 1 to `trials`, in this order."""
        return [
            *(self.native, "run", "--strategy", self.strategy),
            *("--ohlcv", str(self.chart), "--input-tf", "1", "--script-tf", "1"),
            *("--objective", "net_profit", "--sampler", "grid"),
            *("--int-dim", "Length", "1", str(trials), "1", "--max-trials", str(trials)),
            *("--fixed-input", "Case", case, "--workers", str(workers)),
            *options,
        ]

    def run(self, case, trials, workers=WORKERS, private_memory=None):
        def bound():
            resource.setrlimit(resource.RLIMIT_DATA, (private_memory, private_memory))

        completed = subprocess.run(
            self.command(case, trials, workers),
            capture_output=True,
            text=True,
            env=self.environment,
            preexec_fn=bound if private_memory else None,
        )
        require(
            completed.returncode == 0,
            f"{case}: exit {completed.returncode}: {completed.stderr}{completed.stdout[:2000]}",
        )
        trials = json.loads(completed.stdout)["trials"]
        return trials, completed.stderr.removesuffix(NO_TRADE)

    def alive(self):
        """{process: its parent}, of those that have this study's chart in their command."""
        found = {}
        for entry in Path("/proc").glob("[0-9]*"):
            try:
                if os.fsencode(self.chart) not in (entry / "cmdline").read_bytes():
                    continue
                state, parent = (entry / "stat").read_text().rsplit(")", 1)[1].split()[:2]
            except OSError:  # it has gone meanwhile
                continue
            if state not in "ZX":
                found[int(entry.name)] = int(parent)
        return found

    def wait_for(self, count, seconds):
        end = time.monotonic() + seconds
        while len(self.alive()) != count and time.monotonic() < end:
            time.sleep(0.05)
        return self.alive()

    def collected(self):
        """How many ended processes nobody had waited for: this program is told of them then."""
        self.wait_for(0, 10)
        count = 0
        while True:
            try:
                process, _ = os.waitpid(-1, os.WNOHANG)
            except ChildProcessError:
                return count
            if process == 0:
                return count
            count += 1


def ends(studies):
    """A library that ends its process ends that trial alone, and the row says how."""
    trials, errors = studies.run("ends", 24)
    failed = {
        trial["parameters"]["Length"]: trial
        for trial in trials
        if trial["status"] != "ok"
    }
    require(len(trials) == 24 and sorted(failed) == [2, 3, 4, 5], f"rows: {trials}")
    require(
        all(
            (trial["status"], trial["failure_code"], trial["failure_origin"])
            == ("engine_error", "engine_unclassified_error", "engine")
            for trial in failed.values()
        ),
        f"the four rows: {failed}",
    )
    # The last one throws something that no run may throw.
    for length, how in (
        *((2, "signal 6"), (3, "signal 11")),
        *((4, "exit code 3"), (5, "exit code 70")),
    ):
        require(how in failed[length]["error"], failed[length]["error"])
    require(errors == "", f"standard error: {errors}")


def places(studies):
    """Short runs go on with threads, long ones stay in processes."""
    trials, errors = studies.run("short", 96)
    in_process = [trial["net_profit"] for trial in trials]
    require(
        in_process[:WORKERS] == [1.0] * WORKERS and in_process[-1] == 0.0,
        f"short runs in processes: {in_process}",
    )
    trials, more = studies.run("long", 16)
    in_process = [trial["net_profit"] for trial in trials]
    require(in_process == [1.0] * 16, f"long runs in processes: {in_process}")
    require(errors + more == "", f"standard error: {errors}{more}")


def kept(studies):
    """A short run on a thread finds the memory of the one before it, and asks for no new pages."""

    def faults(trials):
        before = resource.getrusage(resource.RUSAGE_CHILDREN).ru_minflt
        studies.run("texts", trials)
        return resource.getrusage(resource.RUSAGE_CHILDREN).ru_minflt - before

    # A huge page would bring 2 MiB with one fault. The studies take this over.
    prctl = ctypes.CDLL(None).prctl
    prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0)
    more = faults(120) - faults(20)
    prctl(PR_SET_THP_DISABLE, 0, 0, 0, 0)
    pages = 100 * (4 << 20) // resource.getpagesize()
    require(more < pages // 8, f"{more} new pages for 100 runs that use {pages}")


def later(studies):
    """Runs on threads that find no room bring the study back into processes."""
    trials, errors = studies.run("later", 64, workers=8, private_memory=400 << 20)
    require(
        [trial["status"] for trial in trials] == ["ok"] * 64,
        f"{[trial['status'] for trial in trials]}, {errors}",
    )
    in_process = [trial["net_profit"] for trial in trials]
    require(in_process[-16:] == [1.0] * 16, f"the last runs: {in_process}")
    require(SHORT.fullmatch(errors), f"standard error: {errors}")


def quiet(studies):
    """C code that is refused memory on a thread can go on without a word. Such a run runs again."""
    trials, errors = studies.run("quiet", 64, workers=16, private_memory=480 << 20)
    require(
        [trial["status"] for trial in trials] == ["ok"] * 64,
        f"{[trial['status'] for trial in trials]}, {errors}",
    )
    wrong = [trial["parameters"]["Length"] for trial in trials if trial["net_profit"] < 0]
    require(not wrong, f"refused, and still in the result: {wrong}")
    require(SHORT.fullmatch(errors), f"standard error: {errors}")


def gone(studies):
    """A worker that was gone before it got its trial costs no run."""
    trials, errors = studies.run("gone", 8, workers=2)
    require([trial["status"] for trial in trials] == ["ok"] * 8, f"rows: {trials}")
    require(errors == "", f"standard error: {errors}")


def struck(studies):
    """A run that the system has killed runs once more, also with one worker."""
    trials, _ = studies.run("struck", 4, workers=1)
    require([trial["status"] for trial in trials] == ["ok"] * 4, f"rows: {trials}")


def counted(studies):
    """What the runs cost is the study's own time, and it leaves nobody a process to collect."""
    before = resource.getrusage(resource.RUSAGE_CHILDREN)
    studies.run("busy", 16)
    after = resource.getrusage(resource.RUSAGE_CHILDREN)
    spent = after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime
    require(spent > 0.7, f"16 runs of 50 ms: {spent:.2f} s")
    require(studies.collected() == 0, "ended processes that nobody has waited for")


def limited(studies):
    """A time limit ends the runs that are at work, and the study still collects them."""
    for folder in ((), ("--study-dir", str(studies.directory / "study"))):
        completed = subprocess.run(
            studies.command("endless", 8, WORKERS, "--trial-timeout-seconds", "1", *folder),
            capture_output=True,
            text=True,
            env=studies.environment,
        )
        require(
            completed.returncode == 3
            and json.loads(completed.stdout)["stop_reason"] == "trial_timeout",
            f"exit {completed.returncode}: {completed.stderr}{completed.stdout[:2000]}",
        )
        require(studies.collected() == 0, "ended processes that nobody has waited for")


def between(studies):
    """Another program may stand between the command and the runner."""
    completed = subprocess.run(
        [*BETWEEN, *studies.command("short", 8)],
        capture_output=True,
        text=True,
        env={**studies.environment, "PINEFORGE_HPO_PARENT": str(os.getpid())},
    )
    require(
        completed.returncode == 0 and len(json.loads(completed.stdout)["trials"]) == 8,
        f"exit {completed.returncode}: {completed.stderr}{completed.stdout[:2000]}",
    )


def killed(studies):
    """Of a killed worker the trial runs again. A killed runner or command leaves nothing."""
    with subprocess.Popen(
        studies.command("long", 64), stdout=subprocess.PIPE, env=studies.environment
    ) as runner:
        parents = studies.wait_for(2 + WORKERS, 30)
        workers = [one for one in parents if parents.get(parents[one]) == runner.pid]
        require(len(workers) == WORKERS, f"{runner.pid} has started {parents}")
        os.kill(workers[0], signal.SIGKILL)
        result = json.loads(runner.stdout.read())
    require(
        runner.returncode == 0
        and [trial["status"] for trial in result["trials"]] == ["ok"] * 64,
        f"exit {runner.returncode}, {[trial['status'] for trial in result['trials']]}",
    )
    require(not studies.alive(), f"left at the end: {studies.alive()}")
    native = studies.command("endless", 8)
    # The command, the runner, the process that starts the workers, and the workers. The one that
    # starts them collects them. Its own parent has ended before it, and that one's, too.
    for command, count, orphans in (
        (native, 2 + WORKERS, 1),
        ([sys.executable, "-c", COMMAND, *native], 3 + WORKERS, 2),
    ):
        with subprocess.Popen(
            command, stdout=subprocess.DEVNULL, env=studies.environment
        ) as first:
            found = studies.wait_for(count, 30)
            require(len(found) == count, f"{count} processes expected: {found}")
            first.kill()
        left = studies.wait_for(0, 10)
        for process in left:
            os.kill(process, signal.SIGKILL)
        require(not left, f"left behind by {command[0]}: {left} of {found}")
        collected = studies.collected()
        require(collected == orphans, f"{collected} ended processes of {command[0]}")


def main():
    native, strategy, *names = sys.argv[1:]
    cases = {
        case.__name__: case
        for case in (
            *(ends, places, kept, later, quiet, gone, struck),
            *(counted, limited, between, killed),
        )
    }
    # Processes whose own parent has ended fall to this one.
    ctypes.CDLL(None).prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)
    failures = 0
    for name in names or cases:
        with tempfile.TemporaryDirectory(prefix="pfh-processes-") as directory:
            try:
                studies = Studies(native, strategy, Path(directory))
                cases[name](studies)
                files = [path.name for path in studies.work_files.iterdir()]
                require(not files, f"work files left behind: {files}")
                print(f"{name}: ok")
            except AssertionError as error:
                failures += 1
                print(f"{name}: FAILED: {error}")
    return 1 if failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
