#include "walk_window.hpp"

#include "command.hpp"
#include "run_room.hpp"
#include "trial_spool.hpp"
#include "walk_folder.hpp"
#include "walk_report.hpp"
#include "worker_processes.hpp"

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/selected_evaluation.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace pineforge::hpo::cli {
namespace {

// So many warm-up bars that the planner gives every one that there is.
constexpr std::uint32_t kEveryBar = std::numeric_limits<std::uint32_t>::max();

// What a part has made of the capital that it began with.
WalkGain gain_of(const WalkPart& part, double net_profit, double capital) {
    return {net_profit, net_profit / capital * 100.0,
            static_cast<double>(part.end_ms - part.start_ms) / 86400000.0};
}

// Holds a study's limits of time against a run that no study watches.
class RunLimit {
public:
    RunLimit(const Options& options, StudyClock::time_point started, const WalkExits& exits) {
        const auto after = [](StudyClock::time_point from, double seconds) {
            const std::chrono::duration<double> length(std::min(seconds, 1e9));
            return from + std::chrono::duration_cast<StudyClock::duration>(length);
        };
        std::optional<StudyClock::time_point> end;
        std::string reason;
        if (options.trial_timeout_seconds > 0.0) {
            end = after(StudyClock::now(), options.trial_timeout_seconds);
            reason = "trial_timeout";
        }
        if (options.max_wall_seconds > 0.0) {
            const auto wall =
                after(started, options.max_wall_seconds + options.wall_grace_seconds);
            if (!end || wall < *end) {
                end = wall;
                reason = "deadline";
            }
        }
        if (end)
            watcher_ = std::thread([this, end = *end, reason, &exits] {
                std::unique_lock<std::mutex> lock(mutex_);
                if (!changed_.wait_until(lock, end, [this] { return done_; }))
                    exits.out_of_time(reason);
            });
    }

    ~RunLimit() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            done_ = true;
        }
        changed_.notify_one();
        if (watcher_.joinable())
            watcher_.join();
    }

    RunLimit(const RunLimit&) = delete;
    RunLimit& operator=(const RunLimit&) = delete;

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool done_ = false;
    std::thread watcher_;
};

// Asks for a run over these rows, whose window begins at `start_ms`.
PlanRequest request_of(const PlanRequest& chart, const WalkPart& part, std::int64_t start_ms,
                       const pf_bar_t* rows, std::size_t count, std::uint32_t warmup_bars) {
    PlanRequest request = chart;
    request.fed_start_ms = std::min(start_ms, rows[0].timestamp);
    request.start_ms = start_ms;
    // The last chart bar of a part can have rows behind the part's end.
    request.end_ms = std::max(part.end_ms, rows[count - 1].timestamp + 1);
    request.preroll_bars = warmup_bars;
    return request;
}

std::string best_trial_json(const StudyResult& search) {
    if (!search.best_candidate)
        return "null";
    JsonObject parameters;
    for (const auto& [name, value] : search.best_candidate->values)
        parameters.json(name, parameter_json(value));
    JsonObject metrics;
    for (const auto& [name, value] : search.best_metrics)
        metrics.number(name, value);
    return JsonObject()
        .integer("trial_id", search.best_trial_id)
        .number("objective", search.best_value)
        .number("net_profit", search.best_net_profit)
        .integer("total_trades", search.best_total_trades)
        .json("parameters", parameters.str())
        .json("metrics", metrics.str())
        .str();
}

// The study's objective on a report; nothing where a trial with this report would have failed.
std::optional<double> objective_of(const PreparedStudy& study, const ReportSnapshot& report) {
    MetricMap metrics;
    for (const std::string& name : study.objective.identifiers())
        if (const auto value = report.metric(name))
            metrics.emplace(name, *value);
    const auto score = study.objective.evaluate(metrics, study.options.evaluation_policy);
    if (!score.valid || !std::isfinite(score.value))
        return std::nullopt;
    return score.value;
}

