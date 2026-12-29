#!/usr/bin/env python3
"""The runner reads times in other units, in price files and as the start of trading, and
timeframes as exchanges write them.

Usage: test_price_times.py NATIVE STRATEGY FAKE [unittest arguments].
STRATEGY is the test strategy of walk-forward. FAKE also takes finer bars and those of other symbols.
"""

from __future__ import annotations

from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


NATIVE = Path(sys.argv.pop(1)).resolve()
STRATEGY = Path(sys.argv.pop(1)).resolve()
FAKE = Path(sys.argv.pop(1)).resolve()

FIRST = 1704067200000  # Monday, 1 January 2024, in milliseconds
DAY = 86_400_000
LENGTHS = {"15": 900_000, "240": 14_400_000, "1D": 86_400_000}
# How a unit writes a time.
UNITS = {
    "seconds": lambda ms: ms // 1000,
    "microseconds": lambda ms: ms * 1000,
    "nanoseconds": lambda ms: ms * 1_000_000,
}


def digits(form: str):
    return lambda ms: int(datetime.fromtimestamp(ms / 1000, timezone.utc).strftime(form))


# What a price file can have besides, by the words of the notice.
FORMS = {**UNITS, "UTC dates such as 20240112093000": digits("%Y%m%d%H%M%S")}
DATES = "UTC dates such as 20240112"


