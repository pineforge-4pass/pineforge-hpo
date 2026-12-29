"""Check native study, symbol, candidate and history readers with marked text files."""

import codecs
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


MARKS = {"utf-8": codecs.BOM_UTF8, "utf-16-le": codecs.BOM_UTF16_LE,
         "utf-16-be": codecs.BOM_UTF16_BE}
TICKER = "TEST:台\ufeff北🌲Ċ਀"  # Two non-LF characters have an 0x0a byte.


def text(document):
    return json.dumps(document, ensure_ascii=False) + "\r\n"


class EditorText(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.file = self.root / "input.json"
        self.bars = self.root / "bars.csv"
        self.prices(self.bars, 102)

    def prices(self, path, close):
        path.write_text("timestamp,open,high,low,close,volume\n"
                        "1700000000000,100,102,99,101,10\n"
                        f"1700000060000,101,103,100,{close},11\n", encoding="utf-8")

    def study(self, *args, sampler="grid", timeframe="5"):
        return ("run", "--strategy", PLUGIN, "--ohlcv", self.bars,
                "--objective", "metrics.all.net_profit", "--input-tf", "1",
                "--script-tf", timeframe, "--bar-magnifier", "true",
                "--magnifier-samples", "6", "--magnifier-distribution", "triangle",
                "--int-dim", "Length", "11", "30", "1", "--sampler", sampler,
                "--workers", "1", "--max-trials", "2", *args)

    def invoke(self, command, data, reject=False):
        self.file.write_bytes(data)
        done = subprocess.run([NATIVE, *command], capture_output=True)
        self.assertEqual(self.file.read_bytes(), data)
        if reject:
            self.assertIn(done.returncode, (1, 2, 4), done.stderr)
            self.assertNotIn(b'"trials": [', done.stdout)
            return
        self.assertEqual(done.returncode, 0, done.stderr)
        result = json.loads(done.stdout)
        if command[0] == "run":
            self.assertEqual([r["status"] for r in result["trials"]], ["ok", "ok"])
        return result

    def compare(self, command, source, block=None):
        def observed(data):
            result = self.invoke(command, data)
            if block:
                self.assertEqual(result[block]["source_sha256"], hashlib.sha256(data).hexdigest())
            if command[0] == "space-info":
                return result
            rows = [(row["parameters"], row["objective"], row["total_trades"])
                    for row in result["trials"]]
            return (rows, result["scoring_identity"], result.get("warm_start_trials"),
                    result.get("candidate_list", {}).get("list_sha256"))

        expected = observed(source.encode())
        for encoding, mark in MARKS.items():
            with self.subTest(encoding=encoding):
                self.assertEqual(observed(mark + source.encode(encoding)), expected)
        return expected

    def test_01_syminfo(self):
        command = self.study("--syminfo", self.file, "--fixed-input", "ExpectedSymbolCalls",
                             f"tickerid={TICKER} ticker={TICKER[5:]} mintick ")
        scores = []
        for tick in (0.25, 1):
            source = text({"syminfo": {"tickerid": TICKER, "mintick": tick}})
            rows = self.compare(command, source)[0]
            scores.append(rows[0][1])
            self.assertEqual([r[2] for r in rows], [11, 12])
        self.assertEqual(scores[1] - scores[0], 75)

    def test_calendar(self):
        calls = "symbol_calendar_days symbol_calendar_open:0 symbol_calendar_close:0 "
        command = self.study("--session-calendar", self.file,
                             "--fixed-input", "ExpectedSymbolCalls", calls)
        identities = []
        for end in (1700000060000, 1700000120000):
            source = text({"schema": "pineforge-symbol-calendar/v1",
                           "sessions": [[1700000000000, end]]})
            identities.append(self.compare(command, source)[1]["session_calendar"])
        self.assertNotEqual(*identities)

    def test_feeds(self):
        command = self.study("--symbol-feeds", self.file, timeframe="1")
        scores = []
        for close in (101, 103):
            # macOS refuses a file name with U+0A00, which Unicode hasn't assigned.
            other = self.root / f"台北🌲Ċਅ-{close}.csv"
            self.prices(other, close)
            source = text({"symbols": {"TEST:B": {"feeds": {"1": other.name}}}})
            scores.append(self.compare(command, source)[0][0][1])
        self.assertEqual(scores[1] - scores[0], 2)

    def test_study(self):
        command = ("space-info", "--spec", self.file)
        for high in (17, 29):
            space = {TICKER: {"kind": "integer", "low": 1, "high": high, "step": 1}}
            source = text({"strategies": [{"search_space": space}],
                           "objective": {"kind": "expression", "direction": "maximize",
                                         "expression": "metrics.all.net_profit"}})
            self.assertEqual(self.compare(command, source)["cardinality"], high)

    def test_candidates(self):
        command = self.study("--candidates", self.file, sampler="candidates")
        first, second = text({"Length": 17}), text({"Length": 23})
        rows = self.compare(command, first + second, "candidate_list")[0]
        self.assertEqual([r[2] for r in rows], [17, 23])
        for encoding, mark in MARKS.items():
            for bad in ("\ufeff" + first + second, first + "\ufeff" + second,
                        first + second + "\x00"):
                self.invoke(command, mark + bad.encode(encoding), reject=True)
            width = len(" ".encode(encoding))
            line = mark + first[:-1].encode(encoding)
            padding = " " * ((65536 - len(line)) // width)
            self.invoke(command, line + (padding + "\n" + second).encode(encoding))
            self.invoke(command, line + (padding + " \n" + second).encode(encoding), reject=True)

    def test_parent(self):
        parent = self.invoke(self.study(sampler="random"), b"")
        command = self.study("--warm-start", self.file, sampler="random")
        first, second = map(text, parent["trials"])
        for source in (text(parent), first + second):
            observed = self.compare(command, source, "warm_start")
            self.assertEqual(len(observed[2]), 2)
        for encoding, mark in MARKS.items():
            self.invoke(command, mark + (first + "\ufeff" + second).encode(encoding), reject=True)

    def test_invalid(self):
        command = self.study("--syminfo", self.file)
        source = text({"mintick": 0.25})
        for encoding in ("utf-16-le", "utf-16-be"):
            mark = MARKS[encoding]
            data = source.encode(encoding)
            for bad in (data, mark + mark + data, mark + " \ufeff".encode(encoding) + data,
                        mark + data + b"\x00", mark + data + "{}".encode(encoding),
                        mark + data + "\x00".encode(encoding),
                        mark + data + " ".encode(encoding) * (512 * 1024)):
                self.invoke(command, bad, reject=True)
            for invalid in ("\ud800", "\udfff", "\ud800X", "\ud800\ud800", "\udc00\ud800"):
                bad = text({"mintick": 1, "note": invalid}).encode(encoding, "surrogatepass")
                self.invoke(command, mark + bad, reject=True)
            # A valid prefix, including the last LF, cannot excuse a truncated pair.
            self.invoke(command, mark + data + "\ud800".encode(encoding, "surrogatepass"),
                        reject=True)


if __name__ == "__main__":
    NATIVE, PLUGIN = (Path(sys.argv.pop(1)).resolve() for _ in range(2))
    unittest.main(verbosity=2)
