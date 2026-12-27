"""A byte order mark belongs to the file, never to an individual JSON line."""

from codecs import BOM_UTF8 as BOM
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "python"))

from pineforge_hpo import cli, continuation  # noqa: E402
from pineforge_hpo._rows import RowsError, read_source  # noqa: E402
from pineforge_hpo.holdout import holdout_compare  # noqa: E402
from pineforge_hpo.study_spec import StudySpecError, load_study_spec  # noqa: E402

EXAMPLE = ROOT / "examples/single_strategy/study.json"


def encoded(document):
    return json.dumps(document, ensure_ascii=False).encode()


class EditorMarks(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name).resolve()
        self.spec = self.root / "study.json"

    def test_powershell_market_and_study(self):
        path = self.root / "market.json"
        for encoding in ("utf-16-le", "utf-16-be"):
            with self.subTest(encoding=encoding):
                name = "台\ufeff北📊"
                market = json.dumps({"tickerid": name}, ensure_ascii=False)
                path.write_bytes(("\ufeff" + market).encode(encoding))
                self.assertEqual(cli._read_json_input(path, "market"), {"tickerid": name})
                self.spec.write_bytes(("\ufeff" + EXAMPLE.read_text(encoding="utf-8")).encode(encoding))
                self.assertEqual(load_study_spec(self.spec).strategy.id,
                                 load_study_spec(EXAMPLE).strategy.id)
                for invalid in (market, "\ufeff\ufeff" + market, '\ufeff{"name":"\ud800"}'):
                    path.write_bytes(invalid.encode(encoding, errors="surrogatepass"))
                    with self.assertRaises(cli.CliError):
                        cli._read_json_input(path, "market")

    def test_study_keeps_interior_mark_and_forwards_candidate_file(self):
        study = json.loads(EXAMPLE.read_bytes())
        study["strategies"][0]["id"] = "台\ufeff北"
        for entry in (101, 103):
            path = self.root / f"choices-{entry}.jsonl"
            data = BOM + encoded({"Entry Level": entry, "Exit Level": 98}) + b"\n"
            path.write_bytes(data)
            study["sampler"].update(
                kind="candidates", trials=1, config={"candidates_file": path.name}
            )
            for prefix in (b"", BOM):
                with self.subTest(prefix=prefix, entry=entry):
                    self.spec.write_bytes(prefix + encoded(study))
                    spec = load_study_spec(self.spec)
                    self.assertEqual(spec.strategy.id, "台\ufeff北")
                    command = cli._native_command(
                        spec, native=Path("run"), plugin=Path("plugin"), artifact_key=""
                    )
                    listed = command[command.index("--candidates") + 1]
                    self.assertEqual(listed, str(path))
                    self.assertEqual(path.read_bytes(), data)

    def test_study_rejects_other_prefixes_and_bad_utf8(self):
        data = EXAMPLE.read_bytes()
        for prefix in (BOM + BOM, b" " + BOM, b"\n" + BOM, BOM[:2] + b"\xbe"):
            with self.subTest(prefix=prefix), self.assertRaises(StudySpecError):
                self.spec.write_bytes(prefix + data)
                load_study_spec(self.spec)
        for bad in (BOM[:2], BOM + data.replace(b"threshold", b"th\xffreshold")):
            self.spec.write_bytes(bad)
            with self.assertRaises(UnicodeDecodeError):
                load_study_spec(self.spec)

    def test_market_and_calendar_still_have_to_agree(self):
        market = self.root / "market.json"
        calendar = self.root / "calendar.json"
        days = {"schema": "pineforge-symbol-calendar/v1", "sessions": [[100, 200]]}
        for ticker in ("TEST:A", "TEST:B"):
            market.write_bytes(BOM + encoded({"syminfo": {"tickerid": ticker}}))
            for symbol in ("TEST:A", "TEST:B"):
                with self.subTest(ticker=ticker, symbol=symbol):
                    calendar.write_bytes(BOM + encoded(dict(days, symbol=symbol)))
                    if symbol == ticker:
                        options = cli._symbol_options(market, calendar)
                        self.assertEqual(options[1::2], [str(market), str(calendar)])
                    else:
                        with self.assertRaisesRegex(cli.CliError, "not the syminfo"):
                            cli._symbol_options(market, calendar)

    def test_encoder_protects_prices_named_by_marked_symbol_index(self):
        index = self.root / "symbols.json"
        self.spec.write_bytes(BOM + encoded({"symbol_feeds": index.name}))
        outputs = cli._OutputPaths()
        outputs.add("--output", self.root / "prices.csv")
        for name in ("other.csv", "prices.csv"):
            symbol = {"feeds": {"1": name}}
            index.write_bytes(BOM + encoded({"symbols": {"TEST:A": symbol}}))
            if name == "prices.csv":
                with self.assertRaisesRegex(cli.CliError, "price file in the feed"):
                    cli._protect_encoding_inputs(outputs, self.spec)
            else:
                cli._protect_encoding_inputs(outputs, self.spec)

    def test_marked_configuration_is_still_strict(self):
        path = self.root / "calendar.json"
        for data in (
            BOM + BOM + b"{}",
            b" " + BOM + b"{}",
            BOM + b'{"symbol":"\xff"}',
            BOM + b'{"sessions":[],"sessions":[]}',
        ):
            path.write_bytes(data)
            with self.subTest(data=data):
                with self.assertRaises(cli.CliError) as raised:
                    cli._symbol_options(None, path)
                self.assertEqual(raised.exception.code, "hpo_input_file_invalid")

    def test_generated_manifest_stays_strict(self):
        path = self.root / "manifest.json"
        path.write_bytes(BOM + b"{}")
        artifact = {"manifest": path, "provenance": None}
        with self.assertRaisesRegex(cli.CliError, "artifact manifest.*not valid JSON"):
            cli._window_plan_options(artifact, None, None)

    def test_parent_rows_and_raw_digest(self):
        study = load_study_spec(EXAMPLE)
        rows = [
            {
                "trial_id": i,
                "parameters": {"Entry Level": 101 + i, "Exit Level": 98},
                "status": "ok",
                "feasible": True,
                "objective": i,
                "space": continuation.recorded_space(study),
                "note": "a\ufeffb",
            }
            for i in range(2)
        ]
        path = self.root / "parent"
        for score in (-1, 7):
            rows[0]["objective"] = score
            lines = b"\r\n".join(map(encoded, rows))
            for payload in (encoded({"trials": rows}), encoded(rows), lines):
                for encoding in ("utf-8", "utf-8-sig", "utf-16"):
                    data = payload.decode().encode(encoding)
                    with self.subTest(score=score, encoding=encoding, start=payload[:15]):
                        path.write_bytes(data)
                        history = continuation.load_warm_start(study, path)
                        self.assertEqual(history.trials, tuple(rows))
                        digest = hashlib.sha256(data).hexdigest()
                        self.assertEqual(history.source_sha256, digest)
                        self.assertEqual([r.raw for r in read_source(path).rows], rows)

        for bad in (
            BOM + BOM + lines,
            b" " + BOM + lines,
            lines.replace(b"\n", b"\n" + BOM),
            BOM + lines.replace(BOM, b"\xff"),
        ):
            path.write_bytes(bad)
            with self.assertRaises(continuation.WarmStartError):
                continuation.load_warm_start(study, path)
            with self.assertRaises(RowsError):
                read_source(path)

        # Holdout reopens a result to distinguish inherited and newly scored rows.
        result = {"warm_start_trials": rows[:1], "trials": rows[1:]}
        path.write_bytes(BOM + encoded(result))
        options = dict(metric="objective", direction="maximize", k=1)
        self.assertEqual(
            holdout_compare(rows[1:], path, **options),
            holdout_compare(rows[1:], result, **options),
        )


if __name__ == "__main__":
    unittest.main()
