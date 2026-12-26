"""Measures what a part of a study costs, however many trials the study has.

The folders are made without a strategy. What is measured is the runner itself, each
time with the folder's files out of memory: `study plan`, `study join`, and parts of a
few trials. README.md says what each number means.
"""

from __future__ import annotations

import argparse
from itertools import pairwise
import json
import os
from pathlib import Path
import select
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
from typing import NamedTuple

SIZES = [10_000, 1_000_000, 100_000_000]

# Each of these keeps something else in its folder: observations, sorted points, bits.
SEARCHES = {
    "tpe": [
        "--sampler tpe",
        "--real-dim Alpha 0 1 continuous",
        "--real-dim Beta 0 1 continuous",
        "--int-dim Length 1 100 1",
    ],
    "once": [
        "--sampler tpe --candidate-policy without_replacement",
        "--int-dim Beta 1 10000000000 1",
        "--int-dim Length 1 100 1",
    ],
    "random": [
        "--sampler random",
        "--int-dim Beta 1 1000000 1",
        "--int-dim Length 1 100 1",
    ],
}
SETTINGS = [
    "--objective metrics.all.net_profit",
    "--record-metric metrics.all.profit_factor",
    "--input-tf 1 --script-tf 5",
    "--bar-magnifier true --magnifier-samples 6 --magnifier-distribution triangle",
    "--fixed-input BatchPrefixTest 1 --fixed-input BatchPrefixJitter 0",
    "--batch-size 8 --workers 4 --seed 7",
]

# A number has grown if the largest folder needs more than FACTOR times what the one
# before it needs, and this step on top. The step is what a machine gives by chance, and
# what the few files more take that such a study has.
FACTOR = 1.25
STEPS = {
    "start, ms": 20,
    "start, KB read": 1024,
    "commit, ms": 10,
    "commit, KB written": 64,
    "part, MB of memory": 8,
    "plan, ms": 10,
    "plan, MB of memory": 4,
    "join, ms": 200,
    "join, KB read": 1024,
    "join, MB of memory": 16,
}


class Measured(NamedTuple):
    ms: float
    rows: list  # of --progress-fd, each with the time at which it came
    output: bytes
    memory: float  # MB at most, without mapped files
    resident: float  # the same with them
    read: float  # KB from the disk


def words(lines):
    return " ".join(lines).split()


def forget(folder):
    """Takes the files out of memory, so that the next command reads them anew."""
    for path in folder.iterdir():
        with path.open("rb") as file:
            os.posix_fadvise(file.fileno(), 0, 0, os.POSIX_FADV_DONTNEED)


def own_memory(pid):
    """What a process has at this moment in KB, without the files that it maps."""
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith("RssAnon:"):
            return int(line.split()[1])
    return 0


def read_so_far():
    """KB that this process and those it has waited for have read from the disk."""
    counts = Path("/proc/self/io").read_text().split()
    return int(counts[counts.index("read_bytes:") + 1]) / 1024


def measure(command, folder, progress=False):
    forget(folder)
    reader, writer = os.pipe()
    command = [str(word) for word in command]
    if progress:
        command += ["--progress-fd", str(writer)]
    output = tempfile.TemporaryFile()
    errors = tempfile.TemporaryFile()
    read_before = read_so_far()
    began = time.perf_counter()
    child = subprocess.Popen(command, stdout=output, stderr=errors, pass_fds=[writer])
    os.close(writer)
    rows = []
    rest = b""
    memory = 0
    while True:
        memory = max(memory, own_memory(child.pid))
        if not select.select([reader], [], [], 0.002)[0]:
            continue
        piece = os.read(reader, 1 << 16)
        if not piece:  # nobody can write any more, so the process has ended
            break
        now = 1000 * (time.perf_counter() - began)
        *lines, rest = (rest + piece).split(b"\n")
        rows += [(now, json.loads(line)) for line in lines]
    os.close(reader)
    _, status, usage = os.wait4(child.pid, 0)
    ms = 1000 * (time.perf_counter() - began)
    read = read_so_far() - read_before
    child.returncode = os.waitstatus_to_exitcode(status)
    output.seek(0)
    errors.seek(0)
    if child.returncode not in (0, 2):
        print(*command, "ended with", child.returncode, errors.read().decode())
        sys.exit(1)
    return Measured(
        ms,
        rows,
        output.read(),
        memory / 1024,
        usage.ru_maxrss / 1024,
        read,
    )


