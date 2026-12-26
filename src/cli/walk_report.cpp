#include "walk_report.hpp"

#include "continuation.hpp"
#include "json_object.hpp"

#include <pineforge/hpo/return_stats.hpp>

#include <limits>

namespace pineforge::hpo::cli {
namespace {

using detail::Json;

constexpr double kNone = std::numeric_limits<double>::quiet_NaN();

constexpr const char* kTradeFigures[] = {
    "num_trades", "num_wins", "num_losses", "num_even", "percent_profitable", "net_profit",
    "net_profit_pct", "gross_profit", "gross_profit_pct", "gross_loss", "gross_loss_pct",
    "profit_factor", "avg_trade", "avg_trade_pct", "avg_win", "avg_win_pct", "avg_loss",
    "avg_loss_pct", "ratio_avg_win_avg_loss", "largest_win", "largest_win_pct", "largest_loss",
    "largest_loss_pct", "commission_paid", "expectancy", "max_consecutive_wins",
    "max_consecutive_losses", "avg_bars_in_trade", "avg_bars_in_wins", "avg_bars_in_losses"};

constexpr const char* kEquityFigures[] = {
    "max_equity_drawdown", "max_equity_drawdown_pct", "max_equity_runup", "max_equity_runup_pct",
    "buy_hold_return", "buy_hold_return_pct", "sharpe_monthly", "sortino_monthly", "sharpe_bar",
    "sortino_bar", "cagr", "calmar", "recovery_factor", "time_in_market_pct", "open_pl"};

constexpr const char* kRunFigures[] = {
    "total_trades", "net_profit", "input_bars_processed", "script_bars_processed",
    "magnifier_sample_ticks_total"};

// A value for an error message: long ones are cut between two letters.
std::string short_text(const Json& value) {
    std::string text = detail::dump_json(value);
    constexpr std::size_t kLongest = 80;
    if (text.size() <= kLongest)
        return text;
    std::size_t end = kLongest;
    while (end != 0 && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
        --end;
    return text.substr(0, end) + "...";
}

std::string kind_name(const Dimension& dimension) {
    switch (dimension_kind(dimension)) {
        case DimensionKind::Integer:
            return "integer";
        case DimensionKind::Real:
            return "real";
        case DimensionKind::Boolean:
            return "boolean";
        case DimensionKind::Categorical:
            break;
    }
    return "categorical";
}

bool smaller(const std::string& kind, const Json& left, const Json& right) {
    return kind == "integer" ? detail::json_integer(left) < detail::json_integer(right)
                             : left.real() < right.real();
}

}  // namespace

std::string figures_json(const ReportSnapshot& report, const BacktestConfiguration& backtest) {
    JsonObject out;
    const auto add = [&](const std::string& name) { out.number(name, report.metric(name)); };
    for (const char* side : {"all", "longs", "shorts"})
        for (const char* name : kTradeFigures)
            add(std::string("metrics.") + side + "." + name);
    for (const char* name : kEquityFigures)
        add(std::string("metrics.equity.") + name);
    for (const char* name : kRunFigures)
        add(std::string("report.") + name);
    for (const ReturnSeries series : {ReturnSeries::Bar, ReturnSeries::Monthly}) {
        if (!(series == ReturnSeries::Bar ? backtest.return_stats_bar
                                          : backtest.return_stats_monthly))
            continue;
        for (std::size_t field = 0; field < kReturnStatisticCount; ++field)
            add(std::string(
                return_stats_metric_name(series, static_cast<ReturnStatistic>(field))));
    }
    return out.str();
}

std::string profit_json(const WalkGain& training, const WalkGain& test) {
    const double training_per_day = training.money / training.days;
    const double test_per_day = test.money / test.days;
    const double training_pct_per_day = training.pct / training.days;
    const double test_pct_per_day = test.pct / test.days;
    const auto share = [](double kept, double made) { return made > 0.0 ? kept / made : kNone; };
    return JsonObject()
        .number("training", training.money)
        .number("training_pct", training.pct)
        .number("training_days", training.days)
        .number("test", test.money)
        .number("test_pct", test.pct)
        .number("test_days", test.days)
        .number("training_per_day", training_per_day)
        .number("test_per_day", test_per_day)
        .number("training_pct_per_day", training_pct_per_day)
        .number("test_pct_per_day", test_pct_per_day)
        .number("test_to_training", share(test_pct_per_day, training_pct_per_day))
        .number("test_to_training_money", share(test_per_day, training_per_day))
        .str();
}

std::string error_json(const std::exception& error) {
    return error_json(detail::exception_failure(error), detail::capped_error(error.what()));
}

std::string error_json(const detail::FailureDetails& failure, const std::string& error) {
    return JsonObject()
        .text("origin", failure.origin)
        .json("code", failure.code ? json_text(*failure.code) : "null")
        .json("args", failure.args.value_or("null"))
        .text("error", error)
        .str();
}

std::string first_difference(const Json& there, const Json& here, const std::string& name) {
    static const Json nothing{};
    if (name == "identity.parameter_order") {
        const auto saved = detail::dump_json(there);
        const auto requested = detail::dump_json(here);
        if (saved == requested)
            return "";
        if (there.kind == Json::Kind::Null)
            return "the saved walk has no parameter order; this run has " + requested;
        return "parameter order is " + saved + " there and " + requested + " here";
    }
    if (there.kind == Json::Kind::Object && here.kind == Json::Kind::Object) {
        for (const auto& [key, value] : here.members) {
            const auto* other = there.find(key);
            auto found = first_difference(other ? *other : nothing, value, name + "." + key);
            if (!found.empty())
                return found;
        }
        for (const auto& [key, value] : there.members)
            if (!here.find(key))
                return first_difference(value, nothing, name + "." + key);
        return "";
    }
    if (there.kind == Json::Kind::Array && here.kind == Json::Kind::Array &&
        there.items.size() == here.items.size()) {
        for (std::size_t index = 0; index < here.items.size(); ++index) {
            auto found = first_difference(there.items[index], here.items[index],
                                          name + "[" + std::to_string(index) + "]");
            if (!found.empty())
                return found;
        }
        return "";
    }
    if (detail::dump_json(there) == detail::dump_json(here))
        return "";
    return name + " is " + short_text(there) + " there and " + short_text(here) + " here";
}

std::string comparison_json(const std::string& rolling, const std::string& anchored) {
    detail::JsonMemberOrder order;
    const Json left = detail::JsonParser(rolling).run(&order);
    const Json right = detail::parse_json(anchored);
    JsonObject out;
    for (const auto* member : order) {
        const Json& one = member->second;
        const Json& other = detail::field(right, member->first);
        const bool numbers = one.kind == Json::Kind::Number && other.kind == Json::Kind::Number;
        out.json(member->first,
                 JsonObject()
                     .json("rolling", detail::dump_json(one))
                     .json("anchored", detail::dump_json(other))
                     .number("rolling_minus_anchored", numbers ? one.real() - other.real() : kNone)
                     .str());
    }
    return out.str();
}

WalkStability::WalkStability(const SearchSpace& space) {
    for (const Dimension& dimension : space.dimensions())
        parameters_[std::string(dimension_name(dimension))].kind = kind_name(dimension);
}

void WalkStability::add(std::size_t window, const Json& best_trial) {
    const bool selected = best_trial.kind != Json::Kind::Null;
    (selected ? windows_ : windows_without_selection_).push_back(std::to_string(window));
    if (!selected)
        return;
    const Json& values = detail::field(best_trial, "parameters");
    for (auto& [name, parameter] : parameters_) {
        const Json& value = detail::field(values, name);
        const std::string text = detail::dump_json(value);
        parameter.values.push_back(text);
        parameter.different.insert(text == "-0" ? "0" : text);
        if (parameter.kind != "integer" && parameter.kind != "real")
            continue;
        if (!parameter.lowest || smaller(parameter.kind, value, *parameter.lowest))
            parameter.lowest = value;
        if (!parameter.highest || smaller(parameter.kind, *parameter.highest, value))
            parameter.highest = value;
    }
}

std::string WalkStability::str() const {
    const auto or_null = [](const std::optional<Json>& value) {
        return value ? detail::dump_json(*value) : std::string("null");
    };
    JsonObject dimensions;
    for (const auto& [name, parameter] : parameters_)
        dimensions.json(name, JsonObject()
                                  .text("kind", parameter.kind)
                                  .json("values", json_list(parameter.values))
                                  .integer("distinct", parameter.different.size())
                                  .json("minimum", or_null(parameter.lowest))
                                  .json("maximum", or_null(parameter.highest))
                                  .str());
    return JsonObject()
        .json("windows", json_list(windows_))
        .json("windows_without_selection", json_list(windows_without_selection_))
        .json("dimensions", dimensions.str())
        .str();
}

}  // namespace pineforge::hpo::cli
