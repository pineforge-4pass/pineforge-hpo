"""Actual Pine + C ABI: BTCUSDT 4h, ETHUSDT 240/1D, three byte-identical candidates."""

from __future__ import annotations

import argparse
import copy
import ctypes
import hashlib
from importlib import metadata
import importlib.util
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "external/pineforge-codegen-oss"))


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def first_difference(actual, reference, structure):
    """Name the first differing record and its differing fields, with both values."""
    size = ctypes.sizeof(structure)
    for base in range(0, min(len(actual), len(reference)), size):
        if actual[base : base + size] == reference[base : base + size]:
            continue
        parts = []
        for name, field_type in structure._fields_:
            start = base + getattr(structure, name).offset
            stop = start + ctypes.sizeof(field_type)
            if actual[start:stop] != reference[start:stop]:
                parts.append(
                    f"{name}@{start - base} native={actual[start:stop].hex()}"
                    f" reference={reference[start:stop].hex()}"
                )
        return f"first differing record {base // size}: " + "; ".join(parts)
    return f"no differing record in common length ({len(actual)}/{len(reference)})"


def canonical_abi_bytes(raw, structure):
    size = ctypes.sizeof(structure)
    require(len(raw) % size == 0, "C-ABI record size differs from the release harness")
    ranges = []

    def fields(record_type, base):
        for name, field_type in record_type._fields_:
            offset = base + getattr(record_type, name).offset
            if issubclass(field_type, ctypes.Structure):
                fields(field_type, offset)
            else:
                ranges.append((offset, ctypes.sizeof(field_type)))

    fields(structure, 0)
    canonical = bytearray(len(raw))
    for base in range(0, len(raw), size):
        for offset, length in ranges:
            start = base + offset
            canonical[start : start + length] = raw[start : start + length]
    return bytes(canonical)


def oracle_probe():
    from test_jailed_profile_e2e import checked_path

    harness = checked_path(sys.argv[2], stream=sys.stderr)
    output = checked_path(sys.argv[3], stream=sys.stderr)
    for value in sys.argv[4:]:
        checked_path(value, stream=sys.stderr)
    # Engine 1.7.0's harness imports its sibling pf_sink lazily; running it as a script
    # puts its directory on sys.path, so loading it by path must do the same.
    sys.path.insert(0, str(harness.resolve().parent))
    module = importlib.util.spec_from_file_location("release_harness", harness)
    oracle = importlib.util.module_from_spec(module)
    module.loader.exec_module(oracle)
    # Engine 1.7.0's harness turns the report sink on by default, and a sink report has
    # NULL trade arrays. The native side reads the owning-array route, so the reference
    # must too: this keeps the legacy route the C ABI still supports.
    if hasattr(oracle, "_new_report_sink"):
        oracle._new_report_sink = lambda *args, **kwargs: None
    original = oracle.build_report_dict

    def capture(report, *args, **kwargs):
        # A NULL array would make string_at return uninitialized bytes, not trades.
        if report.total_trades > 0 and not report.trades:
            raise AssertionError("the reference report has no trade array to compare")
        # 1.7.0 documents total_trades as the logical count and trades_len as the
        # resident length of the array; they are equal only on the owning-array route.
        if report.trades_len != report.total_trades:
            raise AssertionError(
                f"the reference report is not the owning-array route: trades_len "
                f"{report.trades_len} != total_trades {report.total_trades}"
            )
        output.mkdir(parents=True, exist_ok=True)
        (output / "metrics.bin").write_bytes(
            ctypes.string_at(
                ctypes.addressof(report.metrics), ctypes.sizeof(report.metrics)
            )
        )
        (output / "trades.bin").write_bytes(
            ctypes.string_at(
                report.trades, report.trades_len * ctypes.sizeof(oracle.TradeC)
            )
        )
        return original(report, *args, **kwargs)

    oracle.build_report_dict = capture
    sys.argv = [str(harness), *sys.argv[4:]]
    return oracle.main()


def input_metadata_probe(args, directory, document):
    from pineforge_hpo.cli import CliError, prepare_run

    source = directory / "input-kinds.pine"
    source.write_text("""//@version=6
strategy("Input metadata HPO", initial_capital=100000)
enum Side
    long
    short
selected = input.source(close, "Source")
side = input.enum(Side.long, "Side")
mode = input.string("fast", "Mode", options=["fast", "slow"])
other = input.symbol("BINANCE:ETHUSDT", "Other")
if selected > open and mode == "fast"
    if side == Side.long
        strategy.entry("Long", strategy.long)
    else
        strategy.entry("Short", strategy.short)
if selected <= open
    strategy.close_all()
""")
    work = copy.deepcopy(document)
    work.pop("symbol_feeds", None)
    work["strategies"][0].update(
        source=str(source),
        fixed_inputs={"Other": "BINANCE:ETHUSDT"},
        search_space={
            "Source": {"kind": "categorical", "choices": ["close", "open", "hl2"]},
            "Side": {"kind": "categorical", "choices": [0, 1]},
            "Mode": {"kind": "categorical", "choices": ["fast", "slow"]},
        },
    )
    work["sampler"].update(kind="grid", trials=12)
    spec = directory / "input-kinds.json"
    spec.write_text(json.dumps(work))
    with mock.patch(
        "pineforge_hpo.transpile.metadata.version",
        side_effect=metadata.PackageNotFoundError("pineforge-codegen"),
    ):
        command, artifact = prepare_run(
            spec,
            ROOT / "external/pineforge-engine",
            directory / "cache",
            native=args.native,
        )
    manifest_path = Path(artifact["manifest"])
    manifest = json.loads(manifest_path.read_text())
    require(
        manifest["request_identity"]["codegen"]["version"] == "unknown",
        "missing source-checkout package metadata did not produce unknown version",
    )
    require(manifest.get("input_kind_schema") == 1, "builder did not stamp capability")
    (directory / "input-kinds-manifest.json").write_text(json.dumps(manifest, indent=2))
    types = {item["title"]: item["type"] for item in manifest["inputs"]}
    require(types["Source"] == "source" and types["Side"] == "enum", types)
    result = subprocess.run(command, capture_output=True)
    require(result.returncode == 0, result.stderr.decode())
    trials = json.loads(result.stdout)["trials"]
    require(
        len(trials) == 12 and all(trial["status"] == "ok" for trial in trials), trials
    )
    require(
        {trial["parameters"]["Source"] for trial in trials} == {"close", "open", "hl2"},
        trials,
    )
    require({trial["parameters"]["Side"] for trial in trials} == {0, 1}, trials)
    (directory / "input-kinds-result.json").write_bytes(result.stdout)
    print(
        "PASS input.source/input.enum: real pinned artifact, Python + native, 12 trials",
        flush=True,
    )

    work["strategies"][0].pop("source")
    work["strategies"][0]["artifact"] = artifact["plugin"]
    spec.write_text(json.dumps(work))
    unknown_command, _ = prepare_run(
        spec,
        ROOT / "external/pineforge-engine",
        directory / "cache",
        native=args.native,
    )
    unknown = subprocess.run(unknown_command, capture_output=True)
    require(
        unknown.returncode == 0 and unknown.stdout == result.stdout,
        unknown.stderr.decode(),
    )
    manifest["inputs"] = [
        item for item in manifest["inputs"] if item["title"] != "Other"
    ]
    manifest_path.write_text(json.dumps(manifest))
    work["strategies"][0]["fixed_inputs"] = {}
    spec.write_text(json.dumps(work))
    symbol_free_command, _ = prepare_run(
        spec,
        ROOT / "external/pineforge-engine",
        directory / "cache",
        native=args.native,
    )
    symbol_free = subprocess.run(symbol_free_command, capture_output=True)
    require(symbol_free.returncode == 0, symbol_free.stderr.decode())
    manifest.pop("input_kind_schema")
    manifest_path.write_text(json.dumps(manifest))
    provenance_path = Path(artifact["provenance"])
    provenance = json.loads(provenance_path.read_text())
    provenance.pop("input_kind_schema")
    provenance_path.write_text(json.dumps(provenance))
    try:
        prepare_run(
            spec,
            ROOT / "external/pineforge-engine",
            directory / "cache",
            native=args.native,
        )
    except CliError as error:
        require("manifest not stamped kind-capable" in str(error), str(error))
        require("codegen version unknown" in str(error), str(error))
    else:
        raise AssertionError("Python accepted an unstamped manifest")
    refused = subprocess.run(symbol_free_command, capture_output=True)
    require(
        refused.returncode == 1
        and b"manifest not stamped kind-capable" in refused.stderr
        and b"codegen version unknown" in refused.stderr
        and json.loads(refused.stdout)["ok"] is False,
        refused.stderr.decode(),
    )
    print(
        "PASS unknown codegen: stamped symbol-free metadata accepted; "
        "unstamped manifest refused in both frontends",
        flush=True,
    )


