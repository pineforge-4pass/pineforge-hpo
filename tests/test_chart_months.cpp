// The months of a chart timezone's clock (chart_months). The engine finds a month with the C
// library's localtime_r under a TZ variable, so that clock is the reference here: for every name
// of the machine's time-zone database, for offsets from UTC and for POSIX TZ strings.
#include <pineforge/hpo/return_stats.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

using namespace pineforge::hpo;

// Unix seconds of 1 January.
constexpr std::int64_t kYear1880 = -2840140800;
constexpr std::int64_t kYear1960 = -315619200;
constexpr std::int64_t kYear1980 = 315532800;
constexpr std::int64_t kYear2015 = 1420070400;
constexpr std::int64_t kYear2037 = 2114380800;
constexpr std::int64_t kYear2060 = 2840140800;
constexpr std::int64_t kYear2100 = 4102444800;

// Files list their changes to 2037 and end with a rule for later years. The C library of macOS
// can't read a rule with a time below zero.
#if defined(__GLIBC__)
constexpr bool kReadsEveryRule = true;
#else
constexpr bool kReadsEveryRule = false;
#endif

void require(bool condition, const std::string& message) {
    if (!condition)
        throw std::runtime_error(message);
}

void set_variable(const char* name, const std::string& value) {
    require(::setenv(name, value.c_str(), 1) == 0, "setenv failed");
    ::tzset();
}

std::int64_t library_month(std::int64_t seconds) {
    const auto time = static_cast<std::time_t>(seconds);
    std::tm local{};
    require(::localtime_r(&time, &local) != nullptr, "localtime_r failed");
    return (static_cast<std::int64_t>(local.tm_year) + 1900) * 12 + local.tm_mon;
}

std::vector<ChartMonth> months_of(const std::string& name) {
    return chart_months(name, kYear1960 * 1000, kYear2060 * 1000);
}

// Compares a timezone's list with the C library's clock for `variable`: at both ends and in the
// middle of every stretch, and with a step also at every such instant within three hours of the
// beginning of a stretch, where a short stretch could be missing.
void compare(const std::string& name, const std::string& variable, std::int64_t first,
             std::int64_t last, std::int64_t step) {
    const std::vector<ChartMonth> months = chart_months(name, first * 1000, last * 1000 + 999);
    require(!months.empty(), name + ": no months");
    require(months.front().begin_ms == first * 1000 && months.back().end_ms == (last + 1) * 1000,
            name + ": the list does not cover the time asked for");
    set_variable("TZ", variable);
    const auto same = [&name](std::int64_t at, std::int64_t month) {
        const std::int64_t expected = library_month(at);
        require(month == expected, name + " at " + std::to_string(at) + ": month " +
                                       std::to_string(month) + ", the C library has " +
                                       std::to_string(expected));
    };
    for (std::size_t index = 0; index < months.size(); ++index) {
        const ChartMonth& entry = months[index];
        require(entry.begin_ms < entry.end_ms, name + ": a stretch that lasts no time");
        require(index == 0 || (months[index - 1].end_ms == entry.begin_ms &&
                               months[index - 1].month != entry.month),
                name + ": a gap, or one month in two neighbours");
        const std::int64_t begin = entry.begin_ms / 1000;
        const std::int64_t end = entry.end_ms / 1000 - 1;
        for (const std::int64_t at : {begin, begin + (end - begin) / 2, end})
            same(at, entry.month);
        if (step == 0)
            continue;
        for (std::int64_t at = std::max(first, begin - 10800); at <= std::min(last, begin + 10800);
             at += step) {
            std::size_t found = index;
            while (at * 1000 < months[found].begin_ms)
                --found;
            while (at * 1000 >= months[found].end_ms)
                ++found;
            same(at, months[found].month);
        }
    }
}

void test_database() {
    const std::filesystem::path folder = "/usr/share/zoneinfo";
    int compared = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             folder, std::filesystem::directory_options::follow_directory_symlink)) {
        if (!entry.is_regular_file())
            continue;
        std::ifstream file(entry.path(), std::ios::binary);
        std::string kind(4, '\0');
        file.read(kind.data(), 4);
        if (kind != "TZif")
            continue;
        const std::string name = entry.path().lexically_relative(folder).generic_string();
        // These files count leap seconds, which no chart does.
        if (name.rfind("right/", 0) == 0) {
            require(months_of(name).empty(), name + ": leap seconds were ignored");
            continue;
        }
        compare(name, name, kYear1960, kReadsEveryRule ? kYear2060 : kYear2037, 0);
        ++compared;
    }
    require(compared > 300, "only " + std::to_string(compared) +
                                " timezones to compare with: this test needs a time-zone database");
    // Summer time in the north and in the south, half an hour of it, time below it in winter, and
    // times before the first and after the last change of a file.
    for (const char* name : {"America/New_York", "Australia/Sydney", "Australia/Lord_Howe",
                             "Europe/Dublin", "Asia/Kolkata", "Pacific/Apia"})
        compare(name, name, kYear1880, kYear2100, 900);
    // This clock went back at one minute after midnight.
    compare("America/St_Johns", "America/St_Johns", kYear1980, kYear2015, 60);
    std::cout << compared << " timezones of the database agree with the C library\n";
}

