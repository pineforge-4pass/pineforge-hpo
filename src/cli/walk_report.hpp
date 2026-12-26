#pragma once

#include "failure_json.hpp"
#include "json.hpp"

#include <pineforge/hpo/search_space.hpp>
#include <pineforge/hpo/trial_executor.hpp>

#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace pineforge::hpo::cli {

// Every figure of a report, under the name that an objective uses for it. The return statistics
// are among them where they were asked for.
std::string figures_json(const ReportSnapshot& report, const BacktestConfiguration& backtest);

// What trainings or tests have made: in money, and in percent of the capital that each began with.
struct WalkGain {
    double money = 0.0;
    double pct = 0.0;
    double days = 0.0;
};

// What trainings and their tests have made, also per day, and the share of the trainings' that the
// tests have kept, in percent and in money; null where the trainings made nothing.
std::string profit_json(const WalkGain& training, const WalkGain& test);

// An error under the names of the command's failure document, with its text.
std::string error_json(const std::exception& error);
std::string error_json(const detail::FailureDetails& failure, const std::string& error);

// The first place where two documents differ, in words; empty when there is none. `name` is what
// the documents themselves are called.
std::string first_difference(const detail::Json& there, const detail::Json& here,
                             const std::string& name);

// Two objects of numbers with the same names, one per mode, side by side with their difference.
std::string comparison_json(const std::string& rolling, const std::string& anchored);

// How the best parameters change from window to window, counted as walkforward.py counts it.
class WalkStability {
public:
    explicit WalkStability(const SearchSpace& space);

    // Adds a window with its best trial, null where it has none.
    void add(std::size_t window, const detail::Json& best_trial);
    std::string str() const;

private:
    struct Parameter {
        std::string kind;
        std::vector<std::string> values;
        std::set<std::string> different;
        std::optional<detail::Json> lowest;
        std::optional<detail::Json> highest;
    };

    std::map<std::string, Parameter> parameters_;
    std::vector<std::string> windows_;
    std::vector<std::string> windows_without_selection_;
};

}  // namespace pineforge::hpo::cli
