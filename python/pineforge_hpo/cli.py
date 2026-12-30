"""Command-line orchestration for PineScript artifacts and native HPO studies."""

from __future__ import annotations

import argparse
import codecs
import contextlib
import ctypes
import hashlib
import json
import locale
import math
import os
from pathlib import Path
import re
import selectors
import shlex
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
import time
from typing import TYPE_CHECKING, Any, BinaryIO, Callable, Iterator, Mapping, Sequence

if TYPE_CHECKING:
    from .native_identity import ProducerValues

from . import __version__
from ._editor import editor_text
from .artifact import (
    ArtifactBuildError,
    ArtifactBuilder,
    StrategyArtifact,
    _plugin_abi_version,
    _require_wrapper_codegen_identity,
    _wrapper_bypass_error,
    engine_version,
)
from .continuation import (
    SPACE_EXHAUSTED_EXIT,
    WARM_START_EXIT,
    SpaceExhaustedError,
    WarmStartError,
    cardinality,
    space_info,
    is_binary_warm,
    is_long_json_warm,
    warm_start_metadata,
)
from .study_spec import (
    ParameterSpec,
    StudySpec,
    StudySpecError,
    TpeSamplerConfig,
    ValidationIssue,
    WalkForwardSpec,
    load_study_spec,
)
from .transpile import legacy_input_kind_version
from .warm_binary import MAGIC as _WARM_MAGIC
from .window_plan import (
    WindowPlanError,
    require_window_plan_block,
    resolve_window_plan_path,
    verify_window_plan,
)
from .error import HpoError, failure_document

_UINT64_MAX = (1 << 64) - 1


class CliError(HpoError, RuntimeError):
    """A user-facing CLI configuration or execution error."""

    code = "hpo_cli_usage"


def _cli_error(code: str, args: dict[str, Any], message: str) -> CliError:
    return CliError(message).with_failure(code, args)


class _PublicationState:
    def __init__(self) -> None:
        self.started = False


def _setting_error(
    entrypoint: str, reason: str, message: str, input_title: str | None = None
) -> CliError:
    arguments = {"entrypoint": entrypoint, "reason": reason}
    if input_title is not None:
        arguments["input"] = input_title
    return CliError(message).with_failure("setting_rejected", arguments, "engine")


class _FailureArgumentParser(argparse.ArgumentParser):
    def error(self, message: str) -> None:
        error = CliError(message)
        print(json.dumps(failure_document(error, 2), separators=(",", ":")))
        super().error(message)


def _repository_root() -> Path:
    return Path(__file__).resolve().parents[2]


def _resolve_engine_root(value: str | None) -> Path:
    if value:
        resolved = Path(value).expanduser().resolve()
        if (resolved / "include" / "pineforge" / "pineforge.h").is_file():
            return resolved
        raise _cli_error(
            "hpo_toolchain_unavailable",
            {"reason": "configuration"},
            f"--engine-root is not a pineforge-engine tree: {resolved}",
        )
    environment = os.environ.get("PINEFORGE_ENGINE_ROOT")
    if environment:
        resolved = Path(environment).expanduser().resolve()
        if (resolved / "include" / "pineforge" / "pineforge.h").is_file():
            return resolved
        raise _cli_error(
            "hpo_toolchain_unavailable",
            {"reason": "configuration"},
            f"PINEFORGE_ENGINE_ROOT is not a pineforge-engine tree: {resolved}",
        )
    root = _repository_root()
    for candidate in (
        root / "external" / "pineforge-engine",
        root.parent / "pineforge-engine",
    ):
        resolved = candidate.resolve()
        if (resolved / "include" / "pineforge" / "pineforge.h").is_file():
            return resolved
    raise _cli_error(
        "hpo_toolchain_unavailable",
        {"reason": "native_runner"},
        "pineforge-engine was not found; initialize external/pineforge-engine, "
        "pass --engine-root, or set PINEFORGE_ENGINE_ROOT",
    )


def _resolve_native(value: str | None) -> Path:
    if value:
        resolved = Path(value).expanduser().resolve()
        if resolved.is_file() and os.access(resolved, os.X_OK):
            return resolved
        raise _cli_error(
            "hpo_toolchain_unavailable",
            {"reason": "native_runner"},
            f"--native is not an executable file: {resolved}",
        )
    environment = os.environ.get("PINEFORGE_HPO_NATIVE")
    if environment:
        resolved = Path(environment).expanduser().resolve()
        if resolved.is_file() and os.access(resolved, os.X_OK):
            return resolved
        raise _cli_error(
            "hpo_toolchain_unavailable",
            {"reason": "native_runner"},
            f"PINEFORGE_HPO_NATIVE is not executable: {resolved}",
        )
    root = _repository_root()
    candidates = (
        root / "build" / "bin" / "pineforge-hpo-native",
        root / "build-release" / "bin" / "pineforge-hpo-native",
        root / "build-mvp" / "bin" / "pineforge-hpo-native",
    )
    for candidate in candidates:
        resolved = candidate.expanduser().resolve()
        if resolved.is_file() and os.access(resolved, os.X_OK):
            return resolved
    from_path = shutil.which("pineforge-hpo-native")
    if from_path:
        return Path(from_path).resolve()
    raise _cli_error(
        "hpo_toolchain_unavailable",
        {"reason": "native_runner"},
        "pineforge-hpo-native was not found; build the CMake target, pass --native, "
        "or set PINEFORGE_HPO_NATIVE",
    )


def _file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _abi_scalar(value: object, *, where: str) -> str:
    if value is None:
        raise _cli_error(
            "hpo_study_spec_invalid", {"reason": "input"}, f"{where} cannot be null"
        )
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, float):
        return format(value, ".17g")
    if isinstance(value, (str, int)):
        return str(value)
    raise _cli_error(
        "hpo_study_spec_invalid",
        {"reason": "artifact_metadata"},
        f"{where} must be a JSON scalar",
    )


def _artifact_json(artifact: StrategyArtifact) -> dict[str, Any]:
    return {
        "artifact_key": artifact.artifact_key,
        "request_key": artifact.request_key,
        "plugin": str(artifact.plugin_path),
        "generated_cpp": str(artifact.generated_cpp_path),
        "manifest": str(artifact.manifest_path),
        "provenance": str(artifact.provenance_path),
        "cache_hit": artifact.cache_hit,
    }


def _precompiled_artifact(
    path: Path,
) -> tuple[dict[str, Any], tuple[Mapping[str, Any], ...]]:
    manifest_path = path.parent / "manifest.json"
    if not manifest_path.is_file():
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            "a precompiled strategy requires its adjacent manifest.json so "
            "input names and types can be validated",
        )
    try:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as error:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"cannot read artifact manifest {manifest_path}: {error}",
        ) from error
    if not isinstance(manifest, Mapping) or manifest.get("schema_version") != 1:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"unsupported artifact manifest: {manifest_path}",
        )
    expected_sha256 = manifest.get("plugin_sha256")
    actual_sha256 = _file_sha256(path)
    if expected_sha256 != actual_sha256:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"precompiled plugin hash does not match {manifest_path}",
        )
    raw_inputs = manifest.get("inputs")
    if not isinstance(raw_inputs, list) or not all(
        isinstance(item, Mapping) for item in raw_inputs
    ):
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"artifact manifest has an invalid input list: {manifest_path}",
        )
    artifact_key = manifest.get("artifact_key")
    request_key = manifest.get("request_key")
    if not isinstance(artifact_key, str) or len(artifact_key) != 64:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"artifact manifest has an invalid artifact key: {manifest_path}",
        )
    provenance_path = path.parent / "provenance.json"
    _artifact_input_metadata(manifest_path)
    if provenance_path.is_file():
        try:
            provenance = json.loads(provenance_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeError, ValueError) as error:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "study"},
                f"cannot read artifact provenance {provenance_path}: {error}",
            ) from error
        if not isinstance(provenance, Mapping) or any(
            provenance.get(field) != manifest.get(field)
            or type(provenance.get(field)) is not type(manifest.get(field))
            for field in (
                "input_kind_schema",
                "request_identity",
                "artifact_key",
                "plugin_sha256",
            )
        ):
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"artifact manifest disagrees with provenance: {provenance_path}",
            )
    generated_cpp_path = path.parent / "generated.cpp"
    artifact = {
        "artifact_key": artifact_key,
        "request_key": request_key if isinstance(request_key, str) else None,
        "plugin": str(path),
        "generated_cpp": (
            str(generated_cpp_path) if generated_cpp_path.is_file() else None
        ),
        "manifest": str(manifest_path),
        "provenance": str(provenance_path) if provenance_path.is_file() else None,
        "cache_hit": True,
    }
    return artifact, tuple(dict(item) for item in raw_inputs)


def _note_other_engine(artifact: Mapping[str, Any], engine_root: str | None) -> None:
    """Say so when a strategy that the study names was compiled with another engine.

    The run goes on. Without an engine here there is nothing to compare it with.
    """
    try:
        manifest = json.loads(Path(artifact["manifest"]).read_text(encoding="utf-8"))
        inside, here = (
            re.match(r"\d+\.\d+\.\d+", version)
            for version in (
                manifest["request_identity"]["engine"]["version"],
                engine_version(_resolve_engine_root(engine_root)),
            )
        )
    except (HpoError, OSError, ValueError, KeyError, TypeError):
        return
    if not inside or not here or inside[0] == here[0]:
        return
    print(
        "pineforge-hpo: warning: strategy_engine_version_differs: This strategy was "
        f"compiled with PineForge {inside[0]}, and you are running {here[0]}. A "
        f"compiled strategy carries its engine inside, so {inside[0]} does the "
        f"reckoning here. Compile it again to get the results of {here[0]}. Name the "
        "script as `source` in place of `artifact`, or compile it again with "
        "`pineforge-hpo compile`.",
        file=sys.stderr,
        flush=True,
    )


def _same_scalar(left: object, right: object) -> bool:
    if _is_number(left) and _is_number(right):
        return (
            (not isinstance(left, float) or math.isfinite(left))
            and (not isinstance(right, float) or math.isfinite(right))
            and left == right
        )
    return type(left) is type(right) and left == right


def _is_number(value: object) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _value_matches_input_type(value: object, input_type: str) -> bool:
    if input_type == "int":
        return isinstance(value, int) and not isinstance(value, bool)
    if input_type == "color":
        return (
            isinstance(value, int)
            and not isinstance(value, bool)
            and 0 <= value <= 0xFFFFFFFF
        )
    if input_type == "float":
        return _is_number(value)
    if input_type == "bool":
        return isinstance(value, bool)
    if input_type in {"string", "source", "symbol"}:
        return isinstance(value, str)
    if input_type == "enum":
        return value is not None and isinstance(value, (str, int, float, bool))
    return False


def _validate_symbol_option_list(
    parameter: ParameterSpec,
    manifest: Mapping[str, Any],
    *,
    where: str,
) -> tuple[str, ...] | None:
    """Validate an input.symbol option list without lifting the D7 admission refusal.

    Older manifests do not carry an option list, so they keep the existing D7
    diagnostic.
    When the list is present, validate its physical declaration order and the selected
    categorical domain before the refusal. This keeps the future public seam fail-closed
    without inventing a symbol registry.
    """

    if "options" not in manifest:
        return None
    options = manifest.get("options")
    prefix = f"{where}: HPO over input.symbol is refused (D7)"
    if not isinstance(options, list) or not options:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"{prefix}: options must be a non-empty array",
        )
    normalized: list[str] = []
    seen: set[str] = set()
    for index, option in enumerate(options):
        if not isinstance(option, str) or not option:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"{prefix}: options[{index}] must be non-empty text",
            )
        if option in seen:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"{prefix}: duplicate option {option!r}",
            )
        seen.add(option)
        normalized.append(option)
    if parameter.kind != "categorical":
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"{prefix}: search_space must be categorical",
        )
    choices = parameter.choices
    if any(not isinstance(choice, str) or not choice for choice in choices):
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"{prefix}: search choices must be non-empty text",
        )
    if len(set(choices)) != len(choices):
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"{prefix}: search choices contain duplicates",
        )
    if tuple(choices) != tuple(normalized):
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "artifact_metadata"},
            f"{prefix}: search choices must match manifest options in "
            "declaration order",
        )
    return tuple(normalized)


def _validate_value_against_manifest(
    value: object,
    manifest: Mapping[str, Any],
    *,
    where: str,
    option_values: Sequence[str] | None = None,
    enum_ordinal: bool = False,
) -> None:
    input_type = manifest.get("type")
    if not isinstance(input_type, str) or not _value_matches_input_type(
        value, input_type
    ):
        raise _setting_error(
            "strategy_set_input",
            {
                "int": "expected_integer",
                "color": "expected_integer",
                "float": "expected_finite_decimal",
                "bool": "invalid_boolean",
            }.get(input_type, "unparseable_value")
            if isinstance(input_type, str)
            else "unparseable_value",
            f"{where} is incompatible with Pine input type {input_type!r}",
            manifest.get("title"),
        )
    if _is_number(value):
        minimum = manifest.get("min")
        maximum = manifest.get("max")
        if _is_number(minimum) and value < minimum:
            raise _setting_error(
                "strategy_set_input",
                "value_below_minimum",
                f"{where} is below the Pine input minimum {minimum}",
                manifest.get("title"),
            )
        if _is_number(maximum) and value > maximum:
            raise _setting_error(
                "strategy_set_input",
                "value_above_maximum",
                f"{where} is above the Pine input maximum {maximum}",
                manifest.get("title"),
            )
    options = manifest.get("options")
    if enum_ordinal and input_type == "enum" and isinstance(options, list):
        # An enum input's categorical choice is one of two forms: the member's
        # tag or the member's ordinal, its index in the enum declaration. From
        # codegen 1.4.0 on the manifest lists an enum's options as their string
        # tags, which the native runner accepts directly, so a tag needs no
        # receipt: it is accepted iff it is exactly one of the manifest options
        # and reaches the runner unchanged. An ordinal needs the parallel
        # `option_values` the compiled plugin reports in its settings receipt,
        # whose positions equal the declaration indices only for a fully listed
        # enum; with no receipt to read there is nothing to check an ordinal
        # against and the study is refused rather than validated against a
        # guess. HPO itself refuses a boolean or a float as an enum choice, so
        # neither form is offered to the engine.
        if isinstance(value, str):
            if value in options:
                return
        elif isinstance(value, int) and not isinstance(value, bool):
            if option_values is None:
                raise _cli_error(
                    "hpo_study_spec_invalid",
                    {"reason": "artifact_metadata"},
                    f"{where}: the enum ordinals for input "
                    f"{manifest.get('title')!r} cannot be read from the strategy's "
                    "settings receipt; rebuild the strategy with codegen >= 1.4.0",
                )
            if str(value) in option_values:
                return
        raise _setting_error(
            "strategy_set_input",
            "invalid_input_option",
            f"{where} is not one of the Pine input options",
            manifest.get("title"),
        )
    if isinstance(options, list) and not any(
        _same_scalar(value, option) for option in options
    ):
        raise _setting_error(
            "strategy_set_input",
            "invalid_input_option",
            f"{where} is not one of the Pine input options",
            manifest.get("title"),
        )