// Whether an error is one of the run itself, and what its window says of it then.
template <class Figures>
bool failed_run(const std::exception& error, Figures& test) {
    const bool lacked_room = ended_for_room(error);
    if (!lacked_room && !dynamic_cast<const EngineError*>(&error))
        return false;
    test.status = lacked_room ? "out_of_room" : "failed";
    test.failure = error_json(error);
    return true;
}

// What a run gives its window, between the process that it had and the command's own.
template <class Message, class Figures>
void exchange_run(Message& message, Figures& test, WalkOutcome& out) {
    message(test.status, test.objective, test.metrics, test.profit, test.open_trades,
            test.capital_before, test.capital_after, test.failure, test.warnings, out.curve,
            out.trades);
    auto rows = static_cast<std::uint64_t>(out.trade_names.size());
    message(rows);
    out.trade_names.resize(static_cast<std::size_t>(rows));
    for (auto& names : out.trade_names)
        message(names.entry_id, names.entry_comment, names.exit_id, names.exit_comment);
}

}  // namespace

// The figures of a window's test run, null where it had none.
struct WindowRunner::Test {
    std::string status;
    std::optional<double> objective;
    std::string metrics = "null";
    std::string profit = "null";
    std::int64_t open_trades = 0;
    std::optional<double> capital_before;
    std::optional<double> capital_after;
    std::string failure = "null";
    std::string warnings;  // of the engine, as StrategyPlugin::run_warnings() gives them
};

// The run over a part: the rows and the bars that the planner gives it, and what it was asked.
struct WindowRunner::PartRun {
    SelectedPlan plan;
    PlanRequest request;
};

// The chart bars that a part's own rows make: how many have a row, and the time that the first one
// shows. The part's last bar counts here also if no row shows its end.
struct WindowRunner::OwnBars {
    std::uint64_t count = 0;
    std::int64_t first_ms = 0;
};

double seconds_since(StudyClock::time_point start) {
    return std::chrono::duration<double>(StudyClock::now() - start).count();
}

JsonObject part_object(const WalkPart& part, const Dataset& prices) {
    std::optional<std::int64_t> first;
    std::optional<std::int64_t> last;
    if (part.rows() != 0) {
        first = prices.data()[part.first_row].timestamp;
        last = prices.data()[part.end_row - 1].timestamp;
    }
    return JsonObject()
        .integer("start_ms", part.start_ms)
        .integer("end_ms", part.end_ms)
        .integer("rows", part.rows())
        .integer("first_row_ms", first)
        .integer("last_row_ms", last);
}

std::string window_part_json(const WalkPart& part, const Dataset& prices,
                             std::optional<std::uint32_t> warmup_bars, const SelectedPlan* plan) {
    std::optional<std::uint64_t> chart_bars;
    std::optional<std::uint64_t> warmup_given;
    if (plan) {
        chart_bars = plan->expected.window_script_bars;
        warmup_given = plan->expected.preroll_script_bars;
    }
    return part_object(part, prices)
        .integer("chart_bars", chart_bars)
        .integer("warmup_bars_asked", warmup_bars)
        .integer("warmup_bars", warmup_given)
        .str();
}

WindowRunner::WindowRunner(PreparedStudy& study, const WindowPlanHelper& planner, PlanRequest chart,
                           std::size_t first_row, std::size_t end_row,
                           std::optional<std::uint32_t> warmup_bars,
                           std::uint32_t train_warmup_bars, StudyClock::time_point started,
                           WalkExits exits)
    : study_(study), planner_(planner), chart_(std::move(chart)), first_row_(first_row),
      end_row_(end_row), warmup_bars_(warmup_bars), train_warmup_bars_(train_warmup_bars),
      started_(started), exits_(std::move(exits)) {}

WindowRunner::OwnBars WindowRunner::own_bars(const WalkPart& part) const {
    const DatasetView rows(study_.dataset, part.first_row, part.rows());
    PlanRequest request =
        request_of(chart_, part, part.start_ms, rows.data(), rows.size(), kEveryBar);
    // Before a window behind all of these rows each of their bars is a warm-up bar.
    request.start_ms = request.end_ms++;
    const auto raw = plan_selected_window(planner_, rows, request).plan.raw;
    const std::uint64_t bars = raw.available_script_bars;
    return {bars, bars == 0 ? part.start_ms : raw.preroll_first_bar_ms};
}

