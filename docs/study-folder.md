# Studies that keep their own folder

A study can be made in any number of parts, without an upper limit. It lies in a folder, and every
part goes on where the last one has ended:

```bash
pineforge-hpo run study.json --study-dir my-study --max-trials 100000
pineforge-hpo run study.json --study-dir my-study --max-trials 100000
```

The first command begins the study, the second one adds 100,000 trials to it. Nothing else has to be
handed over. Starting and committing cost the same after ten thousand and after a hundred million
trials, since a part reads what its sampler needs and not the rows of earlier trials.

Every command adds as many trials as it asks for, also after one that was killed. To finish that one,
ask for the trials that are missing: `study info my-study` says how many the study has.

**The parts give the trials of one run.** N trials in any number of parts have the same parameters,
results and order, and the same best trial, as N trials in one run, to the last bit. That holds for
every sampler but dlib, for both batch lags, for parts of any length and for parts that were killed.
[What goes on exactly](#what-goes-on-exactly) names the exceptions.

`--warm-start` without a folder works as before: a new study learns from an older one, whose whole
history it reads at every start.

## Making a part

| Option of `run` | Meaning |
| --- | --- |
| `--study-dir DIR` | The folder of the study. It is made if it isn't there; the folder around it has to exist. |
| `--max-trials N` | How many trials this part makes. Without it, or with 0, the part ends at a time limit, at a signal or with the last point of the space. Then `random`, `tpe` and `sobol` need `--max-wall-seconds`. |
| `--study-commit-seconds S` | The time between two commits; 60 if it isn't given. With 0 the part commits whenever something has changed. |
| `--keep-replaced` | Leaves files in the folder that newer ones have replaced. |
| `--no-join` | Puts off joining small files. |
| `--accept-new-strategy` | Goes on with another build of the strategy. |
| `--tpe-history-switch never` | Lets TPE keep every trial in its state. Without a word about the switch it is 1000 in a folder. |
| `--warm-start FILE` | Only with the first part: takes an older study over. |

The Python command takes the same options. There `--max-trials` replaces the number in the study
file, the time limit is `execution.timeout_seconds` in that file, and `prepare_run` has the argument
`study_dir`. A part of an exhaustive study or of a candidate list can be shorter than what is left.

The size of a batch belongs to the study, the number of workers doesn't. A later part without
`--batch-size` takes the study's.

An output may lie in the study's folder, but not under a name of the study's own files, such as
`study.json`. That is refused before anything is written, also when the folder doesn't exist yet,
for a link and for `study export`, and `--overwrite` doesn't change it. Only this study's own
commands look out for that, so keep the outputs of others out of its folder.

A part ends early at `--max-wall-seconds`, at SIGTERM or SIGINT, after `--no-improvement-trials`
trials without a better one, or at a failed trial with `--fail-fast`. In each case all that has
finished is committed, and the next part goes on.

The patience counts through all parts, against the best trial that the study has made itself so far.
Trials that it took over from an older study don't count. So the result can show one of those as the
best trial, and a trial that is worse still begins the count anew, if it is better than all of the
study's own ones before it. After the patience has ended a study, the next part begins to count
anew.

A trial that takes longer than `--trial-timeout-seconds` counts as finished, with the status
`trial_timeout`, so it can't hold up the study. Trials that a time limit has cut off otherwise count
as unfinished, and the next part runs them first. In both cases the part ends with exit code 3.

A trial that ends because memory or disk space ran out, also when it runs once more while no other
trial does, counts as finished with its failure. So a setting that never has room can't hold up the
study either. The part in which that happens ends with exit code 3. From then on the best trial was
found among fewer trials than the study has, so the result of every later part names those trials
again. If the part ends before that second run, the trial counts as unfinished, and the next part
gives it both runs.

## What a part reports

The result keeps its form. The best trial, the best value, `trials_completed`, the counts,
`trials_out_of_room` with `out_of_room_trial_ids`, `engine_warnings` and the number of different
points are those of the whole study, and `trials_requested` counts from its beginning. These members
say something else than without a folder:

- `trials` holds only the rows of this part with `--trials-out all`. If the winner is from an
  earlier part, `best_trial` then gives its whole row as shown by `study info`. The runner prints
  its number, score and settings and names the best new trial if there is one.
  With `best-k` and `none` the
  best rows are those of the whole study. It keeps 100 of them, or as many as the part asks for with
  a larger `--best-k`. If a later part asks for more than the study has kept, it gets only those
  that are certainly the best ones, and these can be fewer than `best_k` says.
- `unique_candidates_attempted` is exact in a space of up to 100,000,000 points. In a larger one it
  is `null`, and `study_folder` says why. A sampler that never repeats a point always has the count.
- `early_stop.reference_scope` is `"study"`.
- `sobol`, and with the rolling schedule `completion_order` and `completed_before`, speak of this
  part. `completed_before[0]` belongs to the trial `study_folder.first_proposed_id`, not to trial 0.
- `tpe_sampler_state` and the `warm_start` members are missing. The folder holds the state.

The member `study_folder` is new. Ids and counts in it are decimal strings, since they can pass
2^53:

| Member | Meaning |
| --- | --- |
| `study_id` | The study's own id. |
| `next_id` | The first trial without a row in a file. |
| `first_id`, `last_id` | The first trial that this part ran, and the last one that finished; `null` if none did. |
| `first_proposed_id` | The first trial that this part proposed itself; `null` if it proposed none. It is larger than `first_id` if an earlier part had left trials unfinished. |
| `trials`, `all_trials` | How many trials finished in this part, and in the whole study. |
| `exact` | Whether the trials are those of one run. |
| `inexact_from`, `inexact_reason` | From which trial on they may not be, and why; otherwise `null`. |
| `uncounted_reason` | Why the different points aren't counted; otherwise `null`. |
| `files_added` | The files that the study has now and hadn't before this part, each with `name`, `kind`, `first_id`, `last_id`, `rows`, `bytes` and `sha256`. |
| `files_replaced` | The names of those that it had before and doesn't need any more. |
| `files_missing` | The names of the row files that belong to the study and aren't in the folder, because they are kept elsewhere or were deleted. Their trials count all the same, but `study export` needs the files. A line on standard error says so too. |

`--progress-fd` gets one more row for every commit, between those of the trials. So another program
can take the files away while the part still runs. A new study begins with a commit that has no
files yet. The row is one line, broken here for reading:

```json
{"study_commit": {
  "study_id": "5f0c6a1de8a14b0f9a3b7c2d4e6f8091",
  "next_id": "4096", "trials": "4096",
  "files_added": [
    {"name": "rows-0-4095.pfr", "kind": "rows", "first_id": "0", "last_id": "4095",
     "rows": "4096", "bytes": "168240", "sha256": "..."},
    {"name": "state-4096.json", "kind": "state", "first_id": null, "last_id": null,
     "rows": null, "bytes": "91822", "sha256": "..."}],
  "files_replaced": []}}
```

`--trials-file` has only the trials, and only those of this part.

**What is told and what is certain.** In both places the row of a trial comes when the trial has
ended. The study gets it with one of the next commits, usually within a minute. It has it for good
as soon as a `study_commit` tells a `next_id` above the trial's id. If the part is killed before,
the next one runs the trials behind the last commit again, and their ids come again. With batches
they have the same points and results as before. With the rolling schedule they can have others. So
a program that keeps the rows by their ids takes the later one. Where its reader was behind when a
part was killed, the study can have rows that nobody was told; `study export --from ID` gives them.
`study export` has only what is certain.

| Exit code | Meaning |
| --- | --- |
| 0, 2 | The part is done. The study has a feasible trial, or it has none yet. |
| 1 | An error, or a file that the part needs is missing or damaged, or another program is at work in the folder. |
| 3 | A trial of this part ran into a time limit or out of memory or disk space, or `--fail-fast` ended the part. |
| 4 | The folder holds another study. |
| 5 | The space has no point left, and this part ran no trial. |

[Failure codes](failure-codes.md) lists the codes that tell the refusals apart.

## What has to stay the same

A part goes on only if these are the same as in the first part. Otherwise it is refused before its
first trial, with exit code 4 and the code `hpo_study_identity_mismatch`. The message names all that
differs, with both values.

- The search space with the order of its parameters, objective, direction, constraints, the metrics
  that are recorded, and the evaluation policy.
- The sampler with its settings and seed, the candidate policy, the candidate list.
- The schedule, batch size and batch lag, the pruner, the number of return blocks.
- The chart bars, both timeframes, the chart's time zone, the facts of the symbol, the session
  calendar, the trade start, the window, the finer bars, the feeds of other symbols.
- Fixed inputs, strategy overrides, the bar magnifier.
- The strategy: the key of its artifact, or the SHA-256 of the library if there is no key.

Workers, time limits, output paths, `--best-k`, `--row-space`, the patience and `--fail-fast` can
change with every part.

A study can outlive a version of the engine and of the optimizer. `--accept-new-strategy` goes on
with another build of the strategy, and the result says that the trials aren't those of one run any
more. Another version of the optimizer needs no option. `study.json` says from which trial on which
build and which version have counted.

One case needs a new folder all the same. Up to 2.0.3 the trials of a script that uses `timestamp`
could get wrong trades when more than one worker ran, and a folder keeps its trials. Every part of
such a study says on standard error that it holds trials of such a version. How many workers they
ran with, the folder doesn't know.

Anything else that changes needs a new folder. `--warm-start FILE --study-dir NEW` takes the trials
of an older study over once, as the first rows of the new one, by the same rules as
[without a folder](study-spec.md). Later parts don't need that file. What `FILE` can be depends on
the sampler:

- `grid`, `random` and `tpe` take the lines that `study export` gives. The older study must have begun
  with `--row-space full`, which is the default. Otherwise its lines don't name their space, and they
  are refused.
- `sobol` takes only the whole result of a study, with `--trials-out all`. A study that was made in
  one part has such a result. One in more parts has none, so it can't be taken over.
- `candidates` can't take an older study over.

## What goes on exactly

| Sampler | What the study keeps for it |
| --- | --- |
| `grid`, `candidates`, `sobol` | The next position. |
| `random` | Its generator. It can propose a point twice, as in one run. |
| `tpe` | Its generators, its counters and the observations that it still uses. |
| Finite policies of `tpe` | All of this and the points that were tried. |
| `dlib_global` | Not possible: the library gives no way to take its model out and put it back. |

The result sets `exact` to false in these cases. If several apply, `inexact_from` names the
earliest affected trial and `inexact_reason` gives all the reasons.

- With the rolling schedule the order in which trials finish decides what comes next, so two single
  runs differ too. There every id has one trial in the study all the same, and none counts twice.
- The study was made by another numeric build, for TPE and for Sobol over real numbers. Its state is
  used, but later points can differ in their last bits.
- More than one build of the strategy has counted.
- Some older trials have no known strategy build. JSONL and binary histories don't record builds,
  and even a complete result can name builds for only its later trials. `inexact_from` names the
  first trial without a known build, even if its id isn't zero or the folder is opened again.

Four more things can make a difference, and `exact` doesn't know of them:

- Memory. The runs that go on at the same time share it, and a trial that lacks room runs once more
  with the shares of all of them. There are never more of them than the part has trials, so in a
  short part a run can get another share than in one long run. A trial can then have room in the one
  and not in the other.
- `--trial-timeout-seconds`. On a slow machine a trial can run out of time that ends well on another
  one, and the sampler learns from it.
- `random` draws the values of a logarithmic parameter with functions of the system. On another
  system they can differ in their last bits.
- The version of the optimizer. `exact` goes by the numeric build of the sampler and the build of the
  strategy, and not by the version. If a version counts something in another way, its change log says
  so, and `strategies` in `study.json` tells which trials came from it. Return statistics and the
  blocks for PBO come from the version too, and the result names only the `numeric_build_identity` of
  the last one.

After the switch TPE looks at a bounded number of observations, so its state stays small. With
`--tpe-history-switch never` it keeps them all. Then the state grows with every trial, and every
commit writes it whole. `study plan` says how large it gets.

## The folder

| File | Content |
| --- | --- |
| `study.json` | What the study is, how far it is, and which files belong to it. |
| `rows-<first id>-<last id>.pfr` | Finished trials. |
| `state-<next id>.json` | What the next part needs to go on. A second state at the same trial ends with `-2.json`. |
| `tried-<first id>-<last id>.bits` or `.points` | The points that these trials have tried, where the sampler or the count needs them. |

A file that `study.json` names never changes. Only `study.json` itself is replaced, always as the
last step of a commit. If a part is killed shortly before that step, the new files have their names,
but the study doesn't know them. The next part can then use such a name again for other bytes.

**A commit** writes the new files under temporary names, brings them to the disk and gives them
their names. Then it replaces `study.json` in the same way. Whenever a part is killed, the folder
holds the study of its last commit, whole. What `study.json` doesn't name is a leftover. Nobody
reads it. If it carries one of these names, the next part removes it: a half written file at its
start, any other one with its first commit.

**One part at a time.** A part locks the folder, and a second one is refused after a second. The
lock ends with the process. The folder has to lie on a file system that knows locks and renames;
most network file systems aren't good enough.

**Joining.** Every commit makes a small file. When sixteen neighbours of one size have come together
they become one: files below 64 KiB, below 1 MiB and below 16 MiB. Those above 16 MiB are joined as
soon as they have 208 MiB together, and a file of 192 MiB or more is final. So a trial is written
only a few times, and `study.json`, which takes about 230 bytes for each file, stays under 1 MiB for
ten thousand million trials of up to 90 bytes each. A joined file is read back and compared before
`study.json` names it. Only then its sources are removed.

No trial needs a join. If the disk has no room for the joined file, or if one of the files is
damaged, the part says so once on standard error, leaves the join out and goes on. A damaged file
then stays as it is beside the joined ones, and `study check` and `study export` refuse it.

### study.json

A JSON object with one member per line. Ids, counts and sizes are decimal strings.

| Member | Meaning |
| --- | --- |
| `schema` | `pineforge-hpo-study/v1` |
| `study_id` | 32 hexadecimal digits, drawn at random. |
| `first_id` | The first trial that was made in this folder. Those below it came from an older study. |
| `next_id` | The first trial without a row in a file. |
| `trials`, `trials_by_status` | Finished trials. There can be more than rows, if a slow one in front of them hasn't finished. |
| `trials_out_of_room`, `out_of_room_trial_ids` | How many of them ended because memory or disk space ran out, and the lowest 100 of their ids. |
| `engine_warnings` | [What the engine warns of](engine-warnings.md) in the trials that were made in this folder. Absent when there is nothing. |
| `best` | The best trials as `--trials-out` shows them, without their space: up to 100 or `--best-k`, and at most 128 KiB. |
| `identity`, `identity_sha256` | What has to stay the same, and its sum. |
| `table` | The parameters with their types and choices, the constraints, metrics, rungs and blocks that a row has. |
| `strategies` | For each build of the strategy and each version of the optimizer: `artifact_key`, `library_sha256`, the versions of `engine` and `codegen` in it, `pineforge_hpo_version`, and `from_id`, the trial from which on they have counted. A few trials behind `from_id` can still be those of the entry before, if they had finished earlier than the one in front of them. If the study has taken an older one over whose result has such a list, that one's entries come first. The result has the same list. |
| `files` | Every file with `name`, `kind`, `first_id`, `last_id`, `rows`, `bytes` and `sha256`. |
| `sha256` | The sum of all lines in front of it. |

### Rows

A row file is a result file of the engine with one table, `trials`. The engine's page about the
result file describes the bytes, and its header `pineforge/result_file.h` reads them. The columns
hold what a line of `--trials-file` holds:

- `trial_id`, `status`, `feasible`, `objective`, `total_trades`, `net_profit`, and the counters of
  the backtest as `backtest.<name>`.
- `parameters.<name>` for every parameter: a choice as its place in the list of `table`, counted
  from 0, any other value as it is.
- `constraint_values0`, `constraint_values1` and so on.
- `metrics.<name>`. A trial that ends early lists only the metrics that were asked for by name. For
  the others `listed.<name>` says whether the line has them.
- `error`, `failure_code`, `failure_args`, `failure_origin`. `error_as_bytes` is true if the message
  isn't valid UTF-8; then each byte of it stands as one character.
- `pruning.<name>` with a pruner, `block_returns.<name>` with return blocks.

A binary warm history keeps scores but no backtest reports. For these trials the best rows,
`study info` and `study export` show `total_trades` as `null` and omit `backtest`. When a folder
takes over JSON trials, `12`, `12.0` and `1.2e1` all mean a count of 12. Missing or `null`
report counts and flags stay unknown without a warning. Use `null` for gaps: bare `NaN` is
not valid JSON. A supplied count must be a nonnegative whole number that fits its field,
and `needs_aggregation` must be `true` or `false`. The folder marks any other values as
unknown and gives one notice for the whole import. The trials keep their scores. An older
folder that already recorded a zero keeps it: the row cannot say whether the original report had one.

In the signed columns for trade, bar and tick counts, timeframe seconds and the timeframe
ratio, `-1` means unknown. If `needs_aggregation` is unknown, ignore its boolean column and
read `backtest.script_tf_ratio` as follows: `-2` means the ratio is also unknown, and a value
of `-3` or less encodes the ratio as `-3` minus that value.

`study export` makes the lines out of them again, byte for byte. Each line has the space as the
first part was told with `--row-space`, also if later parts had another one for their own output.

### The state

A JSON object with one member per line, of the schema `pineforge-hpo-study-state/v1`. Another version
of the optimizer goes on from it, or refuses it with `hpo_study_format_unsupported`. `study export`
gives the trials all the same, and a new folder can
[take them over](#what-has-to-stay-the-same) with `--warm-start`. These are its members:

| Member | Meaning |
| --- | --- |
| `study_id`, `next_id` | The study, and the first trial that nobody has proposed. |
| `no_point_left` | The sampler has come to its end. |
| `inexact_from` | From which trial on another numeric build has counted. |
| `sampler` | What the table above says. |
| `pruner` | For each rung up to 1,024 scores, and where the next one goes. |
| `patience`, `stop` | The best value, how many trials came after it, and why the study has stopped if no result could say so. |
| `open` | Proposed trials that the sampler knows nothing about yet: with their point and their cuts if they haven't finished, otherwise with their outcome. |
| `finish_order` | With the rolling schedule: finished trials that the sampler doesn't know yet, in the order in which they finished. |
| `waiting_rows` | Rows behind a trial that hasn't finished: those of two batches at most, or about 16,384 with the rolling schedule. |
| `best_rows`, `best_left_out`, `objective_coverage` | The best trials whole, the best one that isn't among them, and whether every trial had an objective. |
| `notes` | The layout of the return blocks. |

A real number stands as the decimal number of its 64 bits, a missing one as `-`.

### Tried points

Every point of a finite space has a number. The first parameter changes slowest.

- `.bits`, for a space of up to 100,000,000 points: one bit for each point, point n in byte n / 8 as
  bit n % 8, the lowest bit first. So the file has 12.5 MB at most.
- `.points`, for a larger one: 64-bit numbers, little-endian. First the points in ascending order.
  Then for every 512 of them a pair, the first point and a sum of the 512. Then for every 256 pairs
  a pair of the same kind. At last the eight bytes `PFHPTS1` and a line end, the number of points,
  and a sum of everything behind the first pairs. A sum is the first eight bytes of the SHA-256,
  read as one number with the highest byte first. A part maps these files and reads only the pieces
  that it asks.

## Commands

All of them take the folder and print one JSON object, except for `export`. Python forwards them
unchanged as `pineforge-hpo study ...`.

| Command | What it does |
| --- | --- |
| `study info DIR` | Says what `study.json` says, with the files counted by kind. |
| `study plan DIR --trials N` | Says what a part of N trials needs and takes, from `study.json` alone. |
| `study check DIR` | Reads every file that is there from end to end. A damaged one is refused by its name; `right` lists the others, and `missing` those that aren't there. With `--needed` it reads what the next part needs, and there a missing file is refused too. A file that a running part replaced before it was read is in neither list. |
| `study join DIR` | Makes the joins that are due. Takes `--keep-replaced`. |
| `study export DIR` | Prints the rows as JSON lines, as `--trials-file` has them. `--from ID` and `--to ID` choose some, `--output FILE` writes them into a file. If another kind of file has that name, it is refused; `--overwrite` replaces it. |

`info`, `plan`, `check` and `export` work while a part runs, and don't change anything.

`study export --output FILE` follows symbolic links. It normally writes a temporary file beside
the target and closes it before replacing the previous export. If reading or writing fails, the
previous export stays intact. The replacement keeps the file's permissions and, when possible,
its owner and group. If a writable file has several hard links, its directory is unwritable, or
there is no room for a second file, the command checks the requested rows first, warns once on
standard error and writes in place. An interruption or write failure then can leave the file
incomplete under all its names. A directory or a read-only file is refused. A named pipe or
standard output receives rows as they are read.

`study plan` gives these members:

| Member | Meaning |
| --- | --- |
| `study_id`, `next_id`, `trials` | As in `study.json`. |
| `first_new_id`, `part_trials` | The first trial without a row, and N. |
| `needed` | The files that the next part needs beside `study.json`: the state, the tried points, and the row files that are due to be joined. A part without those rows, or with `--no-join`, goes on as well and leaves the join to a later one. |
| `joins` | The joins that are due, each with `kind`, `files` and `bytes`. |
| `at_most` | Upper bounds for the whole part: `commits`, which counts the rows `study_commit`, `memory_bytes`, `written_bytes`, `new_files`, and `state_bytes` for its state. `each_commit_bytes` is what one commit writes beside its rows and the files that it joins. |
| `state_grows` | `null`, or how the state grows with a TPE history that has no switch. |

The bounds are meant for a part of at most 86,400 seconds that commits every 60 seconds. Other
numbers go in with `--max-wall-seconds` and `--study-commit-seconds`. The 30 seconds that trials can
run on after the limit are counted; for a longer `--wall-grace-seconds` add it to the limit. A part
commits earlier if 64 MiB of rows wait, and that is counted too.

The sizes don't count the messages of failed trials. Each can add `each_failed_trial_bytes` to the
state as long as its row waits there, and to `written_bytes` whenever its row is written, which
joins do up to six times. `memory_bytes` is what the study takes beside the bars, the strategy and
what a run without a folder takes. The state and the memory count with 100 best rows; a larger
`--best-k` needs more.

## Files that are kept elsewhere

A program can keep the files somewhere else and give each part only what it needs. Only one part at a
time may begin from the same `study.json`: the lock doesn't see another computer, and two such parts
would make files with the same names and other bytes.

1. Fetch `study.json` into an empty folder. A study that begins has none.
2. Run `study plan DIR --trials N`. Fetch the files that `needed` names, and make sure that there is
   room for `at_most`.
3. Run the part. Whenever `--progress-fd` tells a commit, take the files in `files_added` away. If
   there is already a file of the same name, put the new one over it: after a crash a name can come
   again with other bytes.
4. After the part take what is missing by `files_added` of the result, and `study.json` last. From
   then on the files in `files_replaced` can go.

The stored files are whole as long as `study.json` is taken last: an older `study.json` with its own
files is always a study that can go on. Between two commits a file can be joined and removed before
somebody has taken it away; `--keep-replaced` leaves such files where they are. A part leaves a join
out if one of its files isn't in the folder, also if it goes away while the others are read. A later
plan names those files again. `study join` alone refuses the join and names the file. If a part
fails, the commits that it has told stand all the same.

## What the smallest part costs

Every part reads the state and the tried points, and its commit writes them again: the state of up
to a few hundred KiB, `study.json`, and for a space of 100,000,000 points 12.5 MB of tried points,
25 MB if the study has taken an older one over. That is the same for one trial as for a million, and
so is the start of the program with its bars and strategy. So parts of ten trials work, but parts
that run for minutes or hours are the better choice.