void test_clock_back_into_the_old_month() {
    // One minute of November 2009, then October for another 59 minutes.
    const std::int64_t october = 2009 * 12 + 9;
    const std::vector<ChartMonth> expected = {{1254364200000, 1257042600000, october},
                                              {1257042600000, 1257042660000, october + 1},
                                              {1257042660000, 1257046200000, october},
                                              {1257046200000, 1259638200000, october + 1}};
    const auto months = chart_months("America/St_Johns", 1254364200000, 1259638199999);
    require(months.size() == expected.size(), "St. John's: expected four stretches");
    for (std::size_t index = 0; index < expected.size(); ++index)
        require(months[index].begin_ms == expected[index].begin_ms &&
                    months[index].end_ms == expected[index].end_ms &&
                    months[index].month == expected[index].month,
                "St. John's: stretch " + std::to_string(index) + " differs");
}

void test_offsets_and_rules() {
    // In a TZ variable plus is west.
    for (const auto& [name, variable] : std::vector<std::pair<std::string, std::string>>{
             {"", "UTC0"}, {"UTC", "UTC0"}, {"GMT", "UTC0"}, {"Etc/GMT", "UTC0"},
             {"UTC+0", "UTC0"}, {"UTC+8", "UTC-8"}, {"GMT-0530", "UTC+5:30"},
             {"UTC+05:45", "UTC-5:45"}, {"GMT+930", "UTC-9:30"}, {"UTC-12:00", "UTC+12"},
             {"GMT+14", "UTC-14"}, {":America/New_York", "America/New_York"}})
        compare(name, variable, kYear1960, kYear2060, 900);
    for (const char* rule :
         {"EST5", "<+0330>-3:30", "EST5EDT,M3.2.0,M11.1.0", "AEST-10AEDT,M10.1.0,M4.1.0/3",
          "IST-1GMT0,M10.5.0,M3.5.0/1", "EET-2EEST,M3.4.4/50,M10.4.4/50",
          "<+1030>-10:30<+11>-11,M10.1.0,M4.1.0", "AAA3BBB,J60/2,J305/0:30",
          "AAA3BBB2:30,59/3:30,304", "AAA-3BBB-5,M4.1.0/0,M10.1.0/1"})
        compare(rule, rule, kYear1960, kYear2060, 900);
    if (kReadsEveryRule)
        compare("<-02>2<-01>,M3.5.0/-1,M10.5.0/0", "<-02>2<-01>,M3.5.0/-1,M10.5.0/0", kYear1960,
                kYear2060, 900);
}

void test_refused_names() {
    for (const char* name :
         {"Nowhere/Land", "America", "new york", "UTC+", "UTC+24", "UTC+5:", "UTC+5:60", "UTC+x",
          "GMT+12345", "/usr/share/zoneinfo/UTC", "America//New_York", "America/New_York/",
          "America/../America/New_York", ":", ":EST5", "ES5", "ABC", "EST25", "EST5EDT4",
          "EST5EDT4,M3.2.0", "EST5EDT4,M13.2.0,M11.1.0", "EST5EDT4,M3.6.0,M11.1.0",
          "EST5EDT4,M3.2.7,M11.1.0", "EST5EDT4,J0,J300", "EST5EDT4,M3.2.0,M11.1.0/168",
          "EST5EDT4,M3.2.0,M11.1.0,"})
        require(months_of(name).empty(), std::string("accepted the timezone '") + name + "'");
}

void test_ranges() {
    const auto one = chart_months("UTC", 1500, 2500);
    require(one.size() == 1 && one[0].begin_ms == 1000 && one[0].end_ms == 3000 &&
                one[0].month == 1970 * 12,
            "a short time is not one stretch of whole seconds");
    require(chart_months("UTC", 1, 0).empty(), "a list for no time");
    const auto all = chart_months("UTC+1", std::numeric_limits<std::int64_t>::min(),
                                  std::numeric_limits<std::int64_t>::max());
    require(all.front().begin_ms == kReturnStatsUtcMinMs &&
                all.back().end_ms == kReturnStatsUtcMaxMs + 1 &&
                all.back().month - all.front().month + 1 == static_cast<std::int64_t>(all.size()),
            "the longest list does not cover the supported range");
    require(chart_months("UTC", kReturnStatsUtcMaxMs + 1, kReturnStatsUtcMaxMs + 2).empty(),
            "a list beyond the supported range");
}

