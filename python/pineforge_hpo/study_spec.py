"""Dependency-free StudySpec v1 JSON loader and validator."""

from __future__ import annotations

from ._editor import editor_text
from .error import HpoError

from dataclasses import dataclass
from datetime import datetime
from fractions import Fraction
import json
import math
from pathlib import Path
import re
from typing import Any, Mapping

JsonScalar = str | int | float | bool | None


@dataclass(frozen=True)
class ValidationIssue:
    """One path-qualified StudySpec validation failure."""

    path: str
    message: str

    def __str__(self) -> str:
        return f"{self.path}: {self.message}"


class StudySpecError(HpoError, ValueError):
    """Aggregate error containing every issue found in one StudySpec."""

    def __init__(self, issues: list[ValidationIssue] | tuple[ValidationIssue, ...]):
        self.issues = tuple(issues)
        super().__init__("; ".join(str(issue) for issue in self.issues))
        self.with_failure("hpo_study_spec_invalid", {"reason": "study"})


@dataclass(frozen=True)
class ParameterSpec:
    """Normalized integer, real, Boolean, or categorical search dimension."""

    kind: str
    low: int | float | None = None
    high: int | float | None = None
    step: int | float | None = None
    log: bool = False
    choices: tuple[JsonScalar, ...] = ()


@dataclass(frozen=True)
class StrategySpec:
    """One Pine source or compiled artifact and its runtime inputs."""

    id: str
    source: Path | None
    artifact: Path | None
    dataset_ids: tuple[str, ...]
    fixed_inputs: Mapping[str, JsonScalar]
    strategy_overrides: Mapping[str, JsonScalar]
    search_space: Mapping[str, ParameterSpec]


@dataclass(frozen=True)
class DatasetSpec:
    """One OHLCV source and its PineForge timeframe interpretation."""

    id: str
    ohlcv: Path | None
    input_tf: str
    script_tf: str
    chart_timezone: str
    ohlcv_bin: Path | None = None
    verify_bin: str = "full"
    trade_start_ms: int | str | None = None
    aux_security_feed: Path | None = None
    aux_security_input_tf: str | None = None
    window_start_ms: int | str | None = None
    window_end_ms: int | str | None = None


@dataclass(frozen=True)
class ObjectiveSpec:
    """Objective direction, expression, and constraints."""

    kind: str
    direction: str
    expression: str | None = None
    constraints: tuple[str, ...] = ()
    nan_policy: str = "fail_trial"
    division_by_zero: str = "fail_trial"


@dataclass(frozen=True)
class TpeSamplerConfig:
    """Validated native TPE model and batching controls."""

    startup_trials: int = 10
    ei_candidates: int = 24
    gamma_fraction: float = 0.10
    gamma_cap: int = 25
    prior_weight: float = 1.0
    constant_liar: bool = True
    history_switch: int | None = None
    max_threads: int = 0


@dataclass(frozen=True)
class SamplerSpec:
    """Sampler selection, deterministic seed, budget, and candidate policy."""

    kind: str
    seed: int
    trials: int
    candidate_policy: str = "sampler_default"
    config: TpeSamplerConfig | None = None
    candidates_file: Path | None = None
    scramble: str | None = None


@dataclass(frozen=True)
class ExecutionSpec:
    """Native trial worker and failure-policy configuration."""

    workers: int
    isolation: str
    timeout_seconds: float | None = None
    fail_fast: bool = False
    batch_size: int | None = None
    batch_lag: int = 0
    # Schedule selector. "batches" is the default and stays byte-identical to 0.12.0;
    # "rolling" refills a free worker slot at once from whatever has finished.
    schedule: str = "batches"
    pruner: str = "none"
    pruner_rungs: tuple[float, ...] = (0.25, 0.5)
    pruner_eta: int = 2


@dataclass(frozen=True)
class WalkLengthSpec:
    """A stretch of the price file: a number of months, weeks, days, or bars."""

    count: int
    unit: str


@dataclass(frozen=True)
class WalkForwardSpec:
    """How ``walk-forward`` cuts the price file; ``None`` is the runner's default."""

    train: WalkLengthSpec
    test: WalkLengthSpec
    mode: str = "rolling"
    step: WalkLengthSpec | None = None
    gap: WalkLengthSpec | None = None
    start_ms: int | str | None = None
    end_ms: int | str | None = None
    warmup_bars: int | None = None
    train_warmup_bars: int | None = None


@dataclass(frozen=True)
class StudySpec:
    """Fully validated and path-resolved executable StudySpec v1."""

    schema_version: int
    mode: str
    strategy: StrategySpec
    datasets: tuple[DatasetSpec, ...]
    objective: ObjectiveSpec
    sampler: SamplerSpec
    execution: ExecutionSpec
    spec_path: Path
    symbol_feeds: Path | Mapping[str, Any] | None = None
    walk_forward: WalkForwardSpec | None = None

    @property
    def search_space(self) -> Mapping[str, ParameterSpec]:
        """Return the selected strategy's tunable input dimensions."""

        return self.strategy.search_space

    @property
    def fixed_inputs(self) -> Mapping[str, JsonScalar]:
        """Return Pine inputs applied unchanged to every trial."""

        return self.strategy.fixed_inputs

    @property
    def overrides(self) -> Mapping[str, JsonScalar]:
        """Return runtime ``strategy(...)`` overrides applied to every trial."""

        return self.strategy.strategy_overrides

    @classmethod
    def from_json(cls, path: str | Path, *, require_files: bool = False) -> "StudySpec":
        """Load a StudySpec with the same validation as :func:`load_study_spec`."""

        return load_study_spec(path, require_files=require_files)


