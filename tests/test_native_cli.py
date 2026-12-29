#!/usr/bin/env python3
"""Black-box regression tests for native CLI initialization and result semantics."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import csv as csv_module
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import struct
import sys
import tempfile


def require(condition: bool, message: str) -> None:
    if not condition:
        raise RuntimeError(message)


def invoke(
    native: Path,
    plugin: Path,
    csv: Path,
    *extra: str,
    sampler: str = "grid",
    max_trials: int = 1,
    workers: int = 1,
    length_low: int = 14,
    length_high: int = 14,
    ohlcv_option: str = "--ohlcv",
    env: dict[str, str] | None = None,
) -> subprocess.CompletedProcess[str]:
    command = [
        str(native),
        "run",
        "--strategy",
        str(plugin),
        ohlcv_option,
        str(csv),
        "--objective",
        "metrics.all.net_profit",
        "--sampler",
        sampler,
        "--max-trials",
        str(max_trials),
        "--workers",
        str(workers),
        "--input-tf",
        "1",
        "--script-tf",
        "5",
        "--chart-timezone",
        "Asia/Taipei",
        "--bar-magnifier",
        "true",
        "--magnifier-samples",
        "6",
        "--magnifier-distribution",
        "triangle",
        "--int-dim",
        "Length",
        str(length_low),
        str(length_high),
        "1",
        *extra,
    ]
    return subprocess.run(command, text=True, capture_output=True, check=False, env=env)


OutputSnapshot = dict[Path, tuple[int, int, bytes | None]]


def output_snapshot(root: Path) -> OutputSnapshot:
    files = {}
    for path in root.rglob("*"):
        info = path.lstat()
        files[path] = (info.st_ino, info.st_mtime_ns, path.read_bytes() if path.is_file() else None)
    return files


def require_output_failure(
    done: subprocess.CompletedProcess[str], target: Path, root: Path,
    before: OutputSnapshot, code: str = "hpo_cli_usage",
) -> None:
    after = output_snapshot(root)
    changed = [str(path) for path in before.keys() | after.keys()
               if before.get(path) != after.get(path)]
    require(not changed, f"refusing {target} changed {changed} (exit {done.returncode})")
    require(done.returncode == 1 and str(target) in done.stderr,
            f"expected exit 1 naming {target}, got {done.returncode}: {done.stderr}")
    document = json.loads(done.stdout)
    require(set(document) == {"schema_version", "ok", "failure"} and document["ok"] is False
            and document["failure"]["code"] == code and document["failure"]["exit_code"] == 1,
            f"expected only a {code} failure for {target}: {done.stdout}")


def require_overwrite_refusal(
    done: subprocess.CompletedProcess[str], target: Path, root: Path,
    before: OutputSnapshot,
) -> None:
    require_output_failure(done, target, root, before)
    message = (f"{target} is there already and isn't a result of pineforge-hpo; "
               "name another file, or add --overwrite")
    require(done.stderr.strip().removeprefix("pineforge-hpo-native: ") == message,
            f"expected {message!r}, got {done.stderr!r}")


def test_run_overwrite(native: Path, plugin: Path, prices: Path, script: Path, spec: Path) -> None:
    root = prices.parent / "outputs"
    root.mkdir()
    result, rows, stats = root / "result.json", root / "rows.jsonl", root / "stats.json"
    destinations = {"--output": result, "--trials-file": rows, "--scheduler-stats": stats}

    def run(paths: dict[str, Path], *extra: str, count: int = 1) -> subprocess.CompletedProcess[str]:
        options = [word for option, path in paths.items() for word in (option, str(path))]
        return invoke(native, plugin, prices, "--progress-fd", "2", *options, *extra,
                      max_trials=count, length_high=15)

    def written(paths: dict[str, Path], *extra: str, count: int = 1) -> None:
        done = run(paths, *extra, count=count)
        require(done.returncode == 0, f"writing {paths}: {done.stderr}")
        report = paths["--output"].read_bytes()
        records = paths["--trials-file"].read_bytes()
        lines = records.splitlines()
        require(report == done.stdout.encode() and records in done.stderr.encode(),
                f"result or progress differs from the files: {done.stderr}")
        require(len(lines) == count
                and json.loads(report)["trials"] == [json.loads(line) for line in lines],
                f"wrong trials after writing {paths}")
        require(json.loads(paths["--scheduler-stats"].read_bytes())["final_json_bytes"]
                == len(report), "stats did not describe the new result")

    written(destinations)
    failed = run({"--output": prices})
    require(failed.returncode == 1 and json.loads(failed.stdout)["ok"] is False, failed.stderr)
    result.write_bytes(failed.stdout.encode())
    written(destinations)
    for prefix in (b"\xef\xbb\xbf", b" \t\r\n", b" " * 65537):
        for path in destinations.values():
            path.write_bytes(prefix + (path.read_bytes() if prefix.startswith(b"\xef") else b""))
        written(destinations)
    parent = root / "parent.json"
    parent.write_bytes(result.read_bytes())
    prior = json.loads(parent.read_bytes())["trials"]
    for flags in ((), ("--overwrite",)):
        link = root / f"linked-parent-{len(flags)}"
        link.hardlink_to(parent)
        before = output_snapshot(root)
        done = run({"--output": link}, "--warm-start", str(parent), "--trials-out", "none", *flags)
        require_output_failure(done, link, root, before)
        require("--warm-start" in done.stderr, done.stderr)
        for option, retention in (("--output", "none"), ("--output", "best-k"),
                                  ("--trials-file", "all"), ("--scheduler-stats", "all")):
            before = output_snapshot(root)
            done = run({option: parent}, "--warm-start", str(parent),
                       "--trials-out", retention, *flags)
            require_output_failure(done, parent, root, before)
            require(option in done.stderr and "--warm-start" in done.stderr, done.stderr)
        for source in (parent, rows):
            continued = root / f"{source.name}-{len(flags)}"
            continued.write_bytes(source.read_bytes())
            done = run({"--output": continued}, "--warm-start", str(continued), *flags)
            require(done.returncode == 0 and continued.read_bytes() == done.stdout.encode(),
                    done.stderr)
            latest = json.loads(done.stdout)
            require(latest["warm_start_trials"] == prior
                    and [trial["trial_id"] for trial in latest["trials"]] == [1],
                    "continuing in place lost a trial")
    written(destinations, count=2)
    # A wrapper writes applied_runtime before artifact. A large index must
    # neither hide the real signature nor count as one in its own right.
    runtime = {"symbols": {f"XNAS:{i}": {"description": 'quoted "}, {' * 32}
                           for i in range(256)}}
    prefix = {"read_first": ["Check the market."], "applied_runtime": runtime}
    wrapped = {**prefix, "artifact": {"artifact_key": "a" * 64, "cache_hit": True},
               **json.loads(result.read_bytes())}
    result.write_text(json.dumps(wrapped))
    require(result.read_bytes().index(b'"artifact"') > 65536, "short runtime fixture")
    written(destinations)
    result.write_text(json.dumps({**prefix, "notes": "unrelated"}))
    before = output_snapshot(root)
    require_output_failure(run(destinations), result, root, before)
    written(destinations, "--overwrite", count=2)
    for option, name, contents in (
        ("--output", "other.csv", prices.read_bytes()),
        ("--output", "other-marked.csv", b"\xef\xbb\xbf" + prices.read_bytes()),
        ("--output", "long-notes", b" " * 65537 + b"keep these notes"),
        ("--output", "failure-with-notes", failed.stdout.encode() + b"keep these notes"),
        ("--output", "other-failure", b'{"schema_version":1,"ok":false,"failure":{}}'),
        ("--output", "two-marks", b"\xef\xbb\xbf" * 2 + parent.read_bytes()),
        ("--output", "backtest.json", b'{"engine":"pineforge","input":{"bars":2},"trades":[]}'),
        ("--output", "different.json", b'{"schema_version":1,"notes":"do not replace"}'),
        ("--output", "other-space.json",
         b'{"schema_version":1,"space_hash_version":1,"space_hash":"handwritten"}'),
        ("--output", "other-artifact.json",
         b'{"artifact":{"artifact_key":"a movie","cache_hit":false,"notes":"keep"}}'),
        ("--output", "strategy.pine", script.read_bytes()),
        ("--output", "study.json", spec.read_bytes()),
        ("--output", "old-rows.jsonl", rows.read_bytes()),
        ("--output", "old-stats.json", stats.read_bytes()),
        ("--trials-file", "old-result.json", result.read_bytes()),
        ("--scheduler-stats", "notes.txt", b"Keep the second chart.\n"),
    ):
        target = root / name
        target.write_bytes(contents)
        paths = {**destinations, option: target}
        if option == "--scheduler-stats":
            paths["--trials-file"] = root / "new.jsonl"
            paths["--study-dir"] = root / "parts"
        before = output_snapshot(root)
        require_overwrite_refusal(run(paths), target, root, before)
        written(paths, "--overwrite")

    child = root / "continued.json"
    continued = run({"--output": child}, "--warm-start", str(parent), "--overwrite")
    require(continued.returncode == 0 and child.read_bytes() == continued.stdout.encode()
            and json.loads(continued.stdout)["trials"][0]["trial_id"] == 1,
            continued.stderr)

    for name in ("symlink", "hardlink"):
        chart = root / f"{name}.csv"
        chart.write_bytes(prices.read_bytes())
        target = root / name
        if name == "symlink":
            target.symlink_to(chart.name)
        else:
            target.hardlink_to(chart)
        paths = {**destinations, "--output": target}
        before = output_snapshot(root)
        require_overwrite_refusal(run(paths), target, root, before)
        require(target.samefile(chart), f"detached {target} from {chart}")
        written(paths, "--overwrite")

    folder = root / "folder"
    folder.mkdir()
    (folder / "notes").write_bytes(b"keep")
    for flags in ((), ("--overwrite",)):
        for path in destinations.values():
            path.write_bytes(b"")
        written(destinations, *flags)
        before = output_snapshot(root)
        done = run({"--output": folder}, *flags)
        require_output_failure(done, folder, root, before, "hpo_output_io_failed")


def test_output_inputs(native: Path, plugin: Path, csv: Path) -> None:
    root = csv.parent / "output-inputs"
    root.mkdir()
    prices = root / "year.csv"
    prices.write_bytes(csv.read_bytes())
    original = prices.read_bytes()
    hard = root / "linked.csv"
    hard.hardlink_to(prices)
    link = root / "prices"
    link.symlink_to(prices.name)
    foreign = root / "foreign.csv"
    foreign.write_bytes(original)
    index = root / "index.json"
    index.write_text(json.dumps({"symbols": {"B": {"feeds": {"1": foreign.name}}}}))
    result = root / "result.json"
    rows = root / "trials.jsonl"
    distinct = invoke(native, plugin, prices, "--output", str(result), "--trials-file", str(rows))
    require(distinct.returncode == 0, distinct.stderr)
    require(json.loads(result.read_bytes())["trials"] == [json.loads(rows.read_bytes())],
            "separate destinations did not receive the trial")
    collisions = (
        (prices, "--output", []), (link, "--trials-file", []), (hard, "--scheduler-stats", []),
        (foreign, "--output", ["--symbol-feeds", str(index)]),
        (foreign, "--output", ["--symbol-feeds", str(index), "--study-dir", str(root / "parts"),
                                "--trials-file", str(root / "new.jsonl")]),
        (index, "--trials-file", ["--symbol-feeds", str(index)]),
        (foreign, "--output", ["--aux-security-feed", str(foreign), "--aux-security-input-tf", "15S"]),
        (result, "--output", ["--trials-file", str(result)]),
    )
    spec = root / "study.json"
    script = root / "strategy.pine"
    script.write_text('//@version=6\nstrategy("Sample")\nplot(input.int(14, "Length"))\n')
    spec.write_text(json.dumps({
        "strategies": [{"source": script.name, "search_space": {
            "Length": {"kind": "integer", "low": 14, "high": 14}}}],
        "datasets": [{"ohlcv": prices.name}],
        "objective": {"kind": "expression", "direction": "maximize",
                      "expression": "metrics.all.net_profit"},
    }))
    encoded = root / "history.bin"
    encode = [native, "warm-encode", "--input", result, "--spec", spec, "--output"]
    done = subprocess.run([*encode, encoded], capture_output=True, text=True, check=False)
    require(done.returncode == 0 and encoded.stat().st_size > 0, done.stderr)
    test_run_overwrite(native, plugin, prices, script, spec)
    before = output_snapshot(root)
    for flags in ((), ("--overwrite",)):
        done = invoke(native, plugin, prices, "--warm-start", str(encoded),
                      "--output", str(encoded), *flags)
        require_output_failure(done, encoded, root, before)
        require("--warm-start" in done.stderr, done.stderr)
        for target, option, extra in collisions:
            done = invoke(native, plugin, prices, *extra, option, str(target), *flags)
            require_output_failure(done, target, root, before)
            require(option in done.stderr, done.stderr)
        for target in (spec, result, hard, script):
            done = subprocess.run([*encode, target, *flags], capture_output=True, text=True)
            require_output_failure(done, target, root, before)

    study = root / "parts"
    done = invoke(native, plugin, prices, "--study-dir", str(study), "--trials-file", str(rows))
    require(done.returncode == 0 and json.loads(rows.read_bytes())["trial_id"] == 0, done.stderr)
    export = [native, "study", "export", study, "--output"]
    for command, expected, foreign_bytes in (
        (encode, encoded.read_bytes(), rows.read_bytes()),
        (export, rows.read_bytes(), encoded.read_bytes()),
    ):
        target = root / f"{command[1]}.out"
        for contents in (original, foreign_bytes):
            target.write_bytes(contents)
            before = output_snapshot(root)
            done = subprocess.run([*command, target], capture_output=True, text=True)
            require_overwrite_refusal(done, target, root, before)
            subprocess.run([*command, target, "--overwrite"], check=True)
            require(target.read_bytes() == expected, f"wrong replacement at {target}")
        with target.open("rb") as previous:
            subprocess.run([*command, target], check=True)
            require(not os.path.samestat(os.fstat(previous.fileno()), target.stat())
                    and target.read_bytes() == expected, f"did not publish a fresh {target}")
        for flags in ((), ("--overwrite",)):
            fresh = root / f"{command[1]}-new{len(flags)}.out"
            subprocess.run([*command, fresh, *flags], check=True)
            require(fresh.read_bytes() == expected, f"did not create {fresh}")
            fresh.write_bytes(b"")
            subprocess.run([*command, fresh, *flags], check=True)
            require(fresh.read_bytes() == expected, f"did not fill empty {fresh}")
    protected = study / "study.json"
    before = output_snapshot(root)
    done = subprocess.run([*export, protected, "--overwrite"], capture_output=True, text=True)
    require_output_failure(done, protected, root, before)
    require("must not name a file of the study itself" in done.stderr, done.stderr)


def test_binary_chart(native: Path, plugin: Path, csv: Path) -> None:
    binary = csv.with_suffix(".bin")
    with csv.open(newline="", encoding="utf-8") as source:
        rows = list(csv_module.DictReader(source))
    binary.write_bytes(
        b"".join(
            struct.pack(
                "<5dq",
                *(float(row[key]) for key in ("open", "high", "low", "close", "volume")),
                int(row["timestamp"]),
            )
            for row in rows
        )
    )
    sidecar = Path(str(binary) + ".json")
    metadata = {
        "format": "pf_bar_t/v1", "record_size": 48, "symbol": "TEST:BIN", "tf": "1",
        "count": len(rows), "first_ts": int(rows[0]["timestamp"]),
        "last_ts": int(rows[-1]["timestamp"]),
        "sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
    }
    sidecar.write_text(json.dumps(metadata), encoding="utf-8")
    # The fixture plugin normally ignores chart prices. This opt-in mode scores the actual
    # chart fields; the changed-input run below proves these comparisons observe the bars.
    study = ("--seed", "170905", "--fixed-input", "ChartBarsTest", "1")
    csv_trials = csv.parent / "csv-trials.jsonl"
    bin_trials = csv.parent / "bin-trials.jsonl"
    baseline = invoke(
        native, plugin, csv, *study, "--trials-file", str(csv_trials),
        max_trials=3, length_low=2, length_high=4,
    )
    mapped = invoke(
        native, plugin, binary, *study, "--trials-file", str(bin_trials),
        max_trials=3, length_low=2, length_high=4, ohlcv_option="--ohlcv-bin",
    )
    require(baseline.returncode == 0, f"binary test CSV study failed: {baseline.stderr}")
    require(mapped.returncode == 0, f"binary study failed: {mapped.stderr}")
    csv_result = json.loads(baseline.stdout)
    bin_result = json.loads(mapped.stdout)
    require(len(bin_result["trials"]) == 3, "binary study did not execute three trials")
    require(
        all(trial["status"] == "ok" for trial in bin_result["trials"]),
        "binary study contains a failed trial",
    )
    # Trial JSONL contains no wall-clock or path fields: compare the complete original bytes,
    # without masking or reserializing any record.
    require(csv_trials.read_bytes() == bin_trials.read_bytes(), "binary/CSV trial bytes differ")
    require(csv_result["trials"] == bin_result["trials"], "binary/CSV trial values differ")

    changed_rows = list(rows)
    changed_rows[0] = {**changed_rows[0], "close": "100.5"}
    changed = csv.parent / "changed.bin"
    changed.write_bytes(
        b"".join(
            struct.pack(
                "<5dq",
                *(float(row[key]) for key in ("open", "high", "low", "close", "volume")),
                int(row["timestamp"]),
            )
            for row in changed_rows
        )
    )
    Path(str(changed) + ".json").write_text(
        json.dumps({**metadata, "sha256": hashlib.sha256(changed.read_bytes()).hexdigest()}),
        encoding="utf-8",
    )
    different = invoke(native, plugin, changed, *study, ohlcv_option="--ohlcv-bin")
    original = invoke(native, plugin, binary, *study, ohlcv_option="--ohlcv-bin")
    require(different.returncode == original.returncode == 0, "chart sensitivity study failed")
    require(
        json.loads(different.stdout)["trials"][0]["objective"]
        != json.loads(original.stdout)["trials"][0]["objective"],
        "binary study ignored the changed chart bar",
    )

    feeds = csv.parent / "feeds.json"
    feeds.write_text(
        json.dumps({"symbols": {"TEST:CSV": {"feeds": {"1": csv.name}}}}),
        encoding="utf-8",
    )
    feed_study = (*study, "--symbol-feeds", str(feeds), "--script-tf", "1")
    csv_feed = invoke(native, plugin, csv, *feed_study)
    bin_feed = invoke(native, plugin, binary, *feed_study, ohlcv_option="--ohlcv-bin")
    require(csv_feed.returncode == 0, f"CSV symbol-feed study failed: {csv_feed.stderr}")
    require(bin_feed.returncode == 0, f"binary chart / CSV feed failed: {bin_feed.stderr}")
    require(
        json.loads(csv_feed.stdout)["trials"] == json.loads(bin_feed.stdout)["trials"],
        "binary chart changed CSV symbol-feed trial results",
    )
    require(
        json.loads(bin_feed.stdout)["trials"][0]["objective"]
        != json.loads(original.stdout)["trials"][0]["objective"],
        "binary-chart study did not consume the CSV symbol feed",
    )

    def refusal(process: subprocess.CompletedProcess[str], cause: str) -> None:
        require(process.returncode == 1, f"expected initialization exit 1: {process.stderr}")
        require(cause in process.stderr, f"missing named refusal {cause!r}: {process.stderr}")
        require(json.loads(process.stdout)["failure"]["exit_code"] == 1, "wrong failure JSON")

    truncated = csv.parent / "truncated.bin"
    truncated.write_bytes(binary.read_bytes()[:-1])
    refusal(
        invoke(native, plugin, truncated, ohlcv_option="--ohlcv-bin"),
        "size is not a multiple of 48",
    )
    sidecar.write_text(json.dumps({**metadata, "count": len(rows) + 1}), encoding="utf-8")
    refusal(
        invoke(native, plugin, binary, ohlcv_option="--ohlcv-bin"),
        "sidecar does not match the bar/close files",
    )
    refusal(
        invoke(native, plugin, csv, "--ohlcv-bin", str(binary)),
        "--ohlcv and --ohlcv-bin are mutually exclusive",
    )
    for csv_path, bin_path in (("", str(binary)), (str(csv), "")):
        refusal(
            subprocess.run(
                [str(native), "run", "--strategy", str(plugin), "--ohlcv", csv_path,
                 "--ohlcv-bin", bin_path, "--objective", "metrics.all.net_profit"],
                text=True, capture_output=True, check=False,
            ),
            "--ohlcv and --ohlcv-bin are mutually exclusive",
        )
    refusal(
        subprocess.run(
            [str(native), "run", "--strategy", str(plugin),
             "--objective", "metrics.all.net_profit"],
            text=True, capture_output=True, check=False,
        ),
        "one of --ohlcv or --ohlcv-bin is required",
    )
    print("binary native CLI: 3-trial byte identity, chart sensitivity, CSV feeds, 6 refusals")


def test_recorded_space_bound(native: Path, plugin: Path, csv: Path) -> None:
    def dimensions(count: int) -> list[str]:
        return [
            argument
            for index in range(count)
            for argument in ("--real-dim", f"x{index}", "-5", "5", "continuous")
        ]

    def recorded_space_bytes(stdout: str) -> int:
        marker = '"space": '
        start = stdout.index(marker) + len(marker)
        _, end = json.JSONDecoder().raw_decode(stdout, start)
        return len(stdout[start:end].encode("utf-8"))

    measured = invoke(
        native,
        plugin,
        csv,
        *dimensions(64),
        "--trials-out",
        "none",
        max_trials=1,
        sampler="random",
    )
    require(measured.returncode == 0, f"large-space control failed: {measured.stderr}")
    measured_json = json.loads(measured.stdout)
    space_bytes = recorded_space_bytes(measured.stdout)
    require(space_bytes > 1, "recorded-space control was unexpectedly empty")
    require(
        measured_json["trials_requested"] == measured_json["trials_completed"] == 1,
        "recorded-space control did not execute its requested row",
    )

    exact = invoke(
        native,
        plugin,
        csv,
        *dimensions(64),
        "--max-recorded-space-bytes",
        str(space_bytes),
        "--trials-out",
        "none",
        max_trials=1,
        sampler="random",
    )
    require(exact.returncode == 0, "recorded-space bound rejected an exact fit")
    require(exact.stdout == measured.stdout, "recorded-space bound changed result bytes")
    output = csv.parent / "refusal-output.json"
    rows = csv.parent / "bound-trials.jsonl"
    metadata = invoke(
        native, plugin, csv, *dimensions(64),
        "--max-recorded-space-bytes", str(space_bytes),
        "--artifact-key", "unrecorded metadata" * 1000,
        "--output", str(output), "--trials-file", str(rows),
        max_trials=1, sampler="random",
    )
    require(metadata.returncode == 0, "recorded-space bound counted unrelated input bytes")
    prior_result, prior_rows = output.read_bytes(), rows.read_bytes()
    require(prior_result == metadata.stdout.encode()
            and json.loads(prior_result)["trials"] == [json.loads(prior_rows)],
            "missing prior result or trial")
    refused = invoke(
        native,
        plugin,
        csv,
        *dimensions(64),
        "--max-recorded-space-bytes",
        str(space_bytes - 1),
        "--output",
        str(output),
        max_trials=1,
        sampler="random",
    )
    require(refused.returncode == 1, "recorded-space overflow did not fail")
    refusal = json.loads(refused.stdout)
    require(
        refusal["failure"]
        == {
            "origin": "hpo",
            "code": "hpo_recorded_space_too_large",
            "args": {"actual_bytes": space_bytes, "max_bytes": space_bytes - 1},
            "exit_code": 1,
        },
        "recorded-space overflow was not typed from the emitted space",
    )
    require(output.read_bytes() == prior_result, "refusal touched --output")
    require("trials" not in refusal, "recorded-space refusal published a result")

    unlimited = invoke(
        native,
        plugin,
        csv,
        *dimensions(200),
        "--max-recorded-space-bytes",
        "unlimited",
        "--trials-out",
        "none",
        max_trials=1,
        sampler="random",
    )
    require(unlimited.returncode == 0, "explicit unlimited recorded-space bound failed")
    unlimited_result = json.loads(unlimited.stdout)
    require(
        unlimited_result["trials_requested"] == unlimited_result["trials_completed"] == 1,
        "explicit unlimited run ignored its requested trial budget",
    )
    require(
        set(unlimited_result["space"]["parameters"])
        == {"Length"} | {f"x{index}" for index in range(200)},
        "large-space control did not record every supplied dimension",
    )
    for value in (None, "0"):
        extra = () if value is None else ("--max-recorded-space-bytes", value)
        automatic = invoke(
            native, plugin, csv, *dimensions(200), *extra, "--trials-out", "none",
            max_trials=1, sampler="random",
        )
        require(
            automatic.returncode == 0,
            f"automatic bound {value} rejected a larger space: {automatic.stderr}",
        )
        require(
            automatic.stdout == unlimited.stdout,
            "automatic and unlimited large-space bytes differ",
        )

    # Feed metadata is added after recorded_space(). It belongs to the emitted byte count,
    # even when compact row metadata or final retention suppresses individual row spaces.
    feeds = csv.parent / "bound-feeds.json"
    feeds.write_text(
        json.dumps({"symbols": {"TEST:BOUND": {"feeds": {"1": str(csv)}}}}),
        encoding="utf-8",
    )
    feed_flags = ("--symbol-feeds", str(feeds), "--script-tf", "1")
    feed_control = invoke(native, plugin, csv, *feed_flags)
    require(feed_control.returncode == 0, "bound feed control failed")
    feed_bytes = recorded_space_bytes(feed_control.stdout)
    require(
        "symbol_feeds" in json.loads(feed_control.stdout)["space"],
        "feed control did not record feed metadata",
    )
    for mode, retention in (("full", "all"), ("hash", "best-k"), ("none", "none")):
        missing_output = csv.parent / f"refused-{mode}.json"
        refused = invoke(
            native, plugin, csv, *feed_flags,
            "--max-recorded-space-bytes", str(feed_bytes - 1),
            "--row-space", mode, "--trials-out", retention,
            "--trials-file", str(rows), "--output", str(missing_output),
        )
        require(refused.returncode == 1, "compact output bypassed the space byte bound")
        require(
            json.loads(refused.stdout)["failure"]["args"]
            == {"actual_bytes": feed_bytes, "max_bytes": feed_bytes - 1},
            "recorded-space count omitted emitted feed metadata",
        )
        require(
            not missing_output.exists() and rows.read_bytes() == prior_rows,
            "bound refusal opened an output or trial destination",
        )

    # Vary symbol/dimension names, domains, escaped choices and feed facts. Measure the
    # raw emitted descriptor: these inputs have no fixed per-symbol or per-dimension size.
    with csv.open(newline="", encoding="utf-8") as source:
        close_sum = sum(float(row["close"]) for row in csv_module.DictReader(source))
    feed_trials = 3
    for symbol_count in (46, 200):
        symbols = {
            f'TEST:BOUND{index}{"資" * (index % 7)}"\\': {
                "feeds": {"1": str(csv)},
                "syminfo": {
                    "currency": f'CUR{index}資"\\',
                    "mintick": (index + 1) / 1000,
                },
            }
            for index in range(symbol_count)
        }
        many_feeds = csv.parent / f"bound-many-feeds-{symbol_count}.json"
        many_feeds.write_text(json.dumps({"symbols": symbols}), encoding="utf-8")
        real_name = f'scale_{symbol_count}_"資\\'
        category_name = "Payload"
        choice = f'choice_{symbol_count}_"資\\\n'
        constraint = "metrics.all.net_profit > 0"
        many_flags = (
            "--symbol-feeds", str(many_feeds), "--script-tf", "1",
            "--real-dim", real_name, str(-symbol_count), str(symbol_count), str(symbol_count),
            "--categorical-choice", category_name, choice,
            "--constraint", constraint,
        )
        many_default = invoke(
            native, plugin, csv, *many_flags, max_trials=feed_trials, length_high=16,
        )
        require(
            many_default.returncode == 0,
            f"default rejected {symbol_count} symbol feeds: {many_default.stderr}",
        )
        many_result = json.loads(many_default.stdout)
        many_bytes = recorded_space_bytes(many_default.stdout)
        require(
            many_result["trials_requested"] == many_result["trials_completed"] == feed_trials
            and len(many_result["trials"]) == feed_trials
            and all(row["status"] == "ok" for row in many_result["trials"]),
            "default feed run did not execute its requested trials",
        )
        recorded_symbols = many_result["space"]["symbol_feeds"]["symbols"]
        require(
            set(recorded_symbols) == set(symbols),
            "default feed run did not record every supplied symbol",
        )
        require(
            all(
                recorded_symbols[name]["facts"] == definition["syminfo"]
                and set(recorded_symbols[name]["feeds"]) == set(definition["feeds"])
                for name, definition in symbols.items()
            ),
            "default feed run changed the supplied feed facts or timeframes",
        )
        parameters = many_result["space"]["parameters"]
        require(
            set(parameters) == {"Length", real_name, category_name}
            and parameters[real_name]
            == {
                "kind": "real", "low": -symbol_count, "high": symbol_count,
                "step": symbol_count, "log": False,
            }
            and parameters[category_name] == {"kind": "categorical", "choices": [choice]}
            and many_result["space"]["objective"]["constraints"] == [constraint]
            and all(
                row["parameters"][category_name] == choice for row in many_result["trials"]
            ),
            "feed control changed the supplied dimensions, escaped choices or constraints",
        )
        require(many_bytes > feed_bytes, "recorded space ignored the additional symbol feeds")
        require(
            many_result["trials"][0]["objective"]
            - json.loads(feed_control.stdout)["trials"][0]["objective"]
            == (len(symbols) - 1) * close_sum,
            "default feed run did not compute from all supplied CSV feeds",
        )
        for value in ("0", "unlimited", str(many_bytes)):
            accepted = invoke(
                native, plugin, csv, *many_flags, "--max-recorded-space-bytes", value,
                max_trials=feed_trials, length_high=16,
            )
            require(
                accepted.returncode == 0,
                f"bound {value} rejected {symbol_count} symbol feeds: {accepted.stderr}",
            )
            require(
                accepted.stdout == many_default.stdout,
                "automatic, unlimited and exact-fit symbol-feed bytes differ",
            )
        many_refused = invoke(
            native, plugin, csv, *many_flags, "--max-recorded-space-bytes", str(many_bytes - 1),
            "--output", str(output), "--trials-file", str(rows),
            max_trials=feed_trials, length_high=16,
        )
        require(many_refused.returncode == 1, "explicit bound admitted oversized feed metadata")
        require(
            json.loads(many_refused.stdout)["failure"]
            == {
                "origin": "hpo",
                "code": "hpo_recorded_space_too_large",
                "args": {"actual_bytes": many_bytes, "max_bytes": many_bytes - 1},
                "exit_code": 1,
            },
            "explicit feed bound lost the typed refusal or actual emitted byte count",
        )
        require(
            output.read_bytes() == prior_result and rows.read_bytes() == prior_rows,
            "explicit feed bound touched an output or trial file",
        )

    # Two parameters and many long choices exercise text bytes without any symbol feeds.
    # Automatic admissions are controls; the input-derived operator bound tests refusal.
    choices = [f'choice_{index}_' + '資"\\\n' * (160 + index) for index in range(24)]
    text_flags = tuple(
        argument
        for choice in choices
        for argument in ("--categorical-choice", "Payload", choice)
    )
    text_trials = len(choices)
    text_default = invoke(native, plugin, csv, *text_flags, max_trials=text_trials)
    require(
        text_default.returncode == 0,
        f"default rejected the text-heavy study: {text_default.stderr}",
    )
    text_result = json.loads(text_default.stdout)
    text_bytes = recorded_space_bytes(text_default.stdout)
    require(
        set(text_result["space"]["parameters"]) == {"Length", "Payload"}
        and text_result["space"]["parameters"]["Payload"]
        == {"kind": "categorical", "choices": choices}
        and "symbol_feeds" not in text_result["space"],
        "text-heavy control did not record the supplied categorical choices",
    )
    require(
        text_result["trials_requested"] == text_result["trials_completed"] == text_trials
        and len(text_result["trials"]) == text_trials
        and all(row["status"] == "ok" for row in text_result["trials"])
        and {row["parameters"]["Payload"] for row in text_result["trials"]} == set(choices),
        "text-heavy control did not execute its requested categorical trials",
    )
    for value in ("0", "unlimited", str(text_bytes)):
        accepted = invoke(
            native, plugin, csv, *text_flags, "--max-recorded-space-bytes", value,
            max_trials=text_trials,
        )
        require(
            accepted.returncode == 0,
            f"bound {value} rejected the text-heavy study: {accepted.stderr}",
        )
        require(
            accepted.stdout == text_default.stdout,
            "automatic, unlimited and exact-fit text-heavy bytes differ",
        )
    text_output_mtime = output.stat().st_mtime_ns
    text_refused = invoke(
        native, plugin, csv, *text_flags, "--max-recorded-space-bytes", str(text_bytes - 1),
        "--output", str(output), "--trials-file", str(rows),
        max_trials=text_trials,
    )
    require(text_refused.returncode == 1, "explicit bound admitted oversized categorical text")
    require(
        json.loads(text_refused.stdout)["failure"]
        == {
            "origin": "hpo",
            "code": "hpo_recorded_space_too_large",
            "args": {"actual_bytes": text_bytes, "max_bytes": text_bytes - 1},
            "exit_code": 1,
        },
        "text-heavy bound lost the typed refusal or raw emitted byte count",
    )
    require(
        output.read_bytes() == prior_result
        and output.stat().st_mtime_ns == text_output_mtime
        and rows.read_bytes() == prior_rows,
        "explicit text-heavy bound touched an output or trial file",
    )

    for value in ("-1", "+1", "1.5", " 1", "1 ", "1e3", "١", "", str(1 << 64)):
        invalid = invoke(native, plugin, csv, "--max-recorded-space-bytes", value)
        require(invalid.returncode == 1, f"invalid recorded-space bound accepted: {value!r}")
        require(
            json.loads(invalid.stdout)["failure"]["code"] == "hpo_cli_usage",
            "invalid recorded-space bound was not a typed usage failure",
        )


def wrapper_fixture(directory: Path, native: Path, plugin: Path,
                    inputs: list[dict[str, str]]) -> tuple[Path, Path, dict[str, str]]:
    """A plugin with its manifest, the real runner, and the environment of the real wrapper."""
    directory.mkdir()
    copied_plugin = directory / plugin.name
    shutil.copyfile(plugin, copied_plugin)
    (directory / "manifest.json").write_text(
        json.dumps({
            "schema_version": 1,
            "input_kind_schema": 1,
            "artifact_key": "a" * 64,
            "plugin_sha256": hashlib.sha256(copied_plugin.read_bytes()).hexdigest(),
            "inputs": inputs,
        }),
        encoding="utf-8",
    )
    # StudySpec has no magnifier flags. This exec-only adapter adds the existing fixture's
    # required backtest settings, forwarding every wrapper argument to the real native runner.
    runner = directory / "native-with-fixture-settings"
    runner.write_text(
        f"#!{sys.executable}\n"
        "import os, sys\n"
        f"os.execv({str(native)!r}, [{str(native)!r}, *sys.argv[1:], "
        "'--bar-magnifier', 'true', '--magnifier-samples', '6', "
        "'--magnifier-distribution', 'triangle'])\n",
        encoding="utf-8",
    )
    runner.chmod(0o755)
    environment = {
        **os.environ,
        "PYTHONPATH": str(Path(__file__).resolve().parents[1] / "python"),
    }
    return copied_plugin, runner, environment


def test_study_limits_wrapper(native: Path, plugin: Path, csv: Path) -> None:
    # The limits of a study file, through the real wrapper and native runner.
    fixture = csv.parent / "limits-wrapper"
    copied_plugin, runner, environment = wrapper_fixture(fixture, native, plugin, [
        {"title": "Length", "type": "int"},
        {"title": "DelayMs", "type": "int"},
        {"title": "SequenceScore", "type": "string", "kind": "string"},
    ])
    study = {
        "schema_version": 1,
        "mode": "single_strategy",
        "strategies": [{
            "id": "fixture", "artifact": str(copied_plugin), "datasets": ["bars"],
            "search_space": {"Length": {"kind": "integer", "low": 0, "high": 15, "step": 1}},
        }],
        "datasets": [{
            "id": "bars", "ohlcv": str(csv), "input_tf": "1", "script_tf": "5",
            "chart_timezone": "Asia/Taipei",
        }],
        "objective": {
            "kind": "expression", "direction": "maximize",
            "expression": "metrics.all.net_profit",
        },
        "sampler": {"kind": "grid", "seed": 0, "trials": 16},
    }

    def run(name: str, delay: int, returncode: int, **limits: object) -> dict[str, object]:
        study["strategies"][0]["fixed_inputs"] = {
            "DelayMs": delay, "SequenceScore": "10,20,error,30",
        }
        study["execution"] = {
            "workers": 1, "isolation": "threads", "batch_size": 1, **limits,
        }
        spec = fixture / f"{name}.json"
        spec.write_text(json.dumps(study), encoding="utf-8")
        output = fixture / f"{name}-result.json"
        completed = subprocess.run(
            [sys.executable, "-m", "pineforge_hpo.cli", "run", str(spec),
             "--native", str(runner), "--output", str(output)],
            capture_output=True, text=True, env=environment, check=False,
        )
        require(
            completed.returncode == returncode,
            f"study {name} exited {completed.returncode}: {completed.stderr}",
        )
        require(
            output.read_text(encoding="utf-8") == completed.stdout,
            f"study {name} did not write the result it printed",
        )
        return json.loads(completed.stdout)

    # Keep a writer open between the native rows and the wrapper's final document.
    spec = fixture / "stream.json"
    spec.write_text(json.dumps({
        **study, "sampler": {**study["sampler"], "trials": 1},
        "execution": {"workers": 1, "isolation": "threads", "batch_size": 1},
    }))

    def one_trial(entry: str, destination: Path) -> subprocess.CompletedProcess[str]:
        both = ["--output", str(destination), "--trials-file", str(destination)]
        if entry == "native":
            return invoke(native, plugin, csv, *both)
        return subprocess.run(
            [sys.executable, "-m", "pineforge_hpo.cli", "run", str(spec),
             "--native", str(runner), *both],
            capture_output=True, text=True, env=environment, check=False,
        )

    pipe = fixture / "stream"
    os.mkfifo(pipe)
    failures = []
    for entry in ("native", "python"):
        fd = os.open(pipe, os.O_RDONLY | os.O_NONBLOCK)
        os.set_blocking(fd, True)
        with os.fdopen(fd, "rb") as reader, ThreadPoolExecutor(1) as pool:
            with pipe.open("wb"):
                received = pool.submit(reader.read)
                done = one_trial(entry, pipe)
            data = received.result().decode()
        if done.returncode:
            failures.append(f"{entry}: {done.stderr}")
            continue
        require(pipe.is_fifo(), f"{entry} replaced the pipe")
        require(done.stdout and data.endswith(done.stdout), f"{entry} lost the final document")
        row = json.loads(data[:-len(done.stdout)])
        require(json.loads(done.stdout)["trials"] == [row], f"{entry} lost the trial")
    require(not failures, "\n".join(failures))
    nowhere = Path(os.devnull)
    # A faulty writer that may write into the device's folder would take the device away.
    for entry in ("native",) if os.access(nowhere.parent, os.W_OK) else ("native", "python"):
        done = one_trial(entry, nowhere)
        require(done.returncode == 0, f"{entry} with both outputs on {nowhere}: {done.stderr}")
        require(len(json.loads(done.stdout)["trials"]) == 1, f"{entry} lost the trial")
        require(nowhere.is_char_device(), f"{entry} replaced {nowhere}")

    free = run("free", 0, 0)
    require(
        (free["stop_reason"], free["trials_completed"]) == ("search_space_exhausted", 16)
        and "early_stop" not in free,
        f"a study without limits did not run to its end: {free['stop_reason']}",
    )
    failed = run("failed", 0, 3, fail_fast=True)
    require(
        failed["stop_reason"] == "trial_failed"
        and failed["early_stop"]["failed_trial_id"] == 2
        and [row["status"] for row in failed["trials"]] == ["ok", "ok", "engine_error"]
        and (failed["best_trial_id"], failed["best_value"]) == (1, 20),
        f"fail_fast did not end the study at its first failed trial: {failed}",
    )
    require(failed["trials"] == free["trials"][:3], "fail_fast changed the trials before the stop")
    limited = run("limited", 500, 0, timeout_seconds=2)
    require(
        limited["stop_reason"] == "deadline" and 0 < limited["trials_completed"] < 16,
        f"timeout_seconds did not end the study: {limited['stop_reason']}",
    )


def test_recorded_space_bound_wrapper(native: Path, plugin: Path, csv: Path) -> None:
    # Run the real wrapper and native runner. The fixture's input changes both the emitted
    # space and parameter rows; no replacement process or constant completion hides forwarding.
    fixture = csv.parent / "bound-wrapper"
    payload = '資"\\\n' * 1200
    copied_plugin, runner, environment = wrapper_fixture(fixture, native, plugin, [
        {"title": "Length", "type": "int"},
        {"title": "Payload", "type": "string", "kind": "string"},
    ])
    spec = fixture / "study.json"
    spec.write_text(
        json.dumps({
            "schema_version": 1,
            "mode": "single_strategy",
            "strategies": [{
                "id": "fixture", "artifact": str(copied_plugin), "datasets": ["bars"],
                "search_space": {
                    "Length": {"kind": "integer", "low": 14, "high": 16, "step": 1},
                    "Payload": {"kind": "categorical", "choices": [payload]},
                },
            }],
            "datasets": [{
                "id": "bars", "ohlcv": str(csv), "input_tf": "1", "script_tf": "5",
                "chart_timezone": "Asia/Taipei",
            }],
            "objective": {
                "kind": "expression", "direction": "maximize",
                "expression": "metrics.all.net_profit",
            },
            "sampler": {"kind": "grid", "seed": 0, "trials": 3},
            "execution": {"workers": 1, "isolation": "threads"},
        }),
        encoding="utf-8",
    )
    control = invoke(
        native, copied_plugin, csv, "--categorical-choice", "Payload", payload,
        "--max-recorded-space-bytes", "unlimited",
        max_trials=3, length_high=16,
    )
    require(control.returncode == 0, f"escaped-space control failed: {control.stderr}")
    start = control.stdout.index('"space": ') + len('"space": ')
    _, end = json.JSONDecoder().raw_decode(control.stdout, start)
    space_bytes = len(control.stdout[start:end].encode("utf-8"))
    require(
        space_bytes > len(payload.encode("utf-8")),
        "wrapper control did not record the escaped payload bytes",
    )
    command = [
        sys.executable, "-m", "pineforge_hpo.cli", "run", str(spec),
        "--native", str(runner), "--result-chunk-bytes", "7", "--diagnostic-bytes", "256",
    ]
    output = fixture / "result.json"
    output.write_bytes(control.stdout.encode())
    before = output.stat()
    refused = subprocess.run(
        [*command, "--max-recorded-space-bytes", str(space_bytes - 1), "--output", str(output)],
        capture_output=True, text=True, env=environment, check=False,
    )
    require(refused.returncode == 1, "wrapper lost the recorded-space refusal")
    require(
        json.loads(refused.stdout) == {
            "schema_version": 1, "ok": False,
            "failure": {
                "origin": "hpo", "code": "hpo_recorded_space_too_large",
                "args": {
                    "actual_bytes": space_bytes,
                    "max_bytes": space_bytes - 1,
                },
                "exit_code": 1,
            },
        },
        f"wrapper did not preserve recorded-space failure metadata: "
        f"{refused.stdout} {refused.stderr}",
    )
    require(
        output.read_bytes() == control.stdout.encode()
        and output.stat().st_mtime_ns == before.st_mtime_ns,
        "wrapper refusal touched --output",
    )
    for value in (None, "0", str(space_bytes), "unlimited", str((1 << 64) - 1)):
        extra = [] if value is None else ["--max-recorded-space-bytes", value]
        accepted = subprocess.run(
            [*command, *extra],
            capture_output=True, text=True, env=environment, check=False,
        )
        require(
            accepted.returncode == 0,
            f"wrapper bound {value} failed ({accepted.returncode}): "
            f"{accepted.stderr} {accepted.stdout[:1200]}",
        )
        result = json.loads(accepted.stdout)
        require(
            result["trials_requested"] == result["trials_completed"] == len(result["trials"]) == 3,
            "wrapper result lost requested or completed rows",
        )
        require(
            [row["parameters"]["Length"] for row in result["trials"]] == [14, 15, 16]
            and all(row["parameters"]["Payload"] == payload for row in result["trials"]),
            "wrapper control ignored its study inputs",
        )
        require(
            len({row["objective"] for row in result["trials"]}) == 3,
            "wrapper control did not compute from the changed Length input",
        )
        require(
            result["space"] == json.loads(control.stdout)["space"],
            "wrapper bound changed the recorded space",
        )


def symbol_info_fixture(native: str, plugin: str, output: str) -> tuple[Path, Path, Path, Path]:
    from test_jailed_profile_e2e import checked_path

    directory = checked_path(output)
    native_path, library = checked_path(native), checked_path(plugin)
    for name in ("manifest.json", "provenance.json"):
        checked_path(library.parent / name)
    csv = checked_path(directory / "bars.csv")
    symbol = checked_path(directory / "symbol.json")
    directory.mkdir(parents=True, exist_ok=True)
    csv.write_text(
        "timestamp,open,high,low,close,volume\n"
        "1700000000000,100,102,99,101,10\n1700000060000,101,103,100,102,11\n"
    )
    return native_path, library, csv, symbol


def tick_table_case(case: str, native: str, plugin: str, output: str) -> None:
    native_path, library, csv, symbol = symbol_info_fixture(native, plugin, output)

    def run(facts, *extra):
        symbol.write_text(json.dumps(facts))
        process = invoke(native_path, library, csv, "--syminfo", str(symbol), *extra)
        require(bool(process.stdout), f"NOT COMPARED {case}: expected JSON, got {process.stderr}")
        return process, json.loads(process.stdout)

    def single_trial(doc):
        trials = doc.get("trials", [])
        require(len(trials) == 1, f"NOT COMPARED {case}: expected one trial, got {doc}")
        return trials[0]

    malformed = {
        "type": (3, "must be a string"),
        "short": ("1", "odd count"),
        "even": ("1 2 3 4", "odd count"),
        "exponent": ("1 2 1e1", "not a plain decimal"),
        "sign": ("+1 2 3", "not a plain decimal"),
        "trailing_point": ("1. 2 3", "not a plain decimal"),
        "unicode_digit": ("１ 2 3", "not a plain decimal"),
        "overflow": ("9" * 400 + " 2 3", "out of range"),
        "tick": ("1 2 0", "tick 2 must be positive"),
        "threshold": ("1 0 3", "threshold 1 must be positive"),
        "equal": ("1 2 3 2 5", "threshold 2 must be above"),
        "descending": ("1 2 3 1 5", "threshold 2 must be above"),
    }
    if case in malformed:
        value, message = malformed[case]
        process, doc = run({"variable_tick_size": value})
        failure = doc.get("failure", {})
        require(process.returncode == 1 and doc["ok"] is False
                and failure.get("code") == "hpo_study_spec_invalid"
                and "syminfo.variable_tick_size" in process.stderr and message in process.stderr,
                f"FAIL T4 {case}: expected hpo_study_spec_invalid ({message}), "
                f"got exit {process.returncode}, code {failure.get('code')}: {process.stderr}")
        print(f"PASS T4 {case}: hpo_study_spec_invalid ({message})")
        return

    if case == "legacy":
        rows = []
        for facts in ({"mintick": 0.25},
                      {"syminfo": {"mintick": 0.25, "variable_tick_size": None}}):
            process, doc = run(facts, "--fixed-input", "ExpectedSymbolCalls", "mintick ")
            trial = single_trial(doc)
            require(process.returncode == 0 and trial["status"] == "ok",
                    f"FAIL T2: expected one successful trial, got {doc}")
            rows.append(trial)
        require(rows[0] == rows[1], f"FAIL T2: absent {rows[0]}, null {rows[1]}")
        print("PASS T2: absent and null tables run on the legacy plugin")
        return

    facts = {"variable_tick_size": ".25 10 2"}
    if case == "order":
        # The last decimal rounds to a positive subnormal. Python split also accepts
        # these whitespace characters; only the digits themselves must be ASCII.
        facts.update(variable_tick_size=".25\u00a0010\t2\u200350\x1c." + "0" * 323 + "5",
                     qty_step=0.5, mincontract=1, series_origin_ms=1234, mintick=0.25,
                     pointvalue=2, timezone="UTC", session="24x7")
        expected = ("qty_step mincontract series_origin_ms mintick pointvalue timezone session "
                    "tick_table 0.25 10 2 50 4.9406564584124654e-324")
        process, doc = run({"syminfo": facts}, "--fixed-input", "ExpectedSymbolCalls", expected)
        trial = single_trial(doc)
        require(process.returncode == 0 and trial["status"] == "ok",
                f"FAIL T6: expected {expected}; {trial['error']}")
        print(f"PASS T6: {expected}")
        return

    require(case in ("missing", "status"), f"unknown tick table case {case}")
    extra = ("--fixed-input", "RefuseTickTable", "1") if case == "status" else ()
    process, doc = run(facts, *extra)
    trial = single_trial(doc)
    code, args = trial["failure_code"], trial["failure_args"]
    missing = case == "missing"
    label = "T3 setter_missing" if missing else "T5 setter returned 7"
    cause = (args == {"reason": "setter_missing"} if missing else
             args != {"reason": "setter_missing"} and "status 7" in trial["error"])
    require(process.returncode == 2 and trial["status"] == "trial_error"
            and code == "hpo_plugin_invalid" and trial["failure_origin"] == "hpo"
            and "strategy_set_syminfo_tick_table" in trial["error"] and cause,
            f"FAIL {label}: expected hpo_plugin_invalid, got exit {process.returncode}, "
            f"{trial['status']}, {code}, {args}: {trial['error']}")
    print(f"PASS {label}: {code}")


def session_calendar_case(case: str, native: str, plugin: str, output: str) -> None:
    from test_jailed_profile_e2e import checked_path

    native_path, library, csv, symbol = symbol_info_fixture(native, plugin, output)
    calendar = checked_path(symbol.parent / "calendar.json")
    days = [[1893594600000, 1893618000000], [1893681000000, 1893691800000]]
    day_keys: dict[str, object] = {"symbol_calendar_days": len(days)}
    for index, (open_ms, close_ms) in enumerate(days):
        day_keys[f"symbol_calendar_open:{index}"] = open_ms
        day_keys[f"symbol_calendar_close:{index}"] = close_ms
    day_calls = "".join(f"{key} " for key in day_keys)

    def sessions(listed):
        return {"schema": "pineforge-symbol-calendar/v1", "symbol": "TESTX:ALPHA1",
                "source": "test fixture", "sessions": listed}

    def run(facts, document, *extra):
        options = []
        if facts is not None:
            symbol.write_text(json.dumps({"syminfo": facts}), encoding="utf-8")
            options += ["--syminfo", str(symbol)]
        if document is not None:
            calendar.write_text(json.dumps(document), encoding="utf-8")
            options += ["--session-calendar", str(calendar)]
        process = invoke(native_path, library, csv, *options, *extra)
        try:
            return process, json.loads(process.stdout)
        except json.JSONDecodeError as error:
            raise RuntimeError(
                f"NOT COMPARED {case}: expected result JSON, got {process.stdout!r} "
                f"(exit {process.returncode}: {process.stderr})"
            ) from error

    def ok_trial(label, facts, document, expected):
        process, doc = run(facts, document, "--fixed-input", "ExpectedSymbolCalls", expected)
        trials = doc.get("trials", [])
        require(process.returncode == 0 and len(trials) == 1 and trials[0]["status"] == "ok",
                f"FAIL {label}: expected symbol calls {expected!r}, got exit "
                f"{process.returncode}: {trials} {process.stderr}")
        print(f"PASS {label}: {expected}")

    if case == "forwarded":
        # The days follow series_origin_ms and precede mintick, one key per call; without
        # --syminfo they are the only symbol calls.
        ok_trial("C1", {"series_origin_ms": 1893456000000, "mintick": 0.25}, sessions(days),
                 "series_origin_ms " + day_calls + "mintick ")
        ok_trial("C1 calendar only", None, sessions(days), day_calls)
        return

    if case == "passthrough":
        # Without --session-calendar the symbol_calendar_ keys of a --syminfo file are fields like
        # any other, as in the engine's report: numbers as metadata and texts as texts, in order.
        known = {"series_origin_ms": 1893456000000, "mintick": 0.25}
        for label, keys, calls in (
                ("whole days and a stray key", {**day_keys, "symbol_calendar_note": "stray"},
                 day_calls + "symbol_calendar_note=stray "),
                ("malformed day count", {"symbol_calendar_days": "two"},
                 "symbol_calendar_days=two ")):
            ok_trial(f"C4 {label}", {**known, **keys}, None,
                     "series_origin_ms " + calls + "mintick ")
        return

    if case == "conflict":
        message = (f"--session-calendar cannot be combined with --syminfo {symbol}, "
                   "which already holds symbol_calendar_ keys")
        for keys in ({"symbol_calendar_days": 0},
                     {"syminfo_metadata": {"symbol_calendar_days": 0}}):
            process, doc = run({"mintick": 0.25, **keys}, sessions(days))
            failure = doc.get("failure", {})
            require(process.returncode == 1 and doc.get("ok") is False and "trials" not in doc
                    and failure.get("code") == "hpo_cli_usage" and failure.get("args") == {}
                    and process.stderr.count(message) == 1,
                    f"FAIL C5: expected hpo_cli_usage ({message}), got exit "
                    f"{process.returncode}, {failure}: {process.stderr}")
        print(f"PASS C5: hpo_cli_usage ({message})")
        return

    if case == "legacy":
        process, doc = run({"mintick": 0.25}, sessions(days))
        trials = doc.get("trials", [])
        require(len(trials) == 1, f"NOT COMPARED {case}: expected one trial, got {doc}")
        trial = trials[0]
        error = trial.get("error", "")
        require(process.returncode == 2 and trial["status"] == "trial_error"
                and trial.get("failure_code") == "hpo_plugin_invalid"
                and trial.get("failure_args") == {"reason": "setter_missing"}
                and "symbol_calendar_days" in error and "strategy_set_syminfo_metadata" in error,
                f"FAIL C2: expected hpo_plugin_invalid setter_missing, got exit "
                f"{process.returncode}: {trial}")
        print("PASS C2: hpo_plugin_invalid setter_missing")
        return

    invalid = {
        "bad_schema": ({**sessions(days), "schema": "pineforge-symbol-calendar/v0"},
                       "must have schema pineforge-symbol-calendar/v1"),
        "no_sessions": (sessions([]), "must list its sessions as [open_ms, close_ms] pairs"),
        "not_integer": (sessions([days[0], [days[1][0] + 0.5, days[1][1]]]),
                        "sessions[1] must hold two integers below 2^53"),
        "reversed_day": (sessions([days[0][::-1], days[1]]),
                         "sessions[0] must close after it opens"),
        "overlap": (sessions([days[0], [days[0][1] - 1, days[1][1]]]),
                    "sessions[1] opens before the previous day closes"),
    }
    require(case in invalid, f"unknown session calendar case {case}")
    document, why = invalid[case]
    message = f"session calendar {calendar} {why}"
    process, doc = run(None, document)
    failure = doc.get("failure", {})
    require(process.returncode == 1 and doc.get("ok") is False and "trials" not in doc
            and failure.get("code") == "hpo_study_spec_invalid"
            and failure.get("args") == {"reason": "study"} and message in process.stderr,
            f"FAIL C3 {case}: expected hpo_study_spec_invalid ({message}), got exit "
            f"{process.returncode}, {failure}: {process.stderr}")
    print(f"PASS C3 {case}: hpo_study_spec_invalid ({message})")


def symbol_facts_case(case: str, native: str, plugin: str, output: str) -> None:
    from test_jailed_profile_e2e import checked_path

    native_path, library, csv, symbol = symbol_info_fixture(native, plugin, output)

    def run(facts, *extra, strict=None, wrapped=True):
        child_env = os.environ.copy()
        child_env.pop("PINEFORGE_STRICT_METADATA", None)
        if strict:
            child_env["PINEFORGE_STRICT_METADATA"] = strict
        document = {"syminfo": facts} if wrapped else facts
        symbol.write_text(json.dumps(document), encoding="utf-8")
        process = invoke(native_path, library, csv, "--syminfo", str(symbol), *extra,
                         env=child_env)
        try:
            return process, json.loads(process.stdout)
        except json.JSONDecodeError as error:
            raise RuntimeError(
                f"NOT COMPARED {case}: expected result JSON, got {process.stdout!r} "
                f"(exit {process.returncode}: {process.stderr})"
            ) from error

    if case == "applied":
        # The names are out of alphabetical order on purpose: the numbers of syminfo_metadata and
        # the strings of _pineforge_runner_syminfo are applied in the order of the file.
        facts = {
            "mintick": 0.25,
            "session_holidays": [20291225, 20300101],
            "session_corrections": [[20291224, "0845-1200"], [20291231, ""]],
            "syminfo_metadata": {
                "zeta": 1, "alpha": " 2.5 ", "flag": True, "note": "words", "none": None,
                "mincontract": 9, "qty_step": 9, "list": [1],
            },
            "_pineforge_runner_syminfo": {
                "strings": {
                    "ticker": "DEMO", "description": "", "prefix": None, "currency": "USD",
                    "country": "US", "shares": 5,
                },
                "type": "futures",
            },
            "pro_name": None, "tickerid": "TEST:DEMO", "extended_hours": "",
            "regular_hours": "0845-1345:23456", "session_kind": "regular", "country": "TW",
            "timezone": "Asia/Taipei", "session": None, "series_origin_ms": 1234,
            "mincontract": 1, "qty_step": 0.5, "unrelated": {"ignored": True},
        }
        expected = (
            "qty_step mincontract series_origin_ms country=TW session_kind=regular "
            "regular_hours=0845-1345:23456 tickerid=TEST:DEMO ticker=DEMO type=futures "
            "ticker=DEMO currency=USD country=US shares=5 zeta alpha flag mintick timezone "
            "correction 20291224 0845-1200 correction 20291231  "
            "holiday 20291225 holiday 20300101 "
        )
        for strict in (None, "1"):
            for wrapped in (True, False):
                process, doc = run(facts, "--fixed-input", "ExpectedSymbolCalls", expected,
                                   strict=strict, wrapped=wrapped)
                trials = doc.get("trials", [])
                require(process.returncode == 0 and len(trials) == 1
                        and trials[0]["status"] == "ok" and not process.stderr,
                        f"FAIL F1: expected {expected!r}, got exit {process.returncode}: "
                        f"{trials} {process.stderr}")
        print(f"PASS F1: {expected}")
        return

    if case == "absent":
        # Members without a value apply nothing.
        facts = {
            "mintick": 0.25, "qty_step": None, "mincontract": None, "country": "",
            "session_kind": None, "regular_hours": "", "extended_hours": None, "tickerid": "",
            "pro_name": "", "session_corrections": [], "session_holidays": [],
            "syminfo_metadata": {}, "_pineforge_runner_syminfo": {"type": "", "strings": {}},
        }
        process, doc = run(facts, "--fixed-input", "ExpectedSymbolCalls", "mintick ")
        trials = doc.get("trials", [])
        require(process.returncode == 0 and len(trials) == 1 and trials[0]["status"] == "ok",
                f"FAIL F2: expected only mintick, got exit {process.returncode}: "
                f"{trials} {process.stderr}")
        print("PASS F2: members without a value apply nothing")
        return

    if case == "malformed":
        size = "must be a positive finite number"
        day = "must name each day as a yyyymmdd number"
        pairs = "session_corrections must hold [yyyymmdd, hours] pairs"
        rows = (
            ({"qty_step": 0}, f"qty_step {size}"),
            ({"qty_step": "0.5"}, f"qty_step {size}"),
            ({"qty_step": True, "mincontract": 1}, f"qty_step {size}"),
            ({"country": 5}, "country must be text"),
            ({"tickerid": ["TEST:DEMO"]}, "tickerid must be text"),
            ({"country": "T\0W"}, "country contains NUL"),
            ({"session_kind": "closed"}, "session_kind must be regular or extended"),
            ({"session_kind": ""}, "session_kind must be regular or extended"),
            ({"session_corrections": {}}, "session_corrections must be an array"),
            ({"session_holidays": None}, "session_holidays must be an array"),
            ({"session_corrections": [[20291224]]}, pairs),
            ({"session_corrections": [[20291224, 845]]}, pairs),
            ({"session_corrections": [["20291224", "0845-1200"]]}, f"session_corrections {day}"),
            ({"session_holidays": [20291225.0]}, f"session_holidays {day}"),
            ({"session_holidays": [991225]}, f"session_holidays {day}"),
            ({"_pineforge_runner_syminfo": {"strings": {"ticker": ["DEMO"]}}},
             "_pineforge_runner_syminfo: ticker must be text"),
        )
        for facts, why in rows:
            process, doc = run(facts)
            failure = doc.get("failure", {})
            require(process.returncode == 1 and doc.get("ok") is False and "trials" not in doc
                    and failure.get("code") == "hpo_study_spec_invalid"
                    and failure.get("args") == {"reason": "study"}
                    and f"syminfo.{why}" in process.stderr,
                    f"FAIL F3: expected a refusal of {facts} ({why}), got exit "
                    f"{process.returncode}, {failure}: {process.stderr}")
        print(f"PASS F3: {len(rows)} malformed members refused before any trial")
        return

    require(case == "refused", f"unknown symbol facts case {case}")
    records = checked_path(symbol.with_name("trials.jsonl"))
    for facts, what in (
        ({"regular_hours": "REFUSE"}, "regular_hours"),
        ({"session_corrections": [[20291224, "REFUSE"]]}, "session_corrections date 20291224"),
        ({"session_holidays": [19000230]}, "session_holidays date 19000230"),
    ):
        process, doc = run(facts, "--trials-file", str(records))
        trials = doc.get("trials", [])
        require(process.returncode == 2 and len(trials) == 1
                and trials[0]["status"] in ("trial_error", "engine_error")
                and trials[0]["error"] == f"the engine refused syminfo.{what}",
                f"FAIL F4: expected a trial without a result ({what}), got exit "
                f"{process.returncode}: {trials} {process.stderr}")
    print("PASS F4: a day or hours the engine refuses fail the trial")


def feed_syminfo_override_case(case: str, native: str, plugin: str, output: str) -> None:
    from test_jailed_profile_e2e import checked_path

    native_path, library, csv, source = symbol_info_fixture(native, plugin, output)
    symbol = "TEST:BOUND"
    facts = {"mintick": 0.25}
    marked = {
        **facts,
        "_pineforge_runner_syminfo": {
            "type": "stock",
            "strings": {
                "ticker": "DEMO", "description": "", "prefix": None,
                "currency": "USD", "type": "stock",
            },
        },
    }
    names = "type, ticker, currency"
    diagnostic = f"pineforge-hpo does not apply syminfo key(s) of feed {symbol}: {names}"
    warning = f"pineforge-hpo-native: warning: {diagnostic}; the results do not apply them."
    child_env = os.environ.copy()
    child_env.pop("PINEFORGE_STRICT_METADATA", None)
    if case == "strict":
        child_env["PINEFORGE_STRICT_METADATA"] = "1"
    if case in ("strict_file", "space_strict"):
        child_env["PINEFORGE_STRICT_METADATA"] = "1"

    def run(metadata, *extra):
        index = {"symbols": {symbol: {"syminfo": metadata, "feeds": {"1": csv.name}}}}
        if case == "strict":
            option, document = "--symbol-feeds-spec", {"symbol_feeds": index}
        else:
            option, document = "--symbol-feeds", index
        source.write_text(json.dumps(document), encoding="utf-8")
        process = invoke(
            native_path, library, csv, option, str(source), "--script-tf", "1", *extra,
            max_trials=2, length_high=15, env=child_env,
        )
        try:
            return process, json.loads(process.stdout)
        except json.JSONDecodeError as error:
            raise RuntimeError(
                f"NOT COMPARED {case}: expected result JSON, "
                f"got {process.stdout!r}: {process.stderr}"
            ) from error

    if case in ("space_warn", "space_strict"):
        spec = checked_path(source.with_name("space-spec.json"))
        spec.write_text(json.dumps({
            "strategies": [{"search_space": {"Length": {"kind": "integer", "low": 2, "high": 15}}}],
            "objective": {"kind": "expression", "expression": "metrics.all.net_profit",
                          "direction": "maximize"},
        }), encoding="utf-8")
        index = {"symbols": {symbol: {"syminfo": marked, "feeds": {"1": csv.name}}}}
        source.write_text(json.dumps(index), encoding="utf-8")
        process = subprocess.run(
            [str(native_path), "space-info", "--spec", str(spec), "--symbol-feeds", str(source)],
            text=True, capture_output=True, check=False, env=child_env,
        )
        output = process.stdout + process.stderr
        if case == "space_warn":
            require(process.returncode == 0 and process.stderr.splitlines() == [warning],
                    f"FAIL RF5b warn: exit {process.returncode}, {output!r}")
        else:
            require(process.returncode == 1 and "syminfo_override_unsupported" in output
                    and diagnostic in output and warning not in output,
                    f"FAIL RF5b strict: exit {process.returncode}, {output!r}")
        print(f"PASS RF5b {case}: exit {process.returncode}")
        return

    if case == "warn":

        def successful_trials(metadata):
            process, doc = run(metadata)
            trials = doc.get("trials", [])
            require(process.returncode == 0 and len(trials) == 2
                    and all(trial["status"] == "ok" for trial in trials),
                    f"NOT COMPARED W3: expected exit 0 and two successful trials, "
                    f"got exit {process.returncode}, {trials}: {process.stderr}")
            return trials, process.stderr.splitlines()

        control, quiet = successful_trials(facts)
        trials, lines = successful_trials(marked)
        require(not quiet, f"FAIL W3: expected quiet control, got {quiet}")
        require(trials == control, f"FAIL W3: expected trials {control}, got {trials}")
        require(lines == [warning],
                f"FAIL W3: expected one feed warning {warning!r}, got {lines!r}")
        print(f"PASS W3: equal trials; {lines[0]}")
        return

    if case == "strict_file":
        records = checked_path(source.with_name("trials.jsonl"))
        records.write_bytes(b"")
        process, doc = run(marked, "--trials-file", str(records))
        failure = doc.get("failure", {})
        code = failure.get("code")
        require(process.returncode == 1 and code == "hpo_study_spec_invalid",
                "FAIL W5: expected exit 1 and hpo_study_spec_invalid, "
                f"got exit {process.returncode} and {code}")
        require(doc.get("schema_version") == 1 and doc.get("ok") is False
                and "trials" not in doc
                and failure.get("origin") == "hpo" and failure.get("exit_code") == 1
                and failure.get("args") == {"reason": "syminfo_override_unsupported"},
                f"FAIL W5: unexpected initialization failure: {doc}")
        require(diagnostic in process.stderr and warning not in process.stderr,
                "FAIL W5: expected a refusal naming the feed and keys, "
                f"got {process.stderr!r}")
        require(records.read_bytes() == b"", "FAIL W5: strict refusal wrote trial records")
        print(f"PASS W5: {code}; {diagnostic}; no trial records")
        return

    require(case == "strict", f"unknown feed syminfo override case {case}")
    records = checked_path(source.with_name("trials.jsonl"))
    records.write_bytes(b"")
    process, doc = run(marked, "--trials-file", str(records))
    failure = doc.get("failure", {})
    code = failure.get("code")
    require(process.returncode == 1 and code == "hpo_study_spec_invalid",
            "FAIL W4: expected exit 1 and hpo_study_spec_invalid, "
            f"got exit {process.returncode} and {code}")
    require(doc.get("schema_version") == 1 and doc.get("ok") is False and "trials" not in doc
            and failure.get("origin") == "hpo" and failure.get("exit_code") == 1
            and failure.get("args") == {"reason": "syminfo_override_unsupported"},
            f"FAIL W4: unexpected initialization failure: {doc}")
    require(diagnostic in process.stderr and warning not in process.stderr,
            f"FAIL W4: expected a refusal naming the feed and keys, got {process.stderr!r}")
    require(records.read_bytes() == b"", "FAIL W4: strict refusal wrote trial records")
    print(f"PASS W4: {code}; {diagnostic}; no trial records")


def main() -> int:
    if sys.argv[1:2] == ["--feed-syminfo-override"]:
        feed_syminfo_override_case(*sys.argv[2:])
        return 0
    if sys.argv[1:2] == ["--symbol-facts"]:
        symbol_facts_case(*sys.argv[2:])
        return 0
    if sys.argv[1:2] == ["--tick-table"]:
        tick_table_case(*sys.argv[2:])
        return 0
    if sys.argv[1:2] == ["--session-calendar"]:
        session_calendar_case(*sys.argv[2:])
        return 0
    outputs_only = sys.argv[1:2] == ["--output-files"]
    arguments = sys.argv[2:] if outputs_only else sys.argv[1:]
    native = Path(arguments[0]).resolve()
    plugin = Path(arguments[1]).resolve()
    with tempfile.TemporaryDirectory() as directory:
        csv = Path(directory) / "bars.csv"
        csv.write_text(
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,100,102,99,101,10\n"
            "1700000060000,101,103,100,102,11\n",
            encoding="utf-8",
        )

        test_output_inputs(native, plugin, csv)
        if outputs_only:
            return 0
        test_binary_chart(native, plugin, csv)
        test_recorded_space_bound(native, plugin, csv)
        test_recorded_space_bound_wrapper(native, plugin, csv)
        test_study_limits_wrapper(native, plugin, csv)

        unknown = invoke(
            native,
            plugin,
            csv,
            "--objective",
            "metrics.all.not_a_metric",
        )
        require(unknown.returncode == 1, "unknown metric did not fail initialization")
        require(
            json.loads(unknown.stdout)["failure"]["code"] == "hpo_study_spec_invalid",
            "unknown metric lacks a stable initialization code",
        )
        require(
            "unknown report metric" in unknown.stderr,
            "unknown metric diagnostic was not preserved",
        )

        renamed = invoke(
            native,
            plugin,
            csv,
            "--objective",
            "metrics.equity.sharpe_monthly",
            "--constraint",
            "metrics.equity.sharpe_tv == metrics.equity.sharpe_monthly",
            "--constraint",
            "metrics.equity.sortino_tv == metrics.equity.sortino_monthly",
            "--constraint",
            "metrics.equity.sortino_monthly != metrics.equity.sharpe_monthly",
        )
        require(
            renamed.returncode == 0,
            f"engine 1.0 metric names were rejected: {renamed.stderr}",
        )
        renamed_trial = json.loads(renamed.stdout)["trials"][0]
        require(
            all(
                renamed_trial[key] is None
                for key in ("failure_code", "failure_args", "failure_origin")
            ),
            "successful trial carries failure metadata",
        )
        require(
            renamed_trial["status"] == "ok" and renamed_trial["feasible"],
            "pre-1.0 metric aliases disagreed with the engine 1.0 names",
        )
        # The fake plugin reports score / 10 and score / 20 with score 1114.
        renamed_metrics = renamed_trial["metrics"]
        require(
            abs(renamed_metrics["metrics.equity.sharpe_monthly"] - 111.4) < 1e-9
            and abs(renamed_metrics["metrics.equity.sortino_monthly"] - 55.7) < 1e-9,
            "engine 1.0 metric names resolved to the wrong report fields",
        )

        legacy = invoke(
            native,
            plugin,
            csv,
            "--objective",
            "metrics.equity.sharpe_tv",
        )
        require(
            legacy.returncode == 0,
            f"pre-1.0 metric alias was rejected: {legacy.stderr}",
        )
        legacy_trial = json.loads(legacy.stdout)["trials"][0]
        require(
            legacy_trial["objective"] == renamed_trial["objective"],
            "pre-1.0 metric alias changed the objective value",
        )
        require(
            list(legacy_trial["metrics"]) == ["metrics.equity.sharpe_tv"],
            "result did not keep the metric name the objective used",
        )

        constraint = invoke(
            native,
            plugin,
            csv,
            "--constraint",
            "1 / 0",
            "--division-by-zero",
            "ieee",
            "--non-finite",
            "allow",
        )
        require(
            constraint.returncode == 2, "non-finite constraint selected a best trial"
        )
        constraint_json = json.loads(constraint.stdout)
        require(
            not constraint_json["ok"], "result without a feasible trial reported ok"
        )
        constraint_trial = constraint_json["trials"][0]
        require(not constraint_trial["feasible"], "non-finite constraint was feasible")
        require(
            constraint_trial["status"] == "constraint_error",
            "non-finite constraint had the wrong status",
        )

        compared_constraint = invoke(
            native,
            plugin,
            csv,
            "--constraint",
            "1 / 0 > 0",
            "--division-by-zero",
            "ieee",
            "--non-finite",
            "allow",
        )
        require(
            compared_constraint.returncode == 2,
            "comparison hid a non-finite constraint operand",
        )
        compared_trial = json.loads(compared_constraint.stdout)["trials"][0]
        require(
            compared_trial["status"] == "constraint_error"
            and not compared_trial["feasible"],
            "non-finite constraint operand became feasible",
        )

        objective = invoke(
            native,
            plugin,
            csv,
            "--objective",
            "1 / 0",
            "--division-by-zero",
            "ieee",
            "--non-finite",
            "allow",
        )
        require(objective.returncode == 2, "non-finite objective selected a best trial")
        objective_trial = json.loads(objective.stdout)["trials"][0]
        require(not objective_trial["feasible"], "non-finite objective was feasible")
        require(
            objective_trial["status"] == "objective_error",
            "non-finite objective had the wrong status",
        )

        typed = invoke(
            native,
            plugin,
            csv,
            "--categorical-int-choice",
            "Category",
            "7",
        )
        require(typed.returncode == 0, "typed categorical trial failed")
        typed_trial = json.loads(typed.stdout)["trials"][0]
        require(
            typed_trial["parameters"]["Category"] == 7,
            "integer categorical choice lost its type",
        )
        require(
            typed_trial["backtest"]
            == {
                "input_bars_processed": 2,
                "script_bars_processed": 1,
                "input_tf_seconds": 60,
                "script_tf_seconds": 300,
                "script_tf_ratio": 5,
                "needs_aggregation": True,
                "magnifier_sample_ticks_total": 72,
            },
            "native result omitted the engine timeframe aggregation evidence",
        )

        adaptive = invoke(
            native,
            plugin,
            csv,
            sampler="dlib_global",
            max_trials=8,
            workers=2,
            length_low=1,
            length_high=20,
        )
        require(adaptive.returncode == 0, "native dlib_global study failed")
        adaptive_json = json.loads(adaptive.stdout)
        require(adaptive_json["sampler"] == "dlib_global", "wrong sampler in output")
        require(adaptive_json["trials_completed"] == 8, "adaptive trial budget drifted")
        adaptive_trials = adaptive_json["trials"]
        require(
            adaptive_json["best_value"]
            == max(trial["objective"] for trial in adaptive_trials),
            "adaptive runner selected the wrong best trial",
        )
        repeat = invoke(
            native,
            plugin,
            csv,
            sampler="dlib_global",
            max_trials=8,
            workers=2,
            length_low=1,
            length_high=20,
        )
        require(repeat.returncode == 0, "repeated native dlib_global study failed")
        repeat_trials = json.loads(repeat.stdout)["trials"]
        require(
            [trial["parameters"] for trial in adaptive_trials]
            == [trial["parameters"] for trial in repeat_trials],
            "fixed seed and batch size did not reproduce dlib proposals",
        )

        tpe_args = (
            "--tpe-history-switch",
            "128",
            "--tpe-startup-trials",
            "3",
            "--tpe-ei-candidates",
            "16",
            "--tpe-gamma-fraction",
            "0.25",
            "--tpe-gamma-cap",
            "4",
            "--tpe-prior-weight",
            "1.5",
            "--tpe-constant-liar",
            "true",
        )
        tpe = invoke(
            native,
            plugin,
            csv,
            *tpe_args,
            sampler="tpe",
            max_trials=12,
            workers=3,
            length_low=1,
            length_high=20,
        )
        require(tpe.returncode == 0, f"native TPE study failed: {tpe.stderr}")
        tpe_json = json.loads(tpe.stdout)
        require(tpe_json["schema_version"] == 1, "wrong native result schema")
        require(
            tpe_json["pineforge_hpo_version"]
            == (Path(__file__).resolve().parents[1] / "VERSION").read_text().strip(),
            "native result HPO version differs from VERSION",
        )
        require(
            tpe_json["sampler_implementation"] == "pineforge_product_tpe_v3_bounded",
            "native result omitted the TPE implementation version",
        )
        require(tpe_json["sampler"] == "tpe", "wrong TPE sampler in output")
        require(tpe_json["trials_completed"] == 12, "TPE trial budget drifted")
        require(
            tpe_json["candidate_policy"] == "sampler_default"
            and tpe_json["candidate_policy_implementation"] == "sampler_default",
            "default TPE candidate policy provenance drifted",
        )
        require(
            tpe_json["search_space_finite"]
            and tpe_json["search_space_cardinality"] == 20,
            "default TPE omitted finite search-space provenance",
        )
        require(
            tpe_json["trials_requested"] == 12
            and tpe_json["duplicate_proposals_skipped"] == 0,
            "default TPE trial or duplicate provenance drifted",
        )
        require(
            tpe_json["sampler_config"]
            == {
                "startup_trials": 3,
                "ei_candidates": 16,
                "scale_ei_candidates": 8,
                "history_switch": 128,
                "bad_reservoir_size": 448,
                "max_threads": 0,
                "gamma_fraction": 0.25,
                "gamma_cap": 4,
                "prior_weight": 1.5,
                "constant_liar": True,
            },
            "TPE configuration was not preserved in result provenance",
        )
        tpe_trials = tpe_json["trials"]
        require(
            tpe_json["tpe_history_switch"] == 128
            and all(trial["tpe_history_switch"] == 128 for trial in tpe_trials),
            "TPE history switch is missing from the result or trial archive",
        )
        unique_tpe_parameters = {
            tuple(sorted(trial["parameters"].items())) for trial in tpe_trials
        }
        require(
            tpe_json["unique_candidates_attempted"] == len(unique_tpe_parameters),
            "default TPE unique-candidate count disagreed with its trial table",
        )
        require(
            tpe_json["remaining_candidates"] == 20 - len(unique_tpe_parameters),
            "default TPE remaining-candidate count drifted",
        )
        require(
            not tpe_json["search_space_exhausted"]
            and tpe_json["stop_reason"] == "trial_budget_reached"
            and not tpe_json["full_parameter_coverage"]
            and not tpe_json["exhaustive_equivalent"],
            "default TPE overstated finite-space coverage",
        )
        require(
            tpe_json["best_value"] == max(trial["objective"] for trial in tpe_trials),
            "TPE runner selected the wrong best trial",
        )
        tpe_repeat = invoke(
            native,
            plugin,
            csv,
            *tpe_args,
            sampler="tpe",
            max_trials=12,
            workers=3,
            length_low=1,
            length_high=20,
        )
        require(tpe_repeat.returncode == 0, "repeated native TPE study failed")
        tpe_default = invoke(native, plugin, csv, sampler="tpe", max_trials=12)
        require(tpe_default.returncode == 0, "default full-history TPE study failed")
        tpe_default_json = json.loads(tpe_default.stdout)
        require(
            tpe_default_json["tpe_history_switch"] is None
            and tpe_default_json["sampler_config"]["history_switch"] is None
            and all(
                trial["tpe_history_switch"] is None
                for trial in tpe_default_json["trials"]
            ),
            "unset TPE history switch must be recorded as null",
        )
        tpe_repeat_trials = json.loads(tpe_repeat.stdout)["trials"]
        require(
            [trial["parameters"] for trial in tpe_trials]
            == [trial["parameters"] for trial in tpe_repeat_trials],
            "fixed seed and batch size did not reproduce TPE proposals",
        )

        exhaustive_dimensions = (
            "--candidate-policy",
            "exhaustive",
            "--bool-dim",
            "Enabled",
            "--bool-dim",
            "Confirmed",
        )
        exhaustive_tpe = invoke(
            native,
            plugin,
            csv,
            *exhaustive_dimensions,
            sampler="tpe",
            max_trials=4,
            workers=4,
        )
        require(
            exhaustive_tpe.returncode == 0,
            f"exhaustive 2x2 TPE study failed: {exhaustive_tpe.stderr}",
        )
        exhaustive_tpe_json = json.loads(exhaustive_tpe.stdout)
        exhaustive_tpe_parameters = {
            tuple(sorted(trial["parameters"].items()))
            for trial in exhaustive_tpe_json["trials"]
        }
        require(
            len(exhaustive_tpe_json["trials"]) == 4
            and len(exhaustive_tpe_parameters) == 4,
            "exhaustive 2x2 TPE did not attempt four unique parameter vectors",
        )
        require(
            exhaustive_tpe_json["sampler_implementation"]
            == "pineforge_product_tpe_v3_bounded_finite"
            and exhaustive_tpe_json["candidate_policy"] == "exhaustive"
            and exhaustive_tpe_json["candidate_policy_implementation"]
            == "pineforge_finite_space_v1",
            "exhaustive TPE implementation provenance drifted",
        )
        require(
            exhaustive_tpe_json["search_space_finite"]
            and exhaustive_tpe_json["search_space_cardinality"] == 4
            and exhaustive_tpe_json["trials_requested"] == 4
            and exhaustive_tpe_json["trials_completed"] == 4
            and exhaustive_tpe_json["unique_candidates_attempted"] == 4
            and exhaustive_tpe_json["remaining_candidates"] == 0,
            "exhaustive TPE finite-space counters drifted",
        )
        require(
            exhaustive_tpe_json["search_space_exhausted"]
            and exhaustive_tpe_json["stop_reason"] == "search_space_exhausted"
            and exhaustive_tpe_json["full_parameter_coverage"]
            and exhaustive_tpe_json["exhaustive_equivalent"],
            "exhaustive TPE did not certify complete successful coverage",
        )

        exhaustive_grid = invoke(
            native,
            plugin,
            csv,
            *exhaustive_dimensions,
            sampler="grid",
            max_trials=4,
            workers=4,
        )
        require(
            exhaustive_grid.returncode == 0,
            f"exhaustive 2x2 grid study failed: {exhaustive_grid.stderr}",
        )
        exhaustive_grid_json = json.loads(exhaustive_grid.stdout)
        exhaustive_grid_parameters = {
            tuple(sorted(trial["parameters"].items()))
            for trial in exhaustive_grid_json["trials"]
        }
        require(
            exhaustive_grid_json["sampler_implementation"] == "pineforge_grid_v2_finite"
            and exhaustive_grid_json["candidate_policy"] == "exhaustive"
            and exhaustive_grid_json["exhaustive_equivalent"],
            "exhaustive grid provenance drifted",
        )
        require(
            exhaustive_tpe_parameters == exhaustive_grid_parameters,
            "exhaustive TPE and grid covered different parameter sets",
        )

        missing_plugin = Path(directory) / "does-not-exist.dylib"
        missing_csv = Path(directory) / "does-not-exist.csv"
        continuous_exhaustive = invoke(
            native,
            missing_plugin,
            missing_csv,
            "--candidate-policy",
            "exhaustive",
            "--real-dim",
            "Continuous",
            "0",
            "1",
            "continuous",
            sampler="tpe",
            max_trials=2,
        )
        require(
            continuous_exhaustive.returncode == 1,
            "continuous exhaustive space reached nonexistent plugin/data paths",
        )
        require(
            "finite candidate policy requires a step on every varying real dimension"
            in continuous_exhaustive.stderr,
            "continuous exhaustive space did not fail at policy validation",
        )

        mismatched_exhaustive = invoke(
            native,
            missing_plugin,
            missing_csv,
            "--candidate-policy",
            "exhaustive",
            "--bool-dim",
            "Enabled",
            "--bool-dim",
            "Confirmed",
            sampler="tpe",
            max_trials=3,
        )
        require(
            mismatched_exhaustive.returncode == 1,
            "exhaustive cardinality mismatch reached nonexistent plugin/data paths",
        )
        require(
            "exhaustive candidate budget must equal search-space cardinality"
            in mismatched_exhaustive.stderr,
            "exhaustive cardinality mismatch did not fail before artifact loading",
        )

        invalid_tpe = invoke(
            native,
            plugin,
            csv,
            "--tpe-startup-trials",
            "0",
            sampler="tpe",
            max_trials=4,
        )
        require(invalid_tpe.returncode == 1, "invalid TPE config was accepted")
        require(
            "--tpe-startup-trials must be greater than zero" in invalid_tpe.stderr,
            "invalid TPE config diagnostic was not preserved",
        )

        oversized_tpe = invoke(
            native,
            plugin,
            csv,
            "--tpe-ei-candidates",
            "1000001",
            sampler="tpe",
            max_trials=4,
        )
        require(oversized_tpe.returncode == 1, "oversized TPE EI pool was accepted")
        require(
            "--tpe-ei-candidates must be between 1 and 1000000" in oversized_tpe.stderr,
            "oversized TPE EI diagnostic was not preserved",
        )

        log_tpe = invoke(
            native,
            plugin,
            csv,
            *tpe_args,
            "--log-int-dim",
            "Scale",
            "1",
            "1000000",
            "--log-real-dim",
            "Learning Rate",
            "0.000001",
            "1000",
            "--seed",
            "123",
            sampler="tpe",
            max_trials=64,
        )
        require(
            log_tpe.returncode == 0, f"native log TPE study failed: {log_tpe.stderr}"
        )
        log_trials = json.loads(log_tpe.stdout)["trials"]
        require(len(log_trials) == 64, "native log study trial budget drifted")
        require(
            all(
                1 <= trial["parameters"]["Scale"] <= 1_000_000
                and 1e-6 <= trial["parameters"]["Learning Rate"] <= 1e3
                for trial in log_trials
            ),
            "native log flags produced an out-of-bounds value",
        )

        invalid_log = invoke(
            native,
            plugin,
            csv,
            "--log-real-dim",
            "Learning Rate",
            "0",
            "1",
            sampler="random",
            max_trials=2,
        )
        require(invalid_log.returncode == 1, "non-positive log bound was accepted")
        require(
            "log real dimension bounds must be positive" in invalid_log.stderr,
            "invalid log-bound diagnostic was not preserved",
        )

    print("native CLI tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
