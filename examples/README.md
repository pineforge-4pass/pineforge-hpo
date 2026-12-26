# Examples

The examples are intentionally small and deterministic. They demonstrate the
two public entry points without requiring benchmark datasets.

## Direct PineScript study

[`single_strategy/`](single_strategy/) contains a PineScript strategy, a tiny
synthetic one-minute OHLCV fixture covered by this repository's
[PineForge Source License 1.2](../LICENSE) starting with v0.11.0, and a complete
StudySpec. Releases up to and including v0.10.0 remain available under Apache-2.0.
It exercises the normal command-line path:

```bash
pineforge-hpo run examples/single_strategy/study.json \
  --engine-root external/pineforge-engine \
  --native ./build/bin/pineforge-hpo-native
```

The first run transpiles and compiles the strategy. Later runs reuse the
content-addressed artifact when the Pine source and toolchain identity have not
changed.

## Walk-forward

[`walk_forward/`](walk_forward/) contains a moving average strategy, ten days of
invented four-hour bars, and a StudySpec with a `walk_forward` section: four days
of training, the two days behind them as the test, and both modes.

```bash
pineforge-hpo walk-forward examples/walk_forward/study.json \
  --output-dir build/walk-forward-example \
  --engine-root external/pineforge-engine \
  --native ./build/bin/pineforge-hpo-native
```

The command cuts three windows. In each one it tries five lengths of the average on
the training and runs the best one over the test. Where the training moves along, the
best lengths are 4, 3 and 3; where it grows, they are 4, 4 and 3. The page
[Native walk-forward](../docs/native-walkforward.md) says what each file in the folder
holds. Started again, the command finds every window finished and only prints the
result.

## Native ask/tell API

[`cpp/ask_tell.cpp`](cpp/ask_tell.cpp) constructs a typed finite search space
and drives the native TPE sampler directly:

```bash
cmake -S . -B build \
  -DCMAKE_BUILD_TYPE=Release \
  -DPINEFORGE_ENGINE_ROOT="$PWD/external/pineforge-engine" \
  -DPINEFORGE_HPO_BUILD_EXAMPLES=ON
cmake --build build --target pineforge_hpo_example_ask_tell -j4
./build/bin/pineforge_hpo_example_ask_tell
```

This example uses a synthetic objective so it does not need a strategy plugin
or market data. A real application evaluates each returned candidate, then
calls `tell()` with the resulting account or strategy objective.
