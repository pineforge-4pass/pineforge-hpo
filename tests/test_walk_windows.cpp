// The windows of a walk-forward (plan_walk_windows), cut from made-up opening times without a
// strategy and without the engine. Every expected date is written out by hand.
#include "walk_windows.hpp"

#include <pineforge/hpo/error.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <exception>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace pineforge::hpo::cli;

constexpr std::int64_t kMinute = 60000;
constexpr std::int64_t kHour = 60 * kMinute;
constexpr std::int64_t kDay = 24 * kHour;

// New York's clock since 2007: summer time from the second Sunday of March, 02:00, to the first
// Sunday of November, 02:00.
const char* const kNewYork = "EST5EDT,M3.2.0,M11.1.0";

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

// Opening times from `first` on, all before `end`.
std::vector<std::int64_t> every(std::int64_t step, std::int64_t first, std::int64_t end) {
    std::vector<std::int64_t> times;
    for (std::int64_t time = first; time < end; time += step)
        times.push_back(time);
    return times;
}

// The first opening time of a chart bar at or after a time.
using NextOpen = std::function<std::int64_t(std::int64_t)>;

// A chart whose bars follow each other without a break from 1970 on.
NextOpen bars_of(std::int64_t size) {
    return [size](std::int64_t time) {
        const std::int64_t past = (time % size + size) % size;
        return past == 0 ? time : time + size - past;
    };
}

// Hour bars of a session from 09:30 to 16:00 UTC, Monday to Friday.
std::int64_t next_session_open(std::int64_t time) {
    for (std::int64_t day = time / kDay;; ++day) {
        const std::int64_t weekday = (day + 4) % 7;  // Sunday is 0, and 1970-01-01 was a Thursday
        if (weekday == 0 || weekday == 6)
            continue;
        for (int bar = 0; bar < 7; ++bar) {
            const std::int64_t open = day * kDay + 9 * kHour + 30 * kMinute + bar * kHour;
            if (open >= time)
                return open;
        }
    }
}

struct Lengths {
    const char* train;
    const char* test;
    const char* step = nullptr;  // as long as the test
    const char* gap = "0d";
};

WalkRequest request_of(const Lengths& lengths, const std::string& timezone = "UTC",
                       WalkMode mode = WalkMode::Rolling) {
    WalkRequest request;
    request.mode = mode;
    request.train = parse_walk_length(lengths.train, "--wf-train");
    request.test = parse_walk_length(lengths.test, "--wf-test");
    request.step = lengths.step ? parse_walk_length(lengths.step, "--wf-step") : request.test;
    request.gap = parse_walk_length(lengths.gap, "--wf-gap", true);
    request.timezone = timezone;
    return request;
}

WalkPlan cut(const WalkRequest& request, const std::vector<std::int64_t>& times,
             const NextOpen& next_open) {
    WalkRows rows;
    rows.count = times.size();
    rows.time_ms = [&times](std::size_t row) { return times.at(row); };
    ChartBars bars;
    bars.first_row = [&](std::int64_t time) {
        const auto row = std::lower_bound(times.begin(), times.end(), next_open(time));
        return static_cast<std::size_t>(row - times.begin());
    };
    bars.next_open = next_open;
    return plan_walk_windows(request, rows, bars);
}

void same_part(const std::string& name, const WalkPart& part, std::int64_t start,
               std::int64_t end, std::size_t rows) {
    require(part.start_ms == start && part.end_ms == end,
            name + ": from " + utc_time_text(part.start_ms) + " to " + utc_time_text(part.end_ms) +
                ", expected " + utc_time_text(start) + " to " + utc_time_text(end));
    require(part.rows() == rows, name + ": " + std::to_string(part.rows()) + " rows, expected " +
                                     std::to_string(rows));
}

void same_count(const std::string& name, const WalkPlan& plan, std::size_t windows) {
    require(plan.windows.size() == windows, name + ": " + std::to_string(plan.windows.size()) +
                                                " windows, expected " + std::to_string(windows));
}

