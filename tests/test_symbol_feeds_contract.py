"""Pretrial validation, feed fingerprints, warm identity, and no-feed byte identity."""

from __future__ import annotations

import argparse
import copy
import hashlib
import importlib.util
import json
import math
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from scoring_wire import scoring_line

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def legacy_result_bytes(result, scoring):
    trials = json.loads(result)["trials"]
    for trial in trials:
        require(
            trial["status"] == "ok"
            and trial["error"] == ""
            and all(
                trial[name] is None
                for name in ("failure_code", "failure_args", "failure_origin")
            ),
            "valid no-feed trial gained failure metadata",
        )
    additions = (
        b', "failure_code": null, "failure_args": null, "failure_origin": null'
    )
    require(result.count(additions) == len(trials), "trial metadata shape changed")
    # The line that names the builds of the strategy came later, too.
    builds = [line for line in result.splitlines(True) if line.startswith(b'  "strategies": [')]
    require(len(builds) == 1, "result metadata shape changed")
    require(result.count(scoring) == 1, "wrong no-feed scoring identity")
    return result.replace(additions, b"").replace(builds[0], b"").replace(scoring, b"")


def main():
    from pineforge_hpo.study_spec import load_study_spec
    from pineforge_hpo.warm_binary import encode_warm_block

    parser = argparse.ArgumentParser()
    parser.add_argument("native", type=Path)
    parser.add_argument("plugin", type=Path)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--harness", type=Path)
    args = parser.parse_args()
    oracle = None
    if args.harness:
        module = importlib.util.spec_from_file_location("release_harness", args.harness)
        oracle = importlib.util.module_from_spec(module)
        # The harness imports its sibling pf_sink lazily (engine 1.7.0), as a script it
        # would have its own directory on sys.path.
        sys.path.insert(0, str(args.harness.resolve().parent))
        module.loader.exec_module(oracle)
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        chart = directory / "chart.csv"
        chart.write_text(
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,100,102,99,101,10\n"
            "1700000060000,101,103,100,102,11\n"
        )
        feed = directory / "eth.csv"
        valid_csv = "timestamp,open,high,low,close,volume\n" + (
            "1700000000000,10,11,9,10,\n1700000060000,20,21,19,20,NaN\n"
        )
        feed.write_text(valid_csv)
        index = directory / "index.json"
        document = {
            "symbols": {
                "BINANCE:ETHUSDT": {
                    "syminfo": {
                        "tickerid": "BINANCE:ETHUSDT",
                        "type": "crypto",
                        "mintick": 0.01,
                    },
                    "feeds": {"1": "eth.csv"},
                }
            }
        }
        index.write_text(json.dumps(document))
        calls = 0

        def run(*extra, feeds=True, native=None, plugin=None, refused=None):
            nonlocal calls
            calls += 1
            trial_file = directory / f"trials-{calls}.jsonl"
            command = [
                str(native or args.native),
                "run",
                "--strategy",
                str(plugin or args.plugin),
                "--ohlcv",
                str(chart),
                "--objective",
                "metrics.all.net_profit",
                "--int-dim",
                "Length",
                "1",
                "99",
                "1",
                "--sampler",
                "grid",
                "--max-trials",
                "3",
                "--workers",
                "3",
                "--input-tf",
                "1",
                "--script-tf",
                "1" if feeds else "5",
                "--bar-magnifier",
                "true",
                "--magnifier-samples",
                "6",
                "--magnifier-distribution",
                "triangle",
                "--trials-file",
                str(trial_file),
            ]
            if feeds:
                command += ["--symbol-feeds", str(index)]
            process = subprocess.run(
                command + list(extra), capture_output=True
            )
            if refused:
                expected_exit = (
                    4
                    if refused.startswith(
                        ("symbol feeds differ", "invalid symbol feeds header record",
                         "the older trials differ in trade_start")
                    )
                    else 1
                )
                require(
                    process.returncode == expected_exit
                    and json.loads(process.stdout)["failure"]["exit_code"] == expected_exit,
                    f"refusal did not fail before trials: {process.stderr!r}",
                )
                require(refused.encode() in process.stderr, process.stderr.decode())
                require(not trial_file.exists(), "refusal opened terminal-trials file")
            else:
                require(process.returncode == 0, process.stderr.decode())
            return process, trial_file

        plain, _ = run(feeds=False)
        index.write_text('{"symbols":{}}')
        empty, _ = run("--symbol-feeds", str(index), feeds=False)
        require(
            plain.stdout == empty.stdout, "empty index changed no-feed result bytes"
        )
        if args.baseline:
            scoring = scoring_line(args.plugin, chart)
            current_version = (ROOT / "VERSION").read_text().strip().encode()
            old, _ = run(feeds=False, native=args.baseline)
            require(
                old.stdout.replace(
                    b'"pineforge_hpo_version": "0.8.0"',
                    b'"pineforge_hpo_version": "' + current_version + b'"',
                )
                == legacy_result_bytes(plain.stdout, scoring),
                "no-feed result differs from v0.8 beyond version and additive fields",
            )
            random_now, _ = run("--sampler", "random", "--seed", "170905", feeds=False)
            random_old, _ = run(
                "--sampler", "random", "--seed", "170905", feeds=False, native=args.baseline
            )
            require(
                random_old.stdout.replace(
                    b'"pineforge_hpo_version": "0.8.0"',
                    b'"pineforge_hpo_version": "' + current_version + b'"',
                ) == legacy_result_bytes(random_now.stdout, scoring),
                "random result differs from v0.8 beyond version and additive fields",
            )
        index.write_text(json.dumps(document))
        parent_process, parent_trials = run()
        parent = json.loads(parent_process.stdout)
        record = parent["applied_runtime"]["symbol_feeds"]
        if oracle:
            expected = oracle.symbol_feeds_record(oracle.load_symbol_feeds(index))
            require(record == expected, "engine release harness fingerprint differs")
        expected_hash = hashlib.sha256(b"pineforge:symbol-feed:barc-close-le:v1\0")
        for timestamp, close in [(1700000000000, 10), (1700000060000, 20)]:
            expected_hash.update(
                struct.pack(
                    "<5dqq",
                    close,
                    close + 1,
                    close - 1,
                    close,
                    float("nan"),
                    timestamp,
                    timestamp + 60000,
                )
            )
        require(
            record["symbols"]["BINANCE:ETHUSDT"]["feeds"]["1"]
            == {
                "bars": 2,
                "first_ts": 1700000000000,
                "last_ts": 1700000060000,
                "source_values_sha256": expected_hash.hexdigest(),
            },
            "value hash or feed bounds differ",
        )
        large_csv = (
            valid_csv.replace("volume\n", "volume,ignored\n")
            .replace("10,\n", "10,," + "x" * 131072 + "\n")
            .replace("20,NaN\n", "20,NaN," + "α" * 131072 + "\n")
        )
        multiline_csv = (
            valid_csv.replace("volume\n", "volume,ignored\n")
            .replace("10,\n", '10,,"' + "x" * 131070 + '\r\n"\n')
            .replace("20,NaN\n", "20,NaN,\n")
        )
        for numeric_csv in (
            valid_csv.translate(str.maketrans("0123456789", "０１２３４５６７８９")),
            valid_csv.translate(str.maketrans("0123456789", "٠١٢٣٤٥٦٧٨٩")),
            valid_csv.replace(",10,\n", ",\u00a010\u00a0,\u2007\n").replace(
                ",20,NaN", ",\u008520\u3000,\x1cNaN\x1f"
            ),
            valid_csv.replace("volume\n", "volume,time_close\n")
            .replace("10,\n", "10,\x1c,\x1d\n")
            .replace("20,NaN\n", "20,NaN,\u2007\n"),
            large_csv,
            multiline_csv,
            valid_csv.replace("10,\n", '"10\r\n",\n'),
        ):
            feed.write_text(numeric_csv)
            numeric_process, _ = run()
            require(
                json.loads(numeric_process.stdout)["applied_runtime"]["symbol_feeds"]
                == record,
                "numeric spellings or ignored fields changed feed value hash",
            )
            if oracle:
                require(
                    oracle.symbol_feeds_record(oracle.load_symbol_feeds(index))
                    == record,
                    "numeric CSV acceptance differs from release harness",
                )
        feed.write_text(valid_csv)
        parent_path = directory / "parent.json"
        parent_path.write_bytes(parent_process.stdout)
        spec = json.loads((ROOT / "examples/single_strategy/study.json").read_text())
        spec["strategies"][0]["search_space"] = {
            "Length": {"kind": "integer", "low": 1, "high": 99, "step": 1}
        }
        spec["objective"].update(expression="metrics.all.net_profit", constraints=[])
        spec["symbol_feeds"] = str(index)
        spec_path = directory / "work.json"
        spec_path.write_text(json.dumps(spec))
        inline_spec = copy.deepcopy(spec)
        inline_spec["symbol_feeds"] = document
        inline_path = directory / "inline-work.json"
        inline_path.write_text(json.dumps(inline_spec))
        inline_process, _ = run(
            "--symbol-feeds-spec",
            str(inline_path),
            "--script-tf",
            "1",
            feeds=False,
        )
        require(
            json.loads(inline_process.stdout)["applied_runtime"]["symbol_feeds"]
            == record,
            "work.json inline feeds differ from file index",
        )
        study = load_study_spec(spec_path)
        warm_bytes = encode_warm_block(study, parent["trials"])
        require(
            struct.unpack_from("<H", warm_bytes, 10)[0] == 1,
            "warm header did not advertise symbol feeds",
        )
        binary = directory / "parent.bin"
        binary.write_bytes(warm_bytes)
        for warm in (parent_path, parent_trials, binary):
            run("--warm-start", str(warm))
        joined_binary = directory / "joined.bin"
        joined_binary.write_bytes(
            encode_warm_block(study, parent["trials"][:1])
            + encode_warm_block(study, parent["trials"][1:])
        )
        run("--warm-start", str(joined_binary))
        native_binary = directory / "native.bin"
        encoded = subprocess.run(
            [
                str(args.native),
                "warm-encode",
                "--spec",
                str(spec_path),
                "--input",
                str(parent_path),
                "--output",
                str(native_binary),
            ],
            capture_output=True,
        )
        require(encoded.returncode == 0, encoded.stderr.decode())
        run("--warm-start", str(native_binary))
        override_spec = copy.deepcopy(spec)
        override_spec.pop("symbol_feeds")
        override_path = directory / "override-work.json"
        override_path.write_text(json.dumps(override_spec))
        override_binary = directory / "override.bin"
        override_encoded = subprocess.run(
            [
                str(args.native),
                "warm-encode",
                "--spec",
                str(override_path),
                "--symbol-feeds",
                str(index),
                "--input",
                str(parent_path),
                "--output",
                str(override_binary),
            ],
            capture_output=True,
        )
        require(override_encoded.returncode == 0, override_encoded.stderr.decode())
        require(
            override_binary.read_bytes() == native_binary.read_bytes(),
            "warm-encode CLI feed override changed header bytes",
        )
        info = subprocess.run(
            [
                str(args.native),
                "space-info",
                "--spec",
                str(override_path),
                "--symbol-feeds",
                str(index),
                "--warm-start",
                str(parent_path),
            ],
            capture_output=True,
        )
        require(info.returncode == 0, info.stderr.decode())
        require(
            json.loads(info.stdout)["space_hash"] == parent["space_hash"],
            "space-info CLI feed override changed space identity",
        )
        malformed_parent = copy.deepcopy(parent)
        malformed_parent["space"]["symbol_feeds"]["symbols"]["BINANCE:ETHUSDT"].pop(
            "facts"
        )
        malformed_path = directory / "malformed-header.json"
        malformed_path.write_text(json.dumps(malformed_parent))
        run(
            "--warm-start",
            str(malformed_path),
            refused="invalid symbol feeds header record for BINANCE:ETHUSDT",
        )
        tpe_process, _ = run("--sampler", "tpe")
        tpe_parent = json.loads(tpe_process.stdout)
        identity = tpe_parent["numeric_build_identity"]
        require(
            identity and tpe_parent["parent_numeric_build_identity"] is None,
            "fresh TPE identity provenance is missing",
        )
        tpe_path = directory / "tpe-parent.json"
        tpe_path.write_bytes(tpe_process.stdout)
        if args.baseline:
            legacy_process, _ = run("--sampler", "tpe", native=args.baseline)
            legacy_path = directory / "v080-tpe-parent.json"
            legacy_path.write_bytes(legacy_process.stdout)
            rebuilt_process, _ = run("--sampler", "tpe", "--warm-start", str(legacy_path))
            rebuilt = json.loads(rebuilt_process.stdout)
            require(
                rebuilt["warm_start_model"] == "rebuilt_history"
                and "without importing the old sampler state" in rebuilt["warm_start_reason"]
                and rebuilt["parent_numeric_build_identity"] != rebuilt["numeric_build_identity"],
                "v0.8 checkpoint must rebuild, never mix numerical state",
            )
        restored_process, _ = run("--sampler", "tpe", "--warm-start", str(tpe_path))
        restored = json.loads(restored_process.stdout)
        require(
            restored["warm_start_model"] == "restored_sampler_state"
            and restored["numeric_build_identity"] == identity
            and restored["parent_numeric_build_identity"] == identity,
            "restored TPE identity provenance differs",
        )
        require(
            restored["warm_start"]["numeric_build_identity"] == identity
            and restored["warm_start"]["parent_numeric_build_identity"] == identity,
            "warm provenance does not expose both identities",
        )
        tpe_binary = directory / "tpe-parent.bin"
        tpe_encoded = subprocess.run(
            [
                str(args.native),
                "warm-encode",
                "--spec",
                str(spec_path),
                "--input",
                str(tpe_path),
                "--output",
                str(tpe_binary),
            ],
            capture_output=True,
        )
        require(tpe_encoded.returncode == 0, tpe_encoded.stderr.decode())
        binary_process, _ = run("--sampler", "tpe", "--warm-start", str(tpe_binary))
        binary_restored = json.loads(binary_process.stdout)
        require(
            binary_restored["warm_start_model"] == "restored_sampler_state"
            and binary_restored["numeric_build_identity"] == identity
            and binary_restored["parent_numeric_build_identity"] == identity
            and binary_restored["warm_start"]["parent_numeric_build_identity"]
            == identity,
            "binary warm provenance lost the compared checkpoint identity",
        )
        foreign = copy.deepcopy(tpe_parent)
        version, checksum, payload = foreign["tpe_sampler_state"].split("\n", 2)
        payload = re.sub(
            r";(?:portable|libm)_probe_sha256:[0-9a-f]{64}",
            ";portable_probe_sha256:" + "0" * 64,
            payload,
        )
        foreign["tpe_sampler_state"] = (
            version
            + "\n"
            + hashlib.sha256(payload.encode()).hexdigest()
            + "\n"
            + payload
        )
        foreign_path = directory / "foreign-tpe-parent.json"
        foreign_path.write_text(json.dumps(foreign))
        foreign_process, _ = run("--sampler", "tpe", "--warm-start", str(foreign_path))
        rebuilt = json.loads(foreign_process.stdout)
        require(
            rebuilt["warm_start_model"] == "rebuilt_history"
            and rebuilt["numeric_build_identity"] == identity
            and rebuilt["parent_numeric_build_identity"] != identity
            and ";portable_probe_sha256:" + "0" * 64
            in rebuilt["parent_numeric_build_identity"],
            "foreign checkpoint identity was not exposed before rebuilding",
        )
        future = copy.deepcopy(tpe_parent)
        future["tpe_sampler_state"] = future["tpe_sampler_state"].replace(
            "PFHTPE2\n", "PFHTPE3\n", 1
        )
        future_path = directory / "future-tpe-parent.json"
        future_path.write_text(json.dumps(future))
        future_process, _ = run("--sampler", "tpe", "--warm-start", str(future_path))
        future_result = json.loads(future_process.stdout)
        require(
            future_result["warm_start_model"] == "rebuilt_history"
            and future_result["parent_numeric_build_identity"] is None,
            "other checkpoint version did not rebuild with unknown parent identity",
        )
        for change in ("facts", "values", "closes", "removed", "key", "added"):
            changed = copy.deepcopy(document)
            if change == "facts":
                changed["symbols"]["BINANCE:ETHUSDT"]["syminfo"]["mintick"] = 0.02
            elif change == "values":
                feed.write_text(valid_csv.replace(",20,NaN", ",20.5,NaN"))
            elif change == "closes":
                feed.write_text(
                    valid_csv.replace("volume\n", "volume,time_close\n").replace(
                        "10,\n", "10,,1700000030000\n"
                    )
                )
            elif change == "removed":
                changed = {"symbols": {}}
            elif change == "key":
                changed["symbols"]["ETHUSDT"] = changed["symbols"].pop(
                    "BINANCE:ETHUSDT"
                )
            else:
                changed["symbols"]["BINANCE:BTCUSDT"] = {"feeds": {"1": "eth.csv"}}
            index.write_text(json.dumps(changed))
            for warm in (parent_path, parent_trials, binary, joined_binary):
                run(
                    "--warm-start", str(warm), refused="symbol feeds differ from parent"
                )
            feed.write_text(valid_csv)
        # Every member that the engine's report installs for a requested symbol, and the chart's
        # own daily bars beside it.
        daily = directory / "daily.csv"
        daily_csv = (
            "timestamp,open,high,low,close,volume\n1699920000000,90,105,88,95,700\n"
        )
        daily.write_text(daily_csv)
        everything = copy.deepcopy(document)
        everything["symbols"]["BINANCE:ETHUSDT"]["syminfo"] = {
            "session_holidays": [20291225, 20300101],
            "session_corrections": [[20291224, "0845-1200"]],
            "pointvalue": 2.5,
            "mintick": 0.01,
            "pro_name": "BINANCE:ETHUSDT",
            "extended_hours": "0845-1345,1500-0500",
            "regular_hours": "0845-1345",
            "trading_hours": "regular",
            "currency": "USDT",
            "session": "0845-1345",
            "country": "TW",
            "timezone": "Asia/Taipei",
            "type": "crypto",
            "tickerid": "BINANCE:ETHUSDT",
            "unrelated": 1,
            "syminfo_metadata": {"sector": "Energy"},
        }
        facts = {
            "unrelated": 1.0,
            "sector": "Energy",
            "canonical": "BINANCE:ETHUSDT",
            "type": "crypto",
            "timezone": "Asia/Taipei",
            "country": "TW",
            "session": "0845-1345",
            "currency": "USDT",
            "trading_hours": "regular",
            "regular_hours": "0845-1345",
            "extended_hours": "0845-1345,1500-0500",
            "pro_name": "BINANCE:ETHUSDT",
            "mintick": 0.01,
            "pointvalue": 2.5,
            "session_corrections": ["20291224=0845-1200"],
            "session_holidays": ["20291225", "20300101"],
        }
        index.write_text(json.dumps(everything))
        without_own = json.loads(run()[0].stdout)
        everything["own_feeds"] = {"D": "daily.csv"}
        index.write_text(json.dumps(everything))
        whole_process, whole_trials = run()
        whole = json.loads(whole_process.stdout)
        whole_record = whole["applied_runtime"]["symbol_feeds"]
        # A program may read a result and write it again: 1 for 1.0 is the same number.
        again = json.loads(whole_process.stdout)
        for number in (1, 2):
            for part in ("space", "applied_runtime"):
                again[part]["symbol_feeds"]["symbols"]["BINANCE:ETHUSDT"]["facts"][
                    "unrelated"
                ] = number
            again_path = directory / f"again-{number}.json"
            again_path.write_text(json.dumps(again))
            run(
                "--warm-start",
                str(again_path),
                refused=None if number == 1 else "symbol feeds differ from parent",
            )
        own_hash = hashlib.sha256(b"pineforge:symbol-feed:barc-close-le:v1\0")
        own_hash.update(
            struct.pack("<5dqq", 90, 105, 88, 95, 700, 1699920000000, 1700006400000)
        )
        own_record = {
            "1D": {
                "bars": 1,
                "first_ts": 1699920000000,
                "last_ts": 1699920000000,
                "source_values_sha256": own_hash.hexdigest(),
            }
        }
        require(
            whole_record
            == {
                "canonicalization": record["canonicalization"],
                "symbols": {
                    "BINANCE:ETHUSDT": {
                        "facts": facts,
                        "feeds": record["symbols"]["BINANCE:ETHUSDT"]["feeds"],
                    }
                },
                "own_feeds": own_record,
            },
            "the record lacks a fact or the chart's own feed",
        )
        # The fake adds ten times each close of the chart's own feeds.
        require(
            [trial["net_profit"] for trial in whole["trials"]]
            == [trial["net_profit"] + 950 for trial in without_own["trials"]],
            "a trial ran without the chart's own feed",
        )
        if oracle:
            runtime = {}
            oracle._record_feeds(runtime, oracle.load_symbol_feeds(index))
            known = runtime["symbol_feeds"]["symbols"]["BINANCE:ETHUSDT"]["facts"]
            require(
                {field for _, field in oracle._SYMBOL_FACT_KEYS} <= facts.keys(),
                "the report installs a fact of a requested symbol that is unknown here",
            )
            require(
                known == {name: facts[name] for name in known}
                and len(known) >= 12
                and runtime["own_feeds"] == own_record,
                "the report records other facts or another own feed",
            )
        whole_parent = directory / "whole-parent.json"
        whole_parent.write_bytes(whole_process.stdout)
        whole_python = directory / "whole-python.bin"
        whole_python.write_bytes(encode_warm_block(study, whole["trials"]))
        whole_native = directory / "whole-native.bin"
        whole_encoded = subprocess.run(
            [
                str(args.native),
                "warm-encode",
                "--spec",
                str(spec_path),
                "--input",
                str(whole_parent),
                "--output",
                str(whole_native),
            ],
            capture_output=True,
        )
        require(whole_encoded.returncode == 0, whole_encoded.stderr.decode())
        whole_parents = (whole_parent, whole_trials, whole_python, whole_native)
        for warm in whole_parents:
            run("--warm-start", str(warm))
        for change in (
            "point value", "early close", "holiday", "own values", "own removed", "own added",
        ):
            changed = copy.deepcopy(everything)
            syminfo = changed["symbols"]["BINANCE:ETHUSDT"]["syminfo"]
            if change == "point value":
                syminfo["pointvalue"] = 5
            elif change == "early close":
                syminfo["session_corrections"] = [[20291224, "0845-1230"]]
            elif change == "holiday":
                syminfo["session_holidays"] = [20291225]
            elif change == "own values":
                daily.write_text(daily_csv.replace(",95,", ",96,"))
            elif change == "own removed":
                del changed["own_feeds"]
            else:
                changed["own_feeds"]["240"] = "daily.csv"
            index.write_text(json.dumps(changed))
            for warm in whole_parents:
                run(
                    "--warm-start", str(warm), refused="symbol feeds differ from parent"
                )
            daily.write_text(daily_csv)
        # The chart's own feed alone: no other symbol is named, so the script's bars may be built
        # from finer chart bars.
        index.write_text('{"symbols": {}, "own_feeds": {"1D": "daily.csv"}}')
        alone_process, alone_trials = run("--symbol-feeds", str(index), feeds=False)
        alone = json.loads(alone_process.stdout)
        require(
            alone["applied_runtime"]["symbol_feeds"]
            == {
                "canonicalization": record["canonicalization"],
                "symbols": {},
                "own_feeds": own_record,
            }
            and [trial["net_profit"] for trial in alone["trials"]]
            == [trial["net_profit"] + 950 for trial in json.loads(plain.stdout)["trials"]],
            "the chart's own feed alone was not installed or not recorded",
        )
        alone_parent = directory / "alone-parent.json"
        alone_parent.write_bytes(alone_process.stdout)
        alone_binary = directory / "alone.bin"
        alone_binary.write_bytes(encode_warm_block(study, alone["trials"]))
        alone_parents = (alone_parent, alone_trials, alone_binary)
        for warm in alone_parents:
            run("--symbol-feeds", str(index), "--warm-start", str(warm), feeds=False)
        index.write_text('{"symbols": {}}')
        for warm in alone_parents:
            run(
                "--symbol-feeds", str(index), "--warm-start", str(warm), feeds=False,
                refused="symbol feeds differ from parent",
            )
        # Finer bars of the chart's symbol are part of the same record; a trade start is named.
        index.write_text(json.dumps(document))
        finer = directory / "finer.csv"
        finer_csv = (
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,3,4,2,3,nan\n1700000015000,4,5,3,4,7\n"
        )
        finer.write_text(finer_csv)
        finer_bars = ("--aux-security-feed", str(finer), "--aux-security-input-tf", "15S")
        settings = (*finer_bars, "--trade-start-ms", "7000")
        finer_hash = hashlib.sha256(b"pineforge:ohlcv:barc-le:v1\0")
        for row in ((3, 4, 2, 3, math.nan, 1700000000000), (4, 5, 3, 4, 7, 1700000015000)):
            finer_hash.update(struct.pack("<5dq", *row))
        finer_record = {
            "bars": 2,
            "first_ts": 1700000000000,
            "last_ts": 1700000015000,
            "input_tf": "15S",
            "source_values_sha256": finer_hash.hexdigest(),
        }
        finer_process, finer_trials = run(*settings)
        finer_result = json.loads(finer_process.stdout)
        require(
            finer_result["applied_runtime"]
            == {
                "symbol_feeds": {**record, "aux_security_feed": finer_record},
                "trade_start_ms": 7000,
            },
            "the finer bars or the trade start are not recorded as given",
        )
        # The fake adds the start as a number, and 100 times each close of the finer bars.
        require(
            [trial["net_profit"] for trial in finer_result["trials"]]
            == [trial["net_profit"] + 7700 for trial in parent["trials"]],
            "a trial ran without the trade start or the finer bars",
        )
        lone_process, lone_trials = run(*finer_bars, feeds=False)
        lone = json.loads(lone_process.stdout)
        require(
            lone["applied_runtime"]
            == {
                "symbol_feeds": {
                    "canonicalization": record["canonicalization"],
                    "symbols": {},
                    "aux_security_feed": finer_record,
                }
            },
            "finer bars without an index are not recorded",
        )
        for name, result, trials, with_index in (
            ("finer", finer_process.stdout, finer_trials, True),
            ("lone", lone_process.stdout, lone_trials, False),
        ):
            finer_spec = copy.deepcopy(spec)
            finer_spec["datasets"][0].update(
                aux_security_feed=finer.name, aux_security_input_tf="15S"
            )
            if not with_index:
                del finer_spec["symbol_feeds"]
            finer_path = directory / f"{name}-work.json"
            finer_path.write_text(json.dumps(finer_spec))
            finer_parent = directory / f"{name}-parent.json"
            finer_parent.write_bytes(result)
            finer_python = directory / f"{name}-python.bin"
            finer_python.write_bytes(
                encode_warm_block(load_study_spec(finer_path), json.loads(result)["trials"])
            )
            finer_native = directory / f"{name}-native.bin"
            finer_encoded = subprocess.run(
                [
                    str(args.native),
                    "warm-encode",
                    "--spec",
                    str(finer_path),
                    "--input",
                    str(finer_parent),
                    "--output",
                    str(finer_native),
                ],
                capture_output=True,
            )
            require(finer_encoded.returncode == 0, finer_encoded.stderr.decode())
            for warm in (finer_parent, trials, finer_python, finer_native):
                start = ("--warm-start", str(warm))
                if with_index and warm == finer_parent:
                    # The complete result also remembers the trade start. Check
                    # that omission is refused, and the original settings work.
                    rejected, _ = run(*finer_bars, *start, feeds=with_index,
                                      refused="the older trials differ in trade_start")
                    require(json.loads(rejected.stdout)["failure"]["code"] ==
                            "hpo_warm_start_rejected", "wrong trade-start diagnostic")
                    resumed, _ = run(*settings, *start, feeds=with_index)
                    require(json.loads(resumed.stdout)["warm_start_trials"] ==
                            finer_result["trials"], "finer bars changed the earlier trials")
                else:
                    run(*finer_bars, *start, feeds=with_index)
                run(*start, feeds=with_index, refused="symbol feeds differ from parent")
                finer.write_text(finer_csv.replace(",3,nan", ",3.5,nan"))
                run(
                    *finer_bars, *start, feeds=with_index,
                    refused="symbol feeds differ from parent",
                )
                finer.write_text(finer_csv)
        for warm in (parent_path, parent_trials, binary):
            run(
                *finer_bars, "--warm-start", str(warm),
                refused="symbol feeds differ from parent",
            )
        together = "--aux-security-feed and --aux-security-input-tf must be set together"
        missing = str(directory / "missing.csv")
        for given, text in (
            (finer_bars[:2], together),
            (finer_bars[2:], together),
            (("--trade-start-ms", "soon"), "--trade-start-ms requires an integer"),
            ((*finer_bars[:3], "REFUSE"), "the engine refused the bars: deliberate"),
            (("--aux-security-feed", missing, *finer_bars[2:]), missing),
        ):
            run(*given, refused=text)
        subnormal = copy.deepcopy(document)
        subnormal["symbols"]["BINANCE:ETHUSDT"]["syminfo"]["mintick"] = 5e-324
        index.write_text(json.dumps(subnormal))
        tiny_process, tiny_trials = run()
        tiny = json.loads(tiny_process.stdout)
        if oracle:
            require(
                tiny["applied_runtime"]["symbol_feeds"]
                == oracle.symbol_feeds_record(oracle.load_symbol_feeds(index)),
                "subnormal mintick differs from release harness",
            )
        tiny_parent = directory / "tiny-parent.json"
        tiny_parent.write_bytes(tiny_process.stdout)
        run("--warm-start", str(tiny_parent))
        run("--warm-start", str(tiny_trials))
        tiny_binary = directory / "tiny.bin"
        tiny_binary.write_bytes(encode_warm_block(study, tiny["trials"]))
        run("--warm-start", str(tiny_binary))
        index.write_text(json.dumps(document))
        relocated = directory / "relocated"
        relocated.mkdir()
        shutil.copy(feed, relocated / feed.name)
        (relocated / index.name).write_text(json.dumps(document))
        run("--symbol-feeds", str(relocated / index.name), "--warm-start", str(binary))
        large_index = {
            "symbols": {
                f"E{symbol}": {
                    "syminfo": {
                        field: "𐀀" * 256
                        for field in (
                            "tickerid",
                            "type",
                            "currency",
                            "session",
                            "timezone",
                        )
                    }
                }
                for symbol in range(256)
            }
        }
        large_spec = copy.deepcopy(spec)
        large_spec["symbol_feeds"] = large_index
        large_path = directory / "large-inline-work.json"
        large_path.write_text(json.dumps(large_spec, ensure_ascii=False))
        large_process, _ = run("--symbol-feeds-spec", str(large_path), feeds=False)
        large_parent = json.loads(large_process.stdout)
        large_record = large_parent["applied_runtime"]["symbol_feeds"]
        require(
            len(json.dumps(large_record, ensure_ascii=False).encode()) > 1024 * 1024,
            "large feed header fixture does not exceed the ordinary JSON frame limit",
        )
        if oracle:
            large_index_path = directory / "large-index.json"
            large_index_path.write_text(json.dumps(large_index, ensure_ascii=False))
            require(
                large_record
                == oracle.symbol_feeds_record(
                    oracle.load_symbol_feeds(large_index_path)
                ),
                "maximum-size symbol facts differ from the release harness",
            )
        large_binary = directory / "large-parent.bin"
        large_binary.write_bytes(
            encode_warm_block(load_study_spec(large_path), large_parent["trials"])
        )
        run(
            "--symbol-feeds-spec",
            str(large_path),
            "--warm-start",
            str(large_binary),
            feeds=False,
        )
        bad_indices = [
            (
                {"symbols": {"BINANCE:ETHUSDT": {"feeds": {"4h": "eth.csv"}}}},
                "ETHUSDT@4h",
            ),
            (
                {
                    "symbols": {
                        "BINANCE:ETHUSDT": {"feeds": {"D": "missing", "1D": "missing"}}
                    }
                },
                "two feeds at timeframe 1D",
            ),
            (
                {"symbols": {"BINANCE:ETHUSDT": {"feeds": {"1": "missing"}}}},
                "ETHUSDT@1",
            ),
            (
                {"symbols": {"BINANCE:ETHUSDT": {"syminfo": {"mintick": True}}}},
                "mintick",
            ),
            (
                {"symbols": {"BINANCE:ETHUSDT": {"syminfo": {"currency": 3}}}},
                "currency",
            ),
            (
                {"symbols": {"BINANCE:ETHUSDT": {"syminfo": {"pointvalue": 0}}}},
                "BINANCE:ETHUSDT: syminfo.pointvalue must be a positive finite number",
            ),
            (
                {"symbols": {"BINANCE:ETHUSDT": {"syminfo": {"session_holidays": [1]}}}},
                "BINANCE:ETHUSDT: syminfo.session_holidays must name each day",
            ),
            (
                {
                    "symbols": {
                        "BINANCE:ETHUSDT": {"syminfo": {"session_corrections": [[20291224]]}}
                    }
                },
                "BINANCE:ETHUSDT: syminfo.session_corrections must hold",
            ),
            ({"symbols": {}, "own_feeds": []}, "own_feeds: feeds must be an object"),
            ({"symbols": {}, "own_feeds": {"4h": "daily.csv"}}, "own_feeds@4h"),
            (
                {"symbols": {}, "own_feeds": {"D": "missing", "1D": "missing"}},
                "own_feeds: two feeds at timeframe 1D",
            ),
            ({"symbols": {}, "own_feeds": {"1D": "missing"}}, "own_feeds@1D"),
            ({"own_feeds": {"1D": "daily.csv"}}, "the index must be"),
            ({"symbols": {"REFUSE": {"syminfo": {"currency": "USDT"}}}}, "REFUSE"),
            (
                {"symbols": {"REFUSE_FEED": {"feeds": {"1": "eth.csv"}}}},
                "REFUSE_FEED@1",
            ),
            (
                {"symbols": {}, "own_feeds": {"7": "daily.csv"}},
                "the engine refused the chart's own feed at 7",
            ),
        ]
        for bad, diagnostic in bad_indices:
            index.write_text(json.dumps(bad))
            run(refused=diagnostic)
            if (
                oracle
                and not any(key.startswith("REFUSE") for key in bad.get("symbols", {}))
                and "7" not in bad.get("own_feeds", {})
            ):
                try:
                    oracle.load_symbol_feeds(index)
                except (oracle.SymbolFeedsError, oracle.SyminfoError):
                    pass
                else:
                    raise AssertionError("native and release index validation differ")
        index.write_text(json.dumps(document))
        for csv in (
            valid_csv.replace("1700000060000", "1700000000000"),
            valid_csv.replace("1700000060000", "1700000030000"),
            valid_csv.replace(",10,\n", ",inf,\n"),
            valid_csv.replace(",20,NaN", ",20,-1"),
            valid_csv.replace("timestamp", "not_timestamp"),
            valid_csv.replace("1700000000000", "9007199254740992"),
            valid_csv.replace(",10,\n", ",\x1c10,\n"),
            large_csv.replace("x" * 131072, "x" * 131073),
            multiline_csv.replace("x" * 131070, "x" * 131071),
        ):
            feed.write_text(csv)
            run(refused="--symbol-feeds: feed BINANCE:ETHUSDT@1")
            if oracle:
                try:
                    oracle.load_symbol_feeds(index)
                except oracle.SymbolFeedsError:
                    pass
                else:
                    raise AssertionError("native and release CSV validation differ")
        feed.write_bytes(valid_csv.encode() + b"\xff")
        run(refused="UTF-8")
        index.write_text('{"symbols":{"E":{"feeds":{"1":"eth.csv","1":"eth.csv"}}}}')
        run(refused="duplicate key 1")
        symbol_artifact = directory / "symbol-artifact"
        symbol_artifact.mkdir()
        symbol_plugin = symbol_artifact / args.plugin.name
        shutil.copy(args.plugin, symbol_plugin)
        (symbol_artifact / "manifest.json").write_text(
            json.dumps(
                {
                    "input_kind_schema": 1,
                    "inputs": [{"title": "Other", "type": "string", "kind": "symbol"}],
                }
            )
        )
        run(
            "--categorical-choice",
            "Other",
            "BINANCE:ETHUSDT",
            feeds=False,
            plugin=symbol_plugin,
            refused="input.symbol",
        )
        manifest_path = symbol_artifact / "manifest.json"
        manifest_path.write_text("not JSON")
        optional, _ = run(feeds=False, plugin=symbol_plugin)
        require(
            optional.stdout == plain.stdout,
            "optional malformed manifest changed no-feed bytes",
        )
        run(
            "--categorical-choice",
            "Other",
            "ETH",
            feeds=False,
            plugin=symbol_plugin,
            refused=str(manifest_path),
        )
        manifest_path.unlink()
        run(
            "--categorical-choice",
            "Other",
            "ETH",
            feeds=False,
            plugin=symbol_plugin,
            refused="cannot rule out input.symbol",
        )
        manifest_path.write_text(
            json.dumps({"inputs": [{"title": "Other", "type": "string"}]})
        )
        run(
            "--categorical-choice",
            "Other",
            "ETH",
            feeds=False,
            plugin=symbol_plugin,
            refused="cannot rule out input.symbol",
        )
        modern_manifest = {
            "inputs": [{"title": "Other", "type": "string"}],
            "request_identity": {"codegen": {"version": "unknown"}},
        }
        manifest_path.write_text(json.dumps(modern_manifest))
        run(
            "--categorical-choice",
            "Other",
            "ETH",
            feeds=False,
            plugin=symbol_plugin,
            refused="manifest not stamped kind-capable by pineforge-hpo's builder",
        )
        modern_manifest["inputs"].append(
            {"title": "UnusedSymbol", "type": "string", "kind": "symbol"}
        )
        manifest_path.write_text(json.dumps(modern_manifest))
        run(
            "--categorical-choice",
            "Other",
            "ETH",
            feeds=False,
            plugin=symbol_plugin,
            refused="manifest not stamped kind-capable",
        )
        modern_manifest["inputs"].pop()
        for unrelated_kind in (None, 42, "string", "symbol"):
            modern_manifest["inputs"].append(
                {"title": "Unrelated", "type": "int", "kind": unrelated_kind}
            )
            manifest_path.write_text(json.dumps(modern_manifest))
            run(
                "--categorical-choice",
                "Other",
                "ETH",
                feeds=False,
                plugin=symbol_plugin,
                refused="manifest not stamped kind-capable",
            )
            modern_manifest["inputs"].pop()
        for marker in (True, "1", 1.0, 2, None):
            modern_manifest["input_kind_schema"] = marker
            manifest_path.write_text(json.dumps(modern_manifest))
            run(
                "--categorical-choice",
                "Other",
                "ETH",
                feeds=False,
                plugin=symbol_plugin,
                refused="manifest not stamped kind-capable",
            )
        modern_manifest["input_kind_schema"] = 1
        manifest_path.write_text(json.dumps(modern_manifest))
        run("--categorical-choice", "Other", "ETH", feeds=False, plugin=symbol_plugin)
        for version in ("0.9.0", "1", "1.0", "1.0.0", "1.0.9", "v1.0.0",
                        "1.1rc1", "1.1.0-rc.1", "1.1.0rc1"):
            modern_manifest["request_identity"] = {"codegen": {"version": version}}
            manifest_path.write_text(json.dumps(modern_manifest))
            run(
                "--categorical-choice", "Other", "ETH", feeds=False,
                plugin=symbol_plugin,
                refused="input_kind_schema: 1 contradicts recorded codegen version",
            )
        modern_manifest["request_identity"] = {"codegen": {"version": "1.1.0"}}
        modern_manifest["artifact_key"] = "a" * 64
        modern_manifest["plugin_sha256"] = hashlib.sha256(symbol_plugin.read_bytes()).hexdigest()
        manifest_path.write_text(json.dumps(modern_manifest))
        provenance_path = manifest_path.with_name("provenance.json")
        provenance_path.write_text(json.dumps(modern_manifest))
        run("--categorical-choice", "Other", "ETH", feeds=False, plugin=symbol_plugin)
        for field, changed in (
            ("input_kind_schema", None), ("artifact_key", "b" * 64),
            ("plugin_sha256", "c" * 64),
        ):
            forged = copy.deepcopy(modern_manifest)
            forged[field] = changed
            provenance_path.write_text(json.dumps(forged))
            run(
                "--categorical-choice", "Other", "ETH", feeds=False,
                plugin=symbol_plugin, refused="artifact manifest disagrees with provenance",
            )
        forged = copy.deepcopy(modern_manifest)
        forged["request_identity"]["codegen"]["version"] = "1.2.0"
        provenance_path.write_text(json.dumps(forged))
        run(
            "--categorical-choice", "Other", "ETH", feeds=False,
            plugin=symbol_plugin, refused="artifact codegen version disagrees with provenance",
        )
        provenance_path.unlink()
        for kind in ("unknown", [], {}):
            modern_manifest["inputs"][0]["kind"] = kind
            manifest_path.write_text(json.dumps(modern_manifest))
            run(
                "--categorical-choice",
                "Other",
                "ETH",
                feeds=False,
                plugin=symbol_plugin,
                refused="cannot rule out input.symbol",
            )
        modern_manifest["inputs"][0] = {"title": "Other", "type": "foo"}
        manifest_path.write_text(json.dumps(modern_manifest))
        run(
            "--categorical-choice",
            "Other",
            "ETH",
            feeds=False,
            plugin=symbol_plugin,
            refused="search_space.Other.choices[0] is incompatible with Pine input type 'foo'",
        )
        for input_type in ("source", "enum"):
            manifest_path.write_text(
                json.dumps(
                    {
                        "inputs": [{"title": "Other", "type": input_type}],
                    }
                )
            )
            run(
                "--categorical-choice",
                "Other",
                "ETH",
                feeds=False,
                plugin=symbol_plugin,
            )
        manifest_path.write_text(
            json.dumps(
                {
                    "inputs": [{"title": "Unused", "type": "int"}] * 2,
                }
            )
        )
        duplicate_unused, _ = run(feeds=False, plugin=symbol_plugin)
        require(
            duplicate_unused.stdout == plain.stdout, "unrelated duplicate changed study"
        )
        manifest_path.write_text(
            json.dumps(
                {
                    "inputs": [{"title": "Length", "type": "int"}] * 2,
                }
            )
        )
        run(
            feeds=False,
            plugin=symbol_plugin,
            refused="duplicate input Length used by search",
        )
        print(
            "PASS metadata: marker-only capability; unrelated kinds cannot vouch; "
            "unknown types refused; source/enum and duplicates checked"
        )
        large_manifest = {
            "input_kind_schema": 1,
            "inputs": [{"title": "Other", "type": "string", "kind": "string"}],
            "padding": "x" * (1024 * 1024 + 1),
        }
        manifest_path.write_text(json.dumps(large_manifest))
        optional, _ = run(feeds=False, plugin=symbol_plugin)
        require(
            optional.stdout == plain.stdout,
            "large optional manifest changed no-feed bytes",
        )
        run("--categorical-choice", "Other", "ETH", feeds=False, plugin=symbol_plugin)
        if oracle:
            index.write_text(json.dumps(document))
            for csv in (
                "unused\n",
                valid_csv.replace("1700000060000", "1700000030000"),
            ):
                feed.write_text(csv)
                try:
                    oracle.load_symbol_feeds(index)
                except oracle.SymbolFeedsError as error:
                    run(refused=str(error))
                else:
                    raise AssertionError("error-parity fixture unexpectedly accepted")
            feed.write_text(valid_csv)
            missing_index = directory / "missing-index.json"
            try:
                oracle.load_symbol_feeds(missing_index)
            except oracle.SymbolFeedsError as error:
                run("--symbol-feeds", str(missing_index), refused=str(error))
        print(
            "PASS: feed hash/reference, pretrial refusals, D7, JSON/JSONL/v2 mismatch, "
            "relocation, empty-index byte identity, manifest compatibility, "
            "CLI feed overrides, clear header errors, numeric identity provenance"
            + (", v0.8 byte identity" if args.baseline else "")
        )


if __name__ == "__main__":
    main()
