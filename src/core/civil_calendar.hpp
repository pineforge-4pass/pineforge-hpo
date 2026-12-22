#pragma once

#include <cstdint>

// Exact integer arithmetic of the Gregorian calendar for the monthly return statistics. A month is
// one number: twelve times the year, plus 0 for January to 11 for December. Days count from
// 1970-01-01. Both conversions follow Howard Hinnant's chrono-compatible date algorithms, which
// begin the year in March so that the leap day is its last one.
namespace pineforge::hpo::detail {

// Floor division for a positive denominator; truncation toward zero would shift negative epochs.
constexpr std::int64_t floor_div(std::int64_t numerator, std::int64_t denominator) noexcept {
    const std::int64_t quotient = numerator / denominator;
    return numerator % denominator < 0 ? quotient - 1 : quotient;
}

constexpr std::int64_t month_of_day(std::int64_t day) noexcept {
    day += 719468;  // days from 0000-03-01
    const std::int64_t era = floor_div(day, 146097);
    const std::int64_t day_of_era = day - era * 146097;  // [0, 146096]
    const std::int64_t year_of_era =
        (day_of_era - day_of_era / 1460 + day_of_era / 36524 - day_of_era / 146096) / 365;
    const std::int64_t day_of_year =
        day_of_era - (365 * year_of_era + year_of_era / 4 - year_of_era / 100);  // [0, 365]
    const std::int64_t month = (5 * day_of_year + 2) / 153;  // [0, 11] from March
    return 12 * (year_of_era + era * 400) + month + 2;
}

constexpr std::int64_t first_day_of_month(std::int64_t month) noexcept {
    month -= 2;  // from March
    const std::int64_t year = floor_div(month, 12);
    const std::int64_t era = floor_div(year, 400);
    const std::int64_t year_of_era = year - era * 400;                       // [0, 399]
    const std::int64_t day_of_year = (153 * (month - year * 12) + 2) / 5;  // [0, 337]
    const std::int64_t day_of_era =
        year_of_era * 365 + year_of_era / 4 - year_of_era / 100 + day_of_year;
    return era * 146097 + day_of_era - 719468;
}

static_assert(month_of_day(0) == 1970 * 12 && first_day_of_month(1970 * 12) == 0);
static_assert(month_of_day(-1) == 1969 * 12 + 11 && first_day_of_month(2000 * 12 + 2) == 11017);

}  // namespace pineforge::hpo::detail