def numbers(native, run, folder):
    """All that is measured with one folder, by its name."""
    sizes = [path.stat().st_size for path in folder.iterdir()]
    study = folder / "study.json"
    made = study.read_bytes()

    def fresh(*command, **how):
        """Measures a command with the study as it was made."""
        with study.open("wb") as file:
            file.write(made)
            file.flush()
            os.fsync(file.fileno())
        return measure(command, folder, **how)

    # With --keep-replaced all files stay there that the study names as it was made.
    plan = [native, "study", "plan", folder, "--trials"]
    plans = [fresh(*plan, 1_000_000) for _ in range(5)]
    due = json.loads(plans[0].output)["joins"]
    join = [native, "study", "join", folder, "--keep-replaced"]
    joins = [fresh(*join) for _ in range(3)]
    part = [*run, "--study-dir", folder, "--no-join", "--keep-replaced", "--max-trials"]
    short = [fresh(*part, 1, progress=True) for _ in range(5)]
    starts = [next(now for now, row in one.rows if "trial_id" in row) for one in short]

    # These commit as often as they can.
    eager = [64, "--study-commit-seconds", 0]
    allowed = json.loads(fresh(*plan, *eager).output)["at_most"]
    parts = [fresh(*part, *eager, progress=True) for _ in range(3)]
    size = study.stat().st_size
    times = []
    written = []
    for one in parts:
        commits = [(now, row) for now, row in one.rows if "study_commit" in row]
        times += [now - last for (last, _), (now, _) in pairwise(commits)]
        for _, row in commits:
            files = row["study_commit"]["files_added"]
            written.append(size + sum(int(file["bytes"]) for file in files))
    plain = measure([*run, "--max-trials", 64], folder, progress=True)

    # A damaged file ends this with an error.
    check = fresh(native, "study", "check", folder)
    return {
        "start, ms": min(starts),
        "start, KB read": min(one.read for one in short),
        "commit, ms": statistics.median(times),
        "commit, KB written": statistics.median(written) / 1024,
        "part, MB of memory": max(one.memory for one in parts),
        "part, with mapped files": max(one.resident for one in parts),
        "part, by study plan": plain.memory + int(allowed["memory_bytes"]) / 1024**2,
        "plan, ms": min(one.ms for one in plans),
        "plan, MB of memory": max(one.memory for one in plans),
        "join, ms": min(one.ms for one in joins),
        "join, KB read": min(one.read for one in joins),
        "join, MB of memory": max(one.memory for one in joins),
        "join, MB of files": sum(int(one["bytes"]) for one in due) / 1024**2,
        "check of all files, ms": check.ms,
        "folder, files": len(sizes),
        "folder, MB": sum(sizes) / 1024**2,
    }


def faults(found):
    """What is wrong with the numbers of one search, given from size to size."""
    out = []
    for trials, one in found.items():
        most = max(one["part, MB of memory"], one["join, MB of memory"])
        if most > one["part, by study plan"]:
            out.append(f"{trials:,} trials take more memory than study plan says")
        if one["join, MB of files"] == 0:
            out.append(f"{trials:,} trials have no join that is due")
    if len(found) > 1:
        *_, small, large = found.values()
        for name, step in STEPS.items():
            if large[name] > FACTOR * small[name] + step:
                out.append(f"{name}: {small[name]:.1f} has become {large[name]:.1f}")
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__.partition("\n")[0])
    parser.add_argument("--build", type=Path, default=Path("build"))
    parser.add_argument("--output", type=Path, default=Path("build/study-folder"))
    parser.add_argument("--search", choices=SEARCHES, action="append")
    parser.add_argument("--trials", type=int, nargs="+", default=SIZES)
    options = parser.parse_args()
    if sys.platform != "linux":
        sys.exit("Linux counts the memory and the reads, so this runs only there")

    build = options.build.resolve()
    native = build / "bin/pineforge-hpo-native"
    maker = build / "bin/pineforge_hpo_fill_study"
    options.output.mkdir(parents=True, exist_ok=True)
    bars = options.output / "bars.csv"
    lines = [f"{1700000000000 + 60000 * bar},100,102,99,101,10" for bar in range(64)]
    bars.write_text("\n".join(["timestamp,open,high,low,close,volume", *lines, ""]))
    run = [native, "run", "--strategy", build / "lib/fake_strategy.so", "--ohlcv", bars]
    run += words(SETTINGS)

    everything = {}
    wrong = []
    for search in options.search or SEARCHES:
        command = [*run, *words(SEARCHES[search])]
        found = {}
        for trials in options.trials:
            folder = options.output / f"{search}-{trials}"
            shutil.rmtree(folder, ignore_errors=True)
            began = time.perf_counter()
            # The maker takes the runner's own command line, with a number in front.
            line = [*command[1:], "--study-dir", folder, "--max-trials", 1]
            subprocess.run([str(word) for word in [maker, trials, *line]], check=True)
            seconds = time.perf_counter() - began
            print(f"{search}: {trials:,} trials made in {seconds:.0f} s", flush=True)
            found[trials] = numbers(native, command, folder)
            shutil.rmtree(folder)
        print(f"\n{search:26}", *(f"{trials:>13,}" for trials in found))
        for name in next(iter(found.values())):
            print(f"{name:26}", *(f"{one[name]:>13,.1f}" for one in found.values()))
        print(flush=True)
        everything[search] = found
        wrong += [f"{search}: {fault}" for fault in faults(found)]
    (options.output / "numbers.json").write_text(json.dumps(everything, indent=2))
    print(*(wrong or ["nothing has grown"]), sep="\n")
    return 1 if wrong else 0


if __name__ == "__main__":
    sys.exit(main())