def enum_subset_probe(args, directory, document):
    """An enum declared with more members than it offers as input options.

    `enum Side {neutral, long, short}` with `options=[Side.long, Side.short]`
    declares the ordinals 1 and 2, so the choices are 1 and 2 and the gap index
    0 is a member's index that no option names.
    """
    from pineforge_hpo.cli import CliError, prepare_run

    source = directory / "enum-subset.pine"
    source.write_text("""//@version=6
strategy("Enum subset HPO", initial_capital=100000)
enum Side
    neutral
    long
    short
selected = input.source(close, "Source")
side = input.enum(Side.long, "Side", options=[Side.long, Side.short])
mode = input.string("fast", "Mode", options=["fast", "slow"])
other = input.symbol("BINANCE:ETHUSDT", "Other")
if selected > open and mode == "fast"
    if side == Side.long
        strategy.entry("Long", strategy.long)
    else
        strategy.entry("Short", strategy.short)
if selected <= open
    strategy.close_all()
""")
    work = copy.deepcopy(document)
    work.pop("symbol_feeds", None)
    work["strategies"][0].update(
        source=str(source),
        fixed_inputs={"Other": "BINANCE:ETHUSDT"},
        search_space={
            "Source": {"kind": "categorical", "choices": ["close", "open", "hl2"]},
            "Side": {"kind": "categorical", "choices": [1, 2]},
            "Mode": {"kind": "categorical", "choices": ["fast", "slow"]},
        },
    )
    work["sampler"].update(kind="grid", trials=12)
    spec = directory / "enum-subset.json"
    spec.write_text(json.dumps(work))
    command, artifact = prepare_run(
        spec,
        ROOT / "external/pineforge-engine",
        directory / "cache",
        native=args.native,
    )
    (directory / "enum-subset-artifact.json").write_text(json.dumps(artifact))
    manifest = json.loads(Path(artifact["manifest"]).read_text())
    declared = {item["title"]: item for item in manifest["inputs"]}
    require(
        declared["Side"].get("type") == "enum"
        and declared["Side"].get("options") == ["Side.long", "Side.short"],
        declared["Side"],
    )
    result = subprocess.run(command, capture_output=True)
    require(result.returncode == 0, result.stderr.decode())
    trials = json.loads(result.stdout)["trials"]
    require(
        len(trials) == 12 and all(trial["status"] == "ok" for trial in trials), trials
    )
    require(
        {trial["parameters"]["Source"] for trial in trials} == {"close", "open", "hl2"},
        trials,
    )
    require({trial["parameters"]["Side"] for trial in trials} == {1, 2}, trials)
    (directory / "enum-subset-result.json").write_bytes(result.stdout)
    print(
        "PASS input.enum options subset: real pinned artifact, Python + native, "
        "12 trials, ordinals 1 and 2",
        flush=True,
    )

    # The same artifact, reached as a precompiled one, with the gap index 0 as a
    # choice. 0 is a member's index but not one of the selected options'
    # ordinals, so the study is refused before any trial: prepare_run launches
    # nothing and returns no command, and the refusal names the choice, the
    # failure code and the input.
    work["strategies"][0].pop("source")
    work["strategies"][0]["artifact"] = artifact["plugin"]
    work["strategies"][0]["search_space"]["Side"] = {
        "kind": "categorical",
        "choices": [0, 1],
    }
    spec.write_text(json.dumps(work))
    try:
        prepare_run(
            spec,
            ROOT / "external/pineforge-engine",
            directory / "cache",
            native=args.native,
        )
    except CliError as error:
        require(error.code == "setting_rejected", error.code)
        require(
            error.failure_args
            == {
                "entrypoint": "strategy_set_input",
                "reason": "invalid_input_option",
                "input": "Side",
            },
            error.failure_args,
        )
        require(
            "search_space.Side.choices[0] is not one of the Pine input options"
            in str(error),
            str(error),
        )
    else:
        raise AssertionError(
            "Python accepted the subset enum's gap ordinal 0 as a search choice"
        )
    print(
        "PASS input.enum options subset refusal: gap ordinal 0 refused for input "
        "'Side' before any trial",
        flush=True,
    )


def enum_tag_probe(args, directory, document):
    """The manifest tag strings reach the native runner as the choices.

    The artifact is the subset enum built above, reached as a precompiled one.
    Its choices are the members' `Enum.member` tags, which the manifest lists as
    the input's options; a tag needs no settings receipt, so the plugin is not
    loaded and the tags pass to the native runner unchanged.
    """
    from pineforge_hpo.cli import prepare_run

    plugin = json.loads(
        (directory / "enum-subset-artifact.json").read_text(encoding="utf-8")
    )["plugin"]
    work = copy.deepcopy(document)
    work.pop("symbol_feeds", None)
    work["strategies"][0].pop("source")
    work["strategies"][0].update(
        artifact=plugin,
        fixed_inputs={},
        search_space={
            "Side": {"kind": "categorical", "choices": ["Side.long", "Side.short"]},
        },
    )
    work["sampler"].update(kind="grid", trials=12)
    spec = directory / "enum-tag.json"
    spec.write_text(json.dumps(work))
    command, _ = prepare_run(
        spec,
        ROOT / "external/pineforge-engine",
        directory / "cache",
        native=args.native,
    )
    result = subprocess.run(command, capture_output=True)
    require(result.returncode == 0, result.stderr.decode())
    trials = json.loads(result.stdout)["trials"]
    require(
        len(trials) <= 12 and all(trial["status"] == "ok" for trial in trials), trials
    )
    require(
        {trial["parameters"]["Side"] for trial in trials}
        == {"Side.long", "Side.short"},
        trials,
    )
    (directory / "enum-tag-result.json").write_bytes(result.stdout)
    print(
        "PASS input.enum tag strings: real pinned artifact, Python + native, "
        "tag choices reach the runner",
        flush=True,
    )


