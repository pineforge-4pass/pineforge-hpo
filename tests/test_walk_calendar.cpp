// Which rows make a chart's bars (planned_chart_bars): asked from an invented planner, and from the
// engine's own one when PFH_WINDOW_PLAN_LIB names its library.
#include "walk_calendar.hpp"

#include <pineforge/hpo/error.hpp>

#include "../src/core/sha256.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include <unistd.h>

namespace pineforge::hpo::detail {

struct WindowPlanTestAccess {
    using PlanFn = decltype(&::pf_plan_selected_primary_v1);

    // A plan asked with the market's days goes to the same stand-in, which knows no days. Only the
    // type that came with them is kept.
    static inline PlanFn stand_in = nullptr;
    static inline std::string type_with_days = "none asked";
    static int with_days(const pf_selected_plan_request_v1* request,
                         const pf_selected_plan_days_v1* days, const pf_bar_t* rows,
                         std::uint64_t count, pf_selected_plan_result_v1* out) {
        type_with_days = days->symbol_type;
        return stand_in(request, rows, count, out);
    }

    static WindowPlanHelper answering(PlanFn plan) {
        WindowPlanHelper helper;
        stand_in = plan;
        helper.plan_ = plan;
        helper.days_plan_ = with_days;
        helper.version_ = 1;
        return helper;
    }
};

}  // namespace pineforge::hpo::detail