def _validate_strategy_overrides(study: StudySpec) -> None:
    overrides = study.strategy.strategy_overrides
    numeric = {"initial_capital", "commission_value", "default_qty_value"}
    integer = {"pyramiding", "slippage"}
    boolean = {"process_orders_on_close", "calc_on_order_fills"}
    enum_values = {
        "default_qty_type": {
            "fixed",
            "strategy.fixed",
            "0",
            "percent_of_equity",
            "strategy.percent_of_equity",
            "1",
            "cash",
            "strategy.cash",
            "2",
        },
        "commission_type": {
            "percent",
            "strategy.commission.percent",
            "0",
            "cash_per_order",
            "strategy.commission.cash_per_order",
            "1",
            "cash_per_contract",
            "strategy.commission.cash_per_contract",
            "2",
        },
        "close_entries_rule": {"FIFO", "fifo", "ANY", "any", "0", "1"},
    }
    allowed = numeric | integer | boolean | set(enum_values)
    unknown = sorted(set(overrides) - allowed)
    if unknown:
        raise _setting_error(
            "strategy_set_override",
            "unknown_key",
            "unsupported strategy overrides: " + ", ".join(unknown),
        )
    for name, value in overrides.items():
        text = _abi_scalar(value, where=f"strategy_overrides.{name}")
        if name in numeric:
            try:
                parsed = float(text)
            except ValueError as error:
                raise _setting_error(
                    "strategy_set_override",
                    "unparseable_value",
                    f"strategy_overrides.{name} must be numeric",
                ) from error
            if not math.isfinite(parsed):
                raise _setting_error(
                    "strategy_set_override",
                    "expected_finite_decimal",
                    f"strategy_overrides.{name} must be finite",
                )
            if name in {"initial_capital", "default_qty_value"} and parsed <= 0:
                raise _cli_error(
                    "hpo_study_spec_invalid",
                    {"reason": "overrides"},
                    f"strategy_overrides.{name} must be positive",
                )
            if name == "commission_value" and parsed < 0:
                raise _cli_error(
                    "hpo_study_spec_invalid",
                    {"reason": "overrides"},
                    "strategy_overrides.commission_value must be non-negative",
                )
        elif name in integer:
            if re.fullmatch(r"[+-]?\d+", text) is None:
                raise _setting_error(
                    "strategy_set_override",
                    "unparseable_value",
                    f"strategy_overrides.{name} must be an integer",
                )
            if int(text) < 0:
                raise _cli_error(
                    "hpo_study_spec_invalid",
                    {"reason": "overrides"},
                    f"strategy_overrides.{name} must be non-negative",
                )
        elif name in boolean and text not in {"true", "false", "1", "0"}:
            raise _setting_error(
                "strategy_set_override",
                "invalid_boolean",
                f"strategy_overrides.{name} must be true/false or 1/0",
            )
        elif name in enum_values and text not in enum_values[name]:
            raise _setting_error(
                "strategy_set_override",
                "invalid_enum_option",
                f"strategy_overrides.{name} has an unsupported value",
            )


def _artifact_input_metadata(path: Path) -> tuple[str | None, bool]:
    try:
        manifest = json.loads(path.read_text(encoding="utf-8"))
        if not isinstance(manifest, dict):
            return None, False
        marker = manifest.get("input_kind_schema")
        kinds_emitted = type(marker) is int and marker == 1
        identity = manifest.get("request_identity")
        codegen = identity.get("codegen") if isinstance(identity, dict) else None
        version = codegen.get("version") if isinstance(codegen, dict) else None
        recorded_version = version if isinstance(version, str) else None
        if kinds_emitted and legacy_input_kind_version(recorded_version):
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                "input_kind_schema: 1 contradicts recorded codegen version "
                f"{recorded_version}; codegen >= 1.1.0 is required",
            )
        return recorded_version, kinds_emitted
    except (OSError, UnicodeError, ValueError, KeyError, TypeError):
        return None, False


_SETTINGS_ABI = 10
_SETTINGS_OK = 0
_SETTINGS_BUFFER_TOO_SMALL = 4


def _plugin_option_values(plugin: Path) -> dict[str, tuple[str, ...]] | None:
    """Read every input's option ordinals from a compiled strategy plugin.

    The plugin's settings receipt (`strategy_get_effective_settings`) lists each
    declared input's `options` and the parallel `option_values`; for an enum
    input those are the members' declaration indices, which the codegen manifest
    does not carry. The plugin is a self-contained shared object, loaded the way
    the artifact builder validates it, and the receipt is read from a fresh
    strategy without running a trial. A plugin that does not export the receipt,
    or one whose receipt cannot be read, yields None, which makes an enum
    search dimension fail closed in the validator.
    """
    try:
        library = ctypes.CDLL(str(plugin), mode=getattr(ctypes, "RTLD_LOCAL", 0))
    except OSError:
        return None
    if _plugin_abi_version(library) != _SETTINGS_ABI:
        return None

    create = getattr(library, "strategy_create_checked", None)
    read = getattr(library, "strategy_get_effective_settings", None)
    if create is None or read is None:
        return None
    create.argtypes = [
        ctypes.c_char_p,
        ctypes.POINTER(ctypes.c_void_p),
        ctypes.c_char_p,
        ctypes.c_size_t,
    ]
    create.restype = ctypes.c_int
    read.argtypes = [
        ctypes.c_void_p,
        ctypes.c_char_p,
        ctypes.c_size_t,
        ctypes.POINTER(ctypes.c_size_t),
        ctypes.c_char_p,
        ctypes.c_size_t,
    ]
    read.restype = ctypes.c_int
    release = getattr(library, "strategy_free", None)
    error = ctypes.create_string_buffer(256)
    strategy = ctypes.c_void_p()
    if create(None, ctypes.byref(strategy), error, len(error)) != _SETTINGS_OK:
        return None
    if not strategy.value:
        return None
    try:
        required = ctypes.c_size_t()
        if (
            read(strategy, None, 0, ctypes.byref(required), error, len(error))
            != _SETTINGS_BUFFER_TOO_SMALL
        ):
            return None
        if required.value == 0:
            return None
        buffer = ctypes.create_string_buffer(required.value)
        if (
            read(
                strategy,
                buffer,
                required.value,
                ctypes.byref(required),
                error,
                len(error),
            )
            != _SETTINGS_OK
        ):
            return None
        document = json.loads(buffer.value.decode("utf-8"))
    except (ValueError, UnicodeError, OSError):
        return None
    finally:
        if release is not None:
            release.argtypes = [ctypes.c_void_p]
            release.restype = None
            release(strategy)
    entries = document.get("inputs") if isinstance(document, dict) else None
    if not isinstance(entries, list):
        return None
    values: dict[str, tuple[str, ...]] = {}
    for entry in entries:
        if not isinstance(entry, dict):
            return None
        name = entry.get("name")
        options = entry.get("option_values")
        if (
            not isinstance(name, str)
            or not isinstance(options, list)
            or not all(isinstance(option, str) for option in options)
        ):
            return None
        values[name] = tuple(options)
    return values


def _enum_ordinals_needed(
    study: StudySpec, inputs: Sequence[Mapping[str, Any]]
) -> bool:
    """True when a search dimension needs the plugin's declared enum ordinals.

    Only a categorical search dimension whose artifact manifest entry is an enum
    with an `options` list and whose choices include a non-tag (ordinal) value is
    checked against the receipt, so only that shape justifies loading the
    plugin. A study whose enum choices are all tag strings never does, because a
    tag is checked against the manifest options alone; numeric, boolean, string
    and source dimensions never do either.
    """
    by_title: dict[str, Mapping[str, Any]] = {}
    for item in inputs:
        title = item.get("title")
        if isinstance(title, str):
            by_title[title] = item
    for name, parameter in study.strategy.search_space.items():
        if parameter.kind != "categorical":
            continue
        manifest = by_title.get(name)
        if manifest is None or manifest.get("type") != "enum":
            continue
        if not isinstance(manifest.get("options"), list):
            continue
        if any(not isinstance(choice, str) for choice in parameter.choices):
            return True
    return False


def _validate_manifest_inputs(
    study: StudySpec,
    inputs: Sequence[Mapping[str, Any]],
    *,
    codegen_version: str | None = None,
    input_kinds_emitted: bool = False,
    option_values: Mapping[str, Sequence[str]] | None = None,
) -> None:
    requested = set(study.strategy.search_space) | set(study.strategy.fixed_inputs)
    by_title: dict[str, Mapping[str, Any]] = {}
    for item in inputs:
        title = item.get("title")
        if isinstance(title, str) and not title and title not in requested:
            continue
        if not isinstance(title, str) or not title:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                "artifact input manifest contains an invalid title",
            )
        if title in by_title and title in requested:
            raise _setting_error(
                "strategy_set_input",
                "ambiguous_key",
                f"artifact input manifest contains duplicate title {title!r}",
                title,
            )
        by_title[title] = item
    unknown = sorted(requested - set(by_title))
    if unknown:
        raise _setting_error(
            "strategy_set_input",
            "unknown_key",
            "StudySpec references inputs not emitted by pineforge-codegen-oss: "
            + ", ".join(unknown),
        )
    for name, parameter in study.strategy.search_space.items():
        manifest = by_title[name]
        input_type = manifest.get("type")
        if input_type == "string" and not input_kinds_emitted:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"search_space.{name}: manifest cannot rule out input.symbol (D7); "
                "manifest not stamped kind-capable by pineforge-hpo's builder; "
                "rebuild the artifact with pineforge-hpo >= 0.8.0 and codegen >= 1.1.0; "
                f"codegen version {codegen_version or 'unknown'}",
            )
        if manifest.get("kind") == "symbol" or manifest.get("type") == "symbol":
            _validate_symbol_option_list(
                parameter, manifest, where=f"search_space.{name}"
            )
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"search_space.{name}: HPO over input.symbol is refused (D7); "
                "only fixed other-symbol reads are supported",
            )
        input_kind = manifest.get("kind")
        if input_type == "string" and input_kind not in (
            None,
            "string",
            "color",
            "timeframe",
            "session",
            "text_area",
        ):
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"search_space.{name}: manifest cannot rule out input.symbol (D7); "
                f"unrecognized input kind {input_kind!r}; "
                f"codegen version {codegen_version or 'unknown'}",
            )
        if parameter.kind == "categorical":
            declared_ordinals = option_values.get(name) if option_values else None
            for index, choice in enumerate(parameter.choices):
                _validate_value_against_manifest(
                    choice,
                    manifest,
                    where=f"search_space.{name}.choices[{index}]",
                    option_values=declared_ordinals,
                    enum_ordinal=True,
                )
            continue
        expected_kind = {
            "int": "integer",
            "color": "integer",
            "float": "real",
            "bool": "boolean",
        }.get(input_type)
        if expected_kind != parameter.kind:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "artifact_metadata"},
                f"search_space.{name} kind {parameter.kind!r} is incompatible "
                f"with Pine input type {input_type!r}",
            )
        if parameter.low is not None:
            _validate_value_against_manifest(
                parameter.low, manifest, where=f"search_space.{name}.low"
            )
        if parameter.high is not None:
            _validate_value_against_manifest(
                parameter.high, manifest, where=f"search_space.{name}.high"
            )
    for name, value in study.strategy.fixed_inputs.items():
        _validate_value_against_manifest(
            value, by_title[name], where=f"fixed_inputs.{name}"
        )
    _validate_strategy_overrides(study)


def _add_dimension(command: list[str], name: str, parameter: ParameterSpec) -> None:
    if parameter.kind == "integer":
        if parameter.log:
            command.extend(
                (
                    "--log-int-dim",
                    name,
                    str(parameter.low),
                    str(parameter.high),
                )
            )
            return
        command.extend(
            (
                "--int-dim",
                name,
                str(parameter.low),
                str(parameter.high),
                str(parameter.step),
            )
        )
        return
    if parameter.kind == "real":
        if parameter.log:
            command.extend(
                (
                    "--log-real-dim",
                    name,
                    str(parameter.low),
                    str(parameter.high),
                )
            )
            return
        command.extend(
            (
                "--real-dim",
                name,
                str(parameter.low),
                str(parameter.high),
                "continuous" if parameter.step is None else str(parameter.step),
            )
        )
        return
    if parameter.kind == "boolean":
        command.extend(("--bool-dim", name))
        return
    if parameter.kind == "categorical":
        serialized: set[str] = set()
        for index, choice in enumerate(parameter.choices):
            value = _abi_scalar(choice, where=f"search_space.{name}.choices[{index}]")
            if value in serialized:
                raise _cli_error(
                    "hpo_study_spec_invalid",
                    {"reason": "input"},
                    f"search_space.{name}: choices collide after strategy ABI serialization",
                )
            serialized.add(value)
            if isinstance(choice, bool):
                option = "--categorical-bool-choice"
            elif isinstance(choice, int):
                option = "--categorical-int-choice"
            elif isinstance(choice, float):
                option = "--categorical-real-choice"
            else:
                option = "--categorical-choice"
            command.extend((option, name, value))
        return
    raise _cli_error(
        "hpo_study_spec_invalid",
        {"reason": "input"},
        f"search_space.{name}: unsupported kind {parameter.kind!r}",
    )