WindowRunner::PartRun WindowRunner::plan_part(const WalkPart& part,
                                              std::uint32_t warmup_bars) const {
    const std::size_t first = warmup_bars == 0 ? part.first_row : first_row_;
    const DatasetView rows(study_.dataset, first, part.end_row - first);
    const auto plan_from = [&](std::int64_t start_ms) -> PartRun {
        const PlanRequest request =
            request_of(chart_, part, start_ms, rows.data(), rows.size(), warmup_bars);
        return {plan_selected_window(planner_, rows, request), request};
    };
    // Where every row is a chart bar, a row behind the close belongs to the bar before it. The
    // planner counts it with that bar, a run by its own time, which can be the part's start or a
    // later one. Behind it both say the same, so the window begins there.
    std::int64_t begin_ms = part.start_ms;
    if (chart_.input_tf == chart_.script_tf && part.first_row > first)
        begin_ms = std::max(begin_ms, study_.dataset->data()[part.first_row - 1].timestamp + 1);
    // The run sees only the rows that the plan keeps, and few rows can show an earlier evening for
    // the opening of the part's first bar than the whole file does. The bar belongs to the part all
    // the same, so the window begins at that evening then.
    if (warmup_bars != 0) {
        PartRun run = plan_from(begin_ms);
        const DatasetView& kept = run.plan.retained;
        if (kept.size() == 0 || kept.size() == rows.size())
            return run;
        const PlanResult seen = planner_.plan_selected_primary(
            kept.data(), kept.size(),
            request_of(chart_, part, begin_ms, kept.data(), kept.size(), warmup_bars));
        if (!seen.ok() || seen.raw.window_script_bars == run.plan.expected.window_script_bars)
            return run;
    }
    return plan_from(std::min(begin_ms, own_bars(part).first_ms));
}

// The engine runs a chart bar once it knows that the bar has ended: by its last row, by the
// market's listed days or by the first row of a later bar. A test ends before that row. Where the
// last bar of a test has no other end, because the day closed early or its last row is missing, the
// test gets one row more. It has the time of a later row of the file and the last price, so all that
// a run learns from it is that time has gone on. Gives the run with this row, over a copy of the
// rows, or nothing where the test needs none or the used rows have none behind it.
std::optional<WindowRunner::PartRun> WindowRunner::with_an_end(const WalkPart& test,
                                                               const PartRun& run) const {
    if (test.end_row == end_row_)
        return std::nullopt;
    const std::uint64_t bars = own_bars(test).count;
    if (bars <= run.plan.expected.window_script_bars)
        return std::nullopt;
    const pf_bar_t* const prices = study_.dataset->data();
    const double price = prices[test.end_row - 1].close;
    const DatasetView& kept = run.plan.retained;
    std::vector<pf_bar_t> copy;
    copy.reserve(kept.size() + 1);
    copy.assign(kept.data(), kept.data() + kept.size());
    copy.push_back({price, price, price, price, 0.0, 0});
    const auto request_with = [&](std::size_t row) {
        copy.back().timestamp = prices[row].timestamp;
        return request_of(chart_, test, run.request.start_ms, copy.data(), copy.size(),
                          run.request.preroll_bars);
    };
    const auto does = [&](std::size_t row) {
        const PlanRequest request = request_with(row);
        const PlanResult told = planner_.plan_selected_primary(copy.data(), copy.size(), request);
        return told.ok() && told.raw.window_script_bars == bars;
    };
    // The file's next row doesn't always do. If it makes a whole bar of its own, that would be run
    // too. And the night in front of a day off counts for a later day, but a row of it alone still
    // looks like one of the day off. So the steps grow until a row does, and then the first such
    // row is looked for in front of it: a later one could end more than this bar.
    std::size_t first = test.end_row;
    std::size_t row = first;
    for (std::size_t step = 1; !does(row); step *= 2) {
        first = row + 1;
        if (first == end_row_)
            return std::nullopt;
        row = std::min(row + step, end_row_ - 1);
    }
    while (first < row) {
        const std::size_t middle = first + (row - first) / 2;
        if (does(middle))
            row = middle;
        else
            first = middle + 1;
    }
    const PlanRequest request = request_with(row);
    const DatasetView rows(std::make_shared<const Dataset>(std::move(copy)));
    return PartRun{plan_selected_window(planner_, rows, request), request};
}

