"""The name by which the runner knows a strategy whose runs can't share a process.

The C++ that the converter writes for `timestamp` can set the time zone of the whole process. The
runner looks for the name of the converter's lock in the compiled library and keeps the runs of such
a strategy apart (src/cli/time_zone_runs.hpp). If a converter gave its lock another name, nothing
would fail: the runs would go back onto threads, read each other's time zone, and get wrong trades.
So this holds the converter of this repository against the names in the runner's own source.
"""

from __future__ import annotations

from pathlib import Path
import re
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "python"))
sys.path.insert(0, str(ROOT / "external" / "pineforge-codegen-oss"))

from pineforge_hpo.transpile import transpile_source  # noqa: E402

RUNNER = ROOT / "src/cli/time_zone_runs.hpp"
# What C++ needs to set the time zone of its process.
SETS = re.compile(r'"TZ"|\b(?:setenv|unsetenv|putenv|tzset)\b')
HEAD = '//@version=6\nstrategy("Time zone")\n'
SCRIPTS = {
    "two dates in one city's time": """
start = timestamp("America/New_York", 2024, 1, 5, 0, 0)
end = timestamp("America/New_York", 2024, 2, 5, 0, 0)
if time >= start and time < end
    strategy.entry("Long", strategy.long)
""",
    "a date in the market's time": """
if time >= timestamp(2024, 1, 5, 0, 0)
    strategy.entry("Long", strategy.long)
""",
    "a time of each day": """
if time >= timestamp("Asia/Tokyo", year, month, dayofmonth, 9, 30)
    strategy.entry("Long", strategy.long)
""",
    "a date as text": """
if time >= timestamp("2024-01-05T00:00:00")
    strategy.entry("Long", strategy.long)
""",
    "the hour in another city": """
if hour(time, "Asia/Tokyo") == 9 and dayofweek(time, "Europe/London") == dayofweek.monday
    strategy.entry("Long", strategy.long)
""",
    "no word on time": """
if close > open
    strategy.entry("Long", strategy.long)
""",
}


def names_in_the_runner() -> re.Pattern[str]:
    """The names that src/cli/time_zone_runs.hpp looks for, taken out of its text."""
    text = RUNNER.read_text(encoding="utf-8")
    begin = re.search(r'kBegin = "(\w+)";', text)
    end = re.search(r'kEnd = "(\w+)";', text)
    letters = re.findall(r"part\[at \+ kBegin\.size\(\)\] == '(\w)'", text)
    if begin is None or end is None or not letters:
        raise AssertionError(f"the names can't be read out of {RUNNER} any more")
    return re.compile(f"{begin[1]}[{''.join(letters)}]{end[1]}")


class TimeZoneWordsTests(unittest.TestCase):
    def test_the_runner_knows_all_that_sets_the_time_zone(self):
        names = names_in_the_runner()
        for name, script in SCRIPTS.items():
            with self.subTest(script=name):
                cpp = transpile_source(HEAD + script).require_success()
                known = names.search(cpp) is not None
                self.assertEqual(
                    known,
                    SETS.search(cpp) is not None,
                    "the runner keeps the runs of this script apart for nothing: the converter's "
                    "lock should go together with what it guards"
                    if known
                    else "this script sets the time zone of its process, and the runner doesn't "
                    "know it: its runs would read each other's",
                )

    def test_the_names_are_the_ones_of_the_released_converters(self):
        names = names_in_the_runner()
        self.assertIsNotNone(names.fullmatch("_pf_ts_mu"))
        self.assertIsNotNone(names.fullmatch("_pf_tz_mu"))


if __name__ == "__main__":
    unittest.main()
