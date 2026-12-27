"""Run-wrapper contracts, including an out-of-process RSS regression control.

The two script modes below are fixtures for CI, not a native-engine dependency.
Each memory probe writes its own measurements and exit code to a result file.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import itertools
import json
import os
from pathlib import Path
import random
import select
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from types import SimpleNamespace
from unittest import mock

if __name__ == "__main__":
    # Isolated child interpreters must exercise this checkout, including the mutant.
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "python"))

from pineforge_hpo import cli  # noqa: E402


_MIB = 1024 * 1024
_SCRIPT = Path(__file__).resolve()


def _fixture_paths(*paths: Path, announce: bool = True) -> None:
    """List fixture inputs/outputs before following them; refuse credential paths."""
    forbidden = (
        Path.home() / ".config" / "zsh" / "keys",
        Path.home() / ".ssh",
        Path.home() / ".aws",
        Path.home() / ".codex",
        Path.home() / ".config" / "pineforge",
    )

    def refuse(path: Path) -> None:
        if any(path == root or root in path.parents for root in forbidden) or any(
            part.endswith(".env") for part in path.parts
        ):
            raise ValueError(f"refusing fixture path: {path}")

    resolved = []
    for path in paths:
        refuse(path.absolute())
        path = path.resolve()
        refuse(path)
        resolved.append(path)
    if announce:
        print(
            "fixture files: " + ", ".join(map(str, resolved)),
            file=sys.stderr,
            flush=True,
        )


def _fake_native(arguments: list[str]) -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--payload", default="{}")
    parser.add_argument("--log-lines", type=int, default=0)
    parser.add_argument("--stderr", default="")
    parser.add_argument("--stderr-mib", type=int, default=0)
    parser.add_argument("--last-stderr", default="")
    parser.add_argument("--exit-code", type=int, default=0)
    parser.add_argument("--mib", type=int)
    parser.add_argument("--crash", action="store_true")
    parser.add_argument("--failure-after-trials", action="store_true")
    parser.add_argument("--progress-fd", type=int)
    parser.add_argument("--progress-payload", default='{"trial_id":0}\n')
    parser.add_argument("--trials-file", type=Path)
    parser.add_argument("--trials-out")
    parser.add_argument("--row-space")
    parser.add_argument("--best-k")
    parser.add_argument("--no-improvement-trials")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--expect-output", type=Path)
    parser.add_argument("--expect-arena")
    parser.add_argument("--wait-for", type=Path)
    parser.add_argument("--on-interrupt", choices=("finish", "wait"))
    args = parser.parse_args(arguments)
    _fixture_paths(
        _SCRIPT,
        *([args.trials_file] if args.trials_file else []),
        *([args.output] if args.output else []),
        *([args.expect_output] if args.expect_output else []),
        *([args.wait_for] if args.wait_for else []),
        announce=False,
    )
    if args.crash:
        raise RuntimeError("deliberate native fixture crash")
    if args.expect_arena is not None:
        expected = args.expect_arena.encode("utf-8")
        if os.pread(5, len(expected), 0) != expected:
            raise RuntimeError("native child received the wrong arena descriptor")
    if args.expect_output is not None and args.output != args.expect_output:
        raise RuntimeError("native child did not receive the output path")
    if args.output is not None:
        args.output.write_bytes(b"native result before wrapper metadata")
    if args.progress_fd is not None and not args.on_interrupt:
        os.write(args.progress_fd, args.progress_payload.encode("utf-8"))
    if args.trials_file is not None:
        args.trials_file.write_bytes(b'{"trial_id":0,"status":"ok"}\n')
    if args.on_interrupt:
        signal.signal(signal.SIGINT, signal.default_int_handler)
        try:
            os.write(args.progress_fd, b"ready")
            time.sleep(10)
        except KeyboardInterrupt:
            os.write(args.progress_fd, b"stopping")
            if args.on_interrupt == "finish":
                print('{"stop_reason":"cancelled"}')
                return 2
            time.sleep(10)
        raise RuntimeError("timed out waiting for the search to stop")
    if args.mib is None:
        sys.stdout.buffer.write(args.payload.encode("utf-8"))
    else:
        # Exactly 4096 bytes per row, produced without ever allocating N MiB.
        row = b'{"trial_id":0,"padding":"' + b"x" * 4069 + b'"}'
        assert len(row) == 4096
        sys.stdout.buffer.write(b'{"ok":true,"trials":[')
        for index in range(args.mib * _MIB // len(row)):
            if index:
                sys.stdout.buffer.write(b",")
            sys.stdout.buffer.write(row)
        sys.stdout.buffer.write(b"]")
        if args.failure_after_trials:
            sys.stdout.buffer.write(
                b',"failure":{"origin":"hpo","code":"hpo_output_io_failed",'
                b'"args":{},"exit_code":1}'
            )
        sys.stdout.buffer.write(b"}\n")
    log_line = "[INFO] a bar\n" if args.log_lines else ""
    sys.stderr.write(log_line * args.log_lines + args.stderr)
    for _ in range(args.stderr_mib * 16):
        sys.stderr.write("e" * (64 * 1024))
    if args.wait_for:
        end = time.monotonic() + 20
        while not args.wait_for.exists():
            if time.monotonic() > end:
                raise RuntimeError("nobody has answered the note")
            sys.stderr.write(log_line)
            sys.stderr.flush()
            time.sleep(0.01)
    sys.stderr.write(args.last_stderr)
    return args.exit_code


def _study(root: Path) -> SimpleNamespace:
    return SimpleNamespace(
        spec_path=root / "study.json",
        strategy=SimpleNamespace(id="strategy", dataset_ids=["bars"]),
    )


def _native_command(*arguments: str) -> list[str]:
    _fixture_paths(_SCRIPT)
    return [sys.executable, "-I", str(_SCRIPT), "--fake-native", *arguments]


class _AnsweringReader(io.StringIO):
    """The standard error of a user who answers a note at once; the runner waits for that."""

    def __init__(self, answer: Path) -> None:
        super().__init__()
        self.answer = answer

    def write(self, value: str) -> int:
        if "memory is short" in value:
            self.answer.touch()
        return super().write(value)


class _Ordered(io.StringIO):
    """One of two streams that keep one list of who was written to."""

    def __init__(self, name: str, order: list[str]) -> None:
        super().__init__()
        self.name = name
        self.order = order

    def write(self, value: str) -> int:
        self.order.append(self.name)
        return super().write(value)


def _measure(arguments: list[str]) -> int:
    import resource

    parser = argparse.ArgumentParser()
    parser.add_argument("root", type=Path)
    parser.add_argument("size")
    args = parser.parse_args(arguments)
    _fixture_paths(args.root)
    root = args.root.resolve()
    result_path = root / f"measure-{args.size}.json"
    output_path = root / f"stdout-{args.size}.json"
    error_path = root / f"stderr-{args.size}.txt"
    spool_directory = root / "spools"
    _fixture_paths(_SCRIPT, result_path, output_path, error_path, spool_directory)
    native_args = (
        ["--crash"] if args.size == "crash" else ["--mib", str(int(args.size))]
    )
    result = {"exit_code": 1, "size": args.size}
    try:
        with (
            output_path.open("w", encoding="utf-8") as stdout,
            error_path.open("w", encoding="utf-8") as stderr,
            contextlib.redirect_stdout(stdout),
            contextlib.redirect_stderr(stderr),
            mock.patch.dict(os.environ, {"TMPDIR": str(spool_directory)}),
            mock.patch.object(cli, "load_study_spec", return_value=_study(root)),
            mock.patch.object(
                cli, "prepare_run", return_value=(_native_command(*native_args), {})
            ),
        ):
            result["exit_code"] = cli.main(["run", str(root / "study.json")])
        peak = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
        result["peak_rss_bytes"] = peak if sys.platform == "darwin" else peak * 1024
        result["stdout_bytes"] = output_path.stat().st_size
        result["spools_remaining"] = sorted(
            path.name for path in spool_directory.iterdir()
        )
    except BaseException:
        result["exit_code"] = 1
        raise
    finally:
        result_path.write_text(json.dumps(result), encoding="utf-8")
    return result["exit_code"]


class RunStreamingTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.spools = self.root / "spools"
        self.spools.mkdir()
        self.study = _study(self.root)
        self.artifact = {"plugin": "plugin.so", "cache_hit": False}
        self.output = io.StringIO()
        self.errors = io.StringIO()
        self.enterContext(mock.patch.dict(os.environ, {"TMPDIR": str(self.spools)}))
        self.enterContext(
            mock.patch.object(cli, "load_study_spec", return_value=self.study)
        )
        self.prepare = self.enterContext(mock.patch.object(cli, "prepare_run"))
        self.files = []
        self.spool_directories = []
        self.read_bound = 64 * 1024
        temporary_file = tempfile.TemporaryFile
        test = self

        class CheckedSpool:
            def __init__(self, source) -> None:
                self.source = source
                self.read_calls = 0
                self.bytes_read = 0

            def read(self, size: int = -1) -> bytes:
                test.assertGreater(size, 0, "unbounded result-spool read")
                test.assertLessEqual(size, 64 * 1024)
                test.assertLessEqual(size, test.read_bound)
                data = self.source.read(size)
                self.read_calls += 1
                self.bytes_read += len(data)
                return data

            def __getattr__(self, name):
                return getattr(self.source, name)

        def track_file(*args, **kwargs):
            directory = Path(kwargs["dir"]).resolve()
            self.spool_directories.append(directory)
            source = temporary_file(*args, **kwargs)
            spool = CheckedSpool(source)
            # On Linux, observe the anonymous file's actual directory as well.
            spool.directory = (
                Path(os.readlink(f"/proc/self/fd/{source.fileno()}")).parent
                if sys.platform == "linux"
                else directory
            )
            self.files.append(spool)
            return spool

        self.checked_spool = CheckedSpool
        self.enterContext(
            mock.patch.object(cli.tempfile, "TemporaryFile", side_effect=track_file)
        )

    def _run(self, command: list[str], *arguments: str) -> int:
        if "--trials-file" in arguments:
            _fixture_paths(Path(arguments[arguments.index("--trials-file") + 1]))
        self.prepare.return_value = (command, self.artifact)
        with (
            contextlib.redirect_stdout(self.output),
            contextlib.redirect_stderr(self.errors),
        ):
            return cli._run(
                cli._parser().parse_args(["run", str(self.study.spec_path), *arguments])
            )

    def _run_payload(
        self, payload: bytes, *arguments: str, returncode: int = 0, stderr: str = ""
    ) -> int:
        def complete(command, stdout, inherited_fds, *, chunk_bytes, diagnostic_bytes):
            stdout.write(payload)
            return subprocess.CompletedProcess(command, returncode, stderr=stderr)

        with mock.patch.object(cli, "_run_native", side_effect=complete):
            return self._run(["native"], *arguments)

    def _assert_clean(self) -> None:
        self.assertEqual(list(self.spools.iterdir()), [])
        self.assertTrue(all(source.closed for source in self.files))

    def test_a_trial_is_not_taken_apart(self) -> None:
        # Looking at each name and number alone cost 27 seconds for 10,000 trials.
        result = {
            "completion_order": list(range(2048)),
            "trials": [
                {
                    "trial_id": index,
                    "status": "ok",
                    "parameters": {"Length": 21, "長度": index / 8},
                    "metrics": {"all": {"net_profit": 12.5, "trades": 3}},
                    "warnings": [],
                }
                for index in range(2048)
            ],
        }
        calls = []

        def counted(name):
            plain = getattr(cli._ResultJson, name)

            def call(reader, *arguments):
                calls.append(name)
                return plain(reader, *arguments)

            return mock.patch.object(cli._ResultJson, name, call)

        with counted("members"), counted("scalar"), counted("string_chunks"):
            payload = json.dumps(result, ensure_ascii=False).encode("utf-8")
            self.assertEqual(self._run_payload(payload), 0)
        self.assertLess(len(calls), 20)
        printed = json.loads(self.output.getvalue())
        self.assertEqual({name: printed[name] for name in result}, result)
        self._assert_clean()

    def test_every_result_is_printed_as_json_dumps_prints_it(self) -> None:
        draw = random.Random(20261226)
        gaps = ("", "", " ", "\n", "\t \r\n")
        numbers = ("0", "-0", "-0.0", "7", "12.5", "1e-7", "-1E+20", "9" * 40)
        words = ("true", "false", "null")
        parts = (
            "Length",
            "長度",
            "🚀",
            "\\ud83d\\ude80",
            "\\ud83d",
            'é\\n\\"',
            "\x7f\u2028",
        )
        all_bounds = (
            (2, 64),
            (7, 64),
            (64, 50),
            (500, 64),
            (500, 9999),
            (65536, 65536),
        )

        def text(*lengths: int) -> str:
            many = draw.choice(lengths)
            return '"' + "".join(draw.choice(parts) for _ in range(many)) + '"'

        def value(depth: int) -> str:
            kind = draw.randrange(6 if depth else 4)
            if kind < 3:
                return draw.choice(numbers + words)
            if kind == 3:
                return text(0, 1, 2, 30)
            items = [value(depth - 1) for _ in range(draw.choice((0, 1, 2, 3, 12)))]
            if kind == 5:
                items = [
                    text(0, 1, 2) + draw.choice(gaps) + ":" + draw.choice(gaps) + item
                    for item in items
                ]
            comma = draw.choice(gaps) + "," + draw.choice(gaps)
            inside = draw.choice(gaps) + comma.join(items) + draw.choice(gaps)
            return "{" + inside + "}" if kind == 5 else "[" + inside + "]"

        def printed(raw: bytes, chunk_bytes: int, diagnostic_bytes: int) -> bytes:
            output = io.BytesIO()
            reader = cli._ResultJson(
                io.BytesIO(raw),
                chunk_bytes=chunk_bytes,
                diagnostic_bytes=diagnostic_bytes,
            )
            reader.render(output)
            reader.finish()
            return output.getvalue()

        # Every place at which the end of the buffer can cut a number off.
        document = '[12.5,-1.25e-07,0,[3.75E+20],{"a":-0.5e1,"b":[10,2.5]},"é",1e2]'
        for chunk_bytes in range(2, len(document) + 2):
            with self.subTest(chunk_bytes=chunk_bytes):
                self.assertEqual(
                    printed(document.encode("utf-8"), chunk_bytes, 9999),
                    json.dumps(json.loads(document), indent=2).encode("ascii"),
                )

        for number in range(60):
            document = "[" + value(3) + "," + value(3) + ', {"a": ' + value(3) + "}]"
            raw = document.encode("utf-8")
            expected = json.dumps(
                json.loads(document), indent=2, sort_keys=True, allow_nan=False
            ).encode("ascii")
            cut = raw[: draw.randrange(len(raw))]
            for bounds in all_bounds:
                with self.subTest(number=number, bounds=bounds, document=document):
                    self.assertEqual(printed(raw, *bounds), expected)
                    with self.assertRaises(ValueError):
                        printed(cut, *bounds)

    def test_result_spool_reads_stay_within_four_times_its_size(self) -> None:
        result = {
            "ok": True,
            "trials": [
                {
                    "trial_id": index,
                    "status": "ok",
                    "parameters": {"Length": 21, "Threshold": 0.25},
                    "metrics": {"net_profit": 12.5, "max_drawdown": 3.0},
                    "objective": 12.5,
                    "duration_ms": 2,
                }
                for index in range(2048)
            ],
        }
        payload = json.dumps(result, separators=(",", ":")).encode("utf-8")
        self.assertEqual(self._run_payload(payload), 0)
        raw = self.files[0]
        self.assertGreater(raw.read_calls, 0)
        self.assertGreaterEqual(raw.bytes_read, len(payload))
        self.assertLessEqual(
            raw.bytes_read,
            4 * len(payload),
            f"{raw.read_calls} reads for {len(payload)} result bytes",
        )
        result.update(
            study=str(self.study.spec_path),
            strategy_id="strategy",
            dataset_id="bars",
            artifact=self.artifact,
        )
        self.assertEqual(
            self.output.getvalue(),
            json.dumps(result, indent=2, sort_keys=True, allow_nan=False) + "\n",
        )
        self._assert_clean()

    def test_success_and_no_feasible_exit_preserve_formatted_stdout_bytes(self) -> None:
        # Include escapes, surrogate pairs, exponents, duplicate keys, and values
        # crossing a 64 KiB read boundary, plus raw DEL, U+2028, and a four-byte
        # character in a key and value. Compare the previous serializer's bytes.
        payload = (
            '{"z":-0.0,"a":1e-6,"trials":[{"z":"é\\\\\\"\\n",'
            '"a":"\\ud83d\\ude80","padding":"'
            + "x"
            * (64 * 1024 - 11)
            + '"}],"warm_start_trials":[{"trial_id":7}],'
            '"completion_order":[3,1,2],"completed_before":[0,1,1],'
            '"nested":{"z":[],"a":[{},[],true,null]},'
            '"unicode\x7f\u2028🚀":"\x7f\u2028🚀",'
            '"duplicate":0,"duplicate":1,"artifact":"replaced","ok":true}'
        )
        expected = json.loads(payload)
        expected.update(
            study=str(self.study.spec_path),
            strategy_id="strategy",
            dataset_id="bars",
            artifact=self.artifact,
        )
        expected_bytes = (
            json.dumps(
                expected, indent=2, sort_keys=True, ensure_ascii=True, allow_nan=False
            )
            + "\n"
        ).encode("utf-8")
        for code in (0, 2):
            with self.subTest(code=code):
                destination = self.root / f"result-{code}.json"
                binary_stdout = io.BytesIO()
                text_stdout = io.TextIOWrapper(binary_stdout, encoding="utf-8")
                self.prepare.return_value = (
                    _native_command("--payload", payload, "--exit-code", str(code)),
                    self.artifact,
                )
                with (
                    contextlib.redirect_stdout(text_stdout),
                    contextlib.redirect_stderr(self.errors),
                ):
                    returned = cli._run(
                        cli._parser().parse_args(
                            [
                                "run",
                                str(self.study.spec_path),
                                "--output",
                                str(destination),
                            ]
                        )
                    )
                text_stdout.flush()
                self.assertEqual(returned, code)
                self.assertEqual(binary_stdout.getvalue(), expected_bytes)
                self.assertEqual(destination.read_bytes(), expected_bytes)
                text_stdout.detach()
                self._assert_clean()

    def test_result_chunk_sizes_preserve_oracle_bytes_and_bound_every_copy(
        self,
    ) -> None:
        payload = (
            '{"z":-0.0,"a":1e-6,"trials":[{"z":"é\\\\\\"\\n",'
            '"a":"\\ud83d\\ude80","padding":"'
            + "x"
            * (64 * 1024 + 7)
            + '"}],"nested":{"z":[],"a":[{},[],true,false,null]},'
            '"unicode\x7f\u2028🚀":"\x7f\u2028🚀",'
            '"duplicate":0,"duplicate":1,"artifact":"replaced","ok":true}'
        )
        expected = json.loads(payload)
        expected.update(
            study=str(self.study.spec_path),
            strategy_id="strategy",
            dataset_id="bars",
            artifact=self.artifact,
        )
        expected_bytes = (
            json.dumps(expected, indent=2, sort_keys=True, allow_nan=False) + "\n"
        ).encode("utf-8")
        popen = subprocess.Popen
        drains = []

        def launch(*args, **kwargs):
            process = popen(*args, **kwargs)
            drains.append(
                self.enterContext(
                    mock.patch.object(process.stderr, "read", wraps=process.stderr.read)
                )
            )
            return process

        for chunk_bytes in (2, 3, 7, 64, 4096, 65536):
            for binary in (False, True):
                with self.subTest(chunk_bytes=chunk_bytes, binary=binary):
                    self.read_bound = chunk_bytes
                    destination = self.root / f"chunk-{chunk_bytes}-{binary}.json"
                    binary_stdout = io.BytesIO()
                    stdout = (
                        io.TextIOWrapper(binary_stdout, encoding="utf-8")
                        if binary
                        else io.StringIO()
                    )
                    self.prepare.return_value = (
                        _native_command("--payload", payload, "--stderr", "é🚀\n"),
                        self.artifact,
                    )
                    with (
                        mock.patch.object(cli.subprocess, "Popen", side_effect=launch),
                        contextlib.redirect_stdout(stdout),
                        contextlib.redirect_stderr(self.errors),
                    ):
                        returned = cli.main(
                            [
                                "run",
                                str(self.study.spec_path),
                                "--result-chunk-bytes",
                                str(chunk_bytes),
                                "--output",
                                str(destination),
                            ]
                        )
                    stdout.flush()
                    printed = (
                        binary_stdout.getvalue()
                        if binary
                        else stdout.getvalue().encode("utf-8")
                    )
                    self.assertEqual(returned, 0)
                    self.assertEqual(printed, expected_bytes)
                    self.assertEqual(destination.read_bytes(), expected_bytes)
                    self.assertTrue(drains[-1].call_args_list)
                    for call in drains[-1].call_args_list:
                        self.assertEqual(call.args, (chunk_bytes,))
                    if binary:
                        stdout.detach()
                    self._assert_clean()

    def test_diagnostic_bound_controls_failure_args_and_stderr_prefix(self) -> None:
        self.read_bound = 7
        failure_args = {"detail": "é🚀" * 64}
        payload = json.dumps(
            {
                "failure": {
                    "origin": "engine",
                    "code": "engine_rejected",
                    "args": failure_args,
                }
            }
        )
        stderr = "é" * 96
        for diagnostic_bytes in (64, None):
            with self.subTest(diagnostic_bytes=diagnostic_bytes):
                self.output = io.StringIO()
                self.errors = io.StringIO()
                self.prepare.return_value = (
                    _native_command(
                        "--payload", payload, "--stderr", stderr, "--exit-code", "1"
                    ),
                    self.artifact,
                )
                arguments = [
                    "run",
                    str(self.study.spec_path),
                    "--result-chunk-bytes",
                    "7",
                ]
                if diagnostic_bytes is not None:
                    arguments.extend(("--diagnostic-bytes", str(diagnostic_bytes)))
                with (
                    contextlib.redirect_stdout(self.output),
                    contextlib.redirect_stderr(self.errors),
                ):
                    returned = cli.main(arguments)
                self.assertEqual(returned, 1)
                self.assertEqual(
                    json.loads(self.output.getvalue())["failure"],
                    {
                        "origin": "engine",
                        "code": "engine_rejected",
                        "args": None if diagnostic_bytes else failure_args,
                        "exit_code": 1,
                    },
                )
                detail = (
                    "é" * 32 + "\n[native stderr truncated]"
                    if diagnostic_bytes
                    else stderr
                )
                self.assertEqual(
                    self.errors.getvalue(),
                    f"pineforge-hpo: native runner failed with exit 1: {detail}\n",
                )
                self._assert_clean()

    def test_diagnostic_minimum_bounds_stdout_fallback(self) -> None:
        self.read_bound = 2
        with self.assertRaises(cli.CliError) as caught:
            self._run(
                _native_command("--payload", "xyz", "--exit-code", "1"),
                "--diagnostic-bytes",
                "1",
                "--result-chunk-bytes",
                "2",
            )
        self.assertEqual(caught.exception.code, "hpo_unclassified_error")
        self.assertEqual(str(caught.exception), "native runner failed with exit 1: x")
        self._assert_clean()

    def test_diagnostic_bound_controls_json_scalar_tokens(self) -> None:
        payload = b'{"n":' + b"7" * 65 + b"}"
        with self.assertRaises(cli.CliError) as caught:
            self._run_payload(payload, "--diagnostic-bytes", "64")
        self.assertEqual(caught.exception.code, "hpo_plugin_invalid")
        self.assertEqual(caught.exception.failure_args, {"reason": "validation"})
        self.assertIn("Oversized native JSON scalar", str(caught.exception))
        self.assertEqual(self.output.getvalue(), "")
        self.assertEqual(self._run_payload(payload), 0)
        expected = {
            "n": int("7" * 65),
            "study": str(self.study.spec_path),
            "strategy_id": "strategy",
            "dataset_id": "bars",
            "artifact": self.artifact,
        }
        self.assertEqual(
            self.output.getvalue(),
            json.dumps(expected, indent=2, sort_keys=True, allow_nan=False) + "\n",
        )
        self._assert_clean()

    def test_invalid_byte_bounds_fail_before_native_or_spool_creation(self) -> None:
        for option, minimum, invalid_values in (
            (
                "--result-chunk-bytes",
                2,
                ("0", "-1", "1", "abc", "1.5", "", str(sys.maxsize + 1)),
            ),
            (
                "--diagnostic-bytes",
                1,
                ("0", "-1", "abc", "1.5", "", str(sys.maxsize + 1)),
            ),
        ):
            for value in invalid_values:
                with self.subTest(option=option, value=value):
                    self.output = io.StringIO()
                    self.errors = io.StringIO()
                    with (
                        mock.patch.object(cli, "_run_native") as native,
                        contextlib.redirect_stdout(self.output),
                        contextlib.redirect_stderr(self.errors),
                    ):
                        returned = cli.main(
                            ["run", str(self.study.spec_path), option, value]
                        )
                    self.assertEqual(returned, 1)
                    self.assertEqual(
                        json.loads(self.output.getvalue())["failure"],
                        {
                            "origin": "hpo",
                            "code": "hpo_cli_usage",
                            "args": {},
                            "exit_code": 1,
                        },
                    )
                    self.assertEqual(
                        self.errors.getvalue(),
                        f"pineforge-hpo: {option} must be an integer "
                        f"of at least {minimum} and at most {sys.maxsize}\n",
                    )
                    native.assert_not_called()
                    self.prepare.assert_not_called()
                    self.assertEqual(self.files, [])
                    self._assert_clean()

    def test_byte_bounds_accept_platform_read_size_limit(self) -> None:
        for option, minimum in (
            ("--result-chunk-bytes", 2),
            ("--diagnostic-bytes", 1),
        ):
            with self.subTest(option=option):
                self.assertEqual(
                    cli._run_byte_bound(str(sys.maxsize), option, minimum),
                    sys.maxsize,
                )

    def test_warm_start_and_space_exhausted_print_stderr_before_raw_stdout(
        self,
    ) -> None:
        class OrderedOutput(io.StringIO):
            def __init__(self, name: str, events: list[tuple[str, str]]) -> None:
                super().__init__()
                self.name, self.events = name, events

            def write(self, value: str) -> int:
                self.events.append((self.name, value))
                return super().write(value)

        for code in (4, 5):
            with self.subTest(code=code):
                events: list[tuple[str, str]] = []
                self.output = OrderedOutput("stdout", events)
                self.errors = OrderedOutput("stderr", events)
                payload = '{"failure":{"code":"native_refusal"},"note":"é"}\n'
                self.assertEqual(
                    self._run(
                        _native_command(
                            "--payload",
                            payload,
                            "--stderr",
                            "  native diagnostic \n",
                            "--exit-code",
                            str(code),
                        )
                    ),
                    code,
                )
                self.assertEqual(self.output.getvalue(), payload)
                self.assertEqual(self.errors.getvalue(), "native diagnostic\n")
                stdout_events = [
                    index
                    for index, (stream, text) in enumerate(events)
                    if stream == "stdout" and text
                ]
                stderr_events = [
                    index
                    for index, (stream, text) in enumerate(events)
                    if stream == "stderr" and text
                ]
                self.assertTrue(stdout_events, "no non-empty stdout event")
                self.assertTrue(stderr_events, "no non-empty stderr event")
                self.assertLess(stderr_events[0], stdout_events[0])
                self._assert_clean()

    def test_warm_start_and_space_exhausted_do_not_publish_blank_stdout(self) -> None:
        destination = self.root / "refused-result.json"
        for code in (4, 5):
            for payload in (b"", b" \t\r\n"):
                with self.subTest(code=code, payload=payload):
                    self.output = io.StringIO()
                    self.errors = io.StringIO()
                    self.assertEqual(
                        self._run_payload(
                            payload, "--output", str(destination), returncode=code
                        ),
                        code,
                    )
                    self.assertEqual(self.output.getvalue(), "")
                    self.assertEqual(self.errors.getvalue(), "\n")
                    self.assertFalse(destination.exists())
                    self._assert_clean()

    def test_failure_after_large_trial_array_keeps_classification(self) -> None:
        command = _native_command(
            "--mib",
            "8",
            "--failure-after-trials",
            "--exit-code",
            "1",
        )
        with self.assertRaises(cli.CliError) as caught:
            self._run(command)
        self.assertEqual(caught.exception.code, "hpo_output_io_failed")
        self.assertEqual(caught.exception.origin, "hpo")
        self.assertEqual(caught.exception.failure_args, {})
        self.assertEqual(self.output.getvalue(), "")
        self._assert_clean()

    def test_other_native_exits_keep_distinct_failure_metadata(self) -> None:
        failure = {
            "origin": "engine",
            "code": "engine_rejected",
            "args": {"input": "Length"},
        }
        payload = (
            b'{"trials":[{"padding":"'
            + b"x" * (8 * _MIB)
            + b'"}],"failure":'
            + json.dumps(failure).encode("utf-8")
            + b"}"
        )
        for code in (1, 3, -9, 17):
            with self.subTest(code=code):
                with self.assertRaises(cli.CliError) as caught:
                    self._run_payload(payload, returncode=code)
                self.assertEqual(caught.exception.code, "engine_rejected")
                self.assertEqual(caught.exception.origin, "engine")
                self.assertEqual(caught.exception.failure_args, {"input": "Length"})
                self.assertIn(
                    f"native runner failed with exit {code}:", str(caught.exception)
                )
                self.assertEqual(self.output.getvalue(), "")
                self._assert_clean()

    def test_search_that_the_system_ended_says_what_helps(self) -> None:
        ended = (
            "the system ended the search, most often because memory ran out. Use fewer "
            "workers; with --trials-file the finished trials are kept."
        )
        for number, said, detail in (
            (9, "", ended),
            (9, "bad plugin", "bad plugin"),
            (15, "", "no diagnostics"),
        ):
            with self.subTest(number=number, said=said):
                self.output = io.StringIO()
                self.errors = io.StringIO()
                self.prepare.return_value = (
                    ["sh", "-c", f"printf '{said}' >&2; kill -{number} $$"],
                    self.artifact,
                )
                with (
                    contextlib.redirect_stdout(self.output),
                    contextlib.redirect_stderr(self.errors),
                ):
                    returned = cli.main(["run", str(self.study.spec_path)])
                self.assertEqual(returned, 1)
                self.assertEqual(
                    self.errors.getvalue(),
                    "pineforge-hpo: native runner failed with exit "
                    f"-{number}: {detail}\n",
                )
                self._assert_clean()

    def test_second_interrupt_does_not_report_a_memory_shortage(self) -> None:
        previous = signal.signal(signal.SIGINT, signal.default_int_handler)
        self.addCleanup(signal.signal, signal.SIGINT, previous)
        self.enterContext(mock.patch.object(cli, "_ONE_STOP_SECONDS", 0))
        start = cli._native_process

        def hear(expected: bytes) -> None:
            self.assertTrue(select.select([reader], [], [], 10)[0], expected)
            self.assertEqual(os.read(reader, 32), expected)

        @contextlib.contextmanager
        def interrupt(command, **options):
            with start(command, **options) as process:
                handle = signal.getsignal(signal.SIGINT)
                self.assertIsNot(handle, signal.default_int_handler)
                hear(b"ready")
                handle(signal.SIGINT, None)
                hear(b"stopping")
                if ending in ("external", "late"):
                    process.send_signal(signal.SIGKILL)
                    if ending == "late":
                        process.wait(timeout=10)
                if ending in ("second", "late"):
                    handle(signal.SIGINT, None)
                yield process

        self.enterContext(mock.patch.object(cli, "_native_process", interrupt))
        for ending in ("finish", "external", "late", "second"):
            with self.subTest(ending=ending):
                reader, writer = os.pipe()
                self.addCleanup(os.close, reader)
                self.addCleanup(os.close, writer)
                trials = self.root / f"{ending}.jsonl"
                command = _native_command(
                    "--on-interrupt", "finish" if ending == "finish" else "wait"
                )
                options = ("--progress-fd", str(writer), "--trials-file", str(trials))
                self.output = io.StringIO()
                if ending == "finish":
                    self.assertEqual(self._run(command, *options), 2)
                    result = json.loads(self.output.getvalue())
                    self.assertEqual(result["stop_reason"], "cancelled")
                    self._assert_clean()
                    continue
                with self.assertRaises(cli.CliError) as caught:
                    self._run(
                        command, *options, "--study-dir", str(self.root / "study")
                    )
                self.assertEqual(trials.read_bytes(), b'{"trial_id":0,"status":"ok"}\n')
                self._assert_clean()
                self.assertEqual(self.output.getvalue(), "")
                detail = str(caught.exception)
                self.assertIn("exit -9", detail)
                self.assertIn("--trials-file", detail)
                self.assertIn("finished trials", detail)
                self.assertIn("--study-dir", detail)
                self.assertIn("committed", detail)
                if ending in ("external", "late"):
                    self.assertIn("memory ran out", detail)
                    self.assertNotIn("second", detail)
                else:
                    self.assertNotIn("memory", detail)
                    self.assertNotIn("fewer workers", detail)
                    self.assertIn("second", detail)
                    self.assertIn("no result", detail)

    def test_study_that_a_trial_ended_publishes_its_result_with_exit_three(
        self,
    ) -> None:
        for stop_reason in ("trial_failed", "trial_timeout"):
            with self.subTest(stop_reason=stop_reason):
                self.output = io.StringIO()
                self.errors = io.StringIO()
                document = {
                    "ok": False,
                    "stop_reason": stop_reason,
                    "trials": [{"trial_id": 0, "failure": {"code": "engine_rejected"}}],
                }
                destination = self.root / f"{stop_reason}.json"
                self.assertEqual(
                    self._run_payload(
                        json.dumps(document).encode("utf-8"),
                        "--output",
                        str(destination),
                        returncode=3,
                    ),
                    3,
                )
                published = json.loads(destination.read_text(encoding="utf-8"))
                self.assertEqual(json.loads(self.output.getvalue()), published)
                self.assertEqual(published["artifact"], self.artifact)
                self.assertEqual({name: published[name] for name in document}, document)
                self._assert_clean()

    def test_lines_of_the_native_runner_follow_a_published_result(self) -> None:
        document = {
            "ok": True,
            "stop_reason": "trial_budget_reached",
            "trials": [],
            "trials_out_of_room": 1,
            "out_of_room_trial_ids": [2],
        }
        line = "pineforge-hpo-native: 1 of 8 trials ended because memory ran out\n"
        self.assertEqual(
            self._run_payload(
                json.dumps(document).encode("utf-8"),
                returncode=3,
                stderr="a warning of the strategy library\n" + line,
            ),
            3,
        )
        published = json.loads(self.output.getvalue())
        self.assertEqual({name: published[name] for name in document}, document)
        self.assertEqual(self.errors.getvalue(), line)
        self._assert_clean()

    def test_resume_advice_names_the_result_written_by_python(self) -> None:
        report = self.root / "my search.json"
        payload = {
            "ok": True,
            "stop_reason": "deadline",
            "trials_completed": 1,
            "trials": [{"trial_id": 0, "objective": 2.5}],
        }
        line = (
            "pineforge-hpo-native: Search stopped: the search reached its time limit. "
            "Completed 1 of 3 trials. Best so far: trial 0, score 2.5. "
            "If you saved the result, run again with --warm-start FILE "
            "--max-trials 2 to skip settings already tried.\n"
        )
        self.assertEqual(
            self._run_payload(
                json.dumps(payload).encode(), "--output", str(report), stderr=line
            ),
            0,
        )
        self.assertEqual(json.loads(report.read_bytes())["trials"], payload["trials"])
        self.assertEqual(
            self.errors.getvalue(),
            line.replace(
                "If you saved the result, run again with --warm-start FILE",
                f"Run again with --warm-start '{report}'",
            ),
        )
        self.errors = io.StringIO()
        short = self.root / "short.json"
        payload["trials"] = []
        note = (
            "pineforge-hpo-native: Search stopped: the search reached its time limit. "
        )
        note += "To keep a resumable result, rerun with --trials-out all and --output FILE.\n"
        self.assertEqual(
            self._run_payload(
                json.dumps(payload).encode(),
                "--output",
                str(short),
                "--trials-out",
                "none",
                stderr=note,
            ),
            0,
        )
        self.assertEqual(json.loads(short.read_bytes())["trials"], [])
        self.assertEqual(self.errors.getvalue(), note)
        self._assert_clean()

    def test_closing_stdout_does_not_hide_the_final_warning_count(self) -> None:
        warning = "pineforge-hpo-native: warning: a_code: Read this.\n"
        tally = "pineforge-hpo-native: the best trial ran with a_code\n"
        self.prepare.return_value = (
            _native_command("--stderr", warning, "--last-stderr", tally),
            self.artifact,
        )
        reader, writer = os.pipe()
        os.close(reader)
        with (
            io.TextIOWrapper(os.fdopen(writer, "wb", buffering=0)) as output,
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(self.errors),
        ):
            returned = cli.main(["run", str(self.study.spec_path)])
        self.assertEqual(returned, 1)
        diagnostics = self.errors.getvalue()
        self.assertEqual(diagnostics.count(warning), 1)
        self.assertEqual(diagnostics.count(tally), 1)
        self.assertLess(diagnostics.index(warning), diagnostics.index(tally))
        self._assert_clean()

    def test_a_warning_stands_ahead_of_the_result(self) -> None:
        # One of them can say that its figures are wrong. A short search ends before it
        # is passed on as a note.
        warning = "pineforge-hpo-native: warning: a_code: Read this.\n"
        tally = "pineforge-hpo-native: the best trial ran with a_code\n"
        said = "a line of the strategy library\n" + warning + tally
        payload = b'{"best_value":1,"stop_reason":"trial_budget_reached"}'
        order: list[str] = []
        self.output, self.errors = _Ordered("result", order), _Ordered("screen", order)
        self.assertEqual(self._run_payload(payload, stderr=said), 0)
        self.assertEqual(self.errors.getvalue(), warning + tally)
        self.assertEqual(
            [name for name, _ in itertools.groupby(order)],
            ["screen", "result", "screen"],
        )
        self._assert_clean()

        # Where nobody reads standard error any more, the result comes all the same.
        class Gone(io.StringIO):
            def write(self, value: str) -> int:
                raise BrokenPipeError

        self.output, self.errors = io.StringIO(), Gone()
        self.assertEqual(self._run_payload(payload, stderr=said), 0)
        self.assertEqual(json.loads(self.output.getvalue())["best_value"], 1)

    def test_what_has_to_be_read_first_stands_on_top(self) -> None:
        destination = self.root / "result.json"
        payload = b'{"best_value":1,"read_first":["a word"],"schema_version":1}'
        self.assertEqual(self._run_payload(payload, "--output", str(destination)), 0)
        text = self.output.getvalue()
        self.assertEqual(destination.read_text(encoding="utf-8"), text)
        names = list(json.loads(text))
        self.assertEqual(names[0], "read_first")
        self.assertEqual(names[1:], sorted(names[1:]))
        self._assert_clean()

    def test_a_note_of_the_native_runner_arrives_while_the_search_goes_on(self) -> None:
        answer = self.root / "answer"
        note = "pineforge-hpo-native: memory is short\n"
        said = "a warning of the strategy library\n" + note + "another one"
        runner = ("--stderr", said, "--wait-for", str(answer))
        self.errors = _AnsweringReader(answer)
        self.assertEqual(self._run(_native_command(*runner)), 0)
        self.assertEqual(self.errors.getvalue(), note)  # once
        self._assert_clean()
        # A failure keeps the whole text, whatever the user has read already.
        answer.unlink()
        self.errors = _AnsweringReader(answer)
        with self.assertRaises(cli.CliError) as caught:
            self._run(_native_command(*runner, "--exit-code", "1"))
        self.assertIn(said, str(caught.exception))
        self.assertEqual(self.errors.getvalue(), note)
        # Where nobody reads standard error any more, the search goes on.
        answer.unlink()

        class Gone(_AnsweringReader):
            def write(self, value: str) -> int:
                super().write(value)
                raise BrokenPipeError

        self.errors = Gone(answer)
        self.output = io.StringIO()
        self.assertEqual(self._run(_native_command(*runner)), 0)
        self.assertEqual(json.loads(self.output.getvalue())["strategy_id"], "strategy")

    def test_no_line_of_the_native_runner_is_lost_in_the_log_of_a_script(self) -> None:
        # The log is longer than what is kept of it, has begun a line when the runner writes its
        # own, and goes on without a pause until the user has read that.
        answer = self.root / "answer"
        note = "pineforge-hpo-native: memory is short\n"
        last = "pineforge-hpo-native: 1 of 8 trials ended because memory ran out\n"
        runner = _native_command(
            *("--log-lines", "6000", "--stderr", "[INFO] " + note),
            *("--wait-for", str(answer), "--last-stderr", last),
        )
        self.errors = _AnsweringReader(answer)
        self.assertEqual(self._run(runner), 0)
        self.assertEqual(self.errors.getvalue(), note + last)
        self._assert_clean()
        # A failure has the first part of the log and all that the runner has said.
        answer.unlink()
        self.errors = _AnsweringReader(answer)
        with self.assertRaises(cli.CliError) as caught:
            self._run([*runner, "--exit-code", "1"])
        self.assertEqual(self.errors.getvalue(), note)
        said = str(caught.exception)
        self.assertIn("exit 1: [INFO] a bar\n[INFO] a bar\n", said)
        end = "\n[native stderr truncated]\n" + note + last.rstrip()
        self.assertEqual(said[-len(end) :], end)
        self.assertLess(len(said), 64 * 1024 + 256)

    def test_lines_of_the_native_runner_are_found_wherever_a_read_ends(self) -> None:
        draw = random.Random(20261226)
        texts = ("[INFO] ", "a bar\n", "é🚀" * 9, "pineforge-hpo-native", "\n")
        for number in range(200):
            said = ""
            notes = []
            for _ in range(draw.randrange(24)):
                if len(notes) < 6 and draw.random() < 0.25:
                    notes.append(f"pineforge-hpo-native: note {len(notes)}\n")
                    said += notes[-1]
                else:
                    said += draw.choice(texts)
            raw = said.encode("utf-8")
            bound = draw.choice((200, 500, 5000))
            kept = set()
            for size in (1, 2, 21, 22, 23, 100, 5000):
                words = cli._NativeWords(bound)
                for start in range(0, len(raw), size):
                    words.add(raw[start : start + size])
                words.end()
                kept.add(cli._decoded(words.everything))
            with self.subTest(number=number, bound=bound, said=said):
                self.assertEqual(len(kept), 1)
                lines = kept.pop().split("\n")
                own = [
                    line for line in lines if line.startswith("pineforge-hpo-native: ")
                ]
                self.assertEqual(own, [note.rstrip() for note in notes])

    def test_exit_three_without_a_study_result_stays_an_error(self) -> None:
        result = '"ok":true,"stop_reason":"trial_timeout","trials":[]'
        destination = self.root / "refused.json"
        for payload, code in (
            (
                "{" + result + ',"failure":{"origin":"hpo",'
                '"code":"hpo_output_io_failed","args":{}}}',
                "hpo_output_io_failed",
            ),
            ('{"ok":true,"trials":[]}', "hpo_unclassified_error"),
            ("{" + result, "hpo_unclassified_error"),
            ("{" + result + "} trailing", "hpo_unclassified_error"),
            ("[]", "hpo_unclassified_error"),
            ("", "hpo_unclassified_error"),
        ):
            with self.subTest(payload=payload):
                with self.assertRaises(cli.CliError) as caught:
                    self._run_payload(
                        payload.encode("utf-8"),
                        "--output",
                        str(destination),
                        returncode=3,
                    )
                self.assertEqual(caught.exception.code, code)
                self.assertIn(
                    "native runner failed with exit 3:", str(caught.exception)
                )
                self.assertEqual(self.output.getvalue(), "")
                self.assertFalse(destination.exists())
                self._assert_clean()
        for code in (1, 17):
            with self.subTest(returncode=code):
                with self.assertRaises(cli.CliError):
                    self._run_payload(
                        ("{" + result + "}").encode("utf-8"), returncode=code
                    )
                self.assertEqual(self.output.getvalue(), "")
                self._assert_clean()

    def test_classified_failure_and_invalid_metadata_cleanup(self) -> None:
        for origin, code, failure_args, expected in (
            ("engine", "engine_rejected", {"input": "Length"}, "engine_rejected"),
            ("hpo", "hpo_output_io_failed", {"reason": []}, "hpo_output_io_failed"),
            ("invalid", "bad", {}, "hpo_unclassified_error"),
        ):
            with self.subTest(origin=origin):
                payload = json.dumps(
                    {"failure": {"origin": origin, "code": code, "args": failure_args}}
                )
                command = _native_command("--payload", payload, "--exit-code", "1")
                with self.assertRaises(cli.CliError) as caught:
                    self._run(command)
                self.assertEqual(caught.exception.code, expected)
                if failure_args == {"reason": []}:
                    self.assertIsNone(caught.exception.failure_args)
                self._assert_clean()

    def test_oversized_failure_args_keep_the_code_with_bounded_reads(self) -> None:
        payload = json.dumps(
            {
                "failure": {
                    "origin": "engine",
                    "code": "engine_rejected",
                    "args": {"detail": "x" * (70 * 1024)},
                }
            }
        )
        with self.assertRaises(cli.CliError) as caught:
            self._run(_native_command("--payload", payload, "--exit-code", "1"))
        self.assertEqual(caught.exception.code, "engine_rejected")
        self.assertEqual(caught.exception.origin, "engine")
        self.assertIsNone(caught.exception.failure_args)
        self._assert_clean()

    def test_stderr_capture_is_drained_and_bounded(self) -> None:
        with self.assertRaises(cli.CliError) as caught:
            self._run(
                _native_command(
                    "--stderr",
                    "native diagnostic\n",
                    "--stderr-mib",
                    "8",
                    "--exit-code",
                    "1",
                )
            )
        self.assertIn("native diagnostic\n", str(caught.exception))
        self.assertIn("[native stderr truncated]", str(caught.exception))
        self.assertLess(len(str(caught.exception)), 64 * 1024 + 256)
        self._assert_clean()

    def test_utf8_and_json_escapes_cross_string_chunk_boundaries(self) -> None:
        for ending in ("é🚀", "\\ud83d\\ude80", '\\\\\\"\\t\\n'):
            with self.subTest(ending=ending):
                value = "x" * (64 * 1024 - 2) + ending
                payload = '{"checkpoint":"' + value + '","trials":[]}'
                expected = json.loads(payload)
                expected.update(
                    study=str(self.study.spec_path),
                    strategy_id="strategy",
                    dataset_id="bars",
                    artifact=self.artifact,
                )
                self.output = io.StringIO()
                self.assertEqual(self._run(_native_command("--payload", payload)), 0)
                expected_text = json.dumps(
                    expected, indent=2, sort_keys=True, allow_nan=False
                )
                self.assertEqual(self.output.getvalue(), expected_text + "\n")
                self._assert_clean()

    def test_invalid_json_and_non_object_result_do_not_publish_partial_output(
        self,
    ) -> None:
        for payload in (
            b'{"trials":[{},',
            b'{"ok":true} trailing',
            b"[]",
            b'{"x":1\x00}',
            b'{"a":"\\\xc3\xa9"}',
            b'{"a":"raw\ttab"}',
            b'{"a":"\x00"}',
            b'{"a":"\x1f"}',
            b'{"a":"\xff"}',
            b'{"p":"' + b"x" * (70 * 1024) + b'\xff"}',
        ):
            with self.subTest(payload=payload):
                self.output = io.StringIO()
                destination = self.root / "invalid-result.json"
                with self.assertRaises(cli.CliError) as caught:
                    self._run_payload(payload, "--output", str(destination))
                self.assertEqual(caught.exception.code, "hpo_plugin_invalid")
                self.assertEqual(
                    caught.exception.failure_args, {"reason": "validation"}
                )
                self.assertEqual(self.output.getvalue(), "")
                self.assertFalse(destination.exists())
                self._assert_clean()

    def test_non_finite_results_fail_without_publishing_a_result(self) -> None:
        for token in ("NaN", "Infinity", "-Infinity", "1e400"):
            with self.subTest(token=token):
                payload = '{"ok":true,"best_value":' + token + "}"
                destination = self.root / "non-finite-result.json"
                self.output = io.StringIO()
                self.errors = io.StringIO()
                with self.assertRaises(ValueError):
                    self._run(
                        _native_command("--payload", payload),
                        "--output",
                        str(destination),
                    )
                self.assertEqual(self.output.getvalue(), "")
                self.assertFalse(destination.exists())
                self._assert_clean()

                # main adds its existing failure document after _run fails;
                # no partially rendered result may precede that document.
                with (
                    contextlib.redirect_stdout(self.output),
                    contextlib.redirect_stderr(self.errors),
                ):
                    returned = cli.main(
                        [
                            "run",
                            str(self.study.spec_path),
                            "--output",
                            str(destination),
                        ]
                    )
                self.assertEqual(returned, 1)
                expected = cli.failure_document(ValueError(), 1)
                self.assertEqual(
                    self.output.getvalue(),
                    json.dumps(expected, separators=(",", ":")) + "\n",
                )
                self.assertFalse(destination.exists())
                self._assert_clean()

    def test_large_invalid_json_reports_the_spool_offset(self) -> None:
        payload = b'{"padding":"' + b"x" * (70 * 1024) + b'" "missing":0}'
        expected_offset = payload.index(b'"missing"')
        with self.assertRaises(cli.CliError) as caught:
            self._run_payload(payload)
        self.assertEqual(caught.exception.code, "hpo_plugin_invalid")
        self.assertIsInstance(caught.exception.__cause__, json.JSONDecodeError)
        self.assertEqual(caught.exception.__cause__.pos, expected_offset)
        self.assertIn(f"(char {expected_offset})", str(caught.exception))
        self.assertEqual(self.output.getvalue(), "")
        self._assert_clean()

    def test_small_invalid_json_keeps_the_stdlib_diagnostic(self) -> None:
        payload = '{\n  "trials": [0,}\n'
        try:
            json.loads(payload)
        except json.JSONDecodeError as error:
            expected = str(error)
        with self.assertRaises(cli.CliError) as caught:
            self._run(_native_command("--payload", payload))
        self.assertEqual(
            str(caught.exception), f"native runner returned invalid JSON: {expected}"
        )
        self._assert_clean()

    def test_spawn_output_and_stdout_errors_close_spools(self) -> None:
        with self.assertRaises(cli.CliError) as caught:
            self._run([str(self.root / "missing-native")])
        self.assertEqual(caught.exception.code, "hpo_toolchain_unavailable")
        self._assert_clean()
        destination = self.root / "directory"
        destination.mkdir()
        with self.assertRaises(cli.CliError) as caught:
            self._run(_native_command(), "--output", str(destination))
        self.assertEqual(caught.exception.code, "hpo_output_io_failed")
        self.assertEqual(list(self.root.glob(".directory.*")), [])
        self._assert_clean()

        class BrokenOutput(io.StringIO):
            def write(self, value: str) -> int:
                raise BrokenPipeError("consumer closed stdout")

        self.output = BrokenOutput()
        with self.assertRaises(BrokenPipeError):
            self._run(_native_command())
        self._assert_clean()

    def test_main_does_not_append_failure_json_after_stdout_publication(self) -> None:
        class PrefixThenBrokenOutput(io.StringIO):
            def __init__(self) -> None:
                super().__init__()
                self.writes = 0
                self.prefix = ""

            def write(self, value: str) -> int:
                if self.writes == 0:
                    self.prefix = value
                    self.writes += 1
                    return super().write(value)
                if self.writes == 1:
                    self.writes += 1
                    raise BrokenPipeError("consumer closed stdout")
                self.writes += 1
                return super().write(value)

        cases = (
            ("rendered", b'{"ok":true}', 0, ""),
            (
                "warm-start",
                b'{"failure":{"code":"native_refusal"},"note":"raw"}\n',
                4,
                "native diagnostic\n",
            ),
            (
                "space-exhausted",
                b'{"failure":{"code":"native_refusal"},"note":"raw"}\n',
                5,
                "native diagnostic\n",
            ),
        )
        for name, payload, returncode, native_stderr in cases:
            with self.subTest(name=name):
                output = PrefixThenBrokenOutput()
                errors = io.StringIO()
                self.prepare.return_value = (["native"], self.artifact)

                def complete(
                    command,
                    stdout,
                    inherited_fds,
                    *,
                    chunk_bytes,
                    diagnostic_bytes,
                ):
                    stdout.write(payload)
                    return subprocess.CompletedProcess(
                        command, returncode, stderr=native_stderr
                    )

                with (
                    mock.patch.object(cli, "_run_native", side_effect=complete),
                    contextlib.redirect_stdout(output),
                    contextlib.redirect_stderr(errors),
                ):
                    returned = cli.main(
                        [
                            "run",
                            str(self.study.spec_path),
                            "--result-chunk-bytes",
                            "2",
                        ]
                    )

                self.assertEqual(returned, 1)
                self.assertTrue(output.prefix)
                self.assertEqual(output.getvalue(), output.prefix)
                self.assertEqual(output.writes, 2)
                diagnostics = errors.getvalue()
                traceback_marker = "Traceback (most recent call last):"
                error_marker = "BrokenPipeError: consumer closed stdout"
                self.assertTrue(
                    diagnostics.startswith(
                        native_stderr + "pineforge-hpo: consumer closed stdout\n"
                    )
                )
                self.assertIn(traceback_marker, diagnostics)
                self.assertIn(error_marker, diagnostics)
                self.assertLess(
                    diagnostics.index("pineforge-hpo: consumer closed stdout"),
                    diagnostics.index(traceback_marker),
                )
                self._assert_clean()

    def test_main_does_not_append_failure_json_after_binary_stdout_publication(
        self,
    ) -> None:
        class BinaryPrefixThenBrokenOutput:
            def __init__(self) -> None:
                self.buffer = self
                self.writes = 0
                self.prefix = b""
                self.published = bytearray()

            def flush(self) -> None:
                return None

            def write(self, value: bytes) -> int:
                self.writes += 1
                if self.writes == 1:
                    self.prefix = value
                    self.published.extend(value)
                    return len(value)
                raise BrokenPipeError("consumer closed stdout")

        output = BinaryPrefixThenBrokenOutput()
        errors = io.StringIO()
        self.prepare.return_value = (
            _native_command("--payload", '{"ok":true}'),
            self.artifact,
        )
        with (
            contextlib.redirect_stdout(output),
            contextlib.redirect_stderr(errors),
        ):
            returned = cli.main(
                [
                    "run",
                    str(self.study.spec_path),
                    "--result-chunk-bytes",
                    "2",
                ]
            )

        self.assertIs(output.buffer, output)
        self.assertEqual(returned, 1)
        self.assertTrue(output.prefix)
        published = bytes(output.published)
        self.assertEqual(published, output.prefix)
        self.assertNotIn(b'"failure"', published)
        self.assertEqual(output.writes, 2)
        diagnostics = errors.getvalue()
        traceback_marker = "Traceback (most recent call last):"
        error_marker = "BrokenPipeError: consumer closed stdout"
        self.assertTrue(
            diagnostics.startswith("pineforge-hpo: consumer closed stdout\n")
        )
        self.assertIn(traceback_marker, diagnostics)
        self.assertIn(error_marker, diagnostics)
        self.assertLess(
            diagnostics.index("pineforge-hpo: consumer closed stdout"),
            diagnostics.index(traceback_marker),
        )
        self._assert_clean()

    def test_main_prints_one_failure_when_result_seek_fails_before_publication(
        self,
    ) -> None:
        copy_run_stdout = cli._copy_run_stdout

        class SeekFails:
            def __init__(self, source) -> None:
                self.source = source

            def seek(self, *args, **kwargs) -> int:
                raise OSError("injected result spool seek failure")

            def __getattr__(self, name):
                return getattr(self.source, name)

        def copy_with_failing_seek(source, **kwargs) -> None:
            # The real publication boundary still runs; only its input cannot seek.
            copy_run_stdout(SeekFails(source), **kwargs)

        def complete(command, stdout, inherited_fds, *, chunk_bytes, diagnostic_bytes):
            stdout.write(b'{"ok":true}')
            return subprocess.CompletedProcess(command, 0, stderr="")

        self.prepare.return_value = (["native"], self.artifact)
        with (
            mock.patch.object(cli, "_run_native", side_effect=complete),
            mock.patch.object(
                cli, "_copy_run_stdout", side_effect=copy_with_failing_seek
            ),
            contextlib.redirect_stdout(self.output),
            contextlib.redirect_stderr(self.errors),
        ):
            returned = cli.main(["run", str(self.study.spec_path)])

        self.assertEqual(returned, 1)
        # json.loads rejects an empty stdout and any published prefix ("Extra data"),
        # so this proves stdout holds exactly one document.
        failure = json.loads(self.output.getvalue())["failure"]
        self.assertEqual(failure["code"], "hpo_unclassified_error")
        self.assertIn("injected result spool seek failure", self.errors.getvalue())
        self._assert_clean()

    def test_formatted_spool_creation_and_write_errors_close_native_stdout(
        self,
    ) -> None:
        temporary_file = cli.tempfile.TemporaryFile
        created = 0

        def fail_second(*args, **kwargs):
            nonlocal created
            created += 1
            if created == 2:
                raise OSError("cannot create formatted spool")
            return temporary_file(*args, **kwargs)

        with mock.patch.object(cli.tempfile, "TemporaryFile", side_effect=fail_second):
            with self.assertRaises(cli.CliError) as caught:
                self._run(_native_command())
        self.assertEqual(caught.exception.code, "hpo_output_io_failed")
        self._assert_clean()
        with mock.patch.object(
            cli._ResultJson,
            "render",
            side_effect=OSError("cannot write formatted spool"),
        ):
            with self.assertRaises(cli.CliError) as caught:
                self._run(_native_command())
        self.assertEqual(caught.exception.code, "hpo_output_io_failed")
        self._assert_clean()

    def test_progress_descriptor_and_trials_file_remain_live(self) -> None:
        read_fd, write_fd = os.pipe()
        trials = self.root / "trials.jsonl"
        try:
            self.assertEqual(
                self._run(
                    _native_command(),
                    "--progress-fd",
                    str(write_fd),
                    "--trials-file",
                    str(trials),
                    "--no-improvement-trials",
                    "7",
                ),
                0,
            )
            self.assertEqual(os.read(read_fd, 4096), b'{"trial_id":0}\n')
            self.assertEqual(trials.read_bytes(), b'{"trial_id":0,"status":"ok"}\n')
            self._assert_clean()
        finally:
            os.close(write_fd)
            os.close(read_fd)

    def test_jailed_child_uses_output_parent_with_missing_tmpdir(self) -> None:
        arena = self.root / "arena"
        destination = self.root / "jailed-result.json"
        missing_tmp = self.root / "unavailable-temp"
        trials = self.root / "trials.jsonl"
        _fixture_paths(arena, destination, missing_tmp, trials)
        arena.write_bytes(b"arena fixture")
        try:
            saved_arena = os.dup(5)
        except OSError:
            saved_arena = None
        arena_fd = os.open(arena, os.O_RDONLY)
        if arena_fd == 5:
            arena_fd = os.dup(arena_fd)
        read_fd = write_fd = None
        try:
            os.dup2(arena_fd, 5)
            read_fd, write_fd = os.pipe()
            payload = (
                '{"z":1e-6,"a":"é🚀","trials":[{"padding":"'
                + "x" * (64 * 1024 + 7)
                + '"}]}'
            )
            command = _native_command(
                "--payload",
                payload,
                "--expect-arena",
                "arena fixture",
                "--expect-output",
                str(destination.resolve()),
            )
            expected_command = [
                *command,
                "--progress-fd",
                str(write_fd),
                "--trials-file",
                str(trials.resolve()),
                "--output",
                str(destination.resolve()),
            ]
            self.read_bound = 4096
            with (
                mock.patch.dict(
                    os.environ,
                    {
                        "PF_SCRATCH_ARENA_FD": "5",
                        "TMPDIR": str(missing_tmp),
                    },
                ),
                mock.patch.object(
                    cli.subprocess, "Popen", wraps=subprocess.Popen
                ) as launch,
            ):
                returned = self._run(
                    command,
                    "--progress-fd",
                    str(write_fd),
                    "--trials-file",
                    str(trials),
                    "--output",
                    str(destination),
                    "--result-chunk-bytes",
                    "4096",
                )
                self.assertEqual(os.environ["TMPDIR"], str(missing_tmp))
            launch.assert_called_once()
            self.assertEqual(launch.call_args.args, (expected_command,))
            self.assertEqual(launch.call_args.kwargs["pass_fds"], (write_fd, 5))
            os.close(write_fd)
            write_fd = None
            self.assertEqual(returned, 0)
            self.assertEqual(os.read(read_fd, 4096), b'{"trial_id":0}\n')
            self.assertEqual(trials.read_bytes(), b'{"trial_id":0,"status":"ok"}\n')
            expected = json.loads(payload)
            expected.update(
                study=str(self.study.spec_path),
                strategy_id="strategy",
                dataset_id="bars",
                artifact=self.artifact,
            )
            expected_bytes = (
                json.dumps(expected, indent=2, sort_keys=True, allow_nan=False) + "\n"
            ).encode("utf-8")
            self.assertEqual(self.output.getvalue().encode("utf-8"), expected_bytes)
            self.assertEqual(destination.read_bytes(), expected_bytes)
            self.assertEqual(self.spool_directories, [destination.parent.resolve()] * 2)
            self.assertEqual(
                [spool.directory for spool in self.files],
                [destination.parent.resolve()] * 2,
            )
            self.assertFalse(missing_tmp.exists())
            self.assertEqual(list(self.root.glob(".jailed-result.json.*")), [])
            self._assert_clean()
        finally:
            if write_fd is not None:
                os.close(write_fd)
            if read_fd is not None:
                os.close(read_fd)
            if saved_arena is None:
                os.close(5)
            else:
                os.dup2(saved_arena, 5)
                os.close(saved_arena)
            os.close(arena_fd)

    @contextlib.contextmanager
    def _directory_free_spools(self, reserved_fds=(5,)):
        """Reject filesystem spooling; track real anonymous descriptor ownership."""
        create = getattr(os, "memfd_create", None)
        duplicate = os.dup
        fdopen = os.fdopen
        io_open = io.open
        tracked = SimpleNamespace(owned=[], wrapped=[])

        def allocate(name, *, flags):
            self.assertEqual(flags, os.MFD_CLOEXEC)
            descriptor = create(name, flags=flags)
            tracked.owned.append(descriptor)
            self.assertFalse(os.get_inheritable(descriptor))
            return descriptor

        def copy_descriptor(descriptor):
            copied = duplicate(descriptor)
            tracked.owned.append(copied)
            self.assertFalse(os.get_inheritable(copied))
            return copied

        def wrap(descriptor, mode):
            self.assertNotIn(descriptor, reserved_fds)
            self.assertEqual(mode, "w+b")
            self.assertFalse(os.get_inheritable(descriptor))
            source = fdopen(descriptor, mode)
            self.assertTrue(source.seekable())
            spool = self.checked_spool(source)
            tracked.wrapped.append(descriptor)
            self.files.append(spool)
            return spool

        def descriptor_open(file, *args, **kwargs):
            self.assertIsInstance(file, int, "filesystem file open during spooling")
            return io_open(file, *args, **kwargs)

        with contextlib.ExitStack() as stack:
            refused = []
            for name in (
                "TemporaryFile",
                "NamedTemporaryFile",
                "SpooledTemporaryFile",
                "TemporaryDirectory",
                "mkstemp",
                "mkdtemp",
                "mktemp",
                "gettempdir",
                "gettempdirb",
                "_gettempdir",
                "_get_default_tempdir",
                "_mkstemp_inner",
            ):
                refused.append(
                    stack.enter_context(
                        mock.patch.object(
                            tempfile,
                            name,
                            side_effect=AssertionError(f"tempfile.{name} called"),
                        )
                    )
                )
            for owner, name in (
                (os, "open"),
                (os, "mkdir"),
                (os, "makedirs"),
                (Path, "mkdir"),
            ):
                refused.append(
                    stack.enter_context(
                        mock.patch.object(
                            owner,
                            name,
                            side_effect=AssertionError(f"filesystem {name} called"),
                        )
                    )
                )
            refused.append(
                stack.enter_context(
                    mock.patch(
                        "builtins.open",
                        side_effect=AssertionError("filesystem open called"),
                    )
                )
            )
            stack.enter_context(
                mock.patch.object(io, "open", side_effect=descriptor_open)
            )
            tracked.create = stack.enter_context(
                mock.patch.object(os, "memfd_create", side_effect=allocate, create=True)
            )
            tracked.duplicate = stack.enter_context(
                mock.patch.object(os, "dup", side_effect=copy_descriptor)
            )
            tracked.fdopen = stack.enter_context(
                mock.patch.object(os, "fdopen", side_effect=wrap)
            )
            try:
                yield tracked
                for operation in refused:
                    operation.assert_not_called()
                for descriptor in set(tracked.owned):
                    with self.assertRaises(OSError):
                        os.fstat(descriptor)
            finally:
                # Also clean up an implementation that fails the ownership assertion.
                for descriptor in set(tracked.owned):
                    try:
                        os.close(descriptor)
                    except OSError:
                        pass

    @contextlib.contextmanager
    def _stdout_arena(self):
        try:
            saved = os.dup(5)
            inheritable = os.get_inheritable(5)
        except OSError:
            saved = None
        try:
            descriptor = os.memfd_create("stdout-arena-fixture", flags=os.MFD_CLOEXEC)
            try:
                os.write(descriptor, b"arena transport fixture")
                if descriptor != 5:
                    os.dup2(descriptor, 5, inheritable=False)
            finally:
                if descriptor != 5:
                    os.close(descriptor)
            yield
        finally:
            if saved is not None:
                os.dup2(saved, 5, inheritable=inheritable)
                os.close(saved)
            else:
                try:
                    os.close(5)
                except OSError:
                    pass

    @unittest.skipUnless(
        sys.platform == "linux" and hasattr(os, "memfd_create"), "requires Linux memfd"
    )
    def test_jailed_stdout_memfds_transport_payloads_without_filesystem(self) -> None:
        # This is a real child transport fixture, not a native-engine E2E test.
        missing_tmp = self.root / "unavailable-temp"
        _fixture_paths(missing_tmp)
        cases = (
            (
                "best-k",
                0,
                7,
                {
                    "ok": True,
                    "trials_out": "best-k",
                    "best_k": 2,
                    "trials": [
                        {"trial_id": 3, "objective": 12.5, "note": "é🚀"},
                        {"trial_id": 9, "objective": -4.25},
                    ],
                },
            ),
            (
                "all",
                2,
                65536,
                {
                    "ok": False,
                    "trials": [{"trial_id": 8, "objective": None, "note": "x" * 65543}],
                },
            ),
        )
        with self._stdout_arena():
            for retention, returncode, chunk_bytes, result in cases:
                with self.subTest(retention=retention, returncode=returncode):
                    self.output = io.StringIO()
                    self.read_bound = chunk_bytes
                    payload = json.dumps(result, ensure_ascii=False)
                    # Keep pipe writes smaller than capacity; the large field is
                    # carried by stdout, not the progress fixture.
                    progress = "".join(
                        json.dumps({"trial_id": row["trial_id"]}) + "\n"
                        for row in result["trials"]
                    )
                    command = _native_command(
                        "--payload",
                        payload,
                        "--exit-code",
                        str(returncode),
                        "--expect-arena",
                        "arena transport fixture",
                        "--progress-payload",
                        progress,
                    )
                    read_fd, write_fd = os.pipe()
                    try:
                        before = sorted(self.root.iterdir())
                        options = [
                            "--progress-fd",
                            str(write_fd),
                            "--trials-out",
                            retention,
                            "--row-space",
                            "hash",
                            "--best-k",
                            "2",
                            "--no-improvement-trials",
                            "7",
                        ]
                        chunk_option = (
                            ["--result-chunk-bytes", str(chunk_bytes)]
                            if chunk_bytes != 65536
                            else []
                        )
                        expected_command = [*command, *options]
                        with (
                            mock.patch.dict(
                                os.environ,
                                {
                                    "PF_SCRATCH_ARENA_FD": "5",
                                    "TMPDIR": str(missing_tmp),
                                },
                            ),
                            self._directory_free_spools((write_fd, 5)) as tracked,
                            mock.patch.object(
                                cli.subprocess, "Popen", wraps=subprocess.Popen
                            ) as launch,
                        ):
                            returned = self._run(
                                command,
                                *options,
                                *chunk_option,
                                "--diagnostic-bytes",
                                "128",
                            )
                            tracked.create.assert_has_calls(
                                [
                                    mock.call(
                                        "pineforge-hpo-run", flags=os.MFD_CLOEXEC
                                    ),
                                    mock.call(
                                        "pineforge-hpo-run", flags=os.MFD_CLOEXEC
                                    ),
                                ]
                            )
                            self.assertEqual(tracked.create.call_count, 2)
                            self.assertEqual(len(set(tracked.wrapped)), 2)
                        launch.assert_called_once()
                        self.assertEqual(launch.call_args.args, (expected_command,))
                        self.assertEqual(
                            launch.call_args.kwargs["pass_fds"], (write_fd, 5)
                        )
                        self.assertNotIn("--output", launch.call_args.args[0])
                        self.assertEqual(returned, returncode)
                        os.close(write_fd)
                        write_fd = None
                        self.assertEqual(
                            os.read(read_fd, 4096), progress.encode("utf-8")
                        )
                        expected = {
                            **result,
                            "study": str(self.study.spec_path),
                            "strategy_id": "strategy",
                            "dataset_id": "bars",
                            "artifact": self.artifact,
                        }
                        expected_bytes = (
                            json.dumps(
                                expected, indent=2, sort_keys=True, allow_nan=False
                            )
                            + "\n"
                        ).encode("utf-8")
                        self.assertEqual(
                            self.output.getvalue().encode("utf-8"), expected_bytes
                        )
                        self.assertEqual(
                            json.loads(self.output.getvalue())["trials"],
                            result["trials"],
                        )
                        self.assertEqual(os.pread(5, 23, 0), b"arena transport fixture")
                        self.assertEqual(os.lseek(5, 0, os.SEEK_CUR), 23)
                        self.assertEqual(self.spool_directories, [])
                        self.assertFalse(missing_tmp.exists())
                        self.assertEqual(sorted(self.root.iterdir()), before)
                        self._assert_clean()
                    finally:
                        if write_fd is not None:
                            os.close(write_fd)
                        os.close(read_fd)

    def test_jailed_stdout_unavailable_memfd_does_not_use_filesystem(self) -> None:
        for feature in ("memfd_create", "MFD_CLOEXEC"):
            with (
                self.subTest(feature=feature),
                mock.patch.dict(os.environ, {"PF_SCRATCH_ARENA_FD": "5"}),
                self._directory_free_spools() as tracked,
                mock.patch.object(os, feature, None, create=True),
                mock.patch.object(cli, "_run_native") as native,
            ):
                with self.assertRaises(cli.CliError) as caught:
                    self._run(["native"])
                self.assertEqual(caught.exception.code, "hpo_output_io_failed")
                self.assertIsInstance(caught.exception.__cause__, OSError)
                tracked.create.assert_not_called()
                tracked.fdopen.assert_not_called()
                native.assert_not_called()
        self.assertEqual(self.output.getvalue(), "")
        self._assert_clean()

    @unittest.skipUnless(
        sys.platform == "linux" and hasattr(os, "memfd_create"), "requires Linux memfd"
    )
    def test_jailed_stdout_memfd_failures_close_owned_descriptors(self) -> None:
        for operation, failing_call in (
            ("create", 1),
            ("create", 2),
            ("fdopen", 1),
            ("fdopen", 2),
        ):
            with self.subTest(operation=operation, failing_call=failing_call):
                fault = OSError("anonymous spool failure")
                with (
                    mock.patch.dict(os.environ, {"PF_SCRATCH_ARENA_FD": "5"}),
                    self._directory_free_spools() as tracked,
                    mock.patch.object(cli, "_run_native") as native,
                ):
                    selected = getattr(tracked, operation)
                    original = selected.side_effect
                    attempts = 0

                    def fail(*args, **kwargs):
                        nonlocal attempts
                        attempts += 1
                        if attempts == failing_call:
                            raise fault
                        return original(*args, **kwargs)

                    selected.side_effect = fail

                    def complete(command, stdout, inherited_fds, **kwargs):
                        stdout.write(b'{"ok":true,"trials":[{"trial_id":17}]}')
                        return subprocess.CompletedProcess(command, 0, stderr="")

                    native.side_effect = complete
                    with self.assertRaises(cli.CliError) as caught:
                        self._run(["native"])
                    self.assertEqual(caught.exception.code, "hpo_output_io_failed")
                    self.assertIs(caught.exception.__cause__, fault)
                    self.assertEqual(selected.call_count, failing_call)
                    self.assertEqual(native.call_count, failing_call - 1)
                self.assertEqual(self.output.getvalue(), "")
                self.assertEqual(self.spool_directories, [])
                self._assert_clean()

    @unittest.skipUnless(
        sys.platform == "linux" and hasattr(os, "memfd_create"), "requires Linux memfd"
    )
    def test_jailed_stdout_reserved_fds_are_not_substituted(self) -> None:
        create = os.memfd_create
        for fail_duplicate in (False, True):
            with self.subTest(fail_duplicate=fail_duplicate), self._stdout_arena():
                read_fd, progress_fd = os.pipe()
                os.close(progress_fd)
                os.close(5)
                try:
                    with (
                        mock.patch.dict(os.environ, {"PF_SCRATCH_ARENA_FD": ""}),
                        self._directory_free_spools((progress_fd, 5)) as tracked,
                        mock.patch.object(cli, "_run_native") as native,
                    ):
                        targets = iter((5, progress_fd))

                        def collide(name, *, flags):
                            descriptor = create(name, flags=flags)
                            target = next(targets)
                            if descriptor != target:
                                os.dup2(descriptor, target, inheritable=False)
                                os.close(descriptor)
                            tracked.owned.append(target)
                            return target

                        def complete(command, stdout, inherited_fds, **kwargs):
                            self.assertEqual(inherited_fds, (progress_fd, 5))
                            for descriptor in inherited_fds:
                                with self.assertRaises(OSError):
                                    os.fstat(descriptor)
                            stdout.write(b'{"ok":true,"trials":[{"trial_id":29}]}')
                            return subprocess.CompletedProcess(command, 0, stderr="")

                        tracked.create.side_effect = collide
                        native.side_effect = complete
                        if fail_duplicate:
                            fault = OSError("cannot move anonymous spool descriptor")
                            tracked.duplicate.side_effect = fault
                            with self.assertRaises(cli.CliError) as caught:
                                self._run(["native"], "--progress-fd", str(progress_fd))
                            self.assertEqual(
                                caught.exception.code, "hpo_output_io_failed"
                            )
                            self.assertIs(caught.exception.__cause__, fault)
                            native.assert_not_called()
                            tracked.fdopen.assert_not_called()
                        else:
                            self.assertEqual(
                                self._run(
                                    ["native"], "--progress-fd", str(progress_fd)
                                ),
                                0,
                            )
                            native.assert_called_once()
                            self.assertEqual(len(tracked.wrapped), 2)
                            self.assertGreaterEqual(tracked.duplicate.call_count, 2)
                            self.assertEqual(
                                json.loads(self.output.getvalue())["trials"],
                                [{"trial_id": 29}],
                            )
                        for descriptor in (5, progress_fd):
                            with self.assertRaises(OSError):
                                os.fstat(descriptor)
                    self._assert_clean()
                finally:
                    os.close(read_fd)

    def test_jailed_stdout_progress_collision_precedes_allocation(self) -> None:
        with (
            mock.patch.dict(os.environ, {"PF_SCRATCH_ARENA_FD": "5"}),
            self._directory_free_spools() as tracked,
            mock.patch.object(cli, "_run_native") as native,
        ):
            with self.assertRaises(cli.CliError) as caught:
                self._run(["native"], "--progress-fd", "5")
            self.assertEqual(caught.exception.code, "hpo_cli_usage")
            tracked.create.assert_not_called()
            native.assert_not_called()
            self.prepare.assert_not_called()
        self._assert_clean()

    def test_unjailed_spools_use_valid_tmpdir_with_output(self) -> None:
        destination = self.root / "result.json"
        result = {"ok": True, "trials": [{"trial_id": 0, "note": "é🚀"}]}
        payload = json.dumps(result, ensure_ascii=False).encode("utf-8")
        with mock.patch.dict(os.environ):
            os.environ.pop("PF_SCRATCH_ARENA_FD", None)
            self.assertEqual(
                self._run_payload(payload, "--output", str(destination)), 0
            )
        expected = {
            **result,
            "study": str(self.study.spec_path),
            "strategy_id": "strategy",
            "dataset_id": "bars",
            "artifact": self.artifact,
        }
        expected_bytes = (
            json.dumps(expected, indent=2, sort_keys=True, allow_nan=False) + "\n"
        ).encode("utf-8")
        self.assertEqual(self.spool_directories, [self.spools.resolve()] * 2)
        self.assertEqual(
            [spool.directory for spool in self.files], [self.spools.resolve()] * 2
        )
        self.assertEqual(self.output.getvalue().encode("utf-8"), expected_bytes)
        self.assertEqual(destination.read_bytes(), expected_bytes)
        self._assert_clean()

    def test_jailed_output_parent_io_error_does_not_retry(self) -> None:
        parent = self.root / "blocked-parent"
        parent.write_bytes(b"not a directory")
        destination = parent / "result.json"
        with (
            mock.patch.dict(os.environ, {"PF_SCRATCH_ARENA_FD": "5"}),
            mock.patch.object(cli, "_run_native") as native,
        ):
            with self.assertRaises(cli.CliError) as caught:
                self._run(["native"], "--output", str(destination))
        self.assertEqual(caught.exception.code, "hpo_output_io_failed")
        self.assertIsInstance(caught.exception.__cause__, NotADirectoryError)
        self.assertEqual(self.spool_directories, [parent.resolve()])
        self.assertEqual(parent.read_bytes(), b"not a directory")
        self.assertEqual(self.output.getvalue(), "")
        self.assertEqual(self.files, [])
        native.assert_not_called()
        self._assert_clean()

    def test_jailed_invalid_result_preserves_existing_output(self) -> None:
        destination = self.root / "previous.json"
        destination.write_bytes(b"previous complete output\n")
        missing_tmp = self.root / "unavailable-temp"
        with mock.patch.dict(
            os.environ,
            {"PF_SCRATCH_ARENA_FD": "5", "TMPDIR": str(missing_tmp)},
        ):
            with self.assertRaises(cli.CliError) as caught:
                self._run_payload(b'{"trials":[', "--output", str(destination))
        self.assertEqual(caught.exception.code, "hpo_plugin_invalid")
        self.assertEqual(self.spool_directories, [destination.parent.resolve()] * 2)
        self.assertEqual(
            [spool.directory for spool in self.files],
            [destination.parent.resolve()] * 2,
        )
        self.assertEqual(destination.read_bytes(), b"previous complete output\n")
        self.assertEqual(self.output.getvalue(), "")
        self.assertFalse(missing_tmp.exists())
        self.assertEqual(list(self.root.glob(".previous.json.*")), [])
        self._assert_clean()

    def test_temp_directory_selection_and_explicit_failure_do_not_retry(self) -> None:
        selected = []
        temporary_file = cli.tempfile.TemporaryFile

        def select(*args, **kwargs):
            selected.append(kwargs["dir"])
            # Verify selection without actually writing outside this test's root.
            return temporary_file(*args, **{**kwargs, "dir": str(self.spools)})

        with mock.patch.object(cli.tempfile, "TemporaryFile", side_effect=select):
            for environment in ({"TMPDIR": ""}, {}):
                with mock.patch.dict(os.environ, environment, clear=True):
                    self.assertEqual(self._run(_native_command()), 0)
                    self.assertEqual(selected[-2:], ["/tmp", "/tmp"])
        self._assert_clean()

        missing_tmp = self.root / "missing"
        destination = self.root / "previous.json"
        destination.write_bytes(b"previous complete output\n")
        for arguments in ((), ("--output", str(destination))):
            with (
                self.subTest(arguments=arguments),
                mock.patch.dict(os.environ, {"TMPDIR": str(missing_tmp)}),
                mock.patch.object(cli, "_run_native") as native,
            ):
                os.environ.pop("PF_SCRATCH_ARENA_FD", None)
                attempts = len(self.spool_directories)
                with self.assertRaises(cli.CliError) as caught:
                    self._run(["native"], *arguments)
                self.assertEqual(caught.exception.code, "hpo_output_io_failed")
                self.assertIsInstance(caught.exception.__cause__, FileNotFoundError)
                self.assertEqual(
                    self.spool_directories[attempts:], [missing_tmp.resolve()]
                )
                native.assert_not_called()
                self.assertFalse(missing_tmp.exists())
                self.assertEqual(
                    destination.read_bytes(), b"previous complete output\n"
                )
                self._assert_clean()

    @unittest.skipUnless(
        sys.platform in {"linux", "darwin"}, "ru_maxrss units are known"
    )
    def test_peak_rss_does_not_scale_with_trial_stdout(self) -> None:
        measurements = {}
        # The crash row proves the harness records the work's nonzero exit, rather
        # than a successful wrapper/marker write. It is a control, not an RSS sample.
        for size in ("crash", "8", "128"):
            result_path = self.root / f"measure-{size}.json"
            _fixture_paths(_SCRIPT, result_path, self.spools)
            completed = subprocess.run(
                [sys.executable, "-I", str(_SCRIPT), "--measure", str(self.root), size],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                check=False,
            )
            result = json.loads(result_path.read_text(encoding="utf-8"))
            self.assertEqual(
                completed.returncode, result["exit_code"], completed.stderr
            )
            self.assertEqual(result["spools_remaining"], [])
            if size == "crash":
                self.assertEqual(result["exit_code"], 1)
                failure = json.loads(
                    (self.root / "stdout-crash.json").read_text(encoding="utf-8")
                )["failure"]
                self.assertEqual(failure["code"], "hpo_unclassified_error")
            else:
                self.assertEqual(result["exit_code"], 0, completed.stderr)
                self.assertGreater(result["stdout_bytes"], int(size) * _MIB)
                measurements[size] = result["peak_rss_bytes"]
        # Input increases by 120 MiB. A 16 MiB delta tolerates allocator/import
        # noise, but cannot hide even one retained copy of the larger document.
        self.assertLess(
            measurements["128"] - measurements["8"],
            16 * _MIB,
            measurements,
        )


if __name__ == "__main__":
    if sys.argv[1:2] == ["--fake-native"]:
        raise SystemExit(_fake_native(sys.argv[2:]))
    if sys.argv[1:2] == ["--measure"]:
        raise SystemExit(_measure(sys.argv[2:]))
    unittest.main()
