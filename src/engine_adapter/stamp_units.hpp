#pragma once

#include "../core/civil_calendar.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>

namespace pineforge::hpo::detail {

// The moment of a date yyyymmdd with a time of day hhmmss, in UTC. Nothing for a number that is no
// date from 1900 to 2099.
inline std::optional<std::int64_t> civil_moment_ms(std::int64_t date, int clock) {
    const auto year = date / 10000;
    const auto month = date / 100 % 100;
    const int hour = clock / 10000, minute = clock / 100 % 100, second = clock % 100;
    if (year < 1900 || year > 2099 || month < 1 || month > 12 ||
        hour > 23 || minute > 59 || second > 59)
        return std::nullopt;
    const auto index = year * 12 + month - 1;
    const auto day = first_day_of_month(index) + date % 100 - 1;
    if (month_of_day(day) != index)
        return std::nullopt;
    return day * 86'400'000 + (hour * 3600 + minute * 60 + second) * 1000;
}

// How long a bar of this timeframe is, in seconds: 0 for a text that names none, which is refused
// elsewhere.
inline std::int64_t timeframe_seconds(const std::string& timeframe) {
    std::int64_t count = 1;  // "D" is one day
    const char* const begin = timeframe.data();
    const std::string unit(std::from_chars(begin, begin + timeframe.size(), count).ptr);
    const std::int64_t length = unit.empty() && !timeframe.empty() ? 60
        : unit == "S"                                              ? 1
        : unit == "D"                                              ? 86'400
        : unit == "W"                                              ? 7 * 86'400
        : unit == "M"                                              ? 31 * 86'400
                                                                   : 0;
    return count > 0 && count < 100'000 ? count * length : 0;
}

// The times of a price file are milliseconds since 1970. Some exchanges write microseconds, many
// programs seconds, and others a date in digits. Taken as milliseconds, such times lie thousands of
// years ahead or in January 1970, where every rule of the script that asks for a day or an hour goes
// wrong. So every reader of prices tells this class the times of its rows, asks it once what they
// are, and takes them as that.
class StampUnits final {
public:
    // The length of a bar in seconds, or 0 where nobody has told the timeframe.
    explicit StampUnits(std::int64_t width) : width_(width) {}

    // Whether a time lies behind the year 2099. No bar opens there.
    static bool too_late(std::int64_t stamp) { return stamp >= kEnd; }

    // Whether it lies in the seven weeks before or behind 1 January 1970, as all times of our days
    // do in seconds.
    static bool beside_1970(std::int64_t stamp) {
        return -kEnd / 1000 <= stamp && stamp <= kEnd / 1000;
    }

    // The time of the next row, and the number of that row for a message.
    void add(std::int64_t stamp, std::size_t row) {
        if (rows_++ == 0) {
            first_row_ = row;
            least_ = most_ = stamp;
        } else {
            // A row that doesn't lie behind the one before it tells nothing. Its reader refuses it.
            if (stamp > last_)
                nearest_ = std::min(nearest_, static_cast<std::uint64_t>(stamp) -
                                                  static_cast<std::uint64_t>(last_));
            least_ = std::min(least_, stamp);
            most_ = std::max(most_, stamp);
        }
        last_ = stamp;
        days_ = days_ && civil_moment_ms(stamp, 0);
        if (!too_late(stamp))
            return;
        const auto unit = by_size(stamp);
        if (unit != Unit::milliseconds && large_ == Unit::milliseconds) {
            large_ = unit;
            large_row_ = row;
        } else if (unit == Unit::milliseconds && odd_row_ == 0) {
            odd_ = stamp;
            odd_row_ = row;
        }
    }

    // Once all rows are in: whether any time has to be taken as something else than milliseconds.
    bool settle() {
        whole_ = rows_ == 0 ? Unit::milliseconds
            : days_         ? Unit::date
            : seconds()     ? Unit::seconds
                            : Unit::milliseconds;
        return whole_ != Unit::milliseconds || large_ != Unit::milliseconds;
    }

    // A time of the file, that of an opening or of a close, in milliseconds. What is less than a
    // millisecond is left out.
    std::int64_t milliseconds(std::int64_t stamp) const {
        const auto unit = whole_ != Unit::milliseconds || !too_late(stamp) ? whole_
                                                                           : by_size(stamp);
        switch (unit) {
        case Unit::seconds:
            // Only a close can be as large as that, and no reader takes it.
            return std::abs(stamp / 1000) > kEnd ? stamp : stamp * 1000;
        case Unit::microseconds:
            return stamp / 1000;
        case Unit::nanoseconds:
            return stamp / 1'000'000;
        case Unit::date:
            return civil_moment_ms(stamp, 0).value_or(stamp);
        case Unit::date_and_time:
            return date_and_time(stamp).value_or(stamp);
        case Unit::milliseconds:
            break;
        }
        return stamp;
    }

    // Says from what the times of the file `name` were converted, or nothing. `first` is the first
    // opening in milliseconds, and `row` the word for a row.
    std::string notice(const std::string& name, std::int64_t first, const char* row) const {
        const auto unit = whole_ != Unit::milliseconds ? whole_ : large_;
        if (unit == Unit::milliseconds)
            return {};
        std::string text = "Converted the times of " + name + " (" + word(unit);
        if (whole_ == Unit::milliseconds && large_row_ != first_row_)
            text += " from " + std::string(row) + ' ' + std::to_string(large_row_) + " on";
        return text + ") to milliseconds. The first bar opens at " + utc(first) +
               ". For a single backtest, engine 2.0.2 and older ones need milliseconds.";
    }

