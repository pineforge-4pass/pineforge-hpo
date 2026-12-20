"""Content-addressed PineScript strategy artifact builder."""

from __future__ import annotations

from contextlib import AbstractContextManager
import copy
import ctypes
from dataclasses import dataclass
from datetime import datetime, timezone
import errno
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import TYPE_CHECKING, Any, Callable, Literal, Mapping, Sequence

if TYPE_CHECKING:
    from .native_identity import ProducerValues
    from .study_spec import StudySpec

from .error import HpoError

from .transpile import (
    REQUEST_FEED_INVENTORY_SCHEMA,
    CodegenIdentity,
    TranspileDiagnostic,
    TranspileFailure,
    codegen_identity,
    codegen_supports_request_inventory,
    legacy_input_kind_version,
    transpile_source,
    wrapper_codegen_refusal,
)
from .window_plan import (
    WindowPlanError,
    WindowPlanIdentity,
    _associate_window_plan_path,
    _check_compile_identity,
    _require_engine_layout_identity,
    associate_window_plan,
    derive_window_plan_path,
    require_window_plan_block,
    resolve_window_plan_path,
    verify_window_plan,
)

CACHE_SCHEMA_VERSION = 1
MANIFEST_SCHEMA_VERSION = 1
INPUT_METADATA_REVISION = 2
CANONICAL_COMPILE_FLAGS = (
    "-std=c++17",
    "-O2",
    "-ffp-contract=off",
    "-fPIC",
    "-shared",
)
# Engine 1.0 requires Clang builds outside CMake to lift Clang's 256-level bracket
# limit: generated C++ for long Pine chains nests deeper. GCC has no such flag.
_CLANG_COMPILE_FLAGS = ("-fbracket-depth=1024",)
_COMPILER_ENV_KEYS = (
    "CPATH",
    "CPLUS_INCLUDE_PATH",
    "LIBRARY_PATH",
    "SDKROOT",
    "MACOSX_DEPLOYMENT_TARGET",
)
_FIRST_TAGGED_ABI = 10
_REQUIRED_PLUGIN_ENTRIES = (
    "pf_abi_version",
    "strategy_create",
    "strategy_free",
    "strategy_set_input",
    "strategy_set_override",
    "strategy_get_last_error",
    "run_backtest_full",
    "report_free",
)


def _plugin_abi_version(library: ctypes.CDLL) -> int | None:
    probe = getattr(library, "pf_abi_version", None)
    if probe is None:
        return None
    probe.argtypes = []
    probe.restype = ctypes.c_int
    return int(probe())


def _plugin_symbol_name(name: str, abi_version: int) -> str:
    """Select the export spelling for the engine ABI, without retrying another name."""
    if abi_version < _FIRST_TAGGED_ABI or name in (
        "pf_abi_version",
        "pf_version_get",
        "pf_version_string",
    ):
        return name
    return f"pf_abi{abi_version}_{name}"


def _required_plugin_symbols(abi_version: int) -> tuple[str, ...]:
    return tuple(
        _plugin_symbol_name(name, abi_version) for name in _REQUIRED_PLUGIN_ENTRIES
    )


def _has_required_plugin_symbols(symbols: Any, abi_version: int) -> bool:
    return isinstance(symbols, list) and all(
        name in symbols for name in _required_plugin_symbols(abi_version)
    )


class ArtifactBuildError(HpoError, RuntimeError):
    """A configuration, transpile, compile, inventory, or publication failure."""

    def __init__(
        self,
        stage: str,
        message: str,
        *,
        command: Sequence[str] = (),
        stdout: str = "",
        stderr: str = "",
        diagnostics: Sequence[TranspileDiagnostic] = (),
        actual_sha256: str | None = None,
        expected_sha256: str | None = None,
    ) -> None:
        self.stage = stage
        self.command = tuple(command)
        self.stdout = stdout
        self.stderr = stderr
        self.diagnostics = tuple(diagnostics)
        self.actual_sha256 = actual_sha256
        self.expected_sha256 = expected_sha256
        super().__init__(message)
        code, args = {
            "configuration": ("hpo_toolchain_unavailable", {"reason": "configuration"}),
            "transpile": ("hpo_transpile_failed", {}),
            "compile": ("hpo_toolchain_unavailable", {"reason": "compile"}),
            "inventory": (
                "hpo_toolchain_unavailable",
                {"reason": "transpile_internal"},
            ),
            "plugin_validation": ("hpo_plugin_invalid", {"reason": "validation"}),
            "cache": ("hpo_output_io_failed", {}),
            "generated_cpp_hash": ("hpo_generated_cpp_hash_mismatch", {}),
        }.get(stage, ("hpo_unclassified_error", {}))
        self.with_failure(code, args)
        if stage == "transpile":
            if any(item.phase == "CONFIGURATION" for item in self.diagnostics):
                self.with_failure(
                    "hpo_toolchain_unavailable", {"reason": "configuration"}
                )
            elif any(item.phase == "INTERNAL" for item in self.diagnostics):
                self.with_failure(
                    "hpo_toolchain_unavailable", {"reason": "transpile_internal"}
                )


def _require_wrapper_codegen_identity() -> CodegenIdentity:
    """Read the loaded codegen identity before wrapper bypass or compiler work."""

    try:
        identity = codegen_identity()
    except (ModuleNotFoundError, OSError, ValueError) as error:
        raise ArtifactBuildError(
            "configuration", f"wrapper codegen identity is unavailable: {error}"
        ).with_failure(
            "hpo_wrapper_codegen_unsupported",
            {"policy": "installed_version_and_source_hash", "reason": "unavailable"},
        ) from error
    reason = wrapper_codegen_refusal(identity)
    if reason is not None:
        raise ArtifactBuildError(
            "configuration",
            "wrapper requires stable codegen >= 1.10.0 and a measured source identity; "
            f"got {identity.to_dict()!r} ({reason}). "
            "This policy does not attest a Git commit or release-to-source binding.",
        ).with_failure(
            "hpo_wrapper_codegen_unsupported",
            {"policy": "installed_version_and_source_hash", "reason": reason},
        )
    return identity


def _wrapper_bypass_error(route: str) -> ArtifactBuildError:
    return ArtifactBuildError(
        "configuration",
        f"wrapper-launched preparation cannot skip required transpile/compile via {route}",
    ).with_failure("hpo_wrapper_bypass_refused", {"route": route})


def _checked_cpp_error(reason: str, message: str) -> ArtifactBuildError:
    return ArtifactBuildError("configuration", message).with_failure(
        "hpo_generated_cpp_invalid", {"reason": reason}
    )


@dataclass(frozen=True)
class StrategyArtifact:
    """Paths and metadata consumed by the native strategy-plugin loader.

    A deferred build can return a pending artifact. Read ``plugin_validation``
    in the recorded manifest and provenance: ``{"status": "deferred"}`` means
    pending until ``ArtifactBuilder.validate_built_plugin`` succeeds. Successful
    validation records ``abi_version`` and ``required_symbols`` instead.
    """

    artifact_key: str
    request_key: str
    plugin_path: Path
    generated_cpp_path: Path
    manifest_path: Path
    provenance_path: Path
    cache_hit: bool
    inputs: tuple[dict[str, Any], ...]
    strategy_params: Mapping[str, Any]

    @property
    def library_path(self) -> Path:
        """Compatibility alias for callers that call plugins libraries."""

        return self.plugin_path

    def producer_values(
        self,
        study: StudySpec,
        *,
        compiled_source: str,
        wrapper_launched: bool = False,
        native_command: Sequence[str] | None = None,
    ) -> ProducerValues:
        """Prepare local source/build values without altering cache metadata."""
        from .native_identity import prepare_producer_values

        return prepare_producer_values(
            study,
            self,
            compiled_source=compiled_source,
            wrapper_launched=wrapper_launched,
            native_command=native_command,
        )


