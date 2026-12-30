# Native walk-forward

A walk-forward cuts one price file into windows. In every window it searches for the best
parameters over the training bars and runs them once over the test bars behind them, which the
search has never seen. What counts in the end is the account over all the tests.

The first two chapters are for whoever runs the command and for whoever shows its results. The
chapters after them describe the library pieces below it.

## The command {#walk-forward-command}

```bash
pineforge-hpo walk-forward path/to/study.json --output-dir path/to/results \
  --engine-root external/pineforge-engine \
  --native ./build/bin/pineforge-hpo-native
```

The study file is an ordinary one with a `walk_forward` section; [StudySpec](study-spec.md) lists
its members. The folder `examples/walk_forward` holds a complete small one. The Python command
compiles the strategy, finds the planner library that its artifact records, and starts
`pineforge-hpo-native walk-forward`. It cuts no window and computes no figure itself.

The native command takes the options of `run` and these:

| Option | Meaning |
| --- | --- |
| `--output-dir DIR` | Required. Folder for the results of every window. It is made when it is missing; a folder with other files in it is refused. |
| `--wf-mode MODE` | `rolling` (default): the training keeps its length and moves along. `anchored`: it keeps its start and grows. `both`: the two side by side. |
| `--wf-train LENGTH` | Required. Length of a training, with `anchored` of the first one. |
| `--wf-test LENGTH` | Required. Length of the test behind it. |
| `--wf-step LENGTH` | From one test's start to the next one's. Default: the length of the test. |
| `--wf-gap LENGTH` | Left out between a training and its test, so that a trade of the training doesn't reach into the test. Default: none. |
| `--wf-start-ms MS`, `--wf-end-ms MS` | Start included, end excluded. Give a UTC date (`20240112` or `2024-01-12` at midnight, `20240112093000` or `2024-01-12T09:30` with a time), or Unix milliseconds, seconds, microseconds or nanoseconds. The folder saves milliseconds. Default: the whole file. |
| `--wf-warmup-bars N` | Chart bars before a test that only warm the strategy up. Default: every one since the first training began. |
| `--wf-train-warmup-bars N` | The same before a training. Default: 0. |
| `--window-plan FILE`, `--window-plan-sha256 HEX` | Required. The planner library of the strategy's artifact and its SHA-256. |

A LENGTH is a whole number with a unit: `12mo`, `8w`, `90d` or `5000bars`. Bars are rows of the
price file. Months, weeks and days are steps of the calendar in the chart's timezone.

The planner library is built together with the engine and lies beside the engine's library. Python
takes it from there; `pineforge-hpo walk-forward --window-plan FILE` names it for a precompiled
artifact without a local engine tree. Either way it has to be the library that the artifact
records. The command loads a copy that nobody else can change. The copy lies among the results or,
where others may write into a folder above them, in `TMPDIR`, else in `/tmp`. If `TMPDIR` lies in
such a folder too, the command stops with `planner snapshot ancestry is unsafe`; start it with
`TMPDIR=/tmp` then.

### How the windows are cut

- Window 1 trains from the start on. Its test begins where the training ends, or a gap later. Every
  further window lies one step later. Both modes have the same tests and the same first training.
- Everything is counted from the start, not from the window before: one month after 31 January is
  the last day of February, and two months after it is 31 March.
- A chart bar belongs, with all of its rows, to the training or test in which it opens. So a week
  that a boundary cuts counts whole for what lies before the boundary. With a step as long as the
  test, every chart bar from the first test's start to the last test's end is in one test, and in
  one only.
- A test ends no later than the time up to which the file counts as complete. That is
  `--wf-end-ms` where it is given. Without it, it is the end of the last row's chart bar or, if
  this is later, as long after the last row as the longest pause between two rows, so that a
  weekend after the last row doesn't cost the last window. A file that ends soon after a pause, on a
  Monday morning for instance, can therefore have a last test with fewer bars than the others. Its
  `chart_bars` and `last_row_ms` show it; its profit per day counts its whole length. A test that is
  counted in bars can take the last row that opens before `--wf-end-ms`, and ends with that row's
  chart bar, also where this is later.
- What no window takes at the beginning and at the end of the file stands in the result, with its
  rows and times. A file that begins inside a chart bar loses the rest of that bar so. On a monthly
  chart this can be the first month, if its bar opens on a day off that nobody lists; a start before
  that opening (`--wf-start-ms`) keeps it. With a step longer than the test, the bars between two
  tests belong to no test.
- Refused before the first search: a step shorter than the test, because bars would be tested
  twice; a file too short for one window; and a training without a bar.

The engine's planner decides from which charts a window can be cut. A chart of bars of several days,
such as `3D`, is refused: those bars are counted from the day on which the rows start, so they have
no opening times of their own. For a chart that can't be cut, the command ends with
`hpo_walkforward_plan_refused` and one sentence before the first search. Months, weeks and days are
counted on the clock of the chart's timezone; the bars open by the symbol's, which is UTC without
`--syminfo`. The planner is told the symbol's holidays, days with their own hours, trading days, type
and kind of session, as each trial is, and it sees the rows around each boundary. So a window's bars
are those the strategy sees.