def enum_bare_member_probe(args, directory, document):
    """A bare member name is not a manifest tag, so the study is refused.

    The artifact is the subset enum built above, reached as a precompiled one.
    `long` is the member's name but not one of the input's `options`, which are
    the `Enum.member` tags, so it is refused before any trial.
    """
    from pineforge_hpo.cli import CliError, prepare_run

    plugin = json.loads(
        (directory / "enum-subset-artifact.json").read_text(encoding="utf-8")
    )["plugin"]
    work = copy.deepcopy(document)
    work.pop("symbol_feeds", None)
    work["strategies"][0].pop("source")
    work["strategies"][0].update(
        artifact=plugin,
        fixed_inputs={},
        search_space={
            "Side": {"kind": "categorical", "choices": ["long"]},
        },
    )
    work["sampler"].update(kind="grid", trials=2)
    spec = directory / "enum-bare-member.json"
    spec.write_text(json.dumps(work))
    try:
        prepare_run(
            spec,
            ROOT / "external/pineforge-engine",
            directory / "cache",
            native=args.native,
        )
    except CliError as error:
        require(error.code == "setting_rejected", error.code)
        require(
            error.failure_args
            == {
                "entrypoint": "strategy_set_input",
                "reason": "invalid_input_option",
                "input": "Side",
            },
            error.failure_args,
        )
        require(
            "search_space.Side.choices[0] is not one of the Pine input options"
            in str(error),
            str(error),
        )
    else:
        raise AssertionError("Python accepted a bare enum member name as a choice")
    print(
        "PASS input.enum bare member: 'long' refused for input 'Side' before any "
        "trial",
        flush=True,
    )


def symbol_free_string_probe(args, directory, document):
    from pineforge_hpo.cli import CliError, prepare_run

    source = directory / "symbol-free-strings.pine"
    source.write_text("""//@version=6
strategy("Symbol-free string HPO", initial_capital=100000)
selected = input.source(close, "Source")
mode = input.string("fast", "Mode", options=["fast", "slow"])
period = input.timeframe("240", "Timeframe", options=["240", "1D"])
length = input.int(1, "Length", minval=1, maxval=2)
if selected > open and mode == "fast" and period == "240" and bar_index >= length
    strategy.entry("Long", strategy.long)
if selected <= open
    strategy.close_all()
""")
    work = copy.deepcopy(document)
    work.pop("symbol_feeds", None)
    work["strategies"][0].update(
        source=str(source),
        fixed_inputs={"Source": "close"},
        search_space={
            "Mode": {"kind": "categorical", "choices": ["fast", "slow"]},
            "Timeframe": {"kind": "categorical", "choices": ["240", "1D"]},
            "Length": {"kind": "integer", "low": 1, "high": 2, "step": 1},
        },
    )
    work["sampler"].update(kind="grid", trials=8)
    spec = directory / "symbol-free-strings.json"
    spec.write_text(json.dumps(work))
    command, artifact = prepare_run(
        spec,
        ROOT / "external/pineforge-engine",
        directory / "cache",
        native=args.native,
    )
    manifest_path = Path(artifact["manifest"])
    manifest = json.loads(manifest_path.read_text())
    require(manifest.get("input_kind_schema") == 1, "symbol-free artifact lacks marker")
    require(all("kind" not in item for item in manifest["inputs"]), manifest["inputs"])
    (directory / "symbol-free-strings-manifest.json").write_text(
        json.dumps(manifest, indent=2)
    )
    result = subprocess.run(command, capture_output=True)
    require(result.returncode == 0, result.stderr.decode())
    trials = json.loads(result.stdout)["trials"]
    require(
        len(trials) == 8 and all(trial["status"] == "ok" for trial in trials), trials
    )
    require(
        {trial["parameters"]["Mode"] for trial in trials} == {"fast", "slow"}, trials
    )
    require(
        {trial["parameters"]["Timeframe"] for trial in trials} == {"240", "1D"}, trials
    )
    (directory / "symbol-free-strings-result.json").write_bytes(result.stdout)
    print(
        "PASS symbol-free input.string/input.timeframe: real pinned artifact, "
        "Python + native, 8 trials, no input kinds",
        flush=True,
    )

    work["strategies"][0].pop("source")
    work["strategies"][0]["artifact"] = artifact["plugin"]
    spec.write_text(json.dumps(work))
    refusal = (
        "manifest not stamped kind-capable by pineforge-hpo's builder; "
        "rebuild the artifact with pineforge-hpo >= 0.8.0 and codegen >= 1.1.0"
    )
    manifest.pop("input_kind_schema")
    provenance_path = Path(artifact["provenance"])
    provenance = json.loads(provenance_path.read_text())
    provenance.pop("input_kind_schema")
    provenance_path.write_text(json.dumps(provenance))
    for unrelated_kind in (None, 42, "symbol", "string"):
        manifest["inputs"].append(
            {"title": "Unrelated", "type": "int", "kind": unrelated_kind}
        )
        manifest_path.write_text(json.dumps(manifest))
        try:
            prepare_run(
                spec,
                ROOT / "external/pineforge-engine",
                directory / "cache",
                native=args.native,
            )
        except CliError as error:
            require(refusal in str(error), str(error))
        else:
            raise AssertionError(
                "Python let an unrelated kind vouch for a string input"
            )
        refused = subprocess.run(command, capture_output=True)
        require(
            refused.returncode == 1
            and refusal.encode() in refused.stderr
            and json.loads(refused.stdout)["ok"] is False,
            refused.stderr.decode(),
        )
        manifest["inputs"].pop()
    print(
        "PASS unstamped real artifact: rebuild cause in both frontends; "
        "unrelated null/numeric/string/symbol kinds never vouch",
        flush=True,
    )
    manifest["input_kind_schema"] = 1
    provenance["input_kind_schema"] = 1
    provenance_path.write_text(json.dumps(provenance))
    mode = next(item for item in manifest["inputs"] if item["title"] == "Mode")
    mode["type"] = "foo"
    manifest_path.write_text(json.dumps(manifest))
    message = "search_space.Mode.choices[0] is incompatible with Pine input type 'foo'"
    try:
        prepare_run(
            spec,
            ROOT / "external/pineforge-engine",
            directory / "cache",
            native=args.native,
        )
    except CliError as error:
        require(str(error) == message, str(error))
    else:
        raise AssertionError("Python accepted an unknown manifest input type")
    refused = subprocess.run(command, capture_output=True)
    require(
        refused.returncode == 1
        and message.encode() in refused.stderr
        and json.loads(refused.stdout)["ok"] is False,
        refused.stderr.decode(),
    )
    print(
        "PASS unknown manifest type: Python/native error-text parity, before trials",
        flush=True,
    )


def one_trial(args, directory, document, name, pine, chart, input_tf, script_tf="240"):
    """Prepare a study of one trial: its command and its strategy library."""
    from pineforge_hpo.cli import prepare_run
    from test_jailed_profile_e2e import checked_path

    source = checked_path(directory / f"{name}.pine")
    source.write_text(pine)
    work = copy.deepcopy(document)
    work["strategies"][0].update(
        source=str(source),
        search_space={"Entry bar": {"kind": "integer", "low": 0, "high": 0, "step": 1}},
    )
    work["datasets"][0].update(ohlcv=str(chart), input_tf=input_tf, script_tf=script_tf)
    work["objective"].update(expression="metrics.all.net_profit", constraints=[])
    work["sampler"]["trials"] = 1
    work["execution"]["workers"] = 1
    spec = checked_path(directory / f"{name}.json")
    spec.write_text(json.dumps(work))
    command, artifact = prepare_run(
        spec, checked_path(ROOT / "external/pineforge-engine"), checked_path(directory / "cache"),
        native=args.native,
    )
    return command, checked_path(artifact["plugin"])


def run_json(argv, result_path):
    from test_jailed_profile_e2e import checked_path

    process = subprocess.run(argv, capture_output=True, text=True)
    checked_path(result_path).write_text(process.stdout)
    require(process.returncode == 0,
            f"{result_path}: expected exit 0, got {process.returncode}: {process.stderr}")
    require(process.stdout.strip(), f"NOT COMPARED {result_path}: expected JSON, got no output")
    return json.loads(process.stdout)