WalkOutcome WindowRunner::run(const WalkTask& task) {
    WalkOutcome out;
    Test test;
    test.capital_before = test.capital_after = task.capital;
    StudyResult found;
    std::optional<PartRun> training;
    std::optional<PartRun> tested;
    if (task.capital && !(*task.capital > 0.0)) {
        test.status = "no_capital";
    } else {
        training.emplace(plan_part(task.training, train_warmup_bars_));
        if (task.test.rows() != 0)
            tested.emplace(plan_part(task.test, warmup_bars_.value_or(kEveryBar)));
        // Without a warm-up this is a plain study over the training's rows, all of them.
        found = search(task, train_warmup_bars_ != 0 ? training->plan.retained
                                 : DatasetView(study_.dataset, task.training.first_row,
                                               task.training.rows()));
        if (found.progress_failure)
            std::rethrow_exception(found.progress_failure);
        if (!found.stop_reason.empty() && found.stop_reason != "no_improvement") {
            out.stop_reason = found.stop_reason;
            out.failed_trial_id = found.failed_trial_id;
            return out;
        }
        try {
            if (tested) {
                if (auto ended = with_an_end(task.test, *tested))
                    tested.emplace(std::move(*ended));
            }
            if (!found.best_candidate)
                test.status = "no_feasible_trial";
            else if (!tested || tested->plan.expected.window_script_bars == 0)
                test.status = "no_bars";
            else
                trade(task, found, *tested, test, out);
        } catch (const std::exception& error) {
            if (!failed_run(error, test))
                throw;
        }
        if (study_.options.fail_fast && test.failure != "null") {
            out.stop_reason = "trial_failed";
            out.failed_trial_id = found.best_trial_id;
            out.failure = test.failure;
            return out;
        }
        if (tested && test.status != "traded")
            stand_aside(task, *tested, test, out);
    }
    out.status = test.status;
    out.figures.text("status", test.status)
        .json("training", window_part_json(task.training, *study_.dataset, train_warmup_bars_,
                                           training ? &training->plan : nullptr))
        .json("test", window_part_json(task.test, *study_.dataset, warmup_bars_,
                                       tested ? &tested->plan : nullptr))
        .integer("trials_completed", found.trials_completed)
        .integer("trials_out_of_room", found.trials_out_of_room)
        .json("best_trial", best_trial_json(found))
        .number("objective", test.objective)
        .json("metrics", test.metrics)
        .json("profit", test.profit)
        .integer("open_trades", test.open_trades)
        .integer("curve_points", out.curve.size())
        .integer("trades", out.trades.size())
        .number("capital_before", test.capital_before)
        .number("capital_after", test.capital_after)
        .json("failure", test.failure);
    if (!test.warnings.empty())
        out.figures.json("engine_warnings", run_warnings_json(test.warnings));
    study_.warnings->say_new(test.warnings);
    return out;
}