namespace {

using namespace pineforge::hpo;
using cli::ChartBars;
using cli::planned_chart_bars;
using cli::utc_time_text;
using cli::walk_chart;
using Request = pf_selected_plan_request_v1;
using Result = pf_selected_plan_result_v1;

constexpr std::int64_t kHour = 3600000;
constexpr std::int64_t kDay = 24 * kHour;

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

std::int64_t utc(int year, int month, int day, int hour = 0, int minute = 0) {
    std::tm time{};
    time.tm_year = year - 1900;
    time.tm_mon = month - 1;
    time.tm_mday = day;
    time.tm_hour = hour;
    time.tm_min = minute;
    return static_cast<std::int64_t>(::timegm(&time)) * 1000;
}

// Rows at these times. Their prices play no part.
DatasetView rows_at(const std::vector<std::int64_t>& times) {
    std::vector<pf_bar_t> rows;
    for (const std::int64_t time : times)
        rows.push_back({1.0, 1.0, 1.0, 1.0, 1.0, time});
    return DatasetView(std::make_shared<const Dataset>(std::move(rows)));
}

void same_open(const std::string& name, const ChartBars& bars, std::int64_t time,
               std::int64_t expected) {
    const std::int64_t open = bars.next_open(time);
    require(open == expected, name + ": from " + utc_time_text(time) + " on the next open is " +
                                  utc_time_text(open) + ", expected " + utc_time_text(expected));
}

// The bar that opens at or after `time` begins with the row of the time `expected`.
void same_row(const std::string& name, const ChartBars& bars, const DatasetView& rows,
              std::int64_t time, std::int64_t expected) {
    const std::size_t row = bars.first_row(time);
    const auto text = [&] {
        return row < rows.size() ? utc_time_text(rows.data()[row].timestamp) : "no row";
    };
    require(row < rows.size() && rows.data()[row].timestamp == expected,
            name + ": from " + utc_time_text(time) + " on the first row is " + text() +
                ", expected " + utc_time_text(expected));
}

// The invented chart has two bars a day, from 09:00 to 13:00 and from 13:00 to 17:00, Monday to
// Friday.
std::int64_t next_open(std::int64_t time) {
    for (std::int64_t day = time / kDay;; ++day) {
        const std::int64_t weekday = (day + 4) % 7;  // Sunday is 0, and 1970-01-01 was a Thursday
        for (const std::int64_t hour : {9, 13})
            if (weekday != 0 && weekday != 6 && day * kDay + hour * kHour >= time)
                return day * kDay + hour * kHour;
    }
}

int questions = 0;

void answer(Result* out, std::int32_t status, const std::string& option, std::int32_t bound = -1) {
    out->status = status;
    out->bound = bound;
    std::copy(option.begin(), option.end(), out->option);
}

// Answers as the engine does. Of a window without a warm-up it leaves out the rows of the bars that
// open before its start. About a window without rows it looks at the end first, and in closed hours
// the two openings that it names both lie ahead.
int two_bars_a_day(const Request* request, const pf_bar_t* rows, std::uint64_t count,
                   Result* out) {
    ++questions;
    if (count != 0) {
        const std::int64_t open = next_open(request->start_ms);
        while (out->trim_index < count && rows[out->trim_index].timestamp < open)
            ++out->trim_index;
        const bool in_order = request->fed_start_ms <= request->start_ms &&
            request->fed_start_ms <= rows[0].timestamp &&
            request->start_ms < request->end_ms &&
            rows[count - 1].timestamp < request->end_ms && request->preroll_bars == 0;
        answer(out, in_order ? 0 : 1, in_order ? "" : "fed_start_ms");
        return 0;
    }
    const std::int64_t end = request->end_ms;
    if (next_open(end) == end) {
        answer(out, 0, "fed_start_ms", 2);
        return 0;
    }
    answer(out, 0, "end_ms", 1);
    const std::int64_t bar = next_open(end - 4 * kHour + 1);
    out->previous_boundary_ms = bar < end ? bar : next_open(end);
    out->next_boundary_ms = next_open(out->previous_boundary_ms + 1);
    return 0;
}

void openings() {
    const auto planner = detail::WindowPlanTestAccess::answering(two_bars_a_day);
    const ChartBars bars = planned_chart_bars(planner, PlanRequest{}, rows_at({}));
    same_open("an opening time", bars, utc(2024, 1, 8, 9), utc(2024, 1, 8, 9));
    same_open("inside a bar", bars, utc(2024, 1, 8, 10, 30), utc(2024, 1, 8, 13));
    same_open("a night", bars, utc(2024, 1, 8, 18), utc(2024, 1, 9, 9));
    same_open("a weekend", bars, utc(2024, 1, 12, 17), utc(2024, 1, 15, 9));
}

// Hourly rows of the invented chart over January and July, with half a year without rows between.
void first_rows() {
    std::vector<std::int64_t> times;
    for (const int month : {1, 7})
        for (std::int64_t time = next_open(utc(2024, month, 1)); time < utc(2024, month, 31);
             time = next_open(time + 1))
            for (int hour = 0; hour < 4; ++hour)
                times.push_back(time + hour * kHour);
    const DatasetView rows = rows_at(times);
    const auto planner = detail::WindowPlanTestAccess::answering(two_bars_a_day);
    const ChartBars bars = planned_chart_bars(planner, PlanRequest{}, rows);
    same_row("before the file", bars, rows, utc(2020, 1, 1), utc(2024, 1, 1, 9));
    same_row("an opening time", bars, rows, utc(2024, 1, 8, 13), utc(2024, 1, 8, 13));
    same_row("inside a bar", bars, rows, utc(2024, 1, 8, 10), utc(2024, 1, 8, 13));
    same_row("a weekend", bars, rows, utc(2024, 1, 13), utc(2024, 1, 15, 9));
    same_row("months without a row", bars, rows, utc(2024, 2, 10), utc(2024, 7, 1, 9));
    require(bars.first_row(utc(2024, 7, 31)) == rows.size() &&
                bars.first_row(utc(2030, 1, 1)) == rows.size(),
            "a bar behind the file has a row");
    const int before = questions;
    same_row("a weekend again", bars, rows, utc(2024, 1, 13), utc(2024, 1, 15, 9));
    require(questions == before, "a time that was asked for before went to the planner again");
}

std::int32_t refused_status = 0;
std::string refused_option;

int refusing(const Request*, const pf_bar_t*, std::uint64_t, Result* out) {
    answer(out, refused_status, refused_option);
    return 0;
}

std::string argument(const HpoError& error, const std::string& name) {
    const auto found = error.args().find(name);
    const auto* const text = found == error.args().end()
        ? nullptr
        : std::get_if<std::string>(&found->second.value());
    return text ? *text : "";
}

void refused(const std::string& status, const std::string& option, const std::string& reason) {
    PlanRequest chart;
    chart.input_tf = "7";
    chart.script_tf = "1D";
    chart.chart_timezone = "Etc/GMT-8";
    chart.engine_timezone = "Atlantis";
    chart.session = "nine to five";
    const auto planner = detail::WindowPlanTestAccess::answering(refusing);
    const ChartBars bars = planned_chart_bars(planner, chart, rows_at({utc(2024, 1, 9)}));
    // The end of the file is asked for without rows, and every boundary with them.
    for (const bool with_rows : {false, true}) {
        try {
            if (with_rows)
                bars.first_row(utc(2024, 1, 8, 10));
            else
                bars.next_open(utc(2024, 1, 8, 10));
        } catch (const HpoError& error) {
            require(error.code() == "hpo_walkforward_plan_refused" &&
                        argument(error, "status") == status && argument(error, "option") == option,
                    option + ": refused as " + error.code() + " " + argument(error, "status") +
                        " " + argument(error, "option"));
            const std::string expected = "a walk-forward can't be cut from this chart: " + reason;
            require(error.what() == expected, option + ": the refusal says " + error.what());
            continue;
        }
        throw std::runtime_error(option + ": the chart is not refused");
    }
}

void refusals() {
    const struct {
        std::int32_t status;
        const char* name;
        const char* option;
        const char* reason;
    } cases[] = {
        {1, "request_invalid", "script_tf", "the planner takes no chart of `1D` bars"},
        {1, "request_invalid", "input_tf",
         "`7`, the timeframe of the price file, is not known"},
        {2, "calendar_unsupported", "timeframes",
         "no `1D` chart can be built from a price file of `7` bars"},
        {2, "calendar_unsupported", "engine_timezone",
         "the symbol's timezone `Atlantis` is not known"},
        {2, "calendar_unsupported", "session",
         "the symbol's session `nine to five` can't be read"},
        {6, "internal_error", "calendar",
         "the planner gives no opening time of a `1D` chart's bar near 2024-01-08T10:00:00Z "
         "(internal_error, calendar)"},
    };
    for (const auto& row : cases) {
        refused_status = row.status;
        refused_option = row.option;
        refused(row.name, row.option, row.reason);
    }
    // The bars of a chart of several days are counted from where a run's rows start.
    PlanRequest several;
    several.input_tf = "60";
    several.script_tf = "3D";
    several.chart_timezone = "UTC";
    try {
        const auto planner = detail::WindowPlanTestAccess::answering(two_bars_a_day);
        planned_chart_bars(planner, several, rows_at({}));
        throw std::runtime_error("a chart of several days is not refused");
    } catch (const HpoError& error) {
        require(error.code() == "hpo_walkforward_plan_refused" &&
                    argument(error, "status") == "calendar_unsupported" &&
                    argument(error, "option") == "script_tf" &&
                    error.what() == std::string("a walk-forward can't be cut from this chart: the "
                                                "bars of a `3D` chart have no opening times of "
                                                "their own, as they are counted from the day on "
                                                "which the rows start"),
                std::string("a chart of several days: ") + error.what());
    }
}

BacktestConfiguration chart(const std::string& input, const std::string& script,
                            const std::string& session = "", const std::string& zone = "Etc/UTC") {
    BacktestConfiguration backtest;
    backtest.input_timeframe = input;
    backtest.script_timeframe = script;
    backtest.chart_timezone = "UTC";
    if (!session.empty()) {
        SymbolInfo symbol;
        symbol.timezone = zone;
        symbol.session = session;
        backtest.symbol_info = symbol;
    }
    return backtest;
}

void requests() {
    const PlanRequest plain = walk_chart(chart("D", "W"));
    require(plain.input_tf == "1D" && plain.script_tf == "1W" && plain.chart_timezone == "UTC" &&
                plain.engine_timezone.empty() && plain.session.empty(),
            "a chart without a symbol");
    const PlanRequest symbol = walk_chart(chart("60", "", "0930-1600"));
    require(symbol.input_tf == "60" && symbol.script_tf == "60" &&
                symbol.engine_timezone == "Etc/UTC" && symbol.session == "0930-1600",
            "a chart with its symbol");
}

// A run gets the numbers and texts that stand directly in the symbol's record first and those of
// its lists after them, and so does a plan.
void facts_of_the_symbol() {
    BacktestConfiguration backtest = chart("1D", "1M", "0930-1600");
    SymbolInfo& symbol = *backtest.symbol_info;
    symbol.other_fields = {{"type", std::string("stock")}, {"symbol_calendar_days", 1.0},
                           {"symbol_calendar_open:0", 1000.0}, {"symbol_calendar_close:0", 2000.0}};
    using Days = std::vector<std::pair<std::int64_t, std::int64_t>>;
    PlanRequest plan = walk_chart(backtest);
    require(plan.symbol_type == "stock", "a type in the record: " + plan.symbol_type);
    require(plan.trading_days == Days{{1000, 2000}}, "trading days in the record");

    symbol.strings = {{"session_kind", "extended"}, {"type", "fund"}};
    symbol.metadata = {{"symbol_calendar_close:0", 3000.0}};
    plan = walk_chart(backtest);
    require(plan.symbol_type == "fund;extended", "an extended session: " + plan.symbol_type);
    require(plan.trading_days == Days{{1000, 3000}}, "the number given last");
    symbol.strings = {{"session_kind", "extended"}, {"session_kind", "regular"}};
    require(walk_chart(backtest).symbol_type == "stock", "a regular session");

    symbol.session_calendar = {{5000, 6000}};
    require(walk_chart(backtest).trading_days == Days{{5000, 6000}}, "a session calendar");
}

// An extended session changes a plan even where the market lists no day.
void session_kind_reaches_the_planner() {
    std::string& told = detail::WindowPlanTestAccess::type_with_days;
    told = "none asked";
    const auto planner = detail::WindowPlanTestAccess::answering(two_bars_a_day);
    BacktestConfiguration backtest = chart("60", "240", "0930-1600");
    backtest.symbol_info->strings = {{"type", "stock"}, {"session_kind", "regular"}};
    planned_chart_bars(planner, walk_chart(backtest), rows_at({})).next_open(utc(2024, 1, 8));
    require(told == "none asked", "a regular session is told as " + told);
    backtest.symbol_info->strings.back().second = "extended";
    planned_chart_bars(planner, walk_chart(backtest), rows_at({})).next_open(utc(2024, 1, 8));
    require(told == "stock;extended", "an extended session is told as " + told);
}

// 2024-01-01 was a Monday.
void engine_openings(const WindowPlanHelper& planner) {
    const auto bars = [&](const BacktestConfiguration& backtest) {
        return planned_chart_bars(planner, walk_chart(backtest), rows_at({}));
    };
    same_open("4 hours", bars(chart("60", "240")), utc(2024, 1, 3, 1), utc(2024, 1, 3, 4));
    same_open("a day", bars(chart("60", "D")), utc(2024, 1, 3, 1), utc(2024, 1, 4));
    same_open("a week", bars(chart("60", "W")), utc(2024, 1, 3), utc(2024, 1, 8));
    same_open("a month", bars(chart("60", "M")), utc(2024, 1, 3), utc(2024, 2, 1));
    const ChartBars session = bars(chart("5", "60", "0930-1600:23456"));
    same_open("a session's bar", session, utc(2024, 1, 5, 11), utc(2024, 1, 5, 11, 30));
    // The engine's calendar goes on counting a session's bars through closed hours until the next
    // trading day begins, so after Friday's close comes an opening half an hour later.
    same_open("a session's weekend", session, utc(2024, 1, 5, 16), utc(2024, 1, 5, 16, 30));
}

// The rows of the open hours between two days. `open` gets an hour in the market's own clock, which
// is `offset` hours behind UTC, and the week day of its date with Sunday as 0.
template <class Open>
std::vector<std::int64_t> open_hours(std::int64_t first, std::int64_t end, int offset,
                                     const Open& open) {
    std::vector<std::int64_t> times;
    for (std::int64_t time = first; time < end; time += kHour) {
        const std::int64_t local = time - offset * kHour;
        if (open(local, static_cast<int>(local / kHour % 24),
                 static_cast<int>((local / kDay + 4) % 7)))
            times.push_back(time);
    }
    return times;
}

void engine_first_rows(const WindowPlanHelper& planner) {
    const auto bars = [&](const BacktestConfiguration& backtest, const DatasetView& rows) {
        return planned_chart_bars(planner, walk_chart(backtest), rows);
    };
    // Hours from 9 to 17 on week days. A bar that the time cuts is not the first one from then on.
    const DatasetView office = rows_at(open_hours(
        utc(2024, 1, 1), utc(2024, 4, 1), 0, [](std::int64_t, int hour, int weekday) {
            return weekday != 0 && weekday != 6 && hour >= 9 && hour < 17;
        }));
    const char* const nine_to_five = "0900-1700:23456";
    same_row("4 hours", bars(chart("60", "240", nine_to_five), office), office,
             utc(2024, 2, 1, 10), utc(2024, 2, 1, 13));
    same_row("a day", bars(chart("60", "D", nine_to_five), office), office, utc(2024, 2, 1),
             utc(2024, 2, 1, 9));
    same_row("a day's afternoon", bars(chart("60", "D", nine_to_five), office), office,
             utc(2024, 2, 1, 14), utc(2024, 2, 2, 9));
    same_row("a week", bars(chart("60", "W", nine_to_five), office), office, utc(2024, 2, 1),
             utc(2024, 2, 5, 9));
    same_row("a month", bars(chart("60", "M", nine_to_five), office), office, utc(2024, 2, 1),
             utc(2024, 2, 1, 9));
    same_row("a month after its first day", bars(chart("60", "M", nine_to_five), office), office,
             utc(2024, 2, 2), utc(2024, 3, 1, 9));

    // Futures in Chicago, open from 17:00 to 16:00. On Labor Day, 2 September 2024, they trade from
    // Sunday 17:00 to Monday 12:00, and that counts for Tuesday.
    const DatasetView futures = rows_at(open_hours(
        utc(2024, 7, 1), utc(2024, 10, 1), 5, [](std::int64_t local, int hour, int weekday) {
            const bool labor_day =
                local >= utc(2024, 9, 2, 12) && local < utc(2024, 9, 2, 17);
            return weekday != 6 && hour != 16 && (weekday != 5 || hour < 16) &&
                   (weekday != 0 || hour >= 17) && !labor_day;
        }));
    BacktestConfiguration labor = chart("60", "D", "1700-1600", "America/Chicago");
    labor.symbol_info->strings = {{"type", "futures"}};
    labor.symbol_info->session_holidays = {20240902};
    const std::int64_t sunday = utc(2024, 9, 1, 22);
    same_row("the day behind a holiday", bars(labor, futures), futures, sunday, sunday);
    same_row("a holiday that trades", bars(labor, futures), futures, utc(2024, 9, 2, 5),
             utc(2024, 9, 3, 22));

    // Taiwanese futures, from 15:00 to 5:00 and from 8:45 to 13:45. New Year's Day is off, and
    // nobody lists it. So the night of 29 December counts for 2 January. Rows from the new year on
    // alone don't show that: the 2nd would open at 8:45 on them.
    std::vector<std::int64_t> nights;
    for (std::int64_t day = utc(2023, 11, 30, 16); day < utc(2024, 1, 31); day += kDay) {
        const std::int64_t local = day + 8 * kHour;
        const std::int64_t weekday = (local / kDay + 4) % 7;
        if (weekday == 0 || weekday == 6 || local == utc(2024, 1, 1))
            continue;
        for (int row = 0; row < 5; ++row)
            nights.push_back(day + 8 * kHour + 45 * kHour / 60 + row * kHour);
        for (int row = 0; row < 14; ++row)
            nights.push_back(day + (15 + row) * kHour);
    }
    const DatasetView taipei = rows_at(nights);
    BacktestConfiguration unlisted =
        chart("60", "D", "1500-0500,0845-1345", "Asia/Taipei");
    unlisted.symbol_info->strings = {{"type", "futures"}};
    same_row("the day behind an unlisted one", bars(unlisted, taipei), taipei,
             utc(2023, 12, 31, 16), utc(2024, 1, 2, 7));

    // Days that bear the date alone, of a market that opens at 9:30 in New York.
    std::vector<std::int64_t> midnights;
    for (std::int64_t day = utc(2024, 1, 1, 5); day < utc(2024, 3, 9); day += kDay)
        if ((day / kDay + 4) % 7 != 0 && (day / kDay + 4) % 7 != 6)
            midnights.push_back(day);
    const DatasetView dates = rows_at(midnights);
    for (const char* const script : {"1D", "1M"})
        same_row(std::string("dates on a chart of ") + script,
                 bars(chart("1D", script, "0930-1600", "America/New_York"), dates), dates,
                 utc(2024, 2, 1, 5), utc(2024, 2, 1, 5));
}

std::string read_bytes(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

}  // namespace

int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: test_walk_calendar RUN_DIRECTORY");
        openings();
        first_rows();
        refusals();
        requests();
        facts_of_the_symbol();
        session_kind_reaches_the_planner();

        const char* const library = std::getenv("PFH_WINDOW_PLAN_LIB");
        const char* const needed = std::getenv("PFH_REQUIRE_WINDOW_PLAN");
        if (!library || !std::filesystem::is_regular_file(library)) {
            std::cout << "engine's planner UNAVAILABLE: PFH_WINDOW_PLAN_LIB is unset or missing\n";
            require(!needed || std::string(needed) != "1",
                    "PFH_REQUIRE_WINDOW_PLAN=1 needs the engine's planner");
            return 0;
        }
        std::filesystem::create_directories(argv[1]);
        std::string folder = std::filesystem::absolute(argv[1]) / "planner-XXXXXX";
        require(::mkdtemp(folder.data()) != nullptr, "cannot make " + folder);
        const auto planner =
            WindowPlanHelper::load(library, detail::sha256(read_bytes(library)), folder);
        engine_openings(planner);
        engine_first_rows(planner);
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "the rows of a chart's bars are those that the planner names\n";
    return 0;
}