def converted(name, unit: str, first: int = FIRST) -> str:
    when = datetime.fromtimestamp(first / 1000, timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    return (f"pineforge-hpo-native: Converted the times of {name} ({unit}) to milliseconds. "
            f"The first bar opens at {when}. For a single backtest, engine 2.0.2 and older ones "
            "need milliseconds.")


def times(timeframe: str, count: int = 40, first: int = FIRST) -> list[int]:
    """The opening times of bars, those of days without the weekends."""
    stamps = [first + number * LENGTHS[timeframe] for number in range(count)]
    return [one for number, one in enumerate(stamps) if timeframe != "1D" or number % 7 < 5]


class PriceTimesTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory(prefix="pf_price_times_")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def write(self, stamps: list[int], name: str = "bars.csv", closes=None) -> Path:
        path = self.root / name
        rows = ["timestamp,open,high,low,close,volume" + (",time_close" if closes else "")]
        for number, stamp in enumerate(stamps):
            price = 100 + number % 7
            close = f",{closes[number]}" if closes else ""
            rows.append(f"{stamp},{price},{price + 2},{price - 2},{price + 1},1{close}")
        path.write_text("\n".join(rows) + "\n", encoding="utf-8")
        return path

    def native(self, *options, code=0) -> subprocess.CompletedProcess[str]:
        done = subprocess.run(
            [str(item) for item in (NATIVE, "run", "--objective", "metrics.all.net_profit",
                                    "--sampler", "grid", "--workers", 1, *options)],
            capture_output=True, text=True, check=False)
        self.assertEqual(done.returncode, code, done.stderr)
        return done

    def run_study(self, timeframe: str, *options, code=0) -> subprocess.CompletedProcess[str]:
        """Runs one trial."""
        return self.native("--strategy", STRATEGY, "--int-dim", "Length", 2, 2, 1, "--input-tf",
                           timeframe, "--script-tf", timeframe, *options, code=code)

    def run_fake(self, script_tf: str, *options, code=0) -> subprocess.CompletedProcess[str]:
        """Runs two trials on two bars, with the settings that the fake asks for."""
        chart = self.write([FIRST, FIRST + 60_000], "chart.csv")
        return self.native("--strategy", FAKE, "--ohlcv", chart, "--int-dim", "Length", 11, 12, 1,
                           "--input-tf", 1, "--script-tf", script_tf, "--bar-magnifier", "true",
                           "--magnifier-samples", 6, "--magnifier-distribution", "triangle",
                           *options, code=code)

    def said(self, done) -> list[str]:
        return [line for line in done.stderr.splitlines() if "times of" in line or " time " in line]

    def same(self, run, timeframe: str, right, other, notice: str) -> dict:
        """Both runs give the same result, byte for byte, and only the second one says something
        on its times."""
        first, second = (run(timeframe, *options) for options in (right, other))
        self.assertEqual(second.stdout, first.stdout)
        self.assertEqual((self.said(first), self.said(second)), ([], [notice]))
        return json.loads(first.stdout)["trials"][0]

    def forms(self, timeframe: str):
        return {**FORMS, **({DATES: digits("%Y%m%d")} if timeframe == "1D" else {})}.items()

    def test_a_chart_in_another_unit(self) -> None:
        for timeframe in LENGTHS:
            right = self.write(times(timeframe), "right.csv")
            for unit, write in self.forms(timeframe):
                with self.subTest(timeframe=timeframe, unit=unit):
                    path = self.write([write(stamp) for stamp in times(timeframe)])
                    trial = self.same(self.run_study, timeframe, ("--ohlcv", right),
                                      ("--ohlcv", path), converted(path, unit))
                    self.assertGreater(trial["total_trades"], 0)

    def test_the_newer_part_of_a_file_in_another_unit(self) -> None:
        right = self.write(times("15"), "right.csv")
        for unit, write in FORMS.items():
            if unit == "seconds":
                continue  # They would lie ahead of the milliseconds: no order, so no such file.
            with self.subTest(unit=unit):
                stamps = times("15")
                stamps[20:] = [write(stamp) for stamp in stamps[20:]]
                path = self.write(stamps)
                self.same(self.run_study, "15", ("--ohlcv", right), ("--ohlcv", path),
                          converted(path, f"{unit} from line 22 on"))

    def test_seconds_with_a_wrong_timeframe(self) -> None:
        right = self.write(times("240"), "right.csv")
        path = self.write([stamp // 1000 for stamp in times("240")])
        for told in ("15", "60", "1D"):
            with self.subTest(told=told):
                self.same(self.run_study, told, ("--ohlcv", right), ("--ohlcv", path),
                          converted(path, "seconds"))

    def test_made_up_bars_beside_1970_are_no_seconds(self) -> None:
        for first in (0, 1000, 60_000):
            for timeframe in LENGTHS:
                with self.subTest(first=first, timeframe=timeframe):
                    done = self.run_study(
                        timeframe, "--ohlcv", self.write(times(timeframe, first=first)))
                    self.assertEqual(self.said(done), [])

    def test_a_time_of_no_unit_counts_as_it_stands(self) -> None:
        ticks = [621_355_968_000_000_000 + stamp * 10_000 for stamp in times("15")]
        minutes = [20240101096000 + number for number in range(40)]  # sixty of them
        later = times("15", first=7_258_118_400_000)  # 2200
        for stamps, row in ((ticks, 2), (minutes, 2), (later, 2),
                            ([*times("15")[:30], *ticks[30:]], 32)):
            with self.subTest(first=stamps[0], row=row):
                path = self.write(stamps)
                done = self.run_study("15", "--ohlcv", path)
                first = (f"{path} line {row}: {stamps[row - 2]} is no time before the year 2100, "
                         "in milliseconds or in another unit.")
                whole = (f"{first} It counts as milliseconds as it stands, so days and hours are "
                         "wrong there.")
                self.assertEqual(self.said(done), [
                    f"pineforge-hpo-native: warning: {whole}",
                    f"pineforge-hpo-native: {first} This holds for every set of the search."])
                # Every figure can be wrong, so it stands ahead of them.
                self.assertEqual(json.loads(done.stdout)["read_first"], [whole])

    def test_a_binary_chart_in_another_unit(self) -> None:
        def binary(stamps, name):
            path = self.root / name
            path.write_bytes(b"".join(struct.pack(
                "<5dq", 100 + n % 7, 102 + n % 7, 98 + n % 7, 101 + n % 7, 1, stamp)
                for n, stamp in enumerate(stamps)))
            Path(f"{path}.json").write_text(json.dumps({
                "format": "pf_bar_t/v1", "record_size": 48, "symbol": "TEST", "tf": "15",
                "count": len(stamps), "first_ts": stamps[0], "last_ts": stamps[-1],
                "sha256": hashlib.sha256(path.read_bytes()).hexdigest()}), encoding="utf-8")
            return path

        right = binary(times("15"), "right.bin")
        for unit, write in FORMS.items():
            with self.subTest(unit=unit):
                path = binary([write(stamp) for stamp in times("15")], "other.bin")
                self.same(self.run_study, "15", ("--ohlcv-bin", right), ("--ohlcv-bin", path),
                          converted(path, unit))

    def test_the_finer_bars_of_the_chart(self) -> None:
        seconds = [FIRST + number * 15_000 for number in range(8)]
        finer = ("--aux-security-input-tf", "15S", "--aux-security-feed")
        right = self.write(seconds, "right.csv")
        for unit, write in FORMS.items():
            with self.subTest(unit=unit):
                path = self.write([write(stamp) for stamp in seconds], "finer.csv")
                self.same(self.run_fake, "5", (*finer, right), (*finer, path),
                          converted(path, unit))

    def test_the_bars_of_another_symbol(self) -> None:
        for timeframe in ("15", "1D"):
            opens = times(timeframe)
            for with_closes in (False, True):
                closes = [stamp + LENGTHS[timeframe] for stamp in opens] if with_closes else None

                def index(write, name, timeframe=timeframe, opens=opens, closes=closes):
                    prices = self.write([write(stamp) for stamp in opens], f"{name}.csv",
                                        closes and [write(stamp) for stamp in closes])
                    path = self.root / f"{name}.json"
                    path.write_text(json.dumps({"symbols": {"OTHER:Y": {
                        "feeds": {timeframe: prices.name}}}}), encoding="utf-8")
                    return path, f"feed OTHER:Y@{timeframe} ({prices})"

                right, _ = index(lambda ms: ms, "right")
                for unit, write in self.forms(timeframe):
                    with self.subTest(timeframe=timeframe, unit=unit, closes=with_closes):
                        path, name = index(write, "other")
                        self.same(self.run_fake, "1", ("--symbol-feeds", right),
                                  ("--symbol-feeds", path), converted(name, unit))

    def test_timeframes_as_exchanges_write_them(self) -> None:
        def took(run, plain: str, written: str, *options) -> None:
            right, other = (run(timeframe, *options) for timeframe in (plain, written))
            self.assertEqual(other.stdout, right.stdout)
            self.assertNotIn("Took", right.stderr)
            minutes = ", in minutes; a month is an M" if written.endswith("m") else ""
            self.assertEqual([line for line in other.stderr.splitlines() if "Took" in line], [
                f"pineforge-hpo-native: Took the timeframe {written} as {plain}{minutes}. For a "
                f"single backtest, engine 2.0.2 and older ones need {plain}."])

        for plain, others in (("15", ("15m", "15min")), ("240", ("4h", "4H")), ("1D", ("1d", "d"))):
            chart = ("--ohlcv", self.write(times(plain)))
            for written in others:
                with self.subTest(written=written):
                    took(self.run_study, plain, written, *chart)
        finer = self.write([FIRST + number * 15_000 for number in range(8)], "finer.csv")
        took(lambda timeframe: self.run_fake("5", "--aux-security-input-tf", timeframe,
                                             "--aux-security-feed", finer), "15S", "15s")
        chart = ("--ohlcv", self.write(times("15")))
        for written in ("0h", "h1", "m", "15M", "1x", "15 m"):
            with self.subTest(written=written):
                self.assertNotIn("Took", self.run_study(written, *chart, code=2).stderr)

    def test_older_trials_that_read_these_inputs_otherwise(self) -> None:
        def line(how: str, unless: str = "") -> str:
            return (f"pineforge-hpo-native: Up to 2.0.2 {how}. If the older trials come from there"
                    f"{unless}, their scores are wrong beside the new ones: begin a new study.")

        times_line = line("a search took the times of these prices as milliseconds")
        ticker_line = line("syminfo.ticker was UNKNOWN in a search with this --syminfo file",
                           " and the script asks for its ticker")
        both = line("a search took the times of these prices as milliseconds, and syminfo.ticker "
                    "was UNKNOWN")
        chart = [FIRST, FIRST + 60_000]
        plain, seconds = self.write(chart), self.write([ms // 1000 for ms in chart], "seconds.csv")
        finer = [FIRST + number * 15_000 for number in range(8)]
        finer_seconds = ("--aux-security-input-tf", "15S", "--aux-security-feed",
                         self.write([ms // 1000 for ms in finer], "finer.csv"))
        market, named = self.root / "market.json", self.root / "named.json"
        market.write_text(json.dumps({"tickerid": "TEST:DEMO", "session": "24x7"}))
        named.write_text(json.dumps({"tickerid": "TEST:DEMO", "ticker": "DEMO", "session": "24x7"}))

        def play(prices: Path, *options, older=None) -> subprocess.CompletedProcess[str]:
            return self.native("--strategy", FAKE, "--ohlcv", prices, "--int-dim", "Length", 11, 14,
                               1, "--max-trials", 2, "--input-tf", 1, "--script-tf", 5,
                               "--bar-magnifier", "true", "--magnifier-samples", 6,
                               "--magnifier-distribution", "triangle", *options,
                               *(("--warm-start", older) if older else ()))

        for expected, prices, options in (
                (None, plain, ()), (times_line, seconds, ()), (times_line, plain, finer_seconds),
                (ticker_line, plain, ("--syminfo", market)), (None, plain, ("--syminfo", named)),
                (both, seconds, ("--syminfo", market))):
            with self.subTest(expected=expected, prices=prices.name):
                result = json.loads(play(prices, *options).stdout)
                older = self.root / "older.json"
                older.write_text(json.dumps(result))
                self.assertNotIn("Up to 2.0.2", play(prices, *options, older=older).stderr)
                # A result of 2.0.2 doesn't say from which inputs its scores are.
                del result["scoring_identity"]
                older.write_text(json.dumps(result))
                done = play(prices, *options, older=older)
                self.assertEqual([one for one in done.stderr.splitlines() if "Up to 2.0.2" in one],
                                 [expected] if expected else [])

    def test_a_wrong_row_of_a_file_in_seconds_is_named(self) -> None:
        stamps = [stamp // 1000 for stamp in times("15")]
        stamps[30] = stamps[29]
        path = self.write(stamps)
        index = self.root / "index.json"
        index.write_text(json.dumps({"symbols": {"OTHER:Y": {"feeds": {"15": path.name}}}}),
                         encoding="utf-8")
        done = self.run_fake("1", "--symbol-feeds", index, code=1)
        self.assertIn(f"({path}) line 32: timestamps must increase", done.stderr)

    def trade_start(self, chart: Path, given: int | str, expected: int, unit: str | None = None,
                    outside: str | None = None, timeframe="240"):
        done = self.run_study(timeframe, "--ohlcv", chart, "--trade-start-ms", given)
        result = json.loads(done.stdout)
        self.assertTrue(result["ok"])
        self.assertEqual(result["trials_completed"], 1)
        (trial,) = result["trials"]
        self.assertEqual(trial["status"], "ok")
        self.assertIsNotNone(trial["objective"])
        self.assertEqual(result["best_value"], trial["objective"])
        self.assertEqual(result["applied_runtime"]["trade_start_ms"], expected)
        notices = [line for line in done.stderr.splitlines() if "trade_start_ms" in line]
        if unit == "before":
            self.assertEqual(notices, [
                f"pineforge-hpo-native: trade_start_ms {given} is neither a day nor a time "
                "within the prices. As milliseconds it lies before the first bar, so it has no effect."
            ])
        elif outside:
            self.assertEqual(len(notices), 1, done.stderr)
            date = datetime.fromtimestamp(expected / 1000, timezone.utc).date().isoformat()
            for item in (str(given), str(expected), unit, date, outside):
                self.assertIn(item, notices[0])
        else:
            self.assertEqual(notices, [] if unit is None else [
                f"pineforge-hpo-native: Converted trade_start_ms {given} ({unit}) to {expected} ms."
            ])
        return trial["total_trades"], trial["net_profit"]

    def test_the_start_of_trading(self) -> None:
        start = int(datetime(2024, 1, 12, tzinfo=timezone.utc).timestamp()) * 1000
        chart = self.write(times("240", count=28, first=start - 16 * LENGTHS["240"]))
        reference = self.trade_start(chart, start, start)
        self.assertEqual(reference[0], 2)
        self.assertEqual(self.trade_start(chart, 0, 0)[0], 4)
        with self.subTest(unit="date"):
            self.assertEqual(self.trade_start(chart, 20240112, start, "UTC date"), reference)
        for unit, write in UNITS.items():
            with self.subTest(unit=unit):
                self.assertEqual(self.trade_start(chart, write(start), start, unit), reference)
        for unit, scale in (("microseconds", 1000), ("nanoseconds", 1_000_000)):
            with self.subTest(fractional=unit):
                self.assertEqual(self.trade_start(chart, start * scale + 1, start + 1, unit),
                                 self.trade_start(chart, start + 1, start + 1))

    def test_trade_start_milliseconds_keep_their_meaning(self) -> None:
        chart = self.write(times("240"))
        for start in (-(1 << 63), -5, -1, 0, FIRST - DAY, FIRST + 100 * DAY, (1 << 63) - 1):
            with self.subTest(start=start):
                self.trade_start(chart, start, start)
        self.trade_start(chart, LENGTHS["240"], LENGTHS["240"], "before")
        near_epoch = self.write(times("240", first=0))
        self.trade_start(near_epoch, 20251201, 20251201)

    def test_trade_start_requires_a_real_calendar_day(self) -> None:
        leap_day = int(datetime(2024, 2, 29, tzinfo=timezone.utc).timestamp()) * 1000
        chart = self.write(times("240", first=leap_day - 3 * LENGTHS["1D"]))
        with self.subTest(date=20240229):
            self.assertEqual(self.trade_start(chart, 20240229, leap_day, "UTC date"),
                             self.trade_start(chart, leap_day, leap_day))
        # An impossible date retains its meaning as milliseconds.
        no_start = self.run_study("240", "--ohlcv", chart)
        (reference,) = json.loads(no_start.stdout)["trials"]
        self.assertEqual(reference["status"], "ok")
        self.assertGreater(reference["total_trades"], 0)
        for date in (20230229, 20240230, 20240431, 20240010, 20241301, 20240100, 18991231, 21000101):
            with self.subTest(date=date):
                self.assertEqual(self.trade_start(chart, date, date, "before"),
                                 (reference["total_trades"], reference["net_profit"]))

    def two_entries(self, stamps):
        # A rise on bars 1 and 6 places orders that fill on bars 2 and 7.
        prices = (100, 101, 100, 99, 98, 98, 101, 99, 98, 97)
        chart = self.root / "daily.csv"
        rows = ["timestamp,open,high,low,close,volume"]
        for stamp, price in zip(stamps, prices, strict=True):
            rows.append(f"{stamp},{price},{price + 2},{price - 2},{price + 1},1")
        chart.write_text("\n".join(rows) + "\n", encoding="utf-8")
        return chart

    def daily_window(self, chart, start, end, expected_start, expected_end):
        done = self.run_study("1D", "--ohlcv", chart, "--window-start-ms", start,
                              "--window-end-ms", end)
        result = json.loads(done.stdout)
        self.assertEqual(result["applied_runtime"]["window"],
                         {"start_ms": expected_start, "end_ms": expected_end})
        for name, raw, ms in (("window_start_ms", start, expected_start),
                              ("window_end_ms", end, expected_end)):
            lines = [line for line in done.stderr.splitlines() if name in line]
            self.assertEqual(len(lines), int(raw != ms), done.stderr)
            for line in lines:
                self.assertIn(str(raw), line)
                self.assertIn(str(ms), line)
        (trial,) = result["trials"]
        self.assertEqual(trial["status"], "ok")
        return trial

    def test_daily_bounds_in_each_unit(self) -> None:
        first, gate, end = (FIRST + n * DAY for n in (6, 11, 16))
        chart = self.two_entries(range(first, end, DAY))
        baseline = self.daily_window(chart, gate, end, gate, end)
        self.assertEqual(baseline["total_trades"], 1)
        for ms, date in ((gate, 20240112), (first, 20240107), (end, 20240117)):
            for raw in (date, ms // 1000, ms * 1000, ms * 1_000_000):
                with self.subTest(raw=raw):
                    lo, hi = (gate, raw) if ms == end else (raw, end)
                    target = gate if ms == end else ms
                    expected = baseline if target == gate else self.daily_window(chart, first, end, first, end)
                    self.assertEqual(self.daily_window(chart, lo, hi, target, end), expected)
        reference = self.trade_start(chart, gate, gate, timeframe="1D")
        self.assertEqual(reference[0], 1)
        for unit, raw in (("UTC date", 20240112), ("seconds", gate // 1000),
                          ("microseconds", gate * 1000), ("nanoseconds", gate * 1_000_000),
                          ("microseconds", gate * 1000 - 999), ("nanoseconds", gate * 1_000_000 - 1)):
            self.assertEqual(self.trade_start(chart, raw, gate, unit, timeframe="1D"), reference)

    def test_formatted_utc_moments(self) -> None:
        first, gate, end = (FIRST + n * DAY for n in (6, 11, 16))
        chart = self.two_entries(range(first, end, DAY))
        for raw, offset in (("2024-01-12", 0), ("2024-01-12T09:30", 34200),
                            ("2024-01-12T09:30Z", 34200), ("2024-01-12T09:30:17Z", 34217),
                            ("2024-01-12T09:30:17", 34217), (20240112093000, 34200)):
            expected = gate + offset * 1000
            with self.subTest(start=raw):
                reference = self.trade_start(chart, expected, expected, timeframe="1D")
                self.assertEqual(reference[0], 1)
                unit = "UTC date and time" if offset else "UTC date"
                self.assertEqual(self.trade_start(chart, raw, expected, unit, timeframe="1D"),
                                 reference)
            with self.subTest(window_start=raw):
                baseline = self.daily_window(chart, expected, end, expected, end)
                self.assertEqual(baseline["total_trades"], 1)
                self.assertEqual(self.daily_window(chart, raw, end, expected, end), baseline)
        for raw in ("2024-01-17", "2024-01-17T00:00", "2024-01-17T00:00:00",
                    "2024-01-17T00:00Z", "2024-01-17T00:00:00Z", 20240117000000):
            with self.subTest(window_end=raw):
                self.assertEqual(self.daily_window(chart, gate, raw, gate, end),
                                 self.daily_window(chart, gate, end, gate, end))
        for raw in (20230229000000, 20240112096000):
            with self.subTest(not_a_date=raw):
                self.assertEqual(self.trade_start(chart, raw, raw, timeframe="1D")[0], 0)
        for day in (0, 20):
            # Twenty days in milliseconds would also describe a modern time in seconds.
            iso = f"1970-01-{day + 1:02d}"
            self.assertEqual(self.trade_start(chart, iso, day * DAY, "UTC date",
                                              "before the file", timeframe="1D"),
                             self.trade_start(chart, 0, 0, timeframe="1D"))

    def test_far_future_keeps_every_bar_or_allows_no_trades(self) -> None:
        chart = self.two_entries(range(FIRST, FIRST + 10 * DAY, DAY))
        end = FIRST + 10 * DAY
        whole = self.daily_window(chart, FIRST, end, FIRST, end)
        self.assertEqual(whole["total_trades"], 2)
        self.assertEqual(whole["backtest"]["input_bars_processed"], 10)
        for stamp in (9_999_999_999_999, (1 << 63) - 1):
            with self.subTest(start=stamp):
                self.assertEqual(self.trade_start(chart, stamp, stamp, timeframe="1D"), (0, 0))
            with self.subTest(end=stamp):
                self.assertEqual(self.daily_window(chart, FIRST, stamp, FIRST, stamp), whole)
        for scale in (1000, 1_000_000):
            with self.subTest(scale=scale):
                self.assertEqual(self.daily_window(chart, FIRST * scale, end, FIRST, end), whole)
                limit = 4_102_444_800_000
                self.assertEqual(self.daily_window(chart, FIRST, limit * scale, FIRST, limit), whole)

    def test_ambiguous_dates(self) -> None:
        gate = FIRST + 11 * DAY
        for first, raw, expected, unit, count in (
            (DAY, 20240112, gate, "UTC date", 0),
            (0, 20240112, 20240112, None, 2),
            (DAY, 20240114, gate + 2 * DAY, "UTC date", 0),
            (DAY, 20230229, 20230229000, "seconds", 2),
        ):
            with self.subTest(first=first, raw=raw):
                stamps = [first, *(i * DAY for i in range(240, 244)),
                          *(gate + i * DAY for i in range(-3, 2))]
                chart = self.two_entries(stamps)
                twin = self.trade_start(chart, expected, expected, timeframe="1D")
                self.assertEqual(twin[0], count)
                outside = "no trades" if expected > stamps[-1] else None
                self.assertEqual(self.trade_start(chart, raw, expected, unit, outside, "1D"), twin)

    def test_trade_start_outside_the_chart(self) -> None:
        chart = self.two_entries([FIRST + i * DAY for i in (1, 2, 3, 4, 7, 8, 9, 10, 11, 365)])
        all_trades = self.trade_start(chart, 0, 0, timeframe="1D")
        self.assertEqual(all_trades[0], 2)
        for day, outside in ((20240101, "first bar"), (20250101, "no trades"),
                             (20250601, "no trades"), (20270101, "no trades")):
            midnight = datetime.strptime(str(day), "%Y%m%d").replace(tzinfo=timezone.utc)
            ms = int(midnight.timestamp()) * 1000
            reference = self.trade_start(chart, ms, ms, timeframe="1D")
            if ms == FIRST:
                self.assertEqual(reference, all_trades)
            else:
                self.assertEqual(reference[0], 0)
            for unit, raw in [("UTC date", day), *((k, write(ms)) for k, write in UNITS.items())]:
                with self.subTest(day=day, unit=unit):
                    self.assertEqual(self.trade_start(chart, raw, ms, unit, outside, "1D"), reference)
        after = FIRST + 366 * DAY
        twin = self.daily_window(chart, FIRST, after, FIRST, after)
        self.assertEqual(twin["total_trades"], 2)
        for lo, hi in ((20240101, 20250101), (FIRST // 1000, after // 1000)):
            self.assertEqual(self.daily_window(chart, lo, hi, FIRST, after), twin)

    def test_the_start_of_trading_and_the_window(self) -> None:
        chart = ("--ohlcv", self.write(times("240")))
        day = LENGTHS["1D"]
        middle = FIRST + 20 * LENGTHS["240"]
        # One before the file or behind its end is still a time in milliseconds.
        for start in (middle, FIRST - day, FIRST + 100 * day, 0):
            self.run_study("240", *chart, "--trade-start-ms", start)
        for start, end in ((middle, FIRST + 100 * day), (FIRST - day, middle), (0, middle)):
            self.run_study("240", *chart, "--window-start-ms", start, "--window-end-ms", end)


if __name__ == "__main__":
    unittest.main()