def harness_report(args, directory, name, plugin, chart, input_tf, *settings, script_tf="240",
                   chart_tz="UTC"):
    """The engine's own report for the same strategy library and chart."""
    from test_jailed_profile_e2e import checked_path

    return run_json(
        [sys.executable, __file__, "--oracle-probe", args.harness, checked_path(directory / name),
         "--so", plugin, "--ohlcv", chart, "--input-tf", input_tf, "--script-tf", script_tf,
         "--chart-tz", chart_tz, *settings],
        directory / f"{name}-report.json",
    )


def tick_table_parity(args, directory, chart, document):
    from test_jailed_profile_e2e import checked_path

    command, plugin = one_trial(args, directory, document, "tick-bands", """//@version=6
strategy("Price bands", initial_capital=100000, default_qty_type=strategy.fixed, default_qty_value=1)
start = input.int(0, "Entry bar")
if bar_index == start
    strategy.entry("Long", strategy.long, limit=math.round_to_mintick(97.62))
if strategy.position_size > 0
    strategy.exit("Exit", "Long", profit=24)
""", chart, "240")
    below, edge, above = 0.25, 100, 1
    table = f"{below} {edge} {above}"

    def reference(name, facts):
        symbol = checked_path(directory / f"{name}.json")
        symbol.write_text(json.dumps({"syminfo": facts}))
        report = harness_report(args, directory, name, plugin, chart, "240", "--syminfo", symbol)
        trades = report["trades"]
        require(len(trades) == 1 and not trades[0]["open_at_end"],
                f"NOT COMPARED {name}: expected one closed trade, got {trades}")
        return symbol, trades[0], report["metrics"]["all"]["net_profit"]

    def prices(trade):
        return trade["entry_price"], trade["exit_price"]

    _, fixed, _ = reference("fixed-tick", {"mintick": 0.125})
    symbol, banded, profit = reference(
        "variable-tick", {"mintick": 0.125, "variable_tick_size": table}
    )
    entry, exit_price = prices(banded)
    require(entry < edge < exit_price,
            f"NOT COMPARED T1: harness prices {prices(banded)} do not cross {edge}")
    # Engine 2.0.0 (docs/order-machine.md, "Tick tables"): every order price and tick
    # distance uses the declared tick, even across a change of band.
    require(prices(fixed) == prices(banded),
            f"FAIL T1 tick bands: fixed {prices(fixed)}, variable {prices(banded)}")
    trades = run_json([args.trade_probe, "trade-prices", plugin, chart, symbol, "240"],
                      directory / "tick-trades.json")
    study = run_json([*command, "--syminfo", str(symbol)], directory / "tick-study.json")
    require(len(study["trials"]) == 1,
            f"NOT COMPARED T1: expected one trial, got {len(study['trials'])}")
    trial = study["trials"][0]
    require(trial["status"] == "ok" and trial["total_trades"] == len(trades) == 1,
            f"NOT COMPARED T1: expected one closed trade, CLI {trial}, adapter {trades}")
    alignment = ("entry_bar_index", "exit_bar_index", "open_at_end")
    require(all(trades[0][field] == banded[field] for field in alignment),
            f"NOT COMPARED T1: trade bars/closure differ: adapter {trades[0]}, harness {banded}")
    detail = (f"HPO {prices(trades[0])}, harness {prices(banded)}, fixed {prices(fixed)}, "
              f"edge {edge}, ticks {below}/{above}, net profit {trial['objective']}/{profit}")
    require(prices(trades[0]) == prices(banded) and trial["objective"] == profit,
            f"FAIL T1 trade prices: {detail}")
    print(f"PASS T1 trade prices: {detail}", flush=True)


def bar_magnifier_parity(args, directory, document):
    """Without a setting, a trial and the engine's own report both follow the script."""
    from test_jailed_profile_e2e import checked_path

    quiet = [(100, 100.5, 99.5, 100)] * 8
    # The low comes first. The four-hour bar alone says high first: its open is nearer to its high.
    wide = [(100, 100, 96, 97), (97, 103, 97, 102)] + [(102, 102, 101, 101)] * 6
    rows = ["timestamp,open,high,low,close,volume"]
    for index, bar in enumerate(quiet + quiet + wide + quiet):
        rows.append(",".join(map(str, (1704067200000 + index * 1800000, *bar, 100))))
    chart = checked_path(directory / "declared-magnifier-30.csv")
    chart.write_text("\n".join(rows) + "\n")
    command, plugin = one_trial(args, directory, document, "declared-magnifier", """//@version=6
strategy("Declared magnifier", use_bar_magnifier=true, initial_capital=100000, default_qty_type=strategy.fixed, default_qty_value=1)
start = input.int(0, "Entry bar")
if bar_index == start
    strategy.entry("Long", strategy.long)
if strategy.position_size > 0
    strategy.exit("Exit", "Long", limit=102, stop=98)
""", chart, "30")

    for name, settings, profit in (
        ("magnifier-on", ["--bar-magnifier", "true"], -2),
        ("magnifier-off", ["--bar-magnifier", "false"], 2),
        ("magnifier-as-declared", [], -2),
    ):
        report = harness_report(args, directory, name, plugin, chart, "30", *settings)
        study = run_json([*command, *settings], directory / f"{name}-study.json")
        require([trial["status"] for trial in study["trials"]] == ["ok"],
                f"NOT COMPARED {name}: expected one good trial, got {study['trials']}")
        trial = study["trials"][0]
        ticks = "magnifier_sample_ticks_total"
        engine = (report["metrics"]["all"]["net_profit"], report["diagnostics"][ticks])
        hpo = (trial["objective"], trial["backtest"][ticks])
        detail = f"net profit and magnifier ticks: HPO {hpo}, harness {engine}"
        require(engine[0] == profit, f"NOT COMPARED {name}: expected {profit}: {detail}")
        require(hpo == engine, f"FAIL {name}: {detail}")
        print(f"PASS {name}: {detail}", flush=True)