@dataclass(frozen=True)
class _EngineLayout:
    root: Path
    include_dirs: tuple[Path, ...]
    static_library: Path
    version: str
    abi_version: int
    headers_sha256: str
    library_sha256: str
    # Retain the chosen candidate even when static_library resolves a symlink.
    # It is lookup metadata only and must stay outside identity_dict().
    selected_archive_path: Path | None = None

    def identity_dict(self) -> dict[str, Any]:
        return {
            "root": str(self.root),
            "version": self.version,
            "abi_version": self.abi_version,
            "include_dirs": [str(path) for path in self.include_dirs],
            "headers_sha256": self.headers_sha256,
            "static_library": str(self.static_library),
            "static_library_sha256": self.library_sha256,
        }


@dataclass(frozen=True)
class _CompilerIdentity:
    path: Path
    version_output: str
    target: str

    @property
    def compile_flags(self) -> tuple[str, ...]:
        if "clang" in self.version_output.lower():
            return (*CANONICAL_COMPILE_FLAGS, *_CLANG_COMPILE_FLAGS)
        return CANONICAL_COMPILE_FLAGS

    def to_dict(self) -> dict[str, str]:
        return {
            "path": str(self.path),
            "version": self.version_output,
            "target": self.target,
        }


@dataclass(frozen=True)
class _EigenIdentity:
    include_dir: Path
    headers_sha256: str
    version: str

    def to_dict(self) -> dict[str, str]:
        return {
            "include_dir": str(self.include_dir),
            "headers_sha256": self.headers_sha256,
            "version": self.version,
        }


def _canonical_json(value: Any) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False)


def _json_sha256(value: Any) -> str:
    return hashlib.sha256(_canonical_json(value).encode("utf-8")).hexdigest()


def _file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _platform_link_mode() -> tuple[str, str]:
    system = platform.system()
    if system == "Darwin":
        return ".dylib", "force_load"
    if system in {"Linux", "FreeBSD"}:
        return ".so", "whole_archive"
    raise ArtifactBuildError(
        "configuration",
        f"generated strategy compilation is not supported on {system}",
    )


def _tree_sha256(roots: Sequence[Path]) -> str:
    digest = hashlib.sha256()
    seen: set[Path] = set()
    for root_index, root in enumerate(roots):
        resolved = root.resolve()
        if resolved in seen or not resolved.is_dir():
            continue
        seen.add(resolved)
        for path in sorted(item for item in resolved.rglob("*") if item.is_file()):
            relative = path.relative_to(resolved).as_posix()
            digest.update(str(root_index).encode("ascii"))
            digest.update(b":")
            digest.update(relative.encode("utf-8"))
            digest.update(b"\0")
            digest.update(path.read_bytes())
            digest.update(b"\0")
    return digest.hexdigest()


def _read_text(path: Path, description: str) -> str:
    try:
        return path.read_text(encoding="utf-8")
    except OSError as error:
        raise ArtifactBuildError(
            "configuration", f"cannot read {description}: {path}: {error}"
        ) from error


def _read_define(text: str, name: str) -> str | None:
    prefix = f"#define {name} "
    for line in text.splitlines():
        normalized = " ".join(line.strip().split())
        if normalized.startswith(prefix):
            return normalized[len(prefix) :].strip().strip('"')
    return None


def _default_cache_dir() -> Path:
    base = os.environ.get("XDG_CACHE_HOME")
    if base:
        return Path(base).expanduser() / "pineforge" / "hpo"
    return Path.home() / ".cache" / "pineforge" / "hpo"