def _reject_duplicate_keys(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            raise StudySpecError([ValidationIssue("$", f"duplicate JSON key {key!r}")])
        result[key] = value
    return result


def _reject_json_constant(value: str) -> None:
    raise StudySpecError(
        [ValidationIssue("$", f"non-finite JSON number {value!r} is not allowed")]
    )


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


def _is_number(value: Any) -> bool:
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(value)
    except OverflowError:  # an integer beyond every float
        return False


def _is_scalar(value: Any) -> bool:
    return isinstance(value, (str, int, float, bool)) or value is None


def _check_unknown(
    value: Mapping[str, Any],
    allowed: set[str],
    path: str,
    issues: list[ValidationIssue],
) -> None:
    for key in value:
        if key not in allowed:
            issues.append(ValidationIssue(f"{path}.{key}", "unknown field"))


def _object(value: Any, path: str, issues: list[ValidationIssue]) -> dict[str, Any]:
    if not isinstance(value, Mapping):
        issues.append(ValidationIssue(path, "must be an object"))
        return {}
    return dict(value)


def _nonempty_string(value: Any, path: str, issues: list[ValidationIssue]) -> str:
    if not isinstance(value, str) or not value.strip():
        issues.append(ValidationIssue(path, "must be a non-empty string"))
        return ""
    return value


def _resolve_path(
    value: Any, path: str, base_dir: Path, issues: list[ValidationIssue]
) -> Path | None:
    text = _nonempty_string(value, path, issues)
    if not text:
        return None
    candidate = Path(text).expanduser()
    return (candidate if candidate.is_absolute() else base_dir / candidate).resolve()


def _unix_milliseconds(
    raw: Mapping[str, Any], name: str, path: str, issues: list[ValidationIssue]
) -> int | None:
    value = raw.get(name)
    if value is None or (_is_int(value) and -(1 << 63) <= value < 1 << 63):
        return value
    issues.append(
        ValidationIssue(f"{path}.{name}", "must be an integer of Unix milliseconds")
    )
    return None


def _scalar_map(
    value: Any, path: str, issues: list[ValidationIssue]
) -> dict[str, JsonScalar]:
    result: dict[str, JsonScalar] = {}
    raw = _object(value, path, issues)
    for key, item in raw.items():
        if not isinstance(key, str) or not key:
            issues.append(ValidationIssue(path, "keys must be non-empty strings"))
            continue
        if not _is_scalar(item) or (
            isinstance(item, float) and not math.isfinite(item)
        ):
            issues.append(
                ValidationIssue(f"{path}.{key}", "must be a finite JSON scalar")
            )
            continue
        result[key] = item
    return result


def _parse_parameter(
    value: Any, path: str, issues: list[ValidationIssue]
) -> ParameterSpec:
    raw = _object(value, path, issues)
    kind = _nonempty_string(raw.get("kind"), f"{path}.kind", issues)
    common = {"kind", "low", "high", "step", "log", "choices"}
    _check_unknown(raw, common, path, issues)

    if kind == "integer":
        low = raw.get("low")
        high = raw.get("high")
        step = raw.get("step", 1)
        log = raw.get("log", False)
        if not _is_int(low):
            issues.append(ValidationIssue(f"{path}.low", "must be an integer"))
        if not _is_int(high):
            issues.append(ValidationIssue(f"{path}.high", "must be an integer"))
        if not _is_int(step) or step <= 0:
            issues.append(ValidationIssue(f"{path}.step", "must be a positive integer"))
        if not isinstance(log, bool):
            issues.append(ValidationIssue(f"{path}.log", "must be a boolean"))
            log = False
        if _is_int(low) and _is_int(high) and low > high:
            issues.append(ValidationIssue(path, "low must not exceed high"))
        if log:
            if _is_int(low) and low <= 0:
                issues.append(
                    ValidationIssue(f"{path}.low", "must be positive for log sampling")
                )
            if _is_int(high) and high <= 0:
                issues.append(
                    ValidationIssue(f"{path}.high", "must be positive for log sampling")
                )
            if _is_int(step) and step > 0 and step != 1:
                issues.append(
                    ValidationIssue(
                        f"{path}.step", "must equal 1 for log integer sampling"
                    )
                )
        return ParameterSpec(
            kind=kind,
            low=low if _is_int(low) else None,
            high=high if _is_int(high) else None,
            step=step if _is_int(step) and step > 0 else None,
            log=log,
        )

    if kind == "real":
        low = raw.get("low")
        high = raw.get("high")
        step = raw.get("step")
        log = raw.get("log", False)
        if not _is_number(low):
            issues.append(ValidationIssue(f"{path}.low", "must be a finite number"))
        if not _is_number(high):
            issues.append(ValidationIssue(f"{path}.high", "must be a finite number"))
        if step is not None and (not _is_number(step) or step <= 0):
            issues.append(
                ValidationIssue(f"{path}.step", "must be a positive finite number")
            )
        if not isinstance(log, bool):
            issues.append(ValidationIssue(f"{path}.log", "must be a boolean"))
            log = False
        if _is_number(low) and _is_number(high) and low > high:
            issues.append(ValidationIssue(path, "low must not exceed high"))
        if log:
            if _is_number(low) and low <= 0:
                issues.append(
                    ValidationIssue(f"{path}.low", "must be positive for log sampling")
                )
            if _is_number(high) and high <= 0:
                issues.append(
                    ValidationIssue(f"{path}.high", "must be positive for log sampling")
                )
            if step is not None:
                issues.append(
                    ValidationIssue(
                        f"{path}.step", "is not supported for log real sampling"
                    )
                )
        return ParameterSpec(
            kind=kind,
            low=low if _is_number(low) else None,
            high=high if _is_number(high) else None,
            step=step if step is not None and _is_number(step) and step > 0 else None,
            log=log,
        )

    if kind == "categorical":
        if "log" in raw:
            issues.append(
                ValidationIssue(
                    f"{path}.log", "is only supported for integer and real dimensions"
                )
            )
        choices = raw.get("choices")
        normalized: list[JsonScalar] = []
        if not isinstance(choices, list) or not choices:
            issues.append(
                ValidationIssue(f"{path}.choices", "must be a non-empty array")
            )
        else:
            for index, choice in enumerate(choices):
                if not _is_scalar(choice) or (
                    isinstance(choice, float) and not math.isfinite(choice)
                ):
                    issues.append(
                        ValidationIssue(
                            f"{path}.choices[{index}]", "must be a finite JSON scalar"
                        )
                    )
                else:
                    normalized.append(choice)
        return ParameterSpec(kind=kind, choices=tuple(normalized))

    if kind == "boolean":
        if "log" in raw:
            issues.append(
                ValidationIssue(
                    f"{path}.log", "is only supported for integer and real dimensions"
                )
            )
        return ParameterSpec(kind=kind)

    if kind:
        issues.append(
            ValidationIssue(
                path + ".kind", "must be integer, real, boolean, or categorical"
            )
        )
    return ParameterSpec(kind=kind)


def _parse_search_space(
    value: Any, path: str, issues: list[ValidationIssue]
) -> dict[str, ParameterSpec]:
    raw = _object(value, path, issues)
    if not raw:
        issues.append(ValidationIssue(path, "must contain at least one tunable input"))
    output: dict[str, ParameterSpec] = {}
    for name, parameter in raw.items():
        if not isinstance(name, str) or not name:
            issues.append(
                ValidationIssue(path, "parameter names must be non-empty strings")
            )
            continue
        output[name] = _parse_parameter(parameter, f"{path}.{name}", issues)
    return output


def _parse_strategy(
    value: Any, base_dir: Path, issues: list[ValidationIssue]
) -> StrategySpec:
    path = "$.strategies[0]"
    raw = _object(value, path, issues)
    _check_unknown(
        raw,
        {
            "id",
            "source",
            "artifact",
            "datasets",
            "fixed_inputs",
            "strategy_overrides",
            "search_space",
        },
        path,
        issues,
    )
    strategy_id = _nonempty_string(raw.get("id"), f"{path}.id", issues)
    has_source = "source" in raw
    has_artifact = "artifact" in raw
    if has_source == has_artifact:
        issues.append(
            ValidationIssue(path, "must define exactly one of source or artifact")
        )
    source = (
        _resolve_path(raw.get("source"), f"{path}.source", base_dir, issues)
        if has_source
        else None
    )
    artifact = (
        _resolve_path(raw.get("artifact"), f"{path}.artifact", base_dir, issues)
        if has_artifact
        else None
    )

    dataset_ids_raw = raw.get("datasets")
    dataset_ids: list[str] = []
    if not isinstance(dataset_ids_raw, list) or not dataset_ids_raw:
        issues.append(ValidationIssue(f"{path}.datasets", "must be a non-empty array"))
    else:
        for index, dataset_id in enumerate(dataset_ids_raw):
            normalized = _nonempty_string(
                dataset_id, f"{path}.datasets[{index}]", issues
            )
            if normalized:
                dataset_ids.append(normalized)
        if len(set(dataset_ids)) != len(dataset_ids):
            issues.append(
                ValidationIssue(f"{path}.datasets", "must not contain duplicates")
            )

    fixed = _scalar_map(raw.get("fixed_inputs", {}), f"{path}.fixed_inputs", issues)
    overrides = _scalar_map(
        raw.get("strategy_overrides", {}), f"{path}.strategy_overrides", issues
    )
    search = _parse_search_space(
        raw.get("search_space"), f"{path}.search_space", issues
    )
    overlap = sorted(set(fixed) & set(search))
    if overlap:
        issues.append(
            ValidationIssue(
                path, "inputs cannot be both fixed and tunable: " + ", ".join(overlap)
            )
        )
    return StrategySpec(
        id=strategy_id,
        source=source,
        artifact=artifact,
        dataset_ids=tuple(dataset_ids),
        fixed_inputs=fixed,
        strategy_overrides=overrides,
        search_space=search,
    )


def _moment(
    raw: Mapping[str, Any], name: str, path: str, issues: list[ValidationIssue]
) -> int | str | None:
    value = raw.get(name)
    if not isinstance(value, str):
        return _unix_milliseconds(raw, name, path, issues)
    # Keep the spelling for the runner's notice. Only the runner knows the
    # chart bounds needed to interpret numbers near the Unix epoch.
    try:
        if re.fullmatch(r"[0-9]{8}([0-9]{6})?", value):
            fmt = "%Y%m%d" if len(value) == 8 else "%Y%m%d%H%M%S"
            moment = datetime.strptime(value, fmt)
        elif re.fullmatch(
            r"[0-9]{4}-[0-9]{2}-[0-9]{2}(T[0-9]{2}:[0-9]{2}(:[0-9]{2})?Z?)?", value
        ):
            moment = datetime.fromisoformat(value.removesuffix("Z"))
        else:
            raise ValueError
        if 1900 <= moment.year <= 2099:
            return value
    except ValueError:
        pass
    issues.append(
        ValidationIssue(
            f"{path}.{name}",
            "must be an integer or a UTC date (1900–2099), "
            "such as 2024-01-12 or 2024-01-12T09:30",
        )
    )
    return None


def _parse_window(
    raw: Mapping[str, Any],
    trade_start_ms: int | str | None,
    path: str,
    issues: list[ValidationIssue],
) -> tuple[int | str | None, int | str | None]:
    names = ("window_start_ms", "window_end_ms")
    seen = len(issues)
    start, end = (_moment(raw, name, path, issues) for name in names)
    if len(issues) != seen:
        return None, None
    for name, value, other, missing in (
        (names[0], start, names[1], end),
        (names[1], end, names[0], start),
    ):
        if value is not None and missing is None:
            issues.append(
                ValidationIssue(path, f"{name} {value} needs {other} as well")
            )
    if start is not None and end is not None:
        # Different units are ordered only after the runner has read the chart.
        if start == end:
            issues.append(
                ValidationIssue(
                    path, f"window_start_ms {start} must lie before window_end_ms {end}"
                )
            )
        if trade_start_ms is not None:
            issues.append(
                ValidationIssue(
                    f"{path}.trade_start_ms",
                    "cannot be combined with window_start_ms and window_end_ms: a "
                    "window has its own start of trading",
                )
            )
    return start, end


def _parse_dataset(
    value: Any, index: int, base_dir: Path, issues: list[ValidationIssue]
) -> DatasetSpec:
    path = f"$.datasets[{index}]"
    raw = _object(value, path, issues)
    _check_unknown(
        raw,
        {
            "id",
            "ohlcv",
            "ohlcv_bin",
            "verify_bin",
            "input_tf",
            "script_tf",
            "chart_timezone",
            "trade_start_ms",
            "window_start_ms",
            "window_end_ms",
            "aux_security_feed",
            "aux_security_input_tf",
        },
        path,
        issues,
    )
    dataset_id = _nonempty_string(raw.get("id"), f"{path}.id", issues)
    has_csv = "ohlcv" in raw
    has_binary = "ohlcv_bin" in raw
    verify_bin = raw.get("verify_bin", "full")
    if verify_bin not in ("full", "sidecar"):
        issues.append(ValidationIssue(f"{path}.verify_bin", "must be full or sidecar"))
        verify_bin = "full"
    if "verify_bin" in raw and not has_binary:
        issues.append(ValidationIssue(f"{path}.verify_bin", "requires ohlcv_bin"))
    if has_csv and has_binary:
        issues.append(
            ValidationIssue(path, "ohlcv and ohlcv_bin are mutually exclusive")
        )
    elif not has_csv and not has_binary:
        issues.append(ValidationIssue(path, "one of ohlcv or ohlcv_bin is required"))
    ohlcv = (
        _resolve_path(raw.get("ohlcv"), f"{path}.ohlcv", base_dir, issues)
        if has_csv
        else None
    )
    ohlcv_bin = (
        _resolve_path(raw.get("ohlcv_bin"), f"{path}.ohlcv_bin", base_dir, issues)
        if has_binary
        else None
    )
    input_tf = _nonempty_string(raw.get("input_tf"), f"{path}.input_tf", issues)
    script_tf_raw = raw.get("script_tf", input_tf)
    if not isinstance(script_tf_raw, str):
        issues.append(ValidationIssue(f"{path}.script_tf", "must be a string"))
        script_tf_raw = ""
    chart_timezone = _nonempty_string(
        raw.get("chart_timezone", "UTC"), f"{path}.chart_timezone", issues
    )
    trade_start_ms = _moment(raw, "trade_start_ms", path, issues)
    window_start_ms, window_end_ms = _parse_window(raw, trade_start_ms, path, issues)
    has_finer = "aux_security_feed" in raw
    if has_finer != ("aux_security_input_tf" in raw):
        issues.append(
            ValidationIssue(
                path, "aux_security_feed and aux_security_input_tf must be set together"
            )
        )
    return DatasetSpec(
        id=dataset_id,
        ohlcv=(ohlcv or (base_dir / "<invalid>")) if has_csv else None,
        input_tf=input_tf,
        script_tf=script_tf_raw,
        chart_timezone=chart_timezone,
        ohlcv_bin=ohlcv_bin,
        verify_bin=verify_bin,
        trade_start_ms=trade_start_ms,
        window_start_ms=window_start_ms,
        window_end_ms=window_end_ms,
        aux_security_feed=(
            _resolve_path(
                raw["aux_security_feed"], f"{path}.aux_security_feed", base_dir, issues
            )
            if has_finer
            else None
        ),
        aux_security_input_tf=(
            _nonempty_string(
                raw.get("aux_security_input_tf"),
                f"{path}.aux_security_input_tf",
                issues,
            )
            if has_finer
            else None
        ),
    )


def _parse_objective_policy(
    raw: Mapping[str, Any],
    name: str,
    other: str,
    issues: list[ValidationIssue],
    *,
    recorded: bool,
) -> str:
    value = raw.get(name, "fail_trial")
    if value == "reject":
        # Before 2.0.0 a second word for fail_trial.
        if not recorded:
            issues.append(
                ValidationIssue(
                    f"$.objective.{name}", "write fail_trial instead of reject"
                )
            )
        return "fail_trial"
    if value not in ("fail_trial", other):
        issues.append(
            ValidationIssue(f"$.objective.{name}", f"must be fail_trial or {other}")
        )
    return str(value)


def _parse_objective(
    value: Any, issues: list[ValidationIssue], *, recorded: bool = False
) -> ObjectiveSpec:
    """Parse an objective; ``recorded`` reads the one of a study that has already run.

    Such a study may still say what a new one may not, so that its result can be
    continued: ``requires`` and ``config``, which never had an effect, and ``reject``
    for ``fail_trial``.
    """
    path = "$.objective"
    raw = _object(value, path, issues)
    retired = {"requires", "config"}
    _check_unknown(
        raw,
        {
            "kind",
            "direction",
            "expression",
            "constraints",
            "nan_policy",
            "division_by_zero",
            *retired,
        },
        path,
        issues,
    )
    if not recorded:
        issues.extend(
            ValidationIssue(f"{path}.{name}", "it never had an effect; remove it")
            for name in raw
            if name in retired
        )
    kind = _nonempty_string(raw.get("kind"), f"{path}.kind", issues)
    direction = _nonempty_string(raw.get("direction"), f"{path}.direction", issues)
    if direction not in {"maximize", "minimize"}:
        issues.append(
            ValidationIssue(f"{path}.direction", "must be maximize or minimize")
        )

    expression: str | None = None
    if kind == "expression":
        expression = _nonempty_string(
            raw.get("expression"), f"{path}.expression", issues
        )
    elif kind:
        issues.append(ValidationIssue(f"{path}.kind", "must be expression"))

    constraints_raw = raw.get("constraints", [])
    constraints: list[str] = []
    if not isinstance(constraints_raw, list):
        issues.append(ValidationIssue(f"{path}.constraints", "must be an array"))
    else:
        for index, constraint in enumerate(constraints_raw):
            item = _nonempty_string(constraint, f"{path}.constraints[{index}]", issues)
            if item:
                constraints.append(item)

    return ObjectiveSpec(
        kind=kind,
        direction=direction,
        expression=expression,
        constraints=tuple(constraints),
        nan_policy=_parse_objective_policy(
            raw, "nan_policy", "propagate", issues, recorded=recorded
        ),
        division_by_zero=_parse_objective_policy(
            raw, "division_by_zero", "signed_infinity", issues, recorded=recorded
        ),
    )


def _parse_sampler(
    value: Any, base_dir: Path, issues: list[ValidationIssue]
) -> SamplerSpec:
    path = "$.sampler"
    raw = _object(value, path, issues)
    _check_unknown(
        raw, {"kind", "seed", "trials", "candidate_policy", "config"}, path, issues
    )
    kind = _nonempty_string(raw.get("kind"), f"{path}.kind", issues)
    if kind and kind not in {
        "grid",
        "random",
        "dlib_global",
        "tpe",
        "candidates",
        "sobol",
    }:
        issues.append(
            ValidationIssue(
                f"{path}.kind",
                "must be grid, random, dlib_global, tpe, candidates, or sobol",
            )
        )
    seed = raw.get("seed")
    trials = raw.get("trials")
    if not _is_int(seed) or seed < 0:
        issues.append(ValidationIssue(f"{path}.seed", "must be a non-negative integer"))
        seed = 0
    elif kind == "dlib_global" and seed > 2_147_483_647:
        issues.append(
            ValidationIssue(f"{path}.seed", "must be <= 2147483647 for dlib_global")
        )
    elif kind == "sobol" and seed > _UINT64_MAX:
        issues.append(
            ValidationIssue(f"{path}.seed", "must be <= 18446744073709551615 for sobol")
        )
    if not _is_int(trials) or trials <= 0:
        issues.append(ValidationIssue(f"{path}.trials", "must be a positive integer"))
        trials = 1
    candidate_policy = raw.get("candidate_policy", "sampler_default")
    if not isinstance(candidate_policy, str) or candidate_policy not in {
        "sampler_default",
        "without_replacement",
        "exhaustive",
    }:
        issues.append(
            ValidationIssue(
                f"{path}.candidate_policy",
                "must be sampler_default, without_replacement, or exhaustive",
            )
        )
        candidate_policy = "sampler_default"
    raw_config = _object(raw.get("config", {}), f"{path}.config", issues)
    config: TpeSamplerConfig | None = None
    candidates_file: Path | None = None
    scramble: str | None = None
    if kind == "sobol":
        # The scramble is the only option; the sampler itself lives in the native runner. The
        # seed above keys the digital shift (ignored by "none") and a 64-bit seed stays exact.
        config_path = f"{path}.config"
        _check_unknown(raw_config, {"scramble"}, config_path, issues)
        scramble = raw_config.get("scramble", "digital_shift")
        if not isinstance(scramble, str) or scramble not in {"digital_shift", "none"}:
            issues.append(
                ValidationIssue(
                    f"{config_path}.scramble", "must be digital_shift or none"
                )
            )
            scramble = "digital_shift"
    elif kind == "candidates":
        # The list is read only by the native runner. A relative path resolves
        # against the study file's directory, like every other path in the study.
        config_path = f"{path}.config"
        _check_unknown(raw_config, {"candidates_file"}, config_path, issues)
        candidates_file = _resolve_path(
            raw_config.get("candidates_file"),
            f"{config_path}.candidates_file",
            base_dir,
            issues,
        )
    elif kind == "tpe":
        config_path = f"{path}.config"
        _check_unknown(
            raw_config,
            {
                "startup_trials",
                "ei_candidates",
                "gamma_fraction",
                "gamma_cap",
                "prior_weight",
                "constant_liar",
                "history_switch",
                "max_threads",
            },
            config_path,
            issues,
        )

        startup_trials = raw_config.get("startup_trials", 10)
        if not _is_int(startup_trials) or startup_trials <= 0:
            issues.append(
                ValidationIssue(
                    f"{config_path}.startup_trials", "must be a positive integer"
                )
            )
            startup_trials = 10

        ei_candidates = raw_config.get("ei_candidates", 24)
        if (
            not _is_int(ei_candidates)
            or ei_candidates <= 0
            or ei_candidates > 1_000_000
        ):
            issues.append(
                ValidationIssue(
                    f"{config_path}.ei_candidates",
                    "must be an integer between 1 and 1000000",
                )
            )
            ei_candidates = 24

        gamma_fraction = raw_config.get("gamma_fraction", 0.10)
        if not _is_number(gamma_fraction) or gamma_fraction <= 0 or gamma_fraction > 1:
            issues.append(
                ValidationIssue(
                    f"{config_path}.gamma_fraction",
                    "must be a finite number greater than 0 and at most 1",
                )
            )
            gamma_fraction = 0.10

        gamma_cap = raw_config.get("gamma_cap", 25)
        if not _is_int(gamma_cap) or gamma_cap <= 0:
            issues.append(
                ValidationIssue(
                    f"{config_path}.gamma_cap", "must be a positive integer"
                )
            )
            gamma_cap = 25

        prior_weight = raw_config.get("prior_weight", 1.0)
        if not _is_number(prior_weight) or prior_weight <= 0:
            issues.append(
                ValidationIssue(
                    f"{config_path}.prior_weight",
                    "must be a finite number greater than 0",
                )
            )
            prior_weight = 1.0

        constant_liar = raw_config.get("constant_liar", True)
        if not isinstance(constant_liar, bool):
            issues.append(
                ValidationIssue(f"{config_path}.constant_liar", "must be a boolean")
            )
            constant_liar = True

        history_switch = raw_config.get("history_switch")
        if history_switch is not None and (
            not _is_int(history_switch) or not 0 < history_switch <= 2**64 - 1
        ):
            issues.append(
                ValidationIssue(
                    f"{config_path}.history_switch", "must be a positive uint64"
                )
            )
            history_switch = None

        max_threads = raw_config.get("max_threads", 0)
        if not _is_int(max_threads) or not 0 <= max_threads <= 1024:
            issues.append(
                ValidationIssue(
                    f"{config_path}.max_threads", "must be an integer in [0, 1024]"
                )
            )
            max_threads = 0

        config = TpeSamplerConfig(
            startup_trials=startup_trials,
            ei_candidates=ei_candidates,
            gamma_fraction=float(gamma_fraction),
            gamma_cap=gamma_cap,
            prior_weight=float(prior_weight),
            constant_liar=constant_liar,
            history_switch=history_switch,
            max_threads=max_threads,
        )
    elif raw_config:
        issues.append(
            ValidationIssue(f"{path}.config", "is reserved and must be empty")
        )
    return SamplerSpec(
        kind=kind,
        seed=seed,
        trials=trials,
        candidate_policy=str(candidate_policy),
        config=config,
        candidates_file=candidates_file,
        scramble=scramble,
    )


_UINT64_MAX = (1 << 64) - 1
_MAX_EXACT_REAL_ORDINALS = 1 << 53


def _fused_grid_value(index: int, step: float, low: float) -> float:
    fma = getattr(math, "fma", None)
    if fma is not None:
        try:
            return float(fma(float(index), step, low))
        except OverflowError:
            exact_sign = Fraction(index) * Fraction.from_float(
                step
            ) + Fraction.from_float(low)
            return -math.inf if exact_sign < 0 else math.inf
    # math.fma is unavailable on some supported Python 3.11/3.12 builds.
    # Fraction performs the multiply-add exactly before binary64 conversion.
    exact = Fraction(index) * Fraction.from_float(step) + Fraction.from_float(low)
    try:
        return float(exact)
    except OverflowError:
        return -math.inf if exact < 0 else math.inf


def _finite_parameter_cardinality(
    parameter: ParameterSpec,
    path: str,
    issues: list[ValidationIssue],
) -> int | None:
    if parameter.kind == "integer":
        if (
            not _is_int(parameter.low)
            or not _is_int(parameter.high)
            or not _is_int(parameter.step)
            or parameter.step <= 0
            or parameter.low > parameter.high
        ):
            return None
        return (parameter.high - parameter.low) // parameter.step + 1

    if parameter.kind == "real":
        if not _is_number(parameter.low) or not _is_number(parameter.high):
            return None
        low = float(parameter.low)
        high = float(parameter.high)
        if low > high:
            return None
        if low == high:
            return 1
        if parameter.log:
            issues.append(
                ValidationIssue(
                    path,
                    "non-constant log real is not supported by finite candidate policies",
                )
            )
            return None
        if parameter.step is None:
            issues.append(
                ValidationIssue(
                    f"{path}.step",
                    "is required for a varying real under a finite candidate policy",
                )
            )
            return None
        if not _is_number(parameter.step) or parameter.step <= 0:
            return None

        step = float(parameter.step)
        span = high - low
        scaled = span / step if math.isfinite(span) else high / step - low / step
        if not math.isfinite(scaled) or scaled < 0:
            issues.append(ValidationIssue(path, "finite cardinality exceeds uint64"))
            return None
        floored = math.floor(scaled)
        if floored >= _UINT64_MAX:
            issues.append(ValidationIssue(path, "finite cardinality exceeds uint64"))
            return None

        last_index = floored
        next_index = last_index + 1
        decoded_next = _fused_grid_value(next_index, step, low)
        if math.isfinite(decoded_next) and decoded_next <= math.nextafter(
            high, math.inf
        ):
            last_index = next_index
        if last_index == _UINT64_MAX:
            issues.append(ValidationIssue(path, "finite cardinality exceeds uint64"))
            return None
        count = last_index + 1
        if count > _MAX_EXACT_REAL_ORDINALS:
            issues.append(
                ValidationIssue(
                    path,
                    "finite stepped-real cardinality must not exceed 2^53",
                )
            )
            return None
        return count

    if parameter.kind == "boolean":
        return 2

    if parameter.kind == "categorical":
        return len(parameter.choices) if parameter.choices else None

    return None


def _validate_candidate_policy(
    strategy: StrategySpec,
    sampler: SamplerSpec,
    issues: list[ValidationIssue],
    *,
    continuation: bool = False,
) -> None:
    if sampler.candidate_policy == "sampler_default":
        return

    if sampler.kind not in {"grid", "tpe"}:
        if sampler.kind in {"random", "dlib_global", "candidates", "sobol"}:
            issues.append(
                ValidationIssue(
                    "$.sampler.candidate_policy",
                    "finite candidate policies are only supported by grid and tpe",
                )
            )
        return

    cardinality = 1
    cardinality_valid = True
    for name, parameter in strategy.search_space.items():
        count = _finite_parameter_cardinality(
            parameter,
            f"$.strategies[0].search_space.{name}",
            issues,
        )
        if count is None:
            cardinality_valid = False
            continue
        if count > _UINT64_MAX or cardinality > _UINT64_MAX // count:
            issues.append(
                ValidationIssue(
                    "$.strategies[0].search_space",
                    "finite cardinality exceeds uint64",
                )
            )
            cardinality_valid = False
            break
        cardinality *= count

    if not cardinality_valid or continuation:
        return

    if (
        sampler.candidate_policy == "without_replacement"
        and sampler.trials > cardinality
    ):
        issues.append(
            ValidationIssue(
                "$.sampler.trials",
                "must not exceed finite search-space cardinality "
                f"{cardinality} when candidate_policy=without_replacement",
            )
        )
    elif sampler.candidate_policy == "exhaustive" and sampler.trials != cardinality:
        issues.append(
            ValidationIssue(
                "$.sampler.trials",
                "must equal finite search-space cardinality "
                f"{cardinality} when candidate_policy=exhaustive",
            )
        )


def _parse_execution(value: Any, issues: list[ValidationIssue]) -> ExecutionSpec:
    path = "$.execution"
    raw = _object(value, path, issues)
    _check_unknown(
        raw,
        {
            "workers",
            "isolation",
            "timeout_seconds",
            "fail_fast",
            "batch_size",
            "batch_lag",
            "schedule",
            "pruner",
            "pruner_rungs",
            "pruner_eta",
        },
        path,
        issues,
    )
    workers = raw.get("workers")
    if not _is_int(workers) or workers <= 0:
        issues.append(ValidationIssue(f"{path}.workers", "must be a positive integer"))
        workers = 1
    isolation = _nonempty_string(raw.get("isolation"), f"{path}.isolation", issues)
    if isolation not in {"sequential", "threads"}:
        issues.append(
            ValidationIssue(f"{path}.isolation", "must be sequential or threads")
        )
    if isolation == "sequential" and workers != 1:
        issues.append(ValidationIssue(path, "sequential isolation requires workers=1"))
    timeout = raw.get("timeout_seconds")
    if timeout is not None and (not _is_number(timeout) or timeout <= 0):
        issues.append(
            ValidationIssue(f"{path}.timeout_seconds", "must be a positive number")
        )
        timeout = None
    fail_fast = raw.get("fail_fast", False)
    if not isinstance(fail_fast, bool):
        issues.append(ValidationIssue(f"{path}.fail_fast", "must be a boolean"))
        fail_fast = False
    batch_size = raw.get("batch_size")
    if batch_size is not None and (
        not _is_int(batch_size) or not 1 <= batch_size <= 1000000
    ):
        issues.append(
            ValidationIssue(f"{path}.batch_size", "must be an integer in [1, 1000000]")
        )
        batch_size = None
    batch_lag = raw.get("batch_lag", 0)
    if not _is_int(batch_lag) or batch_lag not in (0, 1):
        issues.append(ValidationIssue(f"{path}.batch_lag", "must be 0 or 1"))
        batch_lag = 0
    schedule = raw.get("schedule", "batches")
    if schedule not in ("batches", "rolling"):
        issues.append(ValidationIssue(f"{path}.schedule", "must be batches or rolling"))
        schedule = "batches"
    if schedule == "rolling":
        # A key counts as set when it is present in the study file with any value, so an
        # explicit batch_lag: 0 or a batch_size alongside rolling is refused too. The native
        # forwarder sends --batch-lag only when it is truthy, so an explicit batch_lag: 0 is
        # caught here rather than by the native runner.
        for key in ("batch_size", "batch_lag"):
            if key in raw:
                issues.append(
                    ValidationIssue(
                        f"{path}.{key}",
                        f"schedule=rolling takes neither batch_size nor batch_lag; remove {key}",
                    )
                )
    pruner = raw.get("pruner", "none")
    if pruner not in ("none", "median", "halving"):
        issues.append(
            ValidationIssue(f"{path}.pruner", "must be none, median, or halving")
        )
        pruner = "none"
    rungs = raw.get("pruner_rungs", [0.25, 0.5])
    if (
        not isinstance(rungs, list)
        or not rungs
        or any(not _is_number(rung) or not 0 < rung < 1 for rung in rungs)
        or any(left >= right for left, right in zip(rungs, rungs[1:]))
    ):
        issues.append(
            ValidationIssue(f"{path}.pruner_rungs", "must increase strictly in (0, 1)")
        )
        rungs = [0.25, 0.5]
    eta = raw.get("pruner_eta", 2)
    if not _is_int(eta) or not 2 <= eta <= 4294967295:
        issues.append(
            ValidationIssue(
                f"{path}.pruner_eta", "must be an integer in [2, 4294967295]"
            )
        )
        eta = 2
    return ExecutionSpec(
        workers=workers,
        isolation=isolation,
        timeout_seconds=float(timeout) if timeout is not None else None,
        fail_fast=fail_fast,
        batch_size=batch_size,
        batch_lag=batch_lag,
        schedule=schedule,
        pruner=pruner,
        pruner_rungs=tuple(float(rung) for rung in rungs),
        pruner_eta=eta,
    )


_WALK_UNITS = ("months", "weeks", "days", "bars")
_WALK_LENGTH_BOUND = 10**9


def _parse_walk_length(
    raw: Mapping[str, Any],
    name: str,
    path: str,
    issues: list[ValidationIssue],
    *,
    least: int = 1,
) -> WalkLengthSpec | None:
    value = raw.get(name)
    unit = next(iter(value)) if isinstance(value, Mapping) and len(value) == 1 else None
    if unit not in _WALK_UNITS:
        issues.append(
            ValidationIssue(
                f"{path}.{name}",
                "must be an object with exactly one of months, weeks, days, and bars",
            )
        )
        return None
    count = value[unit]
    if not _is_int(count) or not least <= count < _WALK_LENGTH_BOUND:
        issues.append(
            ValidationIssue(
                f"{path}.{name}.{unit}",
                f"must be an integer in [{least}, {_WALK_LENGTH_BOUND - 1}]",
            )
        )
        return None
    return WalkLengthSpec(count, unit)


def _parse_warmup_bars(
    raw: Mapping[str, Any], name: str, path: str, issues: list[ValidationIssue]
) -> int | None:
    value = raw.get(name)
    if value is None or (_is_int(value) and 0 <= value < _WALK_LENGTH_BOUND):
        return value
    issues.append(
        ValidationIssue(
            f"{path}.{name}", f"must be an integer in [0, {_WALK_LENGTH_BOUND - 1}]"
        )
    )
    return None


def _parse_walk_forward(value: Any, issues: list[ValidationIssue]) -> WalkForwardSpec:
    path = "$.walk_forward"
    raw = _object(value, path, issues)
    _check_unknown(
        raw,
        {
            "mode",
            "train",
            "test",
            "step",
            "gap",
            "start_ms",
            "end_ms",
            "warmup_bars",
            "train_warmup_bars",
        },
        path,
        issues,
    )
    mode = raw.get("mode", "rolling")
    if mode not in ("rolling", "anchored", "both"):
        issues.append(
            ValidationIssue(f"{path}.mode", "must be rolling, anchored, or both")
        )
        mode = "rolling"
    return WalkForwardSpec(
        mode=mode,
        train=_parse_walk_length(raw, "train", path, issues),
        test=_parse_walk_length(raw, "test", path, issues),
        step=(
            None
            if raw.get("step") is None
            else _parse_walk_length(raw, "step", path, issues)
        ),
        gap=(
            None
            if raw.get("gap") is None
            else _parse_walk_length(raw, "gap", path, issues, least=0)
        ),
        start_ms=_moment(raw, "start_ms", path, issues),
        end_ms=_moment(raw, "end_ms", path, issues),
        warmup_bars=_parse_warmup_bars(raw, "warmup_bars", path, issues),
        train_warmup_bars=_parse_warmup_bars(raw, "train_warmup_bars", path, issues),
    )


def load_study_spec(
    path: str | Path,
    *,
    require_files: bool = False,
    continuation: bool = False,
    recorded: bool = False,
) -> StudySpec:
    """Load StudySpec v1 and resolve every filesystem path relative to its JSON file.

    ``recorded`` reads the file of a study that has already run: objective words that
    a new study may no longer use are accepted and have no effect.
    """

    spec_path = Path(path).expanduser().resolve()
    try:
        source = editor_text(spec_path.read_bytes())
    except OSError as error:
        raise StudySpecError(
            [ValidationIssue("$", f"cannot read {spec_path}: {error}")]
        ).with_failure("hpo_input_file_invalid", {}) from error
    try:
        document = json.loads(
            source,
            object_pairs_hook=_reject_duplicate_keys,
            parse_constant=_reject_json_constant,
        )
    except StudySpecError:
        raise
    except json.JSONDecodeError as error:
        raise StudySpecError(
            [
                ValidationIssue(
                    "$",
                    f"invalid JSON at line {error.lineno}, "
                    f"column {error.colno}: {error.msg}",
                )
            ]
        ) from error

    issues: list[ValidationIssue] = []
    root = _object(document, "$", issues)
    _check_unknown(
        root,
        {
            "schema_version",
            "mode",
            "strategies",
            "datasets",
            "objective",
            "sampler",
            "execution",
            "symbol_feeds",
            "walk_forward",
        },
        "$",
        issues,
    )
    schema_version = root.get("schema_version")
    if schema_version != 1:
        issues.append(ValidationIssue("$.schema_version", "must equal 1"))
    mode = root.get("mode")
    if mode != "single_strategy":
        issues.append(
            ValidationIssue("$.mode", "this loader currently supports single_strategy")
        )

    strategies = root.get("strategies")
    strategy_raw: Any = {}
    if not isinstance(strategies, list) or len(strategies) != 1:
        issues.append(
            ValidationIssue("$.strategies", "must contain exactly one strategy")
        )
        if isinstance(strategies, list) and strategies:
            strategy_raw = strategies[0]
    else:
        strategy_raw = strategies[0]
    strategy = _parse_strategy(strategy_raw, spec_path.parent, issues)

    symbol_feeds = root.get("symbol_feeds")
    if isinstance(symbol_feeds, str) and symbol_feeds:
        symbol_feeds = (spec_path.parent / Path(symbol_feeds).expanduser()).resolve()
    elif symbol_feeds is not None and not isinstance(symbol_feeds, dict):
        issues.append(
            ValidationIssue(
                "$.symbol_feeds", "must be an index path or inline index object"
            )
        )

    datasets_raw = root.get("datasets")
    datasets: list[DatasetSpec] = []
    if not isinstance(datasets_raw, list) or not datasets_raw:
        issues.append(ValidationIssue("$.datasets", "must be a non-empty array"))
    else:
        datasets = [
            _parse_dataset(value, index, spec_path.parent, issues)
            for index, value in enumerate(datasets_raw)
        ]
    dataset_ids = [dataset.id for dataset in datasets if dataset.id]
    if len(set(dataset_ids)) != len(dataset_ids):
        issues.append(ValidationIssue("$.datasets", "dataset ids must be unique"))
    unknown_dataset_ids = sorted(set(strategy.dataset_ids) - set(dataset_ids))
    if unknown_dataset_ids:
        issues.append(
            ValidationIssue(
                "$.strategies[0].datasets",
                "unknown dataset ids: " + ", ".join(unknown_dataset_ids),
            )
        )

    objective = _parse_objective(root.get("objective"), issues, recorded=recorded)
    sampler = _parse_sampler(root.get("sampler"), spec_path.parent, issues)
    _validate_candidate_policy(strategy, sampler, issues, continuation=continuation)
    execution = _parse_execution(root.get("execution"), issues)
    walk_forward: WalkForwardSpec | None = None
    if root.get("walk_forward") is not None:
        walk_forward = _parse_walk_forward(root["walk_forward"], issues)
        for field, reason in (
            ("trade_start_ms", "every window has its own start of trading"),
            ("window_start_ms", "it cuts windows of its own"),
        ):
            issues.extend(
                ValidationIssue(
                    f"$.datasets[{index}].{field}",
                    f"cannot be combined with walk_forward: {reason}",
                )
                for index, dataset in enumerate(datasets)
                if getattr(dataset, field) is not None
            )
    if sampler.kind == "candidates" and execution.pruner != "none":
        # A pruned row has only a prefix score, so a listed vector could end without a
        # full-window score. The native runner refuses the combination as well.
        issues.append(
            ValidationIssue(
                "$.execution.pruner", "must be none when sampler.kind is candidates"
            )
        )

    if (
        sampler.kind == "tpe"
        and execution.batch_lag == 1
        and sampler.config is not None
        and not sampler.config.constant_liar
    ):
        issues.append(
            ValidationIssue(
                "$.execution.batch_lag",
                "lag-one TPE requires sampler.config.constant_liar=true",
            )
        )

    if (
        sampler.kind == "tpe"
        and execution.schedule == "rolling"
        and sampler.config is not None
        and not sampler.config.constant_liar
    ):
        # Every rolling proposal is made while other trials are still running, and constant liar
        # is what lets TPE use those outstanding candidates.
        issues.append(
            ValidationIssue(
                "$.execution.schedule",
                "rolling TPE requires sampler.config.constant_liar=true",
            )
        )

    if require_files:
        strategy_path = strategy.source or strategy.artifact
        if strategy_path is not None and not strategy_path.is_file():
            issues.append(
                ValidationIssue(
                    "$.strategies[0]", f"file does not exist: {strategy_path}"
                )
            )
        listed = sampler.candidates_file
        if listed is not None and not listed.is_file():
            # Existence only; the native runner validates the list. The path is not
            # echoed.
            issues.append(
                ValidationIssue(
                    "$.sampler.config.candidates_file",
                    "candidate list file does not exist",
                )
            )
        for index, dataset in enumerate(datasets):
            for source_key in ("ohlcv", "ohlcv_bin", "aux_security_feed"):
                source = getattr(dataset, source_key)
                if source is not None and not source.is_file():
                    issues.append(
                        ValidationIssue(
                            f"$.datasets[{index}].{source_key}",
                            f"file does not exist: {source}",
                        )
                    )

    if issues:
        raise StudySpecError(issues)
    return StudySpec(
        schema_version=1,
        mode="single_strategy",
        strategy=strategy,
        datasets=tuple(datasets),
        objective=objective,
        sampler=sampler,
        execution=execution,
        spec_path=spec_path,
        symbol_feeds=symbol_feeds,
        walk_forward=walk_forward,
    )


__all__ = [
    "DatasetSpec",
    "ExecutionSpec",
    "ObjectiveSpec",
    "ParameterSpec",
    "SamplerSpec",
    "StrategySpec",
    "StudySpec",
    "StudySpecError",
    "TpeSamplerConfig",
    "ValidationIssue",
    "WalkForwardSpec",
    "WalkLengthSpec",
    "load_study_spec",
]
