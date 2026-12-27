#!/usr/bin/env python3
"""CR-220 acceptance: real child RSS, slope-checker controls and raw trial bytes.

Usage: test_streamed_trial_retention.py NATIVE PLUGIN ARTIFACT_ROOT [unittest arguments]
ARTIFACT_ROOT must be an explicit build/scratch directory. Every run gets a new
subdirectory; artifacts are retained, never deleted. Run this unchanged against
parent and head binaries. Linux cannot skip the memory row.
"""

from __future__ import annotations

from collections.abc import Callable
import hashlib
import json
import mmap
import os
from pathlib import Path
import select
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import time
import traceback
import unittest


COUNTS = (10, 1_000, 100_000)
SLOPE_LIMITS = (256, 32)  # Bytes/trial for 10->1,000 and 1,000->100,000.


def slopes(samples: list[tuple[int, int]]) -> list[float]:
    return [(right[1] - left[1]) / (right[0] - left[0])
            for left, right in zip(samples, samples[1:])]


def counter_step(processors: int) -> int:
    """Linux adds a processor's new pages to a process's counter in steps of so many bytes."""
    return max(32, 2 * processors) * mmap.PAGESIZE


def check_slopes(samples: list[tuple[int, int]], step: int = 0) -> None:
    if tuple(count for count, _ in samples) != COUNTS:
        raise AssertionError(f"RSS acceptance requires all three trial counts: {samples!r}")
    if any(peak <= 0 for _, peak in samples):
        raise AssertionError(f"missing child peak RSS: {samples!r}")
    for left, right, limit in zip(samples, samples[1:], SLOPE_LIMITS):
        delta = right[1] - left[1]
        trials = right[0] - left[0]
        # Compare integers so exactly the limit passes and a single extra byte fails.
        if delta > limit * trials + step:
            raise AssertionError(
                f"{left[0]:,}->{right[0]:,} trials: measured {delta / trials:.9f} "
                f"bytes/trial exceeds {limit} and one counter step of {step} bytes; "
                f"peaks {left[1]} -> {right[1]} bytes"
            )


def peak_bytes(ru_maxrss: int) -> int:
    if sys.platform == "darwin":
        return int(ru_maxrss)
    if sys.platform.startswith("linux"):
        return int(ru_maxrss) * 1024
    raise AssertionError(f"ru_maxrss units are not defined for {sys.platform}")


def allowed_path(path: Path) -> Path:
    """Refuse protected paths by name before resolving, then check symlink targets."""
    def check(candidate: Path) -> None:
        parts = candidate.parts
        forbidden = {".ssh", ".aws", ".codex"}
        if any(part in forbidden or part.endswith(".env") for part in parts):
            raise AssertionError(f"refused protected path by name: {candidate}")
        for index in range(len(parts)):
            if parts[index:index + 3] == (".config", "zsh", "keys") or \
                    parts[index:index + 2] == (".config", "pineforge"):
                raise AssertionError(f"refused protected path by name: {candidate}")

    absolute = Path(os.path.abspath(path))
    check(absolute)
    resolved = absolute.resolve()
    check(resolved)
    return resolved


def list_paths(label: str, paths: list[Path]) -> list[Path]:
    checked = [allowed_path(path) for path in paths]
    print(f"FILES {label}:", flush=True)
    for path in checked:
        print(f"  {path}", flush=True)
    return checked


def write_json(path: Path, value: dict) -> None:
    path, = list_paths("result write", [path])
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def append_memory_summary(evidence: dict) -> None:
    summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if not summary:
        return
    path, = list_paths("GitHub step summary append", [Path(summary)])
    lines = [
        "\n### Streamed trial retention RSS (after)\n\n",
        "| Trials | Peak RSS bytes | Slope bytes/trial | Limit bytes/trial | Verdict |\n",
        "| ---: | ---: | ---: | ---: | :--- |\n",
    ]
    samples = evidence["samples"]
    for index, sample in enumerate(samples):
        slope = limit = "-"
        verdict = "BASELINE"
        if index:
            previous = samples[index - 1]
            delta = sample["peak_rss_bytes"] - previous["peak_rss_bytes"]
            trials = sample["trials"] - previous["trials"]
            limit = evidence["limits_bytes_per_trial"][index - 1]
            slope = f"{evidence['slopes_bytes_per_trial'][index - 1]:.9f}"
            allowed = limit * trials + evidence["counter_step_bytes"]
            verdict = "PASS" if delta <= allowed else "FAIL"
        lines.append(
            f"| {sample['trials']} | {sample['peak_rss_bytes']} | {slope} | {limit} | {verdict} |\n")
    lines.append(f"\nRSS verdict: **{evidence['verdict']}**\n")
    with path.open("a", encoding="utf-8") as output:
        output.write("".join(lines))


