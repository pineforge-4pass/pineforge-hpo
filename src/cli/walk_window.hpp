#pragma once

#include "json_object.hpp"
#include "study.hpp"
#include "walk_windows.hpp"

#include <pineforge/hpo/selected_planning.hpp>
#include <pineforge/hpo/strategy_plugin.hpp>
#include <pineforge/hpo/trial_executor.hpp>
#include <pineforge/hpo/window_plan.hpp>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pineforge::hpo::cli {

class RunRoom;

// The time since `start`.
double seconds_since(StudyClock::time_point start);

// The bounds and the rows of a part of the price file.
JsonObject part_object(const WalkPart& part, const Dataset& prices);
// The same for a training or a test with its chart bars and its warm-up, asked and given; what
// only a plan can tell is null without one, and what was asked where nobody has.
std::string window_part_json(const WalkPart& part, const Dataset& prices,
                             std::optional<std::uint32_t> warmup_bars,
                             const SelectedPlan* plan = nullptr);

// One window to run.
struct WalkTask {
    WalkPart training;
    WalkPart test;
    // The account that the windows before have left; empty before the first one that ran.
    std::optional<double> capital;
    // The study's own capital, with which every training begins; empty as long.
    std::optional<double> study_capital;
    std::filesystem::path folder;  // an empty one, for study.json and the trials
    std::string progress_fields;   // opens every row of the search on the progress stream
};

// What became of a window.
struct WalkOutcome {
    // Why the walk-forward ends inside this window: cancelled, deadline or trial_failed. The window
    // has no result then, only the trial that failed and, if it failed in the test, its error.
    std::string stop_reason;
    std::optional<std::uint64_t> failed_trial_id;
    std::string failure = "null";

    // traded, no_feasible_trial, no_bars, no_capital, failed or out_of_room.
    std::string status;
    // The window's figures: test.json without the window's number, its mode and its seconds.
    JsonObject figures;
    // What the window adds to the curve and to the trades of its mode.
    std::vector<pf_equity_point_t> curve;
    std::vector<pf_trade_t> trades;
    std::vector<TradeNames> trade_names;
};

// The ways out while a run goes on that nobody can stop. Both are called on another thread and end
// the process.
struct WalkExits {
    // The run took longer than it may; the reason is deadline or trial_timeout.
    std::function<void(const std::string& reason)> out_of_time;
    // Leaving failed itself.
    std::function<void(const std::exception& error)> broken;
};

// Runs windows, one at a time: the search over the training bars, then its best trial once over the
// test bars.
class WindowRunner {
public:
    // `study` and `planner` have to outlive the runner, which gives the study its files and its
    // trade start anew for every window. The rows from `first_row` to `end_row` are used, and the
    // first one is that of a chart bar: a warm-up reaches back to it at most, and that of a test
    // does without `warmup_bars`.
    WindowRunner(PreparedStudy& study, const WindowPlanHelper& planner, PlanRequest chart,
                 std::size_t first_row, std::size_t end_row,
                 std::optional<std::uint32_t> warmup_bars, std::uint32_t train_warmup_bars,
                 StudyClock::time_point started, WalkExits exits);

    WalkOutcome run(const WalkTask& task);

private:
    struct Test;
    struct PartRun;
    struct OwnBars;

    OwnBars own_bars(const WalkPart& part) const;
    PartRun plan_part(const WalkPart& part, std::uint32_t warmup_bars) const;
    std::optional<PartRun> with_an_end(const WalkPart& test, const PartRun& run) const;
    StudyResult search(const WalkTask& task, const DatasetView& rows);
    RunRoom room_alone(const std::vector<TrialExecutor>& runs) const;
    template <class Work>
    void in_own_process(const RunRoom& room, Test& test, WalkOutcome& out, const Work& work) const;
    void trade(const WalkTask& task, const StudyResult& found, const PartRun& planned, Test& test,
               WalkOutcome& out) const;
    void stand_aside(const WalkTask& task, const PartRun& planned, Test& test,
                     WalkOutcome& out) const;

    PreparedStudy& study_;
    const WindowPlanHelper& planner_;
    PlanRequest chart_;
    std::size_t first_row_;
    std::size_t end_row_;
    std::optional<std::uint32_t> warmup_bars_;
    std::uint32_t train_warmup_bars_;
    StudyClock::time_point started_;
    WalkExits exits_;
};

}  // namespace pineforge::hpo::cli