StudyResult WindowRunner::search(const WalkTask& task, const DatasetView& rows) {
    Options& options = study_.options;
    options.output = task.folder / "study.json";
    options.progress_fields = task.progress_fields;
    if (train_warmup_bars_ != 0) {
        options.trade_start_ms = task.training.start_ms;
        study_.configuration.trade_start_ms = task.training.start_ms;
    }
    StudyOutputs outputs;
    if (options.trials_out == "all")
        outputs.trials_file = task.folder / "trials.jsonl";

    const auto write = [&options](const detail::ResultDocument& document) {
        replace_file(options.output, [&](std::ostream& file) { document.write(file); });
    };
    StudyCallbacks callbacks;
    callbacks.cancelled = [] { return signal_cancelled.load(std::memory_order_relaxed); };
    callbacks.before_publish = [this] { study_.verify_unchanged(); };
    callbacks.publish = [&](const detail::ResultDocument& document, const StudyStatistics&) {
        write(document);
    };
    callbacks.timeout_publish = write;
    callbacks.timeout_exit = [this, &options](std::exception_ptr failure) {
        print_process_failure(failure);
        const bool over = options.max_wall_seconds > 0.0 &&
            seconds_since(started_) >= options.max_wall_seconds + options.wall_grace_seconds;
        exits_.out_of_time(over ? "deadline" : "trial_timeout");
    };
    callbacks.timeout_failure = exits_.broken;
    return run_study(study_, rows, callbacks, started_, outputs);
}

// The memory for a run over the test window, which has no other run beside it. `runs` has this run
// alone and has to outlive the room.
RunRoom WindowRunner::room_alone(const std::vector<TrialExecutor>& runs) const {
    release_free_heap();
    return RunRoom(study_.options, workers_of(study_), runs);
}

// Does `work`, which runs the strategy once and fills `test` and `out`, in a process of its own
// where one is to be had. This run has all the memory there, what its lists need beyond that goes
// to files, and what ends the process ends the run alone. An error of the run itself is the
// window's; any other one leaves from here, with its own type.
template <class Work>
void WindowRunner::in_own_process(const RunRoom& room, Test& test, WalkOutcome& out,
                                  const Work& work) const {
    if (study_.options.processes && room.known()) {
        const auto process = detail::WorkerProcesses::start([&](std::string_view) {
            detail::MessageWriter answer;
            bool ours = true;
            try {
                work();
            } catch (const std::exception& error) {
                ours = failed_run(error, test);
            }
            answer(ours);
            if (ours)
                exchange_run(answer, test, out);
            return answer.take();
        }, study_.options.only_here);
        if (process) {
            const WalkExits exits{[&](const std::string& reason) {
                                      process->end_all();
                                      exits_.out_of_time(reason);
                                  },
                                  exits_.broken};
            const auto ask = [&] {
                const RunLimit limit(study_.options, started_, exits);
                return process->ask({}, room.part(1));
            };
            auto answer = ask();
            // The system may have killed it for the sake of another program, as it can a trial's.
            if (!answer.text && !answer.no_worker && ended_process(answer.status).killed)
                answer = ask();
            if (answer.text) {
                detail::MessageReader reader(*answer.text);
                bool ours = false;
                reader(ours);
                if (ours)
                    return exchange_run(reader, test, out);
            } else if (!answer.no_worker) {
                const auto ended = ended_process(answer.status);
                test.status = ended.out_of_room ? "out_of_room" : "failed";
                test.failure = error_json(ended.failure, ended.error);
                return;
            }
        }
    }
    const RunLimit limit(study_.options, started_, exits_);
    try {
        work();
    } catch (const std::exception& error) {
        if (!failed_run(error, test))
            throw;
    }
}

