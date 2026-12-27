#!/usr/bin/env python3
"""Black-box contracts of the two early stops, patience and the first failed trial, with an oracle
derived from ordinary CLI output.

Set PFH_NO_IMPROVEMENT_EVIDENCE to retain every command, stdout, stderr, final
document, progress stream and trial stream. No runner internals are imported.
For literal reference comparisons before release version stamping, supply both
PFH_NO_IMPROVEMENT_REFERENCE and PFH_NO_IMPROVEMENT_REFERENCE_SHA256. The tests
never fetch/build a reference or normalize version/build fields.
"""

from __future__ import annotations

import errno
import fcntl
import functools
import hashlib
import json
import math
import os
import re
from pathlib import Path
import select
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock


NATIVE: Path
PLUGIN: Path
ROOT = Path(__file__).resolve().parents[1]
UINT64_MAX = (1 << 64) - 1
VALUE_DIAGNOSTIC = (
    r"--no-improvement-trials requires (?:an unsigned 64-bit|a non-negative) integer"
)


class AdmissionError(AssertionError):
    """The intended process ordering was not established; never a product RED."""


class AdmissionWaitExpired(AdmissionError):
    """Release the blocked sink before checking for a genuine product deadline."""


class AdmissionClosed(AdmissionError):
    """The native process or its control stream ended before admission."""


class AdmissionExpired(Exception):
    """The feature period was consumed before the required ordering; retry, never pass."""

    def __init__(self, elapsed_seconds):
        self.elapsed_seconds = elapsed_seconds


class CapabilityUnavailable(Exception):
    """A named host facility could not be used for this test fixture."""

    def __init__(self, name, reason):
        self.name = name
        self.reason = reason
        super().__init__(f"{name}: {reason}")


def classify_capability_failure(capability, failure):
    """Only a named unavailable capability can produce an environment skip."""
    if (failure == "capability_unavailable"
            and capability.get("status") == "unavailable"
            and capability.get("available") is False):
        return "skip"
    return "fail"


def skip_capability(capability, reason=None):
    """Print and raise the only skip classification accepted by this admission."""
    detail = reason or capability["reason"]
    message = f"SKIP capability={capability['name']} reason={detail}"
    print(message, flush=True)
    raise unittest.SkipTest(message)


@functools.lru_cache(maxsize=1)
def report_capabilities():
    """Report host facilities; only fifo-handshake is required by late-output admission."""
    task_directory = Path(f"/proc/{os.getpid()}/task")
    reports = {}

    try:
        task_entries = list(task_directory.iterdir())
        thread_shape = bool(task_entries)
        thread_shape_reason = "per-thread task directory is listable; exact shape is not required"
    except (FileNotFoundError, PermissionError, OSError) as error:
        thread_shape = False
        thread_shape_reason = f"/proc task directory unavailable: {error}"
    reports["thread-shape"] = thread_shape, thread_shape_reason

    wchan_path = task_directory / str(os.getpid()) / "wchan"
    try:
        wchan_path.read_text(encoding="utf-8")
        wchan = True
        wchan_reason = "current thread wait-channel file is readable"
    except (FileNotFoundError, PermissionError, OSError, UnicodeError) as error:
        wchan = False
        wchan_reason = f"per-thread wait-channel file unavailable: {error}"
    reports["wchan"] = wchan, wchan_reason

    pipe_resize = False
    pipe_resize_reason = "fcntl pipe-resize operations unavailable"
    read_fd = write_fd = None
    try:
        if hasattr(fcntl, "F_GETPIPE_SZ") and hasattr(fcntl, "F_SETPIPE_SZ"):
            read_fd, write_fd = os.pipe()
            capacity = fcntl.fcntl(read_fd, fcntl.F_GETPIPE_SZ)
            fcntl.fcntl(read_fd, fcntl.F_SETPIPE_SZ, capacity)
            pipe_resize = True
            pipe_resize_reason = "F_GETPIPE_SZ and F_SETPIPE_SZ accepted a pipe capacity"
    except (OSError, ValueError) as error:
        pipe_resize_reason = f"pipe-resize operation unavailable: {error}"
    finally:
        if read_fd is not None:
            os.close(read_fd)
        if write_fd is not None:
            os.close(write_fd)
    reports["pipe-resize"] = pipe_resize, pipe_resize_reason

    reports["fifo-handshake"] = probe_fifo_handshake()

    result = {}
    for name in ("wchan", "pipe-resize", "thread-shape", "fifo-handshake"):
        available, reason = reports[name]
        capability = {
            "name": name,
            "status": "available" if available else "unavailable",
            "available": available,
            "reason": reason,
            "platform": sys.platform,
        }
        result[name] = capability
        print("NO_IMPROVEMENT_CAPABILITY " + json.dumps(capability, sort_keys=True),
              flush=True)
    return result


def retry_expired_admission(run):
    """Only an admitted attempt can pass; retain every expired attempt's evidence.

    First establish the same event without a product timeout, then give the
    feature three seconds plus twice that admission cost. If it still prevents
    admission, budget the next run from the entire observed attempt. There
    is no retry count limit; missing protocol events have a bounded admission wait.
    """
    @functools.wraps(run)
    def retry(self, *args):
        product_seconds = 3.0
        if args[-1] in {"deadline", "watchdog", "watchdog-progress-error"}:
            admission_seconds = run(self, *args, product_seconds=0.0, attempt=0)
            product_seconds += 2 * admission_seconds
        attempt = 1
        while True:
            try:
                return run(self, *args, product_seconds=product_seconds, attempt=attempt)
            except AdmissionExpired as error:
                product_seconds = 2 * max(product_seconds, error.elapsed_seconds)
                attempt += 1
    return retry


def wait_for_output(child, directory):
    """Admission uses files for output so publication cannot block child exit."""
    child.wait()
    return (directory / "stdout").read_bytes(), (directory / "stderr").read_bytes()


def fill_nonblocking_pipe(write_fd):
    """Fill a pipe until the kernel gives the portable full-pipe signal, EAGAIN."""
    chunk = b"F" * 65536
    written = 0
    while True:
        try:
            count = os.write(write_fd, chunk)
        except BlockingIOError as error:
            if error.errno not in {errno.EAGAIN, errno.EWOULDBLOCK}:
                raise
            if written == 0:
                raise AdmissionError("pipe reported EAGAIN before accepting any bytes")
            return written
        if count <= 0:
            raise AdmissionError("non-blocking pipe accepted no bytes")
        written += count


_FIFO_CAPABILITY_ERRNOS = {
    errno.EACCES,
    errno.EPERM,
    errno.EINVAL,
    errno.ENOSYS,
    errno.ENOTTY,
    errno.ENXIO,
    getattr(errno, "ENOTSUP", errno.EINVAL),
    getattr(errno, "EOPNOTSUPP", errno.EINVAL),
}


def probe_fifo_handshake():
    """Probe the FIFO open/write path used by the portable admission fixture."""
    if not hasattr(os, "mkfifo") or not hasattr(os, "O_NONBLOCK"):
        return False, "mkfifo or O_NONBLOCK is unavailable"
    read_fd = None
    write_fd = None
    try:
        with tempfile.TemporaryDirectory(prefix="pfh-no-improvement-capability-") as directory:
            path = Path(directory) / "probe.fifo"
            os.mkfifo(path)
            read_fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
            write_fd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
            if os.write(write_fd, b"P") != 1:
                return False, "FIFO handshake did not round-trip one byte"
            readable, _, _ = select.select([read_fd], [], [])
            if not readable or os.read(read_fd, 1) != b"P":
                return False, "FIFO handshake did not round-trip one byte"
    except (AttributeError, NotImplementedError) as error:
        return False, str(error)
    except OSError as error:
        if error.errno in _FIFO_CAPABILITY_ERRNOS:
            return False, error.strerror or str(error)
        raise
    finally:
        if read_fd is not None:
            os.close(read_fd)
        if write_fd is not None:
            os.close(write_fd)
    return True, "FIFO create/open/nonblocking write/read succeeded"


def create_prefilled_fifo(path):
    """Create a FIFO whose nonblocking writer reached EAGAIN before the child starts."""
    if not hasattr(os, "mkfifo") or not hasattr(os, "O_NONBLOCK"):
        raise CapabilityUnavailable("fifo-handshake", "mkfifo or O_NONBLOCK is unavailable")
    read_fd = None
    fill_fd = None
    try:
        os.mkfifo(path)
        read_fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
        fill_fd = os.open(path, os.O_WRONLY | os.O_NONBLOCK)
        prefix_size = fill_nonblocking_pipe(fill_fd)
        return read_fd, prefix_size
    except (AttributeError, NotImplementedError) as error:
        raise CapabilityUnavailable("fifo-handshake", str(error)) from error
    except OSError as error:
        if error.errno in _FIFO_CAPABILITY_ERRNOS:
            raise CapabilityUnavailable(
                "fifo-handshake", f"{path}: {error.strerror or error}"
            ) from error
        raise
    finally:
        if fill_fd is not None:
            os.close(fill_fd)


