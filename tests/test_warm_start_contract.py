"""Native continuation contract and 200 + 200 versus 400 trial equivalence."""

from __future__ import annotations

import copy
import hashlib
import json
import os
from pathlib import Path
import resource
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def limit_files():
    """In a child: a file may have 20 MiB, and a longer write fails as on a full disk."""
    _, most = resource.getrlimit(resource.RLIMIT_FSIZE)
    resource.setrlimit(resource.RLIMIT_FSIZE, (20 << 20, most))


def file_state(path):
    """Catch replacement or rewriting even if the bytes end up the same."""
    try:
        info = path.lstat()
    except FileNotFoundError:
        return None
    return info.st_ino, info.st_mtime_ns, info.st_ctime_ns, path.read_bytes()


def run(
    native,
    plugin,
    csv,
    directory,
    sampler,
    batch,
    trials=200,
    warm=None,
    policy="sampler_default",
    extra=(),
    expected=0,
    label="run",
    dimensions=("--int-dim", "Length", "0", "399", "1"),
    small_files=False,
    trials_path=None,
    trials_out=None,
):
    progress_path = directory / f"{label}.fd3.jsonl"
    if expected:
        trials_before = None if trials_path is None else file_state(trials_path)
    if trials_path is None:
        trials_path = directory / f"{label}.trials.jsonl"
    command = [
        str(native),
        "run",
        "--strategy",
        str(plugin),
        "--ohlcv",
        str(csv),
        "--objective",
        "metrics.all.net_profit",
        "--sampler",
        sampler,
        "--candidate-policy",
        policy,
        "--seed",
        "73",
        "--max-trials",
        str(trials),
        "--workers",
        "8",
        "--batch-size",
        str(batch),
        *dimensions,
        "--input-tf",
        "1",
        "--script-tf",
        "5",
        "--bar-magnifier",
        "true",
        "--magnifier-samples",
        "6",
        "--magnifier-distribution",
        "triangle",
        "--trials-file",
        str(trials_path),
    ]
    if sampler == "tpe":
        command += ["--tpe-history-switch", "32"]
    if warm is not None:
        command += ["--warm-start", str(warm)]
    if trials_out is not None:
        command += ["--trials-out", trials_out]
    command += list(extra)
    with progress_path.open("w") as progress:
        command += ["--progress-fd", str(progress.fileno())]
        completed = subprocess.run(
            command,
            text=True,
            capture_output=True,
            pass_fds=(progress.fileno(),),
            # Python ignores the signal that comes with such a write; the child has to as well.
            preexec_fn=limit_files if small_files else None,
            restore_signals=not small_files,
        )
    require(
        completed.returncode == expected,
        f"{label}: exit {completed.returncode}, expected {expected}: {completed.stderr}",
    )
    if expected:
        require(
            json.loads(completed.stdout)["failure"]["exit_code"] == expected
            and not progress_path.read_text(),
            "init refusal emitted a result or billable trial",
        )
        require(
            file_state(trials_path) == trials_before,
            f"{label}: init refusal created or changed {trials_path}",
        )
        return completed
    result = json.loads(completed.stdout)
    lines = [json.loads(line) for line in progress_path.read_text().splitlines()]
    if trials_out in ("best-k", "none"):
        winners = sorted(
            (row for row in lines if row["status"] == "ok" and row["feasible"]),
            key=lambda row: (-row["objective"], row["trial_id"]),
        )[:10]
        winners.sort(key=lambda row: row["trial_id"])
        require(
            result["trials_out"] == trials_out
            and result["summary"]["best_k"] == winners
            and result["trials"] == (winners if trials_out == "best-k" else [])
            and "warm_start_trials" not in result,
            f"{label}: wrong retained trials",
        )
    else:
        require(lines == result["trials"], "fd-3 differs from ordered new-trial array")
    require(
        progress_path.read_bytes() == trials_path.read_bytes(),
        "trials-file differs from fd-3",
    )
    require(len(lines) == trials, f"billing count {len(lines)} != new budget {trials}")
    result_path = directory / f"{label}.json"
    result_path.write_text(completed.stdout)
    return completed, result, result_path, progress_path


