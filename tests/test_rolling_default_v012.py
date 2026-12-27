#!/usr/bin/env python3
"""The default schedule gives the bytes of v0.12.0.

A native binary built from the v0.12.0 tag (the baseline) and the build under test run the same
studies at 1, 2, 4 and 8 workers: the baseline without any schedule option, the build under test
once without it and once with `--schedule batches`. For grid, random, tpe (with and without
replacement) and dlib_global the `trials[]` bytes and the whole result must match byte for byte;
the only differences allowed are the version string that names the running release and the line
that names the builds of the strategy, which came later. (The sobol and candidates samplers do
not exist in v0.12.0, so they have no baseline.)

The test needs two binaries, so it takes the baseline path as an argument. When the path is not a
file, optional mode reports a skip (exit status 77); --require-baseline instead reports an error
(exit status 1). Configure with -DPINEFORGE_HPO_V012_NATIVE=<path> to supply the baseline and
-DPINEFORGE_HPO_REQUIRE_V012_BASELINE=ON to require it in CTest. Main/dispatch native CI supplies
and requires the baseline; local builds default to optional mode.

Usage: test_rolling_default_v012.py NATIVE BASELINE PLUGIN [--require-baseline] [unittest arguments]
"""

from __future__ import annotations

import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from scoring_wire import scoring_line


NATIVE = Path(sys.argv.pop(1)).resolve()
BASELINE_PATH = Path(sys.argv.pop(1))
PLUGIN = Path(sys.argv.pop(1)).resolve()
REQUIRE_BASELINE = "--require-baseline" in sys.argv[1:]
if REQUIRE_BASELINE:
    sys.argv.remove("--require-baseline")

if not BASELINE_PATH.is_file():
    if REQUIRE_BASELINE:
        sys.stderr.write(
            "ERROR: required v0.12.0 native binary was not provided "
            f"or is not a regular file: {BASELINE_PATH} (configure with "
            "-DPINEFORGE_HPO_V012_NATIVE=<path to a pineforge-hpo-native built from the "
            "v0.12.0 tag>)\n"
        )
        sys.exit(1)
    sys.stderr.write(
        "SKIP: no v0.12.0 native binary was provided (configure with "
        "-DPINEFORGE_HPO_V012_NATIVE=<path to a pineforge-hpo-native built from the v0.12.0 tag>)\n"
    )
    sys.exit(77)
BASELINE = BASELINE_PATH.resolve()

VERSION_FIELD = re.compile(rb'"pineforge_hpo_version": "[^"]*"')
VERSION_PLACEHOLDER = b'"pineforge_hpo_version": "<version>"'
STRATEGIES_LINE = re.compile(rb'^  "strategies": \[.*\],\n', re.MULTILINE)


class DefaultUnchangedTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.csv = Path(self.directory.name) / "bars.csv"
        self.csv.write_text(
            "timestamp,open,high,low,close,volume\n"
            + "".join(
                f"{1700000000000 + index * 60000},100,102,99,101,10\n"
                for index in range(64)
            ),
            encoding="utf-8",
        )

    def arguments(self, *extra: str, workers: int = 4, sampler: str = "tpe"):
        return [
            "run", "--strategy", str(PLUGIN),
            "--ohlcv", str(self.csv), "--objective", "metrics.all.net_profit",
            "--sampler", sampler, "--max-trials", "32", "--seed", "90210",
            "--workers", str(workers), "--input-tf", "1", "--script-tf", "5",
            "--chart-timezone", "Asia/Taipei", "--bar-magnifier", "true",
            "--magnifier-samples", "6", "--magnifier-distribution", "triangle",
            "--fixed-input", "BatchPrefixTest", "1",
            "--int-dim", "Length", "1", "100", "1", *extra,
        ]

    def invoke(self, binary: Path, *extra: str, workers: int = 4, sampler: str = "tpe"):
        return subprocess.run(
            [str(binary), *self.arguments(*extra, workers=workers, sampler=sampler)],
            capture_output=True, check=False,
        )

    def stdout_of(self, completed) -> bytes:
        self.assertEqual(completed.returncode, 0, completed.stderr.decode(errors="replace"))
        return completed.stdout

    def trial_bytes(self, completed) -> bytes:
        stdout = self.stdout_of(completed)
        start = stdout.index(b'  "trials": [') + len(b'  "trials": ')
        return stdout[start:stdout.rfind(b"\n}")]

    def whole_result(self, completed, *, names_builds: bool = True) -> bytes:
        """The whole result as raw bytes, with the version string replaced and without the line
        that names the builds of the strategy."""
        replaced, count = VERSION_FIELD.subn(VERSION_PLACEHOLDER, self.stdout_of(completed))
        self.assertEqual(count, 1, "the result must record its version exactly once")
        replaced, count = STRATEGIES_LINE.subn(b"", replaced)
        self.assertEqual(count, int(names_builds), "lines that name the builds of the strategy")
        scoring = scoring_line(PLUGIN, self.csv, timezone="Asia/Taipei", fixed={"BatchPrefixTest": "1"})
        self.assertEqual(replaced.count(scoring), int(names_builds))
        replaced = replaced.replace(scoring, b"")
        return replaced

    def test_the_two_binaries_are_different_builds(self) -> None:
        """Fails if the baseline is a copy of the build under test, which would make every
        comparison below prove nothing: the two files must differ, and only the build under test
        may accept --schedule."""
        self.assertNotEqual(hashlib.sha256(NATIVE.read_bytes()).hexdigest(),
                            hashlib.sha256(BASELINE.read_bytes()).hexdigest(),
                            "the baseline binary is the build under test")
        baseline = self.invoke(BASELINE, "--schedule", "rolling", sampler="grid")
        self.assertNotEqual(baseline.returncode, 0,
                            "the baseline accepted --schedule: it is not a v0.12.0 build")
        current = self.invoke(NATIVE, "--schedule", "rolling", sampler="grid")
        self.assertEqual(current.returncode, 0, current.stderr.decode(errors="replace"))

    def test_default_matches_v012(self) -> None:
        """Fails on any byte of difference in trials[] or anywhere else in the whole result,
        except the version string and the line of the strategy's builds, between the baseline and
        the build under test with the schedule unset or set to batches, for each sampler at each
        worker count."""
        # With so many candidates the sampler asks in two groups which of them are taken.
        once = ("--candidate-policy", "without_replacement", "--tpe-ei-candidates", "100")
        for sampler, *policy in (("grid",), ("random",), ("tpe",), ("tpe", *once),
                                 ("dlib_global",)):
            for workers in (1, 2, 4, 8):
                with self.subTest(sampler=sampler, policy=policy, workers=workers):
                    baseline = self.invoke(BASELINE, *policy, sampler=sampler, workers=workers)
                    omitted = self.invoke(NATIVE, *policy, sampler=sampler, workers=workers)
                    explicit = self.invoke(NATIVE, "--schedule", "batches", *policy,
                                           sampler=sampler, workers=workers)
                    reference = self.trial_bytes(baseline)
                    self.assertEqual(self.trial_bytes(omitted), reference,
                                     "trials[] differs with the schedule unset")
                    self.assertEqual(self.trial_bytes(explicit), reference,
                                     "trials[] differs with --schedule batches")
                    whole = self.whole_result(baseline, names_builds=False)
                    self.assertEqual(self.whole_result(omitted), whole,
                                     "the result differs with the schedule unset")
                    self.assertEqual(self.whole_result(explicit), whole,
                                     "the result differs with --schedule batches")


if __name__ == "__main__":
    unittest.main()
