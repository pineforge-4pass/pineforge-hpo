#include "walk_forward.hpp"

#include "command.hpp"
#include "failure_json.hpp"
#include "json_object.hpp"
#include "moment.hpp"
#include "say.hpp"
#include "stop_notice.hpp"
#include "trial_spool.hpp"
#include "walk_account.hpp"
#include "walk_calendar.hpp"
#include "walk_folder.hpp"
#include "walk_options.hpp"
#include "walk_report.hpp"
#include "walk_window.hpp"

#include <pineforge/hpo/error.hpp>
#include <pineforge/hpo/window_plan.hpp>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#ifndef PINEFORGE_HPO_VERSION
#define PINEFORGE_HPO_VERSION "unknown"
#endif

namespace pineforge::hpo::cli {
namespace {

using detail::Json;

constexpr const char* kSchema = "pineforge-hpo-walk-forward/v1";

constexpr std::size_t kLongestText = std::size_t{256} << 20;

Json parse_document(const std::string& text) {
    return detail::parse_json(text, kLongestText);
}

// Reads of a walk-forward.json what was asked for: its members in front of `data`. An entry for
// every window stands behind them, so the whole can be of any length.
Json asked_for(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    std::string front;
    std::size_t text = 0;  // where the last text begins
    bool inside = false;   // of that text
    int depth = 0;
    for (char sign = '\0'; front.size() <= kLongestText && input.get(sign); front += sign) {
        if (inside && sign == '\\') {
            front += sign;
            input.get(sign);
        } else if (sign == '"') {
            inside = !inside;
            if (inside)
                text = front.size();
        } else if (!inside && (sign == '{' || sign == '[')) {
            ++depth;
        } else if (!inside && (sign == '}' || sign == ']')) {
            --depth;
        } else if (!inside && sign == ':' && depth == 1 &&
                   front.compare(text, std::string::npos, "\"data\"") == 0) {
            front.resize(front.find_last_not_of(", ", text - 1) + 1);
            return parse_document(front + "}");
        }
    }
    return parse_document(detail::read_document(file));
}

std::string window_name(std::size_t number) {
    char name[32];
    std::snprintf(name, sizeof name, "window-%04zu", number);
    return name;
}

bool stop_asked() { return signal_cancelled.load(std::memory_order_relaxed); }

// Prints the command's document, which is one text without the long lists of trials.
void print_document(std::string text) {
    detail::ResultDocument document;
    document.before_trials = std::move(text);
    publish_result(document);
}

// Writes a row to the progress stream. A reader that has stopped reading holds the command up, as
// it does in a study, but no longer than two seconds after the command has to end.
void send_row(int descriptor, const std::string& row, const std::function<bool()>& ending) {
    const int flags = ::fcntl(descriptor, F_GETFL);
    std::string failure;
    if (flags < 0 || ::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK) != 0)
        failure = "cannot make --progress-fd nonblocking";
    std::optional<StudyClock::time_point> ends;
    for (std::string_view left = row; failure.empty() && !left.empty();) {
        const auto count =
            ::write(descriptor, left.data(), std::min<std::size_t>(left.size(), PIPE_BUF));
        if (count > 0) {
            left.remove_prefix(static_cast<std::size_t>(count));
        } else if (count == 0 || (errno != EINTR && errno != EAGAIN)) {
            failure = "failed writing a window's row to --progress-fd";
        } else if (errno == EAGAIN) {
            struct pollfd reader {descriptor, POLLOUT, 0};
            ::poll(&reader, 1, 50);
            if (!ends && ending())
                ends = StudyClock::now();
            if (ends && seconds_since(*ends) >= 2.0)
                failure = "--progress-fd reader stalled after stop";
        }
    }
    if (flags >= 0)
        ::fcntl(descriptor, F_SETFL, flags);
    if (!failure.empty())
        throw TypedHpoError<std::runtime_error>("hpo_output_io_failed", {}, failure);
}

// Loads what the study needs, and refuses an artifact that can't run a window.
PreparedStudy prepare_study(Options options) {
    PreparedStudy study = prepare(std::move(options));
    study.plugin->require_selected_window();
    name_strategies(study);
    return study;
}

// Whether the planner's library failed in the folder that it was copied to.
bool folder_refused(const HpoError& error) {
    const auto found = error.args().find("reason");
    if (found == error.args().end())
        return false;
    const auto* const reason = std::get_if<std::string>(&found->second.value());
    return reason && *reason == "window_plan_load";
}

const char* policy_name(NonFinitePolicy policy) {
    return policy == NonFinitePolicy::Reject ? "reject" : "allow";
}

const char* row_space_name(RowSpace space) {
    return space == RowSpace::kFull ? "full" : space == RowSpace::kHash ? "hash" : "none";
}

std::string values_json(const ParameterValues& values) {
    JsonObject out;
    for (const auto& [name, value] : values)
        out.text(name, value);
    return out.str();
}

std::string digest_json(const std::filesystem::path& file) {
    return file.empty() ? "null" : json_text(file_sha256(file));
}

// The sampler with its settings, but for the number of its threads, which changes no proposal.
std::string sampler_json(const Options& options) {
    JsonObject out;
    out.text("name", options.sampler)
        .text("candidate_policy", candidate_policy_name(options.candidate_policy));
    if (options.sampler == "tpe") {
        const TpeSamplerConfig& tpe = options.tpe_config;
        out.integer("startup_trials", tpe.startup_trials)
            .integer("ei_candidates", tpe.ei_candidates)
            .number("gamma_fraction", tpe.gamma_fraction)
            .integer("gamma_cap", tpe.gamma_cap)
            .number("prior_weight", tpe.prior_weight)
            .boolean("constant_liar", tpe.constant_liar)
            .integer("history_switch", tpe.history_switch)
            .integer("scale_ei_candidates", tpe.scale_ei_candidates)
            .integer("bad_reservoir_size", tpe.bad_reservoir_size);
    }
    if (options.sampler == "sobol")
        out.text("scramble", options.sobol_scramble);
    if (options.candidate_list)
        out.text("candidate_list_sha256", options.candidate_list->list_sha256());
    return out.str();
}

// Everything besides the cutting of the windows that the results depend on. The number of workers
// and the limits of time are not in it: they may change when a walk-forward goes on. Without a
// batch size of its own a study has as many trials in a batch as it has workers.
std::string identity_json(const PreparedStudy& study, const WindowPlanHelper& planner) {
    const Options& options = study.options;
    const EvaluationPolicy& policy = options.evaluation_policy;
    const EngineVersion engine = study.plugin->engine_version();
    std::vector<std::string> parameter_order;
    for (const auto& dimension : study.space.dimensions())
        parameter_order.push_back(json_text(std::string(dimension_name(dimension))));
    std::vector<std::string> recorded;
    for (const std::string& name : options.recorded_metrics)
        recorded.push_back(json_text(name));
    std::vector<std::string> rungs;
    for (const double rung : options.pruner_rungs)
        rungs.push_back(json_number(rung));

    JsonObject out;
    out.text("pineforge_hpo_version", PINEFORGE_HPO_VERSION)
        .text("engine_version", engine.full)
        .text("engine_commit", engine.commit_sha)
        .text("artifact_key", options.artifact_key)
        .text("strategy_sha256", file_sha256(options.strategy))
        .text("window_plan_sha256", planner.sha256())
        .integer("price_rows", study.dataset->size())
        .text("price_values_sha256", detail::chart_values_sha256(*study.dataset))
        .json("syminfo_sha256", digest_json(options.syminfo))
        .json("session_calendar_sha256", digest_json(options.session_calendar))
        .text("input_timeframe", options.input_timeframe)
        .text("script_timeframe", options.script_timeframe)
        .text("chart_timezone", options.chart_timezone);
    if (options.bar_magnifier)
        out.boolean("bar_magnifier", *options.bar_magnifier);
    else
        out.json("bar_magnifier", "null");
    out.integer("magnifier_samples", options.magnifier_samples)
        .integer("magnifier_distribution", static_cast<int>(options.magnifier_distribution))
        .json("inputs", values_json(options.fixed_inputs))
        .json("strategy_overrides", values_json(options.strategy_overrides))
        .json("parameter_order", json_list(parameter_order))
        .json("space", *options.space_json)
        .text("space_hash", options.space_hash)
        .json("recorded_metrics", json_list(recorded))
        .text("division_by_zero",
              policy.division_by_zero == DivisionByZeroPolicy::Reject ? "reject" : "ieee754")
        .text("non_finite_metric", policy_name(policy.non_finite_metric))
        .text("non_finite_result", policy_name(policy.non_finite_result))
        .json("sampler", sampler_json(options))
        .integer("seed", options.seed)
        .integer("max_trials", options.max_trials)
        .integer("no_improvement_trials", options.no_improvement_trials)
        .boolean("fail_fast", options.fail_fast)
        .text("schedule", options.schedule);
    if (options.schedule != "rolling")
        out.integer("batch_size", options.batch_size ? options.batch_size : options.workers)
            .integer("batch_lag", options.batch_lag);
    return out.text("pruner", options.pruner_name)
        .integer("pruner_eta", options.pruner_eta)
        .json("pruner_rungs", json_list(rungs))
        .text("trials_out", options.trials_out)
        .integer("best_k", options.best_k)
        .text("row_space", row_space_name(options.row_space))
        .integer("pbo_blocks", options.pbo_blocks)
        .str();
}

// The price file, the part of it that is used, and what of that no window takes.
std::string data_json(const WalkPlan& plan, const PlanRequest& chart, const Dataset& prices) {
    return JsonObject()
        .integer("rows", prices.size())
        .integer("first_row_ms", prices.data()[0].timestamp)
        .integer("last_row_ms", prices.data()[prices.size() - 1].timestamp)
        .text("input_timeframe", chart.input_tf)
        .text("chart_timeframe", chart.script_tf)
        .text("chart_timezone", chart.chart_timezone)
        .json("used", part_object(plan.used, prices).str())
        .integer("complete_until_ms", plan.complete_ms)
        .json("unused_before", part_object(plan.before, prices).str())
        .json("unused_after", part_object(plan.after, prices).str())
        .str();
}

// What the trainings and the tests have made, over all windows that were traded.
class WalkProfit {
public:
    void add(const Json& window) {
        if (window.kind == Json::Kind::Null)
            return;
        add_to(training_, window, "training");
        add_to(test_, window, "test");
    }
    std::string str() const { return profit_json(training_, test_); }

private:
    static void add_to(WalkGain& sum, const Json& window, const std::string& part) {
        sum.money += detail::field(window, part).real();
        sum.pct += detail::field(window, part + "_pct").real();
        sum.days += detail::field(window, part + "_days").real();
    }