#if defined(__GLIBC__)

struct ZoneFile {
    char version = '2';
    std::vector<std::pair<std::int64_t, char>> changes;  // the instant and the clock from then on
    std::vector<std::pair<std::int64_t, char>> clocks;   // the offset and whether it is summer time
    std::size_t leap_seconds = 0;
    std::string rule;
};

std::string number(std::int64_t value, int size) {
    std::string bytes;
    for (int shift = 8 * (size - 1); shift >= 0; shift -= 8)
        bytes.push_back(static_cast<char>((static_cast<std::uint64_t>(value) >> shift) & 0xff));
    return bytes;
}

std::string bytes_of(const ZoneFile& zone) {
    const auto header = [&zone](std::size_t leap_seconds, std::size_t changes, std::size_t clocks,
                                std::size_t letters) {
        std::string bytes = "TZif" + std::string(1, zone.version) + std::string(23, '\0');
        for (const std::size_t count : {leap_seconds, changes, clocks, letters})
            bytes += number(static_cast<std::int64_t>(count), 4);
        return bytes;
    };
    // The part for old programs holds one clock and no change, as zic writes it today.
    std::string bytes = header(0, 0, 1, 1) + std::string(7, '\0');
    bytes += header(zone.leap_seconds, zone.changes.size(), zone.clocks.size(), 4);
    for (const auto& change : zone.changes)
        bytes += number(change.first, 8);
    for (const auto& change : zone.changes)
        bytes.push_back(change.second);
    for (const auto& clock : zone.clocks)
        bytes += number(clock.first, 4) + std::string(1, clock.second) + std::string(1, '\0');
    bytes += std::string("ABC\0", 4);
    bytes += std::string(12 * zone.leap_seconds, '\0');
    return bytes + '\n' + zone.rule + '\n';
}

void test_zone_files() {
    const auto folder = std::filesystem::temp_directory_path() /
                        ("pfh-zones-" + std::to_string(static_cast<long>(::getpid())));
    std::filesystem::create_directories(folder / "Test");
    set_variable("TZDIR", folder.string());
    // The C library keeps the rules of a name that it has read, so every file gets its own.
    int written = 0;
    const auto write = [&folder, &written](const std::string& bytes) {
        const std::string name = "Test/Zone" + std::to_string(++written);
        std::ofstream file(folder / name, std::ios::binary);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        file.close();
        require(static_cast<bool>(file), "could not write a zone file");
        return name;
    };
    const ZoneFile sound{'2',
                         {{1000000000, 1}, {1010000000, 0}, {1200000000, 1}, {1210000000, 0}},
                         {{-18000, 0}, {-14400, 1}},
                         0,
                         "EST5EDT,M3.2.0,M11.1.0"};
    ZoneFile without_rule = sound;
    without_rule.rule.clear();
    ZoneFile first_clock = sound;
    first_clock.clocks = {{-14400, 1}, {-18000, 0}};
    for (const ZoneFile& zone : {sound, without_rule, first_clock}) {
        const std::string name = write(bytes_of(zone));
        compare(name, name, kYear1960, kYear2060, 900);
    }

    const std::string whole = bytes_of(sound);
    for (std::size_t size = 0; size < whole.size(); ++size)
        require(months_of(write(whole.substr(0, size))).empty(),
                "accepted the first " + std::to_string(size) + " bytes of a zone file");
    const auto refused = [&write](const char* what, const ZoneFile& zone) {
        require(months_of(write(bytes_of(zone))).empty(),
                std::string("accepted a zone file ") + what);
    };
    ZoneFile changed = sound;
    changed.version = '\0';
    refused("of version 1", changed);
    changed = sound;
    changed.leap_seconds = 1;
    refused("with a leap second", changed);
    changed = sound;
    changed.changes[1].second = 2;
    refused("that names an unknown clock", changed);
    changed = sound;
    changed.changes[1].first = changed.changes[0].first;
    refused("with two changes at once", changed);
    changed = sound;
    changed.clocks.clear();
    changed.changes.clear();
    refused("without a clock", changed);
    changed = sound;
    changed.rule = "EST5EDT";
    refused("with an unfinished rule", changed);

    require(months_of("America/New_York").empty(), "TZDIR did not replace the database");
    set_variable("TZDIR", "");
    require(!months_of("America/New_York").empty(), "an empty TZDIR hid the database");
    ::unsetenv("TZDIR");
    std::filesystem::remove_all(folder);
}

#endif

}  // namespace

int main() {
    try {
        ::unsetenv("TZDIR");
        test_database();
        test_clock_back_into_the_old_month();
        test_offsets_and_rules();
        test_refused_names();
        test_ranges();
#if defined(__GLIBC__)
        test_zone_files();
#endif
        std::cout << "chart months agree with the C library's clock\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
