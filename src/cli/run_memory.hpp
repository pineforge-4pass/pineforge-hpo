#pragma once

#include <pineforge/hpo/strategy_plugin.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <utility>

namespace pineforge::hpo::detail {

// The number behind a name in one of the system's lists, or 0.
inline std::uint64_t listed_number(const std::filesystem::path& list, const std::string& name) {
    std::ifstream input(list);
    std::string word;
    std::uint64_t number = 0;
    while (input >> word) {
        if (word == name)
            return input >> number ? number : 0;
        input.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    }
    return 0;
}

// What the process's own limit leaves, which `ulimit -d` or `ulimit -v` sets. Above it the system
// refuses memory, and it counts all that the process has asked for, used or not. Empty without one.
inline std::optional<std::uint64_t> left_by_own_limit(
    const std::filesystem::path& process = "/proc/self") {
    const std::pair<std::string, std::string> kinds[] = {{"Max data size", "VmData:"},
                                                         {"Max address space", "VmSize:"}};
    std::optional<std::uint64_t> left;
    std::ifstream limits(process / "limits");
    std::string line;
    while (std::getline(limits, line)) {
        for (const auto& [name, asked] : kinds) {
            if (line.rfind(name, 0) != 0)
                continue;
            std::istringstream values(line.substr(name.size()));
            std::uint64_t limit = 0;
            if (!(values >> limit))
                continue;  // "unlimited"
            const auto taken = listed_number(process / "status", asked) * 1024;
            left = std::min(left.value_or(limit), limit > taken ? limit - taken : 0);
        }
    }
    return left;
}

// Whether that is less than `runs` runs can take at the engine's usual sizes, about 1 GB each.
inline bool short_of_memory(const std::optional<std::uint64_t>& left, unsigned runs) {
    return left && *left < (std::uint64_t{1} << 30U) * runs;
}

// The bytes that the runs of a study can share: what the machine has free or, where that is
// less, what the process's own limit leaves, or one on its control group or on a group above it.
// A container sets such a limit. Empty where the system does not say.
inline std::optional<std::uint64_t> free_memory(
    const std::filesystem::path& groups = "/sys/fs/cgroup",
    const std::filesystem::path& process = "/proc/self",
    const std::filesystem::path& machine = "/proc/meminfo") {
    auto free = listed_number(machine, "MemAvailable:") * 1024;
    if (free == 0)
        return std::nullopt;
    const auto apply_limits = [&](const std::filesystem::path& root, const std::string& own,
                                  const char* limit_file, const char* anonymous,
                                  const char* shared) {
        auto directory = root / std::filesystem::path(own).relative_path();
        for (;;) {
            std::uint64_t limit = 0;
            // "max" is no number. The older file has a number above every machine's memory.
            if (std::ifstream(directory / limit_file) >> limit) {
                // Pages of files don't count: the system drops them when it needs room.
                const auto used = listed_number(directory / "memory.stat", anonymous) +
                                  listed_number(directory / "memory.stat", shared);
                free = std::min(free, limit > used ? limit - used : 0);
            }
            if (directory == root || directory.empty() || directory == directory.parent_path())
                return;
            directory = directory.parent_path();
        }
    };
    const auto current = [&](const std::string& own) {
        apply_limits(groups, own, "memory.max", "anon", "shmem");
    };
    const auto older = [&](const std::string& own) {
        apply_limits(groups / "memory", own, "memory.limit_in_bytes", "total_rss", "total_shmem");
    };
    // Inside a container its own group is the root, whatever name the process sees.
    current("");
    older("");
    std::ifstream lines(process / "cgroup");
    std::string line;
    while (std::getline(lines, line)) {
        const auto first = line.find(':');
        const auto second = line.find(':', first + 1);
        if (first == std::string::npos || second == std::string::npos)
            continue;
        const auto controllers = ',' + line.substr(first + 1, second - first - 1) + ',';
        if (controllers == ",,")
            current(line.substr(second + 1));
        else if (controllers.find(",memory,") != std::string::npos)
            older(line.substr(second + 1));
    }
    // The program and a binary bars file are such pages too, but every run reads them.
    const auto mapped = listed_number(process / "status", "RssFile:") * 1024;
    free = free > mapped ? free - mapped : 0;
    return std::min(free, left_by_own_limit(process).value_or(free));
}

// What the stores of one run may hold in memory so that `runs` of them fit into `free` bytes.
// Empty when each of them can have the engine's usual sizes, which is the case of a study with
// room: its runs get no limit then.
inline std::optional<std::uint64_t> store_share(std::uint64_t free, unsigned runs,
                                                const RunMemoryPlan& plan) {
    // One part in sixteen stays free, for the system's own tables and pages on their way out.
    const auto part = (free - free / 16) / std::max(1U, runs);
    const auto left = part > plan.outside ? part - plan.outside : 0;
    // Few scripts come near the most orders, lots and lists that they can have, so these take no
    // more than half.
    const auto share = left - std::min(plan.most, left / 2);
    return share < plan.stores ? std::optional(share) : std::nullopt;
}

}  // namespace pineforge::hpo::detail