### What a window does

The search is a plain study over the training bars, with the study's own seed and, in every window,
its whole trial budget. So `run` on a price file that is cut to the training's rows finds the same
best trial. Every sampler, constraints, early stop, pruners, both schedules, other symbols' feeds
and finer bars work as in `run`. With `--wf-train-warmup-bars` it is a study with a later start of
trading: the figures of its trials, such as `metrics.equity.time_in_market_pct` or
`metrics.equity.cagr`, count the warm-up bars too, as bars without a trade. The figures of a test
don't.

Only the price file is cut. The bars of other symbols and `own_feeds` go whole to every run, so a
script that requests them with `lookahead_on` and without `[1]` sees all of the week or month in
which a training ends, also the days behind the training's end.

Memory is shared as in `run`, too: the trials of a search share what is free, and one that ran out of
it runs once more while no other trial does. The test of a window runs alone and has the memory of
all workers. On Linux it has a process of its own: what a script keeps beyond the free memory goes to
files there, a strategy library that ends its process ends that run alone, and when the system kills
the process, the test runs once more. The trials have that as well, but not where they are short,
unless the script uses `timestamp`; the part on memory in the [README](../README.md) says when runs
are on threads of the command, and there such a library ends the command. If a trial or a test still ends because memory or disk space
ran out, the walk-forward goes on without it, names it in that window, writes a line to standard
error at its end and ends with exit code 3.

The best feasible trial then runs once over the test. Before the test come the warm-up bars: the
strategy sees them but can't trade on them. They lie in the gap, in the training and before it.
Without `--wf-warmup-bars` they are all bars since the first training began, so an indicator has
the value in a test that it has in one run from there on. The constraints choose the trial; the
test isn't held against them.

Over a long file with very many short tests, these warm-ups can take longer than the searches, and
a number helps then. It has to be large enough: what the strategy requests from other timeframes
begins with the first warm-up bar, just as it begins with the first row in a plain run, and while
an average of a longer timeframe lacks bars, a script may not trade at all. On a market that never
closes, 5000 bars of five minutes are 17 days, too few for a daily average of 30.

The engine runs a chart bar once it knows that the bar has ended: by its last row, by the days that
the market lists, or by the first row of a later bar. The last bar of a test can have none of these,
because a day closed early that isn't listed, or because its last row is missing. The test then gets
one row more, with the time of a later row of the file, the last price and no volume. So the bar is
run as it is in a run over the whole file, and only `report.input_bars_processed` counts the row. A
training gets no such row, since a plain study over its rows has none, and neither does the last bar
of the part of the file that is used.

A last bar that is whole by its own rows needs no such row, and the test gets none. If the day closed
early there and nobody lists it, the bar can't know that: `session.islastbar` is false, and requests
of the day still give the day before.

| `status` | What became of the window |
| --- | --- |
| `traded` | The best trial has run over the test. |
| `no_feasible_trial` | No trial of the search was feasible, so nothing was traded. |
| `failed` | The strategy failed in the test, and `failure` says why. With `--fail-fast` this ends the command. |
| `out_of_room` | Memory or disk space ran out in the test, or in the run without trades that gives a window its points on the curve. `failure` says more. With `--fail-fast` such a test ends the command. |
| `no_bars` | The test has no whole chart bar. |
| `no_capital` | The windows before have left nothing, so this one is neither searched nor traded. |

In every case but the first the account stays as it was. No window is left out silently.

### The account over all tests

The first test starts with the study's initial capital, each later one with what the account had at
the end of the test before. A position that is open at a test's end counts with its open profit
there and isn't carried on; `open_trades` counts these. The rules of `strategy.risk` begin anew
with every test, so a stop for the rest of the run ends with its window. Every training starts with
the study's own capital.

The figures over all tests have the engine's names:

- `net_profit`, `gross_profit`, `gross_loss` and the counts of trades are the sums of the windows'
  own figures, added in the order of the windows. `net_profit` includes the profit that is open at
  a window's end, and `net_profit_pct` is its share of the first capital. It is a sum of rounded
  numbers, so `end_capital` minus `start_capital` can differ from it in the last digits.
- `max_equity_drawdown` is measured as the engine measures it, from the highest account without its
  open profit. Within a window it is the engine's own figure, which also sees the prices inside a
  bar; from one window into a later one it is measured at the points of the joined curve.
- `sharpe_monthly`, `sortino_monthly`, `sharpe_bar`, `sortino_bar` and `cagr` come from the joined
  curve, with the formulas of the engine.

With one window these are the engine's own figures; only the open profit in `net_profit` comes on
top. There is no threshold and no verdict: the reader judges.

### What the tests keep of the trainings {#walk-forward-profit}

`profit` compares the closed trades of the tests with those of the trainings, for each window and
for all of them together. It says what both sides made per day, in money and in percent of the
capital that each began with: a training begins with the study's capital, a test with what the
tests before it have left. Two figures give the share of the trainings' profit that the tests have
kept:

- `test_to_training` compares the percent. Read it when the size of a position follows the account,
  as with `percent_of_equity`.
- `test_to_training_money` compares the money. Read it when the size is fixed, because such a
  position makes the same money with a small account as with a large one.

The other of the two misleads. After good tests the account is larger: positions that follow it make
more money with the same skill, and a fixed size makes a smaller percent of it. Both are `null`
where the trainings made nothing.

Windows that weren't traded count on neither side. What is open at an end isn't in `profit`, unlike
in `summary`; that weighs more in a short test than in a long training.

### What a walk-forward doesn't take

`--trade-start-ms`, because every window has its own start of trading; `--window-start-ms` and
`--window-end-ms`, because it cuts windows of its own, and `--wf-start-ms` and `--wf-end-ms` say from
which bars; `--warm-start` and `--study-dir`, because every window searches from the beginning in a
study of its own; `--output` and `--trials-file`, because the results go into the folder;
`--scheduler-stats`; and a sampler without `--max-trials` other than `grid` and `candidates`, because
`--max-wall-seconds` is for all windows together. A study file with one of the dataset's fields for
the first three is refused, too. An artifact without a planner library is refused with
`hpo_walkforward_unavailable`; see [failure codes](failure-codes.md).

### A break {#walk-forward-break}

A window counts as finished once its `test.json` stands, which is written last. The same command
with the same folder takes over the finished windows and goes on with the next one; the finished
folder is the same as without a break, the seconds aside. Only `schedule: "rolling"` can't promise
that, because such a search never repeats itself exactly. The folder of an unfinished window is made
anew; if a file of yours lies in it, the command names it and stops.

A window in which memory or disk space ran out is finished too. To run it again with more room,
remove its folder and start the same command again. It goes on with this window, and then it runs
every window behind it again, in both modes, because each test begins with the account of the one
before.

The folder belongs to one request. Another strategy, price file, search or cutting is refused, and
the message names the first thing that differs. Keep the parameters in the same order for every
sampler: changing their order can change which points a search tries first. If the order is the
first difference, the command shows both lists. Use a new folder for a different order or if the
old folder didn't record one.

The number of workers and the limits of time may change. Without a batch size of its own, though,
a study has as many trials in a batch as it has workers, and another batch size is another search:
the command says `identity.batch_size is 2 there and 3 here`. To go on with 3 workers in a folder
that was begun with 2, write the old number into `execution` of the study file:

```json
{"workers": 3, "isolation": "threads", "batch_size": 2}
```

Ctrl-C and SIGTERM end the command after the trials that are running; `--max-wall-seconds`, or
`execution.timeout_seconds` in the study file, does the same when the time is over. Both keep what
is finished. If the run stops early, the runner counts completed window tests across the
requested modes. Run again with the same `--output-dir` to resume.
For a trial that never returns, another Ctrl-C or SIGTERM, at least one second after
the first, makes the Python command kill its runner. A command that was killed loses only the window
it was in. A signal that was ignored when the command started stays ignored, as Ctrl-C is for the
background jobs of a script.

### Progress rows and exit codes

The rows on `--progress-fd` are those of `run`, and each begins with its place:

```json
{"event": "window_started", "window": 1, "windows": 5, "mode": "rolling"}
{"window": 1, "windows": 5, "mode": "rolling", "trial_id": 0, "status": "ok"}
{"event": "window_finished", "window": 1, "windows": 5, "mode": "rolling", "status": "traded"}
```

The row of a trial has more members than shown here, the same as in `run`. Windows run one after
the other, with `both` first the rolling and then the anchored one of the same number. The first
window is run once for both.

The exit code is 0 when a window had a feasible trial, 1 when the command was refused or broke off,
2 when no window had a feasible trial, and 3 when the time was over, a trial timed out, memory or
disk space ran out in a window or, with `--fail-fast`, a trial failed. With exit 1 the command
prints the failure document that `run` prints too ([failure codes](failure-codes.md)); with any
other exit it prints its `walk-forward.json`.

## The results {#walk-forward-results}

```text
DIR/
  walk-forward.json        what was asked, every window, and the figures over all tests
  rolling/                 one folder for each mode
    curve.jsonl            the account over all tests, one point per line
    trades.jsonl           the trades of all tests, one per line
    window-0001/
      study.json           the result of the window's search, as `run` writes it
      trials.jsonl         its trials, where --trials-out is all
      test.json            the window: bounds, best trial, figures of its test
  anchored/
```

A program that shows a walk-forward reads them in this order:

1. `walk-forward.json`. The command prints the same document when it ends. `schema` is
   `pineforge-hpo-walk-forward/v1`. `status` is `running`, `complete` or `incomplete`; when it is
   `incomplete`, `stop_reason`, `stopped_at` and `failure` say why and where.
2. `modes.rolling` and `modes.anchored`, whichever were asked for: `summary` has the figures over
   all tests, and `windows` one entry for every window that was cut. A finished window's entry is
   its `test.json`. One that is still to come has `status` `not_run` and its bounds, so a table of
   all windows can stand from the first moment on.