def run_child(label: str, command: list[str], inputs: list[Path], *,
              outputs: list[Path] | None = None, tmpdir: Path | None = None,
              pass_fds: tuple[int, ...] = (),
              after_start: Callable[[subprocess.Popen], None] | None = None,
              stdout_sink: Path | None = None, pipe_stdout: bool = False) -> dict:
    """wait4 reaps exactly this child; no wrapper/parent usage or exit code is sampled."""
    if stdout_sink is not None and pipe_stdout:
        raise AssertionError("stdout_sink and pipe_stdout are mutually exclusive")
    stdout = stdout_sink or ROOT / f"{label}.stdout"
    stdout_diagnostics = (
        ROOT / f"{label}.stdout.diagnostics" if stdout_sink is not None else stdout)
    stderr = ROOT / f"{label}.stderr"
    exit_file = ROOT / f"{label}.exit"
    result_file = ROOT / f"{label}.result.json"
    paths = [Path(command[0]), *inputs, *(outputs or []), stdout, stdout_diagnostics, stderr,
             exit_file, result_file, tmpdir or ROOT]
    list_paths(f"{label} (including the anonymous spool directory)", paths)
    print("COMMAND " + json.dumps(command), flush=True)
    environment = os.environ.copy()
    environment["TMPDIR"] = str(allowed_path(tmpdir or ROOT))
    action_error = None
    captured_stdout = None
    pipe_read = None
    pipe_write = None
    output = None
    try:
        if pipe_stdout:
            pipe_read, pipe_write = os.pipe()
            output_descriptor = pipe_write
        else:
            output = stdout.open("wb")
            output_descriptor = output
        with stderr.open("wb") as errors:
            child = subprocess.Popen(command, stdout=output_descriptor, stderr=errors,
                                     cwd=ROOT, env=environment, pass_fds=pass_fds)
            if pipe_stdout:
                # The publication test polls this descriptor until the child's stdout pipe is
                # full, while keeping the read end closed to the child and unread by the parent.
                child.stdout_pipe_write_fd = pipe_write
            try:
                if after_start is not None:
                    after_start(child)
            except BaseException as error:
                action_error = error
                try:
                    # Popen.kill() can poll/reap an exited child; wait4 owns reaping and rusage.
                    os.kill(child.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
            if pipe_stdout:
                os.close(pipe_write)
                pipe_write = None
                with os.fdopen(pipe_read, "rb") as source:
                    captured_stdout = source.read()
                pipe_read = None
            while True:
                try:
                    waited_pid, status, usage = os.wait4(child.pid, 0)
                    break
                except InterruptedError:
                    continue
            if waited_pid != child.pid:
                raise AssertionError(f"wait4 returned {waited_pid}, expected {child.pid}")
            child.returncode = os.waitstatus_to_exitcode(status)
            # A signalled work process records its negative signal exit, never an echo/wrapper code.
            exit_file.write_text(f"{child.returncode}\n", encoding="ascii")
    finally:
        if output is not None:
            output.close()
        if pipe_write is not None:
            os.close(pipe_write)
        if pipe_read is not None:
            os.close(pipe_read)
    if pipe_stdout:
        stdout.write_bytes(captured_stdout or b"")
    elif stdout_sink is not None:
        stdout_diagnostics.write_bytes(b"")
    row = {
        "command": command,
        "pid": child.pid,
        "waited_pid": waited_pid,
        "exit_code": child.returncode,
        "ru_maxrss": usage.ru_maxrss,
        "peak_rss_bytes": peak_bytes(usage.ru_maxrss),
        "stdout": str(stdout),
        "stdout_diagnostics": str(stdout_diagnostics),
        "stderr": str(stderr),
        "exit_file": str(exit_file),
        "result_file": str(result_file),
        "verdict": "FAIL",
        "reason": "work output has not passed its assertions",
    }
    write_json(result_file, row)
    if action_error is not None:
        raise action_error
    return row


def pass_row(row: dict, **evidence: object) -> None:
    row.update(verdict="PASS", reason="work output passed its assertions", **evidence)
    write_json(Path(row["result_file"]), row)


def document_diagnostics(document: dict, first_trial: dict | None) -> str:
    first_fields = None
    if first_trial is not None:
        first_fields = {key: first_trial[key] for key in ("status", "error") if key in first_trial}
    return (
        f"CLI document reports ok={document.get('ok')!r}: "
        f"best_trial_id={document.get('best_trial_id')!r}, "
        f"trials_completed={document.get('trials_completed')!r}, first trial={first_fields!r}"
    )


def child_diagnostics(row: dict, *, include_document: bool = False) -> str:
    names = ("stdout", "stderr")
    stdout = Path(row.get("stdout_diagnostics", row["stdout"]))
    paths = list_paths("child output diagnostics read", [stdout, Path(row["stderr"])])
    messages = [f"child exit code: {row['exit_code']}"]
    for name, path in zip(names, paths):
        with path.open("rb") as source:
            messages.append(f"{name} (first 2,000 bytes): {source.read(2_000)!r}")
    if include_document:
        with paths[0].open("rb") as source:
            header = bytearray()
            for line in source:
                if line == b'  "trials": [\n':
                    try:
                        document = json.loads(bytes(header) + b'  "trials": []\n}')
                        payload = source.readline().strip().removesuffix(b",")
                        first_trial = json.loads(payload) if payload.startswith(b"{") else None
                    except (json.JSONDecodeError, UnicodeDecodeError) as error:
                        # Keep the excerpts and the original nonzero-exit assertion on bad JSON.
                        messages.append(f"CLI document diagnostic could not be parsed: {error}")
                    else:
                        if document.get("ok") is False:
                            messages.append(document_diagnostics(document, first_trial))
                    break
                header.extend(line)
    return "\n".join(messages)


def deleted_terminal_spool_data_fd(pid: int) -> tuple[Path, str] | None:
    """Return the anonymous terminal-data fd after listing the proc entries first."""
    fd_directory = Path(f"/proc/{pid}/fd")
    try:
        entries = sorted(fd_directory.iterdir(), key=lambda path: path.name)
    except OSError:
        return None
    for entry in entries:
        try:
            target = os.readlink(entry)
        except OSError:
            continue
        if ".pineforge-hpo-trials-data-" in target and target.endswith(" (deleted)"):
            return entry, target
    return None


class StreamedTrialRetentionTests(unittest.TestCase):
    def command(self, trials: int, *extra: str) -> list[str]:
        return [
            str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv", str(CSV),
            "--objective", "metrics.all.net_profit", "--sampler", "random",
            "--seed", "17", "--workers", "1", "--batch-size", "1",
            "--schedule", "batches", "--pruner", "none",
            "--max-trials", str(trials), "--trials-out", "all",
            "--input-tf", "1", "--script-tf", "5",
            "--bar-magnifier", "true", "--magnifier-samples", "6",
            "--magnifier-distribution", "triangle",
            "--real-dim", "Length", "1", "100", "continuous", *extra,
        ]

    def completed_document(self, row: dict, trials: int) -> dict:
        stdout = Path(row["stdout"])
        stderr = Path(row["stderr"])
        list_paths("CLI document read", [stdout, stderr])
        self.assertEqual(
            row["exit_code"], 0,
            child_diagnostics(row, include_document=True) if row["exit_code"] != 0 else None)
        # Parse one row at a time. A large Python document retained between children could
        # contaminate a forked child's initial RSS on platforms that account for that memory.
        header = bytearray()
        observed = 0
        trial_ids = set() if trials == 1_000 else None
        smallest_row_bytes = None
        first_trial = None
        with stdout.open("rb") as source:
            for line in source:
                if line == b'  "trials": [\n':
                    break
                header.extend(line)
            else:
                self.fail("CLI document has no trials array")
            # Check ok before a failed first trial can mask the document-level diagnostic.
            document = json.loads(bytes(header) + b'  "trials": []\n}')
            for line in source:
                if line.startswith(b"  ]"):
                    closing = line
                    break
                self.assertTrue(line.startswith(b"    ") and line.endswith(b"\n"))
                payload = line[4:-1]
                if observed + 1 < trials:
                    self.assertTrue(payload.endswith(b","), "missing trial-array separator")
                    payload = payload[:-1]
                trial = json.loads(payload)
                if observed == 0:
                    first_trial = {key: trial[key] for key in ("status", "error") if key in trial}
                    self.assertTrue(document["ok"], document_diagnostics(document, first_trial))
                self.assertEqual(trial["trial_id"], observed)
                self.assertEqual(trial["status"], "ok")
                self.assertTrue(trial["feasible"])
                if trial_ids is not None:
                    trial_ids.add(trial["trial_id"])
                    size = len(payload)
                    smallest_row_bytes = (
                        size if smallest_row_bytes is None else min(smallest_row_bytes, size))
                observed += 1
            else:
                self.fail("CLI document has an incomplete trials array")
            metadata = bytes(header) + b'  "trials": []' + closing[3:] + source.read()
        document = json.loads(metadata)
        self.assertTrue(document["ok"], document_diagnostics(document, first_trial))
        self.assertNotIn("failure", document)
        self.assertEqual(document["trials_out"], "all")
        self.assertEqual(document["sampler"], "random")
        self.assertEqual(document["trials_requested"], trials)
        self.assertEqual(document["trials_completed"], trials)
        self.assertEqual(document["stop_reason"], "trial_budget_reached")
        # This also catches clipping, missing/duplicate IDs and an early stop hidden by a count.
        self.assertEqual(observed, trials)
        row["trial_rows"] = observed
        if trial_ids is not None:
            self.assertEqual(observed, 1_000, "stdout must contain exactly 1,000 trial rows")
            self.assertEqual(len(trial_ids), 1_000, "stdout must contain 1,000 distinct trial IDs")
            self.assertIsNotNone(smallest_row_bytes, "stdout has no trial row size")
            self.assertGreater(smallest_row_bytes, 0)
            row.update(distinct_trial_ids=len(trial_ids),
                       smallest_trial_row_bytes=smallest_row_bytes)
        return document

    def test_00_slope_checker_controls(self) -> None:
        base = 16 * 1024 * 1024
        check_slopes([(count, base) for count in COUNTS])
        with self.assertRaises(AssertionError):
            check_slopes([(count, base + 512 * count) for count in COUNTS])
        exact = [
            (COUNTS[0], base),
            (COUNTS[1], base + (COUNTS[1] - COUNTS[0]) * SLOPE_LIMITS[0]),
        ]
        exact.append((COUNTS[2], exact[1][1] +
                      (COUNTS[2] - COUNTS[1]) * SLOPE_LIMITS[1]))
        check_slopes(exact)
        # Independently exercise both edges, including one byte beyond the total RSS allowance.
        for edge in (1, 2):
            over = [(count, peak + (1 if index >= edge else 0))
                    for index, (count, peak) in enumerate(exact)]
            with self.assertRaises(AssertionError):
                check_slopes(over)
        with self.assertRaises(AssertionError):
            check_slopes(exact[:2])
        # On a machine with many processors one step is more than the first limit allows.
        step = counter_step(32)
        self.assertGreater(step, exact[1][1] - base)
        for extra in (0, 1):
            peak = exact[1][1] + step + extra
            stepped = [(COUNTS[0], base), (COUNTS[1], peak), (COUNTS[2], peak)]
            if extra:
                with self.assertRaises(AssertionError):
                    check_slopes(stepped, step)
            else:
                check_slopes(stepped, step)
        write_json(ROOT / "slope-controls.result.json", {
            "verdict": "PASS",
            "checks": ["flat", "linear growth rejected", "exact limits",
                       "one byte over each limit rejected", "missing 100000 row rejected",
                       "one counter step allowed, one byte more rejected"],
        })

    def test_01_crash_records_the_work_exit(self) -> None:
        row = run_child("deliberate-crash", [
            sys.executable, "-I", "-c",
            "import os, signal; os.kill(os.getpid(), signal.SIGKILL)",
        ], [])
        self.assertEqual(row["exit_code"], -signal.SIGKILL, child_diagnostics(row))
        exit_file = Path(row["exit_file"])
        list_paths("deliberate crash marker read", [exit_file])
        self.assertEqual(int(exit_file.read_text(encoding="ascii")), -signal.SIGKILL)
        self.assertEqual(row["pid"], row["waited_pid"])
        pass_row(row, check="wait4 observed the deliberate SIGKILL and wrote its nonzero exit")

    def test_02_peak_rss_is_bounded(self) -> None:
        if sys.platform == "darwin":
            reason = "Linux CI owns the RSS slope gate; macOS allocator RSS is not this gate"
            print("SKIP memory row: " + reason, flush=True)
            self.skipTest(reason)
        self.assertTrue(sys.platform.startswith("linux"), "RSS gate requires Linux CI")
        self.assertTrue(hasattr(os, "wait4"), "Linux RSS gate must run with os.wait4")
        samples = []
        smallest_row_bytes = None
        retention_guard = {}
        for trials in COUNTS:
            row = run_child(f"rss-{trials}", self.command(trials), [PLUGIN, MANIFEST, CSV])
            self.completed_document(row, trials)
            if trials == 1_000:
                smallest_row_bytes = row["smallest_trial_row_bytes"]
                retention_guard.update(
                    trial_rows_at_1000=row["trial_rows"],
                    distinct_trial_ids_at_1000=row["distinct_trial_ids"],
                    smallest_trial_row_bytes_at_1000=smallest_row_bytes)
            elif trials == 100_000:
                self.assertIsNotNone(smallest_row_bytes, "missing 1,000-trial row-size evidence")
                stdout, = list_paths("retention stdout size read", [Path(row["stdout"])])
                stdout_bytes = stdout.stat().st_size
                # Integer comparison: stdout must exceed N times half the smallest 1,000-run row.
                self.assertGreater(
                    2 * stdout_bytes, trials * smallest_row_bytes,
                    f"{stdout_bytes} stdout bytes must exceed {trials} times half of "
                    f"the smallest 1,000-trial row ({smallest_row_bytes} bytes)")
                row.update(stdout_size_bytes=stdout_bytes,
                           smallest_trial_row_bytes_at_1000=smallest_row_bytes)
                retention_guard["stdout_size_bytes_at_100000"] = stdout_bytes
            samples.append((trials, row["peak_rss_bytes"]))
            pass_row(row, trials_completed=trials, check="complete CLI document and ordered rows")
        values = slopes(samples)
        print("\ntrials\tpeak RSS (bytes)\tslope (bytes/trial)", flush=True)
        for index, (trials, peak) in enumerate(samples):
            slope = "-" if index == 0 else f"{values[index - 1]:.9f}"
            print(f"{trials}\t{peak}\t{slope}", flush=True)
        step = counter_step(os.cpu_count())
        evidence = {
            "samples": [{"trials": trials, "peak_rss_bytes": peak} for trials, peak in samples],
            "slopes_bytes_per_trial": values,
            "limits_bytes_per_trial": list(SLOPE_LIMITS),
            "counter_step_bytes": step,
            "retention_guard": retention_guard,
            "verdict": "FAIL",
        }
        write_json(ROOT / "memory.result.json", evidence)
        try:
            check_slopes(samples, step)
            evidence["verdict"] = "PASS"
            write_json(ROOT / "memory.result.json", evidence)
        finally:
            append_memory_summary(evidence)

    def test_03_trials_file_bytes_match_result(self) -> None:
        trials_file = ROOT / "equality.trials.jsonl"
        final = ROOT / "equality.final.json"
        row = run_child("equality-1000", self.command(
            1_000, "--trials-file", str(trials_file), "--output", str(final)),
            [PLUGIN, MANIFEST, CSV], outputs=[trials_file, final])
        self.completed_document(row, 1_000)
        stdout = Path(row["stdout"])
        list_paths("byte equality read", [trials_file, final, stdout])
        result_bytes = stdout.read_bytes()
        self.assertEqual(final.read_bytes(), result_bytes)
        ndjson = trials_file.read_bytes()
        self.assertTrue(ndjson.endswith(b"\n"))
        rows = ndjson.splitlines(keepends=True)
        self.assertEqual(len(rows), 1_000)
        expected = b"".join(
            b"    " + line[:-1] + (b",\n" if index + 1 < len(rows) else b"\n")
            for index, line in enumerate(rows)
        )
        start = result_bytes.index(b'  "trials": [\n') + len(b'  "trials": [\n')
        end = result_bytes.index(b"  ]", start)
        # No JSON decoding or reserialization in this comparison: every row byte is observed.
        self.assertEqual(result_bytes[start:end], expected)
        pass_row(row, trials_completed=1_000,
                 check="raw trials-file rows equal the final array bytes; stdout equals output")

    def test_04_output_alias_refused_before_writing(self) -> None:
        shared = ROOT / "shared-output-and-trials.json"
        row = run_child("output-alias-1000", self.command(
            1_000, "--trials-file", str(shared), "--output", str(shared)),
            [PLUGIN, MANIFEST, CSV], outputs=[shared])
        self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
        stdout, stderr = list_paths("output alias refusal", [Path(row["stdout"]), Path(row["stderr"])])
        result = json.loads(stdout.read_bytes())
        self.assertEqual(result["failure"]["code"], "hpo_cli_usage")
        self.assertEqual(result["failure"]["exit_code"], 1)
        self.assertNotIn("trials", result)
        for name in ("--output", "--trials-file", str(shared)):
            self.assertIn(name, stderr.read_text(encoding="utf-8"))
        self.assertFalse(shared.exists())
        pass_row(row, check="neither writer opened the shared destination")

    def test_05_spool_failures_are_typed_refusals(self) -> None:
        missing = ROOT / "missing-spool-directory"
        row = run_child("spool-create-refused", self.command(10),
                        [PLUGIN, MANIFEST, CSV], tmpdir=missing)
        self.assert_output_refusal(row)
        if sys.platform.startswith("linux"):
            full = Path("/dev/full")
            row = run_child("trials-file-write-refused",
                            self.command(10, "--trials-file", str(full)),
                            [PLUGIN, MANIFEST, CSV], outputs=[full])
            stdout, stderr = list_paths(
                "ordered trials-file failure read", [Path(row["stdout"]), Path(row["stderr"])])
            self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
            document = json.loads(stdout.read_bytes())
            self.assertEqual(document["failure"], {
                "origin": "hpo", "code": "hpo_output_io_failed", "args": {}, "exit_code": 1,
            })
            self.assertIn("failed writing terminal trial to --trials-file",
                          stderr.read_text(encoding="utf-8"))
            # The parent still published the archived terminal table after an ordered stream
            # failed. This is independent of a refusal to create or complete the all-mode spool.
            self.assertTrue(document["ok"])
            self.assertEqual(document["stop_reason"], "cancelled")
            self.assertEqual(document["trials_out"], "all")
            self.assertGreater(document["trials_completed"], 0)
            self.assertLessEqual(document["trials_completed"], 10)
            self.assertEqual(len(document["trials"]), document["trials_completed"])
            self.assertEqual([trial["trial_id"] for trial in document["trials"]],
                             list(range(document["trials_completed"])))
            self.assertTrue(all(trial["status"] == "ok" for trial in document["trials"]))
            pass_row(row, trials_completed=document["trials_completed"],
                     check="parent ordered-stream failure keeps the complete terminal array")

    def test_06_default_all_does_not_backpressure_completions(self) -> None:
        """Mutation control: a default all-mode run must refill the free rolling worker."""
        lengths = [2, 1, 3, 5, 7, 9, 11, 13]
        candidates, bars = list_paths(
            "rolling guard fixture write", [ROOT / "rolling.candidates.jsonl",
                                           ROOT / "rolling.bars.csv"])
        candidates.write_text(
            "".join(json.dumps({"Length": length}, separators=(",", ":")) + "\n"
                    for length in lengths), encoding="utf-8")
        bars.write_text(
            "timestamp,open,high,low,close,volume\n"
            + "".join(f"{1700000000000 + index * 60000},100,102,99,101,10\n"
                      for index in range(64)), encoding="utf-8")
        command = [
            str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv", str(bars),
            "--objective", "metrics.all.net_profit", "--sampler", "candidates",
            "--max-trials", str(len(lengths)), "--seed", "90210", "--workers", "2",
            "--input-tf", "1", "--script-tf", "5", "--chart-timezone", "Asia/Taipei",
            "--bar-magnifier", "true", "--magnifier-samples", "6",
            "--magnifier-distribution", "triangle", "--fixed-input", "BatchPrefixTest", "1",
            "--int-dim", "Length", "1", "100", "1", "--trials-out", "all",
            "--schedule", "rolling", "--candidates", str(candidates),
            "--fixed-input", "BatchPrefixJitter", "0",
            "--fixed-input", "SequenceDelayMs", "1000,15",
        ]
        self.assertNotIn("--trials-file", command)
        self.assertNotIn("--progress-fd", command)
        row = run_child("default-all-rolling", command, [PLUGIN, MANIFEST, bars, candidates])
        stdout, = list_paths("rolling guard document read", [Path(row["stdout"])])
        self.assertEqual(row["exit_code"], 0, child_diagnostics(row))
        document = json.loads(stdout.read_bytes())
        self.assertTrue(document["ok"])
        self.assertNotIn("failure", document)
        self.assertEqual(document["trials_out"], "all")
        self.assertEqual(document["trials_completed"], len(lengths))
        self.assertEqual(document["completion_order"], [1, 2, 3, 4, 5, 6, 7, 0])
        self.assertEqual(document["completed_before"], [0, 0, 1, 2, 3, 4, 5, 6])
        self.assertEqual([trial["trial_id"] for trial in document["trials"]],
                         list(range(len(lengths))))
        self.assertEqual([trial["parameters"]["Length"] for trial in document["trials"]], lengths)
        self.assertEqual(document["candidate_list"]["evaluated"], len(lengths))
        self.assertTrue(all(trial["status"] == "ok" for trial in document["trials"]))
        pass_row(row, trials_completed=len(lengths),
                 completion_order=document["completion_order"],
                 completed_before=document["completed_before"],
                 check="all-mode spool never blocks rolling completion behind trial zero")

    def test_07_default_all_keeps_candidate_list_id_gaps(self) -> None:
        # Two occurrences hang; the watchdog records one timeout while the other has no row.
        # The quick first/last positions leave an interior hole whichever hang times out first.
        lengths = [1, 2, 2, 3]
        candidates, = list_paths(
            "candidate gap list write", [ROOT / "gaps.candidates.jsonl"])
        candidates.write_text(
            "".join(json.dumps({"Length": length}, separators=(",", ":")) + "\n"
                    for length in lengths), encoding="utf-8")
        command = [
            str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv", str(CSV),
            "--objective", "metrics.all.net_profit", "--sampler", "candidates",
            "--candidates", str(candidates), "--workers", "4",
            "--input-tf", "1", "--script-tf", "5",
            "--bar-magnifier", "true", "--magnifier-samples", "6",
            "--magnifier-distribution", "triangle",
            "--int-dim", "Length", "1", "100", "1",
            "--fixed-input", "HangAtLength", "2", "--trial-timeout-seconds", "0.5",
        ]
        row = run_child("default-all-candidate-gaps", command, [PLUGIN, MANIFEST, CSV, candidates])
        stdout, = list_paths("candidate gap document read", [Path(row["stdout"])])
        self.assertEqual(row["exit_code"], 3, child_diagnostics(row))
        document = json.loads(stdout.read_bytes())
        self.assertTrue(document["ok"])
        self.assertNotIn("failure", document)
        self.assertEqual(document["trials_out"], "all")
        self.assertEqual(document["stop_reason"], "trial_timeout")
        self.assertEqual(document["trials_completed"], 3)
        block = document["candidate_list"]
        self.assertEqual(block["count"], len(lengths))
        self.assertEqual(block["evaluated"], 3)
        self.assertEqual(block["scored"], 2)
        self.assertFalse(block["complete"])
        self.assertEqual(len(block["unevaluated_ranges"]), 1)
        missing, last = block["unevaluated_ranges"][0]
        self.assertEqual(missing, last)
        self.assertIn(missing, (1, 2))
        evaluated_ids = [position for position in range(len(lengths)) if position != missing]
        trials = document["trials"]
        self.assertEqual([trial["trial_id"] for trial in trials], evaluated_ids)
        self.assertEqual([trial["trial_id"] for trial in trials if trial["status"] == "ok"], [0, 3])
        self.assertEqual(
            [trial["trial_id"] for trial in trials if trial["status"] == "trial_timeout"],
            [position for position in (1, 2) if position != missing])
        self.assertEqual([trial["parameters"]["Length"] for trial in trials],
                         [lengths[position] for position in evaluated_ids])
        pass_row(row, trials_completed=3, evaluated_ids=evaluated_ids,
                 unevaluated_ranges=block["unevaluated_ranges"],
                 check="default all-mode rows equal evaluated candidate positions with an ID gap")

    def mapped_fixture(self, label: str) -> tuple[Path, Path, bytes]:
        directory, binary, sidecar = list_paths("mapped fixture write", [
            ROOT / label, ROOT / label / "bars.bin", ROOT / label / "bars.bin.json"])
        directory.mkdir()
        data = b"".join(struct.pack("<5dq", 100.0, 102.0, 99.0, 101.0, 10.0,
                                    1700000000000 + index * 60000) for index in range(2))
        binary.write_bytes(data)
        # An old mtime makes an in-place write observable even on a coarse-mtime filesystem.
        os.utime(binary, ns=(1600000000000000000, 1600000000000000000))
        write_json(sidecar, {
            "format": "pf_bar_t/v1", "record_size": 48, "symbol": "TEST:BIN", "tf": "1",
            "count": 2, "first_ts": 1700000000000, "last_ts": 1700000060000,
            "sha256": hashlib.sha256(data).hexdigest(),
        })
        return binary, sidecar, data

    def mapped_command(self, binary: Path, *extra: str) -> list[str]:
        return [
            str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv-bin", str(binary),
            "--objective", "metrics.all.net_profit", "--sampler", "grid",
            "--seed", "17", "--workers", "1", "--max-trials", "2",
            "--input-tf", "1", "--script-tf", "5",
            "--bar-magnifier", "true", "--magnifier-samples", "6",
            "--magnifier-distribution", "triangle",
            "--int-dim", "Length", "1", "2", "1",
            "--fixed-input", "ChartBarsTest", "1", *extra,
        ]

    def mapped_update(self, label: str, *, replace: bool, timeout: bool = False,
                      verification: str = "full", metadata_only: bool = False,
                      hard_link: bool = False, restore_mtime: bool = False,
                      control: bool = False) -> tuple[dict, bytes]:
        binary, sidecar, data = self.mapped_fixture(label)
        replacement, = list_paths("mapped replacement write", [binary.with_name("next.bin")])
        changed = struct.pack("<5dq", 100.0, 102.0, 99.0, 100.5, 10.0, 1700000000000)
        progress_read, progress_write = os.pipe()
        entered_read, entered_write = os.pipe()
        release_read, release_write = os.pipe()
        descriptors = {progress_read, progress_write, entered_read, entered_write,
                       release_read, release_write}
        progress = bytearray()
        reflects: bool | None = None

        def close_descriptor(descriptor: int) -> None:
            os.close(descriptor)
            descriptors.remove(descriptor)

        def read_event(descriptor: int, delimiter: bytes) -> bytes:
            observed = bytearray()
            deadline = time.monotonic() + 30.0
            while not observed.endswith(delimiter):
                remaining = deadline - time.monotonic()
                self.assertGreater(remaining, 0.0, "mapped-update event did not arrive")
                ready, _, _ = select.select([descriptor], [], [], remaining)
                self.assertTrue(ready, "mapped-update event timed out")
                chunk = os.read(descriptor, 65536)
                self.assertTrue(chunk, "child closed the event pipe before admission")
                observed.extend(chunk)
            return bytes(observed)

        def update_after_progress(_child: subprocess.Popen) -> None:
            nonlocal reflects
            for descriptor in (progress_write, entered_write, release_read):
                close_descriptor(descriptor)
            progress.extend(read_event(progress_read, b"\n"))
            first = json.loads(progress)
            self.assertEqual(first["trial_id"], 0)
            self.assertEqual(first["status"], "ok")
            self.assertEqual(read_event(entered_read, b"G"), b"G")
            # The first row proves the mapping was loaded; the second trial's gate keeps
            # render_results out of reach until the update or control check is complete.
            # The control uses its own original-data fixture and the same gate, with no update.
            if control:
                list_paths("mapped original-data control read", [binary, sidecar])
                self.assertEqual(binary.read_bytes(), data)
                self.assertEqual(json.loads(sidecar.read_bytes())["sha256"],
                                 hashlib.sha256(data).hexdigest())
            elif metadata_only or hard_link:
                list_paths("mapped metadata update",
                           [binary, replacement] if hard_link else [binary])
                before = binary.stat()
                if hard_link:
                    os.link(binary, replacement)
                else:
                    mode = stat.S_IMODE(before.st_mode) ^ stat.S_IXUSR
                    os.chmod(binary, mode)
                after = binary.stat()
                self.assertEqual(after.st_dev, before.st_dev)
                self.assertEqual(after.st_ino, before.st_ino)
                self.assertEqual(after.st_size, before.st_size)
                self.assertEqual(after.st_mtime_ns, before.st_mtime_ns)
                self.assertNotEqual(after.st_ctime_ns, before.st_ctime_ns,
                                    "metadata control must change ctime")
                self.assertEqual(after.st_nlink, before.st_nlink + int(hard_link))
                self.assertEqual(stat.S_IMODE(after.st_mode),
                                 stat.S_IMODE(before.st_mode) if hard_link else mode)
                self.assertEqual(binary.read_bytes(), data)
            elif replace:
                list_paths("mapped rename-over update", [binary, replacement])
                with binary.open("rb") as held:
                    before = os.fstat(held.fileno())
                    replacement.write_bytes(changed + data[48:])
                    os.replace(replacement, binary)
                    after = os.fstat(held.fileno())
                    self.assertEqual(after.st_dev, before.st_dev)
                    self.assertEqual(after.st_ino, before.st_ino)
                    self.assertEqual(after.st_size, before.st_size)
                    self.assertEqual(after.st_mtime_ns, before.st_mtime_ns)
                    self.assertNotEqual(after.st_ctime_ns, before.st_ctime_ns,
                                        "rename-over control must change held-inode ctime")
                    self.assertEqual(held.read(), data)
            elif restore_mtime:
                list_paths("mapped mtime-restoring rewrite", [binary, sidecar])
                before = binary.stat()
                metadata = sidecar.read_bytes()
                self.assertEqual(json.loads(metadata)["sha256"], hashlib.sha256(data).hexdigest())
                probe_fd = os.open(binary, os.O_RDONLY)
                try:
                    probe_mapping = mmap.mmap(probe_fd, 0, flags=mmap.MAP_PRIVATE,
                                              prot=mmap.PROT_READ)
                    try:
                        # Fault the original bytes before the write, as the child already has.
                        self.assertEqual(probe_mapping[:48], data[:48])
                        with binary.open("r+b") as output:
                            self.assertEqual(output.write(changed), 48)
                        os.utime(binary, ns=(before.st_atime_ns, before.st_mtime_ns))
                        mapped_record = probe_mapping[:48]
                        self.assertIn(mapped_record, (data[:48], changed),
                                      "private mapping probe returned unexpected bytes")
                        reflects = mapped_record == changed
                    finally:
                        probe_mapping.close()
                finally:
                    os.close(probe_fd)
                after = binary.stat()
                self.assertEqual(after.st_dev, before.st_dev)
                self.assertEqual(after.st_ino, before.st_ino)
                self.assertEqual(after.st_size, before.st_size)
                self.assertEqual(after.st_mtime_ns, before.st_mtime_ns)
                self.assertNotEqual(after.st_ctime_ns, before.st_ctime_ns,
                                    "mtime-restoring rewrite must change ctime")
                self.assertEqual(binary.read_bytes(), changed + data[48:])
                self.assertEqual(sidecar.read_bytes(), metadata,
                                 "sidecar must still describe the original bytes")
            else:
                with binary.open("r+b") as output:
                    self.assertEqual(output.write(changed), 48)
            if not timeout:
                self.assertEqual(os.write(release_write, b"R"), 1)
            # Drain the remaining row as an event too, so even a small pipe cannot block
            # the progress writer while run_child waits for the work's exit.
            terminal = json.loads(read_event(progress_read, b"\n"))
            self.assertEqual(terminal["trial_id"], 1)
            self.assertEqual(terminal["status"], "trial_timeout" if timeout else "ok")

        extra = (
            "--verify-bin", verification,
            "--progress-fd", str(progress_write),
            "--fixed-input", "GateAtLength", "2",
            "--fixed-input", "GateEnteredFd", str(entered_write),
            "--fixed-input", "GateReleaseFd", str(release_read),
            "--fixed-input", "SequenceDelayMs", "0,20",
        )
        if timeout:
            extra += ("--trial-timeout-seconds", "2")
        try:
            row = run_child(
                label, self.mapped_command(binary, *extra), [PLUGIN, MANIFEST, binary, sidecar],
                outputs=[replacement] if replace or hard_link else [],
                pass_fds=(progress_write, entered_write, release_read),
                after_start=update_after_progress)
        finally:
            for descriptor in tuple(descriptors):
                close_descriptor(descriptor)
        stdout, stderr = list_paths(
            "mapped-update result read", [Path(row["stdout"]), Path(row["stderr"])])
        result_bytes = stdout.read_bytes()
        document = json.loads(result_bytes)
        if restore_mtime:
            self.assertIsNotNone(reflects, "private mapping probe did not complete")
            probe = "reflects" if reflects else "original"
            branch = ("MAPPING-REFLECTED (probe): refused" if reflects else
                      "MAPPING-ORIGINAL (probe): accepted, results identical to control")
            branch += f"; probe={probe}"
            row.update(probe=probe, branch=branch)
            write_json(Path(row["result_file"]), row)
        if (replace or metadata_only or hard_link or control or
                (restore_mtime and not reflects)):
            self.assertEqual(row["exit_code"], 0, child_diagnostics(row))
            self.assertTrue(document["ok"])
            self.assertNotIn("failure", document)
            self.assertEqual(document["trials_completed"], 2)
            self.assertEqual([trial["trial_id"] for trial in document["trials"]], [0, 1])
            self.assertEqual([trial["status"] for trial in document["trials"]], ["ok", "ok"])
            if restore_mtime:
                control_row, control_bytes = self.mapped_update(
                    f"{label}-control", replace=False, verification=verification, control=True)

                def trial_rows(payload: bytes) -> bytes:
                    marker = b'  "trials": [\n'
                    start = payload.index(marker) + len(marker)
                    return payload[start:payload.index(b"\n  ]", start) + 1]

                # render_trial has no timing or process-ID fields. Compare every row byte,
                # including trial IDs, against the independent original-data control.
                self.assertEqual(
                    trial_rows(result_bytes), trial_rows(control_bytes),
                    "accepted mtime-restoring rewrite differs from the original-data control")
                row.update(control_result_file=control_row["result_file"],
                           compared_trial_fields="all (raw row bytes)", excluded_trial_fields=[])
            else:
                # Length contributes one point; these runs keep the original mapped bytes.
                self.assertEqual(document["trials"][1]["objective"],
                                 document["trials"][0]["objective"] + 1.0)
        else:
            self.assertEqual(row["exit_code"], 3 if timeout else 1, child_diagnostics(row))
            self.assertEqual(document["failure"]["code"], "hpo_dataset_invalid")
            self.assertEqual(document["failure"]["exit_code"], row["exit_code"])
            self.assertIn("changed while mapped", stderr.read_text(encoding="utf-8"))
            self.assertNotIn("trials", document)
        if restore_mtime:
            print(branch, flush=True)
            pass_row(row, first_progress_trial_id=0, branch=branch,
                     check="mtime-restoring rewrite refuses reflected bytes or matches control")
        else:
            pass_row(row, first_progress_trial_id=0,
                     check="original-data control with the same trial gate" if control else
                           "chmod keeps the mapping" if metadata_only else
                           "new hard link keeps the mapping" if hard_link else
                           "rename-over keeps the mapping" if replace else
                           "in-place rewrite refused before timeout/result publication")
        return row, result_bytes

    def test_08_mapped_rewrite_is_refused_before_publication(self) -> None:
        # T1/F3: both verification modes must detect changes after the load-time checks.
        for mode in ("full", "sidecar"):
            with self.subTest(mode=mode):
                self.mapped_update(f"mapped-in-place-rewrite-{mode}", replace=False,
                                   verification=mode)

    def test_09_mapped_rename_over_keeps_the_original_inode(self) -> None:
        # T1's independent positive row: the path changes; the mapped inode does not.
        for mode in ("full", "sidecar"):
            with self.subTest(mode=mode):
                self.mapped_update(f"mapped-rename-over-{mode}", replace=True,
                                   verification=mode)

    def test_10_mapped_rewrite_is_refused_on_timeout(self) -> None:
        for mode in ("full", "sidecar"):
            with self.subTest(mode=mode):
                self.mapped_update(f"mapped-timeout-rewrite-{mode}", replace=False, timeout=True,
                                   verification=mode)

    def test_11_mapped_input_aliases_are_usage_refusals(self) -> None:
        # T2/F7: each run has its own valid fixture, even against a truncating parent binary.
        for option in ("--trials-file", "--output", "--scheduler-stats"):
            for target_name in ("bars", "sidecar"):
                for alias_kind in ("same", "lexical", "hardlink", "symlink"):
                    label = f"mapped-alias-{option[2:]}-{target_name}-{alias_kind}"
                    with self.subTest(option=option, target=target_name, alias=alias_kind):
                        binary, sidecar, data = self.mapped_fixture(label)
                        metadata = sidecar.read_bytes()
                        target = binary if target_name == "bars" else sidecar
                        destination = target
                        if alias_kind == "lexical":
                            # stat fails through the missing component; lexical normalization
                            # still identifies the protected input before any writer is opened.
                            destination = target.parent / "absent" / ".." / target.name
                        elif alias_kind in ("hardlink", "symlink"):
                            destination = target.with_name("alias")
                            list_paths("alias creation", [target, destination])
                            if alias_kind == "hardlink":
                                os.link(target, destination)
                            else:
                                destination.symlink_to(target)
                        row = run_child(label, self.mapped_command(
                            binary, option, str(destination)), [PLUGIN, MANIFEST, binary, sidecar],
                            outputs=[destination])
                        stdout, = list_paths("alias refusal read", [Path(row["stdout"])])
                        self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
                        document = json.loads(stdout.read_bytes())
                        self.assertEqual(document["failure"]["code"], "hpo_cli_usage")
                        self.assertEqual(document["failure"]["exit_code"], 1)
                        self.assertNotIn("trials", document)
                        list_paths("protected input bytes read", [binary, sidecar])
                        self.assertEqual(binary.read_bytes(), data)
                        self.assertEqual(sidecar.read_bytes(), metadata)
                        pass_row(row, check="output alias refused before either input is written")

    def test_12_csv_verify_bin_requires_binary_input(self) -> None:
        # T3/F8: an explicit default mode must be refused just like sidecar mode.
        for mode in ("sidecar", "full"):
            with self.subTest(mode=mode):
                row = run_child(f"csv-verify-bin-{mode}",
                                self.command(2, "--verify-bin", mode), [PLUGIN, MANIFEST, CSV])
                stdout, stderr = list_paths(
                    "CSV verification refusal read", [Path(row["stdout"]), Path(row["stderr"])])
                self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
                document = json.loads(stdout.read_bytes())
                self.assertEqual(document["failure"]["code"], "hpo_cli_usage")
                self.assertEqual(document["failure"]["exit_code"], 1)
                self.assertIn("--verify-bin requires --ohlcv-bin",
                              stderr.read_text(encoding="utf-8"))
                pass_row(row, check="CSV cannot silently ignore an explicit --verify-bin")

    def test_13_output_dev_null_uses_a_writable_spool_directory(self) -> None:
        # T4/F6: guard for fix6; green on bb327ed by design.
        if os.geteuid() == 0:
            reason = "root can create a spool in /dev; this row requires a non-root user"
            print("SKIP /dev/null spool row: " + reason, flush=True)
            write_json(ROOT / "output-dev-null.result.json", {"verdict": "SKIP", "reason": reason})
            self.skipTest(reason)
        target = Path("/dev/null")
        row = run_child("output-dev-null", self.command(2, "--output", str(target)),
                        [PLUGIN, MANIFEST, CSV], outputs=[target])
        self.completed_document(row, 2)
        pass_row(row, check="--trials-out all --output /dev/null uses the writable TMPDIR")

    def test_14_output_sink_failure_names_output(self) -> None:
        if not sys.platform.startswith("linux"):
            reason = "/dev/full destination failure requires Linux"
            print("SKIP output sink row: " + reason, flush=True)
            self.skipTest(reason)
        full = Path("/dev/full")
        trials_file = ROOT / "output-dev-full.trials.jsonl"
        row = run_child("output-dev-full", self.command(
            100, "--output", str(full), "--trials-file", str(trials_file)),
            [PLUGIN, MANIFEST, CSV], outputs=[full, trials_file])
        stdout, stderr, trials_file = list_paths("output sink failure read", [
            Path(row["stdout"]), Path(row["stderr"]), trials_file])
        self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
        document = json.loads(stdout.read_bytes())
        self.assertEqual(document["failure"], {
            "origin": "hpo", "code": "hpo_output_io_failed", "args": {}, "exit_code": 1,
        })
        self.assertNotIn("trials", document)
        diagnostic = stderr.read_text(encoding="utf-8")
        self.assertIn("failed writing output file: /dev/full", diagnostic)
        self.assertNotIn("terminal trial spool", diagnostic)
        trials = [json.loads(line) for line in trials_file.read_bytes().splitlines()]
        self.assertEqual([trial["trial_id"] for trial in trials], list(range(100)))
        self.assertTrue(all(trial["status"] == "ok" for trial in trials))
        pass_row(row, trials_completed=len(trials),
                 check="destination failure names /dev/full, with all terminal rows observed")

    def truncate_spool_after_publication_stalls(self, child: subprocess.Popen) -> None:
        deadline = time.monotonic() + 30.0
        data_fd = None
        publication_stalled = False
        while time.monotonic() < deadline:
            data_fd = deleted_terminal_spool_data_fd(child.pid)
            _, writable, _ = select.select([], [child.stdout_pipe_write_fd], [], 0.0)
            if data_fd is not None and not writable:
                publication_stalled = True
                break
            if os.waitid(os.P_PID, child.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT) is not None:
                self.fail("child exited before publication stdout became full")
            time.sleep(0.01)
        if data_fd is None:
            self.fail("anonymous terminal spool data fd did not appear")
        if not publication_stalled:
            self.fail("publication stdout did not become full before the deadline")
        data_path, target = data_fd
        list_paths("publication failure terminal-data fd", [data_path])
        self.assertIn(".pineforge-hpo-trials-data-", target)
        self.assertTrue(target.endswith(" (deleted)"), target)
        self.assertGreater(data_path.stat().st_size, 64 * 1024,
                           "terminal rows must exceed a 64 KiB publication pipe")
        os.truncate(data_path, 0)

    def test_18_publication_failure_writes_no_second_document(self) -> None:
        if not sys.platform.startswith("linux"):
            reason = "publication-after-first-byte control requires Linux /proc and pipes"
            print("SKIP publication failure row: " + reason, flush=True)
            self.skipTest(reason)

        row = run_child(
            "publication-failure-after-first-byte", self.command(1_000),
            [PLUGIN, MANIFEST, CSV],
            after_start=self.truncate_spool_after_publication_stalls, pipe_stdout=True)
        stdout, stderr = list_paths(
            "publication failure result read", [Path(row["stdout"]), Path(row["stderr"])])
        self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
        result = stdout.read_bytes()
        self.assertGreater(len(result), 0, "publication wrote no first byte")
        self.assertEqual(result.count(b'{\n  "schema_version": 1'), 1,
                         "publication produced more than one result document")
        self.assertNotIn(b'{"schema_version":1,"ok":false,"failure":', result,
                         "publication appended a second typed failure document")
        diagnostic = stderr.read_text(encoding="utf-8")
        self.assertIn("failed reading terminal trial spool", diagnostic)
        pass_row(row, stdout_bytes=len(result),
                 check="a post-publication typed spool failure writes one partial result only")

    def test_19_stdout_sink_failure_names_stdout(self) -> None:
        if not sys.platform.startswith("linux"):
            reason = "stdout /dev/full destination failure requires Linux"
            print("SKIP stdout sink row: " + reason, flush=True)
            self.skipTest(reason)
        full = Path("/dev/full")
        list_paths("stdout sink availability", [full])
        if not full.exists():
            reason = "stdout sink control requires the named /dev/full device"
            print("SKIP stdout sink row: " + reason, flush=True)
            write_json(ROOT / "stdout-sink-missing.result.json",
                       {"verdict": "SKIP", "reason": reason})
            self.skipTest(reason)
        for trials in (100, 1):
            with self.subTest(trials=trials):
                label = f"stdout-sink-{trials}"
                final = ROOT / f"{label}.final.json"
                row = run_child(
                    label, self.command(trials, "--output", str(final)),
                    [PLUGIN, MANIFEST, CSV], outputs=[final], stdout_sink=full)
                stderr, final = list_paths(
                    "stdout sink failure read", [Path(row["stderr"]), final])
                result = final.read_bytes()
                if trials == 1:
                    # A sub-buffer document reaches /dev/full only when stdout is flushed.
                    self.assertLess(len(result), 4 * 1024,
                                    "flush control must fit inside the 4 KiB stdio buffer")
                self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
                document = json.loads(result)
                self.assertTrue(document["ok"])
                self.assertEqual(document["trials_completed"], trials)
                self.assertEqual(len(document["trials"]), trials)
                self.assertNotIn("failure", document)
                diagnostic = stderr.read_text(encoding="utf-8")
                self.assertIn("failed writing result JSON to stdout", diagnostic)
                self.assertNotIn("terminal trial spool", diagnostic)
                pass_row(row, trials_completed=document["trials_completed"],
                         result_document_bytes=len(result),
                         check="stdout failure names stdout and leaves --output complete")

    def test_20_timeout_publication_failure_writes_no_second_document(self) -> None:
        if not sys.platform.startswith("linux"):
            reason = "timeout publication control requires Linux /proc and pipes"
            print("SKIP timeout publication failure row: " + reason, flush=True)
            self.skipTest(reason)
        # Nine completed 8 KiB payloads exceed a 64 KiB pipe before the tenth trial hangs.
        trials = 10
        command = [
            str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv", str(CSV),
            "--objective", "metrics.all.net_profit", "--sampler", "grid",
            "--seed", "17", "--workers", "1", "--batch-size", "1",
            "--schedule", "batches", "--pruner", "none",
            "--max-trials", str(trials), "--trials-out", "all",
            "--input-tf", "1", "--script-tf", "5",
            "--bar-magnifier", "true", "--magnifier-samples", "6",
            "--magnifier-distribution", "triangle",
            "--int-dim", "Length", "1", str(trials), "1",
            "--categorical-choice", "long_metadata", "x" * 8192,
            "--fixed-input", "HangAtLength", str(trials), "--trial-timeout-seconds", "1",
        ]
        row = run_child(
            "timeout-publication-failure-after-first-byte", command, [PLUGIN, MANIFEST, CSV],
            after_start=self.truncate_spool_after_publication_stalls, pipe_stdout=True)
        stdout, stderr = list_paths(
            "timeout publication failure result read",
            [Path(row["stdout"]), Path(row["stderr"])])
        self.assertEqual(row["exit_code"], 3, child_diagnostics(row))
        result = stdout.read_bytes()
        self.assertGreater(len(result), 0, "timeout publication wrote no first byte")
        self.assertEqual(result.count(b'{\n  "schema_version": 1'), 1,
                         "timeout publication produced more than one result document")
        self.assertIn(b'  "stop_reason": "trial_timeout"', result)
        self.assertNotIn(b'{"schema_version":1,"ok":false,"failure":', result,
                         "timeout publication appended a second typed failure document")
        diagnostic = stderr.read_text(encoding="utf-8")
        self.assertIn("failed reading terminal trial spool", diagnostic)
        pass_row(row, stdout_bytes=len(result),
                 check="a post-publication timeout spool failure writes one partial result only")

    def test_15_mapped_metadata_changes_keep_the_original_inode(self) -> None:
        # R1/G3: chmod alone changes ctime after the mapping was admitted.
        for mode in ("full", "sidecar"):
            with self.subTest(mode=mode):
                self.mapped_update(f"mapped-metadata-{mode}", replace=False,
                                   verification=mode, metadata_only=True)

    def test_16_mapped_new_hard_link_keeps_the_original_inode(self) -> None:
        # R2/G3: an independent row changes link count without changing mode or bytes.
        for mode in ("full", "sidecar"):
            with self.subTest(mode=mode):
                self.mapped_update(f"mapped-new-hard-link-{mode}", replace=False,
                                   verification=mode, hard_link=True)

    def test_17_mapped_mtime_restoring_rewrite_preserves_verified_results(self) -> None:
        # R3: retain the sidecar and restore mtime exactly. Refuse reflected writes; an
        # accepted private mapping must produce every row byte of an untouched control.
        for mode in ("full", "sidecar"):
            with self.subTest(mode=mode):
                self.mapped_update(f"mapped-mtime-restoring-rewrite-{mode}", replace=False,
                                   verification=mode, restore_mtime=True)

    def assert_output_refusal(self, row: dict) -> None:
        stdout = Path(row["stdout"])
        list_paths("spool refusal document read", [stdout])
        self.assertEqual(row["exit_code"], 1, child_diagnostics(row))
        document = json.loads(stdout.read_bytes())
        self.assertEqual(document["failure"]["code"], "hpo_output_io_failed")
        self.assertNotIn("trials", document, "a partial spool was published as a trial array")
        pass_row(row, check="work failure document reports hpo_output_io_failed without trials")


def main() -> int:
    global NATIVE, PLUGIN, MANIFEST, ROOT, CSV
    if len(sys.argv) < 4:
        raise SystemExit(__doc__)
    NATIVE, PLUGIN, artifact_root = list_paths(
        "test arguments", [Path(value) for value in sys.argv[1:4]])
    del sys.argv[1:4]
    MANIFEST = allowed_path(PLUGIN.parent / "manifest.json")
    list_paths("fixture manifest and artifact directory", [MANIFEST, artifact_root])
    artifact_root.mkdir(parents=True, exist_ok=True)
    ROOT = allowed_path(Path(tempfile.mkdtemp(prefix="run-", dir=artifact_root)))
    CSV = ROOT / "bars.csv"
    complete = ROOT / "RUN.COMPLETE"
    own_exit = ROOT / "suite.exit"
    list_paths("fixture and suite result files", [CSV, complete, own_exit])
    result = None
    code = 1
    try:
        CSV.write_text("timestamp,open,high,low,close,volume\n"
                       "1700000000000,100,102,99,101,10\n"
                       "1700000060000,100,102,99,101,10\n", encoding="utf-8")
        program = unittest.main(verbosity=2, failfast=True, exit=False)
        result = program.result
        # A Linux skip is a failed gate even if unittest considers the suite successful.
        linux_skips = sys.platform.startswith("linux") and bool(result.skipped)
        code = 0 if result.wasSuccessful() and not linux_skips else 1
    except BaseException:
        code = 1
        traceback.print_exc()
    finally:
        if sys.exc_info()[0] is not None:
            code = 1
        try:
            write_json(complete, {
                "verdict": "PASS" if code == 0 else "FAIL",
                "tests_run": result.testsRun if result is not None else 0,
                "failures": len(result.failures) if result is not None else 0,
                "errors": len(result.errors) if result is not None else 0,
                "skips": [(str(test), reason) for test, reason in result.skipped] if result else [],
            })
            print(f"VERDICT FILE {complete}", flush=True)
        except BaseException:
            code = 1
            raise
        finally:
            # This is this test program's own exit, including an unexpected Python failure.
            own_exit.write_text(f"{code}\n", encoding="ascii")
    return code


if __name__ == "__main__":
    sys.exit(main())