// The call is refused with the usage code and one sentence that has every given piece.
void refused(const std::string& name, const std::function<void()>& call,
             const std::vector<std::string>& pieces) {
    try {
        call();
    } catch (const pineforge::hpo::HpoError& error) {
        const std::string message = error.what();
        require(error.code() == "hpo_cli_usage", name + ": code " + error.code());
        require(message.find('\n') == std::string::npos, name + ": more than one line");
        for (const std::string& piece : pieces)
            require(message.find(piece) != std::string::npos,
                    name + ": `" + piece + "` is missing in: " + message);
        return;
    }
    throw std::runtime_error(name + ": not refused");
}

void lengths() {
    for (const char* text : {"12mo", "8w", "90d", "5000bars", "1d", "999999999bars"})
        require(walk_length_text(parse_walk_length(text, "--wf-train")) == text,
                std::string(text) + " is not read as it is written");
    require(parse_walk_length("8w", "--wf-train").count == 8 &&
                parse_walk_length("8w", "--wf-train").unit == WalkLength::Unit::Weeks,
            "8w is not eight weeks");
    require(parse_walk_length("0bars", "--wf-gap", true).count == 0, "a gap of zero is refused");
    for (const char* text : {"", "12", "mo", "12 mo", "12MO", "12m", "-1d", "+1d", "1.5d", "0d",
                             "1000000000d", "1dd", "1d "})
        refused(std::string("length `") + text + "`",
                [text] { parse_walk_length(text, "--wf-test"); },
                {"--wf-test", std::string("`") + text + "`"});
}

// Every sum is counted from the start, so the short month in between leaves no trace.
void month_ends() {
    const std::vector<std::int64_t> ends = {
        utc(2023, 1, 31),  utc(2023, 2, 28),  utc(2023, 3, 31),  utc(2023, 4, 30),
        utc(2023, 5, 31),  utc(2023, 6, 30),  utc(2023, 7, 31),  utc(2023, 8, 31),
        utc(2023, 9, 30),  utc(2023, 10, 31), utc(2023, 11, 30), utc(2023, 12, 31),
        utc(2024, 1, 31),  utc(2024, 2, 29),  utc(2024, 3, 31)};
    const WalkPlan plan = cut(request_of({"1mo", "1mo"}),
                              every(kDay, ends.front(), utc(2024, 4, 1)), bars_of(kDay));
    same_count("month ends", plan, 13);
    for (std::size_t index = 0; index < plan.windows.size(); ++index) {
        const std::string name = "month ends, window " + std::to_string(index + 1);
        const auto days = [&ends](std::size_t from) {
            return static_cast<std::size_t>((ends[from + 1] - ends[from]) / kDay);
        };
        same_part(name + ", training", plan.windows[index].rolling, ends[index], ends[index + 1],
                  days(index));
        same_part(name + ", test", plan.windows[index].test, ends[index + 1], ends[index + 2],
                  days(index + 1));
    }
    same_part("month ends, rest", plan.after, utc(2024, 3, 31), utc(2024, 4, 1), 1);
}

void leap_days() {
    // Years from a leap day end on 28 February until the next leap year.
    const WalkPlan years = cut(request_of({"12mo", "12mo"}),
                               every(kDay, utc(2024, 2, 29), utc(2028, 3, 2)), bars_of(kDay));
    same_count("years from a leap day", years, 3);
    same_part("the first test year", years.windows[0].test, utc(2025, 2, 28), utc(2026, 2, 28),
              365);
    same_part("the last test year", years.windows[2].test, utc(2027, 2, 28), utc(2028, 2, 29),
              366);
    // Sixty days from New Year end one day earlier in a leap year.
    for (const auto& [year, end] : {std::pair<int, std::int64_t>{2023, utc(2023, 3, 2)},
                                    std::pair<int, std::int64_t>{2024, utc(2024, 3, 1)}}) {
        const WalkPlan days = cut(request_of({"60d", "1w"}),
                                  every(kDay, utc(year, 1, 1), utc(year, 4, 1)), bars_of(kDay));
        same_part("sixty days of " + std::to_string(year), days.windows[0].rolling,
                  utc(year, 1, 1), end, 60);
    }
}