    // Names the first time of the file that can't be one, or nothing.
    std::string warning(const std::string& name, const char* row) const {
        if (odd_row_ == 0 || whole_ != Unit::milliseconds)
            return {};
        return name + ' ' + row + ' ' + std::to_string(odd_row_) + ": " + std::to_string(odd_) +
               " is no time before the year 2100, in milliseconds or in another unit. It counts as "
               "milliseconds as it stands, so days and hours are wrong there.";
    }

private:
    enum class Unit { milliseconds, seconds, microseconds, nanoseconds, date, date_and_time };

    static constexpr std::int64_t kEnd = 4'102'444'800'000;  // 1 January 2100
    static constexpr std::int64_t kDay = 86'400;
    static constexpr std::int64_t k1990 = 631'152'000;  // in seconds, as the next one
    static constexpr std::int64_t k2000 = 946'684'800;

    // A day may also end at 240000.
    static std::optional<std::int64_t> date_and_time(std::int64_t stamp) {
        const auto date = stamp / 1'000'000;
        const auto clock = static_cast<int>(stamp % 1'000'000);
        if (clock != 240'000)
            return civil_moment_ms(date, clock);
        const auto midnight = civil_moment_ms(date, 0);
        return midnight ? std::optional(*midnight + kDay * 1000) : std::nullopt;
    }

    // What a time behind the year 2099 is. Its size tells that by itself: in microseconds the times
    // since 1990, in nanoseconds those since 2000, or a date with a time of day. The ticks of
    // .NET, of 100 nanoseconds since the year 1, lie between the two and are none of them.
    static Unit by_size(std::int64_t stamp) {
        if (stamp < 100'000'000'000'000)
            return date_and_time(stamp) ? Unit::date_and_time : Unit::milliseconds;
        if (stamp < kEnd * 1000)
            return stamp >= k1990 * 1'000'000 ? Unit::microseconds : Unit::milliseconds;
        return stamp >= k2000 * 1'000'000'000 && stamp < kEnd * 1'000'000 ? Unit::nanoseconds
                                                                         : Unit::milliseconds;
    }

    // Whether all of them are seconds. They lie beside 1970 then. Made-up bars often do, too, and
    // begin at 0 or at 1,000. So the rows also have to stand as far apart as bars of the timeframe
    // do in seconds. From one day to the next it can be 23 hours, where the clock changes, or five
    // days, with a weekend and a day off. Rows that stand otherwise are seconds as well when all of
    // them lie behind 1989 in seconds and, in milliseconds, nearer to each other than a bar is long.
    bool seconds() const {
        if (nearest_ == kNoStep || !beside_1970(least_) || !beside_1970(most_))
            return false;
        const auto nearest = static_cast<std::int64_t>(nearest_);
        const bool apart = width_ <= 0 ? nearest == 60 || nearest == 3'600 || nearest == kDay
            : width_ < kDay            ? nearest == width_
                            : kDay * 5 / 6 <= nearest && nearest <= width_ + width_ / 28 + 4 * kDay;
        return apart ||
               (least_ >= k1990 && nearest < std::max<std::int64_t>(width_, 1) * 1000 * 5 / 6);
    }

    static const char* word(Unit unit) {
        return unit == Unit::seconds         ? "seconds"
            : unit == Unit::microseconds     ? "microseconds"
            : unit == Unit::nanoseconds      ? "nanoseconds"
            : unit == Unit::date             ? "UTC dates such as 20240112"
            : unit == Unit::date_and_time    ? "UTC dates such as 20240112093000"
                                             : "milliseconds";
    }

    static std::string utc(std::int64_t ms) {
        const auto day = floor_div(ms, kDay * 1000);
        const auto month = month_of_day(day);
        const auto minute = (ms - day * kDay * 1000) / 60'000;
        char text[48];
        std::snprintf(text, sizeof text, "%04d-%02d-%02d %02d:%02d UTC",
                      static_cast<int>(month / 12), static_cast<int>(month % 12 + 1),
                      static_cast<int>(day - first_day_of_month(month) + 1),
                      static_cast<int>(minute / 60), static_cast<int>(minute % 60));
        return text;
    }

    std::int64_t width_;
    std::size_t rows_ = 0;
    std::size_t first_row_ = 0;
    std::int64_t last_ = 0;
    std::int64_t least_ = 0;
    std::int64_t most_ = 0;
    static constexpr auto kNoStep = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t nearest_ = kNoStep;  // the shortest way from one row to the next
    bool days_ = true;  // whether every one is a date yyyymmdd
    Unit whole_ = Unit::milliseconds;  // what all times are, where one alone can't tell
    Unit large_ = Unit::milliseconds;  // the first unit of a time behind 2099, and its row
    std::size_t large_row_ = 0;
    std::int64_t odd_ = 0;  // the first time behind 2099 of no unit, and its row
    std::size_t odd_row_ = 0;
};

}  // namespace pineforge::hpo::detail