def wait_for_late_output_admission(child, progress_read, trace_read, worker_exit_read,
                                  admission_deadline):
    """Require worker exit after the final stop check, plus the first progress row."""
    buffers = {progress_read: bytearray(), trace_read: bytearray(),
               worker_exit_read: bytearray()}
    while True:
        if child.poll() is not None:
            raise AdmissionClosed("child exited before the late-output control protocol")
        remaining = admission_deadline - time.monotonic()
        if remaining <= 0:
            raise AdmissionWaitExpired("late-output admission deadline expired")
        readable, _, _ = select.select(list(buffers), [], [], remaining)
        if not readable:
            raise AdmissionWaitExpired("late-output admission deadline expired")
        for descriptor in readable:
            try:
                chunk = os.read(descriptor, 65536)
            except BlockingIOError:
                continue
            if not chunk:
                raise AdmissionClosed("late-output control pipe closed before admission")
            buffers[descriptor].extend(chunk)
        progress = bytes(buffers[progress_read])
        trace = bytes(buffers[trace_read])
        worker_exit = bytes(buffers[worker_exit_read])
        if b"\n" in progress and trace.count(b"\n") >= 2 and worker_exit:
            try:
                first_progress = json.loads(progress)
                completions = [int(line) for line in trace.splitlines()]
            except (ValueError, json.JSONDecodeError) as error:
                raise AdmissionError("late-output control protocol was malformed") from error
            if completions != [0, 1]:
                raise AdmissionError(
                    f"late-output fixture completion protocol was {completions!r}, expected [0, 1]"
                )
            if worker_exit != b"J":
                raise AdmissionError(f"late-output worker-exit protocol was {worker_exit!r}")
            if child.poll() is not None:
                raise AdmissionClosed("child exited after the late-output control protocol")
            return progress, trace, completions, first_progress


def wait_for_sigterm_delivery(child, signal_read):
    """Acknowledge only after the native cooperative SIGTERM handler has returned."""
    if child.poll() is not None:
        raise AdmissionError("child exited before SIGTERM delivery acknowledgement")
    readable, _, _ = select.select([signal_read], [], [], 30.0)
    if not readable:
        raise AdmissionError("SIGTERM delivery acknowledgement timed out")
    token = os.read(signal_read, 65536)
    if token != b"T":
        raise AdmissionError(f"SIGTERM delivery protocol was {token!r}, expected b'T'")
    return token


def drain_output_pipes(progress_read, trace_read, fifo_read, progress_prefix, trace_prefix):
    """Drain protocol and product streams after release without a timed reader."""
    buffers = {
        progress_read: bytearray(progress_prefix),
        trace_read: bytearray(trace_prefix),
        fifo_read: bytearray(),
    }
    descriptors = list(buffers)
    while descriptors:
        readable, _, _ = select.select(descriptors, [], [])
        for descriptor in readable:
            try:
                chunk = os.read(descriptor, 65536)
            except BlockingIOError:
                continue
            if chunk:
                buffers[descriptor].extend(chunk)
                continue
            descriptors.remove(descriptor)
    return (bytes(buffers[progress_read]), bytes(buffers[trace_read]),
            bytes(buffers[fifo_read]))


def supplied_reference():
    path = os.environ.get("PFH_NO_IMPROVEMENT_REFERENCE")
    expected = os.environ.get("PFH_NO_IMPROVEMENT_REFERENCE_SHA256")
    if path is None and expected is None:
        return None
    if not path or not expected or not re.fullmatch(r"[0-9a-f]{64}", expected):
        raise AdmissionError("reference requires a caller-supplied path and SHA256")
    reference = Path(path).resolve(strict=True)
    if hashlib.sha256(reference.read_bytes()).hexdigest() != expected:
        raise AdmissionError("caller-supplied reference SHA256 mismatch")
    return reference


