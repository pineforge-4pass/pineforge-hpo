# Warnings of the engine

A run can succeed and still not be what its user means: the script asks for bars that nobody gave,
or no price step is known, so the engine takes one. The engine warns of that, and a backtest has it
in its report under `diagnostics.warnings`. A search shows it, too, and so does a walk-forward.

## On the screen

As soon as a trial has a warning with a new code, the runner says it on standard error, once for the
whole search:

```text
pineforge-hpo-native: warning: request_bars_not_loaded: HINT (input_tf: 15, requested_tf: 1, sec_id: 0, symbol: BINANCE:BTCUSDT)
```

`HINT` says what to do. It can name a function of the engine. In a study these things have other
names:

| What the engine lacks | What the study gives |
| --- | --- |
| finer bars of the chart's symbol | `aux_security_feed` with `aux_security_input_tf` |
| bars of another symbol | `symbol_feeds` |
| facts of the chart's symbol, such as its price step, session and time zone | the file of `--syminfo` |

At the end the runner says how many trials had which warnings, beginning with those of the best
trial:

```text
pineforge-hpo-native: the best trial and 15 others of 16 ran with what the engine warns of: request_bars_not_loaded
```

A walk-forward counts its tests in the same way.

## In the result

The result has the warnings in `engine_warnings`:

```json
"engine_warnings": [
  {"code": "request_bars_not_loaded", "trials": 16, "best_trial": true, "first_trial_id": 0,
   "args": [{"hint": "...", "input_tf": "15", "requested_tf": "1", "sec_id": 0, "symbol": "BINANCE:BTCUSDT"}]}
]
```

`args` has the arguments of the warnings with this code in the trial `first_trial_id`, eight at
most. A trial counts by its last run, and one that the engine ended with an error doesn't count.
With a complete JSON parent and `--trials-out all`, a run without a folder carries the parent's
warning counts forward and marks the winning trial across both parts. Rows alone and binary
history have no warning counts. Trials taken over when starting a folder are not in its list.
Without a warning there is no such member. A warning changes no value and no choice.

`study.json` of a study in a folder and `study info` have the same list for all parts together, with
its numbers as texts. In a walk-forward `study.json` has the warnings of a window's search, and
`test.json` those of its test, each `code` with its `args`.

## What has to be read first

With one warning a best trial can be worth nothing: `session_cut_at_midnight`. If the trading hours
are cut in two at midnight and the market's evening belongs to the next day, a run counts that
evening for the wrong day. Then no value of a day, a week or a month in it can be trusted. So the
result of a search and that of a walk-forward have the engine's sentence on it at the very top as
well, ahead of every figure:

```json
"read_first": ["..."]
```

`study info` also puts these sentences before the best trials, including warnings from earlier parts.
Each sentence is the `hint` of its entry in `engine_warnings`, word for word, and stands there once.
Without such a warning there is no such member. `pineforge-hpo run` brings every warning to the
screen ahead of the result.

## The codes

The engine's
[public contract](https://github.com/pineforge-4pass/pineforge-engine/blob/main/docs/pages/public-contract.md)
explains the codes. The optimizer has no list of them: what a later engine warns of comes through as
well.

## A strategy with another engine inside

A compiled strategy carries its engine inside. When a study names one (`artifact`) and its manifest
says another version than that of the engine installed here, `pineforge-hpo run` and
`pineforge-hpo walk-forward` say so once on standard error, with the code
`strategy_engine_version_differs`, and go on. Name the script as `source` in place of `artifact`, or
compile it again with `pineforge-hpo compile`, to get the results of the installed engine.