// Months and days keep the time of day that the chart's clock shows.
void summer_time() {
    const WalkPlan month = cut(request_of({"1mo", "1mo"}, kNewYork),
                               every(kHour, utc(2024, 3, 1, 5), utc(2024, 5, 1, 4)),
                               bars_of(kHour));
    same_count("months over the change", month, 1);
    same_part("March, with an hour less", month.windows[0].rolling, utc(2024, 3, 1, 5),
              utc(2024, 4, 1, 4), 31 * 24 - 1);
    same_part("April", month.windows[0].test, utc(2024, 4, 1, 4), utc(2024, 5, 1, 4), 30 * 24);

    // 02:30 is left out on 10 March: the day begins with the change, at 07:00 UTC.
    const WalkPlan left_out = cut(request_of({"1d", "1d"}, kNewYork),
                                  every(30 * kMinute, utc(2024, 3, 9, 7, 30), utc(2024, 3, 12, 7)),
                                  bars_of(kMinute));
    same_count("an hour left out", left_out, 2);
    same_part("the day before the change", left_out.windows[0].rolling, utc(2024, 3, 9, 7, 30),
              utc(2024, 3, 10, 7), 47);
    same_part("the day of the change", left_out.windows[0].test, utc(2024, 3, 10, 7),
              utc(2024, 3, 11, 6, 30), 47);
    same_part("the day after the change", left_out.windows[1].test, utc(2024, 3, 11, 6, 30),
              utc(2024, 3, 12, 6, 30), 48);

    // 01:30 comes twice on 3 November: the first one counts, at 05:30 UTC.
    const std::vector<std::int64_t> autumn =
        every(30 * kMinute, utc(2024, 11, 2, 5, 30), utc(2024, 11, 5, 7));
    const WalkPlan twice = cut(request_of({"1d", "1d"}, kNewYork), autumn, bars_of(kMinute));
    same_count("an hour twice", twice, 2);
    same_part("the day with the hour twice", twice.windows[0].test, utc(2024, 11, 3, 5, 30),
              utc(2024, 11, 4, 6, 30), 50);
    // A start inside the second one stays where it is.
    WalkRequest second = request_of({"1d", "1d"}, kNewYork);
    second.start_ms = utc(2024, 11, 3, 6, 30);
    const WalkPlan from_second = cut(second, autumn, bars_of(kMinute));
    same_part("a start in the second hour", from_second.windows[0].rolling,
              utc(2024, 11, 3, 6, 30), utc(2024, 11, 4, 6, 30), 48);
}

// Bars are rows, however far apart they open.
void bars_and_gaps() {
    const std::vector<std::int64_t> times = {0, 1, 2, 10, 11, 12, 50, 51, 52, 90};
    const WalkPlan plan =
        cut(request_of({"4bars", "2bars", nullptr, "1bars"}), times, bars_of(1));
    same_count("bars", plan, 2);
    same_part("bars, training 1", plan.windows[0].rolling, 0, 11, 4);
    same_part("bars, test 1", plan.windows[0].test, 12, 51, 2);
    same_part("bars, training 2", plan.windows[1].rolling, 2, 50, 4);
    same_part("bars, test 2", plan.windows[1].test, 51, 90, 2);
    same_part("bars, rest", plan.after, 90, 91, 1);

    // A gap in days between a training and a test in months.
    const WalkPlan calendar = cut(request_of({"2mo", "1mo", nullptr, "5d"}),
                                  every(kDay, utc(2024, 1, 1), utc(2024, 5, 7)), bars_of(kDay));
    same_count("a gap of days", calendar, 2);
    same_part("training before a gap", calendar.windows[1].rolling, utc(2024, 2, 1),
              utc(2024, 4, 1), 60);
    same_part("test after a gap", calendar.windows[1].test, utc(2024, 4, 6), utc(2024, 5, 6), 30);

    // Seven rows of a minute reach into the second bar of five minutes, and all of it counts.
    const WalkPlan fine = cut(request_of({"7bars", "5bars"}), every(kMinute, 0, 16 * kMinute),
                              bars_of(5 * kMinute));
    same_count("finer rows", fine, 1);
    same_part("finer rows, training", fine.windows[0].rolling, 0, 7 * kMinute, 10);
    same_part("finer rows, test", fine.windows[0].test, 7 * kMinute, 12 * kMinute, 5);
}