    WalkGain training_;
    WalkGain test_;
};

// One mode: its folder, and what its finished windows sum up to.
struct ModeRun {
    ModeRun(std::string mode, const std::filesystem::path& parent, const PreparedStudy& study)
        : name(std::move(mode)), folder(parent / name),
          account(parent, study.options.chart_timezone), stability(study.space) {}

    std::filesystem::path window_folder(std::size_t index) const {
        return folder / window_name(index + 1);
    }

    const std::string name;
    const std::filesystem::path folder;
    std::optional<RowFile> curve;
    std::optional<RowFile> trades;

    std::size_t finished = 0;
    bool feasible = false;
    std::map<std::string, std::size_t> by_status;
    // Trials that ended because memory or disk space ran out, and the windows in which one or the
    // test did.
    std::int64_t trials_out_of_room = 0;
    std::size_t windows_out_of_room = 0;
    WalkAccount account;
    WalkStability stability;
    WalkProfit profit;
    std::vector<std::string> windows;  // the finished ones as in test.json, then the planned ones
};

// The whole command. Counting starts at 0 for an index and at 1 in everything that is written.
class WalkForward {
public:
    WalkForward(WalkOptions options, StudyClock::time_point started);
    int run();

private:
    void load_planner();
    void plan_modes();
    void take_over();
    void take_window(ModeRun& mode, const std::string& text);
    bool step(ModeRun& mode, std::size_t index);
    WalkOutcome run_window(ModeRun& mode, std::size_t index);
    void finish_window(ModeRun& mode, std::size_t index, const WalkOutcome& outcome,
                       double seconds);

