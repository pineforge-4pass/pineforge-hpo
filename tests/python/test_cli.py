from __future__ import annotations

import contextlib
import csv
import dataclasses
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import signal
import subprocess
import struct
import sys
import tempfile
import threading
import unittest
from unittest import mock

from native_run_mock import native_completion

from pineforge_hpo.artifact import StrategyArtifact
from pineforge_hpo import __version__
from pineforge_hpo.error import failure_document
from pineforge_hpo.cli import (
    CliError,
    _artifact_input_metadata,
    _enum_ordinals_needed,
    _precompiled_artifact,
    _parser,
    _native_command,
    _plugin_option_values,
    _resolve_engine_root,
    _same_scalar,
    _validate_manifest_inputs,
    main,
)
from pineforge_hpo.study_spec import StudySpec, StudySpecError, load_study_spec

# Stands in for the native runner: it does what RUNNER_DOES says, prints the options it
# was given and the stop signals it heard, and exits with `end`. The signals to the
# command come from here too, once the handlers stand. When the command is gone, it
# waits for no signal any longer.
_RUNNER = f"""#!{sys.executable}
import json, os, signal, sys, time
from signal import SIGINT, SIGKILL, SIGTERM

command = int(os.environ["COMMAND_PID"])
heard = []
end = 0
for number in (SIGINT, SIGTERM):
    signal.signal(number, lambda number, _: heard.append(number))

def send(number):
    if os.getppid() == command:
        os.kill(command, number)

def hear(count):
    while len(heard) < count and os.getppid() == command:
        time.sleep(0.01)

options = sys.argv[1:]
os.write(int(options[options.index("--progress-fd") + 1]), b"started\\n")
exec(os.environ["RUNNER_DOES"])
print(json.dumps({{"options": options, "heard": heard}}))
print("a message", file=sys.stderr)
sys.exit(end)
"""

# A program that was started in the background may have been told to ignore SIGINT, so
# this one says what it does with it.
_COMMAND_LINE = """
import os, signal
from pineforge_hpo import cli

os.environ["COMMAND_PID"] = str(os.getpid())
signal.signal(signal.SIGINT, signal.{sigint})
cli._ONE_STOP_SECONDS = {one_stop_seconds}
raise SystemExit(cli.main())
"""


class CliTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.root = Path(self.temporary.name)
        engine_header = self.root / "include" / "pineforge" / "pineforge.h"
        engine_header.parent.mkdir(parents=True)
        engine_header.write_text("/* test engine */\n", encoding="utf-8")
        self.source = self.root / "strategy.pine"
        self.source.write_text("//@version=6\nstrategy('test')\n", encoding="utf-8")
        self.data = self.root / "bars.csv"
        self.data.write_text(
            "timestamp,open,high,low,close,volume\n1,1,1,1,1,1\n",
            encoding="utf-8",
        )
        self.native = self.root / "pineforge-hpo-native"
        self.native.write_text("", encoding="utf-8")
        self.native.chmod(0o755)
        self.study_path = self.root / "study.json"
        self._write_study()

    def tearDown(self) -> None:
        self.temporary.cleanup()

    def test_symbol_feeds_path_and_inline_native_interface(self) -> None:
        for source in (
            "feeds/index.json",
            {
                "symbols": {
                    "BINANCE:ETHUSDT": {
                        "feeds": {"240": "eth.csv", "1D": "eth-daily.csv"}
                    }
                }
            },
            {
                "symbols": {
                    f"E{index}": {"syminfo": {"currency": "α" * 256}}
                    for index in range(256)
                }
            },
        ):
            self._write_study(symbol_feeds=source)
            study = load_study_spec(self.study_path)
            command = _native_command(
                study,
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )
            if isinstance(source, str):
                self.assertEqual(study.symbol_feeds, (self.root / source).resolve())
                self.assertEqual(
                    command[command.index("--symbol-feeds") + 1],
                    str((self.root / source).resolve()),
                )
            else:
                self.assertEqual(
                    command[command.index("--symbol-feeds-spec") + 1],
                    str(self.study_path.resolve()),
                )
                self.assertLess(max(map(len, command)), 4096)

    def test_input_symbol_search_dimension_is_refused(self) -> None:
        study = load_study_spec(self.study_path)
        for definition in ({"type": "string", "kind": "symbol"}, {"type": "symbol"}):
            with self.assertRaisesRegex(CliError, "input.symbol.*refused.*D7"):
                _validate_manifest_inputs(
                    study,
                    [
                        {"title": "Length", **definition},
                        {"title": "Threshold", "type": "float"},
                        {"title": "Enabled", "type": "bool"},
                    ],
                    input_kinds_emitted=True,
                )

    def test_fixed_input_symbol_is_allowed(self) -> None:
        self._write_study()
        study = load_study_spec(self.study_path)
        study.strategy.fixed_inputs["Other"] = "BINANCE:ETHUSDT"
        _validate_manifest_inputs(
            study,
            [
                {"title": "Length", "type": "int"},
                {"title": "Threshold", "type": "float"},
                {"title": "Enabled", "type": "bool"},
                {"title": "Other", "type": "string", "kind": "symbol"},
            ],
        )

    def test_ambiguous_string_input_metadata_fails_closed(self) -> None:
        study = load_study_spec(self.study_path)
        inputs = [
            {"title": "Length", "type": "string"},
            {"title": "Threshold", "type": "float"},
            {"title": "Enabled", "type": "bool"},
        ]
        for version in (None, "unknown", "1.0.0", "1.2.0", "invalid"):
            with self.assertRaisesRegex(CliError, "cannot rule out input.symbol.*D7"):
                _validate_manifest_inputs(study, inputs, codegen_version=version)
        document = json.loads(self.study_path.read_text())
        document["strategies"][0]["search_space"]["Length"] = {
            "kind": "categorical",
            "choices": ["fast", "slow"],
        }
        self.study_path.write_text(json.dumps(document))
        study = load_study_spec(self.study_path)
        with self.assertRaisesRegex(
            CliError,
            "manifest not stamped kind-capable.*rebuild the artifact.*codegen version unknown",
        ):
            _validate_manifest_inputs(study, inputs)
        _validate_manifest_inputs(study, inputs, input_kinds_emitted=True)
        inputs.append({"title": "Unrelated", "type": "int", "kind": "symbol"})
        for kind in (None, 42, "symbol", "string"):
            inputs[-1]["kind"] = kind
            with self.assertRaisesRegex(CliError, "manifest not stamped kind-capable"):
                _validate_manifest_inputs(study, inputs, codegen_version="unknown")
        inputs[0]["kind"] = "string"
        with self.assertRaisesRegex(CliError, "manifest not stamped kind-capable"):
            _validate_manifest_inputs(study, inputs)
        _validate_manifest_inputs(study, inputs, input_kinds_emitted=True)
        for kind in ("unknown", [], {}):
            inputs[0]["kind"] = kind
            with self.assertRaisesRegex(CliError, "cannot rule out input.symbol.*D7"):
                _validate_manifest_inputs(
                    study, inputs, codegen_version="1.2.0", input_kinds_emitted=True
                )

    def test_source_enum_and_unrelated_duplicates_are_not_symbols(self) -> None:
        document = json.loads(self.study_path.read_text())
        document["strategies"][0]["search_space"]["Length"] = {
            "kind": "categorical",
            "choices": ["close", "open", "hl2"],
        }
        self.study_path.write_text(json.dumps(document))
        study = load_study_spec(self.study_path)
        inputs = [
            {"title": "Length", "type": "source"},
            {"title": "Threshold", "type": "float"},
            {"title": "Enabled", "type": "bool"},
            {"title": "Unused", "type": "string"},
            {"title": "Unused", "type": "string"},
        ]
        _validate_manifest_inputs(study, inputs, codegen_version="unknown")
        inputs[0]["type"] = "enum"
        _validate_manifest_inputs(study, inputs)
        inputs.append(dict(inputs[0]))
        with self.assertRaisesRegex(CliError, "duplicate title 'Length'"):
            _validate_manifest_inputs(study, inputs)

    def test_manifest_ignores_unrequested_empty_titles(self) -> None:
        study = load_study_spec(self.study_path)
        study.strategy.search_space.pop("Length")
        study.strategy.fixed_inputs.clear()
        parameter = study.strategy.search_space["Threshold"]
        threshold = {
            "title": "Threshold",
            "type": "float",
            "min": parameter.low,
            "max": parameter.high,
        }
        for empty_titles in (1, 2):
            with self.subTest(empty_titles=empty_titles):
                inputs = [{"title": "", "type": "int"} for _ in range(empty_titles)] + [
                    threshold
                ]
                _validate_manifest_inputs(study, inputs)

        threshold["max"] = parameter.low
        with self.assertRaisesRegex(CliError, "above the Pine input maximum"):
            _validate_manifest_inputs(study, inputs)

    def test_manifest_refuses_requested_empty_titles(self) -> None:
        for setting in ("fixed_inputs", "search_space"):
            with self.subTest(setting=setting):
                study = load_study_spec(self.study_path)
                integer = study.strategy.search_space.pop("Length")
                study.strategy.fixed_inputs.clear()
                threshold = study.strategy.search_space["Threshold"]
                inputs = [
                    {"title": "", "type": "int"},
                    {
                        "title": "Threshold",
                        "type": "float",
                        "min": threshold.low,
                        "max": threshold.high,
                    },
                ]
                requested = getattr(study.strategy, setting)
                requested[inputs[0]["title"]] = (
                    integer if setting == "search_space" else integer.low
                )
                with self.assertRaisesRegex(CliError, "invalid title") as caught:
                    _validate_manifest_inputs(study, inputs)
                self.assertEqual(caught.exception.code, "hpo_study_spec_invalid")
                self.assertEqual(
                    caught.exception.failure_args, {"reason": "artifact_metadata"}
                )

    def test_manifest_refuses_non_string_and_missing_titles(self) -> None:
        study = load_study_spec(self.study_path)
        for invalid in ({"title": 5, "type": "int"}, {"type": "int"}):
            with self.subTest(manifest=invalid):
                with self.assertRaisesRegex(CliError, "invalid title") as caught:
                    _validate_manifest_inputs(
                        study, [invalid, *self._artifact().inputs]
                    )
                self.assertEqual(caught.exception.code, "hpo_study_spec_invalid")
                self.assertEqual(
                    caught.exception.failure_args, {"reason": "artifact_metadata"}
                )

    def _write_single_input_study(self, name: str, choices: list[object]) -> StudySpec:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        strategy = document["strategies"][0]
        strategy["fixed_inputs"] = {}
        strategy["search_space"] = {name: {"kind": "categorical", "choices": choices}}
        self.study_path.write_text(json.dumps(document), encoding="utf-8")
        return load_study_spec(self.study_path)

    def test_enum_subset_choice_follows_the_declared_ordinals(self) -> None:
        # enum Side {neutral, long, short} with options [Side.long, Side.short]:
        # a choice is the member's declaration index, so 1 and 2 are the valid
        # ordinals while 0 and 3 are not. Validating against 0..len(options)-1
        # instead would accept 0 and refuse 2.
        options = ["Side.long", "Side.short"]
        ordinals = ("1", "2")
        for choice in (1, 2):
            study = self._write_single_input_study("Side", [choice])
            _validate_manifest_inputs(
                study,
                [{"title": "Side", "type": "enum", "options": options}],
                option_values={"Side": ordinals},
            )
        for choice in (0, 3):
            study = self._write_single_input_study("Side", [choice])
            with self.assertRaisesRegex(
                CliError,
                r"search_space\.Side\.choices\[0\] is not one of the Pine input options",
            ):
                _validate_manifest_inputs(
                    study,
                    [{"title": "Side", "type": "enum", "options": options}],
                    option_values={"Side": ordinals},
                )

    def test_enum_full_listing_choice_follows_the_declared_ordinals(self) -> None:
        options = ["Side.long", "Side.short"]
        ordinals = ("0", "1")
        for choice in (0, 1):
            study = self._write_single_input_study("Side", [choice])
            _validate_manifest_inputs(
                study,
                [{"title": "Side", "type": "enum", "options": options}],
                option_values={"Side": ordinals},
            )
        for choice in (2, -1):
            study = self._write_single_input_study("Side", [choice])
            with self.assertRaisesRegex(
                CliError,
                r"search_space\.Side\.choices\[0\] is not one of the Pine input options",
            ):
                _validate_manifest_inputs(
                    study,
                    [{"title": "Side", "type": "enum", "options": options}],
                    option_values={"Side": ordinals},
                )

    def test_enum_tag_choice_is_accepted_and_reaches_argv(self) -> None:
        # A manifest tag is a valid choice: the generic options-membership rule
        # of 0.13.x, which needs no settings receipt, is restored, and the tag
        # reaches the native runner unchanged.
        options = ["Side.long", "Side.short"]
        manifest = {"title": "Side", "type": "enum", "options": options}
        study = self._write_single_input_study("Side", ["Side.long"])
        _validate_manifest_inputs(study, [manifest], option_values={"Side": ("0", "1")})
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        first = command.index("--categorical-choice")
        self.assertEqual(
            command[first : first + 3], ["--categorical-choice", "Side", "Side.long"]
        )

    def test_enum_string_choice_outside_the_options_is_refused(self) -> None:
        # A string is a tag only when it is exactly one of the manifest options,
        # so a bare member name, a wrong-case tag and a foreign tag are refused
        # with the named setting error, which names the input.
        options = ["Side.long", "Side.short"]
        manifest = {"title": "Side", "type": "enum", "options": options}
        for choice in ("long", "side.long", "Side.flat"):
            with self.subTest(choice=choice):
                study = self._write_single_input_study("Side", [choice])
                with self.assertRaises(CliError) as caught:
                    _validate_manifest_inputs(
                        study, [manifest], option_values={"Side": ("0", "1")}
                    )
                self.assertEqual(caught.exception.code, "setting_rejected")
                self.assertEqual(
                    caught.exception.failure_args,
                    {
                        "entrypoint": "strategy_set_input",
                        "reason": "invalid_input_option",
                        "input": "Side",
                    },
                )
                self.assertIn(
                    "search_space.Side.choices[0] is not one of the Pine input options",
                    str(caught.exception),
                )

    def test_enum_boolean_choice_is_refused(self) -> None:
        # The choice is refused only by the boolean exclusion in the ordinal
        # test: `isinstance(True, int)` holds. The receipt lists the bool's
        # stringified form, "True", so a rule that dropped that exclusion would
        # accept the choice and turn this test red, and "1" is the ordinal the
        # bool would be accepted as by a rule that coerced it to an int.
        study = self._write_single_input_study("Side", [True])
        with self.assertRaisesRegex(
            CliError,
            r"search_space\.Side\.choices\[0\] is not one of the Pine input options",
        ):
            _validate_manifest_inputs(
                study,
                [
                    {
                        "title": "Side",
                        "type": "enum",
                        "options": ["Side.long", "Side.short"],
                    }
                ],
                option_values={"Side": ("1", "True")},
            )

    def test_enum_float_choice_is_refused(self) -> None:
        # 2.0 is refused only because the ordinal test requires an int, even
        # though it equals the ordinal 2 numerically. The receipt lists "2.0",
        # the float's stringified form, so a rule that dropped the integer test
        # would accept the choice and turn this test red, and "2" is the ordinal
        # a rule that coerced the choice to an int would accept.
        study = self._write_single_input_study("Side", [2.0])
        with self.assertRaisesRegex(
            CliError,
            r"search_space\.Side\.choices\[0\] is not one of the Pine input options",
        ):
            _validate_manifest_inputs(
                study,
                [
                    {
                        "title": "Side",
                        "type": "enum",
                        "options": ["Side.long", "Side.short"],
                    }
                ],
                option_values={"Side": ("2", "2.0")},
            )

    def test_non_enum_option_membership_is_unchanged(self) -> None:
        options = ["fast", "slow"]
        manifest = {"title": "Mode", "type": "string", "options": options}
        for choice in ("fast", "slow"):
            study = self._write_single_input_study("Mode", [choice])
            _validate_manifest_inputs(study, [manifest], input_kinds_emitted=True)
        study = self._write_single_input_study("Mode", ["triple"])
        with self.assertRaisesRegex(
            CliError,
            r"search_space\.Mode\.choices\[0\] is not one of the Pine input options",
        ):
            _validate_manifest_inputs(study, [manifest], input_kinds_emitted=True)

    def _validate_option_value(
        self, value: object, manifest: dict[str, object], *, route: str
    ) -> None:
        name = manifest["title"]
        if route == "fixed":
            study = self._write_single_input_study("Length", [1])
            study.strategy.fixed_inputs[name] = value
            inputs = [{"title": "Length", "type": "int"}, manifest]
        else:
            study = self._write_single_input_study(name, [value])
            inputs = [manifest]
        _validate_manifest_inputs(study, inputs, input_kinds_emitted=True)

    def test_float_integer_options_accept_fixed_default(self) -> None:
        # RED on base for 1.0: float typing passes, but no int option has its type.
        # GREEN on base for 1: float typing allows ints and the option matches exactly.
        manifest = {
            "title": "Probe value",
            "type": "float",
            "default": 1.0,
            "options": [1, 2, 3],
        }
        for value in (manifest["default"], 1):
            with self.subTest(value=value, value_type=type(value)):
                self.assertIsNone(
                    self._validate_option_value(value, manifest, route="fixed")
                )

    def test_float_integer_options_accept_integer_categorical_choices(self) -> None:
        # GREEN on base: float inputs allow int choices, which match the int options.
        manifest = {
            "title": "Probe value",
            "type": "float",
            "default": 1.0,
            "options": [1, 2, 3],
        }
        study = self._write_single_input_study("Probe value", [1, 2, 3])
        self.assertIsNone(_validate_manifest_inputs(study, [manifest]))

    def test_float_integer_options_accept_float_categorical_choices(self) -> None:
        # RED on base: equal float choices fail the exact-type comparison with ints.
        manifest = {
            "title": "Probe value",
            "type": "float",
            "default": 1.0,
            "options": [1, 2, 3],
        }
        study = self._write_single_input_study("Probe value", [1.0, 2.0, 3.0])
        self.assertIsNone(_validate_manifest_inputs(study, [manifest]))

    def test_float_fractional_options_accept_equal_value(self) -> None:
        # GREEN on base: 1.5 has both the same float type and value as its option.
        manifest = {
            "title": "Probe value",
            "type": "float",
            "options": [1.5, 2.5],
        }
        for route in ("fixed", "categorical"):
            with self.subTest(route=route):
                self.assertIsNone(
                    self._validate_option_value(1.5, manifest, route=route)
                )

    def test_float_integer_options_refuse_unequal_values(self) -> None:
        # GREEN on base: none of these values equals an offered option.
        manifest = {
            "title": "Probe value",
            "type": "float",
            "options": [1, 2, 3],
        }
        for value in (4, 4.0, 1.5):
            for route in ("fixed", "categorical"):
                with self.subTest(value=value, value_type=type(value), route=route):
                    with self.assertRaises(CliError) as caught:
                        self._validate_option_value(value, manifest, route=route)
                    self.assertEqual(caught.exception.code, "setting_rejected")
                    self.assertEqual(
                        caught.exception.failure_args,
                        {
                            "entrypoint": "strategy_set_input",
                            "reason": "invalid_input_option",
                            "input": "Probe value",
                        },
                    )

    def test_integer_input_with_float_written_options_accepts_equal_value(self) -> None:
        # Numeric options compare by value, so an int input whose options are written
        # as floats accepts the equal int; the old exact-type rule refused it.
        # TradingView itself refuses this form, so a real manifest never carries it;
        # the row pins hpo's value-equality rule so it cannot change silently.
        # The refusals for 3 and 1.0 are unchanged: membership and the integer type.
        manifest = {
            "title": "Probe value",
            "type": "int",
            "default": 1,
            "options": [1.0, 2.0],
        }
        for route in ("fixed", "categorical"):
            with self.subTest(value=1, value_type=int, route=route):
                self.assertIsNone(self._validate_option_value(1, manifest, route=route))
            for value, reason in (
                (3, "invalid_input_option"),
                (1.0, "expected_integer"),
            ):
                with self.subTest(value=value, value_type=type(value), route=route):
                    with self.assertRaises(CliError) as caught:
                        self._validate_option_value(value, manifest, route=route)
                    self.assertEqual(caught.exception.code, "setting_rejected")
                    self.assertEqual(
                        caught.exception.failure_args,
                        {
                            "entrypoint": "strategy_set_input",
                            "reason": reason,
                            "input": "Probe value",
                        },
                    )

    def test_integer_options_keep_integer_type_check(self) -> None:
        # GREEN on base: the int-type check refuses 1.0 before option membership.
        manifest = {
            "title": "Probe value",
            "type": "int",
            "options": [1, 2, 3],
        }
        for route in ("fixed", "categorical"):
            with self.subTest(route=route):
                with self.assertRaises(CliError) as caught:
                    self._validate_option_value(1.0, manifest, route=route)
                self.assertEqual(caught.exception.code, "setting_rejected")
                self.assertEqual(
                    caught.exception.failure_args,
                    {
                        "entrypoint": "strategy_set_input",
                        "reason": "expected_integer",
                        "input": "Probe value",
                    },
                )

    def test_option_membership_never_equates_booleans_and_numbers(self) -> None:
        # GREEN on base: exact types distinguish True/1 in both directions.
        # Each value passes input typing, so membership itself must refuse it.
        for input_type, value, option in (
            ("bool", True, 1),
            ("int", 1, True),
            ("float", 1.0, True),
        ):
            manifest = {
                "title": "Probe value",
                "type": input_type,
                "options": [option],
            }
            for route in ("fixed", "categorical"):
                with self.subTest(input_type=input_type, route=route):
                    with self.assertRaises(CliError) as caught:
                        self._validate_option_value(value, manifest, route=route)
                    self.assertEqual(caught.exception.code, "setting_rejected")
                    self.assertEqual(
                        caught.exception.failure_args,
                        {
                            "entrypoint": "strategy_set_input",
                            "reason": "invalid_input_option",
                            "input": "Probe value",
                        },
                    )

    def test_boolean_options_accept_boolean_values(self) -> None:
        # GREEN on base: matching bool options retain exact type/value equality.
        manifest = {
            "title": "Probe value",
            "type": "bool",
            "options": [True, False],
        }
        for value in (True, False):
            for route in ("fixed", "categorical"):
                with self.subTest(value=value, route=route):
                    self.assertIsNone(
                        self._validate_option_value(value, manifest, route=route)
                    )

    def test_string_options_refuse_numeric_values(self) -> None:
        # GREEN on base: the string-type check refuses numbers before membership.
        manifest = {
            "title": "Probe value",
            "type": "string",
            "options": ["1", "2"],
        }
        for route in ("fixed", "categorical"):
            with self.subTest(route=route):
                with self.assertRaises(CliError) as caught:
                    self._validate_option_value(1, manifest, route=route)
                self.assertEqual(caught.exception.code, "setting_rejected")
                self.assertEqual(
                    caught.exception.failure_args,
                    {
                        "entrypoint": "strategy_set_input",
                        "reason": "unparseable_value",
                        "input": "Probe value",
                    },
                )

    def test_numeric_option_equality_requires_finite_values(self) -> None:
        # RED on base for equal infinities: the old helper compares only type/value.
        # GREEN on base for NaN and finite controls, including arbitrary-size ints.
        for value in (float("inf"), float("-inf"), float("nan")):
            with self.subTest(value=value):
                self.assertFalse(_same_scalar(value, value))
        for value in (0, -7, 2.5, 10**400):
            with self.subTest(value=value):
                self.assertTrue(_same_scalar(value, value))
        self.assertFalse(_same_scalar(2**53 + 1, float(2**53)))

    def test_enum_ordinal_reaches_native_argv_unchanged(self) -> None:
        study = self._write_single_input_study("Side", [0, 1])
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        first = command.index("--categorical-int-choice")
        self.assertEqual(
            command[first : first + 3], ["--categorical-int-choice", "Side", "0"]
        )
        second = command.index("--categorical-int-choice", first + 1)
        self.assertEqual(
            command[second : second + 3], ["--categorical-int-choice", "Side", "1"]
        )

    def test_enum_without_a_readable_receipt_fails_closed(self) -> None:
        # The option positions equal the declaration indices only for a fully
        # listed enum, so with no receipt to read the ordinals from there is
        # nothing to check a choice against and every choice is refused.
        manifest = {
            "title": "Side",
            "type": "enum",
            "options": ["Side.long", "Side.short"],
        }
        for choice in (0, 1, 2):
            with self.subTest(choice=choice):
                study = self._write_single_input_study("Side", [choice])
                with self.assertRaisesRegex(
                    CliError,
                    r"search_space\.Side\.choices\[0\]: the enum ordinals for "
                    r"input 'Side' cannot be read from the strategy's settings "
                    r"receipt; rebuild the strategy with codegen >= 1\.4\.0",
                ) as caught:
                    _validate_manifest_inputs(study, [manifest])
                self.assertEqual(caught.exception.code, "hpo_study_spec_invalid")
                self.assertEqual(
                    caught.exception.failure_args, {"reason": "artifact_metadata"}
                )
        # A receipt that does not list this input is no receipt for it.
        for choice in (1, 2):
            with self.subTest(unlisted=choice):
                study = self._write_single_input_study("Side", [choice])
                with self.assertRaisesRegex(
                    CliError, "the enum ordinals for input 'Side' cannot be read"
                ):
                    _validate_manifest_inputs(
                        study, [manifest], option_values={"Other": ("1", "2")}
                    )

    @mock.patch("pineforge_hpo.cli._plugin_option_values")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_enum_tag_choice_needs_no_settings_receipt(
        self, builder_type: mock.Mock, read_ordinals: mock.Mock
    ) -> None:
        # A tag is checked against the manifest options alone, so a study whose
        # enum choices are all tags never loads the plugin: the loader is a
        # recorder that fails the test if it is called at all.
        from pineforge_hpo.cli import prepare_run

        read_ordinals.side_effect = AssertionError("plugin loaded for a tag")
        builder_type.return_value.build.return_value = dataclasses.replace(
            self._artifact(),
            inputs=(
                {
                    "title": "Side",
                    "type": "enum",
                    "options": ["Side.long", "Side.short"],
                },
            ),
        )
        study = self._write_single_input_study("Side", ["Side.long"])
        command, _ = prepare_run(study.spec_path, self.root, native=self.native)
        read_ordinals.assert_not_called()
        first = command.index("--categorical-choice")
        self.assertEqual(
            command[first : first + 3], ["--categorical-choice", "Side", "Side.long"]
        )

    def test_enum_non_contiguous_ordinals_accept_only_the_declared_ones(self) -> None:
        # enum Side {neutral, long, short} with options [Side.neutral,
        # Side.short]: the declared ordinals are 0 and 2, so the value 1 falls
        # in the gap no option names.
        manifest = {
            "title": "Side",
            "type": "enum",
            "options": ["Side.neutral", "Side.short"],
        }
        for choice in (0, 2):
            study = self._write_single_input_study("Side", [choice])
            _validate_manifest_inputs(
                study, [manifest], option_values={"Side": ("0", "2")}
            )
        study = self._write_single_input_study("Side", [1])
        with self.assertRaisesRegex(
            CliError,
            r"search_space\.Side\.choices\[0\] is not one of the Pine input options",
        ):
            _validate_manifest_inputs(
                study, [manifest], option_values={"Side": ("0", "2")}
            )

    def test_plugin_option_values_rejects_a_file_that_is_not_a_library(self) -> None:
        # A plain text file is not a loadable library, so the load fails and no
        # ordinals are read.
        text = self.root / "not-a-plugin.txt"
        text.write_text("not a shared library\n", encoding="utf-8")
        self.assertIsNone(_plugin_option_values(text))

    @mock.patch("pineforge_hpo.cli._plugin_option_values")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_prepare_run_reads_enum_ordinals_only_for_enum_dimensions(
        self, builder_type: mock.Mock, read_ordinals: mock.Mock
    ) -> None:
        from pineforge_hpo.cli import prepare_run

        enum_artifact = dataclasses.replace(
            self._artifact(),
            inputs=(
                {
                    "title": "Side",
                    "type": "enum",
                    "options": ["Side.long", "Side.short"],
                },
            ),
        )
        builder_type.return_value.build.return_value = enum_artifact
        study = self._write_single_input_study("Side", [1])

        read_ordinals.return_value = {"Side": ("1", "2")}
        command, _ = prepare_run(study.spec_path, self.root, native=self.native)
        read_ordinals.assert_called_once_with(enum_artifact.plugin_path)
        first = command.index("--categorical-int-choice")
        self.assertEqual(command[first + 1 : first + 3], ["Side", "1"])

        # The patched ordinals are the ones the choice is checked against.
        read_ordinals.reset_mock()
        read_ordinals.return_value = {"Side": ("0",)}
        with self.assertRaisesRegex(
            CliError,
            r"search_space\.Side\.choices\[0\] is not one of the Pine input options",
        ):
            prepare_run(study.spec_path, self.root, native=self.native)
        read_ordinals.assert_called_once_with(enum_artifact.plugin_path)

        # A study whose dimensions are not enums never loads the plugin.
        read_ordinals.reset_mock()
        builder_type.return_value.build.return_value = self._artifact()
        self._write_study()
        prepare_run(self.study_path, self.root, native=self.native)
        read_ordinals.assert_not_called()

    def test_enum_ordinals_gate_admits_only_an_enum_with_options(self) -> None:
        # The loader is worth its in-process load only for a categorical search
        # dimension whose manifest entry is an enum with an `options` list and
        # whose choices include an ordinal. Each False case below is not that
        # shape, so widening the gate to any categorical dimension, or to any
        # enum dimension including a tag-only one, turns it red. The last case
        # has no categorical dimension, so it turns red instead if the gate
        # drops the search-space scan and keys on the manifest alone: its inputs
        # carry an enum with options that no dimension asks for.
        enum = {
            "title": "Side",
            "type": "enum",
            "options": ["Side.long", "Side.short"],
        }
        study = self._write_single_input_study("Side", [1])
        self.assertIs(_enum_ordinals_needed(study, [enum]), True)
        tagged = self._write_single_input_study("Side", ["Side.long", "Side.short"])
        self.assertIs(_enum_ordinals_needed(tagged, [enum]), False)
        self.assertIs(
            _enum_ordinals_needed(study, [{"title": "Side", "type": "enum"}]), False
        )
        string = self._write_single_input_study("Mode", ["fast", "slow"])
        self.assertIs(
            _enum_ordinals_needed(
                string,
                [{"title": "Mode", "type": "string", "options": ["fast", "slow"]}],
            ),
            False,
        )
        source = self._write_single_input_study("Source", ["close", "open"])
        self.assertIs(
            _enum_ordinals_needed(source, [{"title": "Source", "type": "source"}]),
            False,
        )
        boolean = self._write_single_input_study("Enabled", [0, 1])
        self.assertIs(
            _enum_ordinals_needed(boolean, [{"title": "Enabled", "type": "bool"}]),
            False,
        )
        self._write_study()
        numeric = load_study_spec(self.study_path)
        self.assertIs(_enum_ordinals_needed(numeric, [enum]), False)

    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_prepare_run_refuses_an_enum_study_when_the_plugin_cannot_be_loaded(
        self, builder_type: mock.Mock
    ) -> None:
        # The loader is not patched here: the artifact's plugin path is a text
        # file, so the real load fails, no ordinals are read, and every choice
        # is refused before a trial — 0 and 1 included, which the deleted
        # position-based fallback accepted. A rule that guessed the ordinals
        # from the manifest instead of failing closed would accept them and turn
        # this test red.
        from pineforge_hpo.cli import prepare_run

        plugin = self.root / "not-a-plugin.txt"
        plugin.write_text("not a shared library\n", encoding="utf-8")
        builder_type.return_value.build.return_value = dataclasses.replace(
            self._artifact(),
            plugin_path=plugin,
            inputs=(
                {
                    "title": "Side",
                    "type": "enum",
                    "options": ["Side.long", "Side.short"],
                },
            ),
        )
        for choice in (0, 1, 2):
            with self.subTest(choice=choice):
                study = self._write_single_input_study("Side", [choice])
                with self.assertRaises(CliError) as caught:
                    prepare_run(study.spec_path, self.root, native=self.native)
                self.assertIn(
                    "the enum ordinals for input 'Side' cannot be read",
                    str(caught.exception),
                )
                self.assertEqual(caught.exception.code, "hpo_study_spec_invalid")
                self.assertEqual(
                    caught.exception.failure_args, {"reason": "artifact_metadata"}
                )

    def test_input_metadata_capability_marker_and_malformed_identity(self) -> None:
        manifest = self.root / "manifest.json"
        for identity in (None, [], {"codegen": []}):
            manifest.write_text(
                json.dumps({"input_kind_schema": 1, "request_identity": identity})
            )
            self.assertEqual(_artifact_input_metadata(manifest), (None, True))
        for marker in (True, "1", 2):
            manifest.write_text(json.dumps({"input_kind_schema": marker}))
            self.assertEqual(_artifact_input_metadata(manifest), (None, False))
        for version in (
            "1",
            "1.0",
            "1.0.9",
            "v1.0.0",
            "1.1rc1",
            "1.1.0-rc.1",
            "1.1.0rc1",
            "1.1.0.dev1",
        ):
            manifest.write_text(
                json.dumps(
                    {
                        "input_kind_schema": 1,
                        "request_identity": {"codegen": {"version": version}},
                    }
                )
            )
            with self.assertRaisesRegex(CliError, "contradicts recorded codegen"):
                _artifact_input_metadata(manifest)

    def test_precompiled_marker_cross_checks_provenance(self) -> None:
        plugin = self.root / "plugin.so"
        plugin.write_bytes(b"fixture plugin bytes")
        manifest = {
            "schema_version": 1,
            "inputs": [],
            "input_kind_schema": 1,
            "plugin_sha256": hashlib.sha256(plugin.read_bytes()).hexdigest(),
            "artifact_key": "a" * 64,
            "request_identity": {"codegen": {"version": "1.1.0"}},
        }
        (self.root / "manifest.json").write_text(json.dumps(manifest))
        provenance = self.root / "provenance.json"
        provenance.write_text(json.dumps(manifest))
        _precompiled_artifact(plugin)
        for field, value in (
            ("input_kind_schema", True),
            ("input_kind_schema", None),
            ("artifact_key", "b" * 64),
            ("plugin_sha256", "b" * 64),
            ("request_identity", {"codegen": {"version": "1.0.9"}}),
        ):
            provenance.write_text(json.dumps({**manifest, field: value}))
            with self.assertRaisesRegex(CliError, "disagrees with provenance"):
                _precompiled_artifact(plugin)

    def test_version_comes_from_package_metadata(self) -> None:
        output = io.StringIO()
        with (
            contextlib.redirect_stdout(output),
            self.assertRaises(SystemExit) as caught,
        ):
            _parser().parse_args(["--version"])
        self.assertEqual(caught.exception.code, 0)
        self.assertEqual(output.getvalue().strip(), f"pineforge-hpo {__version__}")

    def test_engine_resolution_prefers_pinned_submodule(self) -> None:
        repository = self.root / "repository"
        submodule = repository / "external" / "pineforge-engine"
        sibling = repository.parent / "pineforge-engine"
        for engine in (submodule, sibling):
            header = engine / "include" / "pineforge" / "pineforge.h"
            header.parent.mkdir(parents=True)
            header.write_text("/* test engine */\n", encoding="utf-8")

        with (
            mock.patch("pineforge_hpo.cli._repository_root", return_value=repository),
            mock.patch.dict(os.environ, {}, clear=True),
        ):
            self.assertEqual(_resolve_engine_root(None), submodule.resolve())

    def _write_study(self, **updates: object) -> None:
        document: dict[str, object] = {
            "schema_version": 1,
            "mode": "single_strategy",
            "strategies": [
                {
                    "id": "test",
                    "source": "strategy.pine",
                    "datasets": ["bars"],
                    "fixed_inputs": {"Enabled": True},
                    "strategy_overrides": {"initial_capital": 10000},
                    "search_space": {
                        "Length": {"kind": "integer", "low": 2, "high": 4, "step": 1},
                        "Threshold": {
                            "kind": "real",
                            "low": 0.5,
                            "high": 1.0,
                            "step": 0.5,
                        },
                    },
                }
            ],
            "datasets": [
                {
                    "id": "bars",
                    "ohlcv": "bars.csv",
                    "input_tf": "1",
                    "script_tf": "1",
                    "chart_timezone": "UTC",
                }
            ],
            "objective": {
                "kind": "expression",
                "direction": "maximize",
                "expression": "metrics.all.net_profit - metrics.equity.max_equity_drawdown",
                "constraints": ["metrics.all.num_trades >= 1"],
            },
            "sampler": {"kind": "grid", "seed": 7, "trials": 6},
            "execution": {"workers": 2, "isolation": "threads"},
        }
        document.update(updates)
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

    def _artifact(self) -> StrategyArtifact:
        return StrategyArtifact(
            artifact_key="a" * 64,
            request_key="b" * 64,
            plugin_path=self.root / "strategy.dylib",
            generated_cpp_path=self.root / "strategy.cpp",
            manifest_path=self.root / "manifest.json",
            provenance_path=self.root / "provenance.json",
            cache_hit=False,
            inputs=(
                {"title": "Length", "type": "int"},
                {"title": "Threshold", "type": "float"},
                {"title": "Enabled", "type": "bool"},
            ),
            strategy_params={},
        )

    def _precompiled_run_artifact(self) -> dict[str, object]:
        plugin = self.root / "strategy.dylib"
        plugin.write_bytes(b"plugin")
        manifest = self.root / "manifest.json"
        manifest.write_text(
            json.dumps(
                {
                    "schema_version": 1,
                    "artifact_key": "a" * 64,
                    "request_key": "b" * 64,
                    "plugin_sha256": hashlib.sha256(b"plugin").hexdigest(),
                    "inputs": list(self._artifact().inputs),
                }
            ),
            encoding="utf-8",
        )
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        strategy = document["strategies"][0]
        strategy.pop("source")
        strategy["artifact"] = plugin.name
        self.study_path.write_text(json.dumps(document), encoding="utf-8")
        return {
            "artifact_key": "a" * 64,
            "request_key": "b" * 64,
            "plugin": str(plugin.resolve()),
            "generated_cpp": None,
            "manifest": str(manifest.resolve()),
            "provenance": None,
            "cache_hit": True,
        }

    def test_native_command_maps_study_contract(self) -> None:
        study = load_study_spec(self.study_path, require_files=True)
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        self.assertEqual(command[:2], [str(self.native), "run"])
        self.assertEqual(command[4:6], ["--ohlcv", str(self.data.resolve())])
        self.assertNotIn("--ohlcv-bin", command)
        self.assertIn("--int-dim", command)
        self.assertIn("--real-dim", command)
        self.assertIn("--fixed-input", command)
        self.assertIn("--strategy-override", command)
        self.assertEqual(command[command.index("--workers") + 1], "2")
        self.assertEqual(command[command.index("--seed") + 1], "7")
        self.assertEqual(
            command[command.index("--candidate-policy") + 1], "sampler_default"
        )

    def test_native_command_forwards_ohlcv_bin_with_csv_symbol_feeds(self) -> None:
        binary = self.root / "bars.bin"
        with self.data.open(newline="", encoding="utf-8") as source:
            rows = list(csv.DictReader(source))
        binary.write_bytes(
            b"".join(
                struct.pack(
                    "<5dq",
                    *(
                        float(row[key])
                        for key in ("open", "high", "low", "close", "volume")
                    ),
                    int(row["timestamp"]),
                )
                for row in rows
            )
        )
        Path(str(binary) + ".json").write_text(
            json.dumps(
                {
                    "format": "pf_bar_t/v1",
                    "record_size": 48,
                    "symbol": "TEST:BIN",
                    "tf": "1",
                    "count": len(rows),
                    "first_ts": int(rows[0]["timestamp"]),
                    "last_ts": int(rows[-1]["timestamp"]),
                    "sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
                }
            ),
            encoding="utf-8",
        )
        self._write_study(
            datasets=[{"id": "bars", "ohlcv_bin": "bars.bin", "input_tf": "1"}],
            symbol_feeds="feeds/index.json",
        )
        study = load_study_spec(self.study_path, require_files=True)
        self.assertIsNone(study.datasets[0].ohlcv)
        self.assertEqual(study.datasets[0].ohlcv_bin, binary.resolve())
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        self.assertEqual(
            command[command.index("--ohlcv-bin") + 1], str(binary.resolve())
        )
        self.assertNotIn("--ohlcv", command)
        self.assertEqual(command[command.index("--verify-bin") + 1], "full")
        self.assertEqual(
            command[command.index("--symbol-feeds") + 1],
            str((self.root / "feeds/index.json").resolve()),
        )

    def test_dataset_binary_sidecar_verification_is_forwarded(self) -> None:
        self._write_study(
            datasets=[
                {
                    "id": "bars",
                    "ohlcv_bin": "bars.bin",
                    "input_tf": "1",
                    "verify_bin": "sidecar",
                }
            ]
        )
        study = load_study_spec(self.study_path)
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        self.assertEqual(command[command.index("--verify-bin") + 1], "sidecar")

    def test_dataset_binary_verification_refuses_invalid_mode_or_csv(self) -> None:
        for source, mode in (
            ("ohlcv_bin", "unchecked"),
            ("ohlcv_bin", True),
            ("ohlcv", "sidecar"),
        ):
            with self.subTest(source=source, mode=mode):
                self._write_study(
                    datasets=[
                        {
                            "id": "bars",
                            source: "bars.bin",
                            "input_tf": "1",
                            "verify_bin": mode,
                        }
                    ]
                )
                with self.assertRaisesRegex(StudySpecError, "verify_bin"):
                    load_study_spec(self.study_path)

    def test_dataset_trade_start_and_finer_bars_are_forwarded(self) -> None:
        bars = {"id": "bars", "ohlcv": "bars.csv", "input_tf": "60"}
        finer = {"aux_security_feed": "finer.csv", "aux_security_input_tf": "5"}

        def command(dataset):
            self._write_study(datasets=[dataset])
            return _native_command(
                load_study_spec(self.study_path),
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

        given = command({**bars, **finer, "trade_start_ms": -5})
        for flag, value in (
            ("--trade-start-ms", "-5"),
            ("--aux-security-feed", str((self.root / "finer.csv").resolve())),
            ("--aux-security-input-tf", "5"),
        ):
            self.assertEqual(given[given.index(flag) + 1], value)
        window = command({**bars, "window_start_ms": -5, "window_end_ms": 7})
        for flag, value in (("--window-start-ms", "-5"), ("--window-end-ms", "7")):
            self.assertEqual(window[window.index(flag) + 1], value)
        # Only the native runner has the chart needed to compare different units.
        for left, right in ((1717200000000, 20240701), (20240601, 1719792000000)):
            mixed = command({**bars, "window_start_ms": left, "window_end_ms": right})
            self.assertEqual(mixed[mixed.index("--window-start-ms") + 1], str(left))
            self.assertEqual(mixed[mixed.index("--window-end-ms") + 1], str(right))
        for raw in (
            "2024-01-12",
            "2024-01-12T09:30",
            "2024-01-12T09:30:17",
            "2024-01-12T09:30Z",
            "2024-01-12T09:30:17Z",
            "20240112",
            "20240112093000",
            20240112093000,
        ):
            with self.subTest(date=raw):
                trading = command({**bars, "trade_start_ms": raw})
                self.assertEqual(
                    trading[trading.index("--trade-start-ms") + 1], str(raw)
                )
                stop = "2024-01-17T00:00"
                window = command(
                    {**bars, "window_start_ms": raw, "window_end_ms": stop}
                )
                self.assertEqual(
                    window[window.index("--window-start-ms") + 1], str(raw)
                )
                self.assertEqual(window[window.index("--window-end-ms") + 1], stop)
        absent = command({**bars, "trade_start_ms": None, "window_start_ms": None})
        self.assertNotIn("--trade-start-ms", absent)
        self.assertNotIn("--window-start-ms", absent)
        self.assertNotIn("--window-end-ms", absent)
        self.assertNotIn("--aux-security-feed", absent)
        self.assertNotIn("--aux-security-input-tf", absent)

    def test_dataset_trade_start_and_finer_bars_refusals(self) -> None:
        integer = "trade_start_ms: must be an integer"
        together = "aux_security_feed and aux_security_input_tf must be set together"
        finer = {"aux_security_feed": "finer.csv", "aux_security_input_tf": "5"}
        for fields, message in (
            ({"trade_start_ms": 1.5}, integer),
            ({"trade_start_ms": True}, integer),
            ({"trade_start_ms": "1"}, integer),
            ({"trade_start_ms": "2024-02-30"}, "trade_start_ms"),
            ({"trade_start_ms": "2024-01-12T25:00"}, "trade_start_ms"),
            ({"trade_start_ms": "2024-01-12T09:30+08:00"}, "UTC"),
            ({"trade_start_ms": "2024-01-12T09:30ZZ"}, "UTC"),
            ({"trade_start_ms": "2024-01-12Z"}, "UTC"),
            ({"trade_start_ms": 1 << 63}, integer),
            (
                {"window_start_ms": "5", "window_end_ms": 7},
                "window_start_ms: must be an integer",
            ),
            ({"window_start_ms": 5}, "window_start_ms 5 needs window_end_ms as well"),
            ({"window_end_ms": 7}, "window_end_ms 7 needs window_start_ms as well"),
            (
                {"window_start_ms": 7, "window_end_ms": 7},
                "window_start_ms 7 must lie before window_end_ms 7",
            ),
            (
                {"window_start_ms": 5, "window_end_ms": 7, "trade_start_ms": 6},
                "trade_start_ms: cannot be combined with window_start_ms",
            ),
            ({"aux_security_feed": "finer.csv"}, together),
            ({"aux_security_input_tf": "5"}, together),
            ({**finer, "aux_security_feed": None}, "aux_security_feed: must be"),
            ({**finer, "aux_security_input_tf": ""}, "aux_security_input_tf: must be"),
        ):
            with self.subTest(fields=fields):
                bars = {"id": "bars", "ohlcv": "bars.csv", "input_tf": "60"}
                self._write_study(datasets=[{**bars, **fields}])
                with self.assertRaisesRegex(StudySpecError, message):
                    load_study_spec(self.study_path)
        self._write_study(
            datasets=[{"id": "bars", "ohlcv": "bars.csv", "input_tf": "60", **finer}]
        )
        with self.assertRaisesRegex(
            StudySpecError, r"aux_security_feed: file does not exist: .*finer\.csv"
        ):
            load_study_spec(self.study_path, require_files=True)

    def test_dataset_csv_and_binary_sources_are_mutually_exclusive(self) -> None:
        self._write_study(
            datasets=[
                {
                    "id": "bars",
                    "ohlcv": "bars.csv",
                    "ohlcv_bin": "bars.bin",
                    "input_tf": "1",
                }
            ]
        )
        with self.assertRaisesRegex(
            StudySpecError, "ohlcv and ohlcv_bin are mutually exclusive"
        ):
            load_study_spec(self.study_path)

    def test_dataset_requires_csv_or_binary_source(self) -> None:
        self._write_study(datasets=[{"id": "bars", "input_tf": "1"}])
        with self.assertRaisesRegex(
            StudySpecError, "one of ohlcv or ohlcv_bin is required"
        ):
            load_study_spec(self.study_path)

    def test_dataset_binary_file_check_uses_binary_path(self) -> None:
        self._write_study(
            datasets=[{"id": "bars", "ohlcv_bin": "missing.bin", "input_tf": "1"}]
        )
        with self.assertRaises(StudySpecError) as caught:
            load_study_spec(self.study_path, require_files=True)
        self.assertIn("$.datasets[0].ohlcv_bin", str(caught.exception))
        self.assertIn("missing.bin", str(caught.exception))

    def test_native_command_forwards_batching_and_pruning(self) -> None:
        self._write_study(
            execution={
                "workers": 2,
                "isolation": "threads",
                "batch_size": 8,
                "batch_lag": 1,
                "pruner": "halving",
                "pruner_eta": 3,
                "pruner_rungs": [0.125, 0.5],
            }
        )
        command = _native_command(
            load_study_spec(self.study_path),
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        for name, value in (
            ("--batch-size", "8"),
            ("--batch-lag", "1"),
            ("--pruner", "halving"),
            ("--pruner-eta", "3"),
            ("--pruner-rungs", "0.125,0.5"),
        ):
            self.assertEqual(command[command.index(name) + 1], value)

    def test_native_command_forwards_rolling_schedule_only_when_set(self) -> None:
        # Rolling forwards --schedule; the default batches must not add the flag, so a study
        # without schedule keeps its argv (and bytes) as before.
        self._write_study(
            execution={"workers": 2, "isolation": "threads", "schedule": "rolling"}
        )
        rolling = _native_command(
            load_study_spec(self.study_path),
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        self.assertEqual(rolling[rolling.index("--schedule") + 1], "rolling")
        self._write_study(execution={"workers": 2, "isolation": "threads"})
        default = _native_command(
            load_study_spec(self.study_path),
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        self.assertNotIn("--schedule", default)

    def test_native_command_forwards_the_study_limits_only_when_set(self) -> None:
        def command(**execution: object) -> list[str]:
            self._write_study(
                execution={"workers": 2, "isolation": "threads", **execution}
            )
            return _native_command(
                load_study_spec(self.study_path),
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

        default = command()
        self.assertNotIn("--max-wall-seconds", default)
        self.assertNotIn("--fail-fast", default)
        self.assertEqual(command(timeout_seconds=None, fail_fast=False), default)
        limited = command(timeout_seconds=90)
        self.assertEqual(limited[limited.index("--max-wall-seconds") + 1], "90.0")
        self.assertNotIn("--fail-fast", limited)
        stopping = command(fail_fast=True)
        self.assertNotIn("--max-wall-seconds", stopping)
        self.assertEqual(stopping.count("--fail-fast"), 1)

    def test_candidate_policy_maps_to_native(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["sampler"] = {
            "kind": "tpe",
            "seed": 17,
            "trials": 6,
            "candidate_policy": "exhaustive",
        }
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

        command = _native_command(
            load_study_spec(self.study_path),
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )

        self.assertEqual(
            command[command.index("--candidate-policy") + 1],
            "exhaustive",
        )

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_forwards_patience_and_keeps_off_argv(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        native_result = {
            "ok": True,
            "trials": [],
            "best_trial_id": 0,
            "best_value": 1.5,
        }
        commands = []
        for value in (None, "0", "1", str((1 << 64) - 1)):
            with self.subTest(value=value):
                result = dict(native_result)
                if value not in (None, "0"):
                    result["early_stop"] = {
                        "patience_trials": int(value),
                        "trigger_trial_id": None,
                        "drained_through_trial_id": 0,
                        "reference_scope": "part",
                    }
                run.side_effect = native_completion(
                    subprocess.CompletedProcess(
                        args=[], returncode=0, stdout=json.dumps(result), stderr=""
                    )
                )
                arguments = [
                    "run",
                    str(self.study_path),
                    "--engine-root",
                    str(self.root),
                    "--native",
                    str(self.native),
                ]
                if value is not None:
                    arguments += ["--no-improvement-trials", value]
                stdout = io.StringIO()
                with contextlib.redirect_stdout(stdout):
                    self.assertEqual(main(arguments), 0)
                command = run.call_args.args[0]
                commands.append(command)
                document = json.loads(stdout.getvalue())
                if value in (None, "0"):
                    self.assertNotIn("--no-improvement-trials", command)
                    self.assertNotIn("early_stop", document)
                else:
                    self.assertEqual(
                        command[command.index("--no-improvement-trials") + 1], value
                    )
                    self.assertEqual(document["early_stop"], result["early_stop"])
        self.assertEqual(commands[0], commands[1])

    def test_patience_parser_rejects_non_uint64(self) -> None:
        for value in ("-1", " -1", "1.5", "1e2", str(1 << 64), "", "NaN"):
            with self.subTest(value=value):
                stderr = io.StringIO()
                with (
                    contextlib.redirect_stderr(stderr),
                    contextlib.redirect_stdout(io.StringIO()),
                    self.assertRaises(SystemExit) as raised,
                ):
                    _parser().parse_args(
                        ["run", str(self.study_path), "--no-improvement-trials", value]
                    )
                self.assertEqual(raised.exception.code, 2)
                self.assertIn("--no-improvement-trials", stderr.getvalue())
                self.assertIn("expected an unsigned 64-bit integer", stderr.getvalue())
                self.assertNotIn("unrecognized arguments", stderr.getvalue())

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_streamed_run_forwards_retention_and_patience_together(
        self, run: mock.Mock
    ) -> None:
        artifact = self._precompiled_run_artifact()
        for code in (0, 2):
            for mode in ("full", "hash", "none"):
                with self.subTest(code=code, mode=mode):
                    native_result = {
                        "ok": code == 0,
                        "trials": [
                            {
                                "trial_id": 0,
                                "status": "ok" if code == 0 else "trial_error",
                                "note": "é🚀" + "x" * (70 * 1024),
                            }
                        ],
                    }
                    if code == 2:
                        native_result["failure"] = {
                            "origin": "engine",
                            "code": "engine_rejected",
                            "args": {"input": "Length"},
                            "exit_code": 2,
                        }
                    run.reset_mock()
                    run.side_effect = native_completion(
                        subprocess.CompletedProcess(
                            [],
                            code,
                            stdout=json.dumps(native_result, ensure_ascii=False),
                            stderr="",
                        )
                    )
                    stdout = io.StringIO()
                    with contextlib.redirect_stdout(stdout):
                        returned = main(
                            [
                                "run",
                                str(self.study_path),
                                "--native",
                                str(self.native),
                                "--row-space",
                                mode,
                                "--best-k",
                                "+0007",
                                "--no-improvement-trials",
                                "9",
                                "--trials-out",
                                "best-k",
                            ]
                        )
                    self.assertEqual(returned, code)
                    run.assert_called_once()
                    command = run.call_args.args[0]
                    self.assertEqual(command[0], str(self.native.resolve()))
                    tail = [
                        "--trials-out",
                        "best-k",
                        "--row-space",
                        mode,
                        "--best-k",
                        "+0007",
                        "--no-improvement-trials",
                        "9",
                    ]
                    self.assertEqual(command[-len(tail) :], tail)
                    for option in tail[::2]:
                        self.assertEqual(command.count(option), 1)
                    expected = {
                        **native_result,
                        "study": str(self.study_path.resolve()),
                        "strategy_id": "test",
                        "dataset_id": "bars",
                        "artifact": artifact,
                    }
                    self.assertEqual(
                        stdout.getvalue(),
                        json.dumps(expected, indent=2, sort_keys=True, allow_nan=False)
                        + "\n",
                    )

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_streamed_run_keeps_jailed_output_and_inherited_descriptors(
        self, run: mock.Mock
    ) -> None:
        artifact = self._precompiled_run_artifact()
        native_result = {
            "ok": True,
            "trials": [{"trial_id": 0, "note": "é🚀" + "x" * (70 * 1024)}],
            "artifact": "replaced",
        }
        expected = {
            **native_result,
            "study": str(self.study_path.resolve()),
            "strategy_id": "test",
            "dataset_id": "bars",
            "artifact": artifact,
        }
        expected_bytes = (
            json.dumps(expected, indent=2, sort_keys=True, allow_nan=False) + "\n"
        ).encode("utf-8")
        for jailed in (False, True):
            for progress_fd in (None, 9):
                for publish in (False, True):
                    with self.subTest(
                        jailed=jailed, progress_fd=progress_fd, output=publish
                    ):
                        run.reset_mock()
                        run.side_effect = native_completion(
                            subprocess.CompletedProcess(
                                [],
                                0,
                                stdout=json.dumps(native_result, ensure_ascii=False),
                                stderr="",
                            )
                        )
                        destination = self.root / "result.json"
                        arguments = [
                            "run",
                            str(self.study_path),
                            "--native",
                            str(self.native),
                        ]
                        if progress_fd is not None:
                            arguments.extend(("--progress-fd", str(progress_fd)))
                        if publish:
                            output_path = self.root / "unused" / ".." / destination.name
                            arguments.extend(("--output", str(output_path)))
                        stdout = io.StringIO()
                        with (
                            mock.patch.dict(os.environ),
                            contextlib.redirect_stdout(stdout),
                        ):
                            os.environ.pop("PF_SCRATCH_ARENA_FD", None)
                            if jailed:
                                os.environ["PF_SCRATCH_ARENA_FD"] = "5"
                            self.assertEqual(main(arguments), 0)
                        run.assert_called_once()
                        command, spool, inherited_fds = run.call_args.args
                        self.assertTrue(spool.closed)
                        expected_fds = (progress_fd,) if progress_fd is not None else ()
                        if jailed:
                            expected_fds += (5,)
                        self.assertEqual(inherited_fds, expected_fds)
                        if progress_fd is not None:
                            self.assertEqual(command.count("--progress-fd"), 1)
                            self.assertEqual(
                                command[command.index("--progress-fd") + 1],
                                str(progress_fd),
                            )
                        else:
                            self.assertNotIn("--progress-fd", command)
                        if jailed and publish:
                            self.assertEqual(command.count("--output"), 1)
                            self.assertEqual(
                                command[command.index("--output") + 1],
                                str(destination.resolve()),
                            )
                        else:
                            self.assertNotIn("--output", command)
                        self.assertEqual(
                            stdout.getvalue().encode("utf-8"), expected_bytes
                        )
                        if publish:
                            self.assertEqual(destination.read_bytes(), expected_bytes)
                            destination.unlink()
                        else:
                            self.assertFalse(destination.exists())

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_jailed_progress_descriptor_conflict_fails_before_native(
        self, run: mock.Mock
    ) -> None:
        stdout, stderr = io.StringIO(), io.StringIO()
        with (
            mock.patch.dict(os.environ, {"PF_SCRATCH_ARENA_FD": "5"}),
            contextlib.redirect_stdout(stdout),
            contextlib.redirect_stderr(stderr),
        ):
            returned = main(["run", str(self.study_path), "--progress-fd", "5"])
        self.assertEqual(returned, 1)
        self.assertEqual(
            json.loads(stdout.getvalue())["failure"],
            {
                "origin": "hpo",
                "code": "hpo_cli_usage",
                "args": {},
                "exit_code": 1,
            },
        )
        self.assertIn("conflicts with", stderr.getvalue())
        run.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_streamed_run_preserves_symbol_feed_selection(self, run: mock.Mock) -> None:
        inline = {"symbols": {"TEST:OTHER": {"feeds": {"1": "other.csv"}}}}
        for source in (None, "feeds/index.json", inline):
            for override in (
                None,
                self.root / "unused" / ".." / "selected-feeds.json",
            ):
                with self.subTest(source=source, override=override):
                    self._write_study(symbol_feeds=source)
                    self._precompiled_run_artifact()
                    run.reset_mock()
                    run.side_effect = native_completion(
                        subprocess.CompletedProcess(
                            [], 0, stdout='{"ok":true,"trials":[]}', stderr=""
                        )
                    )
                    arguments = [
                        "run",
                        str(self.study_path),
                        "--native",
                        str(self.native),
                    ]
                    if override is not None:
                        arguments.extend(("--symbol-feeds", str(override)))
                    with contextlib.redirect_stdout(io.StringIO()):
                        self.assertEqual(main(arguments), 0)
                    run.assert_called_once()
                    command = run.call_args.args[0]
                    if override is not None or isinstance(source, str):
                        selected = (
                            override if override is not None else self.root / source
                        )
                        self.assertEqual(command.count("--symbol-feeds"), 1)
                        self.assertEqual(
                            command[command.index("--symbol-feeds") + 1],
                            str(selected.resolve()),
                        )
                        self.assertNotIn("--symbol-feeds-spec", command)
                    elif source is not None:
                        self.assertEqual(command.count("--symbol-feeds-spec"), 1)
                        self.assertEqual(
                            command[command.index("--symbol-feeds-spec") + 1],
                            str(self.study_path.resolve()),
                        )
                        self.assertNotIn("--symbol-feeds", command)
                    else:
                        self.assertNotIn("--symbol-feeds", command)
                        self.assertNotIn("--symbol-feeds-spec", command)

    def _run_arguments(self, *options: str) -> list[str]:
        return [
            "run",
            str(self.study_path),
            "--engine-root",
            str(self.root),
            "--native",
            str(self.native),
            "--cache-dir",
            str(self.root / "cache"),
            *options,
        ]

    def _run_argv(
        self, run: mock.Mock, *options: str, result: str = '{"ok":true,"trials":[]}'
    ) -> list[str]:
        run.reset_mock()
        run.side_effect = native_completion(
            subprocess.CompletedProcess([], 0, stdout=result, stderr="")
        )
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(main(self._run_arguments(*options)), 0)
        run.assert_called_once()
        return list(run.call_args.args[0])

    def _todays_argv(self) -> list[str]:
        return _native_command(
            load_study_spec(self.study_path, require_files=True),
            native=self.native.resolve(),
            plugin=self._artifact().plugin_path,
            artifact_key="a" * 64,
        )

    def _session_calendar(self) -> Path:
        calendar = self.root / "calendar.json"
        calendar.write_text(
            json.dumps(
                {
                    "schema": "pineforge-symbol-calendar/v1",
                    "symbol": "TESTX:ALPHA1",
                    "sessions": [
                        [1893594600000, 1893618000000],
                        [1893681000000, 1893691800000],
                        [1894026600000, 1894050000000],
                    ],
                }
            ),
            encoding="utf-8",
        )
        return calendar

    def _tree_bytes(self) -> dict[str, tuple[int, bytes | None]]:
        return {
            path.relative_to(self.root).as_posix(): (
                path.lstat().st_ino,
                path.read_bytes() if path.is_file() else None,
            )
            for path in sorted(self.root.rglob("*"))
        }

    def _assert_output_refused(
        self,
        arguments: list[str],
        option: str,
        other: Path | None = None,
        *,
        unrelated: bool = False,
    ) -> None:
        before = self._tree_bytes()
        stdout, stderr = io.StringIO(), io.StringIO()
        with (
            contextlib.redirect_stdout(stdout),
            contextlib.redirect_stderr(stderr),
            mock.patch("pineforge_hpo.cli.ArtifactBuilder") as builder,
            mock.patch("pineforge_hpo.cli._run_native") as run,
            mock.patch("pineforge_hpo.cli._native_process") as process,
            mock.patch("pineforge_hpo.cli.subprocess.run") as forward,
        ):
            builder.return_value.build.return_value = self._artifact()
            run.side_effect = native_completion(
                subprocess.CompletedProcess([], 0, stdout='{"ok":true,"trials":[]}')
            )
            forward.return_value = subprocess.CompletedProcess([], 0)
            status = main(arguments)
        self.assertEqual(self._tree_bytes(), before)
        self.assertEqual(status, 1, stderr.getvalue())
        failure = json.loads(stdout.getvalue())["failure"]
        self.assertEqual(failure["code"], "hpo_cli_usage", stderr.getvalue())
        self.assertEqual(failure["exit_code"], 1)
        path = arguments[arguments.index(option) + 1]
        if unrelated:
            self.assertEqual(
                stderr.getvalue(),
                f"pineforge-hpo: {path} is there already and isn't a result of "
                "pineforge-hpo; name another file, or add --overwrite\n",
            )
        else:
            self.assertIn(option, stderr.getvalue())
            self.assertIn(path, stderr.getvalue())
            if other is not None:
                self.assertIn(str(other), stderr.getvalue())
        builder.assert_not_called()
        run.assert_not_called()
        process.assert_not_called()
        forward.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_overwrite_run_checks_each_destination_before_building(
        self, builder: mock.Mock, run: mock.Mock
    ) -> None:
        builder.return_value.build.return_value = self._artifact()
        fixtures = Path(__file__).parent / "fixtures" / "rows"
        native = (fixtures / "result_all.json").read_text(encoding="utf-8")
        result = self.root / "result.json"
        rows = self.root / "trials.jsonl"
        rows_path = str(rows.resolve())
        options = ["--output", str(result), "--trials-file", rows_path]
        rows.write_bytes((fixtures / "rows.jsonl").read_bytes())
        result.touch()
        command = self._run_argv(run, *options, result=native)
        self.assertNotIn("--overwrite", command)
        self.assertEqual(command[command.index("--trials-file") + 1], rows_path)
        previous = result.read_bytes()
        self.assertFalse(json.loads(previous)["artifact"]["cache_hit"])
        builder.return_value.build.return_value = dataclasses.replace(
            self._artifact(), cache_hit=True
        )
        self._run_argv(run, *options, result=native)
        refreshed = result.read_bytes()
        self.assertTrue(json.loads(refreshed)["artifact"]["cache_hit"])
        self.assertEqual(json.loads(refreshed)["trials"], json.loads(native)["trials"])

        failed = json.dumps(failure_document(CliError("bad option"), 1)).encode()
        result.write_bytes(failed)
        self._run_argv(run, *options, result=native)
        self.assertEqual(result.read_bytes(), refreshed)
        for prefix in (b"\xef\xbb\xbf", b" \t\r\n", b" " * 65537):
            with self.subTest(prefix=prefix[:4]):
                marked = prefix.startswith(b"\xef")
                result.write_bytes(prefix + (previous if marked else b""))
                rows.write_bytes(
                    prefix + ((fixtures / "rows.jsonl").read_bytes() if marked else b"")
                )
                self._run_argv(run, *options, result=native)
                self.assertEqual(result.read_bytes(), refreshed)
        rows.write_bytes((fixtures / "rows.jsonl").read_bytes())
        chart = self.data.read_bytes() + b"2,1,2,1,2,1\n"
        prices = self.root / "other.csv"
        prices.write_bytes(chart)
        (self.root / "linked.csv").symlink_to(prices.name)
        (self.root / "hardlink.csv").hardlink_to(prices)
        for name, contents in (
            ("my notes.txt", b"Keep this note.\n"),
            ("marked-notes", b"\xef\xbb\xbfKeep this note.\n"),
            ("failure-with-notes", failed + b"\nkeep these notes"),
            ("other-failure", b'{"schema_version":1,"ok":false,"failure":{}}'),
            ("later-notes", b" " * 65537 + b"Keep this note.\n"),
            ("two-marks", b"\xef\xbb\xbf" * 2 + previous),
            ("saved.pine", self.source.read_bytes()),
            ("saved.json", self.study_path.read_bytes()),
            ("report.json", b'{"engine":"pineforge","input":{"bars":2},"trades":[]}'),
            ("old.jsonl", rows.read_bytes()),
            ("hardlink.csv", chart),
            ("linked.csv", chart),
            ("other.csv", chart),
        ):
            destination = self.root / name
            destination.write_bytes(contents)
            arguments = ["--output", str(destination), "--trials-file", rows_path]
            with self.subTest(name=name, overwrite=False):
                self._assert_output_refused(
                    self._run_arguments(*arguments), "--output", unrelated=True
                )
            with self.subTest(name=name, overwrite=True):
                destination.write_bytes(contents)
                command = self._run_argv(run, *arguments, "--overwrite", result=native)
                self.assertEqual(command.count("--overwrite"), 1)
                self.assertEqual(destination.read_bytes(), refreshed)

        rows.write_bytes(previous)
        missing = self.root / "new" / "result.json"
        for sibling in (result, missing):
            with self.subTest(sibling=sibling):
                arguments = self._run_arguments(
                    "--output", str(sibling), "--trials-file", rows_path
                )
                self._assert_output_refused(arguments, "--trials-file", unrelated=True)
                self.assertFalse(missing.parent.exists())
        command = self._run_argv(run, *options, "--overwrite", result=native)
        self.assertEqual(command.count("--overwrite"), 1)
        self.assertEqual(command[command.index("--trials-file") + 1], rows_path)

    def test_overwrite_preserves_output_abbreviations(self) -> None:
        for action, operands in (
            ("run", [str(self.study_path)]),
            ("warm-encode", ["--spec", str(self.study_path), "--input", "rows"]),
        ):
            for name in ("--o", "--out", "--output"):
                for flags in ([], ["--ov"]):
                    with self.subTest(action=action, name=name, flags=flags):
                        args = _parser().parse_args(
                            [action, *operands, name, "result", *flags]
                        )
                        self.assertEqual(args.output, "result")
                        self.assertIs(args.overwrite, bool(flags))

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_overwrite_after_large_runtime(
        self, builder: mock.Mock, run: mock.Mock
    ) -> None:
        builder.return_value.build.return_value = self._artifact()
        result = self.root / "large.json"
        symbols = {
            f"XNAS:{index}": {"facts": {"description": 'quoted "}, {' * 32}}
            for index in range(256)
        }
        runtime = {"symbol_feeds": {"symbols": symbols}}
        native = json.dumps({"ok": True, "applied_runtime": runtime, "trials": []})
        self._run_argv(run, "--output", str(result), result=native)
        previous = result.read_bytes()
        self.assertGreater(previous.index(b'"artifact"'), 65536)
        self._run_argv(run, "--output", str(result), result=native)
        self.assertEqual(json.loads(result.read_bytes())["applied_runtime"], runtime)
        result.write_bytes(previous.replace(b'"artifact_key"', b'"foreign_key"'))
        self._assert_output_refused(
            self._run_arguments("--output", str(result)), "--output", unrelated=True
        )

    def _write_history(self) -> Path:
        from pineforge_hpo.continuation import recorded_space

        history = self.root / "history.jsonl"
        trial = {
            "trial_id": 1,
            "status": "ok",
            "feasible": True,
            "objective": 1.0,
            "parameters": {"Length": 2, "Threshold": 0.5},
            "constraint_values": [1.0],
            "space": recorded_space(load_study_spec(self.study_path)),
        }
        history.write_text(json.dumps(trial) + "\n", encoding="utf-8")
        return history

    def test_overwrite_study_dir_is_a_file(self) -> None:
        path = self.root / "right.json"
        path.write_bytes(b"this is a file, not a folder")
        before = self._tree_bytes()
        stdout, stderr = io.StringIO(), io.StringIO()
        with (
            contextlib.redirect_stdout(stdout),
            contextlib.redirect_stderr(stderr),
            mock.patch("pineforge_hpo.cli.ArtifactBuilder") as builder,
            mock.patch("pineforge_hpo.cli._run_native") as run,
        ):
            status = main(self._run_arguments("--study-dir", str(path)))
        self.assertEqual(self._tree_bytes(), before)
        self.assertEqual(status, 1)
        failure = json.loads(stdout.getvalue())["failure"]
        self.assertEqual(failure["code"], "hpo_study_io_failed", stderr.getvalue())
        self.assertEqual(failure["args"], {"operation": "open"})
        self.assertIn("--study-dir", stderr.getvalue())
        self.assertIn(str(path), stderr.getvalue())
        builder.assert_not_called()
        run.assert_not_called()

    def test_overwrite_cannot_replace_an_input_or_another_output(self) -> None:
        result = self.root / "result.json"
        result.write_bytes(b"notes")
        alias = self.root / "alias"
        alias.hardlink_to(result)
        chart = self.root / "chart"
        chart.symlink_to(self.data.name)
        for path, original in ((chart, self.data.resolve()), (alias, result)):
            with self.subTest(path=path):
                arguments = self._run_arguments(
                    "--output", str(result), "--trials-file", str(path), "--overwrite"
                )
                self._assert_output_refused(arguments, "--trials-file", original)
        with self.subTest(path=self.study_path):
            self._assert_output_refused(
                self._run_arguments("--output", str(self.study_path), "--overwrite"),
                "--output",
            )
        history = self._write_history()
        with self.subTest(path=history):
            self._assert_output_refused(
                self._run_arguments(
                    "--warm-start",
                    str(history),
                    "--output",
                    str(history),
                    "--trials-out",
                    "none",
                    "--overwrite",
                ),
                "--output",
            )

    @mock.patch("pineforge_hpo.cli.subprocess.run")
    def test_overwrite_before_warm_encode_and_study_export(
        self, forward: mock.Mock
    ) -> None:
        from pineforge_hpo.warm_binary import encode_warm_block

        history = self._write_history()
        rows = history.read_bytes()
        warm = encode_warm_block(load_study_spec(self.study_path), [json.loads(rows)])
        folder = self.root / "parts"
        folder.mkdir()
        saved = folder / "rows-0-2.pfr"
        saved.write_bytes(b"saved trials")
        alias = self.root / "alias"
        alias.hardlink_to(saved)
        encode = ["--spec", str(self.study_path), "--input", str(history)]
        export = ["export", str(folder), "--from", "1"]
        forward.return_value = subprocess.CompletedProcess([], 4)
        for action, options, protected, previous, wrong_kind in (
            ("warm-encode", encode, history, warm, rows),
            ("study", export, alias, rows, warm),
        ):
            base = [action, "--native", str(self.native), *options]
            destination = self.root / f"{action}.out"
            output = ["--output", str(destination)]
            for contents in (b"keep these notes\n", wrong_kind):
                with self.subTest(action=action, prefix=contents[:12]):
                    destination.write_bytes(contents)
                    self._assert_output_refused(
                        [*base, *output], "--output", unrelated=True
                    )
            with self.subTest(action=action, contents="input"):
                self._assert_output_refused(
                    [*base, "--overwrite", "--output", str(protected)], "--output"
                )
            for contents, flags in ((previous, []), (b"notes", ["--overwrite"])):
                with self.subTest(action=action, flags=flags):
                    destination.write_bytes(contents)
                    before = self._tree_bytes()
                    forward.reset_mock()
                    self.assertEqual(main([*base, *output, *flags]), 4)
                    forward.assert_called_once()
                    command = forward.call_args.args[0]
                    self.assertEqual(command.count("--overwrite"), len(flags))
                    self.assertEqual(
                        [word for word in command if word != "--overwrite"],
                        [str(self.native.resolve()), action, *options, *output],
                    )
                    self.assertEqual(self._tree_bytes(), before)

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_output_pipe_also_used_as_stdout_gets_one_document(
        self, run: mock.Mock
    ) -> None:
        self._precompiled_run_artifact()
        pipe = self.root / "destination"
        os.mkfifo(pipe)
        run.side_effect = native_completion(
            subprocess.CompletedProcess(
                [], 0, stdout='{"ok":true,"trials":[]}', stderr=""
            )
        )
        descriptor = os.open(pipe, os.O_RDONLY | os.O_NONBLOCK)
        with os.fdopen(descriptor, "rb") as reader:
            with (
                pipe.open("w", encoding="utf-8") as writer,
                contextlib.redirect_stdout(writer),
            ):
                self.assertEqual(main(self._run_arguments("--output", str(pipe))), 0)
            document = json.loads(reader.read())
            self.assertEqual(document["study"], str(self.study_path.resolve()))
            self.assertTrue(document["ok"])
        self.assertTrue(pipe.is_fifo())

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_overwrite_run_writes_new_files_empty_files_and_pipes(
        self, run: mock.Mock
    ) -> None:
        self._precompiled_run_artifact()
        pipe = self.root / "pipe"
        os.mkfifo(pipe)
        for flags in ([], ["--overwrite"]):
            with self.subTest(flags=flags):
                result = self.root / f"new-{len(flags)}.json"
                rows = result.with_suffix(".jsonl")
                options = ["--output", str(result), "--trials-file", str(rows), *flags]
                command = self._run_argv(run, *options)
                self.assertEqual(
                    command[command.index("--trials-file") + 1], str(rows.resolve())
                )
                expected = result.read_bytes()
                self.assertEqual(
                    json.loads(expected)["study"], str(self.study_path.resolve())
                )
                result.write_bytes(b"")
                rows.write_bytes(b"")
                self.assertEqual(self._run_argv(run, *options), command)
                self.assertEqual(result.read_bytes(), expected)
                descriptor = os.open(pipe, os.O_RDONLY | os.O_NONBLOCK)
                with os.fdopen(descriptor, "rb") as reader:
                    command = self._run_argv(
                        run, "--output", str(pipe), "--trials-file", str(pipe), *flags
                    )
                    self.assertEqual(
                        command[command.index("--trials-file") + 1], str(pipe.resolve())
                    )
                    self.assertTrue(pipe.is_fifo())
                    self.assertEqual(reader.read(), expected)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_overwrite_does_not_turn_a_directory_into_a_file(
        self, builder: mock.Mock, run: mock.Mock
    ) -> None:
        folder = self.root / "result"
        folder.mkdir()
        (folder / "notes").write_bytes(b"keep")
        before = self._tree_bytes()
        builder.return_value.build.return_value = self._artifact()
        run.side_effect = native_completion(
            subprocess.CompletedProcess([], 0, stdout='{"ok":true,"trials":[]}')
        )
        for flags in ([], ["--overwrite"]):
            stdout = io.StringIO()
            with (
                self.subTest(flags=flags),
                contextlib.redirect_stdout(stdout),
                contextlib.redirect_stderr(io.StringIO()),
            ):
                arguments = self._run_arguments("--output", str(folder), *flags)
                self.assertEqual(main(arguments), 1)
                failure = json.loads(stdout.getvalue())["failure"]
                self.assertEqual(failure["code"], "hpo_output_io_failed")
                self.assertEqual(self._tree_bytes(), before)

    def test_output_alias_run_inputs(self) -> None:
        link = self.root / "latest.csv"
        link.symlink_to(self.data.name)
        hardlink = self.root / "copy.pine"
        hardlink.hardlink_to(self.source)
        market = self.root / "market.json"
        market.write_text("{}", encoding="utf-8")
        calendar = self._session_calendar()
        for option, path in (
            ("--output", self.data),
            ("--trials-file", link),
            ("--output", hardlink),
            ("--trials-file", self.study_path),
            ("--output", market),
            ("--trials-file", calendar),
        ):
            with self.subTest(option=option, path=path):
                arguments = self._run_arguments(
                    "--syminfo",
                    str(market),
                    "--session-calendar",
                    str(calendar),
                    option,
                    str(path),
                )
                original = self.source if path == hardlink else path.resolve()
                self._assert_output_refused(arguments, option, original)

    def test_output_alias_binary_finer_bars_and_candidates(self) -> None:
        chart = self.root / "bars.bin"
        sidecar = self.root / "bars.bin.json"
        candidates = self.root / "list.json"
        chart.write_bytes(b"binary bars")
        sidecar.write_text("{}", encoding="utf-8")
        candidates.write_text('[{"Length":2,"Threshold":0.5}]', encoding="utf-8")
        self._write_study(
            datasets=[
                {
                    "id": "bars",
                    "ohlcv_bin": chart.name,
                    "input_tf": "5",
                    "aux_security_feed": self.data.name,
                    "aux_security_input_tf": "1",
                }
            ],
            sampler={
                "kind": "candidates",
                "seed": 7,
                "trials": 1,
                "config": {"candidates_file": candidates.name},
            },
        )
        for path in (chart, sidecar, self.data, candidates):
            with self.subTest(path=path):
                self._assert_output_refused(
                    self._run_arguments("--output", str(path)), "--output"
                )

    def test_output_alias_precompiled_strategy(self) -> None:
        artifact = self._precompiled_run_artifact()
        for field in ("plugin", "manifest"):
            with self.subTest(field=field):
                self._assert_output_refused(
                    self._run_arguments("--trials-file", str(artifact[field])),
                    "--trials-file",
                )

    def test_output_alias_other_output_before_either_exists(self) -> None:
        result = self.root / "new" / "result"
        alias = self.root / "linked"
        alias.symlink_to(result.parent, target_is_directory=True)
        self._assert_output_refused(
            self._run_arguments(
                "--output", str(result), "--trials-file", str(alias / "result")
            ),
            "--trials-file",
        )
        self.assertFalse(result.parent.exists())

    def test_output_alias_existing_outputs_with_different_names(self) -> None:
        result = self.root / "result.json"
        result.write_bytes(b"older result")
        rows = self.root / "trials.jsonl"
        rows.hardlink_to(result)
        self._assert_output_refused(
            self._run_arguments("--output", str(result), "--trials-file", str(rows)),
            "--trials-file",
        )

    def test_output_alias_selected_feed_index_and_its_bars(self) -> None:
        folder = self.root / "feeds"
        folder.mkdir()
        index = folder / "index.json"
        other = folder / "other.csv"
        daily = self.root / "daily.csv"
        for path in (other, daily):
            path.write_bytes(self.data.read_bytes())
        document = {
            "symbols": {"TEST:OTHER": {"feeds": {"1": other.name}}},
            "own_feeds": {"1D": "../daily.csv"},
        }
        index.write_text(json.dumps(document), encoding="utf-8")
        self._write_study(symbol_feeds="feeds/index.json")
        for path in (index, other, daily):
            with self.subTest(path=path):
                self._assert_output_refused(
                    self._run_arguments("--trials-file", str(path)), "--trials-file"
                )

        self._write_study(symbol_feeds={"symbols": {}, "own_feeds": {"1D": daily.name}})
        self._assert_output_refused(
            self._run_arguments("--output", str(daily)), "--output"
        )
        self._assert_output_refused(
            self._run_arguments("--symbol-feeds", str(index), "--output", str(other)),
            "--output",
        )

    def test_output_alias_warm_encode(self) -> None:
        history = self.root / "rows.jsonl"
        history.write_text('{"trial_id":1}\n', encoding="utf-8")
        feed = self.root / "daily.csv"
        feed.write_bytes(self.data.read_bytes())
        self._write_study(symbol_feeds={"symbols": {}, "own_feeds": {"1D": feed.name}})
        for path in (history, self.study_path, feed):
            with self.subTest(path=path):
                self._assert_output_refused(
                    [
                        "warm-encode",
                        "--native",
                        str(self.native),
                        "--spec",
                        str(self.study_path),
                        "--input",
                        str(history),
                        "--output",
                        str(path),
                    ],
                    "--output",
                )

    def test_output_alias_study_folder_and_export(self) -> None:
        folder = self.root / "parts"
        folder.mkdir()
        rows = folder / "rows-0-2.pfr"
        rows.write_bytes(b"saved trials")
        alias = self.root / "export.jsonl"
        alias.hardlink_to(rows)
        self._assert_output_refused(
            self._run_arguments(
                "--study-dir", str(folder), "--trials-file", str(alias)
            ),
            "--trials-file",
        )
        self._assert_output_refused(
            [
                "study",
                "--native",
                str(self.native),
                "export",
                str(folder),
                "--from",
                "1",
                "--output",
                str(alias),
            ],
            "--output",
        )

    def test_output_alias_implicit_study_and_walk_forward_files(self) -> None:
        from pineforge_hpo import prepare_run

        self._assert_output_refused(
            self._run_arguments("--study-dir", str(self.root)), "--study-dir"
        )
        self._write_study(walk_forward={"train": {"days": 10}, "test": {"days": 5}})
        folder = self.root / "walk"
        folder.mkdir()
        (folder / "walk-forward.json").hardlink_to(self.data)
        self._assert_output_refused(self._walk_arguments(), "--output-dir")
        with (
            mock.patch("pineforge_hpo.cli.ArtifactBuilder") as builder,
            self.assertRaisesRegex(CliError, "--output-dir"),
        ):
            prepare_run(
                self.study_path, self.root, native=self.native, output_dir=folder
            )
        builder.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_output_alias_can_replace_warm_start(self, run: mock.Mock) -> None:
        from pineforge_hpo.continuation import recorded_space

        self._write_study(symbol_feeds="unused.json")
        self._precompiled_run_artifact()
        selected = self.root / "selected.json"
        selected.write_text('{"symbols":{}}', encoding="utf-8")
        parent = self.root / "parent.jsonl"
        row = {
            "trial_id": 7,
            "status": "ok",
            "feasible": True,
            "objective": 1.0,
            "parameters": {"Length": 2, "Threshold": 0.5},
            "space": recorded_space(load_study_spec(self.study_path)),
        }
        parent.write_text(json.dumps(row) + "\n", encoding="utf-8")
        command = self._run_argv(
            run,
            "--symbol-feeds",
            str(selected),
            "--warm-start",
            str(parent),
            "--output",
            str(parent),
            "--trials-file",
            str(self.root / "new.jsonl"),
        )
        self.assertEqual(
            command[command.index("--warm-start") + 1], str(parent.resolve())
        )
        self.assertEqual(
            json.loads(parent.read_bytes())["study"], str(self.study_path.resolve())
        )

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_forwards_chart_symbol_metadata_to_native(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        # Without --session-calendar the file goes to the native run unread, with the
        # symbol_calendar_ keys it holds, valid or not.
        document = {
            "syminfo": {
                "tickerid": "TESTX:ALPHA1",
                "mintick": 0.01,
                "pointvalue": 1.0,
                "timezone": "America/New_York",
                "session": "0930-1600",
                "symbol_calendar_days": 1,
                "symbol_calendar_open:0": 1893594600000,
                "symbol_calendar_close:0": 1893618000000,
                "symbol_calendar_note": "not a calendar key",
            }
        }
        syminfo = self.root / "symbol.json"
        syminfo.write_text(json.dumps(document), encoding="utf-8")
        before = self._tree_bytes()
        command = self._run_argv(run, "--syminfo", str(syminfo))
        self.assertEqual(
            command, [*self._todays_argv(), "--syminfo", str(syminfo.resolve())]
        )
        self.assertEqual(self._tree_bytes(), before)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_forwards_session_calendar_to_native(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        calendar = self._session_calendar()
        syminfo = self.root / "symbol.json"
        syminfo.write_text(
            json.dumps({"syminfo": {"tickerid": "TESTX:ALPHA1", "mintick": 0.01}}),
            encoding="utf-8",
        )
        syminfo_options = ["--syminfo", str(syminfo.resolve())]
        calendar_options = ["--session-calendar", str(calendar.resolve())]
        before = self._tree_bytes()
        for options, tail in (
            (syminfo_options, [*syminfo_options, *calendar_options]),
            ([], calendar_options),
        ):
            with self.subTest(options=options):
                command = self._run_argv(
                    run, *options, "--session-calendar", str(calendar)
                )
                self.assertEqual(command, [*self._todays_argv(), *tail])
                self.assertEqual(self._tree_bytes(), before)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_refuses_session_calendar_beside_syminfo_calendar_keys(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        calendar = self._session_calendar()
        syminfo = self.root / "symbol.json"
        message = (
            f"--session-calendar cannot be combined with --syminfo {syminfo.resolve()}"
            ", which already holds symbol_calendar_ keys"
        )
        for keys in (
            {"symbol_calendar_days": 0},
            {"syminfo_metadata": {"employees": 7, "symbol_calendar_days": 0}},
        ):
            with self.subTest(keys=keys):
                syminfo.write_text(
                    json.dumps({"syminfo": {"mintick": 0.01, **keys}}),
                    encoding="utf-8",
                )
                before = self._tree_bytes()
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    returned = main(
                        self._run_arguments(
                            "--syminfo",
                            str(syminfo),
                            "--session-calendar",
                            str(calendar),
                        )
                    )
                self.assertEqual(returned, 1)
                self.assertEqual(
                    json.loads(stdout.getvalue())["failure"],
                    {
                        "origin": "hpo",
                        "code": "hpo_cli_usage",
                        "args": {},
                        "exit_code": 1,
                    },
                )
                self.assertEqual(stderr.getvalue().count(message), 1)
                builder_type.return_value.build.assert_not_called()
                run.assert_not_called()
                self.assertEqual(self._tree_bytes(), before)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_without_session_calendar_keeps_todays_argv_and_files(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        before = self._tree_bytes()
        command = self._run_argv(run)
        expected = _native_command(
            load_study_spec(self.study_path, require_files=True),
            native=self.native.resolve(),
            plugin=self._artifact().plugin_path,
            artifact_key="a" * 64,
        )
        self.assertEqual(command, expected)
        self.assertEqual(self._tree_bytes(), before)

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_streamed_run_keeps_exhaustive_continuation(self, run: mock.Mock) -> None:
        from pineforge_hpo.continuation import recorded_space

        self._write_study(
            sampler={
                "kind": "grid",
                "seed": 7,
                "trials": 5,
                "candidate_policy": "exhaustive",
            }
        )
        self._precompiled_run_artifact()
        study = load_study_spec(self.study_path, continuation=True)
        parent = self.root / "parent.jsonl"
        parent_row = {
            "trial_id": 7,
            "status": "ok",
            "feasible": True,
            "objective": 1.0,
            "parameters": {"Length": 2, "Threshold": 0.5},
            "space": recorded_space(study),
        }
        parent.write_text(json.dumps(parent_row) + "\n", encoding="utf-8")
        native_result = {
            "ok": True,
            "warm_start_trials": [parent_row],
            "trials": [{"trial_id": 8}],
        }
        run.side_effect = native_completion(
            subprocess.CompletedProcess(
                [], 0, stdout=json.dumps(native_result), stderr=""
            )
        )
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(
                main(
                    [
                        "run",
                        str(self.study_path),
                        "--native",
                        str(self.native),
                        "--warm-start",
                        str(parent),
                    ]
                ),
                0,
            )
        run.assert_called_once()
        command = run.call_args.args[0]
        for option, value in (
            ("--warm-start", str(parent.resolve())),
            ("--max-trials", "5"),
            ("--candidate-policy", "exhaustive"),
        ):
            self.assertEqual(command.count(option), 1)
            self.assertEqual(command[command.index(option) + 1], value)
        self.assertEqual(
            json.loads(stdout.getvalue())["warm_start_trials"], [parent_row]
        )

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_forwards_trial_retention_only_when_given(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        run.side_effect = native_completion(
            subprocess.CompletedProcess(
                args=[], returncode=0, stdout='{"ok": true, "trials": []}', stderr=""
            )
        )
        arguments = [
            "run",
            str(self.study_path),
            "--engine-root",
            str(self.root),
            "--native",
            str(self.native),
        ]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(main(arguments), 0)
        run.assert_called_once()
        default_command = list(run.call_args.args[0])
        self.assertNotIn("--trials-out", default_command)
        self.assertNotIn("--best-k", default_command)

        for extra in (
            ["--trials-out", "best-k", "--best-k", "3"],
            ["--trials-out", "none"],
            ["--trials-out", "all"],
            ["--best-k", "7"],
            ["--best-k", "1"],
            ["--best-k", "1000000"],
            ["--best-k", "0007"],
            ["--best-k", "+7"],
        ):
            with self.subTest(arguments=extra):
                run.reset_mock()
                with contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(main([*arguments, *extra]), 0)
                run.assert_called_once()
                command = run.call_args.args[0]
                self.assertEqual(command, [*default_command, *extra])
                for option in ("--trials-out", "--best-k"):
                    if option in extra:
                        self.assertEqual(command.count(option), 1)
                        self.assertEqual(
                            command[command.index(option) + 1],
                            extra[extra.index(option) + 1],
                        )
                    else:
                        self.assertNotIn(option, command)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_forwards_row_space_only_when_given(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        run.side_effect = native_completion(
            subprocess.CompletedProcess(
                args=[], returncode=0, stdout='{"ok": true, "trials": []}', stderr=""
            )
        )
        arguments = [
            "run",
            str(self.study_path),
            "--engine-root",
            str(self.root),
            "--native",
            str(self.native),
        ]
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(main(arguments), 0)
        default_command = list(run.call_args.args[0])
        self.assertNotIn("--row-space", default_command)
        for mode in ("full", "hash", "none"):
            with self.subTest(mode=mode):
                run.reset_mock()
                with contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(main([*arguments, "--row-space", mode]), 0)
                run.assert_called_once()
                self.assertEqual(
                    run.call_args.args[0], [*default_command, "--row-space", mode]
                )

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_run_forwards_recorded_space_bound_only_when_given(
        self, run: mock.Mock
    ) -> None:
        self._precompiled_run_artifact()
        # Inspect the real command construction at the process boundary. Successful native
        # execution is covered by the native CLI's real wrapper control.
        run.side_effect = OSError("forwarding control")
        arguments = ["run", str(self.study_path), "--native", str(self.native)]
        default_command: list[str] = []
        for value in (None, "0", "0000", "1", "0007", str((1 << 64) - 1), "unlimited"):
            with self.subTest(value=value):
                run.reset_mock()
                extra = [] if value is None else ["--max-recorded-space-bytes", value]
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    self.assertEqual(main([*arguments, *extra]), 1)
                run.assert_called_once()
                command = run.call_args.args[0]
                self.assertEqual(
                    json.loads(stdout.getvalue())["failure"]["code"],
                    "hpo_toolchain_unavailable",
                )
                self.assertIn("forwarding control", stderr.getvalue())
                if value is None:
                    self.assertNotIn("--max-recorded-space-bytes", command)
                    default_command = list(command)
                else:
                    forwarded = value if value == "unlimited" else str(int(value))
                    self.assertEqual(
                        command,
                        [*default_command, "--max-recorded-space-bytes", forwarded],
                    )
                    self.assertEqual(command.count("--max-recorded-space-bytes"), 1)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.prepare_run")
    @mock.patch("pineforge_hpo.cli._run_spool")
    def test_recorded_space_bound_parser_rejects_bad_values(
        self, spool: mock.Mock, prepare: mock.Mock, run: mock.Mock
    ) -> None:
        for value in (
            "-1",
            "1.5",
            "UNLIMITED",
            "",
            "+1",
            " 1",
            "1 ",
            "1e3",
            "١",
            str(1 << 64),
        ):
            with self.subTest(value=value):
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    self.assertEqual(
                        main(
                            [
                                "run",
                                str(self.study_path),
                                "--max-recorded-space-bytes",
                                value,
                            ]
                        ),
                        1,
                    )
                self.assertEqual(
                    json.loads(stdout.getvalue())["failure"],
                    {
                        "origin": "hpo",
                        "code": "hpo_cli_usage",
                        "args": {},
                        "exit_code": 1,
                    },
                )
                self.assertIn("--max-recorded-space-bytes", stderr.getvalue())
                run.assert_not_called()
                prepare.assert_not_called()
                spool.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_row_space_parser_rejects_invalid_values_with_typed_error(
        self, run: mock.Mock
    ) -> None:
        for value in ("unknown", "FULL", "", "best-k"):
            with self.subTest(value=value):
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                    self.assertRaises(SystemExit) as raised,
                ):
                    main(["run", str(self.study_path), "--row-space", value])
                self.assertEqual(raised.exception.code, 2)
                self.assertEqual(
                    json.loads(stdout.getvalue())["failure"],
                    {
                        "origin": "hpo",
                        "code": "hpo_cli_usage",
                        "args": {},
                        "exit_code": 2,
                    },
                )
                self.assertIn(
                    "--row-space must be full, hash, or none", stderr.getvalue()
                )
                run.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_preserves_compact_row_space_result(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        from pineforge_hpo.continuation import recorded_space, space_hash

        builder_type.return_value.build.return_value = self._artifact()
        study = load_study_spec(self.study_path)
        for mode in ("hash", "none"):
            with self.subTest(mode=mode):
                row = {
                    "trial_id": 0,
                    "status": "ok",
                    "feasible": True,
                    "objective": 7.0,
                    "parameters": {"Length": 10, "Threshold": 0.5, "Enabled": True},
                }
                if mode == "hash":
                    row.update(space_hash_version=1, space_hash=space_hash(study))
                result = {
                    "ok": True,
                    "space": recorded_space(study),
                    "space_hash_version": 1,
                    "space_hash": space_hash(study),
                    "trials": [row],
                    "summary": {"best_k": [row]},
                }
                run.side_effect = native_completion(
                    subprocess.CompletedProcess(
                        args=[], returncode=0, stdout=json.dumps(result), stderr=""
                    )
                )
                stdout = io.StringIO()
                with contextlib.redirect_stdout(stdout):
                    self.assertEqual(
                        main(
                            [
                                "run",
                                str(self.study_path),
                                "--engine-root",
                                str(self.root),
                                "--native",
                                str(self.native),
                                "--row-space",
                                mode,
                            ]
                        ),
                        0,
                    )
                emitted = json.loads(stdout.getvalue())
                for key, value in result.items():
                    self.assertEqual(emitted[key], value)
                self.assertNotIn("space", emitted["trials"][0])
                if mode == "none":
                    self.assertNotIn("space_hash", emitted["trials"][0])
                    self.assertNotIn("space_hash_version", emitted["trials"][0])

    @mock.patch("pineforge_hpo.cli._run_native")
    def test_trial_retention_parser_rejects_invalid_values(
        self, run: mock.Mock
    ) -> None:
        cases = [
            ("--trials-out", value, "--trials-out must be all, best-k, or none")
            for value in ("ALL", "bestk", "", "summary")
        ]
        cases += [
            ("--best-k", value, "--best-k must be between 1 and 1000000")
            for value in ("0", "1000001")
        ]
        cases += [
            (
                "--best-k",
                value,
                f"--best-k requires a non-negative integer, got `{value}`",
            )
            for value in ("-1", "1.5", "abc", "", "18446744073709551616")
        ]
        for option, value, message in cases:
            with self.subTest(option=option, value=value):
                stderr = io.StringIO()
                with (
                    contextlib.redirect_stderr(stderr),
                    contextlib.redirect_stdout(io.StringIO()),
                    self.assertRaises(SystemExit) as raised,
                ):
                    main(["run", str(self.study_path), option, value])
                self.assertEqual(raised.exception.code, 2)
                self.assertIn(option, stderr.getvalue())
                self.assertIn(message, stderr.getvalue())
                self.assertNotIn("unrecognized arguments", stderr.getvalue())
                run.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_preserves_native_best_k_result(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        artifact = self._artifact()
        builder_type.return_value.build.return_value = artifact
        trials = [
            {"trial_id": 0, "status": "ok", "feasible": True, "objective": 1.5},
            {"trial_id": 2, "status": "ok", "feasible": True, "objective": 3.5},
        ]
        native_result = {
            "ok": True,
            "trials_out": "best-k",
            "best_k": 2,
            "trials": trials,
            "best_trial_id": 2,
            "best_value": 3.5,
            "summary": {"counts_by_status": {"ok": 3}, "best_k": trials},
        }
        run.side_effect = native_completion(
            subprocess.CompletedProcess(
                args=[], returncode=0, stdout=json.dumps(native_result), stderr=""
            )
        )
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            self.assertEqual(
                main(
                    [
                        "run",
                        str(self.study_path),
                        "--engine-root",
                        str(self.root),
                        "--native",
                        str(self.native),
                        "--trials-out",
                        "best-k",
                        "--best-k",
                        "2",
                    ]
                ),
                0,
            )
        run.assert_called_once()
        document = json.loads(stdout.getvalue())
        self.assertEqual({key: document[key] for key in native_result}, native_result)
        self.assertEqual(
            set(document) - set(native_result),
            {"study", "strategy_id", "dataset_id", "artifact"},
        )
        self.assertEqual(document["study"], str(self.study_path.resolve()))
        self.assertEqual(document["strategy_id"], "test")
        self.assertEqual(document["dataset_id"], "bars")
        self.assertEqual(document["artifact"]["artifact_key"], artifact.artifact_key)

    def _prepare(self, command: str) -> list[str]:
        """Write a study for the command, and return the command's arguments."""
        if command == "run":
            self._write_study()
            self._precompiled_run_artifact()
            return self._run_arguments("--output", str(self.root / "result.json"))
        self._write_study(walk_forward={"train": {"days": 10}, "test": {"days": 5}})
        self._precompiled_run_artifact()
        planner = self._record_planner("manifest.json")
        return self._walk_arguments("--window-plan", str(planner))

    def _in_a_process(
        self,
        arguments: list[str],
        does: str = "",
        *,
        sigint: str = "default_int_handler",
        one_stop_seconds: str = "float('inf')",
    ) -> tuple[int, str, str]:
        """Run the command with a stand-in for the native runner, both as programs."""
        self.native.write_text(_RUNNER, encoding="utf-8")
        command_line = _COMMAND_LINE.format(
            sigint=sigint, one_stop_seconds=one_stop_seconds
        )
        reader, writer = os.pipe()
        with os.fdopen(reader, "rb") as progress:
            try:
                completed = subprocess.run(
                    [
                        sys.executable,
                        "-c",
                        command_line,
                        *arguments,
                        "--progress-fd",
                        str(writer),
                    ],
                    env={**os.environ, "RUNNER_DOES": does},
                    capture_output=True,
                    text=True,
                    pass_fds=(writer,),
                )
            finally:
                os.close(writer)
            # The stand-in holds the other end, so this waits until it is gone, too.
            self.assertEqual(progress.read(), b"started\n", completed.stderr)
        return completed.returncode, completed.stdout, completed.stderr

    def test_runner_learns_who_started_it(self) -> None:
        # The native runner ends when that process does: tests/test_worker_processes.py.
        for command in ("run", "walk-forward"):
            with self.subTest(command=command):
                code, _, stderr = self._in_a_process(
                    self._prepare(command),
                    'end = int(os.environ["PINEFORGE_HPO_PARENT"] != str(command))',
                )
                self.assertEqual(code, 0, stderr)

    def test_stop_signal_ends_the_search_and_keeps_its_result(self) -> None:
        for command in ("run", "walk-forward"):
            arguments = self._prepare(command)
            for number in (signal.SIGINT, signal.SIGTERM):
                with self.subTest(command=command, signal=number.name):
                    # The second one comes at once, like that of `timeout`: one stop.
                    code, stdout, stderr = self._in_a_process(
                        arguments,
                        f"send({number.name}); hear(1); send({number.name}); end = 2",
                    )
                    self.assertEqual(code, 2, stderr)
                    self.assertEqual(json.loads(stdout)["heard"], [number])
                    if command == "run":
                        written = (self.root / "result.json").read_text(
                            encoding="utf-8"
                        )
                        self.assertEqual(written, stdout)

    def test_second_stop_signal_kills_a_runner_that_does_not_end(self) -> None:
        for command, message in (
            ("run", "native runner failed with exit -9"),
            ("walk-forward", "native runner was ended by signal 9"),
        ):
            with self.subTest(command=command):
                code, stdout, stderr = self._in_a_process(
                    self._prepare(command),
                    "send(SIGTERM); hear(1); send(SIGTERM); hear(2)",
                    one_stop_seconds="0",
                )
                self.assertEqual(code, 1, stderr)
                self.assertEqual(
                    json.loads(stdout)["failure"]["code"], "hpo_unclassified_error"
                )
                self.assertIn(message, stderr)

    def test_ignored_stop_signal_stays_ignored(self) -> None:
        for command in ("run", "walk-forward"):
            with self.subTest(command=command):
                code, stdout, stderr = self._in_a_process(
                    self._prepare(command),
                    "send(SIGINT); send(SIGTERM); hear(1)",
                    sigint="SIG_IGN",
                )
                self.assertEqual(code, 0, stderr)
                self.assertEqual(json.loads(stdout)["heard"], [signal.SIGTERM])

    def test_signal_handlers_are_replaced_only_while_the_runner_runs(self) -> None:
        from pineforge_hpo.cli import _native_process

        def handlers() -> list[object]:
            return [signal.getsignal(name) for name in (signal.SIGINT, signal.SIGTERM)]

        def start() -> None:
            with _native_process([sys.executable, "-c", ""]):
                meanwhile.append(handlers())

        before = handlers()
        meanwhile: list[list[object]] = []
        start()
        self.assertNotEqual(meanwhile.pop(), before)
        self.assertEqual(handlers(), before)
        # Outside of the main thread Python takes no handlers, but the runner must run.
        thread = threading.Thread(target=start)
        thread.start()
        thread.join()
        self.assertEqual(meanwhile, [before])

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_builds_once_and_emits_augmented_result(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        run.side_effect = native_completion(
            subprocess.CompletedProcess(
                args=[],
                returncode=0,
                stdout=json.dumps(
                    {
                        "ok": True,
                        "artifact_key": "a" * 64,
                        "best_trial_id": 0,
                        "best_value": 1.5,
                        "trials": [],
                    }
                ),
                stderr="",
            )
        )
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            exit_code = main(
                [
                    "run",
                    str(self.study_path),
                    "--engine-root",
                    str(self.root),
                    "--native",
                    str(self.native),
                ]
            )
        self.assertEqual(exit_code, 0)
        builder_type.return_value.build.assert_called_once()
        document = json.loads(stdout.getvalue())
        self.assertEqual(document["strategy_id"], "test")
        self.assertEqual(document["dataset_id"], "bars")
        self.assertEqual(document["artifact"]["artifact_key"], "a" * 64)
        self.assertFalse(document["artifact"]["cache_hit"])

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_public_prepare_run_does_not_launch_native(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        import pineforge_hpo

        builder_type.return_value.build.return_value = self._artifact()
        with (
            mock.patch.dict(os.environ, {"PINEFORGE_HPO_NATIVE": str(self.native)}),
            mock.patch("pineforge_hpo.cli.subprocess.run") as run_process,
            mock.patch("pineforge_hpo.cli.subprocess.Popen") as start_process,
        ):
            command, artifact = pineforge_hpo.prepare_run(
                self.study_path, self.root, self.root / "cache"
            )
        expected = _native_command(
            load_study_spec(self.study_path, require_files=True),
            native=self.native.resolve(),
            plugin=self._artifact().plugin_path,
            artifact_key="a" * 64,
        )
        self.assertEqual(command, expected)
        self.assertEqual(artifact["artifact_key"], "a" * 64)
        builder_type.return_value.build.assert_called_once()
        run.assert_not_called()
        run_process.assert_not_called()
        start_process.assert_not_called()

    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_prepare_run_checks_the_trial_limit_before_building(
        self, builder_type: mock.Mock
    ) -> None:
        import pineforge_hpo

        maximum = (1 << 64) - 1
        builder_type.return_value.build.return_value = self._artifact()
        self._write_study(sampler={"kind": "grid", "seed": 7, "trials": maximum})
        command, _ = pineforge_hpo.prepare_run(
            self.study_path, self.root, native=self.native
        )
        self.assertEqual(command[command.index("--max-trials") + 1], str(maximum))
        builder_type.reset_mock()

        self._write_study(sampler={"kind": "grid", "seed": 7, "trials": maximum + 1})
        with self.assertRaises((CliError, StudySpecError)) as raised:
            pineforge_hpo.prepare_run(self.study_path, self.root, native=self.native)
        self.assertIn("sampler.trials", str(raised.exception))
        self.assertIn(str(maximum), str(raised.exception))
        builder_type.assert_not_called()

    def test_part_trial_limit_names_the_largest_accepted_budget(self) -> None:
        maximum = (1 << 64) - 1
        options = self._run_arguments(
            "--study-dir", str(self.root / "study"), "--max-trials"
        )
        parser = _parser()
        self.assertEqual(
            parser.parse_args([*options, str(maximum)]).max_trials, maximum
        )
        stderr = io.StringIO()
        with (
            contextlib.redirect_stderr(stderr),
            self.assertRaises(SystemExit) as raised,
        ):
            parser.parse_args([*options, str(maximum + 1)])
        self.assertEqual(raised.exception.code, 2)
        self.assertIn("--max-trials", stderr.getvalue())
        self.assertIn(str(maximum), stderr.getvalue())

    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_prepare_exhaustive_continuation_uses_remaining_budget(
        self, builder_type: mock.Mock
    ) -> None:
        from pineforge_hpo.cli import prepare_run
        from pineforge_hpo.continuation import recorded_space

        parent = self.root / "parent.jsonl"
        parent.write_text(
            json.dumps(
                {
                    "trial_id": 7,
                    "status": "ok",
                    "feasible": True,
                    "objective": 1.0,
                    "parameters": {"Length": 2, "Threshold": 0.5},
                    "space": recorded_space(load_study_spec(self.study_path)),
                }
            )
        )
        self._write_study(
            sampler={
                "kind": "grid",
                "seed": 7,
                "trials": 5,
                "candidate_policy": "exhaustive",
            }
        )
        builder_type.return_value.build.return_value = self._artifact()
        command, _ = prepare_run(
            self.study_path, self.root, native=self.native, warm_start=parent
        )
        self.assertEqual(command[command.index("--max-trials") + 1], "5")
        self.assertEqual(command[command.index("--candidate-policy") + 1], "exhaustive")
        builder_type.return_value.build.assert_called_once()

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_goes_on_with_the_settings_that_are_left(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        from pineforge_hpo.continuation import recorded_space

        # The study file still asks for all six settings, as it did the first time.
        self._write_study(
            sampler={
                "kind": "grid",
                "seed": 7,
                "trials": 6,
                "candidate_policy": "exhaustive",
            }
        )
        builder_type.return_value.build.return_value = self._artifact()
        parent = self.root / "parent.jsonl"
        parent.write_text(
            json.dumps(
                {
                    "trial_id": 7,
                    "status": "ok",
                    "feasible": True,
                    "objective": 1.0,
                    "parameters": {"Length": 2, "Threshold": 0.5},
                    "space": recorded_space(load_study_spec(self.study_path)),
                }
            )
        )
        warm = ("--warm-start", str(parent))
        command = self._run_argv(run, *warm, "--max-trials", "5")
        self.assertEqual(command[command.index("--max-trials") + 1], "5")
        for other in ((), ("--max-trials", "4"), ("--max-trials", "6")):
            with self.subTest(other=other):
                stderr = io.StringIO()
                with (
                    contextlib.redirect_stdout(io.StringIO()),
                    contextlib.redirect_stderr(stderr),
                ):
                    self.assertEqual(main(self._run_arguments(*warm, *other)), 4)
                self.assertIn("finite budget does not fit", stderr.getvalue())

    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_prepare_leaves_a_study_folder_to_the_native_run(
        self, builder_type: mock.Mock
    ) -> None:
        from pineforge_hpo.cli import prepare_run

        # Two of six points make a part, and Python doesn't read the older study.
        self._write_study(
            sampler={
                "kind": "grid",
                "seed": 7,
                "trials": 2,
                "candidate_policy": "exhaustive",
            }
        )
        older = (self.root / "older.jsonl").resolve()
        older.write_text("no study\n", encoding="utf-8")
        folder = (self.root / "folder").resolve()
        builder_type.return_value.build.return_value = self._artifact()
        command, _ = prepare_run(
            self.study_path,
            self.root,
            native=self.native,
            warm_start=older,
            study_dir=folder,
        )
        self.assertEqual(command[command.index("--max-trials") + 1], "2")
        self.assertEqual(
            command[-4:], ["--warm-start", str(older), "--study-dir", str(folder)]
        )

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_forwards_the_study_folder_and_its_options(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        builder_type.return_value.build.return_value = self._artifact()
        folder = ["--study-dir", str((self.root / "folder").resolve())]
        todays = self._todays_argv()
        self.assertEqual(self._run_argv(run, *folder), [*todays, *folder])

        commit = ["--study-commit-seconds", "5.0"]
        flags = ["--keep-replaced", "--no-join", "--accept-new-strategy"]
        switch = ["--tpe-history-switch", "never"]
        command = self._run_argv(
            run, *switch, *flags, *commit, "--max-trials", "3", *folder
        )
        todays[todays.index("--max-trials") + 1] = "3"
        self.assertEqual(command, [*todays, *folder, *commit, *flags, *switch])
        # A stopped search without a folder goes on with the trials that are left.
        self.assertEqual(self._run_argv(run, "--max-trials", "3"), todays)

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_options_of_a_part_require_the_study_folder(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        for options in (
            ("--study-commit-seconds", "5"),
            ("--keep-replaced",),
            ("--no-join",),
            ("--accept-new-strategy",),
            ("--tpe-history-switch", "never"),
        ):
            with self.subTest(option=options[0]):
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    self.assertEqual(main(self._run_arguments(*options)), 1)
                failure = json.loads(stdout.getvalue())["failure"]
                self.assertEqual(failure["code"], "hpo_cli_usage")
                self.assertIn(f"{options[0]} requires --study-dir", stderr.getvalue())
        builder_type.assert_not_called()
        run.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_an_output_leaves_the_files_of_the_study_alone(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        folder = self.root / "folder"
        folder.mkdir()
        (self.root / "link.json").symlink_to(folder / "study.json")
        for name in (
            "folder/study.json",
            "folder/../folder/study.json",
            "folder/rows-0-99.pfr",
            "folder/tried-0-99.bits",
            "folder/tried-0-99.points",
            "folder/state-100.json",
            "folder/state-100-2.json.tmp",
            "link.json",
            # The folder of a new study isn't there yet, nor are its files.
            "new",
            "new/state-1.json",
        ):
            with self.subTest(output=name):
                stdout, stderr = io.StringIO(), io.StringIO()
                study = self.root / "new" if name.startswith("new") else folder
                arguments = self._run_arguments(
                    "--study-dir", str(study), "--output", f"{self.root}/{name}"
                )
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    self.assertEqual(main(arguments), 1)
                failure = json.loads(stdout.getvalue())["failure"]
                self.assertEqual(failure["code"], "hpo_cli_usage")
                self.assertIn(
                    "--output must not name a file of the study itself",
                    stderr.getvalue(),
                )
        builder_type.assert_not_called()
        run.assert_not_called()

    @mock.patch("pineforge_hpo.cli._run_native")
    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_an_empty_name_is_no_study_folder(
        self, builder_type: mock.Mock, run: mock.Mock
    ) -> None:
        from pineforge_hpo.cli import prepare_run

        # A script's unset variable must not begin a study in the current folder.
        stdout, stderr = io.StringIO(), io.StringIO()
        with (
            contextlib.redirect_stdout(stdout),
            contextlib.redirect_stderr(stderr),
        ):
            self.assertEqual(main(self._run_arguments("--study-dir", "")), 1)
        failure = json.loads(stdout.getvalue())["failure"]
        self.assertEqual(failure["code"], "hpo_cli_usage")
        self.assertIn("--study-dir takes a folder", stderr.getvalue())
        with self.assertRaisesRegex(CliError, "--study-dir takes a folder"):
            prepare_run(self.study_path, self.root, native=self.native, study_dir="")
        builder_type.assert_not_called()
        run.assert_not_called()

    @mock.patch("pineforge_hpo.cli.subprocess.run")
    def test_study_command_is_forwarded_unchanged(self, run: mock.Mock) -> None:
        run.return_value = subprocess.CompletedProcess([], 4)
        arguments = ["plan", "a folder", "--trials", "5", "--native", "not ours"]
        self.assertEqual(main(["study", "--native", str(self.native), *arguments]), 4)
        run.assert_called_once_with(
            [str(self.native.resolve()), "study", *arguments], check=False
        )

    def test_grid_continuous_real_is_rejected_before_native_execution(self) -> None:
        study = load_study_spec(self.study_path)
        parameter = study.strategy.search_space["Threshold"]
        object.__setattr__(parameter, "step", None)
        with self.assertRaisesRegex(CliError, "grid sampling a real requires step"):
            _native_command(
                study,
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

    def test_dlib_global_maps_to_native_and_accepts_continuous_real(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["sampler"] = {
            "kind": "dlib_global",
            "seed": 17,
            "trials": 24,
        }
        document["strategies"][0]["search_space"]["Threshold"].pop("step")
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

        study = load_study_spec(self.study_path)
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )

        self.assertEqual(command[command.index("--sampler") + 1], "dlib_global")
        real = command.index("--real-dim")
        self.assertEqual(command[real + 4], "continuous")

    def test_dlib_global_rejects_nonportable_seed(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["sampler"] = {
            "kind": "dlib_global",
            "seed": 17,
            "trials": 2,
        }
        self.study_path.write_text(json.dumps(document), encoding="utf-8")
        study = load_study_spec(self.study_path)
        object.__setattr__(study.sampler, "seed", 2_147_483_648)

        with self.assertRaisesRegex(CliError, "portable dlib_global seeding"):
            _native_command(
                study,
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

    def test_tpe_config_maps_to_native_flags_and_accepts_continuous_real(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["sampler"] = {
            "kind": "tpe",
            "seed": 17,
            "trials": 100,
            "config": {
                "startup_trials": 12,
                "ei_candidates": 48,
                "history_switch": 4096,
                "max_threads": 8,
                "gamma_fraction": 0.2,
                "gamma_cap": 30,
                "prior_weight": 2.5,
                "constant_liar": False,
            },
        }
        document["strategies"][0]["search_space"]["Threshold"].pop("step")
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

        study = load_study_spec(self.study_path)
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )

        self.assertEqual(command[command.index("--sampler") + 1], "tpe")
        expected = {
            "--tpe-startup-trials": "12",
            "--tpe-ei-candidates": "48",
            "--tpe-history-switch": "4096",
            "--tpe-max-threads": "8",
            "--tpe-gamma-fraction": "0.2",
            "--tpe-gamma-cap": "30",
            "--tpe-prior-weight": "2.5",
            "--tpe-constant-liar": "false",
        }
        for option, value in expected.items():
            self.assertEqual(command[command.index(option) + 1], value)
        real = command.index("--real-dim")
        self.assertEqual(command[real + 4], "continuous")

    def test_tpe_defaults_are_always_forwarded_to_native(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["sampler"] = {"kind": "tpe", "seed": 17, "trials": 100}
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

        study = load_study_spec(self.study_path)
        command = _native_command(
            study,
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )

        expected = {
            "--tpe-startup-trials": "10",
            "--tpe-ei-candidates": "24",
            "--tpe-gamma-fraction": "0.1",
            "--tpe-gamma-cap": "25",
            "--tpe-prior-weight": "1.0",
            "--tpe-constant-liar": "true",
        }
        for option, value in expected.items():
            self.assertEqual(command[command.index(option) + 1], value)
        self.assertNotIn("--tpe-history-switch", command)

    def test_log_dimensions_map_to_native_flags(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["sampler"] = {"kind": "tpe", "seed": 17, "trials": 100}
        document["strategies"][0]["search_space"] = {
            "Length": {
                "kind": "integer",
                "low": 1,
                "high": 1_000_000,
                "step": 1,
                "log": True,
            },
            "Threshold": {
                "kind": "real",
                "low": 1e-6,
                "high": 1e3,
                "log": True,
            },
        }
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

        command = _native_command(
            load_study_spec(self.study_path),
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )

        integer = command.index("--log-int-dim")
        self.assertEqual(command[integer + 1 : integer + 4], ["Length", "1", "1000000"])
        real = command.index("--log-real-dim")
        self.assertEqual(command[real + 1 : real + 4], ["Threshold", "1e-06", "1000.0"])
        self.assertNotIn("--int-dim", command)
        self.assertNotIn("--real-dim", command)

    def test_grid_accepts_log_integer_but_rejects_log_real(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        search_space = document["strategies"][0]["search_space"]
        search_space.pop("Threshold")
        search_space["Length"]["log"] = True
        self.study_path.write_text(json.dumps(document), encoding="utf-8")

        command = _native_command(
            load_study_spec(self.study_path),
            native=self.native,
            plugin=self.root / "strategy.dylib",
            artifact_key="a" * 64,
        )
        self.assertIn("--log-int-dim", command)

        search_space["Threshold"] = {
            "kind": "real",
            "low": 1e-3,
            "high": 1e3,
            "log": True,
        }
        self.study_path.write_text(json.dumps(document), encoding="utf-8")
        with self.assertRaisesRegex(CliError, "grid sampling a real requires step"):
            _native_command(
                load_study_spec(self.study_path),
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

    def test_native_failure_is_reported_without_json(self) -> None:
        artifact_path = self.root / "strategy.dylib"
        artifact_path.write_bytes(b"plugin")
        import hashlib

        (self.root / "manifest.json").write_text(
            json.dumps(
                {
                    "schema_version": 1,
                    "artifact_key": "a" * 64,
                    "request_key": "b" * 64,
                    "plugin_sha256": hashlib.sha256(b"plugin").hexdigest(),
                    "inputs": list(self._artifact().inputs),
                }
            ),
            encoding="utf-8",
        )
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        strategy = document["strategies"][0]
        strategy.pop("source")
        strategy["artifact"] = "strategy.dylib"
        self.study_path.write_text(json.dumps(document), encoding="utf-8")
        completed = subprocess.CompletedProcess(
            args=[], returncode=1, stdout="", stderr="bad plugin"
        )
        stderr = io.StringIO()
        with mock.patch(
            "pineforge_hpo.cli._run_native", side_effect=native_completion(completed)
        ):
            with contextlib.redirect_stderr(stderr):
                exit_code = main(
                    ["run", str(self.study_path), "--native", str(self.native)]
                )
        self.assertEqual(exit_code, 1)
        self.assertIn("native runner failed with exit 1: bad plugin", stderr.getvalue())

    def test_manifest_rejects_wrong_input_kind_and_bounds(self) -> None:
        study = load_study_spec(self.study_path)
        inputs = list(self._artifact().inputs)
        inputs[0] = {"title": "Length", "type": "float", "min": 2, "max": 3}
        with self.assertRaisesRegex(CliError, "kind 'integer'.*type 'float'"):
            _validate_manifest_inputs(study, inputs)

        inputs[0] = {"title": "Length", "type": "int", "min": 2, "max": 3}
        with self.assertRaisesRegex(CliError, "above the Pine input maximum"):
            _validate_manifest_inputs(study, inputs)

    def test_unsupported_overrides_fail_at_startup(self) -> None:
        study = load_study_spec(self.study_path)
        study.strategy.strategy_overrides["unknown"] = 1
        with self.assertRaisesRegex(CliError, "unsupported strategy overrides"):
            _native_command(
                study,
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

        study.strategy.strategy_overrides.pop("unknown")
        study.strategy.strategy_overrides["initial_capital"] = -1
        with self.assertRaisesRegex(CliError, "initial_capital must be positive"):
            _native_command(
                study,
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

    def test_categorical_abi_collision_is_rejected(self) -> None:
        document = json.loads(self.study_path.read_text(encoding="utf-8"))
        document["strategies"][0]["search_space"] = {
            "Threshold": {"kind": "categorical", "choices": [1, 1.0]}
        }
        document["strategies"][0]["fixed_inputs"] = {}
        self.study_path.write_text(json.dumps(document), encoding="utf-8")
        study = load_study_spec(self.study_path)
        with self.assertRaisesRegex(
            CliError, "collide after strategy ABI serialization"
        ):
            _native_command(
                study,
                native=self.native,
                plugin=self.root / "strategy.dylib",
                artifact_key="a" * 64,
            )

    def _record_planner(self, *documents: str) -> Path:
        """Write a planner library, and its identity into the strategy's documents."""
        planner = self.root / "planner.so"
        planner.write_bytes(b"abc")
        engine = {
            "version": "2.0.0",
            "abi_version": 10,
            "headers_sha256": "1" * 64,
            "static_library_sha256": "2" * 64,
        }
        host = {"system": platform.system(), "machine": platform.machine()}
        identity = {
            "request_identity": {"engine": engine, "platform": host},
            "window_plan": {
                "schema": "pineforge-hpo-window-plan/v1",
                "build_path": "/build-machine/lib/libpineforge_window_plan.so",
                "sha256": hashlib.sha256(b"abc").hexdigest(),
                "planner_abi_version": 1,
                **{f"engine_{name}": value for name, value in engine.items()},
                **{f"platform_{name}": value for name, value in host.items()},
                "self_test_id": "selected-plan-utc-six-hours/v3",
            },
        }
        for name in documents:
            path = self.root / name
            document = (
                json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
            )
            path.write_text(json.dumps({**document, **identity}), encoding="utf-8")
        return planner

    def _engine(self, version: str) -> Path:
        """An engine's folder, as far as a run with a named artifact looks at it."""
        engine = self.root / f"engine-{version}"
        header = engine / "include" / "pineforge" / "pineforge.h"
        header.parent.mkdir(parents=True, exist_ok=True)
        header.touch()
        (engine / "VERSION").write_text(version + "\n", encoding="utf-8")
        return engine

    def _walk_arguments(self, *options: str) -> list[str]:
        return [
            "walk-forward",
            str(self.study_path),
            "--engine-root",
            str(self._engine("2.0.0")),
            "--native",
            str(self.native),
            "--output-dir",
            str(self.root / "walk"),
            *options,
        ]

    def test_an_artifact_of_another_engine_runs_and_is_named(self) -> None:
        for command in ("run", "walk-forward"):
            arguments = self._prepare(command)
            self._record_planner("manifest.json")  # with engine 2.0.0
            for engine, differs in (
                (self._engine("2.0.0"), False),
                (self._engine("2.0.0-7-g0123abc"), False),
                (self._engine("2.1.0"), True),
                (self.root / "no-engine", False),
            ):
                with self.subTest(command=command, engine=engine.name):
                    code, stdout, stderr = self._in_a_process(
                        [*arguments, "--engine-root", str(engine)]
                    )
                    self.assertEqual(code, 0, stderr)
                    self.assertIn("options", json.loads(stdout))
                    self.assertEqual(
                        [line for line in stderr.splitlines() if "warning" in line],
                        [
                            "pineforge-hpo: warning: strategy_engine_version_differs: "
                            "This strategy was compiled with PineForge 2.0.0, and you are "
                            "running 2.1.0. A compiled strategy carries its engine inside, "
                            "so 2.0.0 does the reckoning here. Compile it again to get the "
                            "results of 2.1.0. Name the script as `source` in place of "
                            "`artifact`, or compile it again with `pineforge-hpo compile`."
                        ]
                        if differs
                        else [],
                    )

    def test_walk_forward_hands_the_section_and_the_options_to_the_runner(self) -> None:
        for section, lengths in (
            (
                {"train": {"months": 12}, "test": {"weeks": 8}},
                ["--wf-mode", "rolling", "--wf-train", "12mo", "--wf-test", "8w"],
            ),
            (
                {
                    "mode": "both",
                    "train": {"days": 90},
                    "test": {"bars": 500},
                    "step": {"bars": 250},
                    "gap": {"days": 0},
                    "start_ms": 1704067200000,
                    "end_ms": 1735689600000,
                    "warmup_bars": 200,
                    "train_warmup_bars": 0,
                },
                [
                    *("--wf-mode", "both", "--wf-train", "90d", "--wf-test", "500bars"),
                    *("--wf-step", "250bars", "--wf-gap", "0d"),
                    *("--wf-start-ms", "1704067200000", "--wf-end-ms", "1735689600000"),
                    *("--wf-warmup-bars", "200", "--wf-train-warmup-bars", "0"),
                ],
            ),
        ):
            with self.subTest(section=section):
                self._write_study(walk_forward=section)
                self._precompiled_run_artifact()
                planner = self._record_planner("manifest.json")
                options = [
                    *("--trials-out", "best-k", "--row-space", "hash"),
                    *("--max-recorded-space-bytes", "unlimited", "--best-k", "3"),
                    *("--no-improvement-trials", "4"),
                ]
                code, stdout, stderr = self._in_a_process(
                    self._walk_arguments("--window-plan", str(planner), *options)
                )
                self.assertEqual(code, 0, stderr)
                given = json.loads(stdout)["options"]
                progress = given.index("--progress-fd")
                del given[progress : progress + 2]
                study = _native_command(
                    load_study_spec(self.study_path, require_files=True),
                    native=self.native.resolve(),
                    plugin=(self.root / "strategy.dylib").resolve(),
                    artifact_key="a" * 64,
                )
                self.assertEqual(
                    given,
                    [
                        "walk-forward",
                        *study[2:],
                        "--output-dir",
                        str((self.root / "walk").resolve()),
                        *lengths,
                        "--window-plan",
                        str(planner.resolve()),
                        "--window-plan-sha256",
                        hashlib.sha256(b"abc").hexdigest(),
                        *options,
                    ],
                )

    def test_walk_forward_ends_as_its_runner_ends(self) -> None:
        arguments = self._prepare("walk-forward")
        for end in (0, 1, 2, 3):
            with self.subTest(end=end):
                code, stdout, stderr = self._in_a_process(arguments, f"end = {end}")
                self.assertEqual((code, stderr), (end, "a message\n"))
                self.assertEqual(json.loads(stdout)["options"][0], "walk-forward")
        code, stdout, stderr = self._in_a_process(
            arguments, "os.kill(os.getpid(), SIGKILL)"
        )
        self.assertEqual(code, 1)
        self.assertEqual(
            json.loads(stdout)["failure"],
            {
                "origin": "hpo",
                "code": "hpo_unclassified_error",
                "args": {},
                "exit_code": 1,
            },
        )
        self.assertIn("native runner was ended by signal 9", stderr)

    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_walk_forward_gives_an_older_artifact_its_planner(
        self, builder_type: mock.Mock
    ) -> None:
        from pineforge_hpo.cli import prepare_run

        self._write_study(walk_forward={"train": {"days": 10}, "test": {"days": 5}})
        builder = builder_type.return_value
        builder.build.return_value = self._artifact()
        builder.enrich_window_plan.side_effect = lambda *_, **__: self._record_planner(
            "manifest.json", "provenance.json"
        )
        planner = self.root / "planner.so"
        command, _ = prepare_run(
            self.study_path,
            self.root,
            native=self.native,
            output_dir=self.root / "walk",
            window_plan=planner,
        )
        builder.enrich_window_plan.assert_called_once_with(
            self._artifact(), explicit_path=planner.resolve()
        )
        self.assertEqual(
            command[-4:],
            [
                "--window-plan",
                str(planner.resolve()),
                "--window-plan-sha256",
                hashlib.sha256(b"abc").hexdigest(),
            ],
        )

    @mock.patch("pineforge_hpo.cli.subprocess.Popen")
    def test_walk_forward_takes_only_the_planner_that_the_artifact_records(
        self, start: mock.Mock
    ) -> None:
        self._write_study(walk_forward={"train": {"days": 10}, "test": {"days": 5}})
        self._precompiled_run_artifact()
        manifest = self.root / "manifest.json"
        without = manifest.read_bytes()
        planner = self._record_planner("manifest.json")
        recorded = manifest.read_bytes()
        for document, library, reason in (
            (without, b"abc", "window_plan_manifest_missing"),
            (recorded, b"abd", "window_plan_hash_mismatch"),
        ):
            with self.subTest(reason=reason):
                manifest.write_bytes(document)
                planner.write_bytes(library)
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    returned = main(self._walk_arguments("--window-plan", str(planner)))
                self.assertEqual(returned, 1)
                self.assertEqual(
                    json.loads(stdout.getvalue())["failure"],
                    {
                        "origin": "hpo",
                        "code": "hpo_walkforward_unavailable",
                        "args": {"reason": reason},
                        "exit_code": 1,
                    },
                )
                self.assertNotIn("Traceback", stderr.getvalue())
                start.assert_not_called()

    @mock.patch("pineforge_hpo.cli.ArtifactBuilder")
    def test_run_and_walk_forward_refuse_each_others_studies(
        self, builder_type: mock.Mock
    ) -> None:
        for section, arguments, message in (
            (
                {"train": {"days": 10}, "test": {"days": 5}},
                self._run_arguments(),
                "this study has a walk_forward section: use "
                "`pineforge-hpo walk-forward STUDY --output-dir DIR`",
            ),
            (
                None,
                self._walk_arguments(),
                "walk-forward needs a walk_forward section in the study, "
                "which says how to cut the price file",
            ),
        ):
            with self.subTest(section=section):
                self._write_study(walk_forward=section)
                stdout, stderr = io.StringIO(), io.StringIO()
                with (
                    contextlib.redirect_stdout(stdout),
                    contextlib.redirect_stderr(stderr),
                ):
                    self.assertEqual(main(arguments), 1)
                self.assertEqual(
                    json.loads(stdout.getvalue())["failure"],
                    {
                        "origin": "hpo",
                        "code": "hpo_cli_usage",
                        "args": {},
                        "exit_code": 1,
                    },
                )
                self.assertEqual(stderr.getvalue(), f"pineforge-hpo: {message}\n")
                builder_type.assert_not_called()


if __name__ == "__main__":
    unittest.main()
