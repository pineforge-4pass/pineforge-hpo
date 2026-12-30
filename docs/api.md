# PineForge HPO API Reference

PineForge HPO is a C++17 optimization engine with a dependency-free Python
configuration and artifact-build bridge. This site documents the public API,
the executable StudySpec contract, and the design decisions behind the native
samplers.

> **Project status:** alpha. The public interfaces are usable, but source
> and binary compatibility are not guaranteed.

## Start here

- [README and quick start](../README.md)
- [StudySpec v1](study-spec.md)
- [Native walk-forward](native-walkforward.md)
- [Studies that keep their own folder](study-folder.md)
- [Warnings of the engine](engine-warnings.md)
- [Stable failure codes and checked settings](failure-codes.md)
- [Architecture](architecture.md)
- [Deterministic batching and prefix pruning](batching.md)
- [Finite candidate policies](adr/0003-finite-candidate-policies.md)
- [Benchmark suite and reproducibility protocol](../benchmarks/README.md)

## C++ API

The reusable C++ surface is in the \ref pineforge::hpo namespace and is split
into two conceptual libraries:

- **Core:** \ref pineforge::hpo::SearchSpace, samplers, candidate types,
  objective expressions, constraints, generic objective functions, and
  coordinator-owned \ref pineforge::hpo::Pruner cut snapshots.
- **Engine adapter:** \ref pineforge::hpo::Dataset, \ref pineforge::hpo::DatasetView,
  \ref pineforge::hpo::StrategyPlugin, \ref pineforge::hpo::WindowPlanHelper,
  \ref pineforge::hpo::SelectedPlan,
  \ref pineforge::hpo::TrialExecutor, \ref pineforge::hpo::SelectedEvaluation, and
  detached report snapshots.
- **Portfolio contracts:** \ref pineforge::hpo::PortfolioObservation and
  related account-level observation types. These are extension contracts; the
  current CLI does not yet run multi-strategy portfolio studies.

Use the **Namespaces**, **Classes**, and **Files** entries in the navigation
tree for the complete generated reference.

## Python API

The `pineforge_hpo` package provides the control-plane API:

- \ref pineforge_hpo::study_spec::StudySpec "StudySpec" and
  \ref pineforge_hpo::study_spec::load_study_spec "load_study_spec()" validate
  an executable study before the native process starts.
- \ref pineforge_hpo::artifact::ArtifactBuilder "ArtifactBuilder" and
  \ref pineforge_hpo::artifact::build_strategy_artifact
  "build_strategy_artifact()" transpile and compile each unique strategy
  artifact once and publish it into a content-addressed cache.
- \ref pineforge_hpo::transpile::transpile_source "transpile_source()" exposes
  the one-pass `pineforge-codegen-oss` bridge with structured diagnostics.
- `pineforge_hpo.prepare_run(study_path, engine_root, cache_dir)` returns
  `(native_argv, artifact_json)` after the same artifact and manifest validation
  used by the CLI, without starting a native child. Optional keyword-only
  `native`, `compiler`, and `eigen_include` select existing CLI overrides;
  `syminfo` and `session_calendar` match `run --syminfo` and `--session-calendar`.
  A study with a `walk_forward` section needs `output_dir` and takes `window_plan`, as
  `walk-forward --output-dir` and `--window-plan`; the argv is then the native `walk-forward`.

`ArtifactBuilder` exposes these keyword-only execution budgets:

| Parameter | Default | Positive explicit value limits |
|---|---|---|
| `lock_timeout_seconds: float \| None` | `None` (OFF) | Each wait to acquire an artifact request lock. |
| `compile_timeout_seconds: float \| None` | `None` (OFF) | The strategy compilation subprocess. |
| `compiler_probe_timeout_seconds: float \| None` | `None` (OFF) | Each compiler `--version` and `-dumpmachine` subprocess, separately. |

OFF means no time limit. Supply a positive number of seconds to opt in.
`compiler_probe_timeout_seconds` follows `compile_timeout_seconds` in the
constructor. `build` and `build_cpp` refuse explicitly nonpositive budgets with
an `ArtifactBuildError` at stage `configuration` (`build timeouts must be positive`).
`validate_built_plugin` checks only the lock budget and runs no compiler probes.
Explicit probe failures retain their configuration error or optional target
fallback behavior. These budgets do not enter cache identities or metadata.
They are builder-only parameters; the convenience builder and CLI inherit the
defaults. Study and trial budgets retain their existing behavior.

### Checked C++ and wrapper preparation

`ArtifactBuilder.build_cpp(generated_cpp, *, expected_sha256, inputs,
input_kind_schema, strategy_params, request_feed_inventory, diagnostics=(),
filename="<input>")` accepts raw C++ `bytes` and the metadata from the checked
emission. Pass the checker's independent expected SHA-256 as exactly 64 hex digits
(either case). HPO hashes the raw input before resolving or invoking a compiler,
taking a cache lock, or publishing any artifact. A mismatch raises
`ArtifactBuildError` with code `hpo_generated_cpp_hash_mismatch`, diagnostic text
and `.actual_sha256` / `.expected_sha256` attributes. Malformed digests, non-byte
inputs and invalid UTF-8 are refused separately.

The existing compiler/publisher receives a strict UTF-8 decode of those bytes and
writes its exact UTF-8 encoding to `generated.cpp`; it preserves newlines and uses
no replacement decoding. Manifest and provenance both record the verified
`generated_cpp_sha256`. The request identity records `source_kind: "checked_cpp"`;
its `source_sha256` refers to the supplied C++ bytes. It also includes a digest of
the supplied emission metadata. This entry compiles on every call, including a
repeated request, and never invokes the Pine transpiler. It retains the existing
compiler flags, engine identity, plugin validation and publication lock.

Supply the real `TranspileResult.inputs`, `input_kind_schema`, `strategy_params`,
`request_feed_inventory` and diagnostics from the checked emission. Input-kind
schema must be `1` or `None`, consistent with codegen's version. A producer-capable
codegen requires its inventory, whose source hash must match the checked bytes;
the existing binder validates it and binds the compiled plugin hash. HPO does not
infer inputs or manufacture an empty inventory. A caller must keep the checked
emission, its metadata, its emitting installation and the checker's expected
digest together; this API does not attest that association cryptographically.

