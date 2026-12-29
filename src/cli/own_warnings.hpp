#pragma once

#include "../core/civil_calendar.hpp"
#include "json.hpp"

#include <pineforge/pineforge.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace pineforge::hpo::cli {

inline constexpr char kMarketHoursNotTold[] = "market_hours_not_told";
inline constexpr char kPriceTimeUnknown[] = "price_time_unknown";

// What the optimizer itself warns of, in the form in which the engine tells a run's warnings. Every
// run has them beside the engine's, so the screen, a result and a study's folder have them as well.
struct OwnWarnings {
    std::string market;  // the item of a market whose hours nobody told, or nothing
    std::string times;   // the items of the price files with a time that can't be one

    static std::string item(const char* code, const std::string& hint) {
        auto args = detail::object_json();
        args.members["hint"] = detail::Json::string(hint);
        auto out = detail::object_json();
        out.members["args"] = std::move(args);
        out.members["code"] = detail::Json::string(code);
        return detail::dump_json(out);
    }

    // `told` is what StrategyPlugin::run_warnings() gives. An engine that says itself that the
    // market has no name says more than this does.
    std::string beside(std::string told) const {
        auto mine = told.find("\"code\":\"market_not_named\"") == std::string::npos ? market
                                                                                    : std::string();
        if (!times.empty())
            mine += (mine.empty() ? "" : ",") + times;
        if (mine.empty())
            return told;
        if (told.empty() || told == "[]")
            return '[' + mine + ']';
        told.insert(told.size() - 1, ',' + mine);
        return told;
    }
};

// Whether the market of these bars closes every week: no bar covers a day's worth of the 168 hours
// of the week, though the file goes over each of them at least twice. A hole in the file or thin
// trading leaves no such hours. Bars longer than a day can't tell, and neither can rows that are
// never as near to each other as two bars: they are of another timeframe.
inline bool closes_every_week(const pf_bar_t* bars, std::size_t count, std::int64_t bar_seconds) {
    constexpr std::int64_t kHour = 3'600'000;
    constexpr std::int64_t kWeek = 168;
    if (count == 0 || bar_seconds <= 0 || bar_seconds > 86'400)
        return false;
    const auto first_hour = [](const pf_bar_t& bar) { return detail::floor_div(bar.timestamp, kHour); };
    const auto last_hour = [&](const pf_bar_t& bar) {
        return detail::floor_div(bar.timestamp + bar_seconds * 1000 - 1, kHour);
    };
    const auto of_week = [](std::int64_t hour) {
        return static_cast<std::size_t>(hour - detail::floor_div(hour, kWeek) * kWeek);
    };
    std::array<bool, kWeek> covered{};
    bool neighbours = false;
    for (std::size_t index = 0; index < count; ++index) {
        neighbours = neighbours || (index != 0 && bars[index].timestamp - bars[index - 1].timestamp <=
                                                      bar_seconds * 1000);
        for (auto hour = first_hour(bars[index]); hour <= last_hour(bars[index]); ++hour)
            covered[of_week(hour)] = true;
    }
    if (!neighbours)
        return false;
    const auto first = first_hour(bars[0]);
    const auto twice = std::min(last_hour(bars[count - 1]) - first + 1 - kWeek, kWeek);
    std::int64_t closed = 0;
    for (std::int64_t hour = 0; hour < twice; ++hour)
        closed += !covered[of_week(first + hour)];
    return closed >= 24;
}

// What a user has to know who goes on with trials of a version up to 2.0.2: that it read these inputs
// otherwise. Such trials don't say so themselves.
inline std::string unlike_older_trials(bool times_converted, bool ticker_of_id) {
    if (!times_converted && !ticker_of_id)
        return {};
    const std::string how = !ticker_of_id
        ? "a search took the times of these prices as milliseconds"
        : !times_converted
        ? "syminfo.ticker was UNKNOWN in a search with this --syminfo file"
        : "a search took the times of these prices as milliseconds, and syminfo.ticker was UNKNOWN";
    return "Up to 2.0.2 " + how + ". If the older trials come from there" +
           (times_converted ? "" : " and the script asks for its ticker") +
           ", their scores are wrong beside the new ones: begin a new study.";
}

}  // namespace pineforge::hpo::cli