// A week that a month's end cuts belongs with all of its days to the month in which it opens.
void bars_that_a_boundary_cuts() {
    const NextOpen weeks = [](std::int64_t time) {
        // 1970-01-05 was a Monday, as was 2024-01-01.
        return bars_of(7 * kDay)(time - 4 * kDay) + 4 * kDay;
    };
    const WalkPlan plan = cut(request_of({"1mo", "1mo"}),
                              every(kDay, utc(2024, 1, 1), utc(2024, 5, 1)), weeks);
    same_count("weeks", plan, 3);
    same_part("the weeks that open in January", plan.windows[0].rolling, utc(2024, 1, 1),
              utc(2024, 2, 1), 5 * 7);
    same_part("the weeks that open in February", plan.windows[0].test, utc(2024, 2, 1),
              utc(2024, 3, 1), 4 * 7);
    same_part("the weeks that open in March", plan.windows[1].test, utc(2024, 3, 1),
              utc(2024, 4, 1), 4 * 7);
    for (std::size_t index = 0; index < plan.windows.size(); ++index) {
        const WalkWindow& window = plan.windows[index];
        require(window.test.first_row == window.rolling.end_row,
                "a week between a training and its test");
        require(index == 0 || window.test.first_row == plan.windows[index - 1].test.end_row,
                "a week between two tests");
    }
}

void session_boundaries() {
    std::vector<std::int64_t> times;
    for (std::int64_t open = next_session_open(utc(2024, 5, 1)); open < utc(2024, 5, 18);
         open = next_session_open(open + 1))
        times.push_back(open);
    WalkRequest request = request_of({"1w", "3d", "1w"});
    request.start_ms = utc(2024, 5, 1);  // a Wednesday
    const WalkPlan plan = cut(request, times, next_session_open);
    same_count("session", plan, 2);
    same_part("session, training", plan.windows[0].rolling, utc(2024, 5, 1), utc(2024, 5, 8),
              5 * 7);
    same_part("session, test", plan.windows[0].test, utc(2024, 5, 8), utc(2024, 5, 11), 3 * 7);
    same_part("session, last test", plan.windows[1].test, utc(2024, 5, 15), utc(2024, 5, 18),
              3 * 7);
    same_part("session, rest", plan.after, utc(2024, 5, 18), utc(2024, 5, 20, 9, 30), 0);

    // A week of rows ends with Monday's opening, and the next test begins at the midnight before.
    // No row is in both.
    WalkRequest rows_and_weeks = request_of({"1w", "35bars", "1w"});
    rows_and_weeks.start_ms = utc(2024, 4, 29);  // a Monday
    const WalkPlan both = cut(rows_and_weeks, times, next_session_open);
    same_count("rows and weeks", both, 2);
    same_part("a week of rows", both.windows[0].test, utc(2024, 5, 6), utc(2024, 5, 13, 9, 30),
              35);
}