// Runs the best trial over the test window, with the account that the windows before have left.
void WindowRunner::trade(const WalkTask& task, const StudyResult& found, const PartRun& planned,
                         Test& test, WalkOutcome& out) const {
    const SelectedPlan& plan = planned.plan;
    const Options& options = study_.options;
    ParameterValues inputs = study_.space.serialize_candidate(*found.best_candidate);
    inputs.insert(options.fixed_inputs.begin(), options.fixed_inputs.end());
    ParameterValues overrides = options.strategy_overrides;
    if (task.capital)
        overrides["initial_capital"] = serialize_parameter_value(ParameterValue(*task.capital));
    BacktestConfiguration backtest = study_.configuration;
    backtest.trade_start_ms.reset();
    backtest.pbo_blocks = 0;
    const std::vector<TrialExecutor> runs{
        TrialExecutor(study_.plugin, plan.retained, backtest)};
    const RunRoom room = room_alone(runs);
    backtest.memory_limit = room.executors(0).alone.configuration().memory_limit;

    in_own_process(room, test, out, [&] {
        auto run = SelectedEvaluation::evaluate(
            *study_.plugin, plan.retained.data(), plan.retained.size(), planned.request.start_ms,
            planned.request.end_ms, plan.expected, inputs, overrides, backtest);
        ReportSnapshot& report = run.report;
        // The curve starts with the capital at the window's start. Its last point shows the account
        // after the last fill, and what is still open counts at the last close.
        const pf_equity_point_t last = report.equity_curve.back();
        Test traded;  // all of it or nothing: memory can still run out here
        traded.status = "traded";
        traded.objective = objective_of(study_, report);
        traded.metrics = figures_json(report, backtest);
        const double capital = task.capital.value_or(report.equity_curve.front().equity);
        traded.profit = profit_json(
            gain_of(task.training, found.best_net_profit, task.study_capital.value_or(capital)),
            gain_of(task.test, report.net_profit, capital));
        traded.open_trades =
            std::count_if(report.trades.begin(), report.trades.end(),
                          [](const pf_trade_t& row) { return row.open_at_end != 0; });
        traded.capital_before = capital;
        traded.capital_after = last.equity + (report.metrics.equity.open_pl - last.open_profit);
        traded.warnings = study_.options.own_warnings.beside(std::move(run.warnings));
        // The account of the windows before stands on the joined curve already.
        if (task.capital)
            report.equity_curve.erase(report.equity_curve.begin());
        test = std::move(traded);
        out.curve = std::move(report.equity_curve);
        out.trades = std::move(report.trades);
        out.trade_names = std::move(run.trade_names);
    });
}

// Gives a test window that isn't traded its bars on the joined curve, with an account that stays as
// it is. The strategy runs over them without a single order: so the engine names these bars, and
// the capital where no window ran before.
void WindowRunner::stand_aside(const WalkTask& task, const PartRun& planned, Test& test,
                               WalkOutcome& out) const {
    const auto count = static_cast<std::size_t>(planned.plan.expected.window_script_bars);
    if (count == 0)
        return;
    BacktestConfiguration backtest = study_.configuration;
    backtest.trade_start_ms = task.test.end_ms;
    backtest.capture_equity_curve = true;
    backtest.return_stats_bar = false;
    backtest.return_stats_monthly = false;
    backtest.pbo_blocks = 0;
    const std::vector<TrialExecutor> runs{
        TrialExecutor(study_.plugin, planned.plan.retained, backtest)};
    const RunRoom room = room_alone(runs);
    const TrialExecutor executor = room.executors(0).alone;
    Test stood;
    WalkOutcome part;
    in_own_process(room, stood, part, [&] {
        const auto run =
            executor.execute(study_.options.fixed_inputs, study_.options.strategy_overrides);
        if (!run.succeeded())
            throw EngineError(run.error_code, run.error_args, run.error);
        const auto& bars = run.report.equity_curve;
        if (bars.size() < count)
            return;
        const double capital = task.capital.value_or(bars.front().equity);
        stood.capital_before = capital;
        if (!task.capital)
            part.curve.push_back({planned.request.start_ms, capital, 0.0});
        for (std::size_t index = bars.size() - count; index < bars.size(); ++index)
            part.curve.push_back({bars[index].time_ms, capital, 0.0});
    });
    // A run that fails even so leaves the window without points, and the window says why. Where
    // memory ran out, this is what became of it: with more of it the window can have its points.
    if (!stood.capital_before) {
        const bool lacked_room = stood.status == "out_of_room";
        if (lacked_room)
            test.status = stood.status;
        if (lacked_room || test.failure == "null")
            test.failure = stood.failure;
        return;
    }
    test.capital_before = test.capital_after = stood.capital_before;
    out.curve = std::move(part.curve);
}

}  // namespace pineforge::hpo::cli
