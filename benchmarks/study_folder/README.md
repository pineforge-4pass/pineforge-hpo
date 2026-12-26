# Large study folders

A [study that keeps its own folder](../../docs/study-folder.md) has no upper limit, so a part of it
has to cost the same behind a hundred million trials as behind a million. This suite makes folders
with 10,000, 1,000,000 and 100,000,000 trials, and measures the start of a part, its commits,
`study plan`, `study join` and the memory that they take. It says nothing about how well a study
searches, and it runs on Linux only.

## Running it

The folders take up to 10 GB of room. Each one is deleted before the next one is made.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DPINEFORGE_HPO_BUILD_STUDY_BENCHMARK=ON
cmake --build build -j \
  --target pineforge-hpo-native pineforge_hpo_fill_study pineforge_hpo_fake_strategy
python3 benchmarks/study_folder/run_benchmark.py --build build --output build/study-folder
```

The last line is `nothing has grown`, with exit code 0. Otherwise the last lines name what is wrong,
and the exit code is 1. All numbers also lie in `numbers.json` in the output folder. Other sizes go
in with `--trials`. The last two are compared, and both need a million trials or more, since a
smaller folder has less to join. `--search` takes one of these alone:

| `--search` | What the folder keeps besides the rows |
|---|---|
| `tpe` | The trials that TPE looks at. The space can't be counted. |
| `once` | The sorted points of all trials, since none of 10^12 points may come twice. |
| `random` | One bit for each of 100,000,000 points. |

## How the folders are made

`pineforge_hpo_fill_study` takes the command line of the runner with the number of trials in front.
It reads that line, writes the files and names them in `study.json` with the runner's own code. So
the runner goes on with such a folder as with any other, and `study check` reads all of it. No
strategy runs for these trials, and three things differ from a study that has come so far by itself:

- The numbers of the trials are made up. Their points are scattered over the space.
- TPE learns only the last 4,000 trials. With so long a history it looks at fewer than that.
- The files in front of the last million trials have the size at which no join takes them any more,
  without the joins that lead there. The last million trials lie in sixteen files that are due, so
  `study join` has the same work in the two larger folders.

## What is measured

Each command is measured from outside as a whole process. It starts with the study as it was made,
and with the files of the folder out of memory. The trials that a part makes run with the test
strategy.

| Number | What it is |
|---|---|
| `start, ms` | The time from the command to the first finished trial. |
| `start, KB read` | What a part of one trial reads from the disk. |
| `commit, ms` | The time from one commit to the next, if a part commits whenever a trial has finished. |
| `commit, KB written` | The files that such a commit adds, and `study.json`. |
| `part, MB of memory` | The most memory that such a part has for itself. |
| `part, with mapped files` | The same with the pages of files, which the system can drop. |
| `part, by study plan` | The most that it may take: a run without a folder, and `memory_bytes` on top. |
| `plan, ms`, `plan, MB of memory` | What `study plan` takes. |
| `join, ms`, `join, KB read`, `join, MB of memory` | What `study join` takes. |
| `join, MB of files` | The size of the files that were due. |
| `check of all files, ms` | What `study check` takes. It reads everything, so it grows with the folder. |
| `folder, files`, `folder, MB` | The size of the folder. |

## When a number has grown

A number has grown if the largest folder needs more than 1.25 times what the folder before it needs,
and a step on top. The steps stand in `STEPS` in the script. They are there for what a machine gives
by chance, and for two things that do grow a little:

- `study.json` takes about 230 bytes for each file of the folder, and every commit writes it anew.
- Sorted points get one more file of about 200 MB with every 25,000,000 trials. A start opens each
  of them and looks its first points up there, which reads about 100 KB.

It is wrong too if a part or a join takes more memory than `study plan` says, or if no join was due.