// The night and the weekend after the last row are closed hours, not a missing part of the file.
// The calendar of the chart counts them as bars, so the last row's bar ends long before midnight.
void closed_hours_at_the_end() {
    const NextOpen day_and_night = [](std::int64_t time) {
        return bars_of(kHour)(time - 30 * kMinute) + 30 * kMinute;
    };
    const auto session = [](std::int64_t first, std::int64_t end) {
        std::vector<std::int64_t> times;
        for (std::int64_t open = next_session_open(first); open < end;
             open = next_session_open(open + 1))
            times.push_back(open);
        return times;
    };
    const auto from = [](std::int64_t start, const Lengths& lengths,
                         std::optional<std::int64_t> end = std::nullopt) {
        WalkRequest request = request_of(lengths);
        request.start_ms = start;
        request.end_ms = end;
        return request;
    };

    // Monday to Thursday. The nights are the longest pauses, so Friday 09:30 is the limit.
    const std::int64_t monday = utc(2024, 5, 13);
    const std::vector<std::int64_t> days = session(monday, utc(2024, 5, 17));
    const WalkPlan nights = cut(from(monday, {"2d", "1d"}), days, day_and_night);
    same_count("a night at the end", nights, 2);
    require(nights.complete_ms == utc(2024, 5, 17, 9, 30), "the longest pause is a night");
    same_part("used up to the last bar's end", nights.used, monday, utc(2024, 5, 16, 16, 30), 28);
    same_part("a test that ends at midnight", nights.windows[1].test, utc(2024, 5, 16),
              utc(2024, 5, 17), 7);
    same_part("a night at the end, rest", nights.after, utc(2024, 5, 17), utc(2024, 5, 17), 0);

    // Two weeks up to a Friday. The weekend before makes the next Monday whole, not the Tuesday.
    const std::int64_t first_week = utc(2024, 5, 6);
    const std::vector<std::int64_t> weeks = session(first_week, utc(2024, 5, 18));
    const WalkPlan weekend = cut(from(first_week, {"1w", "1w"}), weeks, day_and_night);
    same_count("a weekend at the end", weekend, 1);
    require(weekend.complete_ms == utc(2024, 5, 20, 9, 30), "the longest pause is a weekend");
    same_part("a test that ends on a Monday", weekend.windows[0].test, utc(2024, 5, 13),
              utc(2024, 5, 20), 35);
    refused("a day more than the longest pause",
            [&] { cut(from(first_week, {"1w", "8d"}), weeks, day_and_night); },
            {"too short", "70 bars", "complete up to 2024-05-20T09:30:00Z"});

    // A given end is the user's word, after the last row and inside the file.
    const std::int64_t tuesday = utc(2024, 5, 21);
    same_part("a given end after the last row",
              cut(from(first_week, {"1w", "8d"}, tuesday), weeks, day_and_night).windows[0].test,
              utc(2024, 5, 13), utc(2024, 5, 21), 35);
    refused("a given end just before",
            [&] { cut(from(first_week, {"1w", "8d"}, tuesday - 1), weeks, day_and_night); },
            {"too short", "complete up to 2024-05-20T23:59:59.999Z"});
    const std::vector<std::int64_t> longer = session(first_week, utc(2024, 6, 1));
    const std::int64_t sunday = utc(2024, 5, 19);
    const WalkPlan inside =
        cut(from(first_week, {"1w", "6d"}, sunday), longer, day_and_night);
    same_count("a given end on a weekend", inside, 1);
    same_part("a test up to a Sunday", inside.windows[0].test, utc(2024, 5, 13),
              utc(2024, 5, 19), 35);
    refused("the Monday after a given end",
            [&] { cut(from(first_week, {"1w", "1w"}, sunday), longer, day_and_night); },
            {"too short", "70 bars"});
}

void both_modes() {
    const std::vector<std::int64_t> times = every(kDay, utc(2023, 1, 1), utc(2024, 1, 1));
    const WalkPlan plan =
        cut(request_of({"3mo", "2mo"}, "UTC", WalkMode::Both), times, bars_of(kDay));
    same_count("both modes", plan, 4);
    const WalkPart& first = plan.windows[0].rolling;
    same_part("the first training", first, utc(2023, 1, 1), utc(2023, 4, 1), 90);
    same_part("the same one, anchored", plan.windows[0].anchored, first.start_ms, first.end_ms,
              first.rows());
    same_part("the last training, rolling", plan.windows[3].rolling, utc(2023, 7, 1),
              utc(2023, 10, 1), 92);
    same_part("the last training, anchored", plan.windows[3].anchored, utc(2023, 1, 1),
              utc(2023, 10, 1), 273);
    same_part("the last test", plan.windows[3].test, utc(2023, 10, 1), utc(2023, 12, 1), 61);
    // One mode alone has the same windows.
    for (const WalkMode mode : {WalkMode::Rolling, WalkMode::Anchored}) {
        const WalkPlan alone =
            cut(request_of({"3mo", "2mo"}, "UTC", mode), times, bars_of(kDay));
        same_count("one mode", alone, plan.windows.size());
        for (std::size_t index = 0; index < alone.windows.size(); ++index) {
            const WalkPart& test = plan.windows[index].test;
            same_part("one mode, test", alone.windows[index].test, test.start_ms, test.end_ms,
                      test.rows());
        }
    }
}

