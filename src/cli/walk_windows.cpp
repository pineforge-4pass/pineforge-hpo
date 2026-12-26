#include "walk_windows.hpp"

#include <pineforge/hpo/error.hpp>

#include "../core/chart_clock.hpp"
#include "../core/civil_calendar.hpp"

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace pineforge::hpo::cli {
namespace {

using detail::first_day_of_month;
using detail::floor_div;
using detail::month_of_day;

constexpr std::int64_t kDaySeconds = 86400;
constexpr std::int64_t kDayMs = kDaySeconds * 1000;

struct UnitName {
    WalkLength::Unit unit;
    std::string_view name;
};

constexpr UnitName kUnits[] = {
    {WalkLength::Unit::Months, "mo"},
    {WalkLength::Unit::Weeks, "w"},
    {WalkLength::Unit::Days, "d"},
    {WalkLength::Unit::Bars, "bars"},
};

[[noreturn]] void refuse(const std::string& message) {
    throw TypedHpoError<std::invalid_argument>("hpo_cli_usage", {}, message);
}

// A sum of lengths. It is walked in this order: months, days, bars.
struct Distance {
    std::int64_t months = 0;
    std::int64_t days = 0;
    std::int64_t bars = 0;

    Distance operator+(const Distance& other) const noexcept {
        return {months + other.months, days + other.days, bars + other.bars};
    }
    Distance times(std::int64_t factor) const noexcept {
        return {months * factor, days * factor, bars * factor};
    }
};

Distance distance_of(const WalkLength& length) noexcept {
    switch (length.unit) {
        case WalkLength::Unit::Months:
            return {length.count, 0, 0};
        case WalkLength::Unit::Weeks:
            return {0, length.count * 7, 0};
        case WalkLength::Unit::Days:
            return {0, length.count, 0};
        case WalkLength::Unit::Bars:
            break;
    }
    return {0, 0, length.count};
}

// Where a part begins or ends, and the first row of the chart bars that open from there on.
struct Boundary {
    std::int64_t time_ms = 0;
    std::size_t row = 0;
};

WalkPart part_between(const Boundary& start, const Boundary& end) {
    WalkPart part;
    part.start_ms = start.time_ms;
    part.end_ms = std::max(start.time_ms, end.time_ms);
    part.first_row = start.row;
    part.end_row = std::max(start.row, end.row);
    return part;
}

// Walks distances from the start of the used rows.
class Walker {
public:
    Walker(const WalkRequest& request, const WalkRows& rows, const ChartBars& bars)
        : rows_(rows), bars_(bars) {
        first_row_ = request.start_ms ? row_at(*request.start_ms, 0, rows.count) : 0;
        end_row_ = request.end_ms ? row_at(*request.end_ms, first_row_, rows.count) : rows.count;
        if (rows.count == 0)
            refuse("a walk-forward needs a price file with bars");
        if (first_row_ == end_row_)
            refuse("the price file has no bar in the part that --wf-start-ms and --wf-end-ms "
                   "give: its " + std::to_string(rows.count) + " bars open from " +
                   utc_time_text(rows.time_ms(0)) + " to " +
                   utc_time_text(rows.time_ms(rows.count - 1)));
        start_ms_ = request.start_ms.value_or(rows.time_ms(first_row_));
        const std::int64_t last = rows.time_ms(end_row_ - 1);
        end_ms_ = bars_.next_open(last + 1);
        // A pause that the used rows have had before is taken for closed hours after them too.
        complete_ms_ = request.end_ms ? *request.end_ms : std::max(end_ms_, last + longest_pause());
    }

    // Reads the clock that months and days are counted on.
    void read_clock(const std::string& timezone) {
        // No clock is more than two days away from UTC. The clock is known for some days more on
        // both sides, so the file is not complete up to a time that it does not reach.
        clock_end_ = floor_div(complete_ms_, 1000) + 5 * kDaySeconds;
        const std::int64_t start = floor_div(start_ms_, 1000);
        clock_ = detail::chart_clock(timezone, start - 2 * kDaySeconds, clock_end_);
        if (clock_.empty())
            refuse("the chart timezone `" + timezone + "` is not known, so no month, week or day "
                   "of a walk-forward can be counted in it");
        std::int64_t offset = clock_.front().offset;
        for (const detail::ClockChange& change : clock_)
            if (change.begin <= start)
                offset = change.offset;
        const std::int64_t local = start_ms_ + offset * 1000;
        start_day_ = floor_div(local, kDayMs);
        start_time_of_day_ = local - start_day_ * kDayMs;
    }

    // The boundary that a distance from the start leads to. Nothing when the file is not complete
    // up to there.
    std::optional<Boundary> boundary(const Distance& distance) const {
        std::int64_t time = start_ms_;
        if (distance.months != 0 || distance.days != 0) {
            const std::optional<std::int64_t> moved = on_the_clock(distance);
            if (!moved)
                return std::nullopt;
            time = *moved;
        }
        if (distance.bars != 0) {
            const std::size_t row = row_at(time, first_row_, end_row_);
            const auto left = static_cast<std::int64_t>(end_row_ - row);
            if (distance.bars > left)
                return std::nullopt;
            if (distance.bars == left)
                return Boundary{end_ms_, end_row_};
            time = rows_.time_ms(row + static_cast<std::size_t>(distance.bars));
        }
        if (time > complete_ms_)
            return std::nullopt;
        return Boundary{time, std::clamp(bars_.first_row(time), first_row_, end_row_)};
    }

    std::int64_t complete_ms() const noexcept { return complete_ms_; }

    WalkPart used() const {
        return part_between({start_ms_, first_row_}, {end_ms_, end_row_});
    }

private:
    // The first row of [first, end) that opens at or after a time.
    std::size_t row_at(std::int64_t time, std::size_t first, std::size_t end) const {
        while (first < end) {
            const std::size_t middle = first + (end - first) / 2;
            if (rows_.time_ms(middle) < time)
                first = middle + 1;
            else
                end = middle;
        }
        return first;
    }

    // The longest time from one used row's opening to the next one's.
    std::int64_t longest_pause() const {
        std::int64_t longest = 0;
        std::int64_t previous = rows_.time_ms(first_row_);
        for (std::size_t row = first_row_ + 1; row < end_row_; ++row) {
            const std::int64_t time = rows_.time_ms(row);
            longest = std::max(longest, time - previous);
            previous = time;
        }
        return longest;
    }

    // Counts months and days from the start on the local clock. A day that the month does not have
    // is the month's last one. An hour that the clock leaves out is the instant of its change, and
    // of an hour that it shows twice the first one counts.
    std::optional<std::int64_t> on_the_clock(const Distance& distance) const {
        const std::int64_t start_month = month_of_day(start_day_);
        const std::int64_t month = start_month + distance.months;
        const std::int64_t first = first_day_of_month(month);
        const std::int64_t day =
            std::min(first + start_day_ - first_day_of_month(start_month),
                     first_day_of_month(month + 1) - 1) +
            distance.days;
        if (day > floor_div(clock_end_, kDaySeconds))
            return std::nullopt;
        const std::int64_t local = day * kDayMs + start_time_of_day_;
        for (std::size_t index = 0; index < clock_.size(); ++index) {
            const std::int64_t end =
                index + 1 < clock_.size() ? clock_[index + 1].begin : clock_end_;
            const std::int64_t time =
                std::max(clock_[index].begin * 1000, local - clock_[index].offset * 1000);
            if (time < end * 1000)
                return time;
        }
        return std::nullopt;
    }

    const WalkRows& rows_;
    const ChartBars& bars_;
    std::size_t first_row_ = 0;
    std::size_t end_row_ = 0;
    std::int64_t start_ms_ = 0;
    std::int64_t end_ms_ = 0;       // where the last used row's chart bar ends
    std::int64_t complete_ms_ = 0;  // up to here the file counts as complete
    std::vector<detail::ClockChange> clock_;
    std::int64_t clock_end_ = 0;
    std::int64_t start_day_ = 0;
    std::int64_t start_time_of_day_ = 0;
};

std::string one_window_text(const WalkRequest& request) {
    std::string text = walk_length_text(request.train) + " of training";
    if (request.gap.count != 0)
        text += ", a gap of " + walk_length_text(request.gap);
    return text + " and " + walk_length_text(request.test) + " of test";
}

}  // namespace

WalkLength parse_walk_length(const std::string& text, const std::string& option,
                             bool may_be_zero) {
    std::size_t digits = 0;
    std::int64_t count = 0;
    while (digits < text.size() && digits < 9 && text[digits] >= '0' && text[digits] <= '9')
        count = count * 10 + (text[digits++] - '0');
    const std::string_view unit = std::string_view(text).substr(digits);
    if (digits != 0 && (count != 0 || may_be_zero)) {
        for (const UnitName& known : kUnits)
            if (unit == known.name)
                return {count, known.unit};
    }
    refuse(option + " needs a whole number" + (may_be_zero ? "" : " above zero") +
           " with a unit, such as 12mo, 8w, 90d or 5000bars, and got `" + text + "`");
}

std::string walk_length_text(const WalkLength& length) {
    std::string text = std::to_string(length.count);
    for (const UnitName& known : kUnits)
        if (length.unit == known.unit)
            text += known.name;
    return text;
}

WalkPlan plan_walk_windows(const WalkRequest& request, const WalkRows& rows,
                           const ChartBars& bars) {
    if (request.train.count <= 0 || request.test.count <= 0 || request.step.count <= 0 ||
        request.gap.count < 0)
        refuse("a walk-forward needs a training, a test and a step that are longer than nothing");
    const std::string step_text = "--wf-step " + walk_length_text(request.step) +
                                  " is shorter than --wf-test " + walk_length_text(request.test);
    if (request.step.unit == request.test.unit && request.step.count < request.test.count)
        refuse(step_text + ", so bars would be tested twice");

    Walker walker(request, rows, bars);
    const Distance train = distance_of(request.train);
    const Distance test = distance_of(request.test);
    const Distance step = distance_of(request.step);
    const Distance gap = distance_of(request.gap);
    const Distance all = train + test + step + gap;
    if (all.months != 0 || all.days != 0)
        walker.read_clock(request.timezone);

    WalkPlan plan;
    plan.used = walker.used();
    plan.complete_ms = walker.complete_ms();
    const std::optional<Boundary> start = walker.boundary({});
    for (std::int64_t index = 0; start; ++index) {
        const Distance train_start = step.times(index);
        const Distance train_end = train_start + train;
        const Distance test_start = train_end + gap;
        const std::optional<Boundary> bounds[] = {
            walker.boundary(train_start), walker.boundary(train_end),
            walker.boundary(test_start), walker.boundary(test_start + test)};
        // The test's end comes last, so where it is known the other three are too.
        if (!bounds[3])
            break;
        WalkWindow window;
        window.test = part_between(bounds[2].value(), *bounds[3]);
        // Without a row of its own a window after the last row is none: an end that is given for a
        // far day would make many.
        if (window.test.rows() == 0 && window.test.end_ms > plan.used.end_ms)
            break;
        const std::optional<Boundary> next = walker.boundary(test_start + step);
        if (next && next->row < bounds[3]->row)
            refuse(step_text + ", so bars would be tested twice: window " +
                   std::to_string(index + 2) + " would begin at " + utc_time_text(next->time_ms) +
                   ", before window " + std::to_string(index + 1) + " ends at " +
                   utc_time_text(bounds[3]->time_ms));
        window.rolling = part_between(bounds[0].value(), bounds[1].value());
        window.anchored = part_between(*start, bounds[1].value());
        const WalkPart& training =
            request.mode == WalkMode::Anchored ? window.anchored : window.rolling;
        if (training.rows() == 0)
            refuse("the training of window " + std::to_string(index + 1) + ", from " +
                   utc_time_text(training.start_ms) + " to " + utc_time_text(training.end_ms) +
                   ", has no bar of the price file");
        plan.windows.push_back(window);
    }
    if (plan.windows.empty())
        refuse("the price file is too short for one window: it gives " +
               std::to_string(plan.used.rows()) + " bars that open from " +
               utc_time_text(rows.time_ms(plan.used.first_row)) + " to " +
               utc_time_text(rows.time_ms(plan.used.end_row - 1)) + ", counts as complete up to " +
               utc_time_text(plan.complete_ms) + ", and one window needs " +
               one_window_text(request));
    // Where the used rows begin inside a chart bar, no window takes what is left of that bar.
    const Boundary begin{plan.used.start_ms, plan.used.first_row};
    const std::size_t taken = plan.windows.front().anchored.first_row;
    plan.before = part_between(
        begin, taken == begin.row ? begin : Boundary{rows.time_ms(taken), taken});
    const WalkPart& last = plan.windows.back().test;
    plan.after =
        part_between({last.end_ms, last.end_row}, {plan.used.end_ms, plan.used.end_row});
    return plan;
}

std::string utc_time_text(std::int64_t time_ms) {
    const std::int64_t day = floor_div(time_ms, kDayMs);
    const std::int64_t month = month_of_day(day);
    const auto of_day = static_cast<int>(time_ms - day * kDayMs);
    const auto year = static_cast<long long>(floor_div(month, 12));
    char text[96];
    std::snprintf(text, sizeof text, "%04lld-%02d-%02dT%02d:%02d:%02d", year,
                  static_cast<int>(month - year * 12) + 1,
                  static_cast<int>(day - first_day_of_month(month)) + 1, of_day / 3600000,
                  of_day / 60000 % 60, of_day / 1000 % 60);
    std::string result = text;
    if (of_day % 1000 != 0) {
        std::snprintf(text, sizeof text, ".%03d", of_day % 1000);
        result += text;
    }
    return result + "Z";
}

}  // namespace pineforge::hpo::cli
