#pragma once

#include <pineforge/hpo/trial_executor.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace pineforge {
namespace hpo {

/// Already-planned retained primary counts; no planning is performed by SelectedEvaluation.
///
/// Input rows count by their own time against the selected start. A script bar that the start
/// cuts is the last pre-roll bar, so it is in the pre-roll script count when pre-roll is kept.
struct SelectedExpectedCounts {
    /// Retained input rows the engine uses, including preroll.
    std::uint64_t fed_input_bars = 0;
    /// Retained script groups the engine uses, including preroll.
    std::uint64_t fed_script_bars = 0;
    /// Retained input rows before the selected start.
    std::uint64_t preroll_input_bars = 0;
    /// Used preroll script groups (the planner's `used_script_bars`).
    std::uint64_t preroll_script_bars = 0;
    /// Selected input rows in the half-open window.
    std::uint64_t window_input_bars = 0;
    /// Selected script groups in the half-open window.
    std::uint64_t window_script_bars = 0;
};

/// One fully checked selected run, detached from the engine handle and report.
struct SelectedEvaluationResult {
    /// Full owning snapshot, always including resident trades and the equity curve.
    ReportSnapshot report;
    /// What the engine warns of in this run, see StrategyPlugin::run_warnings().
    std::string warnings;
    /// Names of the report's trades: one entry per trade, in the same order.
    std::vector<TradeNames> trade_names;
    /// Native counts correlated against the observation and supplied plan.
    pf_selected_window_counts_v1 counts{};
    /// Native execution identities and successful Results state.
    pf_execution_observation_v1 observation{};
    /// Boundary captured by the one successful non-exporting callback.
    pf_execution_boundary_v1 boundary{};
    /// Optional effective-settings JSON from this handle, unavailable when nullopt.
    std::optional<std::string> effective_settings;
};

/// Dedicated one-shot OOS execution on a fresh handle using full report mode.
///
/// The worker must have at most one selected evaluation in flight. The input pointer is borrowed
/// immutable retained OHLCV; its owner must outlive evaluate(). The returned report uses
/// O(window bars + trades) memory. Stream its window row, trades and equity to the caller's sink,
/// then release it before the next evaluation. This helper retains nothing between calls.
class SelectedEvaluation final {
public:
    /// Runs exactly once using already-planned bounds, retained rows and expected counts.
    ///
    /// Hand over every retained row. The planner of engine 2.0.0 counts each of them, so
    /// @p count is expected.fed_input_bars; a smaller expected count is accepted, never a larger.
    ///
    /// Settings use the ordinary trial setter sequence. The optional manifest version is checked
    /// against embedded metadata before handle creation. Capture flags are forced on; optional
    /// return-statistics reductions are supported with the same identity checks as ordinary trials.
    /// No objective is scored here; only a successfully checked snapshot is returned.
    /// @throws HpoError for unavailable capabilities, engine failures or contract violations.
    static SelectedEvaluationResult evaluate(
        const StrategyPlugin& plugin, const pf_bar_t* bars, std::size_t count,
        std::int64_t start_ms, std::int64_t end_ms, const SelectedExpectedCounts& expected,
        const ParameterValues& inputs, const ParameterValues& strategy_overrides = {},
        const BacktestConfiguration& configuration = {},
        const std::optional<std::string>& expected_manifest_version = std::nullopt);
};

}  // namespace hpo
}  // namespace pineforge