void one_window_or_none() {
    const std::vector<std::int64_t> whole = every(kDay, utc(2024, 1, 1), utc(2024, 4, 1));
    const WalkPlan plan = cut(request_of({"2mo", "1mo"}), whole, bars_of(kDay));
    same_count("a file for one window", plan, 1);
    same_part("its test", plan.windows[0].test, utc(2024, 3, 1), utc(2024, 4, 1), 31);
    same_part("its rest", plan.after, utc(2024, 4, 1), utc(2024, 4, 1), 0);

    const std::vector<std::int64_t> short_file(whole.begin(), whole.end() - 1);
    refused("a day too few",
            [&] { cut(request_of({"2mo", "1mo", nullptr, "0d"}), short_file, bars_of(kDay)); },
            {"too short", "90 bars", "2024-01-01T00:00:00Z", "2024-03-30T00:00:00Z",
             "complete up to 2024-03-31T00:00:00Z", "2mo of training and 1mo of test"});
    refused("a gap too long",
            [&] { cut(request_of({"2mo", "1mo", nullptr, "1d"}), whole, bars_of(kDay)); },
            {"too short", "91 bars", "2mo of training, a gap of 1d and 1mo of test"});
    refused("centuries", [&] { cut(request_of({"999999999mo", "1mo"}), whole, bars_of(kDay)); },
            {"too short", "999999999mo"});
    refused("bars", [&] { cut(request_of({"61bars", "31bars"}), whole, bars_of(kDay)); },
            {"too short", "91 bars", "61bars of training and 31bars of test"});
    same_count("just enough bars", cut(request_of({"60bars", "31bars"}), whole, bars_of(kDay)), 1);
    refused("no bars", [&] { cut(request_of({"1d", "1d"}), {}, bars_of(kDay)); }, {"bars"});
}

void steps() {
    const std::vector<std::int64_t> times = every(kDay, utc(2024, 1, 1), utc(2024, 7, 1));
    const WalkPlan apart = cut(request_of({"1mo", "1mo", "2mo"}), times, bars_of(kDay));
    same_count("a longer step", apart, 3);
    same_part("the second test", apart.windows[1].test, utc(2024, 4, 1), utc(2024, 5, 1), 30);
    refused("a shorter step", [&] { cut(request_of({"1mo", "2mo", "1mo"}), times, bars_of(kDay)); },
            {"--wf-step 1mo is shorter than --wf-test 2mo"});
    // February 2024 has 29 days, one more than four weeks and six fewer than five.
    refused("four weeks for a month",
            [&] { cut(request_of({"1mo", "1mo", "4w"}), times, bars_of(kDay)); },
            {"--wf-step 4w is shorter than --wf-test 1mo", "window 2", "2024-02-29T00:00:00Z",
             "2024-03-01T00:00:00Z"});
    const WalkPlan weeks = cut(request_of({"1mo", "1mo", "5w"}), times, bars_of(kDay));
    same_part("five weeks for a month", weeks.windows[1].test, utc(2024, 3, 7), utc(2024, 4, 5),
              29);
}

void windows_without_bars() {
    std::vector<std::int64_t> times = every(kDay, utc(2024, 1, 1), utc(2024, 3, 1));
    for (const std::int64_t open : every(kDay, utc(2024, 6, 1), utc(2025, 1, 1)))
        times.push_back(open);
    refused("a training without bars",
            [&] { cut(request_of({"1mo", "1mo"}), times, bars_of(kDay)); },
            {"training of window 3", "2024-03-01T00:00:00Z", "2024-04-01T00:00:00Z", "no bar"});
    // A growing training always has some, and a test without bars stays in the list. The hole of
    // three months makes the file complete far beyond its last bar, but no window behind it.
    const WalkPlan plan = cut(request_of({"1mo", "1mo"}, "UTC", WalkMode::Anchored), times,
                              bars_of(kDay));
    require(plan.complete_ms == utc(2025, 4, 3), "the hole is not the longest pause");
    same_count("tests without bars", plan, 11);
    same_part("a test without bars", plan.windows[1].test, utc(2024, 3, 1), utc(2024, 4, 1), 0);
    same_part("the training after it", plan.windows[4].anchored, utc(2024, 1, 1),
              utc(2024, 6, 1), 60);
}

