#include "walk_calendar.hpp"

#include <pineforge/hpo/error.hpp>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace pineforge::hpo::cli {
namespace {

constexpr std::int64_t kDayMs = 86'400'000;

// A user may write D for a day; the planner wants the number too.
std::string with_number(const std::string& timeframe) {
    return timeframe == "D" || timeframe == "W" || timeframe == "M" || timeframe == "S"
        ? "1" + timeframe
        : timeframe;
}

std::string or_utc(const std::string& timezone) { return timezone.empty() ? "UTC" : timezone; }

// The trading days the symbol record's numbers list; none when one is missing or out of order,
// as the engine's own report reads them.
std::vector<std::pair<std::int64_t, std::int64_t>> numbered_days(
    const std::map<std::string, double>& numbers) {
    const auto time_of = [&](const std::string& key) -> std::optional<std::int64_t> {
        const auto found = numbers.find(key);
        if (found == numbers.end() || !(std::fabs(found->second) < 9'007'199'254'740'992.0))
            return std::nullopt;
        return std::llround(found->second);
    };
    std::vector<std::pair<std::int64_t, std::int64_t>> days;
    const auto count = time_of("symbol_calendar_days");
    for (std::int64_t day = 0; count && day < *count; ++day) {
        const auto open = time_of("symbol_calendar_open:" + std::to_string(day));
        const auto close = time_of("symbol_calendar_close:" + std::to_string(day));
        if (!open || !close || *open >= *close || (!days.empty() && days.back().second > *open))
            return {};
        days.emplace_back(*open, *close);
    }
    return days;
}

// What a run of this symbol is told of the market's days, so that a plan counts the run's bars.
// A run gets the facts in this order, and the one given last holds. A session calendar stands
// before the record's numbers.
void add_market_days(PlanRequest& chart, const SymbolInfo& symbol) {
    std::map<std::string, double> numbers;
    bool extended = false;
    const auto text = [&](const std::string& name, const std::string& value) {
        if (name == "type")
            chart.symbol_type = value;
        if (name == "session_kind")
            extended = value == "extended";
    };
    for (const SymbolFact& fact : symbol.other_fields) {
        if (const auto* const value = std::get_if<std::string>(&fact.value))
            text(fact.field, *value);
        else
            numbers[fact.field] = std::get<double>(fact.value);
    }
    for (const auto& [name, value] : symbol.strings)
        text(name, value);
    for (const auto& [name, value] : symbol.metadata)
        numbers[name] = value;
    if (extended)
        chart.symbol_type += ";extended";
    chart.holidays = symbol.session_holidays;
    chart.corrections = symbol.session_corrections;
    chart.trading_days =
        symbol.session_calendar.empty() ? numbered_days(numbers) : symbol.session_calendar;
}

const char* status_name(PlanStatus status) {
    switch (status) {
        case PlanStatus::RequestInvalid:
            return "request_invalid";
        case PlanStatus::CalendarUnsupported:
            return "calendar_unsupported";
        case PlanStatus::BoundaryUnaligned:
            return "boundary_unaligned";
        case PlanStatus::FeedRangeInvalid:
            return "feed_range_invalid";
        case PlanStatus::RowsUnordered:
            return "rows_unordered";
        case PlanStatus::Ok:
        case PlanStatus::InternalError:
            break;
    }
    return "internal_error";
}

[[noreturn]] void refuse_chart(const PlanRequest& request, const PlanResult& plan,
                               std::int64_t time_ms) {
    const auto& raw = plan.raw;
    std::string option(std::begin(raw.option),
                       std::find(std::begin(raw.option), std::end(raw.option), '\0'));
    if (option.empty())
        option = "none";
    std::string reason;
    if (option == "timezone")
        reason = "the chart timezone has to be the symbol's own, and the chart has `" +
                 or_utc(request.chart_timezone) + "` where the symbol has `" +
                 or_utc(request.engine_timezone) + "`";
    else if (option == "engine_timezone")
        reason = "the symbol's timezone `" + request.engine_timezone + "` is not known";
    else if (option == "session")
        reason = "the symbol's session `" + request.session + "` can't be read";
    else if (option == "input_tf")
        reason = "`" + request.input_tf + "`, the timeframe of the price file, is not known";
    else if (option == "script_tf")
        reason = "the planner takes no chart of `" + request.script_tf + "` bars";
    else if (option == "timeframes")
        reason = "no `" + request.script_tf + "` chart can be built from a price file of `" +
                 request.input_tf + "` bars";
    else
        reason = "the planner gives no opening time of a `" + request.script_tf +
                 "` chart's bar near " + utc_time_text(time_ms) + " (" +
                 status_name(plan.status()) + ", " + option + ")";
    throw TypedHpoError<std::invalid_argument>(
        "hpo_walkforward_plan_refused",
        {{"status", status_name(plan.status())}, {"option", option}},
        "a walk-forward can't be cut from this chart: " + reason);
}

// A chart of several days counts its bars from the day on which a run's rows start, so a time
// alone doesn't say where its bars open.
bool counts_days(const std::string& timeframe) {
    return !timeframe.empty() && timeframe.back() == 'D' &&
           std::strtoll(timeframe.c_str(), nullptr, 10) > 1;
}

// The longest time from one bar's opening to the next one's, without days off: a day for every
// chart of shorter bars.
std::int64_t longest_bar_ms(const std::string& timeframe) {
    const char unit = timeframe.empty() ? ' ' : timeframe.back();
    const std::int64_t days = unit == 'M' ? 31 : unit == 'W' ? 7 : 0;
    return std::max<std::int64_t>(days * std::strtoll(timeframe.c_str(), nullptr, 10), 1) * kDayMs;
}

class PlannedBars {
public:
    PlannedBars(const WindowPlanHelper& helper, const PlanRequest& chart, const DatasetView& prices)
        : helper_(helper), chart_(chart), prices_(prices) {}

    // The rows have a say in where a bar opens. What trades on a day off counts for the next day,
    // whose bar opens earlier then than the calendar says, and a row can bear the date alone. So the
    // planner sees the rows from two bars and two weekends before the time on.
    std::size_t first_row(std::int64_t time_ms) {
        // Neighbouring windows share their bounds, so most times are asked for more than once.
        const auto known = first_rows_.find(time_ms);
        if (known != first_rows_.end())
            return known->second;
        const std::int64_t bar_ms = longest_bar_ms(chart_.script_tf);
        const std::size_t begin = row_at(time_ms - 2 * bar_ms - 14 * kDayMs);
        std::size_t end = begin;
        std::size_t found = prices_.size();
        // A pause in the file can be longer than any bar.
        for (std::int64_t ahead = bar_ms + 3 * kDayMs;
             found == prices_.size() && end < prices_.size(); ahead *= 4) {
            end = row_at(time_ms + ahead);
            const std::size_t row = begin == end ? end : first_row(time_ms, begin, end);
            if (row < end)
                found = row;
        }
        first_rows_.emplace(time_ms, found);
        return found;
    }

    // A window without rows that ends at the time: if no bar opens then, the planner says that the
    // end lies inside a bar (bound 1) and names the openings before and behind it. It looks at the
    // end first, so what it says about the start, or nothing, means that the end is an opening.
    std::int64_t next_open(std::int64_t time_ms) const {
        PlanRequest request = chart_;
        request.end_ms = time_ms;
        request.start_ms = request.fed_start_ms = time_ms - 1;
        const PlanResult plan = helper_.plan_selected_primary(nullptr, 0, request);
        if (!plan.ok())
            refuse_chart(request, plan, time_ms);
        if (plan.raw.bound != 1)
            return time_ms;
        // Outside the trading hours the bar that is named first can lie ahead already.
        return plan.raw.previous_boundary_ms >= time_ms ? plan.raw.previous_boundary_ms
                                                        : plan.raw.next_boundary_ms;
    }

private:
    // The first row that opens at or after a time.
    std::size_t row_at(std::int64_t time_ms) const {
        const pf_bar_t* const rows = prices_.data();
        return static_cast<std::size_t>(
            std::lower_bound(rows, rows + prices_.size(), time_ms,
                             [](const pf_bar_t& row, std::int64_t time) {
                                 return row.timestamp < time;
                             }) -
            rows);
    }

    // The same as above among the rows from `begin` to `end`; `end` if they have no such bar. A
    // plan without a warm-up leaves out the bars that open before its start.
    std::size_t first_row(std::int64_t time_ms, std::size_t begin, std::size_t end) const {
        const pf_bar_t* const rows = prices_.data();
        PlanRequest request = chart_;
        request.fed_start_ms = std::min(time_ms, rows[begin].timestamp);
        request.start_ms = time_ms;
        request.end_ms = std::max(time_ms, rows[end - 1].timestamp) + 1;
        const PlanResult plan =
            helper_.plan_selected_primary(rows + begin, end - begin, request);
        if (!plan.ok())
            refuse_chart(request, plan, time_ms);
        return begin + static_cast<std::size_t>(plan.raw.trim_index);
    }

    const WindowPlanHelper& helper_;
    const PlanRequest chart_;
    const DatasetView prices_;
    std::map<std::int64_t, std::size_t> first_rows_;
};

}  // namespace

PlanRequest walk_chart(const BacktestConfiguration& backtest) {
    PlanRequest chart;
    chart.input_tf = with_number(backtest.input_timeframe);
    chart.script_tf = backtest.script_timeframe.empty() ? chart.input_tf
                                                        : with_number(backtest.script_timeframe);
    chart.chart_timezone = backtest.chart_timezone;
    if (backtest.symbol_info) {
        chart.engine_timezone = backtest.symbol_info->timezone;
        chart.session = backtest.symbol_info->session;
        add_market_days(chart, *backtest.symbol_info);
    }
    if (backtest.aux_security_feed) {
        chart.security_rows = backtest.aux_security_feed->data();
        chart.security_row_count = backtest.aux_security_feed->size();
    }
    return chart;
}

ChartBars planned_chart_bars(const WindowPlanHelper& helper, const PlanRequest& chart,
                             const DatasetView& prices) {
    if (counts_days(chart.script_tf))
        throw TypedHpoError<std::invalid_argument>(
            "hpo_walkforward_plan_refused",
            {{"status", "calendar_unsupported"}, {"option", "script_tf"}},
            "a walk-forward can't be cut from this chart: the bars of a `" + chart.script_tf +
                "` chart have no opening times of their own, as they are counted from the day on "
                "which the rows start");
    const auto bars = std::make_shared<PlannedBars>(helper, chart, prices);
    return {[bars](std::int64_t time_ms) { return bars->first_row(time_ms); },
            [bars](std::int64_t time_ms) { return bars->next_open(time_ms); }};
}

}  // namespace pineforge::hpo::cli