The explicit keyword `wrapper_launched=False` is available on `prepare_run`,
`ArtifactBuilder` and `build_strategy_artifact`. Setting it to `True` checks the
loaded `CodegenIdentity` before precompiled admission or compiler work. It requires a stable version at least `1.10.0`,
comparing numeric version components, and a measured package-source SHA-256 with a readable module location. `v`/`V` prefixes
and local labels such as `+build.7` are accepted when the stable numeric floor is met; post-release forms such as `1.10.0.post1`
are refused as `version_invalid`. Unknown, malformed, older and prerelease identities are refused. The typed policy is
`installed_version_and_source_hash`: package metadata and source hashes do not
bind a release to a Git revision. This check makes no Git ancestry claim.

In wrapper mode, `prepare_run` refuses `strategy.artifact` before loading its
precompiled metadata. Pine `build` refuses both request-cache returns and the
artifact-cache return before compilation. `build_cpp` always reaches the existing
compiler after checking the digest and metadata. Reuse by the publisher after a
real compile reports `cache_hit: false` for checked-C++ and wrapper builds. Retrying a wrapper Pine `build` with the same
request cache is refused; callers can use a fresh cache directory or compile the checked emission again through `build_cpp`.
Omitting the keyword preserves ordinary CLI precompiled admission and Pine cache behavior. No environment variable selects wrapper mode.

