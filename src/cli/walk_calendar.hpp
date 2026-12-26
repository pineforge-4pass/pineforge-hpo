#pragma once

#include "walk_windows.hpp"

#include <pineforge/hpo/dataset.hpp>
#include <pineforge/hpo/trial_executor.hpp>
#include <pineforge/hpo/window_plan.hpp>

namespace pineforge::hpo::cli {

// The chart of a run, written the way the planner reads it. The bounds stay at zero.
PlanRequest walk_chart(const BacktestConfiguration& backtest);

// Asks the planner for the bars of the chart that these rows make. The planner knows which charts a
// window can be cut from and which not; a chart that it refuses throws an error of one sentence.
// `helper` has to outlive the functions.
ChartBars planned_chart_bars(const WindowPlanHelper& helper, const PlanRequest& chart,
                             const DatasetView& prices);

}  // namespace pineforge::hpo::cli