def _native_command(
    study: StudySpec,
    *,
    native: Path,
    plugin: Path,
    artifact_key: str,
) -> list[str]:
    if study.sampler.kind not in {
        "grid",
        "random",
        "dlib_global",
        "tpe",
        "candidates",
        "sobol",
    }:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "sampler"},
            "the executable supports sampler.kind=grid, random, dlib_global, tpe, "
            "candidates, or sobol",
        )
    if study.sampler.kind == "dlib_global" and study.sampler.seed > 2_147_483_647:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "sampler"},
            "sampler.seed must be <= 2147483647 for portable dlib_global seeding",
        )
    if len(study.strategy.dataset_ids) != 1:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "study"},
            "the executable MVP requires exactly one dataset per strategy",
        )
    if len(study.datasets) != 1:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "study"},
            "the executable MVP requires exactly one dataset per study",
        )
    _validate_strategy_overrides(study)

    datasets = {dataset.id: dataset for dataset in study.datasets}
    dataset = datasets[study.strategy.dataset_ids[0]]
    command = [
        str(native),
        "run",
        "--strategy",
        str(plugin),
        "--ohlcv-bin" if dataset.ohlcv_bin is not None else "--ohlcv",
        str(dataset.ohlcv_bin if dataset.ohlcv_bin is not None else dataset.ohlcv),
        "--objective",
        study.objective.expression,
        "--sampler",
        study.sampler.kind,
        "--candidate-policy",
        study.sampler.candidate_policy,
        "--max-trials",
        str(study.sampler.trials),
        "--seed",
        str(study.sampler.seed),
        "--workers",
        str(study.execution.workers),
        "--direction",
        study.objective.direction,
        "--input-tf",
        dataset.input_tf,
        "--script-tf",
        dataset.script_tf,
        "--chart-timezone",
        dataset.chart_timezone,
        "--artifact-key",
        artifact_key,
        "--division-by-zero",
        "ieee" if study.objective.division_by_zero == "signed_infinity" else "reject",
        "--non-finite",
        "allow" if study.objective.nan_policy == "propagate" else "reject",
    ]
    if dataset.ohlcv_bin is not None:
        command.extend(("--verify-bin", dataset.verify_bin))
    if dataset.trade_start_ms is not None:
        command.extend(("--trade-start-ms", str(dataset.trade_start_ms)))
    if dataset.window_start_ms is not None:
        command.extend(
            (
                "--window-start-ms",
                str(dataset.window_start_ms),
                "--window-end-ms",
                str(dataset.window_end_ms),
            )
        )
    if dataset.aux_security_feed is not None:
        command.extend(
            (
                "--aux-security-feed",
                str(dataset.aux_security_feed),
                "--aux-security-input-tf",
                str(dataset.aux_security_input_tf),
            )
        )
    if isinstance(study.symbol_feeds, Path):
        command.extend(("--symbol-feeds", str(study.symbol_feeds)))
    elif study.symbol_feeds is not None:
        command.extend(("--symbol-feeds-spec", str(study.spec_path)))
    if study.execution.schedule != "batches":
        command.extend(("--schedule", study.execution.schedule))
    if study.execution.batch_size is not None:
        command.extend(("--batch-size", str(study.execution.batch_size)))
    if study.execution.batch_lag:
        command.extend(("--batch-lag", str(study.execution.batch_lag)))
    if study.execution.timeout_seconds is not None:
        command.extend(("--max-wall-seconds", str(study.execution.timeout_seconds)))
    if study.execution.fail_fast:
        command.append("--fail-fast")
    if study.execution.pruner != "none":
        command.extend(
            (
                "--pruner",
                study.execution.pruner,
                "--pruner-rungs",
                ",".join(map(str, study.execution.pruner_rungs)),
                "--pruner-eta",
                str(study.execution.pruner_eta),
            )
        )
    if study.sampler.kind == "candidates":
        if study.sampler.candidates_file is None:
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "sampler"},
                "sampler.kind=candidates requires sampler.config.candidates_file",
            )
        # --max-trials was passed above from the required positive sampler.trials;
        # native admission refuses a value that is not the list length N.
        command.extend(("--candidates", str(study.sampler.candidates_file)))
    elif study.sampler.kind == "sobol":
        # --seed (above) keys the digital shift; native admission owns every other check.
        command.extend(("--sobol-scramble", study.sampler.scramble or "digital_shift"))
    elif study.sampler.kind == "tpe":
        if not isinstance(study.sampler.config, TpeSamplerConfig):
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "sampler"},
                "sampler.kind=tpe requires a valid typed sampler.config",
            )
        config = study.sampler.config
        if config.history_switch is not None:
            command.extend(("--tpe-history-switch", str(config.history_switch)))
        command.extend(
            (
                "--tpe-startup-trials",
                str(config.startup_trials),
                "--tpe-max-threads",
                str(config.max_threads),
                "--tpe-ei-candidates",
                str(config.ei_candidates),
                "--tpe-gamma-fraction",
                str(config.gamma_fraction),
                "--tpe-gamma-cap",
                str(config.gamma_cap),
                "--tpe-prior-weight",
                str(config.prior_weight),
                "--tpe-constant-liar",
                str(config.constant_liar).lower(),
            )
        )
    for expression in study.objective.constraints:
        command.extend(("--constraint", expression))
    for name, parameter in study.strategy.search_space.items():
        if (
            study.sampler.kind == "grid"
            and parameter.kind == "real"
            and parameter.step is None
        ):
            raise _cli_error(
                "hpo_study_spec_invalid",
                {"reason": "search_space"},
                f"search_space.{name}: grid sampling a real requires step",
            )
        _add_dimension(command, name, parameter)
    for name, value in study.strategy.fixed_inputs.items():
        command.extend(
            ("--fixed-input", name, _abi_scalar(value, where=f"fixed_inputs.{name}"))
        )
    for name, value in study.strategy.strategy_overrides.items():
        command.extend(
            (
                "--strategy-override",
                name,
                _abi_scalar(value, where=f"strategy_overrides.{name}"),
            )
        )
    return command


def _write_json(path: Path, document: Mapping[str, Any]) -> None:
    try:
        _write_json_unchecked(path, document)
    except OSError as error:
        raise _cli_error("hpo_output_io_failed", {}, str(error)) from error


def _write_json_unchecked(path: Path, document: Mapping[str, Any]) -> None:
    path = path.expanduser().resolve()
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = json.dumps(document, indent=2, sort_keys=True, allow_nan=False) + "\n"
    descriptor, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
    try:
        with os.fdopen(descriptor, "w", encoding="utf-8") as output:
            output.write(payload)
            output.flush()
            os.fsync(output.fileno())
        os.replace(temporary, path)
    finally:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass


def _builder(args: argparse.Namespace, engine_root: Path) -> ArtifactBuilder:
    return ArtifactBuilder(
        engine_root=engine_root,
        cache_dir=args.cache_dir,
        compiler=args.compiler,
        eigen_include=args.eigen_include,
    )


def _compile(
    args: argparse.Namespace,
    *,
    publication_state: _PublicationState | None = None,
) -> int:
    source_path = Path(args.source).expanduser().resolve()
    try:
        source = source_path.read_text(encoding="utf-8")
    except OSError as error:
        raise _cli_error(
            "hpo_input_file_invalid",
            {},
            f"cannot read Pine source {source_path}: {error}",
        ) from error
    artifact = _builder(args, _resolve_engine_root(args.engine_root)).build(
        source, filename=str(source_path)
    )
    document = {"ok": True, **_artifact_json(artifact)}
    print(json.dumps(document, indent=2, sort_keys=True, allow_nan=False))
    return 0


_SESSION_CALENDAR_SCHEMA = "pineforge-symbol-calendar/v1"
_SESSION_CALENDAR_KEY_PREFIX = "symbol_calendar_"
_EXACT_INTEGER_BOUND = 1 << 53


def _read_json_input(path: Path, label: str, *, allow_bom: bool = True) -> Any:
    def unique(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        document: dict[str, Any] = {}
        for key, value in pairs:
            if key in document:
                raise ValueError(f"duplicate key {key!r}")
            document[key] = value
        return document

    def constant(name: str) -> Any:
        raise ValueError(f"non-finite number {name}")

    try:
        content = path.read_bytes()
        text = editor_text(content) if allow_bom else content.decode("utf-8")
    except (OSError, UnicodeDecodeError) as error:
        raise _cli_error(
            "hpo_input_file_invalid", {}, f"cannot read {label} {path}: {error}"
        ) from error
    try:
        return json.loads(text, object_pairs_hook=unique, parse_constant=constant)
    except (ValueError, RecursionError) as error:
        raise _cli_error(
            "hpo_input_file_invalid", {}, f"{label} {path} is not valid JSON: {error}"
        ) from error


def _session_calendar_symbol(path: Path) -> str:
    """Check a session calendar file and return the symbol it names, if any.

    The file is the engine's per-symbol calendar: a non-empty ``sessions`` list of
    ``[open_ms, close_ms]`` pairs, each closing after it opens and opening no earlier
    than the previous day closes. The native run reads the same file.
    """
    document = _read_json_input(path, "session calendar")

    def invalid(why: str) -> CliError:
        return _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "study"},
            f"session calendar {path} {why}",
        )

    schema = document.get("schema") if isinstance(document, dict) else None
    if schema != _SESSION_CALENDAR_SCHEMA:
        raise invalid(f"must have schema {_SESSION_CALENDAR_SCHEMA}")
    sessions = document.get("sessions")
    if not isinstance(sessions, list) or not sessions:
        raise invalid("must list its sessions as [open_ms, close_ms] pairs")
    previous_close: int | None = None
    for index, day in enumerate(sessions):
        if not (
            isinstance(day, list)
            and len(day) == 2
            and all(
                type(bound) is int and abs(bound) < _EXACT_INTEGER_BOUND
                for bound in day
            )
        ):
            raise invalid(f"sessions[{index}] must hold two integers below 2^53")
        open_ms, close_ms = day
        if close_ms <= open_ms:
            raise invalid(f"sessions[{index}] must close after it opens")
        if previous_close is not None and open_ms < previous_close:
            raise invalid(f"sessions[{index}] opens before the previous day closes")
        previous_close = close_ms
    return str(document.get("symbol") or "")


def _symbol_options(
    syminfo: str | Path | None, session_calendar: str | Path | None
) -> list[str]:
    """Return the native options for chart symbol metadata and a session calendar.

    Without a session calendar the syminfo file is forwarded unread, as the native
    ``--syminfo``. With one, the calendar is checked and forwarded as the native
    ``--session-calendar``, and a syminfo file that already holds ``symbol_calendar_``
    keys is refused: it would be a second calendar.
    """
    options: list[str] = []
    syminfo_path = None if syminfo is None else Path(syminfo).expanduser().resolve()
    if syminfo_path is not None:
        options.extend(("--syminfo", str(syminfo_path)))
    if session_calendar is None:
        return options
    calendar_path = Path(session_calendar).expanduser().resolve()
    members: dict[str, Any] = {}
    if syminfo_path is not None:
        document = _read_json_input(syminfo_path, "syminfo")
        if isinstance(document, dict) and "syminfo" in document:
            document = document["syminfo"]
        if not isinstance(document, dict):
            raise _cli_error(
                "hpo_input_file_invalid",
                {},
                f"syminfo {syminfo_path} is not an object",
            )
        members = document
        numbers = members.get("syminfo_metadata")
        if any(
            key.startswith(_SESSION_CALENDAR_KEY_PREFIX)
            for key in (*members, *(numbers if isinstance(numbers, dict) else ()))
        ):
            raise _cli_error(
                "hpo_cli_usage",
                {},
                f"--session-calendar cannot be combined with --syminfo {syminfo_path}, "
                "which already holds symbol_calendar_ keys",
            )
    symbol = _session_calendar_symbol(calendar_path)
    tickerid = members.get("tickerid")
    if symbol and isinstance(tickerid, str) and tickerid and tickerid != symbol:
        raise _cli_error(
            "hpo_study_spec_invalid",
            {"reason": "study"},
            f"session calendar {calendar_path} is for {symbol}, "
            f"not the syminfo tickerid {tickerid}",
        )
    options.extend(("--session-calendar", str(calendar_path)))
    return options


_NATIVE_WALK_UNITS = {"months": "mo", "weeks": "w", "days": "d", "bars": "bars"}


def _walk_forward_options(walk: WalkForwardSpec) -> list[str]:
    """Return the native options that say how to cut the price file."""
    options = ["--wf-mode", walk.mode]
    for name in ("train", "test", "step", "gap"):
        length = getattr(walk, name)
        if length is not None:
            text = f"{length.count}{_NATIVE_WALK_UNITS[length.unit]}"
            options.extend((f"--wf-{name}", text))
    for name in ("start_ms", "end_ms", "warmup_bars", "train_warmup_bars"):
        value = getattr(walk, name)
        if value is not None:
            options.extend((f"--wf-{name.replace('_', '-')}", str(value)))
    return options


def _window_plan_options(
    artifact: Mapping[str, Any], window_plan: Path | None, engine_root: Path | None
) -> list[str]:
    """Return the native options for the planner library that the artifact records."""
    documents = [
        _read_json_input(Path(artifact[name]), f"artifact {name}", allow_bom=False)
        for name in ("manifest", "provenance")
        if artifact[name] is not None
    ]
    block = require_window_plan_block(*documents)
    path = resolve_window_plan_path(window_plan, engine_root, block)
    verify_window_plan(block, path)
    return ["--window-plan", str(path), "--window-plan-sha256", block["sha256"]]


def _require_matching_command(study: StudySpec, output_dir: str | Path | None) -> None:
    if output_dir is None and study.walk_forward is not None:
        raise _cli_error(
            "hpo_cli_usage",
            {},
            "this study has a walk_forward section: use "
            "`pineforge-hpo walk-forward STUDY --output-dir DIR`",
        )
    if output_dir is not None and study.walk_forward is None:
        raise _cli_error(
            "hpo_cli_usage",
            {},
            "walk-forward needs a walk_forward section in the study, "
            "which says how to cut the price file",
        )


def _validate_trial_limit(study: StudySpec) -> None:
    if study.sampler.trials > _UINT64_MAX:
        raise StudySpecError(
            [ValidationIssue("$.sampler.trials", f"must not exceed {_UINT64_MAX}")]
        )


_STUDY_FILE = re.compile(
    r"(study\.json|rows-\d+-\d+\.pfr|tried-\d+-\d+\.(bits|points)"
    r"|state-\d+(-\d+)?\.json)(\.tmp)?"
)


def _is_stream(status: os.stat_result) -> bool:
    return not (stat.S_ISREG(status.st_mode) or stat.S_ISDIR(status.st_mode))


def _trial_prefix(source: BinaryIO) -> bool:
    return bool(
        re.match(
            rb'\s*\{\s*(?:"tpe_history_switch"\s*:\s*(?:null|\d+)\s*,\s*)?'
            rb'"trial_id"\s*:\s*\d+\s*,\s*"status"\s*:\s*"[a-z_]+"\s*,\s*'
            rb'"feasible"\s*:\s*(?:true|false)\s*,',
            source.read(65536),
        )
    )


