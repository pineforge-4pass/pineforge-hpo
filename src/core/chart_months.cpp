// The calendar months that a chart timezone's clock shows.
//
// The engine finds the month of a curve point with the C library's localtime_r while the process's
// TZ variable names the chart timezone. Here the timezone's rules are read once, before any trial,
// and laid out as a list of months, so the reducer needs neither that variable nor a lock. The
// rules are the C library's: an offset from UTC in the name itself, a file of the machine's
// time-zone database (TZif, RFC 9636), or a POSIX TZ string, which such a file also ends with.
#include <pineforge/hpo/return_stats.hpp>

#include "chart_clock.hpp"
#include "civil_calendar.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace pineforge::hpo {
namespace {

using detail::ClockChange;
using detail::first_day_of_month;
using detail::floor_div;
using detail::month_of_day;

// Every time in this file is in Unix seconds, except where a name ends in _ms.
constexpr std::int64_t kDay = 86400;

// The local day and time of a clock change that comes every year.
struct YearlyChange {
    char form = 'M';  // M: weekday of a month; J: day 1 to 365, never 29 February; D: day 0 to 365
    int month = 0;
    int week = 0;  // the fifth is the last one of the month
    int day = 0;
    std::int64_t time = 7200;
};

// What a POSIX TZ string says.
struct ClockRule {
    std::int64_t standard = 0;
    std::optional<std::int64_t> summer;
    YearlyChange to_summer;
    YearlyChange to_standard;
};

struct Zone {
    std::int64_t before = 0;          // the offset before the first listed change
    std::vector<ClockChange> listed;  // in time order
    std::optional<ClockRule> rule;    // holds from the last listed change on
};

// ---------------------------------------------------------------------------------------------
// Timezone texts
// ---------------------------------------------------------------------------------------------

bool is_digit(char c) noexcept { return c >= '0' && c <= '9'; }

bool is_letter(char c) noexcept { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// Takes a text apart from its front.
class TextReader {
public:
    explicit TextReader(std::string_view text) noexcept : left_(text) {}

    bool done() const noexcept { return left_.empty(); }

    bool take(char expected) noexcept {
        if (left_.empty() || left_.front() != expected)
            return false;
        left_.remove_prefix(1);
        return true;
    }

    bool number(int least, int most, int& value) noexcept {
        std::size_t length = 0;
        value = 0;
        while (length < left_.size() && is_digit(left_[length])) {
            value = value * 10 + (left_[length] - '0');
            if (value > most)
                return false;
            ++length;
        }
        left_.remove_prefix(length);
        return length != 0 && value >= least;
    }

    // EST, or <+0530> for a name that is not made of letters only.
    bool zone_name() noexcept {
        const bool quoted = take('<');
        std::size_t length = 0;
        while (length < left_.size() &&
               (is_letter(left_[length]) ||
                (quoted && (is_digit(left_[length]) || left_[length] == '+' ||
                            left_[length] == '-'))))
            ++length;
        left_.remove_prefix(length);
        return length >= 3 && (!quoted || take('>'));
    }

    // Hours with an optional sign, minutes and seconds: 5, -10:30 or +2:00:00.
    bool signed_time(int most_hours, std::int64_t& time) noexcept {
        const bool negative = take('-');
        if (!negative)
            take('+');
        int hours = 0, minutes = 0, seconds = 0;
        if (!number(0, most_hours, hours))
            return false;
        if (take(':')) {
            if (!number(0, 59, minutes))
                return false;
            if (take(':') && !number(0, 59, seconds))
                return false;
        }
        time = hours * 3600 + minutes * 60 + seconds;
        if (negative)
            time = -time;
        return true;
    }

    // M3.2.0/2, J60/2 or 59/2; two o'clock when the text gives no time.
    bool yearly_change(YearlyChange& change) noexcept {
        bool read = false;
        if (take('M')) {
            read = number(1, 12, change.month) && take('.') && number(1, 5, change.week) &&
                   take('.') && number(0, 6, change.day);
        } else if (take('J')) {
            change.form = 'J';
            read = number(1, 365, change.day);
        } else {
            change.form = 'D';
            read = number(0, 365, change.day);
        }
        return read && (!take('/') || signed_time(167, change.time));
    }

private:
    std::string_view left_;
};

// A POSIX TZ string such as EST5EDT,M3.2.0,M11.1.0. Its offsets count to the west.
std::optional<ClockRule> read_rule(std::string_view text) {
    TextReader reader(text);
    ClockRule rule;
    std::int64_t west = 0;
    if (!reader.zone_name() || !reader.signed_time(24, west))
        return std::nullopt;
    rule.standard = -west;
    if (reader.done())
        return rule;
    if (!reader.zone_name())
        return std::nullopt;
    west -= 3600;  // unless the text gives summer time its own offset
    if (!reader.take(',') && !(reader.signed_time(24, west) && reader.take(',')))
        return std::nullopt;
    rule.summer = -west;
    if (!reader.yearly_change(rule.to_summer) || !reader.take(',') ||
        !reader.yearly_change(rule.to_standard) || !reader.done())
        return std::nullopt;
    return rule;
}

// The part of UTC+8, GMT-0530 or UTC+05:30 after the letters. Here plus is east.
std::optional<std::int64_t> read_utc_offset(std::string_view text) {
    const bool west = text.front() == '-';
    text.remove_prefix(1);
    const std::size_t colon = text.find(':');
    const std::size_t hour_digits = colon != std::string_view::npos ? colon
                                    : text.size() > 2               ? text.size() - 2
                                                                    : text.size();
    TextReader hour_text(text.substr(0, hour_digits));
    TextReader minute_text(
        text.substr(colon != std::string_view::npos ? colon + 1 : hour_digits));
    int hours = 0, minutes = 0;
    if (!hour_text.number(0, 23, hours) || !hour_text.done())
        return std::nullopt;
    if (hour_digits != text.size() && !(minute_text.number(0, 59, minutes) && minute_text.done()))
        return std::nullopt;
    const std::int64_t offset = hours * 3600 + minutes * 60;
    return west ? -offset : offset;
}

// ---------------------------------------------------------------------------------------------
// The time-zone database
// ---------------------------------------------------------------------------------------------

// The bytes of a file of the database, or nothing.
std::string zone_file_bytes(std::string_view name) {
    std::string path = "/usr/share/zoneinfo";
#if defined(__GLIBC__)
    // The GNU C library takes another folder from this variable; other libraries ignore it.
    if (const char* const folder = std::getenv("TZDIR"); folder != nullptr && *folder != '\0')
        path = folder;
#endif
    // Names are letters, digits, `_`, `+` and `-` between single slashes; none leaves the folder.
    char previous = '/';
    for (const char c : name) {
        if (c == '/' ? previous == '/'
                     : !is_letter(c) && !is_digit(c) && c != '_' && c != '+' && c != '-')
            return {};
        previous = c;
    }
    if (previous == '/')
        return {};
    std::ifstream file(path + '/' + std::string(name), std::ios::binary);
    std::string bytes(std::size_t{1} << 20, '\0');  // no zone file comes near this size
    file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    bytes.resize(static_cast<std::size_t>(file.gcount()));
    return bytes;
}

// A signed number of `size` bytes, the highest one first.
std::int64_t number_at(const std::string& bytes, std::size_t at, std::size_t size) noexcept {
    std::int64_t value = static_cast<signed char>(bytes[at]);
    for (std::size_t index = 1; index < size; ++index)
        value = value * 256 + static_cast<unsigned char>(bytes[at + index]);
    return value;
}

// A TZif file: the changes it lists and the rule for later times at its end. Files of version 1,
// which have no such rule, and files that count leap seconds are not read.
std::optional<Zone> read_zone_file(const std::string& bytes) {
    constexpr std::size_t kHeaderSize = 44;
    // The numbers of UT marks, standard-time marks, leap seconds, changes, clocks and name letters.
    std::size_t counts[6] = {};
    std::size_t tables = 0;
    std::size_t end = 0;
    // The tables come twice: with times of four bytes for old programs, then with eight.
    for (const std::size_t time_size : {std::size_t{4}, std::size_t{8}}) {
        if (bytes.size() < end + kHeaderSize || bytes.compare(end, 4, "TZif") != 0 ||
            bytes[end + 4] < '2')
            return std::nullopt;
        for (std::size_t index = 0; index < 6; ++index) {
            const std::int64_t count = number_at(bytes, end + 20 + 4 * index, 4);
            if (count < 0)
                return std::nullopt;
            counts[index] = static_cast<std::size_t>(count);
        }
        tables = end + kHeaderSize;
        end = tables + counts[3] * (time_size + 1) + counts[4] * 6 + counts[5] +
              counts[2] * (time_size + 4) + counts[1] + counts[0];
    }
    const std::size_t change_count = counts[3];
    const std::size_t clock_count = counts[4];
    if (bytes.size() <= end || bytes[end] != '\n' || counts[2] != 0 || clock_count == 0)
        return std::nullopt;
    const std::size_t rule_end = bytes.find('\n', end + 1);
    if (rule_end == std::string::npos)
        return std::nullopt;

    const std::size_t clock_numbers = tables + 8 * change_count;
    const std::size_t clocks = clock_numbers + change_count;
    Zone zone;
    // Before its first change a zone keeps its first standard time, or its first time of all.
    std::size_t first = 0;
    while (first < clock_count && bytes[clocks + 6 * first + 4] != 0)
        ++first;
    zone.before = number_at(bytes, clocks + 6 * (first < clock_count ? first : 0), 4);
    for (std::size_t index = 0; index < change_count; ++index) {
        const std::int64_t begin = number_at(bytes, tables + 8 * index, 8);
        const auto clock = static_cast<unsigned char>(bytes[clock_numbers + index]);
        if (clock >= clock_count || (index != 0 && begin <= zone.listed.back().begin))
            return std::nullopt;
        zone.listed.push_back({begin, number_at(bytes, clocks + 6 * std::size_t{clock}, 4)});
    }
    if (rule_end != end + 1) {
        zone.rule = read_rule(std::string_view(bytes).substr(end + 1, rule_end - end - 1));
        if (!zone.rule)
            return std::nullopt;
    }
    return zone;
}

// ---------------------------------------------------------------------------------------------
// Names
// ---------------------------------------------------------------------------------------------

std::optional<Zone> find_zone(std::string_view name) {
    Zone zone;
    if (is_utc_chart_timezone(name) || name == "GMT" || name == "Etc/GMT")
        return zone;
    const std::string_view start = name.substr(0, 4);
    if (start == "UTC+" || start == "UTC-" || start == "GMT+" || start == "GMT-") {
        const std::optional<std::int64_t> offset = read_utc_offset(name.substr(3));
        if (!offset)
            return std::nullopt;
        zone.before = *offset;
        return zone;
    }
    // A leading colon or a slash means a file; another name may also be a POSIX TZ string.
    const bool colon = name.front() == ':';
    const std::string bytes = zone_file_bytes(name.substr(colon ? 1 : 0));
    if (!bytes.empty() || colon || name.find('/') < name.find(','))
        return read_zone_file(bytes);
    zone.rule = read_rule(name);
    if (!zone.rule)
        return std::nullopt;
    return zone;
}

// ---------------------------------------------------------------------------------------------
// The clock and its months
// ---------------------------------------------------------------------------------------------

// The day of a yearly change, counted from 1970-01-01.
std::int64_t day_of_change(const YearlyChange& change, std::int64_t year) noexcept {
    const std::int64_t january = first_day_of_month(year * 12);
    if (change.form == 'D')
        return january + change.day;
    if (change.form == 'J')  // day 60 is 1 March in every year
        return change.day < 60 ? january + change.day - 1
                               : first_day_of_month(year * 12 + 2) + change.day - 60;
    const std::int64_t month = year * 12 + change.month - 1;
    const std::int64_t first = first_day_of_month(month);
    // Sunday is weekday 0, and 1970-01-01 was a Thursday.
    const std::int64_t weekday = first + 4 - 7 * floor_div(first + 4, 7);
    const std::int64_t day = first + (change.day - weekday + 7) % 7 + 7 * (change.week - 1);
    return day < first_day_of_month(month + 1) ? day : day - 7;
}

// Adds the clock that a rule gives from `begin` to `end`. Like the C library this takes the two
// changes of each UTC year by themselves, and counts the days of a year before 1970 from
// 1 January 1970, so that no rule changes the clock before then.
void follow_rule(const ClockRule& rule, std::int64_t begin, std::int64_t end,
                 std::vector<ClockChange>& clock) {
    if (!rule.summer) {
        clock.push_back({begin, rule.standard});
        return;
    }
    std::int64_t year = floor_div(month_of_day(floor_div(begin, kDay)), 12);
    while (begin < end) {
        const std::int64_t later = std::max<std::int64_t>(0, -first_day_of_month(year * 12));
        const std::int64_t to_summer = (day_of_change(rule.to_summer, year) + later) * kDay +
                                       rule.to_summer.time - rule.standard;
        std::int64_t to_standard = (day_of_change(rule.to_standard, year) + later) * kDay +
                                   rule.to_standard.time - *rule.summer;
#if defined(__APPLE__)
        // Apple's library begins with standard time everywhere, GNU's with summer in the south.
        if (year <= 1970 && to_standard < to_summer)
            to_standard = std::numeric_limits<std::int64_t>::min();
#endif
        ++year;
        const std::int64_t until = std::min(end, first_day_of_month(year * 12) * kDay);
        for (const std::int64_t at :
             {begin, std::min(to_summer, to_standard), std::max(to_summer, to_standard)}) {
            if (at < begin || at >= until)
                continue;
            // In the south summer time lasts over the new year.
            const bool summer = to_summer <= to_standard ? to_summer <= at && at < to_standard
                                                         : to_summer <= at || at < to_standard;
            clock.push_back({at, summer ? *rule.summer : rule.standard});
        }
        begin = until;
    }
}

// The zone's clock from `begin` to `end`, in time order. The first entry begins at `begin`; an
// entry that the next one follows at once lasts no time.
std::vector<ClockChange> clock_between(const Zone& zone, std::int64_t begin, std::int64_t end) {
    std::vector<ClockChange> clock{{begin, zone.before}};
    for (const ClockChange& change : zone.listed) {
        if (change.begin <= begin)
            clock.front().offset = change.offset;
        else if (change.begin < end)
            clock.push_back(change);
    }
    if (zone.rule) {
        const std::int64_t from =
            zone.listed.empty() ? begin : std::max(begin, zone.listed.back().begin);
        if (from < end)
            follow_rule(*zone.rule, from, end, clock);
    }
    return clock;
}

}  // namespace

std::vector<ClockChange> detail::chart_clock(std::string_view timezone,
                                             std::int64_t begin,
                                             std::int64_t end) {
    begin = std::max(begin, floor_div(kReturnStatsUtcMinMs, 1000));
    end = std::min(end, floor_div(kReturnStatsUtcMaxMs, 1000) + 1);
    const std::optional<Zone> zone = find_zone(timezone);
    if (!zone || begin >= end)
        return {};
    return clock_between(*zone, begin, end);
}

std::vector<ChartMonth> chart_months(std::string_view timezone,
                                     std::int64_t first_ms,
                                     std::int64_t last_ms) {
    std::vector<ChartMonth> months;
    first_ms = std::max(first_ms, kReturnStatsUtcMinMs);
    last_ms = std::min(last_ms, kReturnStatsUtcMaxMs);
    const std::optional<Zone> zone = find_zone(timezone);
    if (!zone || first_ms > last_ms)
        return months;
    const std::int64_t end = floor_div(last_ms, 1000) + 1;
    const std::vector<ClockChange> clock = clock_between(*zone, floor_div(first_ms, 1000), end);
    for (std::size_t index = 0; index < clock.size(); ++index) {
        const std::int64_t offset = clock[index].offset;
        const std::int64_t until = index + 1 < clock.size() ? clock[index + 1].begin : end;
        std::int64_t begin = clock[index].begin;
        while (begin < until) {
            const std::int64_t month = month_of_day(floor_div(begin + offset, kDay));
            const std::int64_t next =
                std::min(until, first_day_of_month(month + 1) * kDay - offset);
            if (!months.empty() && months.back().month == month)
                months.back().end_ms = next * 1000;
            else
                months.push_back({begin * 1000, next * 1000, month});
            begin = next;
        }
    }
    return months;
}

}  // namespace pineforge::hpo