3. `curve.jsonl` for a chart of the account, and `trades.jsonl` for the list of trades.
4. `study.json` and `trials.jsonl` of one window, for its search. `pineforge_hpo.walkforward` takes
   the `study.json` of all windows of a mode; see [its page](walkforward.md).

`walk-forward.json` and `test.json` are replaced as a whole, so a reader finds the old one or the
new one, never half of one. While the command runs, `walk-forward.json` is written anew every few
seconds, or more seldom when it has got long. So at `window_finished` a window has its `test.json`,
and `walk-forward.json` can follow some seconds later. The rows of a window reach `curve.jsonl` and
`trades.jsonl` before its `test.json`. A program that reads along while the command runs therefore
leaves out the rows of a window that isn't finished in `walk-forward.json`. After a kill `status`
stays `running`, and the last finished windows can be missing there; the same command finds them by
their `test.json`.

All times are Unix milliseconds. A number that doesn't exist, such as a profit factor without a
loss, is `null`.

### walk-forward.json

| Member | What it says |
| --- | --- |
| `read_first` | [What has to be read ahead of any figure](engine-warnings.md), a list of the engine's own sentences on the tests. It stands right behind `schema`; absent when there is none. |
| `request` | How the file was to be cut: `mode`, `train`, `test`, `step`, `gap`, `start_ms`, `end_ms`, `warmup_bars` (`null` without a number), `train_warmup_bars`. |
| `identity` | What else the results depend on: versions, strategy, price file, inputs, search space, `parameter_order` (the names in search order), sampler, seed and budgets. |
| `data` | The price file, the part of it that is used, the time up to which it counts as complete (`complete_until_ms`), and what no window takes (`unused_before`, `unused_after`). |
| `window_count` | How many windows were cut. |
| `modes.MODE.summary` | The figures over all tests: `start_capital`, `end_capital`, `net_profit`, `net_profit_pct`, `max_equity_drawdown`, `max_equity_drawdown_pct`, `num_trades`, `num_wins`, `num_losses`, `num_even`, `open_trades`, `gross_profit`, `gross_loss`, `profit_factor`, `sharpe_monthly`, `sortino_monthly`, `sharpe_bar`, `sortino_bar`, `cagr`. |
| `modes.MODE.profit` | What the closed trades of the trainings and of the tests made, added up over the windows that were traded: `training`, `training_pct`, `training_days`, `test`, `test_pct`, `test_days`; the same per day: `training_per_day`, `test_per_day`, `training_pct_per_day`, `test_pct_per_day`; and `test_to_training` and `test_to_training_money`, [the share that the tests have kept](#walk-forward-profit). |
| `modes.MODE.stability` | For every parameter its values from window to window, how many different ones, the lowest and the highest. |
| `modes.MODE.windows` | One entry for every window; `windows_finished` and `windows_by_status` count them. |
| `modes.MODE.trials_out_of_room` | How many trials of all searches ended because memory or disk space ran out. |
| `comparison` | With `both`, every figure of `summary` and `profit` for the two modes and their difference; else `null`. A big difference says that the parameters aren't stable. |

### test.json

| Member | What it says |
| --- | --- |
| `window`, `mode`, `status` | Its number, counted from 1, its mode, and what became of it. |
| `training`, `test` | `start_ms` and `end_ms`; the rows of the price file that belong to it, also those outside the market's hours (`rows`, `first_row_ms`, `last_row_ms`): the last ones can lie behind `end_ms`, and rows that bear only a date also before `start_ms`; the chart bars that were run (`chart_bars`); and the warm-up bars, asked for (`warmup_bars_asked`, `null` without a number) and given (`warmup_bars`). |
| `trials_completed`, `trials_out_of_room` | How many trials the search ran, and how many of them ended because memory or disk space ran out. `study.json` has the ids of the latter. |
| `best_trial` | The search's best trial: `trial_id`, `parameters`, `objective`, `net_profit`, `total_trades`, and the recorded metrics. |
| `objective` | The study's objective on the test; `null` where a trial with this report would have failed. |
| `metrics` | Every figure of the test's report, under the name that an objective uses for it, such as `metrics.all.net_profit`. |
| `profit` | What the closed trades of the training and of the test made, with the same members as above. |
| `open_trades` | Positions that were open at the test's end. |
| `curve_points`, `trades` | How many rows the window has in the two joined files. |
| `capital_before`, `capital_after` | The account before and after the test. |
| `failure`, `seconds` | Why the test failed or the window has no points on the curve, else `null`; and how long the window took. |
| `engine_warnings` | [What the engine warns of](engine-warnings.md) in the test's run, each `code` with the `args` of its warnings, eight at most; absent when there is nothing. `study.json` has those of the search. |

### curve.jsonl and trades.jsonl

```json
{"window": 1, "time_ms": 1704240000000, "equity": 10000, "open_profit": 0}
```

The first point of the curve is the first test's start with the first capital, or the opening of its
first bar where that shows an earlier time. Then every chart bar of every test has one point, at the
bar's opening time. `equity` is the account with what is open,
and `open_profit` the part of it that is open. A test that wasn't traded has its bars too, with an
unchanged account. Only a window with `no_bars` or `no_capital` has none, and one whose strategy
fails even without trading: its `failure` says why.

A trade has its `window`, its number `n` within the window, and the engine's names: `side`,
`entry_time`, `exit_time`, `entry_price`, `exit_price`, `qty`, `pnl`, `pnl_pct`, `max_runup`,
`max_drawdown`, `commission`, `entry_commission`, `entry_bar_index`, `exit_bar_index`,
`open_at_end`, `entry_id`, `entry_comment`, `exit_id` and `exit_comment`. The bar indices count the
bars of that window's own run, so place a trade by its times. A trade with `open_at_end` wasn't
closed: its exit is the last close of the test, and its `pnl` already has an estimated fee for that
exit, which the account doesn't have.

## Planner helper loader

`WindowPlanHelper::load(absolute_path, expected_sha256_hex, private_run_directory)` loads the
standalone `libpineforge_window_plan` companion. The caller supplies its trusted absolute source
path, the expected 64-character lowercase SHA-256, and an existing absolute run directory owned
by the effective user with no group or other permissions. Relative source paths are refused
before normalization or filesystem access. There is no implicit path search or temporary-directory
fallback. A worker owns one helper and reuses it for its planning calls.
The loader requires that every ancestor of the run directory is root- or user-owned and not
writable by others unless sticky.
This ancestry check does not inspect ACLs or cover a group-only owner: ownership must
match root or the effective user, not just one of the user's groups.
With umask 0002, the usual one of a login on Ubuntu, every folder of a checkout is
group-writable, and a run directory below it is refused: `planner snapshot ancestry is unsafe`,
with the folder's path and mode. `mktemp -d` makes a run directory that is accepted, with mode
0700 below the sticky `/tmp`. To keep it in the checkout, create it with `mkdir -m 700` and run
`chmod g-w` on each folder that the message names.

The loader opens the source read-only with close-on-exec and `O_NONBLOCK`, so opening a FIFO
never waits for a writer. It requires a regular file and copies from that held descriptor into
a new randomly named, exclusive snapshot created with mode 0600.
It streams SHA-256 over the copied bytes and checks the source descriptor's device, inode, size,
and full mtime/ctime before and after copying. It refuses changed sources with
`hpo_walkforward_unavailable{reason:window_plan_changed}` and unequal content with
`reason:window_plan_hash_mismatch`, before loading any helper code. It then makes the snapshot
0400, closes its write descriptor, checks the snapshot path identity, and calls `dlopen` only on
the absolute snapshot path with `RTLD_NOW | RTLD_LOCAL`. Source symlinks are followed once by
`open`; a later source path or symlink replacement cannot redirect the snapshot copy.
The helper retains the opened source's device, inode and byte length, its verified SHA-256,
and the actual snapshot path for runtime provenance.
`window_plan_changed` is safe to retry. A `noexec` run directory fails `dlopen` with
`reason:window_plan_load`.

The helper binds the public exports `pf_selected_plan_version` and
`pf_plan_selected_primary_v1`. It requires planner version 1 and executes the
frozen `selected-plan-utc-six-hours/v3` self-test once before returning. It plans the same six
hours twice: from a start on a whole hour, with the engine v1.7.0 fixture's values, and from a
start one minute later, with those of engine v2.0.0's planner test. Every expected field is a
literal; the loader does not obtain expected values from the helper or a manifest. A later
engine planner behavior change must bump this self-test identifier and its frozen expectations.
Hash equality and this one fixture establish content identity and a behavioral check; stale
helpers that share this behavior still require controlled archive/helper build provenance and
the real-plugin gates.

`PlanRequest` owns the five strings and uses the engine's fixed-width T/E/F/N fields.
`plan_selected_primary(rows, count, request)` passes the caller's `const pf_bar_t*` unchanged,
borrows the rows and strings for the call, and returns all 248 bytes in `PlanResult::raw`.
`PlanStatus::Ok` is distinct from the planner's six refusal statuses, which remain result data.
The C bridge's negative returns (-1 invalid call, -2 allocation failure, -3 bridge invariant)
throw typed runtime errors with `reason:window_plan_load`. Every returned descriptor must have
the exact size, version 1, reserved 0, valid status/bound/mask/Boolean words, zero absent
timestamps, and a NUL-terminated, zero-padded ASCII option. Malformed results also use
`window_plan_load`; a failure during the load-time golden check uses `window_plan_self_test`.
Missing exports have separate `window_plan_missing_pf_selected_plan_version`,
`window_plan_missing_pf_plan_selected_primary_v1` and
`window_plan_missing_pf_plan_selected_primary_with_days_v1` reasons; a mismatched probe uses
`window_plan_version`, and a relative source uses `window_plan_path`.

Keep the helper alive until all calls finish. Its destructor calls `dlclose` and never deletes
a file. The run-directory owner keeps the directory ancestry stable and all snapshots untouched
for the worker lifetime, then owns cleanup of successful and failed-load snapshots.
Snapshot files left after a hash mismatch contain **UNVERIFIED** bytes and are the run-directory
owner's to clean up. Snapshot storage is one helper copy per worker, independent of the number
of planner calls. The loader does not execute a strategy, admit request-feed inventories, or
implement selected execution.

The `pineforge_hpo_window_plan` CTest test reads the real engine helper from
`PFH_WINDOW_PLAN_LIB`. It reports `UNAVAILABLE` when the helper is unset or missing, and that
condition fails when `PFH_REQUIRE_WINDOW_PLAN=1`. Non-PR native CI builds the engine target
`pineforge_window_plan`, requires its exact `build/lib/libpineforge_window_plan.so` (Linux) or
`.dylib` (macOS) output, and enables the required mode for CTest. PR core CI does not compile
the adapter. Real helper vectors cover the golden fixture, a start inside an hour, request and
boundary refusals, unordered direct arrays, feed range, clock/pairing, pending pre-roll
completion, source swaps, in-place growth and shrinkage, snapshot replacement and writable-mode
refusal, directory swaps, and loaded symbol origin. Loader refusal rows also cover unsafe
ancestry and FIFO sources.
Separately labeled unit seams cover exact pointer forwarding, descriptor validation and the
second missing-export binder on the default fake.

## Selected-window planning over a DatasetView

Include `pineforge/hpo/selected_planning.hpp` and call
`plan_selected_window(helper, tape, request)` with an already loaded `WindowPlanHelper`,
an immutable `DatasetView`, and one `PlanRequest`. The returned `SelectedPlan` owns the complete
`PlanResult`, a retained `DatasetView`, the six `SelectedExpectedCounts`, and
`supplied_first_index` (the owner-relative first supplied row, before trimming).
Supply `retained.data()`, `retained.size()` and `expected` to `SelectedEvaluation::evaluate`
with the same T/E and strategy clock/settings.

The tape may span later folds or be a prefix or subview of its owner. Two binary searches
cut the supplied rows to **F <= timestamp < E**. Rows before F and at/after E are excluded
before calling the engine, which refuses out-of-range rows rather than truncating them.
The request, including T/E/F/N, timeframes, clock, session and feed-tolerant flag, reaches
the helper unchanged; no boundary is snapped. An empty cut is passed to the planner, including
a possibly null pointer with zero count. An invalid F/E relationship also reaches request
admission without unsigned range underflow.

E and F should be nominal script opens: the cut ends before E, so a bar that E lies in holds only
its rows before E. T may lie inside a script bar: since engine 2.0.0 that bar is the last pre-roll
bar and the window's script bars start with the next one, while each input row counts by its own
time, before T as pre-roll and from T on as window. With a pre-roll of 0 the cut bar is not run at
all: the tail starts with the next one. T itself is not moved. The planner of engine 2.0.0 also
takes an E or an F inside a script bar. The planners of engines up to 1.16.0 refused both, and such
a start.

Binary search relies on Dataset's existing strict timestamp ordering: the
`Dataset(std::vector<pf_bar_t>)` constructor checks it, CSV loading uses that constructor, and
mapped loading calls `check_binary_records`. Preserve the owner's immutability, including mapped
bytes; mapped-file verification remains the owner's run-boundary duty. Valid Dataset inputs cannot
reach `rows_unordered`, and the bounded cut prevents `feed_range_invalid`. Their refusal mappings
remain defined for every engine status.

Planner refusals throw `TypedHpoError<std::invalid_argument>` with
`hpo_walkforward_plan_refused` and exactly two closed string arguments, `status` and `option`.
An empty engine option becomes `none`. Diagnostics preserve the offending value, bound and
T/E/F word, previous/next boundaries, and relevant request strings. Helper load/bridge errors
propagate unchanged. A successful result with inconsistent counts, masks, timestamp ranges
or row endpoints throws `hpo_invariant` naming the field.

Validation checks supplied count against the bounded view, the retained-tail bound, the
input and script partitions, supplied script groups, used/trimmed pre-roll groups, shortfall,
both Boolean words and optional timestamp presence/order/ranges. It also independently
searches the first row at/after T: the pre-roll must end before it and the window must not
start before it. The exact supplied/fed/window row endpoints are checked too.
The helper already admits descriptor size/version/reserved, status/bound/mask encoding,
option encoding and zero absent timestamps. Planning repeats Boolean and absent-timestamp
checks for its separately testable raw-result seam; it adds the semantic checks above.

Pre-roll optional timestamps are **script open labels**, so the first can precede the first
retained input row. Supplied, fed and window optional timestamps are **input row timestamps**.
Window timestamp presence follows `window_input_bars`, even when the last window group is
unsealed and `window_script_bars` is zero. No equality between script and input counts is
assumed.

| SelectedExpectedCounts field | PlanResult::raw source |
| --- | --- |
| `fed_input_bars` | `fed_input_bars` |
| `fed_script_bars` | `fed_script_bars` |
| `preroll_input_bars` | `preroll_input_bars` |
| `preroll_script_bars` | `used_script_bars` |
| `window_input_bars` | `window_input_bars` |
| `window_script_bars` | `window_script_bars` |

`retained` is exactly the tail beginning at `trim_index` of the bounded cut, so it holds
`supplied_input_bars - trim_index` rows. The planner of engine 2.0.0 counts every one of them
in `fed_input_bars`, also the rows of a script bar that T cuts; the validation accepts a smaller
count, never a larger one. Always hand over the whole tail. Its
pointer is the bounded pointer plus that offset (preserving a possibly null empty-owner pointer
at offset zero). Bars are never copied or repacked, and the view retains the original owner.
Index additions are bounded by DatasetView's constructor checks, and count identities use
guarded subtraction.
Cutting and endpoint checking take O(log n) time with constant auxiliary storage; the engine
planner still walks the bounded rows. Calls are thread-compatible with immutable input and a
helper whose lifetime spans every call.

The six execution expectations omit `trimmed_script_bars`, `available_script_bars`,
`shortfall` and `complete_pending_preroll_at_horizon`; these remain in `plan.raw` for logging
and caller policy. **A pre-roll shortfall is returned, not thrown.** An empty plan is also
valid planner output; `SelectedEvaluation` separately requires nonempty executable input.
This library function plans one request. The `walk-forward` command calls it for every training and
every test; scoring the objective and the loop over the windows belong to the command.

The `pineforge_hpo_selected_planning` test uses the real helper with the same
`PFH_WINDOW_PLAN_LIB` / `PFH_REQUIRE_WINDOW_PLAN=1` convention and private run directories
as `pineforge_hpo_window_plan`. Missing helpers report `UNAVAILABLE` and fail in required
mode. Hand-derived five-minute fixtures cover two folds, bounded-view equivalence, exact
pointer offsets and owner lifetime, empty input, zero pre-roll, shortfall, pending pre-roll,
starts inside a script bar and an unsealed window tail. Direct real-helper arrays establish
out-of-range and unordered refusals, with conversion through a labeled internal seam. Separate
hand-built results exercise validation failures and internal-error vocabulary. These are
predictions; real-plugin execution and native count/trade parity remain separate gates.

## Selected-window plugin binding and OOS evaluation

After checking `pf_abi_version()`, `StrategyPlugin` optionally binds the engine's six
selected-window and execution-observer exports. Ordinary execution requires none of them.
Selected execution refuses the first missing export in protocol order and lists all
missing exports in its diagnostic, then checks both wire
versions are 1. It next reads `pf_version_get` and `pf_version_string` from the loaded plugin:
numeric components must agree, the engine version must be stable and at least 1.6.2, and any
supplied expected manifest version must exactly match the full embedded version. Release
candidates are refused, including dirty release candidates. Git-describe versions use
`X.Y.Z[-rc.N][-D-gSHA][-dirty]`: dirty trees are admitted with or without a distance/SHA suffix,
including an exactly tagged dirty tree such as `1.7.0-dirty`. The exact full string is the
attribution recorded in the manifest and compared by `engine_identity`. This release gate does
not attest a custom build's provenance or replace real-plugin parity evidence.

The six ABI 10 exports, in admission order, are `pf_selected_window_version`,
`strategy_set_selected_window_v1`, `strategy_selected_window_counts_v1`,
`pf_execution_observer_version`, `strategy_set_execution_observer_v1`, and
`strategy_execution_observation_v1`. The engine version probes are `pf_version_get` and
`pf_version_string`. Missing exports, incompatible wire versions, contract
refusals and engine-identity refusals use `hpo_walkforward_unavailable` with distinct reasons.
Setter allocation refusal (-4) is engine `out_of_memory`. Other setter refusals, getter
refusals, mutated headers and post-run correlation failures use `hpo_invariant`; a setter's -2
uses `selected_window_contract` or `execution_observer_contract`. Counts -2 after a successful
run never authorizes scoring.

`SelectedEvaluation::evaluate` consumes already-planned `[T,E)` bounds, an immutable retained
row pointer/count, and six expected counts. It neither loads nor calls the planner. The expected
`preroll_script_bars` is the planner's **used** script groups. Each call admits the plugin,
creates one fresh handle and applies the same timezone, overrides, inputs, symbol metadata and
feed setter sequence as an ordinary trial. It optionally reads version-1 effective-settings JSON
from that handle using BUFFER_TOO_SMALL then OK, with a 16 MiB bound. An absent or unusable
receipt yields `effective_settings == nullopt`; consumers must treat that as **UNATTESTED**,
never as a settings attestation.

The helper configures selection, installs a native observer and invokes `run_backtest_full`
once on the retained pointer. Fresh handles keep the engine's full owning report mode; this
helper never requests summary-only mode, which the observer refuses. The callback catches all
exceptions, records exactly one boundary and replaces the receipt's UINT32_MAX sentinel with
the valid non-exporting 0/0/0/0 receipt. After return, a retained callback failure wins over engine
errors. The helper then checks the engine error/code/status, the one successful callback,
three nonzero count/observation identities, six plan/count equalities, Results/ResultsOpen state,
boundary delivery and absence of faults, callback identity, processed **fed** counts and
`window_script_bars + 1` equity points. Only then does shared report capture create a snapshot.
The objective layer can score only a returned snapshot.

The engine harness also checks `report.input_tf_seconds` against the request; this helper has no
equivalent check. Timeframe and feed admission belong to the planner lanes (4a/4b).

When `pbo_blocks` is requested, the block layout and moments depend on the selected window's
curve length. Blocks are comparable only across trials of the **same window**.

Cleanup removes the observer while its context is alive, clears pending selection, then frees
the report before the handle. If removal fails, the context survives handle destruction.
Cleanup cannot replace an earlier failure, and a cleanup refusal cannot return a successful
result. Returned values include the native counts, observation, boundary and optional settings
receipt alongside the report.

At most **one selected evaluation may be in flight per worker**. The helper copies the report,
including trades and equity even if ordinary capture flags are disabled, and immediately releases
the engine report. The detached report costs O(window bars + trades); the caller must stream its
window row, trade rows and equity segment to its sink and release the value before evaluating the
next window. The helper retains no window history.

Unit fixtures are explicitly opted in and separately named. The default fake has none of the six
exports, enforced by source inspection and post-build/CTest defined-symbol guards on Linux and
Darwin. These tests do not establish real-engine selected behavior. Real current-plugin parity,
an older missing-export archive and a parity-era revision refusal require the separate real-plugin
gate. The adapter and these native tests require the full dispatched CI build on Ubuntu and
macOS or a box; PR core CI does not compile this path.

## Request-feed inventory (producer and admission)

The `walk-forward` command doesn't ask this inventory: a strategy that requests other timeframes is
run. The inventory is for callers that want to admit a strategy before they run it.

When the loaded codegen module provides `transpile_with_request_inventory`,
the Python bridge calls it once for the strategy in place of `transpile_full`.
Its generated C++, inputs, strategy parameters, diagnostics and input-kind
capability retain their existing behavior. The inventory describes every compiled
bar-request timeframe, including requests for the chart's symbol; it is not a
list of installed symbol-feed files. Older supported codegens without that
function still build ordinary artifacts and carry no inventory.

After linking, the builder calls codegen's `bind_request_feed_inventory` once
with the exact generated UTF-8 and plugin bytes. It verifies both recorded
digests before publishing `request_feed_inventory.json` beside the plugin and
the identical `request_feed_inventory` object in `manifest.json` and
`provenance.json`, inside the artifact directory's atomic publication. Binding
errors fail the build at stage `inventory`. Without a producer, no sidecar or
top-level block is published, including no null placeholder.

`request_identity.request_feed_inventory` records
`"pineforge-request-feed-inventory/v1"` when the loaded producer exists and null
otherwise. This additive key causes existing source caches to rebuild once.
The inventory object stays outside the key, as does the independent `window_plan`
block. Older precompiled artifacts retain ordinary loading and relocation.
Ordinary builds, cache hits and study preparation ignore missing, malformed or
disagreeing inventory blocks and sidecars.

`pineforge_hpo.request_inventory.read_request_feed_inventory` reads the manifest
block and requires an adjacent sidecar, when present, to agree after strict JSON
parsing. It distinguishes missing legacy metadata from an explicit null producer
identity (`producer_unavailable`). A missing block refuses selected execution;
an empty `entries` array is a complete assertion of no request feeds.
`admit_request_feed_inventory` is pure: it validates the exact five-key schema,
source/plugin hashes, optional chart binding and every entry before any trial.
Callers must pass the verified SHA-256 of the plugin file that will be loaded and
of its generated C++ (manifest values verified against the files by the artifact
loader). Admission performs no I/O and compares the inventory's hashes only with
the hashes it is given, so its identity check is only as good as those arguments.
It uses codegen's `canonical_wire_timeframe` without invoking the transpiler.
The Python admission helper therefore needs the codegen inventory module;
an unavailable module refuses with `producer_unavailable`. Ordinary precompiled
execution has no such dependency.

Input entries resolve from an effective fixed value or their declared default.
An invalid present value never falls back. For a swept input, every categorical
choice must resolve, independently of other dimensions; numeric, Boolean,
continuous, empty or otherwise non-enumerable domains cannot prove string
timeframe admission. Input aliases such as `1D` resolve to `D`; literal token
entries must already be canonical. Unknown entries and non-null primary bindings
that differ from the study's canonical chart token refuse admission.

Compilation omits `primary_chart_timeframe`, just as the engine's selected Pine
entrypoint does. A request using `timeframe.period` or the chart-timeframe empty
string is consequently `unknown` and is refused by the restrictive policy.
This is a documented selected-mode limit, even when ordinary execution works.

The current Python support policy admits primary chart tokens
`1 3 5 15 30 60 120 240` and request-feed tokens `1 D`.
These mirror the candidate implementation constants in engine
`docker/selected_window_report.py:78-90`, as recorded in spike report-v2 section 2.
The engine's own admission stays authoritative; policy drift can move a refusal
later, and the lane-5 box gate re-proves the constants against the engine.
The Python helper provides admission only; native selected execution and planner
admission have separate contracts. See [failure codes](failure-codes.md) for the
two typed request refusals and their closed arguments.