class _KeyLock(AbstractContextManager["_KeyLock"]):
    """Small cross-process advisory lock used only around one request key."""

    def __init__(self, path: Path, timeout_seconds: float | None) -> None:
        self.path = path
        self.timeout_seconds = timeout_seconds
        self._handle: Any = None

    def __enter__(self) -> "_KeyLock":
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self._handle = self.path.open("a+b")
        self._handle.seek(0, os.SEEK_END)
        if self._handle.tell() == 0:
            self._handle.write(b"\0")
            self._handle.flush()

        deadline = (
            None
            if self.timeout_seconds is None
            else time.monotonic() + self.timeout_seconds
        )
        while True:
            try:
                if os.name == "nt":
                    import msvcrt

                    self._handle.seek(0)
                    msvcrt.locking(self._handle.fileno(), msvcrt.LK_NBLCK, 1)
                else:
                    import fcntl

                    fcntl.flock(self._handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
                return self
            except OSError as error:
                # POSIX flock may use any of these; Windows LK_NBLCK uses EACCES.
                if error.errno not in (errno.EACCES, errno.EAGAIN, errno.EWOULDBLOCK):
                    self._handle.close()
                    self._handle = None
                    raise ArtifactBuildError(
                        "cache", f"cannot acquire artifact lock: {self.path}: {error}"
                    ) from error
                if deadline is not None and time.monotonic() >= deadline:
                    self._handle.close()
                    self._handle = None
                    raise ArtifactBuildError(
                        "cache",
                        f"timed out waiting for artifact lock: {self.path}. "
                        "A lock that never frees is a deadlock to report.",
                    )
                time.sleep(0.05)

    def __exit__(self, exc_type: Any, exc_value: Any, traceback: Any) -> None:
        if self._handle is None:
            return
        try:
            if os.name == "nt":
                import msvcrt

                self._handle.seek(0)
                msvcrt.locking(self._handle.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl

                fcntl.flock(self._handle.fileno(), fcntl.LOCK_UN)
        finally:
            self._handle.close()
            self._handle = None


class ArtifactBuilder:
    """Transpile and compile a Pine strategy once per compatible request identity.

    ``lock_timeout_seconds``, ``compile_timeout_seconds`` and
    ``compiler_probe_timeout_seconds`` default to ``None`` (OFF: no time limit).
    Set a positive number to opt into the corresponding limit. The probe budget
    applies separately to each compiler version/target query. A lock that never
    frees waits indefinitely with its budget OFF; explicit expiry reports the
    lock path and deadlock guidance.
    ``plugin_load="deferred"`` skips loading the compiled plugin during a build;
    call ``validate_built_plugin`` later in the process chosen by the caller.
    ``wrapper_launched=True`` requires stable codegen >= 1.10.0 and refuses
    source-build cache returns that skip transpilation or compilation.
    """

    def __init__(
        self,
        *,
        engine_root: str | os.PathLike[str],
        cache_dir: str | os.PathLike[str] | None = None,
        compiler: str | os.PathLike[str] | None = None,
        eigen_include: str | os.PathLike[str] | None = None,
        plugin_validator: Callable[[Path, int], Mapping[str, Any]] | None = None,
        plugin_load: Literal["build", "deferred"] = "build",
        lock_timeout_seconds: float | None = None,
        compile_timeout_seconds: float | None = None,
        compiler_probe_timeout_seconds: float | None = None,
        wrapper_launched: bool = False,
    ) -> None:
        self.engine_root = Path(engine_root).expanduser().resolve()
        self.cache_dir = (
            Path(cache_dir).expanduser().resolve()
            if cache_dir
            else _default_cache_dir()
        )
        self.compiler = os.fspath(compiler) if compiler is not None else None
        self.eigen_include = (
            Path(eigen_include).expanduser().resolve()
            if eigen_include is not None
            else None
        )
        self.plugin_validator = plugin_validator or self._validate_plugin
        self.plugin_load = plugin_load
        self.lock_timeout_seconds = lock_timeout_seconds
        self.compile_timeout_seconds = compile_timeout_seconds
        self.compiler_probe_timeout_seconds = compiler_probe_timeout_seconds
        if type(wrapper_launched) is not bool:
            raise ArtifactBuildError("configuration", "wrapper_launched must be a bool")
        self.wrapper_launched = wrapper_launched

    def _check_build_configuration(self) -> None:
        if any(
            timeout is not None and timeout <= 0
            for timeout in (
                self.lock_timeout_seconds,
                self.compile_timeout_seconds,
                self.compiler_probe_timeout_seconds,
            )
        ):
            raise ArtifactBuildError("configuration", "build timeouts must be positive")
        if self.plugin_load not in ("build", "deferred"):
            raise ArtifactBuildError(
                "configuration", "plugin_load must be 'build' or 'deferred'"
            )

    def build(self, pine_source: str, *, filename: str = "<input>") -> StrategyArtifact:
        if not isinstance(pine_source, str):
            raise TypeError("pine_source must be a string")
        self._check_build_configuration()
        checked_codegen = (
            _require_wrapper_codegen_identity() if self.wrapper_launched else None
        )
        engine = self._resolve_engine_layout()
        compiler = self._resolve_compiler_identity()
        eigen = self._resolve_eigen_identity(engine)
        try:
            codegen = checked_codegen or codegen_identity()
        except ModuleNotFoundError as error:
            raise ArtifactBuildError(
                "configuration",
                "pineforge-codegen is required to compile PineScript; install "
                "pineforge-hpo[transpile] or provide a precompiled artifact",
            ) from error
        output_extension, link_mode = self._platform_link_mode()
        request_identity = self._request_identity(
            source_sha256=hashlib.sha256(pine_source.encode("utf-8")).hexdigest(),
            codegen=codegen,
            engine=engine,
            compiler=compiler,
            eigen=eigen,
            output_extension=output_extension,
            link_mode=link_mode,
            inventory_schema=(
                REQUEST_FEED_INVENTORY_SCHEMA
                if codegen_supports_request_inventory()
                else None
            ),
        )
        request_key = _json_sha256(request_identity)

        hit = self._lookup_request(
            request_key,
            request_identity,
            output_extension,
            allow_deferred=self.plugin_load == "deferred",
        )
        if hit is not None:
            if self.wrapper_launched:
                raise _wrapper_bypass_error("request_cache")
            return hit

        lock_path = self.cache_dir / "locks" / f"{request_key}.lock"
        with _KeyLock(lock_path, self.lock_timeout_seconds):
            hit = self._lookup_request(
                request_key, request_identity, output_extension, allow_deferred=True
            )
            if hit is not None:
                if self.wrapper_launched:
                    raise _wrapper_bypass_error("request_cache_locked")
                if self.plugin_load == "build":
                    return self._validate_built_plugin_locked(hit)
                return hit

            transpile_result = transpile_source(pine_source, filename=filename)
            try:
                generated_cpp = transpile_result.require_success()
            except TranspileFailure as error:
                raise ArtifactBuildError(
                    "transpile",
                    str(error),
                    diagnostics=transpile_result.diagnostics,
                ) from error

            if transpile_result.input_kind_schema == 1 and legacy_input_kind_version(
                request_identity["codegen"]["version"]
            ):
                raise ArtifactBuildError(
                    "transpile",
                    "input_kind_schema: 1 contradicts recorded codegen version; "
                    "codegen >= 1.1.0 is required",
                )

            generated_cpp_sha256 = hashlib.sha256(
                generated_cpp.encode("utf-8")
            ).hexdigest()
            artifact_identity = {
                "request_identity": request_identity,
                "generated_cpp_sha256": generated_cpp_sha256,
            }
            artifact_key = _json_sha256(artifact_identity)
            existing = self._load_artifact(
                artifact_key=artifact_key,
                request_key=request_key,
                request_identity=request_identity,
                output_extension=output_extension,
                cache_hit=True,
                allow_deferred=True,
            )
            if existing is not None:
                if self.wrapper_launched:
                    raise _wrapper_bypass_error("artifact_cache")
                if self.plugin_load == "build":
                    existing = self._validate_built_plugin_locked(existing)
                self._write_request_index(request_key, artifact_key)
                return existing

            artifact = self._compile_and_publish(
                artifact_key=artifact_key,
                request_key=request_key,
                request_identity=request_identity,
                output_extension=output_extension,
                generated_cpp=generated_cpp,
                generated_cpp_sha256=generated_cpp_sha256,
                inputs=transpile_result.inputs,
                input_kind_schema=transpile_result.input_kind_schema,
                strategy_params=transpile_result.strategy_params,
                diagnostics=transpile_result.diagnostics,
                request_feed_inventory=transpile_result.request_feed_inventory,
                source_name=filename,
                compiler=compiler,
                engine=engine,
                eigen=eigen,
            )
            self._write_request_index(request_key, artifact_key)
            return artifact

    def build_cpp(
        self,
        generated_cpp: bytes,
        *,
        expected_sha256: str,
        inputs: Sequence[Mapping[str, Any]],
        input_kind_schema: int | None,
        strategy_params: Mapping[str, Any],
        request_feed_inventory: Mapping[str, Any] | None,
        diagnostics: Sequence[TranspileDiagnostic] = (),
        filename: str = "<input>",
    ) -> StrategyArtifact:
        """Compile checked UTF-8 C++ bytes with the caller's emission metadata.

        Verify the raw bytes before resolving a compiler or publishing anything.
        This entry never transpiles and never returns before a real compile.
        Supply metadata from the checked emission; no inventory is inferred.
        """

        if not isinstance(generated_cpp, bytes):
            raise _checked_cpp_error("bytes", "generated_cpp must be raw bytes")
        if (
            not isinstance(expected_sha256, str)
            or re.fullmatch(r"[0-9a-fA-F]{64}", expected_sha256) is None
        ):
            raise _checked_cpp_error(
                "expected_sha256", "expected_sha256 must contain exactly 64 hex digits"
            )
        actual_sha256 = hashlib.sha256(generated_cpp).hexdigest()
        if actual_sha256 != expected_sha256.lower():
            raise ArtifactBuildError(
                "generated_cpp_hash",
                "checked generated C++ SHA-256 mismatch: "
                f"expected {expected_sha256}, actual {actual_sha256}",
                actual_sha256=actual_sha256,
                expected_sha256=expected_sha256,
            )
        try:
            generated_text = generated_cpp.decode("utf-8")
        except UnicodeDecodeError as error:
            raise _checked_cpp_error(
                "utf8", f"checked generated C++ is not strict UTF-8: {error}"
            ) from error

        self._check_build_configuration()
        try:
            codegen = (
                _require_wrapper_codegen_identity()
                if self.wrapper_launched
                else codegen_identity()
            )
        except ModuleNotFoundError as error:
            raise ArtifactBuildError(
                "configuration",
                "checked C++ requires its emitting codegen installation",
            ) from error
        if (
            not isinstance(inputs, (list, tuple))
            or any(not isinstance(item, Mapping) for item in inputs)
            or not isinstance(strategy_params, Mapping)
            or not (
                input_kind_schema is None
                or (type(input_kind_schema) is int and input_kind_schema == 1)
            )
            or not isinstance(filename, str)
            or (
                request_feed_inventory is not None
                and (
                    not isinstance(request_feed_inventory, Mapping)
                    or request_feed_inventory.get("schema")
                    != REQUEST_FEED_INVENTORY_SCHEMA
                    or request_feed_inventory.get("source_sha256") != actual_sha256
                )
            )
            or (request_feed_inventory is None and codegen_supports_request_inventory())
        ):
            raise _checked_cpp_error(
                "metadata",
                "checked emission requires its real inputs, input-kind schema, "
                "strategy parameters and source-matching request-feed inventory "
                "(when the loaded producer supports one)",
            )
        if not isinstance(diagnostics, (list, tuple)) or any(
            not isinstance(item, TranspileDiagnostic) for item in diagnostics
        ):
            raise _checked_cpp_error(
                "diagnostics", "checked diagnostics must be TranspileDiagnostic objects"
            )
        if any(item.severity == "error" for item in diagnostics):
            raise ArtifactBuildError(
                "transpile",
                "checked emission has error diagnostics",
                diagnostics=diagnostics,
            )
        if input_kind_schema == 1 and legacy_input_kind_version(codegen.version):
            raise _checked_cpp_error(
                "metadata", "input_kind_schema: 1 requires codegen >= 1.1.0"
            )
        # Freeze caller-owned metadata before deriving its identity or compiling.
        try:
            emission = copy.deepcopy(
                {
                    "inputs": [dict(item) for item in inputs],
                    "input_kind_schema": input_kind_schema,
                    "strategy_params": dict(strategy_params),
                    "request_feed_inventory": (
                        dict(request_feed_inventory)
                        if request_feed_inventory is not None
                        else None
                    ),
                    "diagnostics": [item.to_dict() for item in diagnostics],
                    "source_name": filename,
                }
            )
            emission_sha256 = _json_sha256(emission)
        except (TypeError, ValueError) as error:
            raise _checked_cpp_error(
                "metadata",
                f"checked emission metadata is not JSON-serializable: {error}",
            ) from error
        engine = self._resolve_engine_layout()
        compiler = self._resolve_compiler_identity()
        eigen = self._resolve_eigen_identity(engine)
        output_extension, link_mode = self._platform_link_mode()
        request_identity = self._request_identity(
            source_sha256=actual_sha256,
            codegen=codegen,
            engine=engine,
            compiler=compiler,
            eigen=eigen,
            output_extension=output_extension,
            link_mode=link_mode,
            inventory_schema=(
                REQUEST_FEED_INVENTORY_SCHEMA
                if request_feed_inventory is not None
                else None
            ),
        )
        request_identity["source_kind"] = "checked_cpp"
        request_identity["emission_metadata_sha256"] = emission_sha256
        request_key = _json_sha256(request_identity)
        artifact_key = _json_sha256(
            {
                "request_identity": request_identity,
                "generated_cpp_sha256": actual_sha256,
            }
        )
        lock_path = self.cache_dir / "locks" / f"{request_key}.lock"
        with _KeyLock(lock_path, self.lock_timeout_seconds):
            artifact = self._compile_and_publish(
                artifact_key=artifact_key,
                request_key=request_key,
                request_identity=request_identity,
                output_extension=output_extension,
                generated_cpp=generated_text,
                generated_cpp_sha256=actual_sha256,
                inputs=emission["inputs"],
                input_kind_schema=input_kind_schema,
                strategy_params=emission["strategy_params"],
                diagnostics=diagnostics,
                request_feed_inventory=emission["request_feed_inventory"],
                source_name=filename,
                compiler=compiler,
                engine=engine,
                eigen=eigen,
            )
            self._write_request_index(request_key, artifact_key)
            return artifact

    @staticmethod
    def _request_identity(
        *,
        source_sha256: str,
        codegen: CodegenIdentity,
        engine: _EngineLayout,
        compiler: _CompilerIdentity,
        eigen: _EigenIdentity,
        output_extension: str,
        link_mode: str,
        inventory_schema: str | None,
    ) -> dict[str, Any]:
        return {
            "input_metadata_revision": INPUT_METADATA_REVISION,
            "request_feed_inventory": inventory_schema,
            "source_sha256": source_sha256,
            "codegen": codegen.to_dict(),
            "engine": engine.identity_dict(),
            "compiler": compiler.to_dict(),
            "eigen": eigen.to_dict(),
            "platform": {
                "system": platform.system(),
                "release": platform.release(),
                "machine": platform.machine(),
                "sys_platform": sys.platform,
                "python_implementation": platform.python_implementation(),
                "python_version": platform.python_version(),
            },
            "compiler_environment": {
                key: os.environ.get(key, "") for key in _COMPILER_ENV_KEYS
            },
            "compile": {
                "flags": list(compiler.compile_flags),
                "include_dirs": [
                    str(path) for path in (*engine.include_dirs, eigen.include_dir)
                ],
                "link_mode": link_mode,
                "output_extension": output_extension,
            },
        }

    def validate_built_plugin(self, artifact: StrategyArtifact) -> StrategyArtifact:
        """Load and validate a pending source-cache plugin in the calling process.

        Call this in a fresh process to separate the first plugin load from
        compilation. This method starts no process and needs neither codegen nor
        a local engine/compiler installation. It checks the recorded engine ABI
        and content hashes under the request lock before publishing success.
        Already validated artifacts are checked without loading or rewriting.
        The caller supplies process isolation; this method does not install a jail.
        """

        if self.lock_timeout_seconds is not None and self.lock_timeout_seconds <= 0:
            raise ArtifactBuildError("configuration", "build timeouts must be positive")
        keys = (artifact.request_key, artifact.artifact_key)
        if any(
            len(key) != 64
            or any(character not in "0123456789abcdef" for character in key)
            for key in keys
        ):
            raise ArtifactBuildError(
                "cache", "validation requires valid source-cache keys"
            )
        artifact_dir = self.cache_dir / "artifacts" / artifact.artifact_key
        output_extension, _ = self._platform_link_mode()
        expected_paths = (
            artifact_dir / "manifest.json",
            artifact_dir / "provenance.json",
            artifact_dir / "generated.cpp",
            artifact_dir / f"strategy{output_extension}",
        )
        actual_paths = (
            artifact.manifest_path,
            artifact.provenance_path,
            artifact.generated_cpp_path,
            artifact.plugin_path,
        )
        if actual_paths != expected_paths or any(
            path.resolve().parent != artifact_dir for path in actual_paths
        ):
            raise ArtifactBuildError(
                "cache", "only this builder's source-cache artifacts may be validated"
            )
        lock_path = self.cache_dir / "locks" / f"{artifact.request_key}.lock"
        with _KeyLock(lock_path, self.lock_timeout_seconds):
            return self._validate_built_plugin_locked(artifact)

    def _validate_built_plugin_locked(
        self, artifact: StrategyArtifact
    ) -> StrategyArtifact:
        try:
            manifest = json.loads(artifact.manifest_path.read_text(encoding="utf-8"))
            provenance = json.loads(
                artifact.provenance_path.read_text(encoding="utf-8")
            )
        except (OSError, ValueError) as error:
            raise ArtifactBuildError(
                "cache", f"cannot read cached manifest/provenance: {error}"
            ) from error
        if not isinstance(manifest, dict) or not isinstance(provenance, dict):
            raise ArtifactBuildError(
                "cache", "source-cache manifest and provenance must be JSON objects"
            )
        request_identity = manifest.get("request_identity")
        engine = (
            request_identity.get("engine")
            if isinstance(request_identity, Mapping)
            else None
        )
        if (
            not isinstance(engine, Mapping)
            or type(engine.get("abi_version")) is not int
            or _json_sha256(request_identity) != artifact.request_key
        ):
            raise ArtifactBuildError("cache", "invalid source-cache request identity")
        load_options = {
            "artifact_key": artifact.artifact_key,
            "request_key": artifact.request_key,
            "request_identity": request_identity,
            "output_extension": artifact.plugin_path.suffix,
            "cache_hit": artifact.cache_hit,
            "metadata": (manifest, provenance),
        }
        cached = self._load_artifact(**load_options, allow_deferred=True)
        if cached is None:
            raise ArtifactBuildError(
                "cache",
                "cannot validate an invalid source-cache artifact: "
                f"{artifact.artifact_key}",
            )
        if manifest["plugin_validation"] != {"status": "deferred"}:
            return cached

        plugin_validation = self._run_plugin_validator(
            cached.plugin_path, engine["abi_version"]
        )
        manifest["plugin_validation"] = plugin_validation
        provenance["plugin_validation"] = plugin_validation
        # Recheck content after loading user code, and require the same ABI and
        # symbol evidence as an ordinary validated cache entry before any write.
        validated = self._load_artifact(**load_options)
        if validated is None:
            raise ArtifactBuildError(
                "plugin_validation",
                "validated strategy plugin differs from its cache metadata "
                "or lacks required symbol confirmation",
            )
        try:
            self._write_artifact_metadata(artifact.manifest_path, manifest)
            self._write_artifact_metadata(artifact.provenance_path, provenance)
        except OSError as error:
            raise ArtifactBuildError(
                "cache", f"cannot publish plugin validation metadata: {error}"
            ) from error
        return validated

    def enrich_window_plan(
        self,
        artifact: StrategyArtifact,
        *,
        explicit_path: str | os.PathLike[str] | None = None,
    ) -> dict[str, Any]:
        """Admit a source-cache artifact for selected execution under its request lock.

        Ordinary builds do not call this method. An existing block is re-resolved
        and verified without changing its expected hash. An interrupted two-file
        enrichment leaves selected admission refused until enrichment is re-run.
        A retry repairs missing or stale metadata, including a stale request_identity,
        from the validating side under the same lock. A validated old cache with a
        matching local engine may acquire metadata, never new plugin bytes or keys.
        An explicit path also supports the non-derivable third archive layout.
        Arbitrary precompiled artifacts cannot acquire an identity here.
        """

        keys = (artifact.request_key, artifact.artifact_key)
        if any(
            len(key) != 64
            or any(character not in "0123456789abcdef" for character in key)
            for key in keys
        ):
            raise WindowPlanError(
                "window_plan_identity",
                "enrichment requires valid source-cache keys",
            )
        artifact_dir = self.cache_dir / "artifacts" / artifact.artifact_key
        output_extension, _ = self._platform_link_mode()
        expected_paths = (
            artifact_dir / "manifest.json",
            artifact_dir / "provenance.json",
            artifact_dir / "generated.cpp",
            artifact_dir / f"strategy{output_extension}",
        )
        actual_paths = (
            artifact.manifest_path,
            artifact.provenance_path,
            artifact.generated_cpp_path,
            artifact.plugin_path,
        )
        if actual_paths != expected_paths or any(
            path.resolve().parent != artifact_dir for path in actual_paths
        ):
            raise WindowPlanError(
                "window_plan_identity",
                "only this builder's validated source-cache artifacts may be enriched",
            )
        lock_path = self.cache_dir / "locks" / f"{artifact.request_key}.lock"
        with _KeyLock(lock_path, self.lock_timeout_seconds):
            try:
                manifest = json.loads(
                    artifact.manifest_path.read_text(encoding="utf-8"),
                )
                provenance = json.loads(
                    artifact.provenance_path.read_text(encoding="utf-8")
                )
            except (OSError, ValueError) as error:
                raise WindowPlanError(
                    "window_plan_manifest_invalid",
                    f"cannot read cached manifest/provenance: {artifact_dir}: {error}",
                ) from error
            if not isinstance(manifest, dict) or not isinstance(provenance, dict):
                raise WindowPlanError(
                    "window_plan_manifest_invalid",
                    "source-cache manifest and provenance must be JSON objects",
                )
            # Shallow copies suffice: repairs replace top-level values and never
            # mutate shared nested objects in place.
            originals = (dict(manifest), dict(provenance))
            block = None
            request_identity = manifest.get("request_identity")
            if "window_plan" in manifest or "window_plan" in provenance:
                candidates = []
                # Repair only from a candidate whose block and file-local
                # request_identity validate.
                for location, document in (
                    ("manifest", manifest),
                    ("provenance", provenance),
                ):
                    if "window_plan" not in document:
                        continue
                    try:
                        identity = WindowPlanIdentity.from_dict(document["window_plan"])
                        _check_compile_identity(
                            identity,
                            document.get("request_identity"),
                            location,
                        )
                    except WindowPlanError:
                        continue
                    candidates.append((identity, document))
                if not candidates:
                    raise WindowPlanError(
                        "window_plan_manifest_invalid",
                        "no cached window_plan block validates against its "
                        "file's request_identity",
                    )
                identity = candidates[0][0]
                if any(candidate != identity for candidate, _ in candidates[1:]):
                    raise WindowPlanError(
                        "window_plan_identity",
                        "manifest.window_plan differs from provenance.window_plan",
                    )
                block = identity.to_dict()
                # A valid identity in a file without a valid block cannot rescue a
                # block stored with a stale identity; ordinary builds treat that
                # stale request identity as a cache miss.
                request_identity = next(
                    (
                        document["request_identity"]
                        for _, document in candidates
                        if _json_sha256(document["request_identity"])
                        == artifact.request_key
                    ),
                    None,
                )
            if (
                not isinstance(request_identity, Mapping)
                or _json_sha256(request_identity) != artifact.request_key
            ):
                raise WindowPlanError(
                    "window_plan_identity",
                    "source-cache request_identity differs from its request_key",
                )
            if block is not None:
                for document in (manifest, provenance):
                    document["window_plan"] = block
                    if document.get("request_identity") != request_identity:
                        document["request_identity"] = request_identity
                        if document is provenance:
                            document["compile"] = request_identity["compile"]
            # Validate the proposed repair before publishing either metadata file.
            cached = self._load_artifact(
                artifact_key=artifact.artifact_key,
                request_key=artifact.request_key,
                request_identity=request_identity,
                output_extension=output_extension,
                cache_hit=True,
                metadata=(manifest, provenance),
                allow_deferred=True,
            )
            if cached is None:
                raise ArtifactBuildError(
                    "cache",
                    f"cannot enrich an invalid source-cache artifact: {artifact_dir}",
                )
            if manifest["plugin_validation"] == {"status": "deferred"}:
                raise ArtifactBuildError(
                    "plugin_validation",
                    "artifact plugin validation is pending; "
                    "call validate_built_plugin first",
                )
            try:
                engine = self._resolve_engine_layout()
            except (ArtifactBuildError, OSError, RuntimeError, ValueError) as error:
                raise WindowPlanError(
                    "window_plan_identity",
                    f"cannot verify local engine identity: {self.engine_root}: {error}",
                ) from error
            _require_engine_layout_identity(engine, request_identity)
            if block is not None:
                path = resolve_window_plan_path(explicit_path, self.engine_root, block)
                verify_window_plan(block, path)
            elif explicit_path is not None:
                block = _associate_window_plan_path(engine, explicit_path)
            else:
                block = associate_window_plan(engine)
                if block is None:
                    if derive_window_plan_path(engine) is None:
                        raise WindowPlanError(
                            "window_plan_path",
                            "the selected archive requires an explicit absolute "
                            "window_plan path for source-cache enrichment",
                        )
                    raise WindowPlanError(
                        "window_plan_missing",
                        "the selected engine archive has no window_plan helper sibling",
                    )
            manifest["window_plan"] = block
            provenance["window_plan"] = block
            require_window_plan_block(manifest, provenance)
            try:
                for destination, payload, original in zip(
                    (artifact.manifest_path, artifact.provenance_path),
                    (manifest, provenance),
                    originals,
                ):
                    # Equal metadata is not rewritten just to canonicalize key
                    # order; readers access fields by key.
                    if payload != original:
                        self._write_window_plan_metadata(destination, payload)
            except OSError as error:
                raise ArtifactBuildError(
                    "cache",
                    f"cannot publish window_plan metadata: {artifact_dir}: {error}",
                ) from error
            return block

    def _write_window_plan_metadata(
        self,
        destination: Path,
        payload: Mapping[str, Any],
    ) -> None:
        self._write_artifact_metadata(destination, payload)

    def _write_artifact_metadata(
        self,
        destination: Path,
        payload: Mapping[str, Any],
    ) -> None:
        # Each replacement is atomic; pair agreement is checked before admission.
        fd, temporary_name = tempfile.mkstemp(
            prefix=f".{destination.name}.", dir=destination.parent
        )
        temporary = Path(temporary_name)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as handle:
                handle.write(_canonical_json(payload) + "\n")
                handle.flush()
                os.fsync(handle.fileno())
            os.replace(temporary, destination)
        finally:
            temporary.unlink(missing_ok=True)

    def _resolve_engine_layout(self) -> _EngineLayout:
        root = self.engine_root
        source_include = root / "include"
        build_include = root / "build" / "include"
        include_dirs = tuple(
            path for path in (source_include, build_include) if path.is_dir()
        )
        header = source_include / "pineforge" / "pineforge.h"
        if not include_dirs or not header.is_file():
            raise ArtifactBuildError(
                "configuration",
                f"engine root does not contain include/pineforge/pineforge.h: {root}",
            )

        library_candidates = (
            root / "build" / "lib" / "libpineforge.a",
            root / "lib" / "libpineforge.a",
            root / "build" / "libpineforge.a",
        )
        static_library = next(
            (path for path in library_candidates if path.is_file()), None
        )
        if static_library is None:
            joined = ", ".join(str(path) for path in library_candidates)
            raise ArtifactBuildError(
                "configuration", f"cannot find libpineforge.a; checked: {joined}"
            )

        version_file = root / "VERSION"
        version = (
            version_file.read_text(encoding="utf-8").strip()
            if version_file.is_file()
            else ""
        )
        if not version:
            version_headers = (
                build_include / "pineforge" / "version.h",
                source_include / "pineforge" / "version.h",
            )
            for version_header in version_headers:
                if version_header.is_file():
                    version = (
                        _read_define(
                            _read_text(version_header, "engine version header"),
                            "PINEFORGE_VERSION_STRING",
                        )
                        or ""
                    )
                    if version:
                        break
        if not version:
            raise ArtifactBuildError(
                "configuration", f"cannot determine engine version: {root}"
            )

        abi_text = _read_text(header, "engine ABI header")
        abi_raw = _read_define(abi_text, "PF_ABI_VERSION")
        try:
            abi_version = int(abi_raw or "")
        except ValueError as error:
            raise ArtifactBuildError(
                "configuration", f"cannot determine PF_ABI_VERSION from {header}"
            ) from error

        header_roots = [path / "pineforge" for path in include_dirs]
        return _EngineLayout(
            root=root,
            include_dirs=include_dirs,
            static_library=static_library.resolve(),
            version=version,
            abi_version=abi_version,
            headers_sha256=_tree_sha256(header_roots),
            library_sha256=_file_sha256(static_library),
            selected_archive_path=static_library,
        )

    def _resolve_compiler_identity(self) -> _CompilerIdentity:
        requested = self.compiler or os.environ.get("CXX") or "c++"
        discovered = shutil.which(requested)
        if discovered is None:
            candidate = Path(requested).expanduser()
            if candidate.is_file():
                discovered = str(candidate)
        if discovered is None:
            raise ArtifactBuildError(
                "configuration", f"C++ compiler not found: {requested}"
            )
        compiler_path = Path(discovered).resolve()

        version = self._run_probe([str(compiler_path), "--version"], "compiler version")
        target = self._run_probe(
            [str(compiler_path), "-dumpmachine"], "compiler target", allow_failure=True
        )
        if not target:
            target = f"{platform.system()}-{platform.machine()}"
        return _CompilerIdentity(
            path=compiler_path,
            version_output=version.strip(),
            target=target.strip(),
        )

    def _run_probe(
        self, command: Sequence[str], description: str, *, allow_failure: bool = False
    ) -> str:
        try:
            completed = subprocess.run(
                command,
                check=False,
                capture_output=True,
                text=True,
                timeout=self.compiler_probe_timeout_seconds,
            )
        except (OSError, subprocess.SubprocessError) as error:
            if allow_failure:
                return ""
            raise ArtifactBuildError(
                "configuration",
                f"failed to query {description}: {error}",
                command=command,
            ) from error
        if completed.returncode != 0:
            if allow_failure:
                return ""
            raise ArtifactBuildError(
                "configuration",
                f"failed to query {description}",
                command=command,
                stdout=completed.stdout,
                stderr=completed.stderr,
            )
        return completed.stdout or completed.stderr

    def _resolve_eigen_identity(self, engine: _EngineLayout) -> _EigenIdentity:
        candidates: list[Path] = []
        if self.eigen_include is not None:
            candidates.append(self.eigen_include)
        for variable in ("EIGEN3_INCLUDE_DIR", "EIGEN3_INCLUDE_DIRS"):
            value = os.environ.get(variable)
            if value:
                candidates.extend(
                    Path(item).expanduser() for item in value.split(os.pathsep)
                )
        candidates.extend(
            (
                engine.root / "build" / "_deps" / "eigen-src",
                Path("/opt/homebrew/include/eigen3"),
                Path("/usr/local/include/eigen3"),
                Path("/usr/include/eigen3"),
            )
        )
        include_dir = next(
            (
                candidate.resolve()
                for candidate in candidates
                if (candidate / "Eigen" / "Core").is_file()
            ),
            None,
        )
        if include_dir is None:
            raise ArtifactBuildError(
                "configuration",
                "Eigen include directory not found; pass eigen_include or EIGEN3_INCLUDE_DIR",
            )

        macros = include_dir / "Eigen" / "src" / "Core" / "util" / "Macros.h"
        version = "unknown"
        if macros.is_file():
            text = _read_text(macros, "Eigen version header")
            world = _read_define(text, "EIGEN_WORLD_VERSION")
            major = _read_define(text, "EIGEN_MAJOR_VERSION")
            minor = _read_define(text, "EIGEN_MINOR_VERSION")
            if world and major and minor:
                version = f"{world}.{major}.{minor}"
        return _EigenIdentity(
            include_dir=include_dir,
            headers_sha256=_tree_sha256((include_dir / "Eigen",)),
            version=version,
        )

    def _platform_link_mode(self) -> tuple[str, str]:
        return _platform_link_mode()

    def _lookup_request(
        self,
        request_key: str,
        request_identity: Mapping[str, Any],
        output_extension: str,
        *,
        allow_deferred: bool = False,
    ) -> StrategyArtifact | None:
        index_path = self.cache_dir / "requests" / f"{request_key}.json"
        try:
            index = json.loads(index_path.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            return None
        if (
            not isinstance(index, Mapping)
            or index.get("schema_version") != CACHE_SCHEMA_VERSION
        ):
            return None
        if index.get("request_key") != request_key:
            return None
        artifact_key = index.get("artifact_key")
        if not isinstance(artifact_key, str) or len(artifact_key) != 64:
            return None
        return self._load_artifact(
            artifact_key=artifact_key,
            request_key=request_key,
            request_identity=request_identity,
            output_extension=output_extension,
            cache_hit=True,
            allow_deferred=allow_deferred,
        )

    def _load_artifact(
        self,
        *,
        artifact_key: str,
        request_key: str,
        request_identity: Mapping[str, Any],
        output_extension: str,
        cache_hit: bool,
        metadata: tuple[Mapping[str, Any], Mapping[str, Any]] | None = None,
        allow_deferred: bool = False,
    ) -> StrategyArtifact | None:
        artifact_dir = self.cache_dir / "artifacts" / artifact_key
        manifest_path = artifact_dir / "manifest.json"
        provenance_path = artifact_dir / "provenance.json"
        generated_cpp_path = artifact_dir / "generated.cpp"
        plugin_path = artifact_dir / f"strategy{output_extension}"
        if metadata is None:
            documents = []
            for path in (manifest_path, provenance_path):
                try:
                    documents.append(json.loads(path.read_text(encoding="utf-8")))
                except (OSError, ValueError):
                    documents.append(None)
            manifest, provenance = documents
        else:
            manifest, provenance = metadata
        if not isinstance(manifest, Mapping) or not isinstance(provenance, Mapping):
            return None
        if manifest.get("schema_version") != MANIFEST_SCHEMA_VERSION:
            return None
        if (
            manifest.get("artifact_key") != artifact_key
            or manifest.get("request_key") != request_key
        ):
            return None
        if manifest.get("request_identity") != request_identity:
            return None
        generated_hash = manifest.get("generated_cpp_sha256")
        plugin_hash = manifest.get("plugin_sha256")
        plugin_validation = manifest.get("plugin_validation")
        if not isinstance(generated_hash, str) or not isinstance(plugin_hash, str):
            return None
        if not isinstance(plugin_validation, Mapping):
            return None
        if plugin_validation.get("status") == "deferred":
            if not allow_deferred or plugin_validation != {"status": "deferred"}:
                return None
        else:
            expected_abi = request_identity.get("engine", {}).get("abi_version")
            if plugin_validation.get("abi_version") != expected_abi:
                return None
            if not _has_required_plugin_symbols(
                plugin_validation.get("required_symbols"), expected_abi
            ):
                return None
        if (
            _json_sha256(
                {
                    "request_identity": request_identity,
                    "generated_cpp_sha256": generated_hash,
                }
            )
            != artifact_key
        ):
            return None
        if not generated_cpp_path.is_file() or not plugin_path.is_file():
            return None
        if _file_sha256(generated_cpp_path) != generated_hash:
            return None
        if _file_sha256(plugin_path) != plugin_hash:
            return None
        if provenance.get("artifact_key") != artifact_key:
            return None
        if provenance.get("request_identity") != request_identity:
            return None
        if (
            request_identity.get("source_kind") == "checked_cpp"
            and provenance.get("generated_cpp_sha256") != generated_hash
        ):
            return None
        if provenance.get("plugin_validation") != plugin_validation:
            return None
        if manifest.get("input_kind_schema") != provenance.get("input_kind_schema"):
            return None
        inputs = manifest.get("inputs", [])
        strategy_params = manifest.get("strategy_params", {})
        if not isinstance(inputs, list) or not isinstance(strategy_params, Mapping):
            return None
        if any(not isinstance(item, Mapping) for item in inputs):
            return None
        return StrategyArtifact(
            artifact_key=artifact_key,
            request_key=request_key,
            plugin_path=plugin_path,
            generated_cpp_path=generated_cpp_path,
            manifest_path=manifest_path,
            provenance_path=provenance_path,
            cache_hit=cache_hit,
            inputs=tuple(dict(item) for item in inputs),
            strategy_params=dict(strategy_params),
        )

    def _compile_and_publish(
        self,
        *,
        artifact_key: str,
        request_key: str,
        request_identity: Mapping[str, Any],
        output_extension: str,
        generated_cpp: str,
        generated_cpp_sha256: str,
        inputs: Sequence[Mapping[str, Any]],
        input_kind_schema: int | None,
        strategy_params: Mapping[str, Any],
        diagnostics: Sequence[TranspileDiagnostic],
        request_feed_inventory: Mapping[str, Any] | None,
        source_name: str,
        compiler: _CompilerIdentity,
        engine: _EngineLayout,
        eigen: _EigenIdentity,
    ) -> StrategyArtifact:
        artifacts_root = self.cache_dir / "artifacts"
        artifacts_root.mkdir(parents=True, exist_ok=True)
        staging = Path(tempfile.mkdtemp(prefix=f".{artifact_key}.", dir=artifacts_root))
        final_dir = artifacts_root / artifact_key
        generated_path = staging / "generated.cpp"
        plugin_path = staging / f"strategy{output_extension}"
        try:
            generated_bytes = generated_cpp.encode("utf-8")
            generated_path.write_bytes(generated_bytes)
            command = self._compile_command(
                compiler=compiler,
                engine=engine,
                eigen=eigen,
                generated_path=generated_path,
                plugin_path=plugin_path,
            )
            try:
                completed = subprocess.run(
                    command,
                    check=False,
                    capture_output=True,
                    text=True,
                    timeout=self.compile_timeout_seconds,
                )
            except (OSError, subprocess.SubprocessError) as error:
                raise ArtifactBuildError(
                    "compile",
                    f"native strategy compiler failed to run: {error}",
                    command=command,
                ) from error
            if completed.returncode != 0 or not plugin_path.is_file():
                raise ArtifactBuildError(
                    "compile",
                    f"native strategy compilation failed with exit code {completed.returncode}",
                    command=command,
                    stdout=completed.stdout,
                    stderr=completed.stderr,
                )

            bound_inventory = None
            if request_feed_inventory is not None:
                try:
                    from pineforge_codegen.request_feed_inventory import (
                        bind_request_feed_inventory,
                    )

                    plugin_hash = _file_sha256(plugin_path)
                    bound_inventory = bind_request_feed_inventory(
                        request_feed_inventory,
                        generated_bytes,
                        plugin_path.read_bytes(),
                    )
                    if (
                        not isinstance(bound_inventory, Mapping)
                        or bound_inventory.get("source_sha256") != generated_cpp_sha256
                        or bound_inventory.get("artifact_sha256") != plugin_hash
                    ):
                        raise ValueError(
                            "bound request_feed_inventory hashes differ from "
                            "generated.cpp or the linked plugin"
                        )
                except Exception as error:
                    raise ArtifactBuildError(
                        "inventory",
                        "cannot bind request_feed_inventory for "
                        f"{plugin_path}: {error}",
                    ) from error

            if self.plugin_load == "deferred":
                plugin_validation = {"status": "deferred"}
            else:
                plugin_validation = self._run_plugin_validator(
                    plugin_path, engine.abi_version
                )

            plugin_hash = _file_sha256(plugin_path)
            if (
                bound_inventory is not None
                and bound_inventory["artifact_sha256"] != plugin_hash
            ):
                raise ArtifactBuildError(
                    "inventory",
                    f"request_feed_inventory binding changed for {plugin_path}",
                )
            created_at = datetime.now(timezone.utc).isoformat()
            manifest = {
                "schema_version": MANIFEST_SCHEMA_VERSION,
                "artifact_key": artifact_key,
                "request_key": request_key,
                "created_at": created_at,
                "source_name": source_name,
                "request_identity": request_identity,
                "generated_cpp_sha256": generated_cpp_sha256,
                "plugin_filename": plugin_path.name,
                "plugin_sha256": plugin_hash,
                "plugin_validation": plugin_validation,
                "inputs": [dict(item) for item in inputs],
                "strategy_params": dict(strategy_params),
                "diagnostics": [item.to_dict() for item in diagnostics],
            }
            provenance = {
                "schema_version": MANIFEST_SCHEMA_VERSION,
                "artifact_key": artifact_key,
                "request_key": request_key,
                "created_at": created_at,
                "source_name": source_name,
                "request_identity": request_identity,
                "generated_cpp_sha256": generated_cpp_sha256,
                "plugin_sha256": plugin_hash,
                "plugin_validation": plugin_validation,
                "compile": request_identity["compile"],
            }
            if bound_inventory is not None:
                manifest["request_feed_inventory"] = bound_inventory
                provenance["request_feed_inventory"] = copy.deepcopy(bound_inventory)
                inventory_temp = staging / ".request_feed_inventory.json.tmp"
                inventory_temp.write_text(
                    _canonical_json(bound_inventory) + "\n",
                    encoding="utf-8",
                )
                os.replace(inventory_temp, staging / "request_feed_inventory.json")
            if input_kind_schema == 1:
                manifest["input_kind_schema"] = 1
                provenance["input_kind_schema"] = 1
            try:
                window_plan = associate_window_plan(engine)
            except (WindowPlanError, OSError):
                window_plan = None
            if window_plan is not None:
                manifest["window_plan"] = window_plan
                provenance["window_plan"] = copy.deepcopy(window_plan)
                require_window_plan_block(manifest, provenance)
            (staging / "manifest.json").write_text(
                _canonical_json(manifest) + "\n", encoding="utf-8"
            )
            (staging / "provenance.json").write_text(
                _canonical_json(provenance) + "\n", encoding="utf-8"
            )

            if final_dir.exists():
                cached = self._load_artifact(
                    artifact_key=artifact_key,
                    request_key=request_key,
                    request_identity=request_identity,
                    output_extension=output_extension,
                    cache_hit=(
                        not self.wrapper_launched
                        and request_identity.get("source_kind") != "checked_cpp"
                    ),
                    allow_deferred=True,
                )
                if cached is not None:
                    if self.plugin_load == "build":
                        return self._validate_built_plugin_locked(cached)
                    return cached
                shutil.rmtree(final_dir)
            os.rename(staging, final_dir)
            staging = Path()
        finally:
            if staging != Path() and staging.exists():
                shutil.rmtree(staging, ignore_errors=True)

        artifact = self._load_artifact(
            artifact_key=artifact_key,
            request_key=request_key,
            request_identity=request_identity,
            output_extension=output_extension,
            cache_hit=False,
            allow_deferred=self.plugin_load == "deferred",
        )
        if artifact is None:
            raise ArtifactBuildError(
                "cache", f"published artifact failed validation: {artifact_key}"
            )
        return artifact

    def _run_plugin_validator(
        self, plugin_path: Path, expected_abi: int
    ) -> dict[str, Any]:
        try:
            plugin_validation = dict(self.plugin_validator(plugin_path, expected_abi))
        except HpoError:
            # A typed failure keeps its own instance, code, origin and arguments;
            # ArtifactBuildError is one such type. Nothing is rebuilt from text.
            raise
        except Exception as error:
            # An untyped exception carries no classification: it stays "validation".
            raise ArtifactBuildError(
                "plugin_validation", f"strategy plugin validation failed: {error}"
            ) from error
        if plugin_validation.get("abi_version") != expected_abi:
            # A supplied validator's result is data it returned, not an observed
            # mismatch: it keeps the stage default "validation". Only the default
            # validator's own ABI step reports "abi".
            raise ArtifactBuildError(
                "plugin_validation",
                "strategy plugin validator did not confirm the expected engine ABI",
            )
        if expected_abi >= _FIRST_TAGGED_ABI and not _has_required_plugin_symbols(
            plugin_validation.get("required_symbols"), expected_abi
        ):
            raise ArtifactBuildError(
                "plugin_validation",
                "strategy plugin validator did not confirm the required tagged symbols",
            )
        return plugin_validation

    def _validate_plugin(
        self, plugin_path: Path, expected_abi: int
    ) -> Mapping[str, Any]:
        try:
            mode = getattr(ctypes, "RTLD_LOCAL", 0)
            library = ctypes.CDLL(str(plugin_path), mode=mode)
        except OSError as error:
            raise ArtifactBuildError(
                "plugin_validation", f"cannot load compiled strategy plugin: {error}"
            ).with_failure("hpo_plugin_invalid", {"reason": "load"}) from error

        actual_abi = _plugin_abi_version(library)
        if actual_abi is None:
            raise ArtifactBuildError(
                "plugin_validation",
                "compiled strategy plugin is missing required symbols: pf_abi_version",
            ).with_failure("hpo_plugin_invalid", {"reason": "symbols"})
        if actual_abi != expected_abi:
            raise ArtifactBuildError(
                "plugin_validation",
                f"strategy plugin ABI {actual_abi} does not match engine ABI {expected_abi}",
            ).with_failure("hpo_plugin_invalid", {"reason": "abi"})
        required = _required_plugin_symbols(expected_abi)
        missing = [name for name in required[1:] if not hasattr(library, name)]
        if missing:
            raise ArtifactBuildError(
                "plugin_validation",
                "compiled strategy plugin is missing required symbols: "
                + ", ".join(missing),
            ).with_failure("hpo_plugin_invalid", {"reason": "symbols"})
        return {
            "abi_version": actual_abi,
            "required_symbols": list(required),
        }

    def _compile_command(
        self,
        *,
        compiler: _CompilerIdentity,
        engine: _EngineLayout,
        eigen: _EigenIdentity,
        generated_path: Path,
        plugin_path: Path,
    ) -> list[str]:
        command = [str(compiler.path), *compiler.compile_flags]
        for include_dir in (*engine.include_dirs, eigen.include_dir):
            command.extend(("-I", str(include_dir)))
        command.append(str(generated_path))
        if platform.system() == "Darwin":
            command.append(f"-Wl,-force_load,{engine.static_library}")
        else:
            command.extend(
                (
                    "-Wl,--whole-archive",
                    str(engine.static_library),
                    "-Wl,--no-whole-archive",
                )
            )
        command.extend(("-o", str(plugin_path)))
        return command

    def _write_request_index(self, request_key: str, artifact_key: str) -> None:
        requests_root = self.cache_dir / "requests"
        requests_root.mkdir(parents=True, exist_ok=True)
        destination = requests_root / f"{request_key}.json"
        payload = {
            "schema_version": CACHE_SCHEMA_VERSION,
            "request_key": request_key,
            "artifact_key": artifact_key,
        }
        fd, temporary_name = tempfile.mkstemp(
            prefix=f".{request_key}.", dir=requests_root
        )
        temporary = Path(temporary_name)
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as handle:
                handle.write(_canonical_json(payload) + "\n")
                handle.flush()
                os.fsync(handle.fileno())
            os.replace(temporary, destination)
        finally:
            temporary.unlink(missing_ok=True)


def build_strategy_artifact(
    pine_source: str,
    *,
    engine_root: str | os.PathLike[str],
    cache_dir: str | os.PathLike[str] | None = None,
    compiler: str | os.PathLike[str] | None = None,
    eigen_include: str | os.PathLike[str] | None = None,
    plugin_load: Literal["build", "deferred"] = "build",
    wrapper_launched: bool = False,
    filename: str = "<input>",
) -> StrategyArtifact:
    """Convenience entry point for a one-off CLI artifact build."""

    builder = ArtifactBuilder(
        engine_root=engine_root,
        cache_dir=cache_dir,
        compiler=compiler,
        eigen_include=eigen_include,
        plugin_load=plugin_load,
        wrapper_launched=wrapper_launched,
    )
    return builder.build(pine_source, filename=filename)


__all__ = [
    "ArtifactBuildError",
    "ArtifactBuilder",
    "CANONICAL_COMPILE_FLAGS",
    "StrategyArtifact",
    "build_strategy_artifact",
]
