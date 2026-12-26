#pragma once

// The windows of a walk-forward: where every training and every test begins and ends. Nothing here
// knows a strategy or the engine. The price file is a number of rows with their opening times, and
// the calendar of the chart's bars is one function that the caller gives.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pineforge::hpo::cli {

// A length as the user gives it: a whole number and a unit. Bars are rows of the price file; the
// other units are steps of the calendar in the chart's timezone.
struct WalkLength {
    enum class Unit : std::uint8_t { Months, Weeks, Days, Bars };

    std::int64_t count = 0;
    Unit unit = Unit::Days;
};

// Reads 12mo, 8w, 90d or 5000bars. A length of zero is refused unless `may_be_zero` is set.
WalkLength parse_walk_length(const std::string& text, const std::string& option,
                             bool may_be_zero = false);

// Writes a length the way it is read.
std::string walk_length_text(const WalkLength& length);

// A rolling training window keeps its length and moves; an anchored one keeps its start and grows.
enum class WalkMode : std::uint8_t { Rolling, Anchored, Both };

struct WalkRequest {
    WalkMode mode = WalkMode::Rolling;
    WalkLength train;
    WalkLength test;
    WalkLength step;  // from one test window's start to the next one's
    WalkLength gap;   // between a training and its test
    // The part of the price file that is used, [start_ms, end_ms); all of it without them.
    std::optional<std::int64_t> start_ms;
    std::optional<std::int64_t> end_ms;
    std::string timezone;  // the chart's
};

// The rows of the price file, their opening times in rising order.
struct WalkRows {
    std::size_t count = 0;
    std::function<std::int64_t(std::size_t)> time_ms;
};

// The bars of the chart.
struct ChartBars {
    // The first row of the first bar that opens at or after a time; the number of rows where the
    // file has no such bar.
    std::function<std::size_t(std::int64_t)> first_row;
    // The first opening time of a bar at or after a time, also where the file has no rows.
    std::function<std::int64_t(std::int64_t)> next_open;
};

// The stretch of time [start_ms, end_ms) and the rows of the chart bars that open in it. The last
// one of these bars can have rows behind end_ms.
struct WalkPart {
    std::int64_t start_ms = 0;
    std::int64_t end_ms = 0;
    std::size_t first_row = 0;
    std::size_t end_row = 0;

    std::size_t rows() const noexcept { return end_row - first_row; }
};

// Both modes have the same test window and end their training at the same time.
struct WalkWindow {
    WalkPart rolling;
    WalkPart anchored;
    WalkPart test;
};

struct WalkPlan {
    WalkPart used;    // the rows the request lets in, up to the end of the last one's chart bar
    WalkPart before;  // used rows before the first training window
    WalkPart after;   // used rows after the last test window
    std::int64_t complete_ms = 0;     // up to here the file counts as complete
    std::vector<WalkWindow> windows;  // at least one
};

// Cuts the price file. Window i, counted from 0, tests from start + train + i * step + gap on for
// one test length, and every such sum is counted from the start: its months first, then its days,
// both on the clock of the chart's timezone, then its bars. A chart bar belongs with all of its
// rows to the part in which it opens.
//
// Only whole windows are cut: a test ends no later than the time up to which the file counts as
// complete. That is `end_ms` where it is given. Without it, it is the end of the last used row's
// chart bar or, if this comes later, as long after the last used row as the longest pause between
// two used rows: a night or a weekend after the last row is no missing part. A window that ends
// after the last used row's chart bar needs a row in its test.
//
// Throws an error of one sentence for a step after which a chart bar would be in two tests, for
// used rows that are too few for one window, for a training window without a row and for a timezone
// that is not known.
WalkPlan plan_walk_windows(const WalkRequest& request, const WalkRows& rows,
                           const ChartBars& bars);

// A time as a UTC date and time of day, 2024-02-29T14:30:00Z.
std::string utc_time_text(std::int64_t time_ms);

}  // namespace pineforge::hpo::cli
