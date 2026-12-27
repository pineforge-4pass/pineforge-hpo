#pragma once

#include <pineforge/hpo/dataset.hpp>

#include "../core/civil_calendar.hpp"
#include "../engine_adapter/stamp_units.hpp"
#include "say.hpp"
#include "symbol_feeds.hpp"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace pineforge::hpo::cli {

inline std::optional<std::int64_t> civil_moment_ms(std::int64_t date, int clock) {
    const auto year = date / 10000;
    const auto month = date / 100 % 100;
    const int hour = clock / 10000, minute = clock / 100 % 100, second = clock % 100;
    if (year < 1900 || year > 2099 || month < 1 || month > 12 ||
        hour > 23 || minute > 59 || second > 59)
        return std::nullopt;
    const auto index = year * 12 + month - 1;
    const auto day = detail::first_day_of_month(index) + date % 100 - 1;
    if (detail::month_of_day(day) != index)
        return std::nullopt;
    return day * 86'400'000 + (hour * 3600 + minute * 60 + second) * 1000;
}

inline std::optional<std::int64_t> iso_moment_ms(std::string_view text) {
    if ((text.size() == 17 || text.size() == 20) && text.back() == 'Z')
        text.remove_suffix(1);
    if (text.size() != 10 && text.size() != 16 && text.size() != 19)
        return std::nullopt;
    if (text[4] != '-' || text[7] != '-' ||
        (text.size() > 10 && (text[10] != 'T' || text[13] != ':')) ||
        (text.size() == 19 && text[16] != ':'))
        return std::nullopt;
    int date = 0, clock = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 4 || i == 7 || i == 10 || i == 13 || i == 16)
            continue;
        if (text[i] < '0' || text[i] > '9')
            return std::nullopt;
        auto& digits = i < 10 ? date : clock;
        digits = digits * 10 + (text[i] - '0');
    }
    return civil_moment_ms(date, text.size() == 16 ? clock * 100 : clock);
}

inline std::int64_t normalize_moment_ms(const char* field, std::int64_t value,
                                       const Dataset& prices, bool is_end = false,
                                       const std::string& input_timeframe = {},
                                       const std::string& iso = {}) {
    if (prices.empty() || (iso.empty() && value == 0))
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
    const auto lower = prices.data()[0].timestamp;
    const auto within = [&](std::int64_t time) {
        return lower <= time && time <= upper;
    };
    if (iso.empty() && within(value))
        return value;

    constexpr std::int64_t day_ms = 86'400'000;
    const auto converted = [&](const char* unit, std::int64_t milliseconds) {
        const auto given = iso.empty() ? std::to_string(value) : iso;
        auto message = std::string("Converted ") + field + " " + given + " (" +
                       unit + ") to " + std::to_string(milliseconds) + " ms.";
        if (std::string_view(field) == "trade_start_ms" && !within(milliseconds)) {
            const auto day = detail::floor_div(milliseconds, day_ms);
            const auto month = detail::month_of_day(day);
            char date[32];
            std::snprintf(date, sizeof date, "%04d-%02d-%02d", int(month / 12),
                          int(month % 12 + 1), int(day - detail::first_day_of_month(month) + 1));
            message += std::string(" ") + date + " UTC";
            message += milliseconds < lower
                ? " starts before the file; trading can begin on the first bar."
                : " is after the last opening; there will be no trades.";
        }
        say(message);
        return milliseconds;
    };
    // An explicit UTC date was already read at the command line. Never guess its units.
    if (!iso.empty())
        return converted(iso.size() == 10 ? "UTC date" : "UTC date and time", value);
    if (const auto ms = civil_moment_ms(value, 0))
        return converted("UTC date", *ms);
    if (value >= 10'000'000'000'000 && value < 100'000'000'000'000) {
        if (const auto ms = civil_moment_ms(value / 1'000'000, int(value % 1'000'000)))
            return converted("UTC date and time", *ms);
        return value;
    }
    constexpr auto most_seconds = std::numeric_limits<std::int64_t>::max() / 1000;
    // An exclusive end at the beginning of 2100 still names the last millisecond of 2099.
    const auto past_2099 = [is_end](std::int64_t ms) {
        return detail::StampUnits::too_late(is_end && ms > 0 ? ms - 1 : ms);
    };
    constexpr auto modern = detail::first_day_of_month(1990 * 12) * day_ms;
    // On older charts a small number may be a real millisecond near the epoch.
    // On modern ones recognize modern times even on days without any bars.
    const auto plausible = [&](std::int64_t ms) {
        return within(ms) || (lower >= modern && ms >= modern && !past_2099(ms));
    };
    if (-most_seconds <= value && value <= most_seconds && plausible(value * 1000))
        return converted("seconds", value * 1000);
    if (past_2099(value)) {
        // A fraction of a millisecond must not let an order start early or end late.
        const auto bound = [&](std::int64_t scale) {
            return value / scale + (!is_end && value % scale != 0);
        };
        if (plausible(bound(1000)))
            return converted("microseconds", bound(1000));
        if (plausible(bound(1'000'000)))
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