def market_parity(args, directory, document):
    """A trial and the engine's own report of its settings trade the same market."""
    from test_jailed_profile_e2e import checked_path

    # Half-hour bars from 09:30 UTC: 2 January 2030 until 16:00, the 3rd and the 4th until 13:00.
    midnight, day, half_hour = 1893542400000, 86400000, 1800000
    times = [midnight + date * day + (19 + bar) * half_hour
             for date, bars in enumerate((13, 7, 7)) for bar in range(bars)]
    rows = ["timestamp,open,high,low,close,volume"]
    for index, time in enumerate(times):
        price = 37 + index
        rows.append(f"{time},{price},{price + 1},{price - 1},{price + 0.5},100")
    chart = checked_path(directory / "market-30.csv")
    chart.write_text("\n".join(rows) + "\n")
    # The exchange's own daily bars say 2000 where the chart's bars add up to less than 100.
    checked_path(directory / "market-1D.csv").write_text("\n".join([
        "timestamp,open,high,low,close,volume",
        *(f"{midnight + date * day},1990,2050,1950,{2000 + date},900" for date in range(3)),
    ]) + "\n")
    # One entry in every run, and one more for each market member that the run is about. The day of
    # a holiday's bars closes with the next trading day, here at that day's early close.
    command, plugin = one_trial(args, directory, document, "market-members", f"""//@version=6
strategy("Market members", initial_capital=1000, default_qty_type=strategy.percent_of_equity, default_qty_value=50)
start = input.int(0, "Entry bar")
daily = request.security(syminfo.tickerid, "1D", close)
bool known = syminfo.type == "futures" and syminfo.country == "TW"
bool dated = time == {times[13]} and time_close("D") == {midnight + 2 * day + 26 * half_hour}
bool regular = bar_index == start + 8 and na(time(timeframe.period, "regular"))
bool extended = bar_index == start + 10 and na(time(timeframe.period, "extended"))
bool known_hours = regular or extended
if bar_index == start or (bar_index == start + 4 and known) or known_hours or dated or (bar_index == start + 22 and daily > 1000)
    strategy.entry("Long", strategy.long)
if strategy.position_size > 0
    strategy.close("Long")
""", chart, "30", "30")

    failures = []
    for name, facts, own_feeds, trades in (
        # Half of 1000 at 37.5 is 13.33: 13 in steps of 0.5, 12 in steps of the smallest order.
        ("lot-sizes", {"qty_step": 0.5, "mincontract": 2}, None, 1),
        ("text-members", {"country": "TW", "_pineforge_runner_syminfo": {"type": "futures"}},
         None, 2),
        ("dated-days", {"timezone": "UTC", "session": "0930-1600:23456",
                        "session_holidays": [20300103],
                        "session_corrections": [[20300104, "0930-1300"]]}, None, 2),
        # On the first day the regular hours end before 13:30 and the extended ones before 14:30.
        ("hours-texts", {"timezone": "UTC", "session": "0930-1600:23456",
                         "regular_hours": "0930-1200", "extended_hours": "0930-1400"}, None, 3),
        ("own-daily-bars", {}, {"1D": "market-1D.csv"}, 2),
    ):
        symbol = checked_path(directory / f"{name}-syminfo.json")
        symbol.write_text(json.dumps({"syminfo": {"mintick": 0.01, **facts}}))
        settings = ["--syminfo", str(symbol)]
        if own_feeds:
            index = checked_path(directory / f"{name}-feeds.json")
            index.write_text(json.dumps({"symbols": {}, "own_feeds": own_feeds}))
            settings += ["--symbol-feeds", str(index)]
        report = harness_report(
            args, directory, name, plugin, chart, "30", *settings, script_tf="30"
        )
        engine = (len(report["trades"]), report["metrics"]["all"]["net_profit"])
        require(engine[0] == trades and (name != "lot-sizes" or engine[1] == 13),
                f"NOT COMPARED {name}: expected {trades} trades, got {report['trades']}")
        study = run_json([*command, *settings], directory / f"{name}-study.json")
        require([trial["status"] for trial in study["trials"]] == ["ok"],
                f"NOT COMPARED {name}: expected one good trial, got {study['trials']}")
        trial = study["trials"][0]
        hpo = (trial["total_trades"], trial["objective"])
        feeds = study.get("applied_runtime", {}).get("symbol_feeds", {})
        same = (hpo == engine and
                feeds.get("own_feeds") == report["applied_runtime"].get("own_feeds"))
        detail = f"{name}: trades and net profit: HPO {hpo}, harness {engine}"
        print(f"{'PASS' if same else 'FAIL'} {detail}", flush=True)
        if not same:
            failures.append(detail)
    require(not failures, f"FAIL market members: {failures}")


def currency_parity(args, directory, document):
    """A trial converts between currencies at the rates that its report converts at."""
    from test_jailed_profile_e2e import checked_path

    # The chart of the market members above: the open of bar i is 37 + i.
    chart = checked_path(directory / "market-30.csv")
    command, plugin = one_trial(args, directory, document, "currency-rates", """//@version=6
strategy("Currency rates", initial_capital=1000000, currency=currency.JPY, default_qty_type=strategy.fixed, default_qty_value=10)
start = input.int(0, "Entry bar")
if bar_index == start + 1
    strategy.entry("Long", strategy.long)
if bar_index == start + 4
    strategy.close("Long")
""", chart, "30", "30")
    # Ten shares of a stock in euros, bought at 39 and sold at 42, each euro worth 160 yen.
    symbol = checked_path(directory / "currency-syminfo.json")
    symbol.write_text(json.dumps({"syminfo": {
        "mintick": 0.01, "_pineforge_runner_syminfo": {"strings": {"currency": "EUR"}},
        "currency_rates": [{"from": "EUR", "to": "JPY", "times": [1893456000000],
                            "rates": [160]}],
    }}))
    report = harness_report(args, directory, "currency-rates", plugin, chart, "30",
                            "--syminfo", str(symbol), script_tf="30")
    engine = (len(report["trades"]), report["metrics"]["all"]["net_profit"])
    require(engine[0] == 1 and abs(engine[1] - 4800) < 1e-6,
            f"NOT COMPARED currency rates: expected one trade of 4800 yen, got {report['trades']}")
    study = run_json([*command, "--syminfo", str(symbol)], directory / "currency-study.json")
    require([trial["status"] for trial in study["trials"]] == ["ok"],
            f"NOT COMPARED currency rates: expected one good trial, got {study['trials']}")
    trial = study["trials"][0]
    hpo = (trial["total_trades"], trial["objective"])
    require(hpo == engine, f"FAIL currency rates: HPO {hpo}, harness {engine}")
    print(f"PASS currency rates: trades and net profit {hpo}", flush=True)