def expected_stop(rows, patience, batch, lag, direction="maximize"):
    """Find gaps between strict record scores in an independently completed run.

    This uses record positions and gap lengths, not the product's counter/state
    transition. The proposal frontier follows the documented batch schedule.
    The caller can pass a new-part suffix of an uninterrupted genuine result.
    """
    eligible = [
        (index, row["objective"])
        for index, row in enumerate(rows)
        if row["status"] == "ok" and row["feasible"]
        and row["objective"] is not None and math.isfinite(row["objective"])
    ]
    records = []
    for position, (index, score) in enumerate(eligible):
        earlier = [value for _, value in eligible[:position]]
        if not earlier or (score > max(earlier) if direction == "maximize"
                           else score < min(earlier)):
            records.append(index)
    if patience:
        for previous, following in zip(records, [*records[1:], len(rows)]):
            trigger = previous + patience
            if trigger < following:
                frontier = min(len(rows), (trigger // batch + lag + 1) * batch) - 1
                return rows[trigger]["trial_id"], rows[frontier]["trial_id"]
    return None, rows[-1]["trial_id"] if rows else None


def expected_failure(rows, batch, lag):
    """Find the first failed trial of an independently completed run, and the last trial that the
    documented batch schedule had already proposed when that one was fed back."""
    failed = {"engine_error", "objective_error", "constraint_error", "trial_error"}
    for index, row in enumerate(rows):
        if row["status"] in failed:
            frontier = min(len(rows), (index // batch + lag + 1) * batch) - 1
            return row["trial_id"], rows[frontier]["trial_id"]
    return None, rows[-1]["trial_id"] if rows else None


def raw_trial_array(document: bytes) -> bytes:
    # Retain the original spelling and whitespace, not a JSON reserialization.
    start = document.index(b'  "trials": [') + len(b'  "trials": ')
    end = document.index(b"\n  ]", start) + len(b"\n  ]")
    return document[start:end]


def checkpoint_mode(result):
    envelope, digest, payload = result["tpe_sampler_state"].split("\n", 2)
    if envelope != "PFHTPE2" or hashlib.sha256(payload.encode()).hexdigest() != digest:
        raise AssertionError("invalid product checkpoint envelope")
    # Existing v2 wire: signature, numerical identity, then eight integer fields.
    counters = payload.splitlines()[2].split()
    if len(counters) != 8 or counters[4] not in {"0", "1"}:
        raise AssertionError("unexpected product checkpoint counters")
    return "bounded" if counters[4] == "1" else "full"


class NoImprovementTests(unittest.TestCase):
    def setUp(self):
        retained = os.environ.get("PFH_NO_IMPROVEMENT_EVIDENCE")
        if retained:
            self.directory = Path(retained) / self._testMethodName
            self.directory.mkdir(parents=True, exist_ok=False)
        else:
            temporary = tempfile.TemporaryDirectory()
            self.addCleanup(temporary.cleanup)
            self.directory = Path(temporary.name)
        self.serial = 0
        self.csv = self.directory / "bars.csv"
        self.csv.write_text(
            "timestamp,open,high,low,close,volume\n"
            + "".join(f"{1700000000000 + i * 60000},100,102,99,101,10\n"
                      for i in range(64)), encoding="utf-8")

    def run_cli(self, *extra, sampler="grid", workers=4, batch=4, lag=0,
                budget=32, score="10", delay="0", patience=None, expected=0,
                native=None, warm=None, direction="maximize", upper=4095, trace=False):
        self.serial += 1
        directory = self.directory / f"{self.serial:03d}"
        directory.mkdir()
        final = directory / "final.json"
        progress_path = directory / "progress.jsonl"
        trials_path = directory / "trials.jsonl"
        command = [
            str(native or NATIVE), "run", "--strategy", str(PLUGIN),
            "--ohlcv", str(self.csv), "--objective", "metrics.all.net_profit",
            "--sampler", sampler, "--seed", "73", "--max-trials", str(budget),
            "--workers", str(workers), "--batch-size", str(batch),
            "--batch-lag", str(lag), "--direction", direction,
            "--int-dim", "Length", "0", str(upper), "1",
            "--input-tf", "1", "--script-tf", "5",
            "--chart-timezone", "Asia/Taipei", "--bar-magnifier", "true",
            "--magnifier-samples", "6", "--magnifier-distribution", "triangle",
            "--fixed-input", "BatchPrefixTest", "1",
            "--fixed-input", "BatchPrefixJitter", "0",
            "--fixed-input", "SequenceScore", score,
            "--fixed-input", "SequenceDelayMs", delay,
            "--output", str(final), "--trials-file", str(trials_path),
        ]
        if patience is not None:
            command += ["--no-improvement-trials", str(patience)]
        if warm is not None:
            command += ["--warm-start", str(warm)]
        command += list(extra)
        with progress_path.open("wb") as progress, (directory / "arrivals").open("ab") as arrivals:
            command += ["--progress-fd", str(progress.fileno())]
            descriptors = [progress.fileno()]
            if trace:
                command += ["--fixed-input", "CompletionTraceFd", str(arrivals.fileno())]
                descriptors.append(arrivals.fileno())
            (directory / "command.json").write_text(json.dumps(command, indent=2) + "\n")
            started = time.monotonic()
            completed = subprocess.run(command, capture_output=True,
                                       pass_fds=tuple(descriptors))
        (directory / "stdout").write_bytes(completed.stdout)
        (directory / "stderr").write_bytes(completed.stderr)
        (directory / "process.json").write_text(json.dumps({
            "returncode": completed.returncode,
            "wall_seconds": time.monotonic() - started,
        }) + "\n")
        self.assertEqual(completed.returncode, expected,
                         f"{directory}: {completed.stderr.decode(errors='replace')}")
        result = json.loads(completed.stdout)
        if "trials" not in result:
            return result, directory
        self.assertEqual(final.read_bytes(), completed.stdout)
        self.assertEqual(progress_path.read_bytes(), trials_path.read_bytes())
        rows = [json.loads(line) for line in progress_path.read_bytes().splitlines()]
        if result["trials_out"] == "all":
            self.assertEqual(rows, result["trials"])
        else:
            self.assertTrue(all(row in rows for row in result["summary"]["best_k"]))
        self.assertEqual(result["trials_completed"], len(rows))
        self.assertEqual(len({row["trial_id"] for row in rows}), len(rows))
        self.assertTrue(all(row["status"] != "pending" for row in rows))
        if "tpe_sampler_state" in result:
            (directory / "checkpoint").write_bytes(result["tpe_sampler_state"].encode())
        (directory / "trial-array").write_bytes(raw_trial_array(completed.stdout))
        return result, directory

    def assert_stopped_prefix(self, reference, actual, patience, batch, lag,
                              direction="maximize", fail_fast=False):
        reference_result, reference_path = reference
        result, directory = actual
        rows = reference_result["trials"]
        trigger, frontier = expected_stop(rows, patience, batch, lag, direction)
        failed = None
        if fail_fast:
            # The earlier of the two stops ends the study. The other one is named only when its
            # trial had been proposed by then.
            failed, last = expected_failure(rows, batch, lag)
            frontier = min(frontier, last)
            trigger, failed = (trial_id if trial_id is not None and trial_id <= frontier else None
                               for trial_id in (trigger, failed))
        self.assertEqual(result["early_stop"], {
            "patience_trials": patience,
            "trigger_trial_id": trigger,
            "drained_through_trial_id": frontier,
            "reference_scope": "part",
            **({"failed_trial_id": failed} if fail_fast else {}),
        })
        count = next((index + 1 for index, row in enumerate(rows)
                      if row["trial_id"] == frontier), 0)
        self.assertEqual(result["trials"], rows[:count])
        self.assertEqual((directory / "progress.jsonl").read_bytes(), b"".join(
            (reference_path / "progress.jsonl").read_bytes().splitlines(keepends=True)[:count]))
        self.assertEqual(result["stop_reason"], "trial_failed" if failed is not None
                         else "no_improvement" if trigger is not None
                         else reference_result["stop_reason"])
        first = min((item for item in (trigger, failed) if item is not None), default=None)
        if first is not None:
            self.assertLessEqual(frontier - first, (lag + 1) * batch - 1)
            self.assertEqual([row["trial_id"] for row in result["trials"]],
                             list(range(rows[0]["trial_id"], frontier + 1)))
        if result["sampler"] == "tpe":
            # The shipped CLI only exports a checkpoint after reservations drain.
            self.assertTrue(result.get("tpe_sampler_state", "").startswith("PFHTPE2\n"))
        represented = result.get("warm_start_trials", []) + result["trials"]
        feasible = [row for row in represented if row["status"] == "ok" and row["feasible"]
                    and row["objective"] is not None and math.isfinite(row["objective"])]
        if feasible:
            sign = -1 if direction == "maximize" else 1
            best = min(feasible, key=lambda row: (sign * row["objective"], row["trial_id"]))
            self.assertEqual((result["best_trial_id"], result["best_value"]),
                             (best["trial_id"], best["objective"]))

    def test_00_genuine_cli_fixture_controls(self):
        result, _ = self.run_cli("--constraint", "metrics.all.net_profit >= 0",
                                 score="error,10,nan,-1,10,50", budget=6)
        self.assertEqual([row["status"] for row in result["trials"]],
                         ["engine_error", "ok", "objective_error", "constraint_violation",
                          "ok", "ok"])
        self.assertEqual(result["best_value"], 50)
        self.assertNotIn("early_stop", result)
        control, _ = self.run_cli("--pruner", "median", score="10,10,9,8,7,6",
                                  budget=6, batch=2)
        self.assertTrue(any(row["status"] == "pruned" for row in control["trials"]))

    def test_capability_failure_classifier_keeps_product_failures_red(self):
        unavailable = {
            "name": "fifo-handshake",
            "status": "unavailable",
            "available": False,
        }
        available = {
            "name": "fifo-handshake",
            "status": "available",
            "available": True,
        }
        inconsistent = {
            "name": "fifo-handshake",
            "status": "unavailable",
            "available": True,
        }
        self.assertEqual(
            classify_capability_failure(unavailable, "capability_unavailable"), "skip")
        for capability, failure in (
                (unavailable, "product_assertion_failed"),
                (available, "capability_unavailable"),
                (available, "product_assertion_failed"),
                (inconsistent, "capability_unavailable"),
                (inconsistent, "product_assertion_failed")):
            with self.subTest(capability=capability, failure=failure):
                self.assertEqual(classify_capability_failure(capability, failure), "fail")

    def test_required_fifo_capability_cannot_skip(self):
        unavailable = {
            "name": "fifo-handshake", "status": "unavailable", "available": False,
            "reason": "deliberately unavailable",
        }
        with mock.patch(f"{__name__}.report_capabilities",
                        return_value={"fifo-handshake": unavailable}):
            with mock.patch.dict(os.environ, {"PFH_REQUIRE_FIFO_HANDSHAKE": "1"}):
                try:
                    with self.assertRaisesRegex(AdmissionError, "PFH_REQUIRE_FIFO_HANDSHAKE"):
                        self.require_late_output_capability()
                except unittest.SkipTest as error:
                    self.fail(f"a required FIFO capability became a skip: {error}")
            with mock.patch.dict(os.environ, {"PFH_REQUIRE_FIFO_HANDSHAKE": "0"}):
                with self.assertRaisesRegex(unittest.SkipTest, "SKIP capability=fifo-handshake"):
                    self.require_late_output_capability()

    def test_available_fifo_probe_does_not_hide_fixture_failure(self):
        available = {
            "name": "fifo-handshake", "status": "available", "available": True,
            "reason": "deliberately available",
        }
        with (
            mock.patch(f"{__name__}.report_capabilities",
                       return_value={"fifo-handshake": available}),
            mock.patch.dict(os.environ, {"PFH_REQUIRE_FIFO_HANDSHAKE": "0"}),
            mock.patch.object(os, "mkfifo",
                              side_effect=PermissionError(errno.EPERM, "fixture denied")),
        ):
            try:
                with self.assertRaisesRegex(AdmissionError, "probe contradicted unavailable"):
                    self.slow_terminal_reader.__wrapped__(
                        self, 0, "signal", product_seconds=3.0, attempt=1)
            except unittest.SkipTest as error:
                self.fail(f"an available probe followed by fixture failure became a skip: {error}")

    def test_late_output_admission_wait_is_bounded(self):
        child = mock.Mock()
        child.poll.return_value = None
        with (
            mock.patch.object(time, "monotonic", return_value=10.0),
            mock.patch.object(select, "select", return_value=([], [], [])) as wait,
        ):
            with self.assertRaisesRegex(AdmissionWaitExpired, "admission deadline expired"):
                wait_for_late_output_admission(child, 101, 102, 103, 11.0)
        wait.assert_called_once_with([101, 102, 103], [], [], 1.0)

    def test_late_output_admission_requires_worker_exit(self):
        child = mock.Mock()
        child.poll.return_value = None
        progress = b'{"trial_id":0,"status":"ok"}\n'
        chunks = {101: progress, 102: b"0\n1\n", 103: b"J"}
        with (
            mock.patch.object(time, "monotonic", return_value=10.0),
            mock.patch.object(select, "select",
                              side_effect=[([101, 102], [], []), ([103], [], [])]) as wait,
            mock.patch.object(os, "read", side_effect=lambda descriptor, size: chunks[descriptor]),
        ):
            observed = wait_for_late_output_admission(child, 101, 102, 103, 11.0)
        self.assertEqual(wait.call_count, 2, "trace and progress alone admitted before worker exit")
        self.assertEqual(observed[:3], (progress, b"0\n1\n", [0, 1]))

    def test_late_deadline_before_admission_retries_only_validated_expiry(self):
        self.require_late_output_capability()
        with self.assertRaises(AdmissionExpired):
            self.slow_terminal_reader.__wrapped__(
                self, 8, "deadline", product_seconds=1e-9, attempt=1)

    def test_semantics_and_batch_boundaries(self):
        cases = [
            ("plateau-inside", "10", 1, 4, 0, 24, "maximize", (), 0),
            ("plateau-final", "10", 7, 4, 0, 24, "maximize", (), 0),
            ("budget-tie", "10", 7, 4, 0, 8, "maximize", (), 0),
            ("partial-batch", "10", 5, 4, 1, 7, "maximize", (), 0),
            ("improvement-tie", "10,10,20,20,20,20,30,30", 3, 4, 1, 24,
             "maximize", (), 0),
            ("minimize", "30,30,20,20,20,20,10,10", 3, 4, 1, 24,
             "minimize", (), 0),
            ("first-feasible-late", "10", 2, 4, 1, 24, "maximize",
             ("--constraint", "metrics.all.num_trades >= 5"), 0),
            ("no-feasible", "10", 1, 4, 1, 24, "maximize",
             ("--constraint", "metrics.all.net_profit < 0"), 2),
            ("all-errors", "error,nan", 1, 4, 1, 24, "maximize", (), 2),
            ("mixed", "error,10,error,nan,-1,10,50,50", 4, 4, 1, 24,
             "maximize", ("--constraint", "metrics.all.net_profit >= 0"), 0),
            ("pruned", "10,10,9,8,7,6,5,4", 5, 2, 1, 24, "maximize",
             ("--pruner", "median"), 0),
        ]
        for label, score, patience, batch, lag, budget, direction, flags, expected in cases:
            with self.subTest(case=label):
                settings = dict(score=score, batch=batch, lag=lag, budget=budget,
                                direction=direction, expected=expected)
                reference = self.run_cli(*flags, **settings)
                actual = self.run_cli(*flags, patience=patience, **settings)
                self.assert_stopped_prefix(reference, actual, patience, batch, lag, direction)
                if label == "pruned":
                    self.assertTrue(any(row["status"] == "pruned"
                                        for row in actual[0]["trials"]))
                if label in {"mixed", "improvement-tie", "minimize"}:
                    self.assertGreater(actual[0]["best_trial_id"],
                                       actual[0]["early_stop"]["trigger_trial_id"])

    def test_uint64_and_invalid_inputs(self):
        for patience in (UINT64_MAX, UINT64_MAX - 1, 1 << 63, 32):
            reference = self.run_cli(budget=8)
            actual = self.run_cli(budget=8, patience=patience)
            self.assert_stopped_prefix(reference, actual, patience, 4, 0)
        for value in ("-1", " -1", "1.5", "1e2", str(UINT64_MAX + 1), "", "NaN"):
            with self.subTest(value=value):
                result, directory = self.run_cli(patience=value, expected=1)
                self.assertEqual(result["failure"]["code"], "hpo_cli_usage")
                diagnostic = (directory / "stderr").read_text()
                self.assertRegex(diagnostic, VALUE_DIAGNOSTIC)
                self.assertNotIn("unknown option", diagnostic)
                self.assertFalse((directory / "trials.jsonl").exists())
                self.assertEqual((directory / "progress.jsonl").read_bytes(), b"")

    def test_exhaustion_priority(self):
        for patience in (7, UINT64_MAX):
            reference = self.run_cli(upper=7, budget=0)
            actual = self.run_cli(upper=7, budget=0, patience=patience)
            self.assert_stopped_prefix(reference, actual, patience, 4, 0)
            self.assertTrue(actual[0]["search_space_exhausted"])

    def test_metadata_without_completions(self):
        result, _ = self.run_cli("--max-wall-seconds", "0.000000001", patience=1, expected=2)
        self.assertEqual(result["trials_completed"], 0)
        self.assertEqual(result["stop_reason"], "deadline")
        self.assertEqual(result["early_stop"], {"patience_trials": 1, "trigger_trial_id": None,
                         "drained_through_trial_id": None, "reference_scope": "part"})
        result, _ = self.run_cli("--fail-fast", "--max-wall-seconds", "0.000000001", expected=2)
        self.assertEqual(result["trials_completed"], 0)
        self.assertEqual(result["stop_reason"], "deadline")
        self.assertEqual(result["early_stop"], {"patience_trials": 0, "trigger_trial_id": None,
                         "drained_through_trial_id": None, "reference_scope": "part",
                         "failed_trial_id": None})

    def test_fail_fast_ends_the_study_at_its_first_failed_trial(self):
        """The study is the same study without the option, cut at the last trial that had already
        been proposed when the first failed trial was fed back."""
        cases = [
            ("engine_error", "10,10,10,10,10,error,10,10", 4, 0, 24, (), 0),
            ("objective_error", "10,10,nan,10,10,10,10,10", 4, 1, 24, (), 0),
            ("constraint_error", "10,20,10,10,10,10,0,10", 2, 1, 24,
             ("--constraint", "1 / metrics.all.net_profit < 5"), 0),
            ("engine_error", "error,10,20,30", 4, 0, 24, (), 0),
            ("engine_error", "10,10,10,10,10,10,error", 4, 0, 7, (), 0),
            ("engine_error", "error", 1, 0, 24, (), 2),
        ]
        for status, score, batch, lag, budget, flags, without in cases:
            with self.subTest(status=status, score=score):
                settings = dict(score=score, batch=batch, lag=lag, budget=budget)
                reference = self.run_cli(*flags, expected=without, **settings)
                actual = self.run_cli("--fail-fast", *flags, expected=3, **settings)
                self.assert_stopped_prefix(reference, actual, 0, batch, lag, fail_fast=True)
                result = actual[0]
                self.assertEqual(result["stop_reason"], "trial_failed")
                failed = result["early_stop"]["failed_trial_id"]
                self.assertEqual(result["trials"][failed]["status"], status)
                self.assertEqual({row["status"] for row in result["trials"][:failed]}, {"ok"}
                                 if failed else set())

    def test_fail_fast_goes_on_after_a_trial_that_did_not_fail(self):
        """A trial that breaks a constraint or is pruned has ended as it should."""
        cases = [
            ("constraint_violation", "10,-1,20,-1",
             ("--constraint", "metrics.all.net_profit >= 0"), 0),
            ("constraint_violation", "10", ("--constraint", "metrics.all.net_profit < 0"), 2),
            ("pruned", "10,10,9,8,7,6,5,4", ("--pruner", "median"), 0),
        ]
        for status, score, flags, expected in cases:
            with self.subTest(status=status, score=score):
                settings = dict(score=score, batch=2, lag=1, budget=24, expected=expected)
                reference = self.run_cli(*flags, **settings)
                actual = self.run_cli("--fail-fast", *flags, **settings)
                self.assertIn(status, {row["status"] for row in actual[0]["trials"]})
                self.assert_stopped_prefix(reference, actual, 0, 2, 1, fail_fast=True)
                self.assertIsNone(actual[0]["early_stop"]["failed_trial_id"])
                self.assertEqual(actual[0]["trials_completed"], 24)

    def test_fail_fast_together_with_patience(self):
        """Either ends the study. A failed trial among the last ones decides the exit code."""
        cases = [
            ("10,10,10,error", 1, 4, 3, (1, 3, 3)),
            ("10,error,10,10", 2, 4, 3, (2, 1, 3)),
            ("10,10,10,10,error", 1, 4, 0, (1, None, 3)),
            ("10,error,20,10,10,10,10,10", 3, 2, 3, (None, 1, 1)),
        ]
        for score, patience, batch, expected, ids in cases:
            with self.subTest(score=score, patience=patience):
                settings = dict(score=score, batch=batch, budget=24)
                reference = self.run_cli(**settings)
                actual = self.run_cli("--fail-fast", patience=patience, expected=expected,
                                      **settings)
                self.assert_stopped_prefix(reference, actual, patience, batch, 0, fail_fast=True)
                stop = actual[0]["early_stop"]
                self.assertEqual((stop["trigger_trial_id"], stop["failed_trial_id"],
                                  stop["drained_through_trial_id"]), ids)

    def test_fail_fast_ignores_arrival_order(self):
        """The first failed trial by id counts, also when a later one has failed before it."""
        scores = "10,10,nan,10,nan,10,10,10"
        for lag in (0, 1):
            reference = self.run_cli(score=scores, budget=24, lag=lag)
            identity = None
            for workers in (1, 16):
                for delays in ("0,0,90,0,0,0,0,0", "90,80,10,0,0,60,20,5"):
                    with self.subTest(lag=lag, workers=workers, delays=delays):
                        actual = self.run_cli("--fail-fast", score=scores, delay=delays,
                                              budget=24, lag=lag, workers=workers, trace=True,
                                              expected=3)
                        self.assert_stopped_prefix(reference, actual, 0, 4, lag, fail_fast=True)
                        self.assertEqual(actual[0]["early_stop"]["failed_trial_id"], 2)
                        arrivals = [int(line) for line in
                                    (actual[1] / "arrivals").read_text().splitlines()]
                        if lag == 1 and workers == 16:
                            self.assertLess(arrivals.index(4), arrivals.index(2),
                                            "fixture did not fail ID4 before ID2")
                        encoded = (actual[1] / "progress.jsonl").read_bytes()
                        if identity is None:
                            identity = encoded
                        self.assertEqual(encoded, identity)

    def test_fail_fast_counts_a_trial_that_was_running_at_the_deadline(self):
        settings = dict(score="error", delay="3000", workers=1, batch=1, budget=4)
        ordinary, _ = self.run_cli("--max-wall-seconds", "2", expected=2, **settings)
        self.assertEqual((ordinary["stop_reason"], ordinary["trials_completed"]), ("deadline", 1))
        result, _ = self.run_cli("--fail-fast", "--max-wall-seconds", "2", expected=3, **settings)
        self.assertEqual((result["stop_reason"], result["trials_completed"]), ("trial_failed", 1))
        self.assertEqual(result["early_stop"]["failed_trial_id"], 0)

    def test_result_that_ended_at_a_failed_trial_is_an_ordinary_parent(self):
        for sampler in ("random", "tpe"):
            with self.subTest(sampler=sampler):
                settings = dict(sampler=sampler, score="10,20,error,30")
                stopped, stopped_path = self.run_cli("--fail-fast", budget=48, expected=3,
                                                     **settings)
                count = stopped["trials_completed"]
                self.assertLess(count, 48)
                capped, capped_path = self.run_cli(budget=count, **settings)
                self.assertEqual(stopped["trials"], capped["trials"])
                outputs = []
                for parent in (stopped_path, capped_path):
                    child, path = self.run_cli(budget=16, warm=parent / "final.json", **settings)
                    self.assertEqual(child["trials"][0]["trial_id"], count)
                    outputs.append((path / "trial-array").read_bytes())
                self.assertEqual(*outputs)

    def test_tail_best_with_limited_output(self):
        settings = dict(score="10,10,10,50,10,10,10,10", patience=1, budget=24, lag=1)
        ordinary, original = self.run_cli(**settings)
        self.assertGreater(ordinary["best_trial_id"], ordinary["early_stop"]["trigger_trial_id"])
        for mode in ("none", "best-k"):
            result, directory = self.run_cli("--trials-out", mode, "--best-k", "1", **settings)
            for field in ("early_stop", "stop_reason", "trials_completed", "best_value",
                          "best_trial_id"):
                self.assertEqual(result[field], ordinary[field])
            self.assertEqual((original / "progress.jsonl").read_bytes(),
                             (directory / "progress.jsonl").read_bytes())

    def test_disabled_raw_bytes(self):
        for sampler in ("grid", "random", "tpe", "dlib_global"):
            for lag in (0, 1):
                with self.subTest(sampler=sampler, lag=lag):
                    absent, first = self.run_cli(sampler=sampler, lag=lag)
                    explicit, second = self.run_cli(sampler=sampler, lag=lag, patience=0)
                    self.assertNotIn("early_stop", absent)
                    self.assertNotIn("early_stop", explicit)
                    for name in ("stdout", "final.json", "progress.jsonl", "trials.jsonl",
                                 "trial-array", *(["checkpoint"] if sampler == "tpe" else [])):
                        self.assertEqual((first / name).read_bytes(),
                                         (second / name).read_bytes(), name)

    def test_supplied_reference_off_bytes(self):
        reference = supplied_reference()
        if reference is None:
            self.skipTest("supplied reference unavailable: no reference comparison performed")
        (self.directory / "reference.json").write_text(json.dumps({
            "path": str(reference), "sha256": hashlib.sha256(reference.read_bytes()).hexdigest(),
            "contract": "literal bytes before release version stamping; no normalization",
        }) + "\n")
        for sampler in ("grid", "random", "tpe", "dlib_global"):
            for lag in (0, 1):
                with self.subTest(sampler=sampler, lag=lag):
                    _, old = self.run_cli(sampler=sampler, lag=lag, native=reference)
                    _, current = self.run_cli(sampler=sampler, lag=lag)
                    for name in ("stdout", "final.json", "progress.jsonl", "trials.jsonl",
                                 "trial-array", *(["checkpoint"] if sampler == "tpe" else [])):
                        self.assertEqual((old / name).read_bytes(), (current / name).read_bytes(),
                                         f"{sampler}/lag{lag}/{name}")

    def test_pre_feature_unknown_option_is_not_a_value_diagnostic(self):
        reference = supplied_reference()
        if reference is None:
            self.skipTest("supplied reference unavailable: pre-feature negative control not run")
        old, path = self.run_cli(native=reference, patience="-1", expected=1)
        self.assertEqual(old["failure"]["code"], "hpo_cli_usage")
        diagnostic = (path / "stderr").read_text()
        self.assertIn("unknown option", diagnostic)
        self.assertNotRegex(diagnostic, VALUE_DIAGNOSTIC)
        _, current = self.run_cli(patience="-1", expected=1)
        self.assertRegex((current / "stderr").read_text(), VALUE_DIAGNOSTIC)

    def test_improvement_at_expiration_boundary(self):
        scores = "10,10,10,20,20,20,20,20"
        ordinary = self.run_cli(score=scores, batch=4, budget=8)
        actual = self.run_cli(score=scores, batch=4, budget=8, patience=3)
        self.assert_stopped_prefix(ordinary, actual, 3, 4, 0)
        self.assertEqual(actual[0]["early_stop"]["trigger_trial_id"], 6)
        self.assertEqual(actual[0]["early_stop"]["drained_through_trial_id"], 7)
        control = self.run_cli(score="10", batch=4, budget=8, patience=3)
        self.assertEqual(control[0]["early_stop"]["trigger_trial_id"], 3)

    def test_nonconstant_reference_ignores_arrival_order(self):
        scores = "10,10,20,20,20,20,30,30"
        for lag in (0, 1):
            reference = self.run_cli(score=scores, budget=24, lag=lag)
            identity = None
            for workers in (1, 16):
                for delays in ("90,80,10,0,70,60,20,5", "80,90,0,10,60,70,5,20"):
                    with self.subTest(lag=lag, workers=workers, delays=delays):
                        actual = self.run_cli(score=scores, delay=delays, budget=24,
                                              lag=lag, workers=workers, patience=3, trace=True)
                        self.assert_stopped_prefix(reference, actual, 3, 4, lag)
                        arrivals = [int(line) for line in
                                    (actual[1] / "arrivals").read_text().splitlines()]
                        self.assertEqual(sorted(arrivals), list(range(len(actual[0]["trials"]))))
                        if workers == 16:
                            self.assertLess(min(arrivals.index(2), arrivals.index(3)),
                                            arrivals.index(0),
                                            "fixture did not deliver a higher score before ID0")
                        encoded = (actual[1] / "progress.jsonl").read_bytes()
                        if identity is None:
                            identity = encoded
                        self.assertEqual(encoded, identity)

    def delay_comparison(self, directory, artifact):
        # Different injected delays must change exactly the fixed-input digest.
        # Check it against the actual invocation before comparing every other byte.
        argv = json.loads((directory / "command.json").read_bytes())
        fixed = {argv[i + 1]: argv[i + 2] for i, word in enumerate(argv)
                 if word == "--fixed-input"}
        self.assertIn("SequenceDelayMs", fixed)
        encoded = json.dumps(fixed, sort_keys=True, separators=(",", ":")).encode()
        digest = hashlib.sha256(encoded).hexdigest()
        stdout = (directory / "stdout").read_bytes()
        self.assertEqual(json.loads(stdout)["scoring_identity"]["fixed_inputs"], digest)
        field = f'"fixed_inputs":"{digest}"'.encode()
        self.assertEqual(stdout.count(field), 1)
        return (stdout.replace(field, b'"fixed_inputs":"<verified>"', 1),
                (directory / "progress.jsonl").read_bytes(), (directory / artifact).read_bytes())

    def test_workers_repeats_and_delay_permutations(self):
        for sampler in ("grid", "random", "tpe", "dlib_global"):
            for lag in (0, 1):
                reference = self.run_cli(sampler=sampler, lag=lag, budget=48)
                identity = None
                for workers in (1, 4, 16):
                    for delay in ("6,0,4,1,5,2,3", "0,5,1,6,2,4,3"):
                        with self.subTest(sampler=sampler, lag=lag, workers=workers, delay=delay):
                            actual = self.run_cli(sampler=sampler, lag=lag, workers=workers,
                                                  budget=48, patience=9, delay=delay)
                            self.assert_stopped_prefix(reference, actual, 9, 4, lag)
                            current = self.delay_comparison(actual[1], "trial-array")
                            if identity is None:
                                identity = current
                            self.assertEqual(current, identity)

    def test_tpe_full_and_bounded_beyond_1000(self):
        for history in ((), ("--tpe-history-switch", "1000")):
            for lag in (0, 1):
                reference = self.run_cli(*history, sampler="tpe", budget=1040, batch=8, lag=lag)
                identity = None
                for workers in (1, 4, 16):
                    for delay in ("1,0,0,0", "0,0,0,1"):
                        with self.subTest(history=history, lag=lag, workers=workers, delay=delay):
                            actual = self.run_cli(*history, sampler="tpe", budget=1040,
                                                  batch=8, lag=lag, workers=workers,
                                                  patience=1010, delay=delay)
                            self.assert_stopped_prefix(reference, actual, 1010, 8, lag)
                            self.assertGreater(actual[0]["trials_completed"], 1000)
                            self.assertEqual(checkpoint_mode(actual[0]),
                                             "bounded" if history else "full")
                            current = self.delay_comparison(actual[1], "checkpoint")
                            if identity is None:
                                identity = current
                            self.assertEqual(current, identity)

    def test_checkpoint_frontier_and_future_lag_zero(self):
        for history in ((), ("--tpe-history-switch", "8")):
            for lag in (0, 1):
                early, early_path = self.run_cli(*history, sampler="tpe", lag=lag,
                                                 patience=9, budget=48)
                count = early["trials_completed"]
                capped, capped_path = self.run_cli(*history, sampler="tpe", lag=lag,
                                                   budget=count)
                self.assertEqual(early["trials"], capped["trials"])
                self.assertEqual((early_path / "checkpoint").read_bytes(),
                                 (capped_path / "checkpoint").read_bytes())
                for future_lag in (0, 1):
                    outputs = []
                    for parent in (early_path, capped_path):
                        child, path = self.run_cli(*history, sampler="tpe", lag=future_lag,
                                                   patience=5, budget=16,
                                                   warm=parent / "final.json")
                        self.assertEqual(child["warm_start_model"],
                                         "restored_sampler_state" if future_lag == 0
                                         else "rebuilt_history")
                        self.assertEqual(child["early_stop"]["trigger_trial_id"], count + 5)
                        outputs.append((path / "trial-array").read_bytes())
                    self.assertEqual(*outputs)
                if lag == 0:
                    uninterrupted = self.run_cli(*history, sampler="tpe", budget=count + 16)
                    child = self.run_cli(*history, sampler="tpe", budget=16, patience=5,
                                         warm=early_path / "final.json")
                    suffix = dict(uninterrupted[0], trials=uninterrupted[0]["trials"][count:])
                    trigger, frontier = expected_stop(suffix["trials"], 5, 4, 0)
                    self.assertEqual(child[0]["early_stop"]["trigger_trial_id"], trigger)
                    self.assertEqual(child[0]["trials"],
                                     [row for row in suffix["trials"]
                                      if row["trial_id"] <= frontier])

    def test_continuation_resets_reference_and_count(self):
        scores = "1000,1000,1000,1000,1000,1000,1000,1000,error,error,10,10,20,20,20,20"
        parent, parent_path = self.run_cli(score=scores, budget=8)
        reference = self.run_cli(score=scores, budget=16, warm=parent_path / "final.json")
        actual = self.run_cli(score=scores, budget=16, patience=3,
                              warm=parent_path / "final.json")
        self.assert_stopped_prefix(reference, actual, 3, 4, 0)
        self.assertLess(max(row["objective"] for row in actual[0]["trials"] if row["feasible"]),
                        parent["best_value"])
        self.assertEqual(actual[0]["best_trial_id"], parent["best_trial_id"])
        self.assertEqual(actual[0]["best_value"], parent["best_value"])
        lines = (actual[1] / "stderr").read_text().splitlines()
        self.assertEqual(len(lines), 1, lines)
        self.assertIn("Search stopped: 3 trials without an improvement.", lines[0])
        count = len(actual[0]["trials"])
        self.assertIn(f"Completed {count} of 16 trials in this part.", lines[0])
        self.assertIn('Best so far: trial 0 from an earlier part: score 1000, '
                      'settings {"Length":0}; best new trial 12: score 20.', lines[0])
        self.assertIn(f"--warm-start '{actual[1] / 'final.json'}' --max-trials {16 - count} "
                      "to skip settings already tried.", lines[0])
        self.assertEqual(actual[0]["trials"][:2], reference[0]["trials"][:2])
        for sampler in ("random", "tpe"):
            parent, parent_path = self.run_cli(sampler=sampler, budget=16)
            for lag in (0, 1):
                reference = self.run_cli(sampler=sampler, lag=lag, budget=32,
                                         warm=parent_path / "final.json")
                actual = self.run_cli(sampler=sampler, lag=lag, budget=32, patience=5,
                                      warm=parent_path / "final.json")
                replay = self.run_cli(sampler=sampler, lag=lag, budget=32, patience=5,
                                      warm=parent_path / "final.json", workers=1)
                self.assert_stopped_prefix(reference, actual, 5, 4, lag)
                self.assertEqual((actual[1] / "stdout").read_bytes(),
                                 (replay[1] / "stdout").read_bytes())
                if sampler == "random":
                    points = {row["parameters"]["Length"] for row in parent["trials"]}
                    self.assertTrue(all(row["parameters"]["Length"] not in points
                                        for row in actual[0]["trials"]))

    def test_warm_winner_survives_a_part_without_a_qualifying_trial(self):
        settings = dict(score="error,-90,5,5,9,7,error,-44,2", direction="minimize")
        constraint = ("--constraint", "metrics.all.net_profit >= 0")
        parent, path = self.run_cli(*constraint, budget=4, **settings)
        self.assertEqual([row["status"] for row in parent["trials"]],
                         ["engine_error", "constraint_violation", "ok", "ok"])
        child, child_path = self.run_cli(*constraint, budget=2, warm=path / "trials.jsonl",
                                         **settings)
        self.assertEqual((child["best_trial_id"], child["best_value"]), (2, 5))
        self.assertEqual(child["warm_start_trials"], parent["trials"])
        for mode in ("best-k", "none"):
            compact, _ = self.run_cli(*constraint, "--trials-out", mode, budget=2,
                                      warm=path / "final.json", **settings)
            self.assertNotIn("warm_start_trials", compact)
            self.assertEqual((compact["best_trial_id"], compact["best_value"]), (5, 7))
        continued, continued_path = self.run_cli(*constraint, budget=2,
                                                 warm=child_path / "final.json", **settings)
        self.assertEqual([row["status"] for row in continued["trials"]],
                         ["engine_error", "constraint_violation"])
        self.assertTrue(continued["ok"])
        self.assertEqual((continued["best_trial_id"], continued["best_value"]), (2, 5))
        self.assertIn('settings {"Length":2}; no new trial qualified',
                      (continued_path / "stderr").read_text())
        failed, _ = self.run_cli(*constraint, "--fail-fast", budget=2, expected=3,
                                 warm=child_path / "final.json", **settings)
        self.assertEqual(failed["stop_reason"], "trial_failed")
        self.assertEqual(failed["best_trial_id"], 2)
        improved, improved_path = self.run_cli(*constraint, budget=1,
                                               warm=continued_path / "final.json", **settings)
        self.assertEqual((improved["best_trial_id"], improved["best_value"]), (8, 2))
        self.assertNotIn("best new trial", (improved_path / "stderr").read_text())

    def test_binary_parent_preserves_part_reset(self):
        spec = json.loads((ROOT / "examples/single_strategy/study.json").read_text())
        spec["strategies"][0]["search_space"] = {
            "Length": {"kind": "integer", "low": 0, "high": 4095, "step": 1}}
        spec["objective"].update(expression="metrics.all.net_profit", constraints=[])
        spec["sampler"].update(kind="tpe", trials=16)
        spec_path = self.directory / "spec.json"
        spec_path.write_text(json.dumps(spec))
        parent, parent_path = self.run_cli("--tpe-history-switch", "8", sampler="tpe",
                                           patience=9, budget=48)
        binary = self.directory / "parent.pfhw"
        command = [str(NATIVE), "warm-encode", "--spec", str(spec_path),
                   "--input", str(parent_path / "final.json"), "--output", str(binary)]
        completed = subprocess.run(command, capture_output=True)
        (self.directory / "encode-command.json").write_text(json.dumps(command) + "\n")
        (self.directory / "encode-stdout").write_bytes(completed.stdout)
        (self.directory / "encode-stderr").write_bytes(completed.stderr)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        outputs = []
        for warm in (parent_path / "final.json", binary):
            child, path = self.run_cli("--tpe-history-switch", "8", sampler="tpe",
                                       patience=5, budget=16, warm=warm)
            self.assertEqual(child["warm_start_model"], "restored_sampler_state")
            self.assertEqual(child["early_stop"]["trigger_trial_id"],
                             parent["trials_completed"] + 5)
            self.assertEqual(child["best_value"], parent["best_value"])
            self.assertEqual(child["best_trial_id"], child["trials"][0]["trial_id"]
                             if warm == binary else parent["best_trial_id"])
            outputs.append((path / "trial-array").read_bytes())
        self.assertEqual(*outputs)

    def expired_before_admission(self, child, stdout, kind, elapsed):
        """Retry only a genuine feature expiry, never a crash or malformed result."""
        result = json.loads(stdout)
        if result.get("stop_reason") != kind or "failure" in result:
            raise AdmissionError("child exited before the required admission event")
        self.assertIn(child.returncode, (0, 2) if kind == "deadline" else (3,))
        rows = result["trials"]
        self.assertEqual(result["trials_completed"], len(rows))
        self.assertEqual([row["trial_id"] for row in rows], list(range(len(rows))))
        self.assertTrue(all(row["status"] in {"ok", "trial_timeout"} for row in rows))
        self.assertTrue(all(row["objective"] == 10 for row in rows if row["status"] == "ok"))
        if kind == "trial_timeout":
            self.assertEqual(sum(row["status"] == "trial_timeout" for row in rows), 1)
        else:
            self.assertTrue(all(row["status"] == "ok" for row in rows))
        raise AdmissionExpired(elapsed)

    @retry_expired_admission
    def slow_terminal_reader(self, patience, intervention, *, product_seconds, attempt):
        """Gate the actual blocking JSONL sink after evaluation, without a mock runner.

        The parent fills a nonblocking FIFO until its writer receives EAGAIN, closes
        that filler, and never reads the FIFO during admission. The fixture's worker
        TLS destructor emits J only when BatchExecutor closes its pool, after the
        final stop checks (main.cpp:2640,2935-2938; batch_executor.hpp:34-36,73-84).
        Row 0 proves progress publication; the full FIFO holds that row's trials-file
        write. Neither kernel wait-channel spelling nor helper-thread count is used.
        """
        label = f"{intervention}-p{patience}"
        directory = self.directory / f"{label}-attempt{attempt}"
        directory.mkdir()
        fifo = directory / "terminal.fifo"
        deadline_seconds = product_seconds
        receipt = {"case": label, "fifo_fill": "EAGAIN", "admitted": False,
                   "product_seconds": product_seconds}
        progress_path = directory / "progress.jsonl"
        arrivals_path = directory / "arrivals"
        fifo_bytes_path = directory / "terminal.fifo.bytes"
        trials_path = directory / "trials.jsonl"
        final = directory / "final.json"
        started = time.monotonic()
        child = None
        stdout = stderr = None
        progress_read = progress_write = None
        trace_read = trace_write = None
        worker_exit_read = worker_exit_write = None
        signal_read = signal_write = None
        reader_fd = None
        prefix_size = 0
        progress_observed = trace_observed = b""
        progress_bytes = trace_bytes = fifo_bytes = b""
        admitted_at = None
        retry_for_budget = False
        try:
            try:
                reader_fd, prefix_size = create_prefilled_fifo(fifo)
            except CapabilityUnavailable as unavailable:
                capability = report_capabilities()[unavailable.name]
                if (os.environ.get("PFH_REQUIRE_FIFO_HANDSHAKE") == "1"
                        or classify_capability_failure(
                            capability, "capability_unavailable") != "skip"):
                    raise AdmissionError(
                        f"probe contradicted unavailable {unavailable.name}: "
                        f"{unavailable.reason}"
                    ) from unavailable
                skip_capability(capability, unavailable.reason)

            progress_read, progress_write = os.pipe()
            trace_read, trace_write = os.pipe()
            worker_exit_read, worker_exit_write = os.pipe()
            signal_read, signal_write = os.pipe()
            command = [
                str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv", str(self.csv),
                "--objective", "metrics.all.net_profit", "--sampler", "grid",
                "--max-trials", "2", "--workers", "1", "--batch-size", "2",
                "--batch-lag", "0", "--no-improvement-trials", str(patience),
                "--int-dim", "Length", "0", "31", "1", "--input-tf", "1",
                "--script-tf", "5", "--bar-magnifier", "true",
                "--magnifier-samples", "6", "--magnifier-distribution", "triangle",
                "--fixed-input", "BatchPrefixTest", "1",
                "--fixed-input", "BatchPrefixJitter", "0",
                "--fixed-input", "SequenceScore", "10",
                "--fixed-input", "CompletionTraceFd", str(trace_write),
                "--fixed-input", "WorkerExitFd", str(worker_exit_write),
                "--categorical-choice", "Payload", "m" * 16384,
                "--progress-fd", str(progress_write), "--trials-file", str(fifo),
                "--output", str(final),
            ]
            if intervention == "deadline" and product_seconds:
                command += ["--max-wall-seconds", str(deadline_seconds)]
            if intervention == "signal":
                command += ["--fixed-input", "SignalTraceFd", str(signal_write)]
            (directory / "command.json").write_text(json.dumps(command) + "\n")
            started = time.monotonic()
            with (directory / "stdout").open("wb") as out, (
                    directory / "stderr").open("wb") as err:
                child = subprocess.Popen(
                    command, stdout=out, stderr=err,
                    env={**os.environ, "PFH_RUNS_ON_THREADS": "1"},
                    pass_fds=(progress_write, trace_write, worker_exit_write, signal_write))
            os.close(progress_write)
            progress_write = None
            os.close(trace_write)
            trace_write = None
            os.close(worker_exit_write)
            worker_exit_write = None
            os.close(signal_write)
            signal_write = None
            admission_deadline = started + (
                deadline_seconds + 3.0 if intervention == "deadline" and product_seconds else 60.0)
            try:
                (progress_observed, trace_observed, completions,
                 first) = wait_for_late_output_admission(
                    child, progress_read, trace_read, worker_exit_read, admission_deadline)
            except AdmissionError as error:
                elapsed = time.monotonic() - started
                receipt.update(admitted_seconds=elapsed)
                if (intervention == "deadline" and product_seconds
                        and isinstance(error, (AdmissionWaitExpired, AdmissionClosed))):
                    # A full trials FIFO can keep an expired child alive. Release it before
                    # classifying the native result; the wait timeout alone never earns a retry.
                    progress_bytes, trace_bytes, fifo_bytes = drain_output_pipes(
                        progress_read, trace_read, reader_fd, progress_observed, trace_observed)
                    stdout, stderr = wait_for_output(child, directory)
                    self.expired_before_admission(child, stdout, "deadline", elapsed)
                raise
            if first["trial_id"] != 0 or first["status"] != "ok":
                raise AdmissionError("late-output control has no genuine first terminal")
            admitted_at = time.monotonic()
            receipt.update(
                admitted=True,
                admitted_seconds=admitted_at - started,
                prefix_bytes=prefix_size,
                engine_completions=completions,
                first_terminal_id=first["trial_id"],
                worker_exit="J",
                protocol=["fifo-prefilled-to-EAGAIN", "engine-completions",
                          "progress-terminal", "worker-exit-after-final-stop-check"],
            )
            retry_for_budget = (intervention == "deadline" and product_seconds
                                and admitted_at - started >= deadline_seconds)
            if retry_for_budget:
                receipt["retry_reason"] = "feature period consumed before admission"
            self.assertIsNone(child.poll(), "FIFO gate did not keep the child alive")
            self.assertEqual(select.select([progress_read], [], [], 0)[0], [],
                             "row 1 progressed while row 0 should be held by the full FIFO")
            if intervention == "deadline" and product_seconds and not retry_for_budget:
                # Cross the real product period after admission; readiness itself is
                # established by protocol bytes, not this deadline intervention.
                remaining = admitted_at + deadline_seconds + 0.2 - time.monotonic()
                if remaining > 0:
                    select.select([], [], [], remaining)
                self.assertGreaterEqual(time.monotonic(), admitted_at + deadline_seconds,
                                        "FIFO released before the real product deadline")
                receipt["deadline_crossed_seconds"] = time.monotonic() - started
            elif intervention == "signal":
                self.assertEqual(select.select([signal_read], [], [], 0)[0], [],
                                 "SIGTERM was already acknowledged before the intervention")
                self.assertIsNone(child.poll(), "child exited before the SIGTERM intervention")
                self.assertEqual(select.select([progress_read], [], [], 0)[0], [],
                                 "row 1 progressed before the SIGTERM intervention")
                child.send_signal(signal.SIGTERM)
                receipt["signal_sent_seconds"] = time.monotonic() - started
                self.assertEqual(wait_for_sigterm_delivery(child, signal_read), b"T")
                receipt["signal_delivered"] = True
            self.assertIsNone(child.poll(), "FIFO gate was released before the drain")
            self.assertEqual(select.select([progress_read], [], [], 0)[0], [],
                             "row 1 progressed before the FIFO drain was released")
            receipt["release_seconds"] = time.monotonic() - started
            progress_bytes, trace_bytes, fifo_bytes = drain_output_pipes(
                progress_read, trace_read, reader_fd, progress_observed, trace_observed)
            stdout, stderr = wait_for_output(child, directory)
        finally:
            if child is not None and child.poll() is None:
                child.kill()
                child.wait()
            if child is not None and stdout is None:
                stdout, stderr = wait_for_output(child, directory)
            for descriptor in (progress_read, progress_write, trace_read, trace_write, reader_fd,
                               worker_exit_read, worker_exit_write, signal_read, signal_write):
                if descriptor is not None:
                    os.close(descriptor)
            trials_bytes = fifo_bytes[prefix_size:]
            progress_path.write_bytes(progress_bytes)
            arrivals_path.write_bytes(trace_bytes)
            fifo_bytes_path.write_bytes(fifo_bytes)
            trials_path.write_bytes(trials_bytes)
            receipt.update(
                returncode=child.returncode if child else None,
                progress_bytes=len(progress_bytes),
                trace_bytes=len(trace_bytes),
                fifo_bytes=len(fifo_bytes),
            )
            if stdout is not None:
                (directory / "stdout").write_bytes(stdout)
                (directory / "stderr").write_bytes(stderr)
            (directory / "admission.json").write_text(json.dumps(receipt, indent=2) + "\n")
            if fifo.exists():
                fifo.unlink()
        if child is None:
            raise AdmissionError("late-output fixture did not start the native child")
        self.assertGreater(prefix_size, 0, "the FIFO writer was never held by a filler prefix")
        self.assertEqual(fifo_bytes[:prefix_size], b"F" * prefix_size)
        self.assertEqual(child.returncode, 0, stderr)
        result = json.loads(stdout)
        self.assertEqual(final.read_bytes(), stdout)
        self.assertEqual(progress_path.read_bytes(), trials_path.read_bytes())
        self.assertEqual([json.loads(line) for line in progress_path.read_bytes().splitlines()],
                         result["trials"])
        self.assertEqual([int(line) for line in arrivals_path.read_bytes().splitlines()], [0, 1])
        self.assertEqual(result["trials_completed"], 2)
        if retry_for_budget:
            self.assertIn(result["stop_reason"], {
                "deadline", "no_improvement" if patience == 1 else "trial_budget_reached"})
            if patience:
                self.assertEqual(result["early_stop"]["trigger_trial_id"],
                                 1 if patience == 1 else None)
            raise AdmissionExpired(time.monotonic() - started)
        self.assertEqual(result["stop_reason"],
                         "no_improvement" if patience == 1 else "trial_budget_reached",
                         "a stop first observed during output drain relabelled "
                         "completed evaluation")
        if patience:
            self.assertEqual(result["early_stop"]["trigger_trial_id"], 1 if patience == 1 else None)
        return admitted_at - started

    def require_late_output_capability(self):
        capability = report_capabilities()["fifo-handshake"]
        if os.environ.get("PFH_REQUIRE_FIFO_HANDSHAKE") == "1":
            if not capability["available"] or capability["status"] != "available":
                raise AdmissionError(f"PFH_REQUIRE_FIFO_HANDSHAKE=1 requires {capability!r}")
        if classify_capability_failure(capability, "capability_unavailable") == "skip":
            skip_capability(capability)
        self.assertTrue(capability["available"], capability)

    def test_late_deadline_during_trials_file_drain(self):
        self.require_late_output_capability()
        for patience in (0, 1, 8):
            with self.subTest(patience=patience):
                self.slow_terminal_reader(patience, "deadline")

    def test_late_signal_during_trials_file_drain(self):
        self.require_late_output_capability()
        for patience in (0, 1, 8):
            with self.subTest(patience=patience):
                self.slow_terminal_reader(patience, "signal")

    def test_real_stop_and_failure_precedence(self):
        for case in ("cancel-int", "cancel-term", "deadline", "watchdog",
                     "progress-error", "final-error", "watchdog-progress-error"):
            with self.subTest(case=case):
                self.stop_and_failure_precedence(case)

    @retry_expired_admission
    def stop_and_failure_precedence(self, case, *, product_seconds, attempt):
        directory = self.directory / f"{case}-attempt{attempt}"
        directory.mkdir()
        final = directory / "final.json"
        trials = directory / "trials.jsonl"
        progress_path = directory / "progress.jsonl"
        broken_progress = "progress-error" in case
        watchdog = "watchdog" in case and bool(product_seconds)
        read_fd = None
        progress = progress_path.open("wb")
        if broken_progress:
            read_fd, write_fd = os.pipe()
        else:
            write_fd = progress.fileno()
        entered_read, entered_write = os.pipe()
        release_read, release_write = os.pipe()
        command = [
            str(NATIVE), "run", "--strategy", str(PLUGIN), "--ohlcv", str(self.csv),
            "--objective", "metrics.all.net_profit", "--sampler", "grid",
            "--max-trials", "32", "--workers", "1", "--batch-size", "2",
            "--batch-lag", "1", "--no-improvement-trials", "1",
            "--int-dim", "Length", "0", "31", "1", "--input-tf", "1",
            "--script-tf", "5", "--bar-magnifier", "true",
            "--magnifier-samples", "6", "--magnifier-distribution", "triangle",
            "--fixed-input", "BatchPrefixTest", "1",
            "--fixed-input", "BatchPrefixJitter", "0",
            "--fixed-input", "SequenceScore", "10",
            "--fixed-input", "GateAtLength", "2",
            "--fixed-input", "GateEnteredFd", str(entered_write),
            "--fixed-input", "GateReleaseFd", str(release_read),
            "--progress-fd", str(write_fd), "--trials-file", str(trials),
            "--output", "/dev/full" if case == "final-error" else str(final),
        ]
        if watchdog:
            command += ["--trial-timeout-seconds", str(product_seconds)]
        if case == "deadline" and product_seconds:
            command += ["--max-wall-seconds", str(product_seconds)]
        (directory / "command.json").write_text(json.dumps(command) + "\n")
        started = time.monotonic()
        with (directory / "stdout").open("wb") as out, (
                directory / "stderr").open("wb") as err:
            child = subprocess.Popen(command, stdout=out, stderr=err,
                                     pass_fds=(write_fd, entered_write, release_read))
        os.close(entered_write)
        os.close(release_read)
        if broken_progress:
            os.close(write_fd)
        stdout = stderr = None
        admission = {"admitted": False, "product_seconds": product_seconds}
        try:
            observed = b""
            entered = False
            entered_eof = False
            while True:
                if not entered and not entered_eof and select.select(
                        [entered_read], [], [], 0.005)[0]:
                    token = os.read(entered_read, 1)
                    if token and token != b"G":
                        raise AdmissionError("invalid active-trial gate marker")
                    entered = token == b"G"
                    entered_eof = not token
                if read_fd is None:
                    observed = progress_path.read_bytes()
                    time.sleep(0.005)
                elif select.select([read_fd], [], [], 0.005)[0]:
                    observed += os.read(read_fd, 65536)
                if child.poll() is not None:
                    stdout, stderr = wait_for_output(child, directory)
                    if watchdog or (case == "deadline" and product_seconds):
                        self.expired_before_admission(
                            child, stdout, "trial_timeout" if watchdog else "deadline",
                            time.monotonic() - started)
                    raise AdmissionError("child exited before active trial and first batch")
                if entered and observed.count(b"\n") >= 2:
                    # The blocked trial must leave exactly two terminal rows.
                    # A watchdog's extra row is an expiry, not successful admission.
                    lines = observed.splitlines(keepends=True)
                    if len(lines) > 2:
                        if watchdog:
                            stdout, stderr = wait_for_output(child, directory)
                            self.expired_before_admission(
                                child, stdout, "trial_timeout", time.monotonic() - started)
                        raise AdmissionError("active gate emitted more than two terminal records")
                    rows = [json.loads(line) for line in lines]
                    if [row["trial_id"] for row in rows] != [0, 1] or any(
                            row["status"] != "ok" for row in rows):
                        if watchdog and any(row["status"] == "trial_timeout" for row in rows):
                            stdout, stderr = wait_for_output(child, directory)
                            self.expired_before_admission(
                                child, stdout, "trial_timeout", time.monotonic() - started)
                        raise AdmissionError("gate control did not produce two genuine terminals")
                    break
            admitted_at = time.monotonic()
            admission.update(admitted=True, admitted_seconds=admitted_at - started,
                             gated_candidate=2, terminal_ids=[0, 1])
            # The marker/records ended admission, without a clock cutoff. A
            # consumed feature period only requests another attempt, never RED.
            retry_for_budget = (product_seconds and (watchdog or case == "deadline")
                                and admitted_at - started >= product_seconds)
            if retry_for_budget:
                admission["retry_reason"] = "feature period consumed before admission"
            if broken_progress and not retry_for_budget:
                progress.write(observed)
                progress.flush()
                os.close(read_fd)
                read_fd = None
            elif case.startswith("cancel"):
                child.send_signal(signal.SIGINT if case == "cancel-int"
                                  else signal.SIGTERM)
            elif case == "deadline" and product_seconds and not retry_for_budget:
                # The first batch predates admission; keep trial 2 active
                # across the actual deadline, then allow it to complete.
                time.sleep(max(0, admitted_at + product_seconds + 0.2 - time.monotonic()))
            if not watchdog:
                os.write(release_write, b"R")
            admission["intervention_seconds"] = time.monotonic() - started
            stdout, stderr = wait_for_output(child, directory)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
            if read_fd is not None:
                os.close(read_fd)
            os.close(entered_read)
            os.close(release_write)
            progress.close()
            if stdout is None:
                stdout, stderr = wait_for_output(child, directory)
            (directory / "stdout").write_bytes(stdout)
            (directory / "stderr").write_bytes(stderr)
            (directory / "process.json").write_text(json.dumps({
                "returncode": child.returncode, "wall_seconds": time.monotonic() - started,
            }) + "\n")
            (directory / "admission.json").write_text(json.dumps(admission) + "\n")
        result = json.loads(stdout)
        # A watchdog can expire between admission and closing the progress pipe.
        # With no output failure, an intervention after its period proves no
        # precedence ordering. Validate that expiry and retry instead of RED.
        if (watchdog and broken_progress and "failure" not in result
                and admission["intervention_seconds"] >= product_seconds):
            retry_for_budget = True
            admission["retry_reason"] = "feature period consumed before intervention"
            (directory / "admission.json").write_text(json.dumps(admission) + "\n")
        if retry_for_budget:
            self.assertEqual(final.read_bytes(), stdout)
            if watchdog:
                self.expired_before_admission(
                    child, stdout, "trial_timeout", time.monotonic() - started)
            self.assertEqual(child.returncode, 0, stderr)
            self.assertNotIn("failure", result)
            self.assertIn(result["stop_reason"], {"deadline", "no_improvement"})
            self.assertEqual(result["early_stop"]["trigger_trial_id"], 1)
            rows = result["trials"]
            self.assertIn(len(rows), (3, 4))
            self.assertEqual(result["trials_completed"], len(rows))
            self.assertEqual([row["trial_id"] for row in rows], list(range(len(rows))))
            self.assertTrue(all(row["status"] == "ok" for row in result["trials"]))
            raise AdmissionExpired(time.monotonic() - started)
        expected_exit = 3 if watchdog else 1 if "error" in case else 0
        self.assertEqual(child.returncode, expected_exit, stderr)
        if "error" in case:
            self.assertEqual(result["failure"]["code"], "hpo_output_io_failed")
            self.assertEqual(result["failure"]["exit_code"], expected_exit)
        if case == "final-error":
            # The final sink failed only after all reserved trials drained.
            self.assertEqual(len(trials.read_bytes().splitlines()), 4)
            return
        self.assertEqual(final.read_bytes(), stdout)
        self.assertEqual(result["early_stop"]["trigger_trial_id"], 1)
        self.assertEqual(result["early_stop"]["reference_scope"], "part")
        expected_stop = ("trial_timeout" if watchdog else
                         "deadline" if case == "deadline" and product_seconds else
                         "no_improvement" if not product_seconds and not broken_progress else
                         "cancelled")
        self.assertEqual(result["stop_reason"], expected_stop)
        if watchdog:
            # Trial 2 received no release byte before the child exited.
            # Exiting with its timeout record proves the worker was not joined.
            self.assertEqual(sum(row["status"] == "trial_timeout"
                                 for row in result["trials"]), 1)
        return admitted_at - started


if __name__ == "__main__":
    NATIVE, PLUGIN = (Path(sys.argv.pop(1)).resolve() for _ in range(2))
    report_capabilities()
    program = unittest.main(verbosity=2, exit=False)
    skips = [{"test": test.id(), "reason": reason} for test, reason in program.result.skipped]
    capability_skips = {}
    for item in skips:
        match = re.search(r"\bSKIP capability=([^\s]+)", item["reason"])
        if match:
            name = match.group(1)
            capability_skips[name] = capability_skips.get(name, 0) + 1
    print("NO_IMPROVEMENT_SKIP_SUMMARY " + json.dumps({
        "total": len(skips),
        "capability_skips": sum(capability_skips.values()),
        "capabilities": capability_skips,
        "supplied_reference": sum(item["reason"].startswith("supplied reference unavailable:")
                                  for item in skips),
        "skips": skips,
    }), flush=True)
    sys.exit(0 if program.result.wasSuccessful() else 1)