    const WalkPart& training_of(const ModeRun& mode, std::size_t index) const;
    JsonObject place(const ModeRun& mode, std::size_t index) const;
    bool out_of_wall_time() const;
    void send(const std::string& event, const JsonObject& members) const;

    std::string document();
    std::string write_document();
    bool document_is_due() const;
    void tell_stop() const;
    void publish();
    [[noreturn]] void leave_out_of_time(const std::string& reason);
    [[noreturn]] void leave_broken(const std::exception& error);

    WalkOptions options_;
    StudyClock::time_point started_;
    PreparedStudy study_;
    PlanRequest chart_;
    WalkFolder folder_;
    // The library closes before the folder goes that it lies in.
    std::optional<PrivateFolder> planner_folder_;
    std::optional<WindowPlanHelper> planner_;
    WalkPlan plan_;
    std::optional<WindowRunner> runner_;
    std::deque<ModeRun> modes_;
    // The first window is the same in both modes: what it gave in the one waits here for the other.
    std::optional<WalkOutcome> first_window_;

    std::string request_;
    std::string identity_;
    std::string data_;
    // What the engine has to say of the tests ahead of any figure.
    Json read_first_ = detail::array_json();
    EngineWarnings test_warnings_;
    // When the document was last written, and how long that took.
    StudyClock::time_point written_;
    double writing_seconds_ = 0.0;
    std::string status_ = "running";
    std::string stop_reason_;
    // The window that is not finished, and the failed trial that ended it.
    const ModeRun* open_mode_ = nullptr;
    std::size_t open_index_ = 0;
    std::optional<std::uint64_t> failed_trial_id_;
    std::string failure_ = "null";
};

WalkForward::WalkForward(WalkOptions options, StudyClock::time_point started)
    : options_(std::move(options)), started_(started),
      study_(prepare_study(std::move(options_.study))), chart_(walk_chart(study_.configuration)),
      folder_(options_.folder) {
    // The planner and the folder identity must see the same normalized times.
    auto& request = options_.request;
    if (request.start_ms)
        request.start_ms = normalize_moment_ms("start_ms", *request.start_ms, *study_.dataset,
                                               false, {}, options_.start_iso);
    if (request.end_ms)
        request.end_ms = normalize_moment_ms("end_ms", *request.end_ms, *study_.dataset, true,
                                             study_.options.input_timeframe, options_.end_iso);
    study_.options.only_here.push_back(folder_.lock());
    load_planner();
    const pf_bar_t* const prices = study_.dataset->data();
    const WalkRows rows{study_.dataset->size(),
                        [prices](std::size_t row) { return prices[row].timestamp; }};
    plan_ = plan_walk_windows(options_.request, rows,
                              planned_chart_bars(*planner_, chart_, DatasetView(study_.dataset)));
    WalkExits exits;
    exits.out_of_time = [this](const std::string& reason) { leave_out_of_time(reason); };
    exits.broken = [this](const std::exception& error) { leave_broken(error); };
    runner_.emplace(study_, *planner_, chart_, plan_.windows.front().anchored.first_row,
                    plan_.used.end_row, options_.warmup_bars, options_.train_warmup_bars, started_,
                    std::move(exits));
    request_ = walk_request_json(options_);
    identity_ = identity_json(study_, *planner_);
    data_ = data_json(plan_, chart_, *study_.dataset);
    plan_modes();
    take_over();
}

// The planner's library is copied into a folder that only this user can enter. Where others may
// change the folders above the results, the system's folder for passing files has to do.
void WalkForward::load_planner() {
    const auto library = std::filesystem::absolute(options_.planner);
    const auto load = [&](const std::filesystem::path& parent) {
        planner_folder_.emplace(parent);
        planner_.emplace(
            WindowPlanHelper::load(library, options_.planner_sha256, planner_folder_->path()));
    };
    remove_private_folders(folder_.path());
    try {
        load(folder_.path());
    } catch (const HpoError& error) {
        if (!folder_refused(error))
            throw;
        load(std::filesystem::temp_directory_path());
    }
}

void WalkForward::plan_modes() {
    if (options_.request.mode != WalkMode::Anchored)
        modes_.emplace_back("rolling", folder_.path(), study_);
    if (options_.request.mode != WalkMode::Rolling)
        modes_.emplace_back("anchored", folder_.path(), study_);
    const Dataset& prices = *study_.dataset;
    for (ModeRun& mode : modes_)
        for (std::size_t index = 0; index < plan_.windows.size(); ++index)
            mode.windows.push_back(
                JsonObject()
                    .integer("window", index + 1)
                    .text("mode", mode.name)
                    .text("status", "not_run")
                    .json("training", window_part_json(training_of(mode, index), prices,
                                                       options_.train_warmup_bars))
                    .json("test", window_part_json(plan_.windows[index].test, prices,
                                                   options_.warmup_bars))
                    .str());
}

// Goes on where an earlier command with the same request has stopped, or begins.
void WalkForward::take_over() {
    if (std::filesystem::exists(folder_.document())) {
        const Json there = asked_for(folder_.document());
        for (const char* name : {"request", "identity"}) {
            const std::string& here = std::string_view(name) == "request" ? request_ : identity_;
            const std::string difference =
                first_difference(detail::field(there, name), parse_document(here), name);
            if (!difference.empty())
                usage_error("--output-dir " + options_.folder.string() +
                            " holds another walk-forward: " + difference +
                            "; give another folder");
        }
    } else {
        write_document();
    }
    for (ModeRun& mode : modes_) {
        make_folder(mode.folder);
        mode.curve.emplace(mode.folder / "curve.jsonl");
        mode.trades.emplace(mode.folder / "trades.jsonl");
    }
    // This is the order in which windows run. Behind the first one without a result nothing counts.
    bool finished = true;
    for (std::size_t index = 0; index < plan_.windows.size(); ++index) {
        for (ModeRun& mode : modes_) {
            const auto file = mode.window_folder(index) / "test.json";
            finished = finished && std::filesystem::exists(file);
            if (!finished) {
                remove_window(mode.window_folder(index));
                continue;
            }
            std::string text = detail::read_document(file);
            text.erase(text.find_last_not_of('\n') + 1);
            const Json window = parse_document(text);
            const auto count = [&window](const char* name) {
                return static_cast<std::size_t>(detail::json_integer(detail::field(window, name)));
            };
            mode.curve->read(count("curve_points"),
                             [&mode](const std::string& row) { mode.account.read_point(row); });
            mode.trades->read(count("trades"), [](const std::string&) {});
            take_window(mode, text);
        }
    }
    for (ModeRun& mode : modes_) {
        mode.curve->cut();
        mode.trades->cut();
    }
}

// Counts a finished window, whose points the account has already.
void WalkForward::take_window(ModeRun& mode, const std::string& text) {
    const Json window = parse_document(text);
    const Json& best = detail::field(window, "best_trial");
    const std::string status = detail::field(window, "status").text();
    const std::int64_t lacked_room =
        detail::json_integer(detail::field(window, "trials_out_of_room"));
    mode.windows[mode.finished] = text;
    ++mode.finished;
    ++mode.by_status[status];
    mode.trials_out_of_room += lacked_room;
    mode.windows_out_of_room += lacked_room != 0 || status == "out_of_room" ? 1 : 0;
    if (const Json* warnings = window.find("engine_warnings")) {
        test_warnings_.add_test(*warnings);
        add_read_first(*warnings, read_first_);
    }
    mode.feasible = mode.feasible || best.kind != Json::Kind::Null;
    mode.stability.add(mode.finished, best);
    mode.profit.add(detail::field(window, "profit"));
    mode.account.end_window(window);
}

void WalkForward::tell_stop() const {
    // Each mode has its own test.json, including windows kept from an earlier run.
    std::size_t finished = 0;
    for (const auto& mode : modes_)
        finished += mode.finished;
    const auto total = plan_.windows.size() * modes_.size();
    if (finished == total)
        return;

    std::string line = "Walk-forward stopped";
    if (open_mode_)
        line = "Walk-forward: window " + std::to_string(open_index_ + 1) + " of " +
               std::to_string(plan_.windows.size()) + " (" + open_mode_->name + ") broke off";
    // For an exception the caller prints the error itself once.
    if (stop_reason_ == "trial_failed" && failure_ != "null")
        line += ": the test failed (--fail-fast)";
    else if (!stop_reason_.empty())
        line += ": " + stop_cause(stop_reason_, failed_trial_id_);
    line += ". " + std::to_string(finished) + " of " + std::to_string(total) +
            " window tests finished";
    if (modes_.size() > 1)
        line += " across both modes";
    say(line + ". Run again with the same --output-dir to resume.");
}

int WalkForward::run() {
    bool ended = false;
    try {
        write_document();
        bool going_on = true;
        for (std::size_t index = 0; index < plan_.windows.size(); ++index)
            for (ModeRun& mode : modes_)
                going_on = going_on && (index < mode.finished || step(mode, index));
        status_ = going_on ? "complete" : "incomplete";
        std::string document = write_document();
        ended = true;
        print_document(std::move(document));
    } catch (const std::exception& error) {
        // Where nobody takes the printed document, the one in the folder is still right.
        tell_stop();
        if (ended)
            throw;
        status_ = "incomplete";
        failure_ = error_json(error);
        try {
            write_document();
        } catch (const std::exception&) {
            // The first error is the one to report.
        }
        throw;
    }
    std::size_t out_of_room = 0;
    std::size_t tests = 0;
    for (const ModeRun& mode : modes_) {
        out_of_room += mode.windows_out_of_room;
        if (const auto traded = mode.by_status.find("traded"); traded != mode.by_status.end())
            tests += traded->second;
    }
    for (const auto& words : test_warnings_.sentences(tests, EngineWarnings::Count::tests))
        say(words);
    if (out_of_room != 0)
        say("memory or disk space ran out in " + std::to_string(out_of_room) +
            (out_of_room == 1 ? " window" : " windows") +
            "; trials that ended so are not ranked, and a test that ended so is not traded");
    if (status_ == "incomplete")
        tell_stop();
    if (out_of_room != 0 || (!stop_reason_.empty() && stop_reason_ != "cancelled"))
        return 3;
    const bool feasible = std::any_of(modes_.begin(), modes_.end(),
                                      [](const ModeRun& mode) { return mode.feasible; });
    return feasible ? 0 : 2;
}

// Runs a window. Gives false when the walk-forward ends before the window is finished.
bool WalkForward::step(ModeRun& mode, std::size_t index) {
    const auto begun = StudyClock::now();
    open_mode_ = &mode;
    open_index_ = index;
    if (stop_asked() || out_of_wall_time()) {
        stop_reason_ = stop_asked() ? "cancelled" : "deadline";
        return false;
    }
    send("window_started", place(mode, index));
    const WalkOutcome outcome = run_window(mode, index);
    if (!outcome.stop_reason.empty()) {
        stop_reason_ = outcome.stop_reason;
        failed_trial_id_ = outcome.failed_trial_id;
        failure_ = outcome.failure;
        return false;
    }
    finish_window(mode, index, outcome, seconds_since(begun));
    open_mode_ = nullptr;
    if (document_is_due())
        write_document();
    send("window_finished", place(mode, index).text("status", outcome.status));
    return true;
}

WalkOutcome WalkForward::run_window(ModeRun& mode, std::size_t index) {
    WalkTask task;
    task.training = training_of(mode, index);
    task.test = plan_.windows[index].test;
    task.capital = mode.account.capital();
    task.study_capital = mode.account.start_capital();
    task.folder = mode.window_folder(index);
    remove_window(task.folder);
    make_folder(task.folder);
    if (first_window_) {
        const auto ran = modes_.front().window_folder(index);
        copy_into(ran / "study.json", task.folder);
        copy_into(ran / "trials.jsonl", task.folder);
        WalkOutcome same = std::move(*first_window_);
        first_window_.reset();
        return same;
    }
    if (study_.options.progress_fd >= 0) {
        const std::string members = place(mode, index).str();
        task.progress_fields = members.substr(1, members.size() - 2) + ", ";
    }
    WalkOutcome outcome = runner_->run(task);
    if (index == 0 && &mode != &modes_.back())
        first_window_ = outcome;
    return outcome;
}

// Writes what a window has given. It counts from the moment that its test.json stands.
void WalkForward::finish_window(ModeRun& mode, std::size_t index, const WalkOutcome& outcome,
                                double seconds) {
    study_.verify_unchanged();
    const std::size_t number = index + 1;
    for (const pf_equity_point_t& point : outcome.curve)
        mode.curve->add(curve_row(number, point));
    for (std::size_t row = 0; row < outcome.trades.size(); ++row)
        mode.trades->add(
            trade_row(number, row + 1, outcome.trades[row], outcome.trade_names[row]));
    mode.curve->sync();
    mode.trades->sync();
    const std::string text = JsonObject()
                                 .integer("window", number)
                                 .text("mode", mode.name)
                                 .append(outcome.figures)
                                 .number("seconds", seconds)
                                 .str();
    replace_file(mode.window_folder(index) / "test.json",
                 [&text](std::ostream& file) { file << text << '\n'; });
    for (const pf_equity_point_t& point : outcome.curve)
        mode.account.add_point(point);
    take_window(mode, text);
}

const WalkPart& WalkForward::training_of(const ModeRun& mode, std::size_t index) const {
    const WalkWindow& window = plan_.windows[index];
    return mode.name == "rolling" ? window.rolling : window.anchored;
}

JsonObject WalkForward::place(const ModeRun& mode, std::size_t index) const {
    return JsonObject()
        .integer("window", index + 1)
        .integer("windows", plan_.windows.size())
        .text("mode", mode.name);
}

bool WalkForward::out_of_wall_time() const {
    const double limit = study_.options.max_wall_seconds;
    return limit > 0.0 && seconds_since(started_) >= limit;
}

void WalkForward::send(const std::string& event, const JsonObject& members) const {
    if (study_.options.progress_fd >= 0)
        send_row(study_.options.progress_fd,
                 JsonObject().text("event", event).append(members).str() + "\n",
                 [this] { return stop_asked() || out_of_wall_time(); });
}

std::string WalkForward::document() {
    JsonObject modes;
    std::vector<std::string> summaries;
    std::vector<std::string> profits;
    for (ModeRun& mode : modes_) {
        JsonObject summary;
        mode.account.describe(summary);
        summaries.push_back(summary.str());
        profits.push_back(mode.profit.str());
        JsonObject by_status;
        for (const auto& [status, count] : mode.by_status)
            by_status.integer(status, count);
        modes.json(mode.name, JsonObject()
                                  .integer("windows_finished", mode.finished)
                                  .json("windows_by_status", by_status.str())
                                  .integer("trials_out_of_room", mode.trials_out_of_room)
                                  .json("summary", summaries.back())
                                  .json("profit", profits.back())
                                  .json("stability", mode.stability.str())
                                  .json("windows", json_list(mode.windows))
                                  .str());
    }
    std::string comparison = "null";
    if (modes_.size() == 2)
        comparison = JsonObject()
                         .json("summary", comparison_json(summaries[0], summaries[1]))
                         .json("profit", comparison_json(profits[0], profits[1]))
                         .str();
    std::string stopped_at = "null";
    if (status_ == "incomplete" && open_mode_)
        stopped_at =
            place(*open_mode_, open_index_).integer("trial_id", failed_trial_id_).str();
    JsonObject out;
    out.text("schema", kSchema);
    if (!read_first_.items.empty())
        out.json("read_first", detail::dump_json(read_first_));
    return out.text("status", status_)
        .json("stop_reason", stop_reason_.empty() ? "null" : json_text(stop_reason_))
        .json("stopped_at", stopped_at)
        .json("failure", failure_)
        .json("request", request_)
        .json("identity", identity_)
        .json("data", data_)
        .integer("window_count", plan_.windows.size())
        .json("modes", modes.str())
        .json("comparison", comparison)
        .str();
}

// Brings the document into the folder and gives its text.
std::string WalkForward::write_document() {
    const auto begun = StudyClock::now();
    const std::string text = document() + "\n";
    replace_file(folder_.document(), [&text](std::ostream& file) { file << text; });
    written_ = StudyClock::now();
    writing_seconds_ = seconds_since(begun);
    return text;
}

// With every window the document gets longer, and a finished one counts by its test.json. So behind
// a window it is written only every five seconds, and more seldom where that takes long.
bool WalkForward::document_is_due() const {
    return seconds_since(written_) >= std::max(5.0, 100.0 * writing_seconds_);
}

void WalkForward::publish() { print_document(write_document()); }

// Both ways out run on another thread, while the command's own thread waits for the strategy.
void WalkForward::leave_out_of_time(const std::string& reason) {
    try {
        status_ = "incomplete";
        stop_reason_ = reason;
        publish();
    } catch (const std::exception& error) {
        leave_broken(error);
    }
    tell_stop();
    planner_folder_->remove();
    ::_exit(3);
}

void WalkForward::leave_broken(const std::exception& error) {
    say(error.what());
    tell_stop();
    if (!result_publication_started.load())
        std::cout << detail::failure_document(error, 3);
    std::cout.flush();
    planner_folder_->remove();
    ::_exit(3);
}

}  // namespace

int walk_forward(int argc, char** argv) {
    const auto started = StudyClock::now();
    WalkForward walk(parse_walk_options(argc, argv), started);
    return walk.run();
}

}  // namespace pineforge::hpo::cli
