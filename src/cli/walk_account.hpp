#pragma once

#include "json.hpp"
#include "json_object.hpp"

#include <pineforge/hpo/strategy_plugin.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace pineforge::hpo::cli {

// The rows of curve.jsonl and trades.jsonl, without the line's end. A trade has the engine's own
// names, and `n` counts from 1 within its window.
std::string curve_row(std::size_t window, const pf_equity_point_t& point);
std::string trade_row(std::size_t window, std::size_t n, const pf_trade_t& trade,
                      const TradeNames& names);

// The account that the test windows of one mode hand on to each other. The sums run along and the
// curve lies in a file without a name, so any number of windows takes the same memory.
class WalkAccount {
public:
    // `folder` is where the curve's file is made.
    WalkAccount(const std::filesystem::path& folder, std::string chart_timezone);
    ~WalkAccount();
    WalkAccount(const WalkAccount&) = delete;
    WalkAccount& operator=(const WalkAccount&) = delete;

    void add_point(const pf_equity_point_t& point);
    // The same from a written row, for a command that goes on after a break.
    void read_point(const std::string& row);
    // Ends the window that the last points belong to, with its figures as test.json has them.
    void end_window(const detail::Json& window);

    // What the next window starts with; nothing before the first window that ran.
    const std::optional<double>& capital() const noexcept { return capital_; }
    // What the first window started with, and nothing as long.
    const std::optional<double>& start_capital() const noexcept { return start_capital_; }

    // Adds the figures over all windows so far, under the engine's names where it has the figure.
    void describe(JsonObject& out);

private:
    struct Point {
        std::int64_t time_ms;
        double equity;
    };

    void count_fall(double fall, double fall_pct);
    void write_curve();
    void add_ratios(JsonObject& out);

    std::string chart_timezone_;
    int curve_ = -1;
    std::vector<Point> unwritten_;
    std::size_t points_ = 0;
    std::int64_t first_ms_ = 0;
    std::int64_t last_ms_ = 0;

    std::optional<double> start_capital_;
    std::optional<double> capital_;

    // The largest fall is counted as the engine counts it: from the highest account without its
    // open profit. Within a window it is the engine's own figure, which also sees the prices
    // inside a bar; from a window into a later one it is measured at the points of the curve.
    double peak_ = -std::numeric_limits<double>::infinity();  // of the windows that have ended
    double window_peak_ = -std::numeric_limits<double>::infinity();
    double largest_fall_ = 0.0;
    double largest_fall_pct_ = 0.0;

    // Sums of the windows' own figures.
    double net_profit_ = 0.0;
    double gross_profit_ = 0.0;
    double gross_loss_ = 0.0;
    std::int64_t trades_ = 0;
    std::int64_t wins_ = 0;
    std::int64_t losses_ = 0;
    std::int64_t even_ = 0;
    std::int64_t open_trades_ = 0;
};

}  // namespace pineforge::hpo::cli
