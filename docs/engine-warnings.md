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

Two warnings come from the optimizer itself, before the first trial. They are whole sentences, so
the screen shows them without their codes:

| Code | When |
| --- | --- |
| `market_hours_not_told` | Neither `--syminfo` nor `--session-calendar` gives the market's hours, and the price file shows that it closes: for 24 or more of the week's 168 hours no bar covers that hour, though the file goes over each of them at least twice. A market that never closes gives no such warning, not with a hole in its file or with thin trading either. Bars longer than a day can't tell, and neither can a file whose rows are never as near to each other as the timeframe says. |
| `price_time_unknown` | A time in a price file is none before the year 2100, in milliseconds or in another unit. It counts as milliseconds as it stands. |

When the engine gives advice about an unnamed market, the runner shows it in full as soon as
it arrives, after any settings the engine could not use. At the end the market comes first.
Each warning gets the first sentence of the engine's advice and a count:

```text
This holds for every set of the search.
This holds for 3 of 16 sets, the best one among them.
This holds for 3 of 16 sets, but not for the best one.
```

A set counts once per warning, even if many bars triggered it. A continued search includes
earlier sets when their warnings are available. A walk-forward counts tests instead, for
example, “This holds for 2 of 4 tests.” For a single test it says “This holds for the test.”
If the engine supplies no advice, the warning code identifies it. With no warnings there is
no closing warning line.

If the engine reports that the strategy came from a different or older converter, the
search shows that notice once, with the closing count. The same advice appears near the
top of the saved result in `read_first`.

## What the winning score means

The smallest drawdown can come from a setting that never traded. If the best setting closed
no trades, the runner says so. To compare only settings with a closed trade, add
`metrics.all.num_trades >= 1` to the constraints. If no scored setting traded at all, the
runner says that once.

When different settings give the same score throughout the search, check `fixed_inputs`.
For example, the script may have switched off the stop whose distance you are searching.
When scores vary, the runner can also name an input that made no difference in the settings
tried. It needs at least three distinct pairs that differ only in that input, and the score
and trade count must match in every such pair. It skips this comparison when earlier
settings are unavailable or the search exceeds the comparison budget. Neither notice changes
the ranking.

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

Some warnings can change every figure. The engine that comes with 2.0.3 gives one of this kind,
`bars_outside_named_hours`: bars of the chart open outside the trading hours that the search was
given. The optimizer's own two are of this kind as well. Search and walk-forward results put such a
warning ahead of every figure:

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
explains the engine's codes. The optimizer has no list of them: what a later engine warns of comes
through as well.

## A strategy with another engine inside

A compiled strategy carries its engine inside. When a study names one (`artifact`) and its manifest
says another version than that of the engine installed here, `pineforge-hpo run` and
`pineforge-hpo walk-forward` say so once on standard error, with the code
`strategy_engine_version_differs`, and go on. Name the script as `source` in place of `artifact`, or
compile it again with `pineforge-hpo compile`, to get the results of the installed engine.
