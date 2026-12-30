#!/usr/bin/env python3
"""Searches of scripts with `timestamp`, with the real converter and the real engine.

The C++ that the converter writes for `timestamp` can set the time zone of the whole process. The
runner knows such a strategy by the name of the converter's lock and keeps its runs apart
(src/cli/time_zone_runs.hpp). test_time_zone_runs.py asks that of a strategy that has the words of
one converter copied into it. Here the converter of this repository writes them itself. So this is
the test to run before its link is moved: if a new one gives its lock another name, the runs go
back onto threads, and rows come out wrong. It needs a full build with the engine and is run by
hand:

    python3 tests/test_time_zone_runs_e2e.py --native build/bin/pineforge-hpo-native --output DIR

Two scripts trade between a "from" and a "to" date: one in New York's time, and one in the time of
its market, which is UTC. Each is searched ROUNDS times over with sixteen workers, on its own and
with --seccomp, and every row has to be the one that a search with one worker gives. A search with
--seccomp has no process for each run, so there the runner has to say that one runs at a time,
as long as the converter's C++ sets the time zone, and not a day longer.

On a machine with few processors two runs seldom meet. `--control RUNNER` takes a runner of 2.0.3 or
older as well: if that one gives no wrong row, the machine can't show the fault, and that ends the
test with an error, too.
"""

from __future__ import annotations

import argparse
import json
import math
from pathlib import Path
import random
import re
import subprocess
import sys

sys.dont_write_bytecode = True
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "external/pineforge-codegen-oss"))
from pineforge_hpo.cli import prepare_run  # noqa: E402

ONE_AT_A_TIME = "only one of the 16 workers runs a trial at a time"
# What C++ needs to set the time zone of its process.
SETS = re.compile(r'"TZ"|\b(?:setenv|unsetenv|putenv|tzset)\b')
HOUR = 3_600_000
FIRST = 1_704_067_200_000  # 2024-01-01T00:00:00Z
BARS = 200  # few, so that a run takes some milliseconds: short runs meet most often
SETTINGS = 400
ROUNDS = 10
SCRIPT = """//@version=6
strategy("Between two dates")
length = input.int(5, "N", minval=1, maxval=400)
start = timestamp({zone}2024, 1, 2, 0, 0)
end = timestamp({zone}2024, 1, 8, 0, 0)
wide = (bar_index + length) % 3 == 0
if time >= start and time < end and wide
    strategy.entry("Long", strategy.long)
if strategy.position_size > 0 and not wide
    strategy.close("Long")
"""
SCRIPTS = {"new-york": '"America/New_York", ', "market-in-utc": ""}


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def write_prices(path):
    draw = random.Random(20260104)
    price = 100.0
    rows = ["timestamp,open,high,low,close,volume"]
    for bar in range(BARS):
        opened, price = price, max(20.0, price + draw.gauss(0, 1) + math.sin(bar))
        high, low = max(opened, price) + 0.5, min(opened, price) - 0.5
        rows.append(f"{FIRST + bar * HOUR},{opened},{high},{low},{price},100")
    path.write_text("\n".join(rows) + "\n", encoding="utf-8")


def write_study(folder, script, workers):
    study = {
        "schema_version": 1,
        "mode": "single_strategy",
        "strategies": [
            {
                "id": script.stem,
                "source": str(script),
                "datasets": ["prices"],
                "fixed_inputs": {},
                "strategy_overrides": {},
                "search_space": {
                    "N": {"kind": "integer", "low": 1, "high": SETTINGS, "step": 1}
                },
            }
        ],
        "datasets": [
            {
                "id": "prices",
                "ohlcv": str(folder / "prices.csv"),
                "input_tf": "60",
                "script_tf": "60",
                "chart_timezone": "UTC",
            }
        ],
        "objective": {
            "kind": "expression",
            "direction": "maximize",
            "expression": "metrics.all.net_profit",
            "constraints": [],
            "nan_policy": "fail_trial",
            "division_by_zero": "fail_trial",
        },
        "sampler": {"kind": "grid", "seed": 1, "trials": SETTINGS},
        "execution": {"workers": workers, "isolation": "threads"},
    }
    path = folder / f"{script.stem}-{workers}.json"
    path.write_text(json.dumps(study, indent=2), encoding="utf-8")
    return path


def search(command):
    """The rows of a search, and what it says on the screen."""
    done = subprocess.run(command, capture_output=True, text=True, check=False)
    require(done.returncode == 0, f"exit {done.returncode}: {done.stderr[-2000:]}")
    rows = {
        row["trial_id"]: (row["parameters"], row["net_profit"], row["total_trades"])
        for row in json.loads(done.stdout)["trials"]
    }
    require(len(rows) == SETTINGS, f"{len(rows)} rows and not {SETTINGS}")
    return rows, done.stderr


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--control", type=Path, help="a runner of 2.0.3 or older")
    args = parser.parse_args()
    folder = args.output.resolve()
    folder.mkdir(parents=True, exist_ok=True)
    write_prices(folder / "prices.csv")
    ways = [[], ["--seccomp"]] if sys.platform.startswith("linux") else [[]]
    seen_by_control = 0
    for name, zone in SCRIPTS.items():
        script = folder / f"{name}.pine"
        script.write_text(SCRIPT.format(zone=zone), encoding="utf-8")
        commands = {}
        for workers in (1, 16):
            commands[workers], artifact = prepare_run(
                write_study(folder, script, workers),
                ROOT / "external/pineforge-engine",
                folder / "cache",
                native=args.native.resolve(),
            )
        sets = SETS.search(Path(artifact["generated_cpp"]).read_text()) is not None
        right, _ = search(commands[1])
        require(
            len({row[1] for row in right.values()}) > 1,
            f"{name}: every setting makes the same, so no row could show another zone",
        )
        for way in ways:
            wrong = 0
            for _ in range(ROUNDS):
                rows, said = search([*commands[16], *way])
                wrong += sum(rows[trial] != right[trial] for trial in right)
                shared = bool(way) or not sys.platform.startswith("linux")
                told = ONE_AT_A_TIME in said
                require(
                    told == (sets and shared),
                    f"{name} {way}: the C++ {'sets' if sets else 'leaves'} the time zone, "
                    f"and the runner {'says' if told else 'does not say'} that one runs at "
                    "a time. It knows such a strategy by the name of the converter's "
                    "lock: src/cli/time_zone_runs.hpp",
                )
            require(
                wrong == 0, f"{name} {way}: {wrong} rows are not those of one worker"
            )
            print(f"{name} {' '.join(way) or 'on its own'}: {ROUNDS} searches, right")
        if args.control is not None and sets:
            command = [str(args.control.resolve()), *commands[16][1:]]
            for _ in range(ROUNDS):
                rows, _ = search(command)
                seen_by_control += sum(rows[trial] != right[trial] for trial in right)
    if args.control is not None:
        require(
            seen_by_control > 0, "the control is right, too: this machine shows nothing"
        )
        print(
            f"the control: {seen_by_control} wrong rows, so this machine shows the fault"
        )


if __name__ == "__main__":
    main()