void part_of_the_file() {
    const std::vector<std::int64_t> times = every(kDay, utc(2024, 1, 1), utc(2025, 1, 1));
    WalkRequest request = request_of({"2mo", "1mo"});
    request.start_ms = utc(2024, 3, 1);
    request.end_ms = utc(2024, 7, 15);
    const WalkPlan plan = cut(request, times, bars_of(kDay));
    same_count("a part of the file", plan, 2);
    same_part("the part", plan.used, utc(2024, 3, 1), utc(2024, 7, 15), 136);
    require(plan.windows[0].rolling.first_row == 60, "rows are not counted from the file's first");
    same_part("its last test", plan.windows[1].test, utc(2024, 6, 1), utc(2024, 7, 1), 30);
    same_part("its rest", plan.after, utc(2024, 7, 1), utc(2024, 7, 15), 14);

    // An end inside a chart bar leaves that bar's window out.
    WalkRequest inside = request_of({"1d", "1d"});
    inside.end_ms = utc(2024, 1, 3) - 1;
    refused("an end inside a bar", [&] { cut(inside, times, bars_of(kDay)); }, {"too short"});
    // Counted in bars the same part is long enough: its two bars are there.
    WalkRequest two_bars = request_of({"1bars", "1bars"});
    two_bars.end_ms = inside.end_ms;
    same_part("two bars and an end inside one", cut(two_bars, times, bars_of(kDay)).windows[0].test,
              utc(2024, 1, 2), utc(2024, 1, 3), 1);
    // An end far ahead makes no windows without bars.
    WalkRequest far_ahead = request_of({"2mo", "1mo"});
    far_ahead.end_ms = utc(2030, 1, 1);
    same_count("an end far ahead", cut(far_ahead, times, bars_of(kDay)), 10);

    // Steps count from the given start, also where the file begins later.
    request.start_ms = utc(2023, 12, 1);
    same_part("a start before the file", cut(request, times, bars_of(kDay)).windows[0].rolling,
              utc(2023, 12, 1), utc(2024, 2, 1), 31);
    request.start_ms = utc(2025, 1, 1);
    request.end_ms.reset();
    refused("a start after the file", [&] { cut(request, times, bars_of(kDay)); },
            {"no bar", "2024-01-01T00:00:00Z", "2024-12-31T00:00:00Z"});

    // A file that begins inside a chart bar: its first bars are named.
    const WalkPlan late = cut(request_of({"15bars", "15bars"}),
                              every(kMinute, 7 * kMinute, 60 * kMinute), bars_of(15 * kMinute));
    same_part("rows before the first bar", late.before, 7 * kMinute, 15 * kMinute, 8);
}

void timezones() {
    const std::vector<std::int64_t> times = every(kDay, utc(2024, 1, 1), utc(2024, 4, 1));
    refused("a timezone nobody knows",
            [&] { cut(request_of({"1mo", "1mo"}, "Not/A_Zone"), times, bars_of(kDay)); },
            {"`Not/A_Zone`", "not known"});
    same_count("bars need no timezone",
               cut(request_of({"30bars", "30bars"}, "Not/A_Zone"), times, bars_of(kDay)), 2);
}

void time_texts() {
    require(utc_time_text(utc(2024, 2, 29, 14, 30)) == "2024-02-29T14:30:00Z", "a time of day");
    require(utc_time_text(-1) == "1969-12-31T23:59:59.999Z", "a time before 1970");
}

}  // namespace

int main() {
    try {
        lengths();
        month_ends();
        leap_days();
        summer_time();
        bars_and_gaps();
        bars_that_a_boundary_cuts();
        session_boundaries();
        closed_hours_at_the_end();
        both_modes();
        one_window_or_none();
        steps();
        windows_without_bars();
        part_of_the_file();
        timezones();
        time_texts();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "the windows of a walk-forward are cut as documented\n";
    return 0;
}