def vectors(result):
    return [trial["parameters"] for trial in result["trials"]]


def main():
    from pineforge_hpo.continuation import space_info
    from pineforge_hpo.study_spec import load_study_spec

    native, plugin = [Path(value).resolve() for value in sys.argv[1:3]]
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        csv = directory / "bars.csv"
        csv.write_text(
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,100,102,99,101,10\n"
            "1700000060000,101,103,100,102,11\n"
        )
        spec_path = directory / "study.json"
        spec = json.loads((ROOT / "examples/single_strategy/study.json").read_text())
        spec["strategies"][0].update(
            source="missing.pine",
            search_space={"Length": {"kind": "integer", "low": 0, "high": 399}},
        )
        spec["objective"].update(expression="metrics.all.net_profit", constraints=[])
        spec["sampler"].update(kind="tpe", trials=200)
        spec_path.write_text(json.dumps(spec))
        study = load_study_spec(spec_path)
        for sampler, policy in (
            ("grid", "sampler_default"),
            ("random", "sampler_default"),
            ("tpe", "sampler_default"),
            ("tpe", "without_replacement"),
        ):
            for batch in (2, 5, 8):
                label = f"{sampler}-{policy}-{batch}"
                _, parent, parent_path, parent_lines = run(
                    native,
                    plugin,
                    csv,
                    directory,
                    sampler,
                    batch,
                    policy=policy,
                    label=label + "-parent",
                )
                child_stdout, child, child_path, _ = run(
                    native,
                    plugin,
                    csv,
                    directory,
                    sampler,
                    batch,
                    warm=parent_path if sampler == "tpe" else parent_lines,
                    policy=policy,
                    label=label + "-child",
                )
                replay_stdout, replay, _, _ = run(
                    native,
                    plugin,
                    csv,
                    directory,
                    sampler,
                    batch,
                    warm=parent_path if sampler == "tpe" else parent_lines,
                    policy=policy,
                    label=label + "-replay",
                )
                require(
                    child_stdout.stdout == replay_stdout.stdout,
                    "continuation not byte-identical",
                )
                _, from_result, _, _ = run(
                    native,
                    plugin,
                    csv,
                    directory,
                    sampler,
                    batch,
                    warm=parent_path,
                    policy=policy,
                    label=label + "-result-parent",
                )
                require(
                    child["trials"] == from_result["trials"],
                    "JSONL/result parent proposals differ",
                )
                _, uninterrupted, _, _ = run(
                    native,
                    plugin,
                    csv,
                    directory,
                    sampler,
                    batch,
                    trials=400,
                    policy=policy,
                    label=label + "-long",
                )
                require(
                    child["trials_completed"] == 200
                    and child["warm_start"]["trials"] == 200,
                    "warm trials counted as new trials",
                )
                require(
                    child["warm_start"]["source_sha256"]
                    == hashlib.sha256(
                        (parent_path if sampler == "tpe" else parent_lines).read_bytes()
                    ).hexdigest(),
                    "source digest differs",
                )
                require(
                    [trial["trial_id"] for trial in child["trials"]]
                    == list(range(200, 400)),
                    "trial IDs did not continue",
                )
                if sampler in {"grid", "tpe"}:
                    require(
                        parent["trials"] + child["trials"] == uninterrupted["trials"],
                        "uninterrupted equivalence failed at a complete batch boundary",
                    )
                if sampler == "random":
                    parent_points = {
                        json.dumps(value, sort_keys=True) for value in vectors(parent)
                    }
                    require(
                        all(
                            json.dumps(value, sort_keys=True) not in parent_points
                            for value in vectors(child)
                        ),
                        "random replayed a parent vector",
                    )
                for warm in (parent_path, parent_lines):
                    info_result = subprocess.run(
                        [
                            str(native),
                            "space-info",
                            "--spec",
                            str(spec_path),
                            "--warm-start",
                            str(warm),
                        ],
                        text=True,
                        capture_output=True,
                    )
                    require(info_result.returncode == 0, info_result.stderr)
                    require(
                        json.loads(info_result.stdout) == space_info(study, warm),
                        "native/Python coverage or space hashes differ",
                    )
                if sampler == "grid" or policy == "without_replacement":
                    info = space_info(study, child_path)
                    require(
                        (info["tried"], info["remaining"]) == (400, 0),
                        "full set coverage differs",
                    )
                    refused = run(
                        native,
                        plugin,
                        csv,
                        directory,
                        sampler,
                        batch,
                        warm=child_path,
                        policy=policy,
                        expected=5,
                        label=label + "-exhausted",
                    )
                    require(
                        "space exhausted" in refused.stderr, "wrong exhaustion message"
                    )
                print(
                    f"PASS {label}: 200 + 200; fd3=200; byte replay; JSONL/result; "
                    f"space-info; equivalence={'full ordered sequence' if sampler != 'random' else 'not defined'}"
                )

        _, baseline, baseline_path, _ = run(
            native, plugin, csv, directory, "grid", 2, label="mismatch-parent"
        )
        for option in (
            ("--direction", "minimize"),
            ("--constraint", "metrics.all.num_trades > 0"),
            ("--objective", "metrics.all.num_trades"),
        ):
            refused = run(
                native,
                plugin,
                csv,
                directory,
                "grid",
                2,
                warm=baseline_path,
                extra=option,
                expected=4,
                label="mismatch-" + option[0][2:],
            )
            require(
                "warm-start incompatible" in refused.stderr, "wrong mismatch message"
            )
        for change in (
            lambda trial: trial.update(status="unknown"),
            lambda trial: trial["space"]["parameters"]["Length"].update(high=400),
            lambda trial: trial["space"]["parameters"]["Length"].update(step=2),
            lambda trial: trial["space"]["parameters"]["Length"].update(log=True),
            lambda trial: trial["space"]["parameters"]["Length"].update(kind="real"),
            lambda trial: trial["space"]["parameters"].update(
                Other={"kind": "boolean"}
            ),
        ):
            corrupt = copy.deepcopy(baseline)
            change(corrupt["trials"][0])
            path = directory / "corrupt.json"
            path.write_text(json.dumps(corrupt))
            run(
                native,
                plugin,
                csv,
                directory,
                "grid",
                2,
                warm=path,
                expected=4,
                label="corrupt-" + str(id(change)),
            )
        near_limit = copy.deepcopy(baseline)
        near_limit["trials"] = near_limit["trials"][:1]
        near_limit["trials_completed"] = 1
        near_limit["trials"][0]["trial_id"] = (1 << 64) - 4
        near_limit_path = directory / "near-id-limit.json"
        near_limit_path.write_text(json.dumps(near_limit))
        for sampler in ("grid", "random", "tpe"):
            _, last_ids, _, _ = run(
                native,
                plugin,
                csv,
                directory,
                sampler,
                5,
                trials=2,
                warm=near_limit_path,
                extra=("--max-trials", "0", "--max-wall-seconds", "5"),
                label=sampler + "-wall-only-id-limit",
            )
            require(
                [trial["trial_id"] for trial in last_ids["trials"]]
                == [(1 << 64) - 3, (1 << 64) - 2],
                "time-capped continuation wrapped trial IDs",
            )
        near_limit["trials"][0]["trial_id"] = (1 << 64) - 2
        near_limit_path.write_text(json.dumps(near_limit))
        run(
            native,
            plugin,
            csv,
            directory,
            "random",
            2,
            warm=near_limit_path,
            extra=("--max-trials", "0", "--max-wall-seconds", "5"),
            expected=4,
            label="wall-only-no-trial-ids",
        )
        older = copy.deepcopy(baseline)
        older.update(space_hash_version=0, space_hash="old")
        for trial in older["trials"]:
            trial.update(space_hash_version=0, space_hash="old")
        old_path = directory / "old.json"
        old_path.write_text(json.dumps(older))
        run(
            native,
            plugin,
            csv,
            directory,
            "grid",
            8,
            warm=old_path,
            label="old-version",
        )
        for sampler in ("grid", "tpe"):
            _, exhaustive, _, _ = run(
                native,
                plugin,
                csv,
                directory,
                sampler,
                5,
                warm=baseline_path,
                policy="exhaustive",
                label=sampler + "-warm-exhaustive",
            )
            require(
                {
                    trial["parameters"]["Length"]
                    for trial in baseline["trials"] + exhaustive["trials"]
                }
                == set(range(400)),
                "warm exhaustive set differs",
            )
            for budget in (199, 201):
                run(
                    native,
                    plugin,
                    csv,
                    directory,
                    sampler,
                    5,
                    trials=budget,
                    warm=baseline_path,
                    policy="exhaustive",
                    expected=4,
                    label=f"{sampler}-bad-exhaustive-{budget}",
                )
        run(
            native,
            plugin,
            csv,
            directory,
            "tpe",
            5,
            trials=201,
            warm=baseline_path,
            policy="without_replacement",
            expected=4,
            label="over-remaining-budget",
        )
        _, middle, middle_path, _ = run(
            native,
            plugin,
            csv,
            directory,
            "grid",
            5,
            trials=100,
            warm=baseline_path,
            label="chain-middle",
        )
        _, final, _, _ = run(
            native,
            plugin,
            csv,
            directory,
            "grid",
            8,
            trials=100,
            warm=middle_path,
            label="chain-final",
        )
        require(final["warm_start"]["trials"] == 300, "chained ancestry was lost")
        require(
            [
                trial["parameters"]["Length"]
                for trial in baseline["trials"] + middle["trials"] + final["trials"]
            ]
            == list(range(400)),
            "chain order differs",
        )
        sparse = [
            copy.deepcopy(baseline["trials"][99]),
            copy.deepcopy(baseline["trials"][7]),
        ]
        sparse[0]["trial_id"], sparse[1]["trial_id"] = 711, 700
        sparse_path = directory / "sparse.json"
        sparse_path.write_text(json.dumps(sparse))
        _, holes, _, _ = run(
            native,
            plugin,
            csv,
            directory,
            "grid",
            2,
            trials=3,
            warm=sparse_path,
            label="sparse-grid",
        )
        require(
            [trial["trial_id"] for trial in holes["trials"]] == [712, 713, 714],
            "sparse max ID was ignored",
        )
        require(
            [trial["parameters"]["Length"] for trial in holes["trials"]] == [0, 1, 2],
            "grid did not fill sparse holes in ordinal order",
        )
        lagged_bytes, lagged, _, _ = run(
            native,
            plugin,
            csv,
            directory,
            "tpe",
            5,
            warm=baseline_path,
            extra=("--batch-lag", "1"),
            label="warm-lag-one",
        )
        lag_replay_bytes, _, _, _ = run(
            native,
            plugin,
            csv,
            directory,
            "tpe",
            5,
            warm=baseline_path,
            extra=("--batch-lag", "1"),
            label="warm-lag-one-replay",
        )
        require(
            lagged_bytes.stdout == lag_replay_bytes.stdout
            and lagged["warm_start_model"] == "rebuilt_history",
            "lag-one rebuild is not deterministic",
        )
        mixed_dimensions = (
            "--int-dim",
            "Length",
            "0",
            "399",
            "1",
            "--bool-dim",
            "enabled",
            "--categorical-int-choice",
            "choice",
            "3",
            "--categorical-real-choice",
            "choice",
            "4.0",
            "--categorical-bool-choice",
            "choice",
            "true",
            "--categorical-choice",
            "choice",
            "臺北\n",
            "--real-dim",
            "step",
            "0",
            "0.9",
            "0.3",
            "--log-real-dim",
            "scale",
            "0.1",
            "10",
        )
        mixed_spec = copy.deepcopy(spec)
        mixed_spec["strategies"][0]["search_space"].update(
            enabled={"kind": "boolean"},
            choice={"kind": "categorical", "choices": [3, 4.0, True, "臺北\n"]},
            step={"kind": "real", "low": 0.0, "high": 0.9, "step": 0.3},
            scale={"kind": "real", "low": 0.1, "high": 10.0, "log": True},
        )
        mixed_spec_path = directory / "mixed-study.json"
        mixed_spec_path.write_text(json.dumps(mixed_spec))
        mixed_study = load_study_spec(mixed_spec_path)
        for batch in (2, 5, 8):
            label = f"mixed-b{batch}"
            _, mixed_parent, mixed_path, mixed_lines = run(
                native,
                plugin,
                csv,
                directory,
                "tpe",
                batch,
                trials=40,
                dimensions=mixed_dimensions,
                label=label + "-parent",
            )
            mixed_output, mixed_child, _, _ = run(
                native,
                plugin,
                csv,
                directory,
                "tpe",
                batch,
                trials=40,
                dimensions=mixed_dimensions,
                warm=mixed_path,
                label=label + "-child",
            )
            mixed_replay, _, _, _ = run(
                native,
                plugin,
                csv,
                directory,
                "tpe",
                batch,
                trials=40,
                dimensions=mixed_dimensions,
                warm=mixed_path,
                label=label + "-replay",
            )
            _, mixed_long, _, _ = run(
                native,
                plugin,
                csv,
                directory,
                "tpe",
                batch,
                trials=80,
                dimensions=mixed_dimensions,
                label=label + "-long",
            )
            require(
                mixed_output.stdout == mixed_replay.stdout
                and mixed_parent["trials"] + mixed_child["trials"]
                == mixed_long["trials"],
                "mixed typed/continuous JSON history did not replay exactly",
            )
            mixed_info = subprocess.run(
                [
                    str(native),
                    "space-info",
                    "--spec",
                    str(mixed_spec_path),
                    "--warm-start",
                    str(mixed_path),
                ],
                text=True,
                capture_output=True,
            )
            require(
                mixed_info.returncode == 0
                and json.loads(mixed_info.stdout) == space_info(mixed_study, mixed_path)
                and json.loads(mixed_info.stdout)["cardinality"] is None,
                "mixed typed/continuous native/Python space-info differs",
            )

        def go_on(parent, label, **options):
            return run(
                native,
                plugin,
                csv,
                directory,
                "tpe",
                8,
                trials=40,
                dimensions=mixed_dimensions,
                warm=parent,
                label=label,
                **options,
            )

        def require_same(child, wanted, message):
            require(
                child["trials"] == wanted["trials"]
                and child["warm_start_trials"] == wanted["warm_start_trials"],
                message,
            )

        # A JSON parent above 32 MiB waits in a work file. Spaces make it as long as it has to be,
        # and it gives the same as without them. Before, one above 256 MiB was refused; a shorter
        # one took no room on the disk, so it still goes on where there is none.
        long_path = directory / "long-parent.json"
        for mebibytes, small_files in ((40, True), (257, False)):
            long_path.write_text(
                mixed_path.read_text().replace(
                    '"trials": [', '"trials": [' + " " * (mebibytes << 20), 1
                )
            )
            _, long_child, _, _ = go_on(
                long_path, f"long-{mebibytes}-child", small_files=small_files
            )
            require_same(
                long_child, mixed_child, f"a parent of {mebibytes} MiB goes on otherwise"
            )
        require(
            space_info(mixed_study, long_path, native=native)
            == space_info(mixed_study, mixed_path),
            "Python reads a parent above 256 MiB differently",
        )
        refused = go_on(long_path, "long-no-room", small_files=True, expected=1)
        require(
            json.loads(refused.stdout)["failure"]["code"] == "hpo_output_io_failed"
            and "cannot write the work file of the parent result in "
            f"{os.environ.get('TMPDIR') or '/tmp'}: File too large" in refused.stderr,
            f"a full disk is told as a fault of the parent: {refused.stderr}",
        )
        long_path.unlink()

        # Rows alone have no TPE checkpoint. Compare each form with its own continuation.
        stats_path = directory / "rows-child.stats.json"
        _, rows_child, _, _ = go_on(
            mixed_lines, "rows-child", extra=("--scheduler-stats", str(stats_path))
        )
        for child in (mixed_child, rows_child):
            require(
                child["warm_start_trials"] == mixed_parent["trials"]
                and [row["trial_id"] for row in child["trials"]] == list(range(40, 80)),
                "continuation lost parent rows or restarted trial IDs",
            )
        binary_path = directory / "mixed-parent.warm"
        encoded = subprocess.run(
            [str(native), "warm-encode", "--spec", str(mixed_spec_path)]
            + ["--input", str(mixed_path), "--output", str(binary_path)],
            text=True,
            capture_output=True,
        )
        require(encoded.returncode == 0, encoded.stderr)
        _, binary_child, _, _ = go_on(binary_path, "binary-child")
        require(
            binary_child["trials"] == mixed_child["trials"]
            and len(binary_child["warm_start_trials"]) == 40,
            "the binary parent goes on otherwise",
        )

        def output_name(path, way):
            if way == "name":
                return path
            alias = path.with_name(f"{path.name}-{way}")
            if way == "link":
                alias.symlink_to(path)
            else:
                alias.hardlink_to(path)
            return alias

        def write_child(
            source, wanted, label, mode, flags, way="name", *, in_place=False
        ):
            parent = directory / f"{label}-parent"
            shutil.copy(source, parent)
            before = file_state(parent)
            result = parent if in_place else directory / f"{label}-result"
            output = output_name(result, way)
            stats = directory / f"{label}-stats"
            done, child, _, progress = go_on(
                parent,
                label,
                trials_out=mode,
                extra=("--output", str(output), "--scheduler-stats", str(stats), *flags),
            )
            report = result.read_bytes()
            require(
                output.samefile(result)
                and report == done.stdout.encode()
                and json.loads(report) == child
                and json.loads(stats.read_text())["final_json_bytes"] == len(report)
                and child["trials_out"] == (mode or "all")
                and child["warm_start"] == wanted["warm_start"],
                f"{label}: the result or its statistics differ",
            )
            if not in_place:
                require(file_state(parent) == before, f"{label}: changed the parent")
            if mode in ("best-k", "none"):
                rows = [json.loads(line) for line in progress.read_text().splitlines()]
                require(rows == wanted["trials"], f"{label}: new trials differ")
            else:
                require_same(child, wanted, f"{label}: the result differs")

        def refuse(source, label, option, mode, flags, way, *, also=None):
            root = directory / label
            root.mkdir()
            parent = root / "parent"
            shutil.copy(source, parent)
            target = output_name(parent, way)
            outputs = {
                "--output": root / "result.json",
                "--trials-file": root / "trials.jsonl",
                "--scheduler-stats": root / "stats.json",
            }
            # Previous outputs must survive; new ones must stay absent.
            outputs[option] = target
            if way == "name":
                for sibling, prior in (
                    ("--output", mixed_path),
                    ("--trials-file", mixed_lines),
                    ("--scheduler-stats", stats_path),
                ):
                    if sibling != option:
                        shutil.copy(prior, outputs[sibling])
            extra = (
                "--output",
                str(outputs["--output"]),
                "--scheduler-stats",
                str(outputs["--scheduler-stats"]),
                *flags,
            )
            role = "--warm-start history"
            if also == "--syminfo":
                extra += ("--syminfo", str(parent))
                role = "market file"
            if also == "--study-dir":
                extra += ("--study-dir", str(root / "study"))
            before = {path: file_state(path) for path in root.iterdir()}
            done = go_on(
                parent,
                label,
                trials_path=outputs["--trials-file"],
                trials_out=mode,
                extra=extra,
                expected=1,
            )
            require(
                {path: file_state(path) for path in root.iterdir()} == before,
                f"{label}: refusal changed the parent or a sibling",
            )
            failure = {
                "origin": "hpo",
                "code": "hpo_cli_usage",
                "args": {},
                "exit_code": 1,
            }
            message = (
                f"pineforge-hpo-native: {option} {target} is this study's "
                f"{role} ({parent}); give another name"
            )
            require(
                json.loads(done.stdout)
                == {"schema_version": 1, "ok": False, "failure": failure}
                and message in done.stderr.splitlines(),
                f"{label}: wrong refusal: {done.stdout} {done.stderr}",
            )

        for source, wanted in (
            (mixed_path, mixed_child),
            (mixed_lines, rows_child),
            (binary_path, binary_child),
        ):
            for flags in ((), ("--overwrite",)):
                prefix = f"{source.suffix[1:]}-{'overwrite' if flags else 'plain'}"
                before = file_state(source)
                _, separate, _, _ = go_on(source, f"{prefix}-trials-file", extra=flags)
                require_same(separate, wanted, f"{prefix}: trials-file run differs")
                require(file_state(source) == before, f"{prefix}: changed the parent")
                for mode in (None, "all", "best-k", "none"):
                    label = f"{prefix}-{mode or 'default'}"
                    write_child(source, wanted, f"{label}-separate", mode, flags)
                    if source == binary_path and mode is None:
                        write_child(
                            source, wanted, f"{label}-separate-link", mode, flags, "link"
                        )
                    # Only a complete result can replace a JSON or JSONL parent.
                    for way in ("name", "link", "hardlink"):
                        case = f"{label}-{way}"
                        if source != binary_path and mode in (None, "all"):
                            write_child(
                                source, wanted, case, mode, flags, way, in_place=True
                            )
                        else:
                            refuse(source, case, "--output", mode, flags, way)
                for way in ("name", "link", "hardlink"):
                    for option in ("--trials-file", "--scheduler-stats"):
                        case = f"{prefix}{option}-{way}"
                        refuse(source, case, option, None, flags, way)
                # A folder publishes only the new part. A second input stays protected
                # even when the same file would be allowed as a parent alone.
                if source != binary_path:
                    refuse(
                        source,
                        f"{prefix}-folder",
                        "--output",
                        "all",
                        flags,
                        "name",
                        also="--study-dir",
                    )
                if source == mixed_path:
                    refuse(
                        source,
                        f"{prefix}-also-market",
                        "--output",
                        "all",
                        flags,
                        "link",
                        also="--syminfo",
                    )

        # Of two rows with one ID and different faults, the parent's own parent's is named.
        both = copy.deepcopy(mixed_child)
        for name in ("trials", "warm_start_trials"):
            both[name] = both[name][:1]
            both[name][0].update(trial_id=0, status=f"wrong in {name}")
        both["trials_completed"] = both["warm_start"]["trials"] = 1
        both_path = directory / "two-faults.json"
        both_path.write_text(json.dumps(both))
        refused = go_on(both_path, "two-faults", expected=4)
        require(
            "unknown trial status: wrong in warm_start_trials" in refused.stderr,
            f"another one of two faults is named: {refused.stderr}",
        )
        pruner_csv = directory / "pruner.csv"
        pruner_csv.write_text(
            "timestamp,open,high,low,close,volume\n"
            + "\n".join(
                f"{1700000000000 + index * 60000},100,102,99,101,10"
                for index in range(80)
            )
            + "\n"
        )
        pruning = (
            "--fixed-input",
            "BatchPrefixTest",
            "1",
            "--fixed-input",
            "BatchPrefixJitter",
            "0",
            "--pruner",
            "median",
            "--pruner-rungs",
            "0.25,0.5",
        )
        _, pruned_parent, pruned_path, _ = run(
            native,
            plugin,
            pruner_csv,
            directory,
            "tpe",
            5,
            extra=pruning,
            label="pruning-parent",
        )
        _, pruned_child, _, _ = run(
            native,
            plugin,
            pruner_csv,
            directory,
            "tpe",
            5,
            warm=pruned_path,
            extra=pruning,
            label="pruning-child",
        )
        _, pruned_long, _, _ = run(
            native,
            plugin,
            pruner_csv,
            directory,
            "tpe",
            5,
            trials=400,
            extra=pruning,
            label="pruning-long",
        )
        require(
            any(trial["status"] == "pruned" for trial in pruned_long["trials"]),
            "pruning fixture never pruned",
        )
        require(
            pruned_parent["trials"] + pruned_child["trials"] == pruned_long["trials"],
            "warm pruning rung history differs from uninterrupted execution",
        )
        print(
            "PASS exhaustive/remaining-budget, chained ancestry, sparse grid, lag-one rebuild, "
            "mixed typed/continuous JSON replay, pruning equivalence; "
            "compatibility/status exit=4, exhaustion exit=5; no warm billing"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
