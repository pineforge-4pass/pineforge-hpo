#!/usr/bin/env python3
"""Which builds of the strategy have made the trials: what a result says about it, and what the
user hears when a run goes on with trials of another engine or converter.

Usage: test_strategy_builds.py NATIVE VERSIONED_PLUGIN PLUGIN [unittest arguments].
The first library is of the engine that PFH_TEST_ENGINE_VERSION says, the second one says none.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


NATIVE = Path(sys.argv.pop(1)).resolve()
VERSIONED = Path(sys.argv.pop(1)).resolve()
PLUGIN = Path(sys.argv.pop(1)).resolve()

OLD, NEW = "a" * 64, "b" * 64
RANDOM = ("--sampler", "random", "--seed", 7)
TOGETHER = "their numbers don't belong together"
VERSION = (Path(__file__).resolve().parents[1] / "VERSION").read_text(encoding="utf-8").strip()


def entry(key, engine, codegen, from_id, library=None, optimizer=VERSION) -> dict:
    return {"artifact_key": key, "library_sha256": library, "engine": engine, "codegen": codegen,
            "pineforge_hpo_version": optimizer, "from_id": str(from_id)}


class StrategyBuildsTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_strategy_builds_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.bars = self.root / "bars.csv"
        # Every trial fails with another number of bars: the test libraries take just two.
        self.bars.write_text(
            "timestamp,open,high,low,close,volume\n"
            "1700000000000,100,102,99,101,10\n"
            "1700000060000,101,103,100,102,11\n",
            encoding="utf-8")

    def build(self, name: str, *, key=None, codegen=None, plugin=VERSIONED, own_sum=True) -> Path:
        """A library in a folder of its own, with the manifest that the builder writes beside it."""
        place = Path(tempfile.mkdtemp(prefix=f"{name}-", dir=self.root))
        library = place / plugin.name
        shutil.copyfile(plugin, library)
        if codegen:
            total = hashlib.sha256(library.read_bytes()).hexdigest() if own_sum else "0" * 64
            (place / "manifest.json").write_text(json.dumps({
                "input_kind_schema": 1, "inputs": [], "plugin_sha256": total,
                **({"artifact_key": key} if key else {}),
                "request_identity": {"codegen": {"version": codegen}},
            }), encoding="utf-8")
        return library

    def run_study(self, library: Path, *options, engine=None, key=None, trials=4,
                  expected=0) -> tuple[dict, list[str]]:
        """A result and what the runner itself has said on standard error."""
        env = {name: value for name, value in os.environ.items()
               if name != "PFH_TEST_ENGINE_VERSION"}
        if engine:
            env["PFH_TEST_ENGINE_VERSION"] = engine
        done = subprocess.run(
            [str(item) for item in (
                NATIVE, "run", "--strategy", library, "--ohlcv", self.bars,
                "--objective", "metrics.all.net_profit", "--int-dim", "Length", 1, 400, 1,
                "--input-tf", 1, "--script-tf", 5, "--bar-magnifier", "true",
                "--magnifier-samples", 6, "--magnifier-distribution", "triangle",
                "--max-trials", trials, *(("--artifact-key", key) if key else ()), *options)],
            capture_output=True, text=True, check=False, env=env)
        self.assertEqual(done.returncode, expected, done.stderr)
        own = [line.removeprefix("pineforge-hpo-native: ") for line in done.stderr.splitlines()
               if line.startswith("pineforge-hpo-native: ")]
        return json.loads(done.stdout), own

    def saved(self, name: str, document: dict) -> Path:
        path = self.root / name
        path.write_text(json.dumps(document), encoding="utf-8")
        return path

    def older(self, *options, name="older.json") -> tuple[dict, Path]:
        """A study of engine 2.0.2 and codegen 2.0.2, as a file."""
        library = self.build("old", key=OLD, codegen="2.0.2")
        result, said = self.run_study(library, *(options or RANDOM), engine="2.0.2", key=OLD)
        if options[:2] == ("--sampler", "grid"):
            self.assertEqual(said, ["the trial limit covered only 4 of 400 points on the grid"])
        else:
            self.assertEqual(said, [])
        return result, self.saved(name, result)

    def newer(self) -> dict:
        return {"library": self.build("new", key=NEW, codegen="2.0.3"), "engine": "2.0.3",
                "key": NEW}

    def test_a_result_names_the_build_that_has_made_it(self) -> None:
        result, _ = self.older()
        self.assertEqual(result["strategies"], [entry(OLD, "2.0.2", "2.0.2", 0)])

    def test_without_a_key_the_sum_of_the_library_names_the_build(self) -> None:
        library = self.build("plain", codegen="2.0.3")
        total = hashlib.sha256(library.read_bytes()).hexdigest()
        result, said = self.run_study(library, *RANDOM, engine="2.0.3")
        self.assertEqual(result["strategies"], [entry(None, "2.0.3", "2.0.3", 0, total)])
        self.assertEqual(said, [])

    def test_a_manifest_of_another_library_says_nothing_about_this_one(self) -> None:
        for name, options in (("sum", {"own_sum": False}), ("key", {"key": OLD})):
            with self.subTest(other=name):
                library = self.build(name, codegen="2.0.3", **options)
                result, _ = self.run_study(library, *RANDOM, engine="2.0.3",
                                           key=NEW if name == "key" else None)
                self.assertEqual(result["strategies"][0]["codegen"], "unknown")

    def test_a_library_without_versions_runs_and_nothing_is_said(self) -> None:
        library = self.build("silent", plugin=PLUGIN)
        first, said = self.run_study(library, *RANDOM)
        self.assertEqual((first["strategies"][0]["engine"], first["strategies"][0]["codegen"]),
                         ("unknown", "unknown"))
        self.assertEqual(said, [])
        second, said = self.run_study(library, *RANDOM, "--warm-start",
                                      self.saved("silent.json", first))
        self.assertEqual(second["strategies"], first["strategies"])
        self.assertEqual(said, [])
        rows = self.root / "silent.jsonl"
        rows.write_text("".join(json.dumps(row) + "\n" for row in first["trials"]))
        self.assertEqual(self.run_study(library, *RANDOM, "--warm-start", rows)[1], [])

    def test_the_same_build_goes_on_without_a_word(self) -> None:
        first, path = self.older()
        library = self.build("old", key=OLD, codegen="2.0.2")
        second, said = self.run_study(library, *RANDOM, "--warm-start", path, engine="2.0.2",
                                      key=OLD)
        self.assertEqual(second["strategies"], first["strategies"])
        self.assertEqual(said, [])

    def test_another_version_is_named_and_the_user_hears_it(self) -> None:
        for sampler in (RANDOM, ("--sampler", "tpe", "--seed", 7), ("--sampler", "grid"),
                        ("--sampler", "sobol", "--seed", 7)):
            with self.subTest(sampler=sampler[1]):
                first, path = self.older(*sampler)
                new = self.newer()
                second, said = self.run_study(new["library"], *sampler, "--warm-start", path,
                                              engine=new["engine"], key=new["key"])
                self.assertEqual(second["strategies"], [entry(OLD, "2.0.2", "2.0.2", 0),
                                                        entry(NEW, "2.0.3", "2.0.3", 4)])
                self.assertEqual(len(said), 1, said)
                self.assertIn("made with engine 2.0.2 and codegen 2.0.2; the new ones are made "
                              "with engine 2.0.3 and codegen 2.0.3", said[0])
                self.assertIn(TOGETHER, said[0])
                # The older rows stay as they were.
                self.assertEqual(second["warm_start_trials"], first["trials"])
                # They are still there in a third part, although its own build is the last one.
                third, said = self.run_study(new["library"], *sampler, "--warm-start",
                                             self.saved("second.json", second),
                                             engine=new["engine"], key=new["key"])
                self.assertEqual(third["strategies"], second["strategies"])
                self.assertIn("made with engine 2.0.2 and codegen 2.0.2;", said[0])

    def test_another_converter_alone_is_named_too(self) -> None:
        _, path = self.older()
        library = self.build("new", key=NEW, codegen="2.0.3")
        result, said = self.run_study(library, *RANDOM, "--warm-start", path, engine="2.0.2",
                                      key=NEW)
        self.assertEqual([(item["engine"], item["codegen"]) for item in result["strategies"]],
                         [("2.0.2", "2.0.2"), ("2.0.2", "2.0.3")])
        self.assertIn("engine 2.0.2 and codegen 2.0.2; the new ones are made with engine 2.0.2 "
                      "and codegen 2.0.3", said[0])

    def test_another_build_of_the_same_versions_is_listed_without_a_word(self) -> None:
        _, path = self.older()
        library = self.build("new", key=NEW, codegen="2.0.2")
        result, said = self.run_study(library, *RANDOM, "--warm-start", path, engine="2.0.2",
                                      key=NEW)
        self.assertEqual([item["from_id"] for item in result["strategies"]], ["0", "4"])
        self.assertEqual(said, [])

    def test_another_version_of_the_optimizer_is_listed_without_a_word(self) -> None:
        first, _ = self.older()
        earlier = [{**first["strategies"][0], "pineforge_hpo_version": "2.0.1"}]
        library = self.build("old", key=OLD, codegen="2.0.2")
        result, said = self.run_study(library, *RANDOM, "--warm-start",
                                      self.saved("earlier.json", {**first, "strategies": earlier}),
                                      engine="2.0.2", key=OLD)
        self.assertEqual(result["strategies"],
                         [entry(OLD, "2.0.2", "2.0.2", 0, optimizer="2.0.1"),
                          entry(OLD, "2.0.2", "2.0.2", 4)])
        self.assertEqual(said, [])

    def test_older_trials_that_do_not_say_who_made_them(self) -> None:
        first, _ = self.older()
        new = self.newer()
        rows = self.root / "older.jsonl"
        rows.write_text("".join(json.dumps(row) + "\n" for row in first["trials"]))
        before = {name: value for name, value in first.items() if name != "strategies"}
        broken = [{**first, "strategies": value} for value in (
            "nothing", [], [1], [{}], [{**first["strategies"][0], "from_id": "x"}],
            [{**first["strategies"][0], "engine": None}],
            [{**first["strategies"][0], "pineforge_hpo_version": None}])]
        files = [rows, self.saved("before.json", before)] + [
            self.saved(f"broken-{index}.json", document) for index, document in enumerate(broken)]
        for path in files:
            with self.subTest(older=path.name):
                result, said = self.run_study(new["library"], *RANDOM, "--warm-start", path,
                                              engine=new["engine"], key=new["key"])
                self.assertEqual(result["strategies"], [entry(NEW, "2.0.3", "2.0.3", 4)])
                self.assertEqual(len(said), 1, said)
                self.assertIn("don't say which engine and codegen made them; the new ones are "
                              "made with engine 2.0.3 and codegen 2.0.3", said[0])
        # The next part has some that say it and some that don't.
        _, said = self.run_study(new["library"], *RANDOM, "--warm-start",
                                 self.saved("second.json", result),
                                 engine=new["engine"], key=new["key"])
        self.assertIn("some of the older trials don't say which engine and codegen made them",
                      said[0])

    def test_a_folder_remembers_trials_whose_build_is_unknown(self) -> None:
        rows = self.root / "older.jsonl"
        first, complete = self.older("--sampler", "grid", "--trials-file", rows)
        library = self.build("old", key=OLD, codegen="2.0.2")
        # With just trials 1 and 3, neither zero nor the next id minus the count gives the first.
        sparse = self.root / "sparse.jsonl"
        subset = first["trials"][1::2]
        sparse.write_text("".join(json.dumps(row) + "\n" for row in subset), encoding="utf-8")

        for parent, history in ((complete, first["trials"]), (rows, first["trials"]),
                                (sparse, subset)):
            ids = [row["trial_id"] for row in history]
            known_from = min(ids) if parent == complete else max(ids) + 1
            folder = self.root / f"study-{parent.name}"
            # Keep every row in best-k so that the older trials still have to count on reopen.
            options = (library, "--sampler", "grid", "--study-dir", folder,
                       "--trials-out", "best-k", "--best-k", len(history) + 2)
            for part, warm in enumerate((("--warm-start", parent), ()), start=1):
                with self.subTest(parent=parent.name, part=part):
                    result, _ = self.run_study(*options, *warm, engine="2.0.2", key=OLD, trials=1)
                    self.assertEqual(result["trials_completed"], len(history) + part)
                    self.assertEqual(len(result["trials"]), len(history) + part)
                    self.assertEqual(result["trials"][:len(history)], history)
                    best = max(result["trials"], key=lambda row: row["objective"])
                    self.assertEqual((result["best_trial_id"], result["best_value"]),
                                     (best["trial_id"], best["objective"]))
                    self.assertEqual([(item["artifact_key"], item["from_id"])
                                      for item in result["strategies"]], [(OLD, str(known_from))])
                    about = result["study_folder"]
                    if parent == complete:
                        self.assertIs(about["exact"], True)
                        self.assertIsNone(about["inexact_from"])
                        self.assertIsNone(about["inexact_reason"])
                    else:
                        self.assertIs(about["exact"], False)
                        self.assertEqual(about["inexact_from"], str(min(ids)))
                        reason = about["inexact_reason"]
                        self.assertRegex(reason, r"(?i)strategy|build|library|engine|codegen")
                        self.assertRegex(reason, r"(?i)unknown|missing|lack|without|not |n't |no ")

    def test_a_study_in_a_folder_has_the_same_list(self) -> None:
        _, path = self.older()
        new = self.newer()
        folder = self.root / "study"
        both = [entry(OLD, "2.0.2", "2.0.2", 0), entry(NEW, "2.0.3", "2.0.3", 4)]

        def listed(result: dict) -> list[dict]:
            kept = json.loads((folder / "study.json").read_text())["strategies"]
            self.assertEqual(result["strategies"], kept)
            # The folder also keeps the sum of its own libraries.
            self.assertEqual([len(item["library_sha256"] or "") for item in kept],
                             [0] + [64] * (len(kept) - 1))
            return [{**item, "library_sha256": None} for item in kept]

        first, said = self.run_study(new["library"], *RANDOM, "--warm-start", path,
                                     "--study-dir", folder, engine=new["engine"], key=new["key"])
        self.assertEqual(listed(first), both)
        self.assertIn("made with engine 2.0.2 and codegen 2.0.2", said[0])
        self.assertEqual((first["study_folder"]["exact"], first["study_folder"]["inexact_from"]),
                         (False, "4"))
        second, said = self.run_study(new["library"], *RANDOM, "--study-dir", folder,
                                      engine=new["engine"], key=new["key"])
        self.assertEqual(listed(second), both)
        self.assertEqual(said, [])
        later = self.build("later", key="c" * 64, codegen="2.1.0")
        third, _ = self.run_study(later, *RANDOM, "--study-dir", folder, "--accept-new-strategy",
                                  engine="2.1.0", key="c" * 64)
        self.assertEqual(listed(third), [*both, entry("c" * 64, "2.1.0", "2.1.0", 12)])


if __name__ == "__main__":
    unittest.main()
