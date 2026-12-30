#pragma once

// Strategies whose runs can't share a process.
//
// For `timestamp` the converter writes C++ that sets the time zone of the whole process and puts
// the old one back, under a lock of its own. The engine does the same for its own functions, under
// another lock. So of two runs on threads of one program one can reckon in the other's time zone:
// it gets other trades then, and nothing says so. A run beside no other one is right, and so is one
// in a process of its own.

#include "say.hpp"
#include "strategy_builds.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace pineforge::hpo::cli {

// The first version whose searches keep such runs apart.
inline constexpr std::array<unsigned long, 3> kKeepsZonesApart{2, 0, 4};

// The words of the script for which a strategy library sets the time zone of its process; empty if
// it doesn't. The converter's names for its locks say so: _pf_ts_mu for `timestamp`, and up to
// converter 1.16.0 _pf_tz_mu for `hour` and the like with a time zone. The linker keeps them among
// the names for the loader, so a library that has been stripped still has them. A file that can't
// be read is refused where the library is loaded, in that place's words.
inline std::string words_that_set_time_zone(const std::filesystem::path& library) {
    constexpr std::string_view kBegin = "_pf_t";
    constexpr std::string_view kEnd = "_mu";
    constexpr std::size_t kName = kBegin.size() + 1 + kEnd.size();
    std::ifstream input(library, std::ios::binary);
    std::vector<char> buffer(std::size_t{1} << 20U);
    std::size_t kept = 0;  // the end of the last part, for a name that lies across two of them
    while (input) {
        input.read(buffer.data() + kept, static_cast<std::streamsize>(buffer.size() - kept));
        const std::string_view part(buffer.data(), kept + static_cast<std::size_t>(input.gcount()));
        for (auto at = part.find(kBegin); at != std::string_view::npos && at + kName <= part.size();
             at = part.find(kBegin, at + 1)) {
            if (part.substr(at + kBegin.size() + 1, kEnd.size()) != kEnd)
                continue;
            if (part[at + kBegin.size()] == 's')
                return "timestamp";
            if (part[at + kBegin.size()] == 'z')
                return "hour or the like with a time zone";
        }
        kept = std::min(part.size(), kName - 1);
        std::memmove(buffer.data(), part.data() + part.size() - kept, kept);
    }
    return {};
}

// Whether a version of the optimizer, such as "2.0.3", keeps such runs apart. One that nobody can
// read doesn't.
inline bool keeps_zones_apart(const std::string& version) {
    std::array<unsigned long, 3> numbers{};
    const char* at = version.c_str();
    for (std::size_t index = 0; index < numbers.size(); ++index) {
        if (index != 0 && *at++ != '.')
            return false;
        if (*at < '0' || *at > '9')
            return false;
        char* end = nullptr;
        numbers.at(index) = std::strtoul(at, &end, 10);
        at = end;
    }
    return numbers >= kKeepsZonesApart;
}

// Tells the user of such a strategy that its older trials may have run beside each other, by the
// builds that a study names for them (strategy_builds.hpp). It has to be said also where every set
// has been tried and no new trial comes. How many workers there were, nobody has written down.
inline void tell_of_older_zones(const std::string& words, const detail::Json& builds) {
    if (words.empty())
        return;
    std::vector<std::string> versions;
    for (const auto& build : builds.items) {
        const auto& version = detail::field(build, study::kOptimizer).text();
        if (!keeps_zones_apart(version) &&
            std::find(versions.begin(), versions.end(), version) == versions.end())
            versions.push_back(version);
    }
    if (versions.empty() && !builds.items.empty())
        return;
    std::string made = versions.empty() ? "don't say which pineforge-hpo made them"
                                        : "were made with pineforge-hpo ";
    for (std::size_t index = 0; index < versions.size(); ++index)
        made += (index == 0 ? "" : " and ") + versions.at(index);
    say("the script uses " + words + ", and older trials " + made +
        ". If they ran with more than one worker, some of them can have wrong trades, and one of "
        "those can come out as the best. Begin a new study then: in a new folder, and without "
        "--warm-start");
}

// For a system or a jail in which no run can have a process of its own.
inline std::string note_on_one_at_a_time(const std::string& words, unsigned workers) {
    return "the script uses " + words +
           ", and here a run can't have a process of its own. So only one of the " +
           std::to_string(workers) +
           " workers runs a trial at a time: side by side the trials could read each other's time "
           "zone, and get wrong trades";
}

}  // namespace pineforge::hpo::cli