def _failure_output(source: BinaryIO) -> bool:
    # A failure has no artifact key. Accept only a complete failure report,
    # within the same small read used for other output signatures.
    raw = source.read(65537)
    if len(raw) > 65536:
        return False

    def unique(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
        fields = dict(pairs)
        if len(fields) != len(pairs):
            raise ValueError("duplicate failure field")
        return fields

    report = json.loads(raw.decode("utf-8"), object_pairs_hook=unique)
    if not isinstance(report, dict) or set(report) != {
        "schema_version",
        "ok",
        "failure",
    }:
        return False
    detail = report["failure"]
    if not isinstance(detail, dict) or set(detail) != {
        "origin",
        "code",
        "args",
        "exit_code",
    }:
        return False
    code = detail["code"]
    return (
        report["ok"] is False
        and detail["origin"] in ("hpo", "engine")
        and (code is None or (isinstance(code, str) and bool(code)))
        and (detail["args"] is None or isinstance(detail["args"], dict))
        and type(detail["exit_code"]) is int
        and detail["exit_code"] > 0
    )


def _result_prefix(source: BinaryIO) -> bool:
    """Recognize the native header or the Python writer's sorted artifact fields."""
    beginning = source.tell()
    reader = _ResultJson(source, chunk_bytes=65536, diagnostic_bytes=65536)

    def key() -> str:
        reader.whitespace()
        name = ""
        for part in reader.string_chunks():
            name += part
            if len(name) > 64:
                raise ValueError("unexpected result key")
        reader.whitespace()
        reader.take(b":")
        reader.whitespace()
        return name

    try:
        reader.whitespace()
        reader.take(b"{")
        # Metadata can occupy many buffers. Leave the trials on disk.
        start = reader.tell()
        name = key()
        native = name == "schema_version"
        if native:
            reader.take(b"1")
            reader.whitespace()
            reader.take(b",")
            start = reader.tell()
            name = key()
            if name == "ok":
                source.seek(beginning)
                return _failure_output(source)
        for field, kind in (("read_first", b"["), ("applied_runtime", b"{")):
            if name == field and not (native and field == "applied_runtime"):
                if reader.peek() != kind:
                    return False
                reader.skip()
                reader.whitespace()
                reader.take(b",")
                start = reader.tell()
                name = key()
        source.seek(start)
        text = source.read(65536).decode("utf-8", errors="surrogateescape").lstrip()
    except (ValueError, RecursionError):
        return False
    if native:
        return bool(
            re.match(
                r'"space_hash_version"\s*:\s*\d+\s*,\s*'
                r'"space_hash"\s*:\s*"[0-9a-f]{64}"'
                r'|"pineforge_hpo_version"\s*:\s*"[^"]+"\s*,\s*'
                r'"sampler_implementation"\s*:',
                text,
            )
        )
    return bool(
        re.match(
            r'"artifact"\s*:\s*\{\s*"artifact_key"\s*:\s*"[0-9a-f]{64}"\s*,\s*'
            r'"cache_hit"\s*:\s*(?:true|false)\s*,',
            text,
        )
    )


def _check_output(
    path: Path, matches: Callable[[BinaryIO], bool], overwrite: bool
) -> None:
    try:
        try:
            status = path.stat()
        except FileNotFoundError:
            return
        if stat.S_ISDIR(status.st_mode):
            raise _cli_error("hpo_output_io_failed", {}, f"{path} is a directory")
        if _is_stream(status) or not status.st_size or overwrite:
            return
        with path.open("rb") as source:
            # Editors can leave a signature or several lines of whitespace.
            # Check through EOF before treating the file as empty.
            text = matches in (_result_prefix, _trial_prefix)
            while chunk := source.read(65536):
                if text and source.tell() == len(chunk):
                    chunk = chunk.removeprefix(codecs.BOM_UTF8)
                body = chunk.lstrip(b" \t\r\n")
                if body:
                    source.seek(source.tell() - len(body) if text else 0)
                    break
            else:
                return
            if matches(source):
                return
    except OSError as error:
        raise _cli_error(
            "hpo_output_io_failed", {}, f"cannot check {path}: {error}"
        ) from error
    raise CliError(
        f"{path} is there already and isn't a result of pineforge-hpo; "
        "name another file, or add --overwrite"
    )


class _OutputPaths:
    """Check destinations before creating them, including files with several names."""

    def __init__(self, *, overwrite: bool = False, keep_parent: bool = False) -> None:
        self.names: dict[Path | tuple[int, int], str] = {}
        self.overwrite = overwrite
        self.keep_parent = keep_parent
        self.expected: dict[Path, Callable[[BinaryIO], bool]] = {}

    @staticmethod
    def _keys(path: Path) -> Iterator[Path | tuple[int, int]]:
        try:
            resolved = path.resolve()
            try:
                status = resolved.stat()
            except (FileNotFoundError, NotADirectoryError):
                yield resolved
                return
        except (FileNotFoundError, NotADirectoryError):
            return
        except (OSError, RuntimeError) as error:
            raise _cli_error(
                "hpo_output_io_failed", {}, f"cannot check {path}: {error}"
            ) from error
        if not _is_stream(status):
            yield resolved
            yield status.st_dev, status.st_ino

    def add(
        self,
        option: str,
        path: Path,
        matches: Callable[[BinaryIO], bool] | None = None,
    ) -> None:
        name = f"{option} {path}"
        for key in self._keys(path):
            if key in self.names:
                raise CliError(
                    f"{name} and {self.names[key]} name the same file; "
                    "give another name"
                )
            self.names[key] = name
        if matches is not None:
            self.expected[path] = matches

    def check_existing(self, warm_start: str | Path | None = None) -> None:
        parent = Path(warm_start).expanduser() if warm_start is not None else None
        replacement = self.destination(parent)
        if parent is not None and replacement:
            try:
                allowed = (
                    self.keep_parent
                    and replacement.startswith("--output ")
                    and parent.is_file()
                    and not is_binary_warm(parent)
                )
            except OSError as error:
                raise WarmStartError(f"warm-start incompatible: {error}") from error
            if not allowed:
                raise CliError(
                    f"{replacement} is the --warm-start input ({parent}); "
                    "give another name"
                )
        for path, matches in self.expected.items():
            if replacement and matches is _result_prefix:
                continue
            _check_output(path, matches, self.overwrite)

    def destination(self, path: Path | None) -> str | None:
        if path is None or not self.names:
            return None
        for key in self._keys(path):
            if key in self.names:
                return self.names[key]
        return None

    def protect(self, path: Path | None, role: str) -> None:
        if name := self.destination(path):
            raise CliError(f"{name} is {role} ({path}); give another name")

    def study_files(self, folder: Path, *, export: bool = False) -> None:
        directory = folder.resolve()
        for path, output in self.names.items():
            if isinstance(path, Path) and (
                path == directory
                or (path.parent == directory and _STUDY_FILE.fullmatch(path.name))
            ):
                option = output.split(" ", 1)[0]
                raise CliError(
                    f"{option} must not name a file of the study itself: {path}"
                )
        if not export:
            self.add("--study-dir", folder / "study.json")
            self.add("--study-dir", folder / "study.json.tmp")
        for path in _folder_entries(folder, study_dir=not export):
            if not _STUDY_FILE.fullmatch(path.name):
                continue
            if export:
                self.protect(path, "a file of the study itself")
            elif path.name not in ("study.json", "study.json.tmp"):
                self.add("--study-dir", path)

    def walk_files(self, folder: Path, walk: WalkForwardSpec) -> None:
        for name in ("walk-forward.json", ".walk-forward.json.new"):
            self.add("--output-dir", folder / name)
        for mode in ("rolling", "anchored"):
            if walk.mode not in (mode, "both"):
                continue
            directory = folder / mode
            for name in ("curve.jsonl", "trades.jsonl"):
                self.add("--output-dir", directory / name)
            for window in _folder_entries(directory):
                if re.fullmatch(r"window-\d{4,}", window.name):
                    for name in (
                        "study.json",
                        "trials.jsonl",
                        "test.json",
                        ".test.json.new",
                    ):
                        self.add("--output-dir", window / name)


def _folder_entries(folder: Path, *, study_dir: bool = False) -> Iterator[Path]:
    try:
        yield from folder.iterdir()
    except FileNotFoundError:
        return
    except OSError as error:
        if study_dir:
            raise _cli_error(
                "hpo_study_io_failed",
                {"operation": "open"},
                f"--study-dir: cannot open {folder}: {error.strerror}",
            ) from error
        raise _cli_error(
            "hpo_output_io_failed", {}, f"cannot check {folder}: {error}"
        ) from error


def _protect_feeds(
    outputs: _OutputPaths, index: Path | Mapping[str, Any] | None, directory: Path
) -> None:
    if isinstance(index, Path):
        outputs.protect(index, "the symbol feed index")
        directory = index.parent
        index = _read_json_input(index, "symbol feed index")
    if not isinstance(index, Mapping):
        return

    def protect_bars(feeds: Any) -> None:
        if isinstance(feeds, dict):
            for value in feeds.values():
                if isinstance(value, str) and value:
                    outputs.protect(directory / value, "a price file in the feed index")

    protect_bars(index.get("own_feeds"))
    symbols = index.get("symbols")
    if isinstance(symbols, dict):
        for symbol in symbols.values():
            if isinstance(symbol, dict):
                protect_bars(symbol.get("feeds"))


def _protect_strategy(outputs: _OutputPaths, plugin: Path) -> None:
    outputs.protect(plugin, "the compiled strategy")
    outputs.protect(plugin.parent / "manifest.json", "the strategy manifest")
    for name in ("provenance.json", "generated.cpp"):
        path = plugin.parent / name
        if path.is_file():
            outputs.protect(path, f"the strategy's {name}")


def _note_on_older_zones(study: StudySpec) -> str:
    """What to say of older trials where every set is tried and the native runner doesn't start.

    Up to 2.0.3 the trials of a script with ``timestamp`` could read each other's time
    zone when several ran at a time. The runner says so before it goes on with them,
    and knows the script by its library. Here there may be none yet, so its text
    decides: a comment with the word costs one sentence too many.
    """
    strategy = study.strategy
    try:
        if strategy.source is not None:
            sets_zone = re.search(rb"\btimestamp\s*\(", strategy.source.read_bytes())
        else:
            assert strategy.artifact is not None
            sets_zone = re.search(rb"_pf_t[sz]_mu", strategy.artifact.read_bytes())
    except OSError:
        return ""  # the run itself refuses a file that can't be read
    if not sets_zone:
        return ""
    return (
        ". The script uses timestamp: if these trials were made with pineforge-hpo 2.0.3 "
        "or older and with more than one worker, some of them can have wrong trades, and "
        "one of those can come out as the best. Search again without --warm-start then"
    )


def _protect_prices(
    outputs: _OutputPaths, csv: Path | None, binary: Path | None, finer: Path | None
) -> None:
    outputs.protect(csv, "this study's price file")
    if binary is not None:
        outputs.protect(binary, "this study's binary price file")
        outputs.protect(Path(f"{binary}.json"), "the price file sidecar")
    outputs.protect(finer, "the finer bars file")


def _protect_study(
    outputs: _OutputPaths,
    study: StudySpec,
    symbol_feeds: str | Path | None,
    syminfo: str | Path | None,
    session_calendar: str | Path | None,
    window_plan: str | Path | None,
) -> None:
    if not outputs.names:
        return
    outputs.protect(study.spec_path, "the study file")
    outputs.protect(study.strategy.source, "the Pine script")
    if study.strategy.artifact is not None:
        _protect_strategy(outputs, study.strategy.artifact)
    for dataset in study.datasets:
        _protect_prices(
            outputs, dataset.ohlcv, dataset.ohlcv_bin, dataset.aux_security_feed
        )
    outputs.protect(study.sampler.candidates_file, "the candidate list")
    for path, role in (
        (syminfo, "the market file"),
        (session_calendar, "the session calendar"),
        (window_plan, "the window planner"),
    ):
        if path is not None:
            outputs.protect(Path(path).expanduser(), role)
    index = study.symbol_feeds
    if symbol_feeds is not None:
        index = Path(symbol_feeds).expanduser().resolve()
    _protect_feeds(outputs, index, study.spec_path.parent)


def prepare_run(
    study_path: str | Path,
    engine_root: str | Path | None = None,
    cache_dir: str | Path | None = None,
    *,
    native: str | Path | None = None,
    compiler: str | None = None,
    eigen_include: str | Path | None = None,
    warm_start: str | Path | None = None,
    symbol_feeds: str | Path | None = None,
    syminfo: str | Path | None = None,
    session_calendar: str | Path | None = None,
    output_dir: str | Path | None = None,
    window_plan: str | Path | None = None,
    study_dir: str | Path | None = None,
    wrapper_launched: bool = False,
    producer_values_sink: Callable[[ProducerValues], None] | None = None,
    producer_identity_sink: Callable[[bytes], None] | None = None,
    _outputs: _OutputPaths | None = None,
    _max_trials: int | None = None,
) -> tuple[list[str], dict[str, Any]]:
    """Validate/build once and return native argv and artifact JSON without launching.

    Wrapper launches require the codegen floor and source compilation; prebuilt
    plugins and early builder cache returns are refused only in that mode.
    Optional sinks receive local producer values or canonical producer evidence
    bytes after native argv preparation. They share one observation and add no
    fields to the artifact JSON or cache records.
    ``syminfo`` names chart symbol metadata, forwarded unread as the native
    ``--syminfo``. ``session_calendar`` names an engine session calendar file,
    checked and forwarded as the native ``--session-calendar``; a ``syminfo`` file
    that already holds ``symbol_calendar_`` keys cannot be combined with it.
    A study with a ``walk_forward`` section needs ``output_dir``, the folder for the
    results, and gives the argv of the native ``walk-forward``. Its planner library
    is the one beside the engine library of ``engine_root``, or ``window_plan``; both
    ways it must be the library that the artifact records.
    ``study_dir`` is the folder of a study that is made in parts, forwarded as the
    native ``--study-dir``. Then ``sampler.trials`` is the size of a part, and only
    the native run compares it, and the older study of ``warm_start``, with the space.
    """
    if type(wrapper_launched) is not bool:
        raise CliError("wrapper_launched must be a bool")
    # As a path an empty name is the current folder, and nobody meant that one.
    if study_dir is not None and not str(study_dir):
        raise CliError("--study-dir takes a folder")
    outputs = _outputs if _outputs is not None else _OutputPaths()
    if study_dir is not None:
        outputs.study_files(Path(study_dir).expanduser())
    if native is not None:
        outputs.protect(Path(native).expanduser(), "the native runner")
    if wrapper_launched:
        _require_wrapper_codegen_identity()
    if warm_start is not None and study_dir is None:
        preflight = load_study_spec(study_path, continuation=True)
        _protect_study(
            outputs, preflight, symbol_feeds, syminfo, session_calendar, window_plan
        )
        outputs.check_existing(warm_start)
        _validate_trial_limit(preflight)
        if preflight.sampler.kind == "dlib_global":
            raise WarmStartError(
                "warm-start incompatible: dlib_global is not supported"
            )
        if preflight.sampler.kind == "candidates":
            raise WarmStartError(
                "warm-start incompatible: candidates continuation is not supported"
            )
        if preflight.sampler.kind != "sobol" and not is_long_json_warm(warm_start):
            history = warm_start_metadata(
                preflight, warm_start, native=native, defer_symbol_feeds=True
            )
            if preflight.execution.pruner != "none" and is_binary_warm(warm_start):
                raise WarmStartError(
                    "warm-start incompatible: binary history has no pruning rungs"
                )
            count = cardinality(preflight)
            remaining = None if count is None else count - history["tried"]
            if remaining == 0:
                raise SpaceExhaustedError(
                    "space exhausted: every parameter vector was tried"
                    + _note_on_older_zones(preflight)
                )
            trials = preflight.sampler.trials if _max_trials is None else _max_trials
            if preflight.sampler.candidate_policy != "sampler_default" and (
                trials > remaining
                or (
                    preflight.sampler.candidate_policy == "exhaustive"
                    and trials != remaining
                )
            ):
                raise WarmStartError(
                    "warm-start incompatible: finite budget does not fit remaining space"
                )
            if trials > _UINT64_MAX - history["next_id"]:
                raise WarmStartError(
                    "warm-start incompatible: new trial budget would overflow trial IDs"
                )
        # A Sobol study samples with replacement, so no history preflight applies: neither the
        # finite-space exhaustion test nor Python-side parsing of the parent. The native runner
        # admits only a complete Sobol result with a matching descriptor, validates its rows and
        # trial IDs, and refuses anything else with exit 4 before any trial.
        # A long JSON parent is not looked at here either: that takes as long as the run's own
        # reading of it, and the native runner refuses all of the above itself.
    study = load_study_spec(
        study_path,
        require_files=True,
        continuation=warm_start is not None or study_dir is not None,
    )
    _validate_trial_limit(study)
    _require_matching_command(study, output_dir)
    if output_dir is not None:
        assert study.walk_forward is not None
        outputs.walk_files(Path(output_dir).expanduser(), study.walk_forward)
    if warm_start is None or study_dir is not None or output_dir is not None:
        _protect_study(
            outputs, study, symbol_feeds, syminfo, session_calendar, window_plan
        )
        outputs.check_existing(warm_start)
    symbol_options = _symbol_options(syminfo, session_calendar)
    planner = None if window_plan is None else Path(window_plan).expanduser().resolve()
    planner_engine: Path | None = None
    artifact: dict[str, Any]
    if study.strategy.source is not None:
        source_path = study.strategy.source
        try:
            source = source_path.read_text(encoding="utf-8")
        except OSError as error:
            raise _cli_error(
                "hpo_input_file_invalid",
                {},
                f"cannot read Pine source {source_path}: {error}",
            ) from error
        planner_engine = _resolve_engine_root(
            None if engine_root is None else str(engine_root)
        )
        builder = ArtifactBuilder(
            engine_root=planner_engine,
            cache_dir=cache_dir,
            compiler=compiler,
            eigen_include=eigen_include,
            wrapper_launched=wrapper_launched,
        )
        built = builder.build(source, filename=str(source_path))
        if outputs.names:
            outputs.protect(built.plugin_path, "the compiled strategy")
            outputs.protect(built.manifest_path, "the strategy manifest")
            outputs.protect(built.provenance_path, "the strategy provenance")
            outputs.protect(built.generated_cpp_path, "the generated strategy")
        if output_dir is not None:
            # An artifact from the cache may be older than the planner library.
            builder.enrich_window_plan(built, explicit_path=planner)
        codegen_version, input_kinds_emitted = _artifact_input_metadata(
            built.manifest_path
        )
        _validate_manifest_inputs(
            study,
            built.inputs,
            codegen_version=codegen_version,
            input_kinds_emitted=input_kinds_emitted,
            option_values=(
                _plugin_option_values(built.plugin_path)
                if _enum_ordinals_needed(study, built.inputs)
                else None
            ),
        )
        artifact = _artifact_json(built)
    else:
        assert study.strategy.artifact is not None
        if wrapper_launched:
            raise _wrapper_bypass_error("precompiled_artifact")
        if output_dir is not None and planner is None:
            planner_engine = _resolve_engine_root(
                None if engine_root is None else str(engine_root)
            )
        artifact, inputs = _precompiled_artifact(study.strategy.artifact)
        codegen_version, input_kinds_emitted = _artifact_input_metadata(
            Path(artifact["manifest"])
        )
        _validate_manifest_inputs(
            study,
            inputs,
            codegen_version=codegen_version,
            input_kinds_emitted=input_kinds_emitted,
            option_values=(
                _plugin_option_values(Path(artifact["plugin"]))
                if _enum_ordinals_needed(study, inputs)
                else None
            ),
        )

    native_path = _resolve_native(None if native is None else str(native))
    outputs.protect(native_path, "the native runner")
    command = _native_command(
        study,
        native=native_path,
        plugin=Path(artifact["plugin"]),
        artifact_key=str(artifact["artifact_key"]),
    )
    if symbol_feeds is not None:
        if isinstance(study.symbol_feeds, Path):
            offset = command.index("--symbol-feeds")
            del command[offset : offset + 2]
        elif study.symbol_feeds is not None:
            offset = command.index("--symbol-feeds-spec")
            del command[offset : offset + 2]
        command.extend(
            ("--symbol-feeds", str(Path(symbol_feeds).expanduser().resolve()))
        )
    if warm_start is not None:
        command.extend(("--warm-start", str(Path(warm_start).expanduser().resolve())))
    if study_dir is not None:
        command.extend(("--study-dir", str(Path(study_dir).expanduser().resolve())))
    command.extend(symbol_options)
    if output_dir is not None:
        assert study.walk_forward is not None
        command[1] = "walk-forward"
        command.extend(("--output-dir", str(Path(output_dir).expanduser().resolve())))
        command.extend(_walk_forward_options(study.walk_forward))
        command.extend(_window_plan_options(artifact, planner, planner_engine))
    if producer_values_sink is not None or producer_identity_sink is not None:
        from .native_identity import (
            prepare_producer_values,
            serialize_producer_identity,
        )

        values = (
            built.producer_values(
                study,
                compiled_source=source,
                wrapper_launched=wrapper_launched,
                native_command=command,
            )
            if study.strategy.source is not None
            else prepare_producer_values(
                study, wrapper_launched=wrapper_launched, native_command=command
            )
        )
        identity_bytes = (
            serialize_producer_identity(values)
            if producer_identity_sink is not None
            else None
        )
        if producer_values_sink is not None:
            producer_values_sink(values)
        if producer_identity_sink is not None:
            assert identity_bytes is not None
            producer_identity_sink(identity_bytes)
    return command, artifact


_RUN_CHUNK_BYTES_DEFAULT = 64 * 1024
_RUN_DIAGNOSTIC_BYTES_DEFAULT = 64 * 1024
_JSON_STRING_SPECIAL = re.compile(rb'["\\\x00-\x1f]')
_JSON_WHITESPACE = re.compile(rb"[ \t\r\n]*")
_JSON_TOKEN_END = re.compile(rb"[ \t\r\n,\]}]")
_JSON_COMMA = re.compile(r"[ \t\r\n]*,[ \t\r\n]*")
_JSON_BEHIND_A_VALUE = frozenset(" \t\r\n,]}")
_JSON_VALUE = json.JSONDecoder().raw_decode


def _printed(value: Any, level: int) -> bytes:
    """A decoded value as it stands in a result at this depth."""
    text = json.dumps(value, indent=2, sort_keys=True, allow_nan=False)
    return text.replace("\n", "\n" + "  " * level).encode("ascii")


class _ResultJson:
    """Seekable JSON reader; arrays and even checkpoint strings stay on disk.

    What fits into the buffer, such as a trial, is decoded and printed at once. Only what
    is larger is taken apart: of an object the member names and file spans are indexed for
    sorting, and no index is built for array entries.
    Rendering uses the previous json.dumps(indent=2, sort_keys=True) spelling, but for
    ``read_first``, which stands ahead of the result's other members.
    """

    def __init__(
        self, source: BinaryIO, *, chunk_bytes: int, diagnostic_bytes: int
    ) -> None:
        self.source = source
        self.chunk_bytes = chunk_bytes
        self.diagnostic_bytes = diagnostic_bytes
        self.buffer = b""
        self.buffer_start = source.tell()
        self.position = 0

    def tell(self) -> int:
        return self.buffer_start + self.position

    def seek(self, offset: int) -> None:
        if self.buffer_start <= offset <= self.buffer_start + len(self.buffer):
            self.position = offset - self.buffer_start
            return
        self.source.seek(offset)
        self.buffer = b""
        self.buffer_start = offset
        self.position = 0

    def peek(self) -> bytes:
        if self.position == len(self.buffer):
            # Retain nearby keys when a small object crosses a refill boundary.
            retained = self.buffer[-(self.chunk_bytes // 2) :]
            self.buffer_start += len(self.buffer) - len(retained)
            self.buffer = retained + self.source.read(self.chunk_bytes - len(retained))
            self.position = len(retained)
        return self.buffer[self.position : self.position + 1]

    def fill(self) -> bool:
        """Read on until the buffer is full and begins here; False when nothing came."""
        rest = self.buffer[self.position :]
        missing = self.chunk_bytes - len(rest)
        more = self.source.read(missing) if missing else b""
        if not more:
            return False
        self.buffer_start += self.position
        self.buffer = rest + more
        self.position = 0
        return True

    def small_values(self, many: bool = False) -> list[Any]:
        """The value that begins here, decoded, if the buffer can hold all of it.

        With `many` also those that follow it in its array, as far as the buffer holds
        them. The reader stands behind the last one. The list is empty for a value that is
        too large or wrong, and the reader stays: the caller takes it apart, which also
        finds the place of a fault.
        """
        while True:
            raw = self.buffer[self.position : self.position + self.diagnostic_bytes]
            text = self.decoded(raw)
            values: list[Any] = []
            end = place = 0
            while True:
                try:
                    value, place = _JSON_VALUE(text, place)
                except (ValueError, RecursionError):
                    break
                # At the end of the buffer a number can be cut off: 12 or 12. of 12.5.
                if text[place : place + 1] not in _JSON_BEHIND_A_VALUE:
                    break
                values.append(value)
                end = place
                comma = _JSON_COMMA.match(text, place) if many else None
                if comma is None:
                    break
                place = comma.end()
            if values:
                self.position += end if raw.isascii() else len(text[:end].encode())
                return values
            if len(raw) == self.diagnostic_bytes or not self.fill():
                return values

    def decoded(self, raw: bytes) -> str:
        """The text of these bytes, without a character that is cut off at their end.

        Empty where bytes can't be counted back from the text, or don't hold any.
        """
        if raw.isascii():
            return raw.decode("ascii")
        if codecs.lookup(locale.getpreferredencoding(False)).name != "utf-8":
            return ""
        try:
            return codecs.getincrementaldecoder("utf-8")().decode(raw)
        except UnicodeDecodeError:
            return ""

    def invalid(self, message: str) -> None:
        raise json.JSONDecodeError(message, "", self.tell())

    def take(self, expected: bytes) -> None:
        if self.peek() != expected:
            self.invalid(f"Expecting {expected.decode('ascii')!r}")
        self.position += 1

    def whitespace(self) -> None:
        while self.peek():
            match = _JSON_WHITESPACE.match(self.buffer, self.position)
            self.position = match.end()
            if self.position != len(self.buffer):
                break

    def string_chunks(self) -> Iterator[str]:
        self.take(b'"')
        decoder = codecs.getincrementaldecoder(locale.getpreferredencoding(False))()
        while self.peek():
            match = _JSON_STRING_SPECIAL.search(self.buffer, self.position)
            end = match.start() if match else len(self.buffer)
            if end != self.position:
                text = decoder.decode(self.buffer[self.position : end])
                self.position = end
                yield text
                continue
            special = self.peek()
            self.position += 1
            yield decoder.decode(b"", final=True)
            decoder.reset()
            if special == b'"':
                return
            if special != b"\\":
                self.invalid("Invalid control character")
            escape = self.peek()
            if not escape:
                self.invalid("Unterminated string")
            self.position += 1
            raw = b"\\" + escape
            if escape == b"u":
                for _ in range(4):
                    digit = self.peek()
                    if not digit:
                        self.invalid("Invalid \\uXXXX escape")
                    raw += digit
                    self.position += 1
            yield json.loads((b'"' + raw + b'"').decode("ascii"))
        self.invalid("Unterminated string")

    def scalar(self) -> Any:
        raw = bytearray()
        while self.peek():
            match = _JSON_TOKEN_END.search(self.buffer, self.position)
            end = match.start() if match else len(self.buffer)
            raw.extend(self.buffer[self.position : end])
            self.position = end
            if len(raw) > self.diagnostic_bytes:
                self.invalid("Oversized native JSON scalar")
            if match:
                break
        return json.loads(raw.decode("ascii"))

    def skip(self) -> None:
        self.whitespace()
        if not self.small_values():
            self.skip_parts()

    def skip_parts(self) -> None:
        kind = self.peek()
        if kind == b'"':
            for _ in self.string_chunks():
                pass
        elif kind in (b"{", b"["):
            self.position += 1
            closing = b"}" if kind == b"{" else b"]"
            self.whitespace()
            if self.peek() == closing:
                self.position += 1
                return
            while True:
                if kind == b"{":
                    for _ in self.string_chunks():
                        pass
                    self.whitespace()
                    self.take(b":")
                    self.skip()
                elif not self.small_values(many=True):
                    self.skip_parts()
                self.whitespace()
                if self.peek() == closing:
                    self.position += 1
                    return
                self.take(b",")
                self.whitespace()
        else:
            self.scalar()

    def bounded_value(self, span: tuple[int, int]) -> Any:
        begin, end = span
        if end - begin > self.diagnostic_bytes:
            raise ValueError("oversized native failure metadata")
        self.seek(begin)
        raw = bytearray()
        while self.tell() < end:
            if not self.peek():
                self.invalid("Unexpected end of native JSON value")
            count = min(end - self.tell(), len(self.buffer) - self.position)
            raw.extend(self.buffer[self.position : self.position + count])
            self.position += count
        return json.loads(raw.decode(locale.getpreferredencoding(False)))

    def members(self) -> dict[str, tuple[int, int]]:
        self.take(b"{")
        members = {}
        self.whitespace()
        if self.peek() == b"}":
            self.position += 1
            return members
        while True:
            begin = self.tell()
            for _ in self.string_chunks():
                pass
            end = self.tell()
            name = self.bounded_value((begin, end))
            self.seek(end)
            self.whitespace()
            self.take(b":")
            self.whitespace()
            begin = self.tell()
            self.skip()
            members[name] = (begin, self.tell())
            self.whitespace()
            if self.peek() == b"}":
                self.position += 1
                return members
            self.take(b",")
            self.whitespace()

    def finish(self) -> None:
        self.whitespace()
        if self.peek():
            self.invalid("Extra data")

    def render(
        self,
        output: BinaryIO,
        level: int = 0,
        overrides: Mapping[str, Any] | None = None,
    ) -> None:
        self.whitespace()
        if overrides is None and (values := self.small_values()):
            output.write(_printed(values[0], level))
        else:
            self.render_parts(output, level, overrides)

    def render_parts(
        self,
        output: BinaryIO,
        level: int,
        overrides: Mapping[str, Any] | None = None,
    ) -> None:
        kind = self.peek()
        indent = b"  " * level
        if kind == b"{":
            members = self.members()
            end = self.tell()
            # What has to be read ahead of any figure stands at the very top.
            names = sorted(
                members.keys() | (overrides or {}).keys(),
                key=lambda name: (level > 0 or name != "read_first", name),
            )
            output.write(b"{")
            for index, name in enumerate(names):
                output.write(b",\n" if index else b"\n")
                output.write(indent + b"  " + json.dumps(name).encode("ascii") + b": ")
                if overrides is not None and name in overrides:
                    encoder = json.JSONEncoder(
                        indent=2, sort_keys=True, allow_nan=False
                    )
                    padding = "\n" + "  " * (level + 1)
                    for chunk in encoder.iterencode(overrides[name]):
                        output.write(chunk.replace("\n", padding).encode("ascii"))
                else:
                    self.seek(members[name][0])
                    self.render(output, level + 1)
            if names:
                output.write(b"\n" + indent)
            output.write(b"}")
            self.seek(end)
        elif kind == b"[":
            self.position += 1
            output.write(b"[")
            self.whitespace()
            if self.peek() != b"]":
                while True:
                    if values := self.small_values(many=True):
                        # A list of them, without its brackets.
                        output.write(_printed(values, level)[1 : -len(indent) - 2])
                    else:
                        output.write(b"\n" + indent + b"  ")
                        self.render_parts(output, level + 1)
                    self.whitespace()
                    if self.peek() == b"]":
                        output.write(b"\n" + indent)
                        break
                    self.take(b",")
                    self.whitespace()
                    output.write(b",")
            self.take(b"]")
            output.write(b"]")
        elif kind == b'"':
            output.write(b'"')
            for text in self.string_chunks():
                output.write(json.dumps(text)[1:-1].encode("ascii"))
            output.write(b'"')
        else:
            output.write(json.dumps(self.scalar(), allow_nan=False).encode("ascii"))


# One stop can come as two signals: `timeout` sends its signal to the command and then
# to the whole process group. Within this time a second signal belongs to the first.
_ONE_STOP_SECONDS = 1.0


class _StopState:
    def __init__(self) -> None:
        self.first: tuple[int, float] | None = None
        self.kill_requested = False


@contextlib.contextmanager
def _native_process(
    command: Sequence[str], *, stop: _StopState | None = None, **options: Any
) -> Iterator[subprocess.Popen]:
    """Start the native runner, and pass Ctrl-C and SIGTERM on to it while it runs.

    After the first signal the runner starts nothing new and still prints its result. A
    second one kills it, for a trial that never returns. A signal that this program was
    told to ignore stays ignored. Outside of the main thread, where Python takes no
    signal handlers, nothing is passed on. On Linux the runner also ends when this
    program is killed and can pass nothing on.
    """
    process: subprocess.Popen | None = None
    if stop is None:
        stop = _StopState()
    previous: dict[int, Any] = {}

    def pass_on(number: int, _frame: object) -> None:
        now = time.monotonic()
        if stop.first is None:
            stop.first = (number, now)
            if process is not None:
                process.send_signal(number)
        elif process is not None and now - stop.first[1] >= _ONE_STOP_SECONDS:
            process.kill()
            if process.returncode is None:
                stop.kill_requested = True

    try:
        if threading.current_thread() is threading.main_thread():
            # SIGINT is the last one to come back, because its usual handler raises.
            for number in (signal.SIGTERM, signal.SIGINT):
                # None is a handler that Python doesn't know and couldn't put back.
                if signal.getsignal(number) not in (signal.SIG_IGN, None):
                    previous[number] = signal.signal(number, pass_on)
        environment = {**os.environ, "PINEFORGE_HPO_PARENT": str(os.getpid())}
        with subprocess.Popen(command, env=environment, **options) as process:
            if stop.first is not None:
                # It came while the runner was being started.
                process.send_signal(stop.first[0])
            yield process
    finally:
        for number, handler in previous.items():
            signal.signal(number, handler)


# How the runner's own lines begin. The strategy library writes to the same stream.
_RUNNER_LINE = b"pineforge-hpo-native: "
_STOP_LINE = _RUNNER_LINE + b"Search stopped: "
# When the runner goes on for so long behind a line of its own, the line is a note, and the
# user may want to act on it. What it says at its end comes with the result or the failure.
_NOTE_SECONDS = 1.0


class _NativeWords:
    """What comes on the native runner's standard error.

    The strategy library writes there too, for example every ``log.info()`` of a script, and
    that can go on without an end. So the runner's own lines have a bound for themselves, and
    none of them is lost behind the library's text.
    """

    def __init__(self, bound: int) -> None:
        self._bound = bound
        # For the runner's lines and for the rest.
        self._room = {True: bound, False: bound}
        self._line = b""  # the last one, as long as it has no end
        # Of the first note that nobody has read yet.
        self._note_time: float | None = None
        self.everything: list[bytes] = []
        self.untold: list[bytes] = []  # without the notes that the user has read

    def add(self, chunk: bytes) -> None:
        *lines, line = (self._line + chunk).split(b"\n")
        for whole in lines:
            self._take(whole + b"\n")
        if len(line) > self._bound + len(_RUNNER_LINE):
            # It is cut anyway. A line of the runner's can have begun in its last bytes.
            rest = b"" if _RUNNER_LINE in line else line[1 - len(_RUNNER_LINE) :]
            self._take(line[: len(line) - len(rest)])
            line = rest
        self._line = line

    def end(self) -> None:
        self._take(self._line)
        self._line = b""

    def seconds_to_a_note(self) -> float | None:
        if self._note_time is None:
            return None
        return max(self._note_time + _NOTE_SECONDS - time.monotonic(), 0)

    def pass_notes_on(self) -> None:
        # The wrapper can name its output only after it has saved the result.
        notes = [
            text
            for text in self.untold
            if text.startswith(_RUNNER_LINE) and not text.startswith(_STOP_LINE)
        ]
        self.untold = [text for text in self.untold if text not in notes]
        self._note_time = None
        # Where nobody reads standard error any more, the search goes on all the same.
        with contextlib.suppress(OSError, ValueError):
            print(_decoded(notes), end="", file=sys.stderr, flush=True)

    def _take(self, line: bytes) -> None:
        # The library can be in the middle of a line when the runner writes one of its own.
        before, own, words = line.partition(_RUNNER_LINE)
        if before:
            self._keep(before + b"\n" if own else before, False)
        if own:
            self._keep(own + words, True)
            if self._note_time is None:
                self._note_time = time.monotonic()

    def _keep(self, text: bytes, own: bool) -> None:
        if self._room[own] < 0:
            return
        kept = text[: self._room[own]]
        self._room[own] -= len(kept)
        if len(kept) < len(text):
            # Nothing stays of a character that is cut in two.
            encoding = locale.getpreferredencoding(False)
            kept = kept.decode(encoding, "ignore").encode(encoding)
            kept += b"\n[native stderr truncated]\n"
            self._room[own] = -1
        self.everything.append(kept)
        self.untold.append(kept)


def _decoded(texts: Sequence[bytes]) -> str:
    said = b"".join(texts).decode(locale.getpreferredencoding(False), "replace")
    return said.replace("\r\n", "\n").replace("\r", "\n")


def _run_native(
    command: Sequence[str],
    stdout: BinaryIO,
    inherited_fds: tuple[int, ...],
    *,
    chunk_bytes: int,
    diagnostic_bytes: int,
) -> subprocess.CompletedProcess:
    # stdout cannot fill a pipe; drain stderr while the child runs, retaining only what
    # is asked for. Do not use communicate(), which accumulates pipe contents.
    words = _NativeWords(diagnostic_bytes)
    stop = _StopState()
    with (
        _native_process(
            command,
            stop=stop,
            stdout=stdout,
            stderr=subprocess.PIPE,
            bufsize=0,
            **({"pass_fds": inherited_fds} if inherited_fds else {}),
        ) as process,
        selectors.DefaultSelector() as waiting,
    ):
        assert process.stderr is not None
        waiting.register(process.stderr, selectors.EVENT_READ)
        try:
            while True:
                pause = words.seconds_to_a_note()
                if pause == 0 or not waiting.select(pause):
                    words.pass_notes_on()
                    continue
                chunk = process.stderr.read(chunk_bytes)
                if not chunk:
                    break
                words.add(chunk)
            process.wait()
        except BaseException:
            process.kill()
            process.wait()
            raise
    words.end()
    # In front of a result nothing is said twice. A failure keeps the notes, since one of
    # them can say why.
    follows = process.returncode in {0, 2, _ENDED_BY_TRIAL_EXIT}
    said = _decoded(words.untold if follows else words.everything)
    if stop.kill_requested and process.returncode == _KILLED_EXIT:
        said = (
            "the second stop signal ended the search. There is no result. "
            f"With --trials-file the finished trials are kept.\n{said}"
        )
    return subprocess.CompletedProcess(command, process.returncode, stderr=said)


def _say(lines: Sequence[str]) -> None:
    """Bring lines of the runner's to the screen, if anybody still reads there."""
    with contextlib.suppress(OSError, ValueError):
        for line in lines:
            print(line, file=sys.stderr, flush=True)


def _stdout_diagnostic(source: BinaryIO, *, diagnostic_bytes: int) -> str:
    source.seek(0)
    raw = source.read(diagnostic_bytes)
    decoder = codecs.getincrementaldecoder(locale.getpreferredencoding(False))()
    return decoder.decode(raw).strip()


def _copy_run_stdout(
    source: BinaryIO,
    *,
    chunk_bytes: int,
    publication_state: _PublicationState | None = None,
) -> None:
    # A source that cannot be positioned has published nothing, so that failure
    # must still reach main()'s single failure document.
    source.seek(0)
    binary = getattr(sys.stdout, "buffer", None)
    # Publication starts here, directly before the first stdout-side flush/write
    # attempt of either the binary or the text path below.
    if publication_state is not None:
        publication_state.started = True
    if binary is not None:
        sys.stdout.flush()
        while chunk := source.read(chunk_bytes):
            binary.write(chunk)
        binary.flush()
    else:
        # redirect_stdout(StringIO) and other text-only library callers.
        decoder = codecs.getincrementaldecoder(locale.getpreferredencoding(False))()
        while chunk := source.read(chunk_bytes):
            sys.stdout.write(decoder.decode(chunk))
        sys.stdout.write(decoder.decode(b"", final=True))


def _write_run_output(path: Path, source: BinaryIO, *, chunk_bytes: int) -> None:
    try:
        path = path.expanduser()
        # A process substitution names an open descriptor. Resolving that
        # link returns a description of the pipe, not a path we can open.
        if path.exists() and _is_stream(path.stat()):
            # The caller publishes the report to stdout next. If both names
            # refer to that stream, a second copy would make invalid JSON.
            with contextlib.suppress(AttributeError, OSError, ValueError):
                if os.path.samestat(path.stat(), os.fstat(sys.stdout.fileno())):
                    return
            with path.open("wb") as output:
                source.seek(0)
                shutil.copyfileobj(source, output, chunk_bytes)
            return
        path = path.resolve()
        path.parent.mkdir(parents=True, exist_ok=True)
        descriptor, temporary = tempfile.mkstemp(
            prefix=f".{path.name}.", dir=path.parent
        )
        try:
            with os.fdopen(descriptor, "wb") as output:
                source.seek(0)
                shutil.copyfileobj(source, output, chunk_bytes)
                output.flush()
                os.fsync(output.fileno())
            os.replace(temporary, path)
        finally:
            try:
                os.unlink(temporary)
            except FileNotFoundError:
                pass
    except OSError as error:
        raise _cli_error("hpo_output_io_failed", {}, str(error)) from error


# Signal 9: Linux ends a program with it when the memory is used up, and the program
# can't say anything then.
_KILLED_EXIT = -9
_KILLED_DETAIL = (
    "the system ended the search, most often because memory ran out. Use fewer "
    "workers; with --trials-file the finished trials are kept."
)


def _native_run_error(
    completed: subprocess.CompletedProcess,
    source: BinaryIO,
    *,
    chunk_bytes: int,
    diagnostic_bytes: int,
    study_dir: str | None = None,
) -> CliError:
    detail = (
        completed.stderr.strip()
        or _stdout_diagnostic(source, diagnostic_bytes=diagnostic_bytes)
        or (
            _KILLED_DETAIL if completed.returncode == _KILLED_EXIT else "no diagnostics"
        )
    )
    if study_dir and completed.returncode == _KILLED_EXIT:
        detail += " With --study-dir, the folder keeps the trials already committed."
    error = CliError(f"native runner failed with exit {completed.returncode}: {detail}")
    try:
        reader = _ResultJson(
            source, chunk_bytes=chunk_bytes, diagnostic_bytes=diagnostic_bytes
        )
        reader.seek(0)
        reader.whitespace()
        members = reader.members()
        reader.finish()
        reader.seek(members["failure"][0])
        failure = reader.members()
        origin = reader.bounded_value(failure["origin"])
        code = reader.bounded_value(failure["code"])
        try:
            failure_args = reader.bounded_value(failure["args"])
        except ValueError:
            # A process failure can follow an arbitrarily large trials array.
            # failure_json.hpp bounds engine input args at 16 KiB, but does not
            # bound every HPO argument. Oversized args must not discard a code.
            failure_args = None
        if failure_args is not None and (
            not isinstance(failure_args, dict)
            or any(
                not isinstance(value, (str, int, float, bool, type(None)))
                or isinstance(value, float)
                and not math.isfinite(value)
                for value in failure_args.values()
            )
        ):
            failure_args = None
        if origin not in {"hpo", "engine"} or not isinstance(code, (str, type(None))):
            raise ValueError("invalid failure metadata")
        error.with_failure(code, failure_args, origin)
    except (ValueError, KeyError, TypeError):
        error.with_failure("hpo_unclassified_error", {})
    return error


# Exit 3 of the native runner: a trial ended the study. It ran out of time, or it failed
# in a study with fail_fast.
_ENDED_BY_TRIAL_EXIT = 3


def _is_study_result(
    source: BinaryIO, *, chunk_bytes: int, diagnostic_bytes: int
) -> bool:
    """Whether a runner that did not exit 0 or 2 still printed a study's result.

    Every result says why the study stopped. A ``failure`` beside it means that the
    run itself failed, for example because its progress could not be written.
    """
    reader = _ResultJson(
        source, chunk_bytes=chunk_bytes, diagnostic_bytes=diagnostic_bytes
    )
    try:
        reader.seek(0)
        reader.whitespace()
        members = reader.members()
        reader.finish()
    except ValueError:
        return False
    return "stop_reason" in members and "failure" not in members


def _run_byte_bound(value: str | int, option: str, minimum: int) -> int:
    try:
        raw = str(value)
        if not raw.isascii() or not raw.isdecimal():
            raise ValueError
        number = int(raw)
        if number < minimum or number > sys.maxsize:
            raise ValueError
    except ValueError as error:
        raise _cli_error(
            "hpo_cli_usage",
            {},
            f"{option} must be an integer of at least {minimum} "
            f"and at most {sys.maxsize}",
        ) from error
    return number


def _run_spool(directory: str | None, reserved_fds: tuple[int, ...]) -> BinaryIO:
    # Jailed stdout-only output is held in an anonymous in-memory file (Linux).
    # Backing grows with output bytes; chunking is not a total memory cap.
    if directory is not None:
        return tempfile.TemporaryFile(prefix="pineforge-hpo-run-", dir=directory)
    create = getattr(os, "memfd_create", None)
    flags = getattr(os, "MFD_CLOEXEC", None)
    if create is None or flags is None:
        raise OSError("directory-free result spools require Linux memfd_create")
    descriptors = [create("pineforge-hpo-run", flags=flags)]
    try:
        # Only move descriptors we just allocated. A closed arena/progress fd
        # must stay closed when passed to the child, not become a result spool.
        while descriptors[-1] in reserved_fds:
            descriptors.append(os.dup(descriptors[-1]))
        spool = os.fdopen(descriptors[-1], "w+b")
    except BaseException:
        for descriptor in descriptors:
            try:
                os.close(descriptor)
            except OSError:
                pass
        raise
    for descriptor in descriptors[:-1]:
        os.close(descriptor)
    return spool


def _forwarded_options(
    args: argparse.Namespace, trials_file: str | None = None
) -> list[str]:
    """Return the options that `run` and `walk-forward` hand to the native runner."""
    options: list[str] = []
    if args.progress_fd is not None:
        options.extend(("--progress-fd", str(args.progress_fd)))
    if trials_file:
        options.extend(("--trials-file", str(Path(trials_file).expanduser().resolve())))
    if args.trials_out is not None:
        options.extend(("--trials-out", args.trials_out))
    if args.row_space is not None:
        options.extend(("--row-space", args.row_space))
    recorded_space_bytes = args.max_recorded_space_bytes
    if recorded_space_bytes is not None:
        if recorded_space_bytes != "unlimited":
            try:
                recorded_space_bytes = str(_uint64_argument(recorded_space_bytes))
            except (argparse.ArgumentTypeError, ValueError) as error:
                raise _cli_error(
                    "hpo_cli_usage",
                    {},
                    "--max-recorded-space-bytes requires 0 (automatic), "
                    "a positive uint64, or unlimited",
                ) from error
        options.extend(("--max-recorded-space-bytes", recorded_space_bytes))
    if args.best_k is not None:
        options.extend(("--best-k", args.best_k))
    if args.no_improvement_trials:
        options.extend(("--no-improvement-trials", str(args.no_improvement_trials)))
    return options


def _is_jailed() -> bool:
    return "PF_SCRATCH_ARENA_FD" in os.environ


def _inherited_fds(progress_fd: int | None) -> tuple[int, ...]:
    """Return the descriptors that the native runner keeps open."""
    if _is_jailed() and progress_fd == 5:
        raise _cli_error(
            "hpo_cli_usage",
            {},
            "--progress-fd 5 conflicts with the engine's inherited scratch arena",
        )
    descriptors = () if progress_fd is None else (progress_fd,)
    return (*descriptors, 5) if _is_jailed() else descriptors


def _part_options(args: argparse.Namespace) -> list[str]:
    """Native options of a part of a study in a folder, besides that folder."""
    options: list[str] = []
    if args.study_commit_seconds is not None:
        options.extend(("--study-commit-seconds", str(args.study_commit_seconds)))
    for name in ("keep_replaced", "no_join", "accept_new_strategy"):
        if getattr(args, name):
            options.append("--" + name.replace("_", "-"))
    if args.tpe_history_switch is not None:
        options.extend(("--tpe-history-switch", args.tpe_history_switch))
    if args.study_dir is None and options:
        raise _cli_error("hpo_cli_usage", {}, f"{options[0]} requires --study-dir")
    return options


def _resume_advice(lines: list[str], output: Path) -> list[str]:
    """Name the published result, never a pipe or a file that wasn't saved."""
    conditional = "If you saved the result, run again with --warm-start FILE"
    if not any(conditional in line for line in lines):
        return lines
    try:
        path = output.expanduser()
        if not path.is_file() or not path.stat().st_size:
            return lines
        name = str(path.absolute())
    except OSError:
        return lines
    if not name.isprintable():
        return lines
    advice = "Run again with --warm-start " + shlex.quote(name)
    return [
        line.replace(conditional, advice, 1)
        if line.startswith(_STOP_LINE.decode("ascii"))
        else line
        for line in lines
    ]


def _run(
    args: argparse.Namespace,
    *,
    publication_state: _PublicationState | None = None,
) -> int:
    # A chunk of 1 retains the entire buffer through the [-0:] slice in peek().
    chunk_bytes = _run_byte_bound(args.result_chunk_bytes, "--result-chunk-bytes", 2)
    # Every diagnostic read needs a positive size; no retention slice uses this bound.
    diagnostic_bytes = _run_byte_bound(args.diagnostic_bytes, "--diagnostic-bytes", 1)
    forwarded = _forwarded_options(args, args.trials_file)
    jailed = _is_jailed()
    inherited_fds = _inherited_fds(args.progress_fd)
    part_options = _part_options(args)
    outputs = _OutputPaths(
        overwrite=args.overwrite,
        keep_parent=args.trials_out in (None, "all") and args.study_dir is None,
    )
    if args.output:
        outputs.add("--output", Path(args.output).expanduser(), _result_prefix)
    if args.trials_file:
        outputs.add("--trials-file", Path(args.trials_file).expanduser(), _trial_prefix)
    study = load_study_spec(
        args.study,
        continuation=args.warm_start is not None or args.study_dir is not None,
    )
    command, artifact = prepare_run(
        study.spec_path,
        args.engine_root,
        args.cache_dir,
        native=args.native,
        compiler=args.compiler,
        eigen_include=args.eigen_include,
        warm_start=args.warm_start,
        symbol_feeds=args.symbol_feeds,
        syminfo=args.syminfo,
        session_calendar=args.session_calendar,
        study_dir=args.study_dir,
        _outputs=outputs,
        _max_trials=args.max_trials,
    )
    _note_other_engine(artifact, args.engine_root)
    if args.max_trials is not None:
        command[command.index("--max-trials") + 1] = str(args.max_trials)
    command.extend(part_options)
    command.extend(forwarded)
    if args.overwrite:
        command.append("--overwrite")
    # None selects directory-free spools for jailed stdout-only runs.
    # Unjailed runs still honor non-empty TMPDIR without an alternate retry.
    directory = None
    if jailed and args.output:
        # The native trial spool needs the writable output parent even though Python
        # adds metadata and publishes the final document after the child returns.
        output_path = Path(args.output).expanduser().resolve()
        command.extend(("--output", str(output_path)))
        directory = str(output_path.parent)
    elif not jailed:
        directory = os.environ.get("TMPDIR") or "/tmp"
    try:
        stdout = _run_spool(directory, inherited_fds)
    except OSError as error:
        raise _cli_error("hpo_output_io_failed", {}, str(error)) from error
    try:
        try:
            completed = _run_native(
                command,
                stdout,
                inherited_fds,
                chunk_bytes=chunk_bytes,
                diagnostic_bytes=diagnostic_bytes,
            )
        except OSError as error:
            raise _cli_error(
                "hpo_toolchain_unavailable",
                {"reason": "native_runner"},
                f"cannot start native runner: {error}",
            ) from error
        if completed.returncode in {WARM_START_EXIT, SPACE_EXHAUSTED_EXIT}:
            print(completed.stderr.strip(), file=sys.stderr, flush=True)
            stdout.seek(0)
            if any(
                chunk.strip() for chunk in iter(lambda: stdout.read(chunk_bytes), b"")
            ):
                _copy_run_stdout(
                    stdout,
                    chunk_bytes=chunk_bytes,
                    publication_state=publication_state,
                )
            return completed.returncode
        if completed.returncode not in {0, 2} and not (
            completed.returncode == _ENDED_BY_TRIAL_EXIT
            and _is_study_result(
                stdout, chunk_bytes=chunk_bytes, diagnostic_bytes=diagnostic_bytes
            )
        ):
            raise _native_run_error(
                completed,
                stdout,
                chunk_bytes=chunk_bytes,
                diagnostic_bytes=diagnostic_bytes,
                study_dir=args.study_dir,
            )
        try:
            rendered = _run_spool(directory, inherited_fds)
        except OSError as error:
            raise _cli_error("hpo_output_io_failed", {}, str(error)) from error
        try:
            reader = _ResultJson(
                stdout, chunk_bytes=chunk_bytes, diagnostic_bytes=diagnostic_bytes
            )
            reader.seek(0)
            try:
                reader.whitespace()
                if reader.peek() != b"{":
                    reader.skip()
                    reader.finish()
                    raise _cli_error(
                        "hpo_plugin_invalid",
                        {"reason": "validation"},
                        "native runner returned a non-object JSON result",
                    )
                reader.render(
                    rendered,
                    overrides={
                        "study": str(study.spec_path),
                        "strategy_id": study.strategy.id,
                        "dataset_id": study.strategy.dataset_ids[0],
                        "artifact": artifact,
                    },
                )
                reader.finish()
            except (json.JSONDecodeError, UnicodeDecodeError) as error:
                # Preserve the stdlib diagnostic for small malformed documents,
                # without ever giving json.loads an unbounded result.
                detail = error
                if stdout.seek(0, os.SEEK_END) <= diagnostic_bytes:
                    stdout.seek(0)
                    try:
                        json.loads(
                            stdout.read(diagnostic_bytes).decode(
                                locale.getpreferredencoding(False)
                            )
                        )
                    except (json.JSONDecodeError, UnicodeDecodeError) as original:
                        detail = original
                raise _cli_error(
                    "hpo_plugin_invalid",
                    {"reason": "validation"},
                    f"native runner returned invalid JSON: {detail}",
                ) from error
            except OSError as error:
                raise _cli_error("hpo_output_io_failed", {}, str(error)) from error
            try:
                rendered.write(b"\n")
                rendered.flush()
            except OSError as error:
                raise _cli_error("hpo_output_io_failed", {}, str(error)) from error
            if args.output:
                _write_run_output(Path(args.output), rendered, chunk_bytes=chunk_bytes)
            # The strategy library writes there too; these lines are the runner's own.
            own = "pineforge-hpo-native: "
            said = [
                line for line in completed.stderr.splitlines() if line.startswith(own)
            ]
            if args.output and args.trials_out in (None, "all"):
                said = _resume_advice(said, Path(args.output))
            # One of the warnings can say that the figures of the result are wrong.
            warnings = [line for line in said if line.startswith(own + "warning: ")]
            _say(warnings)
            try:
                _copy_run_stdout(
                    rendered,
                    chunk_bytes=chunk_bytes,
                    publication_state=publication_state,
                )
            finally:
                _say([line for line in said if line not in warnings])
            return completed.returncode
        finally:
            rendered.close()
    finally:
        stdout.close()


def _walk_forward(
    args: argparse.Namespace,
    *,
    publication_state: _PublicationState | None = None,
) -> int:
    forwarded = _forwarded_options(args)
    inherited_fds = _inherited_fds(args.progress_fd)
    command, artifact = prepare_run(
        args.study,
        args.engine_root,
        args.cache_dir,
        native=args.native,
        compiler=args.compiler,
        eigen_include=args.eigen_include,
        symbol_feeds=args.symbol_feeds,
        syminfo=args.syminfo,
        session_calendar=args.session_calendar,
        output_dir=args.output_dir,
        window_plan=args.window_plan,
    )
    _note_other_engine(artifact, args.engine_root)
    command.extend(forwarded)
    # The runner prints the result or the failure itself, just as they are printed here.
    try:
        with _native_process(command, pass_fds=inherited_fds) as process:
            process.wait()
    except OSError as error:
        raise _cli_error(
            "hpo_toolchain_unavailable",
            {"reason": "native_runner"},
            f"cannot start native runner: {error}",
        ) from error
    if process.returncode < 0:
        raise _cli_error(
            "hpo_unclassified_error",
            {},
            f"native runner was ended by signal {-process.returncode}; "
            "the same command goes on with the first window that is not finished",
        )
    return process.returncode


def _space_info(
    args: argparse.Namespace,
    *,
    publication_state: _PublicationState | None = None,
) -> int:
    study = load_study_spec(args.spec, continuation=True)
    print(
        json.dumps(
            space_info(study, args.warm_start, native=args.native),
            sort_keys=True,
            allow_nan=False,
        )
    )
    return 0


def _protect_encoding_inputs(outputs: _OutputPaths, spec: Path) -> None:
    """The encoder also accepts a recorded space without a full executable study."""
    outputs.protect(spec, "the study file")
    document = _read_json_input(spec, "study")
    if not isinstance(document, dict):
        return

    def path(value: Any) -> Path | None:
        return spec.parent / value if isinstance(value, str) and value else None

    index = document.get("symbol_feeds")
    _protect_feeds(outputs, path(index) or index, spec.parent)
    datasets = document.get("datasets")
    for dataset in datasets if isinstance(datasets, list) else ():
        if isinstance(dataset, dict):
            _protect_prices(
                outputs,
                path(dataset.get("ohlcv")),
                path(dataset.get("ohlcv_bin")),
                path(dataset.get("aux_security_feed")),
            )
    strategies = document.get("strategies")
    for strategy in strategies if isinstance(strategies, list) else ():
        if isinstance(strategy, dict):
            outputs.protect(path(strategy.get("source")), "the Pine script")
            plugin = path(strategy.get("artifact"))
            if plugin is not None:
                _protect_strategy(outputs, plugin)
    sampler = document.get("sampler")
    if isinstance(sampler, dict) and isinstance(sampler.get("config"), dict):
        outputs.protect(
            path(sampler["config"].get("candidates_file")), "the candidate list"
        )


def _warm_encode(
    args: argparse.Namespace,
    *,
    publication_state: _PublicationState | None = None,
) -> int:
    outputs = _OutputPaths(overwrite=args.overwrite)
    outputs.add(
        "--output",
        Path(args.output),
        lambda src: src.read(len(_WARM_MAGIC)) == _WARM_MAGIC,
    )
    outputs.protect(Path(args.input), "the input history")
    _protect_encoding_inputs(outputs, Path(args.spec))
    native = _resolve_native(args.native)
    outputs.protect(native, "the native runner")
    outputs.check_existing()
    command = [
        str(native),
        "warm-encode",
        "--spec",
        args.spec,
        "--input",
        args.input,
        "--output",
        args.output,
    ]
    if args.block_trials is not None:
        if args.block_trials <= 0:
            raise _cli_error("hpo_cli_usage", {}, "--block-trials must be positive")
        command.extend(("--block-trials", str(args.block_trials)))
    if args.overwrite:
        command.append("--overwrite")
    return subprocess.run(command, check=False).returncode


def _study(
    args: argparse.Namespace,
    *,
    publication_state: _PublicationState | None = None,
) -> int:
    arguments = args.arguments
    output = None
    overwrite = False
    if arguments[:1] == ["export"] and len(arguments) >= 2:
        options = iter(arguments[2:])
        arguments = arguments[:2]
        for option in options:
            if option == "--overwrite":
                if not overwrite:
                    arguments.append(option)
                overwrite = True
                continue
            arguments.append(option)
            value = next(options, None)
            if value is None:
                break
            arguments.append(value)
            if option == "--output":
                output = value
    outputs = _OutputPaths(overwrite=overwrite)
    if output:
        outputs.add("--output", Path(output), _trial_prefix)
        outputs.study_files(Path(arguments[1]), export=True)
    native = _resolve_native(args.native)
    outputs.protect(native, "the native runner")
    outputs.check_existing()
    command = [str(native), "study", *arguments]
    return subprocess.run(command, check=False).returncode


def _add_overwrite(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "--overwrite",
        action="store_true",
        help="allow replacing unrelated files at output paths; inputs stay protected",
    )


def _add_build_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument("--engine-root", help="pineforge-engine source/build tree")
    parser.add_argument("--cache-dir", help="content-addressed artifact cache")
    parser.add_argument("--compiler", help="C++ compiler path")
    parser.add_argument("--eigen-include", help="Eigen include directory")


def _uint64_argument(value: str) -> int:
    if not value.isascii() or not value.isdecimal():
        raise argparse.ArgumentTypeError("expected an unsigned 64-bit integer")
    digits = value.lstrip("0") or "0"
    maximum = str(_UINT64_MAX)
    if (len(digits), digits) > (len(maximum), maximum):
        raise argparse.ArgumentTypeError(
            f"expected an unsigned 64-bit integer no greater than {maximum}"
        )
    return int(digits)


def _trials_out_argument(value: str) -> str:
    if value not in ("all", "best-k", "none"):
        raise argparse.ArgumentTypeError("--trials-out must be all, best-k, or none")
    return value


def _row_space_argument(value: str) -> str:
    if value not in ("full", "hash", "none"):
        raise argparse.ArgumentTypeError("--row-space must be full, hash, or none")
    return value


def _best_k_argument(value: str) -> str:
    # Match native parse_u64/std::stoull, preserving the original argv spelling.
    integer_error = f"--best-k requires a non-negative integer, got `{value}`"
    match = re.fullmatch(r"\s*([+-]?)([0-9]+)", value, flags=re.ASCII)
    if value.startswith("-") or match is None:
        raise argparse.ArgumentTypeError(integer_error)
    digits = match[2].lstrip("0") or "0"
    if len(digits) > 20 or int(digits) > (1 << 64) - 1:
        raise argparse.ArgumentTypeError(integer_error)
    number = int(digits)
    if match[1] == "-":
        # Native only rejects a minus at the first character, before std::stoull.
        number = -number % (1 << 64)
    if not 1 <= number <= 1000000:
        raise argparse.ArgumentTypeError("--best-k must be between 1 and 1000000")
    return value


def _add_study_options(parser: argparse.ArgumentParser) -> None:
    """Add the study and the options that `run` and `walk-forward` share."""
    parser.add_argument("study", help="StudySpec JSON path")
    parser.add_argument("--native", help="pineforge-hpo-native executable")
    parser.add_argument(
        "--symbol-feeds",
        help="index of other symbols' bars and the chart's own bars of higher "
        "timeframes (overrides work.json symbol_feeds)",
    )
    parser.add_argument(
        "--syminfo",
        help="chart symbol metadata JSON passed to the native run",
    )
    parser.add_argument(
        "--session-calendar",
        help="engine session calendar JSON (pineforge-symbol-calendar/v1)",
    )
    parser.add_argument(
        "--progress-fd", type=int, help="terminal new trials descriptor"
    )
    parser.add_argument(
        "--trials-out",
        type=_trials_out_argument,
        default=None,
        metavar="{all,best-k,none}",
        help="final trial retention (native default: all)",
    )
    parser.add_argument(
        "--row-space",
        type=_row_space_argument,
        default=None,
        metavar="{full,hash,none}",
        help="row space metadata (native default: full)",
    )
    parser.add_argument(
        "--max-recorded-space-bytes",
        default=None,
        metavar="N|unlimited",
        help="native emitted space JSON byte limit: 0/default selects automatic "
        "min(UINT64_MAX, 2*B), where B is the complete pre-trial descriptor's UTF-8 bytes; "
        "positive uint64 sets a hard bound; unlimited bypasses the cap",
    )
    parser.add_argument(
        "--best-k",
        type=_best_k_argument,
        default=None,
        metavar="N",
        help="retained feasible winners, 1..1000000 (native default: 10)",
    )
    parser.add_argument(
        "--no-improvement-trials",
        type=_uint64_argument,
        default=0,
        help="stop after N ordered trials without a strict feasible improvement (0 disables)",
    )
    _add_build_options(parser)


def _parser() -> argparse.ArgumentParser:
    parser = _FailureArgumentParser(
        prog="pineforge-hpo",
        description="Compile PineScript strategies and run native PineForge HPO studies.",
    )
    parser.add_argument(
        "--version", action="version", version=f"%(prog)s {__version__}"
    )
    commands = parser.add_subparsers(dest="command", required=True)

    compile_parser = commands.add_parser(
        "compile", help="build/cache a strategy plugin"
    )
    compile_parser.add_argument("source", help="PineScript strategy source")
    _add_build_options(compile_parser)
    compile_parser.set_defaults(handler=_compile)

    run_parser = commands.add_parser("run", help="execute a StudySpec v1 JSON file")
    _add_study_options(run_parser)
    run_parser.add_argument(
        "--output",
        "--o",
        help="write the final JSON result atomically; use --overwrite to replace "
        "another kind of file",
    )
    _add_overwrite(run_parser)
    run_parser.add_argument(
        "--result-chunk-bytes",
        default=_RUN_CHUNK_BYTES_DEFAULT,
        metavar="N",
        help="result and stderr read/copy chunk bytes (minimum 2; default 65536)",
    )
    run_parser.add_argument(
        "--diagnostic-bytes",
        default=_RUN_DIAGNOSTIC_BYTES_DEFAULT,
        metavar="N",
        help="stderr, failure field and scalar byte cap (minimum 1; default 65536)",
    )
    run_parser.add_argument(
        "--warm-start",
        help="binary v2 blocks, parent fd-3 JSONL or complete result JSON",
    )
    run_parser.add_argument(
        "--trials-file",
        help="write only new trials as JSONL; use --overwrite to replace "
        "another kind of file",
    )
    run_parser.add_argument(
        "--study-dir",
        metavar="DIR",
        help="make the next part of the study in the folder DIR, or begin one there",
    )
    run_parser.add_argument(
        "--max-trials",
        type=_uint64_argument,
        metavar="N",
        help="new trials of this run, in place of the study's sampler.trials",
    )
    run_parser.add_argument(
        "--study-commit-seconds",
        type=float,
        metavar="S",
        help="time between two commits (native default: 60)",
    )
    run_parser.add_argument(
        "--keep-replaced",
        action="store_true",
        help="leave files in DIR that others have replaced",
    )
    run_parser.add_argument(
        "--no-join", action="store_true", help="put off joining small files"
    )
    run_parser.add_argument(
        "--accept-new-strategy",
        action="store_true",
        help="go on with another build of the strategy",
    )
    run_parser.add_argument(
        "--tpe-history-switch",
        choices=("never",),
        help="let the TPE sampler of a study in a folder keep every trial in its state",
    )
    run_parser.set_defaults(handler=_run)

    walk_parser = commands.add_parser(
        "walk-forward",
        help="search and test one window of the price file after the other",
    )
    _add_study_options(walk_parser)
    walk_parser.add_argument(
        "--output-dir",
        required=True,
        help="folder for the results of every window; after a break the same command "
        "goes on where it stopped",
    )
    walk_parser.add_argument(
        "--window-plan",
        metavar="FILE",
        help="planner library that the artifact records (default: the one beside the "
        "engine library)",
    )
    walk_parser.set_defaults(handler=_walk_forward)

    info_parser = commands.add_parser(
        "space-info", help="inspect coverage without execution"
    )
    info_parser.add_argument("--spec", required=True, help="StudySpec JSON path")
    info_parser.add_argument("--native", help="native binary loader for v2 input")
    info_parser.add_argument(
        "--warm-start",
        help="binary v2 blocks, parent fd-3 JSONL or complete result JSON",
    )
    info_parser.set_defaults(handler=_space_info)
    encode_parser = commands.add_parser(
        "warm-encode", help="encode JSON/JSONL history as v2"
    )
    encode_parser.add_argument("--spec", required=True, help="StudySpec JSON path")
    encode_parser.add_argument(
        "--input", required=True, help="complete JSON/JSONL history"
    )
    encode_parser.add_argument(
        "--output",
        "--o",
        required=True,
        help="binary warm output path; use --overwrite to replace another kind of file",
    )
    _add_overwrite(encode_parser)
    encode_parser.add_argument(
        "--block-trials", type=int, help="maximum rows per output block"
    )
    encode_parser.add_argument("--native", help="pineforge-hpo-native executable")
    encode_parser.set_defaults(handler=_warm_encode)
    study_parser = commands.add_parser(
        "study", help="inspect, plan, join or export a study that keeps its own folder"
    )
    study_parser.add_argument(
        "--native", help="pineforge-hpo-native executable; goes in front of the action"
    )
    study_parser.add_argument(
        "arguments",
        nargs=argparse.REMAINDER,
        metavar="{plan,check,join,info,export} DIR ...",
        help="forwarded to the native command `study`; export DIR --output FILE "
        "writes trials as JSONL; use --overwrite to replace another kind of file",
    )
    study_parser.set_defaults(handler=_study)
    return parser


def _format_artifact_error(error: ArtifactBuildError) -> str:
    detail = f"artifact {error.stage} failed: {error}"
    if error.diagnostics:
        diagnostics = "; ".join(
            f"{item.severity}: {item.message}" for item in error.diagnostics
        )
        detail += f" ({diagnostics})"
    elif error.stderr.strip():
        detail += f" ({error.stderr.strip()})"
    return detail


def _report_late_publication_error(
    error: BaseException, publication_state: _PublicationState
) -> bool:
    if not publication_state.started:
        return False
    print(f"pineforge-hpo: {error}", file=sys.stderr)
    return True


def main(argv: Sequence[str] | None = None) -> int:
    args = _parser().parse_args(argv)
    publication_state = _PublicationState()
    try:
        return int(args.handler(args, publication_state=publication_state))
    # These four typed publication checks are defensive: _run currently raises
    # typed failures before publication; late I/O is reported by the generic
    # handler below.
    except WarmStartError as error:
        if _report_late_publication_error(error, publication_state):
            return 1
        print(f"pineforge-hpo: {error}", file=sys.stderr)
        print(
            json.dumps(failure_document(error, WARM_START_EXIT), separators=(",", ":"))
        )
        return WARM_START_EXIT
    except SpaceExhaustedError as error:
        if _report_late_publication_error(error, publication_state):
            return 1
        print(f"pineforge-hpo: {error}", file=sys.stderr)
        print(
            json.dumps(
                failure_document(error, SPACE_EXHAUSTED_EXIT), separators=(",", ":")
            )
        )
        return SPACE_EXHAUSTED_EXIT
    except ArtifactBuildError as error:
        if _report_late_publication_error(error, publication_state):
            return 1
        print(f"pineforge-hpo: {_format_artifact_error(error)}", file=sys.stderr)
        print(json.dumps(failure_document(error, 1), separators=(",", ":")))
    except (CliError, StudySpecError, WindowPlanError) as error:
        if _report_late_publication_error(error, publication_state):
            return 1
        print(f"pineforge-hpo: {error}", file=sys.stderr)
        print(json.dumps(failure_document(error, 1), separators=(",", ":")))
    except Exception as error:
        import traceback

        if _report_late_publication_error(error, publication_state):
            traceback.print_exc()
            return 1

        traceback.print_exc()
        print(json.dumps(failure_document(error, 1), separators=(",", ":")))
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