The supported Python exports are defined by
[`pineforge_hpo.__all__`](https://github.com/pineforge-4pass/pineforge-hpo/blob/main/python/pineforge_hpo/__init__.py).
Names beginning with an underscore are implementation details and are omitted
from this site.

## Native runner controls

Flags of the native `run`. A row says so when a study file or the Python `run` sets one too:

| Flag | Semantics |
| --- | --- |
| `--seccomp` | Opt-in Linux process/exec denylist, off by default. Sets no-new-privs and installs before plugin `dlopen`, covering static initializers and later workers. Denies exec, process creation, `ptrace`, `process_vm_readv` and `process_vm_writev`; threads, files and sockets remain allowed. A script that uses `timestamp` runs one trial at a time then, whatever `--workers` says. Unsupported platforms or failed installation refuse with `hpo_seccomp_unavailable`. Other cross-process reads (for example `/proc/<pid>/mem`) remain the outer jail's responsibility, along with filesystem, network, IPC and resource limits; see [the jailed profile](jailed-profile.md). |
| `--syminfo FILE` | The chart symbol's facts, as flat JSON or `{"syminfo": {...}}`, applied after inputs and overrides. The members and their order are those of the engine's own report, so a trial and the report of its settings trade the same market; the table below lists them, and every other text and number of the file is a field of the market that the script reads by name. The Python `run` forwards `--syminfo FILE` unread. |
| `--session-calendar FILE` | Engine session calendar JSON (`pineforge-symbol-calendar/v1`), applied as the engine's `symbol_calendar_*` metadata keys after `series_origin_ms` and before `mintick`; rules below. The Python `run` checks and forwards `--session-calendar FILE`. |
| `--symbol-feeds FILE` | Release-harness JSON index for fixed other-symbol reads and for the chart's own bars of higher timeframes (`own_feeds`). CSV paths are relative to the index; values are validated/hashed once and installed into each fresh trial. Also accepted by `space-info` and `warm-encode`; overrides work.json's `symbol_feeds`. String-input search requires engine/codegen >= 1.1.0 metadata; `input.symbol` dimensions are refused (D7). |
| `--trade-start-ms MS` | UTC dates (`YYYY-MM-DD`, `YYYY-MM-DDThh:mm[:ss][Z]`, `YYYYMMDD`, `YYYYMMDDhhmmss`) or Unix milliseconds, seconds, microseconds or nanoseconds. Earlier bars warm the script up, but its orders have no effect there. A study file sets the dataset's `trade_start_ms`. See “A study over chosen days” in the [study specification](study-spec.md). |
| `--window-start-ms MS`, `--window-end-ms MS` | The same dates and units as `--trade-start-ms`, for example `2024-01-12T09:30` UTC. Give both or neither, without `--trade-start-ms`. The end is the first moment that no longer belongs to the window. Earlier bars only warm the script up. The result names the window as `applied_runtime.window`. A study file sets the dataset's `window_start_ms` and `window_end_ms`; see “A study over chosen days” in the [study specification](study-spec.md). |
| `--aux-security-feed FILE`, `--aux-security-input-tf TF` | CSV bars of the chart's own symbol for the script's `request.security` calls, and their timeframe, as the options of the same names of the engine's report; both or neither. The timeframe must be finer than the chart's and divide it evenly. The chart and its fills stay on the chart's own bars. Values are validated/hashed once and installed into each fresh trial. A study file sets them as the dataset's `aux_security_feed` and `aux_security_input_tf`. |
| `--progress-fd N` | An inherited writable descriptor receives one complete, flushed JSONL object per terminal trial, serialized by one writer in increasing trial-ID order. Objects use the unchanged terminal-trial schema regardless of final retention mode. With `--study-dir` every commit adds a row with the one member `study_commit`: the study's `study_id`, `next_id` and `trials`, the `files_added` and the names in `files_replaced`. A trial whose id lies below that `next_id` is in the study for good; the others can come again if the part is killed. Consumers must drain a pipe concurrently. |
| `--max-wall-seconds S` | Positive finite study wall cap, measured from native initialization. Stops new worker claims and adaptive batches at S with `stop_reason: "deadline"`; `--wall-grace-seconds` bounds the drain after the wall cap. SIGTERM/SIGINT also stop new work; without a wall cap or per-trial timeout, a hung trial has no bound. A study file sets it as `execution.timeout_seconds`. |
| `--fail-fast` | End the study at its first failed trial (`engine_error`, `objective_error`, `constraint_error` or `trial_error`) with `stop_reason: "trial_failed"` and exit 3, after the trials that were already proposed; see [Stopping at a failed trial](batching.md). A study file sets it as `execution.fail_fast`. |
| `--wall-grace-seconds G` | Non-negative finite drain grace for the study wall cap; default 30, with 0 allowed. At S + G, if any trials are still active, record each as `trial_timeout` with `failure_code: "hpo_trial_timeout"`, retain `stop_reason: "deadline"` or an earlier `"cancelled"`, publish completed results and unfinished records, then `_exit(3)` without worker joins. With `--study-dir` these trials get no record, and the next part of the study runs them. Unstarted candidates are excluded. Has no effect without `--max-wall-seconds`. |
| `--record-metric PATH` | Repeatable extra metric path, validated before the first trial. Keys preserve expression spelling, including aliases, and unavailable values are `null`. |
| `--trial-timeout-seconds T` | Positive finite per-trial wall cap, starting at worker claim. On the first expiry, record one `trial_timeout`, flush progress and final JSON from terminal trials, and `_exit(3)` without joining any hung worker. Other in-flight/unstarted trials are excluded. |
| `--study-dir DIR` | Makes `--max-trials N` new trials of the study that lies in the folder `DIR`, or begins one there. With it come `--study-commit-seconds S`, `--keep-replaced`, `--no-join`, `--accept-new-strategy` and `--tpe-history-switch never`. The Python `run` has the same options, and `prepare_run` the argument `study_dir`; a study file has none of them. See [Studies that keep their own folder](study-folder.md). |
| Output names | Give `--output`, `--trials-file` and `--scheduler-stats` separate files. None may point to a study input, even through a link. A continued run may replace its `--warm-start` JSON result or rows with `--output` if it keeps all trials (`--trials-out all`, the default). `warm-encode` needs an output separate from its input and study file. |

Behavior change: a study with a wall cap whose in-flight trials outlast the default grace
of 30 seconds now exits 3 with those trials recorded as timeouts; users with long trials
must pass a larger `--wall-grace-seconds`.

`--syminfo FILE` reads these members and applies them in this order:

| Member | Form | Meaning |
| --- | --- | --- |
| `qty_step` | Finite number above zero, or `null` | The step that order quantities are cut to, applied as the metadata key `qty_step`. |
| `mincontract` | Finite number above zero, or `null` | The smallest tradable quantity (TradingView `syminfo.mincontract`), applied as the metadata key `mincontract`. Without a `qty_step`, the engine also cuts order quantities to it. |
| `series_origin_ms` | Integer above zero, or `null` | The first bar of the reference series; see below. |
| `country`, `session_kind`, `regular_hours`, `extended_hours`, `tickerid`, `pro_name` | Text or `null`; `session_kind` is `regular` or `extended` | The `syminfo` texts of these names. `session_kind` is what `syminfo.session` reads. Without a text `ticker` in the file, `syminfo.ticker` is what stands behind the first colon of `tickerid`. |
| any other name | Text or number | Another field of the market, such as `type`, `currency` or `employees`, in the file's order: a text through `strategy_set_syminfo_string`, a number as the metadata key of its name. `null`, `true`, `false`, an empty text, a list and an object set nothing. |
| `_pineforge_runner_syminfo` | Object with `type` and `strings`, an object of texts | Further `syminfo` texts. One of the same name as a member above replaces it. |
| `syminfo_metadata` | Object of numbers | Each number is applied as the metadata key of its name. `qty_step` and `mincontract` in here, and values that are no number, are left out. |
| `mintick`, `pointvalue` | Finite number above zero | The price step, and the money per price point. |
| `timezone`, `session` | Text or `null` | The exchange timezone, distinct from the chart timezone, and its trading hours. |
| `session_corrections` | List of `[yyyymmdd, hours]` pairs | Days with other trading hours, such as an early close. |
| `session_holidays` | List of `yyyymmdd` numbers | Days without trading. |
| `currency_rates` | List of `{"from": "EUR", "to": "JPY", "times": [...], "rates": [...]}`, or `null` | Rates between two currencies: what one unit of `from` is worth in `to` from each time (epoch milliseconds) on, one rate for each time. Applied through `strategy_set_currency_rate_series`; the engine checks the codes, the times and the rates. |
| `variable_tick_size` | Text or `null` | TradingView's price-banded tick table. |

Absent members, `null` where the table allows it, and empty texts (except `session_kind`)
change nothing. In the object that is read, a value of another form fails initialization
(exit 1) with a message that names the member, such as
`syminfo.mincontract must be a positive finite number`. A plugin that doesn't export the
setter that a member needs keeps working while no such member is declared; for the lot
sizes, `series_origin_ms` and `syminfo_metadata` it is `strategy_set_syminfo_metadata`. With
such a member, or when the engine refuses `session_kind`, `regular_hours`, `extended_hours`,
a day of the two lists, a pair of `currency_rates` or the tick table, each trial fails with a
`trial_error` that names the member, and the run exits 2 because no trial is feasible.
Another text that the strategy doesn't keep changes nothing.

Optional `series_origin_ms` declares the epoch milliseconds of the first bar of the
TradingView reference series, enabling its range-start EMA warm-up and starting
`request.security` at the first whole bucket at or after the origin in an engine that has
the `series_origin_ms` run option; an engine without it ignores the key. It must be a
finite JSON number that is an integer from 1 through 9007199254740991. The adapter applies
it as the `series_origin_ms` metadata key through `strategy_set_syminfo_metadata`, after
`qty_step` and `mincontract` and before `mintick`. Absent or `null` means no call and
unchanged runs. Other values fail initialization (exit 1) with
`syminfo.series_origin_ms must be a positive integer`, using failure code
`hpo_study_spec_invalid` and arguments `{"reason":"study"}`.

`--session-calendar FILE` names a session calendar in the engine's per-symbol format, as
the engine's `scripts/symbol_calendar.py` writes it: `schema`
`pineforge-symbol-calendar/v1`, the `symbol`, and a non-empty `sessions` list of
`[open_ms, close_ms]` pairs in epoch milliseconds, one per trading day, oldest first. Each
value must be a JSON integer (no fraction or exponent) below 2^53 in magnitude; a day must
close after it opens and must not open before the previous day closes. Its days are
TradingView's own session days for that symbol, checked against the exchange's official
holiday calendar before use; hpo never infers trading days from gaps in bar data. The
adapter applies the calendar through `strategy_set_syminfo_metadata` with the engine's own
metadata keys, after `series_origin_ms` and before `mintick`: `symbol_calendar_days`, the
number of days D, then `symbol_calendar_open:I` and `symbol_calendar_close:I` for each day
index I from 0 through D - 1. A calendar that breaks these rules fails initialization
(exit 1, failure code `hpo_study_spec_invalid`, arguments `{"reason":"study"}`, a message
naming the file and the rule); an unreadable file, invalid JSON or a file above 16 MiB
fails with `hpo_input_file_invalid`. A plugin without `strategy_set_syminfo_metadata`
fails each trial with a `trial_error` naming `syminfo.symbol_calendar_days`.

Without `--session-calendar`, `symbol_calendar_` keys of a `--syminfo` file, directly in it or
in its `syminfo_metadata`, are fields like any other. With it, a `--syminfo` file that holds
such keys in either place is refused before any trial (exit 1, failure code `hpo_cli_usage`).
The Python
`pineforge-hpo run` forwards `--syminfo FILE` unread and `--session-calendar FILE` after
checking the calendar rules and that refusal, before the artifact build; it also refuses
a calendar whose `symbol` differs from a non-empty `tickerid` in `--syminfo`. Without
either option, the native argv is unchanged.

Each trial's `backtest` object additionally contains
`magnifier_sample_ticks_total`, copied from the detached report or zero when
unavailable. Symbol info is also available to C++ consumers through
`BacktestConfiguration::symbol_info`, `SymbolInfo`, and
`StrategyPlugin::set_symbol_info()`; unrequested optional setters are not called.

Trial statuses are `ok`, `constraint_violation`, `objective_error`,
`constraint_error`, `engine_error`, `trial_error`, and `trial_timeout`. Stop reasons
are `trial_budget_reached`, `search_space_exhausted`, `sampler_stopped`,
`no_improvement` (enabled patience), `trial_failed` (`--fail-fast`), `cancelled`
(SIGTERM/SIGINT), `deadline` (study cap), and `trial_timeout`.

When a search stops early, the runner says why, how many trials finished and which trial
is best so far, if any. To continue a study in a folder, use the same `--study-dir`.
For a result saved with `--trials-out all`, the runner can suggest `--warm-start` and
the remaining trial budget. A grid skips settings already tried. Random search makes
fresh draws, and TPE learns from the saved trials. A result containing only the best
trials does not preserve the full search history.

Exit codes remain 0 (a feasible best trial), 1 (initialization/I/O failure), and
2 (no feasible trial); 3 denotes a trial timeout, study wall grace expiry, a failed trial with
`--fail-fast`, or trials that ended because memory or disk space ran out, regardless of other
feasible results. Such a run may therefore have `ok: true`
and a best trial while exiting 3. All of these stops publish final JSON to stdout and `--output`
when configured, provided those result destinations remain writable.
`trials_completed` counts terminal records, including timeout records.
`trials_out_of_room` counts those that ended because memory or disk space ran out, also when they
ran once more while no other trial ran, and `out_of_room_trial_ids` names the first 100; both are
there only when there is such a trial.
Cooperative cancellation/deadline stops can validly return an empty table and exit 2.
Non-blocking progress descriptors are supported: temporary backpressure waits
for writability and retries instead of cancelling the study. A permanent progress
I/O failure stops new claims, publishes the completed trials to the writable result
destinations, then exits 1 with the I/O diagnostic on stderr. Initialization or
result-destination failures can prevent final JSON publication.
Progress I/O errors do not disable timeout protection: if an in-flight trial hangs,
the watchdog still emits final JSON and exits 3, with the I/O diagnostic on stderr.

The native schema remains version 1. CMake accepts an installed engine
prefix as well as a source/build tree, finding `pineforge/version.h` under either
`include/` or `build/include/`.

What the engine warns of in a trial comes on standard error and in the result's `engine_warnings`:
see [Warnings of the engine](engine-warnings.md).

## Contract changes in 0.6.0

`run --warm-start FILE` auto-detects concatenated binary v2 blocks as well as
v0.5 JSON/JSONL. Binary validation checks every block's version, space hash,
column descriptors/counts, lengths and scalar domains before plugin/data loading.
Failures remain exit 4; finite exhaustion remains exit 5. Warm records never
appear on fd 3 or in the new trial file. Parent IDs remain uint64 and new IDs
follow their maximum, independent of block/row ordering.

| Control/API | Contract |
| --- | --- |
| `warm-encode --spec STUDY --input JSON --output WARM [--block-trials N]` | Native converter, also exposed by the Python CLI; converts complete result JSON, trial arrays or JSONL. `N` is positive; omit it for one block. No plugin, data or strategy compilation. |
| `space-info --spec STUDY --warm-start WARM` | Existing four-field response, using the read-only mapped loader and an exact tried-vector index. |
| Native `space-info ... --warm-details` | Adds `warm_trials`, `next_id`, `completed` and `feasible`, without hashing the payload. Add `--warm-digest` to request exact-input `source_sha256`. |
| `study info`, `plan`, `check`, `join` or `export`, then `DIR` | Say what the folder of a study holds and what its next part needs, read its files from end to end, join small ones, or print its rows as JSON lines. Also exposed by the Python CLI. See [Studies that keep their own folder](study-folder.md). |
| Python `warm_start_metadata(study, file, native=...)` | Preflight of a parent. Binary files, and JSON files above 32 MiB, need the native executable, not a compiler or engine plugin. |
| Python `encode_warm_block(study, trials, sampler_state=None)` | Returns validated rows sorted by ID; the optional keyword-only checkpoint appends a state block. |
| Python `write_warm_block(stream, study, trials, sampler_state=None)` | Writes rows and optional state to a binary stream and returns its byte count. Concatenate chunks without separators. |
| C++ `TpeSampler::warm_start(shared_ptr<const WarmStartSource>, state)` | A pristine sampler retains immutable shared rows, validates and reconstructs without proposal replay. A matching optional checkpoint restores exact state. |

`WarmStartSource` rows must have strictly increasing unique IDs, valid typed
parameters in search-space declaration order and optional finite feasible
objectives. The sampler validates before replacing its state; `reset()` releases
the source. The source owner must not modify mapped bytes for the sampler's lifetime.

New terminal records add `constraint_values`, in study declaration order:
each evaluated constraint expression's finite numeric result (usually 0/1), or
null when unavailable. Existing feasibility/TPE semantics do not change: only
finite `ok` objectives train, while all states reserve attempted points for finite
policies. Binary constraint columns have canonical expression order. Legacy
records without this array encode null columns, never invented evaluations.

The [precise format](study-spec.md) includes golden
vectors. There is no metrics/text/rung column. Binary warm input is incompatible
with active prefix pruning; legacy JSON continues to restore rung history.
With `trials_out=all`, ancestors are written one by one into the final result, binary
ones as minimal JSON records, so that result can itself be a complete parent.
Avoid `all` when retaining the original binary plus new chunk records is sufficient.
JSON may have any length. Binary supports up to `UINT32_MAX`
total rows across blocks and int32 indices for at most 2^31 grid/choice values.

## Contract changes in 0.7.0

TPE warm start never replays historical proposals. New result checkpoints preserve
exact continuation for the same sampler implementation and numerical build; legacy
row-only histories reconstruct deterministically instead. The batch argument had no
effect since then; 2.0.0 removes it. See the continuation controls and sampler rules
for the explicit legacy compatibility change.

Full-history model construction and density evaluation parallelize independent
dimensions on a persistent worker pool once the history is large enough.
`TpeSamplerConfig::max_threads`, work.json `sampler.config.max_threads`, and native
`--tpe-max-threads` accept 0 (automatic) or 1..1024; automatic uses
`min(8, available CPUs)` with affinity/cgroup v1/v2 quota limits. Explicit limits
are also capped by available CPUs. Worker-creation failure falls back to serial.
Changing the limit never changes suggestions; it is excluded from checkpoint identity. Candidate
sampling remains serial, every dimension preserves its original arithmetic order,
and density ratios reduce in declaration order. No model-behavior flag or changed estimator default is required. The optional bounded estimator still has distinct model semantics.

## Contract changes in 0.5.0

### Continuation controls

| Surface | Contract |
| --- | --- |
| Python `run STUDY --warm-start FILE` | Validate the parent before compilation; use the study's trial budget for new work only. |
| Native `run ... --warm-start FILE` | Same input formats, checks, samplers and billing contract. |
| `space-info --spec STUDY [--warm-start FILE]` | Read-only JSON with `cardinality`, `tried`, `remaining`, `space_hash`; no compilation, plugin loading or dataset access. |
| Python `prepare_run(..., warm_start=FILE)` | Preflight, then return native argv and artifact metadata without launching. |
| C++ `TpeSampler::warm_start(history, sampler_state)` | Import candidates and optional finite objectives; return whether the optional checkpoint restored exact state. |

`space-info` uses the count of **unique attempted vectors**, not successful observations.
`cardinality` and `remaining` are `null` for continuous or uint64-overflowing spaces.
It returns zero even when `remaining == 0`; a study run refuses such a parent.
Finite `without_replacement` continuation budgets cannot exceed `remaining`;
`exhaustive` continuation budgets must equal it. Invalid warm budgets fail with exit 4.
`load_study_spec(..., continuation=True)` defers those budget checks to warm preflight;
ordinary, non-continuation validation remains unchanged. With `recorded=True` it reads
the file of a study that has already run: objective words that 2.0.0 refuses in a new
study are accepted there and have no effect.

| Exit | Meaning |
| --- | --- |
| 0 | Success (a run has a feasible winner; space-info completed). |
| 1 | Existing ordinary initialization/I/O/StudySpec error. |
| 2 | Existing no-feasible-new-trial result. |
| 3 | Existing native hard trial-timeout exit; unchanged. |
| 4 | `warm-start incompatible: ...`: mismatched space/objective, unsupported sampler, unknown status or invalid/incomplete parent. With `--study-dir` also a folder whose study was made with other settings. |
| 5 | `space exhausted: ...`: every finite vector has been tried. |

### Result and terminal-trial fields

Every result records `space_hash_version: 1`, `space_hash` and declarative `space` at
the top level. Native `run` and Python `pineforge-hpo run` accept
`--row-space full|hash|none` to choose which space fields appear on trial rows:

| Mode | Row fields |
| --- | --- |
| `full` (default) | `space_hash_version`, `space_hash` and `space`; preserves the existing output bytes. |
| `hash` | `space_hash_version` and `space_hash`, matching the top-level hash; no row `space`. |
| `none` | No row `space`, `space_hash_version` or `space_hash`; space identity is available only from the containing result. |

The mode applies to `trials[]`, `summary.best_k[]`, terminal lines on
`--progress-fd` and `--trials-file`, and ancestor rows in `warm_start_trials[]`.
In `full` mode, rows inherited from a compact (`hash` or `none`) parent are copied
as recorded, so the continuation can contain compact ancestor rows.
The mode is independent of `--trials-out` retention. Every mode preserves the full
top-level space and hash. Compact JSONL or extracted arrays need the containing
result's space kept alongside them; hash rows can be joined using `space_hash`,
while `none` rows have no space join key. Bare compact rows are not self-describing
continuation inputs; attach the containing result's declarative `space` to each
row before importing them alone. Complete `trials_out=all` results remain valid
continuation parents in every row-space mode. Unknown mode values use the existing
typed `hpo_cli_usage` refusal (native exit 1; Python argument parsing exit 2).

Both `run` commands accept `--max-recorded-space-bytes N|unlimited`. Omission and
`0` select an automatic inclusive bound of `min(UINT64_MAX, 2 * B)`, with
multiplication saturated at the uint64 maximum. `B` is the exact UTF-8 byte length
of the complete emitted `space` JSON descriptor, already constructed and serialized
during admission before the comparison and before trials. It includes dimensions
and their names/domains/choices, objective/constraints and symbol-feed metadata,
including escaped strings, facts, timeframes, bar counts, timestamps and hashes.
Positive uint64 `N` sets an operator bound;
explicit `unlimited` bypasses the byte cap. The automatic bound never refuses
the descriptor it sizes. Only an operator-set positive bound can cause the
byte-size refusal, reporting `hpo_recorded_space_too_large` with integer
`actual_bytes` and `max_bytes` arguments and exit 1 before trials or output
destinations are opened. The bound applies independently of `--row-space` and
`--trials-out`. This comparison does not protect allocations used to construct
or serialize the descriptor. It is a CLI output control, not a StudySpec field.

The hash covers parameter names, typed domains, bounds/steps,
ordered choices, log flags, objective expression, direction and sorted constraints.
Its exact portable canonical form is specified in [StudySpec](study-spec.md).
Compatibility is recomputed from recorded space, including for older hash versions.

A continuation result adds:

```json
"warm_start": {
  "source_sha256": "sha256 of the exact input bytes",
  "trials": 200,
  "completed": 200,
  "feasible": 190,
  "space_hash": "canonical current-space digest"
}
```

`completed` counts `ok` and `constraint_violation`; `feasible` counts `ok` trials.
A propagated nonfinite objective is serialized as `null` and does not train TPE.
Failed, infeasible, pruned and partial vectors count as tried; finite candidate
policies reserve them. TPE `sampler_default` may repeat parent vectors, like live TPE.
The requested/completed trial counters and `trials` concern only the **new job**.
With `trials_out=all` and a JSON or JSONL parent, `best_trial_id` and `best_value`
rank both `warm_start_trials` and `trials`. Only feasible `ok` trials with a finite
score qualify. The lower trial ID wins a tie. A qualifying older trial therefore
gives `ok: true` and exit 0 even if no new trial qualifies, unless another exit
condition takes precedence. With binary input or `trials_out=best-k` or `none`,
only new trials compete. Coverage concerns the union of parent and new work.
Warm history is never re-emitted on fd 3 or into the new `--trials-file`.

With `trials_out=all`, `warm_start_trials` separately preserves the full ancestor
history for another continuation. Summary/none results are not complete parents:
retain the original parent and concatenate its complete JSONL with the new job's
JSONL instead. A standalone `trials` array must likewise contain the entire intended
ancestry and each trial's recorded space. JSON inputs may have any length; Python's
`load_warm_start`, which returns every trial as an object, takes at most 256 MiB. The v2
binary cap and minimal ancestor representation are described above.

Since 0.7.0, TPE results expose
`warm_start_model: "restored_sampler_state" | "rebuilt_history"`,
`replay_contract: "ordered_batches_v1"`, the separate
`continuation_contract: "sampler_checkpoint_v2"`, and `tpe_sampler_state` when no
candidates remain outstanding. `TpeSampler::sampler_state()` provides the same
opaque `PFHTPE2` checkpoint to C++ callers and refuses outstanding candidates.
These values describe the default `batches` schedule. A study that sets
`execution.schedule` to `rolling` (since 0.14.0) names `rolling_completion_v1` for both
contracts, carries no `tpe_sampler_state`, and adds the study-level `completion_order` and
`completed_before` log of what each proposal saw; see the [rolling schedule](batching.md).
The two MT19937-64 engines use explicit canonical 312-word arrays plus positions,
not implementation-specific standard-library stream operators. All-zero/degenerate
MT states are rejected. SHA-256 provides integrity only, not authenticity; warm
files/checkpoints must come from trusted sources.
Keep the complete history alongside this checkpoint; a checkpoint is not a trial store.
Matching configuration, seed, direction, typed history and numerical-build identity
restore exact RNG and bounded model state. Since 0.9.0, the enforced identity is the
portable revision-2 binary64 arithmetic contract: pinned CORE-MATH kernels, their
self-probe, nearest rounding, gradual underflow and the unfused-contraction canary.
Compiler brand, CPU vendor, libc and long-double format no longer participate.
Explicit IEEE FMA is used where required; implicit contraction, fast math, numerical
builtins and LTO are disabled on the numerical path. The sampler checks the supported
floating-point environment before initialization and each ask. Matching checkpoints
restore across supported Intel/AMD x86-64 with FMA3, aarch64 Linux and macOS arm64;
the application must still supply identical objective observations and ask/tell schedules.
Manual non-CMake builds report flags unavailable and refuse checkpoint restoration.
See the [cross-vendor proof and error analysis](portable-math.md).
Revision-1/v0.8.0 checkpoints rebuild ordered history, never mix old RNG/model state
with revision 2, and expose an explicit `warm_start_reason`. A mismatched arithmetic
contract or well-formed other checkpoint version likewise rebuilds
history instead of returning exit 4. A changed seed/configuration/history falls back to deterministic
reconstruction; malformed checkpoint bytes fail closed. Lag-one runner continuation
also reconstructs, as before. New batch sizes are accepted but only matching future
ask/tell schedules preserve the uninterrupted sequence.

**Legacy TPE compatibility:** row-only v0.5/v0.6 JSON/JSONL/binary histories no longer
replay proposals, even for complete matching lag-zero batches. Their next proposals
are deterministic reconstructed-history suggestions, not necessarily the old replay
stream. Numeric rejection draws and finite reservation retries depend on historical
models, so their exact RNG cursor cannot be inferred from winning terminal rows.
Grid/random behavior is unchanged. Complete result JSON and native warm-encode
preserve checkpoints; a JSONL trial stream or reduced result needs separately retained
complete rows and a matching revision-2 checkpoint to recover exact TPE continuation.
Older result checkpoints preserve useful history but do not provide revision-1 continuation
under 0.10.0.
`generated()` counts new proposals, `completed()` includes imported trainable
observations, and `outstanding()` starts at zero. New IDs follow the highest imported
ID, including failed/pruned trials. Import validates all observations before mutating
the sampler; failures leave it unchanged. `reset()` returns to the original empty study.

`dlib_global` continuation is not supported and fails closed with exit 4.

Best-trial selection and best-k retention require status `ok`, feasibility and a finite objective.
This includes `trials` under `--trials-out best-k`, `summary.best_k` under `best-k` and `none`,
and retained winner rows in timeout results. The configured direction ranks eligible trials,
and equal objectives prefer the lowest trial ID. `constraint_violation` and `trial_error` rows
cannot win or enter these retained winner lists, even if an exception after scoring left a finite
objective and feasibility on the row. These rows remain in all-mode `trials`, `--trials-file` /
`--progress-fd` output and `counts_by_status`.

## Contract changes in 0.4.0

These controls are native `run` flags that the Python `pineforge-hpo run` command
also forwards. They are not new StudySpec fields. Existing callers retain
`--trials-out all` by default.

The Python `run` wrapper also accepts two decimal integer byte bounds:

- `--result-chunk-bytes N` sets the chunk size for result-spool reads, stderr drains,
  stdout copies and `--output` copies (default 65536, minimum 2 bytes).
- `--diagnostic-bytes N` sets the captured stderr, extracted failure-field and JSON
  scalar-token bound (default 65536, minimum 1 byte). Decoded JSON member names
  also use this bound. Smaller bounds can refuse longer tokens or member names.

Both bounds are checked before starting the child or creating a spool. For both
options, the largest accepted value is the platform's read-size limit,
`sys.maxsize`; larger values are refused before the child starts. They are wrapper
options and are not passed to the native command.

- `--trials-out all` retains every terminal record in `trials`, as before. This
  mode now spools rows in the native child without retaining every trial record or the
  full result document in memory. The Python `run` wrapper spools the child's stdout and
  formats the augmented, sorted JSON without loading trial arrays into Python objects. It streams
  the formatted result to stdout using the chunk size (`--result-chunk-bytes`, default
  64 KiB) and atomically copies it to its own `--output`, when requested. Stderr capture
  is capped by `--diagnostic-bytes` (default 64 KiB); failure lookup scans the whole spool
  using the chunk size, with each extracted metadata field also capped by
  `--diagnostic-bytes`. Oversized failure args become `null` while the code and origin
  are retained when they fit the bound; oversized stderr is drained and its captured
  prefix has `\n[native stderr truncated]` appended. The runner's own lines, which begin
  with `pineforge-hpo-native: `, have a bound of the same size for themselves: what a
  strategy logs hides none of them. A very small `--diagnostic-bytes`
  can make a failure's `code` or `origin` oversized, in which case the failure is
  reported as `hpo_unclassified_error` and the stdout fallback is shortened to
  the bound.
  The default native `--trials-out all` requires a writable directory for two anonymous
  files (`--output`'s parent if writable, else non-empty `TMPDIR`, else `/tmp`). Both files
  are unlinked at creation, but the spool holds the whole trial array on disk until the
  process exits. A chosen directory is not retried elsewhere if creation fails. On read-only root
  filesystems, native `run` and the jailed Python `run` wrapper can use a writable
  `--output` parent for the native spool; `--trials-out best-k` or `none` avoids opening it.
  A [candidate list or a JSON parent](study-spec.md) above 32 MiB waits in one more such
  file, whatever `--trials-out` says; without one, up to 256 MiB of it stay in memory.
  The wrapper adds two anonymous spools: raw stdout and the indented rendering published
  as the result. In the jailed profile (`PF_SCRATCH_ARENA_FD` is set), an explicit `--output`
  selects its resolved parent for both wrapper spools, even if inherited `TMPDIR` is unusable.
  Jailed runs without `--output` use two Linux `memfd_create(MFD_CLOEXEC)` spools without
  selecting or creating any directory, independently of `TMPDIR`. If this backend is
  unavailable or allocation or wrapping fails, the wrapper reports `hpo_output_io_failed`
  without filesystem fallback.
  Unjailed runs still use non-empty `TMPDIR`, or `/tmp` when it is unset or empty, including
  runs with `--output`. Allocation failures in a jailed output parent or an unjailed
  non-empty `TMPDIR` remain I/O errors without fallback.
  Directory-based spools require a writable directory even with reduced trial retention.
  The formatted spool is larger than the raw stdout. Anonymous memory backing holds the
  complete raw and formatted results and can grow as O(output bytes); the 64 KiB read/copy
  chunk size does not cap total spool storage or system RAM. Directory-based spools also
  consume system RAM on tmpfs. The wrapper closes both on success or failure and does not
  retry another directory or backend after failure.
- `--trials-out best-k --best-k N` retains at most N feasible, finite-objective
  winners with status `ok` in `trials`; ties prefer the lower trial ID. Records are emitted in
  trial-ID order, not objective order. N defaults to 10 and must be 1–1,000,000.
- `--trials-out none` emits `trials: []`. Both bounded modes include `summary`
  with `counts_by_status`, `best_k` (terminal-record objects), and
  `space_coverage` (finite/cardinality/overflow/unique/full/exhaustive facts).
- `--trials-file FILE` optionally writes every terminal record as flushed
  NDJSON, independently of retention, with or without fd progress. Trial rows,
  including retained winners, use the selected `--row-space` mode.
- `--max-trials 0 --max-wall-seconds 3600` runs adaptive sampling without a trial
  cap. `trials_requested: 0` denotes this deadline-only budget. New work stops at
  3600 seconds; if any trial remains active at 3600 + `--wall-grace-seconds`,
  the watchdog publishes the completed trials and, without `--study-dir`, unfinished timeout
  records, then exits 3.

`total_trades` includes trades still open at the end, even if the last price
equals the entry price. `metrics.all.num_trades` counts only closed trades.
When the best trial has trades still open, the search reports the total and
the closed and open counts together on screen.

The fd progress stream is the complete billing record, not the retained final
list. Each line still has `trial_id`, `status`, `feasible`, `objective`,
`parameters`, `total_trades`, `net_profit`, `backtest`, `metrics`, and `error`,
plus the existing optional pruning object. The `backtest` counters remain
`input_bars_processed`, `script_bars_processed`, and
`magnifier_sample_ticks_total`, with unchanged names and types. No terminal-line
field is removed, renamed, or added by retention controls; `--row-space` separately
controls the space fields described above. IDs are unique and increasing; unstarted
proposals can leave gaps. SIGTERM/deadline drains terminal lines before final
output. Progress pipes are nonblocking, with 50-ms readiness checks and a two-second
grace for a stalled reader after SIGTERM, deadline, or trial timeout. Expiring that
grace is an explicit I/O error, not successful delivery; trial timeouts and study wall
grace expiry still exit 3. The progress-reader grace is separate from `--wall-grace-seconds`.
The runner queries `fpathconf(fd, _PC_PIPE_BUF)` for each progress pipe, falling back
to the platform's `PIPE_BUF` if no positive limit is available. Writes never exceed
that limit. One writer owns the descriptor and finishes every record, including
records larger than the atomic limit, before starting the next; workers cannot
interleave records. The caller must not share the progress destination with another
writer. There is no pipe record-size cap. Regular progress files and `--trials-file`
are also unrestricted. A broken destination is an I/O error. After an I/O failure,
final counts may exceed delivered lines and an oversized in-flight record may be
incomplete; only complete, successfully received progress lines are the billing record.

`schema_version` stays 1. Additive result fields are `trials_out`, `best_k`,
`search_space_cardinality_overflow`, the conditional `summary` block, and
`sampler_config.scale_ei_candidates` and `sampler_config.bad_reservoir_size`.
The `candidates` sampler adds the sampler string `candidates`, the implementation identity
`pineforge_candidate_list_v1` and a final top-level `candidate_list` object (format, source and
list SHA-256, count, evaluated, scored, `complete`, `unevaluated_ranges`); no other run
carries it and no trial row changes. A strict consumer must accept both additions as it accepts
`early_stop`, and must read `candidate_list.complete` rather than infer coverage from
`stop_reason` or `trials_completed`. See the [Candidate list](study-spec.md).
The `sobol` sampler adds the sampler string `sobol`, the implementation identity
`pineforge_sobol_gray64_joe_kuo_d6_v1` and a top-level `sobol` object (descriptor, identity and the
part's `first_index`, `next_index` and `exact_stream`, 64-bit values as decimal strings); no other
run carries it and no trial row changes. A strict consumer must accept both additions as it
accepts `early_stop`. See [Sobol](study-spec.md).
The return-statistics metrics (`returns.{bar,monthly}.*`, see
[Return statistics](study-spec.md)) add keys to a trial's `metrics`
object and one result-level `return_stats` object only when an expression or `--record-metric`
names them; otherwise nothing changes. A strict consumer must accept the object as it accepts
`early_stop`.
All prior result fields retain their types.
Top-level counts, best trial, and coverage describe the entire study. When the
Cartesian product exceeds uint64, default adaptive sampling accepts it and
reports finite=true/cardinality=null/overflow=true without claiming exact unique
coverage; grid and exact finite policies reject it.

TPE's identity changes to `pineforge_product_tpe_v3_bounded` (`_finite` for exact
finite policies). By default `--tpe-history-switch` is unset and TPE uses exact 0.3.0
full-history estimation for the whole study. Explicit `--tpe-history-switch N` opts
into bounded models at N completed usable observations: 25 elites plus 64 recent
non-elites and a seeded reservoir of 448 older
non-elites, 513-point numeric density tables,
good-model refits when elite IDs change, 32-completion bad-model refit epochs, and eight EI
draws bound history-dependent work. Unchanged elites and cached bad epochs skip rebuilding
the split as well as the models.
`--tpe-scale-ei-candidates N` changes the post-switch draws, capped by
`--tpe-ei-candidates`; record it for replay. Seed, explicit batch size, lag, and
pruning remain deterministic across worker counts. Enabled pruners now retain
the latest 1,024 values per rung.

The switch uses only successful finite `tell()` calls, not generated/pending/abandoned
candidates, wall time, or workers. Results add `tpe_history_switch` (positive integer
when opted in, null for never or non-TPE) and `sampler_config.history_switch`;
each TPE terminal record also adds `tpe_history_switch` (integer or null), including
in `--trials-file` and on the progress
stream. All existing schema-version-1 fields/types remain unchanged. Strict consumers
must allow this documented additive scalar; no metadata-only billing line is emitted.
StudySpec forwards `sampler.config.history_switch`. A larger override increases
full-history memory and ask cost before the switch.

The default retains every observation, with history-growing memory and ask cost.
An explicit N=1,000 is reasonable for 10k–1M studies requiring flat ask cost.
Historical 16D legacy snapshot asks cost 27,652 microseconds at 1,024
observations and 112,201 at 4,096; a larger override retains this growing cost.

Use `--batch-lag 1` to overlap sampling and execution, but it does not erase
serialized ask cost. The recent-only 64D result of 245 microseconds (about 65% of
the 375-microsecond W=8, 3-ms budget) is superseded and does not describe the
reservoir estimator. Its measured 64D ask limit and full billing throughput are
in the [final switch report](../benchmarks/scaling/final-2026-10-04.md).
The opted-in 64D probe costs 656.450/663.061 microseconds at 100k/1M history, above
the unchanged 375-microsecond budget; 64D can remain sampler-bound.

The opt-in's measured refinement cost is: at 3k, geomean 1.036492/worst
1.245558 versus 0.3.0; at 10k, geomean 1.031570/worst 1.091497 versus the full-history
benchmark variant. These are accepted opt-in tradeoffs, not evidence of quality parity.

`--tpe-bad-reservoir-size N` selects the older non-elite bound (default 448,
range 0–65,536). Its independent seeded RNG does not consume proposal RNG draws.
Zero recreates the recent-only bad-model retention, not the recommended refinement
configuration. Reservoir sampling happens as non-elites leave the recent window.

Opted-in TPE with bounded outputs retains fixed exact-prefix/model history, logical batches,
a bounded writer queue, and best-k, independent of total trials. Exact finite
coverage uses a dense bitset for cardinalities up to 100,000,000 (at most 12.5 MB
per index); larger spaces use a temporary disk index growing with unique attempts.
Dataset/engine state still depends on
bars and workers. `all` and dlib's optimizer history are not covered by the
bounded-memory TPE guarantee.

The timing-only `--scheduler-stats` sidecar adds `proposal_seconds`,
`barrier_seconds`, `progress_serialization_seconds`, `progress_write_seconds`,
`progress_bytes`, `final_json_bytes`, `final_json_render_seconds`, and
`final_json_write_seconds`. These are not replay or billing fields. See
[scaling evidence](../benchmarks/scaling/README.md). Native `prepare` remains
a separately gated 0.4.x follow-up; Python `prepare_run()` remains unchanged.

## Compatibility boundaries

- PineForge HPO consumes compiled PineForge strategy plugins and the public
  engine C ABI; it is not a `BacktestEngine` subclass.
- The direct PineScript flow calls `pineforge-codegen-oss` once before the
  native trial loop. The transpiler is optional when a compiled plugin is
  supplied.
- A fresh strategy handle is created for every trial. Plugins and immutable
  OHLCV data may be shared across workers; strategy handles may not.
- `PortfolioObservation` describes account-level objective inputs, but
  aggregating independent completed reports is not a shared-account
  simulation.

See [LEGAL.md](../LEGAL.md) for the PineForge Source License 1.2 project boundary
starting with v0.11.0 and optional dependency licenses. Releases up to and including
v0.10.0 remain available under Apache-2.0.

## Build this site locally

Install Doxygen 1.9.8 or newer, then run from the repository root:

```bash
rm -rf build/docs
mkdir -p build/docs
PROJECT_NUMBER="$(cat VERSION)" doxygen Doxyfile
python3 docs/pages/validate_generated_site.py build/docs/html
```

Open `build/docs/html/index.html`. The validation step removes build-machine
paths and rejects broken local links. The same commands are executed by
`.github/workflows/docs-pages.yml`; the workflow publishes only from `main`
and validates documentation changes on pull requests.