def symbol_fields_parity(args, directory, document):
    """A trial and the engine's own report read every field of a symbol's record alike, for the
    chart's symbol and for a requested one. Each field that arrives as the record gives it makes one
    trade, so the two trade lists are the same when every field is."""
    from test_jailed_profile_e2e import checked_path

    # Every field that the image's page names and every `syminfo` member that a script reads, each
    # with a value of its own.
    chart_record = {
        "ticker": "ACMEZ30", "tickerid": "TEST:ACMEZ30", "pro_name": "TEST:ACME",
        "description": "Acme of December 2030", "type": "futures", "currency": "TWD",
        "basecurrency": "GBP", "volumetype": "tick", "country": "TW", "timezone": "Asia/Taipei",
        "session": "0000-0000:1234567", "session_kind": "extended",
        "regular_hours": "0930-1330", "extended_hours": "0900-1700",
        "session_holidays": [20310106], "session_corrections": [[20310107, "0930-1300"]],
        "mintick": 0.25, "pointvalue": 2.5, "qty_step": 0.25, "mincontract": 0.5,
        "series_origin_ms": 1893456000000, "variable_tick_size": "0.25 1000 1",
        "currency_rates": [{"from": "TWD", "to": "JPY", "times": [1893456000000], "rates": [5]}],
        "minmove": 1, "pricescale": 4, "sector": "Energy", "industry": "Oil",
        "isin": "ZZ0000000017", "current_contract": "ACMEF31", "expiration_date": 1924905600000,
        "employees": 1500, "shareholders": 2500, "shares_outstanding_float": 1000000,
        "shares_outstanding_total": 2000000, "recommendations_buy": 5,
        "recommendations_buy_strong": 6, "recommendations_date": 1893628800000,
        "recommendations_hold": 7, "recommendations_sell": 8, "recommendations_sell_strong": 9,
        "recommendations_total": 35, "target_price_average": 100.5,
        "target_price_date": 1893542400000, "target_price_estimates": 12,
        "target_price_high": 130, "target_price_low": 80, "target_price_median": 101,
    }
    other_record = {
        "ticker": "OTHER", "tickerid": "TEST:OTHER", "pro_name": "TEST:OTH",
        "description": "Other AG", "type": "stock", "currency": "EUR", "basecurrency": "CHF",
        "volumetype": "quote", "country": "DE", "timezone": "Europe/Berlin",
        "session": "0000-0000:1234567", "session_kind": "extended", "mintick": 0.5,
        "pointvalue": 4, "sector": "Utilities", "industry": "Power", "isin": "ZZ0000000025",
        "syminfo_metadata": {"employees": 900},
    }

    def literal(value):
        return json.dumps(value)

    # The name of each check, what a script reads and whether the read is of the requested symbol.
    checks = []
    for name, value in chart_record.items():
        if name in ("session", "session_kind"):
            continue
        if name not in ("pro_name", "regular_hours", "extended_hours", "session_holidays",
                        "session_corrections", "qty_step", "series_origin_ms",
                        "variable_tick_size", "currency_rates"):
            checks.append((name, f"syminfo.{name} == {literal(value)}", False))
    checks += [("session", 'syminfo.session == "extended"', False),
               ("prefix", 'syminfo.prefix == "TEST"', False),
               ("root", 'syminfo.root == "ACME"', False),
               ("main_tickerid", 'syminfo.main_tickerid == "TEST:ACMEZ30"', False)]
    for name in ("ticker", "tickerid", "description", "type", "currency", "basecurrency",
                 "volumetype", "country", "timezone", "mintick", "pointvalue", "sector",
                 "industry", "isin", "employees"):
        value = other_record.get(name, other_record["syminfo_metadata"].get(name))
        checks.append((f"other.{name}", f"syminfo.{name} == {literal(value)}", True))
    checks.append(("other.session", 'syminfo.session == "extended"', True))
    lines = ["//@version=6",
             'strategy("Every symbol field", initial_capital=1000000, '
             "default_qty_type=strategy.fixed, default_qty_value=1)",
             'start = input.int(0, "Entry bar")']
    for index, (_, condition, requested) in enumerate(checks):
        read = f'request.security("TEST:OTHER", "30", {condition})' if requested else condition
        lines += [f"bool f{index} = {read}",
                  f"if bar_index == start + {1 + 2 * index} and f{index}",
                  '    strategy.entry("Long", strategy.long)']
    lines += ["if strategy.position_size > 0", '    strategy.close("Long")', ""]

    def bars(name, price):
        rows = ["timestamp,open,high,low,close,volume"]
        for index in range(2 * len(checks) + 6):
            value = price + index % 5
            rows.append(f"{1893456000000 + index * 1800000},{value},{value + 1},{value - 1},"
                        f"{value + 0.5},100")
        path = checked_path(directory / name)
        path.write_text("\n".join(rows) + "\n")
        return path

    chart = bars("fields-30.csv", 100)
    bars("fields-other-30.csv", 200)
    command, plugin = one_trial(args, directory, document, "symbol-fields", "\n".join(lines),
                                chart, "30", "30")
    symbol = checked_path(directory / "fields-syminfo.json")
    symbol.write_text(json.dumps({"syminfo": chart_record}))
    index_file = checked_path(directory / "fields-feeds.json")
    index_file.write_text(json.dumps({"symbols": {"TEST:OTHER": {
        "syminfo": other_record, "feeds": {"30": "fields-other-30.csv"}}}}))
    settings = ["--syminfo", str(symbol), "--symbol-feeds", str(index_file)]

    report = harness_report(args, directory, "symbol-fields", plugin, chart, "30", *settings,
                            script_tf="30")
    trades = run_json([args.trade_probe, "trade-prices", plugin, chart, symbol, "30", index_file],
                      directory / "fields-trades.json")
    study = run_json([*command, *settings], directory / "fields-study.json")
    require([trial["status"] for trial in study["trials"]] == ["ok"],
            f"NOT COMPARED symbol fields: expected one good trial, got {study['trials']}")

    def arrived(rows):
        # The k-th check's entry fills at the open of bar 2 + 2k.
        return {checks[(row["entry_bar_index"] - 2) // 2][0] for row in rows}

    read_by_report, read_by_trial = arrived(report["trades"]), arrived(trades)
    # A converter may read `sector`, `industry` and `isin` as na, in both; they are not needed.
    needed = {"basecurrency", "country", "currency", "description", "employees", "mintick",
              "pointvalue", "session", "ticker", "tickerid", "timezone", "type",
              "volumetype", "other.currency", "other.tickerid", "other.type"}
    require(needed <= read_by_report,
            f"NOT COMPARED symbol fields: the report did not read {sorted(needed - read_by_report)}")
    unread = sorted({name for name, _, _ in checks} - read_by_report)
    require(read_by_trial == read_by_report,
            f"FAIL symbol fields: the trial did not read {sorted(read_by_report - read_by_trial)}, "
            f"the report did not read {sorted(read_by_trial - read_by_report)}")
    columns = ("entry_bar_index", "exit_bar_index", "entry_price", "exit_price", "open_at_end")
    require([[row[field] for field in columns] for row in trades] ==
            [[row[field] for field in columns] for row in report["trades"]],
            f"FAIL symbol fields: trade lists differ: {trades} {report['trades']}")
    trial = study["trials"][0]
    engine = (len(report["trades"]), report["metrics"]["all"]["net_profit"])
    require((trial["total_trades"], trial["objective"]) == engine,
            f"FAIL symbol fields: HPO {trial['total_trades'], trial['objective']}, harness {engine}")
    print(f"PASS symbol fields: {len(read_by_report)} of {len(checks)} reads alike; "
          f"neither reads {unread}", flush=True)


def run_settings_parity(args, directory, document):
    """A trade start, finer bars of the chart's symbol and a chart without volumes."""
    from test_jailed_profile_e2e import checked_path

    first, half_hour = 1893542400000, 1800000

    def write_bars(name, count, step, price, volume):
        path = checked_path(directory / name)
        rows = ["timestamp,open,high,low,close,volume"]
        for index in range(count):
            value = price(index)
            rows.append(f"{first + index * step},{value},{value + 1},{value - 1},{value},{volume}")
        path.write_text("\n".join(rows) + "\n")
        return path

    chart = write_bars("settings-30.csv", 16, half_hour, lambda index: 37 + index, 100)
    silent = write_bars("settings-30-nan.csv", 16, half_hour, lambda index: 37 + index, "nan")
    finer = write_bars("settings-10.csv", 48, half_hour // 3, lambda index: 10 + index / 4, "NaN")
    study = copy.deepcopy(document)
    study["datasets"][0].update(aux_security_feed=finer.name, aux_security_input_tf="10")
    # Each trade earns its size, which is the last of the three finer closes of its signal's bar.
    command, plugin = one_trial(args, directory, study, "run-settings", """//@version=6
strategy("Run settings", initial_capital=100000)
start = input.int(0, "Entry bar")
finer = request.security(syminfo.tickerid, "10", close)
if bar_index % 4 == start and (bar_index != 4 or na(volume))
    strategy.entry("Long", strategy.long, qty=finer)
if strategy.position_size > 0
    strategy.close("Long")
""", chart, "30", "30")

    failures = []
    for name, bars, settings, expected in (
        ("finer-bars", chart, [], (3, 46.5)),
        ("trade-start", chart, ["--trade-start-ms", str(first + 7 * half_hour)], (2, 36)),
        ("no-volumes", silent, [], (4, 60)),
    ):
        report = harness_report(
            args, directory, name, plugin, bars, "30", "--aux-security-feed", finer,
            "--aux-security-input-tf", "10", *settings, script_tf="30",
        )
        engine = (len(report["trades"]), report["metrics"]["all"]["net_profit"])
        require(engine == expected, f"NOT COMPARED {name}: expected {expected}, got {engine}")
        command[command.index("--ohlcv") + 1] = str(bars)
        result = run_json([*command, *settings], directory / f"{name}-study.json")
        require([trial["status"] for trial in result["trials"]] == ["ok"],
                f"NOT COMPARED {name}: expected one good trial, got {result['trials']}")
        trial = result["trials"][0]
        hpo = (trial["total_trades"], trial["objective"])
        # The report also names the file's own digest.
        reported = report["applied_runtime"]
        recorded = result["applied_runtime"]["symbol_feeds"]["aux_security_feed"]
        same = (hpo == engine and
                result["applied_runtime"].get("trade_start_ms") == reported["trade_start_ms"] and
                all(recorded[key] == reported["aux_security_feed"][key]
                    for key in ("input_tf", "source_values_sha256")))
        detail = f"{name}: trades and net profit: HPO {hpo}, harness {engine}"
        print(f"{'PASS' if same else 'FAIL'} {detail}", flush=True)
        if not same:
            failures.append(detail)
    require(not failures, f"FAIL run settings: {failures}")


def monthly_parity(args, directory, document):
    """The months of a trial's return statistics are those of the engine's own report."""
    from test_jailed_profile_e2e import checked_path

    # Half-hour bars of fourteen months, from 1 August 2009 UTC.
    first, half_hour, bars = 1249084800000, 1800000, 426 * 48
    rows = ["timestamp,open,high,low,close,volume"]
    for index in range(bars):
        price = 40000 + index + 3000 * math.sin(index * 0.09)
        rows.append(f"{first + index * half_hour},{price - 2},{price + 5},{price - 5},{price},100")
    chart = checked_path(directory / "months-30.csv")
    chart.write_text("\n".join(rows) + "\n")
    command, plugin = one_trial(args, directory, document, "months", """//@version=6
strategy("Months", initial_capital=100000, default_qty_type=strategy.fixed, default_qty_value=1)
start = input.int(0, "Entry bar")
if bar_index == start
    strategy.entry("Long", strategy.long)
""", chart, "30", "30")
    sharpe = "returns.monthly.sharpe_per_period"
    timezone = command.index("--chart-timezone") + 1

    zones = ("UTC", "America/New_York", "Asia/Kolkata", "Australia/Lord_Howe", "UTC+8",
             "GMT-0330", "America/St_Johns")
    failures, values = [], set()
    for zone in zones:
        name = "months-" + zone.replace("/", "-")
        report = harness_report(
            args, directory, name, plugin, chart, "30", script_tf="30", chart_tz=zone
        )
        # The report keeps the ratio's name from before 1.0, and annualizes it.
        engine = report["metrics"]["equity"]["sharpe_tv"]
        command[timezone] = zone
        study = run_json([*command, "--record-metric", sharpe], directory / f"{name}-study.json")
        require([trial["status"] for trial in study["trials"]] == ["ok"],
                f"NOT COMPARED {name}: expected one good trial, got {study['trials']}")
        hpo = study["trials"][0]["metrics"][sharpe]
        same = hpo is not None and math.isclose(hpo * math.sqrt(12), engine, rel_tol=1e-9)
        detail = f"{name}: monthly Sharpe ratio: HPO {hpo} per month, harness {engine} per year"
        print(f"{'PASS' if same else 'FAIL'} {detail}", flush=True)
        if not same:
            failures.append(detail)
        values.add(engine)
    require(len(values) == len(zones), f"NOT COMPARED months: some zones agree: {values}")
    require(not failures, f"FAIL months: {failures}")


def main():
    from pineforge_hpo.cli import prepare_run
    from test_jailed_profile_e2e import checked_path

    parser = argparse.ArgumentParser()
    parser.add_argument("--native", type=Path, required=True)
    parser.add_argument("--probe", type=Path, required=True)
    parser.add_argument("--trade-probe", type=Path)
    parser.add_argument("--tick-table-only", action="store_true")
    parser.add_argument("--harness", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    args.native = checked_path(args.native)
    args.probe = checked_path(args.probe)
    args.trade_probe = checked_path(
        args.trade_probe or args.probe.with_name("pineforge_hpo_test_study_split")
    )
    args.harness = checked_path(args.harness)
    args.output = checked_path(args.output)
    module = importlib.util.spec_from_file_location("release_abi", args.harness)
    abi = importlib.util.module_from_spec(module)
    # Same as oracle_probe: the harness imports its sibling pf_sink lazily.
    sys.path.insert(0, str(args.harness.resolve().parent))
    module.loader.exec_module(abi)
    directory = args.output.resolve()
    directory.mkdir(parents=True, exist_ok=True)
    first = 1704067200000

    def write_csv(name, count, milliseconds, price, width=5):
        path = checked_path(directory / name)
        rows = ["timestamp,open,high,low,close,volume"]
        for index in range(count):
            close = price(index)
            rows.append(
                f"{first + index * milliseconds},{close - 2},{close + width},"
                f"{close - width},{close},100"
            )
        path.write_text("\n".join(rows) + "\n")
        return path

    document = json.loads(checked_path(ROOT / "examples/single_strategy/study.json").read_text())
    tick_chart = write_csv("btcusdt-bands-240.csv", 6, 14400000, lambda _: 100, width=20)
    tick_table_parity(args, directory, tick_chart, document)
    if args.tick_table_only:
        return
    bar_magnifier_parity(args, directory, document)
    market_parity(args, directory, document)
    currency_parity(args, directory, document)
    symbol_fields_parity(args, directory, document)
    monthly_parity(args, directory, document)
    run_settings_parity(args, directory, document)
    chart = write_csv(
        "btcusdt-240.csv",
        1440,
        14400000,
        lambda index: 40000 + 3000 * math.sin(index * 0.09),
    )
    write_csv(
        "ethusdt-240.csv",
        1440,
        14400000,
        lambda index: 1850 + 200 * math.sin(index * 0.11),
    )
    write_csv(
        "ethusdt-1D.csv",
        240,
        86400000,
        lambda index: 1840 + 70 * math.sin(index * 0.13),
    )
    index = directory / "feeds.json"
    index.write_text(
        json.dumps(
            {
                "symbols": {
                    "BINANCE:ETHUSDT": {
                        "syminfo": {
                            "tickerid": "BINANCE:ETHUSDT",
                            "type": "crypto",
                            "currency": "USDT",
                            "mintick": 0.01,
                            "timezone": "UTC",
                            "session": "24x7",
                        },
                        "feeds": {"240": "ethusdt-240.csv", "1D": "ethusdt-1D.csv"},
                    }
                }
            }
        )
    )
    syminfo = directory / "syminfo.json"
    syminfo.write_text('{"mintick":0.01}')
    source = directory / "btc-eth.pine"
    source.write_text("""//@version=6
strategy("BTC ETH feed HPO", overlay=true, initial_capital=100000)
threshold = input.float(1850.0, "ETH threshold", minval=1700.0, maxval=2000.0)
other = input.symbol("BINANCE:ETHUSDT", "Other")
eth4 = request.security(other, "240", close)
ethD = request.security(other, "1D", close)
if eth4 > threshold and eth4 > ethD
    strategy.entry("Long", strategy.long)
if eth4 < threshold or eth4 <= ethD
    strategy.close("Long")
""")
    document["strategies"][0].update(
        source=str(source),
        fixed_inputs={"Other": "BINANCE:ETHUSDT"},
        strategy_overrides={},
        search_space={
            "ETH threshold": {
                "kind": "real",
                "low": 1750.0,
                "high": 1950.0,
                "step": 100.0,
            }
        },
    )
    document["datasets"][0].update(
        ohlcv=str(chart),
        input_tf="240",
        script_tf="240",
        chart_timezone="UTC",
    )
    document["symbol_feeds"] = str(index)
    document["objective"].update(expression="metrics.all.net_profit", constraints=[])
    document["sampler"].update(kind="grid", trials=3)
    document["execution"].update(workers=3, batch_size=3, pruner="none")
    spec = directory / "work.json"
    spec.write_text(json.dumps(document))
    command, artifact = prepare_run(
        spec,
        ROOT / "external/pineforge-engine",
        directory / "cache",
        native=args.native,
    )
    input_metadata_probe(args, directory, document)
    enum_subset_probe(args, directory, document)
    enum_tag_probe(args, directory, document)
    enum_bare_member_probe(args, directory, document)
    symbol_free_string_probe(args, directory, document)
    command += ["--syminfo", str(syminfo)]
    manifest = json.loads(Path(artifact["manifest"]).read_text())
    require(
        any(
            item["title"] == "Other" and item.get("kind") == "symbol"
            for item in manifest["inputs"]
        ),
        "real codegen artifact does not identify input.symbol",
    )
    symbol_search = copy.deepcopy(document)
    symbol_search["strategies"][0]["fixed_inputs"] = {}
    symbol_search["strategies"][0]["search_space"]["Other"] = {
        "kind": "categorical",
        "choices": ["BINANCE:ETHUSDT", "BINANCE:BTCUSDT"],
    }
    refused_spec = directory / "symbol-search.json"
    refused_spec.write_text(json.dumps(symbol_search))
    from pineforge_hpo.cli import CliError

    try:
        prepare_run(
            refused_spec,
            ROOT / "external/pineforge-engine",
            directory / "cache",
            native=args.native,
        )
    except CliError as error:
        require("input.symbol" in str(error) and "D7" in str(error), str(error))
    else:
        raise AssertionError(
            "real input.symbol artifact accepted as a search dimension"
        )
    refused_trials = directory / "d7-trials.jsonl"
    refused = subprocess.run(
        command
        + [
            "--categorical-choice",
            "Other",
            "BINANCE:ETHUSDT",
            "--categorical-choice",
            "Other",
            "BINANCE:BTCUSDT",
            "--trials-file",
            str(refused_trials),
        ],
        capture_output=True,
    )
    require(
        refused.returncode == 1
        and b"input.symbol" in refused.stderr
        and b"D7" in refused.stderr
        and json.loads(refused.stdout)["ok"] is False
        and not refused_trials.exists(),
        refused.stderr.decode(),
    )
    print(
        "PASS D7: real pinned codegen input.symbol artifact refused by Python and native",
        flush=True,
    )
    run = subprocess.run(command, capture_output=True)
    require(run.returncode == 0, run.stderr.decode())
    (directory / "hpo.json").write_bytes(run.stdout)
    result = json.loads(run.stdout)
    evidence = []
    for trial in result["trials"]:
        candidate = trial["parameters"]["ETH threshold"]
        native_dir = directory / f"native-{candidate:g}"
        oracle_dir = directory / f"oracle-{candidate:g}"
        probe = subprocess.run(
            [
                str(args.probe),
                artifact["plugin"],
                str(chart),
                str(index),
                str(candidate),
                str(native_dir),
            ],
            capture_output=True,
        )
        require(probe.returncode == 0, probe.stderr.decode())
        canonical = subprocess.run(
            [
                sys.executable,
                str(Path(__file__).resolve()),
                "--oracle-probe",
                str(args.harness),
                str(oracle_dir),
                "--so",
                artifact["plugin"],
                "--ohlcv",
                str(chart),
                "--inputs",
                json.dumps({"ETH threshold": candidate, "Other": "BINANCE:ETHUSDT"}),
                "--input-tf",
                "240",
                "--script-tf",
                "240",
                "--chart-tz",
                "UTC",
                "--syminfo",
                str(syminfo),
                "--symbol-feeds",
                str(index),
            ],
            capture_output=True,
        )
        require(canonical.returncode == 0, canonical.stderr.decode())
        (oracle_dir / "report.json").write_bytes(canonical.stdout)
        expected = json.loads(canonical.stdout)
        require(
            trial["total_trades"] == int(probe.stdout) == len(expected["trades"]) > 0,
            "trial/probe/release harness trade counts differ or fixture is vacuous",
        )
        require(
            struct.pack("<d", trial["objective"])
            == struct.pack("<d", expected["metrics"]["all"]["net_profit"]),
            "trial/release metric bits differ",
        )
        require(
            result["applied_runtime"]["symbol_feeds"]
            == expected["applied_runtime"]["symbol_feeds"],
            "feed fingerprints differ",
        )
        row = {"candidate": candidate, "trades": trial["total_trades"]}
        for kind in ("metrics", "trades"):
            actual_raw = (native_dir / f"{kind}.bin").read_bytes()
            reference_raw = (oracle_dir / f"{kind}.bin").read_bytes()
            if kind == "metrics":
                require(
                    actual_raw == reference_raw,
                    f"candidate {candidate}: raw C-ABI metrics bytes differ",
                )
            structure = abi.MetricsC if kind == "metrics" else abi.TradeC
            actual = canonical_abi_bytes(actual_raw, structure)
            reference = canonical_abi_bytes(reference_raw, structure)
            (native_dir / f"{kind}.canonical.bin").write_bytes(actual)
            (oracle_dir / f"{kind}.canonical.bin").write_bytes(reference)
            require(
                actual == reference,
                f"candidate {candidate}: C-ABI {kind} bytes differ: "
                + first_difference(actual, reference, structure),
            )
            row[kind + "_bytes"] = len(actual)
            row[kind + "_sha256"] = hashlib.sha256(actual).hexdigest()
            row[kind + "_raw_native_sha256"] = hashlib.sha256(actual_raw).hexdigest()
            row[kind + "_raw_oracle_sha256"] = hashlib.sha256(reference_raw).hexdigest()
        evidence.append(row)
        print("PASS C-ABI equality: " + json.dumps(row), flush=True)
    require(len(evidence) == 3, "expected three distinct candidates")
    metadata = {
        "fixture": "deterministic synthetic BTCUSDT 4h / ETHUSDT 240 + 1D",
        "comparison": "all C-ABI field bytes unchanged; only unspecified struct padding zeroed",
        "artifact": artifact,
        "d7_real_artifact_refused": True,
        "harness_sha256": hashlib.sha256(args.harness.read_bytes()).hexdigest(),
        "candidates": evidence,
        "files": {},
    }
    for path in (
        chart,
        source,
        index,
        directory / "ethusdt-240.csv",
        directory / "ethusdt-1D.csv",
    ):
        metadata["files"][path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
    (directory / "equality-evidence.json").write_text(
        json.dumps(metadata, indent=2) + "\n"
    )
    # Reuse this gate's real artifact: no second codegen/compiler run in the jail.
    # CI builds the engine and installs the Python packages before entering this gate.
    jailed_document = copy.deepcopy(document)
    jailed_document["strategies"][0].pop("source")
    jailed_document["strategies"][0]["artifact"] = artifact["plugin"]
    jailed_document["execution"]["workers"] = 2
    jailed_spec = checked_path(directory / "jailed-study.json")
    jailed_spec.write_text(json.dumps(jailed_document), encoding="utf-8")
    jailed_script = checked_path(ROOT / "tests/test_jailed_profile_e2e.py")
    jailed = subprocess.run(
        [
            sys.executable,
            str(jailed_script),
            "--native",
            str(args.native),
            "--probe",
            str(args.probe),
            "--harness",
            str(args.harness),
            "--study",
            str(jailed_spec),
            "--output",
            str(checked_path(directory / "jailed-profile")),
        ],
        check=False,
    )
    require(jailed.returncode == 0, "real jailed-profile gate failed")


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--oracle-probe":
        raise SystemExit(oracle_probe())
    main()
