#pragma once

#include <pineforge/hpo/dataset.hpp>

#include "../core/civil_calendar.hpp"
#include "../engine_adapter/stamp_units.hpp"
#include "say.hpp"
#include "symbol_feeds.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace pineforge::hpo::cli {

inline std::int64_t normalize_moment_ms(const char* field, std::int64_t value,
                                       const Dataset& prices, bool is_end = false,
                                       const std::string& input_timeframe = {}) {
    if (prices.empty())
        return value;
    // An exclusive end may name the end of the final period. This bound only
    // disambiguates units; it does not decide when a market actually closes.
    auto upper = prices.data()[prices.size() - 1].timestamp;
    if (is_end && !input_timeframe.empty() && upper >= -detail::symbol_stamp_max &&
        upper <= detail::symbol_stamp_max) {
        const auto frame = detail::symbol_timeframe(input_timeframe, field);
        const auto close = detail::symbol_bar_close(upper, frame);
        if (close > upper && close <= detail::symbol_stamp_max)
            upper = close;
    }
    const auto within = [&](std::int64_t time) {
        return prices.data()[0].timestamp <= time && time <= upper;
    };
    if (within(value))
        return value;

    const auto converted = [&](const char* unit, std::int64_t milliseconds) {
        say(std::string("Converted ") + field + " " + std::to_string(value) + " (" + unit +
            ") to " + std::to_string(milliseconds) + " ms.");
        return milliseconds;
    };
    const auto year = value / 10000;
    const auto month = value / 100 % 100;
    if (year >= 1900 && year <= 2099 && month >= 1 && month <= 12) {
        const auto index = year * 12 + month - 1;
        const auto day = detail::first_day_of_month(index) + value % 100 - 1;
        const auto midnight = day * 86'400'000;
        if (detail::month_of_day(day) == index && within(midnight))
            return converted("UTC date", midnight);
    }
    constexpr auto most_seconds = std::numeric_limits<std::int64_t>::max() / 1000;
    if (-most_seconds <= value && value <= most_seconds && within(value * 1000))
        return converted("seconds", value * 1000);
    if (detail::StampUnits::too_late(value)) {
        // A fraction of a millisecond must not let an order start early or end late.
        const auto bound = [&](std::int64_t scale) {
            return value / scale + (!is_end && value % scale != 0);
        };
        if (within(bound(1000)))
            return converted("microseconds", bound(1000));
        if (within(bound(1'000'000)))
            return converted("nanoseconds", bound(1'000'000));
    }
    if (std::string_view(field) == "trade_start_ms" && value > 0 && value < 100'000'000'000 &&
        value < prices.data()[0].timestamp) {
        say(std::string(field) + " " + std::to_string(value) +
            " is neither a day nor a time within the prices. As milliseconds it lies before "
            "the first bar, so it has no effect.");
    }
    return value;
}

}
